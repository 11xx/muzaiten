#include "NativeTest.h"
#include "mpd/MpdClient.h"

#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

// Binds a one-shot loopback server on an ephemeral port; returns the listening
// fd and reports the bound port. Caller closes the fd.
int makeLoopbackServer(std::uint16_t *port)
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

bool loopbackBlockedBySandbox(int serverFd)
{
    return serverFd < 0 && errno == EPERM;
}

// Accepts one client, sends the MPD greeting, drains its command line, then
// writes |chunks| in order with |gapMs| between them (to force separate client
// reads when exercising chunk-boundary behavior).
void serveChunks(int serverFd, const std::vector<std::string> &chunks, int gapMs)
{
    const int clientFd = ::accept(serverFd, nullptr, nullptr);
    if (clientFd < 0) {
        return;
    }
    const char *greeting = "OK MPD 0.23.0\n";
    (void)::send(clientFd, greeting, std::strlen(greeting), 0);

    std::string received;
    char buffer[256] {};
    while (received.find('\n') == std::string::npos) {
        const ssize_t bytes = ::recv(clientFd, buffer, sizeof(buffer), 0);
        if (bytes <= 0) {
            break;
        }
        received.append(buffer, static_cast<std::size_t>(bytes));
    }
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        (void)::send(clientFd, chunks[i].data(), chunks[i].size(), 0);
        if (gapMs > 0 && i + 1 < chunks.size()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(gapMs));
        }
    }
    ::close(clientFd);
}

} // namespace

class MpdClientTest final {
public:
    NT_SUITE(MpdClientTest)
        NT_CASE(allowsOnlyReadOnlyCommands)
        NT_CASE(readsListAllInfo)
        NT_CASE(reportsAckErrorWithoutLeadingNewline)
        NT_CASE(decodesUtf8SplitAcrossReads)
        NT_CASE(keepsTagsEndingInOkAcrossReads)
        NT_CASE(keepsEveryArtistOfASong)
        NT_CASE(asksByFolderWhenTheWholeListIsTooLarge)
        NT_CASE(aFolderThatListsItselfEndsTheWalk)
    NT_END_SUITE()

    void allowsOnlyReadOnlyCommands()
    {
        NT_VERIFY(MpdClient::isReadOnlyCommand("listallinfo"));
        NT_VERIFY(MpdClient::isReadOnlyCommand("find"));
        NT_VERIFY(!MpdClient::isReadOnlyCommand("play"));
        NT_VERIFY(!MpdClient::isReadOnlyCommand("clear"));
    }

