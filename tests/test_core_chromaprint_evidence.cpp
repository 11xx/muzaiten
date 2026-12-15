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
#include "scanner/FileTagObservation.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "ui/CatalogueTrackTable.h"
#include "ui/ExtensionCoverRegistry.h"
#include "ui/PlayerBar.h"
#include "ui/QueueStore.h"
#include "ui/QueueTable.h"
#include "ui/TrackTable.h"

#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include "RuntimeFixture.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPainter>
#include <QPalette>
#include <QProcess>
#include <QPushButton>
#include <QVBoxLayout>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <sqlite3.h>
#include <sys/stat.h>
#include <cmath>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;
namespace features = muzaiten::features;
namespace md = muzaiten::musicdata;
namespace scanner = muzaiten::scanner;

namespace {

bool writeChordFlac(const QString &path, const QString &title, const QString &artist,
    const QString &album, const QString &acoustId = {})
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, {
        u"-y"_s, u"-v"_s, u"error"_s,
        u"-f"_s, u"lavfi"_s,
        u"-i"_s, u"aevalsrc=0.35*sin(2*PI*261.63*t)+0.25*sin(2*PI*329.63*t+0.5*sin(2*PI*2*t))+0.2*sin(2*PI*392.00*t+sin(2*PI*0.5*t)):s=44100:d=8"_s,
        u"-ac"_s, u"2"_s, u"-threads"_s, u"1"_s,
        u"-c:a"_s, u"flac"_s, path,
    });
    if (!ffmpeg.waitForFinished(20000) || ffmpeg.exitCode() != 0) return false;
    const auto native = QFile::encodeName(path);
    TagLib::FileRef ref(native.constData(), false);
    if (ref.isNull() || !ref.file()) return false;
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(title.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ALBUMARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ALBUM", TagLib::String(album.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("TRACKNUMBER", TagLib::String("1"));
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!acoustId.isEmpty()) {
        props.insert("ACOUSTID_ID", TagLib::String(acoustId.toUtf8().constData(), TagLib::String::UTF8));
    }
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

ScanRoot makeScanRoot(const QString &path)
{
    ScanRoot root;
    root.path = path;
    root.name = QFileInfo(path).fileName();
    root.scanEnabled = true;
    root.libraryEnabled = true;
    return root;
}

bool awaitScan(RuntimeFixture &fixture, const QString &root)
{
    bool finished = false;
    bool succeeded = false;
    QObject scope;
    QObject::connect(&fixture.client(), &CoreClient::scanFinished, &scope, [&](const ScanOutcome &outcome) {
        if (outcome.background) return;
        finished = true;
        succeeded = outcome.error.isEmpty() && !outcome.canceled;
    });
    fixture.core().scanService()->startScan(root);
    if (!QTest::qWaitFor([&] { return finished; }, 20000) || !succeeded) return false;
    return QTest::qWaitFor([&] { return fixture.core().scanService()->idle(); }, 20000);
}

domain::CoreResult<domain::CoreCommandOutcome> submitCoreCommand(RuntimeFixture &fixture, domain::CoreCommand command)
{
    QObject scope;
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        &scope, std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) {
        return std::unexpected(req.error());
    }
    if (!QTest::qWaitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Storage, "Timed out waiting for command"});
    }
    return std::move(*out);
}

QByteArray fileSha256(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return hash.result();
}

QString coreDbFile(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    return profile.data + u"/generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s;
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    QDir().mkpath(profile.data);
    QDir().mkpath(profile.state);
    QDir().mkpath(profile.cache);
    QDir().mkpath(profile.config);
    ::chmod(QFile::encodeName(profile.data).constData(), 0700);
    ::chmod(QFile::encodeName(profile.state).constData(), 0700);
    ::chmod(QFile::encodeName(profile.cache).constData(), 0700);
    ::chmod(QFile::encodeName(profile.config).constData(), 0700);
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) return false;
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return QTest::qWaitFor([&] { return stopped; }, 10000);
}

QString sqlText(const QString &dbPath, const char *sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return {};
    }
    const QScopeGuard closeDb([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
    const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) == SQLITE_NULL) return {};
    return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)), sqlite3_column_bytes(stmt, 0));
}

int sqlInt(const QString &dbPath, const char *sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    const QScopeGuard closeDb([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) return -1;
    return sqlite3_column_int(stmt, 0);
}

bool createSyntheticFeaturesDb(const QString &dbPath, const QString &audioPath,
    qint64 mtimeSeconds, qint64 fileSize, qint64 durationMs, const std::vector<std::uint8_t> &rawFp)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(QFile::encodeName(dbPath).constData(), &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return false;
    }
    const QScopeGuard closeDb([&] { sqlite3_close(db); });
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
    const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
    const QByteArray utf8 = audioPath.toUtf8();
    sqlite3_bind_text(stmt, 1, utf8.constData(), utf8.size(), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, mtimeSeconds);
    sqlite3_bind_int64(stmt, 3, fileSize);
    sqlite3_bind_int64(stmt, 4, durationMs);
    sqlite3_bind_blob(stmt, 5, rawFp.data(), static_cast<int>(rawFp.size()), SQLITE_TRANSIENT);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

} // namespace

class CoreChromaprintEvidenceTest final : public QObject {
    Q_OBJECT

private slots:
    void acoustIdTagExtractionAndLink();
    void admitChromaprintIdempotentStaleAndFeaturesImport();
    void cliIdentityFingerprintAndMdmConformExport();
    void artworkPdqListingChromaprintAndCatalogueTable();
    void draft6ArtworkIndexBatchAndResolution();
    void artworkDraft5LegacyMigrationAndCheckpointRoundTrip();
};

