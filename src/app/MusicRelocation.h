#pragma once

#include "app/StoreGeneration.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

// Moves what the older storage knows about songs to the place where their files
// are now, for a music folder that was moved or a library that came from
// another computer. The path is the identity of a song there, so everything
// that a listener added stays behind when the path changes.
//
// A song moves only when its new file is certain. One that is in doubt, or that
// is missing, keeps its old path and everything attached to it. Core storage
// follows files by their content during a scan and is refused here.
namespace MusicRelocation {

enum class Verdict : std::uint8_t {
    SamePlace, // same path below the new folder
    Renamed,   // elsewhere below the new folder
    Doubtful,
    Missing,
};

struct Song {
    std::string from;
    std::string to; // empty unless it moves
    Verdict verdict = Verdict::Missing;
    std::string reason;
    // What the listener added, to show what is at stake.
    bool rated = false;
    bool flagged = false;
    std::int64_t playlistPlaces = 0;
    std::int64_t plays = 0;

    bool moves() const { return verdict == Verdict::SamePlace || verdict == Verdict::Renamed; }
};

struct Plan {
    std::string from;
    std::string to;
    std::vector<Song> songs; // by old path
    // Identifies exactly these moves. Applying asks for it, so that what is
    // written is what was shown.
    std::string code;
    bool oldFolderExists = false;

    std::int64_t count(Verdict verdict) const;
};

// Reads files and stores and changes neither. `progress` gets songs done and in total.
std::expected<Plan, std::string> plan(const StoreGeneration &generation, const std::filesystem::path &from,
    const std::filesystem::path &to, const std::function<void(std::size_t, std::size_t)> &progress = {});

// Writes a plan. The caller holds the profile lock and has a backup. Each store
// changes in one transaction and the library goes last, so running the same
// step again finishes an interrupted one.
std::expected<void, std::string> apply(const StoreGeneration &generation, const Plan &plan);

} // namespace MusicRelocation
