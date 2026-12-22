#pragma once

// YouTube / YouTube Music playlist fetcher. Shells out to yt-dlp with
// --flat-playlist and streams newline-delimited JSON (-j) so the UI can show
// progress and memory stays flat on large playlists.

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playlist/PlaylistImport.h"

#include <QByteArray>
#include <QString>
#include <QVector>

#include <memory>
#include <string>

class YouTubePlaylistFetcher final {
public:
    YouTubePlaylistFetcher();
    ~YouTubePlaylistFetcher();

    YouTubePlaylistFetcher(const YouTubePlaylistFetcher &) = delete;
    YouTubePlaylistFetcher &operator=(const YouTubePlaylistFetcher &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    static bool toolAvailable();
    static bool looksLikePlaylistUrl(const QString &url);

    static QVector<PlaylistImport::ImportEntry> entriesFromJson(const QByteArray &json,
                                                                QString *playlistTitle = nullptr);

    void fetch(const QString &url);
    void cancel();
    bool isFetching() const { return m_activeFetch != nullptr; }

    muzaiten::native::Signal<int> progress;
    muzaiten::native::Signal<QVector<PlaylistImport::ImportEntry>, QString> finished;
    muzaiten::native::Signal<QString> error;

private:
    struct ActiveFetch;

    void handleStdoutChunk(const QByteArray &chunk);
    void handleProcessFinished(int exitCode, int termSignal, const std::string &stderrData);
    void handleStartError(const QString &message);
    void teardownProcess(bool waitForExit);

    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    std::shared_ptr<ActiveFetch> m_activeFetch;
    QByteArray m_stdoutBuffer;
    QVector<PlaylistImport::ImportEntry> m_entries;
    QString m_playlistTitle;
    muzaiten::native::AliveGuard m_alive;
};