void CoreChromaprintEvidenceTest::acoustIdTagExtractionAndLink()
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
        track.path = u"/music/acoust.flac"_s;
        track.fileSize = 1024;
        track.fileMtime = 1700000000;
        track.durationMs = 8000;
        track.sampleRateHz = 44100;
        track.channels = 2;
        track.bitDepth = 16;
        track.codec = u"FLAC"_s;

        MetadataBlob::FullMetadata full;
        full.tags.insert(u"TITLE"_s, {u"Acoust Track"_s});
        full.tags.insert(u"ARTIST"_s, {u"Acoust Artist"_s});
        full.tags.insert(u"ACOUSTID_ID"_s, {u"  A1B2C3D4-E5F6-4A7B-8C9D-0E1F2A3B4C5D "_s});
        const auto encoded = MetadataBlob::encode(full);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;

        const auto prepared = scanner::prepareFileObservation(track);
        QVERIFY(prepared.has_value());
        const auto *ids = md::member(prepared->recordingFields(), "identifiers");
        QVERIFY(ids != nullptr);
        const auto *arr = md::get<md::Value::Array>(ids);
        QVERIFY(arr != nullptr);
        QCOMPARE(arr->size(), std::size_t(1));
        QCOMPARE(QString::fromStdString(std::string(md::asText(arr->front()))),
                 u"acoustid/track:a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d"_s);
        // Lossless single canonical frame is covered and omitted from residual tags.
        QVERIFY(!hasResidualAcoustId(*prepared));
    }

    {
        Track track;
        track.path = u"/music/bad-acoust.flac"_s;
        track.fileSize = 1024;
        track.fileMtime = 1700000000;
        track.durationMs = 8000;
        track.sampleRateHz = 44100;
        track.channels = 2;
        track.codec = u"FLAC"_s;

        MetadataBlob::FullMetadata full;
        full.tags.insert(u"TITLE"_s, {u"Bad Acoust"_s});
        full.tags.insert(u"ACOUSTID_ID"_s, {
            u"00000000-0000-0000-0000-000000000000"_s,
            u"not-a-valid-uuid"_s,
            u"22222222-3333-4444-8555-666666666666"_s,
        });
        const auto encoded = MetadataBlob::encode(full);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;

        const auto prepared = scanner::prepareFileObservation(track);
        QVERIFY(prepared.has_value());
        const auto *arr = md::get<md::Value::Array>(md::member(prepared->recordingFields(), "identifiers"));
        QVERIFY(arr != nullptr);
        QCOMPARE(arr->size(), std::size_t(1));
        QCOMPARE(QString::fromStdString(std::string(md::asText(arr->front()))),
                 u"acoustid/track:22222222-3333-4444-8555-666666666666"_s);
        // Because invalid values were dropped, the raw frame remains preserved in residual tags.
        QVERIFY(hasResidualAcoustId(*prepared));
    }

    // End-to-end scan + binding emits accepted identified-by link for acoustid/track:<uuid>.
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([previous, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previous);
        if (previousGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    const QString root = media.filePath(u"Music"_s);
    const QString flac = root + u"/acoust.flac"_s;
    QVERIFY(writeChordFlac(flac, u"Tagged Track"_s, u"Chord Artist"_s, u"Chord LP"_s,
        u"F0E1D2C3-B4A5-4968-8776-655443322110"_s));

    RuntimeFixture fixture;
    QVERIFY(fixture.start({}, 10000, &generation));
    QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    QVERIFY(awaitScan(fixture, root));

    const auto store = domain::CoreStore::open(pair->corePath());
    QVERIFY(store);
    const auto lookup = store->identifierLookup("acoustid/track:f0e1d2c3-b4a5-4968-8776-655443322110");
    QVERIFY(lookup);
    QCOMPARE(lookup->state, domain::IdentifierLookupState::Unique);
    QCOMPARE(lookup->matches.size(), std::size_t(1));
    QVERIFY(fixture.shutdown());
}

void CoreChromaprintEvidenceTest::admitChromaprintIdempotentStaleAndFeaturesImport()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([previous, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previous);
        if (previousGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString flac = root + u"/chord.flac"_s;
    QVERIFY(writeChordFlac(flac, u"Chord Song"_s, u"Chord Artist"_s, u"Chord Album"_s));

    const QByteArray digestBefore = fileSha256(flac);
    const auto witnessBefore = scanPathWitness(QFile::encodeName(flac).toStdString());
    QVERIFY(witnessBefore.has_value());

    // Decode and verify raw chromaprint + AcoustID base64 encoding + self-alignment.
    const auto decoded = features::decodeAndFingerprintFile(flac, 8000);
    QVERIFY2(decoded.has_value(), decoded.has_value() ? "" : qPrintable(decoded.error()));
    QCOMPARE(decoded->algorithm, features::kChromaprintAlgorithm);
    QCOMPARE(decoded->durationMs, std::uint64_t(8000));
    QVERIFY(decoded->rawFingerprint.size() >= 16);
    QCOMPARE(decoded->rawFingerprint.size() % 4, std::size_t(0));
    QVERIFY(!decoded->fromFeaturesStore);

    const auto encodedAcoust = features::encodeForAcoustId(decoded->rawFingerprint, decoded->algorithm);
    QVERIFY2(encodedAcoust.has_value(), encodedAcoust.has_value() ? "" : qPrintable(encodedAcoust.error()));
    QVERIFY(!encodedAcoust->isEmpty());

    const auto frames = features::unpackRawFingerprint(decoded->rawFingerprint);
    const auto selfAlign = features::alignFingerprints(frames, frames);
    QCOMPARE(selfAlign.score, std::uint32_t(10000));
    QCOMPARE(selfAlign.offsetMs, std::int64_t(0));
    QVERIFY(selfAlign.overlapMs > 2000);

    // Fast-import from features.sqlite matches (path, mtime, size) and rejects mismatches.
    const QString featuresDb = state.filePath(u"synthetic-features.sqlite"_s);
    QVERIFY(createSyntheticFeaturesDb(featuresDb, flac,
        witnessBefore->signature.mtimeSeconds, witnessBefore->signature.size, 8000, decoded->rawFingerprint));
    const auto imported = features::readFromFeaturesStore(
        featuresDb, flac, witnessBefore->signature.mtimeSeconds, witnessBefore->signature.size);
    QVERIFY(imported.has_value());
    QVERIFY(imported->fromFeaturesStore);
    QCOMPARE(imported->rawFingerprint, decoded->rawFingerprint);
    QVERIFY(!features::readFromFeaturesStore(
        featuresDb, flac, witnessBefore->signature.mtimeSeconds + 1, witnessBefore->signature.size).has_value());
    QVERIFY(!features::readFromFeaturesStore(
        featuresDb, flac, witnessBefore->signature.mtimeSeconds, witnessBefore->signature.size + 1).has_value());

    RuntimeFixture fixture;
    QVERIFY(fixture.start({}, 10000, &generation));
    QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    QVERIFY(awaitScan(fixture, root));

    const QString fileId = sqlText(coreDb,
        "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1");
    QVERIFY(fileId.startsWith(u"file_"_s));

    // Admit chromaprint/1 evidence.
    domain::AdmitFileChromaprint admitCmd;
    admitCmd.file = fileId.toStdString();
    admitCmd.witness = *witnessBefore;
    admitCmd.algorithm = decoded->algorithm;
    admitCmd.durationMs = decoded->durationMs;
    admitCmd.fingerprint = decoded->rawFingerprint;
    admitCmd.at = QDateTime::currentMSecsSinceEpoch();

    const auto first = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), admitCmd, std::nullopt});
    QVERIFY2(first.has_value(), first.has_value() ? "" : first.error().detail.c_str());
    QVERIFY(first->changed);
    QVERIFY(first->evidenceId.has_value());
    const std::string evidenceId = *first->evidenceId;
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM evidence WHERE kind='chromaprint/1'"), 1);

    // Identical re-admission under a fresh command ID is idempotent.
    const auto second = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), admitCmd, std::nullopt});
    QVERIFY2(second.has_value(), second.has_value() ? "" : second.error().detail.c_str());
    QVERIFY(!second->changed);
    QCOMPARE(second->evidenceId, std::optional<std::string>(evidenceId));
    QCOMPARE(sqlInt(coreDb, "SELECT count(*) FROM evidence WHERE kind='chromaprint/1'"), 1);

    // Stale witness is rejected.
    auto staleCmd = admitCmd;
    staleCmd.witness.signature.size += 1;
    const auto stale = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(staleCmd), std::nullopt});
    QVERIFY(!stale.has_value());
    QCOMPARE(stale.error().code, domain::CoreErrorCode::StaleRevision);

    // Audio file bytes and mtime remain completely untouched.
    QCOMPARE(fileSha256(flac), digestBefore);
    QCOMPARE(scanPathWitness(QFile::encodeName(flac).toStdString()), witnessBefore);

    QVERIFY(fixture.shutdown());
}

