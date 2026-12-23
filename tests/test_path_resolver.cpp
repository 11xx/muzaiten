#include "fs/LinkRoot.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

class PathResolverTest final : public QObject {
    Q_OBJECT

private slots:
    void localPathResolvesToItself();
    void higherPriorityLinkRootWins();
    void mpdRelativeUriUsesMusicDirectory();
    void writeResolutionPrefersWritableMirror();
    void writeResolutionFailsWithoutWritableCandidate();
    void writeResolutionHonorsLinkRootWritableFlag();
    void readResolutionHonorsLinkRootReadableFlag();
    void rootPrefixMatchesAndReplaces();
    void mpdUriRejectsParentDirectoryTraversal();
    void disabledLinkRootIsIgnored();
};

namespace {

QString touchFile(const QString &path)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return {};
    }
    file.write("x");
    file.close();
    return path;
}

} // namespace

void PathResolverTest::localPathResolvesToItself()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = touchFile(temp.filePath(QStringLiteral("Artist/Album/01.flac")));
    QVERIFY(!path.isEmpty());

    const PathResolution resolution = PathResolver().resolveLocalPath(path.toStdString(), PathUse::Read);
    QCOMPARE(QString::fromStdString(resolution.preferredPath), QDir::cleanPath(path));
    QVERIFY(resolution.exists);
    QVERIFY(resolution.readable);
}

void PathResolverTest::higherPriorityLinkRootWins()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString low = touchFile(temp.filePath(QStringLiteral("low/Artist/Album/01.flac")));
    const QString high = touchFile(temp.filePath(QStringLiteral("high/Artist/Album/01.flac")));
    QVERIFY(!low.isEmpty());
    QVERIFY(!high.isEmpty());

    std::vector<LinkRoot> roots;
    roots.push_back({0, "low", "/gak/music", temp.filePath(QStringLiteral("low")).toStdString(), 10, true, false, true});
    roots.push_back({0, "high", "/gak/music", temp.filePath(QStringLiteral("high")).toStdString(), 100, true, false, true});

    const PathResolution resolution = PathResolver(roots).resolveLocalPath("/gak/music/Artist/Album/01.flac", PathUse::Read);
    QCOMPARE(QString::fromStdString(resolution.preferredPath), QDir::cleanPath(high));
}

void PathResolverTest::mpdRelativeUriUsesMusicDirectory()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = touchFile(temp.filePath(QStringLiteral("music/Artist/Album/02.flac")));
    QVERIFY(!path.isEmpty());

    const PathResolution resolution = PathResolver().resolveMpdUri("Artist/Album/02.flac", temp.filePath(QStringLiteral("music")).toStdString(), PathUse::Read);
    QCOMPARE(QString::fromStdString(resolution.preferredPath), QDir::cleanPath(path));
}

void PathResolverTest::writeResolutionPrefersWritableMirror()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString readOnlyPath = touchFile(temp.filePath(QStringLiteral("readonly/Artist/Album/03.flac")));
    const QString writablePath = touchFile(temp.filePath(QStringLiteral("writable/Artist/Album/03.flac")));
    QVERIFY(!readOnlyPath.isEmpty());
    QVERIFY(!writablePath.isEmpty());

    QFile(readOnlyPath).setPermissions(QFile::ReadOwner | QFile::ReadUser | QFile::ReadGroup | QFile::ReadOther);

    std::vector<LinkRoot> roots;
    roots.push_back({0, "writable", "/gak/music", temp.filePath(QStringLiteral("writable")).toStdString(), 100, true, true, true});
    roots.push_back({0, "readonly", "/gak/music", temp.filePath(QStringLiteral("readonly")).toStdString(), 50, true, false, true});

    const PathResolution resolution = PathResolver(roots).resolveMpdUri("Artist/Album/03.flac", "/gak/music", PathUse::Write);
    QCOMPARE(QString::fromStdString(resolution.preferredPath), QDir::cleanPath(writablePath));
    QVERIFY(resolution.writable);
}

void PathResolverTest::writeResolutionFailsWithoutWritableCandidate()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = touchFile(temp.filePath(QStringLiteral("readonly/Artist/Album/04.flac")));
    QVERIFY(!path.isEmpty());
    QFile(path).setPermissions(QFile::ReadOwner | QFile::ReadUser | QFile::ReadGroup | QFile::ReadOther);

    std::vector<LinkRoot> roots;
    roots.push_back({0, "readonly", "/gak/music", temp.filePath(QStringLiteral("readonly")).toStdString(), 100, true, false, true});

    const PathResolution resolution = PathResolver(roots).resolveMpdUri("Artist/Album/04.flac", "/gak/music", PathUse::Write);
    QVERIFY(resolution.preferredPath.empty());
    QVERIFY(!resolution.failureReason.empty());
}

