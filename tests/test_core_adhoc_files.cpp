#include "app/AppPaths.h"
#include "app/RadioPreparation.h"
#include "app/StoreGeneration.h"
#include "core/Album.h"
#include "core/Artist.h"
#include "core/MetadataBlob.h"
#include "core/Playlist.h"
#include "core/ScanReadWitness.h"
#include "core/ScanRoot.h"
#include "core/Track.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "domain/CoreSchema.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/PortableCommands.h"
#include "ipc/IpcServer.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "playback/PlaybackTypes.h"
#include "reco/RadioProfile.h"
#include "reco/SelectedRadioLibrary.h"
#include "reco/TrackScorer.h"
#include "runtime/PlaybackSources.h"
#include "scrobble/ScrobbleBackfill.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"
#include "scrobble/ScrobbleSessions.h"

#include <QMainWindow>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <chrono>
#include <deque>

#define private public
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeIpcV2.h"
#include "app/AppCore.h"
#undef private

#include "extensions/ExtensionHost.h"
#include "extensions/ServiceRouting.h"
#include "runtime/CoreClient.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/ScanService.h"
#include "scanner/ArtworkCache.h"
#include "scanner/TagReader.h"
#include "search/SearchSource.h"
#include "features/AudioAnalysisData.h"
#include "ui/KeybindCatalog.h"
#include "ui/RatingSyncController.h"
#include "ui/ScrobblingDialog.h"

#define private public
#include "ui/MainWindow.h"
#undef private

#include "NavigationFixture.h"
#include "RuntimeFixture.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <sqlite3.h>
#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;

namespace {

bool writeTestFlac(const QString &path, const QString &title, const QString &artist,
                   const QString &album, int freqHz = 440, double durationSec = 0.25)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, {
        u"-nostdin"_s, u"-v"_s, u"error"_s, u"-y"_s,
        u"-f"_s, u"lavfi"_s, u"-i"_s, QStringLiteral("sine=frequency=%1:duration=%2").arg(freqHz).arg(durationSec),
        u"-metadata"_s, u"TITLE="_s + title,
        u"-metadata"_s, u"ARTIST="_s + artist,
        u"-metadata"_s, u"ALBUM="_s + album,
        u"-metadata"_s, u"ALBUMARTIST="_s + artist,
        u"-metadata"_s, u"TRACKNUMBER=1"_s,
        u"-metadata"_s, u"DISCNUMBER=1"_s,
        path
    });
    return ffmpeg.waitForFinished(15000) && ffmpeg.exitStatus() == QProcess::NormalExit && ffmpeg.exitCode() == 0;
}

QByteArray sha256File(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256);
}

domain::AdmitAdHocLocalFile prepareAdHocCommand(const QString &path)
{
    const std::string native = QFile::encodeName(path).toStdString();
    const auto witness = scanPathWitness(native);
    Q_ASSERT(witness.has_value());
    TagReader reader;
    Track track;
    MetadataBlob::FullMetadata full;
    const auto observed = reader.readObserved(native, witness->signature, track, full, true);
    Q_ASSERT(observed.has_value());
    const auto encoded = MetadataBlob::encode(full);
    Q_ASSERT(!encoded.data.isEmpty());
    track.path = path;
    track.fileSize = observed->signature.size;
    track.fileMtime = observed->signature.mtimeSeconds;
    track.fullMetadataBlob = encoded.data;
    track.fullMetadataRawSize = encoded.rawSize;
    return domain::AdmitAdHocLocalFile{native, *observed, domain::FileTagCapture(track)};
}

template<typename T>
std::optional<domain::CoreResult<T>> waitCoreCommand(domain::DomainCoordinator &owner, domain::CoreCommand command)
{
    QObject ctx;
    std::optional<domain::CoreResult<T>> outcome;
    const auto sent = owner.submit(&ctx, std::move(command), [&](auto res) { outcome = std::move(res); });
    if (!sent) return domain::CoreResult<T>(std::unexpected(sent.error()));
    if (!QTest::qWaitFor([&] { return outcome.has_value(); }, 10000)) return std::nullopt;
    return outcome;
}

struct SelectedPair {
    domain::GenerationId generation;
    domain::HistoryPath path;
    QString coreFile;
};

std::optional<SelectedPair> initSelectedProfile(const QString &rootDir)
{
    qunsetenv("MUZAITEN_STORE_GENERATION");
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(rootDir));
    const auto profile = StoreGeneration::select().profile();
    QDir().mkpath(profile.data);
    QDir().mkpath(profile.state);
    QDir().mkpath(profile.cache);
    QDir().mkpath(profile.config);
    ::chmod(QFile::encodeName(profile.data).constData(), 0700);
    ::chmod(QFile::encodeName(profile.state).constData(), 0700);
    ::chmod(QFile::encodeName(profile.cache).constData(), 0700);
    ::chmod(QFile::encodeName(profile.config).constData(), 0700);

    const auto gen = domain::GenerationId::mint();
    const auto pair = domain::HistoryPath::checked(profile, gen);
    if (!pair) return std::nullopt;
    bool ready = false;
    bool ok = false;
    {
        domain::DomainCoordinator owner(*pair, domain::DomainOpen::InitializePair, [&](domain::CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        if (!QTest::qWaitFor([&] { return ready; }, 10000) || !ok) return std::nullopt;
        bool stopped = false;
        owner.close([&] { stopped = true; });
        if (!QTest::qWaitFor([&] { return stopped; }, 10000)) return std::nullopt;
    }
    const QString coreFile = profile.data + u"/generations/"_s + QString::fromStdString(gen.text()) + u"/core.sqlite"_s;
    return SelectedPair{gen, *pair, coreFile};
}

bool scanManagedFile(domain::DomainCoordinator &owner, const QString &rootDir, const QString &filePath)
{
    const std::string rootNative = QFile::encodeName(QDir::cleanPath(rootDir)).toStdString();
    const QString rel = QDir(rootDir).relativeFilePath(filePath);
    const std::string relNative = QFile::encodeName(rel).toStdString();
    const std::string fileNative = QFile::encodeName(filePath).toStdString();

    const auto beginRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
        domain::BeginFileScan{rootNative}, {}});
    if (!beginRes || !*beginRes || !(*beginRes)->fileScan) return false;
    const auto scanToken = *(*beginRes)->fileScan;

    const auto witness = scanPathWitness(fileNative);
    if (!witness) return false;

    const auto placeRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
        domain::UpdateFilePlacements{scanToken, {{relNative, std::nullopt, witness->signature, false}}, {}}, {}});
    if (!placeRes || !*placeRes || (*placeRes)->filePlacements.size() != 1) return false;
    const auto handle = (*placeRes)->filePlacements.front();

    TagReader reader;
    Track track;
    MetadataBlob::FullMetadata full;
    const auto observed = reader.readObserved(fileNative, witness->signature, track, full, true);
    if (!observed) return false;
    const auto encoded = MetadataBlob::encode(full);
    if (encoded.data.isEmpty()) return false;
    track.path = filePath;
    track.fileSize = observed->signature.size;
    track.fileMtime = observed->signature.mtimeSeconds;
    track.fullMetadataBlob = encoded.data;
    track.fullMetadataRawSize = encoded.rawSize;

    const auto capRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
        domain::CompleteFileCapture{
            domain::FileCaptureTarget{scanToken, relNative, handle, observed->signature},
            *observed, domain::FileTagCapture(track), {}, {}}, {}});
    if (!capRes || !*capRes || !(*capRes)->fileCapture) return false;

    const auto finRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
        domain::FinishFileScan{scanToken, true, ScanRootAvailability::Available, {}}, {}});
    return finRes && *finRes;
}

QJsonObject sendIpc(const QString &socketPath, const QJsonObject &request, int timeoutMs = 15000)
{
    QLocalSocket socket;
    socket.connectToServer(socketPath);
    if (!socket.waitForConnected(5000)) return {{u"transport_error"_s, u"connect failed"_s}};
    QByteArray line = QJsonDocument(request).toJson(QJsonDocument::Compact);
    line.append('\n');
    socket.write(line);
    socket.flush();

    QByteArray response;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (socket.bytesAvailable() > 0 || socket.waitForReadyRead(20)) {
            response.append(socket.readAll());
            if (response.contains('\n')) break;
        }
    }
    const qsizetype nl = response.indexOf('\n');
    if (nl < 0) return {{u"transport_error"_s, u"timeout"_s}};
    return QJsonDocument::fromJson(response.left(nl)).object();
}

int countSqliteRows(const QString &dbPath, const char *sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return -1;
    }
    const QScopeGuard closeDb([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    const QScopeGuard finalizeStmt([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) return -1;
    return sqlite3_column_int(stmt, 0);
}

} // namespace

class TestCoreAdHocFiles : public QObject {
    Q_OBJECT

private slots:
    void schemaV23ToV24Migration();
    void admitAdHocLocalFileLifecycle();
    void zeroCataloguePollutionAndRadioRefusal();
    void freeRoamUiQueuePlaylistRatingHistoryAndRestart();
    void ipcPlayFileAndEnqueueUnmanagedAndMixed();
    void coreModeRejectsRawLocalTracksInPlayerCore();
    void adHocRetagContinuityAndManagedPromotion();
    void umberQueueVerbsAdmitUnmanagedLocalFiles();
    void mixedQueueRatingsPreferencesAndRestartDurability();
    void queueStructureFingerprintDetectsLocalBindingAndPathChanges();
};

void TestCoreAdHocFiles::schemaV23ToV24Migration()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &pair = setup->path;
    const QString &coreFile = setup->coreFile;

    // Reconstruct the schema 23 object set before testing its upgrade.
    {
        sqlite3 *db = nullptr;
        QCOMPARE(sqlite3_open_v2(QFile::encodeName(coreFile).constData(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
        const QScopeGuard closeDb([&] { sqlite3_close(db); });
        int persist = 1;
        QCOMPARE(sqlite3_file_control(db, "main", SQLITE_FCNTL_PERSIST_WAL, &persist), SQLITE_OK);
        QCOMPARE(sqlite3_exec(db,
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_del;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_del;"
            "DROP TABLE IF EXISTS ops_file_summary_pending;"
            "DROP TABLE IF EXISTS ops_file_summary;"
            "DROP TABLE IF EXISTS ops_chromaprint_band;"
            "DROP TABLE IF EXISTS ops_chromaprint_index;"
            "DROP TABLE IF EXISTS ops_adhoc_content;"
            "DROP TABLE IF EXISTS ops_binding_content_work;"
            "DROP TABLE IF EXISTS ops_binding_content_match_policy;"
            "DROP TABLE IF EXISTS ops_binding_audio_proof;"
            "DROP TABLE IF EXISTS ops_local_credit_artist;"
            "DROP TABLE IF EXISTS ops_retired_listing_owner;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
            "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
            "DROP TABLE IF EXISTS ops_artwork_index;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29;"
            "DROP TABLE IF EXISTS ops_observation_identity;"
            "DROP TABLE ops_adhoc_file; PRAGMA user_version=23; PRAGMA wal_checkpoint(TRUNCATE);",
            nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_exec(db, domain::detail::observationSchema[0], nullptr, nullptr, nullptr), SQLITE_OK);
    }

    // Read-only open at v23 succeeds without modifying the database.
    {
        const auto ro = domain::CoreStore::open(pair.corePath());
        QVERIFY2(ro.has_value(), ro ? "" : ro.error().detail.c_str());
        QCOMPARE(countSqliteRows(coreFile, "PRAGMA user_version"), 23);
    }

    // Writer open upgrades v23 -> current schema and installs ops_adhoc_file + index cleanly.
    {
        bool ready = false;
        bool ok = false;
        domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000));
        QVERIFY(ok);
        bool stopped = false;
        owner.close([&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 10000));
    }

    QCOMPARE(countSqliteRows(coreFile, "PRAGMA user_version"), domain::detail::schemaVersion);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='ops_adhoc_file'"), 1);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM sqlite_master WHERE type='index' AND name='ops_adhoc_file_recording'"), 1);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 0);
}

