#include "mpd/MpdClient.h"

#include <QElapsedTimer>
#include <QTcpSocket>

#include <algorithm>
#include <utility>

namespace {

int leadingNumber(const QString &value)
{
    const QStringList parts = value.split(QLatin1Char('/'));
    bool ok = false;
    const int number = parts.value(0).toInt(&ok);
    return ok ? number : 0;
}

void applyField(MpdTrack *track, const QString &key, const QString &value)
{
    const QString lower = key.toLower();
    if (lower == QStringLiteral("file")) {
        track->uri = value;
    } else if (lower == QStringLiteral("title")) {
        track->title = value;
    } else if (lower == QStringLiteral("artist")) {
        track->artistName = value;
    } else if (lower == QStringLiteral("albumartist") || lower == QStringLiteral("album artist")) {
        track->albumArtistName = value;
    } else if (lower == QStringLiteral("album")) {
        track->albumTitle = value;
    } else if (lower == QStringLiteral("track")) {
        track->trackNumber = leadingNumber(value);
    } else if (lower == QStringLiteral("disc")) {
        track->discNumber = leadingNumber(value);
    } else if (lower == QStringLiteral("duration")) {
        track->durationMs = static_cast<qint64>(value.toDouble() * 1000.0);
    } else if (lower == QStringLiteral("time") && track->durationMs <= 0) {
        track->durationMs = static_cast<qint64>(value.toLongLong() * 1000);
    } else if (lower == QStringLiteral("date")) {
        track->date = value;
    } else if (lower == QStringLiteral("musicbrainz_artistid")) {
        track->musicBrainz.artistId = value;
    } else if (lower == QStringLiteral("musicbrainz_albumartistid")) {
        track->musicBrainz.albumArtistId = value;
    } else if (lower == QStringLiteral("musicbrainz_albumid")) {
        track->musicBrainz.releaseId = value;
    } else if (lower == QStringLiteral("musicbrainz_trackid")) {
        track->musicBrainz.recordingId = value;
    } else if (lower == QStringLiteral("musicbrainz_releasetrackid")) {
        track->musicBrainz.trackId = value;
    }
}

} // namespace

MpdClient::MpdClient()
    : m_socket(new QTcpSocket)
{
    m_socket->setReadBufferSize(1024 * 1024);
}

MpdClient::~MpdClient()
{
    delete m_socket;
}

bool MpdClient::isReadOnlyCommand(const QString &command)
{
    static const QStringList allowed = {
        QStringLiteral("listallinfo"),
        QStringLiteral("listplaylists"),
        QStringLiteral("listplaylistinfo"),
        QStringLiteral("lsinfo"),
        QStringLiteral("search"),
        QStringLiteral("find"),
    };
    return allowed.contains(command.toLower());
}

bool MpdClient::waitForConnectedInterruptible(int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!isCancelled()) {
        const int remaining = timeoutMs - static_cast<int>(timer.elapsed());
        if (remaining <= 0) {
            return false;
        }
        if (m_socket->waitForConnected(std::min(remaining, 100))) {
            return true;
        }
        if (m_socket->state() == QAbstractSocket::UnconnectedState) {
            return false; // connection failed outright (not just still pending)
        }
    }
    return false;
}

bool MpdClient::waitForReadableInterruptible(int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!isCancelled()) {
        const int remaining = timeoutMs - static_cast<int>(timer.elapsed());
        if (remaining <= 0) {
            return false;
        }
        if (m_socket->waitForReadyRead(std::min(remaining, 100))) {
            return true;
        }
        if (m_socket->state() != QAbstractSocket::ConnectedState) {
            return false; // peer closed or socket error
        }
    }
    return false;
}

bool MpdClient::connectToServer(const QString &host, quint16 port, int timeoutMs, QString *error)
{
    m_socket->connectToHost(host, port);
    if (!waitForConnectedInterruptible(timeoutMs)) {
        if (error != nullptr) {
            *error = m_socket->errorString();
        }
        return false;
    }

    const auto line = readLine(timeoutMs, error);
    if (!line) return false;
    const QString greeting = QString::fromUtf8(*line);
    if (!greeting.startsWith(QStringLiteral("OK MPD"))) {
        if (error != nullptr && error->isEmpty()) {
            *error = QStringLiteral("Invalid MPD greeting");
        }
        return false;
    }
    return true;
}

bool MpdClient::authenticate(const QString &password, int timeoutMs, QString *error)
{
    if (password.isEmpty()) return true;
    const auto fail = [error] {
        if (error) *error = QStringLiteral("MPD authentication failed");
        return false;
    };
    if (password.contains(QLatin1Char('\r')) || password.contains(QLatin1Char('\n')) || password.contains(QChar::Null)) {
        return fail();
    }
    auto escaped = password.toUtf8();
    escaped.replace("\\", "\\\\").replace("\"", "\\\"");
    const auto request = "password \"" + escaped + "\"\n";
    m_sentCommands.push_back(QStringLiteral("password"));
    if (m_socket->write(request) != request.size() || !m_socket->waitForBytesWritten(timeoutMs)) return fail();
    const auto response = readLine(timeoutMs, nullptr);
    return response && *response == "OK" ? true : fail();
}

QVector<MpdTrack> MpdClient::listAllInfo(QString *error)
{
    QVector<MpdTrack> tracks;
    if (!streamListAllInfo([&](MpdTrack track) {
            tracks.push_back(std::move(track));
            return true;
        }, error))
        tracks.clear();
    return tracks;
}

bool MpdClient::streamListAllInfo(const std::function<bool(MpdTrack)> &receive, QString *error)
{
    m_sentCommands.push_back(QStringLiteral("listallinfo"));
    if (m_socket->write("listallinfo\n") < 0 || !m_socket->waitForBytesWritten(3000)) {
        if (error) *error = m_socket->errorString();
        return false;
    }

    MpdTrack track;
    const auto flush = [&] { return track.uri.isEmpty() || receive(std::exchange(track, {})); };
    while (const auto raw = readLine(5000, error)) {
        if (*raw == "OK") return flush();
        if (raw->startsWith("ACK ")) {
            if (error) *error = QString::fromUtf8(*raw);
            return false;
        }
        const QString line = QString::fromUtf8(*raw);
        const qsizetype colon = line.indexOf(QStringLiteral(": "));
        if (colon < 0) continue;
        const QString key = line.left(colon);
        if (key.compare(QStringLiteral("file"), Qt::CaseInsensitive) == 0) {
            if (!flush()) return false;
        } else if (track.uri.isEmpty()) {
            continue;
        }
        applyField(&track, key, line.mid(colon + 2));
    }
    return false;
}

QStringList MpdClient::sentCommands() const
{
    return m_sentCommands;
}

std::optional<QByteArray> MpdClient::readLine(int timeoutMs, QString *error)
{
    constexpr qint64 maxLine = 128 * 1024;
    while (!isCancelled()) {
        if (m_socket->canReadLine()) {
            auto line = m_socket->readLine(maxLine + 1);
            if (line.endsWith('\n')) {
                line.chop(1);
                if (line.endsWith('\r')) line.chop(1);
                return line;
            }
            break;
        }
        if (m_socket->bytesAvailable() >= maxLine) break;
        if (!waitForReadableInterruptible(timeoutMs)) {
            if (error) *error = m_socket->errorString();
            return {};
        }
    }
    if (error) {
        *error = isCancelled() ? QStringLiteral("MPD import cancelled")
                               : QStringLiteral("MPD response line exceeds the size limit");
    }
    return {};
}
