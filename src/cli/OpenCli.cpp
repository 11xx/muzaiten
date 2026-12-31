#include "cli/OpenCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "core/AudioExtensions.h"
#include "core/HelperPaths.h"
#include "ipc/IpcSocket.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Sockets.h"
#include "native/Url.h"
#include "native/Utf8.h"
#include "playlist/PlaylistImport.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

using muzaiten::native::Json;
namespace fs = std::filesystem;
namespace nj = muzaiten::native;

namespace {

constexpr int connectTimeoutMs = 2000;
constexpr int replyTimeoutMs = 30000;
constexpr auto startTimeout = std::chrono::seconds(20);
constexpr std::size_t maxReplyBytes = 64 * 1024 * 1024;
constexpr std::size_t maxSongs = 5000;
// The player refuses a request over 512 KiB, and JSON can double a path.
constexpr std::size_t maxBatchBytes = 200 * 1024;

struct Songs {
    std::vector<std::string> paths;
    std::size_t skipped = 0;
    std::string firstProblem;
    bool full = false;

    void skip(std::string problem)
    {
        if (skipped++ == 0) firstProblem = std::move(problem);
    }

    void add(const fs::path &path)
    {
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) skip(std::format("no such file: {}", path.string()));
        else if (!muzaiten::isSupportedAudioFilename(path.filename().string()))
            skip(std::format("not a supported audio file: {}", path.string()));
        else if (paths.size() == maxSongs) full = true;
        else paths.push_back(path.string());
    }
};

void addFolder(const fs::path &folder, Songs &songs)
{
    std::error_code ec;
    std::vector<fs::path> found;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code entryError;
        if (muzaiten::isSupportedAudioFilename(it->path().filename().string()) && it->is_regular_file(entryError))
            found.push_back(it->path());
    }
    if (found.empty()) songs.skip(std::format("no supported audio files in {}", folder.string()));
    std::ranges::sort(found);
    for (const auto &path : found) songs.add(path);
}

void addPlaylist(const fs::path &playlist, Songs &songs)
{
    std::string error;
    const auto entries = PlaylistImport::parseFile(playlist.string(), &error);
    if (entries.empty())
        songs.skip(error.empty() ? std::format("no songs in {}", playlist.string()) : error);
    for (const auto &entry : entries) {
        if (const auto local = nj::localPathFromFileUrlFlexible(entry.directPath)) songs.add(*local);
        else if (entry.directPath.contains("://")) songs.skip(std::format("not a local file: {}", entry.directPath));
        else songs.add((playlist.parent_path() / entry.directPath).lexically_normal());
    }
}

void addWord(const std::string &word, Songs &songs)
{
    fs::path path = word;
    std::error_code ec;
    if (!fs::exists(path, ec) && word.contains(":/")) {
        const auto local = nj::localPathFromFileUrlFlexible(word);
        if (!local) return songs.skip(std::format("not a local file: {}", word));
        path = *local;
    }
    path = fs::absolute(path, ec).lexically_normal();
    const std::string extension = nj::toLowerAscii(path.extension().string());
    if (fs::is_directory(path, ec)) addFolder(path, songs);
    else if (extension == ".m3u" || extension == ".m3u8") addPlaylist(path, songs);
    else if (extension == ".mzt" || extension == ".mhm" || extension == ".mlb")
        songs.skip(std::format("use muzaiten import for {}", path.string()));
    else songs.add(path);
}

std::optional<Json> request(nj::UnixClientSocket &socket, std::string_view command, Json args)
{
    if (!socket.writeAll(nj::dumpJsonSafe(Json{{"command", command}, {"args", std::move(args)}}) + '\n', replyTimeoutMs))
        return std::nullopt;
    const auto line = socket.readLine(maxReplyBytes, replyTimeoutMs);
    if (!line) return std::nullopt;
    auto reply = nj::parseJson(*line);
    if (!reply) return std::nullopt;
    return std::move(*reply);
}