    void readsListAllInfo()
    {
        const int serverFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (loopbackBlockedBySandbox(serverFd)) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);

        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        NT_VERIFY(::bind(serverFd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
        NT_VERIFY(::listen(serverFd, 1) == 0);

        socklen_t addressLength = sizeof(address);
        NT_VERIFY(::getsockname(serverFd, reinterpret_cast<sockaddr *>(&address), &addressLength) == 0);
        const std::uint16_t port = ntohs(address.sin_port);

        std::string received;
        std::atomic_bool served = false;
        std::thread serverThread([serverFd, &received, &served]() {
            const int clientFd = ::accept(serverFd, nullptr, nullptr);
            if (clientFd < 0) {
                return;
            }
            const char *greeting = "OK MPD 0.23.0\n";
            (void)::send(clientFd, greeting, std::strlen(greeting), 0);

            char buffer[256] {};
            while (received.find("listallinfo\n") == std::string::npos) {
                const ssize_t bytes = ::recv(clientFd, buffer, sizeof(buffer), 0);
                if (bytes <= 0) {
                    break;
                }
                received.append(buffer, static_cast<std::size_t>(bytes));
            }
            const char *response = "file: Artist/Album/01.flac\n"
                                   "Title: Track One\n"
                                   "Artist: Artist\n"
                                   "AlbumArtist: Album Artist\n"
                                   "Album: Album\n"
                                   "Track: 1/2\n"
                                   "Disc: 1\n"
                                   "duration: 123.5\n"
                                   "MUSICBRAINZ_TRACKID: recording-id\n"
                                   "OK\n";
            (void)::send(clientFd, response, std::strlen(response), 0);
            ::close(clientFd);
            served = true;
        });

        MpdClient client;
        std::string error;
        const bool connected = client.connectToServer("127.0.0.1", port, 3000, &error);
        std::vector<MpdTrack> tracks;
        if (connected) {
            tracks = client.listAllInfo(&error);
        }
        serverThread.join();
        ::close(serverFd);

        NT_VERIFY2(connected, error);
        NT_VERIFY2(error.empty(), error);
        NT_COMPARE(tracks.size(), std::size_t{1});
        NT_COMPARE(tracks.front().uri, std::string("Artist/Album/01.flac"));
        NT_COMPARE(tracks.front().title, std::string("Track One"));
        NT_COMPARE(tracks.front().albumArtistName, std::string("Album Artist"));
        NT_COMPARE(tracks.front().trackNumber, 1);
        NT_COMPARE(tracks.front().durationMs, std::int64_t{123500});
        NT_COMPARE(tracks.front().musicBrainz.recordingId, std::string("recording-id"));
        NT_COMPARE(client.sentCommands(), (std::vector<std::string>{"listallinfo"}));
        NT_VERIFY(served);
    }

    void reportsAckErrorWithoutLeadingNewline()
    {
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (loopbackBlockedBySandbox(serverFd)) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);

        std::thread serverThread([serverFd]() {
            // A single ACK line with no preceding newline, the error case that
            // previously matched neither terminator and blocked for 5 seconds.
            serveChunks(serverFd, {"ACK [50@0] {listallinfo} unknown command\n"}, 0);
        });

        MpdClient client;
        std::string error;
        const bool connected = client.connectToServer("127.0.0.1", port, 3000, &error);
        const auto start = std::chrono::steady_clock::now();
        std::vector<MpdTrack> tracks;
        if (connected) {
            tracks = client.listAllInfo(&error);
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        serverThread.join();
        ::close(serverFd);

        NT_VERIFY2(connected, error);
        NT_VERIFY(tracks.empty());
        NT_VERIFY2(!error.empty(), "a leading ACK error must be surfaced");
        NT_VERIFY2(error.find("ACK") != std::string::npos, error);
        NT_VERIFY2(elapsed < 2000, "leading ACK must not block on the 5s read timeout");
    }

    void decodesUtf8SplitAcrossReads()
    {
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (loopbackBlockedBySandbox(serverFd)) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);

        // 'é' is the two bytes C3 A9; split the response between them so a per-chunk
        // decode would corrupt the character into U+FFFD.
        const std::string response =
            "file: A/B/01.flac\n"
            "Title: Caf\xC3\xA9 Test\n"
            "Artist: Artist\n"
            "Album: Album\n"
            "OK\n";
        const std::size_t marker = response.find(static_cast<char>(0xC3));
        NT_VERIFY(marker != std::string::npos && marker > 0);
        const std::string first = response.substr(0, marker + 1);
        const std::string rest = response.substr(marker + 1);

        std::thread serverThread([serverFd, first, rest]() {
            serveChunks(serverFd, {first, rest}, 100);
        });

        MpdClient client;
        std::string error;
        const bool connected = client.connectToServer("127.0.0.1", port, 3000, &error);
        std::vector<MpdTrack> tracks;
        if (connected) {
            tracks = client.listAllInfo(&error);
        }
        serverThread.join();
        ::close(serverFd);

        NT_VERIFY2(connected, error);
        NT_VERIFY2(error.empty(), error);
        NT_COMPARE(tracks.size(), std::size_t{1});
        NT_COMPARE(tracks.front().title, std::string("Caf\xC3\xA9 Test"));
    }

    void keepsTagsEndingInOkAcrossReads()
    {
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (loopbackBlockedBySandbox(serverFd)) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);

        const std::string first = "file: Artist/Album/01.flac\n"
                                  "Title: Title OK\n";
        const std::string rest = "Artist: Artist\n"
                                 "Album: Album OK\n"
                                 "OK\n";
        std::thread serverThread([serverFd, first, rest]() {
            serveChunks(serverFd, {first, rest}, 100);
        });

        MpdClient client;
        std::string error;
        const bool connected = client.connectToServer("127.0.0.1", port, 3000, &error);
        std::vector<MpdTrack> tracks;
        if (connected) {
            tracks = client.listAllInfo(&error);
        }
        serverThread.join();
        ::close(serverFd);

