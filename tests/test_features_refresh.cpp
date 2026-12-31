#include "app/StoreFile.h"
#include "features/QueryEmbedding.h"
#include "indexer/Dsp.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <regex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

class IndexerScanTest final {
public:
    NT_SUITE(IndexerScanTest)
        NT_CASE(generatedFixtureMatrixWritesSchemaV5Features)
        NT_CASE(decoderThatCannotRunLeavesSongsPending)
        NT_CASE(groupIdsStayStableWhenLibraryGrows)
        NT_CASE(incrementalRegroupSplitsAndMergesAffectedGroup)
        NT_CASE(retaggedSongKeepsItsGroup)
        NT_CASE(forceMeasuresKnownSongsAgain)
        NT_CASE(unknownSchemaIsRefusedUntouched)
        NT_CASE(contentGroupLookupIsIndexed)
        NT_CASE(powerOptionsReportEffectiveJobs)
        NT_CASE(cancelPersistsCompletedRowsAndRerunSkipsThem)
        NT_CASE(storeWriteErrorsAreReported)
        NT_CASE(incrementalRescanPreservesFeatureRows)
        NT_CASE(recordedFailuresAreRetriedOnce)
        NT_CASE(unavailableSongsKeepTheirResults)
        NT_CASE(stalledSongIsTriedAgain)
        NT_CASE(featurePhaseProgressAndStaleDenom)
        NT_CASE(featurePhaseCancelPreservesWrittenRows)
        NT_DATA_CASE(lateNativeCompletionCancelReportsCanceled)
        NT_CASE(schemaV3StoreUpgradesInPlaceKeepingFeatureRows)
        NT_CASE(interruptedSemanticMigrationResumesWithoutDuplicateRows)
        NT_CASE(providerStatusAllowsSlowModelInspection)
        NT_CASE(searchTextIsNeverAnOption)
        NT_CASE(forcedRefreshCopiesWithoutTouchingAudio)
        NT_CASE(orphanedFileFeatureRowsAreSwept)
        NT_CASE(remainingCopyIsMeasuredWhenTheFirstIsGone)
        NT_CASE(decodeCeilingReportsOversizedWithoutPartialWrite)
        NT_CASE(replacingAnalyzedFileWithOversizedClearsFileFeatures)
        NT_DATA_CASE(semanticProviderCancelEmitsTerminalResult)
        NT_CASE(semanticProviderCancelWithPinnedWalReaderFinishesUnderDeadline)
        NT_CASE(incompleteNeighborsAreRebuiltWithoutNewEmbeddings)
        NT_CASE(decodeBudgetBoundsReservationsWithoutChangingResults)
        NT_CASE(refreshCheckpointsWalToZero)
    NT_END_SUITE()

    void initTestCase();
    void generatedFixtureMatrixWritesSchemaV5Features();
    void decoderThatCannotRunLeavesSongsPending();
    void groupIdsStayStableWhenLibraryGrows();
    void incrementalRegroupSplitsAndMergesAffectedGroup();
    void retaggedSongKeepsItsGroup();
    void forceMeasuresKnownSongsAgain();
    void contentGroupLookupIsIndexed();
    void powerOptionsReportEffectiveJobs();
    void cancelPersistsCompletedRowsAndRerunSkipsThem();
    void storeWriteErrorsAreReported();
    void incrementalRescanPreservesFeatureRows();
    void unavailableSongsKeepTheirResults();
    void stalledSongIsTriedAgain();
    void recordedFailuresAreRetriedOnce();
    void featurePhaseProgressAndStaleDenom();
    void featurePhaseCancelPreservesWrittenRows();
    void lateNativeCompletionCancelReportsCanceled_data();
    void lateNativeCompletionCancelReportsCanceled();
    void schemaV3StoreUpgradesInPlaceKeepingFeatureRows();
    void interruptedSemanticMigrationResumesWithoutDuplicateRows();
    void providerStatusAllowsSlowModelInspection();
    void unknownSchemaIsRefusedUntouched();
    void searchTextIsNeverAnOption();
    void forcedRefreshCopiesWithoutTouchingAudio();
    void orphanedFileFeatureRowsAreSwept();
    void remainingCopyIsMeasuredWhenTheFirstIsGone();
    void decodeCeilingReportsOversizedWithoutPartialWrite();
    void replacingAnalyzedFileWithOversizedClearsFileFeatures();
    void semanticProviderCancelEmitsTerminalResult_data();
    void semanticProviderCancelEmitsTerminalResult();
    void semanticProviderCancelWithPinnedWalReaderFinishesUnderDeadline();
    void incompleteNeighborsAreRebuiltWithoutNewEmbeddings();
    void decodeBudgetBoundsReservationsWithoutChangingResults();
    void refreshCheckpointsWalToZero();

private:
    nt::TempDir m_profile;
};

namespace {

using muzaiten::native::Json;

constexpr double kFingerprintBerGate = 0.05;
constexpr int kChromaprintOffsetFrames = 3;

std::string muzaitenIndexPath()
{
    return (nt::executableDir().parent_path() / "muzaiten").string();
}

void requireTool(std::string_view name)
{
    if (!nt::findExecutable(name).has_value()) {
        NT_SKIP(std::string(name) + " is not installed");
    }
}

bool containsArg(const std::vector<std::string> &args, std::string_view value)
{
    return std::ranges::find(args, value) != args.end();
}

std::string joinStrings(const std::vector<std::string> &parts, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out.append(sep);
        }
        out.append(parts[i]);
    }
    return out;
}

bool runToolProcess(const std::string &program, const std::vector<std::string> &arguments,
                    std::string *stdoutBytes, std::string *stderrBytes, std::string *error)
{
    std::vector<std::string> effectiveArgs;
    if (program == muzaitenIndexPath()) {
        effectiveArgs.reserve(arguments.size() + 1);
        effectiveArgs.push_back("features");
        effectiveArgs.insert(effectiveArgs.end(), arguments.begin(), arguments.end());
    } else {
        effectiveArgs = arguments;
    }

    const auto result = nt::runProcess(program, effectiveArgs, 10 * 60 * 1000);
    if (stdoutBytes != nullptr) {
        *stdoutBytes = result.stdoutData;
    }
    if (stderrBytes != nullptr) {
        *stderrBytes = result.stderrData;
    }
    if (!result.error.empty()) {
        if (error != nullptr) {
            *error = "could not start " + program + ": " + result.error;
        }
        return false;
    }
    if (result.timedOut) {
        if (error != nullptr) {
            *error = program + " timed out";
        }
        return false;
    }
    if (result.termSignal != 0 || result.exitCode != 0) {
        if (error != nullptr) {
            *error = program + " exited " + std::to_string(result.exitCode) + ": "
                + std::string(muzaiten::native::trim(result.stderrData));
        }
        return false;
    }
    return true;
}

void ffmpeg(const std::vector<std::string> &arguments)
{
    std::string error;
    std::string stderrBytes;
    std::vector<std::string> args{
        "-hide_banner",
        "-loglevel",
        "error",
        "-y",
    };
    args.insert(args.end(), arguments.begin(), arguments.end());
    NT_VERIFY2(runToolProcess("ffmpeg", args, nullptr, &stderrBytes, &error),
               error.empty() ? stderrBytes : error);
}

Json parseJsonObjectChecked(std::string_view bytes)
{
    auto parsed = muzaiten::native::parseJsonObject(bytes);
    if (!parsed) {
        NT_FAIL("invalid JSON: " + parsed.error() + "\n" + std::string(bytes));
    }
    return std::move(*parsed);
}

Json parseJsonlResult(std::string_view bytes)
{
    const std::string_view trimmed = muzaiten::native::trim(bytes);
    const auto lines = muzaiten::native::split(trimmed, '\n', true);
    if (lines.empty()) {
        return Json::object();
    }
    const Json terminal = parseJsonObjectChecked(lines.back());
    return muzaiten::native::getObjectOrEmpty(terminal, "result");
}

Json runIndexer(const std::vector<std::string> &arguments, std::string *stderrBytes = nullptr)
{
    std::vector<std::string> effectiveArguments = arguments;
    if (!effectiveArguments.empty() && effectiveArguments[0] == "refresh"
        && !containsArg(effectiveArguments, "--semantic")
        && !containsArg(effectiveArguments, "--no-semantic")) {
        effectiveArguments.push_back("--no-semantic");
    }
    std::string stdoutBytes;
    std::string capturedStderr;
    std::string error;
    if (!runToolProcess(muzaitenIndexPath(), effectiveArguments, &stdoutBytes, &capturedStderr, &error)) {
        NT_FAIL(error.empty() ? capturedStderr : error);
    }
    const bool jsonl = containsArg(effectiveArguments, "--progress=jsonl");
    if (stderrBytes != nullptr) {
        *stderrBytes = jsonl ? stdoutBytes : capturedStderr;
    }

    if (jsonl) {
        const std::string_view trimmed = muzaiten::native::trim(stdoutBytes);
        const auto lines = muzaiten::native::split(trimmed, '\n', true);
        if (!lines.empty()) {
            auto terminal = muzaiten::native::parseJsonObject(lines.back());
            if (terminal && muzaiten::native::getString(*terminal, "event") == "result") {
                return muzaiten::native::getObjectOrEmpty(*terminal, "result");
            }
        }
    }
    auto parsed = muzaiten::native::parseJsonObject(stdoutBytes);
    if (!parsed) {
        NT_FAIL("invalid indexer JSON: " + parsed.error() + "\n" + stdoutBytes);
    }
    return std::move(*parsed);
}

std::vector<std::uint8_t> encodeFingerprint(const Json &fingerprint)
{
    std::vector<std::uint8_t> blob;
    if (!fingerprint.is_array()) {
        return blob;
    }
    const auto &arr = fingerprint.asArray();
    blob.resize(arr.size() * sizeof(std::int32_t));
    for (std::size_t index = 0; index < arr.size(); ++index) {
        const auto raw = static_cast<std::uint32_t>(muzaiten::native::getDoubleOr(arr[index], 0.0));
        const std::size_t off = index * 4;
        blob[off + 0] = static_cast<std::uint8_t>(raw & 0xffu);
        blob[off + 1] = static_cast<std::uint8_t>((raw >> 8) & 0xffu);
        blob[off + 2] = static_cast<std::uint8_t>((raw >> 16) & 0xffu);
        blob[off + 3] = static_cast<std::uint8_t>((raw >> 24) & 0xffu);
    }
    return blob;
}

std::vector<std::uint8_t> fpcalcFingerprint(const std::string &path)
{
    std::string stdoutBytes;
    std::string stderrBytes;
    std::string error;
    const std::vector<std::string> args{
        "-raw",
        "-json",
        "-length",
        "120",
        path,
    };
    if (!runToolProcess("fpcalc", args, &stdoutBytes, &stderrBytes, &error)) {
        NT_FAIL(error.empty() ? stderrBytes : error);
    }
    const Json object = parseJsonObjectChecked(stdoutBytes);
    return encodeFingerprint(muzaiten::native::getArrayOrEmpty(object, "fingerprint"));
}

std::vector<std::int32_t> decodeFingerprint(std::span<const std::uint8_t> blob)
{
    std::vector<std::int32_t> values;
    if (blob.size() % sizeof(std::int32_t) != 0) {
        return values;
    }
    const std::size_t count = blob.size() / sizeof(std::int32_t);
    values.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const std::size_t off = index * 4;
        const std::uint32_t raw = static_cast<std::uint32_t>(blob[off + 0])
            | (static_cast<std::uint32_t>(blob[off + 1]) << 8)
            | (static_cast<std::uint32_t>(blob[off + 2]) << 16)
            | (static_cast<std::uint32_t>(blob[off + 3]) << 24);
        values.push_back(static_cast<std::int32_t>(raw));
    }
    return values;
}

double bitErrorRate(const std::vector<std::int32_t> &left, const std::vector<std::int32_t> &right, int offset)
{
    const std::size_t leftStart = offset >= 0 ? static_cast<std::size_t>(offset) : 0;
    const std::size_t rightStart = offset < 0 ? static_cast<std::size_t>(-offset) : 0;
    if (leftStart >= left.size() || rightStart >= right.size()) {
        return std::numeric_limits<double>::infinity();
    }
    const std::size_t overlap = std::min(left.size() - leftStart, right.size() - rightStart);
    if (overlap == 0) {
        return std::numeric_limits<double>::infinity();
    }
    std::uint64_t errors = 0;
    for (std::size_t index = 0; index < overlap; ++index) {
        const std::uint32_t diff = static_cast<std::uint32_t>(
            left[leftStart + index] ^ right[rightStart + index]);
        errors += std::popcount(diff);
    }
    return static_cast<double>(errors) / (static_cast<double>(overlap) * 32.0);
}

double bestBitErrorRate(std::span<const std::uint8_t> leftBlob, std::span<const std::uint8_t> rightBlob)
{
    const std::vector<std::int32_t> left = decodeFingerprint(leftBlob);
    const std::vector<std::int32_t> right = decodeFingerprint(rightBlob);
    double best = std::numeric_limits<double>::infinity();
    for (int offset = -kChromaprintOffsetFrames; offset <= kChromaprintOffsetFrames; ++offset) {
        best = std::min(best, bitErrorRate(left, right, offset));
    }
    return best;
}

bool execSql(muzaiten::native::SqliteDb &db, std::string_view sql, std::string *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = res.error() + ": " + std::string(sql);
    }
    return false;
}

std::pair<std::int64_t, std::int64_t> fileStats(const std::string &path)
{
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        return {0, 0};
    }
    return {static_cast<std::int64_t>(st.st_mtime), static_cast<std::int64_t>(st.st_size)};
}

bool setFileMtime(const std::string &path, std::int64_t epochSecs)
{
    struct timespec times[2];
    times[0].tv_sec = 0;
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = static_cast<time_t>(epochSecs);
    times[1].tv_nsec = 0;
    return ::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
}

void createLibrary(const std::string &path, const std::vector<std::string> &files)
{
    auto opened = muzaiten::native::SqliteDb::open(path);
    NT_VERIFY(opened.has_value());
    auto &db = *opened;
    std::string error;
    NT_VERIFY2(execSql(db,
                       "CREATE TABLE tracks("
                       " path TEXT PRIMARY KEY,"
                       " file_mtime INTEGER NOT NULL,"
                       " file_size INTEGER NOT NULL,"
                       " duration_ms INTEGER,"
                       " scan_error TEXT,"
                       " missing INTEGER NOT NULL DEFAULT 0)",
                       &error),
               error);

    auto insert = db.prepare(
        "INSERT INTO tracks(path, file_mtime, file_size, duration_ms, missing) "
        "VALUES(?, ?, ?, 210000, 0)");
    NT_VERIFY(insert.has_value());
    for (const std::string &file : files) {
        const auto stats = fileStats(file);
        insert->resetAndClear();
        insert->bind(1, file);
        insert->bind(2, stats.first);
        insert->bind(3, stats.second);
        auto res = insert->exec();
        NT_VERIFY2(res.has_value(), res ? "" : res.error());
    }
}

std::expected<muzaiten::native::SqliteDb, std::string> openReadOnly(const std::string &path)
{
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    return muzaiten::native::SqliteDb::open(path, opts);
}

std::int64_t groupFor(const muzaiten::native::SqliteDb &db, const std::string &path)
{
    auto query = db.prepare("SELECT content_group_id FROM files WHERE path = ?");
    if (!query) {
        NT_FAIL("missing content group for " + path + ": " + query.error());
    }
    query->bind(1, path);
    auto row = query->step();
    if (!row || !*row) {
        NT_FAIL("missing content group for " + path + ": " + (row ? std::string("no row") : row.error()));
    }
    return query->columnInt64(0);
}

std::string decodeHashFor(const muzaiten::native::SqliteDb &db, const std::string &path)
{
    auto query = db.prepare("SELECT decode_hash FROM files WHERE path = ?");
    if (!query) {
        NT_FAIL("missing decode hash for " + path + ": " + query.error());
    }
    query->bind(1, path);
    auto row = query->step();
    if (!row || !*row) {
        NT_FAIL("missing decode hash for " + path + ": " + (row ? std::string("no row") : row.error()));
    }
    return query->columnText(0);
}

