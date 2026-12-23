#include "app/AppPaths.h"
#include "app/LegacySource.h"
#include "core/FileIdentity.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "core/Track.h"
#include "db/Database.h"
#include "TestSqlUtilQt.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/binding/FileContentProof.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"
#include "musicdata/Cbor.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "scanner/FileTagCapture.h"

#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <sqlite3.h>

#include <cstdint>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;
namespace binding = muzaiten::domain::binding;
namespace fs_id = muzaiten::fs_identity;
namespace md = muzaiten::musicdata;

namespace {

std::uint64_t shiftedAnonymousDev(std::uint64_t liveDev)
{
    const auto liveMinor = minor(static_cast<dev_t>(liveDev));
    const unsigned int nextMinor = (liveMinor == 42u) ? 47u : 42u;
    return static_cast<std::uint64_t>(makedev(0, nextMinor));
}

std::uint64_t shiftedAnonymousDevAlt(std::uint64_t liveDev)
{
    const auto liveMinor = minor(static_cast<dev_t>(liveDev));
    const unsigned int nextMinor = (liveMinor == 91u) ? 95u : 91u;
    return static_cast<std::uint64_t>(makedev(0, nextMinor));
}

bool writeToneWav(const QString &path, std::int16_t sampleValue = 1200)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    constexpr quint32 rate = 44100;
    constexpr quint32 frames = rate / 5;
    constexpr quint32 bytes = frames * 4;
    stream.writeRawData("RIFF", 4);
    stream << quint32{36 + bytes};
    stream.writeRawData("WAVEfmt ", 8);
    stream << quint32{16} << quint16{1} << quint16{2} << rate << quint32{rate * 4} << quint16{4} << quint16{16};
    stream.writeRawData("data", 4);
    stream << bytes;
    for (quint32 i = 0; i < frames; ++i) {
        const std::int16_t v = (i & 1u) ? sampleValue : static_cast<std::int16_t>(-sampleValue);
        stream << v << v;
    }
    file.flush();
    return stream.status() == QDataStream::Ok;
}

domain::FileTagCapture makeWavTagCapture(const QString &path, const QString &title, const ScanReadWitness &witness)
{
    MetadataBlob::FullMetadata metadata;
    metadata.tags.emplace("TITLE", std::vector<std::string>{title.toStdString()});
    metadata.tags.emplace("ARTIST", std::vector<std::string>{"Reboot Test Artist"});
    metadata.tags.emplace("ALBUM", std::vector<std::string>{"Reboot Test Album"});
    metadata.rawRatingFields = true;
    const auto encoded = MetadataBlob::encode(metadata);

    Track track;
    track.path = path.toStdString();
    track.codec = "PCM";
    track.fileSize = witness.signature.size;
    track.fileMtime = witness.signature.mtimeSeconds;
    track.durationMs = 200;
    track.bitrateKbps = 1411;
    track.sampleRateHz = 44100;
    track.channels = 2;
    track.bitDepth = 16;
    track.fullMetadataBlob = encoded.data;
    track.fullMetadataRawSize = encoded.rawSize;
    return muzaiten::scanner::fileTagCaptureFromTrack(track);
}

void execSqlite(const QString &dbPath, const char *sql)
{
    sqlite3 *raw = nullptr;
    QCOMPARE(sqlite3_open(QFile::encodeName(dbPath).constData(), &raw), SQLITE_OK);
    const auto closeDb = qScopeGuard([&] { if (raw) sqlite3_close(raw); });
    char *err = nullptr;
    const int rc = sqlite3_exec(raw, sql, nullptr, nullptr, &err);
    if (err) {
        const QString msg = QString::fromUtf8(err);
        sqlite3_free(err);
        QVERIFY2(rc == SQLITE_OK, qPrintable(msg));
    }
    QCOMPARE(rc, SQLITE_OK);
    (void)sqlite3_exec(raw, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
}

AppPaths::Profile makeIsolatedProfile(const QString &root)
{
    return AppPaths::Profile{
        root.toStdString(),
        QDir(root).filePath(u"data"_s).toStdString(),
        QDir(root).filePath(u"state"_s).toStdString(),
        QDir(root).filePath(u"cache"_s).toStdString(),
        QDir(root).filePath(u"config"_s).toStdString(),
    };
}

domain::CoreResult<domain::CoreCommandOutcome> submitCommand(
    domain::DomainCoordinator &owner, domain::CoreCommand command)
{
    QObject scope;
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = owner.submit(owner.aliveToken(), std::move(command), [&](auto res) { out = std::move(res); });
    if (!req) return std::unexpected(req.error());
    if (!QTest::qWaitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Busy, "Command timed out"});
    }
    return std::move(*out);
}

