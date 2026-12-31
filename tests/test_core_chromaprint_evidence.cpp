#include "app/StoreGeneration.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "core/ScanRoot.h"
#include "core/Track.h"
#include "db/Database.h"
#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "features/ArtworkPdq.h"
#include "features/ArtworkSignatures.h"
#include "features/AudioFingerprint.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Json.h"
#include "scanner/FileTagCapture.h"
#include "scanner/FileTagObservation.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <sqlite3.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace domain = muzaiten::domain;
namespace features = muzaiten::features;
namespace md = muzaiten::musicdata;
namespace scanner = muzaiten::scanner;
using muzaiten::native::Json;

namespace {

std::string getEnvString(const char *name)
{
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle)
{
    if (needle.empty()) return true;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        });
    return it != haystack.end();
}

bool writeChordFlac(const std::filesystem::path &path, const std::string &title, const std::string &artist,
    const std::string &album, const std::string &acoustId = {})
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
    const auto res = nt::runProcess("ffmpeg", {
        "-y", "-v", "error",
        "-f", "lavfi",
        "-i", "aevalsrc=0.35*sin(2*PI*261.63*t)+0.25*sin(2*PI*329.63*t+0.5*sin(2*PI*2*t))+0.2*sin(2*PI*392.00*t+sin(2*PI*0.5*t)):s=44100:d=8",
        "-ac", "2", "-threads", "1",
        "-c:a", "flac", path.string(),
    }, 20000);
    if (!res.ok()) return false;
    TagLib::FileRef ref(path.c_str(), false);
    if (ref.isNull() || !ref.file()) return false;
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(title.c_str(), TagLib::String::UTF8));
    props.insert("ARTIST", TagLib::String(artist.c_str(), TagLib::String::UTF8));
    props.insert("ALBUMARTIST", TagLib::String(artist.c_str(), TagLib::String::UTF8));
    props.insert("ALBUM", TagLib::String(album.c_str(), TagLib::String::UTF8));
    props.insert("TRACKNUMBER", TagLib::String("1"));
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!acoustId.empty()) {
        props.insert("ACOUSTID_ID", TagLib::String(acoustId.c_str(), TagLib::String::UTF8));
    }
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

ScanRoot makeScanRoot(const std::filesystem::path &path)
{
    ScanRoot root;
    root.path = path.string();
    root.name = path.filename().string();
    root.scanEnabled = true;
    root.libraryEnabled = true;
    return root;
}

bool awaitScan(nt::RuntimeFixture &fixture, const std::filesystem::path &root)
{
    bool finished = false;
    bool succeeded = false;
    auto conn = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
        if (outcome.background) return;
        finished = true;
        succeeded = outcome.error.empty() && !outcome.canceled;
    });
    fixture.core().scanService()->startScan(root.string());
    if (!nt::waitFor([&] { return finished; }, 20000) || !succeeded) return false;
    return nt::waitFor([&] { return fixture.core().scanService()->idle(); }, 20000);
}

domain::CoreResult<domain::CoreCommandOutcome> submitCoreCommand(nt::RuntimeFixture &fixture, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        fixture.core().m_catalogueOwner->aliveToken(), std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) {
        return std::unexpected(req.error());
    }
    if (!nt::waitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Storage, "Timed out waiting for command"});
    }
    return std::move(*out);
}

std::string fileSha256(const std::filesystem::path &path)
{
    const auto bytes = nt::readFileBytes(path);
    if (!bytes) return {};
    return nt::sha256Hex(*bytes);
}

std::string coreDbFile(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    return profile.data + "/generations/" + generation.text() + "/core.sqlite";
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    std::error_code ec;
    std::filesystem::create_directories(profile.data, ec);
    std::filesystem::create_directories(profile.state, ec);
    std::filesystem::create_directories(profile.cache, ec);
    std::filesystem::create_directories(profile.config, ec);
    ::chmod(profile.data.c_str(), 0700);
    ::chmod(profile.state.c_str(), 0700);
    ::chmod(profile.cache.c_str(), 0700);
    ::chmod(profile.config.c_str(), 0700);
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!nt::waitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) return false;
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return nt::waitFor([&] { return stopped; }, 10000);
}

std::string sqlText(const std::string &dbPath, const std::string &sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return {};
    }
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return {};
    const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) == SQLITE_NULL) return {};
    return std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)),
        static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
}

int sqlInt(const std::string &dbPath, const std::string &sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return -1;
    const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) return -1;
    return sqlite3_column_int(stmt, 0);
}

