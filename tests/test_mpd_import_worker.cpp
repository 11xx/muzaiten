#include "StoreFixtureFile.h"
#include "db/Database.h"
#include "mpd/MpdImportWorker.h"

#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>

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
        const QString name = QStringLiteral("mpd-import-holder");
        {
            QSqlDatabase holder = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            holder.setDatabaseName(path);
            QSqlQuery query(holder);
            // The lock is held from before the listing is sent until well after
            // the import has received it and reached the library.
            if (!holder.open() || !query.exec(QStringLiteral("BEGIN IMMEDIATE"))
                || !query.exec(QStringLiteral(
                    "INSERT INTO app_settings(key, value, updated_at) VALUES('holder', 'kept', datetime('now'))"))) {
                holderError = query.lastError().text();
            }
            const QByteArray response = listAllInfo(kTracks);
            ::send(clientFd, response.constData(), static_cast<size_t>(response.size()), 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            if (!query.exec(QStringLiteral("COMMIT"))) {
                holderError = query.lastError().text();
            }
            query.finish();
            holder.close();
        }
        QSqlDatabase::removeDatabase(name);
        ::close(clientFd);
    });

    MpdImportWorker worker(StoreFixtureFile::at(path), QStringLiteral("/etc/mpd.conf"), QStringLiteral("/music"),
                           QStringLiteral("127.0.0.1"), port, 3000);
    QSignalSpy finished(&worker, &MpdImportWorker::finished);
    worker.run();
    server.join();
    ::close(serverFd);

    QVERIFY2(holderError.isEmpty(), qPrintable(holderError));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.first().at(1).toString(), QString());
    QCOMPARE(finished.first().at(0).toInt(), kTracks);
    Database check(QStringLiteral("mpd-import-check"));
    QVERIFY(check.open(path));
    QCOMPARE(check.mpdTrackCount(check.mpdSourceId()), kTracks);
    QCOMPARE(check.setting(QStringLiteral("holder")), QStringLiteral("kept"));
}

QTEST_GUILESS_MAIN(MpdImportWorkerTest)
#include "test_mpd_import_worker.moc"
