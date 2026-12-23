#include "app/RadioPreparation.h"

#include "core/FoldKey.h"
#include "core/JsonQt.h"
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
#include "projections/CatalogueSnapshot.h"
#include "projections/HistoryAffinityProjection.h"
#include "reco/RadioSession.h"
#include "runtime/LocalCatalogue.h"
#include "scrobble/ListenHistoryStore.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <random>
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
    QString foldedTarget;
    QSet<QString> targetTokens;

    explicit ArtistQueryMatcher(const QString &artist)
        : foldedTarget(FoldKey::fold(artist))
    {
        const QStringList tokens = FoldKey::artistTokens(artist);
        targetTokens = QSet<QString>(tokens.cbegin(), tokens.cend());
    }

    bool matchesSingleField(const QString &field) const
    {
        if (foldedTarget.isEmpty() || field.isEmpty()) return false;
        if (FoldKey::fold(field) == foldedTarget) return true;
        return targetTokens.size() == 1 && FoldKey::artistsOverlap(field, targetTokens);
    }

    bool matches(const QString &albumArtist, const QString &trackArtist) const
    {
        return matchesSingleField(albumArtist) || matchesSingleField(trackArtist);
    }
};

// Leading 4-digit release year from a track's date fields (original date wins);
// 0 when neither carries a parseable year.
int trackYear(const Track &track)
{
    const QString date = !track.originalDate.isEmpty() ? track.originalDate : track.date;
    if (date.size() < 4) {
        return 0;
    }
    bool ok = false;
    const int year = QStringView(date).left(4).toInt(&ok);
    return ok ? year : 0;
}

QString canonicalGenreQt(const QString &genre, const QHash<QString, QString> &aliases)
{
    std::unordered_map<std::string, std::string> stdAliases;
    stdAliases.reserve(static_cast<std::size_t>(aliases.size()));
    for (auto it = aliases.cbegin(); it != aliases.cend(); ++it) {
        stdAliases.emplace(it.key().toStdString(), it.value().toStdString());
    }
    return QString::fromStdString(GenreTags::canonical(genre.toStdString(), stdAliases));
}

QStringList informativeGenresQt(const QStringList &genres)
{
    std::vector<std::string> stdGenres;
    stdGenres.reserve(static_cast<std::size_t>(genres.size()));
    for (const QString &g : genres) stdGenres.push_back(g.toStdString());
    QStringList out;
    for (const std::string &g : GenreTags::informative(stdGenres)) {
        out.push_back(QString::fromStdString(g));
    }
    return out;
}

std::pair<QHash<QString, QString>, QSet<QString>> qtGenreSettings(const muzaiten::domain::GenreSettings &s)
{
    QHash<QString, QString> aliases;
    aliases.reserve(static_cast<qsizetype>(s.aliases.size()));
    for (const auto &[k, v] : s.aliases) {
        aliases.insert(QString::fromStdString(k), QString::fromStdString(v));
    }
    QSet<QString> ignored;
    ignored.reserve(static_cast<qsizetype>(s.ignored.size()));
    for (const auto &g : s.ignored) {
        ignored.insert(QString::fromStdString(g));
    }
    return {std::move(aliases), std::move(ignored)};
}

QStringList canonicalRadioGenres(const QStringList &foldedGenres, const QHash<QString, QString> &aliases,
                                 const QSet<QString> &ignored)
{
    QStringList genres;
    QSet<QString> seen;
    genres.reserve(foldedGenres.size());
    std::unordered_map<std::string, std::string> stdAliases;
    stdAliases.reserve(static_cast<std::size_t>(aliases.size()));
    for (auto it = aliases.cbegin(); it != aliases.cend(); ++it) {
        stdAliases.emplace(it.key().toStdString(), it.value().toStdString());
    }
    for (const QString &genre : foldedGenres) {
        const std::string canonicalStd = GenreTags::canonical(genre.toStdString(), stdAliases);
        const QString canonical = QString::fromStdString(canonicalStd);
        if (canonical.isEmpty() || GenreTags::isNonGenre(canonicalStd) || ignored.contains(canonical)
            || seen.contains(canonical)) {
            continue;
        }
        seen.insert(canonical);
        genres.push_back(canonical);
    }
    return genres;
}

TrackScorer::Candidate candidateFromRow(const RadioCandidateRow &row, const QHash<QString, QString> &genreAliases,
                                        const QSet<QString> &ignoredRadioGenres,
                                        const QHash<QString, QString> &resolvedSongKeys)
{
    TrackScorer::Candidate candidate;
    candidate.path = row.path;
    candidate.songKey = resolvedSongKeys.value(row.path, FoldKey::songKey(row.mbRecordingId, row.artistName, row.title));
    candidate.artistFolded = FoldKey::fold(row.artistName);
    candidate.albumKey = FoldKey::albumGroupKey(row.releaseGroupId, row.albumArtistName, row.albumTitle);
    candidate.genresFolded = canonicalRadioGenres(row.genresFolded, genreAliases, ignoredRadioGenres);
    candidate.year = row.year;
    candidate.effectiveRating0To100 = row.effectiveRating0To100;
    candidate.hasUserRating = row.hasUserRating;
    return candidate;
}

QStringList mediaTagsForPath(const Database &db, const QString &path)
{
    QStringList media;
    const MetadataBlob::FullMetadata metadata = db.fullMetadata(path);
    for (const auto &[k, vals] : metadata.tags) {
        if (QString::fromStdString(k).compare(QStringLiteral("MEDIA"), Qt::CaseInsensitive) == 0) {
            for (const auto &v : vals) media.append(QString::fromStdString(v));
        }
    }
    return media;
}

QualityRank::Copy qualityCopyForTrack(const Track &track, const QStringList &mediaTags)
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

} // namespace

RadioSources::RadioSources(const Database *library, const FeatureStore *features, const ListenHistoryStore *history)
    : m_library(library)
    , m_features(features != nullptr && features->isOpen() ? features : nullptr)
    , m_history(history)
{
}

struct RadioSources::Selected {
    explicit Selected(std::shared_ptr<const muzaiten::domain::HistoryPath> selected,
                      std::shared_ptr<const QHash<qint64, QStringList>> peers = {})
        : path(std::move(selected))
        , core(muzaiten::domain::CoreStore::open(path->corePath()))
        , groupPeers(std::move(peers)) {}

    std::shared_ptr<const muzaiten::domain::HistoryPath> path;
    muzaiten::domain::CoreResult<muzaiten::domain::CoreStore> core;
    std::shared_ptr<const QHash<qint64, QStringList>> groupPeers;
    bool snapshotAttempted = false;
    bool snapshotCompiled = false;
    bool hasBridged = false;
    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot;
    std::shared_ptr<muzaiten::projections::CatalogueDelta> snapshotDelta;
    std::optional<SelectedRadioLibrary::Files> files;
    QHash<QString, std::optional<SelectedRadioLibrary::File>> pointFiles;
    std::unique_ptr<FeatureStore> analysis;
    QString readError;
};

RadioSources::RadioSources(const Database *library, const FeatureStore *features,
    std::shared_ptr<const muzaiten::domain::HistoryPath> selected,
    std::shared_ptr<const QHash<qint64, QStringList>> groupPeers)
    : RadioSources(library, features, static_cast<const ListenHistoryStore *>(nullptr))
{
    m_selected = std::make_shared<Selected>(std::move(selected), std::move(groupPeers));
}

bool RadioSources::isOpen() const
{
    return error().isEmpty();
}

QString RadioSources::error() const
{
    if (!m_selected) return {};
    if (!m_selected->core) return QString::fromStdString(m_selected->core.error().detail);
    return m_selected->readError;
}

muzaiten::domain::CoreResult<muzaiten::domain::GenreSettings> RadioSources::genreSettings() const
{
    if (!m_selected) return m_library ? GenreCuration::legacySettings(*m_library) : muzaiten::domain::GenreSettings{};
    if (!m_selected->core) return std::unexpected(m_selected->core.error());
    auto settings = m_selected->core->genreSettings();
    if (!settings) m_selected->readError = QString::fromStdString(settings.error().detail);
    return settings;
}

