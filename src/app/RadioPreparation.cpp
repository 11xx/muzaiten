#include "app/RadioPreparation.h"

#include "core/FoldKey.h"
#include "core/MediaRef.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "features/FeatureStore.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "reco/AffinityPool.h"
#include "reco/GenreCuration.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioHistory.h"
#include "reco/WeightLearnerData.h"
#include "musicdata/RecordShape.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "projections/CatalogueCompiler.h"
#include "projections/CatalogueSnapshot.h"
#include "projections/HistoryAffinityProjection.h"
#include "reco/RadioSession.h"
#include "runtime/LocalCatalogue.h"
#include "scrobble/ListenHistoryStore.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <random>
#include <ranges>
#include <unordered_map>

namespace {

std::mt19937_64 &threadRng()
{
    thread_local std::mt19937_64 engine = [] {
        const auto seedBytes = muzaiten::native::randomBytes(8);
        std::uint64_t seed = 0x9E3779B97F4A7C15ULL;
        if (seedBytes.size() == sizeof(seed)) {
            std::memcpy(&seed, seedBytes.data(), sizeof(seed));
        }
        return std::mt19937_64(seed);
    }();
    return engine;
}

constexpr int kRadioNeighborAugmentLimit = 200;
// The analyzer publishes a top-100 graph by default.
constexpr int kSelectedNeighborAugmentLimit = 100;
// Maximum number of top 1-hop neighbor groups expanded into 2-hop sonic candidates.
constexpr int kSecondHopSeedGroupLimit = 30;
// Minimum sonic pool size before supplementing with genre-matched rows.
constexpr int kMinimumSonicPoolBeforeGenreSupplement = 500;

struct ArtistQueryMatcher {
    std::string foldedTarget;
    std::unordered_set<std::string> targetTokens;

    explicit ArtistQueryMatcher(std::string_view artist)
        : foldedTarget(FoldKey::fold(artist))
    {
        for (auto &tok : FoldKey::artistTokens(artist)) {
            targetTokens.insert(std::move(tok));
        }
    }

    bool matchesSingleField(std::string_view field) const
    {
        if (foldedTarget.empty() || field.empty()) return false;
        if (FoldKey::fold(field) == foldedTarget) return true;
        return targetTokens.size() == 1 && FoldKey::artistsOverlap(field, targetTokens);
    }

    bool matches(std::string_view albumArtist, std::string_view trackArtist) const
    {
        return matchesSingleField(albumArtist) || matchesSingleField(trackArtist);
    }
};

// Leading 4-digit release year from a track's date fields (original date wins);
// 0 when neither carries a parseable year.
int trackYear(const Track &track)
{
    for (const std::string *date : {&track.originalDate, &track.date}) {
        if (date->size() < 4) continue;
        int year = 0;
        const auto [ptr, ec] = std::from_chars(date->data(), date->data() + 4, year);
        if (ec == std::errc() && ptr == date->data() + 4 && year > 0) return year;
    }
    return 0;
}

std::pair<std::unordered_map<std::string, std::string>, std::unordered_set<std::string>>
unpackGenreSettings(const muzaiten::domain::GenreSettings &s)
{
    std::unordered_map<std::string, std::string> aliases(s.aliases.begin(), s.aliases.end());
    std::unordered_set<std::string> ignored(s.ignored.begin(), s.ignored.end());
    return {std::move(aliases), std::move(ignored)};
}

std::vector<std::string> canonicalRadioGenres(const std::vector<std::string> &foldedGenres,
                                              const std::unordered_map<std::string, std::string> &aliases,
                                              const std::unordered_set<std::string> &ignored)
{
    std::vector<std::string> genres;
    std::unordered_set<std::string> seen;
    genres.reserve(foldedGenres.size());
    for (const std::string &genre : foldedGenres) {
        const std::string canonical = GenreTags::canonical(genre, aliases);
        if (canonical.empty() || GenreTags::isNonGenre(canonical) || ignored.contains(canonical)
            || seen.contains(canonical)) {
            continue;
        }
        seen.insert(canonical);
        genres.push_back(canonical);
    }
    return genres;
}

std::string songKeyForFile(const std::string &path, const std::string &mbRecordingId,
                           const std::string &artist, const std::string &title)
{
    return mbRecordingId.empty() && !textIdentifiesSong(artist)
        ? "path:" + path
        : FoldKey::songKey(mbRecordingId, artist, title);
}

TrackScorer::Candidate candidateFromRow(const RadioCandidateRow &row,
                                        const std::unordered_map<std::string, std::string> &genreAliases,
                                        const std::unordered_set<std::string> &ignoredRadioGenres,
                                        const std::unordered_map<std::string, std::string> &resolvedSongKeys)
{
    TrackScorer::Candidate candidate;
    candidate.path = row.path;
    if (const auto it = resolvedSongKeys.find(row.path); it != resolvedSongKeys.end()) {
        candidate.songKey = it->second;
    } else {
        candidate.songKey = songKeyForFile(row.path, row.mbRecordingId, row.artistName, row.title);
    }
    candidate.artistFolded = FoldKey::fold(row.artistName);
    candidate.albumKey = FoldKey::albumGroupKey(row.releaseGroupId, row.albumArtistName, row.albumTitle);
    candidate.genresFolded = canonicalRadioGenres(row.genresFolded, genreAliases, ignoredRadioGenres);
    candidate.year = row.year;
    candidate.effectiveRating0To100 = row.effectiveRating0To100;
    candidate.hasUserRating = row.hasUserRating;
    return candidate;
}

std::vector<std::string> mediaTagsForPath(const Database &db, const std::string &path)
{
    std::vector<std::string> media;
    const MetadataBlob::FullMetadata metadata = db.fullMetadata(path);
    for (const auto &[k, vals] : metadata.tags) {
        if (k.size() == 5 && std::ranges::equal(k, std::string_view("MEDIA"), [](char a, char b) {
                return (a >= 'a' && a <= 'z' ? a - 32 : a) == b;
            })) {
            for (const auto &v : vals) media.push_back(v);
        }
    }
    return media;
}

QualityRank::Copy qualityCopyForTrack(const Track &track, const std::vector<std::string> &mediaTags)
{
    return QualityRank::Copy{
        track.path,
        track.codec,
        track.bitDepth,
        track.sampleRateHz,
        track.bitrateKbps,
        mediaTags,
    };
}

void applyFeatureScalars(TrackScorer::Candidate &candidate, const FeatureStore::Scalars &scalars)
{
    if (!scalars.valid) {
        return;
    }
    if (scalars.tempoBpm > 0.0) {
        candidate.tempoBpm = scalars.tempoBpm;
    }
    if (scalars.energy >= 0.0) {
        candidate.energy = scalars.energy;
    }
}

TrackScorer::Affinity affinityFromRow(const ListenHistoryStore::TrackAffinityRow &row)
{
    TrackScorer::Affinity affinity;
    affinity.playEvents = row.playEvents;
    affinity.finished = row.finished;
    affinity.skipped = row.skipped;
    affinity.lastPlayedAtSecs = row.lastPlayedAtSecs;
    affinity.listenCount = row.listenCount;
    affinity.baselineMax = row.baselineMax;
    return affinity;
}

std::string jsonStr(const muzaiten::native::Json &obj, std::string_view key)
{
    if (!obj.is_object()) return {};
    const auto it = obj.find(std::string(key));
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string{};
}

} // namespace

bool textIdentifiesSong(std::string_view artist)
{
    const std::string folded = FoldKey::fold(artist);
    return !folded.empty() && folded != "[unknown artist]";
}

RadioSources::RadioSources(const Database *library, const FeatureStore *features, const ListenHistoryStore *history)
    : m_library(library)
    , m_features(features != nullptr && features->isOpen() ? features : nullptr)
    , m_history(history)
{
}

struct RadioSources::Selected {
    explicit Selected(std::shared_ptr<const muzaiten::domain::HistoryPath> selected,
                      std::shared_ptr<const GroupPeersMap> peers, std::function<bool()> stop)
        : path(std::move(selected))
        , ratingsReadAt(muzaiten::projections::CatalogueRegistry::deltaFor(
              muzaiten::projections::catalogueProjectionPath(path->corePath()))->version())
        , core(muzaiten::domain::CoreStore::open(path->corePath()))
        , groupPeers(std::move(peers))
        , cancelled(std::move(stop)) {}

    std::shared_ptr<const muzaiten::domain::HistoryPath> path;
    std::uint64_t ratingsReadAt; // before core opens its read transaction
    muzaiten::domain::CoreResult<muzaiten::domain::CoreStore> core;
    std::shared_ptr<const GroupPeersMap> groupPeers;
    std::function<bool()> cancelled;
    bool snapshotAttempted = false;
    bool snapshotCompiled = false;
    bool hasBridged = false;
    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot;
    std::shared_ptr<muzaiten::projections::CatalogueDelta> snapshotDelta;
    std::optional<SelectedRadioLibrary::Files> files;
    std::unordered_map<std::string, std::optional<SelectedRadioLibrary::File>> pointFiles;
    std::unique_ptr<FeatureStore> analysis;
    std::string readError;
};

RadioSources::RadioSources(const Database *library, const FeatureStore *features,
    std::shared_ptr<const muzaiten::domain::HistoryPath> selected,
    std::shared_ptr<const GroupPeersMap> groupPeers, std::function<bool()> cancelled)
    : RadioSources(library, features, static_cast<const ListenHistoryStore *>(nullptr))
{
    m_selected = std::make_shared<Selected>(std::move(selected), std::move(groupPeers), std::move(cancelled));
}

bool RadioSources::isOpen() const
{
    return error().empty();
}

std::string RadioSources::error() const
{
    if (!m_selected) return {};
    if (!m_selected->core) return m_selected->core.error().detail;
    return m_selected->readError;
}

muzaiten::domain::CoreResult<muzaiten::domain::GenreSettings> RadioSources::genreSettings() const
{
    if (!m_selected) return m_library ? GenreCuration::legacySettings(*m_library) : muzaiten::domain::GenreSettings{};
    if (!m_selected->core) return std::unexpected(m_selected->core.error());
    auto settings = m_selected->core->genreSettings();
    if (!settings) m_selected->readError = settings.error().detail;
    return settings;
}

std::int64_t RadioSources::revision() const
{
    if (!m_selected) return m_library ? m_library->searchContentState().revision : -1;
    if (!m_selected->core) return -1;
    const auto revision = m_selected->core->localCatalogueRevision();
    return revision ? revision->revision : -1;
}

namespace {
bool isSnapshotRadioTrack(const muzaiten::projections::PackedTrack &tr) noexcept
{
    using namespace muzaiten::projections;
    return !(tr.flags & TrackFlagMpd)
        && (tr.flags & TrackFlagSupportedAudio)
        && !(tr.flags & TrackFlagHasScanError)
        && (tr.flags & TrackFlagHasLocalFile)
        && (tr.flags & TrackFlagHasLocalCatalogue);
}
} // namespace