void TestCoreAdHocFiles::admitAdHocLocalFileLifecycle()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString managedRoot = temp.filePath(u"managed"_s);
    const QString unmanagedDir = temp.filePath(u"unmanaged"_s);
    const QString unmanagedFlac = unmanagedDir + u"/loose.flac"_s;
    const QString managedFlac = managedRoot + u"/library.flac"_s;
    const QString nonAudioFile = unmanagedDir + u"/fake.flac"_s;
    const QString symlinkFile = unmanagedDir + u"/link.flac"_s;

    QVERIFY(writeTestFlac(unmanagedFlac, u"Loose Track"_s, u"Loose Artist"_s, u"Loose Album"_s, 440, 0.25));
    QVERIFY(writeTestFlac(managedFlac, u"Library Track"_s, u"Library Artist"_s, u"Library Album"_s, 520, 0.25));
    {
        QFile fake(nonAudioFile);
        QVERIFY(fake.open(QIODevice::WriteOnly));
        fake.write("not actually audio data at all");
    }
    QCOMPARE(::symlink(QFile::encodeName(unmanagedFlac).constData(), QFile::encodeName(symlinkFile).constData()), 0);

    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &pair = setup->path;
    const QString &coreFile = setup->coreFile;

    bool ready = false;
    bool ok = false;
    domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
        ready = true;
        ok = res.has_value();
    });
    QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000));
    QVERIFY(ok);
    const QScopeGuard shutdownOwner([&] {
        bool stopped = false;
        owner.close([&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 10000));
    });

    // 1. Fresh admission produces genuine MDM draft-4 records + ops_adhoc_file + ops_file_locator + SourceIndex.
    const auto cmd1 = prepareAdHocCommand(unmanagedFlac);
    const std::string cmdId1 = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    const auto res1 = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{cmdId1, cmd1, {}});
    QVERIFY(res1 && res1->has_value() && (*res1)->adHocFile.has_value());
    const auto adm1 = *(*res1)->adHocFile;
    QVERIFY(!adm1.managed);
    QVERIFY(QString::fromStdString(adm1.file).startsWith(u"file_"_s));
    QVERIFY(QString::fromStdString(adm1.recording).startsWith(u"recording_"_s));
    QVERIFY(QString::fromStdString(adm1.evidence).startsWith(u"evidence_"_s));
    QCOMPARE(adm1.version, 1);
    QVERIFY((*res1)->changed);
    QVERIFY(!(*res1)->catalogueChanged);
    const auto frontier1 = *(*res1)->acceptedFrontier;
    QVERIFY(frontier1 > 0);

    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 1);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_file_placement"), 0);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_file_capture"), 0);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_file_root"), 0);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_file_locator"), 1);

    {
        const auto ro = domain::CoreStore::open(pair.corePath());
        QVERIFY(ro.has_value());
        const auto fileRec = ro->find(adm1.file);
        QVERIFY(fileRec && fileRec->has_value() && (*fileRec)->kind == "file");
        const auto fileBody = md::decodeRecord((*fileRec)->body);
        QVERIFY(QString::fromStdString(std::string(md::textMember(fileBody, "locator"))).startsWith(u"file://"_s));
        const auto recRec = ro->find(adm1.recording);
        QVERIFY(recRec && recRec->has_value() && (*recRec)->kind == "recording");
        const auto evRec = ro->find(adm1.evidence);
        QVERIFY(evRec && evRec->has_value() && (*evRec)->kind == "evidence");

        // SourceIndex exposes the ad-hoc file with managedPresent=true, scanRoot=0.
        const auto sources = owner.sourceIndex();
        QVERIFY(sources != nullptr);
        const auto group = sources->find(adm1.recording);
        QVERIFY(group != nullptr);
        QCOMPARE(group->sources.size(), std::size_t{1});
        const auto *addr = std::get_if<domain::LocalSourceAddress>(&group->sources.front().address);
        QVERIFY(addr != nullptr);
        QCOMPARE(addr->locator, cmd1.nativePath);
        QCOMPARE(addr->managedPresent, std::optional<bool>(true));
        QCOMPARE(addr->scanRoot, std::int64_t{0});

        // visitLocalFile, resolvePlaylistRecording (even with unrelated enabledRoots), and currentFileCapture resolve it.
        bool visitedFile = false;
        QVERIFY(ro->visitLocalFile(cmd1.nativePath, {adm1.file, adm1.version}, [&](const domain::LocalDirectoryFile &f) {
            visitedFile = (f.id == adm1.file && f.adHoc && f.recording == adm1.recording);
        }).has_value());
        QVERIFY(visitedFile);

        bool resolvedPlaylist = false;
        const std::optional<std::vector<std::string>> otherRoots{std::vector<std::string>{QFile::encodeName(managedRoot).toStdString()}};
        const auto canon = ro->resolvePlaylistRecording(adm1.recording, adm1.file, otherRoots,
            [&](const domain::LocalDirectoryFile &f) {
                resolvedPlaylist = (f.id == adm1.file && f.adHoc && f.path == cmd1.nativePath);
            }, {});
        QVERIFY(canon.has_value() && resolvedPlaylist);

        const auto cap = ro->currentFileCapture(adm1.file);
        QVERIFY(cap && cap->has_value() && (*cap)->recording == adm1.recording);
    }

    // 2. Idempotent command replay (same command ID) and idempotent re-admission (new command ID) do not bump frontier.
    const auto replay = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{cmdId1, cmd1, {}});
    QVERIFY(replay && replay->has_value() && (*replay)->replayed && (*replay)->adHocFile == adm1);

    const auto idem = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), cmd1, {}});
    QVERIFY(idem && idem->has_value() && !(*idem)->replayed && !(*idem)->changed);
    QCOMPARE(*(*idem)->acceptedFrontier, frontier1);
    QCOMPARE(*(*idem)->adHocFile, adm1);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 1);

    // 3. beforeCommit disk-swap rejection (StaleRevision) rolls back cleanly.
    const QString swapFlac = unmanagedDir + u"/swap.flac"_s;
    QVERIFY(writeTestFlac(swapFlac, u"Swap Before"_s, u"Artist"_s, u"Album"_s, 330, 0.25));
    const auto swapCmd = prepareAdHocCommand(swapFlac);
    {
        bool hooked = false;
        const auto prev = domain::setAdHocFileCommitHookForTesting([&] {
            if (hooked) return;
            hooked = true;
            const QString tmp = swapFlac + u".replacement.flac"_s;
            QVERIFY(writeTestFlac(tmp, u"Swap After"_s, u"Artist"_s, u"Album"_s, 660, 0.4));
            QCOMPARE(::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(swapFlac).constData()), 0);
        });
        const QScopeGuard restoreHook([&] { domain::setAdHocFileCommitHookForTesting(prev); });
        const auto swapRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), swapCmd, {}});
        QVERIFY(swapRes.has_value() && !swapRes->has_value());
        QCOMPARE(swapRes->error().code, domain::CoreErrorCode::StaleRevision);
        QVERIFY(hooked);
    }
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 1);

    // 4. Non-audio and symlink rejection.
    {
        const std::string fakeNative = QFile::encodeName(nonAudioFile).toStdString();
        const auto fakeWitness = scanPathWitness(fakeNative);
        QVERIFY(fakeWitness.has_value());
        Track bad;
        bad.path = nonAudioFile;
        bad.fileSize = fakeWitness->signature.size;
        bad.fileMtime = fakeWitness->signature.mtimeSeconds;
        const auto fakeRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
            domain::AdmitAdHocLocalFile{fakeNative, *fakeWitness, domain::FileTagCapture(bad)}, {}});
        QVERIFY(fakeRes.has_value() && !fakeRes->has_value());
        QCOMPARE(fakeRes->error().code, domain::CoreErrorCode::Rejected);

        auto symCmd = cmd1;
        symCmd.nativePath = QFile::encodeName(symlinkFile).toStdString();
        symCmd.tags.path = symlinkFile;
        const auto symRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), symCmd, {}});
        QVERIFY(symRes.has_value() && !symRes->has_value());
        QCOMPARE(symRes->error().code, domain::CoreErrorCode::UnsafePath);
    }

    // 5. Disk replacement on an admitted ad-hoc path mints fresh file + recording and invalidates old occurrence.
    {
        const QString replacementTmp = unmanagedFlac + u".new.flac"_s;
        QVERIFY(writeTestFlac(replacementTmp, u"Replaced Loose Track"_s, u"Loose Artist"_s, u"Loose Album"_s, 880, 0.35));
        QCOMPARE(::rename(QFile::encodeName(replacementTmp).constData(), QFile::encodeName(unmanagedFlac).constData()), 0);
        const auto cmd2 = prepareAdHocCommand(unmanagedFlac);
        const auto res2 = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), cmd2, {}});
        QVERIFY(res2 && res2->has_value() && (*res2)->adHocFile.has_value());
        const auto adm2 = *(*res2)->adHocFile;
        QVERIFY(!adm2.managed);
        QVERIFY(adm2.file != adm1.file);
        QVERIFY(adm2.recording != adm1.recording);
        QCOMPARE(adm2.version, 2);
        QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 1);

        const auto ro = domain::CoreStore::open(pair.corePath());
        QVERIFY(ro.has_value());
        bool oldResolved = false;
        QVERIFY(ro->resolvePlaylistRecording(adm1.recording, adm1.file, {},
            [&](const domain::LocalDirectoryFile &) { oldResolved = true; }, {}).has_value());
        QVERIFY(!oldResolved);
        bool newResolved = false;
        QVERIFY(ro->resolvePlaylistRecording(adm2.recording, adm2.file, {},
            [&](const domain::LocalDirectoryFile &f) { newResolved = (f.id == adm2.file && f.adHoc); }, {}).has_value());
        QVERIFY(newResolved);
    }

    // 6. Managed-file deduplication returns existing managed file without touching ops_adhoc_file.
    QVERIFY(scanManagedFile(owner, managedRoot, managedFlac));
    const auto instBefore = domain::CoreStore::open(pair.corePath())->installation();
    QVERIFY(instBefore.has_value());
    const auto frontierBeforeDedup = instBefore->frontier;
    const auto dedupCmd = prepareAdHocCommand(managedFlac);
    const auto dedupRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), dedupCmd, {}});
    QVERIFY(dedupRes && dedupRes->has_value() && (*dedupRes)->adHocFile.has_value());
    QVERIFY((*dedupRes)->adHocFile->managed);
    QVERIFY(!(*dedupRes)->changed);
    QCOMPARE(*(*dedupRes)->acceptedFrontier, frontierBeforeDedup);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 1);

    // 7. Later scanning the unmanaged directory into managed roots cleans up ops_adhoc_file cleanly.
    QVERIFY(scanManagedFile(owner, unmanagedDir, unmanagedFlac));
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 0);
    const auto afterScanCmd = prepareAdHocCommand(unmanagedFlac);
    const auto afterScanRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), afterScanCmd, {}});
    QVERIFY(afterScanRes && afterScanRes->has_value() && (*afterScanRes)->adHocFile.has_value());
    QVERIFY((*afterScanRes)->adHocFile->managed);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 0);
}