qint64 RadioSources::revision() const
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
        *m_selected->core, *m_library, m_selected->path->corePath(), allowCompile);
    if (!handle) {
        m_selected->readError = QString::fromStdString(handle.error().detail);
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
            const auto files = SelectedRadioLibrary::read(*m_selected->core, *m_library, &corePath);
            if (files) *m_selected->files = std::move(*files);
            else m_selected->readError = QString::fromStdString(files.error().detail);
        }
    }
    return *m_selected->files;
}

const SelectedRadioLibrary::File *RadioSources::localFile(const QString &path) const
{
    if (!m_selected || path.isEmpty()) return nullptr;
    if (m_selected->files) {
        const auto it = m_selected->files->constFind(path);
        return it == m_selected->files->cend() ? nullptr : &it.value();
    }
    const auto cached = m_selected->pointFiles.constFind(path);
    if (cached != m_selected->pointFiles.cend()) {
        return cached.value() ? &(*cached.value()) : nullptr;
    }
    if (ensureCatalogueSnapshot(/*allowCompile=*/false) || m_selected->snapshot) {
        const auto &snap = *m_selected->snapshot;
        const QByteArray utf8 = path.toUtf8();
        if (const auto idx = snap.findFirstTrackByPath(
                std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
            idx && isSnapshotRadioTrack(snap.tracks()[*idx])) {
            const auto *delta = m_selected->snapshotDelta.get();
            SelectedRadioLibrary::File file;
            file.track = snap.materializeRadioTrack(*idx, delta);
            file.foldedGenres = snap.trackFoldedGenres(*idx);
            file.media = snap.trackMediaTags(*idx);
            snap.resolveRadioFlags(*idx, delta, file.neverRadio, file.noLearn, file.contentPin);
            bool unusedPin = false;
            snap.resolveCanonicalRadioFlags(*idx, delta, file.canonicalNeverRadio, file.canonicalNoLearn, unusedPin);
            const auto inserted = m_selected->pointFiles.insert(path, std::move(file));
            return &(*inserted.value());
        }
    }
    std::optional<SelectedRadioLibrary::File> loaded;
    if (m_selected->core && m_library) {
        auto result = SelectedRadioLibrary::readFile(*m_selected->core, *m_library, path);
        if (result) loaded = std::move(*result);
        else m_selected->readError = QString::fromStdString(result.error().detail);
    }
    const auto inserted = m_selected->pointFiles.insert(path, std::move(loaded));
    return inserted.value() ? &(*inserted.value()) : nullptr;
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

QHash<qint64, QStringList> RadioSources::selectedGroupPeers() const
{
    if (!m_selected || !m_features) return {};
    const auto *store = features();
    return store ? store->selectedGroupPeers() : QHash<qint64, QStringList>{};
}

Track RadioSources::trackForPath(const QString &path) const
{
    if (path.isEmpty()) return {};
    if (!m_selected) return m_library ? m_library->trackForPath(path) : Track{};
    const auto *file = localFile(path);
    return file ? file->track : Track{};
}

QVector<Track> RadioSources::randomTracks(int count, const QSet<QString> &excludePaths) const
{
    if (!m_selected) return m_library ? m_library->randomTracks(count, excludePaths) : QVector<Track>{};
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
            if (!excludePaths.isEmpty() && excludePaths.contains(snap.qstring(tr.path))) continue;
            indices.push_back(static_cast<std::uint32_t>(i));
        }
        std::shuffle(indices.begin(), indices.end(), threadRng());
        const std::size_t take = std::min<std::size_t>(static_cast<std::size_t>(count), indices.size());
        QVector<Track> tracks;
        tracks.reserve(static_cast<qsizetype>(take));
        for (std::size_t i = 0; i < take; ++i) {
            tracks.push_back(snap.materializeRadioTrack(indices[i], delta));
        }
        return tracks;
    }
    QStringList paths;
    const auto &files = localFiles();
    for (auto it = files.cbegin(); it != files.cend(); ++it)
        if (!excludePaths.contains(it.key())) paths.push_back(it.key());
    std::shuffle(paths.begin(), paths.end(), threadRng());
    QVector<Track> tracks;
    for (const auto &path : paths.first(std::min<qsizetype>(count, paths.size())))
        tracks.push_back(files[path].track);
    return tracks;
}

QVector<Track> RadioSources::tracksForArtist(const QString &artist) const
{
    if (!m_selected) return m_library ? m_library->tracksForArtist(artist) : QVector<Track>{};
    const ArtistQueryMatcher matcher(artist);
    if (matcher.foldedTarget.isEmpty()) return {};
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
            const bool hit = matcher.matchesSingleField(snap.qstring(ref));
            refMatchCache.emplace(key, hit);
            return hit;
        };
        QVector<Track> tracks;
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
    QVector<Track> tracks;
    for (const auto &file : localFiles()) {
        if (matcher.matches(file.track.albumArtistName, file.track.artistName)) {
            tracks.push_back(file.track);
        }
    }
    return tracks;
}

QVector<QPair<QString, int>> RadioSources::genreCountsForArtist(const QString &artist) const
{
    if (!m_selected) return m_library ? m_library->genreCountsForArtist(artist) : QVector<QPair<QString, int>>{};
    const ArtistQueryMatcher matcher(artist);
    if (matcher.foldedTarget.isEmpty()) return {};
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
            const bool hit = matcher.matchesSingleField(snap.qstring(ref));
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
        QMap<QString, int> ordered;
        for (std::size_t gid = 0; gid < counts.size(); ++gid) {
            if (counts[gid] > 0) ordered[snap.qstring(genreTable[gid])] += counts[gid];
        }
        QVector<QPair<QString, int>> result;
        result.reserve(ordered.size());
        for (auto it = ordered.cbegin(); it != ordered.cend(); ++it) result.push_back({it.key(), it.value()});
        std::stable_sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        return result;
    }
    QMap<QString, int> counts;
    for (const auto &file : localFiles()) {
        if (matcher.matches(file.track.albumArtistName, file.track.artistName)) {
            for (const auto &genre : file.foldedGenres) ++counts[genre];
        }
    }
    QVector<QPair<QString, int>> result;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) result.push_back({it.key(), it.value()});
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

bool RadioSources::trackFlag(const QString &path, Database::TrackFlag flag) const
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
    if (track.localFile && track.localCatalogue && !track.localCatalogue->observedRecording.isEmpty()) {
        return SelectedRadioLibrary::flag(*m_selected->core, track, radioKey(flag));
    }
    return false;
}

QSet<QString> RadioSources::flaggedPaths(Database::TrackFlag flag) const
{
    if (!m_selected) return m_library ? m_library->flaggedPaths(flag) : QSet<QString>{};
    QSet<QString> paths;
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
                if (tr.flags & bit) paths.insert(snap.qstring(tr.path));
            } else {
                bool never = false, noLearn = false, pin = false;
                snap.resolveCanonicalRadioFlags(static_cast<std::uint32_t>(i), delta, never, noLearn, pin);
                if (checkNever ? never : noLearn) paths.insert(snap.qstring(tr.path));
            }
        }
        return paths;
    }
    const bool checkNever = (flag == Database::TrackFlag::NeverRadio);
    for (const auto &file : localFiles()) {
        if (checkNever ? (file.canonicalNeverRadio || file.neverRadio)
                       : (file.canonicalNoLearn || file.noLearn)) {
            paths.insert(file.track.path);
        }
    }
    return paths;
}