void CoreChromaprintEvidenceTest::cliIdentityFingerprintAndMdmConformExport()
{
    const QString ctlBin = QString::fromLocal8Bit(qgetenv("MUZAITEN_BINARY"));
    const QString conformBin = QString::fromLocal8Bit(qgetenv("MDM_CONFORM_BINARY"));
    QVERIFY2(!ctlBin.isEmpty() && QFileInfo::exists(ctlBin), "MUZAITEN_BINARY must point to muzaiten");
    QVERIFY2(!conformBin.isEmpty() && QFileInfo::exists(conformBin), "MDM_CONFORM_BINARY must point to mdm-conform");

    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([previous, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previous);
        if (previousGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString flac = root + u"/exportable.flac"_s;
    QVERIFY(writeChordFlac(flac, u"Exportable Chord"_s, u"Export Artist"_s, u"Export Album"_s,
        u"11223344-5566-4778-899a-aabbccddeeff"_s));

    QString playlistId;
    {
        RuntimeFixture fixture;
        QVERIFY(fixture.start({}, 10000, &generation));
        QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        QVERIFY(awaitScan(fixture, root));

        const QString recordingId = sqlText(coreDb, "SELECT recording FROM ops_file_capture");
        const QString fileId = sqlText(coreDb,
            "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1");
        QVERIFY(recordingId.startsWith(u"recording_"_s));
        QVERIFY(fileId.startsWith(u"file_"_s));

        // Create a playlist referencing the recording + file so MZT export carries chromaprint/1 & acoustid/track.
        auto occBody = md::object();
        md::setMember(occBody, "status", md::stringValue("resolved"));
        md::setMember(occBody, "recording", md::stringValue(recordingId.toStdString()));
        md::setMember(occBody, "bound_to", md::stringValue(fileId.toStdString()));
        auto display = md::object();
        md::setMember(display, "title", md::stringValue("Exportable Chord"));
        md::setMember(display, "artist", md::stringValue("Export Artist"));
        md::setMember(occBody, "display", std::move(display));

        domain::CreatePlaylist createPl;
        createPl.name = "Chromaprint Export Check";
        createPl.occurrences.push_back(domain::PlaylistOccurrenceInput{md::encodeRecord(occBody)});
        const auto created = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), domain::PlaylistCommand{std::move(createPl)}, std::nullopt});
        QVERIFY2(created.has_value(), created.has_value() ? "" : created.error().detail.c_str());
        QVERIFY(created->playlistId.has_value());
        playlistId = QString::fromStdString(*created->playlistId);

        QVERIFY(fixture.shutdown());
    }

    auto runTool = [](const QString &program, const QStringList &args, QByteArray &out, QByteArray &err) -> int {
        QProcess proc;
        proc.start(program, args);
        if (!proc.waitForFinished(30000)) return -1;
        out = proc.readAllStandardOutput();
        err = proc.readAllStandardError();
        return proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
    };

    // First CLI run decodes & admits chromaprint/1.
    QByteArray out, err;
    const int rc1 = runTool(ctlBin, {u"--json"_s, u"identity"_s, u"fingerprint"_s, u"--all"_s}, out, err);
    QVERIFY2(rc1 == 0, QByteArray("rc=" + QByteArray::number(rc1) + " out=" + out + " err=" + err).constData());
    const QJsonObject firstJson = QJsonDocument::fromJson(out).object();
    QVERIFY2(firstJson.value(u"ok"_s).toBool(), out.constData());
    QCOMPARE(firstJson.value(u"admitted"_s).toInt(), 1);
    QCOMPARE(firstJson.value(u"decoded"_s).toInt(), 1);
    QCOMPARE(firstJson.value(u"skipped"_s).toInt(), 0);

    // Second CLI run skips already-fingerprinted file.
    const int rc2 = runTool(ctlBin, {u"--json"_s, u"identity"_s, u"fingerprint"_s, u"--all"_s}, out, err);
    QVERIFY2(rc2 == 0, QByteArray("rc=" + QByteArray::number(rc2) + " out=" + out + " err=" + err).constData());
    const QJsonObject secondJson = QJsonDocument::fromJson(out).object();
    QVERIFY(secondJson.value(u"ok"_s).toBool());
    QCOMPARE(secondJson.value(u"admitted"_s).toInt(), 0);
    QCOMPARE(secondJson.value(u"skipped"_s).toInt(), 1);

    // Export playlist as .mzt and validate with mdm-conform --profile muzaiten.
    const QString mztPath = state.filePath(u"chromaprint-export.mzt"_s);
    const int rc3 = runTool(ctlBin, {u"--json"_s, u"export"_s, u"playlist"_s, playlistId, mztPath}, out, err);
    QVERIFY2(rc3 == 0, QByteArray("rc=" + QByteArray::number(rc3) + " out=" + out + " err=" + err).constData());
    QVERIFY2(QFileInfo::exists(mztPath), out.constData());

    const int rc4 = runTool(conformBin, {u"--profile"_s, u"muzaiten"_s, mztPath}, out, err);
    QVERIFY2(rc4 == 0, QByteArray("rc=" + QByteArray::number(rc4) + " out=" + out + " err=" + err).constData());
    const QJsonObject conformJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(conformJson.value(u"format"_s).toString(), u"mzt"_s);
    QCOMPARE(conformJson.value(u"diagnostics"_s).toArray().size(), 0);
}

