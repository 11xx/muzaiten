#include "StoreFixtureFile.h"
// Offline search probes. Built by default, deliberately absent from CTest.
// Usage: bench_search --library PATH [--scale N] [--queries FILE] [--repeat R]
//        bench_search --library PATH --cold-build [--digest-out FILE]
//        bench_search --library PATH --refresh
//        bench_search --library PATH --verify-bounds N [--seed S]
//        bench_search --library PATH --verify-index N [--seed S]
//        bench_search --synthesize PATH --tracks N
//        bench_search --append-capacity

#include "db/Database.h"
#include "TestSqlUtilQt.h"
#include "search/IndexCache.h"
#include "search/SearchIndex.h"
#include "search/SearchMatcher.h"
#include "search/SearchWorker.h"

#include <QCoreApplication>
#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QMap>
#include <QSet>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <random>
#include <climits>
#include <thread>

#ifdef Q_OS_LINUX
#include <sys/resource.h>
#endif

namespace Search {

struct SearchIndexBenchmarkAccess {
    struct Snapshot {
        std::size_t recordCapacity = 0;
        const void *recordData = nullptr;
        std::size_t maskCapacity = 0;
        const void *maskData = nullptr;
        std::size_t pathSegmentCapacity = 0;
        const void *pathSegmentData = nullptr;
        std::size_t pathOffsetCapacity = 0;
        const void *pathOffsetData = nullptr;
        std::size_t folderCapacity = 0;
    };

    static Snapshot snapshot(const SearchIndex &index)
    {
        return {
            index.m_records.capacity(), index.m_records.data(),
            index.m_masks.capacity(), index.m_masks.data(),
            index.m_pathSegments.capacity(), index.m_pathSegments.data(),
            index.m_pathOffsets.capacity(), index.m_pathOffsets.data(),
            index.m_folderIds.bucket_count(),
        };
    }
};

} // namespace Search

namespace {

using Records = std::vector<Search::SearchRecord>;

double ms(qint64 ns);
qint64 percentile(QVector<qint64> values, double fraction);

constexpr int kAppendCapacityBaseRecords = 29'921;
constexpr int kAppendCapacityScale = 10;
constexpr int kAppendCapacityBatchSize = 3'000;
constexpr int kAppendCapacityRepeats = 3;

using IndexSnapshot = Search::SearchIndexBenchmarkAccess::Snapshot;

struct GrowthObservations {
    quint64 capacityGrowths = 0;
    quint64 storageMoves = 0;
};

void observeGrowth(GrowthObservations &observations, qsizetype oldCapacity,
                   const void *oldData, qsizetype newCapacity, const void *newData,
                   bool skipAdoptedStorage)
{
    if (newCapacity > oldCapacity && !(skipAdoptedStorage && oldCapacity == 0)) {
        ++observations.capacityGrowths;
    }
    if (oldCapacity > 0 && oldData != newData) ++observations.storageMoves;
}

void observeGrowth(GrowthObservations &observations, std::size_t oldCapacity,
                   const void *oldData, std::size_t newCapacity, const void *newData,
                   bool skipAdoptedStorage)
{
    if (newCapacity > oldCapacity && !(skipAdoptedStorage && oldCapacity == 0)) {
        ++observations.capacityGrowths;
    }
    if (oldCapacity > 0 && oldData != newData) ++observations.storageMoves;
}

Records syntheticSearchRecords(int first, int count, Search::StringInternPool &normPool)
{
    Records records;
    records.reserve(static_cast<std::size_t>(count));
    for (int offset = 0; offset < count; ++offset) {
        const int number = first + offset;
        const std::string id = QString::number(number).rightJustified(6, QLatin1Char('0')).toStdString();
        const std::string artistNumber = QString::number(number % 128).rightJustified(3, QLatin1Char('0')).toStdString();
        const std::string albumNumber = QString::number(number / 12).rightJustified(5, QLatin1Char('0')).toStdString();
        Search::SearchRecord record;
        record.title = "Track " + id;
        record.artistName = "Artist " + artistNumber;
        record.albumArtistName = record.artistName;
        record.albumTitle = "Album " + albumNumber;
        record.date = "2026";
        record.filename = "Track " + id + ".flac";
        record.path = "/synthetic/artist-" + artistNumber + "/album-" + albumNumber + "/" + record.filename;
        record.codec = "flac";
        record.durationMs = 180'000 + number;
        record.trackNumber = number % 12 + 1;
        record.discNumber = number / 1'000 + 1;
        Search::foldRecordNorms(record, &normPool);
        records.push_back(std::move(record));
    }
    return records;
}

void hashString(QCryptographicHash &hash, std::string_view value)
{
    hash.addData(QByteArrayView(value.data(), static_cast<qsizetype>(value.size())));
    hash.addData(QByteArrayView("\0", 1));
}

void hashString(QCryptographicHash &hash, const QString &value)
{
    const QByteArray bytes = value.toUtf8();
    hash.addData(QByteArrayView(bytes));
    hash.addData(QByteArrayView("\0", 1));
}

QByteArray recordOrderDigest(const Search::SearchIndex &index)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const Search::SearchRecord &record : index.records()) {
        hashString(hash, record.title);
        hashString(hash, record.path);
        hashString(hash, record.normTitle);
        hashString(hash, record.normPath);
    }
    return hash.result().toHex();
}

QByteArray queryDigest(const Search::SearchIndex &index)
{
    static const QStringList queryTexts = {
        QStringLiteral("title:track 000042"),
        QStringLiteral("artist:artist 042"),
        QStringLiteral("path:album 00012"),
        QStringLiteral("track 009920"),
    };
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const QString &text : queryTexts) {
        for (const bool fuzzy : {false, true}) {
            const Search::SearchQuery query = Search::SearchQuery::parse(text.toStdString());
            int total = 0;
            std::vector<int> matchingIndices;
            const auto results = index.match(query, fuzzy, {}, &total, &matchingIndices);
            hashString(hash, text);
            hash.addData(QByteArrayView(fuzzy ? "fuzzy\0" : "plain\0", 6));
            hash.addData(QByteArray::number(total));
            hash.addData(QByteArrayView("\0", 1));
            for (int matchIndex : matchingIndices) {
                hash.addData(QByteArray::number(matchIndex));
                hash.addData(QByteArrayView("\0", 1));
            }
            for (const Search::ScoredResult &result : results) {
                hash.addData(QByteArray::number(result.index));
                hash.addData(QByteArrayView(":", 1));
                hash.addData(QByteArray::number(result.score));
                hash.addData(QByteArrayView("\0", 1));
            }
        }
    }
    return hash.result().toHex();
}

qint64 peakResidentKiB()
{
#ifdef Q_OS_LINUX
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) return usage.ru_maxrss;
#endif
    return -1;
}

