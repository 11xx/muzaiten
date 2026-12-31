#include "cli/RelocateCli.h"

#include "app/AppPaths.h"
#include "app/MusicRelocation.h"
#include "app/ProfileBackup.h"
#include "app/StoreGeneration.h"
#include "ipc/IpcServer.h"
#include "native/Json.h"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>

namespace {

using muzaiten::native::Json;
namespace nj = muzaiten::native;
using MusicRelocation::Plan;
using MusicRelocation::Song;
using MusicRelocation::Verdict;

constexpr std::size_t shownSongs = 20;

int fail(const std::string &message, bool json)
{
    if (json) std::printf("%s\n", nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
    else std::fprintf(stderr, "muzaiten: %s.\n", message.c_str());
    return 1;
}

std::string quoted(const std::string &text)
{
    std::string out = "'";
    for (const char letter : text) {
        if (letter == '\'') out += "'\\''";
        else out += letter;
    }
    return out + "'";
}

const char *plural(std::int64_t count, const char *one, const char *many) { return count == 1 ? one : many; }

bool dear(const Song &song) { return song.rated || song.flagged || song.playlistPlaces > 0; }

void printSongs(const Plan &plan, Verdict verdict, const char *title)
{
    std::vector<const Song *> songs;
    for (const auto &song : plan.songs) {
        if (song.verdict == verdict) songs.push_back(&song);
    }
    if (songs.empty()) return;
    // What the listener would miss comes first.
    std::ranges::stable_sort(songs, std::ranges::greater(), [](const Song *song) { return dear(*song); });
    std::printf("\n%s\n", title);
    for (std::size_t index = 0; index < std::min(songs.size(), shownSongs); ++index) {
        const auto &song = *songs[index];
        std::string added;
        if (song.rated) added += ", rated";
        if (song.playlistPlaces > 0) added += std::format(", in playlists {} {}", song.playlistPlaces,
                                                         plural(song.playlistPlaces, "time", "times"));
        const auto name = song.from.substr(plan.from.size() + 1);
        if (verdict == Verdict::Renamed) std::printf("  %s\n    is now %s\n", name.c_str(), song.to.substr(plan.to.size() + 1).c_str());
        else if (verdict == Verdict::Doubtful) std::printf("  %s: %s%s\n", name.c_str(), song.reason.c_str(), added.c_str());
        else std::printf("  %s%s\n", name.c_str(), added.c_str());
    }
    if (songs.size() > shownSongs) std::printf("  and %zu more, see --json\n", songs.size() - shownSongs);
}

Json planJson(const Plan &plan)
{
    static constexpr const char *names[]{"same_place", "renamed", "doubtful", "missing"};
    Json songs = Json::array();
    for (const auto &song : plan.songs) {
        Json one{{"from", song.from}, {"verdict", names[static_cast<std::size_t>(song.verdict)]},
                 {"rated", song.rated}, {"playlist_places", song.playlistPlaces}, {"plays", song.plays}};
        if (song.moves()) one["to"] = song.to;
        else one["reason"] = song.reason;
        songs.push_back(std::move(one));
    }
    return {{"ok", true}, {"applied", false}, {"from", plan.from}, {"to", plan.to}, {"code", plan.code},
            {"same_place", plan.count(Verdict::SamePlace)}, {"renamed", plan.count(Verdict::Renamed)},
            {"doubtful", plan.count(Verdict::Doubtful)}, {"missing", plan.count(Verdict::Missing)},
            {"old_folder_exists", plan.oldFolderExists}, {"songs", std::move(songs)}};
}

void printPlan(const Plan &plan)
{
    std::int64_t ratings = 0, places = 0, plays = 0;
    for (const auto &song : plan.songs) {
        if (!song.moves()) continue;
        ratings += song.rated ? 1 : 0;
        places += song.playlistPlaces;
        plays += song.plays;
    }
    const auto same = plan.count(Verdict::SamePlace), renamed = plan.count(Verdict::Renamed);
    const auto doubtful = plan.count(Verdict::Doubtful), missing = plan.count(Verdict::Missing);
    std::printf("Nothing has been changed. This is what would happen:\n\n");
    std::printf("%6lld %s found at the same place in the new folder\n", static_cast<long long>(same), plural(same, "song", "songs"));
    std::printf("%6lld %s found under another name\n", static_cast<long long>(renamed), plural(renamed, "song", "songs"));
    std::printf("%6lld %s in doubt, left as they are\n", static_cast<long long>(doubtful), plural(doubtful, "song", "songs"));
    std::printf("%6lld %s not found, left as they are\n", static_cast<long long>(missing), plural(missing, "song", "songs"));
    std::printf("\nThe songs that were found take %lld %s, %lld playlist %s and %lld %s with them.\n",
        static_cast<long long>(ratings), plural(ratings, "rating", "ratings"), static_cast<long long>(places),
        plural(places, "place", "places"), static_cast<long long>(plays), plural(plays, "play", "plays"));
    if (plan.oldFolderExists) std::printf("The old folder is still there. The player will use the new one.\n");
    printSongs(plan, Verdict::Renamed, "Under another name:");
    printSongs(plan, Verdict::Doubtful, "In doubt:");
    printSongs(plan, Verdict::Missing, "Not found:");
    if (same + renamed == 0) return;
    std::printf("\nTo go ahead, close the player and give a folder for the backup that is made first:\n"
                "  muzaiten relocate %s %s --apply %s --backup FOLDER\n",
        quoted(plan.from).c_str(), quoted(plan.to).c_str(), plan.code.c_str());
}

} // namespace

int runRelocateCli(std::vector<std::string> arguments, bool json)
{
    std::string code, backup;
    std::vector<std::string> folders;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const auto &argument = arguments[index];
        if ((argument == "--apply" || argument == "--backup") && index + 1 < arguments.size())
            (argument == "--apply" ? code : backup) = arguments[++index];
        else folders.push_back(argument);
    }
    if (folders.size() != 2 || folders[0].starts_with('-') || folders[1].starts_with('-') || code.empty() != backup.empty()) {
        std::fprintf(stderr, "Usage: muzaiten relocate OLD NEW [--apply CODE --backup FOLDER]\n");
        return 2;
    }
    const auto absolute = [](const std::string &path) { return std::filesystem::absolute(path); };
    try {
        const auto generation = StoreGeneration::process();
        IpcServer::ProfileLock lock;
        // The plan is made again under the lock, so nothing can change after it is compared.
        if (!code.empty() && !lock.acquire(AppPaths::stateDir(generation.profile(), true)))
            return fail("close the player first", json);
        const bool showProgress = !json && ::isatty(STDERR_FILENO) != 0;
        auto plan = MusicRelocation::plan(generation, absolute(folders[0]), absolute(folders[1]),
            [showProgress](std::size_t done, std::size_t total) {
                if (showProgress && done % 500 == 0) std::fprintf(stderr, "\rLooking at song %zu of %zu", done + 1, total);
            });
        if (showProgress) std::fprintf(stderr, "\r\033[K");
        if (!plan) return fail(plan.error(), json);
        if (code.empty()) {
            if (json) std::printf("%s\n", nj::dumpJsonSafe(planJson(*plan)).c_str());
            else printPlan(*plan);
            return 0;
        }
        if (code != plan->code)
            return fail("the files or the library changed since that code was shown. Nothing was changed. Run it again without --apply", json);
        const auto saved = ProfileBackup::create(generation, absolute(backup));
        if (!saved) return fail("the backup failed and nothing was changed: " + saved.error(), json);
        if (const auto applied = MusicRelocation::apply(generation, *plan); !applied)
            return fail(std::format("{}. Run the same two steps again, or restore {}", applied.error(), saved->folder.string()), json);
        const auto moved = plan->count(Verdict::SamePlace) + plan->count(Verdict::Renamed);
        if (json) {
            auto result = planJson(*plan);
            result["applied"] = true;
            result["backup"] = saved->folder.string();
            std::printf("%s\n", nj::dumpJsonSafe(result).c_str());
            return 0;
        }
        std::printf("Moved %lld %s. The state from before is in %s\n", static_cast<long long>(moved),
            plural(moved, "song", "songs"), saved->folder.c_str());
        std::printf("Scan the library once in the player to add what is new in the folder.\n");
        return 0;
    } catch (const StoreGeneration::Refusal &refusal) {
        return fail(refusal.what(), json);
    }
}