void CoreChromaprintEvidenceTest::artworkPdqListingChromaprintAndCatalogueTable()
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
    QCOMPARE(cropped.x, 48);
    QCOMPARE(cropped.y, 0);
    QCOMPARE(cropped.width, 128);
    QCOMPARE(cropped.height, 128);
    const auto pdqA = features::computeArtworkPdq2Rgb888(128, 128, coverA);
    const auto pdqWideA = features::computeArtworkPdq2Rgb888(224, 128, wideA);
    const auto pdqB = features::computeArtworkPdq2Rgb888(128, 128, coverB);
    QCOMPARE(features::pdqHammingDistance(pdqA.encoded, pdqWideA.encoded), 0);
    QVERIFY(pdqA.quality() >= features::kPdqMinimumQuality);
    QVERIFY(features::pdqAreClose(pdqA.encoded, pdqWideA.encoded));
    QVERIFY(!features::pdqAreClose(pdqA.encoded, pdqB.encoded));

    // 2. StreamingChromaprint in-RAM accumulator (no disk file needed).
    features::StreamingChromaprint streamer;
    QVERIFY(streamer.start(44100));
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
    QVERIFY2(streamFp.has_value(), streamFp.has_value() ? "" : qPrintable(streamFp.error()));
    QVERIFY(!streamFp->rawFingerprint.empty());
    QCOMPARE(streamFp->rawFingerprint.size() % 4U, 0U);

    // 3. Domain admission: AdmitArtworkObservation (private-image/1 + depicted-by + similar-cover)
    //    and AdmitListingChromaprint (chromaprint/1 + listing-of + LSH + cross-subject audio-match/1).
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([previous, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previous);
        if (previousGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString rootPath = media.filePath(u"music"_s);
    const QString flacPath = rootPath + u"/Artist/Album/01-stream-match.flac"_s;
    QVERIFY(writeChordFlac(flacPath, u"Stream Match"_s, u"Artist"_s, u"Album"_s));

    RuntimeFixture fixture;
    QVERIFY2(fixture.start({}, 10000, &generation), qPrintable(fixture.startupError()));
    QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(rootPath)));
    QVERIFY(awaitScan(fixture, rootPath));

    const std::string fileId = sqlText(coreDb,
        "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1").toStdString();
    QVERIFY(!fileId.empty());
    const std::string fileRecordingId = sqlText(coreDb,
        "SELECT ri.public_id FROM ops_file_placement p "
        "JOIN link_key k ON k.from_rid=p.file_rid AND k.relation='file-of' AND k.state=3 "
        "JOIN identity ri ON ri.rid=k.to_rid WHERE p.present=1").toStdString();
    QVERIFY(!fileRecordingId.empty());

    const auto witness = scanPathWitness(QFile::encodeName(flacPath).toStdString());
    QVERIFY(witness.has_value());
    const auto localFp = features::decodeAndFingerprintFile(flacPath, 8000);
    QVERIFY(localFp.has_value());
    domain::AdmitFileChromaprint admitLocalFp;
    admitLocalFp.file = fileId;
    admitLocalFp.witness = *witness;
    admitLocalFp.algorithm = localFp->algorithm;
    admitLocalFp.durationMs = localFp->durationMs;
    admitLocalFp.fingerprint = localFp->rawFingerprint;
    admitLocalFp.at = 1700000100000LL;
    const auto localFpRes = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), std::move(admitLocalFp), std::nullopt});
    QVERIFY2(localFpRes.has_value(), localFpRes.has_value() ? "" : localFpRes.error().detail.c_str());

    // Mint an extension recording + listing in Core.
    const std::string extRecId = md::TypeId::mint("recording").format();
    const std::string extListingId = md::TypeId::mint("listing").format();
    {
        auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core.has_value());
        const auto inst = core->installation();
        QVERIFY(inst.has_value());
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
        QVERIFY2(seeded.has_value(), seeded.has_value() ? "" : seeded.error().detail.c_str());
    }

    const auto revision = [&] { return sqlText(coreDb, "SELECT revision FROM ops_catalogue_revision"); };
    const auto beforeArtwork = revision();
    QVERIFY(!beforeArtwork.isEmpty());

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
    QVERIFY2(art1Res.has_value(), art1Res.has_value() ? "" : art1Res.error().detail.c_str());
    QVERIFY(art1Res->evidenceId.has_value());
    // Receipt replay for AdmitArtworkObservation must return the original evidenceId cleanly.
    const auto art1Replay = submitCoreCommand(fixture,
        domain::CoreCommand{art1CmdId, art1, std::nullopt});
    QVERIFY2(art1Replay.has_value(), art1Replay.has_value() ? "" : art1Replay.error().detail.c_str());
    QCOMPARE(art1Replay->evidenceId, art1Res->evidenceId);

    domain::AdmitArtworkObservation art2 = art1;
    art2.recording = extRecId;
    art2.service = "youtube-music";
    art2.artworkKey = "ytm-cover-a";
    art2.sha256.fill(0x22);
    art2.pdq = pdqWideA.encoded;
    art2.at = 1700000102000LL;
    const auto art2Res = submitCoreCommand(fixture,
        domain::CoreCommand{md::TypeId::mint("cmd").format(), art2, std::nullopt});
    QVERIFY2(art2Res.has_value(), art2Res.has_value() ? "" : art2Res.error().detail.c_str());

    QCOMPARE(revision(), beforeArtwork);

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
    QVERIFY2(listFpRes.has_value(), listFpRes.has_value() ? "" : listFpRes.error().detail.c_str());
    QVERIFY(listFpRes->evidenceId.has_value());
    // Receipt replay for AdmitListingChromaprint must return the original evidenceId cleanly.
    const auto listFpReplay = submitCoreCommand(fixture,
        domain::CoreCommand{listFpCmdId, listFp, std::nullopt});
    QVERIFY2(listFpReplay.has_value(), listFpReplay.has_value() ? "" : listFpReplay.error().detail.c_str());
    QCOMPARE(listFpReplay->evidenceId, listFpRes->evidenceId);

    QCOMPARE(revision(), beforeArtwork);

    // AdmitAcoustIdCandidates accepts an active listing_* subject and rejects unknown/inactive listings.
    {
        domain::AdmitAcoustIdCandidates listingCand;
        listingCand.file = extListingId;
        listingCand.acoustIdTracks = {"acoustid/track:11111111-2222-3333-4444-555555555555"};
        listingCand.recordingMbids = {"musicbrainz-recording:aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"};
        listingCand.at = 1700000103500LL;
        const auto listingCandRes = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), listingCand, std::nullopt});
        QVERIFY2(listingCandRes.has_value(),
                 listingCandRes.has_value() ? "" : listingCandRes.error().detail.c_str());
        QCOMPARE(listingCandRes->revisions.size(), std::size_t{2});

        // Unknown listing_* must be rejected as unheld.
        domain::AdmitAcoustIdCandidates unknownListingCand = listingCand;
        unknownListingCand.file = md::TypeId::mint("listing").format();
        const auto unknownRes = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), unknownListingCand, std::nullopt});
        QVERIFY(!unknownRes.has_value());
        QCOMPARE(unknownRes.error().code, domain::CoreErrorCode::Unheld);

        // Inactive listing_* (held without an accepted listing-of link) must be rejected as unheld.
        const std::string unlinkedListingId = md::TypeId::mint("listing").format();
        {
            auto core = domain::CoreStore::open(pair->corePath());
            QVERIFY(core.has_value());
            const auto inst = core->installation();
            QVERIFY(inst.has_value());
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
            QVERIFY2(seeded.has_value(), seeded.has_value() ? "" : seeded.error().detail.c_str());
        }
        domain::AdmitAcoustIdCandidates unlinkedCand = listingCand;
        unlinkedCand.file = unlinkedListingId;
        const auto unlinkedRes = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), unlinkedCand, std::nullopt});
        QVERIFY(!unlinkedRes.has_value());
        QCOMPARE(unlinkedRes.error().code, domain::CoreErrorCode::Unheld);
    }

    // Verify LSH candidate lookup finds the local file from the listing and AdmitAudioMatch links them.
    {
        auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core.has_value());
        const auto candidates = core->chromaprintLshCandidates(extListingId, 16);
        QVERIFY(candidates.has_value());
        const bool foundLocal = std::ranges::any_of(*candidates, [&](const auto &c) {
            return c.fileId == fileId && c.recordingId == fileRecordingId;
        });
        QVERIFY(foundLocal);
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
    QVERIFY2(matchRes.has_value(), matchRes.has_value() ? "" : matchRes.error().detail.c_str());
    QVERIFY(matchRes->audioMatch.has_value());
    QCOMPARE(matchRes->audioMatch->disposition, std::string("auto-accepted"));

    QVERIFY(revision().toLongLong() > beforeArtwork.toLongLong());

    // Verify similar-cover link exists in SQLite.
    {
        sqlite3 *sql = nullptr;
        QCOMPARE(sqlite3_open_v2(QFile::encodeName(coreDb).constData(), &sql, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        sqlite3_stmt *st = nullptr;
        QCOMPARE(sqlite3_prepare_v2(sql, "SELECT count(*) FROM link_key WHERE relation='similar-cover' AND state=3", -1, &st, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_step(st), SQLITE_ROW);
        QCOMPARE(sqlite3_column_int(st, 0), 1);
        sqlite3_finalize(st);
        sqlite3_close(sql);
    }

    // 4. Unified CatalogueTrackTable: strictly manual Art width, zero right-edge gap,
    // click-sorting preserving sourceIndex/covers, Date + Rating columns, ArtworkFitMode,
    // and optional headless offscreen visual verification snapshots (Dark & Light palettes).
    {
        CatalogueTrackTable table;
        table.setShowPositionColumn(true);
        table.setShowAlbumColumn(true);
        table.resize(1120, 320);
        table.show();
        QTest::qWait(20);

        auto makeCover = [](int w, int h, QColor c1, QColor c2) {
            QPixmap pm(w, h);
            pm.fill(c1);
            QPainter p(&pm);
            p.fillRect(0, h / 2, w, h - h / 2, c2);
            p.setPen(QPen(Qt::white, 3));
            p.drawRect(3, 3, w - 7, h - 7);
            return pm;
        };

        QVector<CatalogueTrackRow> rows;
        CatalogueTrackRow r0;
        r0.sourceIndex = 0; r0.title = u"Zebra Song"_s; r0.artist = u"Artist B"_s;
        r0.album = u"Album Alpha"_s; r0.date = u"2024"_s; r0.duration = u"3:35"_s; r0.durationMs = 215000;
        r0.rating0To100 = 80; r0.hasUserRating = true;
        r0.mediaKey = u"muzaiten-ext:org.muzaiten.ytm/vid-test-1"_s;
        r0.subRows = {{u"2026-11-29 20:00"_s, u"YouTube Music"_s}};
        rows.append(r0);

        CatalogueTrackRow r1;
        r1.sourceIndex = 1; r1.title = u"Alpha Song"_s; r1.artist = u"Artist A"_s;
        r1.album = u"Album Beta"_s; r1.date = u"2021-05-12"_s; r1.duration = u"2:15"_s; r1.durationMs = 135000;
        r1.rating0To100 = 100; r1.hasUserRating = true;
        r1.mediaKey = u"muzaiten-ext:org.muzaiten.ytm/vid-test-2"_s;
        rows.append(r1);

        table.setRows(rows);
        QTest::qWait(20);

        // Strictly manual Art column width: Ctrl+Scroll / setRowHeightValue must NOT change Art width!
        const int artWidthBefore = table.columnWidth(1);
        table.setRowHeightValue(18);
        QCOMPARE(table.rowHeightValue(), 18);
        QCOMPARE(table.columnWidth(1), artWidthBefore);
        table.setRowHeightValue(56);
        QCOMPARE(table.columnWidth(1), artWidthBefore);
        table.setRowHeightValue(18);
        QCOMPARE(table.columnWidth(1), artWidthBefore);

        // Edge-to-edge fit (zero 66px right-edge dead gap).
        int visibleWidthSum = 0;
        for (int col = 0; col < table.model()->columnCount(); ++col) {
            if (!table.isColumnHidden(col)) visibleWidthSum += table.columnWidth(col);
        }
        QCOMPARE(visibleWidthSum, table.viewport()->width());

        // Local click-sort on Title preserves sourceIndex and maps covers by sourceIndex!
        table.sortByColumn(2, Qt::AscendingOrder);
        QCOMPARE(table.rowAt(0)->sourceIndex, 1);
        QCOMPARE(table.rowAt(0)->title, u"Alpha Song"_s);
        QCOMPARE(table.rowAt(1)->sourceIndex, 0);
        const QPixmap coverForSrc0 = makeCover(160, 90, QColor(200, 60, 50), QColor(40, 20, 90));
        table.setRowCoverBySourceIndex(0, coverForSrc0);
        QVERIFY(!table.rowAt(1)->cover.isNull());
        QVERIFY(table.rowAt(0)->cover.isNull());

        // Clicking # restores original playlist order.
        table.sortByColumn(0, Qt::AscendingOrder);
        QCOMPARE(table.rowAt(0)->sourceIndex, 0);
        QVERIFY(!table.rowAt(0)->cover.isNull());

        // Settings round-trip including rowHeight and ArtworkFitMode.
        table.setArtworkFitMode(ArtworkFitMode::FillVertical, false);
        const QString saved = table.viewSettingsJson();
        CatalogueTrackTable restored;
        restored.applyViewSettingsJson(saved);
        QCOMPARE(restored.rowHeightValue(), 18);
        QCOMPARE(restored.artworkFitMode(), ArtworkFitMode::FillVertical);

        // Headless visual verification snapshots when MUZAITEN_STAGE3_SHOT_DIR is set (zero cu).
        const QString shotDir = qEnvironmentVariable("MUZAITEN_STAGE3_SHOT_DIR");
        if (!shotDir.isEmpty()) {
            QDir().mkpath(shotDir);
            auto makePalette = [](bool dark) {
                QPalette p;
                if (dark) {
                    p.setColor(QPalette::Window, QColor(32, 33, 36));
                    p.setColor(QPalette::WindowText, QColor(232, 234, 237));
                    p.setColor(QPalette::Base, QColor(26, 27, 30));
                    p.setColor(QPalette::AlternateBase, QColor(36, 37, 42));
                    p.setColor(QPalette::Text, QColor(232, 234, 237));
                    p.setColor(QPalette::Button, QColor(48, 50, 56));
                    p.setColor(QPalette::ButtonText, QColor(232, 234, 237));
                    p.setColor(QPalette::Highlight, QColor(66, 133, 244));
                    p.setColor(QPalette::HighlightedText, Qt::white);
                    p.setColor(QPalette::Mid, QColor(68, 70, 76));
                } else {
                    p.setColor(QPalette::Window, QColor(246, 247, 249));
                    p.setColor(QPalette::WindowText, QColor(28, 30, 34));
                    p.setColor(QPalette::Base, QColor(255, 255, 255));
                    p.setColor(QPalette::AlternateBase, QColor(242, 244, 248));
                    p.setColor(QPalette::Text, QColor(28, 30, 34));
                    p.setColor(QPalette::Button, QColor(234, 236, 240));
                    p.setColor(QPalette::ButtonText, QColor(28, 30, 34));
                    p.setColor(QPalette::Highlight, QColor(37, 99, 235));
                    p.setColor(QPalette::HighlightedText, Qt::white);
                    p.setColor(QPalette::Mid, QColor(200, 204, 212));
                }
                return p;
            };

            const QPixmap wide16x9 = makeCover(160, 90, QColor(220, 78, 54), QColor(32, 48, 120));
            const QPixmap square1x1 = makeCover(128, 128, QColor(36, 158, 118), QColor(24, 62, 86));
            const QPixmap tall2x3 = makeCover(80, 120, QColor(168, 85, 247), QColor(45, 25, 80));

            for (const bool dark : {true, false}) {
                const QString tag = dark ? u"dark"_s : u"light"_s;
                const QPalette pal = makePalette(dark);
                QApplication::setPalette(pal);

                // Shot 1: Mixed Home layout (compact horizontal carousel + full-stretch CatalogueTrackTable)
                {
                    QWidget host;
                    host.setPalette(pal);
                    host.setAutoFillBackground(true);
                    auto *lay = new QVBoxLayout(&host);
                    lay->setContentsMargins(16, 12, 16, 12);
                    lay->setSpacing(10);
                    auto *hdr1 = new QLabel(u"▾ Listen again   20"_s, &host);
                    lay->addWidget(hdr1);
                    auto *carousel = new QWidget(&host);
                    carousel->setFixedHeight(140);
                    auto *cLay = new QHBoxLayout(carousel);
                    cLay->setContentsMargins(0, 0, 0, 0);
                    cLay->setSpacing(10);
                    for (int i = 0; i < 7; ++i) {
                        auto *card = new QLabel(&host);
                        card->setFixedSize(124, 124);
                        card->setPixmap((i % 2 == 0 ? square1x1 : wide16x9).scaled(124, 124, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation));
                        cLay->addWidget(card);
                    }
                    cLay->addStretch(1);
                    lay->addWidget(carousel, 0);

                    auto *hdr2 = new QLabel(u"▾ Song mixes   20"_s, &host);
                    lay->addWidget(hdr2);
                    auto *tbl = new CatalogueTrackTable(&host);
                    tbl->setShowPositionColumn(true);
                    tbl->setShowAlbumColumn(true);
                    tbl->setRowHeightValue(28);
                    QVector<CatalogueTrackRow> mixRows;
                    for (int i = 0; i < 18; ++i) {
                        CatalogueTrackRow mr;
                        mr.sourceIndex = i;
                        mr.title = u"Mix Track %1"_s.arg(i + 1);
                        mr.artist = u"Artist %1"_s.arg((i % 5) + 1);
                        mr.album = u"Release %1"_s.arg((i % 4) + 1);
                        mr.date = u"%1"_s.arg(2019 + (i % 7));
                        mr.duration = u"%1:%2"_s.arg(2 + (i % 3)).arg(10 + (i * 3) % 50, 2, 10, QLatin1Char('0'));
                        mr.durationMs = (130 + i * 7) * 1000LL;
                        mr.rating0To100 = (i % 3 == 0) ? 80 : ((i % 3 == 1) ? 100 : StarRating::unset);
                        mr.cover = (i % 2 == 0) ? square1x1 : wide16x9;
                        mixRows.append(mr);
                    }
                    tbl->setRows(mixRows);
                    lay->addWidget(tbl, 1);

                    host.resize(1280, 800);
                    host.show();
                    QTest::qWait(30);
                    QVERIFY(host.grab().save(shotDir + u"/home_mixed_"_s + tag + u".png"_s));
                }

                // Shot 2: All 4 ArtworkFitMode variants in a 2x2 grid (Fit, FillCell, FillHorizontal, FillVertical)
                {
                    QWidget host;
                    host.setPalette(pal);
                    host.setAutoFillBackground(true);
                    auto *grid = new QGridLayout(&host);
                    grid->setContentsMargins(12, 12, 12, 12);
                    grid->setSpacing(12);
                    const QVector<QPair<ArtworkFitMode, QString>> modes{
                        {ArtworkFitMode::Fit, u"Fit inside cell"_s},
                        {ArtworkFitMode::FillCell, u"Fill cell (crop)"_s},
                        {ArtworkFitMode::FillHorizontal, u"Fill width"_s},
                        {ArtworkFitMode::FillVertical, u"Fill height"_s},
                    };
                    for (int m = 0; m < modes.size(); ++m) {
                        const auto &[mode, label] = modes.at(m);
                        auto *cell = new QWidget(&host);
                        auto *col = new QVBoxLayout(cell);
                        col->setContentsMargins(0, 0, 0, 0);
                        col->setSpacing(4);
                        col->addWidget(new QLabel(label, cell));
                        auto *tbl = new CatalogueTrackTable(cell);
                        tbl->setShowPositionColumn(true);
                        tbl->setShowAlbumColumn(false);
                        tbl->setRowHeightValue(46);
                        tbl->setArtworkFitMode(mode, false);
                        QVector<CatalogueTrackRow> mRows;
                        const QVector<QPair<QString, QPixmap>> samples{
                            {u"16:9 Wide Thumbnail"_s, wide16x9},
                            {u"1:1 Square Cover"_s, square1x1},
                            {u"2:3 Tall Cover"_s, tall2x3},
                        };
                        for (int i = 0; i < samples.size(); ++i) {
                            CatalogueTrackRow sr;
                            sr.sourceIndex = i;
                            sr.title = samples.at(i).first;
                            sr.artist = u"Demo Artist"_s;
                            sr.date = u"2025"_s;
                            sr.duration = u"3:12"_s;
                            sr.cover = samples.at(i).second;
                            mRows.append(sr);
                        }
                        tbl->setRows(mRows);
                        col->addWidget(tbl, 1);
                        grid->addWidget(cell, m / 2, m % 2);
                        // Size Art column to 96px after initial layout so wide/square/tall fit differences are obvious.
                        tbl->horizontalHeader()->resizeSection(1, 96);
                    }
                    host.resize(1280, 560);
                    host.show();
                    QTest::qWait(30);
                    for (auto *tbl : host.findChildren<CatalogueTrackTable *>()) {
                        tbl->horizontalHeader()->resizeSection(1, 96);
                    }
                    QTest::qWait(20);
                    QVERIFY(host.grab().save(shotDir + u"/artwork_modes_"_s + tag + u".png"_s));
                }

                // Shot 3: PlayerBar (without/with album), native TrackTable, FullScreen QueueTable, and Sidebar QueueTable
                {
                    QWidget host;
                    host.setPalette(pal);
                    host.setAutoFillBackground(true);
                    auto *lay = new QVBoxLayout(&host);
                    lay->setContentsMargins(12, 12, 12, 12);
                    lay->setSpacing(10);

                    auto *barNoAlbum = new PlayerBar(&host);
                    barNoAlbum->setTrackInfo(u"Sebep"_s, u"Yenlik, Ulukmanapo (2024)"_s, 80);
                    barNoAlbum->setAlbumArt(square1x1.toImage());
                    lay->addWidget(barNoAlbum);

                    auto *barWithAlbum = new PlayerBar(&host);
                    barWithAlbum->setTrackInfo(u"Night Drive"_s, u"Synth Artist - Neon Horizon (2025)"_s, 100);
                    barWithAlbum->setAlbumArt(wide16x9.toImage());
                    lay->addWidget(barWithAlbum);

                    QVector<Track> sampleTracks;
                    for (int i = 0; i < 6; ++i) {
                        Track t;
                        t.path = u"muzaiten-ext:org.muzaiten.ytm/demo-shot-%1"_s.arg(i + 1);
                        t.extensionArtworkRef = u"shot-cover-%1"_s.arg(i + 1);
                        t.trackNumber = i + 1;
                        t.title = u"Library Track %1"_s.arg(i + 1);
                        t.artistName = u"Library Artist"_s;
                        t.albumTitle = u"Library Album"_s;
                        t.date = u"2024"_s;
                        t.durationMs = (180 + i * 11) * 1000LL;
                        t.effectiveRating0To100 = (i % 2 == 0) ? 80 : 100;
                        sampleTracks.append(t);
                        ExtensionCoverRegistry::instance().remember(
                            t.path,
                            u"org.muzaiten.ytm"_s,
                            t.extensionArtworkRef,
                            (i % 3 == 0) ? square1x1 : ((i % 3 == 1) ? wide16x9 : tall2x3));
                    }

                    auto *nativeTracks = new TrackTable(&host);
                    nativeTracks->setTracks(sampleTracks);
                    lay->addWidget(nativeTracks, 1);

                    auto *queuesRow = new QHBoxLayout;
                    queuesRow->setSpacing(10);
                    QueueStore store;
                    store.setSnapshot(sampleTracks, 1, -1, -1);
                    auto *queueTbl = new QueueTable(QueueTablePreset::FullScreen, &host);
                    queueTbl->setQueueStore(&store);
                    queueTbl->setLoadMoreState(true, false);
                    queuesRow->addWidget(queueTbl, 3);

                    auto *sidebarQueue = new QueueTable(QueueTablePreset::Sidebar, &host);
                    sidebarQueue->setFixedWidth(340);
                    sidebarQueue->setQueueStore(&store);
                    sidebarQueue->setLoadMoreState(true, false);
                    queuesRow->addWidget(sidebarQueue, 0);

                    lay->addLayout(queuesRow, 1);
                    host.resize(1360, 780);
                    host.show();
                    QTest::qWait(30);
                    QVERIFY(!nativeTracks->isColumnHidden(7));
                    QVERIFY(!queueTbl->findChild<QTableView *>()->isColumnHidden(9));
                    QVERIFY(!sidebarQueue->findChild<QTableView *>()->isColumnHidden(9));
                    QVERIFY(host.grab().save(shotDir + u"/native_tables_playerbar_"_s + tag + u".png"_s));
                }
            }
        }
    }

    QVERIFY(fixture.shutdown());
}

void CoreChromaprintEvidenceTest::draft6ArtworkIndexBatchAndResolution()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto previousGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([previous, previousGen] {
        qputenv("MUZAITEN_STATE_ROOT", previous);
        if (previousGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", previousGen);
    });
    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString rootPath = media.filePath(u"music"_s);
    const QString flacPath = rootPath + u"/Artist/Album/01-art-res.flac"_s;
    QVERIFY(writeChordFlac(flacPath, u"Art Res"_s, u"Artist"_s, u"Album"_s));

    RuntimeFixture fixture;
    QVERIFY2(fixture.start({}, 10000, &generation), qPrintable(fixture.startupError()));
    QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(rootPath)));
    QVERIFY(awaitScan(fixture, rootPath));

    const std::string fileId = sqlText(coreDb,
        "SELECT i.public_id FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid WHERE p.present=1").toStdString();
    const std::string fileRecId = sqlText(coreDb,
        "SELECT ri.public_id FROM ops_file_placement p "
        "JOIN link_key k ON k.from_rid=p.file_rid AND k.relation='file-of' AND k.state=3 "
        "JOIN identity ri ON ri.rid=k.to_rid WHERE p.present=1").toStdString();
    QVERIFY(!fileId.empty() && !fileRecId.empty());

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
    QVERIFY(sigA.valid() && sigB.valid() && sigC.valid());
    QVERIFY(features::pdq2AreClose(sigA.pdq2, 160, 160, sigA.pdq2, 160, 160));
    QVERIFY(!features::pdq2AreClose(sigA.pdq2, 160, 160, sigB.pdq2, 160, 160));
    QVERIFY(!features::pdq2AreClose(sigA.pdq2, 160, 160, sigC.pdq2, 160, 160));

    // Close variant of sigA (10 flipped bits <= 29) and distant variant (30 disjoint flipped bits > 29 from both sigA and sigAClose).
    auto sigAClose = sigA.pdq2;
    for (int i = 0; i < 10; ++i) sigAClose[static_cast<std::size_t>(i / 8)] ^= static_cast<std::uint8_t>(1U << (i % 8));
    auto sigADistant = sigA.pdq2;
    for (int i = 10; i < 40; ++i) sigADistant[static_cast<std::size_t>(i / 8)] ^= static_cast<std::uint8_t>(1U << (i % 8));
    QVERIFY(features::pdq2AreClose(sigA.pdq2, 160, 160, sigAClose, 160, 160));
    QVERIFY(!features::pdq2AreClose(sigA.pdq2, 160, 160, sigADistant, 160, 160));

    {
        auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core.has_value());
        const auto inst = core->installation();
        QVERIFY(inst.has_value());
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
        QVERIFY2(seeded.has_value(), seeded.has_value() ? "" : seeded.error().detail.c_str());
    }

    // Confirm ops_artwork_index automatically indexed the 2 seeded observations!
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), u"2"_s);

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
    QVERIFY2(batchRes.has_value(), batchRes.has_value() ? "" : batchRes.error().detail.c_str());
    QCOMPARE(batchRes->evidenceIds.size(), std::size_t{5});
    // obs2 reused obs0's exact sha256 evidenceId (zero duplicate artwork!).
    QCOMPARE(batchRes->evidenceIds[2], batchRes->evidenceIds[0]);

    // Receipt replay of batched AdmitArtworkObservations returns identical evidenceIds!
    const auto batchReplay = submitCoreCommand(fixture, domain::CoreCommand{batchCmdId, batch, std::nullopt});
    QVERIFY2(batchReplay.has_value(), batchReplay.has_value() ? "" : batchReplay.error().detail.c_str());
    QVERIFY(batchReplay->replayed);
    QCOMPARE(batchReplay->evidenceIds, batchRes->evidenceIds);

    // Confirm ops_artwork_index now has 2 seeded + 4 unique batch rows = 6 rows (NOT 7!), and 5 distinct artworks.
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), u"6"_s);
    QCOMPARE(sqlText(coreDb, "SELECT count(DISTINCT artwork_rid) FROM ops_artwork_index"), u"5"_s);
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='catalogue'"), u"1"_s);
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='embedded'"), u"1"_s);
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='sidecar'"), u"1"_s);
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='url'"), u"2"_s);
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE source_kind='account'"), u"1"_s);

    // Confirm mark-after-distance fix: obs0's artwork MUST have an accepted pdq-close/2 similar-cover link to multiArtId,
    // and neither obs3 (1600x900) nor obs4 (distance 30) may have any similar-cover links!
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM link_key WHERE relation='similar-cover' AND state=3"), u"1"_s);

    // Test CoreStore::resolveArtworkForSubject (preferRelease true & false, SameAs walking, localFilePaths, similarNeighbors)!
    {
        auto core = domain::CoreStore::open(pair->corePath());
        QVERIFY(core.has_value());

        // Resolve (fileRecId, relA, preferRelease=true):
        // relA is same-as relAlias -> finds obs0 (sha256 0xa1...) FIRST, then fileRecId's obs1 (0xb2...) SECOND!
        const auto resRelFirst = core->resolveArtworkForSubject(fileRecId, relA, true);
        QVERIFY2(resRelFirst.has_value(), resRelFirst.has_value() ? "" : resRelFirst.error().detail.c_str());
        QCOMPARE(resRelFirst->direct.size(), std::size_t{2});
        QCOMPARE(resRelFirst->direct[0].sha256Hex, std::string(64, 'a').replace(0, 64, std::string("a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1")));
        QCOMPARE(resRelFirst->direct[0].placeholderBytes, sigA.placeholder);
        QCOMPARE(resRelFirst->direct[0].paletteBytes, sigA.palette);
        QCOMPARE(resRelFirst->direct[1].sha256Hex, std::string("b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2"));
        QCOMPARE(resRelFirst->direct[1].placeholderBytes, sigB.placeholder);
        QCOMPARE(resRelFirst->direct[1].paletteBytes, sigB.palette);
        // Active local file path collected from recordingSources(fileRecId)!
        QCOMPARE(resRelFirst->localFilePaths.size(), std::size_t{1});
        QCOMPARE(QString::fromStdString(resRelFirst->localFilePaths[0]), flacPath);
        // One-hop accepted similar-cover neighbor multiArtId collected with its sha256/placeholder/palette!
        QVERIFY(!resRelFirst->similarNeighbors.empty());
        QCOMPARE(resRelFirst->similarNeighbors[0].artworkId, multiArtId);
        QVERIFY(!resRelFirst->similarNeighbors[0].placeholderBytes.empty());
        QVERIFY(!resRelFirst->similarNeighbors[0].paletteBytes.empty());

        // Resolve with preferRelease=false: fileRecId's obs1 (0xb2...) comes BEFORE relA's obs0 (0xa1...)!
        const auto resRecFirst = core->resolveArtworkForSubject(fileRecId, relA, false);
        QVERIFY(resRecFirst.has_value());
        QCOMPARE(resRecFirst->direct.size(), std::size_t{2});
        QCOMPARE(resRecFirst->direct[0].sha256Hex, std::string("b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2"));
        QCOMPARE(resRecFirst->direct[1].sha256Hex, std::string("a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1"));
    }

    QVERIFY(fixture.shutdown());

    // Schema v32 -> current migration backfill check: drop v33+ tables, set user_version=32, reopen writable -> repopulated!
    {
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open(coreDb.toUtf8().constData(), &raw), SQLITE_OK);
        QVERIFY(sqlite3_exec(raw,
            "DROP TABLE IF EXISTS ops_retired_listing_owner;"
            "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
            "DROP TABLE ops_artwork_index; PRAGMA user_version=32;", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);
    }
    {
        RuntimeFixture upgraded;
        QVERIFY2(upgraded.start({}, 10000, &generation), qPrintable(upgraded.startupError()));
        QVERIFY(upgraded.shutdown());
    }
    QCOMPARE(sqlText(coreDb, "PRAGMA user_version"), u"34"_s);
    QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), u"6"_s);
}