bool sqlExec(const std::string &dbPath, const char *sql)
{
    sqlite3 *db = nullptr;
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
    return sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK
        && sqlite3_busy_timeout(db, 5000) == SQLITE_OK && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool createSyntheticFeaturesDb(const std::string &dbPath, const std::string &audioPath,
    std::int64_t mtimeSeconds, std::int64_t fileSize, std::int64_t durationMs, const std::vector<std::uint8_t> &rawFp)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return false;
    }
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
    const char *ddl =
        "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);"
        "INSERT INTO meta VALUES('schema_version', '5');"
        "CREATE TABLE files("
        " path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
        " duration_ms INTEGER, decode_hash TEXT, chromaprint_fp BLOB,"
        " content_group_id INTEGER, analyzed_at INTEGER NOT NULL, status TEXT NOT NULL DEFAULT 'ok');";
    if (sqlite3_exec(db, ddl, nullptr, nullptr, nullptr) != SQLITE_OK) return false;

    sqlite3_stmt *stmt = nullptr;
    const char *ins = "INSERT INTO files(path, mtime, size, duration_ms, chromaprint_fp, analyzed_at, status) "
                      "VALUES(?1, ?2, ?3, ?4, ?5, 1, 'ok')";
    if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) != SQLITE_OK) return false;
    const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
    sqlite3_bind_text(stmt, 1, audioPath.c_str(), static_cast<int>(audioPath.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, mtimeSeconds);
    sqlite3_bind_int64(stmt, 3, fileSize);
    sqlite3_bind_int64(stmt, 4, durationMs);
    sqlite3_bind_blob(stmt, 5, rawFp.data(), static_cast<int>(rawFp.size()), SQLITE_TRANSIENT);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace

class CoreChromaprintEvidenceTest final {
public:
    NT_SUITE(CoreChromaprintEvidenceTest)
        NT_CASE(lazyChromaprintParityAndMissingLibraryDiagnostics)
        NT_CASE(acoustIdTagExtractionAndLink)
        NT_CASE(admitChromaprintIdempotentStaleAndFeaturesImport)
        NT_CASE(cliIdentityFingerprintAndMdmConformExport)
        NT_CASE(interruptedFingerprintRunKeepsFinishedFiles)
        NT_CASE(artworkPdqListingChromaprintAndCatalogueTable)
        NT_CASE(draft6ArtworkIndexBatchAndResolution)
        NT_CASE(artworkDraft5LegacyMigrationAndCheckpointRoundTrip)
    NT_END_SUITE()

    void lazyChromaprintParityAndMissingLibraryDiagnostics()
{
    auto envLib = nt::ScopedEnv::unset("MUZAITEN_CHROMAPRINT_LIB");

    std::string availErr = "stale";
    NT_VERIFY2(features::AudioFingerprint::preload(&availErr), availErr.c_str());
    NT_VERIFY(availErr.empty());
    NT_VERIFY2(features::AudioFingerprint::isAvailable(&availErr), availErr.c_str());
    NT_VERIFY(availErr.empty());

    // Build deterministic 8s multi-chord mono PCM at 22,050 Hz and verify raw +
    // AcoustID encoded parity across int16, float, and StreamingChromaprint.
    constexpr int kRate = features::kChromaprintDecodeSampleRateHz;
    constexpr int kSeconds = 8;
    constexpr std::size_t kSamples = static_cast<std::size_t>(kRate) * kSeconds;
    std::vector<std::int16_t> pcm16(kSamples);
    std::vector<float> pcmFloat(kSamples);
    constexpr double kTwoPi = 6.28318530717958647692;
    for (std::size_t i = 0; i < kSamples; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(kRate);
        const double v = 0.35 * std::sin(kTwoPi * 261.63 * t)
            + 0.25 * std::sin(kTwoPi * 329.63 * t + 0.5 * std::sin(kTwoPi * 2.0 * t))
            + 0.20 * std::sin(kTwoPi * 392.00 * t + std::sin(kTwoPi * 0.5 * t));
        pcmFloat[i] = static_cast<float>(v);
        pcm16[i] = static_cast<std::int16_t>(std::lrint(std::clamp(v, -1.0, 1.0) * 32767.0));
    }

    const auto int16Fp = features::fingerprintFromInt16Pcm(pcm16, kRate);
    NT_VERIFY2(int16Fp.has_value(), int16Fp.has_value() ? "" : int16Fp.error().c_str());
    NT_VERIFY(!int16Fp->rawFingerprint.empty());
    NT_COMPARE(int16Fp->rawFingerprint.size() % 4, std::size_t{0});

    const auto floatFp = features::fingerprintFromFloatPcm(pcmFloat, kRate);
    NT_VERIFY2(floatFp.has_value(), floatFp.has_value() ? "" : floatFp.error().c_str());
    NT_COMPARE(floatFp->rawFingerprint, int16Fp->rawFingerprint);

    features::StreamingChromaprint streaming;
    NT_VERIFY(!streaming.active());
    NT_VERIFY(streaming.start(kRate));
    NT_VERIFY(streaming.active());
    constexpr std::size_t kFeedStep = 4096;
    for (std::size_t off = 0; off < pcm16.size(); off += kFeedStep) {
        const std::size_t count = std::min(kFeedStep, pcm16.size() - off);
        streaming.feedMonoInt16(std::span<const std::int16_t>(pcm16.data() + off, count));
    }
    const auto streamFp = streaming.finish();
    NT_VERIFY2(streamFp.has_value(), streamFp.has_value() ? "" : streamFp.error().c_str());
    NT_COMPARE(streamFp->rawFingerprint, int16Fp->rawFingerprint);

    const auto encodedBatch = features::encodeForAcoustId(int16Fp->rawFingerprint, int16Fp->algorithm);
    const auto encodedStream = features::encodeForAcoustId(streamFp->rawFingerprint, streamFp->algorithm);
    NT_VERIFY2(encodedBatch.has_value(), encodedBatch.has_value() ? "" : encodedBatch.error().c_str());
    NT_VERIFY2(encodedStream.has_value(), encodedStream.has_value() ? "" : encodedStream.error().c_str());
    NT_VERIFY(!encodedBatch->empty());
    NT_COMPARE(*encodedStream, *encodedBatch);

    nt::TempDir media;
    NT_VERIFY(media.isValid());
    const auto flac = media.filePath("chord.flac");
    NT_VERIFY(writeChordFlac(flac, "Chord", "Artist", "Album"));

    // Deterministic missing-library path: every entrypoint must fail with a
    // clear diagnostic instead of silently producing empty fingerprints.
    const std::string missingLib = "/nonexistent/libchromaprint.so.1";
    ::setenv("MUZAITEN_CHROMAPRINT_LIB", missingLib.c_str(), 1);

    std::string missingErr;
    NT_VERIFY(!features::AudioFingerprint::isAvailable(&missingErr));
    NT_VERIFY2(missingErr.find("MUZAITEN_CHROMAPRINT_LIB") != std::string::npos
        && missingErr.find("/nonexistent/libchromaprint.so.1") != std::string::npos,
        missingErr.c_str());

    const auto missingInt16 = features::fingerprintFromInt16Pcm(pcm16, kRate);
    NT_VERIFY(!missingInt16.has_value());
    NT_VERIFY2(missingInt16.error().find("MUZAITEN_CHROMAPRINT_LIB") != std::string::npos,
        missingInt16.error().c_str());

    const auto missingFloat = features::fingerprintFromFloatPcm(pcmFloat, kRate);
    NT_VERIFY(!missingFloat.has_value());
    NT_VERIFY2(missingFloat.error().find("MUZAITEN_CHROMAPRINT_LIB") != std::string::npos,
        missingFloat.error().c_str());

    const auto missingEncode = features::encodeForAcoustId(int16Fp->rawFingerprint, int16Fp->algorithm);
    NT_VERIFY(!missingEncode.has_value());
    NT_VERIFY2(missingEncode.error().find("MUZAITEN_CHROMAPRINT_LIB") != std::string::npos,
        missingEncode.error().c_str());

    const auto missingFile = features::decodeAndFingerprintFile(flac.string());
    NT_VERIFY(!missingFile.has_value());
    NT_VERIFY2(missingFile.error().find("MUZAITEN_CHROMAPRINT_LIB") != std::string::npos,
        missingFile.error().c_str());

    features::StreamingChromaprint unavailableStream;
    NT_VERIFY(!unavailableStream.start(kRate));
    NT_VERIFY(!unavailableStream.active());

    // Offline features CLI must also fail explicitly with a diagnostic when
    // Chromaprint cannot be loaded.
    const std::string ctlBin = getEnvString("MUZAITEN_BINARY");
    if (!ctlBin.empty() && nt::fileExists(ctlBin)) {
        const std::string libDbPath = media.filePathString("library.sqlite");
        const std::string featDbPath = media.filePathString("features.sqlite");
        {
            sqlite3 *db = nullptr;
            NT_COMPARE(sqlite3_open(libDbPath.c_str(), &db), SQLITE_OK);
            const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
            NT_COMPARE(sqlite3_exec(db,
                "CREATE TABLE tracks("
                " path TEXT PRIMARY KEY,"
                " file_mtime INTEGER NOT NULL,"
                " file_size INTEGER NOT NULL,"
                " duration_ms INTEGER,"
                " scan_error TEXT,"
                " missing INTEGER NOT NULL DEFAULT 0)",
                nullptr, nullptr, nullptr), SQLITE_OK);
            struct stat st{};
            NT_COMPARE(::stat(flac.c_str(), &st), 0);
            sqlite3_stmt *stmt = nullptr;
            NT_COMPARE(sqlite3_prepare_v2(db,
                "INSERT INTO tracks(path, file_mtime, file_size, duration_ms, missing) VALUES(?1, ?2, ?3, 8000, 0)",
                -1, &stmt, nullptr), SQLITE_OK);
            const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
            const std::string flacStr = flac.string();
            sqlite3_bind_text(stmt, 1, flacStr.c_str(), static_cast<int>(flacStr.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(st.st_mtime));
            sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(st.st_size));
            NT_COMPARE(sqlite3_step(stmt), SQLITE_DONE);
        }

        nt::ProcessSpec spec;
        spec.executable = ctlBin;
        spec.args = {
            "features", "refresh",
            "--library", libDbPath,
            "--features", featDbPath,
            "--stage", "identity",
            "--jobs", "1",
        };
        spec.unsetEnv = {"MUZAITEN_STORE_GENERATION"};
        spec.env = {
            {"MUZAITEN_STATE_ROOT", media.filePathString("state")},
            {"MUZAITEN_CHROMAPRINT_LIB", missingLib},
        };
        const auto proc = nt::runProcess(spec, 30000);
        NT_VERIFY(proc.error.empty() && !proc.timedOut);
        const std::string stderrText = proc.stderrData;
        NT_VERIFY2(proc.exitCode != 0,
            ("Expected non-zero exit when Chromaprint is missing, stderr: " + stderrText).c_str());
        NT_VERIFY2(containsCaseInsensitive(stderrText, "Chromaprint")
            && stderrText.find("/nonexistent/libchromaprint.so.1") != std::string::npos,
            ("Expected missing-Chromaprint diagnostic, got: " + stderrText).c_str());
        if (nt::fileExists(featDbPath)) {
            NT_COMPARE(sqlInt(featDbPath, "SELECT count(*) FROM files"), 0);
        }
    }

    // Clearing the override restores normal fingerprinting in the same process.
    ::unsetenv("MUZAITEN_CHROMAPRINT_LIB");
    const auto restoredFp = features::fingerprintFromInt16Pcm(pcm16, kRate);
    NT_VERIFY2(restoredFp.has_value(), restoredFp.has_value() ? "" : restoredFp.error().c_str());
    NT_COMPARE(restoredFp->rawFingerprint, int16Fp->rawFingerprint);
}

    void acoustIdTagExtractionAndLink()
{
    const auto hasResidualAcoustId = [](const scanner::PreparedFileObservation &prepared) -> bool {
        scanner::FileObservationIds ids;
        ids.file = md::TypeId::mint("file").format();
        ids.origin = md::TypeId::mint("origin").format();
        ids.at = 1700000000000LL;
        ids.recording = {md::TypeId::mint("recording").format(), md::TypeId::mint("evidence").format()};
        const auto batch = prepared.materialize(ids);
        if (!batch) return false;
        for (const auto &rec : batch->records) {
            if (rec.kind != md::RecordKind::Evidence) continue;
            const auto body = md::decodeRecord(rec.body);
            if (md::textMember(body, "subject") != ids.recording.subject) continue;
            const auto *ext = md::member(md::member(md::member(body, "value"), "extensions"), "org.muzaiten.file-tags");
            return md::member(md::member(ext, "tags"), "ACOUSTID_ID") != nullptr;
        }
        return false;
    };

    // Direct tag observation tests: canonicalization, multi-value, malformed/nil rejection.
    {
        Track track;
        track.path = "/music/acoust.flac";
        track.fileSize = 1024;
        track.fileMtime = 1700000000;
        track.durationMs = 8000;
        track.sampleRateHz = 44100;
        track.channels = 2;
        track.bitDepth = 16;
        track.codec = "FLAC";

        MetadataBlob::FullMetadata full;
        full.tags.emplace("TITLE", std::vector<std::string>{"Acoust Track"});
        full.tags.emplace("ARTIST", std::vector<std::string>{"Acoust Artist"});
        full.tags.emplace("ACOUSTID_ID", std::vector<std::string>{"  A1B2C3D4-E5F6-4A7B-8C9D-0E1F2A3B4C5D "});
        const auto encoded = MetadataBlob::encode(full);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;

        const auto prepared = scanner::prepareFileObservation(scanner::fileTagCaptureFromTrack(track));
        NT_VERIFY(prepared.has_value());
        const auto *ids = md::member(prepared->recordingFields(), "identifiers");
        NT_VERIFY(ids != nullptr);
        const auto *arr = md::get<md::Value::Array>(ids);
        NT_VERIFY(arr != nullptr);
        NT_COMPARE(arr->size(), std::size_t(1));
        NT_COMPARE(std::string(md::asText(arr->front())),
                 std::string("acoustid/track:a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d"));
        // Lossless single canonical frame is covered and omitted from residual tags.
        NT_VERIFY(!hasResidualAcoustId(*prepared));
    }

    {
        Track track;
        track.path = "/music/bad-acoust.flac";
        track.fileSize = 1024;
        track.fileMtime = 1700000000;
        track.durationMs = 8000;
        track.sampleRateHz = 44100;
        track.channels = 2;
        track.codec = "FLAC";

        MetadataBlob::FullMetadata full;
        full.tags.emplace("TITLE", std::vector<std::string>{"Bad Acoust"});
        full.tags.emplace("ACOUSTID_ID", std::vector<std::string>{
            "00000000-0000-0000-0000-000000000000",
            "not-a-valid-uuid",
            "22222222-3333-4444-8555-666666666666",
        });
        const auto encoded = MetadataBlob::encode(full);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;

        const auto prepared = scanner::prepareFileObservation(scanner::fileTagCaptureFromTrack(track));
        NT_VERIFY(prepared.has_value());
        const auto *arr = md::get<md::Value::Array>(md::member(prepared->recordingFields(), "identifiers"));
        NT_VERIFY(arr != nullptr);
        NT_COMPARE(arr->size(), std::size_t(1));
        NT_COMPARE(std::string(md::asText(arr->front())),
                 std::string("acoustid/track:22222222-3333-4444-8555-666666666666"));
        // Because invalid values were dropped, the raw frame remains preserved in residual tags.
        NT_VERIFY(hasResidualAcoustId(*prepared));
    }

    // End-to-end scan + binding emits accepted identified-by link for acoustid/track:<uuid>.
    nt::TempDir state, media;
    NT_VERIFY(state.isValid() && media.isValid());
    const nt::ScopedEnv envRoot("MUZAITEN_STATE_ROOT", state.pathString());
    auto envGen = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());

    const auto root = media.filePath("Music");
    const auto flac = root / "acoust.flac";
    NT_VERIFY(writeChordFlac(flac, "Tagged Track", "Chord Artist", "Chord LP",
        "F0E1D2C3-B4A5-4968-8776-655443322110"));

    nt::RuntimeFixture fixture;
    NT_VERIFY(fixture.start({}, 10000, &generation));
    NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    NT_VERIFY(awaitScan(fixture, root));

    const auto store = domain::CoreStore::open(pair->corePath());
    NT_VERIFY(store.has_value());
    const auto lookup = store->identifierLookup("acoustid/track:f0e1d2c3-b4a5-4968-8776-655443322110");
    NT_VERIFY(lookup.has_value());
    NT_COMPARE(lookup->state, domain::IdentifierLookupState::Unique);
    NT_COMPARE(lookup->matches.size(), std::size_t(1));
    NT_VERIFY(fixture.shutdown());
}

    void admitChromaprintIdempotentStaleAndFeaturesImport()
{
    nt::TempDir state, media;
    NT_VERIFY(state.isValid() && media.isValid());
    const nt::ScopedEnv envRoot("MUZAITEN_STATE_ROOT", state.pathString());
    auto envGen = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto flac = root / "chord.flac";
    NT_VERIFY(writeChordFlac(flac, "Chord Song", "Chord Artist", "Chord Album"));

    const std::string digestBefore = fileSha256(flac);
    const auto witnessBefore = scanPathWitness(flac.string());
    NT_VERIFY(witnessBefore.has_value());

    // Decode and verify raw chromaprint + AcoustID base64 encoding + self-alignment.
    const auto decoded = features::decodeAndFingerprintFile(flac.string(), 8000);
    NT_VERIFY2(decoded.has_value(), decoded.has_value() ? "" : decoded.error().c_str());
    NT_COMPARE(decoded->algorithm, features::kChromaprintAlgorithm);
    NT_COMPARE(decoded->durationMs, std::uint64_t(8000));
    NT_VERIFY(decoded->rawFingerprint.size() >= 16);
    NT_COMPARE(decoded->rawFingerprint.size() % 4, std::size_t(0));
    NT_VERIFY(!decoded->fromFeaturesStore);

    const auto encodedAcoust = features::encodeForAcoustId(decoded->rawFingerprint, decoded->algorithm);
    NT_VERIFY2(encodedAcoust.has_value(), encodedAcoust.has_value() ? "" : encodedAcoust.error().c_str());
    NT_VERIFY(!encodedAcoust->empty());

    const auto frames = features::unpackRawFingerprint(decoded->rawFingerprint);
    const auto selfAlign = features::alignFingerprints(frames, frames);
    NT_COMPARE(selfAlign.score, std::uint32_t(10000));
    NT_COMPARE(selfAlign.offsetMs, std::int64_t(0));
    NT_VERIFY(selfAlign.overlapMs > 2000);

    // Fast-import from features.sqlite matches (path, mtime, size) and rejects mismatches.
    const std::string featuresDb = state.filePathString("synthetic-features.sqlite");
    const std::string flacNative = flac.string();
    NT_VERIFY(createSyntheticFeaturesDb(featuresDb, flacNative,
        witnessBefore->signature.mtimeSeconds, witnessBefore->signature.size, 8000, decoded->rawFingerprint));
    const auto imported = features::readFromFeaturesStore(
        featuresDb, flacNative, witnessBefore->signature.mtimeSeconds, witnessBefore->signature.size);
    NT_VERIFY(imported.has_value());
    NT_VERIFY(imported->fromFeaturesStore);
    NT_COMPARE(imported->rawFingerprint, decoded->rawFingerprint);
    NT_VERIFY(!features::readFromFeaturesStore(
        featuresDb, flacNative, witnessBefore->signature.mtimeSeconds + 1, witnessBefore->signature.size).has_value());
    NT_VERIFY(!features::readFromFeaturesStore(
        featuresDb, flacNative, witnessBefore->signature.mtimeSeconds, witnessBefore->signature.size + 1).has_value());

    nt::RuntimeFixture fixture;
    NT_VERIFY(fixture.start({}, 10000, &generation));
    NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    NT_VERIFY(awaitScan(fixture, root));

    const std::string fileId = sqlText(coreDb,
        "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1");
    NT_VERIFY(fileId.starts_with("file_"));

    // Admit chromaprint/1 evidence.
    domain::AdmitFileChromaprint admitCmd;
    admitCmd.file = fileId;
    admitCmd.witness = *witnessBefore;
    admitCmd.algorithm = decoded->algorithm;
    admitCmd.durationMs = decoded->durationMs;
    admitCmd.fingerprint = decoded->rawFingerprint;
    admitCmd.at = nowEpochMs();

    const auto first = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), admitCmd, std::nullopt});
    NT_VERIFY2(first.has_value(), first.has_value() ? "" : first.error().detail.c_str());
    NT_VERIFY(first->changed);
    NT_VERIFY(first->evidenceId.has_value());
    const std::string evidenceId = *first->evidenceId;
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM evidence WHERE kind='chromaprint/1'"), 1);

    // Identical re-admission under a fresh command ID is idempotent.
    const auto second = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), admitCmd, std::nullopt});
    NT_VERIFY2(second.has_value(), second.has_value() ? "" : second.error().detail.c_str());
    NT_VERIFY(!second->changed);
    NT_COMPARE(second->evidenceId, std::optional<std::string>(evidenceId));
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM evidence WHERE kind='chromaprint/1'"), 1);

    // Stale witness is rejected.
    auto staleCmd = admitCmd;
    staleCmd.witness.signature.size += 1;
    const auto stale = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(staleCmd), std::nullopt});
    NT_VERIFY(!stale.has_value());
    NT_COMPARE(stale.error().code, domain::CoreErrorCode::StaleRevision);

    // Audio file bytes and mtime remain completely untouched.
    NT_COMPARE(fileSha256(flac), digestBefore);
    NT_COMPARE(scanPathWitness(flacNative), witnessBefore);

    // A file replaced since its scan waits for the next one, and so does a file
    // that no scan has read.
    const auto refused = [&](const ScanReadWitness &live) {
        auto command = admitCmd;
        command.witness = live;
        command.fingerprint.back() ^= 1;
        const auto outcome = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(command), std::nullopt});
        return !outcome && outcome.error().code == domain::CoreErrorCode::StaleRevision
            && sqlInt(coreDb, "SELECT count(*) FROM evidence WHERE kind='chromaprint/1'") == 1;
    };
    NT_VERIFY(sqlExec(coreDb, "UPDATE ops_file_capture SET observed_at=0"));
    NT_VERIFY(refused(*witnessBefore));
    NT_VERIFY(sqlExec(coreDb, "UPDATE ops_file_capture SET observed_at=1"));
    NT_VERIFY(writeChordFlac(flac, "Replaced Song", "Another Artist", "Another Album"));
    const auto replaced = scanPathWitness(flacNative);
    NT_VERIFY(replaced && replaced != witnessBefore);
    NT_VERIFY(refused(*replaced));

    NT_VERIFY(fixture.shutdown());
}

    void cliIdentityFingerprintAndMdmConformExport()
{
    const std::string ctlBin = getEnvString("MUZAITEN_BINARY");
    const std::string conformBin = getEnvString("MDM_CONFORM_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY must point to muzaiten");
    NT_VERIFY2(!conformBin.empty() && nt::fileExists(conformBin), "MDM_CONFORM_BINARY must point to mdm-conform");

    nt::TempDir state, media;
    NT_VERIFY(state.isValid() && media.isValid());
    const nt::ScopedEnv envRoot("MUZAITEN_STATE_ROOT", state.pathString());
    auto envGen = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto flac = root / "exportable.flac";
    NT_VERIFY(writeChordFlac(flac, "Exportable Chord", "Export Artist", "Export Album",
        "11223344-5566-4778-899a-aabbccddeeff"));

    std::string playlistId;
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        NT_VERIFY(awaitScan(fixture, root));

        const std::string recordingId = sqlText(coreDb, "SELECT recording FROM ops_file_capture");
        const std::string fileId = sqlText(coreDb,
            "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1");
        NT_VERIFY(recordingId.starts_with("recording_"));
        NT_VERIFY(fileId.starts_with("file_"));

        // Create a playlist referencing the recording + file so MZT export carries chromaprint/1 & acoustid/track.
        auto occBody = md::object();
        md::setMember(occBody, "status", md::stringValue("resolved"));
        md::setMember(occBody, "recording", md::stringValue(recordingId));
        md::setMember(occBody, "bound_to", md::stringValue(fileId));
        auto display = md::object();
        md::setMember(display, "title", md::stringValue("Exportable Chord"));
        md::setMember(display, "artist", md::stringValue("Export Artist"));
        md::setMember(occBody, "display", std::move(display));

        domain::CreatePlaylist createPl;
        createPl.name = "Chromaprint Export Check";
        createPl.occurrences.push_back(domain::PlaylistOccurrenceInput{md::encodeRecord(occBody)});
        const auto created = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), domain::PlaylistCommand{std::move(createPl)}, std::nullopt});
        NT_VERIFY2(created.has_value(), created.has_value() ? "" : created.error().detail.c_str());
        NT_VERIFY(created->playlistId.has_value());
        playlistId = *created->playlistId;

        NT_VERIFY(fixture.shutdown());
    }

    auto runTool = [](const std::string &program, const std::vector<std::string> &args,
                      std::string &out, std::string &err) -> int {
        const auto res = nt::runProcess(program, args, 30000);
        out = res.stdoutData;
        err = res.stderrData;
        return (res.error.empty() && !res.timedOut && res.termSignal == 0) ? res.exitCode : -1;
    };

    // First CLI run decodes & admits chromaprint/1.
    std::string out, err;
    const int rc1 = runTool(ctlBin, {"--json", "identity", "fingerprint", "--all"}, out, err);
    NT_VERIFY2(rc1 == 0, ("rc=" + std::to_string(rc1) + " out=" + out + " err=" + err).c_str());
    const auto firstJson = muzaiten::native::parseJsonObject(out).value_or(Json::object());
    NT_VERIFY2(muzaiten::native::getBool(firstJson, "ok"), out.c_str());
    NT_COMPARE(muzaiten::native::getInt(firstJson, "admitted", -1), 1);
    NT_COMPARE(muzaiten::native::getInt(firstJson, "decoded", -1), 1);
    NT_COMPARE(muzaiten::native::getInt(firstJson, "skipped", -1), 0);

    // Second CLI run skips already-fingerprinted file.
    const int rc2 = runTool(ctlBin, {"--json", "identity", "fingerprint", "--all"}, out, err);
    NT_VERIFY2(rc2 == 0, ("rc=" + std::to_string(rc2) + " out=" + out + " err=" + err).c_str());
    const auto secondJson = muzaiten::native::parseJsonObject(out).value_or(Json::object());
    NT_VERIFY(muzaiten::native::getBool(secondJson, "ok"));
    NT_COMPARE(muzaiten::native::getInt(secondJson, "admitted", -1), 0);
    NT_COMPARE(muzaiten::native::getInt(secondJson, "skipped", -1), 1);

    // Export playlist as .mzt and validate with mdm-conform --profile muzaiten.
    const std::string mztPath = state.filePathString("chromaprint-export.mzt");
    const int rc3 = runTool(ctlBin, {"--json", "export", "playlist", playlistId, mztPath}, out, err);
    NT_VERIFY2(rc3 == 0, ("rc=" + std::to_string(rc3) + " out=" + out + " err=" + err).c_str());
    NT_VERIFY2(nt::fileExists(mztPath), out.c_str());

    const int rc4 = runTool(conformBin, {"--profile", "muzaiten", mztPath}, out, err);
    NT_VERIFY2(rc4 == 0, ("rc=" + std::to_string(rc4) + " out=" + out + " err=" + err).c_str());
    const auto conformJson = muzaiten::native::parseJsonObject(out).value_or(Json::object());
    NT_COMPARE(muzaiten::native::getString(conformJson, "format"), std::string("mzt"));
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(conformJson, "diagnostics").size(), std::size_t{0});
}

    void interruptedFingerprintRunKeepsFinishedFiles()
{
    const std::string ctlBin = getEnvString("MUZAITEN_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY must point to muzaiten");
    nt::TempDir state, media;
    NT_VERIFY(state.isValid() && media.isValid());
    const nt::ScopedEnv envRoot("MUZAITEN_STATE_ROOT", state.pathString());
    auto envGen = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");
    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);

    const auto root = media.filePath("Music");
    NT_VERIFY(writeChordFlac(root / "a-first.flac", "First Chord", "Artist", "Album",
        "11223344-5566-4778-899a-aabbccddeeff"));
    NT_VERIFY(writeChordFlac(root / "b-second.flac", "Second Chord", "Artist", "Album",
        "21223344-5566-4778-899a-aabbccddeeff"));
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        NT_VERIFY(awaitScan(fixture, root));
        NT_VERIFY(fixture.shutdown());
    }

    // This decoder stops the command when it reaches the second file.
    const auto ffmpeg = nt::findExecutable("ffmpeg");
    NT_VERIFY(ffmpeg.has_value());
    const auto bin = state.filePath("bin");
    std::filesystem::create_directories(bin);
    NT_VERIFY(nt::writeFile(bin / "ffmpeg", "#!/bin/sh\ncase \"$*\" in *b-second.flac*) kill -KILL $PPID; exit 1;; esac\n"
        "exec " + ffmpeg->string() + " \"$@\"\n"));
    NT_COMPARE(::chmod((bin / "ffmpeg").c_str(), 0755), 0);
    {
        const nt::ScopedEnv path("PATH", bin.string() + ":" + getEnvString("PATH"));
        const auto interrupted = nt::runProcess(ctlBin, {"identity", "fingerprint", "--all"}, 30000);
        NT_COMPARE(interrupted.termSignal, SIGKILL);
    }

    const auto resumed = nt::runProcess(ctlBin, {"--json", "identity", "fingerprint", "--all"}, 30000);
    const auto summary = muzaiten::native::parseJsonObject(resumed.stdoutData).value_or(Json::object());
    NT_VERIFY2(resumed.exitCode == 0, resumed.stdoutData.c_str());
    NT_COMPARE(muzaiten::native::getInt(summary, "skipped", -1), 1);
    NT_COMPARE(muzaiten::native::getInt(summary, "admitted", -1), 1);
}

    void artworkPdqListingChromaprintAndCatalogueTable()
{
    // 1. In-RAM Mahaf-compatible PDQ2 perceptual hash + letterbox bar cropping.
    auto makePatternRgb = [](int w, int h, bool alt) {
        std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3U);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 3U;
                const int cx = x - w / 2;
                const int cy = y - h / 2;
                const bool ring = (cx * cx + cy * cy) < (w * w / 10);
                if (!alt) {
                    rgb[idx] = static_cast<std::uint8_t>(ring ? 240 : ((x * 255) / std::max(1, w - 1)));
                    rgb[idx + 1] = static_cast<std::uint8_t>((y * 255) / std::max(1, h - 1));
                    rgb[idx + 2] = static_cast<std::uint8_t>(((x ^ y) * 3) & 0xff);
                } else {
                    rgb[idx] = static_cast<std::uint8_t>(((x / 8 + y / 8) % 2 == 0) ? 235 : 18);
                    rgb[idx + 1] = static_cast<std::uint8_t>((255 * (h - 1 - y)) / std::max(1, h - 1));
                    rgb[idx + 2] = static_cast<std::uint8_t>(ring ? 20 : 210);
                }
            }
        }
        return rgb;
    };

    const auto coverA = makePatternRgb(128, 128, false);
    const auto coverB = makePatternRgb(128, 128, true);
    // Letterboxed version of coverA (black bars left & right, simulating 16:9 YouTube thumbnail).
    std::vector<std::uint8_t> wideA(224U * 128U * 3U, 0);
    for (int y = 0; y < 128; ++y) {
        for (int x = 0; x < 128; ++x) {
            const std::size_t src = (static_cast<std::size_t>(y) * 128U + static_cast<std::size_t>(x)) * 3U;
            const std::size_t dst = (static_cast<std::size_t>(y) * 224U + static_cast<std::size_t>(x + 48)) * 3U;
            wideA[dst] = coverA[src];
            wideA[dst + 1] = coverA[src + 1];
            wideA[dst + 2] = coverA[src + 2];
        }
    }
    const auto cropped = features::cropArtworkBarsRgb888(224, 128, wideA);
    NT_COMPARE(cropped.x, 48);
    NT_COMPARE(cropped.y, 0);
    NT_COMPARE(cropped.width, 128);
    NT_COMPARE(cropped.height, 128);
    const auto pdqA = features::computeArtworkPdq2Rgb888(128, 128, coverA);
    const auto pdqWideA = features::computeArtworkPdq2Rgb888(224, 128, wideA);
    const auto pdqB = features::computeArtworkPdq2Rgb888(128, 128, coverB);
    NT_COMPARE(features::pdqHammingDistance(pdqA.encoded, pdqWideA.encoded), 0);
    NT_VERIFY(pdqA.quality() >= features::kPdqMinimumQuality);
    NT_VERIFY(features::pdqAreClose(pdqA.encoded, pdqWideA.encoded));
    NT_VERIFY(!features::pdqAreClose(pdqA.encoded, pdqB.encoded));

    // 2. StreamingChromaprint in-RAM accumulator (no disk file needed).
    features::StreamingChromaprint streamer;
    NT_VERIFY(streamer.start(44100));
    constexpr int sampleRate = 44100;
    std::vector<std::int16_t> chunk(sampleRate);
    for (int sec = 0; sec < 16; ++sec) {
        for (int i = 0; i < sampleRate; ++i) {
            const double t = static_cast<double>(sec * sampleRate + i) / static_cast<double>(sampleRate);
            const double s = 0.35 * std::sin(2.0 * M_PI * 261.63 * t)
                + 0.25 * std::sin(2.0 * M_PI * 329.63 * t + 0.5 * std::sin(2.0 * M_PI * 2.0 * t))
                + 0.20 * std::sin(2.0 * M_PI * 392.00 * t + std::sin(2.0 * M_PI * 0.5 * t));
            chunk[static_cast<std::size_t>(i)] = static_cast<std::int16_t>(std::clamp(s, -1.0, 1.0) * 32000.0);
        }
        streamer.feedMonoInt16(chunk);
    }
    const auto streamFp = streamer.finish(16000);
    NT_VERIFY2(streamFp.has_value(), streamFp.has_value() ? "" : streamFp.error().c_str());
    NT_VERIFY(!streamFp->rawFingerprint.empty());
    NT_COMPARE(streamFp->rawFingerprint.size() % 4U, 0U);

    // 3. Domain admission: AdmitArtworkObservation (private-image/1 + depicted-by + similar-cover)
    //    and AdmitListingChromaprint (chromaprint/1 + listing-of + LSH + cross-subject audio-match/1).
    nt::TempDir state, media;
    NT_VERIFY(state.isValid() && media.isValid());
    const nt::ScopedEnv envRoot("MUZAITEN_STATE_ROOT", state.pathString());
    auto envGen = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto rootPath = media.filePath("music");
    const auto flacPath = rootPath / "Artist/Album/01-stream-match.flac";
    NT_VERIFY(writeChordFlac(flacPath, "Stream Match", "Artist", "Album"));

    nt::RuntimeFixture fixture;
    NT_VERIFY2(fixture.start({}, 10000, &generation), fixture.startupError().c_str());
    NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(rootPath)));
    NT_VERIFY(awaitScan(fixture, rootPath));

    const std::string fileId = sqlText(coreDb,
        "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1");
    NT_VERIFY(!fileId.empty());
    const std::string fileRecordingId = sqlText(coreDb,
        "SELECT ri.public_id FROM ops_file_placement p "
        "JOIN link_key k ON k.from_rid=p.file_rid AND k.relation='file-of' AND k.state=3 "
        "JOIN identity ri ON ri.rid=k.to_rid WHERE p.present=1");
    NT_VERIFY(!fileRecordingId.empty());

    const auto witness = scanPathWitness(flacPath.string());
    NT_VERIFY(witness.has_value());
    const auto localFp = features::decodeAndFingerprintFile(flacPath.string(), 8000);
    NT_VERIFY(localFp.has_value());
    domain::AdmitFileChromaprint admitLocalFp;
    admitLocalFp.file = fileId;
    admitLocalFp.witness = *witness;
    admitLocalFp.algorithm = localFp->algorithm;
    admitLocalFp.durationMs = localFp->durationMs;
    admitLocalFp.fingerprint = localFp->rawFingerprint;
    admitLocalFp.at = 1700000100000LL;
    const auto localFpRes = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(admitLocalFp), std::nullopt});
    NT_VERIFY2(localFpRes.has_value(), localFpRes.has_value() ? "" : localFpRes.error().detail.c_str());

    // Mint an extension recording + listing in Core.
    const std::string extRecId = md::TypeId::mint("recording").format();
    const std::string extListingId = md::TypeId::mint("listing").format();
    {
        auto core = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(core.has_value());
        const auto inst = core->installation();
        NT_VERIFY(inst.has_value());
        domain::AdmitCatalogue seed;
        seed.origin = inst->writerOrigin;
        auto recObj = md::object();
        md::setMember(recObj, "id", md::stringValue(extRecId));
        seed.records.push_back({md::RecordKind::Recording, md::encodeRecord(recObj)});
        auto lstObj = md::object();
        md::setMember(lstObj, "id", md::stringValue(extListingId));
        md::setMember(lstObj, "scope", md::stringValue("account"));
        md::setMember(lstObj, "service", md::stringValue("youtube-music"));
        md::setMember(lstObj, "key", md::stringValue("vid-test-1"));
        md::setMember(lstObj, "instance", md::stringValue("org.muzaiten.ytm/conn/track/recording"));
        seed.records.push_back({md::RecordKind::Listing, md::encodeRecord(lstObj)});
        const auto seeded = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(seed), std::nullopt});
        NT_VERIFY2(seeded.has_value(), seeded.has_value() ? "" : seeded.error().detail.c_str());
    }

    const auto revision = [&] { return sqlText(coreDb, "SELECT revision FROM ops_catalogue_revision"); };
    const auto beforeArtwork = revision();
    NT_VERIFY(!beforeArtwork.empty());

    // Admit two perceptually identical artworks (different sha256) and confirm similar-cover link.
    domain::AdmitArtworkObservation art1;
    art1.recording = fileRecordingId;
    art1.service = "local";
    art1.artworkKey = "local-cover-a";
    art1.sha256.fill(0x11);
    art1.format = "png";
    art1.width = 128;
    art1.height = 128;
    art1.pdq = pdqA.encoded;
    art1.at = 1700000101000LL;
    const std::string art1CmdId = md::TypeId::mint("cmd").format();
    const auto art1Res = submitCoreCommand(fixture,
        domain::CoreCommand{art1CmdId, art1, std::nullopt});
    NT_VERIFY2(art1Res.has_value(), art1Res.has_value() ? "" : art1Res.error().detail.c_str());
    NT_VERIFY(art1Res->evidenceId.has_value());
    // Receipt replay for AdmitArtworkObservation must return the original evidenceId cleanly.
    const auto art1Replay = submitCoreCommand(fixture,
        domain::CoreCommand{art1CmdId, art1, std::nullopt});
    NT_VERIFY2(art1Replay.has_value(), art1Replay.has_value() ? "" : art1Replay.error().detail.c_str());
    NT_COMPARE(art1Replay->evidenceId, art1Res->evidenceId);

    domain::AdmitArtworkObservation art2 = art1;
    art2.recording = extRecId;
    art2.service = "youtube-music";
    art2.artworkKey = "ytm-cover-a";
    art2.sha256.fill(0x22);
    art2.pdq = pdqWideA.encoded;
    art2.at = 1700000102000LL;
    const auto art2Res = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), art2, std::nullopt});
    NT_VERIFY2(art2Res.has_value(), art2Res.has_value() ? "" : art2Res.error().detail.c_str());

    NT_COMPARE(revision(), beforeArtwork);

    // Admit live-playback chromaprint on the extension listing (matching local file audio).
    domain::AdmitListingChromaprint listFp;
    listFp.listing = extListingId;
    listFp.recording = extRecId;
    listFp.algorithm = localFp->algorithm;
    listFp.durationMs = localFp->durationMs;
    listFp.fingerprint = localFp->rawFingerprint;
    listFp.at = 1700000103000LL;
    const std::string listFpCmdId = md::TypeId::mint("cmd").format();
    const auto listFpRes = submitCoreCommand(fixture,
        domain::CoreCommand{listFpCmdId, listFp, std::nullopt});
    NT_VERIFY2(listFpRes.has_value(), listFpRes.has_value() ? "" : listFpRes.error().detail.c_str());
    NT_VERIFY(listFpRes->evidenceId.has_value());
    // Receipt replay for AdmitListingChromaprint must return the original evidenceId cleanly.
    const auto listFpReplay = submitCoreCommand(fixture,
        domain::CoreCommand{listFpCmdId, listFp, std::nullopt});
    NT_VERIFY2(listFpReplay.has_value(), listFpReplay.has_value() ? "" : listFpReplay.error().detail.c_str());
    NT_COMPARE(listFpReplay->evidenceId, listFpRes->evidenceId);

    NT_COMPARE(revision(), beforeArtwork);

    // AdmitAcoustIdCandidates accepts an active listing_* subject and rejects unknown/inactive listings.
    {
        domain::AdmitAcoustIdCandidates listingCand;
        listingCand.file = extListingId;
        listingCand.acoustIdTracks = {"acoustid/track:11111111-2222-3333-4444-555555555555"};
        listingCand.recordingMbids = {"musicbrainz-recording:aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"};
        listingCand.at = 1700000103500LL;
        const auto listingCandRes = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), listingCand, std::nullopt});
        NT_VERIFY2(listingCandRes.has_value(),
                 listingCandRes.has_value() ? "" : listingCandRes.error().detail.c_str());
        NT_COMPARE(listingCandRes->revisions.size(), std::size_t{2});

        // Unknown listing_* must be rejected as unheld.
        domain::AdmitAcoustIdCandidates unknownListingCand = listingCand;
        unknownListingCand.file = md::TypeId::mint("listing").format();
        const auto unknownRes = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), unknownListingCand, std::nullopt});
        NT_VERIFY(!unknownRes.has_value());
        NT_COMPARE(unknownRes.error().code, domain::CoreErrorCode::Unheld);

        // Inactive listing_* (held without an accepted listing-of link) must be rejected as unheld.
        const std::string unlinkedListingId = md::TypeId::mint("listing").format();
        {
            auto core = domain::CoreStore::open(pair->corePath());
            NT_VERIFY(core.has_value());
            const auto inst = core->installation();
            NT_VERIFY(inst.has_value());
            domain::AdmitCatalogue seedUnlinked;
            seedUnlinked.origin = inst->writerOrigin;
            auto lstObj = md::object();
            md::setMember(lstObj, "id", md::stringValue(unlinkedListingId));
            md::setMember(lstObj, "scope", md::stringValue("account"));
            md::setMember(lstObj, "service", md::stringValue("youtube-music"));
            md::setMember(lstObj, "key", md::stringValue("vid-unlinked-1"));
            md::setMember(lstObj, "instance", md::stringValue("org.muzaiten.ytm/conn/track/recording"));
            seedUnlinked.records.push_back({md::RecordKind::Listing, md::encodeRecord(lstObj)});
            const auto seeded = submitCoreCommand(fixture,
                domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(seedUnlinked), std::nullopt});
            NT_VERIFY2(seeded.has_value(), seeded.has_value() ? "" : seeded.error().detail.c_str());
        }
        domain::AdmitAcoustIdCandidates unlinkedCand = listingCand;
        unlinkedCand.file = unlinkedListingId;
        const auto unlinkedRes = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), unlinkedCand, std::nullopt});
        NT_VERIFY(!unlinkedRes.has_value());
        NT_COMPARE(unlinkedRes.error().code, domain::CoreErrorCode::Unheld);
    }

    // Verify LSH candidate lookup finds the local file from the listing and AdmitAudioMatch links them.
    {
        auto core = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(core.has_value());
        const auto candidates = core->chromaprintLshCandidates(extListingId, 16);
        NT_VERIFY(candidates.has_value());
        const bool foundLocal = std::ranges::any_of(*candidates, [&](const auto &c) {
            return c.fileId == fileId && c.recordingId == fileRecordingId;
        });
        NT_VERIFY(foundLocal);
    }

    const auto localFrames = features::unpackRawFingerprint(localFp->rawFingerprint);
    const auto aligned = features::alignFingerprints(localFrames, localFrames);
    domain::AdmitAudioMatch matchCmd;
    matchCmd.subjectFile = extListingId;
    matchCmd.otherFile = fileId;
    matchCmd.subjectFingerprintEvidence = *listFpRes->evidenceId;
    matchCmd.otherFingerprintEvidence = *localFpRes->evidenceId;
    matchCmd.score = aligned.score;
    matchCmd.offsetMs = aligned.offsetMs;
    matchCmd.overlapMs = aligned.overlapMs;
    matchCmd.at = 1700000104000LL;
    const auto matchRes = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), matchCmd, std::nullopt});
    NT_VERIFY2(matchRes.has_value(), matchRes.has_value() ? "" : matchRes.error().detail.c_str());
    NT_VERIFY(matchRes->audioMatch.has_value());
    NT_COMPARE(matchRes->audioMatch->disposition, std::string("auto-accepted"));

    NT_VERIFY(std::stoll(revision()) > std::stoll(beforeArtwork));

    // Verify similar-cover link exists in SQLite.
    {
        sqlite3 *sql = nullptr;
        NT_COMPARE(sqlite3_open_v2(coreDb.c_str(), &sql, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        sqlite3_stmt *st = nullptr;
        NT_COMPARE(sqlite3_prepare_v2(sql, "SELECT count(*) FROM link_key WHERE relation='similar-cover' AND state=3", -1, &st, nullptr), SQLITE_OK);
        NT_COMPARE(sqlite3_step(st), SQLITE_ROW);
        NT_COMPARE(sqlite3_column_int(st, 0), 1);
        sqlite3_finalize(st);
        sqlite3_close(sql);
    }

    // 4. Unified CatalogueTrackTable: strictly manual Art width, zero right-edge gap,
    NT_VERIFY(fixture.shutdown());
}

    void draft6ArtworkIndexBatchAndResolution()
{
    nt::TempDir state, media;
    NT_VERIFY(state.isValid() && media.isValid());
    const nt::ScopedEnv envRoot("MUZAITEN_STATE_ROOT", state.pathString());
    auto envGen = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto rootPath = media.filePath("music");
    const auto flacPath = rootPath / "Artist/Album/01-art-res.flac";
    NT_VERIFY(writeChordFlac(flacPath, "Art Res", "Artist", "Album"));

    nt::RuntimeFixture fixture;
    NT_VERIFY2(fixture.start({}, 10000, &generation), fixture.startupError().c_str());
    NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(rootPath)));
    NT_VERIFY(awaitScan(fixture, rootPath));

    const std::string fileId = sqlText(coreDb,
        "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1");
    const std::string fileRecId = sqlText(coreDb,
        "SELECT ri.public_id FROM ops_file_placement p "
        "JOIN link_key k ON k.from_rid=p.file_rid AND k.relation='file-of' AND k.state=3 "
        "JOIN identity ri ON ri.rid=k.to_rid WHERE p.present=1");
    NT_VERIFY(!fileId.empty() && !fileRecId.empty());

    // Seed release A, release B (same-as alias of release A), recording B, public listing, and a multi-observation artwork
    // to test the mark-after-distance fix.
    const std::string relA = md::TypeId::mint("release").format();
    const std::string relAlias = md::TypeId::mint("release").format();
    const std::string recB = md::TypeId::mint("recording").format();
    const std::string listingId = md::TypeId::mint("listing").format();
    const std::string multiArtId = md::TypeId::mint("artwork").format();
    const std::string multiEvFar = md::TypeId::mint("evidence").format();
    const std::string multiEvClose = md::TypeId::mint("evidence").format();

    // Generate three structurally distinct covers with balanced pdq/2, placeholder/1, and palette/1.
    const auto makeCover = [](int w, int h, int kind) {
        std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3U);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 3U;
                const double fx = static_cast<double>(x) / static_cast<double>(w);
                const double fy = static_cast<double>(y) / static_cast<double>(h);
                if (kind == 0) {
                    // Radial rings + diagonal wave
                    const double r = std::hypot(fx - 0.35, fy - 0.45);
                    rgb[idx] = static_cast<std::uint8_t>(std::clamp(128.0 + 120.0 * std::sin(r * 22.0), 0.0, 255.0));
                    rgb[idx + 1] = static_cast<std::uint8_t>(std::clamp(128.0 + 115.0 * std::cos((fx * 3.0 - fy * 5.0) * M_PI), 0.0, 255.0));
                    rgb[idx + 2] = static_cast<std::uint8_t>(std::clamp(40.0 + 200.0 * fx * (1.0 - fy), 0.0, 255.0));
                } else if (kind == 1) {
                    // Asymmetric blocks + vertical chirp
                    const bool block = ((x / 20) + (y / 32) * 3) % 3 == 0;
                    rgb[idx] = block ? 230 : static_cast<std::uint8_t>(30 + ((x * 7 + y) % 160));
                    rgb[idx + 1] = static_cast<std::uint8_t>(std::clamp(128.0 + 115.0 * std::sin(fx * fx * 18.0 + fy * 7.0), 0.0, 255.0));
                    rgb[idx + 2] = block ? 40 : 210;
                } else {
                    // Quadrant gradient + hyperbolic stripes
                    const double v = std::sin((fx - 0.5) * (fy - 0.5) * 40.0);
                    rgb[idx] = static_cast<std::uint8_t>(std::clamp(128.0 + 120.0 * v, 0.0, 255.0));
                    rgb[idx + 1] = static_cast<std::uint8_t>(std::clamp(220.0 * fy, 0.0, 255.0));
                    rgb[idx + 2] = static_cast<std::uint8_t>(std::clamp(128.0 - 120.0 * std::cos(fx * 9.0 + fy * 2.0), 0.0, 255.0));
                }
            }
        }
        return rgb;
    };
    const auto sigA = features::computeArtworkSignaturesRgb888(160, 160, makeCover(160, 160, 0));
    const auto sigB = features::computeArtworkSignaturesRgb888(160, 160, makeCover(160, 160, 1));
    const auto sigC = features::computeArtworkSignaturesRgb888(160, 160, makeCover(160, 160, 2));
    NT_VERIFY(sigA.valid() && sigB.valid() && sigC.valid());
    NT_VERIFY(features::pdq2AreClose(sigA.pdq2, 160, 160, sigA.pdq2, 160, 160));
    NT_VERIFY(!features::pdq2AreClose(sigA.pdq2, 160, 160, sigB.pdq2, 160, 160));
    NT_VERIFY(!features::pdq2AreClose(sigA.pdq2, 160, 160, sigC.pdq2, 160, 160));

    // Close variant of sigA (10 flipped bits <= 29) and distant variant (30 disjoint flipped bits > 29 from both sigA and sigAClose).
    auto sigAClose = sigA.pdq2;
    for (int i = 0; i < 10; ++i) sigAClose[static_cast<std::size_t>(i / 8)] ^= static_cast<std::uint8_t>(1U << (i % 8));
    auto sigADistant = sigA.pdq2;
    for (int i = 10; i < 40; ++i) sigADistant[static_cast<std::size_t>(i / 8)] ^= static_cast<std::uint8_t>(1U << (i % 8));
    NT_VERIFY(features::pdq2AreClose(sigA.pdq2, 160, 160, sigAClose, 160, 160));
    NT_VERIFY(!features::pdq2AreClose(sigA.pdq2, 160, 160, sigADistant, 160, 160));

    {
        auto core = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(core.has_value());
        const auto inst = core->installation();
        NT_VERIFY(inst.has_value());
        domain::AdmitCatalogue seed;
        seed.origin = inst->writerOrigin;

        for (const auto &relId : {relA, relAlias}) {
            auto r = md::object();
            md::setMember(r, "id", md::stringValue(relId));
            md::setMember(r, "title", md::stringValue("Album Seed"));
            seed.records.push_back({md::RecordKind::Release, md::encodeRecord(r)});
        }
        auto rec = md::object();
        md::setMember(rec, "id", md::stringValue(recB));
        seed.records.push_back({md::RecordKind::Recording, md::encodeRecord(rec)});

        auto lst = md::object();
        md::setMember(lst, "id", md::stringValue(listingId));
        md::setMember(lst, "scope", md::stringValue("public"));
        md::setMember(lst, "service", md::stringValue("musicbrainz"));
        md::setMember(lst, "key", md::stringValue("mb-rel-1"));
        seed.records.push_back({md::RecordKind::Listing, md::encodeRecord(lst)});

        // same-as link between relA and relAlias (ordered).
        const auto [fromRel, toRel] = std::minmax(relA, relAlias);
        auto sameLink = md::object();
        md::setMember(sameLink, "id", md::stringValue(md::TypeId::mint("link").format()));
        md::setMember(sameLink, "origin", md::stringValue(inst->writerOrigin));
        md::setMember(sameLink, "from", md::stringValue(fromRel));
        md::setMember(sameLink, "relation", md::stringValue("same-as"));
        md::setMember(sameLink, "to", md::stringValue(toRel));
        md::setMember(sameLink, "state", md::stringValue("accepted"));
        md::setMember(sameLink, "at", md::Value{std::uint64_t{1700000200000ULL}});
        md::setMember(sameLink, "supersedes", md::Value{md::Value::Array{}});
        seed.records.push_back({md::RecordKind::Link, md::encodeRecord(sameLink)});

        // Seed multiArtId with TWO observations: first distant (sigC), second close to sigA (sigAClose).
        // Under the old mark-before-distance bug, scanning multiEvFar first would mark multiArtId visited
        // and skip multiEvClose!
        auto art = md::object();
        md::setMember(art, "id", md::stringValue(multiArtId));
        seed.records.push_back({md::RecordKind::Artwork, md::encodeRecord(art)});

        const auto makeSeedArtEv = [&](const std::string &evId, const std::array<std::uint8_t, 33> &pdq2,
                                       const md::Bytes &ph, const md::Bytes &pal, std::uint8_t shaFill) {
            auto src = md::object();
            md::setMember(src, "url", md::stringValue("https://example.invalid/" + evId));
            auto sigs = md::object();
            md::setMember(sigs, "pdq/2", md::Value{md::Bytes(pdq2.begin(), pdq2.end())});
            md::setMember(sigs, "placeholder/1", md::Value{ph});
            md::setMember(sigs, "palette/1", md::Value{pal});
            auto val = md::object();
            md::setMember(val, "source", std::move(src));
            md::setMember(val, "sha256", md::Value{md::Bytes(32, shaFill)});
            md::setMember(val, "format", md::stringValue("png"));
            md::setMember(val, "width", md::Value{std::uint64_t{160}});
            md::setMember(val, "height", md::Value{std::uint64_t{160}});
            md::setMember(val, "signatures", std::move(sigs));
            auto attr = md::object();
            md::setMember(attr, "scope", md::stringValue("private"));
            auto ev = md::object();
            md::setMember(ev, "id", md::stringValue(evId));
            md::setMember(ev, "class", md::stringValue("private"));
            md::setMember(ev, "subject", md::stringValue(multiArtId));
            md::setMember(ev, "kind", md::stringValue("private-image/1"));
            md::setMember(ev, "method", md::stringValue("derived"));
            md::setMember(ev, "at", md::Value{std::uint64_t{1700000200000ULL}});
            md::setMember(ev, "origin", md::stringValue(inst->writerOrigin));
            md::setMember(ev, "attribution", std::move(attr));
            md::setMember(ev, "value", std::move(val));
            return md::encodeRecord(ev);
        };
        seed.records.push_back({md::RecordKind::Evidence, makeSeedArtEv(multiEvFar, sigC.pdq2, sigC.placeholder, sigC.palette, 0x91)});
        seed.records.push_back({md::RecordKind::Evidence, makeSeedArtEv(multiEvClose, sigAClose, sigA.placeholder, sigA.palette, 0x92)});

        const auto seeded = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(seed), std::nullopt});
        NT_VERIFY2(seeded.has_value(), seeded.has_value() ? "" : seeded.error().detail.c_str());
    }

    // Confirm ops_artwork_index automatically indexed the 2 seeded observations!
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), std::string("2"));

    // Batched AdmitArtworkObservations:
    //  [0] catalogue-image/1 on relAlias (should link depicted-by to relAlias, emit similar-cover to multiArtId via multiEvClose!)
    //  [1] private-image/1 (Embedded) on fileRecId with sigB
    //  [2] duplicate sha256 of [0] on recB (must reuse [0]'s artwork entity via ops_artwork_index sha256 dedup!)
    //  [3] private-image/1 (Sidecar) on recB with 1600x900 (non-cover-shaped) & sigA.pdq2 -> MUST NOT emit similar-cover!
    //  [4] private-image/1 (Account) on recB with sigADistant (Hamming 30 > 29) -> MUST NOT emit similar-cover!
    domain::AdmitArtworkObservations batch;
    {
        domain::AdmitArtworkObservation obs0;
        obs0.release = relAlias;
        obs0.recording = fileRecId;
        obs0.sourceKind = domain::AdmitArtworkObservation::SourceKind::Catalogue;
        obs0.service = "musicbrainz";
        obs0.artworkKey = "caa-front-1";
        obs0.listing = listingId;
        obs0.sha256.fill(0xA1);
        obs0.width = 160;
        obs0.height = 160;
        obs0.format = "jpeg";
        obs0.pdq = sigA.pdq2;
        obs0.placeholder = sigA.placeholder;
        obs0.palette = sigA.palette;
        obs0.at = 1700000201000LL;
        batch.observations.push_back(obs0);

        domain::AdmitArtworkObservation obs1;
        obs1.recording = fileRecId;
        obs1.sourceKind = domain::AdmitArtworkObservation::SourceKind::Embedded;
        obs1.embeddedFile = fileId;
        obs1.embeddedPicture = 0;
        obs1.sha256.fill(0xB2);
        obs1.width = 160;
        obs1.height = 160;
        obs1.format = "png";
        obs1.pdq = sigB.pdq2;
        obs1.placeholder = sigB.placeholder;
        obs1.palette = sigB.palette;
        obs1.at = 1700000202000LL;
        batch.observations.push_back(obs1);

        domain::AdmitArtworkObservation obs2 = obs0;
        obs2.release.clear();
        obs2.recording = recB;
        obs2.at = 1700000203000LL;
        batch.observations.push_back(obs2);

        domain::AdmitArtworkObservation obs3;
        obs3.recording = recB;
        obs3.sourceKind = domain::AdmitArtworkObservation::SourceKind::Sidecar;
        obs3.sidecarLocator = "/music/Artist/Album/folder.jpg";
        obs3.sha256.fill(0xC3);
        obs3.width = 1600;
        obs3.height = 900;
        obs3.format = "jpeg";
        obs3.pdq = sigA.pdq2;
        obs3.placeholder = sigA.placeholder;
        obs3.palette = sigA.palette;
        obs3.at = 1700000204000LL;
        batch.observations.push_back(obs3);

        domain::AdmitArtworkObservation obs4;
        obs4.recording = recB;
        obs4.sourceKind = domain::AdmitArtworkObservation::SourceKind::Account;
        obs4.service = "musicbrainz";
        obs4.artworkKey = "distant";
        obs4.sha256.fill(0xD4);
        obs4.width = 160;
        obs4.height = 160;
        obs4.format = "png";
        obs4.pdq = sigADistant;
        obs4.placeholder = sigA.placeholder;
        obs4.palette = sigA.palette;
        obs4.at = 1700000205000LL;
        batch.observations.push_back(obs4);
    }

    const std::string batchCmdId = md::TypeId::mint("cmd").format();
    const auto batchRes = submitCoreCommand(fixture, domain::CoreCommand{batchCmdId, batch, std::nullopt});
    NT_VERIFY2(batchRes.has_value(), batchRes.has_value() ? "" : batchRes.error().detail.c_str());
    NT_COMPARE(batchRes->evidenceIds.size(), std::size_t{5});
    // obs2 reused obs0's exact sha256 evidenceId (zero duplicate artwork!).
    NT_COMPARE(batchRes->evidenceIds[2], batchRes->evidenceIds[0]);

    // Receipt replay of batched AdmitArtworkObservations returns identical evidenceIds!
    const auto batchReplay = submitCoreCommand(fixture, domain::CoreCommand{batchCmdId, batch, std::nullopt});
    NT_VERIFY2(batchReplay.has_value(), batchReplay.has_value() ? "" : batchReplay.error().detail.c_str());
    NT_VERIFY(batchReplay->replayed);
    NT_COMPARE(batchReplay->evidenceIds, batchRes->evidenceIds);

    // Confirm ops_artwork_index now has 2 seeded + 4 unique batch rows = 6 rows (NOT 7!), and 5 distinct artworks.
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), std::string("6"));
    NT_COMPARE(sqlText(coreDb, "SELECT count(DISTINCT artwork_rid) FROM ops_artwork_index"), std::string("5"));
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='catalogue'"), std::string("1"));
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='embedded'"), std::string("1"));
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='sidecar'"), std::string("1"));
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='url'"), std::string("2"));
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='account'"), std::string("1"));

    // Confirm mark-after-distance fix: obs0's artwork MUST have an accepted pdq-close/2 similar-cover link to multiArtId,
    // and neither obs3 (1600x900) nor obs4 (distance 30) may have any similar-cover links!
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM link_key WHERE relation='similar-cover' AND state=3"), std::string("1"));

    // Test CoreStore::resolveArtworkForSubject (preferRelease true & false, SameAs walking, localFilePaths, similarNeighbors)!
    {
        auto core = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(core.has_value());

        // Resolve (fileRecId, relA, preferRelease=true):
        // relA is same-as relAlias -> finds obs0 (sha256 0xa1...) FIRST, then fileRecId's obs1 (0xb2...) SECOND!
        const auto resRelFirst = core->resolveArtworkForSubject(fileRecId, relA, true);
        NT_VERIFY2(resRelFirst.has_value(), resRelFirst.has_value() ? "" : resRelFirst.error().detail.c_str());
        NT_COMPARE(resRelFirst->direct.size(), std::size_t{2});
        NT_COMPARE(resRelFirst->direct[0].sha256Hex, std::string("a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1"));
        NT_COMPARE(resRelFirst->direct[0].placeholderBytes, sigA.placeholder);
        NT_COMPARE(resRelFirst->direct[0].paletteBytes, sigA.palette);
        NT_COMPARE(resRelFirst->direct[1].sha256Hex, std::string("b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2"));
        NT_COMPARE(resRelFirst->direct[1].placeholderBytes, sigB.placeholder);
        NT_COMPARE(resRelFirst->direct[1].paletteBytes, sigB.palette);
        // Active local file path collected from recordingSources(fileRecId)!
        NT_COMPARE(resRelFirst->localFilePaths.size(), std::size_t{1});
        NT_COMPARE(resRelFirst->localFilePaths[0], flacPath.string());
        // One-hop accepted similar-cover neighbor multiArtId collected with its sha256/placeholder/palette!
        NT_VERIFY(!resRelFirst->similarNeighbors.empty());
        NT_COMPARE(resRelFirst->similarNeighbors[0].artworkId, multiArtId);
        NT_VERIFY(!resRelFirst->similarNeighbors[0].placeholderBytes.empty());
        NT_VERIFY(!resRelFirst->similarNeighbors[0].paletteBytes.empty());

        // Resolve with preferRelease=false: fileRecId's obs1 (0xb2...) comes BEFORE relA's obs0 (0xa1...)!
        const auto resRecFirst = core->resolveArtworkForSubject(fileRecId, relA, false);
        NT_VERIFY(resRecFirst.has_value());
        NT_COMPARE(resRecFirst->direct.size(), std::size_t{2});
        NT_COMPARE(resRecFirst->direct[0].sha256Hex, std::string("b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2"));
        NT_COMPARE(resRecFirst->direct[1].sha256Hex, std::string("a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1"));
    }

    NT_VERIFY(fixture.shutdown());

    // Schema v32 -> current migration backfill check: drop v33+ tables, set user_version=32, reopen writable -> repopulated!
    {
        sqlite3 *raw = nullptr;
        NT_COMPARE(sqlite3_open(coreDb.c_str(), &raw), SQLITE_OK);
        NT_VERIFY(sqlite3_exec(raw,
            "DROP TABLE IF EXISTS ops_retired_listing_owner;"
            "DROP INDEX IF EXISTS ops_track_owner_release;"
            "DROP INDEX IF EXISTS occurrence_recording;"
            "DROP INDEX IF EXISTS occurrence_bound;"
            "DROP INDEX IF EXISTS ops_rating_act_recording;"
            "DROP INDEX IF EXISTS ops_binding_restore_target;"
            "DROP INDEX IF EXISTS ops_binding_restore_recording;"
            "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
            "DROP TABLE ops_artwork_index; PRAGMA user_version=32;", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);
    }
    {
        nt::RuntimeFixture upgraded;
        NT_VERIFY2(upgraded.start({}, 10000, &generation), upgraded.startupError().c_str());
        NT_VERIFY(upgraded.shutdown());
    }
    NT_COMPARE(sqlText(coreDb, "PRAGMA user_version"), std::string("35"));
    NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), std::string("6"));
}

    void artworkDraft5LegacyMigrationAndCheckpointRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    const auto root = temp.filePath("profile");
    std::error_code ec;
    NT_VERIFY(std::filesystem::create_directories(root, ec) || std::filesystem::exists(root));
    ::chmod(root.c_str(), 0700);
    const nt::ScopedEnv envRoot("MUZAITEN_STATE_ROOT", root.string());

    const auto profile = AppPaths::resolveProfile();
    const auto generation = domain::GenerationId::mint();
    const auto pair = domain::HistoryPath::checked(profile, generation);
    NT_VERIFY(pair.has_value());

    // 1. Initialize a real paired Core+History store, capture its installation identity, and close it.
    std::string writerOrigin;
    std::string localListener;
    {
        std::optional<domain::CoreResult<void>> opened;
        domain::DomainCoordinator coord(*pair, domain::DomainOpen::InitializePair, [&](domain::CoreResult<void> res) {
            opened = std::move(res);
        });
        NT_VERIFY(nt::waitFor([&] { return opened.has_value(); }, 10000));
        NT_VERIFY(opened.has_value() && opened->has_value());
        const auto id = coord.identity();
        NT_VERIFY(id.has_value());
        writerOrigin = id->coreOrigin;
        localListener = id->localListener;

        bool closed = false;
        coord.close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));
    }

    // 2. Downgrade Core to schema v32 and seed Draft 5 legacy artwork records exactly as v32 wrote them:
    //    - private-image/1 ev1 with signatures: {"pdq": <33 bytes>} (only legacy key)
    //    - private-image/1 ev2 with signatures: {"pdq": <33 bytes>, "placeholder/1": <valid bytes>}
    //    - catalogue-image/1 ev3 with signatures: {"pdq": <33 bytes>}
    //    - depicted-by link relId -> art1
    //    - similar-cover link art1 -> art2 with rule: "pdq-close/1"
    const std::string coreDb = pair->corePath().filePath();
    const std::string relId = md::TypeId::mint("release").format();
    const std::string listingId = md::TypeId::mint("listing").format();
    std::string artA = md::TypeId::mint("artwork").format();
    std::string artB = md::TypeId::mint("artwork").format();
    if (artA > artB) std::swap(artA, artB);
    const std::string artC = md::TypeId::mint("artwork").format();
    const std::string ev1Id = md::TypeId::mint("evidence").format();
    const std::string ev2Id = md::TypeId::mint("evidence").format();
    const std::string ev3Id = md::TypeId::mint("evidence").format();
    const std::string depLinkId = md::TypeId::mint("link").format();
    const std::string simLinkId = md::TypeId::mint("link").format();

    // Generate a valid Draft 6 placeholder/1 for ev2 so we verify valid keys survive migration.
    std::vector<std::uint8_t> sampleRgb(64U * 64U * 3U, 0U);
    for (std::size_t y = 0; y < 64; ++y) {
        for (std::size_t x = 0; x < 64; ++x) {
            const std::size_t i = (y * 64 + x) * 3;
            sampleRgb[i] = static_cast<std::uint8_t>(x * 4);
            sampleRgb[i + 1] = static_cast<std::uint8_t>(y * 4);
            sampleRgb[i + 2] = 140;
        }
    }
    const auto validSig = features::computeArtworkSignaturesRgb888(64, 64, sampleRgb);
    NT_VERIFY(validSig.valid() && !validSig.placeholder.empty());

    const md::Bytes legacyPdq(33, std::uint8_t{0x5A});
    {
        sqlite3 *sql = nullptr;
        NT_COMPARE(sqlite3_open(coreDb.c_str(), &sql), SQLITE_OK);
        const auto closeSql = nt::makeScopeGuard([&] { sqlite3_close(sql); });
        NT_COMPARE(sqlite3_exec(sql,
            "PRAGMA foreign_keys=ON;"
            "DROP TABLE IF EXISTS ops_retired_listing_owner;"
            "DROP INDEX IF EXISTS ops_track_owner_release;"
            "DROP INDEX IF EXISTS occurrence_recording;"
            "DROP INDEX IF EXISTS occurrence_bound;"
            "DROP INDEX IF EXISTS ops_rating_act_recording;"
            "DROP INDEX IF EXISTS ops_binding_restore_target;"
            "DROP INDEX IF EXISTS ops_binding_restore_recording;"
            "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
            "DROP TABLE ops_artwork_index; PRAGMA user_version=32;",
                              nullptr, nullptr, nullptr), SQLITE_OK);

        const auto execBind = [&](const char *query, const std::function<void(sqlite3_stmt *)> &bind) -> sqlite3_int64 {
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(sql, query, -1, &st, nullptr) != SQLITE_OK) {
                throw std::runtime_error(std::string("sqlite3_prepare_v2 failed: ") + sqlite3_errmsg(sql) + " (" + query + ")");
            }
            const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(st); });
            bind(st);
            if (sqlite3_step(st) != SQLITE_DONE) {
                throw std::runtime_error(std::string("sqlite3_step failed: ") + sqlite3_errmsg(sql) + " (" + query + ")");
            }
            return sqlite3_last_insert_rowid(sql);
        };
        const auto getOrInsertIdentity = [&](const std::string &pubId, const char *reqKind) -> sqlite3_int64 {
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(sql, "SELECT rid FROM identity WHERE public_id=?1", -1, &st, nullptr) != SQLITE_OK) {
                throw std::runtime_error(std::string("prepare identity failed: ") + sqlite3_errmsg(sql));
            }
            sqlite3_bind_text(st, 1, pubId.c_str(), static_cast<int>(pubId.size()), SQLITE_TRANSIENT);
            sqlite3_int64 rid = 0;
            if (sqlite3_step(st) == SQLITE_ROW) rid = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
            if (rid > 0) return rid;
            return execBind("INSERT INTO identity(public_id,required_kind) VALUES(?1,?2)", [&](sqlite3_stmt *s) {
                sqlite3_bind_text(s, 1, pubId.c_str(), static_cast<int>(pubId.size()), SQLITE_TRANSIENT);
                sqlite3_bind_text(s, 2, reqKind, -1, SQLITE_STATIC);
            });
        };
        const auto insertEntity = [&](const std::string &pubId, const char *kind, const md::Bytes &body) -> sqlite3_int64 {
            const sqlite3_int64 rid = getOrInsertIdentity(pubId, kind);
            execBind("INSERT INTO record(rid,kind,body) VALUES(?1,?2,?3)", [&](sqlite3_stmt *s) {
                sqlite3_bind_int64(s, 1, rid);
                sqlite3_bind_text(s, 2, kind, -1, SQLITE_STATIC);
                sqlite3_bind_blob(s, 3, body.data(), static_cast<int>(body.size()), SQLITE_TRANSIENT);
            });
            execBind("INSERT INTO entity(rid,kind) VALUES(?1,?2)", [&](sqlite3_stmt *s) {
                sqlite3_bind_int64(s, 1, rid);
                sqlite3_bind_text(s, 2, kind, -1, SQLITE_STATIC);
            });
            return rid;
        };

        const sqlite3_int64 originRid = getOrInsertIdentity(writerOrigin, "origin");

        auto relBody = md::object();
        md::setMember(relBody, "id", md::stringValue(relId));
        md::setMember(relBody, "title", md::stringValue("Draft 5 Legacy Album"));
        const sqlite3_int64 relRid = insertEntity(relId, "release", md::encodeRecord(relBody));

        auto listBody = md::object();
        md::setMember(listBody, "id", md::stringValue(listingId));
        md::setMember(listBody, "scope", md::stringValue("public"));
        md::setMember(listBody, "service", md::stringValue("musicbrainz"));
        md::setMember(listBody, "key", md::stringValue("legacy-mb-rel"));
        insertEntity(listingId, "listing", md::encodeRecord(listBody));

        auto artBodyA = md::object();
        md::setMember(artBodyA, "id", md::stringValue(artA));
        const sqlite3_int64 artARid = insertEntity(artA, "artwork", md::encodeRecord(artBodyA));

        auto artBodyB = md::object();
        md::setMember(artBodyB, "id", md::stringValue(artB));
        const sqlite3_int64 artBRid = insertEntity(artB, "artwork", md::encodeRecord(artBodyB));

        auto artBodyC = md::object();
        md::setMember(artBodyC, "id", md::stringValue(artC));
        const sqlite3_int64 artCRid = insertEntity(artC, "artwork", md::encodeRecord(artBodyC));

        const auto insertArtworkEv = [&](const std::string &evId, sqlite3_int64 artRid, const std::string &artId,
                                         const char *evKind, std::uint8_t shaFill, bool withPlaceholder,
                                         bool catalogue) -> sqlite3_int64 {
            auto sigs = md::object();
            md::setMember(sigs, "pdq", md::Value{legacyPdq});
            if (withPlaceholder) md::setMember(sigs, "placeholder/1", md::Value{validSig.placeholder});

            auto val = md::object();
            if (catalogue) {
                md::setMember(val, "service", md::stringValue("musicbrainz"));
                md::setMember(val, "key", md::stringValue("legacy-caa-front"));
            } else {
                auto acc = md::object();
                md::setMember(acc, "service", md::stringValue("legacy-ext"));
                md::setMember(acc, "key", md::stringValue("legacy-key-" + std::to_string(shaFill)));
                auto src = md::object();
                md::setMember(src, "account", std::move(acc));
                md::setMember(val, "source", std::move(src));
            }
            md::setMember(val, "sha256", md::Value{md::Bytes(32, shaFill)});
            md::setMember(val, "format", md::stringValue("image/png"));
            md::setMember(val, "width", md::Value{std::uint64_t{160}});
            md::setMember(val, "height", md::Value{std::uint64_t{160}});
            md::setMember(val, "signatures", std::move(sigs));

            auto attr = md::object();
            if (catalogue) {
                md::setMember(attr, "scope", md::stringValue("public"));
                md::setMember(attr, "ref", md::stringValue(listingId));
            } else {
                md::setMember(attr, "scope", md::stringValue("private"));
            }

            auto ev = md::object();
            md::setMember(ev, "id", md::stringValue(evId));
            if (!catalogue) md::setMember(ev, "class", md::stringValue("private"));
            md::setMember(ev, "subject", md::stringValue(artId));
            md::setMember(ev, "kind", md::stringValue(evKind));
            md::setMember(ev, "method", md::stringValue("derived"));
            md::setMember(ev, "at", md::Value{std::uint64_t{1700000100000ULL}});
            md::setMember(ev, "origin", md::stringValue(writerOrigin));
            md::setMember(ev, "attribution", std::move(attr));
            md::setMember(ev, "value", std::move(val));

            const md::Bytes encoded = md::encodeRecord(ev);
            const sqlite3_int64 rid = getOrInsertIdentity(evId, "evidence");
            execBind("INSERT INTO record(rid,kind,body) VALUES(?1,'evidence',?2)", [&](sqlite3_stmt *s) {
                sqlite3_bind_int64(s, 1, rid);
                sqlite3_bind_blob(s, 2, encoded.data(), static_cast<int>(encoded.size()), SQLITE_TRANSIENT);
            });
            execBind("INSERT INTO evidence(rid,subject_rid,kind,origin_rid) VALUES(?1,?2,?3,?4)", [&](sqlite3_stmt *s) {
                sqlite3_bind_int64(s, 1, rid);
                sqlite3_bind_int64(s, 2, artRid);
                sqlite3_bind_text(s, 3, evKind, -1, SQLITE_STATIC);
                sqlite3_bind_int64(s, 4, originRid);
            });
            return rid;
        };

        const sqlite3_int64 ev1Rid = insertArtworkEv(ev1Id, artARid, artA, "private-image/1", 0x11, false, false);
        const sqlite3_int64 ev2Rid = insertArtworkEv(ev2Id, artBRid, artB, "private-image/1", 0x22, true, false);
        (void)insertArtworkEv(ev3Id, artCRid, artC, "catalogue-image/1", 0x33, false, true);

        const auto insertAcceptedLink = [&](const std::string &linkId, sqlite3_int64 fromRid, const std::string &fromId,
                                            const char *relation, sqlite3_int64 toRid, const std::string &toId,
                                            const char *rule, const std::vector<std::pair<sqlite3_int64, std::string>> &citesList) {
            auto linkObj = md::object();
            md::setMember(linkObj, "id", md::stringValue(linkId));
            md::setMember(linkObj, "origin", md::stringValue(writerOrigin));
            md::setMember(linkObj, "from", md::stringValue(fromId));
            md::setMember(linkObj, "relation", md::stringValue(relation));
            md::setMember(linkObj, "to", md::stringValue(toId));
            md::setMember(linkObj, "rule", md::stringValue(rule));
            md::setMember(linkObj, "state", md::stringValue("accepted"));
            md::setMember(linkObj, "at", md::Value{std::uint64_t{1700000101000ULL}});
            md::setMember(linkObj, "supersedes", md::Value{md::Value::Array{}});
            md::Value::Array citesArr;
            for (const auto &[cid, cstr] : citesList) citesArr.push_back(md::stringValue(cstr));
            md::setMember(linkObj, "cites", md::Value{std::move(citesArr)});
            const md::Bytes encoded = md::encodeRecord(linkObj);

            const sqlite3_int64 lRid = getOrInsertIdentity(linkId, "link");
            execBind("INSERT INTO record(rid,kind,body) VALUES(?1,'link',?2)", [&](sqlite3_stmt *s) {
                sqlite3_bind_int64(s, 1, lRid);
                sqlite3_bind_blob(s, 2, encoded.data(), static_cast<int>(encoded.size()), SQLITE_TRANSIENT);
            });
            const sqlite3_int64 kRow = execBind(
                "INSERT INTO link_key(from_rid,relation,to_term,to_rid,state,negative,verifies) VALUES(?1,?2,?3,?4,3,0,0)",
                [&](sqlite3_stmt *s) {
                    sqlite3_bind_int64(s, 1, fromRid);
                    sqlite3_bind_text(s, 2, relation, -1, SQLITE_STATIC);
                    sqlite3_bind_text(s, 3, toId.c_str(), static_cast<int>(toId.size()), SQLITE_TRANSIENT);
                    sqlite3_bind_int64(s, 4, toRid);
                });
            execBind("INSERT INTO link(rid,k,origin_rid,state,private_rid,private_derived) VALUES(?1,?2,?3,'accepted',NULL,0)",
                [&](sqlite3_stmt *s) {
                    sqlite3_bind_int64(s, 1, lRid);
                    sqlite3_bind_int64(s, 2, kRow);
                    sqlite3_bind_int64(s, 3, originRid);
                });
            execBind("INSERT INTO link_head(k,rid) VALUES(?1,?2)", [&](sqlite3_stmt *s) {
                sqlite3_bind_int64(s, 1, kRow);
                sqlite3_bind_int64(s, 2, lRid);
            });
            for (const auto &[cid, cstr] : citesList) {
                execBind("INSERT INTO cites(revision_rid,cited_rid) VALUES(?1,?2)", [&](sqlite3_stmt *s) {
                    sqlite3_bind_int64(s, 1, lRid);
                    sqlite3_bind_int64(s, 2, cid);
                });
            }
        };

        insertAcceptedLink(depLinkId, relRid, relId, "depicted-by", artARid, artA,
                           "org.muzaiten.artwork-observation/1", {{ev1Rid, ev1Id}});
        std::vector<std::pair<sqlite3_int64, std::string>> simCites{{ev1Rid, ev1Id}, {ev2Rid, ev2Id}};
        if (simCites[0].second > simCites[1].second) std::swap(simCites[0], simCites[1]);
        insertAcceptedLink(simLinkId, artARid, artA, "similar-cover", artBRid, artB,
                           "pdq-close/1", simCites);
        NT_COMPARE(sqlite3_exec(sql, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr), SQLITE_OK);

        // 3. NB6 guard check on the un-upgraded read-only v32 store (while WAL shm is active):
        //    legacy pdq-close/1 similar-cover links must NEVER leak through similarCovers or resolveArtworkForSubject.
        {
            const auto ro = domain::CoreStore::open(pair->corePath());
            NT_VERIFY2(ro.has_value(), ro.has_value() ? "" : ro.error().detail.c_str());
            const auto covers = ro->similarCovers(artA);
            NT_VERIFY(covers.has_value());
            NT_VERIFY(covers->empty());
            const auto resolved = ro->resolveArtworkForSubject({}, relId, true);
            NT_VERIFY(resolved.has_value());
            NT_COMPARE(resolved->direct.size(), std::size_t{1});
            NT_VERIFY(resolved->similarNeighbors.empty());
        }
    }

    // 4. Open paired store writable as v33 -> triggers v32->v33 migration, then publish & verify a real Draft 6 checkpoint!
    const std::filesystem::path recoveryDir = temp.filePath("recovery");
    NT_VERIFY(std::filesystem::create_directories(recoveryDir, ec) || std::filesystem::exists(recoveryDir));
    ::chmod(recoveryDir.c_str(), 0700);

    domain::CheckpointManifest publishedManifest;
    {
        std::optional<domain::CoreResult<void>> opened;
        domain::DomainCoordinator coord(*pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            opened = std::move(res);
        });
        NT_VERIFY(nt::waitFor([&] { return opened.has_value(); }, 10000));
        NT_VERIFY2(opened.has_value() && opened->has_value(),
                 opened.has_value() && !opened->has_value() ? opened->error().detail.c_str() : "open timed out");

        // Verify current schema & migrated records.
        NT_COMPARE(sqlText(coreDb, "PRAGMA user_version"), std::string("35"));
        NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), std::string("3"));
        NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE pdq2 IS NOT NULL"), std::string("0"));
        NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE placeholder IS NOT NULL"), std::string("1"));
        NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM link_key WHERE relation='similar-cover'"), std::string("0"));
        NT_COMPARE(sqlText(coreDb, "SELECT count(*) FROM record r JOIN identity i ON i.rid=r.rid WHERE i.public_id='"
                                 + simLinkId + "'"), std::string("0"));

        // Inspect decoded CBOR bodies of ev1, ev2, ev3: "pdq" must be gone and NEVER relabeled to "pdq/2".
        const auto readEvidenceBody = [&](const std::string &evId) -> md::Value {
            sqlite3 *sql = nullptr;
            if (sqlite3_open_v2(coreDb.c_str(), &sql, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
                throw std::runtime_error("sqlite3_open_v2 failed");
            }
            const auto closeSql = nt::makeScopeGuard([&] { sqlite3_close(sql); });
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(sql, "SELECT r.body FROM record r JOIN identity i ON i.rid=r.rid WHERE i.public_id=?1",
                                   -1, &st, nullptr) != SQLITE_OK) {
                throw std::runtime_error(std::string("prepare readEvidenceBody failed: ") + sqlite3_errmsg(sql));
            }
            const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(st); });
            sqlite3_bind_text(st, 1, evId.c_str(), static_cast<int>(evId.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_ROW) {
                throw std::runtime_error("evidence row not found: " + evId);
            }
            const auto *ptr = static_cast<const std::uint8_t *>(sqlite3_column_blob(st, 0));
            const int len = sqlite3_column_bytes(st, 0);
            return md::decodeRecord(md::ByteView(ptr, static_cast<std::size_t>(len)));
        };

        const auto body1 = readEvidenceBody(ev1Id);
        NT_VERIFY(md::member(md::member(body1, "value"), "signatures") == nullptr);

        const auto body2 = readEvidenceBody(ev2Id);
        const auto *sigs2 = md::member(md::member(body2, "value"), "signatures");
        NT_VERIFY(sigs2 != nullptr);
        NT_VERIFY(md::member(*sigs2, "pdq") == nullptr);
        NT_VERIFY(md::member(*sigs2, "pdq/2") == nullptr);
        NT_VERIFY(md::member(*sigs2, "placeholder/1") != nullptr);

        const auto body3 = readEvidenceBody(ev3Id);
        NT_VERIFY(md::member(md::member(body3, "value"), "signatures") == nullptr);

        // Publish a real Draft 6 checkpoint (runs full DocumentReader + Draft 6 verification!).
        std::optional<domain::CoreResult<domain::CheckpointOutcome>> ckptRes;
        const auto req = domain::checkpoint(
            coord, coord.aliveToken(), recoveryDir, domain::CheckpointMode::Advance,
            [&](domain::CoreResult<domain::CheckpointOutcome> res) {
                ckptRes = std::move(res);
            });
        NT_VERIFY2(req.has_value(), req.has_value() ? "" : req.error().detail.c_str());
        NT_VERIFY(nt::waitFor([&] { return ckptRes.has_value(); }, 15000));
        NT_VERIFY2(ckptRes.has_value() && ckptRes->has_value(),
                 ckptRes.has_value() && !ckptRes->has_value() ? ckptRes->error().detail.c_str() : "checkpoint timed out");
        NT_VERIFY(ckptRes.value()->published);
        publishedManifest = ckptRes.value()->manifest;
        NT_VERIFY(!publishedManifest.segments.empty());

        bool closed = false;
        coord.close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));
    }

    // 5. Verify checkpoint chain standalone and restore into a brand-new fresh store!
    const auto verified = domain::verifyCheckpoint(recoveryDir, publishedManifest.lineage);
    NT_VERIFY2(verified.has_value(), verified.has_value() ? "" : verified.error().detail.c_str());

    const std::filesystem::path restoreDest = temp.filePath("restored");

    domain::RestoreCheckpoint restoreCmd;
    restoreCmd.source = recoveryDir;
    restoreCmd.destination = restoreDest;
    restoreCmd.lineage = publishedManifest.lineage;
    restoreCmd.point = publishedManifest.segments.back();
    restoreCmd.operation = "draft5-migration-restore-test";
    restoreCmd.listener = localListener;

    const auto restored = domain::restoreCheckpoint(restoreCmd);
    NT_VERIFY2(restored.has_value(), restored.has_value() ? "" : restored.error().detail.c_str());

    // Open the restored Core store and confirm migrated artworks survived intact without legacy links.
    const auto restoredGen = domain::GenerationId::parse(restored->installed.installation);
    NT_VERIFY(restoredGen.has_value());
    AppPaths::Profile restoredProfile;
    restoredProfile.root = restoreDest.string();
    restoredProfile.data = (restoreDest / "data").string();
    restoredProfile.state = (restoreDest / "state").string();
    restoredProfile.cache = (restoreDest / "cache").string();
    restoredProfile.config = (restoreDest / "config").string();
    const auto restoredPair = domain::HistoryPath::checked(restoredProfile, *restoredGen);
    NT_VERIFY(restoredPair.has_value());

    {
        std::optional<domain::CoreResult<void>> openedRestored;
        domain::DomainCoordinator restoredCoord(*restoredPair, domain::DomainOpen::ExistingPair,
                                                [&](domain::CoreResult<void> res) {
                                                    openedRestored = std::move(res);
                                                });
        NT_VERIFY(nt::waitFor([&] { return openedRestored.has_value(); }, 10000));
        NT_VERIFY2(openedRestored.has_value() && openedRestored->has_value(),
                 openedRestored.has_value() && !openedRestored->has_value()
                     ? openedRestored->error().detail.c_str()
                     : "restored open timed out");

        const auto restoredCore = domain::CoreStore::open(restoredPair->corePath());
        NT_VERIFY2(restoredCore.has_value(), restoredCore.has_value() ? "" : restoredCore.error().detail.c_str());
        const auto restoredArt = restoredCore->resolveArtworkForSubject({}, relId, true);
        NT_VERIFY(restoredArt.has_value());
        NT_COMPARE(restoredArt->direct.size(), std::size_t{1});
        NT_COMPARE(restoredArt->direct[0].artworkId, artA);
        NT_VERIFY(restoredArt->similarNeighbors.empty());

        bool closed = false;
        restoredCoord.close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));
    }
}

};
NT_MAIN(CoreChromaprintEvidenceTest)
