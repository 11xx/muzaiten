#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ServiceRouting.h"
#include "../domain/DomainStoreFixture.h"
#include "harness/ContractFakeBackend.h"
#include "harness/ProcessResourceProbe.h"
#include "harness/SqliteScaleProbe.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "player/PlayerCore.h"
#include "projections/CatalogueSnapshot.h"
#include "runtime/CoreClient.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeHost.h"
#include "search/SearchRecord.h"

#include <sqlite3.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace muzaiten;
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using namespace muzaiten::projections;
using namespace muzaiten::p4;
using muzaiten::native::Json;

namespace {

std::string envValue(const char *name, std::string_view fallback = {})
{
    const char *v = std::getenv(name);
    return (v != nullptr && v[0] != '\0') ? std::string(v) : std::string(fallback);
}

bool envIsSet(const char *name) noexcept
{
    return std::getenv(name) != nullptr;
}

int envIntValue(const char *name) noexcept
{
    const char *v = std::getenv(name);
    if (v == nullptr || v[0] == '\0') {
        return 0;
    }
    return std::atoi(v);
}

// Deterministic canonical UUIDv7 TypeID for fast reproducible scale fixtures.
std::string makeDeterministicTypeId(std::string_view prefix, std::uint64_t seed)
{
    TypeId::Entropy entropy{};
    const std::uint64_t mix = (seed * 11400714819323198485ULL) ^ 0x9e3779b97f4a7c15ULL;
    entropy[0] = static_cast<std::uint8_t>((seed >> 8) & 0xFFu);
    entropy[1] = static_cast<std::uint8_t>(seed & 0xFFu);
    for (int i = 0; i < 8; ++i) {
        entropy[2 + i] = static_cast<std::uint8_t>((mix >> (i * 8)) & 0xFFu);
    }
    return TypeId::mint(prefix, 1700000000000LL + static_cast<std::int64_t>(seed >> 12), entropy).format();
}

void appendCborHead(std::vector<std::uint8_t> &out, std::uint8_t major, std::uint64_t arg)
{
    const std::uint8_t hi = static_cast<std::uint8_t>(major << 5);
    if (arg < 24) {
        out.push_back(static_cast<std::uint8_t>(hi | arg));
    } else if (arg < 256) {
        out.push_back(static_cast<std::uint8_t>(hi | 24));
        out.push_back(static_cast<std::uint8_t>(arg));
    } else if (arg < 65536) {
        out.push_back(static_cast<std::uint8_t>(hi | 25));
        out.push_back(static_cast<std::uint8_t>(arg >> 8));
        out.push_back(static_cast<std::uint8_t>(arg & 0xFFu));
    } else {
        out.push_back(static_cast<std::uint8_t>(hi | 26));
        out.push_back(static_cast<std::uint8_t>((arg >> 24) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((arg >> 16) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((arg >> 8) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>(arg & 0xFFu));
    }
}

void appendCborText(std::vector<std::uint8_t> &out, std::string_view text)
{
    appendCborHead(out, 3, text.size());
    out.insert(out.end(),
               reinterpret_cast<const std::uint8_t *>(text.data()),
               reinterpret_cast<const std::uint8_t *>(text.data() + text.size()));
}

// Encodes a single-recording, single-local-file ops_source_group CBOR blob.
std::vector<std::uint8_t> encodeLocalSourceGroup(std::string_view recId,
                                                 std::string_view fileId,
                                                 std::string_view fullPath,
                                                 std::uint64_t scanRoot)
{
    std::vector<std::uint8_t> out;
    out.reserve(recId.size() + fileId.size() + fullPath.size() + 32);
    appendCborHead(out, 4, 2);              // [members, sources]
    appendCborHead(out, 4, 1);              // [recId]
    appendCborText(out, recId);
    appendCborHead(out, 4, 1);              // [source]
    appendCborHead(out, 4, 3);              // [fileId, addr, bindings]
    appendCborText(out, fileId);
    appendCborHead(out, 4, 3);              // [locator, present, root]
    appendCborText(out, fullPath);
    out.push_back(0xF5u);                   // true
    appendCborHead(out, 0, scanRoot);
    appendCborHead(out, 4, 1);              // [binding]
    appendCborHead(out, 4, 4);              // [recId, [], [], null]
    appendCborText(out, recId);
    appendCborHead(out, 4, 0);              // []
    appendCborHead(out, 4, 0);              // []
    out.push_back(0xF6u);                   // null
    return out;
}

std::vector<QueueOccurrenceInput> makeQueueInputs(int startIndex, int count,
                                                  const std::vector<std::string> &recIds,
                                                  const std::vector<std::string> &fileIds)
{
    std::vector<QueueOccurrenceInput> out;
    out.reserve(static_cast<std::size_t>(count));
    const int n = static_cast<int>(recIds.size());
    for (int i = 0; i < count; ++i) {
        const int idx = (startIndex + i) % n;
        auto body = object();
        auto display = object();
        setMember(display, "title", stringValue("Scale Track " + std::to_string(idx)));
        setMember(display, "artist", stringValue("Artist " + std::to_string(idx % 200)));
        setMember(display, "album", stringValue("Album " + std::to_string(idx / 10)));
        setMember(display, "duration_ms", Value{std::uint64_t{180000 + static_cast<std::uint64_t>(idx % 120) * 1000}});
        setMember(body, "display", std::move(display));
        setMember(body, "recording", stringValue(recIds[static_cast<std::size_t>(idx)]));
        setMember(body, "status", stringValue("resolved"));
        setMember(body, "bound_to", stringValue(fileIds[static_cast<std::size_t>(idx)]));
        out.push_back({{}, {encodeRecord(body)}, {}});
    }
    return out;
}

struct ScaleFixtureInfo {
    std::string rootPath;
    std::string generationText;
    std::string coreFile;
    std::string catalogueIdxPath;
    int trackCount = 0;
    int currentQueueSize = 0;
    int savedQueueCount = 0;
    int savedQueueSize = 0;
    std::vector<std::string> sampleRecordings;
    std::vector<std::string> sampleFiles;
};

bool openCloseCoordinator(const HistoryPath &pair, DomainOpen mode,
                          std::function<bool(DomainCoordinator &)> onReady = {},
                          std::string *errorOut = nullptr)
{
    std::optional<CoreResult<void>> opened;
    DomainCoordinator owner(pair, mode, [&](CoreResult<void> res) {
        opened = std::move(res);
    });
    (void)nt::waitFor([&] { return opened.has_value(); }, 120000);
    if (!opened || !*opened) {
        if (errorOut) {
            *errorOut = opened ? opened->error().detail : "DomainCoordinator open timed out";
        }
        return false;
    }
    bool workOk = true;
    if (onReady) {
        workOk = onReady(owner);
    }
    bool closed = false;
    owner.close([&] { closed = true; });
    (void)nt::waitFor([&] { return closed; }, 30000);
    if (!closed && errorOut) {
        *errorOut = "DomainCoordinator close timed out";
    }
    return workOk && closed;
}

bool submitCoreCommandSync(DomainCoordinator &owner, domain::CoreCommand cmd, std::string *errorOut = nullptr)
{
    std::optional<CoreResult<CoreCommandOutcome>> out;
    const auto admitted = owner.submit(owner.aliveToken(), std::move(cmd), [&](CoreResult<CoreCommandOutcome> res) {
        out = std::move(res);
    });
    if (!admitted) {
        if (errorOut) *errorOut = admitted.error().detail;
        return false;
    }
    (void)nt::waitFor([&] { return out.has_value(); }, 30000);
    if (!out || !*out) {
        if (errorOut) *errorOut = out ? out->error().detail : "Core submit timed out";
        return false;
    }
    return true;
}

bool seedScaleFixture(const std::string &rootPath, int trackCount, ScaleFixtureInfo &info, std::string *errorOut)
{
    std::error_code ec;
    std::filesystem::create_directories(rootPath, ec);
    ::setenv("MUZAITEN_STATE_ROOT", rootPath.c_str(), 1);

    const auto profile = AppPaths::resolveProfile();
    const auto gen = GenerationId::mint();
    const auto pair = HistoryPath::checked(profile, gen);
    if (!pair) {
        if (errorOut) *errorOut = pair.error().detail;
        return false;
    }

    // 1. Initialize a clean v31 Core + History pair with valid witnesses.
    if (!openCloseCoordinator(*pair, DomainOpen::InitializePair, {}, errorOut)) {
        return false;
    }

    // Read listener id before bulk seeding.
    std::string listenerId;
    {
        const auto ro = CoreStore::open(pair->corePath());
        if (!ro) {
            if (errorOut) *errorOut = ro.error().detail;
            return false;
        }
        const auto inst = ro->installation();
        if (!inst) {
            if (errorOut) *errorOut = inst.error().detail;
            return false;
        }
        listenerId = inst->listener;
    }

    const std::string coreFile = pair->corePath().filePath();

    // Pre-encode a small pool of genuine zstd-compressed MetadataBlobs so backfill decoding is real.
    constexpr int kArchivePoolSize = 64;
    std::array<MetadataBlob::Encoded, kArchivePoolSize> archivePool;
    for (int p = 0; p < kArchivePoolSize; ++p) {
        MetadataBlob::FullMetadata meta;
        meta.codec = "flac";
        meta.sampleRateHz = 44100;
        meta.bitrateKbps = 900;
        meta.channels = 2;
        meta.bitDepth = 16;
        meta.tags.emplace("TITLE", std::vector<std::string>{"Scale Track " + std::to_string(p)});
        meta.tags.emplace("ARTIST", std::vector<std::string>{"Scale Artist " + std::to_string(p % 16)});
        meta.tags.emplace("ALBUMARTIST", std::vector<std::string>{"Scale Artist " + std::to_string(p % 16)});
        meta.tags.emplace("ALBUM", std::vector<std::string>{"Scale Album " + std::to_string(p % 8)});
        meta.tags.emplace("DATE", std::vector<std::string>{"2025"});
        meta.tags.emplace("TRACKNUMBER", std::vector<std::string>{std::to_string((p % 12) + 1)});
        meta.tags.emplace("DISCNUMBER", std::vector<std::string>{"1"});
        meta.tags.emplace("GENRE", std::vector<std::string>{"Electronic"});
        meta.tags.emplace("RATING", std::vector<std::string>{std::to_string(20 + (p % 5) * 20)});
        archivePool[static_cast<std::size_t>(p)] = MetadataBlob::encode(meta);
    }

    auto comparableVal = object();
    setMember(comparableVal, "duration", Value{std::uint64_t{180000}});
    const auto comparableBytes = encodeRecord(comparableVal);
    const auto emptyMapBytes = encodeRecord(object());

    const int queueSampleCount = std::min(trackCount, 1000);
    std::vector<std::string> sampleRecordings;
    std::vector<std::string> sampleFiles;
    sampleRecordings.reserve(static_cast<std::size_t>(queueSampleCount));
    sampleFiles.reserve(static_cast<std::size_t>(queueSampleCount));

    // 2. Bulk seed N tracks directly into core.sqlite inside one transaction.
    {
        sqlite3 *raw = nullptr;
        if (sqlite3_open_v2(coreFile.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            if (errorOut) *errorOut = "Failed to open core.sqlite for seeding";
            if (raw) sqlite3_close(raw);
            return false;
        }
        const auto closeRaw = nt::makeScopeGuard([raw] { sqlite3_close(raw); });

        auto execSql = [&](const char *sql) -> bool {
            char *errMsg = nullptr;
            const int rc = sqlite3_exec(raw, sql, nullptr, nullptr, &errMsg);
            if (rc != SQLITE_OK) {
                if (errorOut) *errorOut = errMsg ? errMsg : sqlite3_errmsg(raw);
                if (errMsg) sqlite3_free(errMsg);
                return false;
            }
            return true;
        };

        if (!execSql("PRAGMA foreign_keys=ON; PRAGMA synchronous=OFF; PRAGMA cache_size=-65536; PRAGMA temp_store=MEMORY; BEGIN;")) {
            return false;
        }
        if (!execSql("INSERT INTO ops_file_root(root,absolute_path,epoch) VALUES(1,'/synthetic-scale-lib',1);")) {
            return false;
        }

        sqlite3_stmt *insIdentity = nullptr;
        sqlite3_stmt *insPlacement = nullptr;
        sqlite3_stmt *insCapture = nullptr;
        sqlite3_stmt *insContent = nullptr;
        sqlite3_stmt *insSummary = nullptr;
        sqlite3_stmt *insSourceGroup = nullptr;

        auto prep = [&](const char *sql, sqlite3_stmt **out) -> bool {
            if (sqlite3_prepare_v2(raw, sql, -1, out, nullptr) != SQLITE_OK) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            return true;
        };
        const auto finalizeAll = nt::makeScopeGuard([&] {
            sqlite3_finalize(insIdentity);
            sqlite3_finalize(insPlacement);
            sqlite3_finalize(insCapture);
            sqlite3_finalize(insContent);
            sqlite3_finalize(insSummary);
            sqlite3_finalize(insSourceGroup);
        });

        if (!prep("INSERT INTO identity(rid,public_id,required_kind) VALUES(?1,?2,?3)", &insIdentity)
            || !prep("INSERT INTO ops_file_placement(root,relative_path,file_rid,version,byte_size,mtime_seconds,mtime_nanoseconds,present,pending) "
                     "VALUES(1,?1,?2,1,24000000,1700000000,0,1,0)", &insPlacement)
            || !prep("INSERT INTO ops_file_capture(file_rid,version,byte_size,mtime_seconds,mtime_nanoseconds,recording,track,assignments,evidence,archive,archive_size,comparable,subject_evidence,observed_at) "
                     "VALUES(?1,1,24000000,1700000000,0,?2,NULL,?3,?4,?5,?6,?7,?8,1700000000000)", &insCapture)
            || !prep("INSERT INTO ops_binding_content(file_rid,first_serial,version,root_device,root_inode,file_device,file_inode,ctime_seconds,ctime_nanoseconds) "
                     "VALUES(?1,?2,1,'1','1','1',?3,1700000000,0)", &insContent)
            || !prep("INSERT INTO ops_file_summary(file_rid,version,title,artist_name,album_artist_name,album_title,"
                     "title_sort,artist_sort,album_artist_sort,album_sort,date,original_date,track_number,disc_number,"
                     "duration_ms,sample_rate_hz,bitrate_kbps,channels,bit_depth,codec,file_rating,genres,media_tags,mb_recording_id,mb_release_group_id) "
                     "VALUES(?1,1,?2,?3,?3,?4,?2,?3,?3,?4,'2025','2025',?5,1,180000,44100,900,2,16,'flac',?6,'electronic','','','')", &insSummary)
            || !prep("INSERT INTO ops_source_group(canonical,body) VALUES(?1,?2)", &insSourceGroup)) {
            return false;
        }

        // Start synthetic rids safely above core_meta/listener/origin rids.
        sqlite3_int64 nextRid = 100;

        // Shared evidence identity per 1000 tracks keeps identity table focused on files+recordings while satisfying FKs.
        const int evidenceBuckets = std::max(1, (trackCount + 999) / 1000);
        std::vector<std::string> evidenceIds;
        evidenceIds.reserve(static_cast<std::size_t>(evidenceBuckets));
        for (int b = 0; b < evidenceBuckets; ++b) {
            const std::string evId = makeDeterministicTypeId("evidence", 0xE0000000ULL + static_cast<std::uint64_t>(b));
            sqlite3_bind_int64(insIdentity, 1, nextRid++);
            sqlite3_bind_text(insIdentity, 2, evId.c_str(), static_cast<int>(evId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(insIdentity, 3, "evidence", 8, SQLITE_STATIC);
            if (sqlite3_step(insIdentity) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insIdentity);
            evidenceIds.push_back(evId);
        }

        for (int i = 0; i < trackCount; ++i) {
            const sqlite3_int64 fileRid = nextRid++;
            const sqlite3_int64 recRid = nextRid++;
            const std::string fileId = makeDeterministicTypeId("file", 0x10000000ULL + static_cast<std::uint64_t>(i));
            const std::string recId = makeDeterministicTypeId("recording", 0x20000000ULL + static_cast<std::uint64_t>(i));

            if (i < queueSampleCount) {
                sampleRecordings.push_back(recId);
                sampleFiles.push_back(fileId);
            }

            // identity (file)
            sqlite3_bind_int64(insIdentity, 1, fileRid);
            sqlite3_bind_text(insIdentity, 2, fileId.c_str(), static_cast<int>(fileId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(insIdentity, 3, "file", 4, SQLITE_STATIC);
            if (sqlite3_step(insIdentity) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insIdentity);

            // identity (recording)
            sqlite3_bind_int64(insIdentity, 1, recRid);
            sqlite3_bind_text(insIdentity, 2, recId.c_str(), static_cast<int>(recId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(insIdentity, 3, "recording", 9, SQLITE_STATIC);
            if (sqlite3_step(insIdentity) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insIdentity);

            char relPath[64];
            const int albumNum = i / 10;
            const int trackNum = (i % 10) + 1;
            const int relLen = std::snprintf(relPath, sizeof(relPath), "a%06d/t%07d.flac", albumNum, i);
            std::string fullPath;
            fullPath.reserve(21 + static_cast<std::size_t>(relLen));
            fullPath.append("/synthetic-scale-lib/");
            fullPath.append(relPath, static_cast<std::size_t>(relLen));

            // ops_file_placement
            sqlite3_bind_text(insPlacement, 1, relPath, relLen, SQLITE_TRANSIENT);
            sqlite3_bind_int64(insPlacement, 2, fileRid);
            if (sqlite3_step(insPlacement) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insPlacement);

            // ops_file_capture
            const auto &enc = archivePool[static_cast<std::size_t>(i % kArchivePoolSize)];
            const auto &evId = evidenceIds[static_cast<std::size_t>(i / 1000)];
            sqlite3_bind_int64(insCapture, 1, fileRid);
            sqlite3_bind_text(insCapture, 2, recId.c_str(), static_cast<int>(recId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_blob(insCapture, 3, emptyMapBytes.data(), static_cast<int>(emptyMapBytes.size()), SQLITE_STATIC);
            sqlite3_bind_text(insCapture, 4, evId.c_str(), static_cast<int>(evId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_blob(insCapture, 5, enc.data.data(), static_cast<int>(enc.data.size()), SQLITE_STATIC);
            sqlite3_bind_int64(insCapture, 6, enc.rawSize);
            sqlite3_bind_blob(insCapture, 7, comparableBytes.data(), static_cast<int>(comparableBytes.size()), SQLITE_STATIC);
            sqlite3_bind_blob(insCapture, 8, emptyMapBytes.data(), static_cast<int>(emptyMapBytes.size()), SQLITE_STATIC);
            if (sqlite3_step(insCapture) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insCapture);

            // ops_binding_content
            char inodeBuf[32];
            const int inodeLen = std::snprintf(inodeBuf, sizeof(inodeBuf), "%d", 100000 + i);
            sqlite3_bind_int64(insContent, 1, fileRid);
            sqlite3_bind_int64(insContent, 2, static_cast<sqlite3_int64>(i + 1));
            sqlite3_bind_text(insContent, 3, inodeBuf, inodeLen, SQLITE_TRANSIENT);
            if (sqlite3_step(insContent) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insContent);

            // ops_file_summary (triggers automatically clear ops_file_summary_pending!)
            char titleBuf[48];
            char artistBuf[32];
            char albumBuf[32];
            const int titleLen = std::snprintf(titleBuf, sizeof(titleBuf), "Scale Track %d", i);
            const int artistLen = std::snprintf(artistBuf, sizeof(artistBuf), "Scale Artist %d", albumNum % 500);
            const int albumLen = std::snprintf(albumBuf, sizeof(albumBuf), "Scale Album %d", albumNum);
            sqlite3_bind_int64(insSummary, 1, fileRid);
            sqlite3_bind_text(insSummary, 2, titleBuf, titleLen, SQLITE_TRANSIENT);
            sqlite3_bind_text(insSummary, 3, artistBuf, artistLen, SQLITE_TRANSIENT);
            sqlite3_bind_text(insSummary, 4, albumBuf, albumLen, SQLITE_TRANSIENT);
            sqlite3_bind_int(insSummary, 5, trackNum);
            sqlite3_bind_int(insSummary, 6, 20 + (i % 5) * 20);
            if (sqlite3_step(insSummary) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insSummary);

            // ops_source_group
            const auto groupBlob = encodeLocalSourceGroup(recId, fileId, fullPath, 1);
            sqlite3_bind_text(insSourceGroup, 1, recId.c_str(), static_cast<int>(recId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_blob(insSourceGroup, 2, groupBlob.data(), static_cast<int>(groupBlob.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(insSourceGroup) != SQLITE_DONE) {
                if (errorOut) *errorOut = sqlite3_errmsg(raw);
                return false;
            }
            sqlite3_reset(insSourceGroup);
        }

        if (!execSql("UPDATE ops_catalogue_revision SET revision=1 WHERE singleton=1; COMMIT;")) {
            return false;
        }
        if (!execSql("PRAGMA synchronous=FULL; PRAGMA wal_checkpoint(TRUNCATE);")) {
            return false;
        }

        // Verify foreign keys and empty ops_file_summary_pending.
        sqlite3_stmt *checkStmt = nullptr;
        if (sqlite3_prepare_v2(raw, "PRAGMA foreign_key_check", -1, &checkStmt, nullptr) != SQLITE_OK) {
            if (errorOut) *errorOut = "foreign_key_check prepare failed";
            return false;
        }
        const bool hasFkViolations = (sqlite3_step(checkStmt) == SQLITE_ROW);
        sqlite3_finalize(checkStmt);
        if (hasFkViolations) {
            if (errorOut) *errorOut = "Seeded fixture has foreign key violations";
            return false;
        }
    }

    // 3. Seed current queue (200 tracks), 3 saved queues (250 tracks each), and 50 active ratings via DomainCoordinator.
    const int currentQueueSize = std::min(trackCount, 200);
    const int savedQueueCount = 3;
    const int savedQueueSize = std::min(trackCount, 250);
    const int ratedCount = std::min(trackCount, 50);

    if (!openCloseCoordinator(*pair, DomainOpen::ExistingPair, [&](DomainCoordinator &owner) {
            QueueMetadata currentMeta;
            currentMeta.key = "queue:scale-current";
            currentMeta.currentIndex = 0;
            currentMeta.playNextIndex = 1;
            currentMeta.sourceKind = "queue";
            currentMeta.savedAt = 1700000001;
            if (!submitCoreCommandSync(owner, domain::CoreCommand{
                    "seed-current-queue",
                    QueueCommand{ReplaceCurrentQueue{currentMeta, makeQueueInputs(0, currentQueueSize, sampleRecordings, sampleFiles)}},
                    {}}, errorOut)) {
                return false;
            }

            for (int q = 0; q < savedQueueCount; ++q) {
                QueueMetadata savedMeta;
                savedMeta.name = "Saved Queue " + std::to_string(q + 1);
                savedMeta.currentIndex = 0;
                savedMeta.playNextIndex = 1;
                savedMeta.sourceKind = "queue";
                savedMeta.savedAt = 1700000100 + q;
                if (!submitCoreCommandSync(owner, domain::CoreCommand{
                        "seed-saved-queue-" + std::to_string(q),
                        QueueCommand{SaveNamedQueue{savedMeta, makeQueueInputs(q * 150, savedQueueSize, sampleRecordings, sampleFiles)}},
                        {}}, errorOut)) {
                    return false;
                }
            }

            {
                AdmitCatalogue recBatch;
                recBatch.records.reserve(static_cast<std::size_t>(ratedCount));
                for (int r = 0; r < ratedCount; ++r) {
                    auto body = object();
                    setMember(body, "id", stringValue(sampleRecordings[static_cast<std::size_t>(r)]));
                    setMember(body, "title", stringValue("Scale Track " + std::to_string(r)));
                    recBatch.records.push_back({RecordKind::Recording, encodeRecord(body)});
                }
                if (!submitCoreCommandSync(owner, domain::CoreCommand{
                        "seed-rated-recordings",
                        std::move(recBatch),
                        {}}, errorOut)) {
                    return false;
                }
            }

            for (int r = 0; r < ratedCount; ++r) {
                if (!submitCoreCommandSync(owner, domain::CoreCommand{
                        makeDeterministicTypeId("edit", 0x30000000ULL + static_cast<std::uint64_t>(r)),
                        EditAnnotation{listenerId, sampleRecordings[static_cast<std::size_t>(r)],
                                       1700001000 + r, RatingEdit{static_cast<unsigned>(20 + (r % 5) * 20)}},
                        {}}, errorOut)) {
                    return false;
                }
                if (r >= 10) continue;
                if (!submitCoreCommandSync(owner, domain::CoreCommand{
                        makeDeterministicTypeId("edit", 0x31000000ULL + static_cast<std::uint64_t>(r)),
                        EditAnnotation{listenerId, sampleRecordings[static_cast<std::size_t>(r)], 1700001100 + r,
                                       PreferenceEdit{r % 2 ? Preference::Dislike : Preference::Like}},
                        {}}, errorOut)) {
                    return false;
                }
            }
            return true;
        }, errorOut)) {
        return false;
    }

    // 4. Reopen and close DomainCoordinator once more so the mapped source-index projection matches the final stamp/frontier!
    if (!openCloseCoordinator(*pair, DomainOpen::ExistingPair, {}, errorOut)) {
        return false;
    }

    // 5. Seed minimal library.sqlite (scan root) and state.sqlite (offline scrobble) for clean RuntimeHost open.
    {
        const auto stores = StoreGeneration::select();
        Database libDb("scale-seed-lib");
        if (!libDb.open(stores.library(true).path())) {
            if (errorOut) *errorOut = "Failed to open library.sqlite for seeding";
            return false;
        }
        ScanRoot root;
        root.name = "Synthetic Scale";
        root.path = "/synthetic-scale-lib";
        root.scanEnabled = true;
        root.libraryEnabled = true;
        (void)libDb.saveScanRoot(root);

        SettingsStore stateStore(stores.settings(true).path());
        (void)stateStore.setSetting("scrobble.offline", "true");
        (void)stateStore.setSetting("extensions/secret-backend", "session-memory");
    }

    // 5b. Prime auxiliary runtime stores (e.g. extensions-outbox.sqlite) once so the seeded fixture
    // represents a healthy already-initialized local store rather than first-boot schema migration.
    {
        RuntimeHost primeHost(RuntimeHost::Mode::Inline, []() -> PlaybackBackend * {
            return new ContractFakeBackend();
        });
        CoreClient primeClient(primeHost, "p4-scale-prime");
        std::string primeErr;
        auto failConn = primeHost.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
            primeErr = r.summary();
        });
        primeHost.start(StoreGeneration::select(), gen);
        (void)nt::waitFor([&] { return primeClient.isReady() || !primeErr.empty(); }, 30000);
        if (!primeClient.isReady()) {
            if (errorOut) *errorOut = primeErr.empty() ? "Prime runtime start failed" : primeErr;
            return false;
        }
        auto *primeCore = primeHost.inlineRuntime();
        if (primeCore && primeCore->extensionHost()) {
            (void)nt::waitFor([&] {
                return muzaiten::native::getBool(
                    primeCore->extensionHost()->handleIpc("extensions-status", Json::object()),
                    "storage_ready");
            }, 5000);
        }
        bool stopped = false;
        auto stopConn = primeHost.stopped.connectScoped([&](bool) {
            stopped = true;
        });
        primeHost.shutdown(std::chrono::milliseconds(10000));
        (void)nt::waitFor([&] { return stopped; }, 11000);
        if (!stopped) {
            if (errorOut) *errorOut = "Prime runtime shutdown timed out";
            return false;
        }
    }

    // 6. Write a CatalogueSnapshot mapped projection (.idx) matching the scale (capped at 100K entries if 1M to keep fixture disk modest, or full N).
    const std::string catalogueIdxPath = (std::filesystem::path(AppPaths::cacheDir(profile, true)) / "scale-catalogue.idx").string();
    {
        CatalogueBuildInput input;
        input.searchCacheFormatVersion = 1;
        input.foldVersion = 1;
        input.schemaVersion = 1;
        input.catalogueRevision = 1;
        const int idxCount = std::min(trackCount, 100000);
        input.tracks.reserve(static_cast<std::size_t>(idxCount));
        for (int i = 0; i < idxCount; ++i) {
            CatalogueBuildTrack bt;
            auto &r = bt.record;
            const int albumNum = i / 10;
            char pathBuf[96];
            char fnameBuf[32];
            std::snprintf(pathBuf, sizeof(pathBuf), "/synthetic-scale-lib/a%06d/t%07d.flac", albumNum, i);
            std::snprintf(fnameBuf, sizeof(fnameBuf), "t%07d.flac", i);
            r.path = pathBuf;
            r.filename = fnameBuf;
            r.title = "Scale Track " + std::to_string(i);
            r.artistName = "Scale Artist " + std::to_string(albumNum % 500);
            r.albumArtistName = r.artistName;
            r.albumTitle = "Scale Album " + std::to_string(albumNum);
            r.date = "2025";
            r.codec = "flac";
            r.rating0To100 = 20 + (i % 5) * 20;
            r.durationMs = 180000;
            r.sampleRateHz = 44100;
            r.bitrateKbps = 900;
            r.channels = 2;
            r.bitDepth = 16;
            r.source = Search::TrackSource::Local;
            LocalFileIdentity lf;
            lf.id = makeDeterministicTypeId("file", 0x10000000ULL + static_cast<std::uint64_t>(i));
            lf.placementVersion = 1;
            r.localFile = lf;
            LocalCatalogueIdentity lc;
            lc.recording = makeDeterministicTypeId("recording", 0x20000000ULL + static_cast<std::uint64_t>(i));
            lc.canonicalRecording = lc.recording;
            lc.observedRecording = lc.recording;
            r.localCatalogue = lc;
            Search::foldRecordFields(r);
            bt.fileRating = r.rating0To100;
            bt.hasUserRating = (i < ratedCount);
            input.tracks.push_back(std::move(bt));
        }
        std::string err;
        if (!writeCatalogueProjection(catalogueIdxPath, "scale-stamp-1", input, {}, &err)) {
            if (errorOut) *errorOut = err;
            return false;
        }
    }

    info.rootPath = rootPath;
    info.generationText = gen.text();
    info.coreFile = coreFile;
    info.catalogueIdxPath = catalogueIdxPath;
    info.trackCount = trackCount;
    info.currentQueueSize = currentQueueSize;
    info.savedQueueCount = savedQueueCount;
    info.savedQueueSize = savedQueueSize;
    info.sampleRecordings.assign(sampleRecordings.begin(), sampleRecordings.begin() + std::min<std::size_t>(50, sampleRecordings.size()));
    info.sampleFiles.assign(sampleFiles.begin(), sampleFiles.begin() + std::min<std::size_t>(50, sampleFiles.size()));

    // Save fixture metadata manifest for check_scale.py reuse across cold/warm child processes.
    const Json meta = Json::object({
        {"generation", info.generationText},
        {"tracks", trackCount},
        {"current_queue_size", currentQueueSize},
        {"saved_queue_count", savedQueueCount},
        {"saved_queue_size", savedQueueSize},
        {"catalogue_idx_rel", "cache/scale-catalogue.idx"},
        {"sample_recordings", muzaiten::native::toJsonStringArray(info.sampleRecordings)},
        {"sample_files", muzaiten::native::toJsonStringArray(info.sampleFiles)},
    });
    if (!nt::writeFile(std::filesystem::path(rootPath) / "fixture_meta.json", meta.dump())) {
        if (errorOut) *errorOut = "Failed to write fixture_meta.json";
        return false;
    }
    return true;
}

bool loadScaleFixtureInfo(const std::string &rootPath, ScaleFixtureInfo &info, std::string *errorOut)
{
    const auto raw = nt::readFile(std::filesystem::path(rootPath) / "fixture_meta.json");
    if (!raw.has_value()) {
        if (errorOut) *errorOut = "Missing fixture_meta.json in " + rootPath;
        return false;
    }
    const auto parsed = muzaiten::native::parseJsonObject(*raw);
    if (!parsed.has_value()) {
        if (errorOut) *errorOut = "Invalid fixture_meta.json: " + parsed.error();
        return false;
    }
    const Json &obj = *parsed;
    info.rootPath = rootPath;
    info.generationText = muzaiten::native::getString(obj, "generation");
    info.trackCount = muzaiten::native::getInt(obj, "tracks");
    info.currentQueueSize = muzaiten::native::getInt(obj, "current_queue_size");
    info.savedQueueCount = muzaiten::native::getInt(obj, "saved_queue_count");
    info.savedQueueSize = muzaiten::native::getInt(obj, "saved_queue_size");
    info.catalogueIdxPath = (std::filesystem::path(rootPath) / muzaiten::native::getString(obj, "catalogue_idx_rel")).string();
    info.sampleRecordings = muzaiten::native::getStringList(obj, "sample_recordings");
    info.sampleFiles = muzaiten::native::getStringList(obj, "sample_files");
    ::setenv("MUZAITEN_STATE_ROOT", rootPath.c_str(), 1);
    const auto gen = GenerationId::parse(info.generationText);
    if (!gen) {
        if (errorOut) *errorOut = "Invalid generation in fixture_meta.json";
        return false;
    }
    const auto corePath = CorePath::checked(AppPaths::resolveProfile(), *gen);
    if (!corePath) {
        if (errorOut) *errorOut = corePath.error().detail;
        return false;
    }
    info.coreFile = corePath->filePath();
    return true;
}

Json sqlSummaryToJson(const SqliteScaleProbe::Summary &s)
{
    return Json::object({
        {"query_count", static_cast<std::int64_t>(s.queryCount)},
        {"total_fullscan_steps", static_cast<std::int64_t>(s.totalFullscanSteps)},
        {"non_allowlisted_fullscan_steps", static_cast<std::int64_t>(s.nonAllowlistedFullscanSteps)},
        {"total_vm_steps", static_cast<std::int64_t>(s.totalVmSteps)},
        {"total_sort_steps", static_cast<std::int64_t>(s.totalSortSteps)},
        {"total_rows_emitted", static_cast<std::int64_t>(s.totalRowsEmitted)},
        {"total_decoded_column_bytes", static_cast<std::int64_t>(s.totalDecodedColumnBytes)},
    });
}

std::string formatNonAllowlistedFullscans(const std::vector<SqliteScaleProbe::StatementRecord> &stmts)
{
    std::string out;
    for (const auto &rec : stmts) {
        if (!rec.allowlisted && rec.fullscanSteps > 0) {
            if (!out.empty()) out.push_back('\n');
            out += "FULLSCAN=" + std::to_string(rec.fullscanSteps)
                + " VM=" + std::to_string(rec.vmSteps)
                + " ROWS=" + std::to_string(rec.rowsEmitted)
                + " SQL=" + rec.normalizedSql;
        }
    }
    return out;
}

} // namespace

class P4ScaleWitnessTest final {
public:
    NT_SUITE(P4ScaleWitnessTest)
        NT_CASE(fileSummaryBackfillSoundnessAndZeroFullscan)
        NT_CASE(playlistRecordingBatchMatchesSingleReads)
        NT_CASE(queueSessionRoutingDiffAndLazyHydration)
        NT_CASE(honestScaleWitnessStartupReadsAndResources)
    NT_END_SUITE()

private:
    // ---- I17 + CoreStore: hasUnbackfilledFileSummaries() soundness & O(1) FULLSCAN_STEP==0 ----
    void fileSummaryBackfillSoundnessAndZeroFullscan()
    {
        if (envIsSet("MUZAITEN_P4_SCALE_ONLY_BENCH")) {
            NT_SKIP("Running benchmark-only mode");
        }

        const auto preserveEnv = nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT");
        nt::TempDir tempDir;
        NT_VERIFY(tempDir.isValid());

        ScaleFixtureInfo fixture;
        std::string err;
        NT_VERIFY2(seedScaleFixture(tempDir.pathString(), 1000, fixture, &err), err);

        const auto gen = GenerationId::parse(fixture.generationText);
        NT_VERIFY(gen.has_value());
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        NT_VERIFY(pair.has_value());

        // 1. Healthy backfilled v31 store -> false with FULLSCAN_STEP == 0.
        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            NT_VERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            NT_VERIFY(unbackfilled.has_value());
            NT_COMPARE(*unbackfilled, false);
            const auto summary = SqliteScaleProbe::summary();
            NT_VERIFY2(summary.nonAllowlistedFullscanSteps == 0,
                       formatNonAllowlistedFullscans(SqliteScaleProbe::statements()));
            NT_COMPARE(summary.totalFullscanSteps, std::uint64_t{0});
            NT_COMPARE(summary.queryCount, std::uint64_t{1});
            NT_COMPARE(summary.totalRowsEmitted, std::uint64_t{0});
        }

        // 2. Delete 5 rows directly via raw SQL -> trigger populates ops_file_summary_pending -> true with FULLSCAN_STEP == 0.
        {
            sqlite3 *raw = nullptr;
            NT_COMPARE(sqlite3_open_v2(fixture.coreFile.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = nt::makeScopeGuard([raw] { sqlite3_close(raw); });
            int persist = 1;
            NT_COMPARE(sqlite3_file_control(raw, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
            NT_COMPARE(sqlite3_exec(raw,
                "DELETE FROM ops_file_summary WHERE file_rid IN (SELECT file_rid FROM ops_file_summary ORDER BY file_rid LIMIT 5);"
                "PRAGMA wal_checkpoint(TRUNCATE);",
                nullptr, nullptr, nullptr), SQLITE_OK);
        }
        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            NT_VERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            NT_VERIFY(unbackfilled.has_value());
            NT_COMPARE(*unbackfilled, true);
            const auto summary = SqliteScaleProbe::summary();
            NT_COMPARE(summary.nonAllowlistedFullscanSteps, std::uint64_t{0});
            NT_COMPARE(summary.totalFullscanSteps, std::uint64_t{0});
        }

        // 3. Partial backfill (2 of 5) -> still true; remaining 3 -> false with FULLSCAN_STEP == 0.
        NT_VERIFY2(openCloseCoordinator(*pair, DomainOpen::ExistingPair, [&](DomainCoordinator &owner) {
            auto pump = [&](unsigned limit) -> std::optional<std::size_t> {
                std::optional<CoreResult<std::size_t>> out;
                owner.backfillFileSummaries(owner.aliveToken(), limit, [&](CoreResult<std::size_t> res) {
                    out = std::move(res);
                });
                (void)nt::waitFor([&] { return out.has_value(); }, 10000);
                return (out && *out) ? std::optional<std::size_t>(**out) : std::nullopt;
            };
            if (pump(2) != std::optional<std::size_t>(2)) return false;
            {
                SqliteScaleProbe::Scope probe;
                const auto ro = CoreStore::open(pair->corePath());
                if (!ro) return false;
                SqliteScaleProbe::reset();
                const auto stillNeeds = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
                if (!stillNeeds || !*stillNeeds) return false;
                if (SqliteScaleProbe::summary().nonAllowlistedFullscanSteps != 0) return false;
            }
            if (pump(10) != std::optional<std::size_t>(3)) return false;
            if (pump(10) != std::optional<std::size_t>(0)) return false;
            return true;
        }, &err), err);

        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            NT_VERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            NT_VERIFY(unbackfilled.has_value());
            NT_COMPARE(*unbackfilled, false);
            NT_COMPARE(SqliteScaleProbe::summary().nonAllowlistedFullscanSteps, std::uint64_t{0});
            NT_COMPARE(SqliteScaleProbe::summary().totalFullscanSteps, std::uint64_t{0});
        }

        // 4. Version mismatch on 1 summary row -> trigger detects -> true -> backfill repairs -> false.
        {
            sqlite3 *raw = nullptr;
            NT_COMPARE(sqlite3_open_v2(fixture.coreFile.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = nt::makeScopeGuard([raw] { sqlite3_close(raw); });
            int persist = 1;
            NT_COMPARE(sqlite3_file_control(raw, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
            NT_COMPARE(sqlite3_exec(raw,
                "UPDATE ops_file_summary SET version=99 WHERE file_rid=(SELECT file_rid FROM ops_file_summary ORDER BY file_rid LIMIT 1);"
                "PRAGMA wal_checkpoint(TRUNCATE);",
                nullptr, nullptr, nullptr), SQLITE_OK);
        }
        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            NT_VERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            NT_VERIFY(unbackfilled.has_value());
            NT_COMPARE(*unbackfilled, true);
            NT_COMPARE(SqliteScaleProbe::summary().nonAllowlistedFullscanSteps, std::uint64_t{0});
        }
        NT_VERIFY2(openCloseCoordinator(*pair, DomainOpen::ExistingPair, [&](DomainCoordinator &owner) {
            std::optional<CoreResult<std::size_t>> out;
            owner.backfillFileSummaries(owner.aliveToken(), 10, [&](CoreResult<std::size_t> res) {
                out = std::move(res);
            });
            (void)nt::waitFor([&] { return out.has_value(); }, 10000);
            return out && *out && **out == 1;
        }, &err), err);
        {
            const auto ro = CoreStore::open(pair->corePath());
            NT_VERIFY(ro.has_value());
            NT_COMPARE(DomainStoreFixture::hasUnbackfilledFileSummaries(*ro).value_or(true), false);
        }

        // 5. Pre-existing v30 store opened read-only WITHOUT migration stays 100% sound and read-only.
        {
            sqlite3 *raw = nullptr;
            NT_COMPARE(sqlite3_open_v2(fixture.coreFile.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = nt::makeScopeGuard([raw] { sqlite3_close(raw); });
            int persist = 1;
            NT_COMPARE(sqlite3_file_control(raw, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
            NT_COMPARE(sqlite3_exec(raw,
                "DROP TRIGGER ops_file_summary_pending_capture_ins;"
                "DROP TRIGGER ops_file_summary_pending_capture_upd;"
                "DROP TRIGGER ops_file_summary_pending_capture_del;"
                "DROP TRIGGER ops_file_summary_pending_summary_ins;"
                "DROP TRIGGER ops_file_summary_pending_summary_upd;"
                "DROP TRIGGER ops_file_summary_pending_summary_del;"
                "DROP TABLE ops_file_summary_pending;"
                "DROP TABLE IF EXISTS ops_retired_listing_owner;"
                "DROP INDEX IF EXISTS ops_track_owner_release;"
                "DROP INDEX IF EXISTS occurrence_recording;"
                "DROP INDEX IF EXISTS occurrence_bound;"
                "DROP INDEX IF EXISTS ops_rating_act_recording;"
                "DROP INDEX IF EXISTS ops_binding_restore_target;"
                "DROP INDEX IF EXISTS ops_binding_restore_recording;"
                "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
                "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
                "DROP INDEX IF EXISTS idx_ops_artwork_sha256;"
                "DROP INDEX IF EXISTS idx_ops_artwork_artwork;"
                "DROP TABLE IF EXISTS ops_artwork_index;"
                "DELETE FROM ops_file_summary WHERE file_rid=(SELECT file_rid FROM ops_file_summary ORDER BY file_rid LIMIT 1);"
                "PRAGMA user_version=30;"
                "PRAGMA wal_checkpoint(TRUNCATE);",
                nullptr, nullptr, nullptr), SQLITE_OK);
        }
        {
            const auto beforeBytes = nt::readFile(fixture.coreFile);
            NT_VERIFY(beforeBytes.has_value());
            const std::string hashBefore = nt::sha256Hex(*beforeBytes);

            const auto roV30 = CoreStore::open(pair->corePath());
            NT_VERIFY2(roV30.has_value(), roV30 ? "" : roV30.error().detail);
            const auto needsV30 = DomainStoreFixture::hasUnbackfilledFileSummaries(*roV30);
            NT_VERIFY(needsV30.has_value());
            NT_COMPARE(*needsV30, true);

            const auto afterBytes = nt::readFile(fixture.coreFile);
            NT_VERIFY(afterBytes.has_value());
            NT_COMPARE(nt::sha256Hex(*afterBytes), hashBefore);
        }

        // Writable open upgrades v30 -> v31, seeds ops_file_summary_pending, and completes backfill.
        NT_VERIFY2(openCloseCoordinator(*pair, DomainOpen::ExistingPair, [&](DomainCoordinator &owner) {
            std::optional<CoreResult<std::size_t>> out;
            owner.backfillFileSummaries(owner.aliveToken(), 10, [&](CoreResult<std::size_t> res) {
                out = std::move(res);
            });
            (void)nt::waitFor([&] { return out.has_value(); }, 10000);
            return out && *out && **out == 1;
        }, &err), err);
        {
            SqliteScaleProbe::Scope probe;
            const auto roV31 = CoreStore::open(pair->corePath());
            NT_VERIFY(roV31.has_value());
            SqliteScaleProbe::reset();
            NT_COMPARE(DomainStoreFixture::hasUnbackfilledFileSummaries(*roV31).value_or(true), false);
            NT_COMPARE(SqliteScaleProbe::summary().nonAllowlistedFullscanSteps, std::uint64_t{0});
            NT_COMPARE(SqliteScaleProbe::summary().totalFullscanSteps, std::uint64_t{0});
        }
    }

    // ---- Batch playlist resolution answers each query like the single-recording read, whatever the query order ----
    void playlistRecordingBatchMatchesSingleReads()
    {
        if (envIsSet("MUZAITEN_P4_SCALE_ONLY_BENCH")) {
            NT_SKIP("Running benchmark-only mode");
        }

        const auto preserveEnv = nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT");
        nt::TempDir tempDir;
        NT_VERIFY(tempDir.isValid());

        ScaleFixtureInfo fixture;
        std::string err;
        NT_VERIFY2(seedScaleFixture(tempDir.pathString(), 1000, fixture, &err), err);

        const auto gen = GenerationId::parse(fixture.generationText);
        NT_VERIFY(gen.has_value());
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        NT_VERIFY(pair.has_value());

        constexpr int kTracks = 20;
        const auto fileId = [](int i) {
            return makeDeterministicTypeId("file", 0x10000000ULL + static_cast<std::uint64_t>(i));
        };
        const auto recordingId = [](int i) {
            return makeDeterministicTypeId("recording", 0x20000000ULL + static_cast<std::uint64_t>(i));
        };

        // Real files back two of every three captures. The rest stay missing.
        nt::TempDir mediaDir;
        NT_VERIFY(mediaDir.isValid());
        const std::filesystem::path media = std::filesystem::canonical(mediaDir.pathString());
        {
            sqlite3 *raw = nullptr;
            NT_COMPARE(sqlite3_open_v2(fixture.coreFile.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = nt::makeScopeGuard([raw] { sqlite3_close(raw); });
            int persist = 1;
            NT_COMPARE(sqlite3_file_control(raw, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
            const auto run = [&](const std::string &sql) {
                return sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr);
            };
            const auto ridOf = [](const std::string &id) {
                return "(SELECT rid FROM identity WHERE public_id='" + id + "')";
            };
            NT_COMPARE(run("UPDATE ops_file_root SET absolute_path='" + media.string() + "' WHERE root=1"), SQLITE_OK);
            for (int i = 0; i < kTracks; ++i) {
                if (i % 3 == 2) continue;
                char relative[64];
                std::snprintf(relative, sizeof(relative), "a%06d/t%07d.flac", i / 10, i);
                const auto file = media / relative;
                std::filesystem::create_directories(file.parent_path());
                NT_VERIFY(nt::writeFile(file, "capture " + std::to_string(i)));
                struct stat info {};
                NT_COMPARE(::stat(file.c_str(), &info), 0);
                const std::string signature = "byte_size=" + std::to_string(info.st_size)
                    + ",mtime_seconds=" + std::to_string(info.st_mtim.tv_sec)
                    + ",mtime_nanoseconds=" + std::to_string(info.st_mtim.tv_nsec)
                    + " WHERE file_rid=" + ridOf(fileId(i));
                NT_COMPARE(run("UPDATE ops_file_placement SET " + signature), SQLITE_OK);
                NT_COMPARE(run("UPDATE ops_file_capture SET " + signature), SQLITE_OK);
                NT_COMPARE(run("UPDATE ops_binding_content SET file_device=NULL,file_inode=NULL,"
                               "ctime_seconds=NULL,ctime_nanoseconds=NULL WHERE file_rid=" + ridOf(fileId(i))), SQLITE_OK);
            }
            // Recording 5 has a missing file and shares a group with recording 6, whose file exists.
            for (const int member : {5, 6}) {
                NT_COMPARE(run("INSERT INTO alias(relation,member_rid,pre_rid,canon_rid) VALUES('same-as',"
                               + ridOf(recordingId(member)) + "," + ridOf(recordingId(5)) + ","
                               + ridOf(recordingId(5)) + ")"), SQLITE_OK);
            }
            // Track 4 has no summary, so its row carries the capture archive.
            NT_COMPARE(run("DELETE FROM ops_file_summary WHERE file_rid=" + ridOf(fileId(4))), SQLITE_OK);
            NT_COMPARE(run("PRAGMA wal_checkpoint(TRUNCATE)"), SQLITE_OK);
        }

        struct Wanted {
            std::string recording, bound;
        };
        std::vector<Wanted> wanted;
        for (int step = 0; step < kTracks; ++step) {
            const int i = (step * 7) % kTracks; // Coprime with the count: every track once, out of order.
            wanted.push_back({recordingId(i), fileId(i)});
            wanted.push_back({recordingId(i), {}});
            wanted.push_back({recordingId(i), fileId((i + 1) % kTracks)});
            if (step % 4 == 0) wanted.push_back({recordingId(i), fileId(i)});
        }
        wanted.push_back({makeDeterministicTypeId("recording", 0x7F000000ULL), {}});
        wanted.push_back({recordingId(0), makeDeterministicTypeId("file", 0x7F000000ULL)});

        struct Answer {
            std::string canonical, file, path, recording;
            std::int64_t placement = 0, durationMs = 0;
            bool operator==(const Answer &) const = default;
        };
        const auto ro = CoreStore::open(pair->corePath());
        NT_VERIFY2(ro.has_value(), ro ? "" : ro.error().detail.c_str());
        const std::optional<std::vector<std::string>> everywhere;
        const std::optional<std::vector<std::string>> enabled(std::vector<std::string>{media.string()});
        const std::optional<std::vector<std::string>> elsewhere(std::vector<std::string>{"/not-the-library"});
        for (const auto *roots : {&everywhere, &enabled, &elsewhere}) {
            std::vector<CoreStore::PlaylistRecordingQuery> queries;
            for (const auto &want : wanted) queries.push_back({want.recording, want.bound});
            std::vector<Answer> batch(wanted.size());
            std::vector<int> visits(wanted.size(), 0);
            CoreStore::ResolvedSubjects known;
            const auto resolved = ro->resolvePlaylistRecordings(queries, *roots,
                [&](std::size_t index, std::string_view canonical, const CoreStore::LocalFileSummaryRow *summary,
                    const LocalDirectoryFile *adHoc) {
                    ++visits[index];
                    batch[index].canonical = std::string(canonical);
                    if (summary) {
                        batch[index] = {std::string(canonical), std::string(summary->fileId), std::string(summary->path),
                            std::string(summary->recording), summary->placementVersion, summary->durationMs};
                    } else if (adHoc) {
                        batch[index].file = std::string(adHoc->id);
                    }
                }, {}, &known);
            NT_VERIFY2(resolved.has_value(), resolved ? "" : resolved.error().detail.c_str());

            std::vector<std::string> recordings;
            int found = 0;
            for (std::size_t i = 0; i < wanted.size(); ++i) {
                NT_COMPARE(visits[i], 1);
                Answer single;
                const auto canonical = ro->resolvePlaylistRecording(wanted[i].recording, wanted[i].bound, *roots,
                    [&](const LocalDirectoryFile &file) {
                        single = {{}, std::string(file.id), std::string(file.path), std::string(file.recording),
                            file.placementVersion, file.durationMs};
                    }, {});
                NT_VERIFY2(canonical.has_value(), canonical ? "" : canonical.error().detail.c_str());
                single.canonical = *canonical;
                NT_VERIFY2(batch[i] == single, wanted[i].recording + " bound to " + wanted[i].bound
                    + ": batch " + batch[i].file + ", single " + single.file);
                found += single.file.empty() ? 0 : 1;
                recordings.push_back(wanted[i].recording);
            }
            NT_VERIFY(roots == &elsewhere ? found == 0 : found > 0 && found < static_cast<int>(wanted.size()));

            const auto canonicals = ro->canonicalRecordings(recordings, {}, &known);
            NT_VERIFY(canonicals.has_value());
            NT_COMPARE(canonicals->size(), batch.size());
            for (std::size_t i = 0; i < batch.size(); ++i) NT_COMPARE((*canonicals)[i], batch[i].canonical);

            // Ratings and preferences read through shared row IDs equal single reads.
            const auto installation = ro->installation();
            NT_VERIFY(installation.has_value());
            const auto ratings = ro->activeRatings(installation->listener, *canonicals, {}, {}, &known);
            const auto preferences = ro->activePreferences(installation->listener, *canonicals, {}, &known);
            NT_VERIFY(ratings.has_value() && preferences.has_value());
            NT_VERIFY(std::ranges::any_of(*ratings, [](const auto &rating) { return rating.state == PersonalState::Set; }));
            for (const auto expected : {Preference::Like, Preference::Dislike}) {
                NT_VERIFY(std::ranges::any_of(*preferences, [expected](const auto &preference) {
                    return preference.state == PersonalState::Set && preference.value == expected;
                }));
            }
            for (std::size_t i = 0; i < canonicals->size(); ++i) {
                const std::array one{(*canonicals)[i]};
                const auto rating = ro->activeRatings(installation->listener, one);
                const auto preference = ro->activePreferences(installation->listener, one);
                NT_VERIFY(rating.has_value() && preference.has_value());
                NT_VERIFY((*ratings)[i].state == rating->front().state);
                NT_VERIFY((*ratings)[i].score == rating->front().score);
                NT_VERIFY((*ratings)[i].revision == rating->front().revision);
                NT_VERIFY((*preferences)[i].state == preference->front().state);
                NT_VERIFY((*preferences)[i].value == preference->front().value);
            }
        }

        // Cancellation stops the read before any answer.
        const std::array one{CoreStore::PlaylistRecordingQuery{wanted.front().recording, wanted.front().bound}};
        bool visited = false;
        const auto stopped = ro->resolvePlaylistRecordings(one, everywhere,
            [&](std::size_t, std::string_view, const CoreStore::LocalFileSummaryRow *, const LocalDirectoryFile *) {
                visited = true;
            }, [] { return true; });
        NT_VERIFY(!stopped.has_value());
        NT_VERIFY(stopped.error().code == CoreErrorCode::Cancelled);
        NT_VERIFY(!visited);
    }

    // ---- QueueSession: startup zero eager hydration + unchanged serviceRoutingChanged no-op + real routing change refreshes ----
    void queueSessionRoutingDiffAndLazyHydration()
    {
        if (envIsSet("MUZAITEN_P4_SCALE_ONLY_BENCH")) {
            NT_SKIP("Running benchmark-only mode");
        }

        const auto preserveEnv = nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT");
        nt::TempDir tempDir;
        NT_VERIFY(tempDir.isValid());

        ScaleFixtureInfo fixture;
        std::string err;
        NT_VERIFY2(seedScaleFixture(tempDir.pathString(), 1000, fixture, &err), err);

        const auto gen = GenerationId::parse(fixture.generationText);
        NT_VERIFY(gen.has_value());

        RuntimeHost host(RuntimeHost::Mode::Inline, []() -> PlaybackBackend * {
            return new ContractFakeBackend();
        });
        CoreClient client(host, "p4-scale-client");

        std::string startupErr;
        auto failConn = host.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
            startupErr = r.summary();
        });
        host.start(StoreGeneration::select(), *gen);
        (void)nt::waitFor([&] { return client.isReady() || !startupErr.empty(); }, 15000);
        NT_VERIFY2(client.isReady(), startupErr);

        auto *core = host.inlineRuntime();
        NT_VERIFY(core != nullptr);
        auto *session = core->queueSession();
        NT_VERIFY(session != nullptr);

        // Wait for ExtensionHost startup beginApprovalChecks() -> storage_ready + serviceRoutingChanged!
        NT_VERIFY(nt::waitFor([&] {
            return muzaiten::native::getBool(
                core->extensionHost()->handleIpc("extensions-status", Json::object()),
                "storage_ready");
        }, 5000));
        NT_WAIT(0);

        // Startup MUST NOT eagerly hydrate saved queues and startup serviceRoutingChanged MUST NOT trigger refreshCoreSnapshots().
        NT_COMPARE(session->coreSnapshotsLoaded(), false);
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});

        // Explicit request lazily hydrates once and delivers all 3 saved queues to CoreClient.
        client.requestQueueSnapshots();
        NT_TRY_COMPARE_WITH_TIMEOUT(
            static_cast<int>(muzaiten::native::getArrayOrEmpty(client.queueSnapshots(), "saved").size()),
            fixture.savedQueueCount, 5000);
        NT_COMPARE(session->coreSnapshotsLoaded(), true);
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Repeated unchanged serviceRoutingChanged() (both Loading -> Loaded with 0 extensions and identical table)
        // MUST NOT clear caches or schedule another refreshCoreSnapshots().
        auto emptyLoading = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loading, false);
        auto emptyLoaded = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        std::shared_ptr<const ServiceRoutingTable> currentTable = emptyLoading;
        session->setServiceRoutingProvider([&] { return currentTable; });

        session->serviceRoutingChanged();
        NT_WAIT(0);
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        currentTable = emptyLoaded;
        session->serviceRoutingChanged();
        NT_WAIT(0);
        NT_COMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Now save a queue containing an extension service track hydrated under {[], Loading} and verify:
        // (a) zero-extension transition {[], Loading} -> {[], Loaded} DOES refresh (observationOwnersReady changed!)
        // (b) zero-extension transition {[], Loaded, checkingFingerprints=true} -> {[], Loaded, false} refreshes
        // (c) identical {[], Loaded} -> {[], Loaded} does NOT refresh
        // (d) genuinely changed ServiceRoutingTable (extension disabled / enabled) DOES refresh!
        currentTable = emptyLoading;
        Track extTrack;
        extTrack.path = "muzaiten-ext:example.ext/item-42";
        extTrack.title = "Service Song";
        extTrack.artistName = "Service Artist";
        extTrack.durationMs = 200000;
        core->player()->resetQueue({extTrack}, 0, 1);
        session->saveCurrentQueueAs("Extension Saved Queue");
        NT_TRY_COMPARE_WITH_TIMEOUT(
            static_cast<int>(muzaiten::native::getArrayOrEmpty(client.queueSnapshots(), "saved").size()),
            fixture.savedQueueCount + 1, 5000);
        const auto countAfterExtSave = session->coreSnapshotRefreshCount();

        // Transition {[], Loading} -> {[], Loaded} MUST refresh because observationOwnersReady() changed false -> true.
        currentTable = emptyLoaded;
        session->serviceRoutingChanged();
        NT_TRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterExtSave + 1, 5000);

        // Identical {[], Loaded} -> {[], Loaded} MUST NOT refresh again.
        currentTable = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        session->serviceRoutingChanged();
        NT_WAIT(0);
        NT_COMPARE(session->coreSnapshotRefreshCount(), countAfterExtSave + 1);

        // {[], Loaded, checkingFingerprints=true} -> {[], Loaded, checkingFingerprints=false} transitions readiness too.
        currentTable = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, true);
        session->serviceRoutingChanged();
        NT_TRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterExtSave + 2, 5000);
        currentTable = emptyLoaded;
        session->serviceRoutingChanged();
        NT_TRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterExtSave + 3, 5000);

        const auto countAfterReadiness = session->coreSnapshotRefreshCount();

        ExtensionRouteEntry disabledExt;
        disabledExt.id = "example.ext";
        disabledExt.name = "Example";
        disabledExt.valid = true;
        disabledExt.enabled = false;
        disabledExt.declaresMediaResolve = true;
        disabledExt.services = {"example"};

        ExtensionRouteEntry enabledExt = disabledExt;
        enabledExt.enabled = true;
        enabledExt.grantedMediaResolve = true;

        // First transition from empty -> disabledExt is a real routing change -> refreshes once.
        currentTable = ServiceRoutingTable::build({disabledExt}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        session->serviceRoutingChanged();
        NT_TRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterReadiness + 1, 5000);

        // Identical ServiceRoutingTable copy -> NO refresh!
        currentTable = ServiceRoutingTable::build({disabledExt}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        session->serviceRoutingChanged();
        NT_WAIT(0);
        NT_COMPARE(session->coreSnapshotRefreshCount(), countAfterReadiness + 1);

        // Enabling the extension -> genuine effective routing change -> refreshes once!
        currentTable = ServiceRoutingTable::build({enabledExt}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        session->serviceRoutingChanged();
        NT_TRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterReadiness + 2, 5000);

        // Restore real routing provider before shutdown.
        session->setServiceRoutingProvider([ext = core->extensionHost()] { return ext->serviceRouting(); });

        bool stopped = false;
        auto stopConn = host.stopped.connectScoped([&](bool) {
            stopped = true;
        });
        host.shutdown(std::chrono::milliseconds(5000));
        (void)nt::waitFor([&] { return stopped; }, 6000);
        NT_VERIFY(stopped);
    }

    // ---- I17 Honest Scale Witness: startup all_stores_ready, cmd_1, FULLSCAN_STEP==0, resources ----
    void honestScaleWitnessStartupReadsAndResources()
    {
        const auto preserveEnv = nt::ScopedEnv::preserve("MUZAITEN_STATE_ROOT");
        std::unique_ptr<nt::TempDir> tempDir;
        ScaleFixtureInfo fixture;
        std::string err;

        const std::string externalRoot = envValue("MUZAITEN_P4_SCALE_FIXTURE_ROOT");
        const std::string cacheState = envValue("MUZAITEN_P4_SCALE_CACHE_STATE", "hermetic");
        const int requestedTracks = envIntValue("MUZAITEN_P4_SCALE_TRACKS");

        if (envIsSet("MUZAITEN_P4_SCALE_SEED_ONLY")) {
            NT_VERIFY2(!externalRoot.empty(), "MUZAITEN_P4_SCALE_FIXTURE_ROOT must be set for seed-only mode");
            const int count = requestedTracks > 0 ? requestedTracks : 1000;
            NT_VERIFY2(seedScaleFixture(externalRoot, count, fixture, &err), err);
            std::printf("P4_SCALE_SEEDED:%s:%d\n", fixture.generationText.c_str(), count);
            std::fflush(stdout);
            return;
        }

        if (!externalRoot.empty()) {
            NT_VERIFY2(loadScaleFixtureInfo(externalRoot, fixture, &err), err);
            if (envIsSet("MUZAITEN_P4_SCALE_WARM_PROJECTION")) {
                const auto warmGen = GenerationId::parse(fixture.generationText);
                NT_VERIFY(warmGen.has_value());
                const auto warmPair = HistoryPath::checked(AppPaths::resolveProfile(), *warmGen);
                NT_VERIFY(warmPair.has_value());
                NT_VERIFY2(openCloseCoordinator(*warmPair, DomainOpen::ExistingPair, {}, &err), err);
                return;
            }
        } else {
            tempDir = std::make_unique<nt::TempDir>();
            NT_VERIFY(tempDir->isValid());
            const int count = requestedTracks > 0 ? requestedTracks : 1000;
            NT_VERIFY2(seedScaleFixture(tempDir->pathString(), count, fixture, &err), err);
        }

        const auto gen = GenerationId::parse(fixture.generationText);
        NT_VERIFY(gen.has_value());
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        NT_VERIFY(pair.has_value());

        const auto resBefore = ProcessResourceProbe::sampleSelf();

        // Phase A: Healthy store open + RuntimeHost startup + immediate cmd_1 + cmd_settled.
        double allStoresReadyMs = 0.0;
        double cmd1Ms = 0.0;
        double cmdSettledMs = 0.0;
        std::uint64_t startupRefreshCount = 0;
        SqliteScaleProbe::Summary startupSql{};
        std::vector<SqliteScaleProbe::StatementRecord> startupStmts;
        std::string listenerId;

        {
            SqliteScaleProbe::Scope probe;

            RuntimeHost host(RuntimeHost::Mode::Threaded, []() -> PlaybackBackend * {
                return new ContractFakeBackend();
            });
            CoreClient client(host, "p4-scale-bench");

            std::string startupErr;
            auto failConn = host.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
                startupErr = r.summary();
            });

            const auto tStart = std::chrono::steady_clock::now();
            host.start(StoreGeneration::select(), *gen);
            (void)nt::waitFor([&] { return client.isReady() || !startupErr.empty(); }, 30000);
            const auto tReady = std::chrono::steady_clock::now();
            NT_VERIFY2(client.isReady(), startupErr);
            allStoresReadyMs = std::chrono::duration<double, std::milli>(tReady - tStart).count();

            auto postTimedCommand = [&](int volumePercent) -> double {
                std::optional<CommandReply> reply;
                const auto t0 = std::chrono::steady_clock::now();
                const Async::RequestId reqId = client.post(::CoreCommand{
                    .kind = ::CoreCommand::Kind::SetVolume,
                    .number = volumePercent,
                });
                auto conn = client.commandFinished.connectScoped(
                    [reqId, &reply](const CommandReply &r) {
                        if (r.request == reqId) {
                            reply = r;
                        }
                    });
                (void)nt::waitFor([&] { return reply.has_value(); }, 10000);
                const auto t1 = std::chrono::steady_clock::now();
                conn.disconnect();
                assert(reply.has_value() && reply->status == Async::Status::Ok);
                return std::chrono::duration<double, std::milli>(t1 - t0).count();
            };

            cmd1Ms = postTimedCommand(72);
            cmdSettledMs = postTimedCommand(75);

            // Wait for ExtensionHost startup approval/connection load to settle on runtime thread,
            // then inspect QueueSession::coreSnapshotRefreshCount() and trigger an unchanged serviceRoutingChanged().
            bool settled = false;
            bool inFlight = false;
            muzaiten::native::AliveGuard settleGuard;
            muzaiten::native::NativeTimer poll;
            poll.setInterval(5);
            poll.onTimeout([&] {
                if (settled || inFlight) return;
                inFlight = true;
                client.query(settleGuard.token(), [](AppCore &c) {
                    const bool storageReady = muzaiten::native::getBool(
                        c.extensionHost()->handleIpc("extensions-status", Json::object()),
                        "storage_ready");
                    return Json::object({
                        {"storage_ready", storageReady},
                        {"refresh_count", static_cast<std::int64_t>(c.queueSession()->coreSnapshotRefreshCount())},
                        {"loaded", c.queueSession()->coreSnapshotsLoaded()},
                    });
                }, [&](Async::Result<Json> r) {
                    inFlight = false;
                    if (r.ok() && r.value && muzaiten::native::getBool(*r.value, "storage_ready")) {
                        settled = true;
                        poll.stop();
                    }
                });
            });
            poll.start();
            (void)nt::waitFor([&] { return settled; }, 5000);
            poll.stop();
            NT_VERIFY(settled);

            // Trigger unchanged serviceRoutingChanged() and read final startup refresh count.
            std::optional<Json> routingCheck;
            muzaiten::native::AliveGuard checkGuard;
            client.query(checkGuard.token(), [](AppCore &c) {
                c.queueSession()->serviceRoutingChanged();
                NT_WAIT(0);
                return Json::object({
                    {"refresh_count", static_cast<std::int64_t>(c.queueSession()->coreSnapshotRefreshCount())},
                    {"loaded", c.queueSession()->coreSnapshotsLoaded()},
                });
            }, [&](Async::Result<Json> r) {
                if (r.ok() && r.value) routingCheck.emplace(*r.value);
            });
            (void)nt::waitFor([&] { return routingCheck.has_value(); }, 5000);
            NT_VERIFY(routingCheck.has_value());
            startupRefreshCount = static_cast<std::uint64_t>(muzaiten::native::getInt64(*routingCheck, "refresh_count", -1));
            NT_COMPARE(muzaiten::native::getBool(*routingCheck, "loaded", true), false);

            startupSql = SqliteScaleProbe::summary();
            startupStmts = SqliteScaleProbe::statements();

            // Verify lazy saved-queue hydration still works on demand after startup probe finishes.
            SqliteScaleProbe::setActive(false);
            client.requestQueueSnapshots();
            NT_TRY_COMPARE_WITH_TIMEOUT(
                static_cast<int>(muzaiten::native::getArrayOrEmpty(client.queueSnapshots(), "saved").size()),
                fixture.savedQueueCount, 10000);
            const Json savedArr = muzaiten::native::getArrayOrEmpty(client.queueSnapshots(), "saved");
            NT_COMPARE(static_cast<int>(muzaiten::native::getArrayOrEmpty(savedArr.at(0), "tracks").size()),
                       fixture.savedQueueSize);

            bool stopped = false;
            auto stopConn = host.stopped.connectScoped([&](bool) {
                stopped = true;
            });
            host.shutdown(std::chrono::milliseconds(10000));
            (void)nt::waitFor([&] { return stopped; }, 11000);
            NT_VERIFY(stopped);
        }

        // Phase B: Isolated hasUnbackfilledFileSummaries() probe on the scale fixture.
        SqliteScaleProbe::Summary unbackfilledSql{};
        std::vector<SqliteScaleProbe::StatementRecord> unbackfilledStmts;
        bool hasUnbackfilled = true;

        // Phase C: Targeted queue & catalogue point/window reads on the scale fixture.
        SqliteScaleProbe::Summary readsSql{};
        std::vector<SqliteScaleProbe::StatementRecord> readsStmts;
        double targetedReadsMs = 0.0;
        int currentQueueReadCount = 0;
        int ratingsReadCount = 0;
        int resolvedRecordingsCount = 0;
        int catalogueMaterializedCount = 0;

        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            NT_VERIFY2(ro.has_value(), ro ? "" : ro.error().detail);
            const auto inst = ro->installation();
            NT_VERIFY(inst.has_value());
            listenerId = inst->listener;

            // Phase B
            SqliteScaleProbe::reset();
            const auto needsBackfill = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            NT_VERIFY(needsBackfill.has_value());
            hasUnbackfilled = *needsBackfill;
            unbackfilledSql = SqliteScaleProbe::summary();
            unbackfilledStmts = SqliteScaleProbe::statements();

            // Phase C
            SqliteScaleProbe::reset();
            const auto rStart = std::chrono::steady_clock::now();

            const auto currentQ = ro->currentQueue();
            NT_VERIFY(currentQ.has_value() && currentQ->has_value());
            currentQueueReadCount = static_cast<int>((*currentQ)->occurrences.size());

            const auto ratings = ro->activeRatings(listenerId, fixture.sampleRecordings);
            NT_VERIFY(ratings.has_value());
            ratingsReadCount = static_cast<int>(ratings->size());

            std::vector<FilePlacementHandle> fileHandles;
            fileHandles.reserve(fixture.sampleFiles.size());
            for (const auto &fileId : fixture.sampleFiles) {
                fileHandles.push_back({fileId, 1});
            }
            const auto ratingsVisited = ro->visitLocalFileRatings(
                fileHandles,
                [&](std::size_t, int) { ++resolvedRecordingsCount; },
                [&](std::size_t, ByteView, std::int64_t) {});
            NT_VERIFY(ratingsVisited.has_value());

            const auto catSnap = CatalogueSnapshot::open(fixture.catalogueIdxPath, "scale-stamp-1");
            NT_VERIFY(catSnap != nullptr);
            CatalogueDelta delta;
            const auto pinnedDelta = delta.snapshot();
            const int windowSize = std::min<int>(50, static_cast<int>(catSnap->trackCount()));
            for (int i = 0; i < windowSize; ++i) {
                const Track t = catSnap->materializeTrack(static_cast<std::size_t>(i), pinnedDelta);
                if (!t.path.empty()) ++catalogueMaterializedCount;
            }

            const auto rEnd = std::chrono::steady_clock::now();
            targetedReadsMs = std::chrono::duration<double, std::milli>(rEnd - rStart).count();
            readsSql = SqliteScaleProbe::summary();
            readsStmts = SqliteScaleProbe::statements();
        }

        const auto resAfter = ProcessResourceProbe::sampleSelf();

        const Json report = Json::object({
            {"scale_tracks", fixture.trackCount},
            {"cache_state", cacheState},
            {"all_stores_ready_ms", allStoresReadyMs},
            {"cmd_1_ms", cmd1Ms},
            {"cmd_settled_ms", cmdSettledMs},
            {"targeted_reads_ms", targetedReadsMs},
            {"startup_refresh_core_snapshots_count", static_cast<std::int64_t>(startupRefreshCount)},
            {"has_unbackfilled", hasUnbackfilled},
            {"current_queue_rows", currentQueueReadCount},
            {"ratings_read", ratingsReadCount},
            {"recordings_resolved", resolvedRecordingsCount},
            {"catalogue_window_materialized", catalogueMaterializedCount},
            {"startup_sql", sqlSummaryToJson(startupSql)},
            {"has_unbackfilled_sql", sqlSummaryToJson(unbackfilledSql)},
            {"targeted_reads_sql", sqlSummaryToJson(readsSql)},
            {"resources", Json::object({
                {"minor_page_faults_delta", static_cast<std::int64_t>(resAfter.minorPageFaults - resBefore.minorPageFaults)},
                {"major_page_faults_delta", static_cast<std::int64_t>(resAfter.majorPageFaults - resBefore.majorPageFaults)},
                {"pss_bytes", static_cast<std::int64_t>(resAfter.pssBytes)},
                {"uss_bytes", static_cast<std::int64_t>(resAfter.ussBytes)},
                {"shared_clean_bytes", static_cast<std::int64_t>(resAfter.sharedCleanBytes)},
                {"shared_dirty_bytes", static_cast<std::int64_t>(resAfter.sharedDirtyBytes)},
                {"max_rss_bytes", static_cast<std::int64_t>(resAfter.maxRssBytes)},
                {"io_rchar_bytes_delta", static_cast<std::int64_t>(resAfter.ioRcharBytes >= resBefore.ioRcharBytes ? resAfter.ioRcharBytes - resBefore.ioRcharBytes : 0)},
                {"io_read_bytes_delta", static_cast<std::int64_t>(resAfter.ioReadBytes >= resBefore.ioReadBytes ? resAfter.ioReadBytes - resBefore.ioReadBytes : 0)},
                {"open_fd_count", static_cast<std::int64_t>(resAfter.openFdCount)},
                {"unlinked_inode_count", static_cast<std::int64_t>(resAfter.unlinkedInodeCount)},
                {"unlinked_inode_bytes", static_cast<std::int64_t>(resAfter.unlinkedInodeBytes)},
            })},
        });

        const std::string jsonBytes = report.dump();
        std::printf("P4_SCALE_JSON:%s\n", jsonBytes.c_str());
        std::fflush(stdout);

        const std::string jsonOutPath = envValue("MUZAITEN_P4_SCALE_JSON_OUT");
        if (!jsonOutPath.empty()) {
            (void)nt::writeFile(jsonOutPath, jsonBytes + "\n");
        }

        // Core I17 assertions
        NT_COMPARE(hasUnbackfilled, false);
        NT_COMPARE(startupRefreshCount, std::uint64_t{0});
        NT_COMPARE(currentQueueReadCount, fixture.currentQueueSize);
        NT_COMPARE(ratingsReadCount, static_cast<int>(fixture.sampleRecordings.size()));
        NT_COMPARE(resolvedRecordingsCount, static_cast<int>(fixture.sampleRecordings.size()));
        NT_COMPARE(catalogueMaterializedCount, 50);

        NT_VERIFY2(unbackfilledSql.nonAllowlistedFullscanSteps == 0,
                   formatNonAllowlistedFullscans(unbackfilledStmts));
        NT_COMPARE(unbackfilledSql.totalFullscanSteps, std::uint64_t{0});

        NT_VERIFY2(startupSql.nonAllowlistedFullscanSteps == 0,
                   "Startup non-allowlisted fullscans:\n" + formatNonAllowlistedFullscans(startupStmts));
        NT_VERIFY2(readsSql.nonAllowlistedFullscanSteps == 0,
                   "Targeted reads non-allowlisted fullscans:\n" + formatNonAllowlistedFullscans(readsStmts));

        // I17 budget: all_stores_ready <= 150 ms for healthy local stores with valid projections
        // (cold cache is reported separately per I17).
        if (cacheState != "cold") {
            char msgBuf[192];
            std::snprintf(msgBuf, sizeof(msgBuf),
                          "all_stores_ready_ms=%.2f exceeded 150 ms budget (tracks=%d, state=%s)",
                          allStoresReadyMs, fixture.trackCount, cacheState.c_str());
            NT_VERIFY2(allStoresReadyMs <= 150.0, msgBuf);
            std::snprintf(msgBuf, sizeof(msgBuf),
                          "cmd_1_ms=%.2f exceeded 25 ms post-ready admission ceiling",
                          cmd1Ms);
            NT_VERIFY2(cmd1Ms < 25.0, msgBuf);
        }
    }
};

NT_MAIN(P4ScaleWitnessTest)