void TestCoreAdHocFiles::zeroCataloguePollutionAndRadioRefusal()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString managedRoot = temp.filePath(u"managed"_s);
    const QString unmanagedDir = temp.filePath(u"unmanaged"_s);
    const QString managedFlac = managedRoot + u"/song.flac"_s;
    const QString adHocFlac = unmanagedDir + u"/adhoc.flac"_s;

    QVERIFY(writeTestFlac(managedFlac, u"Managed Song"_s, u"Managed Artist"_s, u"Managed Album"_s, 440, 0.25));
    QVERIFY(writeTestFlac(adHocFlac, u"AdHoc Song"_s, u"AdHoc Artist"_s, u"AdHoc Album"_s, 550, 0.25));

    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &gen = setup->generation;
    const auto &pair = setup->path;

    {
        bool ready = false, ok = false;
        domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000) && ok);
        QVERIFY(scanManagedFile(owner, managedRoot, managedFlac));
        const auto admRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
            prepareAdHocCommand(adHocFlac), {}});
        QVERIFY(admRes && admRes->has_value() && (*admRes)->adHocFile && !(*admRes)->adHocFile->managed);
        bool stopped = false;
        owner.close([&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 10000));
    }

    NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
    QVERIFY2(fixture.start([&](AppCore &core) {
        ScanRoot root;
        root.path = managedRoot;
        root.libraryEnabled = true;
        QVERIFY(core.database()->saveScanRoot(root));
    }, 10000, &gen), qPrintable(fixture.startupError()));

    auto core = domain::CoreStore::open(pair.corePath());
    QVERIFY(core.has_value());
    const auto roots = LocalCatalogue::configuredLocalRoots(*fixture.core().database(), {});

    // 1. CoreStore::visitLocalCatalogue excludes ad-hoc files.
    QStringList cataloguePaths;
    QVERIFY(core->visitLocalCatalogue(roots, [&](domain::LocalCatalogueFile f) {
        cataloguePaths.push_back(QFile::decodeName(f.path.c_str()));
    }, {}).has_value());
    QCOMPARE(cataloguePaths, QStringList{managedFlac});

    // 2. CoreStore::visitLocalDirectory excludes ad-hoc files.
    QStringList dirPaths;
    QVERIFY(core->visitLocalDirectory(QFile::encodeName(unmanagedDir).toStdString(), roots,
        {[&](std::string_view p) { dirPaths.push_back(QFile::decodeName(QByteArray(p.data(), p.size()))); },
         [&](const domain::LocalDirectoryFile &f) { dirPaths.push_back(QFile::decodeName(QByteArray(f.path.data(), f.path.size()))); }},
        {}).has_value());
    QVERIFY(dirPaths.isEmpty());

    // 3. LocalCatalogue::makeBrowseIndex excludes ad-hoc files.
    const auto rev = core->localCatalogueRevision();
    QVERIFY(rev.has_value());
    const auto browse = LocalCatalogue::makeBrowseIndex(*core, *rev, roots, false, [] { return false; });
    QCOMPARE(browse.artists.size(), 1);
    QCOMPARE(browse.artists.begin().value().display.name, u"Managed Artist"_s);

    // 4. SearchSource excludes ad-hoc files.
    const Search::SelectedSearchSource searchSource(*fixture.core().database(), pair.corePath());
    const auto records = searchSource.read([] { return false; });
    QCOMPARE(records.size(), 1);
    QCOMPARE(records.front().path, managedFlac);

    // 5. SelectedRadioLibrary excludes ad-hoc files and startRadio refuses them cleanly.
    const auto radioFiles = SelectedRadioLibrary::read(*core, *fixture.core().database());
    QVERIFY(radioFiles.has_value());
    QCOMPARE(radioFiles->size(), 1);
    QVERIFY(radioFiles->contains(managedFlac));
    QVERIFY(!radioFiles->contains(adHocFlac));
    const auto singleRadio = SelectedRadioLibrary::readFile(*core, *fixture.core().database(), adHocFlac);
    QVERIFY(singleRadio.has_value() && !singleRadio->has_value());
    QVERIFY(!fixture.core().startRadio(adHocFlac));
}