int appendCapacityWorker(const QString &method, int recordCount)
{
    if ((method != QStringLiteral("build") && method != QStringLiteral("append"))
        || (recordCount != kAppendCapacityBaseRecords
            && recordCount != kAppendCapacityBaseRecords * kAppendCapacityScale)) {
        std::fprintf(stderr, "invalid append-capacity worker arguments\n");
        return 2;
    }

    Search::StringInternPool normPool;
    Search::SearchIndex index;
    const IndexSnapshot empty = Search::SearchIndexBenchmarkAccess::snapshot(index);
    GrowthObservations recordGrowth;
    GrowthObservations maskGrowth;
    qint64 elapsedNs = 0;
    int batches = 0;

    if (method == QStringLiteral("build")) {
        Records records = syntheticSearchRecords(0, recordCount, normPool);
        QElapsedTimer timer;
        timer.start();
        index.build(std::move(records));
        elapsedNs = timer.nsecsElapsed();
        const IndexSnapshot after = Search::SearchIndexBenchmarkAccess::snapshot(index);
        observeGrowth(maskGrowth, empty.maskCapacity, empty.maskData,
                      after.maskCapacity, after.maskData, false);
    } else {
        for (int first = 0; first < recordCount; first += kAppendCapacityBatchSize) {
            const int count = std::min(kAppendCapacityBatchSize, recordCount - first);
            Records batch = syntheticSearchRecords(first, count, normPool);
            const IndexSnapshot before = Search::SearchIndexBenchmarkAccess::snapshot(index);
            QElapsedTimer timer;
            timer.start();
            index.append(std::move(batch));
            elapsedNs += timer.nsecsElapsed();
            const IndexSnapshot after = Search::SearchIndexBenchmarkAccess::snapshot(index);
            const bool firstCallAdoptsRecords = batches == 0;
            observeGrowth(recordGrowth, before.recordCapacity, before.recordData,
                          after.recordCapacity, after.recordData, firstCallAdoptsRecords);
            observeGrowth(maskGrowth, before.maskCapacity, before.maskData,
                          after.maskCapacity, after.maskData, false);
            ++batches;
        }
    }

    const int expectedBatches = (recordCount + kAppendCapacityBatchSize - 1) / kAppendCapacityBatchSize;
    const quint64 expectedGeneration = method == QStringLiteral("build")
        ? 1 : static_cast<quint64>(expectedBatches);
    const QString recordDigest = QString::fromLatin1(recordOrderDigest(index));
    const QString queriesHash = QString::fromLatin1(queryDigest(index));
    int cancelledTotal = -1;
    std::vector<int> cancelledIndices{1};
    const auto cancelledResults = index.match(Search::SearchQuery::parse("track"), false,
                                              {}, &cancelledTotal, &cancelledIndices, nullptr,
                                              [] { return true; });
    const bool cancellationPreserved = cancelledResults.empty() && cancelledTotal == 0
        && cancelledIndices.empty();
    const IndexSnapshot final = Search::SearchIndexBenchmarkAccess::snapshot(index);

    QJsonObject result;
    result.insert(QStringLiteral("method"), method);
    result.insert(QStringLiteral("records"), recordCount);
    result.insert(QStringLiteral("batches"), method == QStringLiteral("build") ? expectedBatches : batches);
    result.insert(QStringLiteral("elapsed_ns"), static_cast<double>(elapsedNs));
    result.insert(QStringLiteral("peak_rss_kib"), static_cast<double>(peakResidentKiB()));
    result.insert(QStringLiteral("record_capacity"), static_cast<double>(final.recordCapacity));
    result.insert(QStringLiteral("record_growths"), static_cast<double>(recordGrowth.capacityGrowths));
    result.insert(QStringLiteral("record_storage_moves"), static_cast<double>(recordGrowth.storageMoves));
    result.insert(QStringLiteral("mask_capacity"), static_cast<double>(final.maskCapacity));
    result.insert(QStringLiteral("mask_growths"), static_cast<double>(maskGrowth.capacityGrowths));
    result.insert(QStringLiteral("mask_storage_moves"), static_cast<double>(maskGrowth.storageMoves));
    result.insert(QStringLiteral("path_segment_capacity"), static_cast<double>(final.pathSegmentCapacity));
    result.insert(QStringLiteral("path_offset_capacity"), static_cast<double>(final.pathOffsetCapacity));
    result.insert(QStringLiteral("folder_capacity"), static_cast<double>(final.folderCapacity));
    result.insert(QStringLiteral("generation"), static_cast<double>(index.generation()));
    result.insert(QStringLiteral("generation_expected"), static_cast<double>(expectedGeneration));
    result.insert(QStringLiteral("record_order_sha256"), recordDigest);
    result.insert(QStringLiteral("query_results_sha256"), queriesHash);
    result.insert(QStringLiteral("cancellation_preserved"), cancellationPreserved);
    const QByteArray output = QJsonDocument(result).toJson(QJsonDocument::Compact);
    std::fwrite(output.constData(), 1, static_cast<std::size_t>(output.size()), stdout);
    std::fputc('\n', stdout);

    return index.size() == recordCount && index.generation() == expectedGeneration
            && cancellationPreserved ? 0 : 1;
}