std::vector<std::uint8_t> chromaprintFor(const muzaiten::native::SqliteDb &db, const std::string &path)
{
    auto query = db.prepare("SELECT chromaprint_fp FROM files WHERE path = ?");
    if (!query) {
        NT_FAIL("missing chromaprint for " + path + ": " + query.error());
    }
    query->bind(1, path);
    auto row = query->step();
    if (!row || !*row) {
        NT_FAIL("missing chromaprint for " + path + ": " + (row ? std::string("no row") : row.error()));
    }
    const auto view = query->columnBlobView(0);
    return std::vector<std::uint8_t>(view.begin(), view.end());
}

void replaceStoredFingerprint(muzaiten::native::SqliteDb &db, const std::string &path,
                              std::span<const std::uint8_t> fingerprint)
{
    auto query = db.prepare("UPDATE files SET chromaprint_fp = ? WHERE path = ?");
    NT_VERIFY(query.has_value());
    query->bindBlob(1, fingerprint);
    query->bind(2, path);
    auto res = query->exec();
    NT_VERIFY2(res.has_value(), res ? "" : res.error());
}

std::optional<double> optionalFeature(const muzaiten::native::SqliteDb &db, std::int64_t groupId, std::string_view column)
{
    auto query = db.prepare("SELECT " + std::string(column) + " FROM features WHERE content_group_id = ?");
    if (!query) {
        NT_FAIL("missing feature " + std::string(column) + " for group " + std::to_string(groupId) + ": " + query.error());
    }
    query->bind(1, groupId);
    auto row = query->step();
    if (!row || !*row) {
        NT_FAIL("missing feature " + std::string(column) + " for group " + std::to_string(groupId) + ": "
                + (row ? std::string("no row") : row.error()));
    }
    if (query->columnIsNull(0)) {
        return std::nullopt;
    }
    return query->columnDouble(0);
}

std::vector<std::string> featureRows(const muzaiten::native::SqliteDb &db)
{
    auto query = db.prepare(
        "SELECT content_group_id, tempo_bpm, loudness_lufs, onset_rate_hz, energy, version "
        "FROM features ORDER BY content_group_id");
    if (!query) {
        NT_FAIL(query.error());
    }
    std::vector<std::string> rows;
    while (true) {
        auto r = query->step();
        if (!r) {
            NT_FAIL(r.error());
        }
        if (!*r) break;
        std::vector<std::string> columns;
        for (int index = 0; index < 6; ++index) {
            columns.push_back(query->columnIsNull(index) ? std::string("NULL") : query->columnText(index));
        }
        rows.push_back(joinStrings(columns, "|"));
    }
    return rows;
}

int fileRowCount(const std::string &featuresPath)
{
    auto db = openReadOnly(featuresPath);
    if (!db) {
        NT_FAIL(db.error());
    }
    auto query = db->prepare("SELECT COUNT(*) FROM files");
    if (!query) {
        NT_FAIL(query.error());
    }
    auto row = query->step();
    if (!row || !*row) {
        NT_FAIL(row ? std::string("no row") : row.error());
    }
    return query->columnInt(0);
}

// Every identity and per-file scalar row of a store, one line each, values
// in their stored text form.
std::vector<std::string> storeSnapshot(const std::string &featuresPath)
{
    std::vector<std::string> rows;
    auto db = openReadOnly(featuresPath);
    if (!db) {
        NT_FAIL(db.error());
    }
    const std::array<const char *, 2> queries{
        "SELECT path, duration_ms, decode_hash, "
        "CASE WHEN chromaprint_fp IS NULL THEN NULL ELSE hex(chromaprint_fp) END, status "
        "FROM files ORDER BY path",
        "SELECT path, tempo_bpm, loudness_lufs, loudness_std_db, "
        "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
        "zero_crossing_rate, onset_rate_hz, energy, version "
        "FROM file_features ORDER BY path",
    };
    for (const char *sql : queries) {
        auto query = db->prepare(sql);
        if (!query) {
            NT_FAIL(query.error());
        }
        const int colCount = query->columnCount();
        while (true) {
            auto r = query->step();
            if (!r) {
                NT_FAIL(r.error());
            }
            if (!*r) break;
            std::vector<std::string> columns;
            for (int index = 0; index < colCount; ++index) {
                columns.push_back(query->columnIsNull(index) ? std::string("NULL") : query->columnText(index));
            }
            rows.push_back(joinStrings(columns, "|"));
        }
    }
    return rows;
}

double ffmpegIntegratedLufs(const std::string &path)
{
    std::string stdoutBytes;
    std::string stderrBytes;
    std::string error;
    const std::vector<std::string> args{
        "-hide_banner",
        "-nostats",
        "-i",
        path,
        "-vn",
        "-af",
        "aresample=22050,ebur128",
        "-f",
        "null",
        "-",
    };
    if (!runToolProcess("ffmpeg", args, &stdoutBytes, &stderrBytes, &error)) {
        NT_FAIL(error.empty() ? stderrBytes : error);
    }

    const std::regex integrated(R"(\bI:\s*(-?\d+(?:\.\d+)?)\s+LUFS)");
    std::optional<double> last;
    for (std::sregex_iterator it(stderrBytes.begin(), stderrBytes.end(), integrated), end; it != end; ++it) {
        last = std::stod((*it)[1].str());
    }
    if (!last.has_value()) {
        NT_FAIL("could not parse ebur128 output:\n" + stderrBytes);
    }
    return *last;
}

} // namespace

// Every run inherits a private profile, so one that names no settings file, or
// that refreshes the projection cache, never reaches the profile of the user.
void IndexerScanTest::initTestCase()
{
    NT_VERIFY(m_profile.isValid());
    for (const char *name : {"MUZAITEN_STORE_GENERATION", "MUZAITEN_DATA_DIR", "MUZAITEN_STATE_DIR",
                             "MUZAITEN_CACHE_DIR", "MUZAITEN_CONFIG_DIR"}) {
        ::unsetenv(name);
    }
    ::setenv("MUZAITEN_STATE_ROOT", m_profile.filePathString("profile").c_str(), 1);
}

void IndexerScanTest::generatedFixtureMatrixWritesSchemaV5Features()
{
    requireTool("ffmpeg");
    requireTool("fpcalc");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");

    const std::string sineFlac = (audioDir / "sine.flac").string();
    const std::string sineWav = (audioDir / "sine.wav").string();
    const std::string sineMp3 = (audioDir / "sine.mp3").string();
    const std::string padded = (audioDir / "padded.flac").string();
    const std::string click120 = (audioDir / "click-120.wav").string();
    const std::string click90 = (audioDir / "click-90.wav").string();
    const std::string pink = (audioDir / "pink.wav").string();
    const std::string silence = (audioDir / "near-silence.wav").string();

    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=30:sample_rate=44100", sineFlac});
    ffmpeg({"-i", sineFlac, sineWav});
    ffmpeg({"-i", sineFlac, "-b:a", "128k", sineMp3});
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=33:sample_rate=44100", padded});
    ffmpeg({"-f", "lavfi", "-i",
            "aevalsrc=(lt(mod(t\\,0.5)\\,0.002))*0.9:duration=30:sample_rate=44100",
            click120});
    ffmpeg({"-f", "lavfi", "-i",
            "aevalsrc=(lt(mod(t\\,0.6666667)\\,0.002))*0.9:duration=33:sample_rate=44100",
            click90});
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100", pink});
    ffmpeg({"-f", "lavfi", "-i",
            "sine=frequency=440:duration=12:sample_rate=44100",
            "-af", "volume=0.0001", silence});

    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {sineFlac, sineWav, sineMp3, padded, click120, click90, pink, silence});

    std::string progressLog;
    const Json first = runIndexer({
        "refresh",
        "--library",
        library,
        "--features",
        features,
        "--jobs",
        "2",
        "--progress=jsonl",
    }, &progressLog);
    NT_VERIFY2(progressLog.find("\"event\":\"progress\"") != std::string::npos, progressLog);
    const std::size_t groupingIndex = progressLog.find("\"phase\":\"grouping\"");
    const std::size_t featuresIndex = progressLog.find("\"phase\":\"features\"");
    NT_VERIFY2(groupingIndex != std::string::npos, progressLog);
    NT_VERIFY2(featuresIndex != std::string::npos && featuresIndex > groupingIndex, progressLog);
    const std::string afterFeatures = progressLog.substr(featuresIndex);
    NT_VERIFY2(afterFeatures.find("\"completed\":0") != std::string::npos
                   && afterFeatures.find("\"phase\":\"scalar-features\"") != std::string::npos,
               afterFeatures);
    NT_VERIFY(muzaiten::native::hasField(first, "feature_groups_processed"));
    NT_VERIFY(muzaiten::native::hasField(first, "features_written"));
    NT_VERIFY(muzaiten::native::hasField(first, "feature_groups_failed"));
    NT_VERIFY(muzaiten::native::getInt(first, "features_written") >= 6);
    NT_COMPARE(muzaiten::native::getInt(first, "feature_groups_failed"), 0);
    NT_COMPARE(muzaiten::native::getInt(first, "schema_version"), 5);
    NT_COMPARE(muzaiten::native::getInt(first, "scanned"), 8);
    NT_COMPARE(muzaiten::native::getInt(first, "skipped"), 0);
    NT_COMPARE(muzaiten::native::getInt(first, "failed"), 0);
    NT_COMPARE(muzaiten::native::getString(first, "dsp_version"), std::string(Dsp::kDspVersion));
    NT_VERIFY(muzaiten::native::hasField(first, "elapsed_secs"));
    const Json timings = muzaiten::native::getObjectOrEmpty(first, "timings");
    for (const std::string_view stage : {"decode", "hash", "dsp", "fp"}) {
        const Json stats = muzaiten::native::getObjectOrEmpty(timings, stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "total_ms"), stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "mean_ms"), stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "p50_ms"), stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "p95_ms"), stage);
    }
    const Json featureFillTimings = muzaiten::native::getObjectOrEmpty(first, "feature_fill_timings");
    for (const std::string_view stage : {"decode", "dsp"}) {
        const Json stats = muzaiten::native::getObjectOrEmpty(featureFillTimings, stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "total_ms"), stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "mean_ms"), stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "p50_ms"), stage);
        NT_VERIFY2(muzaiten::native::hasField(stats, "p95_ms"), stage);
    }
    NT_VERIFY(muzaiten::native::getInt(first, "featured_groups") >= 6);
    NT_COMPARE(muzaiten::native::getInt(first, "featured_fresh"),
               muzaiten::native::getInt(first, "featured_groups"));
    NT_COMPARE(muzaiten::native::getInt(first, "featured_stale"), 0);

    std::vector<std::string> beforeRows;
    {
        auto opened = openReadOnly(features);
        NT_VERIFY(opened.has_value());
        auto &db = *opened;

        // PF-1 contract: every successful file analysis persists its scalar
        // result immediately, not only whichever paths later become group
        // representatives. Optional scalar fields remain SQL NULL and the row
        // itself is still a fresh, final result.
        {
            auto fileFeatureCount = db.prepare("SELECT COUNT(*), SUM(version = ?) FROM file_features");
            NT_VERIFY(fileFeatureCount.has_value());
            fileFeatureCount->bind(1, std::string_view(Dsp::kDspVersion));
            auto row = fileFeatureCount->step();
            NT_VERIFY(row.has_value() && *row);
            NT_COMPARE(fileFeatureCount->columnInt(0), 8);
            NT_COMPARE(fileFeatureCount->columnInt(1), 8);

            auto silentFileFeatures = db.prepare(
                "SELECT tempo_bpm, loudness_lufs, energy, version "
                "FROM file_features WHERE path = ?");
            NT_VERIFY(silentFileFeatures.has_value());
            silentFileFeatures->bind(1, silence);
            auto sRow = silentFileFeatures->step();
            NT_VERIFY(sRow.has_value() && *sRow);
            NT_VERIFY(silentFileFeatures->columnIsNull(0));
            NT_VERIFY(silentFileFeatures->columnIsNull(1));
            NT_VERIFY(silentFileFeatures->columnIsNull(2));
            NT_COMPARE(silentFileFeatures->columnText(3), std::string(Dsp::kDspVersion));
        }

        for (const std::string &file : {sineFlac, sineWav, sineMp3, padded, click120, click90, pink, silence}) {
            const auto indexed = chromaprintFor(db, file);
            const auto fpcalc = fpcalcFingerprint(file);
            const auto indexedValues = decodeFingerprint(indexed);
            const auto fpcalcValues = decodeFingerprint(fpcalc);
            NT_VERIFY2(!indexedValues.empty(), file);
            NT_VERIFY2(!fpcalcValues.empty(), file);
            const double lengthRatio = static_cast<double>(indexedValues.size()) / static_cast<double>(fpcalcValues.size());
            NT_VERIFY2(lengthRatio >= 0.9 && lengthRatio <= 1.1,
                       file + " fingerprint length ratio " + std::to_string(lengthRatio));
            const double ber = bestBitErrorRate(indexed, fpcalc);
            NT_VERIFY2(ber < kFingerprintBerGate,
                       file + " BER " + std::to_string(ber));
        }

        const std::int64_t sineGroup = groupFor(db, sineFlac);
        NT_COMPARE(groupFor(db, sineWav), sineGroup);
        NT_COMPARE(groupFor(db, sineMp3), sineGroup);
        NT_VERIFY(groupFor(db, padded) != sineGroup);
        NT_COMPARE(decodeHashFor(db, sineFlac), decodeHashFor(db, sineWav));

        const std::int64_t click120Group = groupFor(db, click120);
        const std::int64_t click90Group = groupFor(db, click90);
        const std::optional<double> tempo120 = optionalFeature(db, click120Group, "tempo_bpm");
        const std::optional<double> tempo90 = optionalFeature(db, click90Group, "tempo_bpm");
        NT_VERIFY(tempo120.has_value());
        NT_VERIFY(tempo90.has_value());
        NT_VERIFY2(std::abs(*tempo120 - 120.0) <= 3.0,
                   "120 BPM fixture estimated " + std::to_string(*tempo120));
        NT_VERIFY2(std::abs(*tempo90 - 90.0) <= 3.0,
                   "90 BPM fixture estimated " + std::to_string(*tempo90));

        const std::optional<double> onset120 = optionalFeature(db, click120Group, "onset_rate_hz");
        NT_VERIFY(onset120.has_value());
        NT_VERIFY2(std::abs(*onset120 - 2.0) <= 0.4,
                   "120 BPM onset rate estimated " + std::to_string(*onset120));

        const std::int64_t pinkGroup = groupFor(db, pink);
        const std::optional<double> indexedPinkLufs = optionalFeature(db, pinkGroup, "loudness_lufs");
        NT_VERIFY(indexedPinkLufs.has_value());
        const double measuredPinkLufs = ffmpegIntegratedLufs(pink);
        NT_VERIFY2(std::abs(*indexedPinkLufs - measuredPinkLufs) <= 0.5,
                   "indexed " + std::to_string(*indexedPinkLufs) + " LUFS, ffmpeg ebur128 "
                       + std::to_string(measuredPinkLufs) + " LUFS");

        const std::int64_t silenceGroup = groupFor(db, silence);
        NT_VERIFY(!optionalFeature(db, silenceGroup, "tempo_bpm").has_value());
        NT_VERIFY(!optionalFeature(db, silenceGroup, "loudness_lufs").has_value());
        NT_VERIFY(!optionalFeature(db, silenceGroup, "energy").has_value());

        beforeRows = featureRows(db);
    }

    const Json second = runIndexer({
        "refresh",
        "--library",
        library,
        "--features",
        features,
        "--jobs",
        "2",
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(second, "scanned"), 0);
    NT_COMPARE(muzaiten::native::getInt(second, "skipped"), 8);

    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        NT_COMPARE(featureRows(*db), beforeRows);
    }

    const Json status = runIndexer({
        "status",
        "--features",
        features,
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(status, "schema_version"), 5);
    NT_COMPARE(muzaiten::native::getString(status, "dsp_version"), std::string(Dsp::kDspVersion));
    NT_COMPARE(muzaiten::native::getInt(status, "files"), 8);
    NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(status, "statuses"), "ok"), 8);
    NT_COMPARE(muzaiten::native::getInt(status, "featured_groups"),
               muzaiten::native::getInt(first, "featured_groups"));
    NT_COMPARE(muzaiten::native::getInt(status, "featured_fresh"),
               muzaiten::native::getInt(status, "featured_groups"));
    NT_COMPARE(muzaiten::native::getInt(status, "featured_stale"), 0);
}