bool RadioSources::ensureCatalogueSnapshot(bool allowCompile) const
{
    if (!m_selected || !m_selected->core || !m_library) return false;
    if (m_selected->snapshot && (!allowCompile || m_selected->snapshotCompiled)) {
        return !m_selected->hasBridged;
    }
    if (m_selected->snapshotAttempted && (!allowCompile || m_selected->snapshotCompiled)) {
        return m_selected->snapshot != nullptr && !m_selected->hasBridged;
    }
    m_selected->snapshotAttempted = true;
    if (allowCompile) m_selected->snapshotCompiled = true;
    auto handle = SelectedRadioLibrary::openSnapshot(
        *m_selected->core, *m_library, m_selected->path->corePath(), allowCompile, m_selected->ratingsReadAt,
        m_selected->cancelled);
    if (!handle) {
        m_selected->readError = handle.error().detail;
        return false;
    }
    m_selected->snapshot = std::move(handle->snapshot);
    m_selected->snapshotDelta = std::move(handle->delta);
    m_selected->hasBridged = handle->hasBridged;
    return m_selected->snapshot != nullptr && !m_selected->hasBridged;
}

const SelectedRadioLibrary::Files &RadioSources::localFiles() const
{
    if (!m_selected->files) {
        m_selected->files.emplace();
        if (m_selected->core && m_library) {
            const auto corePath = m_selected->path->corePath();
            const auto files = SelectedRadioLibrary::read(*m_selected->core, *m_library, &corePath, m_selected->cancelled);
            if (files) *m_selected->files = std::move(*files);
            else m_selected->readError = files.error().detail;
        }
    }
    return *m_selected->files;
}

const SelectedRadioLibrary::File *RadioSources::localFile(const std::string &path) const
{
    if (!m_selected || path.empty()) return nullptr;
    if (m_selected->files) {
        const auto it = m_selected->files->find(path);
        return it == m_selected->files->end() ? nullptr : &it->second;
    }
    if (const auto cached = m_selected->pointFiles.find(path); cached != m_selected->pointFiles.end()) {
        return cached->second ? &(*cached->second) : nullptr;
    }
    if (ensureCatalogueSnapshot(/*allowCompile=*/false) || m_selected->snapshot) {
        const auto &snap = *m_selected->snapshot;
        if (const auto idx = snap.findFirstTrackByPath(path);
            idx && isSnapshotRadioTrack(snap.tracks()[*idx])) {
            const auto *delta = m_selected->snapshotDelta.get();
            SelectedRadioLibrary::File file;
            file.track = snap.materializeRadioTrack(*idx, delta);
            file.foldedGenres = snap.trackFoldedGenres(*idx);
            file.media = snap.trackMediaTags(*idx);
            snap.resolveRadioFlags(*idx, delta, file.neverRadio, file.noLearn, file.contentPin);
            bool unusedPin = false;
            snap.resolveCanonicalRadioFlags(*idx, delta, file.canonicalNeverRadio, file.canonicalNoLearn, unusedPin);
            const auto [it, _] = m_selected->pointFiles.emplace(path, std::move(file));
            return &(*it->second);
        }
    }
    std::optional<SelectedRadioLibrary::File> loaded;
    if (m_selected->core && m_library) {
        auto result = SelectedRadioLibrary::readFile(*m_selected->core, *m_library, path);
        if (result) loaded = std::move(*result);
        else m_selected->readError = result.error().detail;
    }
    const auto [it, _] = m_selected->pointFiles.emplace(path, std::move(loaded));
    return it->second ? &(*it->second) : nullptr;
}

const FeatureStore *RadioSources::features() const
{
    if (!m_selected || !m_features) return m_features;
    if (!m_selected->analysis) {
        if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
            m_selected->analysis = SelectedRadioLibrary::analysis(*m_features, *m_selected->snapshot);
        } else {
            m_selected->analysis = SelectedRadioLibrary::analysis(*m_features, localFiles());
        }
    }
    return m_selected->analysis.get();
}

RadioSources::GroupPeersMap RadioSources::selectedGroupPeers() const
{
    if (!m_selected || !m_features) return {};
    const auto *store = features();
    return store ? store->selectedGroupPeers() : GroupPeersMap{};
}

Track RadioSources::trackForPath(const std::string &path) const
{
    if (path.empty()) return {};
    if (!m_selected) return m_library ? m_library->trackForPath(path) : Track{};
    const auto *file = localFile(path);
    return file ? file->track : Track{};
}

std::vector<Track> RadioSources::randomTracks(int count, const std::unordered_set<std::string> &excludePaths) const
{
    if (!m_selected) return m_library ? m_library->randomTracks(count, excludePaths) : std::vector<Track>{};
    if (count <= 0) return {};
    if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto *delta = m_selected->snapshotDelta.get();
        const auto tracksSpan = snap.tracks();
        std::vector<std::uint32_t> indices;
        indices.reserve(tracksSpan.size());
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            if (!excludePaths.empty() && excludePaths.contains(std::string(snap.string(tr.path)))) continue;
            indices.push_back(static_cast<std::uint32_t>(i));
        }
        std::shuffle(indices.begin(), indices.end(), threadRng());
        const std::size_t take = std::min<std::size_t>(static_cast<std::size_t>(count), indices.size());
        std::vector<Track> tracks;
        tracks.reserve(take);
        for (std::size_t i = 0; i < take; ++i) {
            tracks.push_back(snap.materializeRadioTrack(indices[i], delta));
        }
        return tracks;
    }
    std::vector<std::string> paths;
    const auto &files = localFiles();
    for (const auto &[path, _] : files) {
        if (!excludePaths.contains(path)) paths.push_back(path);
    }
    std::shuffle(paths.begin(), paths.end(), threadRng());
    const std::size_t take = std::min<std::size_t>(static_cast<std::size_t>(count), paths.size());
    std::vector<Track> tracks;
    tracks.reserve(take);
    for (std::size_t i = 0; i < take; ++i) {
        tracks.push_back(files.at(paths[i]).track);
    }
    return tracks;
}

std::vector<Track> RadioSources::tracksForArtist(const std::string &artist) const
{
    if (!m_selected) return m_library ? m_library->tracksForArtist(artist) : std::vector<Track>{};
    const ArtistQueryMatcher matcher(artist);
    if (matcher.foldedTarget.empty()) return {};
    if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto *delta = m_selected->snapshotDelta.get();
        const auto tracksSpan = snap.tracks();
        std::unordered_map<std::uint64_t, bool> refMatchCache;
        refMatchCache.reserve(1024);
        const auto refMatches = [&](muzaiten::projections::StringRef ref) -> bool {
            if (ref.len == 0) return false;
            const std::uint64_t key = (static_cast<std::uint64_t>(ref.off) << 32) | ref.len;
            if (const auto it = refMatchCache.find(key); it != refMatchCache.end()) {
                return it->second;
            }
            const bool hit = matcher.matchesSingleField(snap.string(ref));
            refMatchCache.emplace(key, hit);
            return hit;
        };
        std::vector<Track> tracks;
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            const auto albumArtistRef = (tr.flags & muzaiten::projections::TrackFlagHasRadioSummary)
                ? tr.fileAlbumArtist : tr.albumArtistName;
            if (refMatches(albumArtistRef) || refMatches(tr.artistName)) {
                tracks.push_back(snap.materializeRadioTrack(static_cast<std::uint32_t>(i), delta));
            }
        }
        return tracks;
    }
    std::vector<Track> tracks;
    for (const auto &[_, file] : localFiles()) {
        if (matcher.matches(file.track.albumArtistName, file.track.artistName)) {
            tracks.push_back(file.track);
        }
    }
    return tracks;
}

bool RadioSources::isByArtist(const Track &track, const std::string &artist) const
{
    if (track.path.empty()) return false;
    if (!m_selected) return track.albumArtistName == artist;
    return ArtistQueryMatcher(artist).matches(track.albumArtistName, track.artistName);
}

std::vector<std::pair<std::string, int>> RadioSources::genreCountsForArtist(const std::string &artist) const
{
    if (!m_selected) return m_library ? m_library->genreCountsForArtist(artist) : std::vector<std::pair<std::string, int>>{};
    const ArtistQueryMatcher matcher(artist);
    if (matcher.foldedTarget.empty()) return {};
    if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto tracksSpan = snap.tracks();
        const auto genreTable = snap.genreTable();
        const auto trackGenres = snap.trackGenres();
        std::unordered_map<std::uint64_t, bool> refMatchCache;
        refMatchCache.reserve(1024);
        const auto refMatches = [&](muzaiten::projections::StringRef ref) -> bool {
            if (ref.len == 0) return false;
            const std::uint64_t key = (static_cast<std::uint64_t>(ref.off) << 32) | ref.len;
            if (const auto it = refMatchCache.find(key); it != refMatchCache.end()) {
                return it->second;
            }
            const bool hit = matcher.matchesSingleField(snap.string(ref));
            refMatchCache.emplace(key, hit);
            return hit;
        };
        std::vector<int> counts(genreTable.size(), 0);
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            const auto albumArtistRef = (tr.flags & muzaiten::projections::TrackFlagHasRadioSummary)
                ? tr.fileAlbumArtist : tr.albumArtistName;
            if (!refMatches(albumArtistRef) && !refMatches(tr.artistName)) continue;
            if (tr.genresOff <= trackGenres.size() && tr.genresLen <= trackGenres.size() - tr.genresOff) {
                for (std::uint32_t g = 0; g < tr.genresLen; ++g) {
                    const std::uint16_t gid = trackGenres[tr.genresOff + g];
                    if (gid < counts.size()) ++counts[gid];
                }
            }
        }
        std::map<std::string, int> ordered;
        for (std::size_t gid = 0; gid < counts.size(); ++gid) {
            if (counts[gid] > 0) ordered[std::string(snap.string(genreTable[gid]))] += counts[gid];
        }
        std::vector<std::pair<std::string, int>> result;
        result.reserve(ordered.size());
        for (const auto &[k, v] : ordered) result.emplace_back(k, v);
        std::stable_sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        return result;
    }
    std::map<std::string, int> counts;
    for (const auto &[_, file] : localFiles()) {
        if (matcher.matches(file.track.albumArtistName, file.track.artistName)) {
            for (const auto &genre : file.foldedGenres) ++counts[genre];
        }
    }
    std::vector<std::pair<std::string, int>> result;
    result.reserve(counts.size());
    for (const auto &[k, v] : counts) result.emplace_back(k, v);
    std::stable_sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    return result;
}

namespace {
auto radioKey(Database::TrackFlag flag)
{
    using muzaiten::domain::RadioAnnotation;
    return flag == Database::TrackFlag::NeverRadio ? RadioAnnotation::NeverRadio : RadioAnnotation::NoLearn;
}
}

bool RadioSources::trackFlag(const std::string &path, Database::TrackFlag flag) const
{
    if (!m_selected) return m_library && m_library->trackFlag(path, flag);
    const auto *entry = localFile(path);
    if (!entry) return false;
    return flag == Database::TrackFlag::NeverRadio ? entry->neverRadio : entry->noLearn;
}

