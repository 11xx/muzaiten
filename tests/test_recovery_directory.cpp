#include "app/RecoveryFolder.h"
#include "app/StoreGeneration.h"
#include "TestJsonQt.h"
#include "domain/Checkpoint.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;

namespace {

QString child(const QString &parent) { return parent + u"/Muzaiten Recovery"_s; }
QString marker(const QString &directory) { return directory + u"/.muzaiten-recovery-folder"_s; }

bool makeLink(const QString &target, const QString &link)
{
    return ::symlink(QFile::encodeName(target).constData(), QFile::encodeName(link).constData()) == 0;
}

bool writeMarker(const QString &directory, const QByteArray &identity)
{
    QFile file(marker(directory));
    return file.open(QIODevice::WriteOnly, QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        && file.write(identity) == identity.size() && file.flush();
}

AppPaths::Profile makeTestProfile(const QString &root)
{
    const QDir dir(root);
    return {root.toStdString(), dir.filePath(u"data"_s).toStdString(), dir.filePath(u"state"_s).toStdString(),
            dir.filePath(u"cache"_s).toStdString(), dir.filePath(u"config"_s).toStdString()};
}

QString qstr(const std::string &s) { return QString::fromStdString(s); }

bool writeFileBytes(const QString &path, const QByteArray &bytes, mode_t mode = 0600U)
{
    const QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath())) return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    if (file.write(bytes) != bytes.size() || !file.flush()) return false;
    file.close();
    return ::chmod(QFile::encodeName(path).constData(), mode) == 0;
}

QByteArray readFileBytes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.readAll();
}

bool hasExactMode(const QString &path, mode_t expectedMode, bool expectDir)
{
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0) return false;
    if (expectDir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) return false;
    return (st.st_mode & 0777U) == expectedMode;
}

QString hexSha256(const QByteArray &bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

struct ScopedEnv final {
    QByteArray name;
    bool hadValue = false;
    QByteArray previous;

    ScopedEnv(const char *varName, const QByteArray &value)
        : name(varName), hadValue(qEnvironmentVariableIsSet(varName)), previous(qgetenv(varName))
    {
        if (value.isEmpty()) qunsetenv(name.constData());
        else qputenv(name.constData(), value);
    }
    ~ScopedEnv()
    {
        if (hadValue) qputenv(name.constData(), previous);
        else qunsetenv(name.constData());
    }
    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;
};

}

class RecoveryDirectoryTest final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void acceptsExistingParent_data();
    void acceptsExistingParent();
    void refusesUnsafeChoices();
    void detectsReplacementAtSavedPath();
    void refusesMutatedNewSegmentDuringPublication();
    void pausesAutomaticRetriesOnDeterministicFailure();
    void rollsOverSixteenSegmentsAndCleansScratch();
    void uiConfigSnapshotRoundTripAndStaleCleanup();
    void uiConfigRestoreDetectsCorruptionWithoutOverwriting();
    void uiConfigRejectsSymlinksTraversalAndNonRegular();
    void uiConfigEmptyAndAbsentDirectoriesSucceed();
    void storeGenerationContainedProfileValidatesUiAndUmberPaths();

private:
    QTemporaryDir m_fixture;
    QString m_root;
    AppPaths::Profile m_profile;
    QString m_choiceFile;
    std::optional<CoreResult<void>> m_ready;
    muzaiten::test::ProcessCoordinator m_owner;
};

