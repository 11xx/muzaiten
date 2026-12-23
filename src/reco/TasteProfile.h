#pragma once

#include "app/StoreFile.h"

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace TrackScorer { struct Candidate; }

struct TasteProfile {
    struct Quantiles {
        double q25 = 0.0;
        double q50 = 0.0;
        double q75 = 0.0;
    };
    std::map<std::string, double> genres;
    std::map<std::string, Quantiles> features;
    std::map<std::string, double> decades;
};

namespace muzaiten::domain { class CorePath; }

namespace TasteProfiles {

// Bounds an exchange profile both as received and in its normalized form.
inline constexpr std::ptrdiff_t MaximumBytes = 64 * 1024;
inline constexpr int MinimumSupport = 5;
inline constexpr double MaximumScore = 3.0;
// Reads and writes of the seed store share these bounds: every store this module
// writes loads back, and a write that would break either bound changes nothing.
inline constexpr int MaximumSeeds = 32;
inline constexpr std::ptrdiff_t MaximumStoreBytes = 4 * 1024 * 1024;

std::string contentsDescription();
bool validName(const std::string &name);
bool parse(std::string_view bytes, TasteProfile *profile, std::string *error);
bool encode(const TasteProfile &profile, std::string *bytes, std::string *error);
// True when the canonical serialization of profile is larger than MaximumBytes.
bool exceedsBound(const TasteProfile &profile);
bool read(const std::string &path, TasteProfile *profile, std::string *error);
bool write(const std::string &path, std::string_view preview, bool replace, std::string *error);
bool aggregate(const std::vector<TrackScorer::Candidate> &tracks, bool optIn, bool includeDecades,
               TasteProfile *profile, std::string *error);
bool fromLibrary(const StoreFile &library, const std::string &featuresPath, bool optIn,
                 bool includeDecades, TasteProfile *profile, std::string *error,
                 const muzaiten::domain::CorePath *selected = nullptr);
// The tracks fromLibrary() aggregates: playable library-root tracks not kept
// out of learning, with canonical genres and feature scalars. Opens its own
// read-only connections, so it may run on any thread.
bool libraryCandidates(const StoreFile &library, const std::string &featuresPath,
                       std::vector<TrackScorer::Candidate> *tracks, std::string *error,
                       const muzaiten::domain::CorePath *selected = nullptr);
// Merge alias-canonicalized labels, drop invalid labels and normalize retained shares.
TasteProfile withAliases(const TasteProfile &profile,
                         const std::unordered_map<std::string, std::string> &aliases);
double similarity(const TasteProfile &profile, const TrackScorer::Candidate &candidate);

// Names are local seed labels and are absent from exchange files. Import does
// not select a seed; sessions own a copy once the listener selects one.
std::string storagePath();
bool load(std::map<std::string, TasteProfile> *profiles, std::string *error);
bool importProfile(const std::string &name, const TasteProfile &profile, bool replace,
                   bool dryRun, std::string *error);
bool remove(const std::string &name, std::string *error);

} // namespace TasteProfiles