bool RadioSources::trackFlag(const Track &track, Database::TrackFlag flag) const
{
    if (!m_selected) return m_library && m_library->trackFlag(track.path, flag);
    if (!m_selected->core) return false;
    if (const auto *entry = localFile(track.path)) {
        return flag == Database::TrackFlag::NeverRadio ? entry->neverRadio : entry->noLearn;
    }
    if (track.localFile && track.localCatalogue && !track.localCatalogue->observedRecording.empty()) {
        return SelectedRadioLibrary::flag(*m_selected->core, track, radioKey(flag));
    }
    return false;
}

std::unordered_set<std::string> RadioSources::flaggedPaths(Database::TrackFlag flag) const
{
    if (!m_selected) return m_library ? m_library->flaggedPaths(flag) : std::unordered_set<std::string>{};
    std::unordered_set<std::string> paths;
    if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto *delta = m_selected->snapshotDelta.get();
        const bool checkNever = (flag == Database::TrackFlag::NeverRadio);
        const auto tracksSpan = snap.tracks();
        const bool hasDelta = delta != nullptr && !delta->isEmpty();
        const std::uint32_t bit = checkNever
            ? muzaiten::projections::TrackFlagNeverRadio
            : muzaiten::projections::TrackFlagNoLearn;
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            if (!hasDelta) {
                if (tr.flags & bit) paths.emplace(snap.string(tr.path));
            } else {
                bool never = false, noLearn = false, pin = false;
                snap.resolveCanonicalRadioFlags(static_cast<std::uint32_t>(i), delta, never, noLearn, pin);
                if (checkNever ? never : noLearn) paths.emplace(snap.string(tr.path));
            }
        }
        return paths;
    }
    const bool checkNever = (flag == Database::TrackFlag::NeverRadio);
    for (const auto &[_, file] : localFiles()) {
        if (checkNever ? (file.canonicalNeverRadio || file.neverRadio)
                       : (file.canonicalNoLearn || file.noLearn)) {
            paths.insert(file.track.path);
        }
    }
    return paths;
}

std::vector<RadioCandidateRow> RadioSources::localCandidateRows(
    int limit, const std::vector<std::string> &paths,
    const std::vector<std::string> &genres,
    const std::unordered_map<std::string, std::string> &aliases,
    const std::unordered_set<std::string> &ignored) const
{
    if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto *delta = m_selected->snapshotDelta.get();
        const auto tracksSpan = snap.tracks();
        std::vector<RadioCandidateRow> rows;
        if (!paths.empty()) {
            rows.reserve(paths.size());
            for (const auto &path : paths) {
                if (const auto idx = snap.findFirstTrackByPath(path);
                    idx && isSnapshotRadioTrack(tracksSpan[*idx])) {
                    rows.push_back(SelectedRadioLibrary::candidateRow(snap, *idx, delta));
                }
            }
            return rows;
        }

        std::vector<std::uint8_t> targetGenreIds;
        if (!genres.empty()) {
            std::unordered_set<std::string> targets;
            for (const auto &genre : genres) {
                const auto canonical = GenreTags::canonical(genre, aliases);
                if (!canonical.empty() && !ignored.contains(canonical)) targets.insert(canonical);
            }
            if (targets.empty()) return rows;
            const auto table = snap.genreTable();
            targetGenreIds.assign(table.size(), 0);
            bool anyMatch = false;
            for (std::size_t gid = 0; gid < table.size(); ++gid) {
                const std::string canonical = GenreTags::canonical(std::string(snap.string(table[gid])), aliases);
                if (targets.contains(canonical)) {
                    targetGenreIds[gid] = 1;
                    anyMatch = true;
                }
            }
            if (!anyMatch) return rows;
        }

        const auto trackGenres = snap.trackGenres();
        std::vector<std::uint32_t> matched;
        matched.reserve(genres.empty() ? tracksSpan.size() : std::min<std::size_t>(tracksSpan.size(), 4096));
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            if (!genres.empty()) {
                bool hit = false;
                if (tr.genresOff <= trackGenres.size() && tr.genresLen <= trackGenres.size() - tr.genresOff) {
                    for (std::uint32_t g = 0; g < tr.genresLen; ++g) {
                        const std::uint16_t gid = trackGenres[tr.genresOff + g];
                        if (gid < targetGenreIds.size() && targetGenreIds[gid]) {
                            hit = true;
                            break;
                        }
                    }
                }
                if (!hit) continue;
            }
            matched.push_back(static_cast<std::uint32_t>(i));
        }

        if (limit > 0 && matched.size() > static_cast<std::size_t>(limit)) {
            std::shuffle(matched.begin(), matched.end(), threadRng());
            matched.resize(static_cast<std::size_t>(limit));
        } else {
            std::sort(matched.begin(), matched.end(), [&](std::uint32_t a, std::uint32_t b) {
                return snap.string(tracksSpan[a].path) < snap.string(tracksSpan[b].path);
            });
        }
        rows.reserve(matched.size());
        for (const std::uint32_t idx : matched) {
            rows.push_back(SelectedRadioLibrary::candidateRow(snap, idx, delta));
        }
        return rows;
    }

    std::vector<RadioCandidateRow> rows;
    const auto &files = localFiles();
    if (!paths.empty()) {
        for (const auto &path : paths) {
            const auto file = files.find(path);
            if (file != files.end()) rows.push_back(SelectedRadioLibrary::candidateRow(file->second));
        }
        return rows;
    }
    std::unordered_set<std::string> targets;
    for (const auto &genre : genres) {
        const auto canonical = GenreTags::canonical(genre, aliases);
        if (!canonical.empty() && !ignored.contains(canonical)) targets.insert(canonical);
    }
    if (!genres.empty() && targets.empty()) return rows;
    for (const auto &[_, file] : files) {
        if (genres.empty() || std::ranges::any_of(file.foldedGenres, [&](const std::string &genre) {
            return targets.contains(GenreTags::canonical(genre, aliases));
        })) rows.push_back(SelectedRadioLibrary::candidateRow(file));
    }
    if (limit > 0 && rows.size() > static_cast<std::size_t>(limit)) {
        std::shuffle(rows.begin(), rows.end(), threadRng());
        rows.resize(static_cast<std::size_t>(limit));
    }
    return rows;
}

std::vector<std::string> RadioSources::foldedGenresForTrack(
    const std::string &path,
    const std::unordered_map<std::string, std::string> &genreAliases,
    const std::unordered_set<std::string> &ignoredRadioGenres) const
{
    if (m_selected) {
        const auto *file = localFile(path);
        return file == nullptr ? std::vector<std::string>{}
                               : canonicalRadioGenres(file->foldedGenres, genreAliases, ignoredRadioGenres);
    }
    std::vector<std::string> genresFolded;
    if (m_library == nullptr) {
        return genresFolded;
    }
    for (const std::string &genre : m_library->genresForTrack(path)) {
        genresFolded.push_back(GenreTags::folded(genre));
    }
    return canonicalRadioGenres(genresFolded, genreAliases, ignoredRadioGenres);
}

std::unordered_map<std::string, std::string> RadioSources::resolvedSongKeys() const
{
    std::unordered_map<std::string, std::string> resolved;
    if (m_library == nullptr) {
        return resolved;
    }

    const auto *store = features();
    const auto contentGroup = [&](const std::unordered_map<std::string, std::int64_t> &groups,
                                  const std::string &path) -> std::int64_t {
        const auto it = groups.find(path);
        return it == groups.end() ? -1 : it->second;
    };

    if (m_selected && ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto tracksSpan = snap.tracks();
        const auto contentGroups = store ? store->contentGroupsForSongIdentity()
                                         : std::unordered_map<std::string, std::int64_t>{};
        std::vector<SongIdentity::TrackIdentity> identities;
        identities.reserve(tracksSpan.size());
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            const std::string path(snap.string(tr.path));
            const auto titleRef = (tr.flags & muzaiten::projections::TrackFlagHasRadioSummary)
                ? tr.fileTitle : tr.title;
            const std::string canonRec((tr.flags & muzaiten::projections::TrackFlagMultiMembership)
                ? snap.string(tr.observedRecording)
                : snap.string(tr.canonicalRecording));
            const std::string_view artist = snap.string(tr.artistName);
            const bool known = textIdentifiesSong(artist);
            identities.push_back({
                path,
                known ? std::string(artist) : std::string{},
                known ? std::string(snap.string(titleRef)) : std::string{},
                std::string(snap.string(tr.mbRecordingId)),
                contentGroup(contentGroups, path),
                canonRec,
            });
        }
        return SongIdentity::resolvedSongKeys(identities);
    }

    const auto contentGroups = store ? store->contentGroupsForSongIdentity()
                                     : std::unordered_map<std::string, std::int64_t>{};
    if (m_selected) {
        const auto &files = localFiles();
        std::vector<SongIdentity::TrackIdentity> identities;
        identities.reserve(files.size());
        for (const auto &[_, file] : files) {
            const auto &track = file.track;
            const bool known = textIdentifiesSong(track.artistName);
            identities.push_back({
                track.path,
                known ? track.artistName : std::string{},
                known ? track.title : std::string{},
                track.musicBrainz.recordingId,
                contentGroup(contentGroups, track.path),
                track.localCatalogue ? track.localCatalogue->canonicalRecording : std::string{},
            });
        }
        return SongIdentity::resolvedSongKeys(identities);
    }

    const auto rows = m_library->trackMatchRows();
    std::vector<SongIdentity::TrackIdentity> identities;
    identities.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        const bool known = textIdentifiesSong(artist);
        identities.push_back({
            path,
            known ? artist : std::string{},
            known ? title : std::string{},
            recordingMbid,
            contentGroup(contentGroups, path),
        });
    }
    return SongIdentity::resolvedSongKeys(identities);
}

void RadioSources::attachFeatures(std::vector<TrackScorer::Candidate> &candidates) const
{
    const auto *store = features();
    if (!store || candidates.empty()) {
        return;
    }

    std::vector<std::string> paths;
    paths.reserve(candidates.size());
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (!candidate.path.empty()) {
            paths.push_back(candidate.path);
        }
    }
    const auto groups = store->contentGroupsForPaths(paths);
    if (groups.empty() && !m_selected) return;

    std::vector<std::int64_t> groupIds;
    std::unordered_set<std::int64_t> seenGroups;
    groupIds.reserve(groups.size());
    for (const auto &[_, gid] : groups) {
        if (gid < 0 || seenGroups.contains(gid)) {
            continue;
        }
        seenGroups.insert(gid);
        groupIds.push_back(gid);
    }
    const auto scalarsByGroup = store->scalarsForGroups(groupIds);

    for (TrackScorer::Candidate &candidate : candidates) {
        const auto git = groups.find(candidate.path);
        const std::int64_t groupId = git == groups.end() ? -1 : git->second;
        candidate.contentGroupId = groupId;
        if (m_selected) {
            candidate.tempoBpm = -1.0;
            candidate.energy = -1.0;
        }
        if (const auto sit = scalarsByGroup.find(groupId); sit != scalarsByGroup.end()) {
            applyFeatureScalars(candidate, sit->second);
        }
    }
}