bool hasDisplay()
{
    return std::ranges::any_of(std::initializer_list<const char *>{"WAYLAND_DISPLAY", "DISPLAY"}, [](const char *name) {
        const char *value = std::getenv(name);
        return value && *value;
    });
}

// A window that starts the player also closes it, so opening a song from a file
// manager leaves nothing behind once its window closes.
std::string startPlayer(const std::string &socketPath)
{
    using namespace muzaiten::helper_paths;
    std::string program;
    if (hasDisplay()) program = resolveHelperExecutable("muzaiten-umber", {.allowPathFallback = true});
    if (program.empty())
        program = resolveHelperExecutable("muzaiten-runtime",
                                          {.envVar = "MUZAITEN_RUNTIME_BINARY", .allowPathFallback = true});
    std::int64_t pid = 0;
    if (program.empty() || !startDetachedNullIo(program, {}, pid)) return "could not start the player";
    const auto deadline = std::chrono::steady_clock::now() + startTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
        nj::UnixClientSocket socket;
        if (socket.connect(socketPath, connectTimeoutMs)) {
            const auto info = request(socket, "runtime-info", Json::object());
            if (info && nj::getBool(*info, "startup_complete")) return {};
        }
        if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) return "the player closed while starting";
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return "the player did not become ready";
}

} // namespace

int runOpen(std::vector<std::string> arguments, bool json)
{
    const auto refuse = [json](const std::string &message) {
        if (json) std::puts(nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
        else std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
        return 1;
    };
    if (!arguments.empty() && arguments.front() == "--") arguments.erase(arguments.begin());
    else if (!arguments.empty() && arguments.front().starts_with("--"))
        return refuse(std::format("unknown open option \"{}\"", arguments.front()));
    if (arguments.empty()) return refuse("open needs a song, folder or playlist");

    Songs songs;
    for (const auto &word : arguments) addWord(word, songs);
    if (songs.paths.empty()) return refuse(songs.firstProblem);

    const std::string path = IpcSocket::serverPath(AppPaths::stateDir(StoreGeneration::process().profile(), true));
    nj::UnixClientSocket socket;
    bool started = false;
    if (!socket.connect(path, connectTimeoutMs)) {
        if (const auto problem = startPlayer(path); !problem.empty()) return refuse(problem);
        started = true;
        if (!socket.connect(path, connectTimeoutMs)) return refuse(std::format("cannot connect to {}", path));
    }

    std::int64_t added = 0;
    for (std::size_t next = 0; next < songs.paths.size();) {
        Json batch = Json::array();
        for (std::size_t bytes = 0; next < songs.paths.size() && (batch.empty() || bytes < maxBatchBytes); ++next) {
            bytes += songs.paths[next].size();
            batch.push_back(songs.paths[next]);
        }
        Json args{{"paths", std::move(batch)}};
        if (added == 0) {
            args["play"] = true;
            args["placement"] = "append";
        }
        const auto reply = request(socket, "enqueue", std::move(args));
        if (!reply) return refuse("the player closed before it answered");
        if (!nj::getBool(*reply, "ok", true)) return refuse(nj::getString(*reply, "error", "unknown error"));
        added += nj::getInt64(*reply, "enqueued");
    }

    if (json) {
        std::puts(nj::dumpJsonSafe(Json{{"ok", true}, {"opened", added}, {"skipped", songs.skipped},
                                        {"limited", songs.full}, {"started", started}}).c_str());
        return 0;
    }
    std::printf("opened %lld song%s\n", static_cast<long long>(added), added == 1 ? "" : "s");
    if (songs.skipped > 0)
        std::fprintf(stderr, "muzaiten: skipped %zu: %s\n", songs.skipped, songs.firstProblem.c_str());
    if (songs.full) std::fprintf(stderr, "muzaiten: stopped at %zu songs\n", maxSongs);
    return 0;
}