QString querySingleText(const QString &dbPath, const char *sql)
{
    sqlite3 *raw = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &raw, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
        return {};
    const auto closeDb = qScopeGuard([&] { if (raw) sqlite3_close(raw); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(raw, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
    const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) return {};
    const auto *txt = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    return txt ? QString::fromUtf8(txt) : QString();
}

} // namespace

class RebootFsIdentityTest final : public QObject {
    Q_OBJECT

private slots:
    void scanWitnessAndFileIdentityPrimitives();
    void coreInstallationHydrationAndRatingSurviveAnonymousDevShift();
    void featureStoreProvenanceSurvivesAnonymousDevShift();
    void checkpointStageOwnershipAndLegacyCutSurviveAnonymousDevShift();
    void desktopControlStaleLockRecoversWithAlivePidReuse();
};

void RebootFsIdentityTest::scanWitnessAndFileIdentityPrimitives()
{
    const auto anonA = static_cast<std::uint64_t>(makedev(0, 42));
    const auto anonB = static_cast<std::uint64_t>(makedev(0, 47));
    const auto blockA = static_cast<std::uint64_t>(makedev(8, 1));
    const auto blockB = static_cast<std::uint64_t>(makedev(8, 2));

    QVERIFY(!fs_id::isAnonymousDevice(0));
    QVERIFY(fs_id::isAnonymousDevice(anonA));
    QVERIFY(fs_id::isAnonymousDevice(anonB));
    QVERIFY(!fs_id::isAnonymousDevice(blockA));

    QVERIFY(fs_id::devicesMatchPersisted(anonA, anonA));
    QVERIFY(fs_id::devicesMatchPersisted(anonA, anonB));
    QVERIFY(fs_id::devicesMatchPersisted(blockA, blockA));
    QVERIFY(!fs_id::devicesMatchPersisted(blockA, blockB));
    QVERIFY(!fs_id::devicesMatchPersisted(anonA, blockA));
    QVERIFY(!fs_id::devicesMatchPersisted(blockA, anonA));
    QVERIFY(!fs_id::devicesMatchPersisted(0, anonA));
    QVERIFY(!fs_id::devicesMatchPersisted(anonA, 0));

    const ScanReadWitness base{{4096, 1700000100, 123456789}, anonA, 987654321ULL, 1700000200, 987654321};
    ScanReadWitness shiftedAnon = base;
    shiftedAnon.device = anonB;

    // Live TOCTOU equality must remain strict even for anonymous devices.
    QVERIFY(!(base == shiftedAnon));
    // Persisted matching accepts shifted anonymous minor when all other fields match.
    QVERIFY(scanWitnessMatchesPersisted(base, shiftedAnon));

    // Any change to inode, size, mtime, or ctime must reject persisted matching.
    {
        auto diffInode = shiftedAnon;
        diffInode.inode += 1;
        QVERIFY(!scanWitnessMatchesPersisted(base, diffInode));

        auto diffSize = shiftedAnon;
        diffSize.signature.size += 1;
        QVERIFY(!scanWitnessMatchesPersisted(base, diffSize));

        auto diffMtime = shiftedAnon;
        diffMtime.signature.mtimeSeconds += 1;
        QVERIFY(!scanWitnessMatchesPersisted(base, diffMtime));

        auto diffMtimeNs = shiftedAnon;
        diffMtimeNs.signature.mtimeNanoseconds = 123456788;
        QVERIFY(!scanWitnessMatchesPersisted(base, diffMtimeNs));

        auto diffCtime = shiftedAnon;
        diffCtime.ctimeSeconds += 1;
        QVERIFY(!scanWitnessMatchesPersisted(base, diffCtime));

        auto diffCtimeNs = shiftedAnon;
        diffCtimeNs.ctimeNanoseconds += 1;
        QVERIFY(!scanWitnessMatchesPersisted(base, diffCtimeNs));
    }

    // Non-anonymous st_dev shifts must always be rejected.
    ScanReadWitness blockWitnessA = base;
    blockWitnessA.device = blockA;
    ScanReadWitness blockWitnessB = base;
    blockWitnessB.device = blockB;
    QVERIFY(!scanWitnessMatchesPersisted(blockWitnessA, blockWitnessB));
    QVERIFY(!scanWitnessMatchesPersisted(blockWitnessA, shiftedAnon));

    // Stage device matching (with and without persisted fsid).
    const std::uint64_t fsid1 = 0xfa0f50a97c1d7debULL;
    const std::uint64_t fsid2 = 0x1122334455667788ULL;
    QVERIFY(fs_id::stageDeviceMatches(anonA, fsid1, anonB, fsid1));
    QVERIFY(!fs_id::stageDeviceMatches(anonA, fsid1, anonB, fsid2));
    QVERIFY(!fs_id::stageDeviceMatches(anonA, fsid1, anonB, 0));
    QVERIFY(fs_id::stageDeviceMatches(anonA, 0, anonB, fsid1));
    QVERIFY(!fs_id::stageDeviceMatches(blockA, 0, blockB, fsid1));
    QVERIFY(!fs_id::stageDeviceMatches(blockA, fsid1, blockB, fsid1));

    // Feature provenance version string matching.
    const std::string verAnonA = AnalysisSource::version(base);
    const std::string verAnonB = AnalysisSource::version(shiftedAnon);
    const std::string verBlockA = AnalysisSource::version(blockWitnessA);
    const std::string verBlockB = AnalysisSource::version(blockWitnessB);
    QVERIFY(AnalysisSource::versionMatchesPersisted(verAnonA, verAnonB));
    QVERIFY(!AnalysisSource::versionMatchesPersisted(verBlockA, verBlockB));
    QVERIFY(!AnalysisSource::versionMatchesPersisted(verAnonA, verBlockA));
    QVERIFY(!AnalysisSource::versionMatchesPersisted(verAnonA, "malformed"));
}

void RebootFsIdentityTest::coreInstallationHydrationAndRatingSurviveAnonymousDevShift()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    struct stat dirSt {};
    QCOMPARE(::lstat(QFile::encodeName(temp.path()).constData(), &dirSt), 0);
    if (!fs_id::isAnonymousDevice(static_cast<std::uint64_t>(dirSt.st_dev))) {
        QSKIP("Temp directory is not on an anonymous-device filesystem (major == 0)");
    }

    const QString profileRoot = temp.filePath(u"profile"_s);
    const QString musicRoot = temp.filePath(u"music"_s);
    const QString adHocDir = temp.filePath(u"adhoc"_s);
    QVERIFY(QDir().mkpath(profileRoot));
    QVERIFY(QDir().mkpath(musicRoot));
    QVERIFY(QDir().mkpath(adHocDir));
    QCOMPARE(::chmod(QFile::encodeName(profileRoot).constData(), 0700), 0);

    const QString managedFile = QDir(musicRoot).filePath(u"managed.wav"_s);
    const QString adHocFile = QDir(adHocDir).filePath(u"loose.wav"_s);
    QVERIFY(writeToneWav(managedFile, 1200));
    QVERIFY(writeToneWav(adHocFile, 2400));

    const auto managedWitness = scanPathWitness(QFile::encodeName(managedFile).toStdString());
    const auto adHocWitness = scanPathWitness(QFile::encodeName(adHocFile).toStdString());
    QVERIFY(managedWitness.has_value());
    QVERIFY(adHocWitness.has_value());

    const auto profile = makeIsolatedProfile(profileRoot);
    const auto gen = domain::GenerationId::mint();
    const auto historyPath = domain::HistoryPath::checked(profile, gen);
    QVERIFY(historyPath.has_value());

    const std::string musicRootNative = QFile::encodeName(musicRoot).toStdString();
    const std::string managedNative = QFile::encodeName(managedFile).toStdString();
    const std::string adHocNative = QFile::encodeName(adHocFile).toStdString();

    std::string managedFileId;
    std::int64_t managedVersion = 0;
    std::string adHocFileId;

    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](auto value) { ready = std::move(value); });
        QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }, 10000));
        QVERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail.c_str());
        const auto closeOwner = qScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)QTest::qWaitFor([&] { return stopped; }, 10000);
        });

        // Verify ops_binding_installation stores a reboot-stable fsid token on Btrfs/tmpfs.
        const QString coreDbPath = QString::fromStdString(profile.data) + u"/generations/"_s
            + QString::fromStdString(gen.text()) + u"/core.sqlite"_s;
        const QString storedInstallDev = querySingleText(coreDbPath, "SELECT device FROM ops_binding_installation WHERE singleton=1");
        QVERIFY2(storedInstallDev.startsWith(u"fsid:"_s), qPrintable(storedInstallDev));

        // 1. Register scan root and admit managed placement + capture + content proof.
        const auto scan = submitCommand(owner, {md::TypeId::mint("scan").format(),
            domain::BeginFileScan{musicRootNative}, {}});
        QVERIFY2(scan.has_value() && scan->fileScan.has_value(), scan ? "" : scan.error().detail.c_str());
        const auto token = *scan->fileScan;

        const auto placed = submitCommand(owner, {md::TypeId::mint("place").format(),
            domain::UpdateFilePlacements{token, {ScanFileChange{"managed.wav", std::nullopt, managedWitness->signature, false}}}, {}});
        QVERIFY2(placed.has_value() && placed->filePlacements.size() == 1, placed ? "" : placed.error().detail.c_str());
        const auto handle = placed->filePlacements.front();

        const auto rootId = binding::FileContentProof::observeRoot(musicRootNative);
        QVERIFY(rootId.has_value());
        domain::PendingFileRead pendingRead{
            {token, "managed.wav", handle, managedWitness->signature}, managedNative};
        domain::FileTagCapture tagCapture = makeWavTagCapture(managedFile, u"Managed Song"_s, *managedWitness);
        Track dummyTrack;
        dummyTrack.path = managedFile.toStdString();
        dummyTrack.durationMs = tagCapture.duration;
        dummyTrack.fileSize = tagCapture.size;
        dummyTrack.fileMtime = tagCapture.modified;
        std::atomic_uint64_t bytesRead{0};
        auto contentProof = binding::FileContentProof::read(pendingRead, *managedWitness, dummyTrack, bytesRead, {});
        QVERIFY(contentProof != nullptr);

        const auto captured = submitCommand(owner, {md::TypeId::mint("cap").format(),
            domain::CompleteFileCapture{pendingRead.target, *managedWitness, tagCapture, contentProof, rootId}, {}});
        QVERIFY2(captured.has_value(), captured ? "" : captured.error().detail.c_str());
        managedFileId = handle.file;
        managedVersion = handle.version + 1;

        const auto finished = submitCommand(owner, {md::TypeId::mint("fin").format(),
            domain::FinishFileScan{token, true, ScanRootAvailability::Available, {}}, {}});
        QVERIFY2(finished.has_value(), finished ? "" : finished.error().detail.c_str());

        // 2. Admit ad-hoc file outside managed root.
        const auto adHocTags = makeWavTagCapture(adHocFile, u"Loose AdHoc"_s, *adHocWitness);
        const auto admittedAdHoc = submitCommand(owner, {md::TypeId::mint("adhoc").format(),
            domain::AdmitAdHocLocalFile{adHocNative, *adHocWitness, adHocTags,
                std::vector<std::string>{musicRootNative}, std::nullopt}, {}});
        QVERIFY2(admittedAdHoc.has_value() && admittedAdHoc->adHocFile.has_value(),
            admittedAdHoc ? "" : admittedAdHoc.error().detail.c_str());
        adHocFileId = admittedAdHoc->adHocFile->file;
    }

    // Simulate a Btrfs reboot with legacy pre-upgrade decimal anonymous st_dev values.
    const QString coreDbPath = QString::fromStdString(profile.data) + u"/generations/"_s
        + QString::fromStdString(gen.text()) + u"/core.sqlite"_s;
    const std::uint64_t shiftedDev1 = shiftedAnonymousDev(managedWitness->device);
    const std::uint64_t shiftedDev2 = shiftedAnonymousDevAlt(managedWitness->device);
    const std::uint64_t nonAnonDev = static_cast<std::uint64_t>(makedev(8, 1));
    const auto liveRootId = binding::FileContentProof::observeRoot(musicRootNative);
    QVERIFY(liveRootId.has_value());

    const QString sqlShift = QStringLiteral(
        "UPDATE ops_binding_installation SET device='%1' WHERE singleton=1;"
        "UPDATE ops_binding_content SET file_device='%1', root_device='%1';"
        "INSERT OR REPLACE INTO ops_binding_root(root,epoch,device,inode,overflow) "
        "SELECT root,epoch,'%2','%3',0 FROM ops_file_root;"
        "UPDATE ops_adhoc_file SET file_device='%1';")
        .arg(qulonglong(shiftedDev1)).arg(qulonglong(shiftedDev2)).arg(qulonglong(liveRootId->inode));
    execSqlite(coreDbPath, sqlShift.toUtf8().constData());

    // Re-open CoreStore and DomainCoordinator and verify hydration, ad-hoc dedup, and rating edits survive.
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto value) { ready = std::move(value); });
        QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }, 10000));
        QVERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail.c_str());
        const auto closeOwner = qScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)QTest::qWaitFor([&] { return stopped; }, 10000);
        });

        auto core = domain::CoreStore::open(historyPath->corePath());
        QVERIFY2(core.has_value(), core ? "" : core.error().detail.c_str());

        // Managed local file hydration via visitLocalFile.
        bool hydratedManaged = false;
        const auto visitManaged = core->visitLocalFile(managedNative, {managedFileId, managedVersion},
            [&](const domain::LocalDirectoryFile &file) {
                hydratedManaged = (file.id == managedFileId && file.observed == *managedWitness);
            });
        QVERIFY(visitManaged.has_value());
        QVERIFY(hydratedManaged);

        // Ad-hoc local file hydration via visitLocalFile.
        bool hydratedAdHoc = false;
        const auto visitAdHoc = core->visitLocalFile(adHocNative, {adHocFileId, 1},
            [&](const domain::LocalDirectoryFile &file) {
                hydratedAdHoc = (file.id == adHocFileId && file.adHoc && file.observed == *adHocWitness);
            });
        QVERIFY(visitAdHoc.has_value());
        QVERIFY(hydratedAdHoc);

        // Ad-hoc admission deduplicates against both managed and ad-hoc rows across shifted anonymous dev.
        const auto dedupManaged = submitCommand(owner, {md::TypeId::mint("dedupm").format(),
            domain::AdmitAdHocLocalFile{managedNative, *managedWitness,
                makeWavTagCapture(managedFile, u"Managed Song"_s, *managedWitness),
                std::vector<std::string>{musicRootNative}, std::nullopt}, {}});
        QVERIFY2(dedupManaged.has_value() && dedupManaged->adHocFile.has_value(),
            dedupManaged ? "" : dedupManaged.error().detail.c_str());
        QVERIFY(dedupManaged->adHocFile->managed);
        QCOMPARE(QString::fromStdString(dedupManaged->adHocFile->file), QString::fromStdString(managedFileId));

        const auto dedupAdHoc = submitCommand(owner, {md::TypeId::mint("dedupa").format(),
            domain::AdmitAdHocLocalFile{adHocNative, *adHocWitness,
                makeWavTagCapture(adHocFile, u"Loose AdHoc"_s, *adHocWitness),
                std::vector<std::string>{musicRootNative}, std::nullopt}, {}});
        QVERIFY2(dedupAdHoc.has_value() && dedupAdHoc->adHocFile.has_value(),
            dedupAdHoc ? "" : dedupAdHoc.error().detail.c_str());
        QVERIFY(!dedupAdHoc->adHocFile->managed);
        QCOMPARE(QString::fromStdString(dedupAdHoc->adHocFile->file), QString::fromStdString(adHocFileId));

        // Local rating selection + EditLocalRating + readRatingIntents survive shifted anonymous dev.
        auto sel = core->ratingSelection(managedNative);
        QVERIFY(sel.has_value() && sel->has_value());
        auto chosen = **sel;
        chosen.selectedSource = *managedWitness;
        const auto editOutcome = submitCommand(owner, {md::TypeId::mint("edit").format(),
            domain::EditLocalRating{chosen, QDateTime::currentMSecsSinceEpoch(), domain::RatingEdit{80u}}, {}});
        QVERIFY2(editOutcome.has_value(), editOutcome ? "" : editOutcome.error().detail.c_str());

        auto freshCore = domain::CoreStore::open(historyPath->corePath());
        QVERIFY(freshCore.has_value());
        const auto pendingIntents = freshCore->ratingIntents({}, 0, 10);
        QVERIFY(pendingIntents.has_value());
        QCOMPARE(pendingIntents->size(), std::size_t{1});
        QCOMPARE(pendingIntents->front().target.state, domain::RatingIntentState::Pending);
    }

    // Tamper ops_binding_installation.device to a non-anonymous device -> must be refused.
    execSqlite(coreDbPath, QStringLiteral(
        "UPDATE ops_binding_installation SET device='%1' WHERE singleton=1;").arg(qulonglong(nonAnonDev)).toUtf8().constData());
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto value) { ready = std::move(value); });
        QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }, 10000));
        QVERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail.c_str());
        const auto closeOwner = qScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)QTest::qWaitFor([&] { return stopped; }, 10000);
        });
        auto core = domain::CoreStore::open(historyPath->corePath());
        QVERIFY2(core.has_value(), core ? "" : core.error().detail.c_str());
        const auto intents = core->ratingIntents({}, 0, 10);
        QVERIFY(intents.has_value());
        QVERIFY(intents->empty());
    }

    // Restore ops_binding_installation, tamper ops_binding_content.file_device to non-anonymous -> must reject hydration.
    execSqlite(coreDbPath, QStringLiteral(
        "UPDATE ops_binding_installation SET device='%1' WHERE singleton=1;"
        "UPDATE ops_binding_content SET file_device='%2';")
        .arg(qulonglong(shiftedDev1)).arg(qulonglong(nonAnonDev)).toUtf8().constData());
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto value) { ready = std::move(value); });
        QVERIFY(QTest::qWaitFor([&] { return ready.has_value(); }, 10000));
        QVERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail.c_str());
        const auto closeOwner = qScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)QTest::qWaitFor([&] { return stopped; }, 10000);
        });
        auto core = domain::CoreStore::open(historyPath->corePath());
        QVERIFY2(core.has_value(), core ? "" : core.error().detail.c_str());
        bool hydrated = false;
        QVERIFY(core->visitLocalFile(managedNative, {managedFileId, managedVersion},
            [&](const domain::LocalDirectoryFile &) { hydrated = true; }).has_value());
        QVERIFY(!hydrated);
    }
}