void RadioSources::attachFeatures(TrackScorer::Candidate &candidate) const
{
    std::vector<TrackScorer::Candidate> candidates{candidate};
    attachFeatures(candidates);
    candidate = std::move(candidates.front());
}

std::vector<std::string> RadioSources::neighborCandidatePaths(const std::vector<std::string> &anchorPaths) const
{
    std::vector<std::string> paths;
    const auto *store = features();
    if (m_library == nullptr || !store || anchorPaths.empty()) {
        return paths;
    }

    const auto anchorGroups = store->contentGroupsForPaths(anchorPaths);
    std::unordered_set<std::int64_t> seenAnchorGroups;
    std::unordered_set<std::string> seenPaths;
    for (const auto &[_, anchorGroup] : anchorGroups) {
        if (anchorGroup < 0 || seenAnchorGroups.contains(anchorGroup)) {
            continue;
        }
        seenAnchorGroups.insert(anchorGroup);

        const auto neighbors =
            store->neighborsOfGroup(anchorGroup, m_selected ? kSelectedNeighborAugmentLimit : kRadioNeighborAugmentLimit);
        for (const auto &neighbor : neighbors) {
            const auto groupPaths = store->pathsInGroup(neighbor.first);
            if (groupPaths.empty()) {
                continue;
            }
            Track representative = trackForPath(groupPaths.front());
            if (representative.path.empty()) {
                continue;
            }
            if (!m_selected) m_library->enrichTrackForStatus(representative);
            const Track best = bestCopyForPick(representative, {});
            const std::string &path = best.path.empty() ? representative.path : best.path;
            if (!path.empty() && !seenPaths.contains(path)) {
                seenPaths.insert(path);
                paths.push_back(path);
            }
        }
    }
    return paths;
}

std::vector<std::string> RadioSources::expandedNeighborCandidatePaths(
    const std::vector<std::string> &anchorPaths, int maxTracks) const
{
    std::vector<std::string> paths;
    const auto *store = features();
    if (m_library == nullptr || !store || anchorPaths.empty() || maxTracks <= 0) {
        return paths;
    }

    const int hopLimit = m_selected ? kSelectedNeighborAugmentLimit : kRadioNeighborAugmentLimit;
    const auto anchorGroups = store->contentGroupsForPaths(anchorPaths);
    std::unordered_set<std::int64_t> seenAnchorGroups;
    std::unordered_map<std::int64_t, double> hop1BestSim;
    for (const auto &[_, anchorGroup] : anchorGroups) {
        if (anchorGroup < 0 || seenAnchorGroups.contains(anchorGroup)) {
            continue;
        }
        seenAnchorGroups.insert(anchorGroup);
    }
    if (seenAnchorGroups.empty()) {
        return paths;
    }

    for (const std::int64_t anchorGroup : seenAnchorGroups) {
        const auto neighbors = store->neighborsOfGroup(anchorGroup, hopLimit);
        for (const auto &[neighborGroup, sim] : neighbors) {
            if (neighborGroup < 0 || seenAnchorGroups.contains(neighborGroup)) {
                continue;
            }
            const auto existing = hop1BestSim.find(neighborGroup);
            if (existing == hop1BestSim.end() || sim > existing->second) {
                hop1BestSim[neighborGroup] = sim;
            }
        }
    }
    if (hop1BestSim.empty()) {
        return paths;
    }

    std::vector<std::pair<std::int64_t, double>> hop1Ranked(hop1BestSim.begin(), hop1BestSim.end());
    std::sort(hop1Ranked.begin(), hop1Ranked.end(), [](const auto &a, const auto &b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    // Expand top 1-hop sonic neighbors by one additional hop in the CSR
    // neighbor graph so CLAP-first pooling reaches a broad ~2,000-track
    // acoustic neighborhood without falling back to genre pre-filtering.
    std::unordered_map<std::int64_t, double> hop2BestScore;
    const std::size_t secondHopSeeds = std::min<std::size_t>(hop1Ranked.size(), kSecondHopSeedGroupLimit);
    for (std::size_t i = 0; i < secondHopSeeds; ++i) {
        const std::int64_t seedGroup = hop1Ranked[i].first;
        const double sim1 = std::max(0.0, hop1Ranked[i].second);
        if (sim1 <= 0.0) {
            continue;
        }
        const auto secondNeighbors = store->neighborsOfGroup(seedGroup, hopLimit);
        for (const auto &[neighborGroup, sim2] : secondNeighbors) {
            if (neighborGroup < 0 || seenAnchorGroups.contains(neighborGroup)
                || hop1BestSim.contains(neighborGroup)) {
                continue;
            }
            const double chained = sim1 * std::max(0.0, sim2);
            if (chained <= 0.0) {
                continue;
            }
            const auto existing = hop2BestScore.find(neighborGroup);
            if (existing == hop2BestScore.end() || chained > existing->second) {
                hop2BestScore[neighborGroup] = chained;
            }
        }
    }

    std::vector<std::pair<std::int64_t, double>> hop2Ranked(hop2BestScore.begin(), hop2BestScore.end());
    std::sort(hop2Ranked.begin(), hop2Ranked.end(), [](const auto &a, const auto &b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    const auto maxCount = static_cast<std::size_t>(maxTracks);
    std::unordered_set<std::string> seenPaths;
    seenPaths.reserve(std::min<std::size_t>(hop1Ranked.size() + hop2Ranked.size(), maxCount));
    const auto emitGroup = [&](std::int64_t groupId) {
        if (paths.size() >= maxCount) {
            return;
        }
        const auto groupPaths = store->pathsInGroup(groupId);
        if (groupPaths.empty()) {
            return;
        }
        Track representative = trackForPath(groupPaths.front());
        if (representative.path.empty()) {
            return;
        }
        if (!m_selected) m_library->enrichTrackForStatus(representative);
        const Track best = bestCopyForPick(representative, {});
        const std::string &path = best.path.empty() ? representative.path : best.path;
        if (!path.empty() && !seenPaths.contains(path)) {
            seenPaths.insert(path);
            paths.push_back(path);
        }
    };

    for (const auto &[groupId, sim] : hop1Ranked) {
        (void)sim;
        emitGroup(groupId);
        if (paths.size() >= maxCount) {
            return paths;
        }
    }
    for (const auto &[groupId, score] : hop2Ranked) {
        (void)score;
        emitGroup(groupId);
        if (paths.size() >= maxCount) {
            return paths;
        }
    }
    return paths;
}

std::unordered_map<std::int64_t, std::vector<float>> RadioSources::embeddingsForSession(
    const std::vector<TrackScorer::Candidate> &pool,
    const std::vector<TrackScorer::Candidate> &anchors) const
{
    std::unordered_map<std::int64_t, std::vector<float>> embeddings;
    const auto *store = features();
    if (!store) {
        return embeddings;
    }

    std::vector<std::int64_t> groupIds;
    std::unordered_set<std::int64_t> seenGroups;
    auto addGroup = [&](std::int64_t groupId) {
        if (groupId < 0 || seenGroups.contains(groupId)) {
            return;
        }
        seenGroups.insert(groupId);
        groupIds.push_back(groupId);
    };
    for (const TrackScorer::Candidate &anchor : anchors) {
        addGroup(anchor.contentGroupId);
    }
    for (const TrackScorer::Candidate &candidate : pool) {
        addGroup(candidate.contentGroupId);
    }
    return store->embeddingsForGroups(groupIds);
}

Track RadioSources::withReleaseGroup(Track track) const
{
    if (!m_selected && m_library != nullptr && track.musicBrainz.releaseGroupId.empty()) {
        const auto rows = m_library->radioCandidatesForPaths({track.path});
        if (!rows.empty()) track.musicBrainz.releaseGroupId = rows.front().releaseGroupId;
    }
    return track;
}

TrackScorer::Candidate RadioSources::seedCandidate(
    const Track &seed, const std::vector<std::string> &seedGenresFolded,
    const std::unordered_map<std::string, std::string> &resolvedSongKeys) const
{
    TrackScorer::Candidate seedCandidate;
    seedCandidate.path = seed.path;
    if (const auto it = resolvedSongKeys.find(seed.path); it != resolvedSongKeys.end()) {
        seedCandidate.songKey = it->second;
    } else {
        seedCandidate.songKey = songKeyForFile(seed.path, seed.musicBrainz.recordingId, seed.artistName, seed.title);
    }
    seedCandidate.artistFolded = FoldKey::fold(seed.artistName);
    seedCandidate.albumKey = FoldKey::albumGroupKey(withReleaseGroup(seed).musicBrainz.releaseGroupId,
                                                    seed.albumArtistName, seed.albumTitle);
    seedCandidate.genresFolded = seedGenresFolded;
    seedCandidate.year = trackYear(seed);
    seedCandidate.effectiveRating0To100 = seed.effectiveRating0To100;
    seedCandidate.hasUserRating = seed.hasUserRating;
    attachFeatures(seedCandidate);
    return seedCandidate;
}

std::vector<TrackScorer::Candidate> RadioSources::candidatePool(
    const std::vector<std::string> &informativeGenres,
    const std::unordered_map<std::string, std::string> &genreAliases,
    const std::unordered_set<std::string> &ignoredRadioGenres,
    const std::unordered_map<std::string, std::string> &resolvedSongKeys,
    const std::vector<std::string> &neighborAnchorPaths) const
{
    if (m_library == nullptr) {
        return {};
    }

    std::vector<RadioCandidateRow> rows;
    std::unordered_set<std::string> seenPaths;
    const auto appendUnique = [&](const std::vector<RadioCandidateRow> &incoming) {
        for (const RadioCandidateRow &row : incoming) {
            if (!seenPaths.contains(row.path)) {
                seenPaths.insert(row.path);
                rows.push_back(row);
            }
        }
    };

    // DSP/CLAP-first pooling: when anchors have precomputed sonic neighbors,
    // gather a 1-hop + 2-hop acoustic neighborhood (up to 2,000 tracks) directly
    // so tag-poor or cross-genre sonic matches lead the pool without waiting on
    // genre pre-filtering. Blend a 500-track random slice unconditionally for
    // diversity and rolling-context drift.
    const auto sonicPaths = expandedNeighborCandidatePaths(neighborAnchorPaths, 2000);
    if (!sonicPaths.empty()) {
        const auto sonicRows = m_selected
            ? localCandidateRows(0, sonicPaths)
            : m_library->radioCandidatesForPaths(sonicPaths);
        rows.reserve(sonicRows.size() + 500);
        seenPaths.reserve(sonicRows.size() + 500);
        appendUnique(sonicRows);
        if (rows.size() < kMinimumSonicPoolBeforeGenreSupplement && !informativeGenres.empty()) {
            const int supplementLimit = std::max(0, 2000 - static_cast<int>(rows.size()));
            if (supplementLimit > 0) {
                const auto genreSupplement = m_selected
                    ? localCandidateRows(supplementLimit, {}, informativeGenres, genreAliases, ignoredRadioGenres)
                    : m_library->radioCandidates(informativeGenres, supplementLimit);
                appendUnique(genreSupplement);
            }
        }
        const auto randomSlice = m_selected ? localCandidateRows(500) : m_library->radioFallbackCandidates(500);
        appendUnique(randomSlice);
    } else if (informativeGenres.empty()) {
        // Unanalyzed fallback with no informative genre (no genres, junk
        // placeholders, or anchorless Radio shuffle): random library slice.
        rows = m_selected ? localCandidateRows(2000) : m_library->radioFallbackCandidates(2000);
    } else {
        // Unanalyzed fallback with informative genres: genre-matched cohort
        // plus an unconditional 500-track random diversity slice.
        rows = m_selected ? localCandidateRows(2000, {}, informativeGenres, genreAliases, ignoredRadioGenres)
                          : m_library->radioCandidates(informativeGenres, 2000);
        seenPaths.reserve(rows.size() + 500);
        for (const RadioCandidateRow &row : rows) {
            seenPaths.insert(row.path);
        }
        const auto randomSlice = m_selected ? localCandidateRows(500) : m_library->radioFallbackCandidates(500);
        appendUnique(randomSlice);
    }

    std::vector<TrackScorer::Candidate> pool;
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        if (isExcluded(row.artistName, row.albumTitle)) continue;
        pool.push_back(candidateFromRow(row, genreAliases, ignoredRadioGenres, resolvedSongKeys));
    }
    // User taste flags are path-scoped storage but radio applies them at the
    // recommender boundary, after every candidate source has been merged.
    pool = RadioFilters::excludeFlaggedCandidates(
        pool, flaggedPaths(Database::TrackFlag::NeverRadio));
    attachFeatures(pool);
    return pool;
}

std::vector<TrackScorer::Candidate> RadioSources::fallbackPool(
    int limit,
    const std::unordered_map<std::string, std::string> &genreAliases,
    const std::unordered_set<std::string> &ignoredRadioGenres,
    const std::unordered_map<std::string, std::string> &resolvedSongKeys) const
{
    std::vector<TrackScorer::Candidate> pool;
    if (m_library == nullptr) {
        return pool;
    }

    const auto rows = m_selected ? localCandidateRows(limit) : m_library->radioFallbackCandidates(limit);
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        if (isExcluded(row.artistName, row.albumTitle)) continue;
        pool.push_back(candidateFromRow(row, genreAliases, ignoredRadioGenres, resolvedSongKeys));
    }
    pool = RadioFilters::excludeFlaggedCandidates(
        pool, flaggedPaths(Database::TrackFlag::NeverRadio));
    attachFeatures(pool);
    return pool;
}

std::vector<TrackScorer::Candidate> RadioSources::mixPool(
    RadioMix::Mode mode, int limit, std::int64_t nowSecs,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_map<std::string, std::string> &genreAliases,
    const std::unordered_set<std::string> &ignoredRadioGenres,
    const std::unordered_map<std::string, std::string> &resolvedSongKeys) const
{
    std::vector<TrackScorer::Candidate> pool;
    if (m_library == nullptr) {
        return pool;
    }
    const auto rows = m_selected ? localCandidateRows(0)
                                 : m_library->radioFallbackCandidates(std::numeric_limits<int>::max());
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        pool.push_back(candidateFromRow(row, genreAliases, ignoredRadioGenres, resolvedSongKeys));
    }
    pool = RadioFilters::excludeFlaggedCandidates(pool, flaggedPaths(Database::TrackFlag::NeverRadio));
    pool = RadioMix::filterCandidates(mode, pool, affinities, nowSecs);
    if (limit > 0 && pool.size() > static_cast<std::size_t>(limit)) {
        std::shuffle(pool.begin(), pool.end(), threadRng());
        pool.resize(static_cast<std::size_t>(limit));
    }
    attachFeatures(pool);
    return pool;
}

std::unordered_map<std::string, double> RadioSources::genreIdf(
    const std::unordered_map<std::string, std::string> &genreAliases,
    const std::unordered_set<std::string> &ignoredRadioGenres) const
{
    std::unordered_map<std::string, double> genreIdf;
    if (m_library == nullptr) {
        return genreIdf;
    }

    // Library-wide genre IDF map: broad/junk genres self-discount, rare genres
    // carry real weight. Built over the FULL genre vocabulary (not just the
    // seed's genres) because the rolling context drifts to played tracks'
    // genres as the session goes on, and those need lookups too.
    int taggedTrackTotal = 0;
    std::unordered_map<std::string, int> genreDf;
    if (m_selected) {
        if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
            const auto &snap = *m_selected->snapshot;
            const auto tracksSpan = snap.tracks();
            const auto genreTable = snap.genreTable();
            const auto trackGenres = snap.trackGenres();
            std::vector<int> counts(genreTable.size(), 0);
            for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
                const auto &tr = tracksSpan[i];
                if (!isSnapshotRadioTrack(tr)) continue;
                if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
                if (tr.genresLen == 0) continue;
                ++taggedTrackTotal;
                if (tr.genresOff <= trackGenres.size() && tr.genresLen <= trackGenres.size() - tr.genresOff) {
                    for (std::uint32_t g = 0; g < tr.genresLen; ++g) {
                        const std::uint16_t gid = trackGenres[tr.genresOff + g];
                        if (gid < counts.size()) ++counts[gid];
                    }
                }
            }
            genreDf.reserve(counts.size());
            for (std::size_t gid = 0; gid < counts.size(); ++gid) {
                if (counts[gid] > 0) genreDf[std::string(snap.string(genreTable[gid]))] += counts[gid];
            }
        } else {
            for (const auto &[_, file] : localFiles()) {
                if (!file.foldedGenres.empty()) ++taggedTrackTotal;
                for (const auto &genre : file.foldedGenres) ++genreDf[genre];
            }
        }
    } else {
        genreDf = m_library->genreTrackCounts(&taggedTrackTotal);
    }
    std::unordered_map<std::string, int> canonicalDf;
    for (const auto &[rawGenre, count] : genreDf) {
        const std::string canonical = GenreTags::canonical(rawGenre, genreAliases);
        if (canonical.empty() || GenreTags::isNonGenre(canonical) || ignoredRadioGenres.contains(canonical)) {
            continue;
        }
        canonicalDf[canonical] += count;
    }
    genreIdf.reserve(canonicalDf.size());
    for (const auto &[canonical, rawDf] : canonicalDf) {
        const int df = std::max(1, rawDf);
        genreIdf.emplace(canonical, std::log(std::max(2.0, static_cast<double>(taggedTrackTotal) / df)));
    }
    return genreIdf;
}