bool runAppendCapacityWorker(const QString &method, int recordCount, QJsonObject *result)
{
    QProcess process;
    process.setProgram(QCoreApplication::applicationFilePath());
    process.setArguments({QStringLiteral("--append-capacity-worker"), method,
                          QString::number(recordCount)});
    process.start();
    if (!process.waitForStarted() || !process.waitForFinished(-1) || process.exitCode() != 0) return false;
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(process.readAllStandardOutput().trimmed(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return false;
    *result = document.object();
    return true;
}

bool sameStructuralResult(const QJsonObject &left, const QJsonObject &right)
{
    static const QStringList keys = {
        QStringLiteral("records"), QStringLiteral("batches"),
        QStringLiteral("record_capacity"), QStringLiteral("record_growths"),
        QStringLiteral("record_storage_moves"), QStringLiteral("mask_capacity"),
        QStringLiteral("mask_growths"), QStringLiteral("mask_storage_moves"),
        QStringLiteral("path_segment_capacity"), QStringLiteral("path_offset_capacity"),
        QStringLiteral("folder_capacity"), QStringLiteral("generation"),
        QStringLiteral("generation_expected"), QStringLiteral("record_order_sha256"),
        QStringLiteral("query_results_sha256"), QStringLiteral("cancellation_preserved"),
    };
    for (const QString &key : keys) {
        if (left.value(key) != right.value(key)) return false;
    }
    return true;
}

int appendCapacityBenchmark()
{
    std::printf("SearchIndex append capacity benchmark (synthetic data; 3,000-record batches)\n");
    std::printf("Fixture: %d records at 1x and %d at 10x; each method runs in a separate process\n",
                kAppendCapacityBaseRecords, kAppendCapacityBaseRecords * kAppendCapacityScale);
    std::printf("Elapsed time covers index build or append calls; peak RSS is the process high-water mark\n");

    for (int scale : {1, kAppendCapacityScale}) {
        const int recordCount = kAppendCapacityBaseRecords * scale;
        QJsonObject representative[2];
        QVector<qint64> elapsed[2];
        QVector<qint64> peakRss[2];
        bool initialized[2] = {false, false};
        for (int repeat = 0; repeat < kAppendCapacityRepeats; ++repeat) {
            for (int methodIndex = 0; methodIndex < 2; ++methodIndex) {
                const QString method = methodIndex == 0 ? QStringLiteral("build") : QStringLiteral("append");
                QJsonObject result;
                if (!runAppendCapacityWorker(method, recordCount, &result)) {
                    std::fprintf(stderr, "append-capacity worker failed for %s at scale %dx\n",
                                 qPrintable(method), scale);
                    return 1;
                }
                if (initialized[methodIndex]) {
                    if (!sameStructuralResult(representative[methodIndex], result)) {
                        std::fprintf(stderr, "append-capacity measurements varied structurally across runs\n");
                        return 1;
                    }
                } else {
                    representative[methodIndex] = result;
                    initialized[methodIndex] = true;
                }
                elapsed[methodIndex].append(static_cast<qint64>(result.value(QStringLiteral("elapsed_ns")).toDouble()));
                peakRss[methodIndex].append(static_cast<qint64>(result.value(QStringLiteral("peak_rss_kib")).toDouble()));
            }
        }

        if (representative[0].value(QStringLiteral("record_order_sha256"))
                != representative[1].value(QStringLiteral("record_order_sha256"))
            || representative[0].value(QStringLiteral("query_results_sha256"))
                != representative[1].value(QStringLiteral("query_results_sha256"))) {
            std::fprintf(stderr, "build and append produced different records or query results at scale %dx\n", scale);
            return 1;
        }

        std::printf("\n%d records (%dx)\n", recordCount, scale);
        for (int methodIndex = 0; methodIndex < 2; ++methodIndex) {
            const QJsonObject &result = representative[methodIndex];
            std::printf("  %-6s median=%.3f ms peak_rss=%lld KiB generation=%lld/%lld\n",
                        methodIndex == 0 ? "build" : "append",
                        ms(percentile(elapsed[methodIndex], 0.5)),
                        static_cast<long long>(*std::max_element(peakRss[methodIndex].begin(), peakRss[methodIndex].end())),
                        static_cast<long long>(result.value(QStringLiteral("generation")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("generation_expected")).toDouble()));
            std::printf("         records cap=%lld growths=%lld storage_moves=%lld; masks cap=%lld growths=%lld storage_moves=%lld\n",
                        static_cast<long long>(result.value(QStringLiteral("record_capacity")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("record_growths")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("record_storage_moves")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("mask_capacity")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("mask_growths")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("mask_storage_moves")).toDouble()));
            std::printf("         path segments cap=%lld offsets cap=%lld folders cap=%lld cancellation=%s\n",
                        static_cast<long long>(result.value(QStringLiteral("path_segment_capacity")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("path_offset_capacity")).toDouble()),
                        static_cast<long long>(result.value(QStringLiteral("folder_capacity")).toDouble()),
                        result.value(QStringLiteral("cancellation_preserved")).toBool() ? "ok" : "failed");
        }
        std::printf("  record-order SHA-256: %s\n",
                    qPrintable(representative[0].value(QStringLiteral("record_order_sha256")).toString()));
        std::printf("  query-results SHA-256: %s\n",
                    qPrintable(representative[0].value(QStringLiteral("query_results_sha256")).toString()));
    }
    return 0;
}

double ms(qint64 ns) { return static_cast<double>(ns) / 1'000'000.0; }

qint64 percentile(QVector<qint64> values, double fraction)
{
    std::sort(values.begin(), values.end());
    return values[static_cast<qsizetype>((values.size() - 1) * fraction)];
}

void phase(const char *name, qint64 ns)
{
    std::printf("  %-20s %12.3f ms\n", name, ms(ns));
}

QString resolvedPath(const QString &path)
{
    QFileInfo info(path);
    return info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
}

bool livePath(const QString &path)
{
    const QString dataHome = qEnvironmentVariableIsSet("XDG_DATA_HOME")
        ? qEnvironmentVariable("XDG_DATA_HOME") : QDir::homePath() + QStringLiteral("/.local/share");
    const QString root = resolvedPath(dataHome + QStringLiteral("/muzaiten"));
    return path == root || path.startsWith(root + QDir::separator());
}

QStringList defaultQueries()
{
    return {QStringLiteral("the"), QStringLiteral("love"), QStringLiteral("beatles"),
            QStringLiteral("pink floyd"), QStringLiteral("artist:radiohead"),
            QString::fromUtf8("周杰伦"), QStringLiteral("jielun"), QStringLiteral("zhoujielun"),
            QString::fromUtf8("东京"), QStringLiteral("toukyou"), QString::fromUtf8("악단"),
            QStringLiteral("ak dan"), QString::fromUtf8("café"), QStringLiteral("sigur ros"),
            QStringLiteral("mozart piano"), QStringLiteral("love !live")};
}

QStringList prefixes(const QString &query)
{
    QStringList result;
    for (qsizetype end = 0; end < query.size();) {
        if (query[end].isHighSurrogate() && end + 1 < query.size() && query[end + 1].isLowSurrogate()) {
            end += 2;
        } else {
            ++end;
        }
        result.append(query.left(end));
    }
    return result;
}

void foldAgain(const Records &records)
{
    QElapsedTimer timer;
    timer.start();
    Search::StringInternPool pool;
    for (const auto &record : records) {
        auto copy = record;
        Search::foldRecordNorms(copy, &pool);
    }
    phase("re-fold display fields", timer.nsecsElapsed());
}

Records scaledRecords(const Records &original, int scale)
{
    Records records;
    records.reserve(original.size() * static_cast<std::size_t>(scale));
    for (const auto &record : original) records.push_back(record);
    QElapsedTimer timer;
    timer.start();
    Search::StringInternPool pool;
    for (int copy = 1; copy < scale; ++copy) {
        const std::string suffix = " ~" + std::to_string(copy);
        for (const auto &source : original) {
            auto record = source;
            record.title += suffix;
            record.path += suffix;
            Search::foldRecordNorms(record, &pool);
            records.push_back(std::move(record));
        }
    }
    if (scale > 1) phase("scale and fold", timer.nsecsElapsed());
    return records;
}

void memory(const Records &records)
{
    QElapsedTimer timer;
    timer.start();
    quint64 bytes = 0;
    quint64 units = 0;
    for (const auto &r : records) {
        for (const std::string *s : {&r.normTitle, &r.normArtist, &r.normAlbumArtist,
                                     &r.normAlbum, &r.normFilename, &r.normPath}) {
            units += s->size();
            bytes += static_cast<quint64>(s->size());
        }
    }
    phase("memory census", timer.nsecsElapsed());
    std::printf("  records=%lld norm bytes=%llu average norm length=%.2f UTF-8 bytes\n",
                static_cast<long long>(records.size()), static_cast<unsigned long long>(bytes),
                records.empty() ? 0.0 : static_cast<double>(units) / static_cast<double>(records.size() * 6));
}

bool queries(const Search::SearchIndex &index, const QStringList &querySet, int repeats,
             int modeChoice, QFile *dump, int scale, bool incremental)
{
    QVector<qint64> overall[2];
    std::printf("  %-22s %-6s %10s %10s %10s\n", "query", "mode", "p50 ms", "max ms", "matches");
    for (const QString &query : querySet) {
        const QStringList parts = prefixes(query);
        for (int mode = 0; mode < 2; ++mode) {
            if (modeChoice != 2 && modeChoice != mode) continue;
            Search::SearchQuery previousQuery;
            std::vector<int> previousMatches;
            QVector<qint64> samples;
            int matches = 0;
            for (const QString &prefix : parts) {
                const auto parsed = Search::SearchQuery::parse(prefix.toStdString());
                const bool narrow = incremental && Search::narrows(previousQuery, parsed);
                std::vector<int> nextMatches;
                QVector<qint64> repeatsNs;
                for (int rep = 0; rep < repeats; ++rep) {
                    QElapsedTimer timer;
                    timer.start();
                    const auto results = index.match(parsed, mode == 1, {}, &matches,
                                                     incremental ? &nextMatches : nullptr,
                                                     narrow ? &previousMatches : nullptr);
                    repeatsNs.append(timer.nsecsElapsed());
                    if (dump && rep == 0) {
                        QJsonArray top;
                        for (const auto &result : results) {
                            QJsonArray entry;
                            entry.append(result.index);
                            entry.append(result.score);
                            top.append(entry);
                        }
                        QJsonObject row;
                        row.insert(QStringLiteral("query"), query);
                        row.insert(QStringLiteral("prefix"), prefix);
                        row.insert(QStringLiteral("mode"), mode ? QStringLiteral("fuzzy") : QStringLiteral("plain"));
                        row.insert(QStringLiteral("scale"), scale);
                        row.insert(QStringLiteral("matches"), matches);
                        row.insert(QStringLiteral("top"), top);
                        if (dump->write(QJsonDocument(row).toJson(QJsonDocument::Compact) + '\n') < 0) return false;
                    }
                }
                if (incremental) {
                    previousQuery = parsed;
                    previousMatches = std::move(nextMatches);
                }
                samples.append(percentile(repeatsNs, 0.5));
            }
            overall[mode] += samples;
            std::printf("  %-22s %-6s %10.3f %10.3f %10d\n", qPrintable(query),
                        mode ? "fuzzy" : "plain", ms(percentile(samples, 0.5)),
                        ms(*std::max_element(samples.begin(), samples.end())), matches);
        }
    }
    for (int mode = 0; mode < 2; ++mode) {
        if (modeChoice != 2 && modeChoice != mode) continue;
        const auto &v = overall[mode];
        std::printf("  overall %-6s p50=%.3f ms p90=%.3f ms p95=%.3f ms max=%.3f ms (%lld prefixes)\n",
                    mode ? "fuzzy" : "plain", ms(percentile(v, 0.5)), ms(percentile(v, 0.9)),
                    ms(percentile(v, 0.95)), ms(*std::max_element(v.begin(), v.end())),
                    static_cast<long long>(v.size()));
    }
    return true;
}

bool runScale(const Records &original, int scale, const Search::CacheSignature &signature,
              const QString &cachePath, const QStringList &querySet, int repeats, int modeChoice,
              QFile *dump, bool incremental)
{
    std::printf("\nscale %d\n", scale);
    Records records = scaledRecords(original, scale);
    QElapsedTimer timer;
    timer.start();
    Search::SearchIndex index;
    index.build(records);
    phase("index build", timer.nsecsElapsed());

    timer.start();
    if (!Search::IndexCache::write(cachePath.toStdString(), signature, index.records())) return false;
    phase("cache write", timer.nsecsElapsed());
    std::printf("  cache size           %lld bytes\n", static_cast<long long>(QFileInfo(cachePath).size()));
    timer.start();
    auto loaded = Search::IndexCache::read(cachePath.toStdString());
    const qint64 readNs = timer.nsecsElapsed();
    if (loaded.ok && static_cast<int>(loaded.records.size()) == index.size()) {
        phase("cache read", readNs);
    } else {
        std::printf("  %-20s unavailable (reader rejected %lld records after %.3f ms)\n",
                    "cache read", static_cast<long long>(index.size()), ms(readNs));
    }
    loaded.records.clear();
    memory(index.records());
    return queries(index, querySet, repeats, modeChoice, dump, scale, incremental);
}

// A random letter-or-digit run of `text`, for `'word'` terms that can match
// whole words; `fallback` when the text has none.
QString randomWord(const QString &text, const QString &fallback, auto &pick)
{
    QStringList words;
    QString word;
    for (const QChar c : text) {
        if (c.isLetterOrNumber() || c.isMark()) {
            word += c;
        } else if (!word.isEmpty()) {
            words.append(word);
            word.clear();
        }
    }
    if (!word.isEmpty()) words.append(word);
    return words.isEmpty() ? fallback : words[pick(words.size())];
}

// A `'word'` term around `word`: negated or anchored outside the quotes, field
// prefix inside them.
QString randomBoundaryTerm(const QString &word, auto &pick)
{
    static const char *outer[] = {"", "", "", "!", "^"};
    static const char *field[] = {"", "", "", "artist:", "title:", "album:", "path:", "file:"};
    return QString::fromLatin1(outer[pick(std::size(outer))]) + QLatin1Char('\'')
        + QString::fromLatin1(field[pick(std::size(field))]) + word + QLatin1Char('\'')
        + (pick(8) == 0 ? QStringLiteral("$") : QString());
}

// Randomized check of the matcher's prefilter against the original matcher:
// membership agrees, the bound never undercuts the score, an exact bound is
// the score, and the masked scorer returns the original score.
int verifyBounds(const Records &records, int samples, quint64 seed)
{
    std::mt19937_64 rng(seed);
    const auto pick = [&](qsizetype n) {
        return std::uniform_int_distribution<qsizetype>(0, std::max<qsizetype>(0, n - 1))(rng);
    };
    const auto fieldOf = [&](const Search::SearchRecord &r) -> QString {
        switch (pick(6)) {
        case 0: return QString::fromStdString(r.normTitle);
        case 1: return QString::fromStdString(r.normArtist);
        case 2: return QString::fromStdString(r.normAlbumArtist);
        case 3: return QString::fromStdString(r.normAlbum);
        case 4: return QString::fromStdString(r.normFilename);
        default: return QString::fromStdString(r.normPath);
        }
    };
    const auto fragment = [&](const Search::SearchRecord &r) {
        const QStringList segments = fieldOf(r).split(QChar(Search::Fold::kSegmentSeparator));
        const QString text = segments[pick(segments.size())];
        if (text.isEmpty()) return QStringLiteral("a");
        const qsizetype start = pick(text.size());
        QString piece = text.mid(start, 1 + pick(8));
        if (pick(3) == 0 && piece.size() > 2) piece.remove(1 + pick(piece.size() - 2), 1);  // subsequence
        return piece.trimmed().isEmpty() ? QStringLiteral("e") : piece.trimmed();
    };
    static const char *prefixes[] = {"", "", "", "^", "'", "!", "artist:", "title:", "album:",
                                     "path:", "file:", "albumartist:"};
    long long checks = 0, failures = 0;
    for (int s = 0; s < samples; ++s) {
        const auto &rec = records[static_cast<std::size_t>(pick(static_cast<qsizetype>(records.size())))];
        const auto &other = records[static_cast<std::size_t>(pick(static_cast<qsizetype>(records.size())))];
        const auto term = [&](const Search::SearchRecord &from) {
            if (pick(5) == 0) {
                const QStringList segments = fieldOf(from).split(QChar(Search::Fold::kSegmentSeparator));
                return randomBoundaryTerm(randomWord(segments[pick(segments.size())], fragment(from), pick), pick);
            }
            return QString::fromLatin1(prefixes[pick(std::size(prefixes))]) + fragment(from)
                + (pick(8) == 0 ? QStringLiteral("$") : QString());
        };
        QString query = term(pick(10) < 7 ? rec : other);
        if (pick(4) == 0) query += QStringLiteral(" | ") + term(pick(2) ? rec : other);
        if (pick(4) == 0) query += QLatin1Char(' ') + fragment(pick(2) ? rec : other);
        const auto parsed = Search::SearchQuery::parse(query.toStdString());
        const auto masks = Search::recordNormMasks(rec);
        const auto termMasks = Search::termCharacterMasks(parsed);
        for (const bool fuzzy : {false, true}) {
            ++checks;
            const int truth = Search::matchSearchRecord(rec, parsed, fuzzy);
            bool exact = true;
            const int bound = Search::matchSearchRecordBound(rec, masks, parsed, termMasks, fuzzy, &exact);
            const char *why = nullptr;
            if ((bound == INT_MIN) != (truth == INT_MIN)) why = "membership";
            else if (truth != INT_MIN && bound < truth) why = "bound below score";
            else if (truth != INT_MIN && exact && bound != truth) why = "exact bound differs";
            else if (truth != INT_MIN
                     && Search::scoreSearchRecord(rec, masks, parsed, termMasks, fuzzy) != truth) why = "masked score";
            if (why) {
                if (++failures <= 20) {
                    std::printf("FAIL %s: query [%s] %s truth=%d bound=%d exact=%d title=[%s]\n", why,
                                qPrintable(query), fuzzy ? "fuzzy" : "plain", truth, bound, exact,
                                rec.title.c_str());
                }
            }
        }
    }
    std::printf("verify-bounds: %lld checks, %lld failures\n", checks, failures);
    return failures ? 1 : 0;
}


// Which side decided a record differently, and where: the first term whose
// one-term query the index and the reference answer differently, and the first
// field of that term where they differ, with the index route that field takes.
struct Divergence {
    QString kind;    // branch, side and field: the class this divergence counts under
    QString detail;
};

Divergence divergenceDetail(const Search::SearchRecord &rec, const Search::SearchQuery &query, bool fuzzy)
{
    const auto decide = [fuzzy](const Search::SearchRecord &record, const Search::SearchQuery &q) {
        Search::SearchIndex one;
        one.build({record});
        int total = 0;
        const auto results = one.match(q, fuzzy, {}, &total);
        const int indexScore = total && !results.empty() ? results.front().score : INT_MIN;
        return std::pair{indexScore, Search::matchSearchRecord(record, q, fuzzy)};
    };
    const auto side = [](int indexScore, int referenceScore) {
        if (indexScore == INT_MIN) return QStringLiteral("index-drops");
        if (referenceScore == INT_MIN) return QStringLiteral("index-adds");
        return QStringLiteral("index-scores");
    };
    struct Field { const char *name; std::string Search::SearchRecord::*norm; };
    static constexpr Field fields[] = {
        {"title", &Search::SearchRecord::normTitle}, {"artist", &Search::SearchRecord::normArtist},
        {"albumartist", &Search::SearchRecord::normAlbumArtist}, {"album", &Search::SearchRecord::normAlbum},
        {"filename", &Search::SearchRecord::normFilename}, {"path", &Search::SearchRecord::normPath}};
    for (const Search::Term &term : query.terms) {
        Search::SearchQuery single;
        single.terms = {term};
        const auto [indexScore, referenceScore] = decide(rec, single);
        if (indexScore == referenceScore) continue;
        const Field *differing = nullptr;
        int fieldIndex = indexScore, fieldReference = referenceScore;
        for (const Field &f : fields) {
            if ((rec.*f.norm).empty()) continue;
            Search::SearchRecord only;
            only.*f.norm = rec.*f.norm;
            std::tie(fieldIndex, fieldReference) = decide(only, single);
            if (fieldIndex == fieldReference) continue;
            differing = &f;
            break;
        }
        if (!differing) std::tie(fieldIndex, fieldReference) = std::pair{indexScore, referenceScore};
        const QString field = differing ? QString::fromLatin1(differing->name) : QStringLiteral("record");
        const QString branch = field == QStringLiteral("path") && Search::usesPathTree(term, fuzzy)
            ? QStringLiteral("path-tree")
            : term.prefixAnchor || term.suffixAnchor ? QStringLiteral("anchor")
            : Search::isFuzzyTerm(term, fuzzy) ? QStringLiteral("segment-subsequence")
            : term.wordBoundary ? QStringLiteral("word") : QStringLiteral("exact");
        const QString negated = term.negate ? QStringLiteral(" negated") : QString();
        return {QStringLiteral("%1%2 %3 %4").arg(branch, negated, side(fieldIndex, fieldReference), field),
                QStringLiteral("term [%1]%2 field %3 branch %4 %5 index=%6 reference=%7 norm [%8]")
                    .arg(QString::fromStdString(term.rawText), negated, field, branch, side(fieldIndex, fieldReference))
                    .arg(fieldIndex).arg(fieldReference)
                    .arg(differing ? QString::fromStdString(rec.*differing->norm) : QString())};
    }
    return {QStringLiteral("whole query"), QStringLiteral("only the full query differs")};
}

// End-to-end check of SearchIndex::match against the per-record matcher run
// over every record and fully sorted: same total, same top results in order.
// Every failure names the first record decided differently and why.
int verifyIndex(const Records &records, int samples, quint64 seed)
{
    Search::SearchIndex index;
    index.build(records);
    std::mt19937_64 rng(seed);
    const auto pick = [&](qsizetype n) {
        return std::uniform_int_distribution<qsizetype>(0, std::max<qsizetype>(0, n - 1))(rng);
    };
    static const char *prefixes[] = {"", "", "", "^", "'", "!", "!'", "!^", "artist:", "title:",
                                     "path:", "album:", "file:", "albumartist:"};
    const int workers = std::clamp(QThread::idealThreadCount() - 1, 1, 12);
    int failures = 0;
    int modeFailures[2] = {0, 0};
    int drops[2] = {0, 0};
    int gains[2] = {0, 0};
    int topDifferences[2] = {0, 0};
    QMap<QString, int> classes;
    int orQueries = 0;
    int wordQueries = 0;
    // One term from a random field of `rec`: a piece of it under a random
    // operator, or, one time in five, a `'word'` term around one of its words.
    const auto term = [&](const Search::SearchRecord &rec) {
        const std::string *fields[] = {&rec.normTitle, &rec.normArtist, &rec.normAlbum, &rec.normPath, &rec.normFilename};
        const QStringList segments = QString::fromStdString(*fields[pick(5)]).split(QChar(Search::Fold::kSegmentSeparator));
        const QString text = segments[pick(segments.size())];
        QString piece = text.mid(pick(std::max<qsizetype>(1, text.size())), 1 + pick(6)).trimmed();
        if (piece.isEmpty()) piece = QStringLiteral("a");
        if (pick(5) == 0) return randomBoundaryTerm(randomWord(text, piece, pick), pick);
        QString result = QString::fromLatin1(prefixes[pick(std::size(prefixes))]) + piece;
        if (pick(8) == 0) result += QLatin1Char('$');
        return result;
    };
    for (int s = 0; s < samples; ++s) {
        QString query = term(records[static_cast<std::size_t>(pick(static_cast<qsizetype>(records.size())))]);
        // One query in four ORs a term from another record, and one in eight
        // a second alternative.
        if (pick(4) == 0) {
            query += QStringLiteral(" | ") + term(records[static_cast<std::size_t>(pick(static_cast<qsizetype>(records.size())))]);
            if (pick(2) == 0) query += QStringLiteral(" | ") + term(records[static_cast<std::size_t>(pick(static_cast<qsizetype>(records.size())))]);
        }
        if (pick(5) == 0) query += QStringLiteral(" ") + QString(QChar(static_cast<char16_t>(u'a' + pick(26))));
        const auto parsed = Search::SearchQuery::parse(query.toStdString());
        orQueries += std::ranges::any_of(parsed.terms, &Search::Term::orWithPrevious);
        wordQueries += std::ranges::any_of(parsed.terms, &Search::Term::wordBoundary);
        for (const bool fuzzy : {false, true}) {
            std::vector<int> referenceScores(records.size());
            {
                std::vector<std::thread> threads;
                const std::size_t chunk = (records.size() + static_cast<std::size_t>(workers) - 1) / static_cast<std::size_t>(workers);
                for (int w = 0; w < workers; ++w) {
                    threads.emplace_back([&, w] {
                        const std::size_t hi = std::min(records.size(), static_cast<std::size_t>(w + 1) * chunk);
                        for (std::size_t i = static_cast<std::size_t>(w) * chunk; i < hi; ++i) {
                            referenceScores[i] = Search::matchSearchRecord(records[i], parsed, fuzzy);
                        }
                    });
                }
                for (std::thread &t : threads) t.join();
            }
            struct Hit { int score; int index; };
            std::vector<Hit> truth;
            for (std::size_t i = 0; i < records.size(); ++i) {
                if (referenceScores[i] != INT_MIN) {
                    truth.push_back({referenceScores[i], static_cast<int>(i)});
                }
            }
            std::sort(truth.begin(), truth.end(), [](const Hit &a, const Hit &b) {
                return a.score != b.score ? a.score > b.score : a.index < b.index;
            });
            int total = 0;
            std::vector<int> matching;
            const auto results = index.match(parsed, fuzzy, {}, &total, &matching);
            bool sameTop = results.size() == std::min<std::size_t>(truth.size(), Search::kMaxResults);
            std::size_t firstRank = static_cast<std::size_t>(-1);
            for (std::size_t r = 0; r < std::min(results.size(), truth.size()); ++r) {
                if (results[r].index != truth[r].index || results[r].score != truth[r].score) {
                    sameTop = false;
                    firstRank = r;
                    break;
                }
            }
            if (total == static_cast<int>(truth.size()) && sameTop) continue;
            ++failures;
            ++modeFailures[fuzzy];
            if (total < static_cast<int>(truth.size())) ++drops[fuzzy];
            else if (total > static_cast<int>(truth.size())) ++gains[fuzzy];
            if (!sameTop) ++topDifferences[fuzzy];
            // The first record whose membership differs, else the first shown
            // record the index scores differently, else the first record the
            // reference ranks into the list that the index left out.
            int record = -1;
            const QSet<int> indexed(matching.cbegin(), matching.cend());
            for (std::size_t i = 0; i < records.size() && record < 0; ++i) {
                if (indexed.contains(static_cast<int>(i)) != (referenceScores[i] != INT_MIN)) record = static_cast<int>(i);
            }
            for (std::size_t r = 0; r < results.size() && record < 0; ++r) {
                if (results[r].score != referenceScores[static_cast<std::size_t>(results[r].index)]) {
                    record = results[r].index;
                }
            }
            if (record < 0 && firstRank != static_cast<std::size_t>(-1)) {
                QSet<int> shown;
                for (const auto &result : results) shown.insert(result.index);
                for (std::size_t r = 0; r < std::min<std::size_t>(truth.size(), Search::kMaxResults) && record < 0; ++r) {
                    if (!shown.contains(truth[r].index)) record = truth[r].index;
                }
            }
            const Divergence divergence = record >= 0 ? divergenceDetail(records[static_cast<std::size_t>(record)], parsed, fuzzy)
                                                      : Divergence{QStringLiteral("top list length"), QString()};
            const QString kind = QStringLiteral("%1 %2").arg(fuzzy ? "fuzzy" : "plain", divergence.kind);
            ++classes[kind];
            std::printf("FAIL query [%s] %s: total index %d reference %zu; record %d: %s\n",
                        qPrintable(query), fuzzy ? "fuzzy" : "plain", total, truth.size(), record,
                        qPrintable(divergence.detail));
        }
    }
    std::printf("verify-index: seed %llu, %d queries x 2 modes, %d failures (plain %d, fuzzy %d)\n",
                static_cast<unsigned long long>(seed), samples, failures, modeFailures[0], modeFailures[1]);
    std::printf("query mix: %d with an OR group, %d with a 'word' term\n", orQueries, wordQueries);
    for (int mode = 0; mode < 2; ++mode) {
        std::printf("%s differences: %d total drops, %d gains, %d different top lists\n",
                    mode ? "fuzzy" : "plain", drops[mode], gains[mode], topDifferences[mode]);
    }
    for (auto it = classes.cbegin(); it != classes.cend(); ++it) {
        std::printf("class %s: %d\n", qPrintable(it.key()), it.value());
    }
    return failures ? 1 : 0;
}


// A deterministic library of mixed-script tags: plain and accented Latin,
// Japanese kana and kanji with romaji sort names, Chinese with polyphonic
// characters, and Hangul. Fifty tracks per artist, twelve per album.
int synthesizeLibrary(const QString &path, int trackCount)
{
    if (QFileInfo::exists(path)) {
        std::fprintf(stderr, "refusing to overwrite %s\n", qPrintable(path));
        return 2;
    }
    if (livePath(resolvedPath(QFileInfo(path).absolutePath()))) {
        std::fprintf(stderr, "refusing library inside the live muzaiten data directory\n");
        return 2;
    }
    static const char *latin[] = {"love", "night", "river", "golden", "electric", "silent", "midnight",
                                  "summer", "echo", "dream", "fire", "stone", "blue", "heart", "city",
                                  "light", "shadow", "wild", "glass", "ocean", "winter", "paper", "neon",
                                  "velvet", "garden", "machine", "signal", "horizon", "ghost", "sugar"};
    static const char *accented[] = {"café", "rós", "señor", "niño", "été", "mañana", "corazón", "über",
                                     "schön", "björk", "noël", "fête", "açaí", "déjà", "naïve", "crème",
                                     "façade", "garçon", "zoë", "øresund", "ångström", "łódź", "čaj",
                                     "žena", "šťastný", "smørrebrød"};
    static const char *kana[] = {"さくら", "ひかり", "うた", "そら", "ゆめ", "カタカナ", "トーキョー", "ラブ",
                                 "メロディー", "きゃりー", "ぱみゅぱみゅ", "ちょっと", "ティー",
                                 "ファンタジー", "しゃぼん", "っぽい"};
    static const char *kanji[][2] = {{"東京", "tokyo"}, {"大阪", "osaka"}, {"京都", "kyoto"},
                                     {"宇多田", "utada"}, {"夜", "yoru"}, {"桜", "sakura"},
                                     {"青春", "seishun"}, {"世界", "sekai"}, {"未来", "mirai"},
                                     {"恋", "koi"}, {"雨", "ame"}, {"花火", "hanabi"},
                                     {"星空", "hoshizora"}, {"月", "tsuki"}, {"君", "kimi"},
                                     {"心", "kokoro"}, {"風", "kaze"}};
    static const char *han[] = {"长城", "重庆", "音乐", "银行", "行走", "快乐", "长大", "还是", "了解",
                                "觉得", "和平", "传奇", "调皮", "数学", "周杰伦", "北京", "朝阳",
                                "都市", "会计", "乐队", "重来", "长春", "睡觉", "得到", "传说",
                                "调查", "便宜", "弹琴", "還有", "樂團", "長樂"};
    static const char *hangul[] = {"사랑", "하늘", "악단광칠", "이지은", "한국어", "보천보", "노래", "바다",
                                   "별", "꽃", "서울", "안녕", "우리", "시간", "마음", "눈물"};
    enum Script { Latin, Accented, Japanese, Chinese, Korean };

    std::mt19937_64 rng(20261019);
    const auto pick = [&rng](std::size_t n) {
        return static_cast<std::size_t>(std::uniform_int_distribution<std::size_t>(0, n - 1)(rng));
    };
    const auto capital = [](QString word) {
        if (!word.isEmpty()) word[0] = word[0].toUpper();
        return word;
    };
    struct Phrase { QString text; QString reading; };
    const auto phrase = [&](Script script, int words) {
        Phrase out;
        QStringList text;
        QStringList reading;
        bool hasReading = false;
        for (int w = 0; w < words; ++w) {
            switch (script) {
            case Latin:
                text << capital(QString::fromUtf8(latin[pick(std::size(latin))]));
                break;
            case Accented:
                text << capital(QString::fromUtf8(pick(2) ? accented[pick(std::size(accented))]
                                                           : latin[pick(std::size(latin))]));
                break;
            case Japanese:
                if (pick(2)) {
                    const auto &entry = kanji[pick(std::size(kanji))];
                    text << QString::fromUtf8(entry[0]);
                    reading << capital(QString::fromUtf8(entry[1]));
                    hasReading = true;
                } else {
                    const QString word = QString::fromUtf8(kana[pick(std::size(kana))]);
                    text << word;
                    reading << word;
                }
                break;
            case Chinese:
                text << QString::fromUtf8(han[pick(std::size(han))]);
                break;
            case Korean:
                text << QString::fromUtf8(hangul[pick(std::size(hangul))]);
                break;
            }
        }
        const QString joiner = script == Japanese || script == Chinese ? QString() : QStringLiteral(" ");
        out.text = text.join(joiner);
        if (hasReading && pick(3)) out.reading = reading.join(QStringLiteral(" "));
        return out;
    };

    Database db("bench-synthesize");
    if (!db.open(path.toStdString())) {
        std::fprintf(stderr, "database open failed: %s\n", db.lastError().c_str());
        return 1;
    }
    QElapsedTimer timer;
    timer.start();
    if (!db.beginTransaction()) return 1;
    constexpr int kTracksPerArtist = 50;
    constexpr int kTracksPerAlbum = 12;
    Phrase artist;
    Phrase album;
    Script script = Latin;
    for (int number = 0; number < trackCount; ++number) {
        if (number % kTracksPerArtist == 0) {
            static constexpr Script weights[] = {Latin, Latin, Latin, Latin, Latin, Latin, Latin,
                                                 Accented, Accented, Accented, Japanese, Japanese,
                                                 Japanese, Japanese, Chinese, Chinese, Chinese,
                                                 Korean, Korean, Korean};
            script = weights[pick(std::size(weights))];
            artist = phrase(script, 1 + static_cast<int>(pick(3)));
            if (script == Latin && pick(4) == 0) {
                artist.reading = artist.text + QStringLiteral(", The");
                artist.text = QStringLiteral("The ") + artist.text;
            }
        }
        if (number % kTracksPerAlbum == 0) album = phrase(script, 1 + static_cast<int>(pick(3)));
        Phrase title = phrase(script, 1 + static_cast<int>(pick(4)));
        if (pick(8) == 0) title.text += QStringLiteral(" (Live)");
        Track track;
        track.artistName = artist.text.toStdString();
        track.albumArtistName = artist.text.toStdString();
        track.albumTitle = album.text.toStdString();
        track.title = title.text.toStdString();
        track.artistSort = artist.reading.toStdString();
        track.albumArtistSort = artist.reading.toStdString();
        track.albumSort = album.reading.toStdString();
        track.titleSort = title.reading.toStdString();
        track.trackNumber = number % kTracksPerAlbum + 1;
        track.discNumber = 1;
        track.date = std::to_string(1960 + static_cast<int>(pick(66)));
        track.durationMs = 120'000 + static_cast<qint64>(pick(300'000));
        track.codec = "flac";
        track.sampleRateHz = 44'100;
        track.bitrateKbps = 900;
        track.channels = 2;
        track.fileSize = 30'000'000;
        track.fileMtime = 1'700'000'000 + number;
        track.parentDir = QStringLiteral("/synthetic/%1/%2 [%3]")
                              .arg(artist.text, album.text).arg(number / kTracksPerAlbum).toStdString();
        track.filename = QStringLiteral("%1 %2.flac")
                             .arg(track.trackNumber, 2, 10, QLatin1Char('0')).arg(title.text).toStdString();
        track.path = track.parentDir + '/' + track.filename;
        if (!db.upsertTrack(track)) {
            std::fprintf(stderr, "insert failed: %s\n", db.lastError().c_str());
            db.rollbackTransaction();
            return 1;
        }
    }
    if (!db.commitTransaction()) return 1;
    std::printf("synthesized %d tracks into %s in %.1f ms\n", trackCount, qPrintable(path),
                ms(timer.nsecsElapsed()));
    return 0;
}