void PathResolverTest::writeResolutionHonorsLinkRootWritableFlag()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    // File has OS write permissions, but its LinkRoot marks writable = false.
    const QString mirrorPath = touchFile(temp.filePath(QStringLiteral("ro-root/Artist/Album/06.flac")));
    QVERIFY(!mirrorPath.isEmpty());
    QVERIFY(QFileInfo(mirrorPath).isWritable());

    std::vector<LinkRoot> roots;
    roots.push_back({0, "ro-root", "/gak/music",
                     temp.filePath(QStringLiteral("ro-root")).toStdString(), 100, true, false, true});

    const PathResolution resolution = PathResolver(roots).resolveMpdUri(
        "Artist/Album/06.flac", "/gak/music", PathUse::Write);
    QVERIFY(resolution.preferredPath.empty());
    const std::string cleanMirror = QDir::cleanPath(mirrorPath).toStdString();
    QVERIFY(std::find(resolution.candidates.begin(), resolution.candidates.end(), cleanMirror) == resolution.candidates.end());
}

void PathResolverTest::readResolutionHonorsLinkRootReadableFlag()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    // File has OS read permissions, but its LinkRoot marks readable = false.
    const QString writeOnlyMirror = touchFile(temp.filePath(QStringLiteral("wo-root/Artist/Album/07.flac")));
    QVERIFY(!writeOnlyMirror.isEmpty());
    QVERIFY(QFileInfo(writeOnlyMirror).isReadable());

    std::vector<LinkRoot> roots;
    roots.push_back({0, "wo-root", "/gak/music",
                     temp.filePath(QStringLiteral("wo-root")).toStdString(), 100, false, true, true});

    const PathResolution readRes = PathResolver(roots).resolveMpdUri(
        "Artist/Album/07.flac", "/gak/music", PathUse::Read);
    QVERIFY(readRes.preferredPath.empty());
    const std::string cleanMirror = QDir::cleanPath(writeOnlyMirror).toStdString();
    QVERIFY(std::find(readRes.candidates.begin(), readRes.candidates.end(), cleanMirror) == readRes.candidates.end());

    const PathResolution writeRes = PathResolver(roots).resolveMpdUri(
        "Artist/Album/07.flac", "/gak/music", PathUse::Write);
    QCOMPARE(QString::fromStdString(writeRes.preferredPath), QDir::cleanPath(writeOnlyMirror));
}

void PathResolverTest::rootPrefixMatchesAndReplaces()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString mirror = touchFile(temp.filePath(QStringLiteral("mirror/music/song.flac")));
    QVERIFY(!mirror.isEmpty());

    std::vector<LinkRoot> roots;
    roots.push_back({0, "root", "/",
                     temp.filePath(QStringLiteral("mirror")).toStdString(), 100, true, false, true});

    const PathResolution res = PathResolver(roots).resolveLocalPath(
        "/music/song.flac", PathUse::Read);
    QCOMPARE(QString::fromStdString(res.preferredPath), QDir::cleanPath(mirror));
}

void PathResolverTest::mpdUriRejectsParentDirectoryTraversal()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString secret = touchFile(temp.filePath(QStringLiteral("secret.flac")));
    QVERIFY(!secret.isEmpty());
    const QString musicDir = temp.filePath(QStringLiteral("music"));
    QDir().mkpath(musicDir);

    const PathResolution res = PathResolver().resolveMpdUri(
        "../secret.flac", musicDir.toStdString(), PathUse::Read);
    QVERIFY(res.preferredPath.empty());
    QVERIFY(!res.failureReason.empty());
}

void PathResolverTest::disabledLinkRootIsIgnored()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString disabledPath = touchFile(temp.filePath(QStringLiteral("disabled/Artist/Album/05.flac")));
    QVERIFY(!disabledPath.isEmpty());

    std::vector<LinkRoot> roots;
    roots.push_back({0, "disabled", "/gak/music", temp.filePath(QStringLiteral("disabled")).toStdString(), 100, true, false, false});

    const PathResolution resolution = PathResolver(roots).resolveMpdUri("Artist/Album/05.flac", "/gak/music", PathUse::Read);
    QVERIFY(resolution.preferredPath.empty());
    QVERIFY(!resolution.failureReason.empty());
}

QTEST_MAIN(PathResolverTest)
#include "test_path_resolver.moc"
