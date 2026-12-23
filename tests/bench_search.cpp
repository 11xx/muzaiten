// Offline search probes. Built by default, deliberately absent from CTest.
// Usage: bench_search --library PATH [--scale N] [--queries FILE] [--repeat R]
//        bench_search --library PATH --cold-build [--digest-out FILE]
//        bench_search --library PATH --refresh
//        bench_search --library PATH --verify-bounds N [--seed S]
//        bench_search --library PATH --verify-index N [--seed S]
//        bench_search --synthesize PATH --tracks N
//        bench_search --append-capacity

#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "db/Database.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "search/IndexCache.h"
#include "search/SearchIndex.h"
#include "search/SearchMatcher.h"
#include "search/SearchWorker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#endif

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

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

namespace native = muzaiten::native;
using native::Json;
using Records = std::vector<Search::SearchRecord>;
using Clock = std::chrono::steady_clock;

std::int64_t elapsedNs(Clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

double ms(std::int64_t ns) { return static_cast<double>(ns) / 1'000'000.0; }

std::int64_t percentile(std::vector<std::int64_t> values, double fraction)
{
    std::sort(values.begin(), values.end());
    return values[static_cast<std::size_t>(static_cast<double>(values.size() - 1) * fraction)];
}

void phase(const char *name, std::int64_t ns)
{
    std::printf("  %-20s %12.3f ms\n", name, ms(ns));
}

constexpr int kAppendCapacityBaseRecords = 29'921;
constexpr int kAppendCapacityScale = 10;
constexpr int kAppendCapacityBatchSize = 3'000;
constexpr int kAppendCapacityRepeats = 3;

using IndexSnapshot = Search::SearchIndexBenchmarkAccess::Snapshot;

struct GrowthObservations {
    std::uint64_t capacityGrowths = 0;
    std::uint64_t storageMoves = 0;
};

void observeGrowth(GrowthObservations &observations, std::size_t oldCapacity,
                   const void *oldData, std::size_t newCapacity, const void *newData,
                   bool skipAdoptedStorage)
{
    if (newCapacity > oldCapacity && !(skipAdoptedStorage && oldCapacity == 0)) {
        ++observations.capacityGrowths;
    }
    if (oldCapacity > 0 && oldData != newData) ++observations.storageMoves;
}

std::string padInt(int value, int width)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%0*d", width, value);
    return std::string(buf);
}