std::unordered_map<std::string, TrackScorer::Affinity> RadioSources::affinities(
    const std::unordered_map<std::string, std::string> &resolvedSongKeys) const
{
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    if (m_library == nullptr || (!m_selected && m_history == nullptr)) {
        return affinities;
    }

    const auto noLearnPaths = flaggedPaths(Database::TrackFlag::NoLearn);
    if (m_selected) {
        affinities = localAffinities(resolvedSongKeys, noLearnPaths);
    } else {
        const auto rows = m_history->trackAffinities();
        affinities.reserve(rows.size());
        for (const auto &[path, row] : rows) {
            if (!noLearnPaths.contains(path)) affinities.emplace(path, affinityFromRow(row));
        }
    }

    auto pathToSongKey = RadioFilters::excludeFlaggedPathMappings(resolvedSongKeys, noLearnPaths);
    return RadioFilters::excludeFlaggedAffinities(
        AffinityPool::poolBySongKey(affinities, pathToSongKey), noLearnPaths);
}

std::unordered_map<std::string, TrackScorer::Affinity> RadioSources::localAffinities(
    const std::unordered_map<std::string, std::string> &keys,
    const std::unordered_set<std::string> &noLearn) const
{
    using namespace muzaiten::domain;
    using namespace muzaiten::projections;
    if (!m_selected || !m_selected->core) return {};

    // Fast path: shared mmap history-affinity.idx + live HistoryAffinityDelta.
    // On warm hits, history.sqlite is never opened and zero CBOR listen payloads
    // are decoded.
    const auto compiled = openOrCompileHistoryAffinity(*m_selected->path, *m_selected->core);
    if (!compiled.ok) {
        m_selected->readError = compiled.error;
        return {};
    }

    const std::string projPath = historyAffinityProjectionPath(*m_selected->path);
    const auto liveDelta = compiled.fromCache ? HistoryAffinityRegistry::deltaFor(projPath) : nullptr;
    const HistoryAffinityDelta *deltaPtr = (liveDelta && !liveDelta->isEmpty()) ? liveDelta.get() : nullptr;

    if (compiled.snapshot && ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto aliases = m_selected->core->allRecordingAliases();
        const auto *aliasMap = (aliases && !aliases->empty()) ? &*aliases : nullptr;
        return compiled.snapshot->resolveForCatalogue(
            *m_selected->snapshot, keys, noLearn, aliasMap, deltaPtr);
    }

    // Fallback when bridged files are present or mmap is disabled: resolve via
    // AffinityTrackTarget descriptors built from localFiles().
    const auto aliases = m_selected->core->allRecordingAliases();
    const auto canonicalOf = [&](const std::string &rec) -> std::string {
        if (rec.empty() || !aliases || aliases->empty()) return rec;
        const auto it = aliases->find(rec);
        return it == aliases->end() ? rec : it->second;
    };
    const auto &files = localFiles();
    std::vector<AffinityTrackTarget> targets;
    targets.reserve(files.size());
    for (const auto &[_, file] : files) {
        const auto &track = file.track;
        if (!track.localCatalogue || !track.localFile) continue;
        const auto &identity = *track.localCatalogue;
        const auto kit = keys.find(track.path);
        targets.push_back({
            track.path,
            track.localFile->id,
            canonicalOf(identity.recording),
            canonicalOf(identity.observedRecording),
            kit == keys.end() ? track.path : kit->second,
        });
    }
    if (compiled.snapshot) {
        return compiled.snapshot->resolveForLibrary(targets, noLearn, deltaPtr);
    }
    if (compiled.fallback) {
        return resolveHistoryAffinityFallback(*compiled.fallback, targets, noLearn, deltaPtr);
    }
    return {};
}

struct RadioSources::Exclusions {
    std::vector<ArtistQueryMatcher> artists;
    std::unordered_set<std::string> albums;
};

bool RadioSources::isExcluded(std::string_view artist, std::string_view album, std::string_view requestedArtist) const
{
    if (!m_exclusions) {
        namespace nj = muzaiten::native;
        auto read = std::make_shared<Exclusions>();
        const auto saved = m_library
            ? nj::parseJsonArray(m_library->setting("taste.exclusions")).value_or(nj::Json::array())
            : nj::Json::array();
        for (const auto &entry : saved) {
            const std::string kind = nj::getString(entry, "kind");
            const std::string value = nj::getString(entry, "value");
            if (kind == "artist") read->artists.emplace_back(value);
            else if (kind == "album") read->albums.insert(FoldKey::fold(value));
        }
        read->albums.erase(std::string{});
        m_exclusions = std::move(read);
    }
    return std::ranges::any_of(m_exclusions->artists, [&](const ArtistQueryMatcher &excluded) {
        return excluded.matchesSingleField(artist) && !excluded.matchesSingleField(requestedArtist);
    }) || (!m_exclusions->albums.empty() && m_exclusions->albums.contains(FoldKey::fold(album)));
}