void RecoveryDirectoryTest::initTestCase()
{
    QVERIFY(m_fixture.isValid());
    m_root = QFileInfo(m_fixture.path()).canonicalFilePath();
    QVERIFY(!m_root.isEmpty());
    const QDir root(m_root);
    for (const auto *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"})
        QVERIFY(qputenv(variable, QFile::encodeName(root.filePath(QString::fromLatin1(variable)))));

    const QDir installation(root.filePath(u"installation"_s));
    m_profile = {installation.path().toStdString(), installation.filePath(u"data"_s).toStdString(),
        installation.filePath(u"state"_s).toStdString(), installation.filePath(u"cache"_s).toStdString(),
        installation.filePath(u"config"_s).toStdString()};
    QCOMPARE(::mkdir(m_profile.root.c_str(), 0700), 0);
    QCOMPARE(::mkdir(m_profile.state.c_str(), 0700), 0);
    const auto pair = HistoryPath::checked(m_profile, GenerationId::mint());
    QVERIFY2(pair.has_value(), pair ? "" : pair.error().detail.c_str());
    m_owner = muzaiten::test::makeProcessCoordinator(*pair, DomainOpen::InitializePair,
        [this](CoreResult<void> ready) { m_ready = std::move(ready); });
    QVERIFY(QTest::qWaitFor([this] { return m_ready.has_value(); }, 10000));
    QVERIFY2(m_ready->has_value(), *m_ready ? "" : m_ready->error().detail.c_str());
    QVERIFY(m_owner->identity());
    m_choiceFile = QDir(qstr(m_profile.state)).filePath(u"recovery-%1.json"_s.arg(
        QString::fromStdString(m_owner->identity()->installation)));
}

void RecoveryDirectoryTest::acceptsExistingParent_data()
{
    QTest::addColumn<QString>("selection");
    QTest::newRow("direct") << u"real/music"_s;
    QTest::newRow("trailing-separators") << u"real/music///"_s;
    QTest::newRow("symbolic-link") << u"shortcut"_s;
    QTest::newRow("symbolic-link-with-separator") << u"shortcut/"_s;
    QTest::newRow("physical-link-parent") << u"shortcut/../music"_s;
}

// The directory choice stores the real destination and its identity even when
// the picker spelling includes separators or traverses a symbolic link.
void RecoveryDirectoryTest::acceptsExistingParent()
{
    QFETCH(QString, selection);
    const QDir area(QDir(m_root).filePath(QString::fromLatin1(QTest::currentDataTag())));
    const auto parent = area.filePath(u"real/music"_s);
    QVERIFY(QDir().mkpath(parent));
    QVERIFY(makeLink(parent, area.filePath(u"shortcut"_s)));

    RecoveryFolder recovery(*m_owner, m_profile);
    const auto message = recovery.choose((area.path() + u"/"_s + selection).toStdString());
    QVERIFY2(message.empty(), message.c_str());
    const auto destination = child(parent);
    QCOMPARE(muzaiten::jsonqt::qstr(recovery.status(), "folder"), destination);

    struct stat info {};
    QCOMPARE(::lstat(QFile::encodeName(destination).constData(), &info), 0);
    QVERIFY(S_ISDIR(info.st_mode));
    QCOMPARE(info.st_uid, geteuid());
    QCOMPARE(info.st_mode & 077U, 0U);

    QFile identityFile(marker(destination));
    QVERIFY(identityFile.open(QIODevice::ReadOnly));
    const auto identity = QString::fromLatin1(identityFile.readAll());
    QVERIFY(!QUuid::fromString(identity).isNull());
    QFile choice(m_choiceFile);
    QVERIFY(choice.open(QIODevice::ReadOnly));
    const auto saved = QJsonDocument::fromJson(choice.readAll()).object();
    QCOMPARE(saved.value(u"decision"_s).toString(), u"enabled"_s);
    QCOMPARE(saved.value(u"folder"_s).toString(), destination);
    QCOMPARE(saved.value(u"stateDirectory"_s).toString(), qstr(m_profile.state));
    QCOMPARE(saved.value(u"identity"_s).toString(), identity);
}

// Refused paths leave the prior choice intact and do not initialize a marker
// at the unsafe destination.
void RecoveryDirectoryTest::refusesUnsafeChoices()
{
    const QDir area(QDir(m_root).filePath(u"refusals"_s));
    QVERIFY(QDir().mkpath(area.path()));
    const auto missing = area.filePath(u"missing"_s);
    const auto dangling = area.filePath(u"dangling"_s);
    QVERIFY(makeLink(missing, dangling));
    const auto regular = area.filePath(u"file"_s);
    QFile file(regular);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();

    const auto stateAlias = area.filePath(u"state-alias"_s);
    QVERIFY(makeLink(qstr(m_profile.state), stateAlias));
    const auto ordinary = qstr(AppPaths::ordinaryProfile().data);
    QVERIFY(QDir().mkpath(ordinary));
    const auto ordinaryAlias = area.filePath(u"ordinary-alias"_s);
    QVERIFY(makeLink(ordinary, ordinaryAlias));

    const auto real = area.filePath(u"real"_s);
    QVERIFY(QDir().mkpath(real));
    const auto linkedChild = area.filePath(u"linked-child"_s);
    QVERIFY(QDir().mkpath(linkedChild));
    QVERIFY(makeLink(real, child(linkedChild)));
    const auto danglingChild = area.filePath(u"dangling-child"_s);
    QVERIFY(QDir().mkpath(danglingChild));
    QVERIFY(makeLink(missing, child(danglingChild)));

    const auto sharedChild = area.filePath(u"shared-child"_s);
    QVERIFY(QDir().mkpath(child(sharedChild)));
    QCOMPARE(::chmod(QFile::encodeName(child(sharedChild)).constData(), 0755), 0);
    const auto badMarker = area.filePath(u"bad-marker"_s);
    QVERIFY(QDir().mkpath(badMarker));
    QCOMPARE(::mkdir(QFile::encodeName(child(badMarker)).constData(), 0700), 0);
    QVERIFY(writeMarker(child(badMarker), QByteArray("invalid")));
    const auto linkedMarker = area.filePath(u"linked-marker"_s);
    QVERIFY(QDir().mkpath(linkedMarker));
    QCOMPARE(::mkdir(QFile::encodeName(child(linkedMarker)).constData(), 0700), 0);
    QVERIFY(makeLink(marker(child(area.path())), marker(child(linkedMarker))));

    RecoveryFolder recovery(*m_owner, m_profile);
    const auto accepted = recovery.choose(area.path().toStdString());
    QVERIFY2(accepted.empty(), accepted.c_str());
    QFile choice(m_choiceFile);
    QVERIFY(choice.open(QIODevice::ReadOnly));
    const auto before = choice.readAll();
    choice.close();

    for (const auto &parent : {missing, dangling + u"/"_s, regular})
        QVERIFY(recovery.choose(parent.toStdString()).contains("another existing directory"));
    for (const auto &parent : {qstr(m_profile.state), stateAlias, ordinaryAlias})
        QVERIFY(recovery.choose(parent.toStdString()).contains("outside application"));
    for (const auto &parent : {linkedChild, danglingChild})
        QVERIFY(recovery.choose(parent.toStdString()).contains("symbolic link"));
    QVERIFY(recovery.choose(sharedChild.toStdString()).contains("private directory owned by you"));
    QVERIFY(recovery.choose(badMarker.toStdString()).contains("identity is missing or invalid"));
    QVERIFY(recovery.choose(linkedMarker.toStdString()).contains("Cannot safely read the recovery identity file"));

    QCOMPARE(muzaiten::jsonqt::qstr(recovery.status(), "folder"), child(area.path()));
    QVERIFY(choice.open(QIODevice::ReadOnly));
    QCOMPARE(choice.readAll(), before);
    for (const auto &path : {child(qstr(m_profile.state)), child(ordinary), marker(real), missing, marker(child(sharedChild))})
        QVERIFY2(!QFileInfo::exists(path), qPrintable(path));
    QFile invalid(marker(child(badMarker)));
    QVERIFY(invalid.open(QIODevice::ReadOnly));
    QCOMPARE(invalid.readAll(), QByteArray("invalid"));
}

// Reopening a saved choice still uses the original directory after the
// selected link is retargeted. A replacement marker makes it unavailable.
void RecoveryDirectoryTest::detectsReplacementAtSavedPath()
{
    const QDir area(QDir(m_root).filePath(u"replacement"_s));
    const auto original = area.filePath(u"original"_s);
    const auto other = area.filePath(u"other"_s);
    const auto link = area.filePath(u"selection"_s);
    QVERIFY(QDir().mkpath(original));
    QVERIFY(QDir().mkpath(other));
    QVERIFY(makeLink(original, link));
    {
        RecoveryFolder recovery(*m_owner, m_profile);
        const auto message = recovery.choose(link.toStdString());
        QVERIFY2(message.empty(), message.c_str());
    }
    QVERIFY(QFile::remove(link));
    QVERIFY(makeLink(other, link));

    RecoveryFolder reopened(*m_owner, m_profile);
    const auto saved = child(original);
    reopened.retry();
    QCOMPARE(muzaiten::jsonqt::qstr(reopened.status(), "folder"), saved);
    QVERIFY(!muzaiten::jsonqt::boolField(reopened.status(), "unavailable"));
    QVERIFY(!QFileInfo::exists(child(other)));

    QVERIFY(QDir().rename(saved, area.filePath(u"retired"_s)));
    QCOMPARE(::mkdir(QFile::encodeName(saved).constData(), 0700), 0);
    QVERIFY(writeMarker(saved, QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1()));
    reopened.retry();
    const auto status = reopened.status();
    QVERIFY(muzaiten::jsonqt::boolField(status, "unavailable"));
    QVERIFY(muzaiten::jsonqt::qstr(status, "error").contains(u"was replaced"_s));
    QVERIFY(!muzaiten::jsonqt::boolField(status, "busy"));
}

// Mutating or replacing the newly linked segment during publication must refuse
// before returning verified status and leave the preceding verified point discoverable.
void RecoveryDirectoryTest::refusesMutatedNewSegmentDuringPublication()
{
    namespace fs = std::filesystem;
    using namespace muzaiten::musicdata;

    const auto advanceStore = [&](std::string_view suffix) {
        auto body = object();
        setMember(body, "id", stringValue(TypeId::mint("recording").format()));
        setMember(body, "title", stringValue(std::string("Title ") + std::string(suffix)));
        AdmitCatalogue batch;
        batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
        std::optional<CoreResult<CoreCommandOutcome>> done;
        auto req = m_owner->submit(m_owner->aliveToken(), CoreCommand{
            "pub-mut-" + std::string(suffix), std::move(batch), {}
        }, [&](CoreResult<CoreCommandOutcome> reply) { done = std::move(reply); });
        QVERIFY2(req.has_value(), req ? "" : req.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return done.has_value(); }, 10000));
        QVERIFY2(done->has_value(), *done ? "" : done->error().detail.c_str());
    };

    const auto runCheckpoint = [&](const fs::path &folder, CheckpointProgress progress,
                                   std::optional<CoreResult<CheckpointOutcome>> &done) {
        done.reset();
        auto req = checkpoint(*m_owner, m_owner->aliveToken(), folder, CheckpointMode::Advance,
            [&](CoreResult<CheckpointOutcome> reply) { done = std::move(reply); }, {}, std::move(progress));
        QVERIFY2(req.has_value(), req ? "" : req.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return done.has_value(); }, 15000));
    };

    struct Case {
        const char *name;
        CheckpointPhase phase;
        bool replaceInode;
    };
    const Case cases[] = {
        {"segment-durable-inplace", CheckpointPhase::SegmentDurable, false},
        {"before-manifest-replace", CheckpointPhase::BeforeManifest, true},
        {"manifest-visible-inplace", CheckpointPhase::ManifestVisible, false},
    };

    for (const auto &item : cases) {
        const QDir area(QDir(m_root).filePath(u"pub-mut-"_s + QString::fromLatin1(item.name)));
        QVERIFY(QDir().mkpath(area.path()));
        const fs::path folder = fs::path(QFile::encodeName(area.filePath(u"recovery"_s)).constData());
        QCOMPARE(::mkdir(folder.c_str(), 0700), 0);

        std::optional<CoreResult<CheckpointOutcome>> first;
        runCheckpoint(folder, {}, first);
        QVERIFY(first.has_value());
        QVERIFY2(first->has_value(), *first ? "" : first->error().detail.c_str());
        const auto &firstTip = (*first)->manifest.segments.back();
        const fs::path ns = folder / ((*first)->manifest.lineage.installation + "_"
            + (*first)->manifest.lineage.coreOrigin + "_" + (*first)->manifest.lineage.historyOrigin);
        const std::string firstName = firstTip.generation + ".mlb";

        advanceStore(item.name);

        bool mutated = false;
        std::optional<CoreResult<CheckpointOutcome>> second;
        runCheckpoint(folder, [&](CheckpointPhase at) {
            if (at != item.phase) return;
            for (const auto &entry : fs::directory_iterator(ns)) {
                const auto name = entry.path().filename().string();
                if (!name.ends_with(".mlb") || name == firstName) continue;
                struct stat st{};
                if (::lstat(entry.path().c_str(), &st) != 0) return;
                std::ifstream in(entry.path(), std::ios::binary);
                std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                in.close();
                if (bytes.empty()) return;
                bytes[bytes.size() / 2] ^= '\xFF';
                if (item.replaceInode) {
                    const auto tmp = entry.path().native() + ".replaced";
                    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    out.close();
                    ::chmod(tmp.c_str(), 0600);
                    ::rename(tmp.c_str(), entry.path().c_str());
                } else {
                    std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
                    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    out.close();
                    const struct timespec times[2]{st.st_atim, st.st_mtim};
                    ::utimensat(AT_FDCWD, entry.path().c_str(), times, AT_SYMLINK_NOFOLLOW);
                }
                mutated = true;
                return;
            }
        }, second);
        QVERIFY2(mutated, item.name);
        QVERIFY(second.has_value());
        QVERIFY2(!second->has_value(), item.name);
        QCOMPARE(second->error().code, CoreErrorCode::RecoveryRequired);

        const auto scan = discoverCheckpoints(folder);
        QVERIFY2(scan.has_value(), scan ? "" : scan.error().detail.c_str());
        QCOMPARE(scan->lineages.size(), std::size_t(1));
        const auto &lineage = scan->lineages.front();
        QCOMPARE(lineage.points.size(), std::size_t(1));
        QCOMPARE(lineage.points.front().manifest.segments.back().generation, firstTip.generation);
        QCOMPARE(lineage.points.front().manifest.segments.back().digest, firstTip.digest);
        if (item.phase == CheckpointPhase::ManifestVisible) {
            QCOMPARE(lineage.current, CheckpointRecoveryLineage::Current::Damaged);
            QCOMPARE(lineage.points.front().kind, CheckpointPointKind::Retained);
        } else {
            QCOMPARE(lineage.current, CheckpointRecoveryLineage::Current::Verified);
            QCOMPARE(lineage.points.front().kind, CheckpointPointKind::Current);
        }
    }
}