// The bytes the on-disk cache would hold for these records, under a fixed
// signature so two builds of one library compare equal exactly when every
// serialized record field does.
QByteArray serializedIndexDigest(const std::vector<Search::SearchRecord> &records, const QString &scratch)
{
    Search::CacheSignature fixed;
    fixed.formatVersion = Search::IndexCache::kFormatVersion;
    fixed.foldVersion = Search::Fold::cacheSignature();
    fixed.schemaVersion = 1;
    fixed.databaseId = "bench";
    fixed.databasePath = "bench";
    fixed.contentRevision = 0;
    if (!Search::IndexCache::write(scratch.toStdString(), fixed, records)) return {};
    QFile file(scratch);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return hash.result().toHex();
}

// The worker's cold build without its event loop: stream 3,000-row batches
// from the cursor into the index. Then the parts of it measured alone: reading
// the rows, the production fold, and the primary fold against every segment.
int coldBuild(Database &db, const QString &librarySqlite, const QString &scratch, const QString &digestOut)
{
    QElapsedTimer timer;
    timer.start();
    Search::SearchIndex index;
    const auto cursor = db.beginTrackSearchStream();
    std::vector<Search::SearchRecord> batch;
    qint64 firstBatchNs = -1;
    qint64 cursorNs = 0;
    QElapsedTimer step;
    for (bool more = true; more;) {
        step.start();
        more = cursor->nextBatch(3000, batch);
        cursorNs += step.nsecsElapsed();
        if (!cursor->lastError().empty()) {
            std::fprintf(stderr, "cursor failed: %s\n", cursor->lastError().c_str());
            return 1;
        }
        if (batch.empty()) continue;
        index.append(std::move(batch));
        if (firstBatchNs < 0) firstBatchNs = timer.nsecsElapsed();
    }
    const qint64 streamNs = timer.nsecsElapsed();
    std::printf("cold build: %lld records, %d threads available\n",
                static_cast<long long>(index.size()), QThread::idealThreadCount());
    phase("stream build", streamNs);
    phase("first batch", firstBatchNs);
    phase("cursor batches", cursorNs);
    phase("index appends", streamNs - cursorNs);
    std::printf("  peak RSS             %lld KiB\n", static_cast<long long>(peakResidentKiB()));

    const QByteArray digest = serializedIndexDigest(index.records(), scratch);
    if (digest.isEmpty()) return 1;
    std::printf("  index digest         %s\n", digest.constData());
    if (!digestOut.isEmpty()) {
        QFile out(digestOut);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 2;
        out.write(digest + '\n');
    }

    std::vector<Search::SearchRecord> raw;
    {
        auto rawDb = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(librarySqlite));
        if (!rawDb) return 1;
        timer.start();
        auto query = rawDb->prepare(
            "SELECT path, filename, title, artist_name, album_artist_name, album_title, "
            "title_sort, artist_sort, album_artist_sort, album_sort FROM tracks "
            "WHERE missing = 0 AND metadata_scanned = 1");
        if (!query) return 1;
        while (true) {
            auto row = query->step();
            if (!row) return 1;
            if (!*row) break;
            Search::SearchRecord r;
            r.path = SqlUtil::columnString(*query, 0);
            r.filename = SqlUtil::columnString(*query, 1);
            r.title = SqlUtil::columnString(*query, 2);
            r.artistName = SqlUtil::columnString(*query, 3);
            r.albumArtistName = SqlUtil::columnString(*query, 4);
            r.albumTitle = SqlUtil::columnString(*query, 5);
            r.titleSort = SqlUtil::columnString(*query, 6);
            r.artistSort = SqlUtil::columnString(*query, 7);
            r.albumArtistSort = SqlUtil::columnString(*query, 8);
            r.albumSort = SqlUtil::columnString(*query, 9);
            raw.push_back(std::move(r));
        }
        phase("read rows", timer.nsecsElapsed());
    }

    timer.start();
    {
        Search::StringInternPool pool;
        for (const auto &record : raw) {
            auto copy = record;
            Search::foldRecordNorms(copy, &pool);
        }
    }
    const qint64 foldNs = timer.nsecsElapsed();
    phase("fold records", foldNs);
    std::printf("  fold share           %.1f%% of the stream build\n",
                100.0 * static_cast<double>(foldNs) / static_cast<double>(streamNs));

    const auto fields = [](const Search::SearchRecord &r) {
        return std::array<const std::string *, 10>{&r.title, &r.artistName, &r.albumArtistName, &r.albumTitle,
                                                   &r.filename, &r.path, &r.titleSort, &r.artistSort,
                                                   &r.albumArtistSort, &r.albumSort};
    };
    std::size_t sink = 0;
    timer.start();
    for (const auto &record : raw) {
        for (const std::string *field : fields(record)) {
            if (!field->empty()) sink += Search::Fold::foldText(*field).size();
        }
    }
    const qint64 primaryNs = timer.nsecsElapsed();
    timer.start();
    for (const auto &record : raw) {
        for (const std::string *field : fields(record)) {
            if (!field->empty()) sink += Search::Fold::foldSegments(*field).size();
        }
    }
    const qint64 segmentsNs = timer.nsecsElapsed();
    phase("primary folds", primaryNs);
    phase("all segments", segmentsNs);
    std::printf("  alternates           %.1f%% of all segments (checksum %lld)\n",
                100.0 * static_cast<double>(segmentsNs - primaryNs) / static_cast<double>(segmentsNs),
                static_cast<long long>(sink));
    return 0;
}

