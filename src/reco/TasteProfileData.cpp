#include "reco/TasteProfile.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "db/Database.h"
#include "features/FeatureStore.h"
#include "native/Crypto.h"
#include "projections/CatalogueSnapshot.h"
#include "reco/GenreCuration.h"
#include "reco/SelectedRadioLibrary.h"
#include "reco/TrackScorer.h"

#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

namespace TasteProfiles {

bool fromLibrary(const StoreFile &libraryFile, const std::string &featuresPath, bool optIn,
                 bool includeDecades, TasteProfile *profile, std::string *error,
                 const muzaiten::domain::CorePath *selected)
{
    if (!optIn) {
        *error = "Taste export requires explicit opt-in on every invocation: --opt-in.";
        return false;
    }
    std::vector<TrackScorer::Candidate> tracks;
    return libraryCandidates(libraryFile, featuresPath, &tracks, error, selected)
        && aggregate(tracks, optIn, includeDecades, profile, error);
}

bool libraryCandidates(const StoreFile &libraryFile, const std::string &featuresPath,
                       std::vector<TrackScorer::Candidate> *candidates, std::string *error,
                       const muzaiten::domain::CorePath *selected)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::path(libraryFile.path()), ec)) {
        *error = "No local library is available for taste export.";
        return false;
    }
    std::vector<TrackScorer::Candidate> &tracks = *candidates;
    tracks.clear();
    FeatureStore rawFeatures(featuresPath);
    std::unique_ptr<FeatureStore> selectedFeatures;
    {
        Database library("taste-export-" + muzaiten::native::randomUuidV4());
        const auto unreadable = [error](const std::string &reason) {
            *error = "Could not read taste aggregates from the local library: " + reason + ".";
            return false;
        };
        if (!library.openReadOnly(libraryFile.path())) {
            return unreadable(library.lastError());
        }
        std::vector<RadioCandidateRow> rows;
        std::unordered_set<std::string> noLearn;
        muzaiten::domain::GenreSettings settings;
        if (selected) {
            auto core = SelectedRadioLibrary::CoreStore::open(*selected);
            if (!core) return unreadable(core.error().detail);
            auto selectedSettings = core->genreSettings();
            if (!selectedSettings) return unreadable(selectedSettings.error().detail);
            settings = std::move(*selectedSettings);

            auto handle = SelectedRadioLibrary::openSnapshot(*core, library, *selected, /*allowCompile=*/true);
            if (!handle) return unreadable(handle.error().detail);
            if (handle->snapshot && !handle->hasBridged) {
                using namespace muzaiten::projections;
                const auto &snap = *handle->snapshot;
                const CatalogueDelta *delta = handle->delta.get();
                const bool hasDelta = delta != nullptr && !delta->isEmpty();
                const auto packedTracks = snap.tracks();
                rows.reserve(packedTracks.size());
                for (std::size_t i = 0; i < packedTracks.size(); ++i) {
                    const PackedTrack &tr = packedTracks[i];
                    if ((tr.flags & TrackFlagMpd) || !(tr.flags & TrackFlagSupportedAudio)
                        || (tr.flags & TrackFlagHasScanError) || !(tr.flags & TrackFlagHasLocalFile)
                        || !(tr.flags & TrackFlagHasLocalCatalogue)) {
                        continue;
                    }
                    if (i > 0 && tr.path == packedTracks[i - 1].path) continue;
                    const auto idx = static_cast<std::uint32_t>(i);
                    bool trackNoLearn = (tr.flags & TrackFlagNoLearn) != 0;
                    if (hasDelta) {
                        bool never = false, pin = false;
                        snap.resolveCanonicalRadioFlags(idx, delta, never, trackNoLearn, pin);
                    }
                    if (!trackNoLearn) {
                        rows.push_back(SelectedRadioLibrary::candidateRow(snap, idx, delta));
                    }
                }
                selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, snap);
            } else {
                auto files = SelectedRadioLibrary::read(*core, library, selected);
                if (!files) return unreadable(files.error().detail);
                selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, *files);
                rows.reserve(files->size());
                for (const auto &[path, file] : *files) {
                    if (!file.canonicalNoLearn && !file.noLearn) {
                        rows.push_back(SelectedRadioLibrary::candidateRow(file));
                    }
                }
            }
        } else {
            std::string reason;
            if (!library.libraryRadioRows(&rows, &reason)) return unreadable(reason);
            noLearn = library.flaggedPaths(Database::TrackFlag::NoLearn);
            settings = GenreCuration::legacySettings(library);
        }
        const auto &[aliases, ignored] = settings;
        tracks.reserve(rows.size());
        for (const RadioCandidateRow &row : rows) {
            if (noLearn.contains(row.path)) {
                continue;
            }
            TrackScorer::Candidate track;
            track.path = row.path;
            // The scanner names a missing artist "[unknown artist]" and takes the
            // title from the file name, which tells no two songs apart. Without a
            // song key the path does.
            const std::string artist = FoldKey::fold(row.artistName);
            if (!row.mbRecordingId.empty() || (!artist.empty() && artist != "[unknown artist]")) {
                track.songKey = FoldKey::songKey(row.mbRecordingId, row.artistName, row.title);
            }
            track.year = row.year;
            for (const std::string &raw : row.genresFolded) {
                const std::string genreStd = GenreTags::canonical(GenreTags::folded(raw), aliases);
                if (!ignored.contains(genreStd) && !GenreTags::isNonGenre(genreStd)) {
                    track.genresFolded.push_back(genreStd);
                }
            }
            tracks.push_back(std::move(track));
        }
    }
    const auto &features = selectedFeatures ? *selectedFeatures : rawFeatures;
    const auto groups = features.contentGroupsForSongIdentity();
    std::unordered_set<std::int64_t> uniqueGroups;
    uniqueGroups.reserve(tracks.size());
    for (const auto &track : tracks) {
        if (const auto it = groups.find(track.path); it != groups.end() && it->second >= 0) {
            uniqueGroups.insert(it->second);
        }
    }
    const std::vector<std::int64_t> groupList(uniqueGroups.begin(), uniqueGroups.end());
    const auto scalarsByGroup = features.scalarsForGroups(groupList);
    for (auto &track : tracks) {
        const auto git = groups.find(track.path);
        const std::int64_t group = git != groups.end() ? git->second : -1;
        track.contentGroupId = group;
        if (group < 0) {
            continue;
        }
        if (const auto sit = scalarsByGroup.find(group); sit != scalarsByGroup.end() && sit->second.valid) {
            track.tempoBpm = sit->second.tempoBpm;
            track.energy = sit->second.energy;
        }
    }
    return true;
}

} // namespace TasteProfiles