void RebootFsIdentityTest::featureStoreProvenanceSurvivesAnonymousDevShift()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    struct stat dirSt {};
    QCOMPARE(::lstat(QFile::encodeName(temp.path()).constData(), &dirSt), 0);
    if (!fs_id::isAnonymousDevice(static_cast<std::uint64_t>(dirSt.st_dev))) {
        QSKIP("Temp directory is not on an anonymous-device filesystem (major == 0)");
    }

    const QString fileA = temp.filePath(u"track-a.wav"_s);
    const QString fileB = temp.filePath(u"track-b.wav"_s);
    QVERIFY(writeToneWav(fileA, 1500));
    QVERIFY(writeToneWav(fileB, 3000));

    const std::string fileAStd = fileA.toStdString();
    const std::string fileBStd = fileB.toStdString();
    const auto liveA = AnalysisSource::observe(fileAStd);
    const auto liveB = AnalysisSource::observe(fileBStd);
    QVERIFY(liveA.has_value() && liveB.has_value());

    // Simulate pre-reboot anonymous st_dev for fileA, and non-anonymous wrong st_dev for fileB.
    ScanReadWitness preRebootA = *liveA;
    preRebootA.device = shiftedAnonymousDev(liveA->device);
    ScanReadWitness wrongBlockB = *liveB;
    wrongBlockB.device = static_cast<std::uint64_t>(makedev(8, 1));

    const QString dbPath = temp.filePath(u"features.sqlite"_s);
    {
        auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(db.has_value());
        QVERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
        QVERIFY(db->exec(SqlUtil::toUtf8(QStringLiteral("INSERT INTO meta VALUES('schema_version', '%1')")
            .arg(FeatureStore::maximumSchemaVersion))).has_value());
        QVERIFY(db->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
        QVERIFY(db->exec("INSERT INTO content_groups VALUES(10), (11)").has_value());
        QVERIFY(db->exec("CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')").has_value());
        QVERIFY(db->exec("CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT, checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)").has_value());
        QVERIFY(db->exec("CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER, vector BLOB, PRIMARY KEY(content_group_id, generation_id))").has_value());
        QVERIFY(db->exec("CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT)").has_value());
        QVERIFY(db->exec("CREATE TABLE analysis_embedding_sources(content_group_id INTEGER, generation_id INTEGER, path TEXT NOT NULL, file_version TEXT NOT NULL, content_key TEXT, PRIMARY KEY(content_group_id, generation_id))").has_value());
        QVERIFY(db->exec("INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture', 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', 'rev1', 2, 1)").has_value());

        auto insFile = db->prepare("INSERT INTO files(path, content_group_id) VALUES(?, ?)");
        QVERIFY(insFile.has_value());
        auto insSrc = db->prepare("INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) VALUES(?, ?, '', NULL)");
        QVERIFY(insSrc.has_value());
        auto insEmbSrc = db->prepare("INSERT INTO analysis_embedding_sources(content_group_id, generation_id, path, file_version, content_key) VALUES(?, 1, ?, ?, '')");
        QVERIFY(insEmbSrc.has_value());

        for (const auto &[p, gid, w] : {std::tuple{fileA, 10, preRebootA}, std::tuple{fileB, 11, wrongBlockB}}) {
            insFile->resetAndClear();
            SqlUtil::bindText(*insFile, 1, p);
            insFile->bind(2, gid);
            QVERIFY(insFile->exec().has_value());
            insSrc->resetAndClear();
            SqlUtil::bindText(*insSrc, 1, p);
            SqlUtil::bindText(*insSrc, 2, AnalysisSource::version(w));
            QVERIFY(insSrc->exec().has_value());
            insEmbSrc->resetAndClear();
            insEmbSrc->bind(1, gid);
            SqlUtil::bindText(*insEmbSrc, 2, p);
            SqlUtil::bindText(*insEmbSrc, 3, AnalysisSource::version(w));
            QVERIFY(insEmbSrc->exec().has_value());
        }
        QVERIFY(db->exec("INSERT INTO embeddings VALUES(10, 1, 2, x'0000803f00000000')").has_value());
        QVERIFY(db->exec("INSERT INTO embeddings VALUES(11, 1, 2, x'000000000000803f')").has_value());
    }

    FeatureStore store(dbPath.toStdString());
    QVERIFY(store.isOpen());

    // Pass live witnesses (representing post-reboot Core observation or live scan).
    const auto selected = store.forSelectedFiles({{fileAStd, *liveA}, {fileBStd, *liveB}});
    QVERIFY(selected && selected->isOpen());
    QCOMPARE(selected->contentGroupForPath(fileAStd), std::int64_t{10});
    QCOMPARE(selected->contentGroupForPath(fileBStd), std::int64_t{-1});

    const auto embs = selected->embeddingsForGroups({10, 11});
    QCOMPARE(embs.size(), std::size_t{1});
    QVERIFY(embs.contains(10));
    QVERIFY(!embs.contains(11));

    // Also verify when Core itself still carries a third shifted anonymous st_dev.
    ScanReadWitness otherAnonA = *liveA;
    otherAnonA.device = shiftedAnonymousDevAlt(liveA->device);
    const auto selectedShifted = store.forSelectedFiles({{fileAStd, otherAnonA}});
    QVERIFY(selectedShifted && selectedShifted->isOpen());
    QCOMPARE(selectedShifted->contentGroupForPath(fileAStd), std::int64_t{10});
    QCOMPARE(store.selectedGroupPathsForFile({fileAStd, otherAnonA}, {}), std::vector<std::string>{fileAStd});
}

