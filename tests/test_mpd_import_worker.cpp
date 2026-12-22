#include "MpdLoopbackFixture.h"
#include "StoreFixtureFile.h"
#include "db/Database.h"
#include "db/SqlUtil.h"
#include "mpd/MpdImportWorker.h"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <thread>

namespace {

// Binds a one-shot loopback server on an ephemeral port; returns the listening
// fd, or -1 with errno set, and reports the bound port.
int makeLoopbackServer(quint16 *port)
{
    const int serverFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (serverFd < 0) {
        return -1;
    }
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(serverFd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0
        || ::listen(serverFd, 1) != 0) {
        ::close(serverFd);
        return -1;
    }
    socklen_t addressLength = sizeof(address);
    ::getsockname(serverFd, reinterpret_cast<sockaddr *>(&address), &addressLength);
    *port = ntohs(address.sin_port);
    return serverFd;
}

QByteArray listAllInfo(int tracks)
{
    QByteArray response;
    for (int i = 1; i <= tracks; ++i) {
        response += QStringLiteral("file: Artist/Album/%1.flac\nTitle: Track %1\nArtist: Artist\nAlbum: Album\nTrack: %1\n")
                        .arg(i, 2, 10, QLatin1Char('0'))
                        .toUtf8();
    }
    return response + "OK\n";
}

} // namespace

class MpdImportWorkerTest final : public QObject {
    Q_OBJECT

private slots:
    void importWaitsForAnotherLibraryWriter();
    void legacyEditWhileReplacementIsStaged();
};

// Claim: an import that reaches the library while another connection (the scan
// writer, the window) holds the write lock waits for that writer and then
// commits every track. Rejects a deferred import transaction: its first read
// takes a snapshot, and SQLite fails the later upgrade to a write with
// SQLITE_BUSY at once instead of waiting, so the import reports "database is
// locked" and writes nothing.
void MpdImportWorkerTest::importWaitsForAnotherLibraryWriter()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("library.sqlite"));
    {
        Database setup(QStringLiteral("mpd-import-setup"));
        QVERIFY2(setup.open(path), qPrintable(setup.lastError()));
    }
    quint16 port = 0;
    const int serverFd = makeLoopbackServer(&port);
    if (serverFd < 0 && errno == EPERM) {
        QSKIP("loopback TCP sockets are blocked by this sandbox");
    }
    QVERIFY(serverFd >= 0);

    constexpr int kTracks = 3;
    QString holderError;
    std::thread server([serverFd, &path, &holderError] {
        const int clientFd = ::accept(serverFd, nullptr, nullptr);
        if (clientFd < 0) {
            return;
        }
        const char *greeting = "OK MPD 0.23.0\n";
        ::send(clientFd, greeting, std::strlen(greeting), 0);
        QByteArray received;
        char buffer[256] {};
        while (!received.contains("listallinfo\n")) {
            const ssize_t bytes = ::recv(clientFd, buffer, sizeof(buffer), 0);
            if (bytes <= 0) {
                break;
            }
            received.append(buffer, static_cast<qsizetype>(bytes));
        }
        {
            auto holder = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
            // The lock is held from before the listing is sent until well after
            // the import has received it and reached the library.
            if (!holder) {
                holderError = SqlUtil::fromUtf8(holder.error());
            } else if (auto r1 = holder->exec("BEGIN IMMEDIATE"); !r1) {
                holderError = SqlUtil::fromUtf8(r1.error());
            } else if (auto r2 = holder->exec(
                    "INSERT INTO app_settings(key, value, updated_at) VALUES('holder', 'kept', datetime('now'))"); !r2) {
                holderError = SqlUtil::fromUtf8(r2.error());
            }
            const QByteArray response = listAllInfo(kTracks);
            ::send(clientFd, response.constData(), static_cast<size_t>(response.size()), 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            if (holder) {
                if (auto r3 = holder->exec("COMMIT"); !r3) {
                    holderError = SqlUtil::fromUtf8(r3.error());
                }
            }
        }
        ::close(clientFd);
    });

    MpdImportWorker worker(StoreFixtureFile::at(path), QStringLiteral("/etc/mpd.conf"), QStringLiteral("/music"),
                           QStringLiteral("127.0.0.1"), port, 3000);
    QVector<std::pair<int, QString>> finished;
    auto finConn = worker.finished.connectScoped([&](int count, QString err) {
        finished.push_back({count, std::move(err)});
    });
    worker.run();
    server.join();
    ::close(serverFd);

    QVERIFY2(holderError.isEmpty(), qPrintable(holderError));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.first().second, QString());
    QCOMPARE(finished.first().first, kTracks);
    Database check(QStringLiteral("mpd-import-check"));
    QVERIFY(check.open(path));
    QCOMPARE(check.mpdTrackCount(check.mpdSourceId()), kTracks);
    QCOMPARE(check.setting(QStringLiteral("holder")), QStringLiteral("kept"));
}

