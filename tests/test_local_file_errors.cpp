#include "runtime/LocalFileError.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include <cerrno>
#include <optional>
#include <string>
#include <vector>

using namespace Qt::StringLiterals;

class LocalFileErrorTest final : public QObject {
    Q_OBJECT

private slots:
    void unmountedLibraryRootEnoent()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const auto unavailable = [](std::string_view root) {
            return root != "/gak/music";
        };
        const std::string expected = "library folder isn't available (check if the drive or network share is mounted).";
        QCOMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music/album/01.flac", roots, unavailable), expected);
        QCOMPARE(LocalFileError::classifyOpenError(ENOTDIR, "/gak/music/album/01.flac", roots, unavailable), expected);
        QCOMPARE(LocalFileError::formatPlaybackError(1, expected),
                 std::string("Can't play track: library folder isn't available (check if the drive or network share is mounted)."));
    }

    void mountedLibraryRootEnoent()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const auto mounted = [](std::string_view) { return true; };
        const std::string expected = "file not found on disk (moved or deleted).";
        QCOMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music/album/01.flac", roots, mounted), expected);
        QCOMPARE(LocalFileError::classifyOpenError(ENOTDIR, "/gak/music/album/01.flac", roots, mounted), expected);

        // Path outside configured roots (including sibling prefix "/gak/music2") must not blame the root.
        const auto unavailable = [](std::string_view) { return false; };
        QCOMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music2/01.flac", roots, unavailable), expected);
        QCOMPARE(LocalFileError::classifyOpenError(ENOENT, "/tmp/01.flac", roots, unavailable), expected);
        QCOMPARE(LocalFileError::classifyOpenError(ENOENT, "/gak/music/01.flac", std::nullopt, unavailable), expected);
    }

    void permissionDenied()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const auto unavailable = [](std::string_view) { return false; };
        const std::string expected = "permission denied.";
        QCOMPARE(LocalFileError::classifyOpenError(EACCES, "/gak/music/01.flac", roots, unavailable), expected);
        QCOMPARE(LocalFileError::classifyOpenError(EPERM, "/gak/music/01.flac", roots, unavailable), expected);
    }

    void symbolicLinksUnsupported()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        QCOMPARE(LocalFileError::classifyOpenError(ELOOP, "/gak/music/link.flac", roots),
                 std::string("symbolic links aren't supported."));
    }

    void storageOrNetworkUnresponsive()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        const std::string expected = "storage or network share isn't responding.";
        for (const int err : {ESTALE, EHOSTUNREACH, ENETUNREACH, ETIMEDOUT, EIO}) {
            QCOMPARE(LocalFileError::classifyOpenError(err, "/gak/music/01.flac", roots), expected);
        }
    }

    void fallbackAndUnreadableRegularFile()
    {
        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{"/gak/music"};
        QCOMPARE(LocalFileError::classifyOpenError(EINVAL, "/gak/music/01.flac", roots),
                 std::string("file couldn't be opened."));
        QCOMPARE(LocalFileError::unreadableRegularFileReason(),
                 std::string("path isn't a readable audio file."));
    }

    void singularVsPluralFormatting()
    {
        const std::string reason = "permission denied.";
        QCOMPARE(LocalFileError::formatPlaybackError(0, reason), std::string("Can't play track: permission denied."));
        QCOMPARE(LocalFileError::formatPlaybackError(1, reason), std::string("Can't play track: permission denied."));
        QCOMPARE(LocalFileError::formatPlaybackError(2, reason), std::string("Can't play tracks: permission denied."));
        QCOMPARE(LocalFileError::formatPlaybackError(5, reason), std::string("Can't play tracks: permission denied."));

        QCOMPARE(LocalFileError::formatPlaybackError(1, {}), std::string("Can't play track: file isn't available."));
        QCOMPARE(LocalFileError::formatPlaybackError(3, {}),
                 std::string("Can't play tracks: none of the selected files are available."));
    }

    void filesystemRootAvailabilityAndProbe()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());

        const QString absentRoot = temp.filePath(u"absent"_s);
        const QString emptyRoot = temp.filePath(u"empty"_s);
        const QString populatedRoot = temp.filePath(u"populated"_s);
        QVERIFY(QDir().mkpath(emptyRoot));
        QVERIFY(QDir().mkpath(populatedRoot));
        {
            QFile marker(QDir(populatedRoot).filePath(u"existing.flac"_s));
            QVERIFY(marker.open(QIODevice::WriteOnly));
            QCOMPARE(marker.write("fLaC", 4), 4);
        }

        const std::string absentNative = QFile::encodeName(absentRoot).toStdString();
        const std::string emptyNative = QFile::encodeName(emptyRoot).toStdString();
        const std::string populatedNative = QFile::encodeName(populatedRoot).toStdString();

        QVERIFY(!LocalFileError::isLocalRootAvailable(absentNative));
        QVERIFY(!LocalFileError::isLocalRootAvailable(emptyNative));
        QVERIFY(LocalFileError::isLocalRootAvailable(populatedNative));

        const std::optional<std::vector<std::string>> roots = std::vector<std::string>{
            absentNative, emptyNative, populatedNative
        };
        QCOMPARE(LocalFileError::probePathReason(QDir(emptyRoot).filePath(u"missing.flac"_s).toStdString(), roots),
                 std::string("library folder isn't available (check if the drive or network share is mounted)."));
        QCOMPARE(LocalFileError::probePathReason(QDir(absentRoot).filePath(u"missing.flac"_s).toStdString(), roots),
                 std::string("library folder isn't available (check if the drive or network share is mounted)."));
        QCOMPARE(LocalFileError::probePathReason(QDir(populatedRoot).filePath(u"missing.flac"_s).toStdString(), roots),
                 std::string("file not found on disk (moved or deleted)."));
        QCOMPARE(LocalFileError::probePathReason(populatedRoot.toStdString(), roots),
                 std::string("path isn't a readable audio file."));
        QCOMPARE(LocalFileError::probePathReason(QDir(populatedRoot).filePath(u"existing.flac"_s).toStdString(), roots),
                 std::string{});
    }
};

QTEST_GUILESS_MAIN(LocalFileErrorTest)
#include "test_local_file_errors.moc"