void TestCoreAdHocFiles::freeRoamUiQueuePlaylistRatingHistoryAndRestart()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString unmanagedDir = temp.filePath(u"loose"_s);
    const QString looseFlac = unmanagedDir + u"/freeroam.flac"_s;
    const QString looseFlac2 = unmanagedDir + u"/freeroam2.flac"_s;
    QVERIFY(writeTestFlac(looseFlac, u"FreeRoam Tune"_s, u"FreeRoam Band"_s, u"FreeRoam EP"_s, 480, 0.3));
    QVERIFY(writeTestFlac(looseFlac2, u"FreeRoam Tune 2"_s, u"FreeRoam Band"_s, u"FreeRoam EP"_s, 540, 0.3));

    const QByteArray originalHash = sha256File(looseFlac);
    const auto originalWitness = scanPathWitness(QFile::encodeName(looseFlac).toStdString());
    QVERIFY(!originalHash.isEmpty() && originalWitness.has_value());

    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &gen = setup->generation;
    const auto &pair = setup->path;
    const QString &coreFile = setup->coreFile;

    QString admittedFileId;
    QString admittedRecordingId;
    QString admittedFileId2;

    // Session 1: Free-Roam play, menu enqueue, playlist add, Core rating, listen history, queue persistence.
    {
        NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
        QVERIFY2(fixture.start({}, 10000, &gen), qPrintable(fixture.startupError()));
        auto window = fixture.makeWindow();

        // Simulate Free-Roam File Explorer emitting raw local Tracks (no localFile / localCatalogue).
        Track raw;
        raw.path = looseFlac;
        raw.parentDir = unmanagedDir;
        raw.filename = u"freeroam.flac"_s;
        raw.title = u"FreeRoam Tune"_s;

        Track raw2;
        raw2.path = looseFlac2;
        raw2.parentDir = unmanagedDir;
        raw2.filename = u"freeroam2.flac"_s;
        raw2.title = u"FreeRoam Tune 2"_s;

        // 1. Play via MainWindow::appendAndPlayTrack.
        QMetaObject::invokeMethod(window.get(), [&] { window->appendAndPlayTrack(raw); });
        QVERIFY(QTest::qWaitFor([&] { return fixture.core().player()->queue().size() == 1; }, 10000));
        QVERIFY(fixture.drain());

        const Track queued = fixture.core().player()->queue().front();
        QCOMPARE(queued.path, looseFlac);
        QVERIFY(queued.localFile.has_value());
        QVERIFY(queued.localFile->adHoc);
        QVERIFY(queued.localFile->id.startsWith(u"file_"_s));
        QVERIFY(queued.localCatalogue.has_value());
        QVERIFY(queued.localCatalogue->recording.startsWith(u"recording_"_s));
        admittedFileId = queued.localFile->id;
        admittedRecordingId = queued.localCatalogue->recording;

        // 1b. Enqueue a second raw Free-Roam track via MainWindow::enqueueTracksFromMenu (validateCatalogueTracks).
        QMetaObject::invokeMethod(window.get(), [&] {
            window->enqueueTracksFromMenu({raw2}, QueueAddMode::Append, false);
        });
        QVERIFY(QTest::qWaitFor([&] { return fixture.core().player()->queue().size() == 2; }, 10000));
        QVERIFY(fixture.drain());
        const Track queued2 = fixture.core().player()->queue().at(1);
        QCOMPARE(queued2.path, looseFlac2);
        QVERIFY(queued2.localFile && queued2.localFile->adHoc && queued2.localFile->id.startsWith(u"file_"_s));
        QVERIFY(queued2.localCatalogue && queued2.localCatalogue->recording.startsWith(u"recording_"_s));
        admittedFileId2 = queued2.localFile->id;

        // 2. Add to a Core playlist via validatePlaylistTracks + submitPlaylist.
        QString createdPlaylistId;
        {
            bool created = false;
            fixture.client()->submitPlaylist(window.get(),
                domain::PlaylistCommand{domain::CreatePlaylist{u"AdHoc Mix"_s.toStdString(), ""}},
                [&](QString id, QStringList, QString err) {
                    QVERIFY2(err.isEmpty(), qPrintable(err));
                    createdPlaylistId = id;
                    created = true;
                });
            QVERIFY(QTest::qWaitFor([&] { return created; }, 10000));
        }
        bool playlistValidated = false;
        QVector<Track> playlistTracks;
        QMetaObject::invokeMethod(window.get(), [&] {
            window->validatePlaylistTracks({raw}, [&](QVector<Track> resolved) {
                playlistTracks = std::move(resolved);
                playlistValidated = true;
            });
        });
        QVERIFY(QTest::qWaitFor([&] { return playlistValidated; }, 10000));
        QCOMPARE(playlistTracks.size(), 1);
        QVERIFY(playlistTracks.front().localFile && playlistTracks.front().localFile->adHoc);
        QCOMPARE(playlistTracks.front().localFile->id, admittedFileId);
        {
            PlaylistItem item;
            item.trackPath = playlistTracks.front().path;
            item.titleSnapshot = playlistTracks.front().title;
            item.artistSnapshot = playlistTracks.front().artistName;
            item.albumSnapshot = playlistTracks.front().albumTitle;
            item.durationMs = playlistTracks.front().durationMs;
            item.recordingId = playlistTracks.front().localCatalogue->recording;
            item.boundSourceId = playlistTracks.front().localFile->id;
            item.localFile = playlistTracks.front().localFile;
            bool appended = false;
            fixture.client()->submitPlaylist(window.get(),
                domain::PlaylistCommand{domain::AppendPlaylistOccurrences{
                    createdPlaylistId.toStdString(), {LocalCatalogue::playlistInput(item)}}},
                [&](QString, QStringList ids, QString err) {
                    QVERIFY2(err.isEmpty(), qPrintable(err));
                    QCOMPARE(ids.size(), 1);
                    appended = true;
                });
            QVERIFY(QTest::qWaitFor([&] { return appended; }, 10000));
        }
        // Confirm LibraryReader::corePlaylists resolves the ad-hoc item as Matched.
        {
            bool loaded = false;
            LibraryReader::PlaylistSnapshot snap;
            fixture.reader()->corePlaylists(window.get(), 1, createdPlaylistId, true,
                [&](Async::Result<LibraryReader::PlaylistSnapshot> res) {
                    if (res.ok()) snap = std::move(*res.value);
                    loaded = true;
                });
            QVERIFY(QTest::qWaitFor([&] { return loaded; }, 10000));
            QCOMPARE(snap.playlists.size(), 1);
            const auto items = snap.items.value(snap.playlists.front().id);
            QCOMPARE(items.size(), 1);
            QCOMPARE(items.front().status, PlaylistItemStatus::Matched);
            QVERIFY(items.front().localFile && items.front().localFile->adHoc);
            QCOMPARE(items.front().trackPath, looseFlac);
        }

        // 3. Rate the raw Free-Roam track in Core mode -> pure Core rating/1, zero disk writes, zero ops_rating_intent.
        window->applyTrackRating(raw, 80, u"file_explorer"_s);
        QVERIFY(QTest::qWaitFor([&] {
            const auto ro = domain::CoreStore::open(pair.corePath());
            if (!ro) return false;
            const auto inst = ro->installation();
            if (!inst) return false;
            const std::array subj{admittedRecordingId.toStdString()};
            const auto views = ro->personalViews(inst->listener, subj, {});
            return views && !views->empty()
                && views->front().active.state == domain::PersonalState::Set
                && views->front().active.score == std::optional<unsigned>(80);
        }, 10000));
        QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_rating_intent"), 0);
        QCOMPARE(sha256File(looseFlac), originalHash);
        QCOMPARE(scanPathWitness(QFile::encodeName(looseFlac).toStdString()), originalWitness);

        // 4. Record native Core listen in HistoryStore for the ad-hoc track.
        bool listenAccepted = false;
        fixture.core().recordSelectedListen(fixture.core().player()->currentTrack(),
            QDateTime::currentSecsSinceEpoch(), {}, [&] { listenAccepted = true; });
        QVERIFY(QTest::qWaitFor([&] { return listenAccepted; }, 10000));
        {
            const auto hist = domain::HistoryStore::open(pair);
            QVERIFY(hist.has_value());
            const auto listens = hist->recentNativeListens(10);
            QVERIFY(listens.has_value() && !listens->empty());
            bool foundListen = false;
            for (const auto &row : *listens) {
                const auto body = md::decodeRecord(row.listen.body);
                if (QString::fromStdString(std::string(md::textMember(body, "recording"))) == admittedRecordingId) {
                    foundListen = true;
                    break;
                }
            }
            QVERIFY(foundListen);
        }

        // Persist Core queue cleanly before restart.
        fixture.core().queueSession()->saveQueueState();
        bool flushed = false;
        fixture.core().queueSession()->flushCoreQueue([&](bool ok) { flushed = ok; });
        QVERIFY(QTest::qWaitFor([&] { return flushed; }, 10000));
        window.reset();
        QVERIFY(fixture.shutdown());
    }

    // Session 2: Restart verifies persisted Core queue restores both ad-hoc tracks + rating cleanly.
    {
        NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
        QVERIFY2(fixture.start({}, 10000, &gen), qPrintable(fixture.startupError()));
        QVERIFY(QTest::qWaitFor([&] { return fixture.core().player()->queue().size() == 2; }, 10000));
        const Track restored = fixture.core().player()->queue().front();
        QCOMPARE(restored.path, looseFlac);
        QVERIFY(!restored.missing);
        QVERIFY(restored.localFile && restored.localFile->adHoc);
        QCOMPARE(restored.localFile->id, admittedFileId);
        QVERIFY(restored.localCatalogue && restored.localCatalogue->recording == admittedRecordingId);
        QVERIFY(restored.hasUserRating);
        QCOMPARE(restored.effectiveRating0To100, 80);
        QCOMPARE(fixture.core().queueSession()->corePlaybackPath(restored), looseFlac);
        const Track restored2 = fixture.core().player()->queue().at(1);
        QCOMPARE(restored2.path, looseFlac2);
        QVERIFY(!restored2.missing);
        QVERIFY(restored2.localFile && restored2.localFile->adHoc && restored2.localFile->id == admittedFileId2);
        QVERIFY(fixture.shutdown());
    }

    // Session 3: Swap looseFlac on disk -> row 0 turns missing/unavailable while row 1 stays playable!
    {
        const QString swapped = looseFlac + u".swapped.flac"_s;
        QVERIFY(writeTestFlac(swapped, u"Different Audio"_s, u"Other"_s, u"Other"_s, 720, 0.4));
        QCOMPARE(::rename(QFile::encodeName(swapped).constData(), QFile::encodeName(looseFlac).constData()), 0);

        NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
        QVERIFY2(fixture.start({}, 10000, &gen), qPrintable(fixture.startupError()));
        QVERIFY(QTest::qWaitFor([&] { return fixture.core().player()->queue().size() == 2; }, 10000));
        const Track afterSwap = fixture.core().player()->queue().front();
        QVERIFY(afterSwap.missing);
        QVERIFY(fixture.core().queueSession()->corePlaybackPath(afterSwap).isEmpty());
        const Track untouched = fixture.core().player()->queue().at(1);
        QVERIFY(!untouched.missing);
        QCOMPARE(fixture.core().queueSession()->corePlaybackPath(untouched), looseFlac2);
        QVERIFY(fixture.shutdown());
    }
}

