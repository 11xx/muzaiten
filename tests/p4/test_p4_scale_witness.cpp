#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "../TestJsonQt.h"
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
#include "player/PlayerCore.h"
#include "projections/CatalogueSnapshot.h"
#include "runtime/CoreClient.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeHost.h"
#include "search/SearchRecord.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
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

namespace {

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
    QString rootPath;
    QString generationText;
    QString coreFile;
    QString catalogueIdxPath;
    int trackCount = 0;
    int currentQueueSize = 0;
    int savedQueueCount = 0;
    int savedQueueSize = 0;
    std::vector<std::string> sampleRecordings;
    std::vector<std::string> sampleFiles;
};

bool openCloseCoordinator(const HistoryPath &pair, DomainOpen mode,
                          std::function<bool(DomainCoordinator &)> onReady = {},
                          QString *errorOut = nullptr)
{
    std::optional<CoreResult<void>> opened;
    QEventLoop openLoop;
    DomainCoordinator owner(pair, mode, [&](CoreResult<void> res) {
        opened = std::move(res);
        openLoop.quit();
    });
    if (!opened.has_value()) {
        QTimer::singleShot(120000, &openLoop, &QEventLoop::quit);
        openLoop.exec();
    }
    if (!opened || !*opened) {
        if (errorOut) {
            *errorOut = opened ? QString::fromStdString(opened->error().detail)
                               : QStringLiteral("DomainCoordinator open timed out");
        }
        return false;
    }
    bool workOk = true;
    if (onReady) {
        workOk = onReady(owner);
    }
    bool closed = false;
    QEventLoop closeLoop;
    owner.close([&] {
        closed = true;
        closeLoop.quit();
    });
    if (!closed) {
        QTimer::singleShot(30000, &closeLoop, &QEventLoop::quit);
        closeLoop.exec();
    }
    if (!closed && errorOut) {
        *errorOut = QStringLiteral("DomainCoordinator close timed out");
    }
    return workOk && closed;
}