QVector<RadioCandidateRow> RadioSources::localCandidateRows(int limit, const QStringList &paths,
    const QStringList &genres, const QHash<QString, QString> &aliases, const QSet<QString> &ignored) const
{
    if (ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto *delta = m_selected->snapshotDelta.get();
        const auto tracksSpan = snap.tracks();
        QVector<RadioCandidateRow> rows;
        if (!paths.isEmpty()) {
            rows.reserve(paths.size());
            for (const auto &path : paths) {
                const QByteArray utf8 = path.toUtf8();
                if (const auto idx = snap.findFirstTrackByPath(
                        std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
                    idx && isSnapshotRadioTrack(tracksSpan[*idx])) {
                    rows.push_back(SelectedRadioLibrary::candidateRow(snap, *idx, delta));
                }
            }
            return rows;
        }

        std::vector<std::uint8_t> targetGenreIds;
        if (!genres.isEmpty()) {
            QSet<QString> targets;
            for (const auto &genre : genres) {
                const auto canonical = canonicalGenreQt(genre, aliases);
                if (!canonical.isEmpty() && !ignored.contains(canonical)) targets.insert(canonical);
            }
            if (targets.isEmpty()) return rows;
            const auto table = snap.genreTable();
            targetGenreIds.assign(table.size(), 0);
            bool anyMatch = false;
            for (std::size_t gid = 0; gid < table.size(); ++gid) {
                const QString canonical = canonicalGenreQt(snap.qstring(table[gid]), aliases);
                if (targets.contains(canonical)) {
                    targetGenreIds[gid] = 1;
                    anyMatch = true;
                }
            }
            if (!anyMatch) return rows;
        }

        const auto trackGenres = snap.trackGenres();
        std::vector<std::uint32_t> matched;
        matched.reserve(genres.isEmpty() ? tracksSpan.size() : std::min<std::size_t>(tracksSpan.size(), 4096));
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            if (!genres.isEmpty()) {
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
        rows.reserve(static_cast<qsizetype>(matched.size()));
        for (const std::uint32_t idx : matched) {
            rows.push_back(SelectedRadioLibrary::candidateRow(snap, idx, delta));
        }
        return rows;
    }

    QVector<RadioCandidateRow> rows;
    const auto &files = localFiles();
    if (!paths.isEmpty()) {
        for (const auto &path : paths) {
            const auto file = files.constFind(path);
            if (file != files.cend()) rows.push_back(SelectedRadioLibrary::candidateRow(*file));
        }
        return rows;
    }
    QSet<QString> targets;
    for (const auto &genre : genres) {
        const auto canonical = canonicalGenreQt(genre, aliases);
        if (!canonical.isEmpty() && !ignored.contains(canonical)) targets.insert(canonical);
    }
    if (!genres.isEmpty() && targets.isEmpty()) return rows;
    for (const auto &file : files) {
        if (genres.isEmpty() || std::ranges::any_of(file.foldedGenres, [&](const QString &genre) {
            return targets.contains(canonicalGenreQt(genre, aliases));
        })) rows.push_back(SelectedRadioLibrary::candidateRow(file));
    }
    if (limit > 0 && rows.size() > limit) {
        std::shuffle(rows.begin(), rows.end(), threadRng());
        rows.resize(limit);
    }
    return rows;
}

QStringList RadioSources::foldedGenresForTrack(const QString &path, const QHash<QString, QString> &genreAliases,
                                               const QSet<QString> &ignoredRadioGenres) const
{
    if (m_selected) {
        const auto *file = localFile(path);
        return file == nullptr ? QStringList{} : canonicalRadioGenres(file->foldedGenres, genreAliases, ignoredRadioGenres);
    }
    QStringList genresFolded;
    if (m_library == nullptr) {
        return genresFolded;
    }
    for (const QString &genre : m_library->genresForTrack(path)) {
        genresFolded.push_back(QString::fromStdString(GenreTags::folded(genre.toStdString())));
    }
    return canonicalRadioGenres(genresFolded, genreAliases, ignoredRadioGenres);
}

QHash<QString, QString> RadioSources::resolvedSongKeys() const
{
    QHash<QString, QString> resolved;
    if (m_library == nullptr) {
        return resolved;
    }

    const auto *store = features();
    if (m_selected && ensureCatalogueSnapshot(/*allowCompile=*/true)) {
        const auto &snap = *m_selected->snapshot;
        const auto tracksSpan = snap.tracks();
        const QHash<QString, qint64> contentGroups = store ? store->contentGroupsForSongIdentity() : QHash<QString, qint64>{};
        QList<SongIdentity::TrackIdentity> identities;
        identities.reserve(static_cast<qsizetype>(tracksSpan.size()));
        for (std::size_t i = 0; i < tracksSpan.size(); ++i) {
            const auto &tr = tracksSpan[i];
            if (!isSnapshotRadioTrack(tr)) continue;
            if (i > 0 && tr.path == tracksSpan[i - 1].path) continue;
            const QString path = snap.qstring(tr.path);
            const auto titleRef = (tr.flags & muzaiten::projections::TrackFlagHasRadioSummary)
                ? tr.fileTitle : tr.title;
            const QString canonRec = (tr.flags & muzaiten::projections::TrackFlagMultiMembership)
                ? snap.qstring(tr.observedRecording)
                : snap.qstring(tr.canonicalRecording);
            identities.push_back({
                path,
                snap.qstring(tr.artistName),
                snap.qstring(titleRef),
                snap.qstring(tr.mbRecordingId),
                contentGroups.value(path, -1),
                canonRec,
            });
        }
        return SongIdentity::resolvedSongKeys(identities);
    }

    const QHash<QString, qint64> contentGroups = store ? store->contentGroupsForSongIdentity() : QHash<QString, qint64>{};
    if (m_selected) {
        const auto &files = localFiles();
        QList<SongIdentity::TrackIdentity> identities;
        identities.reserve(files.size());
        for (const auto &file : files) {
            const auto &track = file.track;
            identities.push_back({
                track.path,
                track.artistName,
                track.title,
                track.musicBrainz.recordingId,
                contentGroups.value(track.path, -1),
                track.localCatalogue ? track.localCatalogue->canonicalRecording : QString{},
            });
        }
        return SongIdentity::resolvedSongKeys(identities);
    }

    const auto rows = m_library->trackMatchRows();
    QList<SongIdentity::TrackIdentity> identities;
    identities.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        identities.push_back({
            path,
            artist,
            title,
            recordingMbid,
            contentGroups.value(path, -1),
        });
    }
    return SongIdentity::resolvedSongKeys(identities);
}

void RadioSources::attachFeatures(QVector<TrackScorer::Candidate> &candidates) const
{
    const auto *store = features();
    if (!store || candidates.isEmpty()) {
        return;
    }

    QStringList paths;
    paths.reserve(candidates.size());
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (!candidate.path.isEmpty()) {
            paths.push_back(candidate.path);
        }
    }
    const QHash<QString, qint64> groups = store->contentGroupsForPaths(paths);
    if (groups.isEmpty() && !m_selected) return;

    QList<qint64> groupIds;
    QSet<qint64> seenGroups;
    groupIds.reserve(groups.size());
    for (auto it = groups.cbegin(); it != groups.cend(); ++it) {
        if (it.value() < 0 || seenGroups.contains(it.value())) {
            continue;
        }
        seenGroups.insert(it.value());
        groupIds.push_back(it.value());
    }
    const QHash<qint64, FeatureStore::Scalars> scalarsByGroup = store->scalarsForGroups(groupIds);

    for (TrackScorer::Candidate &candidate : candidates) {
        const qint64 groupId = groups.value(candidate.path, -1);
        candidate.contentGroupId = groupId;
        if (m_selected) {
            candidate.tempoBpm = -1.0;
            candidate.energy = -1.0;
        }
        applyFeatureScalars(candidate, scalarsByGroup.value(groupId));
    }
}

void RadioSources::attachFeatures(TrackScorer::Candidate &candidate) const
{
    QVector<TrackScorer::Candidate> candidates{candidate};
    attachFeatures(candidates);
    candidate = candidates.first();
}