void RebootFsIdentityTest::checkpointStageOwnershipAndLegacyCutSurviveAnonymousDevShift()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    struct stat dirSt {};
    QCOMPARE(::lstat(QFile::encodeName(temp.path()).constData(), &dirSt), 0);
    if (!fs_id::isAnonymousDevice(static_cast<std::uint64_t>(dirSt.st_dev))) {
        QSKIP("Temp directory is not on an anonymous-device filesystem (major == 0)");
    }

    // 1. FreshStageOwner check across shifted anonymous st_dev (both legacy without fsid and with matching fsid).
    {
        const QString parentDir = temp.filePath(u"restore-parent"_s);
        QVERIFY(QDir().mkpath(parentDir));
        QCOMPARE(::chmod(QFile::encodeName(parentDir).constData(), 0700), 0);

        const auto gen = domain::GenerationId::mint();
        const QString renamedDir = QDir(parentDir).filePath(u"renamed-profile"_s);
        QVERIFY(QDir().mkpath(renamedDir));
        QCOMPARE(::chmod(QFile::encodeName(renamedDir).constData(), 0700), 0);

        struct stat stageSt {};
        QCOMPARE(::lstat(QFile::encodeName(renamedDir).constData(), &stageSt), 0);
        const auto liveFsid = fs_id::filesystemIdForPath(QFile::encodeName(renamedDir).constData());
        const auto shiftedDev = shiftedAnonymousDev(static_cast<std::uint64_t>(stageSt.st_dev));
        const auto nonAnonDev = static_cast<std::uint64_t>(makedev(8, 1));

        const auto writeOwner = [&](std::uint64_t dev, std::uint64_t fsid) {
            md::Value body = md::object();
            md::setMember(body, "version", md::Value{std::uint64_t(1)});
            md::setMember(body, "kind", md::stringValue("fresh-profile"));
            md::setMember(body, "stage", md::stringValue(".muzaiten-restore-" + gen.text()));
            md::setMember(body, "dev", md::Value{dev});
            md::setMember(body, "ino", md::Value{static_cast<std::uint64_t>(stageSt.st_ino)});
            if (fsid != 0)
                md::setMember(body, "fsid", md::Value{fsid});
            md::setMember(body, "target", md::stringValue("target-profile"));
            md::setMember(body, "generation", md::stringValue(gen.text()));
            md::setMember(body, "operation", md::stringValue("op-reboot-stage"));
            md::setMember(body, "phase", md::stringValue("initializing"));
            const auto bytes = md::encodeRecord(body);
            const QString ownerPath = QDir(parentDir).filePath(u".muzaiten-restore.owner"_s);
            QFile f(ownerPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(f.write(reinterpret_cast<const char *>(bytes.data()), static_cast<qsizetype>(bytes.size())),
                     static_cast<qsizetype>(bytes.size()));
            f.close();
            QCOMPARE(::chmod(QFile::encodeName(ownerPath).constData(), 0600), 0);
        };

        const auto profile = makeIsolatedProfile(renamedDir);

        // Legacy v1 owner (no fsid) with shifted anonymous st_dev -> still detected and refused!
        writeOwner(shiftedDev, 0);
        const auto legacyBlocked = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
        QVERIFY(!legacyBlocked.has_value());
        QCOMPARE(legacyBlocked.error().code, domain::CoreErrorCode::RecoveryRequired);

        // Owner with matching fsid and shifted anonymous st_dev -> detected and refused!
        if (liveFsid != 0) {
            writeOwner(shiftedDev, liveFsid);
            const auto fsidBlocked = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
            QVERIFY(!fsidBlocked.has_value());
            QCOMPARE(fsidBlocked.error().code, domain::CoreErrorCode::RecoveryRequired);

            // Wrong fsid -> not matched as unpublished stage.
            writeOwner(shiftedDev, liveFsid ^ 0x1ULL);
            const auto wrongFsid = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
            QVERIFY(wrongFsid.has_value());
        }

        // Non-anonymous shifted dev -> not matched.
        writeOwner(nonAnonDev, 0);
        const auto wrongDev = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
        QVERIFY(wrongDev.has_value());
    }

    // 2. LegacySource cut ownership marker across shifted anonymous st_dev.
    {
        const QString legacyDir = temp.filePath(u"legacy-store"_s);
        const QString scratchDir = temp.filePath(u"legacy-scratch"_s);
        QVERIFY(QDir().mkpath(legacyDir));
        QVERIFY(QDir().mkpath(scratchDir));
        QCOMPARE(::chmod(QFile::encodeName(legacyDir).constData(), 0700), 0);
        QCOMPARE(::chmod(QFile::encodeName(scratchDir).constData(), 0700), 0);

        const QString libPath = QDir(legacyDir).filePath(u"library.sqlite"_s);
        {
            Database legacyDb("reboot-legacy-test");
            QVERIFY2(legacyDb.open(libPath.toStdString()), legacyDb.lastError().c_str());
        }
        // Leave a non-empty WAL so inspectForStartup exercises Scratch::removeCut().
        {
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open(QFile::encodeName(libPath).constData(), &raw), SQLITE_OK);
            const auto closeDb = qScopeGuard([&] { if (raw) sqlite3_close(raw); });
            QCOMPARE(sqlite3_exec(raw,
                "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
                "INSERT OR REPLACE INTO app_settings(key,value,updated_at) VALUES('reboot.test','1',1);",
                nullptr, nullptr, nullptr), SQLITE_OK);
            // Hold a second read-only handle open while closing raw so SQLite does not auto-checkpoint WAL on close.
            sqlite3 *pin = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(libPath).constData(), &pin, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(pin, "SELECT count(*) FROM app_settings", -1, &stmt, nullptr), SQLITE_OK);
            QCOMPARE(sqlite3_step(stmt), SQLITE_ROW);
            sqlite3_close(raw);
            raw = nullptr;
            sqlite3_finalize(stmt);
            sqlite3_close(pin);
        }
        QVERIFY(QFileInfo(libPath + u"-wal"_s).size() > 0);
        QCOMPARE(::chmod(QFile::encodeName(libPath).constData(), 0600), 0);
        QCOMPARE(::chmod(QFile::encodeName(libPath + u"-wal"_s).constData(), 0600), 0);
        if (QFileInfo::exists(libPath + u"-shm"_s)) {
            QCOMPARE(::chmod(QFile::encodeName(libPath + u"-shm"_s).constData(), 0600), 0);
        }

        const QString cutDir = QDir(scratchDir).filePath(u"legacy-startup/cut"_s);
        QVERIFY(QDir().mkpath(cutDir));
        QCOMPARE(::chmod(QFile::encodeName(QDir(scratchDir).filePath(u"legacy-startup"_s)).constData(), 0700), 0);
        QCOMPARE(::chmod(QFile::encodeName(cutDir).constData(), 0700), 0);

        struct stat cutSt {};
        QCOMPARE(::lstat(QFile::encodeName(cutDir).constData(), &cutSt), 0);
        const auto shiftedDev = shiftedAnonymousDev(static_cast<std::uint64_t>(cutSt.st_dev));

        // Pre-reboot v1 marker with shifted anonymous st_dev -> inspectForStartup reclaims it cleanly.
        const QString shiftedMarker = QDir(cutDir).filePath(
            QStringLiteral(".muzaiten-legacy-cut-v1-%1-%2").arg(qulonglong(shiftedDev)).arg(qulonglong(cutSt.st_ino)));
        {
            QFile m(shiftedMarker);
            QVERIFY(m.open(QIODevice::WriteOnly));
            m.close();
            QCOMPARE(::chmod(QFile::encodeName(shiftedMarker).constData(), 0600), 0);
        }
        LegacySource::inspectForStartup(LegacySource::Store::Library, libPath.toStdString(), scratchDir.toStdString(), true);
        QVERIFY(!QFileInfo::exists(cutDir));

        // Foreign non-anonymous v1 marker -> inspectForStartup must refuse and keep the directory intact.
        QVERIFY(QDir().mkpath(cutDir));
        QCOMPARE(::chmod(QFile::encodeName(cutDir).constData(), 0700), 0);
        QCOMPARE(::lstat(QFile::encodeName(cutDir).constData(), &cutSt), 0);
        const auto nonAnonDev = static_cast<std::uint64_t>(makedev(8, 1));
        const QString foreignMarker = QDir(cutDir).filePath(
            QStringLiteral(".muzaiten-legacy-cut-v1-%1-%2").arg(qulonglong(nonAnonDev)).arg(qulonglong(cutSt.st_ino)));
        {
            QFile m(foreignMarker);
            QVERIFY(m.open(QIODevice::WriteOnly));
            m.close();
            QCOMPARE(::chmod(QFile::encodeName(foreignMarker).constData(), 0600), 0);
        }
        bool refused = false;
        try {
            LegacySource::inspectForStartup(LegacySource::Store::Library, libPath.toStdString(), scratchDir.toStdString(), true);
        } catch (const StartupStorage::Failure &) {
            refused = true;
        }
        QVERIFY(refused);
        QVERIFY(QFileInfo::exists(foreignMarker));
    }
}