// Claim: with no working ffmpeg the run stops, names it and records nothing,
// so the same songs are analyzed once it works.
void IndexerScanTest::decoderThatCannotRunLeavesSongsPending()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string tone = dir.filePathString("tone.wav");
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=10:sample_rate=44100", tone});
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {tone});
    const std::vector<std::string> arguments{
        "refresh", "--library", library, "--features", features,
        "--state", dir.filePathString("state.sqlite"), "--no-semantic", "--json"};

    NT_VERIFY(dir.mkpath("absent"));
    NT_VERIFY(dir.mkpath("broken"));
    const std::string broken = dir.filePathString("broken/ffmpeg");
    NT_VERIFY(nt::writeFile(broken, "#!/bin/sh\necho 'missing shared library' >&2\nexit 127\n"));
    NT_COMPARE(::chmod(broken.c_str(), 0700), 0);
    for (const std::string folder : {"absent", "broken"}) {
        nt::ProcessSpec spec;
        spec.executable = muzaitenIndexPath();
        spec.args = arguments;
        spec.args.insert(spec.args.begin(), "features");
        spec.env = {{"PATH", dir.filePathString(folder)}};
        const auto result = nt::runProcess(spec);
        NT_COMPARE(result.exitCode, 4);
        NT_VERIFY2(result.stderrData.contains("ffmpeg is needed to analyze songs"), result.stderrData);
        NT_COMPARE(fileRowCount(features), 0);
    }

    const Json repaired = runIndexer(arguments);
    NT_COMPARE(muzaiten::native::getInt(repaired, "scanned"), 1);
    NT_COMPARE(muzaiten::native::getInt(repaired, "failed"), 0);
}

void IndexerScanTest::groupIdsStayStableWhenLibraryGrows()
{
    requireTool("ffmpeg");
    requireTool("fpcalc");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");

    // The file added later sorts alphabetically FIRST: under renumber-style
    // regrouping it would claim id 1 and shift every existing group.
    const std::string tone = (audioDir / "m-tone.flac").string();
    const std::string click = (audioDir / "z-click.wav").string();
    const std::string added = (audioDir / "aaa-noise.wav").string();

    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=550:duration=12:sample_rate=44100", tone});
    ffmpeg({"-f", "lavfi", "-i",
            "aevalsrc=(lt(mod(t\\,0.5)\\,0.002))*0.9:duration=15:sample_rate=44100",
            click});

    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {tone, click});

    const std::vector<std::string> scanArgs{
        "refresh",
        "--library",
        library,
        "--features",
        features,
        "--json",
    };
    runIndexer(scanArgs);

    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        replaceStoredFingerprint(*db, tone, fpcalcFingerprint(tone));
        replaceStoredFingerprint(*db, click, fpcalcFingerprint(click));
    }

    std::int64_t toneGroup = -1;
    std::int64_t clickGroup = -1;
    std::vector<std::string> toneFeatureBefore;
    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        toneGroup = groupFor(*db, tone);
        clickGroup = groupFor(*db, click);
        NT_VERIFY(toneGroup != clickGroup);
        const std::string prefix = std::to_string(toneGroup) + "|";
        for (const std::string &row : featureRows(*db)) {
            if (row.starts_with(prefix)) {
                toneFeatureBefore.push_back(row);
            }
        }
    }
    NT_COMPARE(toneFeatureBefore.size(), 1u);

    // Plant embedder-owned rows the way tools/features-clap writes them; a
    // regroup must never orphan or misassociate these while their content
    // still exists.
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        std::string error;
        NT_VERIFY2(execSql(*db,
                           "CREATE TABLE IF NOT EXISTS embeddings("
                           " content_group_id INTEGER PRIMARY KEY,"
                           " model TEXT NOT NULL, version TEXT NOT NULL,"
                           " dim INTEGER NOT NULL, vector BLOB NOT NULL)",
                           &error),
                   error);
        NT_VERIFY2(execSql(*db,
                           "CREATE TABLE IF NOT EXISTS track_neighbors("
                           " content_group_id INTEGER NOT NULL,"
                           " neighbor_group_id INTEGER NOT NULL,"
                           " rank INTEGER NOT NULL, cosine REAL NOT NULL,"
                           " PRIMARY KEY(content_group_id, rank))",
                           &error),
                   error);
        NT_VERIFY2(execSql(*db,
                           "INSERT INTO semantic_generations("
                           "capability, model, checkpoint_sha256, feature_revision, vector_dim,"
                           " created_at, active) VALUES('clap', 'test-model', 'test-sha', 'v1', 2, 1, 1)",
                           &error),
                   error);
        const std::int64_t generationId = db->lastInsertRowId();
        {
            auto insert = db->prepare(
                "INSERT INTO embeddings(content_group_id, generation_id, dim, vector)"
                " VALUES(?, ?, 2, x'0000803f00000000')");
            NT_VERIFY(insert.has_value());
            insert->bind(1, toneGroup);
            insert->bind(2, generationId);
            auto res = insert->exec();
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
        }
        {
            auto neighbor = db->prepare(
                "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine,"
                " generation_id, algorithm_revision, top_k)"
                " VALUES(?, ?, 1, 0.5, ?, 'cosine-blockwise-v1', 1)");
            NT_VERIFY(neighbor.has_value());
            neighbor->bind(1, toneGroup);
            neighbor->bind(2, clickGroup);
            neighbor->bind(3, generationId);
            auto res = neighbor->exec();
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
        }
        // A one-file addition must not rebuild/delete stable components.
        // The full-regroup path deletes every group before reinserting it;
        // this trigger makes that accidental fallback a hard failure.
        NT_VERIFY2(execSql(*db,
                           "CREATE TRIGGER preserve_existing_groups BEFORE DELETE ON content_groups "
                           "WHEN OLD.id IN (" + std::to_string(toneGroup) + ", " + std::to_string(clickGroup) + ") "
                           "BEGIN SELECT RAISE(ABORT, 'stable group was rebuilt'); END",
                           &error),
                   error);
    }

    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100",
            added});
    {
        auto db = muzaiten::native::SqliteDb::open(library);
        NT_VERIFY(db.has_value());
        const auto stats = fileStats(added);
        auto insert = db->prepare(
            "INSERT INTO tracks(path, file_mtime, file_size, duration_ms, missing) "
            "VALUES(?, ?, ?, 210000, 0)");
        NT_VERIFY(insert.has_value());
        insert->bind(1, added);
        insert->bind(2, stats.first);
        insert->bind(3, stats.second);
        auto res = insert->exec();
        NT_VERIFY2(res.has_value(), res ? "" : res.error());
    }

    const Json grown = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getInt(grown, "scanned"), 1);
    NT_COMPARE(muzaiten::native::getInt(grown, "skipped"), 2);

    auto db = openReadOnly(features);
    NT_VERIFY(db.has_value());

    NT_COMPARE(groupFor(*db, tone), toneGroup);
    NT_COMPARE(groupFor(*db, click), clickGroup);
    const std::int64_t addedGroup = groupFor(*db, added);
    NT_VERIFY(addedGroup != toneGroup && addedGroup != clickGroup);

    std::vector<std::string> toneFeatureAfter;
    const std::string prefix = std::to_string(toneGroup) + "|";
    for (const std::string &row : featureRows(*db)) {
        if (row.starts_with(prefix)) {
            toneFeatureAfter.push_back(row);
        }
    }
    NT_COMPARE(toneFeatureAfter, toneFeatureBefore);

    {
        auto embedding = db->prepare(
            "SELECT g.model FROM embeddings e JOIN semantic_generations g ON g.id = e.generation_id"
            " WHERE e.content_group_id = ?");
        NT_VERIFY(embedding.has_value());
        embedding->bind(1, toneGroup);
        auto r = embedding->step();
        NT_VERIFY2(r.has_value() && *r, "planted embedding lost its group");
        NT_COMPARE(embedding->columnText(0), std::string("test-model"));
    }

    {
        auto neighbor = db->prepare(
            "SELECT neighbor_group_id FROM track_neighbors WHERE content_group_id = ?");
        NT_VERIFY(neighbor.has_value());
        neighbor->bind(1, toneGroup);
        auto r = neighbor->step();
        NT_VERIFY2(r.has_value() && *r, "planted neighbor row lost its group");
        NT_COMPARE(neighbor->columnInt64(0), clickGroup);
    }
}

void IndexerScanTest::incrementalRegroupSplitsAndMergesAffectedGroup()
{
    requireTool("ffmpeg");
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    const std::string original = (audioDir / "a-original.flac").string();
    const std::string copy = (audioDir / "b-copy.flac").string();
    const std::string stable = (audioDir / "z-stable.flac").string();

    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=8:sample_rate=44100", original});
    NT_VERIFY(nt::copyFile(original, copy));
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=11:amplitude=0.2:sample_rate=44100:seed=77",
            stable});

    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {original, copy, stable});
    const std::vector<std::string> scanArgs{
        "refresh", "--library", library,
        "--features", features, "--jobs",
        "1", "--json",
    };
    runIndexer(scanArgs);

    std::int64_t originalGroup = -1;
    std::int64_t stableGroup = -1;
    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        originalGroup = groupFor(*db, original);
        NT_COMPARE(groupFor(*db, copy), originalGroup);
        stableGroup = groupFor(*db, stable);
        NT_VERIFY(stableGroup != originalGroup);
    }

    // Protect the unrelated component: incremental split/merge may delete an
    // affected id that becomes orphaned, but it must never rebuild this one.
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec(
            "CREATE TRIGGER preserve_stable_group BEFORE DELETE ON content_groups "
            "WHEN OLD.id=" + std::to_string(stableGroup)
            + " BEGIN SELECT RAISE(ABORT, 'stable group was rebuilt'); END").has_value());
    }

    const auto markChanged = [&](const std::string &path) {
        auto db = muzaiten::native::SqliteDb::open(library);
        NT_VERIFY(db.has_value());
        auto update = db->prepare("UPDATE tracks SET file_mtime=file_mtime+1, file_size=? WHERE path=?");
        NT_VERIFY(update.has_value());
        update->bind(1, fileStats(path).second);
        update->bind(2, path);
        NT_VERIFY(update->exec().has_value());
        NT_COMPARE(db->changes(), 1);
    };

    // Changing one member can split a previously transitive component. The
    // untouched member keeps the stable id; the changed path gets a fresh id.
    std::error_code ec;
    NT_VERIFY(std::filesystem::remove(copy, ec) && !ec);
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=white:duration=13:amplitude=0.2:sample_rate=44100:seed=91",
            copy});
    markChanged(copy);
    const Json split = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getInt(split, "scanned"), 1);

    std::int64_t splitGroup = -1;
    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        NT_COMPARE(groupFor(*db, original), originalGroup);
        splitGroup = groupFor(*db, copy);
        NT_VERIFY(splitGroup != originalGroup);
        NT_COMPARE(groupFor(*db, stable), stableGroup);
        NT_COMPARE(muzaiten::native::getInt(split, "groups"), 3);
    }

    // Restoring exact decoded identity merges only the two affected groups;
    // the smaller surviving old id wins and the transient split id is swept.
    NT_VERIFY(std::filesystem::remove(copy, ec) && !ec);
    NT_VERIFY(nt::copyFile(original, copy));
    markChanged(copy);
    const Json merged = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getInt(merged, "scanned"), 1);
    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        NT_COMPARE(groupFor(*db, original), originalGroup);
        NT_COMPARE(groupFor(*db, copy), originalGroup);
        NT_COMPARE(groupFor(*db, stable), stableGroup);
        NT_COMPARE(muzaiten::native::getInt(merged, "groups"), 2);
        auto transient = db->prepare("SELECT COUNT(*) FROM content_groups WHERE id=?");
        NT_VERIFY(transient.has_value());
        transient->bind(1, splitGroup);
        auto r = transient->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(transient->columnInt(0), 0);
    }
}

// Claim: a song whose tags change keeps its group, so its sound comparison
// stays. New audio in the same file gets a new group and loses the old one.
void IndexerScanTest::retaggedSongKeepsItsGroup()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string song = dir.filePathString("song.flac");
    const std::string next = dir.filePathString("next.flac");
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=12:sample_rate=44100", song});
    const auto refresh = [&] {
        std::filesystem::remove(library);
        createLibrary(library, {song});
        return runIndexer({"refresh", "--library", library, "--features", features,
                           "--state", dir.filePathString("state.sqlite"), "--json"});
    };
    const auto count = [&](const std::string &table) {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        auto query = db->prepare("SELECT COUNT(*) FROM " + table);
        NT_VERIFY(query.has_value());
        NT_VERIFY(query->step().value_or(false));
        return query->columnInt(0);
    };
    const auto group = [&] {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        return groupFor(*db, song);
    };
    const auto replaceSong = [&](std::int64_t mtime) {
        std::filesystem::rename(next, song);
        NT_VERIFY(setFileMtime(song, mtime));
    };

    refresh();
    const std::int64_t original = group();
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        std::string error;
        NT_VERIFY2(execSql(*db,
            "INSERT INTO semantic_generations(id, capability, model, checkpoint_sha256, feature_revision,"
            " vector_dim, created_at, active) VALUES(1, 'clap', 'm', 'a', 'r', 2, 0, 1)", &error), error);
        NT_VERIFY2(execSql(*db, "INSERT INTO embeddings(content_group_id, generation_id, dim, vector)"
                                " VALUES(" + std::to_string(original) + ", 1, 2, x'00')", &error), error);
    }

    ffmpeg({"-i", song, "-c", "copy", "-metadata", "RATING=80", next});
    replaceSong(1'700'000'000);
    NT_COMPARE(muzaiten::native::getInt(refresh(), "scanned"), 1);
    NT_COMPARE(group(), original);
    NT_COMPARE(count("embeddings"), 1);
    NT_COMPARE(count("content_groups"), 1);
    NT_COMPARE(count("features"), 1);

    ffmpeg({"-f", "lavfi", "-i", "anoisesrc=color=pink:duration=20:amplitude=0.2:sample_rate=44100:seed=3", next});
    replaceSong(1'700'000'100);
    NT_COMPARE(muzaiten::native::getInt(refresh(), "scanned"), 1);
    NT_VERIFY(group() != original);
    NT_COMPARE(count("embeddings"), 0);
    NT_COMPARE(count("features"), 1);
}

// Claim: --force measures songs with a stored result again, replaces what is
// stored and keeps their group ids. Without it nothing is measured twice.
void IndexerScanTest::forceMeasuresKnownSongsAgain()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string first = dir.filePathString("first.wav");
    const std::string second = dir.filePathString("second.wav");
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=10:sample_rate=44100", first});
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=660:duration=15:sample_rate=44100", second});
    createLibrary(library, {first, second});
    std::vector<std::string> arguments{
        "refresh", "--library", library, "--features", features,
        "--state", dir.filePathString("state.sqlite"), "--json"};
    runIndexer(arguments);
    std::vector<std::string> measured;
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        measured = featureRows(*db);
        std::string error;
        NT_VERIFY2(execSql(*db, "UPDATE features SET energy = 9", &error), error);
        NT_VERIFY2(execSql(*db, "UPDATE file_features SET energy = 9", &error), error);
    }
    NT_COMPARE(muzaiten::native::getInt(runIndexer(arguments), "scanned"), 0);

    arguments.push_back("--force");
    // Results stay until new ones replace them, so a run that measures nothing loses none.
    {
        NT_VERIFY(dir.mkpath("absent"));
        nt::ProcessSpec spec;
        spec.executable = muzaitenIndexPath();
        spec.args = arguments;
        spec.args.insert(spec.args.begin(), "features");
        spec.args.push_back("--no-semantic");
        spec.env = {{"PATH", dir.filePathString("absent")}};
        NT_VERIFY(nt::runProcess(spec).exitCode != 0);
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        NT_COMPARE(featureRows(*db).size(), measured.size());
    }
    const Json forced = runIndexer(arguments);
    NT_COMPARE(muzaiten::native::getInt(forced, "scanned"), 2);
    NT_COMPARE(muzaiten::native::getInt(forced, "skipped"), 0);
    auto db = openReadOnly(features);
    NT_VERIFY(db.has_value());
    NT_COMPARE(featureRows(*db), measured);
}