bool RadioSources::canOpenArtistRadio(const Track &track, std::string_view requestedArtist) const
{
    const auto *file = localFile(track.path);
    return !(file != nullptr && file->canonicalNeverRadio)
        && !trackFlag(track, Database::TrackFlag::NeverRadio)
        && !isExcluded(track.artistName, track.albumTitle, requestedArtist);
}

Track RadioSources::bestCopyForPick(const Track &track, const std::unordered_set<std::string> &blockedPaths) const
{
    // A running session holds the candidates it started with, so a name
    // excluded since then is refused here.
    Track best = bestCopy(track, blockedPaths);
    return best.path.empty() || isExcluded(best.artistName, best.albumTitle) ? Track{} : best;
}

Track RadioSources::bestCopy(const Track &track, const std::unordered_set<std::string> &blockedPaths) const
{
    if (m_selected) {
        if (!m_selected->core || track.path.empty() || track.hasServiceSource()) return {};
        const auto available = [&](const std::string &path) {
            const auto *entry = localFile(path);
            std::error_code ec;
            return entry != nullptr && !blockedPaths.contains(path)
                && !entry->neverRadio && !entry->canonicalNeverRadio
                && std::filesystem::is_regular_file(std::filesystem::path(path), ec);
        };
        const auto best = [&](const std::vector<std::string> &paths, bool usePin) -> Track {
            std::vector<QualityRank::Copy> copies;
            std::string pinned;
            for (const auto &path : paths) {
                if (!available(path)) continue;
                const auto *entry = localFile(path);
                if (usePin && (pinned.empty() || path < pinned) && entry->contentPin)
                    pinned = path;
                copies.push_back(qualityCopyForTrack(entry->track, entry->media));
            }
            const auto path = QualityRank::bestPath(copies, pinned);
            if (path.empty()) return {};
            const auto *winner = localFile(path);
            return winner ? winner->track : Track{};
        };
        if (m_selected->files || (m_selected->snapshot && !m_selected->hasBridged)) {
            if (const auto *store = features()) {
                const auto group = store->contentGroupForPath(track.path);
                if (group >= 0) {
                    const auto paths = store->pathsInGroup(group);
                    if (paths.size() >= 2) {
                        auto copy = best(paths, true);
                        if (!copy.path.empty()) return copy;
                    }
                }
            }
        } else if (m_features) {
            if (const auto *entry = localFile(track.path);
                entry && entry->track.localFile && entry->track.localFile->placementVersion > 0) {
                const auto paths = m_features->selectedGroupPathsForFile(
                    {entry->track.path, entry->track.localFile->observed},
                    [&](const std::string &peer) -> std::optional<ScanReadWitness> {
                        const auto *peerEntry = localFile(peer);
                        if (!peerEntry || !peerEntry->track.localFile
                            || peerEntry->track.localFile->placementVersion <= 0) {
                            return std::nullopt;
                        }
                        return peerEntry->track.localFile->observed;
                    },
                    [&](std::int64_t groupId, const std::vector<std::string> &contentKeys) {
                        std::vector<std::string> extra;
                        if (m_selected->groupPeers) {
                            if (const auto it = m_selected->groupPeers->find(groupId); it != m_selected->groupPeers->end()) {
                                extra = it->second;
                            }
                        }
                        for (const std::string &key : contentKeys) {
                            std::string wholeSha256;
                            std::string pcmSha256;
                            std::optional<std::tuple<std::string_view, std::int64_t, std::int64_t>> pcmKey;
                            if (key.starts_with("file-sha256/1:")) {
                                wholeSha256 = key.substr(14);
                            } else if (key.starts_with("wave-stereo-pcm16/1:")) {
                                const auto rest = std::string_view(key).substr(20);
                                const auto p1 = rest.find(':');
                                const auto p2 = (p1 != std::string_view::npos) ? rest.find(':', p1 + 1) : std::string_view::npos;
                                const auto p3 = (p2 != std::string_view::npos) ? rest.find(':', p2 + 1) : std::string_view::npos;
                                if (p1 != std::string_view::npos && p2 != std::string_view::npos && p3 == std::string_view::npos) {
                                    const auto rateStr = rest.substr(0, p1);
                                    const auto framesStr = rest.substr(p1 + 1, p2 - p1 - 1);
                                    const auto hashStr = rest.substr(p2 + 1);
                                    std::int64_t rate = 0;
                                    std::int64_t frames = 0;
                                    const auto r1 = std::from_chars(rateStr.data(), rateStr.data() + rateStr.size(), rate);
                                    const auto r2 = std::from_chars(framesStr.data(), framesStr.data() + framesStr.size(), frames);
                                    if (r1.ec == std::errc() && r1.ptr == rateStr.data() + rateStr.size()
                                        && r2.ec == std::errc() && r2.ptr == framesStr.data() + framesStr.size()
                                        && !hashStr.empty()) {
                                        pcmSha256 = std::string(hashStr);
                                        pcmKey = std::tuple<std::string_view, std::int64_t, std::int64_t>{
                                            pcmSha256, rate, frames};
                                    }
                                }
                            }
                            if (wholeSha256.empty() && !pcmKey) continue;
                            const auto found = m_selected->core->localPathsForContentProof(wholeSha256, pcmKey);
                            if (!found) continue;
                            for (const std::string &native : *found) {
                                const std::string peerPath = LocalCatalogue::representablePath(native);
                                if (!peerPath.empty() && !std::ranges::contains(extra, peerPath)) {
                                    extra.push_back(peerPath);
                                }
                            }
                        }
                        return extra;
                    });
                if (paths.size() >= 2) {
                    auto copy = best(paths, true);
                    if (!copy.path.empty()) return copy;
                }
            }
        }
        if (available(track.path)) {
            if (const auto *entry = localFile(track.path)) return entry->track;
        }
        const auto recording = track.localCatalogue
            ? track.localCatalogue->recording
            : m_selected->core->observedRecordingForPath(track.path).value_or("");
        if (recording.empty()) return {};

        // S06 fallback only ranks eligible local files with an accepted
        // source edge. The catalogue can also contain service listings.
        const auto sources = m_selected->core->recordingSources(recording);
        if (!sources) return {};
        std::vector<std::string> paths;
        if (m_selected->files) {
            std::unordered_set<std::string> ids;
            for (const auto &source : *sources)
                if (source.kind == muzaiten::domain::RecordingSourceKind::File)
                    ids.insert(source.id);
            for (const auto &[_, entry] : *m_selected->files)
                if (entry.track.localFile && ids.contains(entry.track.localFile->id)) paths.push_back(entry.track.path);
        } else {
            for (const auto &source : *sources) {
                if (source.kind != muzaiten::domain::RecordingSourceKind::File) continue;
                const auto locator = m_selected->core->fileLocator(source.id);
                if (!locator || !*locator || (*locator)->empty()) continue;
                std::string peerPath;
                if ((*locator)->starts_with("file:")) {
                    if (const auto local = muzaiten::native::localPathFromFileUrl(**locator)) {
                        peerPath = *local;
                    }
                } else {
                    peerPath = **locator;
                }
                if (!peerPath.empty() && !std::ranges::contains(paths, peerPath)) paths.push_back(std::move(peerPath));
            }
        }
        return best(paths, false);
    }

    // A blocked song may still be heard as another copy, never as itself.
    const Track own = blockedPaths.contains(track.path) ? Track{} : track;
    if (m_library == nullptr || m_features == nullptr || track.path.empty()) {
        return own;
    }

    const std::int64_t groupId = m_features->contentGroupForPath(track.path);
    if (groupId < 0) {
        return own;
    }
    const auto groupPaths = m_features->pathsInGroup(groupId);
    if (groupPaths.size() < 2) {
        return own;
    }

    const std::string pinnedPath = m_library->contentGroupPin(groupId);
    std::vector<QualityRank::Copy> copies;
    std::unordered_map<std::string, Track> tracksByPath;
    copies.reserve(groupPaths.size());
    tracksByPath.reserve(groupPaths.size());
    for (const std::string &path : groupPaths) {
        if (blockedPaths.contains(path)) {
            continue;
        }
        Track copy = m_library->trackForPath(path);
        if (copy.path.empty()) {
            continue;
        }
        m_library->enrichTrackForStatus(copy);
        const auto mediaTags = mediaTagsForPath(*m_library, path);
        copies.push_back(qualityCopyForTrack(copy, mediaTags));
        tracksByPath.emplace(path, std::move(copy));
    }

    const std::string bestPath = QualityRank::bestPath(copies, pinnedPath);
    if (bestPath.empty() || bestPath == track.path) {
        return own;
    }
    const auto it = tracksByPath.find(bestPath);
    return it == tracksByPath.end() ? own : it->second;
}

Track RadioSources::resolvePick(const std::string &path, const std::unordered_set<std::string> &blockedPaths) const
{
    if (m_library == nullptr || path.empty()) {
        return {};
    }
    Track track = trackForPath(path);
    if (track.path.empty() && m_selected) track.path = path;
    if (track.path.empty()) return {};
    return bestCopyForPick(track, blockedPaths);
}

RadioWorkerStores::RadioWorkerStores(const RadioStorePaths &paths)
{
    const std::string connectionId = muzaiten::native::randomUuidV4();
    m_library = std::make_unique<Database>("radio-preparation-" + connectionId);
    if (!m_library->openReadOnly(paths.library.path())) {
        m_error = m_library->lastError();
        return;
    }
    if (!m_library->beginTransaction()) {
        m_error = m_library->lastError();
        return;
    }
    m_inTransaction = true;
    if (!paths.selected) m_libraryRevision = m_library->searchContentState().revision;
    if (paths.featuresOpen) {
        m_features = std::make_unique<FeatureStore>(paths.features);
    }
    if (paths.selected) {
        m_selected.emplace(m_library.get(), m_features.get(), paths.selected, nullptr, paths.cancelled);
        m_libraryRevision = m_selected->revision();
        m_error = m_selected->error();
        return;
    }
    if (paths.history.isEmpty()) return;
    m_history = std::make_unique<ListenHistoryStore>(paths.history.path(), ListenHistoryStore::Access::ReadOnly);
    if (!m_history->isOpen()) {
        m_error = m_history->lastError();
    }
}

RadioWorkerStores::~RadioWorkerStores()
{
    if (m_inTransaction) {
        m_library->rollbackTransaction();
    }
}

RadioSources RadioWorkerStores::sources() const
{
    return m_selected ? *m_selected : RadioSources(m_library.get(), m_features.get(), m_history.get());
}