// Structural checkpoint failures must pause automatic retries so subsequent
// commits do not re-run failing checkpoints in a tight loop, while explicit
// retry resumes protection once the destination is repaired.
void RecoveryDirectoryTest::pausesAutomaticRetriesOnDeterministicFailure()
{
    namespace fs = std::filesystem;
    using namespace muzaiten::musicdata;

    const QDir area(QDir(m_root).filePath(u"deterministic-pause"_s));
    QVERIFY(QDir().mkpath(area.path()));

    RecoveryFolder recovery(*m_owner, m_profile);
    const auto chosen = recovery.choose(area.path().toStdString());
    QVERIFY2(chosen.empty(), chosen.c_str());
    QVERIFY(QTest::qWaitFor([&] { return muzaiten::jsonqt::boolField(recovery.status(), "current"); }, 15000));

    const fs::path folder = fs::path(QFile::encodeName(muzaiten::jsonqt::qstr(recovery.status(), "folder")).constData());
    fs::path manifestPath;
    for (const auto &entry : fs::directory_iterator(folder)) {
        if (!entry.is_directory()) continue;
        const auto candidate = entry.path() / "current.cbor";
        if (fs::exists(candidate)) {
            manifestPath = candidate;
            break;
        }
    }
    QVERIFY(!manifestPath.empty());

    // Corrupt current.cbor to induce a deterministic RecoveryRequired failure.
    {
        std::ofstream corrupt(manifestPath, std::ios::binary | std::ios::trunc);
        corrupt << "corrupted-manifest";
    }
    recovery.retry();
    QVERIFY(QTest::qWaitFor([&] {
        const auto s = recovery.status();
        return !muzaiten::jsonqt::boolField(s, "busy") && !muzaiten::jsonqt::qstr(s, "error").isEmpty();
    }, 15000));
    QVERIFY(!muzaiten::jsonqt::boolField(recovery.status(), "current"));

    int busyTransitions = 0;
    auto changedConn = recovery.changed.connectScoped([&] {
        if (muzaiten::jsonqt::boolField(recovery.status(), "busy")) ++busyTransitions;
    });

    // Advance the store: observe() should report newer work without restarting
    // the failing checkpoint job automatically.
    auto body = object();
    setMember(body, "id", stringValue(TypeId::mint("recording").format()));
    setMember(body, "title", stringValue("Paused retry check"));
    AdmitCatalogue batch;
    batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
    std::optional<CoreResult<CoreCommandOutcome>> done;
    auto req = m_owner->submit(m_owner->aliveToken(), CoreCommand{"pause-retry-1", std::move(batch), {}},
        [&](CoreResult<CoreCommandOutcome> reply) { done = std::move(reply); });
    QVERIFY(req.has_value());
    QVERIFY(QTest::qWaitFor([&] { return done.has_value(); }, 10000));
    QVERIFY(done->has_value());
    QTest::qWait(2600);
    QCOMPARE(busyTransitions, 0);
    QVERIFY(muzaiten::jsonqt::boolField(recovery.status(), "newer"));

    // Removing the corrupt manifest and invoking explicit retry recovers cleanly.
    std::error_code ec;
    fs::remove(manifestPath, ec);
    QVERIFY(!ec);
    recovery.retry();
    QVERIFY(QTest::qWaitFor([&] { return muzaiten::jsonqt::boolField(recovery.status(), "current"); }, 15000));
    QVERIFY(muzaiten::jsonqt::qstr(recovery.status(), "error").isEmpty());
}

