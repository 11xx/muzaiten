#include "cli/RatingsImportCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "domain/CoreStore.h"
#include "ipc/IpcSocket.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Sockets.h"
#include "native/SqliteDb.h"
#include "native/Url.h"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string_view>
#include <utility>

using muzaiten::native::Json;
namespace fs = std::filesystem;
namespace nj = muzaiten::native;

namespace {

constexpr int connectTimeoutMs = 2000;
constexpr int replyTimeoutMs = 30000;
constexpr std::size_t maxReplyBytes = 4 * 1024 * 1024;
constexpr std::size_t maxLibraryBytes = 512 * 1024 * 1024;

struct Rating {
    std::string path;
    int value = 0;  // 1 to 100
};

struct Library {
    std::string player;
    std::vector<Rating> ratings;
    std::int64_t playCounts = 0;

    void add(std::optional<std::string> path, double stars, double most)
    {
        if (path && std::isfinite(stars) && stars > 0 && stars <= most)
            ratings.push_back({std::move(*path), std::max(1, static_cast<int>(std::lround(stars / most * 100)))});
    }
};

std::optional<std::string> localPath(const std::string &location)
{
    if (location.starts_with('/')) return location;
    return nj::localPathFromFileUrlFlexible(location);
}

// Strawberry, Clementine and MPD keep SQLite files.
std::expected<Library, std::string> readDatabase(const fs::path &file, const fs::path &music)
{
    nj::SqliteOpenOptions options;
    options.readOnly = true;
    options.createIfMissing = false;
    options.walMode = false;
    auto db = nj::SqliteDb::open(file, options);
    if (!db) return std::unexpected(db.error());
    Library library;
    const auto each = [&](std::string_view sql, const auto &use) -> std::expected<void, std::string> {
        auto rows = db->prepare(sql);
        if (!rows) return std::unexpected(rows.error());
        while (true) {
            const auto row = rows->step();
            if (!row) return std::unexpected(row.error());
            if (!*row) return {};
            use(*rows);
        }
    };
    std::expected<void, std::string> read;
    if (db->hasTable("sticker")) {
        library.player = "MPD";
        if (music.empty()) return std::unexpected("MPD keeps paths inside its music folder. Name it with --music FOLDER");
        read = each("SELECT uri, name, value FROM sticker WHERE type = 'song' AND name IN ('rating', 'playCount')",
                    [&](const nj::SqliteStmt &row) {
                        double value = 0;
                        const auto text = row.columnTextView(2);
                        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
                        if (error != std::errc{} || end != text.data() + text.size()) return;
                        if (row.columnTextView(1) == "rating") library.add((music / row.columnText(0)).string(), value, 10);
                        else if (value > 0) ++library.playCounts;
                    });
    } else if (const bool strawberry = db->tableHasColumn("songs", "url");
               strawberry || db->tableHasColumn("songs", "filename")) {
        library.player = strawberry ? "Strawberry" : "Clementine";
        read = each(strawberry ? "SELECT url, rating, playcount FROM songs" : "SELECT filename, rating, playcount FROM songs",
                    [&](const nj::SqliteStmt &row) {
                        library.add(localPath(row.columnText(0)), row.columnDouble(1), 1);
                        if (row.columnInt64(2) > 0) ++library.playCounts;
                    });
    } else {
        return std::unexpected("This database is not from Strawberry, Clementine or MPD");
    }
    if (!read) return std::unexpected(read.error());
    return library;
}

std::string unescapeXml(std::string_view text)
{
    constexpr std::pair<std::string_view, char> names[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
    std::string out;
    while (!text.empty()) {
        bool named = false;
        for (const auto &[name, character] : names) {
            if (!text.starts_with(name)) continue;
            out += character;
            text.remove_prefix(name.size());
            named = true;
            break;
        }
        if (named) continue;
        out += text.front();
        text.remove_prefix(1);
    }
    return out;
}

// Rhythmbox writes one element without attributes for each value of a song,
// and a location is an address whose other characters are percent-encoded.
Library readRhythmbox(std::string_view text)
{
    Library library{.player = "Rhythmbox"};
    constexpr std::string_view opening = "<entry type=\"song\"";
    for (std::size_t at = text.find(opening); at != std::string_view::npos; at = text.find(opening, at)) {
        const auto end = text.find("</entry>", at);
        if (end == std::string_view::npos) break;
        const auto entry = text.substr(at, end - at);
        at = end;
        const auto value = [entry](std::string_view name) -> std::string_view {
            const std::string open = std::format("<{}>", name);
            const auto from = entry.find(open);
            if (from == std::string_view::npos) return {};
            const auto rest = entry.substr(from + open.size());
            return rest.substr(0, rest.find('<'));
        };
        const auto number = [&](std::string_view name) {
            const auto digits = value(name);
            double parsed = 0;
            std::from_chars(digits.data(), digits.data() + digits.size(), parsed);
            return parsed;
        };
        library.add(localPath(unescapeXml(value("location"))), number("rating"), 5);
        if (number("play-count") > 0) ++library.playCounts;
    }
    return library;
}

std::expected<Library, std::string> readLibrary(const fs::path &file, const fs::path &music)
{
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return std::unexpected(std::format("There is no file {}", file.string()));
    char header[15] = {};
    std::ifstream(file, std::ios::binary).read(header, sizeof(header));
    if (std::string_view(header, sizeof(header)) == "SQLite format 3") return readDatabase(file, music);
    const auto text = nj::readFileText(file, maxLibraryBytes);
    if (!text) return std::unexpected(text.error());
    if (std::string_view(*text).substr(0, 4096).contains("<rhythmdb")) return readRhythmbox(*text);
    return std::unexpected("This is not a library file from Rhythmbox, Strawberry, Clementine or MPD");
}

} // namespace

int runRatingsImport(std::vector<std::string> arguments, bool json)
{
    const auto refuse = [json](const std::string &message) {
        if (json) std::puts(nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
        else std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
        return 1;
    };
    const bool apply = std::erase(arguments, "--apply") > 0;
    const bool replace = std::erase(arguments, "--replace") > 0;
    fs::path music;
    if (const auto at = std::ranges::find(arguments, std::string("--music")); at != arguments.end() && at + 1 != arguments.end()) {
        music = fs::absolute(*(at + 1)).lexically_normal();
        arguments.erase(at, at + 2);
    }
    if (arguments.size() != 1 || arguments.front().starts_with("--"))
        return refuse("Usage: muzaiten import ratings FILE [--music FOLDER] [--replace] [--apply]");
    const auto library = readLibrary(arguments.front(), music);
    if (!library) return refuse(library.error());

    const auto generation = StoreGeneration::process();
    const std::string path = IpcSocket::serverPath(AppPaths::stateDir(generation.profile(), true));
    nj::UnixClientSocket socket;
    if (!socket.connect(path, connectTimeoutMs)) return refuse("Start muzaiten first, so that it can find the songs");
    const auto ask = [&](const char *command, Json args) -> std::optional<Json> {
        if (const auto core = generation.selectedCore()) args["store_generation"] = core->generationId().text();
        if (!socket.writeAll(nj::dumpJsonSafe(Json{{"command", command}, {"args", std::move(args)}}) + '\n', replyTimeoutMs))
            return std::nullopt;
        const auto line = socket.readLine(maxReplyBytes, replyTimeoutMs);
        if (!line) return std::nullopt;
        auto reply = nj::parseJson(*line);
        if (!reply) return std::nullopt;
        return std::move(*reply);
    };

    std::int64_t rated = 0, same = 0, kept = 0, missing = 0, failed = 0;
    std::string firstMissing, firstError;
    for (const auto &rating : library->ratings) {
        const auto details = ask("library-track-details", Json{{"path", rating.path}});
        if (!details) return refuse(std::format("The player closed after {} ratings", rated));
        if (!nj::getBool(*details, "found") || nj::getString(*details, "origin") != "library") {
            if (missing++ == 0) firstMissing = rating.path;
            continue;
        }
        const auto current = nj::getInt64(nj::getObjectOrEmpty(*details, "rating"), "effective_rating", -1);
        if (current == rating.value) {
            ++same;
        } else if (current >= 0 && !replace) {
            ++kept;
        } else if (!apply) {
            ++rated;
        } else {
            const auto reply = ask("rate", Json{{"path", rating.path}, {"rating", rating.value}});
            if (!reply) return refuse(std::format("The player closed after {} ratings", rated));
            if (nj::getBool(*reply, "ok")) ++rated;
            else if (failed++ == 0) firstError = nj::getString(*reply, "error");
        }
    }

    if (json) {
        std::puts(nj::dumpJsonSafe(Json{{"ok", failed == 0}, {"player", library->player}, {"applied", apply},
                                        {"found", library->ratings.size()}, {"rated", rated}, {"same", same},
                                        {"kept", kept}, {"missing", missing}, {"first_missing", firstMissing}, {"failed", failed},
                                        {"play_counts_left_out", library->playCounts}}).c_str());
        return failed == 0 ? 0 : 1;
    }
    std::printf("%s: %zu rated songs\n", library->player.c_str(), library->ratings.size());
    std::printf("%s %lld, already the same %lld, kept your own %lld, not in your library %lld\n",
                apply ? "rated" : "would rate", static_cast<long long>(rated), static_cast<long long>(same),
                static_cast<long long>(kept), static_cast<long long>(missing));
    if (missing > 0) std::printf("first one missing: %s\n", firstMissing.c_str());
    if (library->playCounts > 0)
        std::printf("play counts of %lld songs are left out\n", static_cast<long long>(library->playCounts));
    if (!apply && rated > 0) std::puts("nothing changed yet; add --apply to rate them");
    if (failed > 0) return refuse(std::format("{} ratings failed: {}", failed, firstError));
    return 0;
}
