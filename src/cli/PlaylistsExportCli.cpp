#include "cli/PlaylistsExportCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "domain/CoreStore.h"
#include "ipc/IpcSocket.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Sockets.h"
#include "native/Utf8.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

using muzaiten::native::Json;
namespace fs = std::filesystem;
namespace nj = muzaiten::native;

namespace {

constexpr int connectTimeoutMs = 2000;
constexpr int replyTimeoutMs = 30000;
constexpr int everyRow = 10'000'000;
constexpr std::size_t maxReplyBytes = 256 * 1024 * 1024;
constexpr std::string_view heading = "#EXTM3U\n";

std::string oneLine(std::string text)
{
    for (char &ch : text) {
        if (ch == '\n' || ch == '\r') ch = ' ';
    }
    return text;
}

// Names that Linux, Windows and memory cards all accept.
std::string fileName(const std::string &playlist, std::set<std::string> &taken)
{
    std::string base;
    for (const char ch : playlist) {
        const bool refused = static_cast<unsigned char>(ch) < 0x20 || std::string_view("/\\:*?\"<>|").contains(ch);
        base += refused ? '_' : ch;
    }
    while (!base.empty() && (base.back() == ' ' || base.back() == '.')) base.pop_back();
    if (base.empty() || base.front() == '.') base.insert(0, "_");
    while (base.size() > 200) {
        // Drop whole characters, never part of one.
        do base.pop_back(); while (!base.empty() && !nj::isValidUtf8(base));
    }
    std::string name = base + ".m3u8";
    for (int copy = 2; !taken.insert(nj::caseFold(name)).second; ++copy) name = std::format("{} ({}).m3u8", base, copy);
    return name;
}

// The way from the playlist to the song. Players follow ".." through the real
// folders, so a song that is reached through a link needs its real path too.
std::string relativePath(const fs::path &song, const fs::path &folder, std::map<fs::path, fs::path> &realFolders)
{
    auto [real, added] = realFolders.try_emplace(song.parent_path());
    if (added) {
        std::error_code ec;
        real->second = fs::canonical(real->first, ec);
        if (ec) real->second = real->first;
    }
    const std::string direct = song.lexically_relative(folder).string();
    const std::string through = (real->second / song.filename()).lexically_relative(folder).string();
    const std::string &shorter = through.size() < direct.size() ? through : direct;
    return shorter.starts_with('#') ? "./" + shorter : shorter;
}

bool replaceable(const fs::path &file)
{
    std::error_code ec;
    if (fs::is_symlink(file, ec) || !fs::is_regular_file(file, ec)) return false;
    std::string first(heading.size(), '\0');
    std::ifstream(file, std::ios::binary).read(first.data(), static_cast<std::streamsize>(first.size()));
    return first == heading;
}

} // namespace

int runPlaylistsExport(std::vector<std::string> arguments, bool json)
{
    const auto refuse = [json](const std::string &message) {
        if (json) std::puts(nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
        else std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
        return 1;
    };
    const bool absolute = std::erase(arguments, "--absolute") > 0;
    const bool replace = std::erase(arguments, "--replace") > 0;
    if (arguments.size() != 1 || arguments.front().starts_with("--"))
        return refuse("Usage: muzaiten export playlists FOLDER [--absolute] [--replace]");

    const auto generation = StoreGeneration::process();
    const std::string path = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true));
    nj::UnixClientSocket socket;
    if (!socket.connect(path, connectTimeoutMs)) return refuse("Start muzaiten first, so that it can read the playlists");
    const auto ask = [&](const char *command, Json args) -> std::optional<Json> {
        if (const auto core = generation.selectedCore()) args["store_generation"] = core->generationId().text();
        if (!socket.writeAll(nj::dumpJsonSafe(Json{{"command", command}, {"args", std::move(args)}}) + '\n', replyTimeoutMs))
            return std::nullopt;
        const auto line = socket.readLine(maxReplyBytes, replyTimeoutMs);
        if (!line) return std::nullopt;
        auto reply = nj::parseJson(*line);
        if (!reply || !nj::getBool(*reply, "ok")) return std::nullopt;
        return std::move(*reply);
    };
    const auto playlists = ask("playlists-list", Json::object());
    if (!playlists) return refuse("The player could not list the playlists");

    std::error_code ec;
    fs::create_directories(arguments.front(), ec);
    const fs::path folder = fs::canonical(arguments.front(), ec);
    if (ec || !fs::is_directory(folder, ec)) return refuse(std::format("{} is not a folder", arguments.front()));

    std::int64_t written = 0, songs = 0, leftOut = 0, kept = 0;
    std::string firstKept;
    std::set<std::string> taken;
    std::map<fs::path, fs::path> realFolders;
    for (const auto &playlist : nj::getArrayOrEmpty(*playlists, "playlists")) {
        const fs::path file = folder / fileName(nj::getString(playlist, "name"), taken);
        if (fs::exists(fs::symlink_status(file, ec)) && !(replace && replaceable(file))) {
            if (kept++ == 0) firstKept = file.string();
            continue;
        }
        Json key{{"limit", everyRow}};
        if (const auto core = nj::getString(playlist, "core_id"); !core.empty()) key["core_id"] = core;
        else key["id"] = nj::getInt64(playlist, "id");
        const auto tracks = ask("playlist-tracks", std::move(key));
        if (!tracks) return refuse(std::format("The player could not read {}", nj::getString(playlist, "name")));
        std::string text(heading);
        text += std::format("#PLAYLIST:{}\n", oneLine(nj::getString(playlist, "name")));
        for (const auto &item : nj::getArrayOrEmpty(*tracks, "items")) {
            const Json track = nj::getObjectOrEmpty(item, "track");
            const std::string song = nj::getString(track, "path");
            const std::string status = nj::getString(item, "status");
            if (!song.starts_with('/') || song.contains('\n') || song.contains('\r')
                || (status != "matched" && status != "approximate")) {
                ++leftOut;
                continue;
            }
            std::string artist = nj::getString(track, "artist");
            if (artist == "[unknown artist]") artist.clear();
            const std::string title = nj::getString(track, "title");
            text += std::format("#EXTINF:{},{}{}{}\n", nj::getInt64(track, "duration_ms") / 1000, oneLine(artist),
                                artist.empty() ? "" : " - ", oneLine(title));
            text += absolute ? song : relativePath(song, folder, realFolders);
            text += '\n';
            ++songs;
        }
        if (const auto stored = nj::atomicWriteFile(file, text); !stored) return refuse(stored.error());
        ++written;
    }

    if (json) {
        std::puts(nj::dumpJsonSafe(Json{{"ok", kept == 0}, {"playlists", written}, {"songs", songs},
                                        {"left_out", leftOut}, {"kept_files", kept}, {"first_kept", firstKept}}).c_str());
        return kept == 0 ? 0 : 1;
    }
    std::printf("wrote %lld playlists with %lld songs\n", static_cast<long long>(written), static_cast<long long>(songs));
    if (leftOut > 0) std::printf("left out %lld entries without a local file\n", static_cast<long long>(leftOut));
    if (kept > 0) return refuse(std::format("kept {} files that were already there, such as {}", kept, firstKept));
    return 0;
}