QStringList RadioSources::neighborCandidatePaths(const QStringList &anchorPaths) const
{
    QStringList paths;
    const auto *store = features();
    if (m_library == nullptr || !store || anchorPaths.isEmpty()) {
        return paths;
    }

    const QHash<QString, qint64> anchorGroups = store->contentGroupsForPaths(anchorPaths);
    QSet<qint64> seenAnchorGroups;
    QSet<QString> seenPaths;
    for (auto it = anchorGroups.cbegin(); it != anchorGroups.cend(); ++it) {
        const qint64 anchorGroup = it.value();
        if (anchorGroup < 0 || seenAnchorGroups.contains(anchorGroup)) {
            continue;
        }
        seenAnchorGroups.insert(anchorGroup);

        const QList<QPair<qint64, double>> neighbors =
            store->neighborsOfGroup(anchorGroup, m_selected ? kSelectedNeighborAugmentLimit : kRadioNeighborAugmentLimit);
        for (const auto &neighbor : neighbors) {
            const QStringList groupPaths = store->pathsInGroup(neighbor.first);
            if (groupPaths.isEmpty()) {
                continue;
            }
            Track representative = trackForPath(groupPaths.first());
            if (representative.path.isEmpty()) {
                continue;
            }
            if (!m_selected) m_library->enrichTrackForStatus(representative);
            const Track best = bestCopyForPick(representative, {});
            const QString path = best.path.isEmpty() ? representative.path : best.path;
            if (!path.isEmpty() && !seenPaths.contains(path)) {
                seenPaths.insert(path);
                paths.push_back(path);
            }
        }
    }
    return paths;
}