void RebootFsIdentityTest::desktopControlStaleLockRecoversWithAlivePidReuse()
{
    const QString umberBin = qEnvironmentVariable("MUZAITEN_UMBER_BINARY");
    if (umberBin.isEmpty() || !QFileInfo::exists(umberBin)) {
        QSKIP("MUZAITEN_UMBER_BINARY not set");
    }

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = temp.filePath(u"profile"_s);
    const QString stateDir = QDir(root).filePath(u"state"_s);
    const QString runDir = temp.filePath(u"run"_s);
    QVERIFY(QDir().mkpath(stateDir));
    QVERIFY(QDir().mkpath(runDir));
    QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);
    QCOMPARE(::chmod(QFile::encodeName(runDir).constData(), 0700), 0);

    char host[256] = {};
    QCOMPARE(::gethostname(host, sizeof(host) - 1), 0);

    const QString lockPath = QDir(stateDir).filePath(u"desktop.lock"_s);

    auto runUmberProbe = [&]() -> std::pair<int, QString> {
        QProcess proc;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(u"MUZAITEN_STATE_ROOT"_s, root);
        env.insert(u"XDG_RUNTIME_DIR"_s, runDir);
        env.insert(u"MUZAITEN_AUDIO_SINK"_s, u"fakesink"_s);
        env.insert(u"MUZAITEN_DEMO_SILENT_AUDIO"_s, u"1"_s);
        env.insert(u"SDL_VIDEO_DRIVER"_s, u"dummy"_s);
        env.insert(u"SDL_RENDER_DRIVER"_s, u"software"_s);
        env.insert(u"SDL_AUDIO_DRIVER"_s, u"dummy"_s);
        env.insert(u"MUZAITEN_REFUSE_SECOND_INSTANCE"_s, u"1"_s);
        proc.setProcessEnvironment(env);
        proc.start(umberBin, {u"--startup-probe"_s, u"--backend"_s, u"cpu"_s, u"--no-tray"_s,
                              u"--no-start-runtime"_s, u"--runtime-socket"_s, QDir(runDir).filePath(u"missing.sock"_s)});
        if (!proc.waitForFinished(15000)) {
            proc.kill();
            proc.waitForFinished(2000);
            return {-1, u"timed out"_s};
        }
        return {proc.exitCode(), QString::fromUtf8(proc.readAllStandardError())};
    };

    // 1. Stale unheld lock file holding an ALIVE PID (getpid(), simulating post-reboot PID reuse):
    //    must recover desktop.lock (error is about runtime socket, NOT "Another desktop owns this profile").
    {
        QFile lock(lockPath);
        QVERIFY(lock.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray payload = QByteArray::number(static_cast<qint64>(::getpid()))
            + "\nmuzaiten-umber\n" + QByteArray(host) + "\n";
        QCOMPARE(lock.write(payload), payload.size());
        lock.close();
        QCOMPARE(::chmod(QFile::encodeName(lockPath).constData(), 0600), 0);

        const auto [code, err] = runUmberProbe();
        Q_UNUSED(code);
        QVERIFY2(!err.contains(u"Another desktop owns this profile"_s), qPrintable(err));
        QVERIFY2(!err.contains(u"cannot acquire this profile's desktop control socket"_s), qPrintable(err));
        QVERIFY(!QFileInfo::exists(lockPath));
    }

    // 2. Active flock-held lock file: must refuse and leave the held lock intact!
    {
        const int fd = ::open(QFile::encodeName(lockPath).constData(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        QVERIFY(fd >= 0);
        const auto closeFd = qScopeGuard([&] { ::close(fd); });
        QCOMPARE(::flock(fd, LOCK_EX | LOCK_NB), 0);
        const QByteArray payload = QByteArray::number(static_cast<qint64>(::getpid()))
            + "\nmuzaiten-umber\n" + QByteArray(host) + "\n";
        QCOMPARE(::write(fd, payload.constData(), static_cast<size_t>(payload.size())), payload.size());

        const auto [code, err] = runUmberProbe();
        QVERIFY(code != 0);
        QVERIFY2(err.contains(u"Another desktop owns this profile"_s), qPrintable(err));
        QVERIFY(QFileInfo::exists(lockPath));
    }
}

QTEST_MAIN(RebootFsIdentityTest)
#include "test_reboot_fs_identity.moc"