Records syntheticSearchRecords(int first, int count, Search::StringInternPool &normPool)
{
    Records records;
    records.reserve(static_cast<std::size_t>(count));
    for (int offset = 0; offset < count; ++offset) {
        const int number = first + offset;
        const std::string id = padInt(number, 6);
        const std::string artistNumber = padInt(number % 128, 3);
        const std::string albumNumber = padInt(number / 12, 5);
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

void appendHashedString(std::string &buf, std::string_view value)
{
    buf.append(value);
    buf.push_back('\0');
}

std::string recordOrderDigest(const Search::SearchIndex &index)
{
    std::string buf;
    for (const Search::SearchRecord &record : index.records()) {
        appendHashedString(buf, record.title);
        appendHashedString(buf, record.path);
        appendHashedString(buf, record.normTitle);
        appendHashedString(buf, record.normPath);
    }
    return nt::sha256Hex(buf);
}

std::string queryDigest(const Search::SearchIndex &index)
{
    static const std::array<std::string_view, 4> queryTexts = {
        "title:track 000042",
        "artist:artist 042",
        "path:album 00012",
        "track 009920",
    };
    std::string buf;
    for (std::string_view text : queryTexts) {
        for (const bool fuzzy : {false, true}) {
            const Search::SearchQuery query = Search::SearchQuery::parse(std::string(text));
            int total = 0;
            std::vector<int> matchingIndices;
            const auto results = index.match(query, fuzzy, {}, &total, &matchingIndices);
            appendHashedString(buf, text);
            buf.append(fuzzy ? "fuzzy" : "plain");
            buf.push_back('\0');
            buf.append(std::to_string(total));
            buf.push_back('\0');
            for (int matchIndex : matchingIndices) {
                buf.append(std::to_string(matchIndex));
                buf.push_back('\0');
            }
            for (const Search::ScoredResult &result : results) {
                buf.append(std::to_string(result.index));
                buf.push_back(':');
                buf.append(std::to_string(result.score));
                buf.push_back('\0');
            }
        }
    }
    return nt::sha256Hex(buf);
}

std::int64_t peakResidentKiB()
{
#ifdef __linux__
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) return static_cast<std::int64_t>(usage.ru_maxrss);
#endif
    return -1;
}

std::string selfExecutablePath()
{
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string{} : self.string();
}

int appendCapacityWorker(std::string_view method, int recordCount)
{
    if ((method != "build" && method != "append")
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
    std::int64_t totalElapsedNs = 0;
    int batches = 0;

    if (method == "build") {
        Records records = syntheticSearchRecords(0, recordCount, normPool);
        const auto start = Clock::now();
        index.build(std::move(records));
        totalElapsedNs = elapsedNs(start);
        const IndexSnapshot after = Search::SearchIndexBenchmarkAccess::snapshot(index);
        observeGrowth(maskGrowth, empty.maskCapacity, empty.maskData,
                      after.maskCapacity, after.maskData, false);
    } else {
        for (int first = 0; first < recordCount; first += kAppendCapacityBatchSize) {
            const int count = std::min(kAppendCapacityBatchSize, recordCount - first);
            Records batch = syntheticSearchRecords(first, count, normPool);
            const IndexSnapshot before = Search::SearchIndexBenchmarkAccess::snapshot(index);
            const auto start = Clock::now();
            index.append(std::move(batch));
            totalElapsedNs += elapsedNs(start);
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
    const std::uint64_t expectedGeneration = method == "build"
        ? 1 : static_cast<std::uint64_t>(expectedBatches);
    const std::string recordDigest = recordOrderDigest(index);
    const std::string queriesHash = queryDigest(index);
    int cancelledTotal = -1;
    std::vector<int> cancelledIndices{1};
    const auto cancelledResults = index.match(Search::SearchQuery::parse("track"), false,
                                              {}, &cancelledTotal, &cancelledIndices, nullptr,
                                              [] { return true; });
    const bool cancellationPreserved = cancelledResults.empty() && cancelledTotal == 0
        && cancelledIndices.empty();
    const IndexSnapshot finalSnap = Search::SearchIndexBenchmarkAccess::snapshot(index);

    Json result = Json::object({
        {"method", std::string(method)},
        {"records", recordCount},
        {"batches", method == "build" ? expectedBatches : batches},
        {"elapsed_ns", static_cast<double>(totalElapsedNs)},
        {"peak_rss_kib", static_cast<double>(peakResidentKiB())},
        {"record_capacity", static_cast<double>(finalSnap.recordCapacity)},
        {"record_growths", static_cast<double>(recordGrowth.capacityGrowths)},
        {"record_storage_moves", static_cast<double>(recordGrowth.storageMoves)},
        {"mask_capacity", static_cast<double>(finalSnap.maskCapacity)},
        {"mask_growths", static_cast<double>(maskGrowth.capacityGrowths)},
        {"mask_storage_moves", static_cast<double>(maskGrowth.storageMoves)},
        {"path_segment_capacity", static_cast<double>(finalSnap.pathSegmentCapacity)},
        {"path_offset_capacity", static_cast<double>(finalSnap.pathOffsetCapacity)},
        {"folder_capacity", static_cast<double>(finalSnap.folderCapacity)},
        {"generation", static_cast<double>(index.generation())},
        {"generation_expected", static_cast<double>(expectedGeneration)},
        {"record_order_sha256", recordDigest},
        {"query_results_sha256", queriesHash},
        {"cancellation_preserved", cancellationPreserved},
    });
    const std::string output = native::dumpJson(result, -1);
    std::fwrite(output.data(), 1, output.size(), stdout);
    std::fputc('\n', stdout);

    return index.size() == recordCount && index.generation() == expectedGeneration
            && cancellationPreserved ? 0 : 1;
}

bool runAppendCapacityWorker(std::string_view method, int recordCount, Json *result)
{
    nt::ProcessSpec spec;
    spec.executable = selfExecutablePath();
    spec.args = {"--append-capacity-worker", std::string(method), std::to_string(recordCount)};
    const auto procRes = nt::runProcess(spec, 600'000);
    if (!procRes.ok()) return false;
    auto parsed = native::parseJsonObject(native::trim(procRes.stdoutData));
    if (!parsed) return false;
    *result = std::move(*parsed);
    return true;
}

bool sameStructuralResult(const Json &left, const Json &right)
{
    static const std::array<std::string_view, 15> keys = {
        "records", "batches",
        "record_capacity", "record_growths",
        "record_storage_moves", "mask_capacity",
        "mask_growths", "mask_storage_moves",
        "path_segment_capacity", "path_offset_capacity",
        "folder_capacity", "generation",
        "generation_expected", "record_order_sha256",
        "query_results_sha256",
    };
    for (std::string_view key : keys) {
        if (native::getValue(left, key) != native::getValue(right, key)) return false;
    }
    return native::getValue(left, "cancellation_preserved") == native::getValue(right, "cancellation_preserved");
}

int appendCapacityBenchmark()
{
    std::printf("SearchIndex append capacity benchmark (synthetic data; 3,000-record batches)\n");
    std::printf("Fixture: %d records at 1x and %d at 10x; each method runs in a separate process\n",
                kAppendCapacityBaseRecords, kAppendCapacityBaseRecords * kAppendCapacityScale);
    std::printf("Elapsed time covers index build or append calls; peak RSS is the process high-water mark\n");

    for (int scale : {1, kAppendCapacityScale}) {
        const int recordCount = kAppendCapacityBaseRecords * scale;
        Json representative[2];
        std::vector<std::int64_t> elapsed[2];
        std::vector<std::int64_t> peakRss[2];
        bool initialized[2] = {false, false};
        for (int repeat = 0; repeat < kAppendCapacityRepeats; ++repeat) {
            for (int methodIndex = 0; methodIndex < 2; ++methodIndex) {
                const std::string_view method = methodIndex == 0 ? "build" : "append";
                Json result;
                if (!runAppendCapacityWorker(method, recordCount, &result)) {
                    std::fprintf(stderr, "append-capacity worker failed for %s at scale %dx\n",
                                 method.data(), scale);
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
                elapsed[methodIndex].push_back(static_cast<std::int64_t>(native::getDouble(result, "elapsed_ns")));
                peakRss[methodIndex].push_back(static_cast<std::int64_t>(native::getDouble(result, "peak_rss_kib")));
            }
        }

        if (native::getString(representative[0], "record_order_sha256")
                != native::getString(representative[1], "record_order_sha256")
            || native::getString(representative[0], "query_results_sha256")
                != native::getString(representative[1], "query_results_sha256")) {
            std::fprintf(stderr, "build and append produced different records or query results at scale %dx\n", scale);
            return 1;
        }

        std::printf("\n%d records (%dx)\n", recordCount, scale);
        for (int methodIndex = 0; methodIndex < 2; ++methodIndex) {
            const Json &result = representative[methodIndex];
            std::printf("  %-6s median=%.3f ms peak_rss=%lld KiB generation=%lld/%lld\n",
                        methodIndex == 0 ? "build" : "append",
                        ms(percentile(elapsed[methodIndex], 0.5)),
                        static_cast<long long>(*std::max_element(peakRss[methodIndex].begin(), peakRss[methodIndex].end())),
                        static_cast<long long>(native::getDouble(result, "generation")),
                        static_cast<long long>(native::getDouble(result, "generation_expected")));
            std::printf("         records cap=%lld growths=%lld storage_moves=%lld; masks cap=%lld growths=%lld storage_moves=%lld\n",
                        static_cast<long long>(native::getDouble(result, "record_capacity")),
                        static_cast<long long>(native::getDouble(result, "record_growths")),
                        static_cast<long long>(native::getDouble(result, "record_storage_moves")),
                        static_cast<long long>(native::getDouble(result, "mask_capacity")),
                        static_cast<long long>(native::getDouble(result, "mask_growths")),
                        static_cast<long long>(native::getDouble(result, "mask_storage_moves")));
            std::printf("         path segments cap=%lld offsets cap=%lld folders cap=%lld cancellation=%s\n",
                        static_cast<long long>(native::getDouble(result, "path_segment_capacity")),
                        static_cast<long long>(native::getDouble(result, "path_offset_capacity")),
                        static_cast<long long>(native::getDouble(result, "folder_capacity")),
                        native::getBool(result, "cancellation_preserved") ? "ok" : "failed");
        }
        std::printf("  record-order SHA-256: %s\n",
                    native::getString(representative[0], "record_order_sha256").c_str());
        std::printf("  query-results SHA-256: %s\n",
                    native::getString(representative[0], "query_results_sha256").c_str());
    }
    return 0;
}

std::string resolvedPath(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto canonical = std::filesystem::canonical(path, ec);
    if (!ec) return canonical.string();
    const auto abs = std::filesystem::absolute(path, ec);
    return ec ? path.string() : abs.lexically_normal().string();
}

bool livePath(const std::string &path)
{
    const char *xdg = std::getenv("XDG_DATA_HOME");
    const char *home = std::getenv("HOME");
    const std::string dataHome = (xdg != nullptr && xdg[0] != '\0')
        ? std::string(xdg)
        : (home != nullptr ? std::string(home) + "/.local/share" : std::string("/.local/share"));
    const std::string root = resolvedPath(std::filesystem::path(dataHome) / "muzaiten");
    return path == root || native::startsWith(path, root + "/");
}

std::vector<std::string> defaultQueries()
{
    return {"the", "love", "beatles", "pink floyd", "artist:radiohead",
            "周杰伦", "jielun", "zhoujielun", "东京", "toukyou", "악단",
            "ak dan", "café", "sigur ros", "mozart piano", "love !live"};
}

std::vector<std::string> prefixes(std::string_view query)
{
    std::vector<std::string> result;
    std::size_t off = 0;
    while (off < query.size()) {
        char32_t cp = 0;
        const std::size_t n = native::decodeUtf8(query, off, cp);
        if (n == 0) break;
        off += n;
        result.emplace_back(query.substr(0, off));
    }
    return result;
}

void foldAgain(const Records &records)
{
    const auto start = Clock::now();
    Search::StringInternPool pool;
    for (const auto &record : records) {
        auto copy = record;
        Search::foldRecordNorms(copy, &pool);
    }
    phase("re-fold display fields", elapsedNs(start));
}

Records scaledRecords(const Records &original, int scale)
{
    Records records;
    records.reserve(original.size() * static_cast<std::size_t>(scale));
    for (const auto &record : original) records.push_back(record);
    const auto start = Clock::now();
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
    if (scale > 1) phase("scale and fold", elapsedNs(start));
    return records;
}

void memory(const Records &records)
{
    const auto start = Clock::now();
    std::uint64_t bytes = 0;
    std::uint64_t units = 0;
    for (const auto &r : records) {
        for (const std::string *s : {&r.normTitle, &r.normArtist, &r.normAlbumArtist,
                                     &r.normAlbum, &r.normFilename, &r.normPath}) {
            units += s->size();
            bytes += static_cast<std::uint64_t>(s->size());
        }
    }
    phase("memory census", elapsedNs(start));
    std::printf("  records=%lld norm bytes=%llu average norm length=%.2f UTF-8 bytes\n",
                static_cast<long long>(records.size()), static_cast<unsigned long long>(bytes),
                records.empty() ? 0.0 : static_cast<double>(units) / static_cast<double>(records.size() * 6));
}

bool queries(const Search::SearchIndex &index, const std::vector<std::string> &querySet, int repeats,
             int modeChoice, std::ofstream *dump, int scale, bool incremental)
{
    std::vector<std::int64_t> overall[2];
    std::printf("  %-22s %-6s %10s %10s %10s\n", "query", "mode", "p50 ms", "max ms", "matches");
    for (const std::string &query : querySet) {
        const auto parts = prefixes(query);
        for (int mode = 0; mode < 2; ++mode) {
            if (modeChoice != 2 && modeChoice != mode) continue;
            Search::SearchQuery previousQuery;
            std::vector<int> previousMatches;
            std::vector<std::int64_t> samples;
            int matches = 0;
            for (const std::string &prefix : parts) {
                const auto parsed = Search::SearchQuery::parse(prefix);
                const bool narrow = incremental && Search::narrows(previousQuery, parsed);
                std::vector<int> nextMatches;
                std::vector<std::int64_t> repeatsNs;
                for (int rep = 0; rep < repeats; ++rep) {
                    const auto start = Clock::now();
                    const auto results = index.match(parsed, mode == 1, {}, &matches,
                                                     incremental ? &nextMatches : nullptr,
                                                     narrow ? &previousMatches : nullptr);
                    repeatsNs.push_back(elapsedNs(start));
                    if (dump != nullptr && rep == 0) {
                        Json top = Json::array();
                        for (const auto &result : results) {
                            top.push_back(Json::array({result.index, result.score}));
                        }
                        Json row = Json::object({
                            {"query", query},
                            {"prefix", prefix},
                            {"mode", mode ? "fuzzy" : "plain"},
                            {"scale", scale},
                            {"matches", matches},
                            {"top", std::move(top)},
                        });
                        (*dump) << native::dumpJson(row, -1) << '\n';
                        if (!dump->good()) return false;
                    }
                }
                if (incremental) {
                    previousQuery = parsed;
                    previousMatches = std::move(nextMatches);
                }
                samples.push_back(percentile(repeatsNs, 0.5));
            }
            overall[mode].insert(overall[mode].end(), samples.begin(), samples.end());
            std::printf("  %-22s %-6s %10.3f %10.3f %10d\n", query.c_str(),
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
              const std::filesystem::path &cachePath, const std::vector<std::string> &querySet,
              int repeats, int modeChoice, std::ofstream *dump, bool incremental)
{
    std::printf("\nscale %d\n", scale);
    Records records = scaledRecords(original, scale);
    auto start = Clock::now();
    Search::SearchIndex index;
    index.build(records);
    phase("index build", elapsedNs(start));

    start = Clock::now();
    if (!Search::IndexCache::write(cachePath.string(), signature, index.records())) return false;
    phase("cache write", elapsedNs(start));
    std::printf("  cache size           %llu bytes\n",
                static_cast<unsigned long long>(nt::fileSize(cachePath).value_or(0)));
    start = Clock::now();
    auto loaded = Search::IndexCache::read(cachePath.string());
    const std::int64_t readNs = elapsedNs(start);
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

std::vector<std::string> splitUtf8Codepoints(std::string_view text)
{
    std::vector<std::string> out;
    std::size_t off = 0;
    while (off < text.size()) {
        char32_t cp = 0;
        const std::size_t n = native::decodeUtf8(text, off, cp);
        if (n == 0) break;
        out.emplace_back(text.substr(off, n));
        off += n;
    }
    return out;
}

std::string joinSlice(const std::vector<std::string> &cps, std::size_t start, std::size_t count)
{
    std::string out;
    const std::size_t end = std::min(cps.size(), start + count);
    for (std::size_t i = start; i < end; ++i) out += cps[i];
    return out;
}

// A random letter-or-digit run of `text`, for `'word'` terms that can match
// whole words; `fallback` when the text has none.
std::string randomWord(std::string_view text, const std::string &fallback, auto &pick)
{
    std::vector<std::string> words;
    std::string word;
    std::size_t off = 0;
    while (off < text.size()) {
        char32_t cp = 0;
        const std::size_t n = native::decodeUtf8(text, off, cp);
        if (n == 0) break;
        if (native::isUnicodeLetterOrNumber(cp) || native::isUnicodeMark(cp)) {
            word.append(text.substr(off, n));
        } else if (!word.empty()) {
            words.push_back(std::move(word));
            word.clear();
        }
        off += n;
    }
    if (!word.empty()) words.push_back(std::move(word));
    return words.empty() ? fallback : words[static_cast<std::size_t>(pick(words.size()))];
}

// A `'word'` term around `word`: negated or anchored outside the quotes, field
// prefix inside them.
std::string randomBoundaryTerm(const std::string &word, auto &pick)
{
    static const char *outer[] = {"", "", "", "!", "^"};
    static const char *field[] = {"", "", "", "artist:", "title:", "album:", "path:", "file:"};
    return std::string(outer[pick(std::size(outer))]) + '\''
        + field[pick(std::size(field))] + word + '\''
        + (pick(8) == 0 ? "$" : "");
}

// Randomized check of the matcher's prefilter against the original matcher:
// membership agrees, the bound never undercuts the score, an exact bound is
// the score, and the masked scorer returns the original score.
int verifyBounds(const Records &records, int samples, std::uint64_t seed)
{
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::size_t n) -> std::size_t {
        return n == 0 ? 0 : std::uniform_int_distribution<std::size_t>(0, n - 1)(rng);
    };
    const auto fieldOf = [&](const Search::SearchRecord &r) -> std::string_view {
        switch (pick(6)) {
        case 0: return r.normTitle;
        case 1: return r.normArtist;
        case 2: return r.normAlbumArtist;
        case 3: return r.normAlbum;
        case 4: return r.normFilename;
        default: return r.normPath;
        }
    };
    const auto fragment = [&](const Search::SearchRecord &r) -> std::string {
        const auto segments = native::split(fieldOf(r), Search::Fold::kSegmentSeparator, true);
        const std::string_view text = segments[pick(segments.size())];
        const auto cps = splitUtf8Codepoints(text);
        if (cps.empty()) return "a";
        const std::size_t start = pick(cps.size());
        auto pieceCps = std::vector<std::string>(
            cps.begin() + static_cast<std::ptrdiff_t>(start),
            cps.begin() + static_cast<std::ptrdiff_t>(std::min(cps.size(), start + 1 + pick(8))));
        if (pick(3) == 0 && pieceCps.size() > 2) {
            pieceCps.erase(pieceCps.begin() + static_cast<std::ptrdiff_t>(1 + pick(pieceCps.size() - 2)));
        }
        std::string piece = native::trimUnicode(joinSlice(pieceCps, 0, pieceCps.size()));
        return piece.empty() ? std::string("e") : piece;
    };
    static const char *queryPrefixes[] = {"", "", "", "^", "'", "!", "artist:", "title:", "album:",
                                          "path:", "file:", "albumartist:"};
    long long checks = 0, failures = 0;
    for (int s = 0; s < samples; ++s) {
        const auto &rec = records[pick(records.size())];
        const auto &other = records[pick(records.size())];
        const auto term = [&](const Search::SearchRecord &from) -> std::string {
            if (pick(5) == 0) {
                const auto segments = native::split(fieldOf(from), Search::Fold::kSegmentSeparator, true);
                return randomBoundaryTerm(randomWord(segments[pick(segments.size())], fragment(from), pick), pick);
            }
            return std::string(queryPrefixes[pick(std::size(queryPrefixes))]) + fragment(from)
                + (pick(8) == 0 ? "$" : "");
        };
        std::string query = term(pick(10) < 7 ? rec : other);
        if (pick(4) == 0) query += " | " + term(pick(2) ? rec : other);
        if (pick(4) == 0) query += " " + fragment(pick(2) ? rec : other);
        const auto parsed = Search::SearchQuery::parse(query);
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
                                query.c_str(), fuzzy ? "fuzzy" : "plain", truth, bound, exact,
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
    std::string kind; // branch, side and field: the class this divergence counts under
    std::string detail;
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
    const auto side = [](int indexScore, int referenceScore) -> std::string {
        if (indexScore == INT_MIN) return "index-drops";
        if (referenceScore == INT_MIN) return "index-adds";
        return "index-scores";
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
        const std::string field = differing ? std::string(differing->name) : std::string("record");
        const std::string branch = field == "path" && Search::usesPathTree(term, fuzzy)
            ? std::string("path-tree")
            : term.prefixAnchor || term.suffixAnchor ? std::string("anchor")
            : Search::isFuzzyTerm(term, fuzzy) ? std::string("segment-subsequence")
            : term.wordBoundary ? std::string("word") : std::string("exact");
        const std::string negated = term.negate ? " negated" : "";
        const std::string s = side(fieldIndex, fieldReference);
        return {
            branch + negated + " " + s + " " + field,
            "term [" + term.rawText + "]" + negated + " field " + field + " branch " + branch
                + " " + s + " index=" + std::to_string(fieldIndex)
                + " reference=" + std::to_string(fieldReference)
                + " norm [" + (differing ? rec.*differing->norm : std::string()) + "]",
        };
    }
    return {"whole query", "only the full query differs"};
}

// End-to-end check of SearchIndex::match against the per-record matcher run
// over every record and fully sorted: same total, same top results in order.
// Every failure names the first record decided differently and why.
int verifyIndex(const Records &records, int samples, std::uint64_t seed)
{
    Search::SearchIndex index;
    index.build(records);
    std::mt19937_64 rng(seed);
    const auto pick = [&](std::size_t n) -> std::size_t {
        return n == 0 ? 0 : std::uniform_int_distribution<std::size_t>(0, n - 1)(rng);
    };
    static const char *queryPrefixes[] = {"", "", "", "^", "'", "!", "!'", "!^", "artist:", "title:",
                                          "path:", "album:", "file:", "albumartist:"};
    const int hw = static_cast<int>(std::thread::hardware_concurrency());
    const int workers = std::clamp(hw > 1 ? hw - 1 : 1, 1, 12);
    int failures = 0;
    int modeFailures[2] = {0, 0};
    int drops[2] = {0, 0};
    int gains[2] = {0, 0};
    int topDifferences[2] = {0, 0};
    std::map<std::string, int> classes;
    int orQueries = 0;
    int wordQueries = 0;
    // One term from a random field of `rec`: a piece of it under a random
    // operator, or, one time in five, a `'word'` term around one of its words.
    const auto term = [&](const Search::SearchRecord &rec) -> std::string {
        const std::string *fields[] = {&rec.normTitle, &rec.normArtist, &rec.normAlbum, &rec.normPath, &rec.normFilename};
        const auto segments = native::split(*fields[pick(5)], Search::Fold::kSegmentSeparator, true);
        const std::string_view text = segments[pick(segments.size())];
        const auto cps = splitUtf8Codepoints(text);
        std::string piece;
        if (!cps.empty()) {
            const std::size_t start = pick(cps.size());
            piece = native::trimUnicode(joinSlice(cps, start, 1 + pick(6)));
        }
        if (piece.empty()) piece = "a";
        if (pick(5) == 0) return randomBoundaryTerm(randomWord(text, piece, pick), pick);
        std::string result = std::string(queryPrefixes[pick(std::size(queryPrefixes))]) + piece;
        if (pick(8) == 0) result += '$';
        return result;
    };
    for (int s = 0; s < samples; ++s) {
        std::string query = term(records[pick(records.size())]);
        // One query in four ORs a term from another record, and one in eight
        // a second alternative.
        if (pick(4) == 0) {
            query += " | " + term(records[pick(records.size())]);
            if (pick(2) == 0) query += " | " + term(records[pick(records.size())]);
        }
        if (pick(5) == 0) {
            query.push_back(' ');
            query.push_back(static_cast<char>('a' + pick(26)));
        }
        const auto parsed = Search::SearchQuery::parse(query);
        orQueries += std::ranges::any_of(parsed.terms, &Search::Term::orWithPrevious) ? 1 : 0;
        wordQueries += std::ranges::any_of(parsed.terms, &Search::Term::wordBoundary) ? 1 : 0;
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
            const std::unordered_set<int> indexed(matching.cbegin(), matching.cend());
            for (std::size_t i = 0; i < records.size() && record < 0; ++i) {
                if (indexed.contains(static_cast<int>(i)) != (referenceScores[i] != INT_MIN)) record = static_cast<int>(i);
            }
            for (std::size_t r = 0; r < results.size() && record < 0; ++r) {
                if (results[r].score != referenceScores[static_cast<std::size_t>(results[r].index)]) {
                    record = results[r].index;
                }
            }
            if (record < 0 && firstRank != static_cast<std::size_t>(-1)) {
                std::unordered_set<int> shown;
                for (const auto &result : results) shown.insert(result.index);
                for (std::size_t r = 0; r < std::min<std::size_t>(truth.size(), Search::kMaxResults) && record < 0; ++r) {
                    if (!shown.contains(truth[r].index)) record = truth[r].index;
                }
            }
            const Divergence divergence = record >= 0 ? divergenceDetail(records[static_cast<std::size_t>(record)], parsed, fuzzy)
                                                      : Divergence{"top list length", {}};
            const std::string kind = std::string(fuzzy ? "fuzzy " : "plain ") + divergence.kind;
            ++classes[kind];
            std::printf("FAIL query [%s] %s: total index %d reference %zu; record %d: %s\n",
                        query.c_str(), fuzzy ? "fuzzy" : "plain", total, truth.size(), record,
                        divergence.detail.c_str());
        }
    }
    std::printf("verify-index: seed %llu, %d queries x 2 modes, %d failures (plain %d, fuzzy %d)\n",
                static_cast<unsigned long long>(seed), samples, failures, modeFailures[0], modeFailures[1]);
    std::printf("query mix: %d with an OR group, %d with a 'word' term\n", orQueries, wordQueries);
    for (int mode = 0; mode < 2; ++mode) {
        std::printf("%s differences: %d total drops, %d gains, %d different top lists\n",
                    mode ? "fuzzy" : "plain", drops[mode], gains[mode], topDifferences[mode]);
    }
    for (const auto &[k, v] : classes) {
        std::printf("class %s: %d\n", k.c_str(), v);
    }
    return failures ? 1 : 0;
}

std::string capitalizeFirstAscii(std::string word)
{
    if (!word.empty() && word[0] >= 'a' && word[0] <= 'z') {
        word[0] = static_cast<char>(word[0] - ('a' - 'A'));
    }
    return word;
}

std::string joinStrings(const std::vector<std::string> &items, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += sep;
        out += items[i];
    }
    return out;
}

// A deterministic library of mixed-script tags: plain and accented Latin,
// Japanese kana and kanji with romaji sort names, Chinese with polyphonic
// characters, and Hangul. Fifty tracks per artist, twelve per album.
int synthesizeLibrary(const std::filesystem::path &path, int trackCount)
{
    if (nt::fileExists(path)) {
        std::fprintf(stderr, "refusing to overwrite %s\n", path.c_str());
        return 2;
    }
    if (livePath(resolvedPath(path.parent_path()))) {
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
        return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng);
    };
    struct Phrase { std::string text; std::string reading; };
    const auto phrase = [&](Script script, int words) {
        Phrase out;
        std::vector<std::string> text;
        std::vector<std::string> reading;
        bool hasReading = false;
        for (int w = 0; w < words; ++w) {
            switch (script) {
            case Latin:
                text.push_back(capitalizeFirstAscii(latin[pick(std::size(latin))]));
                break;
            case Accented:
                text.push_back(capitalizeFirstAscii(pick(2) ? accented[pick(std::size(accented))]
                                                            : latin[pick(std::size(latin))]));
                break;
            case Japanese:
                if (pick(2)) {
                    const auto &entry = kanji[pick(std::size(kanji))];
                    text.emplace_back(entry[0]);
                    reading.push_back(capitalizeFirstAscii(entry[1]));
                    hasReading = true;
                } else {
                    const std::string word = kana[pick(std::size(kana))];
                    text.push_back(word);
                    reading.push_back(word);
                }
                break;
            case Chinese:
                text.emplace_back(han[pick(std::size(han))]);
                break;
            case Korean:
                text.emplace_back(hangul[pick(std::size(hangul))]);
                break;
            }
        }
        const std::string_view joiner = script == Japanese || script == Chinese ? "" : " ";
        out.text = joinStrings(text, joiner);
        if (hasReading && pick(3)) out.reading = joinStrings(reading, " ");
        return out;
    };

    Database db("bench-synthesize");
    if (!db.open(path.string())) {
        std::fprintf(stderr, "database open failed: %s\n", db.lastError().c_str());
        return 1;
    }
    const auto start = Clock::now();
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
                artist.reading = artist.text + ", The";
                artist.text = "The " + artist.text;
            }
        }
        if (number % kTracksPerAlbum == 0) album = phrase(script, 1 + static_cast<int>(pick(3)));
        Phrase title = phrase(script, 1 + static_cast<int>(pick(4)));
        if (pick(8) == 0) title.text += " (Live)";
        Track track;
        track.artistName = artist.text;
        track.albumArtistName = artist.text;
        track.albumTitle = album.text;
        track.title = title.text;
        track.artistSort = artist.reading;
        track.albumArtistSort = artist.reading;
        track.albumSort = album.reading;
        track.titleSort = title.reading;
        track.trackNumber = number % kTracksPerAlbum + 1;
        track.discNumber = 1;
        track.date = std::to_string(1960 + static_cast<int>(pick(66)));
        track.durationMs = 120'000 + static_cast<std::int64_t>(pick(300'000));
        track.codec = "flac";
        track.sampleRateHz = 44'100;
        track.bitrateKbps = 900;
        track.channels = 2;
        track.fileSize = 30'000'000;
        track.fileMtime = 1'700'000'000 + number;
        track.parentDir = "/synthetic/" + artist.text + "/" + album.text + " [" + std::to_string(number / kTracksPerAlbum) + "]";
        track.filename = padInt(track.trackNumber, 2) + " " + title.text + ".flac";
        track.path = track.parentDir + '/' + track.filename;
        if (!db.upsertTrack(track)) {
            std::fprintf(stderr, "insert failed: %s\n", db.lastError().c_str());
            db.rollbackTransaction();
            return 1;
        }
    }
    if (!db.commitTransaction()) return 1;
    std::printf("synthesized %d tracks into %s in %.1f ms\n", trackCount, path.c_str(),
                ms(elapsedNs(start)));
    return 0;
}

// The bytes the on-disk cache would hold for these records, under a fixed
// signature so two builds of one library compare equal exactly when every
// serialized record field does.
std::string serializedIndexDigest(const std::vector<Search::SearchRecord> &records, const std::filesystem::path &scratch)
{
    Search::CacheSignature fixed;
    fixed.formatVersion = Search::IndexCache::kFormatVersion;
    fixed.foldVersion = Search::Fold::cacheSignature();
    fixed.schemaVersion = 1;
    fixed.databaseId = "bench";
    fixed.databasePath = "bench";
    fixed.contentRevision = 0;
    if (!Search::IndexCache::write(scratch.string(), fixed, records)) return {};
    const auto bytes = nt::readFileBytes(scratch);
    if (!bytes) return {};
    return nt::sha256Hex(*bytes);
}

// The worker's cold build without its event loop: stream 3,000-row batches
// from the cursor into the index. Then the parts of it measured alone: reading
// the rows, the production fold, and the primary fold against every segment.
int coldBuild(Database &db, const std::filesystem::path &librarySqlite,
              const std::filesystem::path &scratch, const std::filesystem::path &digestOut)
{
    auto start = Clock::now();
    Search::SearchIndex index;
    const auto cursor = db.beginTrackSearchStream();
    std::vector<Search::SearchRecord> batch;
    std::int64_t firstBatchNs = -1;
    std::int64_t cursorNs = 0;
    for (bool more = true; more;) {
        const auto stepStart = Clock::now();
        more = cursor->nextBatch(3000, batch);
        cursorNs += elapsedNs(stepStart);
        if (!cursor->lastError().empty()) {
            std::fprintf(stderr, "cursor failed: %s\n", cursor->lastError().c_str());
            return 1;
        }
        if (batch.empty()) continue;
        index.append(std::move(batch));
        if (firstBatchNs < 0) firstBatchNs = elapsedNs(start);
    }
    const std::int64_t streamNs = elapsedNs(start);
    std::printf("cold build: %lld records, %u threads available\n",
                static_cast<long long>(index.size()), std::thread::hardware_concurrency());
    phase("stream build", streamNs);
    phase("first batch", firstBatchNs);
    phase("cursor batches", cursorNs);
    phase("index appends", streamNs - cursorNs);
    std::printf("  peak RSS             %lld KiB\n", static_cast<long long>(peakResidentKiB()));

    const std::string digest = serializedIndexDigest(index.records(), scratch);
    if (digest.empty()) return 1;
    std::printf("  index digest         %s\n", digest.c_str());
    if (!digestOut.empty()) {
        if (!nt::writeFile(digestOut, digest + "\n")) return 2;
    }

    std::vector<Search::SearchRecord> raw;
    {
        auto rawDb = native::SqliteDb::open(librarySqlite);
        if (!rawDb) return 1;
        start = Clock::now();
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
            r.path = query->columnText(0);
            r.filename = query->columnText(1);
            r.title = query->columnText(2);
            r.artistName = query->columnText(3);
            r.albumArtistName = query->columnText(4);
            r.albumTitle = query->columnText(5);
            r.titleSort = query->columnText(6);
            r.artistSort = query->columnText(7);
            r.albumArtistSort = query->columnText(8);
            r.albumSort = query->columnText(9);
            raw.push_back(std::move(r));
        }
        phase("read rows", elapsedNs(start));
    }

    start = Clock::now();
    {
        Search::StringInternPool pool;
        for (const auto &record : raw) {
            auto copy = record;
            Search::foldRecordNorms(copy, &pool);
        }
    }
    const std::int64_t foldNs = elapsedNs(start);
    phase("fold records", foldNs);
    std::printf("  fold share           %.1f%% of the stream build\n",
                100.0 * static_cast<double>(foldNs) / static_cast<double>(streamNs));

    const auto fields = [](const Search::SearchRecord &r) {
        return std::array<const std::string *, 10>{&r.title, &r.artistName, &r.albumArtistName, &r.albumTitle,
                                                   &r.filename, &r.path, &r.titleSort, &r.artistSort,
                                                   &r.albumArtistSort, &r.albumSort};
    };
    std::size_t sink = 0;
    start = Clock::now();
    for (const auto &record : raw) {
        for (const std::string *field : fields(record)) {
            if (!field->empty()) sink += Search::Fold::foldText(*field).size();
        }
    }
    const std::int64_t primaryNs = elapsedNs(start);
    start = Clock::now();
    for (const auto &record : raw) {
        for (const std::string *field : fields(record)) {
            if (!field->empty()) sink += Search::Fold::foldSegments(*field).size();
        }
    }
    const std::int64_t segmentsNs = elapsedNs(start);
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
int refreshProbe(const std::filesystem::path &librarySqlite, const std::filesystem::path &cacheDir)
{
    nt::ScopedEnv cacheEnv("MUZAITEN_CACHE_DIR", cacheDir.string());
    native::EventLoop loop;
    auto worker = std::make_unique<Search::SearchWorker>(
        StoreFixtureFile::at(librarySqlite.string()), Search::SearchWorker::CacheWriter{},
        std::shared_ptr<const muzaiten::domain::CorePath>{}, &loop);
    Clock::time_point clockStart = Clock::now();
    std::atomic<std::int64_t> firstGrew{-1}, loaded{-1}, refreshing{-1}, refreshed{-1}, written{-1};
    std::atomic<int> count{0};
    std::atomic<bool> published{false};
    std::atomic<bool> failed{false};
    auto c1 = worker->indexGrew.connectScoped([&](int) {
        std::int64_t unset = -1;
        firstGrew.compare_exchange_strong(unset, elapsedNs(clockStart));
    });
    auto c2 = worker->indexLoaded.connectScoped([&](int n) {
        loaded.store(elapsedNs(clockStart));
        count.store(n);
    });
    auto c3 = worker->indexRefreshing.connectScoped([&] {
        refreshing.store(elapsedNs(clockStart));
    });
    auto c4 = worker->indexRefreshed.connectScoped([&](int n) {
        refreshed.store(elapsedNs(clockStart));
        count.store(n);
    });
    auto c5 = worker->cacheWriteFinished.connectScoped([&](bool ok) {
        published.store(ok);
        written.store(elapsedNs(clockStart));
    });
    auto c6 = worker->indexError.connectScoped([&](const std::string &error) {
        std::fprintf(stderr, "index error: %s\n", error.c_str());
        failed.store(true);
    });
    std::jthread thread([&]() {
        native::EventLoopScope scope(&loop);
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
    const auto waitForMark = [&](const std::atomic<std::int64_t> &mark) {
        while (mark.load() < 0 && !failed.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return !failed.load();
    };

    clockStart = Clock::now();
    worker->post([w = worker.get()] { w->buildIndex(); });
    if (!waitForMark(loaded) || !waitForMark(written) || !published.load()) {
        stopThread();
        return 1;
    }
    std::printf("cold build through the worker: %d records\n", count.load());
    phase("first results", firstGrew.load());
    phase("index loaded", loaded.load());
    phase("cache written", written.load());

    {
        auto editDb = native::SqliteDb::open(librarySqlite);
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
    clockStart = Clock::now();
    worker->post([w = worker.get()] { w->buildIndex(); });
    if (!waitForMark(loaded) || !waitForMark(refreshing) || !waitForMark(refreshed) || !waitForMark(written)) {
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

template <typename Int>
bool parseIntStrict(std::string_view sv, Int &out)
{
    if (sv.empty()) return false;
    const auto *begin = sv.data();
    const auto *end = begin + sv.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

} // namespace

int main(int argc, char **argv)
{
    native::EventLoop loop;
    native::EventLoopScope loopScope(&loop);

    if (argc == 2 && std::string_view(argv[1]) == "--append-capacity") {
        return appendCapacityBenchmark();
    }
    if (argc == 4 && std::string_view(argv[1]) == "--append-capacity-worker") {
        int records = 0;
        if (!parseIntStrict(argv[3], records)) return 2;
        return appendCapacityWorker(argv[2], records);
    }
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::printf("usage: bench_search --library PATH [--scale N] [--queries FILE] [--repeat R]\n"
                    "       bench_search --library PATH --cold-build [--digest-out FILE]\n"
                    "       bench_search --library PATH --refresh\n"
                    "       bench_search --library PATH --verify-bounds N [--seed S]\n"
                    "       bench_search --library PATH --verify-index N [--seed S]\n"
                    "       bench_search --synthesize PATH --tracks N\n"
                    "       bench_search --append-capacity\n");
        return 0;
    }
    std::string library;
    std::string queriesFile;
    int scale = 1;
    int repeats = 5;
    int modeChoice = 2;
    int verifySamples = 0;
    int verifyIndexSamples = 0;
    std::uint64_t seed = 0;
    bool seedGiven = false;
    std::string dumpPath;
    std::string digestOut;
    std::string synthesizePath;
    int synthesizeTracks = 0;
    bool incremental = false;
    bool coldBuildMode = false;
    bool refreshMode = false;
    if (argc == 4 && std::string_view(argv[1]) == "--compare") {
        std::ifstream before(argv[2]), after(argv[3]);
        if (!before.is_open() || !after.is_open()) return 2;
        int line = 1;
        std::string bLine, aLine;
        while (true) {
            const bool bOk = static_cast<bool>(std::getline(before, bLine));
            const bool aOk = static_cast<bool>(std::getline(after, aLine));
            if (!bOk && !aOk) break;
            if (bOk != aOk) {
                std::fprintf(stderr, "dump length differs at line %d\n", line);
                return 1;
            }
            if (bLine != aLine) {
                std::fprintf(stderr, "dump differs at line %d\n", line);
                return 1;
            }
            ++line;
        }
        std::printf("dumps equal (%d rows)\n", line - 1);
        return 0;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--incremental") { incremental = true; continue; }
        if (arg == "--cold-build") { coldBuildMode = true; continue; }
        if (arg == "--refresh") { refreshMode = true; continue; }
        if ((arg == "--digest-out" || arg == "--synthesize") && i + 1 < argc) {
            (arg == "--digest-out" ? digestOut : synthesizePath) = argv[++i];
            continue;
        }
        if (arg == "--seed" && i + 1 < argc) {
            if (!parseIntStrict(argv[++i], seed)) return 2;
            seedGiven = true;
            continue;
        }
        if (arg == "--tracks" && i + 1 < argc) {
            if (!parseIntStrict(argv[++i], synthesizeTracks) || synthesizeTracks < 1) return 2;
            continue;
        }
        if ((arg == "--library" || arg == "--scale"
             || arg == "--queries" || arg == "--repeat"
             || arg == "--dump" || arg == "--mode"
             || arg == "--verify-bounds" || arg == "--verify-index") && i + 1 < argc) {
            const std::string value(argv[++i]);
            if (arg == "--library") library = value;
            else if (arg == "--queries") queriesFile = value;
            else if (arg == "--dump") dumpPath = value;
            else if (arg == "--mode") {
                if (value == "plain") modeChoice = 0;
                else if (value == "fuzzy") modeChoice = 1;
                else if (value == "both") modeChoice = 2;
                else return 2;
            } else {
                int number = 0;
                if (!parseIntStrict(value, number) || number < 1 || (arg == "--scale" && number > 100)) {
                    std::fprintf(stderr, "invalid %.*s: %s\n", static_cast<int>(arg.size()), arg.data(), value.c_str());
                    return 2;
                }
                if (arg == "--scale") scale = number;
                else if (arg == "--verify-bounds") verifySamples = number;
                else if (arg == "--verify-index") verifyIndexSamples = number;
                else repeats = number;
            }
        } else {
            std::fprintf(stderr, "usage: bench_search --help\n");
            return 2;
        }
    }
    if (!synthesizePath.empty()) {
        if (synthesizeTracks < 1) return 2;
        return synthesizeLibrary(synthesizePath, synthesizeTracks);
    }
    if (library.empty() || !nt::fileExists(library)) {
        std::fprintf(stderr, "--library must name an existing database copy\n");
        return 2;
    }
    library = resolvedPath(library);
    if (livePath(library)) {
        std::fprintf(stderr, "refusing library inside the live muzaiten data directory: %s\n", library.c_str());
        return 2;
    }
    std::vector<std::string> querySet = defaultQueries();
    if (!queriesFile.empty()) {
        std::ifstream file(queriesFile);
        if (!file.is_open()) {
            std::fprintf(stderr, "cannot read queries file: %s\n", queriesFile.c_str());
            return 2;
        }
        querySet.clear();
        std::string line;
        while (std::getline(file, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) querySet.push_back(line);
        }
        if (querySet.empty()) return 2;
    }
    std::error_code ec;
    const auto stateParent = std::filesystem::current_path(ec) / "agent-state";
    if (ec || (!std::filesystem::create_directories(stateParent, ec) && !std::filesystem::is_directory(stateParent))) {
        std::fprintf(stderr, "cannot create private state directory\n");
        return 2;
    }
    auto temporary = nt::TempDir::createIn(stateParent, "bench-search-");
    if (!temporary.isValid()) {
        std::fprintf(stderr, "cannot create private temporary directory\n");
        return 2;
    }
    const auto privateLibrary = temporary.filePath("library.sqlite");
    if (!nt::copyFile(library, privateLibrary)) {
        std::fprintf(stderr, "cannot copy library into private temporary directory\n");
        return 2;
    }
    std::printf("source: %s\nDatabase::open enables WAL and migrations; opening a private copy: %s\n",
                library.c_str(), privateLibrary.c_str());
    Database db("bench-search");
    if (!db.open(privateLibrary.string())) {
        std::fprintf(stderr, "database open failed: %s\n", db.lastError().c_str());
        return 1;
    }
    if (coldBuildMode) {
        return coldBuild(db, privateLibrary, temporary.filePath("digest.cache"), digestOut);
    }
    if (refreshMode) return refreshProbe(privateLibrary, temporary.filePath("cache"));
    const auto start = Clock::now();
    const Records records = db.allTracksForSearch();
    std::printf("phases (steady_clock nanoseconds, shown in milliseconds)\n");
    phase("load and fold", elapsedNs(start));
    if (verifySamples) return verifyBounds(records, verifySamples, seedGiven ? seed : 20260927);
    if (verifyIndexSamples) return verifyIndex(records, verifyIndexSamples, seedGiven ? seed : 7);
    foldAgain(records);
    const auto signature = Search::IndexCache::currentSignature(db);
    if (!signature.valid()) return 1;
    std::ofstream dump;
    if (!dumpPath.empty()) {
        dump.open(dumpPath, std::ios::out | std::ios::trunc);
        if (!dump.is_open()) return 2;
    }
    std::ofstream *dumpOutput = dumpPath.empty() ? nullptr : &dump;
    if (!runScale(records, 1, signature, temporary.filePath("search.cache"), querySet, repeats, modeChoice, dumpOutput, incremental)) {
        std::fprintf(stderr, "cache write/read failed at scale 1\n");
        return 1;
    }
    if (scale > 1 && !runScale(records, scale, signature, temporary.filePath("search.cache"), querySet, repeats, modeChoice, dumpOutput, incremental)) {
        std::fprintf(stderr, "cache write/read failed at scale %d\n", scale);
        return 1;
    }
    return 0;
}
