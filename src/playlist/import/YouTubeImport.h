#pragma once

// YouTube / YouTube Music playlist fetcher. Shells out to yt-dlp with
// --flat-playlist and streams newline-delimited JSON (-j) so the UI can show
// progress and memory stays flat on large playlists.

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playlist/PlaylistImport.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

class YouTubePlaylistFetcher final {
public:
    YouTubePlaylistFetcher();
    ~YouTubePlaylistFetcher();

    YouTubePlaylistFetcher(const YouTubePlaylistFetcher &) = delete;
    YouTubePlaylistFetcher &operator=(const YouTubePlaylistFetcher &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    static bool toolAvailable();
    static bool looksLikePlaylistUrl(const std::string &url);

    static std::vector<PlaylistImport::ImportEntry> entriesFromJson(std::string_view json,
                                                                    std::string *playlistTitle = nullptr);

    void fetch(const std::string &url);
    void cancel();
    bool isFetching() const { return m_activeFetch != nullptr; }

    muzaiten::native::Signal<int> progress;
    muzaiten::native::Signal<std::vector<PlaylistImport::ImportEntry>, std::string> finished;
    muzaiten::native::Signal<std::string> error;

private:
    struct ActiveFetch;

    void handleStdoutChunk(const std::string &chunk);
    void handleProcessFinished(int exitCode, int termSignal, const std::string &stderrData);
    void handleStartError(const std::string &message);
    void teardownProcess(bool waitForExit);

    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    std::shared_ptr<ActiveFetch> m_activeFetch;
    std::string m_stdoutBuffer;
    std::vector<PlaylistImport::ImportEntry> m_entries;
    std::string m_playlistTitle;
    muzaiten::native::AliveGuard m_alive;
};