// Rolling over a 16-segment chain must succeed via content-addressed scratch
// storage under XDG_CACHE_HOME without leaving stray scratch files behind.
void RecoveryDirectoryTest::rollsOverSixteenSegmentsAndCleansScratch()
{
    namespace fs = std::filesystem;
    using namespace muzaiten::musicdata;

    const QDir area(QDir(m_root).filePath(u"rollover-16"_s));
    QVERIFY(QDir().mkpath(area.path()));
    const fs::path folder = fs::path(QFile::encodeName(area.filePath(u"recovery"_s)).constData());
    QCOMPARE(::mkdir(folder.c_str(), 0700), 0);

    for (int i = 0; i < 17; ++i) {
        auto body = object();
        setMember(body, "id", stringValue(TypeId::mint("recording").format()));
        setMember(body, "title", stringValue("Rollover track " + std::to_string(i)));
        AdmitCatalogue batch;
        batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
        std::optional<CoreResult<CoreCommandOutcome>> committed;
        auto req = m_owner->submit(m_owner->aliveToken(), CoreCommand{
            "rollover-16-" + std::to_string(i), std::move(batch), {}
        }, [&](CoreResult<CoreCommandOutcome> reply) { committed = std::move(reply); });
        QVERIFY2(req.has_value(), req ? "" : req.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }, 10000));
        QVERIFY2(committed->has_value(), *committed ? "" : committed->error().detail.c_str());

        std::optional<CoreResult<CheckpointOutcome>> done;
        auto cp = checkpoint(*m_owner, m_owner->aliveToken(), folder, CheckpointMode::Rollover,
            [&](CoreResult<CheckpointOutcome> reply) { done = std::move(reply); });
        QVERIFY2(cp.has_value(), cp ? "" : cp.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return done.has_value(); }, 20000));
        QVERIFY2(done->has_value(), *done ? "" : done->error().detail.c_str());
        if (i == 16) {
            QCOMPARE((*done)->manifest.segments.size(), std::size_t(1));
        }
    }

    const fs::path scratchDir = fs::path(QFile::encodeName(QDir(m_root).filePath(u"XDG_CACHE_HOME"_s)).constData())
        / "muzaiten" / "checkpoint-scratch";
    QVERIFY(fs::is_directory(scratchDir));
    int remaining = 0;
    for (const auto &entry : fs::directory_iterator(scratchDir)) {
        Q_UNUSED(entry);
        ++remaining;
    }
    QCOMPARE(remaining, 0);

    const auto scan = discoverCheckpoints(folder);
    QVERIFY2(scan.has_value(), scan ? "" : scan.error().detail.c_str());
    QCOMPARE(scan->lineages.size(), std::size_t(1));
    QCOMPARE(scan->lineages.front().current, CheckpointRecoveryLineage::Current::Verified);
}