SeededRadioInputs prepareSeededRadio(const RadioSources &sources, const std::vector<std::string> &requestedSeedPaths)
{
    SeededRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        inputs.seedsMissing = true;
        return inputs;
    }

    std::vector<Track> seedTracks;
    std::unordered_set<std::string> seenPaths;
    for (const std::string &path : requestedSeedPaths) {
        const Track seed = sources.trackForPath(path);
        if (seed.path.empty()) {
            inputs.seedsMissing = true;
            return inputs;
        }
        if (seenPaths.contains(seed.path)) {
            continue;
        }
        seenPaths.insert(seed.path);
        inputs.seedPaths.push_back(seed.path);
        seedTracks.push_back(seed);
    }
    if (seedTracks.empty()) {
        inputs.seedsMissing = true;
        return inputs;
    }

    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = unpackGenreSettings(*settings);
    const auto resolvedSongKeys = sources.resolvedSongKeys();
    std::vector<std::string> informativeGenres;
    std::unordered_set<std::string> seenGenres;
    inputs.anchors.reserve(seedTracks.size());
    for (const Track &seed : seedTracks) {
        const auto seedGenresFolded = sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
        for (const std::string &genre : GenreTags::informative(seedGenresFolded)) {
            if (!seenGenres.contains(genre)) {
                seenGenres.insert(genre);
                informativeGenres.push_back(genre);
            }
        }
        inputs.anchors.push_back(sources.seedCandidate(seed, seedGenresFolded, resolvedSongKeys));
    }

    inputs.pool = sources.candidatePool(informativeGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys,
                                        inputs.seedPaths);
    inputs.genreIdf = sources.genreIdf(genreAliases, ignoredRadioGenres);
    inputs.affinities = sources.affinities(resolvedSongKeys);
    inputs.embeddings = sources.embeddingsForSession(inputs.pool, inputs.anchors);
    inputs.groupPeers = sources.selectedGroupPeers();
    return inputs;
}

PoolRadioStart preparePoolRadio(const RadioSources &sources, const PoolRadioRequest &request)
{
    PoolRadioStart start;
    const Database *library = sources.library();
    const std::optional<RadioMix::Mode> mixMode = RadioMix::modeFromString(request.mode);
    if (library == nullptr || (!mixMode && !request.taste)) {
        return start;
    }

    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = unpackGenreSettings(*settings);
    const auto resolvedSongKeys = sources.resolvedSongKeys();
    auto affinities = sources.affinities(resolvedSongKeys);
    auto pool = mixMode
        ? sources.mixPool(*mixMode, 5000, request.nowSecs, affinities, genreAliases, ignoredRadioGenres, resolvedSongKeys)
        : sources.fallbackPool(5000, genreAliases, ignoredRadioGenres, resolvedSongKeys);
    if (pool.empty()) {
        return start;
    }

    auto embeddings = sources.embeddingsForSession(pool);
    auto genreIdf = sources.genreIdf(genreAliases, ignoredRadioGenres);
    auto session = request.sessionFactory.makeAnchorless
        ? request.sessionFactory.makeAnchorless(
              std::move(pool), std::move(affinities), std::move(genreIdf),
              request.exploration, request.nowSecs, request.weights,
              std::move(embeddings), request.sessionDecay)
        : std::make_shared<RadioSession>(
              std::move(pool), std::move(affinities), std::move(genreIdf),
              request.exploration, request.nowSecs, nullptr, request.weights,
              std::move(embeddings), request.sessionDecay);
    session->setThrottlesGiveWay(true);
    if (request.taste) {
        TasteProfile canonical = TasteProfiles::withAliases(*request.taste, genreAliases);
        std::string bytes;
        std::string error;
        if (!TasteProfiles::encode(canonical, &bytes, &error)) {
            return start;
        }
        session->setTasteProfile(request.tasteName, std::move(canonical));
    }
    const auto neverRadioPaths = sources.flaggedPaths(Database::TrackFlag::NeverRadio);
    auto picks = session->nextTracks(request.batchSize, {}, [&sources, &neverRadioPaths](const std::string &path) {
        return sources.resolvePick(path, neverRadioPaths);
    });
    if (picks.empty()) {
        return start;
    }
    start.session = std::move(session);
    start.picks = std::move(picks);
    start.groupPeers = sources.selectedGroupPeers();
    return start;
}

namespace {

constexpr std::size_t kArtistCentroidProbeBatch = 32;

struct ArtistRadioPrepared {
    Track representative;
    TrackScorer::Candidate seedCandidate;
    std::vector<TrackScorer::Candidate> pool;
    std::unordered_map<std::string, double> genreIdf;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    std::unordered_map<std::int64_t, std::vector<float>> embeddings;
};

ArtistRadio::AudioCentroid artistAudioCentroidForTracks(
    const RadioSources &sources,
    const std::vector<Track> &artistTracks,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_map<std::string, std::string> &resolvedSongKeys)
{
    const auto *store = sources.features();
    if (!store) {
        return {};
    }

    int expectedDimension = 0;
    if (store->schemaVersion() >= 5) {
        const auto generation = store->activeSemanticGeneration();
        if (!generation.valid()) {
            return {};
        }
        expectedDimension = generation.vectorDimension;
    }

    const auto neverRadioPaths = sources.flaggedPaths(Database::TrackFlag::NeverRadio);
    const auto ranked = ArtistRadio::rankedEligibleTracks(artistTracks, affinities, neverRadioPaths);
    if (ranked.empty()) {
        return {};
    }

    ArtistRadio::AudioCentroidBuilder builder(expectedDimension, ArtistRadio::kArtistSeedAudioGroupCap);
    std::unordered_set<std::int64_t> probedGroups;
    std::int64_t legacyReferenceGroup = -1;
    for (std::size_t start = 0; start < ranked.size() && !builder.isFull(); start += kArtistCentroidProbeBatch) {
        const std::size_t count = std::min(kArtistCentroidProbeBatch, ranked.size() - start);
        std::vector<std::string> batchPaths;
        batchPaths.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            batchPaths.push_back(ranked[start + i].path);
        }

        const auto batchGroups = store->contentGroupsForPaths(batchPaths);
        if (batchGroups.empty()) {
            continue;
        }

        std::vector<std::int64_t> groupIdsToFetch;
        groupIdsToFetch.reserve(batchGroups.size() + 1);
        if (store->schemaVersion() < 5 && legacyReferenceGroup >= 0) {
            groupIdsToFetch.push_back(legacyReferenceGroup);
        }
        bool hasNewGroup = false;
        for (std::size_t i = 0; i < count; ++i) {
            const auto git = batchGroups.find(ranked[start + i].path);
            const std::int64_t groupId = git == batchGroups.end() ? -1 : git->second;
            if (groupId < 0 || probedGroups.contains(groupId)) {
                continue;
            }
            probedGroups.insert(groupId);
            groupIdsToFetch.push_back(groupId);
            hasNewGroup = true;
        }
        if (!hasNewGroup) {
            continue;
        }

        const auto batchEmbeddings = store->embeddingsForGroups(groupIdsToFetch);
        if (store->schemaVersion() < 5 && legacyReferenceGroup >= 0
            && !batchEmbeddings.contains(legacyReferenceGroup)) {
            return {};
        }
        if (batchEmbeddings.empty()) {
            continue;
        }

        for (std::size_t i = 0; i < count && !builder.isFull(); ++i) {
            const Track &track = ranked[start + i];
            const auto git = batchGroups.find(track.path);
            const std::int64_t groupId = git == batchGroups.end() ? -1 : git->second;
            if (groupId < 0) {
                continue;
            }
            const auto embIt = batchEmbeddings.find(groupId);
            if (embIt == batchEmbeddings.end()) {
                continue;
            }
            const auto skit = resolvedSongKeys.find(track.path);
            const std::string resolvedKey = skit == resolvedSongKeys.end() ? std::string{} : skit->second;
            if (builder.addTrack(track, groupId, embIt->second, resolvedKey)
                && legacyReferenceGroup < 0) {
                legacyReferenceGroup = groupId;
            }
        }
    }

    return builder.finish();
}

ArtistRadioPrepared prepareArtistRadioCore(
    const RadioSources &sources,
    const std::string &artistName,
    const std::vector<Track> &artistTracks,
    const std::unordered_map<std::string, std::string> &genreAliases,
    const std::unordered_set<std::string> &ignoredRadioGenres,
    const std::unordered_map<std::string, std::string> &resolvedSongKeys,
    bool requireRepresentative)
{
    ArtistRadioPrepared prepared;
    const auto seedGenresFolded = ArtistRadio::aggregateSeedGenres(
        sources.genreCountsForArtist(artistName), genreAliases, ignoredRadioGenres);
    const auto informativeGenres = GenreTags::informative(seedGenresFolded);

    prepared.genreIdf = sources.genreIdf(genreAliases, ignoredRadioGenres);
    prepared.affinities = sources.affinities(resolvedSongKeys);
    std::vector<Track> openers = artistTracks;
    std::erase_if(openers, [&](const Track &track) { return !sources.canOpenArtistRadio(track, artistName); });
    prepared.representative = ArtistRadio::representativeTrack(openers, prepared.affinities);
    if (requireRepresentative && prepared.representative.path.empty()) {
        return prepared;
    }

    const ArtistRadio::AudioCentroid centroid = artistAudioCentroidForTracks(
        sources, artistTracks, prepared.affinities, resolvedSongKeys);
    const std::string &neighborAnchorPath = !centroid.primaryPath.empty()
        ? centroid.primaryPath
        : prepared.representative.path;
    const std::vector<std::string> neighborAnchorPaths = neighborAnchorPath.empty()
        ? std::vector<std::string>{}
        : std::vector<std::string>{neighborAnchorPath};

    prepared.pool = sources.candidatePool(
        informativeGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys, neighborAnchorPaths);
    const std::int64_t seedGroupId = centroid.contentGroupIds.size() == 1
        ? centroid.contentGroupIds.front()
        : -1;
    prepared.seedCandidate = ArtistRadio::syntheticSeedCandidate(
        artistName, seedGenresFolded, ArtistRadio::medianTrackYear(artistTracks),
        seedGroupId, centroid.vector);
    prepared.embeddings = sources.embeddingsForSession(prepared.pool, {prepared.seedCandidate});
    return prepared;
}

} // namespace

ArtistRadioInputs prepareArtistRadio(const RadioSources &sources, const std::string &artistName)
{
    ArtistRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        return inputs;
    }
    const auto artistTracks = sources.tracksForArtist(artistName);
    if (artistTracks.empty()) {
        return inputs;
    }
    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = unpackGenreSettings(*settings);
    const auto resolvedSongKeys = sources.resolvedSongKeys();

    ArtistRadioPrepared prepared = prepareArtistRadioCore(
        sources, artistName, artistTracks, genreAliases, ignoredRadioGenres, resolvedSongKeys,
        /*requireRepresentative=*/true);
    inputs.genreIdf = std::move(prepared.genreIdf);
    inputs.affinities = std::move(prepared.affinities);
    inputs.representative = std::move(prepared.representative);
    if (inputs.representative.path.empty()) {
        return inputs;
    }
    inputs.pool = std::move(prepared.pool);
    inputs.seedCandidate = std::move(prepared.seedCandidate);
    inputs.embeddings = std::move(prepared.embeddings);
    inputs.groupPeers = sources.selectedGroupPeers();
    return inputs;
}