void CoreChromaprintEvidenceTest::artworkDraft5LegacyMigrationAndCheckpointRoundTrip()
{
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restore = qScopeGuard([&] {
        if (previous.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", previous);
    });

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = temp.filePath(u"profile"_s);
    QVERIFY(QDir().mkpath(root));
    ::chmod(QFile::encodeName(root).constData(), 0700);
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(root));

    const auto profile = AppPaths::resolveProfile();
    const auto generation = domain::GenerationId::mint();
    const auto pair = domain::HistoryPath::checked(profile, generation);
    QVERIFY(pair.has_value());

    // 1. Initialize a real paired Core+History store, capture its installation identity, and close it.
    std::string writerOrigin;
    std::string localListener;
    {
        std::optional<domain::CoreResult<void>> opened;
        QEventLoop loop;
        domain::DomainCoordinator coord(*pair, domain::DomainOpen::InitializePair, [&](domain::CoreResult<void> res) {
            opened = std::move(res);
            loop.quit();
        });
        if (!opened.has_value()) {
            QTimer::singleShot(10000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QVERIFY(opened.has_value() && opened->has_value());
        const auto id = coord.identity();
        QVERIFY(id.has_value());
        writerOrigin = id->coreOrigin;
        localListener = id->localListener;

        bool closed = false;
        coord.close([&] {
            closed = true;
            loop.quit();
        });
        if (!closed) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QVERIFY(closed);
    }

    // 2. Downgrade Core to schema v32 and seed Draft 5 legacy artwork records exactly as v32 wrote them:
    //    - private-image/1 ev1 with signatures: {"pdq": <33 bytes>} (only legacy key)
    //    - private-image/1 ev2 with signatures: {"pdq": <33 bytes>, "placeholder/1": <valid bytes>}
    //    - catalogue-image/1 ev3 with signatures: {"pdq": <33 bytes>}
    //    - depicted-by link relId -> art1
    //    - similar-cover link art1 -> art2 with rule: "pdq-close/1"
    const QString coreDb = pair->corePath().filePath();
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
    QVERIFY(validSig.valid() && !validSig.placeholder.empty());

    const md::Bytes legacyPdq(33, std::uint8_t{0x5A});
    {
        sqlite3 *sql = nullptr;
        QCOMPARE(sqlite3_open(QFile::encodeName(coreDb).constData(), &sql), SQLITE_OK);
        const QScopeGuard closeSql([&] { sqlite3_close(sql); });
        QCOMPARE(sqlite3_exec(sql,
            "PRAGMA foreign_keys=ON;"
            "DROP TABLE IF EXISTS ops_retired_listing_owner;"
            "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
            "DROP TABLE ops_artwork_index; PRAGMA user_version=32;",
                              nullptr, nullptr, nullptr), SQLITE_OK);

        const auto execBind = [&](const char *query, const std::function<void(sqlite3_stmt *)> &bind) -> sqlite3_int64 {
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(sql, query, -1, &st, nullptr) != SQLITE_OK) {
                qFatal("sqlite3_prepare_v2 failed: %s (%s)", sqlite3_errmsg(sql), query);
            }
            const QScopeGuard fin([&] { sqlite3_finalize(st); });
            bind(st);
            if (sqlite3_step(st) != SQLITE_DONE) {
                qFatal("sqlite3_step failed: %s (%s)", sqlite3_errmsg(sql), query);
            }
            return sqlite3_last_insert_rowid(sql);
        };
        const auto getOrInsertIdentity = [&](const std::string &pubId, const char *reqKind) -> sqlite3_int64 {
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(sql, "SELECT rid FROM identity WHERE public_id=?1", -1, &st, nullptr) != SQLITE_OK) {
                qFatal("prepare identity failed: %s", sqlite3_errmsg(sql));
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
        QCOMPARE(sqlite3_exec(sql, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr), SQLITE_OK);

        // 3. NB6 guard check on the un-upgraded read-only v32 store (while WAL shm is active):
        //    legacy pdq-close/1 similar-cover links must NEVER leak through similarCovers or resolveArtworkForSubject.
        {
            const auto ro = domain::CoreStore::open(pair->corePath());
            QVERIFY2(ro.has_value(), ro.has_value() ? "" : ro.error().detail.c_str());
            const auto covers = ro->similarCovers(artA);
            QVERIFY(covers.has_value());
            QVERIFY(covers->empty());
            const auto resolved = ro->resolveArtworkForSubject({}, relId, true);
            QVERIFY(resolved.has_value());
            QCOMPARE(resolved->direct.size(), std::size_t{1});
            QVERIFY(resolved->similarNeighbors.empty());
        }
    }

    // 4. Open paired store writable as v33 -> triggers v32->v33 migration, then publish & verify a real Draft 6 checkpoint!
    const std::filesystem::path recoveryDir = std::filesystem::path(QFile::encodeName(temp.filePath(u"recovery"_s)).constData());
    QVERIFY(QDir().mkpath(QString::fromStdString(recoveryDir.string())));
    ::chmod(recoveryDir.c_str(), 0700);

    domain::CheckpointManifest publishedManifest;
    {
        std::optional<domain::CoreResult<void>> opened;
        QEventLoop loop;
        domain::DomainCoordinator coord(*pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            opened = std::move(res);
            loop.quit();
        });
        if (!opened.has_value()) {
            QTimer::singleShot(10000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QVERIFY2(opened.has_value() && opened->has_value(),
                 opened.has_value() && !opened->has_value() ? opened->error().detail.c_str() : "open timed out");

        // Verify current schema & migrated records.
        QCOMPARE(sqlText(coreDb, "PRAGMA user_version"), u"34"_s);
        QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index"), u"3"_s);
        QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE pdq2 IS NOT NULL"), u"0"_s);
        QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM ops_artwork_index WHERE placeholder IS NOT NULL"), u"1"_s);
        QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM link_key WHERE relation='similar-cover'"), u"0"_s);
        QCOMPARE(sqlText(coreDb, "SELECT count(*) FROM record r JOIN identity i ON i.rid=r.rid WHERE i.public_id='"
                                 + QByteArray::fromStdString(simLinkId) + "'"), u"0"_s);

        // Inspect decoded CBOR bodies of ev1, ev2, ev3: "pdq" must be gone and NEVER relabeled to "pdq/2".
        const auto readEvidenceBody = [&](const std::string &evId) -> md::Value {
            sqlite3 *sql = nullptr;
            if (sqlite3_open_v2(QFile::encodeName(coreDb).constData(), &sql, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
                qFatal("sqlite3_open_v2 failed");
            }
            const QScopeGuard closeSql([&] { sqlite3_close(sql); });
            sqlite3_stmt *st = nullptr;
            if (sqlite3_prepare_v2(sql, "SELECT r.body FROM record r JOIN identity i ON i.rid=r.rid WHERE i.public_id=?1",
                                   -1, &st, nullptr) != SQLITE_OK) {
                qFatal("prepare readEvidenceBody failed: %s", sqlite3_errmsg(sql));
            }
            const QScopeGuard fin([&] { sqlite3_finalize(st); });
            sqlite3_bind_text(st, 1, evId.c_str(), static_cast<int>(evId.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_ROW) {
                qFatal("evidence row not found: %s", evId.c_str());
            }
            const auto *ptr = static_cast<const std::uint8_t *>(sqlite3_column_blob(st, 0));
            const int len = sqlite3_column_bytes(st, 0);
            return md::decodeRecord(md::ByteView(ptr, static_cast<std::size_t>(len)));
        };

        const auto body1 = readEvidenceBody(ev1Id);
        QVERIFY(md::member(md::member(body1, "value"), "signatures") == nullptr);

        const auto body2 = readEvidenceBody(ev2Id);
        const auto *sigs2 = md::member(md::member(body2, "value"), "signatures");
        QVERIFY(sigs2 != nullptr);
        QVERIFY(md::member(*sigs2, "pdq") == nullptr);
        QVERIFY(md::member(*sigs2, "pdq/2") == nullptr);
        QVERIFY(md::member(*sigs2, "placeholder/1") != nullptr);

        const auto body3 = readEvidenceBody(ev3Id);
        QVERIFY(md::member(md::member(body3, "value"), "signatures") == nullptr);

        // Publish a real Draft 6 checkpoint (runs full DocumentReader + Draft 6 verification!).
        std::optional<domain::CoreResult<domain::CheckpointOutcome>> ckptRes;
        QObject reqScope;
        const auto req = domain::checkpoint(
            coord, &reqScope, recoveryDir, domain::CheckpointMode::Advance,
            [&](domain::CoreResult<domain::CheckpointOutcome> res) {
                ckptRes = std::move(res);
                loop.quit();
            });
        QVERIFY2(req.has_value(), req.has_value() ? "" : req.error().detail.c_str());
        if (!ckptRes.has_value()) {
            QTimer::singleShot(15000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QVERIFY2(ckptRes.has_value() && ckptRes->has_value(),
                 ckptRes.has_value() && !ckptRes->has_value() ? ckptRes->error().detail.c_str() : "checkpoint timed out");
        QVERIFY(ckptRes.value()->published);
        publishedManifest = ckptRes.value()->manifest;
        QVERIFY(!publishedManifest.segments.empty());

        bool closed = false;
        coord.close([&] {
            closed = true;
            loop.quit();
        });
        if (!closed) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QVERIFY(closed);
    }

    // 5. Verify checkpoint chain standalone and restore into a brand-new fresh store!
    const auto verified = domain::verifyCheckpoint(recoveryDir, publishedManifest.lineage);
    QVERIFY2(verified.has_value(), verified.has_value() ? "" : verified.error().detail.c_str());

    const std::filesystem::path restoreDest = std::filesystem::path(QFile::encodeName(temp.filePath(u"restored"_s)).constData());

    domain::RestoreCheckpoint restoreCmd;
    restoreCmd.source = recoveryDir;
    restoreCmd.destination = restoreDest;
    restoreCmd.lineage = publishedManifest.lineage;
    restoreCmd.point = publishedManifest.segments.back();
    restoreCmd.operation = "draft5-migration-restore-test";
    restoreCmd.listener = localListener;

    const auto restored = domain::restoreCheckpoint(restoreCmd);
    QVERIFY2(restored.has_value(), restored.has_value() ? "" : restored.error().detail.c_str());

    // Open the restored Core store and confirm migrated artworks survived intact without legacy links.
    const auto restoredGen = domain::GenerationId::parse(restored->installed.installation);
    QVERIFY(restoredGen.has_value());
    AppPaths::Profile restoredProfile;
    restoredProfile.root = QString::fromStdString(restoreDest.string());
    restoredProfile.data = QDir(restoredProfile.root).filePath(u"data"_s);
    restoredProfile.state = QDir(restoredProfile.root).filePath(u"state"_s);
    restoredProfile.cache = QDir(restoredProfile.root).filePath(u"cache"_s);
    restoredProfile.config = QDir(restoredProfile.root).filePath(u"config"_s);
    const auto restoredPair = domain::HistoryPath::checked(restoredProfile, *restoredGen);
    QVERIFY(restoredPair.has_value());

    {
        std::optional<domain::CoreResult<void>> openedRestored;
        QEventLoop loop;
        domain::DomainCoordinator restoredCoord(*restoredPair, domain::DomainOpen::ExistingPair,
                                                [&](domain::CoreResult<void> res) {
                                                    openedRestored = std::move(res);
                                                    loop.quit();
                                                });
        if (!openedRestored.has_value()) {
            QTimer::singleShot(10000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QVERIFY2(openedRestored.has_value() && openedRestored->has_value(),
                 openedRestored.has_value() && !openedRestored->has_value()
                     ? openedRestored->error().detail.c_str()
                     : "restored open timed out");

        const auto restoredCore = domain::CoreStore::open(restoredPair->corePath());
        QVERIFY2(restoredCore.has_value(), restoredCore.has_value() ? "" : restoredCore.error().detail.c_str());
        const auto restoredArt = restoredCore->resolveArtworkForSubject({}, relId, true);
        QVERIFY(restoredArt.has_value());
        QCOMPARE(restoredArt->direct.size(), std::size_t{1});
        QCOMPARE(restoredArt->direct[0].artworkId, artA);
        QVERIFY(restoredArt->similarNeighbors.empty());

        bool closed = false;
        restoredCoord.close([&] {
            closed = true;
            loop.quit();
        });
        if (!closed) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QVERIFY(closed);
    }
}

QTEST_MAIN(CoreChromaprintEvidenceTest)
#include "test_core_chromaprint_evidence.moc"
