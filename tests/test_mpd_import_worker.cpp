#include "NativeMpdLoopbackFixture.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "db/Database.h"

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};
#include "mpd/MpdImportWorker.h"
#include "native/SqliteDb.h"

#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

// Binds a one-shot loopback server on an ephemeral port; returns the listening
// fd, or -1 with errno set, and reports the bound port.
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

std::string listAllInfo(int tracks)
{
    std::string response;
    char buf[16];
    for (int i = 1; i <= tracks; ++i) {
        std::snprintf(buf, sizeof(buf), "%02d", i);
        const std::string num(buf);
        response += "file: Artist/Album/" + num + ".flac\nTitle: Track " + num
            + "\nArtist: Artist\nAlbum: Album\nTrack: " + num + "\n";
    }
    return response + "OK\n";
}

int envInt(const char *name)
{
    const char *raw = std::getenv(name);
    if (raw == nullptr || raw[0] == '\0') {
        return 0;
    }
    return std::atoi(raw);
}

} // namespace

class MpdImportWorkerTest final {
public:
    NT_SUITE(MpdImportWorkerTest)
        NT_CASE(importWaitsForAnotherLibraryWriter)
        NT_CASE(legacyEditWhileReplacementIsStaged)
        NT_CASE(songsWithoutAnAlbumArtistCanBeBrowsed)
    NT_END_SUITE()

    // Claim: an import that reaches the library while another connection (the scan
    // writer, the window) holds the write lock waits for that writer and then
    // commits every track. Rejects a deferred import transaction: its first read
    // takes a snapshot, and SQLite fails the later upgrade to a write with
    // SQLITE_BUSY at once instead of waiting, so the import reports "database is
    // locked" and writes nothing.
    void importWaitsForAnotherLibraryWriter()
    {
        nt::TempDir dir("mpd-import-");
        NT_VERIFY(dir.isValid());
        const auto path = dir.filePath("library.sqlite");
        {
            Database setup("mpd-import-setup");
            NT_VERIFY2(setup.open(path.string()), setup.lastError());
        }
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (serverFd < 0 && errno == EPERM) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);

        constexpr int kTracks = 3;
        std::string holderError;
        std::thread server([serverFd, &path, &holderError] {
            const int clientFd = ::accept(serverFd, nullptr, nullptr);
            if (clientFd < 0) {
                return;
            }
            const char *greeting = "OK MPD 0.23.0\n";
            (void)::send(clientFd, greeting, std::strlen(greeting), 0);
            std::string received;
            char buffer[256] {};
            while (received.find("listallinfo\n") == std::string::npos) {
                const ssize_t bytes = ::recv(clientFd, buffer, sizeof(buffer), 0);
                if (bytes <= 0) {
                    break;
                }
                received.append(buffer, static_cast<std::size_t>(bytes));
            }
            {
                auto holder = muzaiten::native::SqliteDb::open(path);
                // The lock is held from before the listing is sent until well after
                // the import has received it and reached the library.
                if (!holder) {
                    holderError = holder.error();
                } else if (auto r1 = holder->exec("BEGIN IMMEDIATE"); !r1) {
                    holderError = r1.error();
                } else if (auto r2 = holder->exec(
                        "INSERT INTO app_settings(key, value, updated_at) VALUES('holder', 'kept', datetime('now'))"); !r2) {
                    holderError = r2.error();
                }
                const std::string response = listAllInfo(kTracks);
                (void)::send(clientFd, response.data(), response.size(), 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                if (holder) {
                    if (auto r3 = holder->exec("COMMIT"); !r3) {
                        holderError = r3.error();
                    }
                }
            }
            ::close(clientFd);
        });

        MpdImportWorker worker(StoreFixtureFile::at(path.string()), "/etc/mpd.conf", "/music",
                               "127.0.0.1", port, 3000);
        std::vector<std::pair<int, std::string>> finished;
        auto finConn = worker.finished.connectScoped([&](int count, std::string err) {
            finished.push_back({count, std::move(err)});
        });
        worker.run();
        server.join();
        ::close(serverFd);

        NT_VERIFY2(holderError.empty(), holderError);
        NT_COMPARE(finished.size(), std::size_t{1});
        NT_COMPARE(finished.front().second, std::string());
        NT_COMPARE(finished.front().first, kTracks);
        Database check("mpd-import-check");
        NT_VERIFY(check.open(path.string()));
        NT_COMPARE(check.mpdTrackCount(check.mpdSourceId()), kTracks);
        NT_COMPARE(check.setting("holder"), std::string("kept"));
    }