// Companion UI configuration snapshots round-trip config, layouts, skins and
// umber workspace state with private 0700/0600 permissions, deterministic
// manifest digests, stale-file cleanup and live checkpoint publication.
void RecoveryDirectoryTest::uiConfigSnapshotRoundTripAndStaleCleanup()
{
    const QDir area(QDir(m_root).filePath(u"ui-config-roundtrip"_s));
    QVERIFY(QDir().mkpath(area.path()));

    const auto source = makeTestProfile(area.filePath(u"source"_s));
    const auto target = makeTestProfile(area.filePath(u"target"_s));
    const QString recoveryDir = area.filePath(u"recovery"_s);
    QCOMPARE(::mkdir(QFile::encodeName(recoveryDir).constData(), 0700U), 0);

    const QByteArray confBytes = QByteArrayLiteral("[ui]\ntheme=dark\n");
    const QByteArray layoutBytes = QByteArrayLiteral("layout-v1\0binary-safe\n");
    const QByteArray jsonLayoutBytes = QByteArrayLiteral("{\"pane\":\"tracks\"}\n");
    const QByteArray skinBytes = QByteArrayLiteral("accent=#ff8800\n");
    const QByteArray workspaceBytes = QByteArrayLiteral("{\"split\":0.42}\n");

    QVERIFY(writeFileBytes(qstr(source.config) + u"/muzaiten.conf"_s, confBytes, 0644U));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/layouts/mine.layout"_s, layoutBytes, 0644U));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/layouts/extra.json"_s, jsonLayoutBytes, 0644U));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/layouts/ignored.txt"_s, QByteArrayLiteral("skip"), 0644U));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/skins/custom.skin"_s, skinBytes, 0644U));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/skins/readme.md"_s, QByteArrayLiteral("skip"), 0644U));
    QVERIFY(writeFileBytes(qstr(source.state) + u"/umber/workspace.state"_s, workspaceBytes, 0600U));

    std::string err;
    QVERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir.toStdString(), &err), err.c_str());
    QVERIFY(err.empty());

    const QString uiRoot = recoveryDir + u"/ui-config"_s;
    for (const auto &dirPath : {uiRoot, uiRoot + u"/config"_s, uiRoot + u"/config/layouts"_s,
                                uiRoot + u"/config/skins"_s, uiRoot + u"/state"_s, uiRoot + u"/state/umber"_s}) {
        QVERIFY2(hasExactMode(dirPath, 0700U, true), qPrintable(dirPath));
    }

    const QString manifestPath = uiRoot + u"/manifest.json"_s;
    const QStringList expectedRel{
        u"config/layouts/extra.json"_s,
        u"config/layouts/mine.layout"_s,
        u"config/muzaiten.conf"_s,
        u"config/skins/custom.skin"_s,
        u"state/umber/workspace.state"_s,
    };
    const QList<QByteArray> expectedPayload{jsonLayoutBytes, layoutBytes, confBytes, skinBytes, workspaceBytes};

    QVERIFY(hasExactMode(manifestPath, 0600U, false));
    for (const auto &rel : expectedRel) {
        QVERIFY2(hasExactMode(uiRoot + u"/"_s + rel, 0600U, false), qPrintable(rel));
    }
    QVERIFY(!QFileInfo::exists(uiRoot + u"/config/layouts/ignored.txt"_s));
    QVERIFY(!QFileInfo::exists(uiRoot + u"/config/skins/readme.md"_s));

    const QJsonObject manifest = QJsonDocument::fromJson(readFileBytes(manifestPath)).object();
    QCOMPARE(manifest.value(u"schema"_s).toString(), u"muzaiten-ui-config-snapshot/1"_s);
    const QJsonArray files = manifest.value(u"files"_s).toArray();
    QCOMPARE(files.size(), expectedRel.size());
    for (qsizetype i = 0; i < expectedRel.size(); ++i) {
        const QJsonObject item = files.at(i).toObject();
        QCOMPARE(item.value(u"rel"_s).toString(), expectedRel.at(i));
        QCOMPARE(item.value(u"size"_s).toInteger(-1), static_cast<qint64>(expectedPayload.at(i).size()));
        QCOMPARE(item.value(u"sha256"_s).toString(), hexSha256(expectedPayload.at(i)));
    }

    QVERIFY2(RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), target, &err), err.c_str());
    QVERIFY(err.empty());

    QCOMPARE(readFileBytes(qstr(target.config) + u"/muzaiten.conf"_s), confBytes);
    QCOMPARE(readFileBytes(qstr(target.config) + u"/layouts/mine.layout"_s), layoutBytes);
    QCOMPARE(readFileBytes(qstr(target.config) + u"/layouts/extra.json"_s), jsonLayoutBytes);
    QCOMPARE(readFileBytes(qstr(target.config) + u"/skins/custom.skin"_s), skinBytes);
    QCOMPARE(readFileBytes(qstr(target.state) + u"/umber/workspace.state"_s), workspaceBytes);
    for (const auto &restoredDir : {qstr(target.config), qstr(target.config) + u"/layouts"_s, qstr(target.config) + u"/skins"_s,
                                    qstr(target.state), qstr(target.state) + u"/umber"_s}) {
        QVERIFY2(hasExactMode(restoredDir, 0700U, true), qPrintable(restoredDir));
    }
    for (const auto &restoredFile : {qstr(target.config) + u"/muzaiten.conf"_s, qstr(target.config) + u"/layouts/mine.layout"_s,
                                     qstr(target.config) + u"/layouts/extra.json"_s, qstr(target.config) + u"/skins/custom.skin"_s,
                                     qstr(target.state) + u"/umber/workspace.state"_s}) {
        QVERIFY2(hasExactMode(restoredFile, 0600U, false), qPrintable(restoredFile));
    }

    // Removing files from the source profile prunes stale snapshot files and empty directories.
    const QByteArray updatedConf = QByteArrayLiteral("[ui]\ntheme=light\n");
    QVERIFY(QFile::remove(qstr(source.config) + u"/layouts/extra.json"_s));
    QVERIFY(QFile::remove(qstr(source.config) + u"/skins/custom.skin"_s));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/muzaiten.conf"_s, updatedConf, 0644U));
    QVERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir.toStdString(), &err), err.c_str());

    QVERIFY(!QFileInfo::exists(uiRoot + u"/config/layouts/extra.json"_s));
    QVERIFY(!QFileInfo::exists(uiRoot + u"/config/skins/custom.skin"_s));
    QVERIFY(!QFileInfo::exists(uiRoot + u"/config/skins"_s));
    const QJsonArray prunedFiles = QJsonDocument::fromJson(readFileBytes(manifestPath)).object()
        .value(u"files"_s).toArray();
    QCOMPARE(prunedFiles.size(), qsizetype(3));
    QCOMPARE(prunedFiles.at(0).toObject().value(u"rel"_s).toString(), u"config/layouts/mine.layout"_s);
    QCOMPARE(prunedFiles.at(1).toObject().value(u"rel"_s).toString(), u"config/muzaiten.conf"_s);
    QCOMPARE(prunedFiles.at(1).toObject().value(u"sha256"_s).toString(), hexSha256(updatedConf));
    QCOMPARE(prunedFiles.at(2).toObject().value(u"rel"_s).toString(), u"state/umber/workspace.state"_s);

    // A live verified checkpoint run also publishes the companion ui-config snapshot.
    const QString liveLayout = qstr(m_profile.config) + u"/layouts/live.layout"_s;
    const QByteArray livePayload = QByteArrayLiteral("live-checkpoint-layout");
    QVERIFY(writeFileBytes(liveLayout, livePayload, 0600U));
    struct CleanupLiveConfig {
        QString configDir;
        ~CleanupLiveConfig() { QDir(configDir).removeRecursively(); }
    } cleanupLive{qstr(m_profile.config)};

    const QString liveParent = area.filePath(u"live-parent"_s);
    QVERIFY(QDir().mkpath(liveParent));
    RecoveryFolder recovery(*m_owner, m_profile);
    const std::string chosen = recovery.choose(liveParent.toStdString());
    QVERIFY2(chosen.empty(), chosen.c_str());
    QVERIFY(QTest::qWaitFor([&] { return muzaiten::jsonqt::boolField(recovery.status(), "current"); }, 15000));

    const QString liveManifestPath = child(liveParent) + u"/ui-config/manifest.json"_s;
    QVERIFY(hasExactMode(liveManifestPath, 0600U, false));
    const QJsonArray liveFiles = QJsonDocument::fromJson(readFileBytes(liveManifestPath)).object()
        .value(u"files"_s).toArray();
    QCOMPARE(liveFiles.size(), qsizetype(1));
    QCOMPARE(liveFiles.at(0).toObject().value(u"rel"_s).toString(), u"config/layouts/live.layout"_s);
    QCOMPARE(liveFiles.at(0).toObject().value(u"sha256"_s).toString(), hexSha256(livePayload));
}