void IndexerScanTest::unknownSchemaIsRefusedUntouched()
{
    for (const std::string version : {"999", "99999999999999999999", "five"}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string library = dir.filePathString("library.sqlite");
        const std::string features = dir.filePathString("features.sqlite");
        createLibrary(library, {});
        {
            auto db = muzaiten::native::SqliteDb::open(features);
            NT_VERIFY(db.has_value());
            std::string error;
            NT_VERIFY2(execSql(*db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", &error), error);
            NT_VERIFY2(execSql(*db, "INSERT INTO meta VALUES('schema_version', '" + version + "')", &error), error);
        }
        const auto before = muzaiten::native::readFileText(features);
        nt::ProcessSpec spec;
        spec.executable = muzaitenIndexPath();
        spec.args = {"features", "refresh", "--library", library, "--features", features,
                     "--state", dir.filePathString("state.sqlite"), "--no-semantic", "--json"};
        const auto result = nt::runProcess(spec);
        NT_VERIFY2(result.exitCode == 4, version + ": " + result.stderrData);
        NT_VERIFY2(muzaiten::native::readFileText(features) == before, version);
        NT_VERIFY2(!nt::fileExists(features + "-wal"), version);
    }
}

void IndexerScanTest::contentGroupLookupIsIndexed()
{
    // Resolving one radio pick asks which files share its content group. Without
    // an index that question is a full scan of `files`, which is what made
    // putting a pick in the queue cost more than choosing it. No audio is
    // needed: this is about the schema a refresh leaves behind.
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {});

    runIndexer({"refresh", "--library", library,
                "--features", features, "--progress=jsonl"});

    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        auto plan = db->prepare(
            "EXPLAIN QUERY PLAN SELECT path FROM files WHERE content_group_id = 1 ORDER BY path");
        NT_VERIFY(plan.has_value());
        auto r = plan->step();
        NT_VERIFY(r.has_value() && *r);
        const std::string detail = plan->columnText(3);
        // The planner names the index it chose; a scan says SCAN instead.
        NT_VERIFY2(detail.find("idx_files_content_group") != std::string::npos, detail);
    }
}

void IndexerScanTest::powerOptionsReportEffectiveJobs()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());

    const int cores = static_cast<int>(std::max<std::size_t>(1, std::thread::hardware_concurrency()));
    struct Case {
        std::string power;
        std::vector<std::string> extra;
        int expectedJobs;
    };
    const std::vector<Case> cases{
        {"background", {}, std::max(1, cores / 4)},
        {"balanced", {}, std::max(2, cores / 2)},
        {"turbo", {}, cores},
        {"background", {"--jobs", "3"}, 3},
    };

    for (const Case &item : cases) {
        std::vector<std::string> args{
            "refresh",
            "--stage",
            "features",
            "--features",
            dir.filePathString(item.power + joinStrings(item.extra, "") + ".sqlite"),
            "--power",
            item.power,
            "--json",
        };
        args.insert(args.end(), item.extra.begin(), item.extra.end());
        const Json result = runIndexer(args);
        NT_COMPARE(muzaiten::native::getString(result, "power"), item.power);
        NT_COMPARE(muzaiten::native::getInt(result, "jobs"), item.expectedJobs);
    }
}

void IndexerScanTest::cancelPersistsCompletedRowsAndRerunSkipsThem()
{
    requireTool("ffmpeg");
    requireTool("fpcalc");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");

    constexpr int kFiles = 4;
    constexpr int kCompleted = kFiles - 1;
    const auto tone = [](int index) {
        return "sine=frequency=" + std::to_string(330 + index * 70) + ":duration=10:sample_rate=44100";
    };
    std::vector<std::string> files;
    for (int index = 0; index < kFiles; ++index) {
        files.push_back((audioDir / ("cancel-" + std::to_string(index) + ".wav")).string());
    }
    for (int index = 0; index < kCompleted; ++index) {
        ffmpeg({"-f", "lavfi", "-i", tone(index), files[index]});
    }
    // The last file in path order is a FIFO nobody writes: the single worker
    // stalls opening it once the others complete, so the cancel always lands
    // mid-scan with exactly kCompleted analyzed files, however loaded the host.
    const std::string stalled = files.back();
    NT_COMPARE(::mkfifo(stalled.c_str(), 0600), 0);

    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, files);

    // An explicit state path and --no-semantic keep the invoking user's
    // settings from adding a provider phase or staging readers to the run.
    const std::vector<std::string> scanArgs{
        "refresh",
        "--library",
        library,
        "--features",
        features,
        "--state",
        dir.filePathString("state.sqlite"),
        "--no-semantic",
        "--jobs",
        "1",
        "--progress=jsonl",
    };

    nt::AsyncProcess process;
    // Runs before the AsyncProcess destructor kills an indexer a failed check left
    // running: opening the FIFO for writing hands its ffmpeg child EOF instead
    // of leaving it blocked forever on a FIFO nobody will open.
    const auto releaseStalledDecode = nt::makeScopeGuard([&stalled]() {
        const int fd = ::open(stalled.c_str(), O_WRONLY | O_NONBLOCK);
        if (fd >= 0) {
            ::close(fd);
        }
    });
    std::vector<std::string> fullArgs{"features"};
    fullArgs.insert(fullArgs.end(), scanArgs.begin(), scanArgs.end());
    fullArgs.push_back("--verbose");
    NT_VERIFY2(process.start(muzaitenIndexPath(), fullArgs), process.startError());
    NT_VERIFY2(process.waitForStarted(5000), process.startError());

    // --verbose reports each analyzed file on stderr as it is recorded.
    std::string progressBytes;
    std::string verboseBytes;
    const auto completedFiles = [&]() {
        int count = 0;
        for (int index = 0; index < kCompleted; ++index) {
            if (verboseBytes.find(files[index] + '\n') != std::string::npos) {
                ++count;
            }
        }
        return count;
    };
    const auto startTime = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - startTime < std::chrono::seconds(120)
           && !process.hasFinished()
           && completedFiles() < kCompleted) {
        (void)process.waitForReadyReadStderr(1000);
        verboseBytes += process.readAllStandardError();
        progressBytes += process.readAllStandardOutput();
    }
    NT_VERIFY2(completedFiles() == kCompleted, verboseBytes + progressBytes);

    NT_VERIFY(process.sendSignal(SIGTERM));
    NT_VERIFY2(process.waitForFinished(120000), process.startError());
    progressBytes += process.readAllStandardOutput();
    NT_VERIFY(process.exitedNormally());
    NT_COMPARE(process.exitCode(), 130);

    const Json canceled = parseJsonlResult(progressBytes);
    NT_VERIFY2(muzaiten::native::getBool(canceled, "canceled"), progressBytes);
    NT_COMPARE(muzaiten::native::getInt(canceled, "scanned"), kCompleted);
    const int persisted = fileRowCount(features);
    NT_COMPARE(persisted, kCompleted);

    std::error_code ec;
    NT_VERIFY(std::filesystem::remove(stalled, ec) && !ec);
    ffmpeg({"-f", "lavfi", "-i", tone(kCompleted), stalled});
    const Json rerun = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getBool(rerun, "canceled"), false);
    NT_COMPARE(muzaiten::native::getInt(rerun, "skipped"), persisted);
    NT_COMPARE(muzaiten::native::getInt(rerun, "scanned"), static_cast<int>(files.size()) - persisted);
}

// Claim: a store that refuses a write, as on a full disk, ends the run with an
// error message and exit 4 in both decode phases. Rejects an abort.
void IndexerScanTest::storeWriteErrorsAreReported()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    std::vector<std::string> files;
    for (int index = 0; index < 6; ++index) {
        files.push_back(dir.filePathString("tone-" + std::to_string(index) + ".wav"));
        ffmpeg({"-f", "lavfi", "-i",
                "sine=frequency=440:sample_rate=44100:duration=" + std::to_string(5 + 4 * index), files.back()});
    }
    const std::string library = dir.filePathString("library.sqlite");
    const std::string empty = dir.filePathString("empty.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, files);
    createLibrary(empty, {});
    const auto arguments = [&](const std::string &source) {
        return std::vector<std::string>{
            "refresh", "--library", source, "--features", features,
            "--state", dir.filePathString("state.sqlite"), "--no-semantic", "--jobs", "4", "--json"};
    };
    const auto change = [&](const std::string &sql) {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        std::string error;
        NT_VERIFY2(execSql(*db, sql, &error), error);
    };
    const auto refused = [&] {
        const auto result = nt::runProcess([&] {
            nt::ProcessSpec spec;
            spec.executable = muzaitenIndexPath();
            spec.args = arguments(library);
            spec.args.insert(spec.args.begin(), "features");
            return spec;
        }(), 60'000);
        NT_COMPARE(result.termSignal, 0);
        NT_COMPARE(result.exitCode, 4);
        NT_VERIFY2(result.stderrData.contains("no room left"), result.stderrData);
    };

    runIndexer(arguments(empty));
    {
        change("CREATE TRIGGER refuse BEFORE INSERT ON files BEGIN SELECT RAISE(ABORT, 'no room left'); END");
        refused();
        change("DROP TRIGGER refuse");
        NT_COMPARE(fileRowCount(features), 0);
    }

    NT_COMPARE(muzaiten::native::getInt(runIndexer(arguments(library)), "scanned"), 6);
    change("DELETE FROM features");
    change("DELETE FROM file_features");
    change("CREATE TRIGGER refuse BEFORE INSERT ON features BEGIN SELECT RAISE(ABORT, 'no room left'); END");
    refused();
    change("DROP TRIGGER refuse");
    runIndexer(arguments(library));
    auto db = openReadOnly(features);
    NT_VERIFY(db.has_value());
    NT_COMPARE(featureRows(*db).size(), std::size_t{6});
}

void IndexerScanTest::incrementalRescanPreservesFeatureRows()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");

    // Synthetic steady signals produce chromaprints degenerate enough to
    // BER-match each other (even 440 vs 660 sines), so distinct durations
    // beyond the +/-2 s grouping bucket are what guarantee separate groups.
    const std::string toneA = (audioDir / "tone-a.wav").string();
    const std::string toneB = (audioDir / "tone-b.wav").string();
    const std::string added = (audioDir / "tone-added.wav").string();
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=10:sample_rate=44100", toneA});
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=660:duration=15:sample_rate=44100", toneB});

    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {toneA, toneB});

    const std::vector<std::string> scanArgs{
        "refresh",
        "--library",
        library,
        "--features",
        features,
        "--json",
    };
    const Json first = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getInt(first, "scanned"), 2);

    std::int64_t toneAGroup = -1;
    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        toneAGroup = groupFor(*db, toneA);
    }

    // Plant a sentinel in toneA's feature row: incremental rescans must keep
    // the row (freshness is keyed on the dsp version), not wipe + recompute.
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        auto update = db->prepare("UPDATE features SET tempo_bpm = 999.5 WHERE content_group_id = ?");
        NT_VERIFY(update.has_value());
        update->bind(1, toneAGroup);
        auto res = update->exec();
        NT_VERIFY2(res.has_value(), res ? "" : res.error());
    }

    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=20:amplitude=0.2:sample_rate=44100", added});
    {
        auto db = muzaiten::native::SqliteDb::open(library);
        NT_VERIFY(db.has_value());
        const auto stats = fileStats(added);
        auto insert = db->prepare(
            "INSERT INTO tracks(path, file_mtime, file_size, duration_ms, missing) "
            "VALUES(?, ?, ?, 210000, 0)");
        NT_VERIFY(insert.has_value());
        insert->bind(1, added);
        insert->bind(2, stats.first);
        insert->bind(3, stats.second);
        auto res = insert->exec();
        NT_VERIFY2(res.has_value(), res ? "" : res.error());
    }

    const Json second = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getInt(second, "scanned"), 1);
    NT_COMPARE(muzaiten::native::getInt(second, "skipped"), 2);

    const Json third = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getInt(third, "scanned"), 0);

    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        const std::optional<double> tempo = optionalFeature(*db, toneAGroup, "tempo_bpm");
        NT_VERIFY2(tempo.has_value(), "sentinel feature row was wiped by a rescan");
        NT_COMPARE(*tempo, 999.5);
        const std::int64_t addedGroup = groupFor(*db, added);
        NT_VERIFY(addedGroup != toneAGroup);
        {
            auto count = db->prepare("SELECT COUNT(*) FROM features");
            NT_VERIFY(count.has_value());
            auto r = count->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(count->columnInt(0), 3);
        }
        // The no-op third run must not clobber the incremental run's summary.
        {
            auto meta = db->prepare("SELECT value FROM meta WHERE key = 'last_scan_scanned'");
            NT_VERIFY(meta.has_value());
            auto r = meta->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(meta->columnText(0), std::string("1"));
        }
    }
}

// Claim: a song that cannot be read keeps its stored results, counts as failed
// and is tried again once it can be read. Rejects storing a failure for it.
void IndexerScanTest::unavailableSongsKeepTheirResults()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("drive"));
    const std::filesystem::path drive = dir.filePath("drive");
    const std::string first = (drive / "first.wav").string();
    const std::string second = (drive / "second.wav").string();
    const std::string added = (drive / "added.wav").string();
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=10:sample_rate=44100", first});
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=660:duration=15:sample_rate=44100", second});
    const std::string library = dir.filePathString("library.sqlite");
    const std::string state = dir.filePathString("state.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {first, second});
    for (const std::string staging : {"0", "64M"}) {
        const std::vector<std::string> arguments{
            "refresh", "--library", library, "--features", features, "--state", state,
            "--staging-bytes", staging, "--json"};
        runIndexer(arguments);
        const auto stored = storeSnapshot(features);
        const auto results = [&] {
            auto db = openReadOnly(features);
            NT_VERIFY(db.has_value());
            return featureRows(*db);
        };
        const auto groups = results();
        NT_COMPARE(groups.size(), std::size_t{2});

        std::filesystem::rename(drive, dir.filePath("unmounted"));
        const Json unmounted = runIndexer(arguments);
        std::filesystem::rename(dir.filePath("unmounted"), drive);
        NT_COMPARE(storeSnapshot(features), stored);
        NT_COMPARE(results(), groups);
        NT_COMPARE(muzaiten::native::getInt(unmounted, "scanned"), 2);
        NT_COMPARE(muzaiten::native::getInt(unmounted, "failed"), 2);

        const Json mounted = runIndexer(arguments);
        NT_COMPARE(muzaiten::native::getInt(mounted, "failed"), 0);
        NT_COMPARE(storeSnapshot(features), stored);
        NT_COMPARE(results(), groups);
    }

    // A song that was never analyzed gets no row while it cannot be read.
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=550:duration=20:sample_rate=44100", added});
    NT_VERIFY(std::filesystem::remove(library));
    createLibrary(library, {first, second, added});
    const std::vector<std::string> arguments{
        "refresh", "--library", library, "--features", features, "--state", state, "--json"};
    std::filesystem::rename(added, dir.filePath("added.wav"));
    NT_COMPARE(muzaiten::native::getInt(runIndexer(arguments), "failed"), 1);
    NT_COMPARE(fileRowCount(features), 2);
    std::filesystem::rename(dir.filePath("added.wav"), added);
    NT_COMPARE(muzaiten::native::getInt(runIndexer(arguments), "failed"), 0);
    NT_COMPARE(fileRowCount(features), 3);
}