bool submitCoreCommandSync(DomainCoordinator &owner, domain::CoreCommand cmd, QString *errorOut = nullptr)
{
    std::optional<CoreResult<CoreCommandOutcome>> out;
    QEventLoop loop;
    const auto admitted = owner.submit(owner.aliveToken(), std::move(cmd), [&](CoreResult<CoreCommandOutcome> res) {
        out = std::move(res);
        loop.quit();
    });
    if (!admitted) {
        if (errorOut) *errorOut = QString::fromStdString(admitted.error().detail);
        return false;
    }
    if (!out.has_value()) {
        QTimer::singleShot(30000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    if (!out || !*out) {
        if (errorOut) *errorOut = out ? QString::fromStdString(out->error().detail) : QStringLiteral("Core submit timed out");
        return false;
    }
    return true;
}

bool seedScaleFixture(const QString &rootPath, int trackCount, ScaleFixtureInfo &info, QString *errorOut)
{
    QDir().mkpath(rootPath);
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(rootPath));

    const auto profile = AppPaths::resolveProfile();
    const auto gen = GenerationId::mint();
    const auto pair = HistoryPath::checked(profile, gen);
    if (!pair) {
        if (errorOut) *errorOut = QString::fromStdString(pair.error().detail);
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
            if (errorOut) *errorOut = QString::fromStdString(ro.error().detail);
            return false;
        }
        const auto inst = ro->installation();
        if (!inst) {
            if (errorOut) *errorOut = QString::fromStdString(inst.error().detail);
            return false;
        }
        listenerId = inst->listener;
    }

    const QString coreFile = QString::fromStdString(pair->corePath().filePath());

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
        if (sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &raw, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            if (errorOut) *errorOut = QStringLiteral("Failed to open core.sqlite for seeding");
            if (raw) sqlite3_close(raw);
            return false;
        }
        const auto closeRaw = qScopeGuard([raw] { sqlite3_close(raw); });

        auto execSql = [&](const char *sql) -> bool {
            char *errMsg = nullptr;
            const int rc = sqlite3_exec(raw, sql, nullptr, nullptr, &errMsg);
            if (rc != SQLITE_OK) {
                if (errorOut) *errorOut = QString::fromUtf8(errMsg ? errMsg : sqlite3_errmsg(raw));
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
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
                return false;
            }
            return true;
        };
        const auto finalizeAll = qScopeGuard([&] {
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
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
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
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
                return false;
            }
            sqlite3_reset(insIdentity);

            // identity (recording)
            sqlite3_bind_int64(insIdentity, 1, recRid);
            sqlite3_bind_text(insIdentity, 2, recId.c_str(), static_cast<int>(recId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(insIdentity, 3, "recording", 9, SQLITE_STATIC);
            if (sqlite3_step(insIdentity) != SQLITE_DONE) {
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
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
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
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
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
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
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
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
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
                return false;
            }
            sqlite3_reset(insSummary);

            // ops_source_group
            const auto groupBlob = encodeLocalSourceGroup(recId, fileId, fullPath, 1);
            sqlite3_bind_text(insSourceGroup, 1, recId.c_str(), static_cast<int>(recId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_blob(insSourceGroup, 2, groupBlob.data(), static_cast<int>(groupBlob.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(insSourceGroup) != SQLITE_DONE) {
                if (errorOut) *errorOut = QString::fromUtf8(sqlite3_errmsg(raw));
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
            if (errorOut) *errorOut = QStringLiteral("foreign_key_check prepare failed");
            return false;
        }
        const bool hasFkViolations = (sqlite3_step(checkStmt) == SQLITE_ROW);
        sqlite3_finalize(checkStmt);
        if (hasFkViolations) {
            if (errorOut) *errorOut = QStringLiteral("Seeded fixture has foreign key violations");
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
            if (errorOut) *errorOut = QStringLiteral("Failed to open library.sqlite for seeding");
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
        QString primeErr;
        QEventLoop primeLoop;
        auto failConn = primeHost.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
            primeErr = QString::fromStdString(r.summary());
            primeLoop.quit();
        });
        auto readyConn = primeClient.ready.connectScoped([&] { primeLoop.quit(); });
        primeHost.start(StoreGeneration::select(), gen);
        if (!primeClient.isReady() && primeErr.isEmpty()) {
            QTimer::singleShot(30000, &primeLoop, &QEventLoop::quit);
            primeLoop.exec();
        }
        if (!primeClient.isReady()) {
            if (errorOut) *errorOut = primeErr.isEmpty() ? QStringLiteral("Prime runtime start failed") : primeErr;
            return false;
        }
        auto *primeCore = primeHost.inlineRuntime();
        if (primeCore && primeCore->extensionHost()) {
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 5000
                   && !muzaiten::jsonqt::boolField(
                       primeCore->extensionHost()->handleIpc("extensions-status", muzaiten::native::Json::object()),
                       "storage_ready")) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            }
        }
        bool stopped = false;
        QEventLoop stopLoop;
        auto stopConn = primeHost.stopped.connectScoped([&](bool) {
            stopped = true;
            stopLoop.quit();
        });
        primeHost.shutdown(std::chrono::milliseconds(10000));
        if (!stopped) {
            QTimer::singleShot(11000, &stopLoop, &QEventLoop::quit);
            stopLoop.exec();
        }
        if (!stopped) {
            if (errorOut) *errorOut = QStringLiteral("Prime runtime shutdown timed out");
            return false;
        }
    }

    // 6. Write a CatalogueSnapshot mapped projection (.idx) matching the scale (capped at 100K entries if 1M to keep fixture disk modest, or full N).
    const QString catalogueIdxPath = QDir(QString::fromStdString(AppPaths::cacheDir(profile, true))).filePath(QStringLiteral("scale-catalogue.idx"));
    {
        CatalogueBuildInput input;
        input.searchCacheFormatVersion = 1;
        input.foldVersion = 1;
        input.schemaVersion = 1;
        input.catalogueRevision = 1;
        const int idxCount = std::min(trackCount, 100000);
        input.tracks.reserve(idxCount);
        for (int i = 0; i < idxCount; ++i) {
            CatalogueBuildTrack bt;
            auto &r = bt.record;
            const int albumNum = i / 10;
            r.path = QStringLiteral("/synthetic-scale-lib/a%1/t%2.flac")
                         .arg(albumNum, 6, 10, QLatin1Char('0'))
                         .arg(i, 7, 10, QLatin1Char('0')).toStdString();
            r.filename = QStringLiteral("t%1.flac").arg(i, 7, 10, QLatin1Char('0')).toStdString();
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
        if (!writeCatalogueProjection(catalogueIdxPath.toStdString(), "scale-stamp-1", input, {}, &err)) {
            if (errorOut) *errorOut = QString::fromStdString(err);
            return false;
        }
    }

    info.rootPath = rootPath;
    info.generationText = QString::fromStdString(gen.text());
    info.coreFile = coreFile;
    info.catalogueIdxPath = catalogueIdxPath;
    info.trackCount = trackCount;
    info.currentQueueSize = currentQueueSize;
    info.savedQueueCount = savedQueueCount;
    info.savedQueueSize = savedQueueSize;
    info.sampleRecordings.assign(sampleRecordings.begin(), sampleRecordings.begin() + std::min<std::size_t>(50, sampleRecordings.size()));
    info.sampleFiles.assign(sampleFiles.begin(), sampleFiles.begin() + std::min<std::size_t>(50, sampleFiles.size()));

    // Save fixture metadata manifest for check_scale.py reuse across cold/warm child processes.
    QJsonArray sampleRecArr, sampleFileArr;
    for (const auto &s : info.sampleRecordings) sampleRecArr.append(QString::fromStdString(s));
    for (const auto &s : info.sampleFiles) sampleFileArr.append(QString::fromStdString(s));
    const QJsonObject meta{
        {QStringLiteral("generation"), info.generationText},
        {QStringLiteral("tracks"), trackCount},
        {QStringLiteral("current_queue_size"), currentQueueSize},
        {QStringLiteral("saved_queue_count"), savedQueueCount},
        {QStringLiteral("saved_queue_size"), savedQueueSize},
        {QStringLiteral("catalogue_idx_rel"), QStringLiteral("cache/scale-catalogue.idx")},
        {QStringLiteral("sample_recordings"), sampleRecArr},
        {QStringLiteral("sample_files"), sampleFileArr},
    };
    QFile metaFile(QDir(rootPath).filePath(QStringLiteral("fixture_meta.json")));
    if (!metaFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errorOut) *errorOut = QStringLiteral("Failed to write fixture_meta.json");
        return false;
    }
    metaFile.write(QJsonDocument(meta).toJson(QJsonDocument::Compact));
    metaFile.close();
    return true;
}

bool loadScaleFixtureInfo(const QString &rootPath, ScaleFixtureInfo &info, QString *errorOut)
{
    QFile metaFile(QDir(rootPath).filePath(QStringLiteral("fixture_meta.json")));
    if (!metaFile.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = QStringLiteral("Missing fixture_meta.json in ") + rootPath;
        return false;
    }
    const auto obj = QJsonDocument::fromJson(metaFile.readAll()).object();
    info.rootPath = rootPath;
    info.generationText = obj.value(QStringLiteral("generation")).toString();
    info.trackCount = obj.value(QStringLiteral("tracks")).toInt();
    info.currentQueueSize = obj.value(QStringLiteral("current_queue_size")).toInt();
    info.savedQueueCount = obj.value(QStringLiteral("saved_queue_count")).toInt();
    info.savedQueueSize = obj.value(QStringLiteral("saved_queue_size")).toInt();
    info.catalogueIdxPath = QDir(rootPath).filePath(obj.value(QStringLiteral("catalogue_idx_rel")).toString());
    info.sampleRecordings.clear();
    info.sampleFiles.clear();
    for (const auto &v : obj.value(QStringLiteral("sample_recordings")).toArray())
        info.sampleRecordings.push_back(v.toString().toStdString());
    for (const auto &v : obj.value(QStringLiteral("sample_files")).toArray())
        info.sampleFiles.push_back(v.toString().toStdString());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(rootPath));
    const auto gen = GenerationId::parse(info.generationText.toStdString());
    if (!gen) {
        if (errorOut) *errorOut = QStringLiteral("Invalid generation in fixture_meta.json");
        return false;
    }
    const auto corePath = CorePath::checked(AppPaths::resolveProfile(), *gen);
    if (!corePath) {
        if (errorOut) *errorOut = QString::fromStdString(corePath.error().detail);
        return false;
    }
    info.coreFile = QString::fromStdString(corePath->filePath());
    return true;
}

QJsonObject sqlSummaryToJson(const SqliteScaleProbe::Summary &s)
{
    return QJsonObject{
        {QStringLiteral("query_count"), static_cast<qint64>(s.queryCount)},
        {QStringLiteral("total_fullscan_steps"), static_cast<qint64>(s.totalFullscanSteps)},
        {QStringLiteral("non_allowlisted_fullscan_steps"), static_cast<qint64>(s.nonAllowlistedFullscanSteps)},
        {QStringLiteral("total_vm_steps"), static_cast<qint64>(s.totalVmSteps)},
        {QStringLiteral("total_sort_steps"), static_cast<qint64>(s.totalSortSteps)},
        {QStringLiteral("total_rows_emitted"), static_cast<qint64>(s.totalRowsEmitted)},
        {QStringLiteral("total_decoded_column_bytes"), static_cast<qint64>(s.totalDecodedColumnBytes)},
    };
}

QString formatNonAllowlistedFullscans(const std::vector<SqliteScaleProbe::StatementRecord> &stmts)
{
    QStringList lines;
    for (const auto &rec : stmts) {
        if (!rec.allowlisted && rec.fullscanSteps > 0) {
            lines.append(QStringLiteral("FULLSCAN=%1 VM=%2 ROWS=%3 SQL=%4")
                             .arg(rec.fullscanSteps)
                             .arg(rec.vmSteps)
                             .arg(rec.rowsEmitted)
                             .arg(QString::fromStdString(rec.normalizedSql)));
        }
    }
    return lines.join(QLatin1Char('\n'));
}

} // namespace

