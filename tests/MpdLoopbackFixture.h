#pragma once

#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>

class MpdLoopbackFixture {
public:
    bool listen()
    {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            peer = server.nextPendingConnection();
            peer->write("OK MPD 0.23.0\n");
            QObject::connect(peer, &QTcpSocket::readyRead, &server, [this] {
                commands.append(peer->readAll());
            });
        });
        return server.listen(QHostAddress::LocalHost);
    }

    quint16 port() const { return server.serverPort(); }
    bool requested() const { return peer && commands == "listallinfo\n"; }
    void send(const QByteArray &response) { peer->write(response); }

    static QByteArray listing(const QString &artist, int count, const QString &prefix)
    {
        QByteArray response;
        for (int n = 1; n <= count; ++n) {
            response += QStringLiteral(
                "file: %1/%2.flac\nTitle: %1 %2\nArtist: Performer\nAlbumArtist: %3\n"
                "Album: Imported album\nTrack: %2/24\nDisc: 2/3\nDuration: 12.345\nDate: 2024-11-02\n"
                "MUSICBRAINZ_ARTISTID: 00000000-0000-4000-8000-000000000001\n"
                "MUSICBRAINZ_ALBUMARTISTID: 00000000-0000-4000-8000-000000000002\n"
                "MUSICBRAINZ_ALBUMID: 00000000-0000-4000-8000-000000000003\n"
                "MUSICBRAINZ_TRACKID: 00000000-0000-4000-8000-000000000004\n"
                "MUSICBRAINZ_RELEASETRACKID: 00000000-0000-4000-8000-000000000005\n").arg(prefix).arg(n).arg(artist).toUtf8();
        }
        return response;
    }

    QByteArray commands;
private:
    QTcpServer server;
    QPointer<QTcpSocket> peer;
};