// Claim: a song whose decoder never finishes counts as failed, stores nothing
// and is analyzed once the decoder answers again, from staged bytes as well.
void IndexerScanTest::stalledSongIsTriedAgain()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string tone = dir.filePathString("tone.wav");
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=10:sample_rate=44100", tone});
    const std::string library = dir.filePathString("library.sqlite");
    createLibrary(library, {tone});
    NT_VERIFY(dir.mkpath("stalled"));
    const std::string stalled = dir.filePathString("stalled/ffmpeg");
    NT_VERIFY(nt::writeFile(stalled, "#!/bin/sh\nPATH=${PATH#*:}\n"
                                     "case \"$*\" in *-version*) exec ffmpeg \"$@\";; esac\nexec sleep 60\n"));
    NT_COMPARE(::chmod(stalled.c_str(), 0700), 0);

    for (const std::string staging : {"0", "64M"}) {
        const std::string features = dir.filePathString("features-" + staging + ".sqlite");
        const std::vector<std::string> arguments{
            "refresh", "--library", library, "--features", features, "--state",
            dir.filePathString("state.sqlite"), "--staging-bytes", staging, "--no-semantic", "--json"};
        nt::ProcessSpec spec;
        spec.executable = muzaitenIndexPath();
        spec.args = arguments;
        spec.args.insert(spec.args.begin(), "features");
        spec.env = {{"PATH", dir.filePathString("stalled") + ":" + std::getenv("PATH")},
                    {"MUZAITEN_TEST_DECODE_TIMEOUT_MS", "300"}};
        const auto result = nt::runProcess(spec);
        NT_VERIFY2(result.exitCode == 0, result.stderrData);
        const auto report = muzaiten::native::parseJsonObject(result.stdoutData);
        NT_VERIFY(report.has_value());
        NT_COMPARE(muzaiten::native::getInt(*report, "failed"), 1);
        NT_COMPARE(fileRowCount(features), 0);

        const Json repaired = runIndexer(arguments);
        NT_COMPARE(muzaiten::native::getInt(repaired, "scanned"), 1);
        NT_COMPARE(muzaiten::native::getInt(repaired, "failed"), 0);
        NT_COMPARE(fileRowCount(features), 1);
    }
}

// Claim: a store from before failures were verified gets one more attempt at
// its recorded failures. A damaged file is then skipped again.
void IndexerScanTest::recordedFailuresAreRetriedOnce()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string tone = dir.filePathString("tone.wav");
    const std::string damaged = dir.filePathString("damaged.wav");
    ffmpeg({"-f", "lavfi", "-i", "sine=frequency=440:duration=10:sample_rate=44100", tone});
    NT_VERIFY(nt::writeFile(damaged, "not audio"));
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {tone, damaged});
    const std::vector<std::string> arguments{
        "refresh", "--library", library, "--features", features,
        "--state", dir.filePathString("state.sqlite"), "--json"};
    const Json first = runIndexer(arguments);
    NT_COMPARE(muzaiten::native::getInt(first, "scanned"), 2);
    NT_COMPARE(muzaiten::native::getInt(first, "failed"), 1);
    NT_COMPARE(muzaiten::native::getInt(runIndexer(arguments), "scanned"), 0);
    const auto stored = storeSnapshot(features);

    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        std::string error;
        NT_VERIFY2(execSql(*db, "UPDATE files SET status = 'decode_failed', duration_ms = NULL, decode_hash = NULL,"
                                " chromaprint_fp = NULL, content_group_id = NULL", &error), error);
        NT_VERIFY2(execSql(*db, "DELETE FROM meta WHERE key = 'decode_failures_verified'", &error), error);
    }
    const Json retried = runIndexer(arguments);
    NT_COMPARE(muzaiten::native::getInt(retried, "scanned"), 2);
    NT_COMPARE(muzaiten::native::getInt(retried, "failed"), 1);
    NT_COMPARE(storeSnapshot(features), stored);
    NT_COMPARE(muzaiten::native::getInt(runIndexer(arguments), "scanned"), 0);
}

void IndexerScanTest::featurePhaseProgressAndStaleDenom()
{
    requireTool("ffmpeg");
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");

    // Distinct duration + timbre so content grouping yields enough separate groups.
    const std::vector<std::string> sources{
        "aevalsrc=(lt(mod(t\\,0.5)\\,0.002))*0.9:duration=6:sample_rate=44100",
        "aevalsrc=(lt(mod(t\\,0.6666667)\\,0.002))*0.9:duration=8:sample_rate=44100",
        "aevalsrc=(lt(mod(t\\,0.4)\\,0.002))*0.9:duration=10:sample_rate=44100",
        "anoisesrc=color=pink:duration=5:amplitude=0.2:sample_rate=44100:seed=41",
        "anoisesrc=color=brown:duration=9:amplitude=0.2:sample_rate=44100:seed=42",
        "sine=frequency=440:duration=7:sample_rate=44100",
    };
    std::vector<std::string> paths;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const std::string path = (audioDir / ("item" + std::to_string(i) + ".wav")).string();
        ffmpeg({"-f", "lavfi", "-i", sources[i], path});
        paths.push_back(path);
    }

    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, paths);

    const Json first = runIndexer({
        "refresh",
        "--library",
        library,
        "--features",
        features,
        "--jobs",
        "1",
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(first, "scanned"), static_cast<int>(sources.size()));
    NT_COMPARE(muzaiten::native::getBool(first, "canceled"), false);

    std::vector<std::int64_t> groupIds;
    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        auto query = db->prepare("SELECT content_group_id FROM features ORDER BY content_group_id");
        NT_VERIFY(query.has_value());
        while (true) {
            auto r = query->step();
            NT_VERIFY(r.has_value());
            if (!*r) break;
            groupIds.push_back(query->columnInt64(0));
        }
    }
    // Need missing + older + NULL + at least one fresh remaining.
    NT_VERIFY2(groupIds.size() >= 4,
               "expected >=4 content groups, got " + std::to_string(groupIds.size()));
    const int totalGroups = static_cast<int>(groupIds.size());
    const int expectedStale = 3;

    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        {
            auto del = db->prepare("DELETE FROM features WHERE content_group_id = ?");
            NT_VERIFY(del.has_value());
            del->bind(1, groupIds[0]);
            auto res = del->exec();
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
        }
        {
            auto stale = db->prepare("UPDATE features SET version = '0' WHERE content_group_id = ?");
            NT_VERIFY(stale.has_value());
            stale->bind(1, groupIds[1]);
            auto res = stale->exec();
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
        }
        // Schema is NOT NULL; empty version is the null-ish stale stand-in
        // (true SQL NULL only appears via LEFT JOIN on a missing row).
        {
            auto emptyVersion = db->prepare("UPDATE features SET version = '' WHERE content_group_id = ?");
            NT_VERIFY(emptyVersion.has_value());
            emptyVersion->bind(1, groupIds[2]);
            auto res = emptyVersion->exec();
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
        }
    }

    const Json staleStatus = runIndexer({
        "status",
        "--features",
        features,
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(staleStatus, "featured_groups"), totalGroups - 1);
    NT_COMPARE(muzaiten::native::getInt(staleStatus, "featured_fresh"), totalGroups - expectedStale);
    NT_COMPARE(muzaiten::native::getInt(staleStatus, "featured_stale"), expectedStale - 1);

    std::string progressLog;
    const Json refresh = runIndexer({
        "refresh",
        "--library",
        library,
        "--features",
        features,
        "--stage",
        "features",
        "--jobs",
        "2",
        "--progress=jsonl",
    }, &progressLog);
    const std::size_t featuresIndex = progressLog.find("\"phase\":\"features\"");
    NT_VERIFY2(featuresIndex != std::string::npos, progressLog);
    const std::string afterFeatures = progressLog.substr(featuresIndex);
    NT_VERIFY2(afterFeatures.find("\"completed\":0") != std::string::npos
                   && afterFeatures.find("\"total\":" + std::to_string(expectedStale)) != std::string::npos,
               afterFeatures);
    NT_COMPARE(muzaiten::native::getInt(refresh, "feature_groups_processed"), expectedStale);
    NT_COMPARE(muzaiten::native::getInt(refresh, "features_written"), expectedStale);
    NT_COMPARE(muzaiten::native::getInt(refresh, "feature_groups_failed"), 0);
    NT_COMPARE(muzaiten::native::getBool(refresh, "canceled"), false);
    NT_COMPARE(muzaiten::native::getInt(refresh, "featured_fresh"), totalGroups);
    NT_COMPARE(muzaiten::native::getInt(refresh, "featured_stale"), 0);

    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        {
            auto count = db->prepare("SELECT COUNT(*) FROM features");
            NT_VERIFY(count.has_value());
            auto r = count->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(count->columnInt(0), totalGroups);
        }
        {
            auto versions = db->prepare("SELECT COUNT(*) FROM features WHERE version = ?");
            NT_VERIFY(versions.has_value());
            versions->bind(1, std::string_view(Dsp::kDspVersion));
            auto r = versions->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(versions->columnInt(0), totalGroups);
        }
    }
}

namespace {

constexpr int kCopyCancelItems = 4;

nt::TempDir createCancellationFixtureDir()
{
    const char *evidenceRoot = std::getenv("MUZAITEN_TEST_EVIDENCE_DIR");
    const std::string prefix = std::string(nt::currentCaseName()) + "-"
        + std::string(nt::currentRowName()) + "-";
    if (evidenceRoot != nullptr && evidenceRoot[0] != '\0') {
        auto dir = nt::TempDir::createIn(std::filesystem::path(evidenceRoot), prefix);
        dir.setAutoRemove(false);
        std::cerr << "Retained fixture: " << dir.pathString() << "\n";
        return dir;
    }
    return nt::TempDir(prefix);
}

void recordCancellationEvidence(const nt::TempDir &dir, std::string_view name,
                                std::string_view bytes)
{
    if (dir.autoRemove()) {
        return;
    }
    NT_VERIFY(dir.writeFile(name, bytes));
}

void snapshotCancellationStore(const nt::TempDir &dir, std::string_view name)
{
    if (!dir.autoRemove()) {
        NT_VERIFY(nt::copyFile(dir.filePath("features.sqlite"), dir.filePath(name), true));
    }
}

std::vector<std::string> featureCopyArguments(const nt::TempDir &dir, const std::string &output)
{
    return {
        "refresh",
        "--library", dir.filePathString("library.sqlite"),
        "--features", dir.filePathString("features.sqlite"),
        "--state", dir.filePathString("state.sqlite"),
        "--stage", "features",
        "--jobs", "2",
        "--no-semantic", output,
    };
}

void prepareFeatureCopyFixture(const nt::TempDir &dir)
{
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioPath = dir.filePath("audio");
    std::vector<std::string> paths;
    for (int index = 0; index < kCopyCancelItems; ++index) {
        const std::string path = (audioPath / ("copy-" + std::to_string(index) + ".wav")).string();
        // Duration buckets keep each synthetic tone in a distinct group.
        ffmpeg({"-f", "lavfi", "-i",
                "sine=frequency=" + std::to_string(220 + index * 37)
                    + ":duration=" + std::to_string(20 + index * 3) + ":sample_rate=44100",
                path});
        paths.push_back(path);
    }
    createLibrary(dir.filePathString("library.sqlite"), paths);
    std::vector<std::string> setupArgs = featureCopyArguments(dir, "--json");
    auto stageIt = std::ranges::find(setupArgs, std::string_view("--stage"));
    NT_VERIFY(stageIt != setupArgs.end() && (stageIt + 1) != setupArgs.end());
    *(stageIt + 1) = "all";
    const Json setup = runIndexer(setupArgs);
    recordCancellationEvidence(dir, "setup.json", muzaiten::native::dumpJson(setup, 2));
    NT_COMPARE(muzaiten::native::getInt(setup, "scanned"), kCopyCancelItems);
    NT_COMPARE(muzaiten::native::getInt(setup, "featured_fresh"), kCopyCancelItems);

    {
        auto db = muzaiten::native::SqliteDb::open(dir.filePathString("features.sqlite"));
        NT_VERIFY(db.has_value());
        {
            auto query = db->prepare(
                "SELECT COUNT(*) FROM (SELECT MIN(path) AS path FROM files "
                "WHERE status='ok' AND content_group_id IS NOT NULL GROUP BY content_group_id) reps "
                "JOIN file_features ff ON ff.path=reps.path WHERE ff.version=?");
            NT_VERIFY(query.has_value());
            query->bind(1, std::string_view(Dsp::kDspVersion));
            auto r = query->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(query->columnInt(0), kCopyCancelItems);
        }
        NT_VERIFY(db->exec("UPDATE features SET version='0'").has_value());
    }
    // Missing source paths make a decode fallback fail, so success proves the
    // durable group writes came from the fresh per-file cache.
    std::error_code ec;
    std::filesystem::rename(audioPath, dir.filePath("input-audio"), ec);
    NT_VERIFY(!ec);
    snapshotCancellationStore(dir, "before.sqlite");
}

void cancelAtCheckpoint(const nt::TempDir &dir, const std::string &checkpoint,
                        const std::string &output, std::string &stdoutBytes)
{
    nt::AsyncProcess process;
    const std::string fixture = (nt::executableDir() / "features_cancel_fixture").string();
    NT_VERIFY2(process.start(fixture, featureCopyArguments(dir, output),
                             {{"MUZAITEN_TEST_CHECKPOINT", checkpoint}}),
               process.startError());
    NT_VERIFY2(process.waitForStarted(5000), process.startError());

    std::string stderrBytes;
    const std::string marker = "checkpoint " + checkpoint + '\n';
    const auto startTime = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - startTime < std::chrono::milliseconds(5000)
           && !process.hasFinished()
           && stderrBytes.find(marker) == std::string::npos) {
        (void)process.waitForReadyReadStderr(100);
        stderrBytes += process.readAllStandardError();
    }
    stdoutBytes += process.readAllStandardOutput();
    if (stderrBytes.find(marker) == std::string::npos) {
        recordCancellationEvidence(dir, "cancel.stdout", stdoutBytes);
        recordCancellationEvidence(dir, "cancel.stderr", stderrBytes);
        NT_FAIL(stderrBytes + stdoutBytes);
    }
    NT_VERIFY(process.sendSignal(SIGTERM));
    const bool finished = process.waitForFinished(5000);
    stdoutBytes += process.readAllStandardOutput();
    stderrBytes += process.readAllStandardError();
    recordCancellationEvidence(dir, "cancel.stdout", stdoutBytes);
    recordCancellationEvidence(dir, "cancel.stderr", stderrBytes);
    NT_VERIFY2(finished, process.startError());
    NT_VERIFY(process.exitedNormally());
    NT_COMPARE(process.exitCode(), 130);
    snapshotCancellationStore(dir, "canceled.sqlite");
}

void checkFeatureInventory(const nt::TempDir &dir, int freshCount, int staleCount)
{
    auto db = openReadOnly(dir.filePathString("features.sqlite"));
    NT_VERIFY(db.has_value());
    {
        auto query = db->prepare("SELECT COUNT(*) FROM features WHERE version=?");
        NT_VERIFY(query.has_value());
        query->bind(1, std::string_view(Dsp::kDspVersion));
        auto r = query->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(query->columnInt(0), freshCount);
    }
    {
        auto query = db->prepare("SELECT COUNT(*) FROM features WHERE version='0'");
        NT_VERIFY(query.has_value());
        auto r = query->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(query->columnInt(0), staleCount);
    }
}

