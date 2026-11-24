#include "app/RecoveryFolder.h"
#include "domain/ProcessCoordinator.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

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

QTEST_GUILESS_MAIN(RecoveryDirectoryTest)
#include "test_recovery_directory.moc"