class P4ScaleWitnessTest final : public QObject {
    Q_OBJECT

private slots:
    // ---- I17 + CoreStore: hasUnbackfilledFileSummaries() soundness & O(1) FULLSCAN_STEP==0 ----
    void fileSummaryBackfillSoundnessAndZeroFullscan()
    {
        if (qEnvironmentVariableIsSet("MUZAITEN_P4_SCALE_ONLY_BENCH")) {
            QSKIP("Running benchmark-only mode");
        }

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        ScaleFixtureInfo fixture;
        QString err;
        QVERIFY2(seedScaleFixture(tempDir.path(), 1000, fixture, &err), qPrintable(err));

        const auto gen = GenerationId::parse(fixture.generationText.toStdString());
        QVERIFY(gen.has_value());
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        QVERIFY(pair.has_value());

        // 1. Healthy backfilled v31 store -> false with FULLSCAN_STEP == 0.
        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            QVERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            QVERIFY(unbackfilled.has_value());
            QCOMPARE(*unbackfilled, false);
            const auto summary = SqliteScaleProbe::summary();
            QVERIFY2(summary.nonAllowlistedFullscanSteps == 0,
                     qPrintable(formatNonAllowlistedFullscans(SqliteScaleProbe::statements())));
            QCOMPARE(summary.totalFullscanSteps, std::uint64_t{0});
            QCOMPARE(summary.queryCount, std::uint64_t{1});
            QCOMPARE(summary.totalRowsEmitted, std::uint64_t{0});
        }