void checkCancellationJsonl(std::string_view bytes, int completed)
{
    std::string requestId;
    int terminalEvents = 0;
    int lastCompleted = -1;
    const std::string_view trimmed = muzaiten::native::trim(bytes);
    for (std::string_view line : muzaiten::native::split(trimmed, '\n', true)) {
        const Json event = parseJsonObjectChecked(line);
        NT_COMPARE(muzaiten::native::getInt(event, "protocol_version"), 1);
        const std::string id = muzaiten::native::getString(event, "request_id");
        NT_VERIFY(!id.empty());
        if (requestId.empty()) {
            requestId = id;
        }
        NT_COMPARE(id, requestId);
        // A result is terminal; diagnostics never enter the JSONL stream.
        NT_COMPARE(terminalEvents, 0);
        const std::string type = muzaiten::native::getString(event, "event");
        NT_VERIFY(type == "phase" || type == "progress" || type == "result");
        if (type == "progress") {
            NT_COMPARE(muzaiten::native::getString(event, "phase"), std::string("scalar-features"));
            NT_COMPARE(muzaiten::native::getString(event, "unit"), std::string("groups"));
            NT_COMPARE(muzaiten::native::getInt(event, "total"), kCopyCancelItems);
            lastCompleted = muzaiten::native::getInt(event, "completed");
        } else if (type == "result") {
            ++terminalEvents;
        }
    }
    NT_COMPARE(terminalEvents, 1);
    NT_COMPARE(lastCompleted, completed);
}

} // namespace

void IndexerScanTest::featurePhaseCancelPreservesWrittenRows()
{
    requireTool("ffmpeg");
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));
    nt::TempDir dir = createCancellationFixtureDir();
    NT_VERIFY(dir.isValid());
    prepareFeatureCopyFixture(dir);

    std::string progressBytes;
    cancelAtCheckpoint(dir, "feature-copy:1", "--progress=jsonl", progressBytes);
    checkCancellationJsonl(progressBytes, 1);
    const Json canceled = parseJsonlResult(progressBytes);
    NT_VERIFY2(muzaiten::native::getBool(canceled, "canceled"), progressBytes);
    const int written = muzaiten::native::getInt(canceled, "features_written");
    NT_COMPARE(written, 1);
    NT_VERIFY(written < kCopyCancelItems);
    NT_COMPARE(muzaiten::native::getInt(canceled, "feature_groups_processed"), written);
    NT_COMPARE(muzaiten::native::getInt(canceled, "feature_groups_failed"), 0);
    NT_COMPARE(muzaiten::native::getInt(canceled, "featured_fresh"), written);
    NT_COMPARE(muzaiten::native::getInt(canceled, "featured_stale"), kCopyCancelItems - written);
    checkFeatureInventory(dir, written, kCopyCancelItems - written);

    std::string resumeBytes;
    const Json resume = runIndexer(featureCopyArguments(dir, "--progress=jsonl"), &resumeBytes);
    recordCancellationEvidence(dir, "resume.jsonl", resumeBytes);
    snapshotCancellationStore(dir, "resumed.sqlite");
    const std::size_t resumeFeatures = resumeBytes.find("\"phase\":\"features\"");
    NT_VERIFY2(resumeFeatures != std::string::npos, resumeBytes);
    const std::string afterResume = resumeBytes.substr(resumeFeatures);
    const std::regex zeroProgress(R"("completed":0.*"event":"progress".*"total":(\d+))");
    std::smatch match;
    NT_VERIFY2(std::regex_search(afterResume, match, zeroProgress), resumeBytes);
    NT_COMPARE(std::stoi(match[1].str()), kCopyCancelItems - written);
    NT_COMPARE(muzaiten::native::getInt(resume, "feature_groups_processed"), kCopyCancelItems - written);
    NT_COMPARE(muzaiten::native::getInt(resume, "features_written"), kCopyCancelItems - written);
    NT_COMPARE(muzaiten::native::getInt(resume, "feature_groups_failed"), 0);
    NT_COMPARE(muzaiten::native::getBool(resume, "canceled"), false);
    NT_COMPARE(muzaiten::native::getInt(resume, "featured_fresh"), kCopyCancelItems);
    NT_COMPARE(muzaiten::native::getInt(resume, "featured_stale"), 0);
    checkFeatureInventory(dir, kCopyCancelItems, 0);
}

void IndexerScanTest::lateNativeCompletionCancelReportsCanceled_data()
{
    nt::addRow("json", std::string("--json"));
    nt::addRow("jsonl", std::string("--progress=jsonl"));
}

void IndexerScanTest::lateNativeCompletionCancelReportsCanceled()
{
    const std::string output = nt::fetch<std::string>();
    requireTool("ffmpeg");
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));
    nt::TempDir dir = createCancellationFixtureDir();
    NT_VERIFY(dir.isValid());
    prepareFeatureCopyFixture(dir);

    std::string bytes;
    cancelAtCheckpoint(dir, "native-complete:0", output, bytes);
    if (output == "--progress=jsonl") {
        checkCancellationJsonl(bytes, kCopyCancelItems);
    }
    const Json result = output == "--json"
        ? parseJsonObjectChecked(bytes) : parseJsonlResult(bytes);
    NT_VERIFY2(muzaiten::native::getBool(result, "canceled"), bytes);
    NT_COMPARE(muzaiten::native::getInt(result, "features_written"), kCopyCancelItems);
    NT_COMPARE(muzaiten::native::getInt(result, "feature_groups_processed"), kCopyCancelItems);
    NT_COMPARE(muzaiten::native::getInt(result, "feature_groups_failed"), 0);
    NT_COMPARE(muzaiten::native::getInt(result, "featured_fresh"), kCopyCancelItems);
    NT_COMPARE(muzaiten::native::getInt(result, "featured_stale"), 0);
    NT_VERIFY(!muzaiten::native::hasField(result, "semantic"));
    checkFeatureInventory(dir, kCopyCancelItems, 0);
}

void IndexerScanTest::schemaV3StoreUpgradesInPlaceKeepingFeatureRows()
{
    requireTool("ffmpeg");
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    std::vector<std::string> paths;
    for (int i = 0; i < 2; ++i) {
        const std::string path = (audioDir / ("up" + std::to_string(i) + ".wav")).string();
        ffmpeg({"-f", "lavfi", "-i",
                "sine=frequency=" + std::to_string(330 + i * 220) + ":duration=6:sample_rate=44100",
                path});
        paths.push_back(path);
    }
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, paths);

    const Json first = runIndexer({
        "refresh", "--library", library,
        "--features", features,
        "--jobs", "1", "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(first, "scanned"), 2);
    const int featuredBefore = muzaiten::native::getInt(first, "featured_groups");
    NT_VERIFY(featuredBefore >= 1);

    // Regress the store to schema v3: version stamp back, additive table
    // gone. The upgrade must recreate the table and must NOT drop the
    // v3-shaped features rows (the historical version-mismatch drop wiped
    // them; upgrades are additive now).
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("UPDATE meta SET value='3' WHERE key='schema_version'").has_value());
        NT_VERIFY(db->exec("DROP TABLE IF EXISTS file_features").has_value());
    }

    const Json rescan = runIndexer({
        "refresh", "--library", library,
        "--features", features,
        "--jobs", "1", "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(rescan, "scanned"), 0);
    NT_COMPARE(muzaiten::native::getInt(rescan, "featured_groups"), featuredBefore);
    NT_COMPARE(muzaiten::native::getInt(rescan, "schema_version"), 5);

    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        {
            auto meta = db->prepare("SELECT value FROM meta WHERE key='schema_version'");
            NT_VERIFY(meta.has_value());
            auto r = meta->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(meta->columnText(0), std::string("5"));
        }
        {
            auto count = db->prepare("SELECT COUNT(*) FROM features");
            NT_VERIFY(count.has_value());
            auto r = count->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(count->columnInt(0), featuredBefore);
        }
        {
            auto table = db->prepare(
                "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='file_features'");
            NT_VERIFY(table.has_value());
            auto r = table->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(table->columnInt(0), 1);
        }
    }
}

void IndexerScanTest::interruptedSemanticMigrationResumesWithoutDuplicateRows()
{
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {});
    runIndexer({"refresh", "--library", library,
                "--features", features, "--no-semantic",
                "--json"});

    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        std::string error;
        const std::string setup =
            "UPDATE meta SET value='4' WHERE key='schema_version';"
            "CREATE TABLE embeddings_v4(content_group_id INTEGER PRIMARY KEY, model TEXT NOT NULL,"
            " version TEXT NOT NULL, dim INTEGER NOT NULL, vector BLOB NOT NULL);"
            "INSERT INTO embeddings_v4 VALUES(10, 'laion-clap-music-audioset',"
            " 'music_audioset_epoch_15_esc_90.14.pt', 512, x'00000000');"
            "CREATE TABLE track_neighbors_v4(content_group_id INTEGER NOT NULL,"
            " neighbor_group_id INTEGER NOT NULL, rank INTEGER NOT NULL, cosine REAL NOT NULL,"
            " PRIMARY KEY(content_group_id, rank));"
            "INSERT INTO track_neighbors_v4 VALUES(10, 11, 1, 0.5);"
            "INSERT INTO semantic_generations(capability, model, checkpoint_sha256, feature_revision,"
            " vector_dim, provider_path, created_at, completed_at, active) VALUES("
            " 'clap', 'laion-clap-music-audioset',"
            " 'fae3e9c087f2909c28a09dc31c8dfcdacbc42ba44c70e972b58c1bd1caf6dedd',"
            " 'clap-htsat-base-audio-window-v1', 512, 'legacy-v4-migration', 1, 1, 1);"
            "INSERT INTO embeddings VALUES(10, 1, 512, x'00000000');"
            "INSERT INTO track_neighbors VALUES(10, 11, 1, 0.5, 1, 'cosine-blockwise-v1', 1);";
        for (std::string_view statement : muzaiten::native::split(setup, ';', true)) {
            NT_VERIFY2(execSql(*db, statement, &error), error);
        }
    }

    const Json result = runIndexer({
        "refresh", "--stage", "features",
        "--features", features, "--no-semantic",
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(result, "schema_version"), 5);

    auto db = openReadOnly(features);
    NT_VERIFY(db.has_value());
    auto scalarInt = [&](std::string_view sql) -> int {
        auto q = db->prepare(sql);
        if (!q) return -1;
        auto r = q->step();
        return (r && *r) ? q->columnInt(0) : -1;
    };
    NT_COMPARE(scalarInt("SELECT COUNT(*) FROM sqlite_master WHERE type='table'"
                         " AND name IN ('embeddings_v4', 'track_neighbors_v4')"), 0);
    NT_COMPARE(scalarInt("SELECT COUNT(*) FROM semantic_generations"), 1);
    NT_COMPARE(scalarInt("SELECT COUNT(*) FROM embeddings"), 1);
    NT_COMPARE(scalarInt("SELECT COUNT(*) FROM track_neighbors"), 1);
}

void IndexerScanTest::providerStatusAllowsSlowModelInspection()
{
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {});
    runIndexer({"refresh", "--library", library,
                "--features", features, "--no-semantic",
                "--json"});

    const std::string provider = dir.filePathString("slow-provider");
    NT_VERIFY(nt::writeFile(provider, R"PY(#!/usr/bin/env python3
import json, sys, time
request = json.load(sys.stdin)
if request["operation"] == "status":
    time.sleep(5.5)
result = {
    "capability": "clap",
    "protocol_versions": [1],
    "operations": ["capabilities", "status"],
    "model": {"present": True, "valid": True},
    "model_extra_installed": True,
}
print(json.dumps({"protocol_version": 1, "request_id": request["request_id"],
                  "event": "result", "result": result}), flush=True)
)PY"));
    NT_COMPARE(::chmod(provider.c_str(), 0700), 0);

    std::string stdoutBytes;
    std::string stderrBytes;
    std::string error;
    const auto start = std::chrono::steady_clock::now();
    NT_VERIFY2(runToolProcess(muzaitenIndexPath(),
                              {"doctor", "--features", features,
                               "--state", dir.filePathString("state.sqlite"),
                               "--provider", provider, "--json"},
                              &stdoutBytes, &stderrBytes, &error),
               error.empty() ? stderrBytes : error);
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    NT_VERIFY(elapsedMs >= 5'000);
    NT_VERIFY(elapsedMs < 20'000);
    const Json result = parseJsonObjectChecked(stdoutBytes);
    NT_COMPARE(muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(result, "semantic"), "state"),
               std::string("provider-ready"));
}

// Claim: the text of a sound search reaches the provider as typed, also when
// it looks like an option of the helper command.
void IndexerScanTest::searchTextIsNeverAnOption()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string provider = dir.filePathString("provider");
    NT_VERIFY(nt::writeFile(provider, R"PY(#!/usr/bin/env python3
import json, sys
request = json.load(sys.stdin)
result = {"capability": "clap", "protocol_versions": [1], "operations": ["capabilities", "query"],
          "vector": [1.0, 0.0], "text": request["parameters"].get("text")}
print(json.dumps({"protocol_version": 1, "request_id": request["request_id"], "event": "result", "result": result}))
)PY"));
    NT_COMPARE(::chmod(provider.c_str(), 0700), 0);
    // The search looks for the helper beside its own program, then on PATH.
    NT_VERIFY(dir.mkpath("bin"));
    std::filesystem::create_symlink(muzaitenIndexPath(), dir.filePath("bin/muzaiten"));
    nt::ScopedEnv path("PATH", dir.filePathString("bin") + ":" + std::getenv("PATH"));
    nt::ScopedEnv profile("MUZAITEN_STATE_ROOT", dir.filePathString("profile"));
    nt::ScopedEnv candidate("MUZAITEN_FEATURES_CLAP", provider);
    const StoreFile settings = StoreFixtureFile::at(dir.filePathString("profile/state.sqlite"));
    for (const std::string text : {"quiet piano", "-- soft drones --", "--", "--json", "--provider"}) {
        const auto result = QueryEmbedding::viaFeatures(
            text, settings, dir.filePathString("profile/features.sqlite"), 20'000);
        NT_VERIFY2(result.ok(), text + ": " + result.error);
        NT_COMPARE(muzaiten::native::getString(result.metadata, "text"), text);
    }
}

void IndexerScanTest::forcedRefreshCopiesWithoutTouchingAudio()
{
    requireTool("ffmpeg");
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    std::vector<std::string> paths;
    for (int i = 0; i < 4; ++i) {
        const std::string path = (audioDir / ("copy" + std::to_string(i) + ".wav")).string();
        ffmpeg({"-f", "lavfi", "-i",
                "anoisesrc=color=pink:duration=" + std::to_string(6 + i * 3)
                    + ":amplitude=0.2:sample_rate=44100:seed=" + std::to_string(i),
                path});
        paths.push_back(path);
    }
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, paths);

    const std::vector<std::string> scanArgs{
        "refresh", "--library", library,
        "--features", features,
        "--jobs", "2", "--json",
    };
    const Json first = runIndexer(scanArgs);
    NT_COMPARE(muzaiten::native::getInt(first, "scanned"), 4);
    const int groups = muzaiten::native::getInt(first, "featured_groups");
    NT_VERIFY(groups >= 2);

    // Migration shape: BOTH group and per-file rows stale (an older-version
    // store meeting a newer binary). The refresh must decode representatives
    // and, as a side effect, backfill fresh file_features rows.
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("UPDATE features SET version='old'").has_value());
        // Poison the stale cache too: a version-blind copy would leak
        // these impossible values into current group rows. The fallback
        // must decode, replace each representative's cache row, and copy
        // none of these sentinels.
        NT_VERIFY(db->exec("UPDATE file_features SET version='old', tempo_bpm=999, energy=999").has_value());
    }
    const Json migration = runIndexer({
        "refresh", "--library", library,
        "--features", features, "--stage",
        "features", "--jobs", "2",
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(migration, "features_written"), groups);
    NT_COMPARE(muzaiten::native::getInt(migration, "feature_groups_failed"), 0);
    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        {
            auto freshRepresentatives = db->prepare(
                "SELECT COUNT(*) FROM ("
                " SELECT content_group_id, MIN(path) AS path FROM files "
                " WHERE content_group_id IS NOT NULL AND status='ok' "
                " GROUP BY content_group_id"
                ") reps JOIN file_features ff ON ff.path=reps.path "
                "WHERE ff.version=?");
            NT_VERIFY(freshRepresentatives.has_value());
            freshRepresentatives->bind(1, std::string_view(Dsp::kDspVersion));
            auto r = freshRepresentatives->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(freshRepresentatives->columnInt(0), groups);
        }
        {
            auto poison = db->prepare("SELECT COUNT(*) FROM features WHERE tempo_bpm=999 OR energy=999");
            NT_VERIFY(poison.has_value());
            auto r = poison->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(poison->columnInt(0), 0);
        }
    }

    // Second forced refresh with fresh per-file rows, and NO audio on disk.
    // Success is only possible on the pure copy path; any attempted decode
    // would surface as feature_groups_failed. The trigger additionally proves
    // the feature-only command does not rebuild already-clean content groups;
    // that unrelated O(files) work would erase the warm-path latency win.
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("UPDATE features SET version='old'").has_value());
        NT_VERIFY(db->exec(
            "CREATE TRIGGER reject_unneeded_regroup BEFORE DELETE ON content_groups "
            "BEGIN SELECT RAISE(ABORT, 'feature-only refresh regrouped clean store'); END").has_value());
    }
    for (const std::string &path : paths) {
        std::error_code ec;
        NT_VERIFY(std::filesystem::remove(path, ec) && !ec);
    }
    const Json copies = runIndexer({
        "refresh", "--library", library,
        "--features", features, "--stage",
        "features", "--jobs", "2",
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(copies, "features_written"), groups);
    NT_COMPARE(muzaiten::native::getInt(copies, "feature_groups_failed"), 0);
    NT_COMPARE(muzaiten::native::getInt(copies, "featured_stale"), 0);
    NT_COMPARE(muzaiten::native::getBool(copies, "canceled"), false);
}