// Tampering with any snapshot file or manifest entry must fail verification
// cleanly before any target destination file is overwritten.
void RecoveryDirectoryTest::uiConfigRestoreDetectsCorruptionWithoutOverwriting()
{
    const QDir area(QDir(m_root).filePath(u"ui-config-corrupt"_s));
    QVERIFY(QDir().mkpath(area.path()));

    const auto source = makeTestProfile(area.filePath(u"source"_s));
    const auto target = makeTestProfile(area.filePath(u"target"_s));
    const QString recoveryDir = area.filePath(u"recovery"_s);
    QCOMPARE(::mkdir(QFile::encodeName(recoveryDir).constData(), 0700U), 0);

    const QByteArray skinBytes = QByteArrayLiteral("accent=#112233\n");
    QVERIFY(writeFileBytes(qstr(source.config) + u"/muzaiten.conf"_s, QByteArrayLiteral("fresh-conf\n")));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/layouts/mine.layout"_s, QByteArrayLiteral("fresh-layout\n")));
    QVERIFY(writeFileBytes(qstr(source.config) + u"/skins/custom.skin"_s, skinBytes));
    QVERIFY(writeFileBytes(qstr(source.state) + u"/umber/workspace.state"_s, QByteArrayLiteral("fresh-state\n")));

    std::string err;
    QVERIFY2(RecoveryFolder::snapshotUiConfig(source, recoveryDir.toStdString(), &err), err.c_str());

    const QByteArray sentinelConf = QByteArrayLiteral("sentinel-conf\n");
    const QByteArray sentinelState = QByteArrayLiteral("sentinel-state\n");
    QVERIFY(writeFileBytes(qstr(target.config) + u"/muzaiten.conf"_s, sentinelConf));
    QVERIFY(writeFileBytes(qstr(target.state) + u"/umber/workspace.state"_s, sentinelState));

    const QString snapshotSkin = recoveryDir + u"/ui-config/config/skins/custom.skin"_s;
    QByteArray tampered = skinBytes;
    tampered[0] = 'X';
    QVERIFY(writeFileBytes(snapshotSkin, tampered, 0600U));

    QVERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), target, &err));
    QVERIFY2(err.contains("checksum"), err.c_str());
    QCOMPARE(readFileBytes(qstr(target.config) + u"/muzaiten.conf"_s), sentinelConf);
    QCOMPARE(readFileBytes(qstr(target.state) + u"/umber/workspace.state"_s), sentinelState);
    QVERIFY(!QFileInfo::exists(qstr(target.config) + u"/layouts/mine.layout"_s));
    QVERIFY(!QFileInfo::exists(qstr(target.config) + u"/skins/custom.skin"_s));

    // Restore valid skin bytes and test unsupported manifest schema and duplicate entries.
    QVERIFY(writeFileBytes(snapshotSkin, skinBytes, 0600U));
    const QString manifestPath = recoveryDir + u"/ui-config/manifest.json"_s;
    const QByteArray originalManifest = readFileBytes(manifestPath);

    QJsonObject badSchema = QJsonDocument::fromJson(originalManifest).object();
    badSchema.insert(u"schema"_s, u"muzaiten-ui-config-snapshot/99"_s);
    QVERIFY(writeFileBytes(manifestPath, QJsonDocument(badSchema).toJson(QJsonDocument::Indented), 0600U));
    QVERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), target, &err));
    QVERIFY2(err.contains("schema"), err.c_str());
    QCOMPARE(readFileBytes(qstr(target.config) + u"/muzaiten.conf"_s), sentinelConf);

    QJsonObject duplicate = QJsonDocument::fromJson(originalManifest).object();
    QJsonArray dupFiles = duplicate.value(u"files"_s).toArray();
    dupFiles.append(dupFiles.at(0));
    duplicate.insert(u"files"_s, dupFiles);
    QVERIFY(writeFileBytes(manifestPath, QJsonDocument(duplicate).toJson(QJsonDocument::Indented), 0600U));
    QVERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), target, &err));
    QVERIFY2(err.contains("Duplicate"), err.c_str());
    QCOMPARE(readFileBytes(qstr(target.config) + u"/muzaiten.conf"_s), sentinelConf);
}