        // 2. Delete 5 rows directly via raw SQL -> trigger populates ops_file_summary_pending -> true with FULLSCAN_STEP == 0.
        {
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(fixture.coreFile).constData(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = qScopeGuard([raw] { sqlite3_close(raw); });
            int persist = 1;
            QCOMPARE(sqlite3_file_control(raw, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
            QCOMPARE(sqlite3_exec(raw,
                "DELETE FROM ops_file_summary WHERE file_rid IN (SELECT file_rid FROM ops_file_summary ORDER BY file_rid LIMIT 5);"
                "PRAGMA wal_checkpoint(TRUNCATE);",
                nullptr, nullptr, nullptr), SQLITE_OK);
        }
        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            QVERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            QVERIFY(unbackfilled.has_value());
            QCOMPARE(*unbackfilled, true);
            const auto summary = SqliteScaleProbe::summary();
            QCOMPARE(summary.nonAllowlistedFullscanSteps, std::uint64_t{0});
            QCOMPARE(summary.totalFullscanSteps, std::uint64_t{0});
        }

        // 3. Partial backfill (2 of 5) -> still true; remaining 3 -> false with FULLSCAN_STEP == 0.
        QVERIFY2(openCloseCoordinator(*pair, DomainOpen::ExistingPair, [&](DomainCoordinator &owner) {
            auto pump = [&](unsigned limit) -> std::optional<std::size_t> {
                std::optional<CoreResult<std::size_t>> out;
                QEventLoop loop;
                owner.backfillFileSummaries(owner.aliveToken(), limit, [&](CoreResult<std::size_t> res) {
                    out = std::move(res);
                    loop.quit();
                });
                if (!out.has_value()) {
                    QTimer::singleShot(10000, &loop, &QEventLoop::quit);
                    loop.exec();
                }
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
        }, &err), qPrintable(err));

        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            QVERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            QVERIFY(unbackfilled.has_value());
            QCOMPARE(*unbackfilled, false);
            QCOMPARE(SqliteScaleProbe::summary().nonAllowlistedFullscanSteps, std::uint64_t{0});
            QCOMPARE(SqliteScaleProbe::summary().totalFullscanSteps, std::uint64_t{0});
        }

        // 4. Version mismatch on 1 summary row -> trigger detects -> true -> backfill repairs -> false.
        {
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(fixture.coreFile).constData(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = qScopeGuard([raw] { sqlite3_close(raw); });
            int persist = 1;
            QCOMPARE(sqlite3_file_control(raw, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
            QCOMPARE(sqlite3_exec(raw,
                "UPDATE ops_file_summary SET version=99 WHERE file_rid=(SELECT file_rid FROM ops_file_summary ORDER BY file_rid LIMIT 1);"
                "PRAGMA wal_checkpoint(TRUNCATE);",
                nullptr, nullptr, nullptr), SQLITE_OK);
        }
        {
            SqliteScaleProbe::Scope probe;
            const auto ro = CoreStore::open(pair->corePath());
            QVERIFY(ro.has_value());
            SqliteScaleProbe::reset();
            const auto unbackfilled = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            QVERIFY(unbackfilled.has_value());
            QCOMPARE(*unbackfilled, true);
            QCOMPARE(SqliteScaleProbe::summary().nonAllowlistedFullscanSteps, std::uint64_t{0});
        }
        QVERIFY2(openCloseCoordinator(*pair, DomainOpen::ExistingPair, [&](DomainCoordinator &owner) {
            std::optional<CoreResult<std::size_t>> out;
            QEventLoop loop;
            owner.backfillFileSummaries(owner.aliveToken(), 10, [&](CoreResult<std::size_t> res) {
                out = std::move(res);
                loop.quit();
            });
            if (!out.has_value()) {
                QTimer::singleShot(10000, &loop, &QEventLoop::quit);
                loop.exec();
            }
            return out && *out && **out == 1;
        }, &err), qPrintable(err));
        {
            const auto ro = CoreStore::open(pair->corePath());
            QVERIFY(ro.has_value());
            QCOMPARE(DomainStoreFixture::hasUnbackfilledFileSummaries(*ro).value_or(true), false);
        }

        // 5. Pre-existing v30 store opened read-only WITHOUT migration stays 100% sound and read-only.
        {
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(fixture.coreFile).constData(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeRaw = qScopeGuard([raw] { sqlite3_close(raw); });
            int persist = 1;
            QCOMPARE(sqlite3_file_control(raw, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
            QCOMPARE(sqlite3_exec(raw,
                "DROP TRIGGER ops_file_summary_pending_capture_ins;"
                "DROP TRIGGER ops_file_summary_pending_capture_upd;"
                "DROP TRIGGER ops_file_summary_pending_capture_del;"
                "DROP TRIGGER ops_file_summary_pending_summary_ins;"
                "DROP TRIGGER ops_file_summary_pending_summary_upd;"
                "DROP TRIGGER ops_file_summary_pending_summary_del;"
                "DROP TABLE ops_file_summary_pending;"
                "DROP TABLE IF EXISTS ops_retired_listing_owner;"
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
            QFile beforeFile(fixture.coreFile);
            QVERIFY(beforeFile.open(QIODevice::ReadOnly));
            const QByteArray hashBefore = QCryptographicHash::hash(beforeFile.readAll(), QCryptographicHash::Sha256);
            beforeFile.close();

            const auto roV30 = CoreStore::open(pair->corePath());
            QVERIFY2(roV30.has_value(), roV30 ? "" : roV30.error().detail.c_str());
            const auto needsV30 = DomainStoreFixture::hasUnbackfilledFileSummaries(*roV30);
            QVERIFY(needsV30.has_value());
            QCOMPARE(*needsV30, true);

            QFile afterFile(fixture.coreFile);
            QVERIFY(afterFile.open(QIODevice::ReadOnly));
            const QByteArray hashAfter = QCryptographicHash::hash(afterFile.readAll(), QCryptographicHash::Sha256);
            QCOMPARE(hashAfter, hashBefore);
        }

        // Writable open upgrades v30 -> v31, seeds ops_file_summary_pending, and completes backfill.
        QVERIFY2(openCloseCoordinator(*pair, DomainOpen::ExistingPair, [&](DomainCoordinator &owner) {
            std::optional<CoreResult<std::size_t>> out;
            QEventLoop loop;
            owner.backfillFileSummaries(owner.aliveToken(), 10, [&](CoreResult<std::size_t> res) {
                out = std::move(res);
                loop.quit();
            });
            if (!out.has_value()) {
                QTimer::singleShot(10000, &loop, &QEventLoop::quit);
                loop.exec();
            }
            return out && *out && **out == 1;
        }, &err), qPrintable(err));
        {
            SqliteScaleProbe::Scope probe;
            const auto roV31 = CoreStore::open(pair->corePath());
            QVERIFY(roV31.has_value());
            SqliteScaleProbe::reset();
            QCOMPARE(DomainStoreFixture::hasUnbackfilledFileSummaries(*roV31).value_or(true), false);
            QCOMPARE(SqliteScaleProbe::summary().nonAllowlistedFullscanSteps, std::uint64_t{0});
            QCOMPARE(SqliteScaleProbe::summary().totalFullscanSteps, std::uint64_t{0});
        }
    }

    // ---- QueueSession: startup zero eager hydration + unchanged serviceRoutingChanged no-op + real routing change refreshes ----
    void queueSessionRoutingDiffAndLazyHydration()
    {
        if (qEnvironmentVariableIsSet("MUZAITEN_P4_SCALE_ONLY_BENCH")) {
            QSKIP("Running benchmark-only mode");
        }

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        ScaleFixtureInfo fixture;
        QString err;
        QVERIFY2(seedScaleFixture(tempDir.path(), 1000, fixture, &err), qPrintable(err));

        const auto gen = GenerationId::parse(fixture.generationText.toStdString());
        QVERIFY(gen.has_value());

        RuntimeHost host(RuntimeHost::Mode::Inline, []() -> PlaybackBackend * {
            return new ContractFakeBackend();
        });
        CoreClient client(host, "p4-scale-client");

        QString startupErr;
        QEventLoop startLoop;
        auto failConn = host.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
            startupErr = QString::fromStdString(r.summary());
            startLoop.quit();
        });
        auto readyConn = client.ready.connectScoped([&] { startLoop.quit(); });
        host.start(StoreGeneration::select(), *gen);
        if (!client.isReady() && startupErr.isEmpty()) {
            QTimer::singleShot(15000, &startLoop, &QEventLoop::quit);
            startLoop.exec();
        }
        QVERIFY2(client.isReady(), qPrintable(startupErr));

        auto *core = host.inlineRuntime();
        QVERIFY(core != nullptr);
        auto *session = core->queueSession();
        QVERIFY(session != nullptr);

        // Wait for ExtensionHost startup beginApprovalChecks() -> storage_ready + serviceRoutingChanged!
        QVERIFY(QTest::qWaitFor([&] {
            return muzaiten::jsonqt::boolField(
                core->extensionHost()->handleIpc("extensions-status", muzaiten::native::Json::object()),
                "storage_ready");
        }, 5000));
        QCoreApplication::processEvents();

        // Startup MUST NOT eagerly hydrate saved queues and startup serviceRoutingChanged MUST NOT trigger refreshCoreSnapshots().
        QCOMPARE(session->coreSnapshotsLoaded(), false);
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});

        // Explicit request lazily hydrates once and delivers all 3 saved queues to CoreClient.
        client.requestQueueSnapshots();
        QTRY_COMPARE_WITH_TIMEOUT(static_cast<int>(muzaiten::jsonqt::fieldArray(client.queueSnapshots(), "saved").size()),
                                  fixture.savedQueueCount, 5000);
        QCOMPARE(session->coreSnapshotsLoaded(), true);
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Repeated unchanged serviceRoutingChanged() (both Loading -> Loaded with 0 extensions and identical table)
        // MUST NOT clear caches or schedule another refreshCoreSnapshots().
        auto emptyLoading = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loading, false);
        auto emptyLoaded = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        std::shared_ptr<const ServiceRoutingTable> currentTable = emptyLoading;
        session->setServiceRoutingProvider([&] { return currentTable; });

        session->serviceRoutingChanged();
        QCoreApplication::processEvents();
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        currentTable = emptyLoaded;
        session->serviceRoutingChanged();
        QCoreApplication::processEvents();
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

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
        QTRY_COMPARE_WITH_TIMEOUT(static_cast<int>(muzaiten::jsonqt::fieldArray(client.queueSnapshots(), "saved").size()),
                                  fixture.savedQueueCount + 1, 5000);
        const auto countAfterExtSave = session->coreSnapshotRefreshCount();

        // Transition {[], Loading} -> {[], Loaded} MUST refresh because observationOwnersReady() changed false -> true.
        currentTable = emptyLoaded;
        session->serviceRoutingChanged();
        QTRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterExtSave + 1, 5000);

        // Identical {[], Loaded} -> {[], Loaded} MUST NOT refresh again.
        currentTable = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        session->serviceRoutingChanged();
        QCoreApplication::processEvents();
        QCOMPARE(session->coreSnapshotRefreshCount(), countAfterExtSave + 1);

        // {[], Loaded, checkingFingerprints=true} -> {[], Loaded, checkingFingerprints=false} transitions readiness too.
        currentTable = ServiceRoutingTable::build({}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, true);
        session->serviceRoutingChanged();
        QTRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterExtSave + 2, 5000);
        currentTable = emptyLoaded;
        session->serviceRoutingChanged();
        QTRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterExtSave + 3, 5000);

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
        QTRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterReadiness + 1, 5000);

        // Identical ServiceRoutingTable copy -> NO refresh!
        currentTable = ServiceRoutingTable::build({disabledExt}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        session->serviceRoutingChanged();
        QCoreApplication::processEvents();
        QCOMPARE(session->coreSnapshotRefreshCount(), countAfterReadiness + 1);

        // Enabling the extension -> genuine effective routing change -> refreshes once!
        currentTable = ServiceRoutingTable::build({enabledExt}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
        session->serviceRoutingChanged();
        QTRY_COMPARE_WITH_TIMEOUT(session->coreSnapshotRefreshCount(), countAfterReadiness + 2, 5000);

        // Restore real routing provider before shutdown.
        session->setServiceRoutingProvider([ext = core->extensionHost()] { return ext->serviceRouting(); });

        bool stopped = false;
        QEventLoop stopLoop;
        auto stopConn = host.stopped.connectScoped([&](bool) {
            stopped = true;
            stopLoop.quit();
        });
        host.shutdown(std::chrono::milliseconds(5000));
        if (!stopped) {
            QTimer::singleShot(6000, &stopLoop, &QEventLoop::quit);
            stopLoop.exec();
        }
        QVERIFY(stopped);
    }

    // ---- I17 Honest Scale Witness: startup all_stores_ready, cmd_1, FULLSCAN_STEP==0, resources ----
    void honestScaleWitnessStartupReadsAndResources()
    {
        std::unique_ptr<QTemporaryDir> tempDir;
        ScaleFixtureInfo fixture;
        QString err;

        const QString externalRoot = qEnvironmentVariable("MUZAITEN_P4_SCALE_FIXTURE_ROOT");
        const QString cacheState = qEnvironmentVariable("MUZAITEN_P4_SCALE_CACHE_STATE", QStringLiteral("hermetic"));
        const int requestedTracks = qEnvironmentVariableIntValue("MUZAITEN_P4_SCALE_TRACKS");

        if (qEnvironmentVariableIsSet("MUZAITEN_P4_SCALE_SEED_ONLY")) {
            QVERIFY2(!externalRoot.isEmpty(), "MUZAITEN_P4_SCALE_FIXTURE_ROOT must be set for seed-only mode");
            const int count = requestedTracks > 0 ? requestedTracks : 1000;
            QVERIFY2(seedScaleFixture(externalRoot, count, fixture, &err), qPrintable(err));
            std::printf("P4_SCALE_SEEDED:%s:%d\n", qPrintable(fixture.generationText), count);
            std::fflush(stdout);
            return;
        }

        if (!externalRoot.isEmpty()) {
            QVERIFY2(loadScaleFixtureInfo(externalRoot, fixture, &err), qPrintable(err));
            if (qEnvironmentVariableIsSet("MUZAITEN_P4_SCALE_WARM_PROJECTION")) {
                const auto warmGen = GenerationId::parse(fixture.generationText.toStdString());
                QVERIFY(warmGen.has_value());
                const auto warmPair = HistoryPath::checked(AppPaths::resolveProfile(), *warmGen);
                QVERIFY(warmPair.has_value());
                QVERIFY2(openCloseCoordinator(*warmPair, DomainOpen::ExistingPair, {}, &err), qPrintable(err));
                return;
            }
        } else {
            tempDir = std::make_unique<QTemporaryDir>();
            QVERIFY(tempDir->isValid());
            const int count = requestedTracks > 0 ? requestedTracks : 1000;
            QVERIFY2(seedScaleFixture(tempDir->path(), count, fixture, &err), qPrintable(err));
        }

        const auto gen = GenerationId::parse(fixture.generationText.toStdString());
        QVERIFY(gen.has_value());
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        QVERIFY(pair.has_value());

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

            QString startupErr;
            QEventLoop startLoop;
            auto failConn = host.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
                startupErr = QString::fromStdString(r.summary());
                startLoop.quit();
            });
            auto readyConn = client.ready.connectScoped([&] { startLoop.quit(); });

            const auto tStart = std::chrono::steady_clock::now();
            host.start(StoreGeneration::select(), *gen);
            if (!client.isReady() && startupErr.isEmpty()) {
                QTimer::singleShot(30000, &startLoop, &QEventLoop::quit);
                startLoop.exec();
            }
            const auto tReady = std::chrono::steady_clock::now();
            QVERIFY2(client.isReady(), qPrintable(startupErr));
            allStoresReadyMs = std::chrono::duration<double, std::milli>(tReady - tStart).count();

            auto postTimedCommand = [&](int volumePercent) -> double {
                std::optional<CommandReply> reply;
                QEventLoop cmdLoop;
                const auto t0 = std::chrono::steady_clock::now();
                const Async::RequestId reqId = client.post(::CoreCommand{
                    .kind = ::CoreCommand::Kind::SetVolume,
                    .number = volumePercent,
                });
                auto conn = client.commandFinished.connectScoped(
                    [reqId, &reply, &cmdLoop](const CommandReply &r) {
                        if (r.request == reqId) {
                            reply = r;
                            cmdLoop.quit();
                        }
                    });
                if (!reply.has_value()) {
                    QTimer::singleShot(10000, &cmdLoop, &QEventLoop::quit);
                    cmdLoop.exec();
                }
                const auto t1 = std::chrono::steady_clock::now();
                conn.disconnect();
                Q_ASSERT(reply.has_value() && reply->status == Async::Status::Ok);
                return std::chrono::duration<double, std::milli>(t1 - t0).count();
            };

            cmd1Ms = postTimedCommand(72);
            cmdSettledMs = postTimedCommand(75);

            // Wait for ExtensionHost startup approval/connection load to settle on runtime thread,
            // then inspect QueueSession::coreSnapshotRefreshCount() and trigger an unchanged serviceRoutingChanged().
            bool settled = false;
            QEventLoop settleLoop;
            muzaiten::native::AliveGuard settleGuard;
            QTimer poll;
            poll.setInterval(5);
            connect(&poll, &QTimer::timeout, this, [&] {
                client.query(settleGuard.token(), [](AppCore &c) {
                    const bool storageReady = muzaiten::jsonqt::boolField(
                        c.extensionHost()->handleIpc("extensions-status", muzaiten::native::Json::object()),
                        "storage_ready");
                    return muzaiten::native::Json{
                        {"storage_ready", storageReady},
                        {"refresh_count", static_cast<int64_t>(c.queueSession()->coreSnapshotRefreshCount())},
                        {"loaded", c.queueSession()->coreSnapshotsLoaded()},
                    };
                }, [&](Async::Result<muzaiten::native::Json> r) {
                    if (r.ok() && r.value && muzaiten::jsonqt::boolField(*r.value, "storage_ready")) {
                        settled = true;
                        poll.stop();
                        settleLoop.quit();
                    }
                });
            });
            poll.start();
            QTimer::singleShot(5000, &settleLoop, &QEventLoop::quit);
            settleLoop.exec();
            poll.stop();
            QVERIFY(settled);

            // Trigger unchanged serviceRoutingChanged() and read final startup refresh count.
            std::optional<muzaiten::native::Json> routingCheck;
            QEventLoop checkLoop;
            muzaiten::native::AliveGuard checkGuard;
            client.query(checkGuard.token(), [](AppCore &c) {
                c.queueSession()->serviceRoutingChanged();
                QCoreApplication::processEvents();
                return muzaiten::native::Json{
                    {"refresh_count", static_cast<int64_t>(c.queueSession()->coreSnapshotRefreshCount())},
                    {"loaded", c.queueSession()->coreSnapshotsLoaded()},
                };
            }, [&](Async::Result<muzaiten::native::Json> r) {
                if (r.ok() && r.value) routingCheck.emplace(*r.value);
                checkLoop.quit();
            });
            if (!routingCheck.has_value()) {
                QTimer::singleShot(5000, &checkLoop, &QEventLoop::quit);
                checkLoop.exec();
            }
            QVERIFY(routingCheck.has_value());
            startupRefreshCount = static_cast<std::uint64_t>(muzaiten::jsonqt::int64Field(*routingCheck, "refresh_count", -1));
            QCOMPARE(muzaiten::jsonqt::boolField(*routingCheck, "loaded", true), false);

            startupSql = SqliteScaleProbe::summary();
            startupStmts = SqliteScaleProbe::statements();

            // Verify lazy saved-queue hydration still works on demand after startup probe finishes.
            SqliteScaleProbe::setActive(false);
            client.requestQueueSnapshots();
            QTRY_COMPARE_WITH_TIMEOUT(static_cast<int>(muzaiten::jsonqt::fieldArray(client.queueSnapshots(), "saved").size()),
                                      fixture.savedQueueCount, 10000);
            QCOMPARE(static_cast<int>(muzaiten::jsonqt::fieldArray(
                         muzaiten::jsonqt::fieldArray(client.queueSnapshots(), "saved").at(0), "tracks").size()),
                     fixture.savedQueueSize);

            bool stopped = false;
            QEventLoop stopLoop;
            auto stopConn = host.stopped.connectScoped([&](bool) {
                stopped = true;
                stopLoop.quit();
            });
            host.shutdown(std::chrono::milliseconds(10000));
            if (!stopped) {
                QTimer::singleShot(11000, &stopLoop, &QEventLoop::quit);
                stopLoop.exec();
            }
            QVERIFY(stopped);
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
            QVERIFY2(ro.has_value(), ro ? "" : ro.error().detail.c_str());
            const auto inst = ro->installation();
            QVERIFY(inst.has_value());
            listenerId = inst->listener;

            // Phase B
            SqliteScaleProbe::reset();
            const auto needsBackfill = DomainStoreFixture::hasUnbackfilledFileSummaries(*ro);
            QVERIFY(needsBackfill.has_value());
            hasUnbackfilled = *needsBackfill;
            unbackfilledSql = SqliteScaleProbe::summary();
            unbackfilledStmts = SqliteScaleProbe::statements();

            // Phase C
            SqliteScaleProbe::reset();
            const auto rStart = std::chrono::steady_clock::now();

            const auto currentQ = ro->currentQueue();
            QVERIFY(currentQ.has_value() && currentQ->has_value());
            currentQueueReadCount = static_cast<int>((*currentQ)->occurrences.size());

            const auto ratings = ro->activeRatings(listenerId, fixture.sampleRecordings);
            QVERIFY(ratings.has_value());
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
            QVERIFY(ratingsVisited.has_value());

            const auto catSnap = CatalogueSnapshot::open(fixture.catalogueIdxPath.toStdString(), "scale-stamp-1");
            QVERIFY(catSnap != nullptr);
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

        const QJsonObject report{
            {QStringLiteral("scale_tracks"), fixture.trackCount},
            {QStringLiteral("cache_state"), cacheState},
            {QStringLiteral("all_stores_ready_ms"), allStoresReadyMs},
            {QStringLiteral("cmd_1_ms"), cmd1Ms},
            {QStringLiteral("cmd_settled_ms"), cmdSettledMs},
            {QStringLiteral("targeted_reads_ms"), targetedReadsMs},
            {QStringLiteral("startup_refresh_core_snapshots_count"), static_cast<qint64>(startupRefreshCount)},
            {QStringLiteral("has_unbackfilled"), hasUnbackfilled},
            {QStringLiteral("current_queue_rows"), currentQueueReadCount},
            {QStringLiteral("ratings_read"), ratingsReadCount},
            {QStringLiteral("recordings_resolved"), resolvedRecordingsCount},
            {QStringLiteral("catalogue_window_materialized"), catalogueMaterializedCount},
            {QStringLiteral("startup_sql"), sqlSummaryToJson(startupSql)},
            {QStringLiteral("has_unbackfilled_sql"), sqlSummaryToJson(unbackfilledSql)},
            {QStringLiteral("targeted_reads_sql"), sqlSummaryToJson(readsSql)},
            {QStringLiteral("resources"), QJsonObject{
                {QStringLiteral("minor_page_faults_delta"), static_cast<qint64>(resAfter.minorPageFaults - resBefore.minorPageFaults)},
                {QStringLiteral("major_page_faults_delta"), static_cast<qint64>(resAfter.majorPageFaults - resBefore.majorPageFaults)},
                {QStringLiteral("pss_bytes"), static_cast<qint64>(resAfter.pssBytes)},
                {QStringLiteral("uss_bytes"), static_cast<qint64>(resAfter.ussBytes)},
                {QStringLiteral("shared_clean_bytes"), static_cast<qint64>(resAfter.sharedCleanBytes)},
                {QStringLiteral("shared_dirty_bytes"), static_cast<qint64>(resAfter.sharedDirtyBytes)},
                {QStringLiteral("max_rss_bytes"), static_cast<qint64>(resAfter.maxRssBytes)},
                {QStringLiteral("io_rchar_bytes_delta"), static_cast<qint64>(resAfter.ioRcharBytes >= resBefore.ioRcharBytes ? resAfter.ioRcharBytes - resBefore.ioRcharBytes : 0)},
                {QStringLiteral("io_read_bytes_delta"), static_cast<qint64>(resAfter.ioReadBytes >= resBefore.ioReadBytes ? resAfter.ioReadBytes - resBefore.ioReadBytes : 0)},
                {QStringLiteral("open_fd_count"), static_cast<qint64>(resAfter.openFdCount)},
                {QStringLiteral("unlinked_inode_count"), static_cast<qint64>(resAfter.unlinkedInodeCount)},
                {QStringLiteral("unlinked_inode_bytes"), static_cast<qint64>(resAfter.unlinkedInodeBytes)},
            }},
        };

        const QByteArray jsonBytes = QJsonDocument(report).toJson(QJsonDocument::Compact);
        std::printf("P4_SCALE_JSON:%s\n", jsonBytes.constData());
        std::fflush(stdout);

        const QString jsonOutPath = qEnvironmentVariable("MUZAITEN_P4_SCALE_JSON_OUT");
        if (!jsonOutPath.isEmpty()) {
            QFile outFile(jsonOutPath);
            if (outFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                outFile.write(jsonBytes);
                outFile.write("\n");
            }
        }

        // Core I17 assertions
        QCOMPARE(hasUnbackfilled, false);
        QCOMPARE(startupRefreshCount, std::uint64_t{0});
        QCOMPARE(currentQueueReadCount, fixture.currentQueueSize);
        QCOMPARE(ratingsReadCount, static_cast<int>(fixture.sampleRecordings.size()));
        QCOMPARE(resolvedRecordingsCount, static_cast<int>(fixture.sampleRecordings.size()));
        QCOMPARE(catalogueMaterializedCount, 50);

        QVERIFY2(unbackfilledSql.nonAllowlistedFullscanSteps == 0,
                 qPrintable(formatNonAllowlistedFullscans(unbackfilledStmts)));
        QCOMPARE(unbackfilledSql.totalFullscanSteps, std::uint64_t{0});

        QVERIFY2(startupSql.nonAllowlistedFullscanSteps == 0,
                 qPrintable(QStringLiteral("Startup non-allowlisted fullscans:\n")
                            + formatNonAllowlistedFullscans(startupStmts)));
        QVERIFY2(readsSql.nonAllowlistedFullscanSteps == 0,
                 qPrintable(QStringLiteral("Targeted reads non-allowlisted fullscans:\n")
                            + formatNonAllowlistedFullscans(readsStmts)));

        // I17 budget: all_stores_ready <= 150 ms for healthy local stores with valid projections
        // (cold cache is reported separately per I17).
        if (cacheState != QStringLiteral("cold")) {
            QVERIFY2(allStoresReadyMs <= 150.0,
                     qPrintable(QStringLiteral("all_stores_ready_ms=%1 exceeded 150 ms budget (tracks=%2, state=%3)")
                                    .arg(allStoresReadyMs, 0, 'f', 2)
                                    .arg(fixture.trackCount)
                                    .arg(cacheState)));
            QVERIFY2(cmd1Ms < 25.0,
                     qPrintable(QStringLiteral("cmd_1_ms=%1 exceeded 25 ms post-ready admission ceiling")
                                    .arg(cmd1Ms, 0, 'f', 2)));
        }
    }
};

QTEST_MAIN(P4ScaleWitnessTest)
#include "test_p4_scale_witness.moc"