// Drives a SearchWorker on its own thread: a cold build with no cache, the
// cache write, one edited track, then the background refresh that edit
// starts while the stale cache serves queries.
int refreshProbe(const QString &librarySqlite, const QString &cacheDir)
{
    qputenv("MUZAITEN_CACHE_DIR", cacheDir.toUtf8());
    muzaiten::native::EventLoop loop;
    auto worker = std::make_unique<Search::SearchWorker>(
        StoreFixtureFile::at(librarySqlite), Search::SearchWorker::CacheWriter{},
        std::shared_ptr<const muzaiten::domain::CorePath>{}, &loop);
    QElapsedTimer clock;
    std::atomic<qint64> firstGrew{-1}, loaded{-1}, refreshing{-1}, refreshed{-1}, written{-1};
    std::atomic<int> count{0};
    std::atomic<bool> published{false};
    std::atomic<bool> failed{false};
    auto c1 = worker->indexGrew.connectScoped([&](int) {
        qint64 unset = -1;
        firstGrew.compare_exchange_strong(unset, clock.nsecsElapsed());
    });
    auto c2 = worker->indexLoaded.connectScoped([&](int n) {
        loaded.store(clock.nsecsElapsed());
        count.store(n);
    });
    auto c3 = worker->indexRefreshing.connectScoped([&] {
        refreshing.store(clock.nsecsElapsed());
    });
    auto c4 = worker->indexRefreshed.connectScoped([&](int n) {
        refreshed.store(clock.nsecsElapsed());
        count.store(n);
    });
    auto c5 = worker->cacheWriteFinished.connectScoped([&](bool ok) {
        published.store(ok);
        written.store(clock.nsecsElapsed());
    });
    auto c6 = worker->indexError.connectScoped([&](const std::string &error) {
        std::fprintf(stderr, "index error: %s\n", error.c_str());
        failed.store(true);
    });
    std::jthread thread([&]() {
        loop.run();
        worker.reset();
    });
    auto stopThread = [&]() {
        loop.post([&]() {
            if (worker) worker->clearIndex();
            worker.reset();
            loop.quit();
        });
        if (thread.joinable()) thread.join();
    };
    const auto waitFor = [&](const std::atomic<qint64> &mark) {
        while (mark.load() < 0 && !failed.load()) QThread::msleep(1);
        return !failed.load();
    };

    clock.start();
    worker->post([w = worker.get()] { w->buildIndex(); });
    if (!waitFor(loaded) || !waitFor(written) || !published.load()) {
        stopThread();
        return 1;
    }
    std::printf("cold build through the worker: %d records\n", count.load());
    phase("first results", firstGrew.load());
    phase("index loaded", loaded.load());
    phase("cache written", written.load());

    {
        auto editDb = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(librarySqlite));
        if (!editDb) {
            stopThread();
            return 1;
        }
        if (!editDb->exec("UPDATE tracks SET title = title || ' (edit)' "
                          "WHERE id = (SELECT MIN(id) FROM tracks)")) {
            stopThread();
            return 1;
        }
    }

    loaded.store(-1);
    written.store(-1);
    published.store(false);
    clock.start();
    worker->post([w = worker.get()] { w->buildIndex(); });
    if (!waitFor(loaded) || !waitFor(refreshing) || !waitFor(refreshed) || !waitFor(written)) {
        stopThread();
        return 1;
    }
    std::printf("one edited track, stale cache served: %d records\n", count.load());
    phase("stale index loaded", loaded.load());
    phase("refresh swapped", refreshed.load());
    phase("refresh build", refreshed.load() - refreshing.load());
    phase("cache rewritten", written.load());

    stopThread();
    return published.load() ? 0 : 1;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc == 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--append-capacity")) {
        return appendCapacityBenchmark();
    }
    if (argc == 4 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--append-capacity-worker")) {
        bool ok = false;
        const int records = QString::fromLocal8Bit(argv[3]).toInt(&ok);
        if (!ok) return 2;
        return appendCapacityWorker(QString::fromLocal8Bit(argv[2]), records);
    }
    if (argc == 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--help")) {
        std::printf("usage: bench_search --library PATH [--scale N] [--queries FILE] [--repeat R]\n"
                    "       bench_search --library PATH --cold-build [--digest-out FILE]\n"
                    "       bench_search --library PATH --refresh\n"
                    "       bench_search --library PATH --verify-bounds N [--seed S]\n"
                    "       bench_search --library PATH --verify-index N [--seed S]\n"
                    "       bench_search --synthesize PATH --tracks N\n"
                    "       bench_search --append-capacity\n");
        return 0;
    }
    QString library;
    QString queriesFile;
    int scale = 1;
    int repeats = 5;
    int modeChoice = 2;
    int verifySamples = 0;
    int verifyIndexSamples = 0;
    quint64 seed = 0;
    bool seedGiven = false;
    QString dumpPath;
    QString digestOut;
    QString synthesizePath;
    int synthesizeTracks = 0;
    bool incremental = false;
    bool coldBuildMode = false;
    bool refreshMode = false;
    if (argc == 4 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--compare")) {
        QFile before(QString::fromLocal8Bit(argv[2])), after(QString::fromLocal8Bit(argv[3]));
        if (!before.open(QIODevice::ReadOnly) || !after.open(QIODevice::ReadOnly)) return 2;
        int line = 1;
        while (!before.atEnd() && !after.atEnd()) {
            if (before.readLine() != after.readLine()) { std::fprintf(stderr, "dump differs at line %d\n", line); return 1; }
            ++line;
        }
        if (!before.atEnd() || !after.atEnd()) { std::fprintf(stderr, "dump length differs at line %d\n", line); return 1; }
        std::printf("dumps equal (%d rows)\n", line - 1);
        return 0;
    }
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QStringLiteral("--incremental")) { incremental = true; continue; }
        if (arg == QStringLiteral("--cold-build")) { coldBuildMode = true; continue; }
        if (arg == QStringLiteral("--refresh")) { refreshMode = true; continue; }
        if ((arg == QStringLiteral("--digest-out") || arg == QStringLiteral("--synthesize")) && i + 1 < argc) {
            (arg == QStringLiteral("--digest-out") ? digestOut : synthesizePath) = QString::fromLocal8Bit(argv[++i]);
            continue;
        }
        if (arg == QStringLiteral("--seed") && i + 1 < argc) {
            bool ok = false;
            seed = QString::fromLocal8Bit(argv[++i]).toULongLong(&ok);
            if (!ok) return 2;
            seedGiven = true;
            continue;
        }
        if (arg == QStringLiteral("--tracks") && i + 1 < argc) {
            bool ok = false;
            synthesizeTracks = QString::fromLocal8Bit(argv[++i]).toInt(&ok);
            if (!ok || synthesizeTracks < 1) return 2;
            continue;
        }
        if ((arg == QStringLiteral("--library") || arg == QStringLiteral("--scale")
             || arg == QStringLiteral("--queries") || arg == QStringLiteral("--repeat")
             || arg == QStringLiteral("--dump") || arg == QStringLiteral("--mode")
             || arg == QStringLiteral("--verify-bounds") || arg == QStringLiteral("--verify-index")) && i + 1 < argc) {
            const QString value = QString::fromLocal8Bit(argv[++i]);
            if (arg == QStringLiteral("--library")) library = value;
            else if (arg == QStringLiteral("--queries")) queriesFile = value;
            else if (arg == QStringLiteral("--dump")) dumpPath = value;
            else if (arg == QStringLiteral("--mode")) {
                if (value == QStringLiteral("plain")) modeChoice = 0;
                else if (value == QStringLiteral("fuzzy")) modeChoice = 1;
                else if (value == QStringLiteral("both")) modeChoice = 2;
                else return 2;
            }
            else {
                bool ok = false;
                const int number = value.toInt(&ok);
                if (!ok || number < 1 || (arg == QStringLiteral("--scale") && number > 100)) {
                    std::fprintf(stderr, "invalid %s: %s\n", qPrintable(arg), qPrintable(value));
                    return 2;
                }
                if (arg == QStringLiteral("--scale")) scale = number;
                else if (arg == QStringLiteral("--verify-bounds")) verifySamples = number;
                else if (arg == QStringLiteral("--verify-index")) verifyIndexSamples = number;
                else repeats = number;
            }
        } else {
            std::fprintf(stderr, "usage: bench_search --help\n");
            return 2;
        }
    }
    if (!synthesizePath.isEmpty()) {
        if (synthesizeTracks < 1) return 2;
        return synthesizeLibrary(synthesizePath, synthesizeTracks);
    }
    if (library.isEmpty() || !QFileInfo::exists(library)) {
        std::fprintf(stderr, "--library must name an existing database copy\n");
        return 2;
    }
    library = resolvedPath(library);
    if (livePath(library)) {
        std::fprintf(stderr, "refusing library inside the live muzaiten data directory: %s\n", qPrintable(library));
        return 2;
    }
    QStringList querySet = defaultQueries();
    if (!queriesFile.isEmpty()) {
        QFile file(queriesFile);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            std::fprintf(stderr, "cannot read queries file: %s\n", qPrintable(queriesFile));
            return 2;
        }
        querySet.clear();
        QTextStream stream(&file);
        while (!stream.atEnd()) {
            const QString line = stream.readLine();
            if (!line.isEmpty()) querySet.append(line);
        }
        if (querySet.isEmpty()) return 2;
    }
    if (!QDir().mkpath(QStringLiteral("agent-state"))) {
        std::fprintf(stderr, "cannot create private state directory\n");
        return 2;
    }
    QTemporaryDir temporary(QDir::currentPath() + QStringLiteral("/agent-state/bench-search-XXXXXX"));
    if (!temporary.isValid()) {
        std::fprintf(stderr, "cannot create private temporary directory\n");
        return 2;
    }
    const QString privateLibrary = temporary.filePath(QStringLiteral("library.sqlite"));
    if (!QFile::copy(library, privateLibrary)) {
        std::fprintf(stderr, "cannot copy library into private temporary directory\n");
        return 2;
    }
    std::printf("source: %s\nDatabase::open enables WAL and migrations; opening a private copy: %s\n",
                qPrintable(library), qPrintable(privateLibrary));
    Database db("bench-search");
    if (!db.open(privateLibrary.toStdString())) {
        std::fprintf(stderr, "database open failed: %s\n", db.lastError().c_str());
        return 1;
    }
    if (coldBuildMode) {
        return coldBuild(db, privateLibrary, temporary.filePath(QStringLiteral("digest.cache")), digestOut);
    }
    if (refreshMode) return refreshProbe(privateLibrary, temporary.filePath(QStringLiteral("cache")));
    QElapsedTimer timer;
    timer.start();
    const Records records = db.allTracksForSearch();
    std::printf("phases (QElapsedTimer nanoseconds, shown in milliseconds)\n");
    phase("load and fold", timer.nsecsElapsed());
    if (verifySamples) return verifyBounds(records, verifySamples, seedGiven ? seed : 20260927);
    if (verifyIndexSamples) return verifyIndex(records, verifyIndexSamples, seedGiven ? seed : 7);
    foldAgain(records);
    const auto signature = Search::IndexCache::currentSignature(db);
    if (!signature.valid()) return 1;
    QFile dump(dumpPath);
    if (!dumpPath.isEmpty() && !dump.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 2;
    QFile *dumpOutput = dumpPath.isEmpty() ? nullptr : &dump;
    if (!runScale(records, 1, signature, temporary.filePath(QStringLiteral("search.cache")), querySet, repeats, modeChoice, dumpOutput, incremental)) {
        std::fprintf(stderr, "cache write/read failed at scale 1\n");
        return 1;
    }
    if (scale > 1 && !runScale(records, scale, signature, temporary.filePath(QStringLiteral("search.cache")), querySet, repeats, modeChoice, dumpOutput, incremental)) {
        std::fprintf(stderr, "cache write/read failed at scale %d\n", scale);
        return 1;
    }
    return 0;
}