void IndexerScanTest::orphanedFileFeatureRowsAreSwept()
{
    requireTool("ffmpeg");
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    std::vector<std::string> paths;
    for (int i = 0; i < 2; ++i) {
        const std::string path = (audioDir / ("sweep" + std::to_string(i) + ".wav")).string();
        ffmpeg({"-f", "lavfi", "-i",
                "anoisesrc=color=pink:duration=" + std::to_string(6 + i * 3)
                    + ":amplitude=0.2:sample_rate=44100:seed=" + std::to_string(10 + i),
                path});
        paths.push_back(path);
    }
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, paths);
    runIndexer({
        "refresh", "--library", library,
        "--features", features,
        "--jobs", "1", "--json",
    });

    // Simulate a pruned files row; the per-file scalar row must follow it on
    // the next scan that regroups (adding a third file forces that path).
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        auto prune = db->prepare("DELETE FROM files WHERE path = ?");
        NT_VERIFY(prune.has_value());
        prune->bind(1, paths.front());
        NT_VERIFY(prune->exec().has_value());
    }
    const std::string extra = (audioDir / "sweep-extra.wav").string();
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100:seed=99",
            extra});
    // The pruned file leaves the library too, or the rescan would simply
    // re-analyze it and rewrite the very row the sweep should remove.
    std::error_code ec;
    NT_VERIFY(std::filesystem::remove(library, ec) && !ec);
    createLibrary(library, {paths[1], extra});
    runIndexer({
        "refresh", "--library", library,
        "--features", features,
        "--jobs", "1", "--json",
    });

    {
        auto db = openReadOnly(features);
        NT_VERIFY(db.has_value());
        auto gone = db->prepare("SELECT COUNT(*) FROM file_features WHERE path = ?");
        NT_VERIFY(gone.has_value());
        gone->bind(1, paths.front());
        auto r = gone->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(gone->columnInt(0), 0);
    }
}

// Claim: when the first path of a group is gone, a new analyzer version still
// measures the group, from a copy that can be read.
void IndexerScanTest::remainingCopyIsMeasuredWhenTheFirstIsGone()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string first = dir.filePathString("a.wav");
    const std::string copy = dir.filePathString("b.wav");
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100:seed=21", first});
    std::filesystem::copy_file(first, copy);
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {first, copy});
    const std::vector<std::string> arguments{
        "refresh", "--library", library, "--features", features,
        "--state", dir.filePathString("state.sqlite"), "--json"};
    runIndexer(arguments);
    std::vector<std::string> measured;
    {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        NT_COMPARE(groupFor(*db, first), groupFor(*db, copy));
        measured = featureRows(*db);
        std::string error;
        NT_VERIFY2(execSql(*db, "UPDATE features SET version = 'older'", &error), error);
        NT_VERIFY2(execSql(*db, "UPDATE file_features SET version = 'older'", &error), error);
    }
    NT_VERIFY(std::filesystem::remove(first));
    NT_VERIFY(std::filesystem::remove(library));
    createLibrary(library, {copy});

    runIndexer(arguments);
    auto db = openReadOnly(features);
    NT_VERIFY(db.has_value());
    NT_COMPARE(featureRows(*db), measured);
}

// Claim: a stream that decodes past the per-track ceiling is reported as
// oversized and leaves no duration, identity, fingerprint or scalar row,
// while the run goes on with the other files. Rejects analyzing (or partly
// recording) a stream beyond the ceiling.
void IndexerScanTest::decodeCeilingReportsOversizedWithoutPartialWrite()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    // 10 s decodes to about 0.9 MB of canonical PCM, 40 s to about 3.5 MB.
    const std::string fits = (audioDir / "fits.wav").string();
    const std::string runaway = (audioDir / "runaway.wav").string();
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=10:amplitude=0.2:sample_rate=44100:seed=3", fits});
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=40:amplitude=0.2:sample_rate=44100:seed=4", runaway});
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {fits, runaway});

    const Json result = runIndexer({
        "refresh", "--library", library,
        "--features", features, "--jobs", "2",
        "--decode-ceiling", "2M", "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(result, "scanned"), 2);
    NT_COMPARE(muzaiten::native::getInt(result, "failed"), 1);
    const Json budget = muzaiten::native::getObjectOrEmpty(result, "decode_budget");
    NT_COMPARE(muzaiten::native::getDouble(budget, "ceiling_bytes"), 2.0 * 1024 * 1024);
    NT_COMPARE(muzaiten::native::getInt(budget, "oversized"), 1);

    const std::vector<std::string> rows = storeSnapshot(features);
    const std::string expectedOversized = runaway + "|NULL|NULL|NULL|oversized";
    NT_VERIFY2(std::ranges::find(rows, expectedOversized) != rows.end(), joinStrings(rows, "\n"));
    std::vector<std::string> runawayRows;
    std::vector<std::string> fitsRows;
    for (const std::string &row : rows) {
        if (row.starts_with(runaway + "|")) {
            runawayRows.push_back(row);
        } else if (row.starts_with(fits + "|")) {
            fitsRows.push_back(row);
        }
    }
    // The files row only, no file_features row.
    NT_COMPARE(runawayRows.size(), 1u);
    NT_COMPARE(fitsRows.size(), 2u);
    NT_VERIFY(fitsRows.front().ends_with("|ok"));
    NT_COMPARE(muzaiten::native::getInt(result, "featured_groups"), 1);
}

// Claim: replacing an analyzed track at the same path with an oversized track
// clears its previous file_features row in the same committed transaction as
// the oversized files upsert, even if the run is canceled before regrouping.
void IndexerScanTest::replacingAnalyzedFileWithOversizedClearsFileFeatures()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    // 1. Normal refresh: replacing a fitting track at the same path with an
    //    oversized stream updates files to oversized with null identity and
    //    removes its previous file_features and group feature rows.
    const std::string normalTrack = (audioDir / "normal-track.wav").string();
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=10:amplitude=0.2:sample_rate=44100:seed=10", normalTrack});
    const std::string normalLibrary = dir.filePathString("normal-library.sqlite");
    const std::string normalFeatures = dir.filePathString("normal-features.sqlite");
    const std::string state = dir.filePathString("state.sqlite");
    createLibrary(normalLibrary, {normalTrack});

    const Json normalFirst = runIndexer({
        "refresh", "--library", normalLibrary,
        "--features", normalFeatures, "--state", state,
        "--jobs", "1",
        "--decode-ceiling", "2M", "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(normalFirst, "scanned"), 1);
    NT_COMPARE(muzaiten::native::getInt(normalFirst, "failed"), 0);
    NT_COMPARE(muzaiten::native::getInt(normalFirst, "featured_groups"), 1);
    NT_COMPARE(storeSnapshot(normalFeatures).size(), 2u);

    const std::int64_t normalPreviousMtime = fileStats(normalTrack).first;
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=40:amplitude=0.2:sample_rate=44100:seed=13", normalTrack});
    NT_VERIFY(setFileMtime(normalTrack, normalPreviousMtime + 10));
    std::error_code ec;
    NT_VERIFY(std::filesystem::remove(normalLibrary, ec) && !ec);
    createLibrary(normalLibrary, {normalTrack});
    const Json normalSecond = runIndexer({
        "refresh", "--library", normalLibrary,
        "--features", normalFeatures, "--state", state,
        "--jobs", "1",
        "--decode-ceiling", "2M", "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(normalSecond, "scanned"), 1);
    NT_COMPARE(muzaiten::native::getInt(normalSecond, "failed"), 1);
    NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(normalSecond, "decode_budget"), "oversized"), 1);
    NT_COMPARE(muzaiten::native::getInt(normalSecond, "featured_groups"), 0);
    NT_COMPARE(storeSnapshot(normalFeatures), std::vector<std::string>{normalTrack + "|NULL|NULL|NULL|oversized"});

    // 2. Canceled before regrouping: proves file_features is deleted inside the
    //    same committed transaction as the oversized files upsert, rather than
    //    relying on deleteOrphanedGroupRows() later.
    const std::string track = (audioDir / "a-track.wav").string();
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=10:amplitude=0.2:sample_rate=44100:seed=11", track});
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {track});

    const Json first = runIndexer({
        "refresh", "--library", library,
        "--features", features, "--state", state,
        "--jobs", "1",
        "--decode-ceiling", "2M", "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(first, "scanned"), 1);
    NT_COMPARE(muzaiten::native::getInt(first, "failed"), 0);
    NT_COMPARE(muzaiten::native::getInt(first, "featured_groups"), 1);
    NT_COMPARE(storeSnapshot(features).size(), 2u);

    const std::int64_t previousMtime = fileStats(track).first;
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=40:amplitude=0.2:sample_rate=44100:seed=12", track});
    NT_VERIFY(setFileMtime(track, previousMtime + 10));
    const std::string stalled = (audioDir / "z-stalled.wav").string();
    NT_COMPARE(::mkfifo(stalled.c_str(), 0600), 0);
    NT_VERIFY(std::filesystem::remove(library, ec) && !ec);
    createLibrary(library, {track, stalled});

    {
        nt::AsyncProcess process;
        const auto releaseStalled = nt::makeScopeGuard([&stalled]() {
            const int fd = ::open(stalled.c_str(), O_WRONLY | O_NONBLOCK);
            if (fd >= 0) ::close(fd);
        });
        NT_VERIFY2(process.start(muzaitenIndexPath(), {
            "features",
            "refresh", "--library", library,
            "--features", features, "--state", state,
            "--no-semantic", "--jobs", "1",
            "--decode-ceiling", "2M",
            "--progress=jsonl", "--verbose",
        }), process.startError());
        NT_VERIFY2(process.waitForStarted(5000), process.startError());
        std::string verboseBytes;
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::seconds(30)
               && !process.hasFinished()
               && verboseBytes.find(track + '\n') == std::string::npos) {
            (void)process.waitForReadyReadStderr(200);
            verboseBytes += process.readAllStandardError();
        }
        NT_VERIFY2(verboseBytes.find(track + '\n') != std::string::npos, verboseBytes);
        NT_VERIFY(process.sendSignal(SIGTERM));
        NT_VERIFY2(process.waitForFinished(30000), process.startError());
        NT_COMPARE(process.exitCode(), 130);
    }

    const std::vector<std::string> canceledRows = storeSnapshot(features);
    NT_COMPARE(canceledRows, std::vector<std::string>{track + "|NULL|NULL|NULL|oversized"});
}

void IndexerScanTest::semanticProviderCancelEmitsTerminalResult_data()
{
    nt::addRow("scan-jsonl", std::string("scan"), std::string("--progress=jsonl"));
    nt::addRow("scan-json", std::string("scan"), std::string("--json"));
    nt::addRow("neighbors-jsonl", std::string("neighbors"), std::string("--progress=jsonl"));
}

void IndexerScanTest::semanticProviderCancelEmitsTerminalResult()
{
    const auto &[stage, output] = nt::fetch<std::string, std::string>();
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    const std::string state = dir.filePathString("state.sqlite");
    const std::string readyMarker = dir.filePathString("provider-ready");
    createLibrary(library, {});

    const std::string provider = dir.filePathString("slow-cancel-provider");
    NT_VERIFY(nt::writeFile(provider, R"PY(#!/usr/bin/env python3
import json, os, pathlib, signal, sys, time

stop = False
def on_term(_sig, _frame):
    global stop
    stop = True
signal.signal(signal.SIGTERM, on_term)
signal.signal(signal.SIGINT, on_term)

request = json.load(sys.stdin)
op = request["operation"]
rid = request["request_id"]
wait_op = os.environ["MUZAITEN_TEST_WAIT_OP"]
marker = pathlib.Path(os.environ["MUZAITEN_TEST_READY_MARKER"])

if op == "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"capability": "clap", "protocol_versions": [1],
                                 "operations": ["capabilities", "scan", "neighbors"]}}), flush=True)
    sys.exit(0)

if op == wait_op:
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "phase",
                      "phase": f"semantic-{op}"}), flush=True)
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "progress",
                      "phase": f"semantic-{op}", "completed": 0, "total": 1}), flush=True)
    marker.write_text(op)
    deadline = time.monotonic() + 30
    while not stop and time.monotonic() < deadline:
        time.sleep(0.02)
    sys.exit(130)

if op == "scan":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"embedded": 1}}), flush=True)
    sys.exit(0)

sys.exit(2)
)PY"));
    NT_COMPARE(::chmod(provider.c_str(), 0700), 0);

    nt::AsyncProcess process;
    NT_VERIFY2(process.start(muzaitenIndexPath(), {
        "features",
        "refresh", "--library", library,
        "--features", features, "--state", state,
        "--semantic", "--provider", provider,
        "--jobs", "1", output,
    }, {
        {"MUZAITEN_TEST_WAIT_OP", stage},
        {"MUZAITEN_TEST_READY_MARKER", readyMarker},
    }), process.startError());
    NT_VERIFY2(process.waitForStarted(5000), process.startError());

    NT_TRY_VERIFY_WITH_TIMEOUT(nt::fileExists(readyMarker), 15000);
    NT_VERIFY(process.sendSignal(SIGTERM));
    NT_VERIFY2(process.waitForFinished(15000), process.startError());
    const std::string stdoutBytes = process.readAllStandardOutput();
    const std::string stderrBytes = process.readAllStandardError();
    NT_VERIFY(process.exitedNormally());
    NT_COMPARE(process.exitCode(), 130);

    Json result;
    if (output == "--progress=jsonl") {
        const std::string_view trimmed = muzaiten::native::trim(stdoutBytes);
        const auto lines = muzaiten::native::split(trimmed, '\n', true);
        NT_VERIFY2(!lines.empty(), stderrBytes);
        const Json terminal = parseJsonObjectChecked(lines.back());
        NT_COMPARE(muzaiten::native::getInt(terminal, "protocol_version"), 1);
        NT_COMPARE(muzaiten::native::getString(terminal, "event"), std::string("result"));
        result = muzaiten::native::getObjectOrEmpty(terminal, "result");
    } else {
        result = parseJsonObjectChecked(stdoutBytes);
    }
    NT_VERIFY2(muzaiten::native::getBool(result, "canceled"), stdoutBytes);
    const Json semantic = muzaiten::native::getObjectOrEmpty(result, "semantic");
    NT_COMPARE(muzaiten::native::getString(semantic, "state"), std::string("canceled"));
    if (stage == "neighbors") {
        NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(semantic, "scan"), "embedded"), 1);
    }
}

