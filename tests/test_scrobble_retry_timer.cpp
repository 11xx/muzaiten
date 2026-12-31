#include "app/StoreFile.h"
#include "native/EventLoop.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzScrobbler.h"
#include "scrobble/ListenHistoryStore.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

// Answers every request with the current status and body.
class AnsweringServer final {
public:
    AnsweringServer()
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
                ++requests;
                m_buffers.erase(key);
                socket->write("HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Length: "
                              + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->flush();
                socket->disconnectFromHost();
            });
        });
    }

    bool listen() { return m_server.listen(0); }
    std::string root() const { return "http://127.0.0.1:" + std::to_string(m_server.serverPort()); }

    int status = 200;
    int requests = 0;
    std::string body;

private:
    nt::TestTcpServer m_server;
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

// The scrobbler has a loop of its own here, so the only timers on it are the
// scrobbler's and nextTimeoutMs() tells when it would wake up again.
bool pumpUntil(muzaiten::native::EventLoop &loop, const std::function<bool()> &done, int turns = 500)
{
    for (int turn = 0; turn < turns && !done(); ++turn) {
        loop.runOnce(0);
        nt::wait(10);
    }
    return done();
}

template <typename Scrobbler>
void wakesUpOnlyWhileSomethingWaits(const std::string &destination, const std::string &successBody,
                                    const std::function<void(Scrobbler &, const AnsweringServer &, const StoreFile &)> &configure)
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");
    AnsweringServer server;
    NT_VERIFY(server.listen());
    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());

    muzaiten::native::EventLoop loop;
    {
        Scrobbler scrobbler(&loop);
        configure(scrobbler, server, StoreFixtureFile::at(historyPath));

        // Nothing waits, so nothing wakes the player.
        NT_COMPARE(loop.nextTimeoutMs(), -1);

        // A listen that could not be sent keeps the retries going.
        server.status = 500;
        NT_VERIFY(store.recordListen(makeTrack("One"), 1000, {destination}) > 0);
        scrobbler.uploadBacklog();
        NT_VERIFY(pumpUntil(loop, [&] { return server.requests == 1; }));
        NT_VERIFY(!pumpUntil(loop, [&] { return loop.nextTimeoutMs() == -1; }, 30));
        NT_COMPARE(store.pendingCount(destination), 1);
    }

    // The next session finds the listen and retries it too.
    Scrobbler scrobbler(&loop);
    configure(scrobbler, server, StoreFixtureFile::at(historyPath));
    NT_VERIFY(pumpUntil(loop, [&] { return server.requests == 2; }));
    NT_VERIFY(!pumpUntil(loop, [&] { return loop.nextTimeoutMs() == -1; }, 30));

    // Once it is delivered the retries end.
    server.status = 200;
    server.body = successBody;
    scrobbler.uploadBacklog();
    NT_VERIFY(pumpUntil(loop, [&] { return store.pendingCount(destination) == 0; }));
    NT_VERIFY(pumpUntil(loop, [&] { return loop.nextTimeoutMs() == -1; }));
}

} // namespace

class ScrobbleRetryTimerTest final {
public:
    NT_SUITE(ScrobbleRetryTimerTest)
        NT_CASE(listenBrainzWakesUpOnlyWhileSomethingWaits)
        NT_CASE(lastFmWakesUpOnlyWhileSomethingWaits)
    NT_END_SUITE()

    void listenBrainzWakesUpOnlyWhileSomethingWaits()
    {
        wakesUpOnlyWhileSomethingWaits<ListenBrainzScrobbler>(
            ListenHistoryStore::ListenBrainz, R"({"status":"ok"})",
            [](ListenBrainzScrobbler &scrobbler, const AnsweringServer &server, const StoreFile &history) {
                scrobbler.configure(ListenHistoryStore::ListenBrainz, "Server", server.root(), true, true, "token",
                                    history);
            });
    }

    void lastFmWakesUpOnlyWhileSomethingWaits()
    {
        wakesUpOnlyWhileSomethingWaits<LastFmScrobbler>(
            ListenHistoryStore::LastFm,
            R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)",
            [](LastFmScrobbler &scrobbler, const AnsweringServer &server, const StoreFile &history) {
                scrobbler.setApiEndpoint(server.root() + "/2.0/");
                scrobbler.configure(true, true, "key", "secret", "session", history);
            });
    }
};

NT_MAIN(ScrobbleRetryTimerTest)