void TestCoreAdHocFiles::ipcPlayFileAndEnqueueUnmanagedAndMixed()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString managedRoot = temp.filePath(u"managed"_s);
    const QString unmanagedDir = temp.filePath(u"unmanaged"_s);
    const QString managedFlac = managedRoot + u"/managed.flac"_s;
    const QString adHoc1 = unmanagedDir + u"/adhoc1.flac"_s;
    const QString adHoc2 = unmanagedDir + u"/adhoc2.flac"_s;
    const QString nonAudio = unmanagedDir + u"/notes.txt"_s;
    const QString symlinkFlac = unmanagedDir + u"/sym.flac"_s;

    QVERIFY(writeTestFlac(managedFlac, u"Managed One"_s, u"Artist M"_s, u"Album M"_s, 440, 0.25));
    QVERIFY(writeTestFlac(adHoc1, u"AdHoc One"_s, u"Artist A1"_s, u"Album A1"_s, 520, 0.25));
    QVERIFY(writeTestFlac(adHoc2, u"AdHoc Two"_s, u"Artist A2"_s, u"Album A2"_s, 600, 0.25));
    {
        QFile f(nonAudio);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("plain text");
    }
    QCOMPARE(::symlink(QFile::encodeName(adHoc1).constData(), QFile::encodeName(symlinkFlac).constData()), 0);

    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &gen = setup->generation;
    const auto &pair = setup->path;
    const QString &coreFile = setup->coreFile;

    {
        bool ready = false, ok = false;
        domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000) && ok);
        QVERIFY(scanManagedFile(owner, managedRoot, managedFlac));
        bool stopped = false;
        owner.close([&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 10000));
    }

    NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
    QVERIFY2(fixture.start([&](AppCore &core) {
        ScanRoot root;
        root.path = managedRoot;
        root.libraryEnabled = true;
        QVERIFY(core.database()->saveScanRoot(root));
    }, 10000, &gen), qPrintable(fixture.startupError()));

    const QString sock = fixture.core().ipc()->serverPath();
    QVERIFY(!sock.isEmpty());

    // 1. IPC play-file on unmanaged FLAC succeeds via deferred reply with real Core IDs.
    const QJsonObject playResp = sendIpc(sock, {
        {u"command"_s, u"play-file"_s},
        {u"args"_s, QJsonObject{{u"path"_s, adHoc1}}}
    });
    QVERIFY2(!playResp.contains(u"error"_s) && !playResp.contains(u"transport_error"_s),
             qPrintable(QJsonDocument(playResp).toJson(QJsonDocument::Compact)));
    QCOMPARE(fixture.core().player()->queue().size(), 1);
    const Track playing = fixture.core().player()->currentTrack();
    QCOMPARE(playing.path, adHoc1);
    QVERIFY(playing.localFile && playing.localFile->adHoc && playing.localFile->id.startsWith(u"file_"_s));
    QVERIFY(playing.localCatalogue && playing.localCatalogue->recording.startsWith(u"recording_"_s));
    QVERIFY(!playing.queueOccurrenceId.isEmpty());

    // 2. IPC rate on currently playing ad-hoc track saves pure Core rating without ops_rating_intent.
    const QByteArray adHoc1Hash = sha256File(adHoc1);
    const QJsonObject rateResp = sendIpc(sock, {
        {u"command"_s, u"rate"_s},
        {u"args"_s, QJsonObject{{u"rating"_s, 90}}}
    });
    QVERIFY2(!rateResp.contains(u"error"_s) && rateResp.contains(u"ratingEdit"_s),
             qPrintable(QJsonDocument(rateResp).toJson(QJsonDocument::Compact)));
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_rating_intent"), 0);
    QCOMPARE(sha256File(adHoc1), adHoc1Hash);
    QCOMPARE(fixture.core().player()->currentTrack().effectiveRating0To100, 90);

    // 3. IPC enqueue with mixed [managed, unmanaged, nonexistent] preserves order and skips nonexistent.
    const QJsonObject enqueueResp = sendIpc(sock, {
        {u"command"_s, u"enqueue"_s},
        {u"args"_s, QJsonObject{{u"paths"_s, QJsonArray{managedFlac, adHoc2, unmanagedDir + u"/missing.flac"_s}}}}
    });
    QVERIFY2(!enqueueResp.contains(u"error"_s) && !enqueueResp.contains(u"transport_error"_s),
             qPrintable(QJsonDocument(enqueueResp).toJson(QJsonDocument::Compact)));
    QCOMPARE(enqueueResp.value(u"enqueued"_s).toInt(), 2);
    const auto queue = fixture.core().player()->queue();
    QCOMPARE(queue.size(), 3);
    QCOMPARE(queue[1].path, managedFlac);
    QVERIFY(queue[1].localFile && !queue[1].localFile->adHoc);
    QVERIFY(queue[1].localCatalogue && queue[1].localCatalogue->recording.startsWith(u"recording_"_s));
    QCOMPARE(queue[2].path, adHoc2);
    QVERIFY(queue[2].localFile && queue[2].localFile->adHoc);
    QVERIFY(queue[2].localCatalogue && queue[2].localCatalogue->recording.startsWith(u"recording_"_s));

    // 4. IPC play-file fails cleanly with plain-language errors on non-audio, symlink, and missing files.
    {
        const QJsonObject badNonAudio = sendIpc(sock, {
            {u"command"_s, u"play-file"_s},
            {u"args"_s, QJsonObject{{u"path"_s, nonAudio}}}
        });
        QVERIFY2(badNonAudio.contains(u"error"_s), qPrintable(QJsonDocument(badNonAudio).toJson(QJsonDocument::Compact)));
        QVERIFY2(badNonAudio.value(u"error"_s).toString().startsWith(u"Can't play track: "_s),
                 qPrintable(badNonAudio.value(u"error"_s).toString()));

        const QJsonObject badSymlink = sendIpc(sock, {
            {u"command"_s, u"play-file"_s},
            {u"args"_s, QJsonObject{{u"path"_s, symlinkFlac}}}
        });
        QCOMPARE(badSymlink.value(u"error"_s).toString(),
                 u"Can't play track: symbolic links aren't supported."_s);

        const QJsonObject badMissing = sendIpc(sock, {
            {u"command"_s, u"play-file"_s},
            {u"args"_s, QJsonObject{{u"path"_s, unmanagedDir + u"/does-not-exist.flac"_s}}}
        });
        QCOMPARE(badMissing.value(u"error"_s).toString(),
                 u"Can't play track: file not found on disk (moved or deleted)."_s);
    }
    QCOMPARE(fixture.core().player()->queue().size(), 3);

    // 5. After updateLibraryRoots (beginLibraryRootsUpdate -> LibraryWriter -> endLibraryRootsUpdate)
    //    disables the managed library root, subsequent ad-hoc admissions must still succeed (not
    //    stay permanently cancelled) and a file under the disabled root must admit as ad-hoc and
    //    remain playable through QueueSession.
    {
        QVector<ScanRoot> existingRoots;
        {
            bool seeded = false;
            fixture.writer()->write(nullptr, 1, LibraryWriter::Store::Library,
                [&](LibraryWriter::Stores &stores, QString &error) {
                    existingRoots = stores.library.scanRoots();
                    if (existingRoots.isEmpty()) {
                        ScanRoot root;
                        root.path = managedRoot;
                        root.libraryEnabled = true;
                        if (!stores.library.saveScanRoot(root)) {
                            error = stores.library.lastError();
                            return false;
                        }
                        existingRoots = stores.library.scanRoots();
                    }
                    return !existingRoots.isEmpty();
                },
                [&](Async::Result<bool> res) {
                    QVERIFY2(res.ok() && *res.value, qPrintable(res.error.message));
                    seeded = true;
                });
            QTRY_VERIFY_WITH_TIMEOUT(seeded, 10000);
        }
        QVector<ScanRoot> disabledRoots = existingRoots;
        for (auto &sr : disabledRoots) sr.libraryEnabled = false;
        bool rootsUpdated = false;
        QObject ctx;
        fixture.client()->updateLibraryRoots(*fixture.writer(), existingRoots, disabledRoots,
            /*fenceCore=*/true, &ctx,
            [&](Async::Result<bool> res) {
                QVERIFY2(res.ok() && *res.value, qPrintable(res.error.message));
                rootsUpdated = true;
            });
        QTRY_VERIFY_WITH_TIMEOUT(rootsUpdated, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!fixture.core().libraryRootsUpdateActive(), 10000);

        const QJsonObject disabledRootPlay = sendIpc(sock, {
            {u"command"_s, u"play-file"_s},
            {u"args"_s, QJsonObject{{u"path"_s, managedFlac}}}
        });
        QVERIFY2(!disabledRootPlay.contains(u"error"_s) && !disabledRootPlay.contains(u"transport_error"_s),
                 qPrintable(QJsonDocument(disabledRootPlay).toJson(QJsonDocument::Compact)));
        const Track disabledPlaying = fixture.core().player()->currentTrack();
        QCOMPARE(disabledPlaying.path, managedFlac);
        QVERIFY(disabledPlaying.localFile && disabledPlaying.localFile->adHoc);
        QCOMPARE(fixture.core().queueSession()->corePlaybackPath(disabledPlaying), managedFlac);
    }
}

void TestCoreAdHocFiles::coreModeRejectsRawLocalTracksInPlayerCore()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString rawPath = temp.filePath(u"raw.flac"_s);
    QVERIFY(writeTestFlac(rawPath, u"Raw"_s, u"Raw"_s, u"Raw"_s, 440, 0.2));

    Track raw;
    raw.path = rawPath;
    raw.title = u"Raw"_s;

    // 1. Core mode blocks every PlayerCore mutation for raw unadmitted local tracks.
    {
        const auto setup = initSelectedProfile(rootDir);
        QVERIFY(setup.has_value());
        const auto &gen = setup->generation;

        NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
        QVERIFY2(fixture.start({}, 10000, &gen), qPrintable(fixture.startupError()));
        auto *player = fixture.core().player();

        player->appendAndPlay(raw);
        player->appendTracks({raw});
        player->playTracksNext({raw});
        player->injectTracks({raw});
        player->resetQueue({raw}, 0);
        player->presentTrack(raw);
        QVERIFY(player->queue().isEmpty());
        QVERIFY(player->currentTrack().path.isEmpty());

        // Extension tracks remain accepted.
        Track ext;
        ext.path = u"muzaiten-ext:qobuz/track-12345"_s;
        ext.title = u"Streamed"_s;
        player->appendTracks({ext});
        QCOMPARE(player->queue().size(), 1);
        QCOMPARE(player->queue().front().path, ext.path);
        QVERIFY(fixture.shutdown());
    }

    // 2. Legacy (non-Core) mode behavior remains unchanged: raw local tracks are accepted.
    {
        QTemporaryDir legacyTemp;
        QVERIFY(legacyTemp.isValid());
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(legacyTemp.filePath(u"legacy"_s)));
        qunsetenv("MUZAITEN_STORE_GENERATION");

        RuntimeFixture legacyFixture;
        QVERIFY2(legacyFixture.start(), qPrintable(legacyFixture.startupError()));
        legacyFixture.core().player()->appendTracks({raw});
        QCOMPARE(legacyFixture.core().player()->queue().size(), 1);
        QCOMPARE(legacyFixture.core().player()->queue().front().path, rawPath);
        QVERIFY(legacyFixture.shutdown());
    }
}

void TestCoreAdHocFiles::adHocRetagContinuityAndManagedPromotion()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString looseDir = temp.filePath(u"loose"_s);
    const QString flac = looseDir + u"/song.flac"_s;
    QVERIFY(writeTestFlac(flac, u"Original Title"_s, u"Indie Band"_s, u"Rough Mix"_s, 523, 0.4));

    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &pair = setup->path;
    const QString &coreFile = setup->coreFile;

    bool ready = false;
    domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
        ready = res.has_value();
    });
    QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000));
    const QScopeGuard closeOwner([&] {
        bool stopped = false;
        owner.close([&] { stopped = true; });
        (void)QTest::qWaitFor([&] { return stopped; }, 10000);
    });

    // 1. Admit ad-hoc FLAC -> persists exact content proof in ops_adhoc_content.
    const auto cmd1 = prepareAdHocCommand(flac);
    const auto res1 = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), cmd1, {}});
    QVERIFY(res1 && res1->has_value() && (*res1)->adHocFile.has_value());
    const auto adm1 = *(*res1)->adHocFile;
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_content WHERE audio_basis='flac-streaminfo-md5'"), 1);

    // Rate the ad-hoc recording 85/100 and record a listen.
    const auto install = domain::CoreStore::open(pair.corePath())->installation();
    QVERIFY(install.has_value());
    {
        domain::EditAnnotation edit{install->listener, adm1.recording, QDateTime::currentMSecsSinceEpoch(), domain::RatingEdit{85u}};
        const auto rated = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
            md::TypeId::mint("edit").format(), std::move(edit), std::nullopt});
        QVERIFY(rated && rated->has_value());
    }

    // 2. Retag the ad-hoc FLAC in place (changing TITLE & ALBUM -> whole-file SHA-256 changes, FLAC STREAMINFO MD5 stays identical).
    {
        TagLib::FileRef ref(QFile::encodeName(flac).constData(), false);
        QVERIFY(!ref.isNull() && ref.file());
        auto props = ref.file()->properties();
        props.replace("TITLE", TagLib::String("Retagged Title"));
        props.replace("ALBUM", TagLib::String("Final Master"));
        QVERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
    }
    const auto cmd2 = prepareAdHocCommand(flac);
    const auto res2 = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), cmd2, {}});
    QVERIFY(res2 && res2->has_value() && (*res2)->adHocFile.has_value());
    const auto adm2 = *(*res2)->adHocFile;
    QVERIFY(adm2.recording != adm1.recording);
    QCOMPARE(adm2.canonicalRecording, std::min(adm1.recording, adm2.recording));
    {
        const auto ro = domain::CoreStore::open(pair.corePath());
        QVERIFY(ro.has_value());
        const auto group = ro->canonical(domain::AliasRelation::SameAs, adm2.recording);
        QVERIFY(group && group->members.size() == 2);
        const std::array<std::string, 1> subjects{adm2.recording};
        const auto views = ro->personalViews(install->listener, subjects);
        QVERIFY(views && !views->empty() && views->front().active.score == 85);
    }

    // 3. Promote the ad-hoc folder by scanning it as a managed root -> org.muzaiten.adhoc-promotion/1 transfers rating 85!
    QVERIFY(scanManagedFile(owner, looseDir, flac));
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_file"), 0);
    QCOMPARE(countSqliteRows(coreFile, "SELECT count(*) FROM ops_adhoc_content"), 0);
    const auto afterCmd = prepareAdHocCommand(flac);
    const auto afterRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), afterCmd, {}});
    QVERIFY(afterRes && afterRes->has_value() && (*afterRes)->adHocFile.has_value());
    const auto managedAdm = *(*afterRes)->adHocFile;
    QVERIFY(managedAdm.managed);
    {
        const auto ro = domain::CoreStore::open(pair.corePath());
        QVERIFY(ro.has_value());
        const auto group = ro->canonical(domain::AliasRelation::SameAs, managedAdm.recording);
        QVERIFY(group && group->members.size() == 3);
        const std::array<std::string, 1> subjects{managedAdm.recording};
        const auto views = ro->personalViews(install->listener, subjects);
        QVERIFY(views && !views->empty() && views->front().active.score == 85);
    }
}