// A fully staged batch leaves the old catalogue searchable and releases the
// writer so a competing edit commits before the listing terminator arrives.
void MpdImportWorkerTest::legacyEditWhileReplacementIsStaged()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("library.sqlite"));
    Database library(QStringLiteral("mpd-stage-check"));
    QVERIFY(library.open(path));
    const auto source = library.upsertMediaSource(QStringLiteral("mpd"), QStringLiteral("local"), {}, {});
    const auto other = library.upsertMediaSource(QStringLiteral("mpd"), QStringLiteral("other"), {}, {});
    QVERIFY(source > 0 && other > 0 && source != other);
    MpdTrack old;
    old.uri = QStringLiteral("original.flac");
    old.title = QStringLiteral("Original");
    old.albumArtistName = QStringLiteral("Original artist");
    QVERIFY(library.upsertMpdTrack(source, old));
    QVERIFY(library.upsertMpdTrack(other, old));
    const auto startRevision = library.searchContentState().revision;

    MpdLoopbackFixture fixture;
    QVERIFY(fixture.listen());
    auto worker = std::make_unique<MpdImportWorker>(StoreFixtureFile::at(path), QStringLiteral("private.conf"),
        dir.path(), QStringLiteral("127.0.0.1"), fixture.port(), 3000);
    std::mutex spyMutex;
    int progressCount = 0;
    QVector<std::pair<int, QString>> finished;
    auto progConn = worker->progress.connectScoped([&](int, int) {
        std::lock_guard lock(spyMutex);
        ++progressCount;
    });
    auto finConn = worker->finished.connectScoped([&](int imported, QString err) {
        std::lock_guard lock(spyMutex);
        finished.push_back({imported, std::move(err)});
    });
    std::jthread thread([&worker]() { worker->run(); });
    QTRY_VERIFY_WITH_TIMEOUT(fixture.requested(), 3000);
    const int configured = qEnvironmentVariableIntValue("MUZAITEN_MPD_PROBE_ROWS");
    const int count = configured >= 520 ? configured : 1200;
    QElapsedTimer elapsed;
    elapsed.start();
    constexpr int pausedRows = 520;
    fixture.send(MpdLoopbackFixture::listing(QStringLiteral("Staged artist"), pausedRows, QStringLiteral("staged")));
    QTRY_VERIFY_WITH_TIMEOUT(([&] { std::lock_guard lock(spyMutex); return progressCount > 0; }()), 3000);
    QCOMPARE(library.mpdTrackCount(source), 1);
    QCOMPARE(library.searchContentState().revision, startRevision);
    QCOMPARE(library.mpdTracksForArtist(QStringLiteral("Staged artist"), dir.path()).size(), 0);

    QElapsedTimer edit;
    edit.start();
    const auto editedPath = dir.filePath(QStringLiteral("unrelated.flac"));
    QVERIFY2(library.setTrackFlag(editedPath, Database::TrackFlag::NeverRadio, true), qPrintable(library.lastError()));
    QVERIFY(library.trackFlag(editedPath, Database::TrackFlag::NeverRadio));
    const auto editMs = edit.elapsed();
    QVERIFY(editMs < 1000);
    QVERIFY(([&] { std::lock_guard lock(spyMutex); return finished.isEmpty(); }()));
    fixture.send(MpdLoopbackFixture::listing(QStringLiteral("Staged artist"), count - pausedRows,
        QStringLiteral("remaining")) + "OK\n");
    QTRY_COMPARE_WITH_TIMEOUT(([&] { std::lock_guard lock(spyMutex); return finished.size(); }()), 1, 3000);
    thread.join();
    QCOMPARE(finished.front().second, QString());
    QCOMPARE(finished.front().first, count);
    QCOMPARE(library.mpdTrackCount(source), count);
    QCOMPARE(library.mpdTrackCount(other), 1);
    QCOMPARE(library.mpdTracksForArtist(QStringLiteral("Original artist"), dir.path()).size(), 1);
    QVERIFY(library.trackFlag(editedPath, Database::TrackFlag::NeverRadio));
    QVERIFY(library.searchContentState().revision > startRevision);
    qInfo() << "Legacy MPD" << count << "rows, edit ms" << editMs << "import ms" << elapsed.elapsed()
            << "WAL bytes" << QFileInfo(path + QStringLiteral("-wal")).size();
}

QTEST_GUILESS_MAIN(MpdImportWorkerTest)
#include "test_mpd_import_worker.moc"
