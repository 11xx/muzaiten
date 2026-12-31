#include "app/StoreFile.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzScrobbler.h"
#include "scrobble/ListenHistoryStore.h"

#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

std::atomic<std::int64_t> g_wallOffsetSecs{0};
std::atomic<std::int64_t> g_monotonicOffsetSecs{0};

} // namespace

// Stands in for the C library's function, so a test can correct the system
// clock and let time pass without touching the machine or waiting.
extern "C" int clock_gettime(clockid_t clock, struct timespec *time) noexcept
{
    const int result = static_cast<int>(::syscall(SYS_clock_gettime, clock, time));
    if (result == 0 && clock == CLOCK_REALTIME) {
        time->tv_sec += static_cast<time_t>(g_wallOffsetSecs.load());
    } else if (result == 0 && clock == CLOCK_MONOTONIC) {
        time->tv_sec += static_cast<time_t>(g_monotonicOffsetSecs.load());
    }
    return result;
}

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

constexpr std::int64_t kOneHourSecs = 3600;

void passSeconds(std::int64_t seconds)
{
    g_wallOffsetSecs += seconds;
    g_monotonicOffsetSecs += seconds;
}

// Accepts every request and counts the submissions.
class AcceptingServer final {
public:
    explicit AcceptingServer(std::string body)
        : m_answer(std::move(body))
    {
        m_server.onConnection([this](std::unique_ptr<nt::TestSocket> rawSocket) {
            auto socket = std::shared_ptr<nt::TestSocket>(std::move(rawSocket));
            m_sockets.push_back(socket);
            nt::TestSocket *key = socket.get();
            socket->onReadyRead([this, socket, key]() {
                std::string &buffer = m_buffers[key];
                buffer += socket->readAll();
                const std::size_t headerEnd = buffer.find("\r\n\r\n");
                const std::size_t lengthAt = buffer.find("Content-Length:");
                if (headerEnd == std::string::npos || lengthAt == std::string::npos) {
                    return;
                }
                const std::size_t declared = std::stoul(buffer.substr(lengthAt + 15));
                if (buffer.size() < headerEnd + 4 + declared) {
                    return;
                }
                ++submissions;
                m_buffers.erase(key);
                socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(m_answer.size())
                              + "\r\nConnection: close\r\n\r\n" + m_answer);
                socket->flush();
                socket->disconnectFromHost();
            });
        });
    }

    bool listen() { return m_server.listen(0); }
    std::string root() const { return "http://127.0.0.1:" + std::to_string(m_server.serverPort()); }

    int submissions = 0;

private:
    nt::TestTcpServer m_server;
    std::string m_answer;
    std::vector<std::shared_ptr<nt::TestSocket>> m_sockets;
    std::unordered_map<nt::TestSocket *, std::string> m_buffers;
};

Track makeTrack(const std::string &title)
{
    Track track;
    track.title = title;
    track.artistName = "Artist";
    track.albumTitle = "Album";
    track.path = "/music/" + title + ".flac";
    track.durationMs = 200000;
    return track;
}

template <typename Scrobbler>
void announcesAfterTheClockIsSetBack(Scrobbler &scrobbler, const AcceptingServer &server)
{
    scrobbler.trackStarted(makeTrack("One"));
    NT_TRY_COMPARE_WITH_TIMEOUT(server.submissions, 1, 10000);

    g_wallOffsetSecs -= kOneHourSecs;
    passSeconds(11);
    scrobbler.trackStarted(makeTrack("Two"));
    NT_TRY_COMPARE_WITH_TIMEOUT(server.submissions, 2, 3000);

    g_wallOffsetSecs -= kOneHourSecs;
    passSeconds(31);
    scrobbler.resendNowPlaying();
    NT_TRY_COMPARE_WITH_TIMEOUT(server.submissions, 3, 3000);

    // Setting the clock forward does not lift the limit.
    g_wallOffsetSecs += kOneHourSecs;
    scrobbler.resendNowPlaying();
    NT_WAIT(200);
    NT_COMPARE(server.submissions, 3);
}

} // namespace

class NowPlayingClockTest final {
public:
    NT_SUITE(NowPlayingClockTest)
        NT_CASE(listenBrainzAnnouncesAfterTheClockIsSetBack)
        NT_CASE(lastFmAnnouncesAfterTheClockIsSetBack)
    NT_END_SUITE()

    void listenBrainzAnnouncesAfterTheClockIsSetBack()
    {
        nt::TempDir dir;
        AcceptingServer server(R"({"status":"ok"})");
        NT_VERIFY(server.listen());
        ListenBrainzScrobbler scrobbler;
        scrobbler.configure(ListenHistoryStore::ListenBrainz, "Server", server.root(), true, true, "token",
                            StoreFixtureFile::at(dir.filePathString("history.sqlite")));
        announcesAfterTheClockIsSetBack(scrobbler, server);
    }

    void lastFmAnnouncesAfterTheClockIsSetBack()
    {
        nt::TempDir dir;
        AcceptingServer server(R"(<lfm status="ok"><nowplaying/></lfm>)");
        NT_VERIFY(server.listen());
        LastFmScrobbler scrobbler;
        scrobbler.setApiEndpoint(server.root() + "/2.0/");
        scrobbler.configure(true, true, "key", "secret", "session",
                            StoreFixtureFile::at(dir.filePathString("history.sqlite")));
        announcesAfterTheClockIsSetBack(scrobbler, server);
    }
};

NT_MAIN(NowPlayingClockTest)