void TestCoreAdHocFiles::umberQueueVerbsAdmitUnmanagedLocalFiles()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString managedRoot = temp.filePath(u"managed"_s);
    const QString unmanagedDir = temp.filePath(u"unmanaged"_s);
    const QString managedFlac = managedRoot + u"/managed.flac"_s;
    const QString adHoc1 = unmanagedDir + u"/adhoc1.flac"_s;
    const QString adHoc2 = unmanagedDir + u"/adhoc2.flac"_s;
    const QString adHoc3 = unmanagedDir + u"/adhoc3.flac"_s;
    const QString nonAudio = unmanagedDir + u"/notes.txt"_s;

    QVERIFY(writeTestFlac(managedFlac, u"Managed Song"_s, u"Artist M"_s, u"Album M"_s, 440, 0.25));
    QVERIFY(writeTestFlac(adHoc1, u"AdHoc One"_s, u"Artist A1"_s, u"Album A1"_s, 520, 0.25));
    QVERIFY(writeTestFlac(adHoc2, u"AdHoc Two"_s, u"Artist A2"_s, u"Album A2"_s, 600, 0.25));
    QVERIFY(writeTestFlac(adHoc3, u"AdHoc Three"_s, u"Artist A3"_s, u"Album A3"_s, 680, 0.25));
    {
        QFile f(nonAudio);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("not audio");
    }

    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &gen = setup->generation;
    const auto &pair = setup->path;

    {
        bool ready = false, ok = false;
        domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000) && ok);
        QVERIFY(scanManagedFile(owner, managedRoot, managedFlac));
        bool stopped = false;
        owner.close([&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 10000));
    }

    NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
    QVERIFY2(fixture.start([&](AppCore &core) {
        ScanRoot root;
        root.path = managedRoot;
        root.libraryEnabled = true;
        QVERIFY(core.database()->saveScanRoot(root));
    }, 10000, &gen), qPrintable(fixture.startupError()));

    const QString sock = fixture.core().ipc()->serverPath();
    QVERIFY(!sock.isEmpty());

    // 1. queue-append with managed + unmanaged local paths + extension URI admits unmanaged cleanly.
    const QString extUri = u"muzaiten-ext:example.ytm/vid-append-1"_s;
    const QJsonObject appendResp = sendIpc(sock, {
        {u"command"_s, u"queue-append"_s},
        {u"args"_s, QJsonObject{{u"paths"_s, QJsonArray{managedFlac, adHoc1, extUri}}}}
    });
    QVERIFY2(appendResp.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(appendResp).toJson(QJsonDocument::Compact)));
    QCOMPARE(appendResp.value(u"added"_s).toInt(), 3);
    QCOMPARE(appendResp.value(u"occurrence_ids"_s).toArray().size(), 3);
    QCOMPARE(fixture.core().player()->queue().size(), 3);
    QCOMPARE(fixture.core().player()->queue().at(0).path, managedFlac);
    QVERIFY(fixture.core().player()->queue().at(0).localFile && !fixture.core().player()->queue().at(0).localFile->adHoc);
    QCOMPARE(fixture.core().player()->queue().at(1).path, adHoc1);
    QVERIFY(fixture.core().player()->queue().at(1).localFile && fixture.core().player()->queue().at(1).localFile->adHoc);
    QVERIFY(fixture.core().player()->queue().at(1).localCatalogue && fixture.core().player()->queue().at(1).localCatalogue->recording.startsWith(u"recording_"_s));
    QCOMPARE(fixture.core().player()->queue().at(2).path, extUri);

    // Start row 0 so queue-play-next inserts right after row 0.
    const QJsonObject jumpResp = sendIpc(sock, {
        {u"command"_s, u"queue-jump"_s},
        {u"args"_s, QJsonObject{{u"index"_s, 0}}}
    });
    QVERIFY2(jumpResp.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(jumpResp).toJson(QJsonDocument::Compact)));

    // 2. queue-play-next with unmanaged local file (paths array) admits it instead of silently dropping it.
    const QJsonObject playNextResp = sendIpc(sock, {
        {u"command"_s, u"queue-play-next"_s},
        {u"args"_s, QJsonObject{{u"paths"_s, QJsonArray{adHoc2}}}}
    });
    QVERIFY2(playNextResp.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(playNextResp).toJson(QJsonDocument::Compact)));
    QCOMPARE(playNextResp.value(u"added"_s).toInt(), 1);
    QCOMPARE(playNextResp.value(u"occurrence_ids"_s).toArray().size(), 1);
    QCOMPARE(fixture.core().player()->queue().size(), 4);
    QCOMPARE(fixture.core().player()->queue().at(1).path, adHoc2);
    QVERIFY(fixture.core().player()->queue().at(1).localFile && fixture.core().player()->queue().at(1).localFile->adHoc);
    QVERIFY(fixture.core().player()->queue().at(1).localCatalogue && fixture.core().player()->queue().at(1).localCatalogue->recording.startsWith(u"recording_"_s));

    // 3. queue-insert with unmanaged local file (tracks array) and after_occurrence anchor admits cleanly.
    const QString anchorOcc = fixture.core().player()->queue().at(1).queueOccurrenceId;
    const auto revBeforeInsert = static_cast<qint64>(fixture.core().player()->queueRevision());
    const QJsonObject insertResp = sendIpc(sock, {
        {u"command"_s, u"queue-insert"_s},
        {u"args"_s, QJsonObject{
            {u"tracks"_s, QJsonArray{QJsonObject{{u"path"_s, adHoc3}, {u"title"_s, u"Custom AdHoc Three"_s}}}},
            {u"after_occurrence"_s, anchorOcc},
            {u"expected_queue_revision"_s, revBeforeInsert},
        }}
    });
    QVERIFY2(insertResp.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(insertResp).toJson(QJsonDocument::Compact)));
    QCOMPARE(insertResp.value(u"added"_s).toInt(), 1);
    QCOMPARE(insertResp.value(u"occurrence_ids"_s).toArray().size(), 1);
    QCOMPARE(fixture.core().player()->queue().size(), 5);
    QCOMPARE(fixture.core().player()->queue().at(2).path, adHoc3);
    QCOMPARE(fixture.core().player()->queue().at(2).title, u"Custom AdHoc Three"_s);
    QVERIFY(fixture.core().player()->queue().at(2).localFile && fixture.core().player()->queue().at(2).localFile->adHoc);

    // 4. Unreadable/nonexistent/non-audio paths return clean errors and never mutate queue or misreport added.
    const int sizeBeforeErrors = static_cast<int>(fixture.core().player()->queue().size());
    const auto revBeforeErrors = fixture.core().player()->queueRevision();
    for (const QString &verb : {u"queue-append"_s, u"queue-insert"_s, u"queue-play-next"_s}) {
        const QJsonObject missingResp = sendIpc(sock, {
            {u"command"_s, verb},
            {u"args"_s, QJsonObject{{u"paths"_s, QJsonArray{unmanagedDir + u"/does-not-exist.flac"_s}}}}
        });
        QVERIFY2(!missingResp.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(missingResp).toJson(QJsonDocument::Compact)));
        QVERIFY(!missingResp.value(u"error"_s).toString().isEmpty());

        const QJsonObject nonAudioResp = sendIpc(sock, {
            {u"command"_s, verb},
            {u"args"_s, QJsonObject{{u"paths"_s, QJsonArray{nonAudio}}}}
        });
        QVERIFY2(!nonAudioResp.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(nonAudioResp).toJson(QJsonDocument::Compact)));
        QVERIFY(!nonAudioResp.value(u"error"_s).toString().isEmpty());
    }
    QCOMPARE(fixture.core().player()->queue().size(), sizeBeforeErrors);
    QCOMPARE(fixture.core().player()->queueRevision(), revBeforeErrors);

    QVERIFY(fixture.shutdown());
}