// Symlinks, path traversal components, non-regular entries and oversized files
// are rejected on both export and restore without modifying destinations.
void RecoveryDirectoryTest::uiConfigRejectsSymlinksTraversalAndNonRegular()
{
    const QDir area(QDir(m_root).filePath(u"ui-config-unsafe"_s));
    QVERIFY(QDir().mkpath(area.path()));

    const QString outsideDir = area.filePath(u"outside"_s);
    const QString outsideFile = outsideDir + u"/secret.txt"_s;
    const QByteArray outsideBytes = QByteArrayLiteral("outside-secret");
    QVERIFY(writeFileBytes(outsideFile, outsideBytes, 0600U));

    const QString recoveryDir = area.filePath(u"recovery"_s);
    QCOMPARE(::mkdir(QFile::encodeName(recoveryDir).constData(), 0700U), 0);
    QVERIFY(QDir().mkpath(area.filePath(u"sub"_s)));

    std::string err;

    // 1. Export traversal checks.
    const auto cleanSource = makeTestProfile(area.filePath(u"clean-source"_s));
    QVERIFY(writeFileBytes(qstr(cleanSource.config) + u"/muzaiten.conf"_s, QByteArrayLiteral("ok=1\n")));
    QVERIFY(!RecoveryFolder::snapshotUiConfig(cleanSource, area.filePath(u"sub/../recovery"_s).toStdString(), &err));
    QVERIFY(!err.empty());

    AppPaths::Profile traversalSource = cleanSource;
    traversalSource.config = area.filePath(u"sub/../clean-source/config"_s).toStdString();
    QVERIFY(!RecoveryFolder::snapshotUiConfig(traversalSource, recoveryDir.toStdString(), &err));
    QVERIFY(!err.empty());

    // 2. Export symlinked muzaiten.conf.
    const auto symConf = makeTestProfile(area.filePath(u"sym-conf"_s));
    QVERIFY(QDir().mkpath(qstr(symConf.config)));
    QVERIFY(makeLink(outsideFile, qstr(symConf.config) + u"/muzaiten.conf"_s));
    QVERIFY(!RecoveryFolder::snapshotUiConfig(symConf, recoveryDir.toStdString(), &err));
    QVERIFY2(err.contains("symbolic link"), err.c_str());

    // 3. Export symlinked layouts directory.
    const auto symLayoutsDir = makeTestProfile(area.filePath(u"sym-layouts-dir"_s));
    QVERIFY(QDir().mkpath(qstr(symLayoutsDir.config)));
    QVERIFY(makeLink(outsideDir, qstr(symLayoutsDir.config) + u"/layouts"_s));
    QVERIFY(!RecoveryFolder::snapshotUiConfig(symLayoutsDir, recoveryDir.toStdString(), &err));
    QVERIFY2(err.contains("symbolic link"), err.c_str());

    // 4. Export symlinked layout file.
    const auto symLayoutFile = makeTestProfile(area.filePath(u"sym-layout-file"_s));
    QVERIFY(QDir().mkpath(qstr(symLayoutFile.config) + u"/layouts"_s));
    QVERIFY(makeLink(outsideFile, qstr(symLayoutFile.config) + u"/layouts/evil.layout"_s));
    QVERIFY(!RecoveryFolder::snapshotUiConfig(symLayoutFile, recoveryDir.toStdString(), &err));
    QVERIFY2(err.contains("symbolic link"), err.c_str());

    // 5. Export non-regular entry (directory with .skin suffix).
    const auto dirSkin = makeTestProfile(area.filePath(u"dir-skin"_s));
    QVERIFY(QDir().mkpath(qstr(dirSkin.config) + u"/skins/folder.skin"_s));
    QVERIFY(!RecoveryFolder::snapshotUiConfig(dirSkin, recoveryDir.toStdString(), &err));
    QVERIFY2(err.contains("non-regular"), err.c_str());

    // 6. Export symlinked umber/workspace.state.
    const auto symState = makeTestProfile(area.filePath(u"sym-state"_s));
    QVERIFY(QDir().mkpath(qstr(symState.state) + u"/umber"_s));
    QVERIFY(makeLink(outsideFile, qstr(symState.state) + u"/umber/workspace.state"_s));
    QVERIFY(!RecoveryFolder::snapshotUiConfig(symState, recoveryDir.toStdString(), &err));
    QVERIFY2(err.contains("symbolic link"), err.c_str());

    // 7. Export file exceeding the 1 MiB per-file limit.
    const auto hugeSource = makeTestProfile(area.filePath(u"huge-source"_s));
    QVERIFY(writeFileBytes(qstr(hugeSource.config) + u"/layouts/huge.layout"_s,
                           QByteArray(qsizetype{1024 * 1024 + 1}, 'a')));
    QVERIFY(!RecoveryFolder::snapshotUiConfig(hugeSource, recoveryDir.toStdString(), &err));
    QVERIFY2(err.contains("maximum"), err.c_str());

    // Seed a valid snapshot for restore-side rejection checks.
    QVERIFY(writeFileBytes(qstr(cleanSource.state) + u"/umber/workspace.state"_s, QByteArrayLiteral("ws=1\n")));
    QVERIFY2(RecoveryFolder::snapshotUiConfig(cleanSource, recoveryDir.toStdString(), &err), err.c_str());

    // 8. Restore rejects traversal paths in manifest.json.
    const QString manifestPath = recoveryDir + u"/ui-config/manifest.json"_s;
    const QByteArray validManifest = readFileBytes(manifestPath);
    for (const QString &badRel : {u"../escape.conf"_s, u"config/layouts/../skins/a.skin"_s, u"/etc/passwd"_s}) {
        const QJsonObject badManifest{
            {u"schema"_s, u"muzaiten-ui-config-snapshot/1"_s},
            {u"files"_s, QJsonArray{QJsonObject{
                {u"rel"_s, badRel},
                {u"size"_s, 4},
                {u"sha256"_s, hexSha256(QByteArrayLiteral("test"))},
            }}},
        };
        QVERIFY(writeFileBytes(manifestPath, QJsonDocument(badManifest).toJson(QJsonDocument::Indented), 0600U));
        const auto unusedTarget = makeTestProfile(area.filePath(u"unused-target"_s));
        QVERIFY2(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), unusedTarget, &err), qPrintable(badRel));
        QVERIFY2(err.contains("disallowed"), err.c_str());
    }
    QVERIFY(writeFileBytes(manifestPath, validManifest, 0600U));

    // 9. Restore rejects a symlink planted inside ui-config/.
    const QString snapConf = recoveryDir + u"/ui-config/config/muzaiten.conf"_s;
    const QByteArray savedSnapConf = readFileBytes(snapConf);
    QVERIFY(QFile::remove(snapConf));
    QVERIFY(makeLink(outsideFile, snapConf));
    const auto symSnapTarget = makeTestProfile(area.filePath(u"sym-snap-target"_s));
    QVERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), symSnapTarget, &err));
    QVERIFY2(err.contains("symbolic link"), err.c_str());
    QVERIFY(QFile::remove(snapConf));
    QVERIFY(writeFileBytes(snapConf, savedSnapConf, 0600U));

    // 10. Restore rejects a symlinked target subdirectory before overwriting earlier files.
    const auto linkedTargetDir = makeTestProfile(area.filePath(u"linked-target-dir"_s));
    const QByteArray keepMe = QByteArrayLiteral("keep-me\n");
    QVERIFY(writeFileBytes(qstr(linkedTargetDir.config) + u"/muzaiten.conf"_s, keepMe));
    QVERIFY(QDir().mkpath(qstr(linkedTargetDir.state)));
    QVERIFY(makeLink(outsideDir, qstr(linkedTargetDir.state) + u"/umber"_s));
    QVERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), linkedTargetDir, &err));
    QVERIFY2(err.contains("symbolic link"), err.c_str());
    QCOMPARE(readFileBytes(qstr(linkedTargetDir.config) + u"/muzaiten.conf"_s), keepMe);
    QVERIFY(!QFileInfo::exists(outsideDir + u"/workspace.state"_s));

    // 11. Restore rejects a symlinked target file without modifying its link target.
    const auto linkedTargetFile = makeTestProfile(area.filePath(u"linked-target-file"_s));
    QVERIFY(QDir().mkpath(qstr(linkedTargetFile.config)));
    QVERIFY(makeLink(outsideFile, qstr(linkedTargetFile.config) + u"/muzaiten.conf"_s));
    QVERIFY(!RecoveryFolder::restoreUiConfigSnapshot(recoveryDir.toStdString(), linkedTargetFile, &err));
    QVERIFY2(err.contains("symbolic link"), err.c_str());
    QCOMPARE(readFileBytes(outsideFile), outsideBytes);
}