QStringList RadioSources::expandedNeighborCandidatePaths(const QStringList &anchorPaths, int maxTracks) const
{
    QStringList paths;
    const auto *store = features();
    if (m_library == nullptr || !store || anchorPaths.isEmpty() || maxTracks <= 0) {
        return paths;
    }

    const int hopLimit = m_selected ? kSelectedNeighborAugmentLimit : kRadioNeighborAugmentLimit;
    const QHash<QString, qint64> anchorGroups = store->contentGroupsForPaths(anchorPaths);
    QSet<qint64> seenAnchorGroups;
    QHash<qint64, double> hop1BestSim;
    for (auto it = anchorGroups.cbegin(); it != anchorGroups.cend(); ++it) {
        const qint64 anchorGroup = it.value();
        if (anchorGroup < 0 || seenAnchorGroups.contains(anchorGroup)) {
            continue;
        }
        seenAnchorGroups.insert(anchorGroup);
    }
    if (seenAnchorGroups.isEmpty()) {
        return paths;
    }

    for (const qint64 anchorGroup : std::as_const(seenAnchorGroups)) {
        const QList<QPair<qint64, double>> neighbors = store->neighborsOfGroup(anchorGroup, hopLimit);
        for (const auto &[neighborGroup, sim] : neighbors) {
            if (neighborGroup < 0 || seenAnchorGroups.contains(neighborGroup)) {
                continue;
            }
            const auto existing = hop1BestSim.find(neighborGroup);
            if (existing == hop1BestSim.end() || sim > existing.value()) {
                hop1BestSim.insert(neighborGroup, sim);
            }
        }
    }
    if (hop1BestSim.isEmpty()) {
        return paths;
    }

    QVector<QPair<qint64, double>> hop1Ranked;
    hop1Ranked.reserve(hop1BestSim.size());
    for (auto it = hop1BestSim.cbegin(); it != hop1BestSim.cend(); ++it) {
        hop1Ranked.push_back({it.key(), it.value()});
    }
    std::sort(hop1Ranked.begin(), hop1Ranked.end(), [](const auto &a, const auto &b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    // Expand top 1-hop sonic neighbors by one additional hop in the CSR
    // neighbor graph so CLAP-first pooling reaches a broad ~2,000-track
    // acoustic neighborhood without falling back to genre pre-filtering.
    QHash<qint64, double> hop2BestScore;
    const qsizetype secondHopSeeds = std::min<qsizetype>(hop1Ranked.size(), kSecondHopSeedGroupLimit);
    for (qsizetype i = 0; i < secondHopSeeds; ++i) {
        const qint64 seedGroup = hop1Ranked.at(i).first;
        const double sim1 = std::max(0.0, hop1Ranked.at(i).second);
        if (sim1 <= 0.0) {
            continue;
        }
        const QList<QPair<qint64, double>> secondNeighbors = store->neighborsOfGroup(seedGroup, hopLimit);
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
            if (existing == hop2BestScore.end() || chained > existing.value()) {
                hop2BestScore.insert(neighborGroup, chained);
            }
        }
    }

    QVector<QPair<qint64, double>> hop2Ranked;
    hop2Ranked.reserve(hop2BestScore.size());
    for (auto it = hop2BestScore.cbegin(); it != hop2BestScore.cend(); ++it) {
        hop2Ranked.push_back({it.key(), it.value()});
    }
    std::sort(hop2Ranked.begin(), hop2Ranked.end(), [](const auto &a, const auto &b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    QSet<QString> seenPaths;
    seenPaths.reserve(std::min<qsizetype>(hop1Ranked.size() + hop2Ranked.size(), maxTracks));
    const auto emitGroup = [&](qint64 groupId) {
        if (paths.size() >= maxTracks) {
            return;
        }
        const QStringList groupPaths = store->pathsInGroup(groupId);
        if (groupPaths.isEmpty()) {
            return;
        }
        Track representative = trackForPath(groupPaths.first());
        if (representative.path.isEmpty()) {
            return;
        }
        if (!m_selected) m_library->enrichTrackForStatus(representative);
        const Track best = bestCopyForPick(representative, {});
        const QString path = best.path.isEmpty() ? representative.path : best.path;
        if (!path.isEmpty() && !seenPaths.contains(path)) {
            seenPaths.insert(path);
            paths.push_back(path);
        }
    };

    for (const auto &[groupId, sim] : std::as_const(hop1Ranked)) {
        Q_UNUSED(sim);
        emitGroup(groupId);
        if (paths.size() >= maxTracks) {
            return paths;
        }
    }
    for (const auto &[groupId, score] : std::as_const(hop2Ranked)) {
        Q_UNUSED(score);
        emitGroup(groupId);
        if (paths.size() >= maxTracks) {
            return paths;
        }
    }
    return paths;
}

QHash<qint64, QVector<float>> RadioSources::embeddingsForSession(const QVector<TrackScorer::Candidate> &pool,
                                                                 const QVector<TrackScorer::Candidate> &anchors) const
{
    QHash<qint64, QVector<float>> embeddings;
    const auto *store = features();
    if (!store) {
        return embeddings;
    }

    QList<qint64> groupIds;
    QSet<qint64> seenGroups;
    auto addGroup = [&](qint64 groupId) {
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

TrackScorer::Candidate RadioSources::seedCandidate(const Track &seed, const QStringList &seedGenresFolded,
                                                   const QHash<QString, QString> &resolvedSongKeys) const
{
    TrackScorer::Candidate seedCandidate;
    seedCandidate.path = seed.path;
    seedCandidate.songKey = resolvedSongKeys.value(seed.path,
                                                   FoldKey::songKey(seed.musicBrainz.recordingId,
                                                                    seed.artistName, seed.title));
    seedCandidate.artistFolded = FoldKey::fold(seed.artistName);
    seedCandidate.albumKey = FoldKey::albumGroupKey(seed.musicBrainz.releaseGroupId,
                                                    seed.albumArtistName, seed.albumTitle);
    seedCandidate.genresFolded = seedGenresFolded;
    seedCandidate.year = trackYear(seed);
    seedCandidate.effectiveRating0To100 = seed.effectiveRating0To100;
    seedCandidate.hasUserRating = seed.hasUserRating;
    attachFeatures(seedCandidate);
    return seedCandidate;
}

QVector<TrackScorer::Candidate> RadioSources::candidatePool(const QStringList &informativeGenres,
                                                            const QHash<QString, QString> &genreAliases,
                                                            const QSet<QString> &ignoredRadioGenres,
                                                            const QHash<QString, QString> &resolvedSongKeys,
                                                            const QStringList &neighborAnchorPaths) const
{
    if (m_library == nullptr) {
        return {};
    }

    QVector<RadioCandidateRow> rows;
    QSet<QString> seenPaths;
    const auto appendUnique = [&](const QVector<RadioCandidateRow> &incoming) {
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
    const QStringList sonicPaths = expandedNeighborCandidatePaths(neighborAnchorPaths, 2000);
    if (!sonicPaths.isEmpty()) {
        const QVector<RadioCandidateRow> sonicRows = m_selected
            ? localCandidateRows(0, sonicPaths)
            : m_library->radioCandidatesForPaths(sonicPaths);
        rows.reserve(sonicRows.size() + 500);
        seenPaths.reserve(sonicRows.size() + 500);
        appendUnique(sonicRows);
        if (rows.size() < kMinimumSonicPoolBeforeGenreSupplement && !informativeGenres.isEmpty()) {
            const int supplementLimit = std::max(0, 2000 - static_cast<int>(rows.size()));
            if (supplementLimit > 0) {
                const QVector<RadioCandidateRow> genreSupplement = m_selected
                    ? localCandidateRows(supplementLimit, {}, informativeGenres, genreAliases, ignoredRadioGenres)
                    : m_library->radioCandidates(informativeGenres, supplementLimit);
                appendUnique(genreSupplement);
            }
        }
        const auto randomSlice = m_selected ? localCandidateRows(500) : m_library->radioFallbackCandidates(500);
        appendUnique(randomSlice);
    } else if (informativeGenres.isEmpty()) {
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

    QVector<TrackScorer::Candidate> pool;
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        pool.push_back(candidateFromRow(row, genreAliases, ignoredRadioGenres, resolvedSongKeys));
    }
    // User taste flags are path-scoped storage but radio applies them at the
    // recommender boundary, after every candidate source has been merged.
    pool = RadioFilters::excludeFlaggedCandidates(
        pool, flaggedPaths(Database::TrackFlag::NeverRadio));
    attachFeatures(pool);
    return pool;
}

QVector<TrackScorer::Candidate> RadioSources::fallbackPool(int limit, const QHash<QString, QString> &genreAliases,
                                                           const QSet<QString> &ignoredRadioGenres,
                                                           const QHash<QString, QString> &resolvedSongKeys) const
{
    QVector<TrackScorer::Candidate> pool;
    if (m_library == nullptr) {
        return pool;
    }

    const QVector<RadioCandidateRow> rows = m_selected ? localCandidateRows(limit) : m_library->radioFallbackCandidates(limit);
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        pool.push_back(candidateFromRow(row, genreAliases, ignoredRadioGenres, resolvedSongKeys));
    }
    pool = RadioFilters::excludeFlaggedCandidates(
        pool, flaggedPaths(Database::TrackFlag::NeverRadio));
    attachFeatures(pool);
    return pool;
}

QHash<QString, double> RadioSources::genreIdf(const QHash<QString, QString> &genreAliases,
                                              const QSet<QString> &ignoredRadioGenres) const
{
    QHash<QString, double> genreIdf;
    if (m_library == nullptr) {
        return genreIdf;
    }

    // Library-wide genre IDF map: broad/junk genres self-discount, rare genres
    // carry real weight. Built over the FULL genre vocabulary (not just the
    // seed's genres) because the rolling context drifts to played tracks'
    // genres as the session goes on, and those need lookups too.
    int taggedTrackTotal = 0;
    QHash<QString, int> genreDf;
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
            genreDf.reserve(static_cast<qsizetype>(counts.size()));
            for (std::size_t gid = 0; gid < counts.size(); ++gid) {
                if (counts[gid] > 0) genreDf[snap.qstring(genreTable[gid])] += counts[gid];
            }
        } else {
            for (const auto &file : localFiles()) {
                if (!file.foldedGenres.isEmpty()) ++taggedTrackTotal;
                for (const auto &genre : file.foldedGenres) ++genreDf[genre];
            }
        }
    } else {
        genreDf = m_library->genreTrackCounts(&taggedTrackTotal);
    }
    QHash<QString, int> canonicalDf;
    for (auto it = genreDf.cbegin(); it != genreDf.cend(); ++it) {
        const QString canonical = canonicalGenreQt(it.key(), genreAliases);
        if (canonical.isEmpty() || GenreTags::isNonGenre(canonical.toStdString()) || ignoredRadioGenres.contains(canonical)) {
            continue;
        }
        canonicalDf[canonical] += it.value();
    }
    genreIdf.reserve(canonicalDf.size());
    for (auto it = canonicalDf.cbegin(); it != canonicalDf.cend(); ++it) {
        const int df = std::max(1, it.value());
        genreIdf.insert(it.key(), std::log(std::max(2.0, static_cast<double>(taggedTrackTotal) / df)));
    }
    return genreIdf;
}

QHash<QString, TrackScorer::Affinity> RadioSources::affinities(const QHash<QString, QString> &resolvedSongKeys) const
{
    QHash<QString, TrackScorer::Affinity> affinities;
    if (m_library == nullptr || (!m_selected && m_history == nullptr)) {
        return affinities;
    }

    const auto noLearnPaths = flaggedPaths(Database::TrackFlag::NoLearn);
    if (m_selected) {
        affinities = localAffinities(resolvedSongKeys, noLearnPaths);
    } else {
        const auto rows = m_history->trackAffinities();
        affinities.reserve(rows.size());
        for (auto it = rows.cbegin(); it != rows.cend(); ++it)
            if (!noLearnPaths.contains(it.key())) affinities.insert(it.key(), affinityFromRow(it.value()));
    }

    QHash<QString, QString> pathToSongKey = RadioFilters::excludeFlaggedPathMappings(resolvedSongKeys, noLearnPaths);
    return RadioFilters::excludeFlaggedAffinities(
        AffinityPool::poolBySongKey(affinities, pathToSongKey), noLearnPaths);
}

QHash<QString, TrackScorer::Affinity> RadioSources::localAffinities(
    const QHash<QString, QString> &keys, const QSet<QString> &noLearn) const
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

    const QString projPath = historyAffinityProjectionPath(*m_selected->path);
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
    const auto canonicalOf = [&](const QString &rec) -> QString {
        if (rec.isEmpty() || !aliases || aliases->empty()) return rec;
        const auto it = aliases->find(rec.toStdString());
        return it == aliases->end() ? rec : QString::fromStdString(it->second);
    };
    const auto &files = localFiles();
    std::vector<AffinityTrackTarget> targets;
    targets.reserve(static_cast<std::size_t>(files.size()));
    for (const auto &file : files) {
        const auto &track = file.track;
        if (!track.localCatalogue || !track.localFile) continue;
        const auto &identity = *track.localCatalogue;
        targets.push_back({
            track.path,
            track.localFile->id,
            canonicalOf(identity.recording),
            canonicalOf(identity.observedRecording),
            keys.value(track.path, track.path),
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

Track RadioSources::bestCopyForPick(const Track &track, const QSet<QString> &blockedPaths) const
{
    if (m_selected) {
        if (!m_selected->core || track.path.isEmpty() || track.hasServiceSource()) return {};
        const auto available = [&](const QString &path) {
            const auto *entry = localFile(path);
            std::error_code ec;
            return entry != nullptr && !blockedPaths.contains(path)
                && !entry->neverRadio && !entry->canonicalNeverRadio
                && std::filesystem::is_regular_file(std::filesystem::path(path.toStdString()), ec);
        };
        const auto best = [&](const QStringList &paths, bool usePin) -> Track {
            QVector<QualityRank::Copy> copies;
            QString pinned;
            for (const auto &path : paths) {
                if (!available(path)) continue;
                const auto *entry = localFile(path);
                if (usePin && (pinned.isEmpty() || path < pinned) && entry->contentPin)
                    pinned = path;
                copies.push_back(qualityCopyForTrack(entry->track, entry->media));
            }
            const auto path = QualityRank::bestPath(copies, pinned);
            if (path.isEmpty()) return {};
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
                        if (!copy.path.isEmpty()) return copy;
                    }
                }
            }
        } else if (m_features) {
            if (const auto *entry = localFile(track.path);
                entry && entry->track.localFile && entry->track.localFile->placementVersion > 0) {
                const auto paths = m_features->selectedGroupPathsForFile(
                    {entry->track.path, entry->track.localFile->observed},
                    [&](const QString &peer) -> std::optional<ScanReadWitness> {
                        const auto *peerEntry = localFile(peer);
                        if (!peerEntry || !peerEntry->track.localFile
                            || peerEntry->track.localFile->placementVersion <= 0) {
                            return std::nullopt;
                        }
                        return peerEntry->track.localFile->observed;
                    },
                    [&](qint64 groupId, const QStringList &contentKeys) {
                        QStringList extra;
                        if (m_selected->groupPeers) {
                            extra = m_selected->groupPeers->value(groupId);
                        }
                        for (const QString &key : contentKeys) {
                            std::string wholeSha256;
                            std::string pcmSha256;
                            std::optional<std::tuple<std::string_view, std::int64_t, std::int64_t>> pcmKey;
                            if (key.startsWith(QLatin1String("file-sha256/1:"))) {
                                wholeSha256 = key.mid(14).toStdString();
                            } else if (key.startsWith(QLatin1String("wave-stereo-pcm16/1:"))) {
                                const QStringList parts = key.mid(20).split(QLatin1Char(':'));
                                if (parts.size() == 3) {
                                    bool okRate = false;
                                    bool okFrames = false;
                                    const qint64 rate = parts.at(0).toLongLong(&okRate);
                                    const qint64 frames = parts.at(1).toLongLong(&okFrames);
                                    if (okRate && okFrames && !parts.at(2).isEmpty()) {
                                        pcmSha256 = parts.at(2).toStdString();
                                        pcmKey = std::tuple<std::string_view, std::int64_t, std::int64_t>{
                                            pcmSha256, rate, frames};
                                    }
                                }
                            }
                            if (wholeSha256.empty() && !pcmKey) continue;
                            const auto found = m_selected->core->localPathsForContentProof(wholeSha256, pcmKey);
                            if (!found) continue;
                            for (const std::string &native : *found) {
                                const QString peerPath = LocalCatalogue::representablePath(native);
                                if (!peerPath.isEmpty() && !extra.contains(peerPath)) {
                                    extra.push_back(peerPath);
                                }
                            }
                        }
                        return extra;
                    });
                if (paths.size() >= 2) {
                    auto copy = best(paths, true);
                    if (!copy.path.isEmpty()) return copy;
                }
            }
        }
        if (available(track.path)) {
            if (const auto *entry = localFile(track.path)) return entry->track;
        }
        const auto recording = track.localCatalogue
            ? track.localCatalogue->recording.toStdString()
            : m_selected->core->observedRecordingForPath(track.path.toStdString()).value_or("");
        if (recording.empty()) return {};

        // S06 fallback only ranks eligible local files with an accepted
        // source edge. The catalogue can also contain service listings.
        const auto sources = m_selected->core->recordingSources(recording);
        if (!sources) return {};
        QStringList paths;
        if (m_selected->files) {
            QSet<QString> ids;
            for (const auto &source : *sources)
                if (source.kind == muzaiten::domain::RecordingSourceKind::File)
                    ids.insert(QString::fromStdString(source.id));
            for (const auto &entry : *m_selected->files)
                if (ids.contains(entry.track.localFile->id)) paths.push_back(entry.track.path);
        } else {
            for (const auto &source : *sources) {
                if (source.kind != muzaiten::domain::RecordingSourceKind::File) continue;
                const auto locator = m_selected->core->fileLocator(source.id);
                if (!locator || !*locator || (*locator)->empty()) continue;
                QString peerPath;
                if ((*locator)->starts_with("file:")) {
                    if (const auto local = muzaiten::native::localPathFromFileUrl(**locator)) {
                        peerPath = QString::fromStdString(*local);
                    }
                } else {
                    peerPath = QString::fromStdString(**locator);
                }
                if (!peerPath.isEmpty() && !paths.contains(peerPath)) paths.push_back(peerPath);
            }
        }
        return best(paths, false);
    }

    if (m_library == nullptr || m_features == nullptr || track.path.isEmpty()) {
        return track;
    }

    const qint64 groupId = m_features->contentGroupForPath(track.path);
    if (groupId < 0) {
        return track;
    }
    const QStringList groupPaths = m_features->pathsInGroup(groupId);
    if (groupPaths.size() < 2) {
        return track;
    }

    const QString pinnedPath = m_library->contentGroupPin(groupId);
    QVector<QualityRank::Copy> copies;
    QHash<QString, Track> tracksByPath;
    copies.reserve(groupPaths.size());
    tracksByPath.reserve(groupPaths.size());
    for (const QString &path : groupPaths) {
        if (blockedPaths.contains(path)) {
            continue;
        }
        Track copy = m_library->trackForPath(path);
        if (copy.path.isEmpty()) {
            continue;
        }
        m_library->enrichTrackForStatus(copy);
        const QStringList mediaTags = mediaTagsForPath(*m_library, path);
        copies.push_back(qualityCopyForTrack(copy, mediaTags));
        tracksByPath.insert(path, copy);
    }

    const QString bestPath = QualityRank::bestPath(copies, pinnedPath);
    if (bestPath.isEmpty() || bestPath == track.path) {
        return track;
    }
    return tracksByPath.value(bestPath, track);
}

Track RadioSources::resolvePick(const QString &path, const QSet<QString> &blockedPaths) const
{
    if (m_library == nullptr || path.isEmpty()) {
        return {};
    }
    Track track = trackForPath(path);
    if (track.path.isEmpty() && m_selected) track.path = path;
    if (track.path.isEmpty()) return {};
    return bestCopyForPick(track, blockedPaths);
}

RadioWorkerStores::RadioWorkerStores(const RadioStorePaths &paths)
{
    const QString connectionId = QString::fromStdString(muzaiten::native::randomUuidV4());
    m_library = std::make_unique<Database>(QStringLiteral("radio-preparation-%1").arg(connectionId));
    if (!m_library->openReadOnly(QString::fromStdString(paths.library.path()))) {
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
        m_selected.emplace(m_library.get(), m_features.get(), paths.selected);
        m_libraryRevision = m_selected->revision();
        m_error = m_selected->error();
        return;
    }
    if (paths.history.isEmpty()) return;
    m_history = std::make_unique<ListenHistoryStore>(QString::fromStdString(paths.history.path()), ListenHistoryStore::Access::ReadOnly);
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

SeededRadioInputs prepareSeededRadio(const RadioSources &sources, const QStringList &requestedSeedPaths)
{
    SeededRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        inputs.seedsMissing = true;
        return inputs;
    }

    QVector<Track> seedTracks;
    QSet<QString> seenPaths;
    for (const QString &path : requestedSeedPaths) {
        const Track seed = sources.trackForPath(path);
        if (seed.path.isEmpty()) {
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
    if (seedTracks.isEmpty()) {
        inputs.seedsMissing = true;
        return inputs;
    }

    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = qtGenreSettings(*settings);
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    QStringList informativeGenres;
    QSet<QString> seenGenres;
    inputs.anchors.reserve(seedTracks.size());
    for (const Track &seed : seedTracks) {
        const QStringList seedGenresFolded = sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
        for (const QString &genre : informativeGenresQt(seedGenresFolded)) {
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
    const auto [genreAliases, ignoredRadioGenres] = qtGenreSettings(*settings);
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    QVector<TrackScorer::Candidate> pool = sources.fallbackPool(5000, genreAliases, ignoredRadioGenres, resolvedSongKeys);
    QHash<QString, TrackScorer::Affinity> affinities = sources.affinities(resolvedSongKeys);
    if (mixMode) {
        pool = RadioMix::filterCandidates(*mixMode, pool, affinities, request.nowSecs);
    }
    if (pool.isEmpty()) {
        return start;
    }

    QHash<qint64, QVector<float>> embeddings = sources.embeddingsForSession(pool);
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
    if (request.taste) {
        TasteProfile canonical = TasteProfiles::withAliases(*request.taste, genreAliases);
        QByteArray bytes;
        QString error;
        if (!TasteProfiles::encode(canonical, &bytes, &error)) {
            return start;
        }
        session->setTasteProfile(request.tasteName, std::move(canonical));
    }
    const QSet<QString> neverRadioPaths = sources.flaggedPaths(Database::TrackFlag::NeverRadio);
    QVector<Track> picks = session->nextTracks(request.batchSize, {}, [&sources, &neverRadioPaths](const QString &path) {
        return sources.resolvePick(path, neverRadioPaths);
    });
    if (picks.isEmpty()) {
        return start;
    }
    start.session = std::move(session);
    start.picks = std::move(picks);
    start.groupPeers = sources.selectedGroupPeers();
    return start;
}

namespace {

constexpr qsizetype kArtistCentroidProbeBatch = 32;

struct ArtistRadioPrepared {
    Track representative;
    TrackScorer::Candidate seedCandidate;
    QVector<TrackScorer::Candidate> pool;
    QHash<QString, double> genreIdf;
    QHash<QString, TrackScorer::Affinity> affinities;
    QHash<qint64, QVector<float>> embeddings;
};

ArtistRadio::AudioCentroid artistAudioCentroidForTracks(
    const RadioSources &sources,
    const QVector<Track> &artistTracks,
    const QHash<QString, TrackScorer::Affinity> &affinities,
    const QHash<QString, QString> &resolvedSongKeys)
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

    const QSet<QString> neverRadioPaths = sources.flaggedPaths(Database::TrackFlag::NeverRadio);
    const QVector<Track> ranked = ArtistRadio::rankedEligibleTracks(artistTracks, affinities, neverRadioPaths);
    if (ranked.isEmpty()) {
        return {};
    }

    ArtistRadio::AudioCentroidBuilder builder(expectedDimension, ArtistRadio::kArtistSeedAudioGroupCap);
    QSet<qint64> probedGroups;
    qint64 legacyReferenceGroup = -1;
    for (qsizetype start = 0; start < ranked.size() && !builder.isFull(); start += kArtistCentroidProbeBatch) {
        const qsizetype count = std::min(kArtistCentroidProbeBatch, ranked.size() - start);
        QStringList batchPaths;
        batchPaths.reserve(count);
        for (qsizetype i = 0; i < count; ++i) {
            batchPaths.push_back(ranked.at(start + i).path);
        }

        const QHash<QString, qint64> batchGroups = store->contentGroupsForPaths(batchPaths);
        if (batchGroups.isEmpty()) {
            continue;
        }

        QList<qint64> groupIdsToFetch;
        groupIdsToFetch.reserve(batchGroups.size() + 1);
        if (store->schemaVersion() < 5 && legacyReferenceGroup >= 0) {
            groupIdsToFetch.push_back(legacyReferenceGroup);
        }
        bool hasNewGroup = false;
        for (qsizetype i = 0; i < count; ++i) {
            const qint64 groupId = batchGroups.value(ranked.at(start + i).path, -1);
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

        const QHash<qint64, QVector<float>> batchEmbeddings = store->embeddingsForGroups(groupIdsToFetch);
        if (store->schemaVersion() < 5 && legacyReferenceGroup >= 0
            && !batchEmbeddings.contains(legacyReferenceGroup)) {
            return {};
        }
        if (batchEmbeddings.isEmpty()) {
            continue;
        }

        for (qsizetype i = 0; i < count && !builder.isFull(); ++i) {
            const Track &track = ranked.at(start + i);
            const qint64 groupId = batchGroups.value(track.path, -1);
            if (groupId < 0) {
                continue;
            }
            const auto embIt = batchEmbeddings.constFind(groupId);
            if (embIt == batchEmbeddings.cend()) {
                continue;
            }
            if (builder.addTrack(track, groupId, embIt.value(), resolvedSongKeys.value(track.path))
                && legacyReferenceGroup < 0) {
                legacyReferenceGroup = groupId;
            }
        }
    }

    return builder.finish();
}

ArtistRadioPrepared prepareArtistRadioCore(
    const RadioSources &sources,
    const QString &artistName,
    const QVector<Track> &artistTracks,
    const QHash<QString, QString> &genreAliases,
    const QSet<QString> &ignoredRadioGenres,
    const QHash<QString, QString> &resolvedSongKeys,
    bool requireRepresentative)
{
    ArtistRadioPrepared prepared;
    const QStringList seedGenresFolded = ArtistRadio::aggregateSeedGenres(
        sources.genreCountsForArtist(artistName), genreAliases, ignoredRadioGenres);
    const QStringList informativeGenres = informativeGenresQt(seedGenresFolded);

    prepared.genreIdf = sources.genreIdf(genreAliases, ignoredRadioGenres);
    prepared.affinities = sources.affinities(resolvedSongKeys);
    prepared.representative = ArtistRadio::representativeTrack(artistTracks, prepared.affinities);
    if (requireRepresentative && prepared.representative.path.isEmpty()) {
        return prepared;
    }

    const ArtistRadio::AudioCentroid centroid = artistAudioCentroidForTracks(
        sources, artistTracks, prepared.affinities, resolvedSongKeys);
    const QString neighborAnchorPath = !centroid.primaryPath.isEmpty()
        ? centroid.primaryPath
        : prepared.representative.path;
    const QStringList neighborAnchorPaths = neighborAnchorPath.isEmpty()
        ? QStringList{}
        : QStringList{neighborAnchorPath};

    prepared.pool = sources.candidatePool(
        informativeGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys, neighborAnchorPaths);
    const qint64 seedGroupId = centroid.contentGroupIds.size() == 1
        ? centroid.contentGroupIds.first()
        : -1;
    prepared.seedCandidate = ArtistRadio::syntheticSeedCandidate(
        artistName, seedGenresFolded, ArtistRadio::medianTrackYear(artistTracks),
        seedGroupId, centroid.vector);
    prepared.embeddings = sources.embeddingsForSession(prepared.pool, {prepared.seedCandidate});
    return prepared;
}

} // namespace

ArtistRadioInputs prepareArtistRadio(const RadioSources &sources, const QString &artistName)
{
    ArtistRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        return inputs;
    }
    const QVector<Track> artistTracks = sources.tracksForArtist(artistName);
    if (artistTracks.isEmpty()) {
        return inputs;
    }
    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = qtGenreSettings(*settings);
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();

    ArtistRadioPrepared prepared = prepareArtistRadioCore(
        sources, artistName, artistTracks, genreAliases, ignoredRadioGenres, resolvedSongKeys,
        /*requireRepresentative=*/true);
    inputs.genreIdf = std::move(prepared.genreIdf);
    inputs.affinities = std::move(prepared.affinities);
    inputs.representative = std::move(prepared.representative);
    if (inputs.representative.path.isEmpty()) {
        return inputs;
    }
    inputs.pool = std::move(prepared.pool);
    inputs.seedCandidate = std::move(prepared.seedCandidate);
    inputs.embeddings = std::move(prepared.embeddings);
    inputs.groupPeers = sources.selectedGroupPeers();
    return inputs;
}

ShuffleRadioInputs prepareShuffleRadio(const RadioSources &sources, const QString &currentPath)
{
    ShuffleRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        return inputs;
    }
    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = qtGenreSettings(*settings);
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    inputs.seed = currentPath.isEmpty() ? Track{} : sources.trackForPath(currentPath);
    const Track &seed = inputs.seed;
    const QStringList seedGenresFolded = seed.path.isEmpty()
        ? QStringList{}
        : sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
    inputs.pool = sources.candidatePool(informativeGenresQt(seedGenresFolded), genreAliases, ignoredRadioGenres,
                                        resolvedSongKeys, seed.path.isEmpty() ? QStringList{} : QStringList{seed.path});
    if (!seed.path.isEmpty() && (!seed.localFile || !sources.trackFlag(seed, Database::TrackFlag::NeverRadio))) {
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
    if (inputs.pool.isEmpty()) {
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
    namespace jsonqt = muzaiten::jsonqt;
    const QString &kind = request.kind;
    const QString &anchorMode = request.anchorMode;
    const int exploration = request.exploration;
    const qint64 nowSecs = request.nowSecs;
    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto [genreAliases, ignoredRadioGenres] = qtGenreSettings(*settings);
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    std::shared_ptr<RadioSession> session;

    if (kind == QLatin1String("seeded")) {
        QStringList seedPaths;
        if (const auto *value = jsonqt::findField(root, "seedPaths")) {
            if (!value->is_array()) {
                return restored;
            }
            QSet<QString> seenPaths;
            for (const auto &item : *value) {
                if (!item.is_string() || jsonqt::qstrVal(item).isEmpty()) {
                    return restored;
                }
                const QString itemStr = jsonqt::qstrVal(item);
                if (seenPaths.contains(itemStr)) {
                    continue;
                }
                seenPaths.insert(itemStr);
                seedPaths.push_back(itemStr);
            }
        } else {
            const QString seedPath = jsonqt::qstr(root, "seedPath");
            if (!seedPath.isEmpty()) {
                seedPaths.push_back(seedPath);
            }
        }
        if (seedPaths.isEmpty()) {
            restored.discardReason = QStringLiteral("stale seeded session; no anchors are saved");
            return restored;
        }

        QVector<Track> seedTracks;
        seedTracks.reserve(seedPaths.size());
        QSet<QString> seenResolvedPaths;
        for (const QString &path : seedPaths) {
            const Track seed = sources.trackForPath(path);
            if (seed.path.isEmpty()) {
                restored.discardReason = QStringLiteral("stale seeded session; an anchor is no longer in the library");
                return restored;
            }
            if (seenResolvedPaths.contains(seed.path)) {
                continue;
            }
            seenResolvedPaths.insert(seed.path);
            seedTracks.push_back(seed);
            restored.seedPaths.push_back(seed.path);
        }
        restored.seedPath = restored.seedPaths.first();

        QStringList informativeGenres;
        QSet<QString> seenGenres;
        QVector<TrackScorer::Candidate> anchors;
        anchors.reserve(seedTracks.size());
        for (const Track &seed : seedTracks) {
            const QStringList seedGenresFolded = sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
            for (const QString &genre : informativeGenresQt(seedGenresFolded)) {
                if (!seenGenres.contains(genre)) {
                    seenGenres.insert(genre);
                    informativeGenres.push_back(genre);
                }
            }
            anchors.push_back(sources.seedCandidate(seed, seedGenresFolded, resolvedSongKeys));
        }
        QVector<TrackScorer::Candidate> pool = sources.candidatePool(
            informativeGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys, restored.seedPaths);
        QHash<QString, TrackScorer::Affinity> affinities = sources.affinities(resolvedSongKeys);
        QHash<qint64, QVector<float>> embeddings = sources.embeddingsForSession(pool, anchors);
        const RadioSession::ContextMode contextMode = anchorMode == QLatin1String("drift")
            ? RadioSession::ContextMode::MovingContext
            : RadioSession::ContextMode::PermanentAnchor;
        if (anchorMode == QLatin1String("pinned") && anchors.size() == 1) {
            session = std::make_shared<RadioSession>(
                std::move(pool), std::move(affinities), sources.genreIdf(genreAliases, ignoredRadioGenres),
                anchors.first(), exploration, nowSecs, nullptr, request.weights,
                std::move(embeddings), request.sessionDecay);
        } else {
            session = std::make_shared<RadioSession>(
                std::move(pool), std::move(affinities), sources.genreIdf(genreAliases, ignoredRadioGenres),
                std::move(anchors), contextMode, exploration, nowSecs, nullptr, request.weights,
                std::move(embeddings), request.sessionDecay);
        }
    } else if (kind == QLatin1String("artist")) {
        restored.artistName = jsonqt::qstr(root, "artistName").trimmed();
        const QString &artistName = restored.artistName;
        const QVector<Track> artistTracks = sources.tracksForArtist(artistName);
        if (artistName.isEmpty() || artistTracks.isEmpty()) {
            restored.discardReason = QStringLiteral("stale artist session; artist is no longer in the library");
            return restored;
        }
        ArtistRadioPrepared prepared = prepareArtistRadioCore(
            sources, artistName, artistTracks, genreAliases, ignoredRadioGenres, resolvedSongKeys,
            /*requireRepresentative=*/false);
        restored.representativePath = prepared.representative.path;
        if (!prepared.representative.path.isEmpty()) {
            restored.artistWitnessPaths.push_back(prepared.representative.path);
        }
        for (const Track &track : artistTracks) {
            if (restored.artistWitnessPaths.size() >= 8) break;
            if (!track.path.isEmpty() && !restored.artistWitnessPaths.contains(track.path)) {
                restored.artistWitnessPaths.push_back(track.path);
            }
        }
        if (anchorMode == QLatin1String("pinned")) {
            session = std::make_shared<RadioSession>(
                std::move(prepared.pool), std::move(prepared.affinities), std::move(prepared.genreIdf),
                std::move(prepared.seedCandidate), exploration, nowSecs, nullptr, request.weights,
                std::move(prepared.embeddings), request.sessionDecay);
        } else {
            session = std::make_shared<RadioSession>(
                std::move(prepared.pool), std::move(prepared.affinities), std::move(prepared.genreIdf),
                QVector<TrackScorer::Candidate>{std::move(prepared.seedCandidate)},
                RadioSession::ContextMode::MovingContext, exploration, nowSecs, nullptr, request.weights,
                std::move(prepared.embeddings), request.sessionDecay);
        }
    } else if (kind == QLatin1String("anchorless")) {
        QVector<TrackScorer::Candidate> pool = sources.candidatePool(
            {}, genreAliases, ignoredRadioGenres, resolvedSongKeys,
            request.currentPath.isEmpty() ? QStringList{} : QStringList{request.currentPath});
        if (pool.isEmpty()) {
            restored.discardReason = QStringLiteral("stale anchorless session; candidate pool is empty");
            return restored;
        }
        QHash<qint64, QVector<float>> embeddings = sources.embeddingsForSession(pool);
        session = std::make_shared<RadioSession>(std::move(pool), sources.affinities(resolvedSongKeys),
                                                 sources.genreIdf(genreAliases, ignoredRadioGenres), exploration,
                                                 nowSecs, nullptr, request.weights, std::move(embeddings),
                                                 request.sessionDecay);
    } else if (kind == QLatin1String("taste")) {
        TasteProfile taste;
        QString error;
        const auto saved = jsonqt::fieldObject(root, "tasteSeed");
        const QString name = jsonqt::qstr(saved, "name");
        if (!TasteProfiles::validName(name)
            || !TasteProfiles::parse(jsonqt::toJsonBytes(jsonqt::fieldObject(saved, "profile")),
                                     &taste, &error)) {
            return restored;
        }
        QVector<TrackScorer::Candidate> pool =
            sources.fallbackPool(5000, genreAliases, ignoredRadioGenres, resolvedSongKeys);
        if (pool.isEmpty()) {
            return restored;
        }
        QHash<qint64, QVector<float>> embeddings = sources.embeddingsForSession(pool);
        session = std::make_shared<RadioSession>(std::move(pool), sources.affinities(resolvedSongKeys),
                                                 sources.genreIdf(genreAliases, ignoredRadioGenres), exploration,
                                                 nowSecs, nullptr, request.weights, std::move(embeddings),
                                                 request.sessionDecay);
        session->setTasteProfile(name, std::move(taste));
    } else if (const std::optional<RadioMix::Mode> mixMode = RadioMix::modeFromString(kind)) {
        QVector<TrackScorer::Candidate> pool =
            sources.fallbackPool(5000, genreAliases, ignoredRadioGenres, resolvedSongKeys);
        QHash<QString, TrackScorer::Affinity> affinities = sources.affinities(resolvedSongKeys);
        pool = RadioMix::filterCandidates(*mixMode, pool, affinities, nowSecs);
        if (pool.isEmpty()) {
            restored.discardReason = QStringLiteral("stale mix session; filtered pool is empty");
            return restored;
        }
        QHash<qint64, QVector<float>> embeddings = sources.embeddingsForSession(pool);
        session = std::make_shared<RadioSession>(std::move(pool), std::move(affinities),
                                                 sources.genreIdf(genreAliases, ignoredRadioGenres), exploration,
                                                 nowSecs, nullptr, request.weights, std::move(embeddings),
                                                 request.sessionDecay);
    } else {
        restored.discardReason = QStringLiteral("malformed session state with unknown kind");
        return restored;
    }

    session->restoreConstraintState(root);
    restored.session = std::move(session);
    restored.groupPeers = sources.selectedGroupPeers();
    return restored;
}