void TestCoreAdHocFiles::mixedQueueRatingsPreferencesAndRestartDurability()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const QString managedRoot = temp.filePath(u"managed"_s);
    const QString unmanagedDir = temp.filePath(u"unmanaged"_s);
    const QString managedFlac = managedRoot + u"/managed.flac"_s;
    const QString adHocFlac = unmanagedDir + u"/adhoc.flac"_s;

    QVERIFY(writeTestFlac(managedFlac, u"Managed Mixed"_s, u"Artist M"_s, u"Album M"_s, 440, 0.25));
    QVERIFY(writeTestFlac(adHocFlac, u"AdHoc Mixed"_s, u"Artist A"_s, u"Album A"_s, 540, 0.25));

    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &gen = setup->generation;
    const auto &pair = setup->path;

    const QString extId = u"example.ytm"_s;
    const QString extItemKey = u"vid-mixed-1"_s;
    const QString extUri = MediaRef{extId, extItemKey}.toUri();
    const QString extTitleWithUrl = u"Live Session https://example.invalid/watch?v=mixed1"_s;
    const QString extArtistWithUrl = u"Band https://example.invalid/artist"_s;
    const QString extAlbumWithUrl = u"Album https://example.invalid/album"_s;

    QString extRecordingId;
    QString extListingId;

    {
        bool ready = false, ok = false;
        domain::DomainCoordinator owner(pair, domain::DomainOpen::ExistingPair, [&](domain::CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000) && ok);
        QVERIFY(scanManagedFile(owner, managedRoot, managedFlac));

        // Admit a public listing + recording + listing-of link in Core for the extension track.
        const auto ro = domain::CoreStore::open(pair.corePath());
        QVERIFY(ro.has_value());
        const auto inst = ro->installation();
        QVERIFY(inst.has_value());

        const std::string recId = md::TypeId::mint("recording").format();
        const std::string lstId = md::TypeId::mint("listing").format();
        const std::string linkId = md::TypeId::mint("link").format();
        const std::string evId = md::TypeId::mint("evidence").format();
        extRecordingId = QString::fromStdString(recId);
        extListingId = QString::fromStdString(lstId);

        const auto nowMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
        auto recBody = md::object();
        md::setMember(recBody, "id", md::stringValue(recId));

        auto lstBody = md::object();
        md::setMember(lstBody, "id", md::stringValue(lstId));
        md::setMember(lstBody, "scope", md::stringValue("public"));
        md::setMember(lstBody, "service", md::stringValue("youtube-music"));
        md::setMember(lstBody, "key", md::stringValue(extItemKey.toStdString()));

        auto evBody = md::object();
        md::setMember(evBody, "id", md::stringValue(evId));
        md::setMember(evBody, "subject", md::stringValue(recId));
        md::setMember(evBody, "method", md::stringValue("observed"));
        md::setMember(evBody, "origin", md::stringValue(inst->writerOrigin));
        md::setMember(evBody, "kind", md::stringValue("catalogue-metadata/1"));
        md::setMember(evBody, "at", md::Value{nowMs});
        auto evFields = md::object();
        md::setMember(evFields, "title", md::stringValue(extTitleWithUrl.toStdString()));
        auto evVal = md::object();
        md::setMember(evVal, "service", md::stringValue("youtube-music"));
        md::setMember(evVal, "key", md::stringValue(extItemKey.toStdString()));
        md::setMember(evVal, "fields", std::move(evFields));
        md::setMember(evBody, "value", std::move(evVal));
        auto evAttr = md::object();
        md::setMember(evAttr, "scope", md::stringValue("public"));
        md::setMember(evAttr, "key", md::stringValue("youtube-music/video:" + extItemKey.toStdString()));
        md::setMember(evAttr, "ref", md::stringValue(lstId));
        md::setMember(evBody, "attribution", std::move(evAttr));

        auto linkBody = md::object();
        md::setMember(linkBody, "id", md::stringValue(linkId));
        md::setMember(linkBody, "origin", md::stringValue(inst->writerOrigin));
        md::setMember(linkBody, "from", md::stringValue(lstId));
        md::setMember(linkBody, "relation", md::stringValue("listing-of"));
        md::setMember(linkBody, "to", md::stringValue(recId));
        md::setMember(linkBody, "state", md::stringValue("accepted"));
        md::setMember(linkBody, "rule", md::stringValue("org.muzaiten.extension-observation/1"));
        md::setMember(linkBody, "at", md::Value{nowMs});
        md::setMember(linkBody, "supersedes", md::Value{md::Value::Array{}});
        md::Value::Array cites;
        cites.push_back(md::stringValue(evId));
        md::setMember(linkBody, "cites", md::Value{std::move(cites)});

        domain::AdmitCatalogue admit;
        admit.origin = inst->writerOrigin;
        admit.records.push_back({md::RecordKind::Recording, md::encodeRecord(recBody)});
        admit.records.push_back({md::RecordKind::Listing, md::encodeRecord(lstBody)});
        admit.records.push_back({md::RecordKind::Evidence, md::encodeRecord(evBody)});
        admit.records.push_back({md::RecordKind::Link, md::encodeRecord(linkBody)});

        const auto admRes = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
            md::TypeId::mint("edit").format(), std::move(admit), std::nullopt});
        QVERIFY2(admRes && admRes->has_value(),
                 admRes ? admRes->error().detail.c_str() : "timeout admitting extension listing");

        // Rate (85) and prefer ("like") the extension recording directly in Core.
        {
            domain::EditAnnotation rateEdit{inst->listener, recId, QDateTime::currentMSecsSinceEpoch(), domain::RatingEdit{85u}};
            const auto r = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
                md::TypeId::mint("edit").format(), std::move(rateEdit), std::nullopt});
            QVERIFY(r && r->has_value());
        }
        {
            domain::EditAnnotation prefEdit{inst->listener, recId, QDateTime::currentMSecsSinceEpoch(),
                                            domain::PreferenceEdit{domain::Preference::Like}};
            const auto p = waitCoreCommand<domain::CoreCommandOutcome>(owner, domain::CoreCommand{
                md::TypeId::mint("edit").format(), std::move(prefEdit), std::nullopt});
            QVERIFY(p && p->has_value());
        }

        bool stopped = false;
        owner.close([&] { stopped = true; });
        QVERIFY(QTest::qWaitFor([&] { return stopped; }, 10000));
    }

    auto makeReadyRouting = [&]() {
        ExtensionRouteEntry ytm;
        ytm.id = extId;
        ytm.name = u"Example YTM"_s;
        ytm.valid = true;
        ytm.enabled = true;
        ytm.declaresMediaResolve = true;
        ytm.grantedMediaResolve = true;
        ytm.services = {u"youtube-music"_s};
        return ServiceRoutingTable::build({ytm}, {}, ServiceRoutingTable::ConnectionStorage::Loaded, false);
    };

    QString extOccurrenceId;
    // Session 1: Build mixed queue [managed local, ad-hoc local, extension with URL in display metadata],
    // write live Core preferences via IPC `prefer`, verify immediate updates on queue + status + serializeTrack,
    // then shut down cleanly without calling saveQueueState() manually.
    {
        NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
        QVERIFY2(fixture.start([&](AppCore &core) {
            ScanRoot root;
            root.path = managedRoot;
            root.libraryEnabled = true;
            QVERIFY(core.database()->saveScanRoot(root));
        }, 10000, &gen), qPrintable(fixture.startupError()));

        const QString sock = fixture.core().ipc()->serverPath();
        QVERIFY(!sock.isEmpty());

        // Append managed + unmanaged local files via queue-append.
        const QJsonObject appLocal = sendIpc(sock, {
            {u"command"_s, u"queue-append"_s},
            {u"args"_s, QJsonObject{{u"paths"_s, QJsonArray{managedFlac, adHocFlac}}}}
        });
        QVERIFY2(appLocal.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(appLocal).toJson(QJsonDocument::Compact)));
        QCOMPARE(appLocal.value(u"added"_s).toInt(), 2);

        // Append extension track carrying URLs in display title/artist/album and listing_id (no recording in occurrence body yet,
        // so restart must resolve observation via serviceRoutingChanged when observationOwnersReady becomes true!).
        Track extTrack;
        extTrack.path = extUri;
        extTrack.title = extTitleWithUrl;
        extTrack.artistName = extArtistWithUrl;
        extTrack.albumTitle = extAlbumWithUrl;
        extTrack.extensionListingId = extListingId;
        extTrack.durationMs = 185000;
        fixture.core().player()->appendTracks({extTrack});
        QCOMPARE(fixture.core().player()->queue().size(), 3);
        extOccurrenceId = fixture.core().player()->queue().at(2).queueOccurrenceId;
        QVERIFY(!extOccurrenceId.isEmpty());

        // Jump to row 0 (managed local) and write Core like + rating via IPC.
        QVERIFY(sendIpc(sock, {{u"command"_s, u"queue-jump"_s}, {u"args"_s, QJsonObject{{u"index"_s, 0}}}}).value(u"ok"_s).toBool());
        const QJsonObject rateM = sendIpc(sock, {
            {u"command"_s, u"rate"_s},
            {u"args"_s, QJsonObject{{u"path"_s, managedFlac}, {u"rating"_s, 75}}}
        });
        QVERIFY2(rateM.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(rateM).toJson(QJsonDocument::Compact)));
        const QJsonObject likeM = sendIpc(sock, {
            {u"command"_s, u"prefer"_s},
            {u"args"_s, QJsonObject{{u"path"_s, managedFlac}, {u"preference"_s, u"like"_s}}}
        });
        QVERIFY2(likeM.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(likeM).toJson(QJsonDocument::Compact)));
        QCOMPARE(likeM.value(u"status"_s).toObject().value(u"track"_s).toObject().value(u"preference"_s).toString(), u"like"_s);

        // Verify clear works immediately on live track & ipcStatus, then set back to like.
        const QJsonObject clearM = sendIpc(sock, {
            {u"command"_s, u"prefer"_s},
            {u"args"_s, QJsonObject{{u"path"_s, managedFlac}, {u"preference"_s, u"clear"_s}}}
        });
        QVERIFY2(clearM.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(clearM).toJson(QJsonDocument::Compact)));
        QVERIFY(!clearM.value(u"status"_s).toObject().value(u"track"_s).toObject().contains(u"preference"_s));
        QVERIFY(sendIpc(sock, {
            {u"command"_s, u"prefer"_s},
            {u"args"_s, QJsonObject{{u"path"_s, managedFlac}, {u"preference"_s, u"like"_s}}}
        }).value(u"ok"_s).toBool());

        // Dislike + rate ad-hoc track (row 1).
        QVERIFY(sendIpc(sock, {
            {u"command"_s, u"rate"_s},
            {u"args"_s, QJsonObject{{u"path"_s, adHocFlac}, {u"rating"_s, 40}}}
        }).value(u"ok"_s).toBool());
        const QJsonObject dislikeA = sendIpc(sock, {
            {u"command"_s, u"prefer"_s},
            {u"args"_s, QJsonObject{{u"path"_s, adHocFlac}, {u"preference"_s, u"dislike"_s}}}
        });
        QVERIFY2(dislikeA.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(dislikeA).toJson(QJsonDocument::Compact)));

        // Verify queue slice and serializeTrack report preferences immediately.
        const QJsonObject sliceResp = sendIpc(sock, {
            {u"command"_s, u"queue-slice"_s},
            {u"args"_s, QJsonObject{{u"offset"_s, 0}, {u"limit"_s, 10}}}
        });
        QVERIFY(sliceResp.value(u"ok"_s).toBool());
        const QJsonArray rows = sliceResp.value(u"tracks"_s).toArray();
        QCOMPARE(rows.size(), 3);
        QCOMPARE(rows.at(0).toObject().value(u"preference"_s).toString(), u"like"_s);
        QCOMPARE(rows.at(1).toObject().value(u"preference"_s).toString(), u"dislike"_s);
        QCOMPARE(fixture.core().m_runtimeIpcV2->serializeTrack(fixture.core().player()->queue().at(0), 0)
                     .value(u"preference"_s).toString(), u"like"_s);
        QCOMPARE(fixture.core().m_runtimeIpcV2->serializeTrack(fixture.core().player()->queue().at(1), 1)
                     .value(u"preference"_s).toString(), u"dislike"_s);

        // Shut down cleanly (must flush both core.sqlite and state.sqlite without manual saveQueueState).
        QVERIFY(fixture.shutdown());
    }

    // Session 2: Fresh restart reproduces startup routing race (observationOwnersReady starts false during loadQueueState,
    // then becomes true via serviceRoutingChanged).
    {
        NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
        QVERIFY2(fixture.start([&](AppCore &core) {
            ScanRoot root;
            root.path = managedRoot;
            root.libraryEnabled = true;
            QVERIFY(core.database()->saveScanRoot(root));
        }, 10000, &gen), qPrintable(fixture.startupError()));

        auto &core = fixture.core();
        auto *player = core.player();
        QTRY_COMPARE_WITH_TIMEOUT(player->queue().size(), 3, 10000);

        // 1. All 3 tracks survived in exact order with playable local bindings and URL display text intact!
        QCOMPARE(player->queue().at(0).path, managedFlac);
        QVERIFY(!player->queue().at(0).missing);
        QVERIFY(player->queue().at(0).localFile && !player->queue().at(0).localFile->adHoc);
        QCOMPARE(core.queueSession()->corePlaybackPath(player->queue().at(0)), managedFlac);

        QCOMPARE(player->queue().at(1).path, adHocFlac);
        QVERIFY(!player->queue().at(1).missing);
        QVERIFY(player->queue().at(1).localFile && player->queue().at(1).localFile->adHoc);
        QCOMPARE(core.queueSession()->corePlaybackPath(player->queue().at(1)), adHocFlac);

        QCOMPARE(player->queue().at(2).path, extUri);
        QCOMPARE(player->queue().at(2).title, extTitleWithUrl);
        QCOMPARE(player->queue().at(2).artistName, extArtistWithUrl);
        QCOMPARE(player->queue().at(2).albumTitle, extAlbumWithUrl);
        QCOMPARE(player->queue().at(2).queueOccurrenceId, extOccurrenceId);
        QCOMPARE(player->queue().at(2).extensionListingId, extListingId);

        // 2. Local tracks and extension track have their Core ratings & like/dislike preferences restored across restart.
        QCOMPARE(player->queue().at(0).effectiveRating0To100, 75);
        QVERIFY(player->queue().at(0).hasCorePreference);
        QCOMPARE(player->queue().at(0).corePreference, u"like"_s);
        QCOMPARE(player->queue().at(1).effectiveRating0To100, 40);
        QVERIFY(player->queue().at(1).hasCorePreference);
        QCOMPARE(player->queue().at(1).corePreference, u"dislike"_s);
        QCOMPARE(player->queue().at(2).effectiveRating0To100, 85);
        QVERIFY(player->queue().at(2).hasCorePreference);
        QCOMPARE(player->queue().at(2).corePreference, u"like"_s);

        const QString sock = core.ipc()->serverPath();
        const QJsonObject initialSlice = sendIpc(sock, {
            {u"command"_s, u"queue-slice"_s},
            {u"args"_s, QJsonObject{{u"offset"_s, 0}, {u"limit"_s, 10}}}
        });
        QVERIFY(initialSlice.value(u"ok"_s).toBool());
        const QJsonArray initialRows = initialSlice.value(u"tracks"_s).toArray();
        QCOMPARE(initialRows.at(0).toObject().value(u"preference"_s).toString(), u"like"_s);
        QCOMPARE(initialRows.at(1).toObject().value(u"preference"_s).toString(), u"dislike"_s);
        QCOMPARE(initialRows.at(2).toObject().value(u"preference"_s).toString(), u"like"_s);
        QCOMPARE(core.ipcStatus().value(u"track"_s).toObject().value(u"preference"_s).toString(), u"like"_s);

        // 3. Reproduce the startup routing race: run loadQueueState() while observationOwnersReady() is false
        //    (ExtensionHost still loading connections/fingerprints), then fire serviceRoutingChanged with
        //    observationOwnersReady() == true and verify live queue + currentTrack re-hydrate cleanly.
        const auto loadingRouting = ServiceRoutingTable::build(
            {}, {}, ServiceRoutingTable::ConnectionStorage::Loading, true);
        QVERIFY(!loadingRouting->observationOwnersReady());
        auto *session = core.queueSession();
        session->setServiceRoutingProvider([loadingRouting] { return loadingRouting; });
        session->setExtensionTrackHydrator(
            [&core, loadingRouting](QVector<Track> &tracks) {
                core.hydrateExtensionTracks(tracks, false, true, loadingRouting);
            },
            [&core]() { core.scheduleExtensionQueueBackfill(); });
        session->m_restored = false;
        QVERIFY(session->loadQueueState());

        // Simulate restored current extension row while observationOwnersReady() is still false.
        player->m_queueIndex = 2;
        player->m_playNextInsertIndex = 3;
        player->m_currentTrack = player->queue().at(2);
        QCOMPARE(player->currentTrack().queueOccurrenceId, extOccurrenceId);
        QVERIFY(!player->queue().at(2).localCatalogue.has_value());
        QCOMPARE(player->queue().at(2).effectiveRating0To100, Rating::unset);
        QVERIFY(!player->queue().at(2).hasCorePreference);

        // Restore providers and emit serviceRoutingChanged with observationOwnersReady() == true!
        const auto readyRouting = makeReadyRouting();
        QVERIFY(readyRouting->observationOwnersReady());
        session->setServiceRoutingProvider([&core] { return core.serviceRouting(); });
        session->setExtensionTrackHydrator(
            [&core](QVector<Track> &tracks) { core.hydrateExtensionTracks(tracks); },
            [&core]() { core.scheduleExtensionQueueBackfill(); });
        emit core.extensionHost()->serviceRoutingChanged(readyRouting);

        // Live queue row 2 and currentTrack are re-hydrated without disturbing index or occurrence ID!
        QCOMPARE(player->queueIndex(), 2);
        QCOMPARE(player->playNextInsertIndex(), 3);
        QCOMPARE(player->queue().at(2).queueOccurrenceId, extOccurrenceId);
        QVERIFY(player->queue().at(2).localCatalogue.has_value());
        QCOMPARE(player->queue().at(2).localCatalogue->recording, extRecordingId);
        QVERIFY(player->queue().at(2).hasUserRating);
        QCOMPARE(player->queue().at(2).effectiveRating0To100, 85);
        QVERIFY(player->queue().at(2).hasCorePreference);
        QCOMPARE(player->queue().at(2).corePreference, u"like"_s);

        QCOMPARE(player->currentTrack().queueOccurrenceId, extOccurrenceId);
        QCOMPARE(player->currentTrack().effectiveRating0To100, 85);
        QCOMPARE(player->currentTrack().corePreference, u"like"_s);

        // Verify IPC queue slice, serializeTrack, and ipcStatus all expose the re-hydrated rating and preference!
        const QJsonObject afterSlice = sendIpc(sock, {
            {u"command"_s, u"queue-slice"_s},
            {u"args"_s, QJsonObject{{u"offset"_s, 0}, {u"limit"_s, 10}}}
        });
        QVERIFY(afterSlice.value(u"ok"_s).toBool());
        const QJsonObject extRowJson = afterSlice.value(u"tracks"_s).toArray().at(2).toObject();
        QCOMPARE(extRowJson.value(u"effective_rating"_s).toInt(), 85);
        QCOMPARE(extRowJson.value(u"preference"_s).toString(), u"like"_s);
        QCOMPARE(core.m_runtimeIpcV2->serializeTrack(player->queue().at(2), 2).value(u"preference"_s).toString(), u"like"_s);
        const QJsonObject statusTrack = core.ipcStatus().value(u"track"_s).toObject();
        QCOMPARE(statusTrack.value(u"effective_rating"_s).toInt(), 85);
        QCOMPARE(statusTrack.value(u"preference"_s).toString(), u"like"_s);

        QVERIFY(fixture.shutdown());
    }
}