// Absent or empty UI configuration directories produce a valid empty manifest
// and restore cleanly as a no-op.
void RecoveryDirectoryTest::uiConfigEmptyAndAbsentDirectoriesSucceed()
{
    const QDir area(QDir(m_root).filePath(u"ui-config-empty"_s));
    QVERIFY(QDir().mkpath(area.path()));

    std::string err;

    // Absent config and state directories.
    const auto absentSource = makeTestProfile(area.filePath(u"absent-source"_s));
    const auto absentTarget = makeTestProfile(area.filePath(u"absent-target"_s));
    const QString recoveryA = area.filePath(u"recovery-absent"_s);
    QCOMPARE(::mkdir(QFile::encodeName(recoveryA).constData(), 0700U), 0);

    QVERIFY2(RecoveryFolder::snapshotUiConfig(absentSource, recoveryA.toStdString(), &err), err.c_str());
    QVERIFY(err.empty());
    const QString manifestA = recoveryA + u"/ui-config/manifest.json"_s;
    QVERIFY(hasExactMode(recoveryA + u"/ui-config"_s, 0700U, true));
    QVERIFY(hasExactMode(manifestA, 0600U, false));
    const QJsonObject objA = QJsonDocument::fromJson(readFileBytes(manifestA)).object();
    QCOMPARE(objA.value(u"schema"_s).toString(), u"muzaiten-ui-config-snapshot/1"_s);
    QVERIFY(objA.value(u"files"_s).isArray());
    QCOMPARE(objA.value(u"files"_s).toArray().size(), qsizetype(0));
    QVERIFY2(RecoveryFolder::restoreUiConfigSnapshot(recoveryA.toStdString(), absentTarget, &err), err.c_str());
    QVERIFY(err.empty());

    // Existing but empty layouts, skins and umber directories.
    const auto emptySource = makeTestProfile(area.filePath(u"empty-source"_s));
    const auto emptyTarget = makeTestProfile(area.filePath(u"empty-target"_s));
    QVERIFY(QDir().mkpath(qstr(emptySource.config) + u"/layouts"_s));
    QVERIFY(QDir().mkpath(qstr(emptySource.config) + u"/skins"_s));
    QVERIFY(QDir().mkpath(qstr(emptySource.state) + u"/umber"_s));
    const QString recoveryB = area.filePath(u"recovery-empty"_s);
    QCOMPARE(::mkdir(QFile::encodeName(recoveryB).constData(), 0700U), 0);

    QVERIFY2(RecoveryFolder::snapshotUiConfig(emptySource, recoveryB.toStdString(), &err), err.c_str());
    QVERIFY(err.empty());
    const QJsonObject objB = QJsonDocument::fromJson(readFileBytes(recoveryB + u"/ui-config/manifest.json"_s)).object();
    QCOMPARE(objB.value(u"schema"_s).toString(), u"muzaiten-ui-config-snapshot/1"_s);
    QCOMPARE(objB.value(u"files"_s).toArray().size(), qsizetype(0));
    QVERIFY2(RecoveryFolder::restoreUiConfigSnapshot(recoveryB.toStdString(), emptyTarget, &err), err.c_str());
    QVERIFY(err.empty());
}

// Isolated profile containment validates config/layouts, config/skins,
// state/umber, state/umber/workspace.state, cache/artwork-files and cache/umber
// and rejects symlink escapes out of the state root.
void RecoveryDirectoryTest::storeGenerationContainedProfileValidatesUiAndUmberPaths()
{
    const QDir area(QDir(m_root).filePath(u"store-generation-containment"_s));
    const QString isoRoot = area.filePath(u"isolated"_s);
    const QString outside = area.filePath(u"outside"_s);
    const QString outsideFile = outside + u"/escaped-file"_s;
    QVERIFY(QDir().mkpath(isoRoot + u"/data"_s));
    QVERIFY(QDir().mkpath(isoRoot + u"/state/umber"_s));
    QVERIFY(QDir().mkpath(isoRoot + u"/cache/artwork-files"_s));
    QVERIFY(QDir().mkpath(isoRoot + u"/cache/umber"_s));
    QVERIFY(QDir().mkpath(isoRoot + u"/config/layouts"_s));
    QVERIFY(QDir().mkpath(isoRoot + u"/config/skins"_s));
    QVERIFY(writeFileBytes(isoRoot + u"/state/umber/workspace.state"_s, QByteArrayLiteral("ok\n")));
    QVERIFY(writeFileBytes(outsideFile, QByteArrayLiteral("escape\n")));

    const ScopedEnv envStateRoot("MUZAITEN_STATE_ROOT", QFile::encodeName(isoRoot));
    const ScopedEnv envGeneration("MUZAITEN_STORE_GENERATION", {});
    const ScopedEnv envDevState("MUZAITEN_DEV_STATE", {});
    const ScopedEnv envDataDir("MUZAITEN_DATA_DIR", {});
    const ScopedEnv envStateDir("MUZAITEN_STATE_DIR", {});
    const ScopedEnv envCacheDir("MUZAITEN_CACHE_DIR", {});
    const ScopedEnv envConfigDir("MUZAITEN_CONFIG_DIR", {});

    // All real contained paths validate cleanly.
    StoreGeneration::select().checkIsolatedProfile();

    struct EscapeCase {
        QString relPath;
        bool isFile;
    };
    const EscapeCase cases[] = {
        {u"config/layouts"_s, false},
        {u"config/skins"_s, false},
        {u"state/umber"_s, false},
        {u"state/umber/workspace.state"_s, true},
        {u"cache/artwork-files"_s, false},
        {u"cache/umber"_s, false},
    };
    for (const auto &item : cases) {
        const QString fullPath = isoRoot + u"/"_s + item.relPath;
        if (item.isFile) {
            QVERIFY(QFile::remove(fullPath));
            QVERIFY(makeLink(outsideFile, fullPath));
        } else {
            QVERIFY(QDir(fullPath).removeRecursively());
            QVERIFY(makeLink(outside, fullPath));
        }

        bool refused = false;
        try {
            StoreGeneration::select().checkIsolatedProfile();
        } catch (const StoreGeneration::Refusal &) {
            refused = true;
        }
        QVERIFY2(refused, qPrintable(item.relPath));

        QVERIFY(QFile::remove(fullPath));
        if (item.isFile) {
            QVERIFY(writeFileBytes(fullPath, QByteArrayLiteral("ok\n")));
        } else {
            QVERIFY(QDir().mkpath(fullPath));
            if (item.relPath == u"state/umber"_s) {
                QVERIFY(writeFileBytes(isoRoot + u"/state/umber/workspace.state"_s, QByteArrayLiteral("ok\n")));
            }
        }
    }

    StoreGeneration::select().checkIsolatedProfile();
}

QTEST_GUILESS_MAIN(RecoveryDirectoryTest)
#include "test_recovery_directory.moc"