ShuffleRadioInputs prepareShuffleRadio(const RadioSources &sources, const std::string &currentPath)
{
    ShuffleRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        return inputs;
    }
    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = unpackGenreSettings(*settings);
    const auto resolvedSongKeys = sources.resolvedSongKeys();
    inputs.seed = currentPath.empty() ? Track{} : sources.trackForPath(currentPath);
    const Track &seed = inputs.seed;
    const auto seedGenresFolded = seed.path.empty()
        ? std::vector<std::string>{}
        : sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
    inputs.pool = sources.candidatePool(GenreTags::informative(seedGenresFolded), genreAliases, ignoredRadioGenres,
                                        resolvedSongKeys, seed.path.empty() ? std::vector<std::string>{} : std::vector<std::string>{seed.path});
    if (!seed.path.empty() && (!seed.localFile || !sources.trackFlag(seed, Database::TrackFlag::NeverRadio))) {
        TrackScorer::Candidate currentCandidate = sources.seedCandidate(seed, seedGenresFolded, resolvedSongKeys);
        const auto existing = std::find_if(inputs.pool.begin(), inputs.pool.end(),
                                           [&seed](const TrackScorer::Candidate &candidate) {
            return candidate.path == seed.path;
        });
        if (existing == inputs.pool.end()) {
            inputs.pool.push_back(std::move(currentCandidate));
        } else {
            *existing = std::move(currentCandidate);
        }
    }
    if (inputs.pool.empty()) {
        return inputs;
    }
    inputs.embeddings = sources.embeddingsForSession(inputs.pool);
    inputs.affinities = sources.affinities(resolvedSongKeys);
    inputs.genreIdf = sources.genreIdf(genreAliases, ignoredRadioGenres);
    inputs.groupPeers = sources.selectedGroupPeers();
    return inputs;
}

RestoredRadio prepareRestoredRadio(const RadioSources &sources, const RestoredRadioRequest &request)
{
    RestoredRadio restored;
    const Database *library = sources.library();
    if (library == nullptr) {
        return restored;
    }
    const muzaiten::native::Json &root = request.state;
    const std::string &kind = request.kind;
    const std::string &anchorMode = request.anchorMode;
    const int exploration = request.exploration;
    const std::int64_t nowSecs = request.nowSecs;
    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = unpackGenreSettings(*settings);
    const auto resolvedSongKeys = sources.resolvedSongKeys();
    std::shared_ptr<RadioSession> session;

    if (kind == "seeded") {
        std::vector<std::string> seedPaths;
        if (const auto it = root.find("seedPaths"); it != root.end()) {
            if (!it->is_array()) {
                return restored;
            }
            std::unordered_set<std::string> seenPaths;
            for (const auto &item : *it) {
                if (!item.is_string()) {
                    return restored;
                }
                const std::string itemStr = item.get<std::string>();
                if (itemStr.empty()) {
                    return restored;
                }
                if (seenPaths.contains(itemStr)) {
                    continue;
                }
                seenPaths.insert(itemStr);
                seedPaths.push_back(itemStr);
            }
        } else {
            const std::string seedPath = jsonStr(root, "seedPath");
            if (!seedPath.empty()) {
                seedPaths.push_back(seedPath);
            }
        }
        if (seedPaths.empty()) {
            restored.discardReason = "stale seeded session; no anchors are saved";
            return restored;
        }

        std::vector<Track> seedTracks;
        seedTracks.reserve(seedPaths.size());
        std::unordered_set<std::string> seenResolvedPaths;
        for (const std::string &path : seedPaths) {
            const Track seed = sources.trackForPath(path);
            if (seed.path.empty()) {
                restored.discardReason = "stale seeded session; an anchor is no longer in the library";
                return restored;
            }
            if (seenResolvedPaths.contains(seed.path)) {
                continue;
            }
            seenResolvedPaths.insert(seed.path);
            seedTracks.push_back(seed);
            restored.seedPaths.push_back(seed.path);
        }
        restored.seedPath = restored.seedPaths.front();

        std::vector<std::string> informativeGenres;
        std::unordered_set<std::string> seenGenres;
        std::vector<TrackScorer::Candidate> anchors;
        anchors.reserve(seedTracks.size());
        for (const Track &seed : seedTracks) {
            const auto seedGenresFolded = sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
            for (const std::string &genre : GenreTags::informative(seedGenresFolded)) {
                if (!seenGenres.contains(genre)) {
                    seenGenres.insert(genre);
                    informativeGenres.push_back(genre);
                }
            }
            anchors.push_back(sources.seedCandidate(seed, seedGenresFolded, resolvedSongKeys));
        }
        auto pool = sources.candidatePool(
            informativeGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys, restored.seedPaths);
        auto affinities = sources.affinities(resolvedSongKeys);
        auto embeddings = sources.embeddingsForSession(pool, anchors);
        const RadioSession::ContextMode contextMode = anchorMode == "drift"
            ? RadioSession::ContextMode::MovingContext
            : RadioSession::ContextMode::PermanentAnchor;
        if (anchorMode == "pinned" && anchors.size() == 1) {
            session = std::make_shared<RadioSession>(
                std::move(pool), std::move(affinities), sources.genreIdf(genreAliases, ignoredRadioGenres),
                anchors.front(), exploration, nowSecs, nullptr, request.weights,
                std::move(embeddings), request.sessionDecay);
        } else {
            session = std::make_shared<RadioSession>(
                std::move(pool), std::move(affinities), sources.genreIdf(genreAliases, ignoredRadioGenres),
                std::move(anchors), contextMode, exploration, nowSecs, nullptr, request.weights,
                std::move(embeddings), request.sessionDecay);
        }
    } else if (kind == "artist") {
        std::string rawArtist = jsonStr(root, "artistName");
        auto first = rawArtist.find_first_not_of(" \t\r\n\f\v");
        auto last = rawArtist.find_last_not_of(" \t\r\n\f\v");
        restored.artistName = (first == std::string::npos) ? std::string{} : rawArtist.substr(first, last - first + 1);
        const std::string &artistName = restored.artistName;
        const auto artistTracks = sources.tracksForArtist(artistName);
        if (artistName.empty() || artistTracks.empty()) {
            restored.discardReason = "stale artist session; artist is no longer in the library";
            return restored;
        }
        ArtistRadioPrepared prepared = prepareArtistRadioCore(
            sources, artistName, artistTracks, genreAliases, ignoredRadioGenres, resolvedSongKeys,
            /*requireRepresentative=*/false);
        restored.representativePath = prepared.representative.path;
        if (!prepared.representative.path.empty()) {
            restored.artistWitnessPaths.push_back(prepared.representative.path);
        }
        for (const Track &track : artistTracks) {
            if (restored.artistWitnessPaths.size() >= 8) break;
            if (!track.path.empty() && !std::ranges::contains(restored.artistWitnessPaths, track.path)) {
                restored.artistWitnessPaths.push_back(track.path);
            }
        }
        if (anchorMode == "pinned") {
            session = std::make_shared<RadioSession>(
                std::move(prepared.pool), std::move(prepared.affinities), std::move(prepared.genreIdf),
                std::move(prepared.seedCandidate), exploration, nowSecs, nullptr, request.weights,
                std::move(prepared.embeddings), request.sessionDecay);
        } else {
            session = std::make_shared<RadioSession>(
                std::move(prepared.pool), std::move(prepared.affinities), std::move(prepared.genreIdf),
                std::vector<TrackScorer::Candidate>{std::move(prepared.seedCandidate)},
                RadioSession::ContextMode::MovingContext, exploration, nowSecs, nullptr, request.weights,
                std::move(prepared.embeddings), request.sessionDecay);
        }
    } else if (kind == "anchorless") {
        auto pool = sources.candidatePool(
            {}, genreAliases, ignoredRadioGenres, resolvedSongKeys,
            request.currentPath.empty() ? std::vector<std::string>{} : std::vector<std::string>{request.currentPath});
        if (pool.empty()) {
            restored.discardReason = "stale anchorless session; candidate pool is empty";
            return restored;
        }
        auto embeddings = sources.embeddingsForSession(pool);
        session = std::make_shared<RadioSession>(std::move(pool), sources.affinities(resolvedSongKeys),
                                                 sources.genreIdf(genreAliases, ignoredRadioGenres), exploration,
                                                 nowSecs, nullptr, request.weights, std::move(embeddings),
                                                 request.sessionDecay);
    } else if (kind == "taste") {
        TasteProfile taste;
        std::string error;
        const auto savedIt = root.find("tasteSeed");
        const muzaiten::native::Json saved = (savedIt != root.end() && savedIt->is_object())
            ? *savedIt : muzaiten::native::Json::object();
        const std::string name = jsonStr(saved, "name");
        const auto profIt = saved.find("profile");
        const muzaiten::native::Json profObj = (profIt != saved.end() && profIt->is_object())
            ? *profIt : muzaiten::native::Json::object();
        if (!TasteProfiles::validName(name)
            || !TasteProfiles::parse(muzaiten::native::dumpJson(profObj), &taste, &error)) {
            return restored;
        }
        auto pool = sources.fallbackPool(5000, genreAliases, ignoredRadioGenres, resolvedSongKeys);
        if (pool.empty()) {
            return restored;
        }
        auto embeddings = sources.embeddingsForSession(pool);
        session = std::make_shared<RadioSession>(std::move(pool), sources.affinities(resolvedSongKeys),
                                                 sources.genreIdf(genreAliases, ignoredRadioGenres), exploration,
                                                 nowSecs, nullptr, request.weights, std::move(embeddings),
                                                 request.sessionDecay);
        session->setTasteProfile(name, std::move(taste));
    } else if (const std::optional<RadioMix::Mode> mixMode = RadioMix::modeFromString(kind)) {
        auto affinities = sources.affinities(resolvedSongKeys);
        auto pool = sources.mixPool(
            *mixMode, 5000, nowSecs, affinities, genreAliases, ignoredRadioGenres, resolvedSongKeys);
        if (pool.empty()) {
            restored.discardReason = "stale mix session; filtered pool is empty";
            return restored;
        }
        auto embeddings = sources.embeddingsForSession(pool);
        session = std::make_shared<RadioSession>(std::move(pool), std::move(affinities),
                                                 sources.genreIdf(genreAliases, ignoredRadioGenres), exploration,
                                                 nowSecs, nullptr, request.weights, std::move(embeddings),
                                                 request.sessionDecay);
    } else {
        restored.discardReason = "malformed session state with unknown kind";
        return restored;
    }

    session->restoreConstraintState(root);
    restored.session = std::move(session);
    restored.groupPeers = sources.selectedGroupPeers();
    return restored;
}