void TestCoreAdHocFiles::queueStructureFingerprintDetectsLocalBindingAndPathChanges()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString rootDir = temp.filePath(u"profile"_s);
    const auto setup = initSelectedProfile(rootDir);
    QVERIFY(setup.has_value());
    const auto &gen = setup->generation;

    NavigationFixture fixture([] { return new RuntimeTest::InertPlayback; }, RuntimeHost::Mode::Inline);
    QVERIFY2(fixture.start({}, 10000, &gen), qPrintable(fixture.startupError()));

    auto *player = fixture.core().player();
    auto *session = fixture.core().queueSession();

    Track t;
    t.path = temp.filePath(u"a.flac"_s);
    t.title = u"Track A"_s;
    t.localFile = LocalFileIdentity{u"file_01aaaaaaaaaaaaaaaaaaaaaaaa"_s, 1, {}, true};
    t.localCatalogue = LocalCatalogueIdentity{};
    t.localCatalogue->recording = u"recording_01aaaaaaaaaaaaaaaaaaaaaaaa"_s;
    player->resetQueue({t}, 0);

    const QByteArray fpBase = session->currentQueueStructureFingerprint();
    QVERIFY(!fpBase.isEmpty());

    // Changing localFile->id changes the fingerprint.
    player->m_queue[0].localFile->id = u"file_01bbbbbbbbbbbbbbbbbbbbbbbb"_s;
    const QByteArray fpFileIdChanged = session->currentQueueStructureFingerprint();
    QVERIFY(fpFileIdChanged != fpBase);

    // Changing track.path changes the fingerprint.
    player->m_queue[0].path = temp.filePath(u"b.flac"_s);
    const QByteArray fpPathChanged = session->currentQueueStructureFingerprint();
    QVERIFY(fpPathChanged != fpFileIdChanged);
    QVERIFY(fpPathChanged != fpBase);

    QVERIFY(fixture.shutdown());
}

QTEST_MAIN(TestCoreAdHocFiles)
#include "test_core_adhoc_files.moc"
