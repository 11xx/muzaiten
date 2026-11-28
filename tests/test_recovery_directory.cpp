#include "app/RecoveryFolder.h"
#include "domain/Checkpoint.h"
#include "domain/ProcessCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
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
    m_profile = {installation.path(), installation.filePath(u"data"_s), installation.filePath(u"state"_s),
        installation.filePath(u"cache"_s), installation.filePath(u"config"_s)};
    QCOMPARE(::mkdir(QFile::encodeName(m_profile.root).constData(), 0700), 0);
    QCOMPARE(::mkdir(QFile::encodeName(m_profile.state).constData(), 0700), 0);
    const auto pair = HistoryPath::checked(m_profile, GenerationId::mint());
    QVERIFY2(pair.has_value(), pair ? "" : pair.error().detail.c_str());
    m_owner = muzaiten::test::makeProcessCoordinator(*pair, DomainOpen::InitializePair,
        [this](CoreResult<void> ready) { m_ready = std::move(ready); });
    QVERIFY(QTest::qWaitFor([this] { return m_ready.has_value(); }, 10000));
    QVERIFY2(m_ready->has_value(), *m_ready ? "" : m_ready->error().detail.c_str());
    QVERIFY(m_owner->identity());
    m_choiceFile = QDir(m_profile.state).filePath(u"recovery-%1.json"_s.arg(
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

    RecoveryFolder recovery(*m_owner, m_profile, nullptr);
    const auto message = recovery.choose(area.path() + u"/"_s + selection);
    QVERIFY2(message.isEmpty(), qPrintable(message));
    const auto destination = child(parent);
    QCOMPARE(recovery.status().value(u"folder"_s).toString(), destination);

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
    QCOMPARE(saved.value(u"stateDirectory"_s).toString(), m_profile.state);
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
    QVERIFY(makeLink(m_profile.state, stateAlias));
    const auto ordinary = AppPaths::ordinaryProfile().data;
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

    RecoveryFolder recovery(*m_owner, m_profile, nullptr);
    const auto accepted = recovery.choose(area.path());
    QVERIFY2(accepted.isEmpty(), qPrintable(accepted));
    QFile choice(m_choiceFile);
    QVERIFY(choice.open(QIODevice::ReadOnly));
    const auto before = choice.readAll();
    choice.close();

    for (const auto &parent : {missing, dangling + u"/"_s, regular})
        QVERIFY(recovery.choose(parent).contains(u"another existing directory"_s));
    for (const auto &parent : {m_profile.state, stateAlias, ordinaryAlias})
        QVERIFY(recovery.choose(parent).contains(u"outside application"_s));
    for (const auto &parent : {linkedChild, danglingChild})
        QVERIFY(recovery.choose(parent).contains(u"symbolic link"_s));
    QVERIFY(recovery.choose(sharedChild).contains(u"private directory owned by you"_s));
    QVERIFY(recovery.choose(badMarker).contains(u"identity is missing or invalid"_s));
    QVERIFY(recovery.choose(linkedMarker).contains(u"Cannot safely read the recovery identity file"_s));

    QCOMPARE(recovery.status().value(u"folder"_s).toString(), child(area.path()));
    QVERIFY(choice.open(QIODevice::ReadOnly));
    QCOMPARE(choice.readAll(), before);
    for (const auto &path : {child(m_profile.state), child(ordinary), marker(real), missing, marker(child(sharedChild))})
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
        RecoveryFolder recovery(*m_owner, m_profile, nullptr);
        const auto message = recovery.choose(link);
        QVERIFY2(message.isEmpty(), qPrintable(message));
    }
    QVERIFY(QFile::remove(link));
    QVERIFY(makeLink(other, link));

    RecoveryFolder reopened(*m_owner, m_profile, nullptr);
    const auto saved = child(original);
    reopened.retry();
    QCOMPARE(reopened.status().value(u"folder"_s).toString(), saved);
    QVERIFY(!reopened.status().value(u"unavailable"_s).toBool());
    QVERIFY(!QFileInfo::exists(child(other)));

    QVERIFY(QDir().rename(saved, area.filePath(u"retired"_s)));
    QCOMPARE(::mkdir(QFile::encodeName(saved).constData(), 0700), 0);
    QVERIFY(writeMarker(saved, QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1()));
    reopened.retry();
    const auto status = reopened.status();
    QVERIFY(status.value(u"unavailable"_s).toBool());
    QVERIFY(status.value(u"error"_s).toString().contains(u"was replaced"_s));
    QVERIFY(!status.value(u"busy"_s).toBool());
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
        auto req = m_owner->submit(m_owner.get(), CoreCommand{
            "pub-mut-" + std::string(suffix), std::move(batch), {}
        }, [&](CoreResult<CoreCommandOutcome> reply) { done = std::move(reply); });
        QVERIFY2(req.has_value(), req ? "" : req.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return done.has_value(); }, 10000));
        QVERIFY2(done->has_value(), *done ? "" : done->error().detail.c_str());
    };

    const auto runCheckpoint = [&](const fs::path &folder, CheckpointProgress progress,
                                   std::optional<CoreResult<CheckpointOutcome>> &done) {
        done.reset();
        auto req = checkpoint(*m_owner, m_owner.get(), folder, CheckpointMode::Advance,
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

    RecoveryFolder recovery(*m_owner, m_profile, nullptr);
    const auto chosen = recovery.choose(area.path());
    QVERIFY2(chosen.isEmpty(), qPrintable(chosen));
    QVERIFY(QTest::qWaitFor([&] { return recovery.status().value(u"current"_s).toBool(); }, 15000));

    const fs::path folder = fs::path(QFile::encodeName(recovery.status().value(u"folder"_s).toString()).constData());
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
        return !s.value(u"busy"_s).toBool() && !s.value(u"error"_s).toString().isEmpty();
    }, 15000));
    QVERIFY(!recovery.status().value(u"current"_s).toBool());

    int busyTransitions = 0;
    QObject::connect(&recovery, &RecoveryFolder::changed, &recovery, [&] {
        if (recovery.status().value(u"busy"_s).toBool()) ++busyTransitions;
    });

    // Advance the store: observe() should report newer work without restarting
    // the failing checkpoint job automatically.
    auto body = object();
    setMember(body, "id", stringValue(TypeId::mint("recording").format()));
    setMember(body, "title", stringValue("Paused retry check"));
    AdmitCatalogue batch;
    batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
    std::optional<CoreResult<CoreCommandOutcome>> done;
    auto req = m_owner->submit(m_owner.get(), CoreCommand{"pause-retry-1", std::move(batch), {}},
        [&](CoreResult<CoreCommandOutcome> reply) { done = std::move(reply); });
    QVERIFY(req.has_value());
    QVERIFY(QTest::qWaitFor([&] { return done.has_value(); }, 10000));
    QVERIFY(done->has_value());
    QTest::qWait(2600);
    QCOMPARE(busyTransitions, 0);
    QVERIFY(recovery.status().value(u"newer"_s).toBool());

    // Removing the corrupt manifest and invoking explicit retry recovers cleanly.
    std::error_code ec;
    fs::remove(manifestPath, ec);
    QVERIFY(!ec);
    recovery.retry();
    QVERIFY(QTest::qWaitFor([&] { return recovery.status().value(u"current"_s).toBool(); }, 15000));
    QVERIFY(recovery.status().value(u"error"_s).toString().isEmpty());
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
        auto req = m_owner->submit(m_owner.get(), CoreCommand{
            "rollover-16-" + std::to_string(i), std::move(batch), {}
        }, [&](CoreResult<CoreCommandOutcome> reply) { committed = std::move(reply); });
        QVERIFY2(req.has_value(), req ? "" : req.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return committed.has_value(); }, 10000));
        QVERIFY2(committed->has_value(), *committed ? "" : committed->error().detail.c_str());

        std::optional<CoreResult<CheckpointOutcome>> done;
        auto cp = checkpoint(*m_owner, m_owner.get(), folder, CheckpointMode::Rollover,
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

QTEST_GUILESS_MAIN(RecoveryDirectoryTest)
#include "test_recovery_directory.moc"