    void songsWithoutAnAlbumArtistCanBeBrowsed()
    {
        nt::TempDir dir("mpd-import-");
        const auto path = dir.filePath("library.sqlite");
        {
            Database setup("mpd-import-setup");
            NT_VERIFY2(setup.open(path.string()), setup.lastError());
        }
        std::uint16_t port = 0;
        const int serverFd = makeLoopbackServer(&port);
        if (serverFd < 0 && errno == EPERM) {
            NT_SKIP("loopback TCP sockets are blocked by this sandbox");
        }
        NT_VERIFY(serverFd >= 0);

        std::thread server([serverFd] {
            const int clientFd = ::accept(serverFd, nullptr, nullptr);
            if (clientFd < 0) return;
            const std::string_view greeting = "OK MPD 0.23.0\n";
            (void)::send(clientFd, greeting.data(), greeting.size(), 0);
            std::string received;
            char buffer[256] {};
            while (received.find("listallinfo\n") == std::string::npos) {
                const ssize_t bytes = ::recv(clientFd, buffer, sizeof(buffer), 0);
                if (bytes <= 0) break;
                received.append(buffer, static_cast<std::size_t>(bytes));
            }
            const std::string_view response =
                "file: Quill/Tide/01.flac\nArtist: Quill\nAlbum: Tide\n"
                "file: Mix/01.flac\nArtist: Quill\nAlbumArtist: Osier\nAlbum: Moss\n"
                "file: noise.flac\nTitle: Noise\n"
                "OK\n";
            (void)::send(clientFd, response.data(), response.size(), 0);
            ::close(clientFd);
        });

        MpdImportWorker worker(StoreFixtureFile::at(path.string()), "/etc/mpd.conf", "/music",
                               "127.0.0.1", port, 3000);
        std::string error;
        auto finConn = worker.finished.connectScoped([&](int, std::string err) { error = std::move(err); });
        worker.run();
        server.join();
        ::close(serverFd);

        NT_COMPARE(error, std::string());
        Database check("mpd-import-check");
        NT_VERIFY(check.open(path.string()));
        NT_COMPARE(check.mpdTrackCount(check.mpdSourceId()), 3);
        std::vector<std::string> names;
        for (const Artist &artist : check.mpdAlbumArtists()) names.push_back(artist.name);
        NT_COMPARE(names, (std::vector<std::string>{"Osier", "Quill"}));
    }

    // A fully staged batch leaves the old catalogue searchable and releases the
    // writer so a competing edit commits before the listing terminator arrives.
    void legacyEditWhileReplacementIsStaged()
    {
        nt::TempDir dir("mpd-stage-");
        NT_VERIFY(dir.isValid());
        const auto path = dir.filePath("library.sqlite");
        Database library("mpd-stage-check");
        NT_VERIFY(library.open(path.string()));
        const auto source = library.upsertMediaSource("mpd", "local", {}, {});
        const auto other = library.upsertMediaSource("mpd", "other", {}, {});
        NT_VERIFY(source > 0 && other > 0 && source != other);
        MpdTrack old;
        old.uri = "original.flac";
        old.title = "Original";
        old.albumArtistName = "Original artist";
        NT_VERIFY(library.upsertMpdTrack(source, old));
        NT_VERIFY(library.upsertMpdTrack(other, old));
        const auto startRevision = library.searchContentState().revision;

        nt::MpdLoopbackFixture fixture;
        NT_VERIFY(fixture.listen());
        auto worker = std::make_unique<MpdImportWorker>(StoreFixtureFile::at(path.string()), "private.conf",
            dir.pathString(), "127.0.0.1", fixture.port(), 3000);
        std::mutex spyMutex;
        int progressCount = 0;
        std::vector<std::pair<int, std::string>> finished;
        auto progConn = worker->progress.connectScoped([&](int, int) {
            std::lock_guard lock(spyMutex);
            ++progressCount;
        });
        auto finConn = worker->finished.connectScoped([&](int imported, std::string err) {
            std::lock_guard lock(spyMutex);
            finished.push_back({imported, std::move(err)});
        });
        std::jthread thread([&worker]() { worker->run(); });
        NT_TRY_VERIFY_WITH_TIMEOUT(fixture.requested(), 3000);
        const int configured = envInt("MUZAITEN_MPD_PROBE_ROWS");
        const int count = configured >= 520 ? configured : 1200;
        const auto start = std::chrono::steady_clock::now();
        constexpr int pausedRows = 520;
        fixture.send(nt::MpdLoopbackFixture::listing("Staged artist", pausedRows, "staged"));
        NT_TRY_VERIFY_WITH_TIMEOUT(([&] { std::lock_guard lock(spyMutex); return progressCount > 0; }()), 3000);
        NT_COMPARE(library.mpdTrackCount(source), 1);
        NT_COMPARE(library.searchContentState().revision, startRevision);
        NT_COMPARE(library.mpdTracksForArtist("Staged artist", dir.pathString()).size(), std::size_t{0});

        const auto editStart = std::chrono::steady_clock::now();
        const std::string editedPath = dir.filePathString("unrelated.flac");
        NT_VERIFY2(library.setTrackFlag(editedPath, Database::TrackFlag::NeverRadio, true), library.lastError());
        NT_VERIFY(library.trackFlag(editedPath, Database::TrackFlag::NeverRadio));
        const auto editMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - editStart).count();
        NT_VERIFY(editMs < 1000);
        NT_VERIFY(([&] { std::lock_guard lock(spyMutex); return finished.empty(); }()));
        fixture.send(nt::MpdLoopbackFixture::listing("Staged artist", count - pausedRows, "remaining") + "OK\n");
        NT_TRY_COMPARE_WITH_TIMEOUT(([&] { std::lock_guard lock(spyMutex); return finished.size(); }()), std::size_t{1}, 3000);
        thread.join();
        NT_COMPARE(finished.front().second, std::string());
        NT_COMPARE(finished.front().first, count);
        NT_COMPARE(library.mpdTrackCount(source), count);
        NT_COMPARE(library.mpdTrackCount(other), 1);
        NT_COMPARE(library.mpdTracksForArtist("Original artist", dir.pathString()).size(), std::size_t{1});
        NT_VERIFY(library.trackFlag(editedPath, Database::TrackFlag::NeverRadio));
        NT_VERIFY(library.searchContentState().revision > startRevision);
        const auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const auto walBytes = nt::fileSize(path.string() + "-wal").value_or(0);
        std::fprintf(stderr, "Legacy MPD %d rows, edit ms %lld, import ms %lld, WAL bytes %llu\n",
                     count, static_cast<long long>(editMs), static_cast<long long>(totalMs),
                     static_cast<unsigned long long>(walBytes));
    }
};

NT_MAIN(MpdImportWorkerTest)