void IndexerScanTest::semanticProviderCancelWithPinnedWalReaderFinishesUnderDeadline()
{
    NT_VERIFY(nt::fileExists(muzaitenIndexPath()));

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    const std::string state = dir.filePathString("state.sqlite");
    const std::string pinnedMarker = dir.filePathString("reader-pinned");
    const std::string committedMarker = dir.filePathString("provider-committed");
    createLibrary(library, {});

    // Seed the features DB once so a reader can open a WAL snapshot before the
    // semantic provider writes to it.
    runIndexer({
        "refresh", "--library", library,
        "--features", features, "--state", state,
        "--jobs", "1", "--json",
    });

    const std::string provider = dir.filePathString("wal-writer-provider");
    NT_VERIFY(nt::writeFile(provider, R"PY(#!/usr/bin/env python3
import json, os, pathlib, signal, sqlite3, sys, time

stop = False
def on_term(_sig, _frame):
    global stop
    stop = True
signal.signal(signal.SIGTERM, on_term)
signal.signal(signal.SIGINT, on_term)

request = json.load(sys.stdin)
op = request["operation"]
rid = request["request_id"]

if op == "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"capability": "clap", "protocol_versions": [1],
                                 "operations": ["capabilities", "scan", "neighbors"]}}), flush=True)
    sys.exit(0)

if op == "scan":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "phase",
                      "phase": "semantic-scan"}), flush=True)
    pinned = pathlib.Path(os.environ["MUZAITEN_TEST_PINNED_MARKER"])
    committed = pathlib.Path(os.environ["MUZAITEN_TEST_COMMITTED_MARKER"])
    deadline = time.monotonic() + 15
    while not pinned.exists() and not stop and time.monotonic() < deadline:
        time.sleep(0.02)
    conn = sqlite3.connect(request["parameters"]["features"])
    conn.execute("PRAGMA journal_mode=WAL")
    conn.execute("INSERT OR REPLACE INTO meta(key, value) VALUES('test.wal.marker', 'pinned-write')")
    conn.commit()
    conn.close()
    committed.write_text("committed")
    deadline = time.monotonic() + 30
    while not stop and time.monotonic() < deadline:
        time.sleep(0.02)
    sys.exit(130)

sys.exit(2)
)PY"));
    NT_COMPARE(::chmod(provider.c_str(), 0700), 0);

    // Hold an open read transaction on features.sqlite so any blocking TRUNCATE
    // checkpoint would stall for the full SQLite busy timeout (5000 ms).
    auto readerDb = openReadOnly(features);
    NT_VERIFY(readerDb.has_value());
    const auto closeReader = nt::makeScopeGuard([&] {
        if (readerDb && readerDb->isOpen()) {
            (void)readerDb->exec("ROLLBACK");
            readerDb->close();
        }
    });
    {
        auto b = readerDb->exec("BEGIN");
        NT_VERIFY2(b.has_value(), b ? "" : b.error());
        auto pin = readerDb->prepare("SELECT COUNT(*) FROM meta");
        NT_VERIFY2(pin.has_value(), pin ? "" : pin.error());
        auto r = pin->step();
        NT_VERIFY2(r.has_value() && *r, r ? "no row" : r.error());
    }

    nt::AsyncProcess process;
    NT_VERIFY2(process.start(muzaitenIndexPath(), {
        "features",
        "refresh", "--library", library,
        "--features", features, "--state", state,
        "--semantic", "--provider", provider,
        "--jobs", "1", "--progress=jsonl",
    }, {
        {"MUZAITEN_TEST_PINNED_MARKER", pinnedMarker},
        {"MUZAITEN_TEST_COMMITTED_MARKER", committedMarker},
    }), process.startError());
    NT_VERIFY2(process.waitForStarted(5000), process.startError());

    NT_VERIFY(nt::writeFile(pinnedMarker, "pinned"));
    NT_TRY_VERIFY_WITH_TIMEOUT(nt::fileExists(committedMarker), 15000);
    const std::string walPath = features + "-wal";
    const auto walSize = nt::fileSize(walPath);
    NT_VERIFY2(walSize.has_value() && *walSize > 0, "Expected non-empty WAL behind pinned reader");

    // AnalysisService::cancel enforces a 3000 ms kill deadline for semantic phases.
    const auto cancelStart = std::chrono::steady_clock::now();
    NT_VERIFY(process.sendSignal(SIGTERM));
    const bool canceledInTime = process.waitForFinished(2500);
    const auto cancelElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - cancelStart).count();
    NT_VERIFY2(canceledInTime,
               "Canceled indexer stalled behind pinned WAL reader (" + std::to_string(cancelElapsedMs) + " ms)");
    NT_VERIFY(process.exitedNormally());
    NT_COMPARE(process.exitCode(), 130);

    const std::string stdoutBytes = process.readAllStandardOutput();
    const std::string_view trimmed = muzaiten::native::trim(stdoutBytes);
    const auto lines = muzaiten::native::split(trimmed, '\n', true);
    NT_VERIFY(!lines.empty());
    const Json terminal = parseJsonObjectChecked(lines.back());
    NT_COMPARE(muzaiten::native::getInt(terminal, "protocol_version"), 1);
    NT_COMPARE(muzaiten::native::getString(terminal, "event"), std::string("result"));
    const Json result = muzaiten::native::getObjectOrEmpty(terminal, "result");
    NT_VERIFY2(muzaiten::native::getBool(result, "canceled"), stdoutBytes);
    NT_COMPARE(muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(result, "semantic"), "state"),
               std::string("canceled"));

    // Also verify the normal post-provider completion checkpoint does not stall
    // behind a pinned WAL reader (so final exit and late cancellation both stay
    // well under the desktop cancel deadline).
    const std::string fastProvider = dir.filePathString("wal-fast-complete-provider");
    NT_VERIFY(nt::writeFile(fastProvider, R"PY(#!/usr/bin/env python3
import json, sqlite3, sys

request = json.load(sys.stdin)
op = request["operation"]
rid = request["request_id"]
if op == "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"capability": "clap", "protocol_versions": [1],
                                 "operations": ["capabilities", "scan", "neighbors"]}}), flush=True)
    sys.exit(0)
if op == "scan":
    conn = sqlite3.connect(request["parameters"]["features"])
    conn.execute("PRAGMA journal_mode=WAL")
    conn.execute("INSERT OR REPLACE INTO meta(key, value) VALUES('test.wal.marker', 'pinned-complete')")
    conn.commit()
    conn.close()
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"embedded": 0}}), flush=True)
    sys.exit(0)
sys.exit(2)
)PY"));
    NT_COMPARE(::chmod(fastProvider.c_str(), 0700), 0);

    nt::AsyncProcess completeProcess;
    const auto completeStart = std::chrono::steady_clock::now();
    NT_VERIFY2(completeProcess.start(muzaitenIndexPath(), {
        "features",
        "refresh", "--library", library,
        "--features", features, "--state", state,
        "--semantic", "--provider", fastProvider,
        "--jobs", "1", "--progress=jsonl",
    }), completeProcess.startError());
    NT_VERIFY2(completeProcess.waitForStarted(5000), completeProcess.startError());
    const bool completedInTime = completeProcess.waitForFinished(2500);
    const auto completeElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - completeStart).count();
    NT_VERIFY2(completedInTime,
               "Post-semantic completion checkpoint stalled behind pinned WAL reader ("
                   + std::to_string(completeElapsedMs) + " ms)");
    NT_VERIFY(completeProcess.exitedNormally());
    NT_COMPARE(completeProcess.exitCode(), 0);
    const std::string completeStdout = completeProcess.readAllStandardOutput();
    const std::string_view completeTrimmed = muzaiten::native::trim(completeStdout);
    const auto completeLines = muzaiten::native::split(completeTrimmed, '\n', true);
    NT_VERIFY(!completeLines.empty());
    const Json completeTerminal = parseJsonObjectChecked(completeLines.back());
    NT_COMPARE(muzaiten::native::getString(completeTerminal, "event"), std::string("result"));
    NT_COMPARE(muzaiten::native::getString(
                   muzaiten::native::getObjectOrEmpty(
                       muzaiten::native::getObjectOrEmpty(completeTerminal, "result"), "semantic"),
                   "state"),
               std::string("ready"));
}

// Claim: a refresh that adds no embedding still builds the neighbors when the
// active embeddings have no completed graph, and leaves a completed one alone.
void IndexerScanTest::incompleteNeighborsAreRebuiltWithoutNewEmbeddings()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {});
    const std::string provider = dir.filePathString("provider");
    NT_VERIFY(nt::writeFile(provider, R"PY(#!/usr/bin/env python3
import json, sqlite3, sys

request = json.load(sys.stdin)
operation = request["operation"]
result = {"capability": "clap", "protocol_versions": [1], "operations": ["capabilities", "scan", "neighbors"]}
if operation != "capabilities":
    db = sqlite3.connect(request["parameters"]["features"])
    if operation == "scan":
        result = {"embedded": 0}
    else:
        db.execute("INSERT INTO analysis_neighbor_graph VALUES(2)")
        db.commit()
        result = {"rebuilt": True}
    db.close()
print(json.dumps({"protocol_version": 1, "request_id": request["request_id"], "event": "result", "result": result}))
)PY"));
    NT_COMPARE(::chmod(provider.c_str(), 0700), 0);

    const auto neighbors = [&] {
        const Json report = runIndexer({
            "refresh", "--library", library, "--features", features,
            "--state", dir.filePathString("state.sqlite"),
            "--semantic", "--provider", provider, "--json"});
        return muzaiten::native::getObjectOrEmpty(muzaiten::native::getObjectOrEmpty(report, "semantic"), "neighbors");
    };
    const auto change = [&](const std::string &sql) {
        auto db = muzaiten::native::SqliteDb::open(features);
        NT_VERIFY(db.has_value());
        std::string error;
        NT_VERIFY2(execSql(*db, sql, &error), error);
    };

    // No embeddings, and a store whose graph was never marked.
    NT_VERIFY(!muzaiten::native::getBool(neighbors(), "rebuilt"));
    change("INSERT INTO semantic_generations(id, capability, model, checkpoint_sha256, feature_revision,"
           " vector_dim, created_at, active)"
           " VALUES(1, 'clap', 'm', 'a', 'r', 2, 0, 0), (2, 'clap', 'm', 'b', 'r', 2, 0, 1)");
    change("INSERT INTO embeddings(content_group_id, generation_id, dim, vector)"
           " VALUES(1, 2, 2, x'00'), (2, 2, 2, x'00')");
    NT_VERIFY(!muzaiten::native::getBool(neighbors(), "rebuilt"));

    change("CREATE TABLE analysis_neighbor_graph(generation_id INTEGER PRIMARY KEY)");
    change("INSERT INTO analysis_neighbor_graph VALUES(1)");
    NT_VERIFY(muzaiten::native::getBool(neighbors(), "rebuilt"));
    NT_VERIFY(!muzaiten::native::getBool(neighbors(), "rebuilt"));
    change("DELETE FROM analysis_neighbor_graph WHERE generation_id = 2");
    NT_VERIFY(muzaiten::native::getBool(neighbors(), "rebuilt"));
}

// Claim: the decoded-memory budget bounds what admitted tracks reserve
// together, to the budget, or to one track's reservation when a track alone
// exceeds it, and a failed decode returns its reservation; identity and
// features are byte-identical to an unbudgeted run. Rejects running past the
// budget and admission that changes results.
void IndexerScanTest::decodeBudgetBoundsReservationsWithoutChangingResults()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    std::vector<std::string> files;
    for (int index = 0; index < 4; ++index) {
        const std::string file = (audioDir / ("budget-" + std::to_string(index) + ".wav")).string();
        ffmpeg({"-f", "lavfi", "-i",
                "anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100:seed="
                    + std::to_string(20 + index),
                file});
        files.push_back(file);
    }
    // A failed decode in the middle: under an exclusive budget a reservation
    // it kept would stall every later track.
    const std::string broken = (audioDir / "budget-1-broken.wav").string();
    NT_VERIFY(nt::writeFile(broken, std::string(4096, 'x')));
    files.push_back(broken);
    const std::string library = dir.filePathString("library.sqlite");
    createLibrary(library, files);

    const auto run = [&](const std::string &name, const std::string &jobs, const std::string &budget) {
        return runIndexer({
            "refresh", "--library", library,
            "--features", dir.filePathString(name + ".sqlite"),
            "--jobs", jobs, "--decode-budget", budget, "--json",
        });
    };
    const auto peak = [](const Json &result) {
        return static_cast<std::int64_t>(
            muzaiten::native::getDouble(muzaiten::native::getObjectOrEmpty(result, "decode_budget"),
                                        "peak_reserved_bytes"));
    };
    const auto exclusive = [](const Json &result) {
        return muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(result, "decode_budget"),
                                        "exclusive_admissions");
    };

    // One worker, no budget: the peak is the largest single reservation.
    const Json serial = run("serial", "1", "0");
    const std::int64_t oneTrack = peak(serial);
    NT_VERIFY(oneTrack > 0);
    const Json unbudgeted = run("unbudgeted", "4", "0");
    NT_COMPARE(muzaiten::native::getInt(unbudgeted, "failed"), 1);

    // Room for one and a half tracks: two never run together.
    const std::int64_t budget = oneTrack * 3 / 2;
    const Json bounded = run("bounded", "4", std::to_string(budget));
    NT_VERIFY2(peak(bounded) <= budget,
               "peak " + std::to_string(peak(bounded)) + " > budget " + std::to_string(budget));
    NT_COMPARE(exclusive(bounded), 0);

    // Every track larger than the budget: each runs alone.
    const Json exclusiveRun = run("exclusive", "4", "1");
    NT_VERIFY2(peak(exclusiveRun) <= oneTrack,
               "peak " + std::to_string(peak(exclusiveRun)) + " > one track " + std::to_string(oneTrack));
    NT_COMPARE(exclusive(exclusiveRun), static_cast<int>(files.size()));
    NT_COMPARE(muzaiten::native::getInt(exclusiveRun, "scanned"), static_cast<int>(files.size()));
    NT_COMPARE(muzaiten::native::getInt(exclusiveRun, "failed"), 1);

    const std::vector<std::string> expected = storeSnapshot(dir.filePathString("unbudgeted.sqlite"));
    NT_COMPARE(expected.size(), std::size_t(2 * 4 + 1));
    NT_COMPARE(storeSnapshot(dir.filePathString("serial.sqlite")), expected);
    NT_COMPARE(storeSnapshot(dir.filePathString("bounded.sqlite")), expected);
    NT_COMPARE(storeSnapshot(dir.filePathString("exclusive.sqlite")), expected);
}

void IndexerScanTest::refreshCheckpointsWalToZero()
{
    requireTool("ffmpeg");

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    NT_VERIFY(dir.mkpath("audio"));
    const std::filesystem::path audioDir = dir.filePath("audio");
    const std::string clip = (audioDir / "wal-check.wav").string();
    ffmpeg({"-f", "lavfi", "-i",
            "anoisesrc=color=pink:duration=3:amplitude=0.2:sample_rate=44100:seed=9", clip});
    const std::string library = dir.filePathString("library.sqlite");
    const std::string features = dir.filePathString("features.sqlite");
    createLibrary(library, {clip});

    const Json result = runIndexer({
        "refresh", "--library", library,
        "--features", features, "--jobs", "1",
        "--json",
    });
    NT_COMPARE(muzaiten::native::getInt(result, "scanned"), 1);
    NT_COMPARE(muzaiten::native::getInt(result, "failed"), 0);
    NT_VERIFY(nt::fileExists(features));

    const std::string walPath = features + "-wal";
    const auto walSize = nt::fileSize(walPath);
    NT_VERIFY2(!walSize.has_value() || *walSize == 0,
               "Expected checkpointed WAL, got " + std::to_string(walSize.value_or(0)) + " bytes");
}

NT_MAIN(IndexerScanTest)