        NT_VERIFY2(connected, error);
        NT_VERIFY2(error.empty(), error);
        NT_COMPARE(tracks.size(), std::size_t{1});
        NT_COMPARE(tracks.front().title, std::string("Title OK"));
        NT_COMPARE(tracks.front().albumTitle, std::string("Album OK"));
    }

    void keepsEveryArtistOfASong()
    {
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (loopbackBlockedBySandbox(serverFd)) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);

        std::thread serverThread([serverFd]() {
            serveChunks(serverFd, {"file: Quill/Tide/01.flac\n"
                                   "Artist: Quill\n"
                                   "Artist: Osier\n"
                                   "AlbumArtist: Quill\n"
                                   "Title: Amber\n"
                                   "Date: 1998\n"
                                   "Date: 2011\n"
                                   "MUSICBRAINZ_ARTISTID: first-artist\n"
                                   "MUSICBRAINZ_ARTISTID: second-artist\n"
                                   "file: Osier/Moss/01.flac\n"
                                   "Artist: Osier\n"
                                   "OK\n"}, 0);
        });

        MpdClient client;
        std::string error;
        const bool connected = client.connectToServer("127.0.0.1", port, 3000, &error);
        std::vector<MpdTrack> tracks;
        if (connected) {
            tracks = client.listAllInfo(&error);
        }
        serverThread.join();
        ::close(serverFd);

        NT_VERIFY2(error.empty(), error);
        NT_COMPARE(tracks.size(), std::size_t{2});
        NT_COMPARE(tracks[0].artistName, std::string("Quill; Osier"));
        NT_COMPARE(tracks[0].albumArtistName, std::string("Quill"));
        NT_COMPARE(tracks[0].date, std::string("1998"));
        NT_COMPARE(tracks[0].musicBrainz.artistId, std::string("first-artist"));
        NT_COMPARE(tracks[1].artistName, std::string("Osier"));
    }

    // MPD closes the connection instead of answering when listallinfo needs
    // more than its output buffer.
    void asksByFolderWhenTheWholeListIsTooLarge()
    {
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (loopbackBlockedBySandbox(serverFd)) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);
        // The test closes the listener last, so a client that never comes back
        // must not leave the server waiting for it.
        const timeval patience{3, 0};
        (void)::setsockopt(serverFd, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));

        std::vector<std::string> requests;
        std::thread serverThread([serverFd, &requests]() {
            for (int connection = 0; connection < 2; ++connection) {
                const int clientFd = ::accept(serverFd, nullptr, nullptr);
                if (clientFd < 0) return;
                const auto send = [clientFd](std::string_view text) {
                    (void)::send(clientFd, text.data(), text.size(), MSG_NOSIGNAL);
                };
                send("OK MPD 0.25.0\n");
                std::string pending;
                for (char byte = 0; ::recv(clientFd, &byte, 1, 0) == 1;) {
                    if (byte != '\n') {
                        pending.push_back(byte);
                        continue;
                    }
                    const std::string request = std::exchange(pending, {});
                    requests.push_back(request);
                    if (request == "listallinfo") break;
                    if (request == "password \"key\"") send("OK\n");
                    else if (request == "lsinfo \"\"")
                        send("directory: A \"B\"\nLast-Modified: 2026-01-01T00:00:00Z\ndirectory: Gone\n"
                             "file: loose.flac\nTitle: Loose\nplaylist: mix.m3u\nOK\n");
                    else if (request == "lsinfo \"A \\\"B\\\"\"")
                        send("file: A \"B\"/01.flac\nTitle: Amber\nOK\n");
                    else send("ACK [50@0] {lsinfo} No such directory\n");
                }
                ::close(clientFd);
            }
        });

        std::optional<MpdClient> client(std::in_place);
        std::string error;
        std::vector<MpdTrack> tracks;
        if (client->connectToServer("127.0.0.1", port, 3000, &error) && client->authenticate("key", 3000, &error)) {
            tracks = client->listAllInfo(&error);
        }
        const auto commands = client->sentCommands();
        client.reset();
        serverThread.join();
        ::close(serverFd);

        NT_VERIFY2(error.empty(), error);
        NT_COMPARE(tracks.size(), std::size_t{2});
        NT_COMPARE(tracks[0].title, std::string("Loose"));
        NT_COMPARE(tracks[1].title, std::string("Amber"));
        NT_COMPARE(commands, (std::vector<std::string>{"password", "listallinfo", "password", "lsinfo"}));
    }

    void aFolderThatListsItselfEndsTheWalk()
    {
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (loopbackBlockedBySandbox(serverFd)) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);
        const timeval patience{3, 0};
        (void)::setsockopt(serverFd, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));

        int listings = 0;
        std::thread serverThread([serverFd, &listings]() {
            for (int connection = 0; connection < 2; ++connection) {
                const int clientFd = ::accept(serverFd, nullptr, nullptr);
                if (clientFd < 0) return;
                (void)::send(clientFd, "OK MPD 0.25.0\n", 14, MSG_NOSIGNAL);
                std::string request;
                for (char byte = 0; listings < 50 && ::recv(clientFd, &byte, 1, 0) == 1;) {
                    if (byte != '\n') {
                        request.push_back(byte);
                        continue;
                    }
                    if (std::exchange(request, {}) == "listallinfo") break;
                    ++listings;
                    (void)::send(clientFd, "directory: Loop\nOK\n", 19, MSG_NOSIGNAL);
                }
                ::close(clientFd);
            }
        });

        std::optional<MpdClient> client(std::in_place);
        std::string error;
        if (client->connectToServer("127.0.0.1", port, 3000, &error)) (void)client->listAllInfo(&error);
        client.reset();
        serverThread.join();
        ::close(serverFd);
        NT_COMPARE(error, std::string("MPD sent an invalid folder list"));
        NT_COMPARE(listings, 2);
    }
};

NT_MAIN(MpdClientTest)
