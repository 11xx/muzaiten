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
#include "reco/RadioSession.h"
#include "runtime/LocalCatalogue.h"
#include "scrobble/ListenHistoryStore.h"

#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <cmath>

namespace {

constexpr int kRadioNeighborAugmentLimit = 200;
// The analyzer publishes a top-100 graph by default.
constexpr int kSelectedNeighborAugmentLimit = 100;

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

QStringList canonicalRadioGenres(const QStringList &foldedGenres, const QHash<QString, QString> &aliases,
                                 const QSet<QString> &ignored)
{
    QStringList genres;
    QSet<QString> seen;
    genres.reserve(foldedGenres.size());
    for (const QString &genre : foldedGenres) {
        const QString canonical = GenreTags::canonical(genre, aliases);
        if (canonical.isEmpty() || GenreTags::isNonGenre(canonical) || ignored.contains(canonical)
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
    for (auto it = metadata.tags.cbegin(); it != metadata.tags.cend(); ++it) {
        if (it.key().compare(QStringLiteral("MEDIA"), Qt::CaseInsensitive) == 0) {
            media.append(it.value());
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

const SelectedRadioLibrary::Files &RadioSources::localFiles() const
{
    if (!m_selected->files) {
        m_selected->files.emplace();
        if (m_selected->core && m_library) {
            const auto files = SelectedRadioLibrary::read(*m_selected->core, *m_library);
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
    if (!m_selected->analysis) m_selected->analysis = SelectedRadioLibrary::analysis(*m_features, localFiles());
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
    QStringList paths;
    const auto &files = localFiles();
    for (auto it = files.cbegin(); it != files.cend(); ++it)
        if (!excludePaths.contains(it.key())) paths.push_back(it.key());
    auto *rng = QRandomGenerator::global();
    std::shuffle(paths.begin(), paths.end(), *rng);
    QVector<Track> tracks;
    for (const auto &path : paths.first(std::min<qsizetype>(count, paths.size())))
        tracks.push_back(files[path].track);
    return tracks;
}

QVector<Track> RadioSources::tracksForArtist(const QString &artist) const
{
    if (!m_selected) return m_library ? m_library->tracksForArtist(artist) : QVector<Track>{};
    QVector<Track> tracks;
    for (const auto &file : localFiles())
        if (file.track.albumArtistName == artist) tracks.push_back(file.track);
    return tracks;
}

QVector<QPair<QString, int>> RadioSources::genreCountsForArtist(const QString &artist) const
{
    if (!m_selected) return m_library ? m_library->genreCountsForArtist(artist) : QVector<QPair<QString, int>>{};
    QMap<QString, int> counts;
    for (const auto &file : localFiles())
        if (file.track.albumArtistName == artist)
            for (const auto &genre : file.foldedGenres) ++counts[genre];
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
    return m_selected->core && SelectedRadioLibrary::flag(*m_selected->core, trackForPath(path), radioKey(flag));
}

bool RadioSources::trackFlag(const Track &track, Database::TrackFlag flag) const
{
    if (!m_selected) return m_library && m_library->trackFlag(track.path, flag);
    if (!m_selected->core) return false;
    if (track.localFile && track.localCatalogue && !track.localCatalogue->observedRecording.isEmpty()) {
        return SelectedRadioLibrary::flag(*m_selected->core, track, radioKey(flag));
    }
    return trackFlag(track.path, flag);
}

QSet<QString> RadioSources::flaggedPaths(Database::TrackFlag flag) const
{
    if (!m_selected) return m_library ? m_library->flaggedPaths(flag) : QSet<QString>{};
    QSet<QString> paths;
    if (m_selected->core)
        for (const auto &file : localFiles())
            if (SelectedRadioLibrary::flag(*m_selected->core, file.track, radioKey(flag))) paths.insert(file.track.path);
    return paths;
}

QVector<RadioCandidateRow> RadioSources::localCandidateRows(int limit, const QStringList &paths,
    const QStringList &genres, const QHash<QString, QString> &aliases, const QSet<QString> &ignored) const
{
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
        const auto canonical = GenreTags::canonical(genre, aliases);
        if (!canonical.isEmpty() && !ignored.contains(canonical)) targets.insert(canonical);
    }
    if (!genres.isEmpty() && targets.isEmpty()) return rows;
    for (const auto &file : files) {
        if (genres.isEmpty() || std::ranges::any_of(file.foldedGenres, [&](const QString &genre) {
            return targets.contains(GenreTags::canonical(genre, aliases));
        })) rows.push_back(SelectedRadioLibrary::candidateRow(file));
    }
    if (rows.size() > limit) {
        if (genres.isEmpty()) std::shuffle(rows.begin(), rows.end(), *QRandomGenerator::global());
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
        genresFolded.push_back(GenreTags::folded(genre));
    }
    return canonicalRadioGenres(genresFolded, genreAliases, ignoredRadioGenres);
}

QHash<QString, QString> RadioSources::resolvedSongKeys() const
{
    QHash<QString, QString> resolved;
    if (m_library == nullptr) {
        return resolved;
    }

    auto rows = decltype(m_library->trackMatchRows()){};
    if (m_selected) {
        for (const auto &file : localFiles()) {
            const auto &track = file.track;
            rows.push_back({track.path, track.artistName, track.title, track.musicBrainz.recordingId});
        }
    } else {
        rows = m_library->trackMatchRows();
    }
    QStringList paths;
    paths.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        Q_UNUSED(artist);
        Q_UNUSED(title);
        Q_UNUSED(recordingMbid);
        paths.push_back(path);
    }

    const auto *store = features();
    const QHash<QString, qint64> contentGroups = store ? store->contentGroupsForPaths(paths) : QHash<QString, qint64>{};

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
    seedCandidate.albumKey = FoldKey::albumKey(seed.albumArtistName, seed.albumTitle);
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
    if (informativeGenres.isEmpty()) {
        // No informative genre to match on (no genres at all, only junk
        // placeholders, or anchorless Radio shuffle): fall back to a random
        // slice of the whole library.
        rows = m_selected ? localCandidateRows(2000) : m_library->radioFallbackCandidates(2000);
    } else {
        // Genre-matched candidates, plus a random slice of the library blended
        // in unconditionally: no session may be trapped inside one genre
        // cohort. The random slice gives novelty and the rolling context an
        // escape route; IDF-weighted scoring (TrackScorer) keeps it honest by
        // still favoring genuine genre matches over the noise.
        rows = m_selected ? localCandidateRows(2000, {}, informativeGenres, genreAliases, ignoredRadioGenres)
                          : m_library->radioCandidates(informativeGenres, 2000);
        const auto randomSlice = m_selected ? localCandidateRows(500) : m_library->radioFallbackCandidates(500);
        QSet<QString> seenPaths;
        seenPaths.reserve(rows.size());
        for (const RadioCandidateRow &row : rows) {
            seenPaths.insert(row.path);
        }
        for (const RadioCandidateRow &row : randomSlice) {
            if (!seenPaths.contains(row.path)) {
                seenPaths.insert(row.path);
                rows.push_back(row);
            }
        }
    }

    QSet<QString> seenPaths;
    seenPaths.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        seenPaths.insert(row.path);
    }
    const QStringList neighborPaths = neighborCandidatePaths(neighborAnchorPaths);
    if (!neighborPaths.isEmpty()) {
        const QVector<RadioCandidateRow> neighborRows = m_selected ? localCandidateRows(0, neighborPaths) : m_library->radioCandidatesForPaths(neighborPaths);
        for (const RadioCandidateRow &row : neighborRows) {
            if (!seenPaths.contains(row.path)) {
                seenPaths.insert(row.path);
                rows.push_back(row);
            }
        }
    }

    QVector<TrackScorer::Candidate> pool;
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        pool.push_back(candidateFromRow(row, genreAliases, ignoredRadioGenres, resolvedSongKeys));
    }
    // User taste flags are path-scoped storage but radio applies them at the
    // recommender boundary, after every SQL candidate source has been merged.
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
        for (const auto &file : localFiles()) {
            if (!file.foldedGenres.isEmpty()) ++taggedTrackTotal;
            for (const auto &genre : file.foldedGenres) ++genreDf[genre];
        }
    } else {
        genreDf = m_library->genreTrackCounts(&taggedTrackTotal);
    }
    QHash<QString, int> canonicalDf;
    for (auto it = genreDf.cbegin(); it != genreDf.cend(); ++it) {
        const QString canonical = GenreTags::canonical(it.key(), genreAliases);
        if (canonical.isEmpty() || GenreTags::isNonGenre(canonical) || ignoredRadioGenres.contains(canonical)) {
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
    using namespace muzaiten::musicdata;
    QHash<QString, TrackScorer::Affinity> result;
    auto history = HistoryStore::open(*m_selected->path);
    if (!history) {
        m_selected->readError = QString::fromStdString(history.error().detail);
        return result;
    }
    if (!m_selected->core) return result;
    const auto text = [](const Value &value, std::string_view key) {
        const auto field = textMember(value, key);
        return QString::fromUtf8(field.data(), field.size());
    };
    const auto number = [](const Value *value) -> qint64 {
        const auto *n = value ? std::get_if<std::uint64_t>(&value->data) : nullptr;
        return n && std::in_range<qint64>(*n) ? static_cast<qint64>(*n) : 0;
    };

    QHash<QString, QString> canonicals, filePaths;
    QHash<QString, QStringList> byRecording;
    auto canonical = [&](const QString &recording) {
        if (recording.isEmpty()) return QString{};
        auto it = canonicals.constFind(recording);
        if (it != canonicals.cend()) return it.value();
        const auto group = m_selected->core->canonical(AliasRelation::SameAs, recording.toStdString());
        if (!group) return recording;
        const auto id = QString::fromStdString(group->canonical);
        for (const auto &member : group->members) canonicals.insert(QString::fromStdString(member), id);
        return id;
    };
    const auto &files = localFiles();
    for (const auto &file : files) {
        const auto &track = file.track;
        const auto &identity = *track.localCatalogue;
        filePaths.insert(track.localFile->id, track.path);
        const QString observed = canonical(identity.observedRecording);
        const QString accepted = canonical(identity.recording);
        byRecording[observed].push_back(track.path);
        if (accepted != observed) byRecording[accepted].push_back(track.path);
    }

    struct Cutoff {
        qint64 play = std::numeric_limits<qint64>::min();
        qint64 imported = std::numeric_limits<qint64>::min();
    };
    QHash<QString, Cutoff> byPathCutoff, byRecordingCutoff;
    const auto forgot = RadioHistory::visitRuntime(*history, "org.muzaiten.forget-behavior/1", [&](const QJsonObject &body) {
        const auto timestamp = body.value(QStringLiteral("occurred_at")).toInteger();
        const bool imported = body.value(QStringLiteral("include_imported")).toBool();
        const auto update = [&](Cutoff &cutoff) {
            cutoff.play = std::max(cutoff.play, timestamp);
            if (imported) cutoff.imported = std::max(cutoff.imported, timestamp);
        };
        for (const auto &path : body.value(QStringLiteral("paths")).toArray())
            if (path.isString()) update(byPathCutoff[path.toString()]);
        for (const auto &field : {QStringLiteral("recording"), QStringLiteral("observed_recording")}) {
            const auto recording = canonical(body.value(field).toString());
            if (!recording.isEmpty()) update(byRecordingCutoff[recording]);
        }
    });

    // A qualified file or runtime path supplies the provenance for a
    // per-file exclusion. Recording-only evidence contributes once per song.
    const auto assign = [&](QString path, const QString &file, const QString &recording, qint64 at,
        bool play, bool imported, const auto &add) {
        if (!file.isEmpty()) path = filePaths.value(file);
        auto subject = canonical(recording);
        if (subject.isEmpty()) {
            const auto direct = files.constFind(path);
            if (direct != files.cend()) subject = canonical(direct->track.localCatalogue->observedRecording);
        }
        const auto eligible = [&](const QString &candidate) {
            if (noLearn.contains(candidate) || !files.contains(candidate)) return false;
            const auto cutoff = byPathCutoff.value(candidate);
            const auto groupCutoff = byRecordingCutoff.value(subject);
            if (play) return at > std::max(cutoff.play, groupCutoff.play);
            if (imported) return at > std::max(cutoff.imported, groupCutoff.imported);
            return true;
        };
        if (files.contains(path)) {
            if (eligible(path)) add(result[path]);
            return;
        }
        if ((play && at <= byPathCutoff.value(path).play)
            || (imported && at <= byPathCutoff.value(path).imported)) return;
        QSet<QString> seenSongs;
        for (const auto &candidate : byRecording.value(subject)) {
            const auto key = keys.value(candidate, candidate);
            if (eligible(candidate) && !seenSongs.contains(key)) {
                seenSongs.insert(key);
                add(result[candidate]);
            }
        }
    };

    const auto plays = RadioHistory::visitPlays(*history, [&](const RadioHistory::Play &event) {
        assign(event.path, event.file, event.recording, event.started, true, false, [&](auto &row) {
            ++row.playEvents;
            row.finished += event.outcome == QLatin1String("finished");
            row.skipped += WeightLearnerData::isEarlySkip(event.outcome, event.playedMs, event.durationMs);
            row.lastPlayedAtSecs = std::max(row.lastPlayedAtSecs, event.started);
        });
    });
    const auto listens = history->visitRadioListens([&](const Value &listen, std::string_view lineage) {
        if (lineage == "bridge") {
            const auto rows = history->evidenceFor(textMember(listen, "id"), "org.muzaiten.native-row/1", 1);
            if (!rows || rows->empty()) return;
            const auto native = decodeRecord(rows->front().body);
            const auto *value = member(native, "value");
            if (!value || textMember(*value, "table") != "listens") return;
        }
        const auto *source = member(listen, "source");
        const auto *when = member(listen, "at");
        const auto milliseconds = when ? number(member(*when, "utc")) : 0;
        const auto at = milliseconds / 1000 + (milliseconds % 1000 != 0);
        assign({}, source ? text(*source, "file") : QString{}, text(listen, "recording"), at,
            false, lineage == "imported", [](auto &row) { ++row.listenCount; });
    });
    const auto baselines = history->visitRadioEvidence("aggregate-count/1", [&](const Value &evidence) {
        const auto *value = member(evidence, "value");
        if (!value) return;
        auto recording = text(*value, "recording");
        const auto subject = text(evidence, "subject");
        if (recording.isEmpty() && subject.startsWith(QLatin1String("recording_"))) recording = subject;
        const auto count = static_cast<int>(std::min<qint64>(number(member(*value, "count")), std::numeric_limits<int>::max()));
        const auto *source = member(*value, "source");
        assign({}, source ? text(*source, "file") : QString{}, recording, 0, false, false, [&](auto &row) {
            row.baselineMax = std::max(row.baselineMax, count);
        });
    });
    for (const auto *read : {&forgot, &plays, &listens, &baselines}) {
        if (!*read) {
            m_selected->readError = QString::fromStdString(read->error().detail);
            return {};
        }
    }
    return result;
}

Track RadioSources::bestCopyForPick(const Track &track, const QSet<QString> &blockedPaths) const
{
    if (m_selected) {
        if (!m_selected->core || track.path.isEmpty() || isExtensionMedia(track.path)) return {};
        const auto available = [&](const QString &path) {
            const auto *entry = localFile(path);
            return entry != nullptr && !blockedPaths.contains(path)
                && !SelectedRadioLibrary::flag(*m_selected->core, entry->track,
                                               SelectedRadioLibrary::RadioAnnotation::NeverRadio)
                && QFileInfo(path).isFile();
        };
        const auto best = [&](const QStringList &paths, bool usePin) -> Track {
            QVector<QualityRank::Copy> copies;
            QString pinned;
            for (const auto &path : paths) {
                if (!available(path)) continue;
                const auto *entry = localFile(path);
                if (usePin && (pinned.isEmpty() || path < pinned) && SelectedRadioLibrary::flag(
                    *m_selected->core, entry->track, SelectedRadioLibrary::RadioAnnotation::ContentPin))
                    pinned = path;
                copies.push_back(qualityCopyForTrack(entry->track, entry->media));
            }
            const auto path = QualityRank::bestPath(copies, pinned);
            if (path.isEmpty()) return {};
            const auto *winner = localFile(path);
            return winner ? winner->track : Track{};
        };
        if (m_selected->files) {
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
            : m_selected->core->observedRecordingForPath(QFile::encodeName(track.path).toStdString()).value_or("");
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
                    const auto url = QUrl::fromEncoded(QByteArray::fromStdString(**locator), QUrl::StrictMode);
                    if (url.isLocalFile() && url.host().isEmpty()) peerPath = url.toLocalFile();
                } else {
                    peerPath = QFile::decodeName(QByteArray::fromStdString(**locator));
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
    const QString connectionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_library = std::make_unique<Database>(QStringLiteral("radio-preparation-%1").arg(connectionId));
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
        m_selected.emplace(m_library.get(), m_features.get(), paths.selected);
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
    const auto &[genreAliases, ignoredRadioGenres] = *settings;
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    QStringList informativeGenres;
    QSet<QString> seenGenres;
    inputs.anchors.reserve(seedTracks.size());
    for (const Track &seed : seedTracks) {
        const QStringList seedGenresFolded = sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
        for (const QString &genre : GenreTags::informative(seedGenresFolded)) {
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
    const auto &[genreAliases, ignoredRadioGenres] = *settings;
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
    auto session = std::make_shared<RadioSession>(std::move(pool), std::move(affinities),
                                                  sources.genreIdf(genreAliases, ignoredRadioGenres),
                                                  request.exploration, request.nowSecs, request.rng, request.weights,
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
    const auto &[genreAliases, ignoredRadioGenres] = *settings;
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    const QStringList seedGenresFolded = ArtistRadio::aggregateSeedGenres(
        sources.genreCountsForArtist(artistName), genreAliases, ignoredRadioGenres);
    const QStringList informativeGenres = GenreTags::informative(seedGenresFolded);

    inputs.genreIdf = sources.genreIdf(genreAliases, ignoredRadioGenres);
    inputs.affinities = sources.affinities(resolvedSongKeys);
    inputs.representative = ArtistRadio::representativeTrack(artistTracks, inputs.affinities);
    if (inputs.representative.path.isEmpty()) {
        return inputs;
    }
    inputs.pool = sources.candidatePool(informativeGenres, genreAliases, ignoredRadioGenres, resolvedSongKeys,
                                        {inputs.representative.path});
    inputs.seedCandidate = ArtistRadio::syntheticSeedCandidate(
        artistName, seedGenresFolded, ArtistRadio::medianTrackYear(artistTracks));
    if (sources.features() != nullptr) {
        inputs.seedCandidate.contentGroupId = sources.features()->contentGroupForPath(inputs.representative.path);
    }
    inputs.embeddings = sources.embeddingsForSession(inputs.pool, {inputs.seedCandidate});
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
    const auto &[genreAliases, ignoredRadioGenres] = *settings;
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    inputs.seed = currentPath.isEmpty() ? Track{} : sources.trackForPath(currentPath);
    const Track &seed = inputs.seed;
    const QStringList seedGenresFolded = seed.path.isEmpty()
        ? QStringList{}
        : sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
    inputs.pool = sources.candidatePool(GenreTags::informative(seedGenresFolded), genreAliases, ignoredRadioGenres,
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
    const QJsonObject &root = request.state;
    const QString &kind = request.kind;
    const QString &anchorMode = request.anchorMode;
    const int exploration = request.exploration;
    const qint64 nowSecs = request.nowSecs;
    const auto settings = sources.genreSettings();
    if (!settings) return {};
    const auto &[genreAliases, ignoredRadioGenres] = *settings;
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    std::shared_ptr<RadioSession> session;

    if (kind == QLatin1String("seeded")) {
        QStringList seedPaths;
        if (root.contains(QStringLiteral("seedPaths"))) {
            const QJsonValue value = root.value(QStringLiteral("seedPaths"));
            if (!value.isArray()) {
                return restored;
            }
            QSet<QString> seenPaths;
            for (const QJsonValue &item : value.toArray()) {
                if (!item.isString() || item.toString().isEmpty()) {
                    return restored;
                }
                if (seenPaths.contains(item.toString())) {
                    continue;
                }
                seenPaths.insert(item.toString());
                seedPaths.push_back(item.toString());
            }
        } else {
            const QString seedPath = root.value(QStringLiteral("seedPath")).toString();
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
            for (const QString &genre : GenreTags::informative(seedGenresFolded)) {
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
        restored.artistName = root.value(QStringLiteral("artistName")).toString().trimmed();
        const QString &artistName = restored.artistName;
        const QVector<Track> artistTracks = sources.tracksForArtist(artistName);
        if (artistName.isEmpty() || artistTracks.isEmpty()) {
            restored.discardReason = QStringLiteral("stale artist session; artist is no longer in the library");
            return restored;
        }
        const QStringList seedGenresFolded = ArtistRadio::aggregateSeedGenres(
            sources.genreCountsForArtist(artistName), genreAliases, ignoredRadioGenres);
        QHash<QString, TrackScorer::Affinity> affinities = sources.affinities(resolvedSongKeys);
        const Track representative = ArtistRadio::representativeTrack(artistTracks, affinities);
        restored.representativePath = representative.path;
        if (!representative.path.isEmpty()) {
            restored.artistWitnessPaths.push_back(representative.path);
        }
        for (const Track &track : artistTracks) {
            if (restored.artistWitnessPaths.size() >= 8) break;
            if (!track.path.isEmpty() && !restored.artistWitnessPaths.contains(track.path)) {
                restored.artistWitnessPaths.push_back(track.path);
            }
        }
        QVector<TrackScorer::Candidate> pool = sources.candidatePool(
            GenreTags::informative(seedGenresFolded), genreAliases, ignoredRadioGenres, resolvedSongKeys,
            representative.path.isEmpty() ? QStringList{} : QStringList{representative.path});
        TrackScorer::Candidate seedCandidate = ArtistRadio::syntheticSeedCandidate(
            artistName, seedGenresFolded, ArtistRadio::medianTrackYear(artistTracks));
        if (sources.features() != nullptr && !representative.path.isEmpty()) {
            seedCandidate.contentGroupId = sources.features()->contentGroupForPath(representative.path);
        }
        QHash<qint64, QVector<float>> embeddings = sources.embeddingsForSession(pool, {seedCandidate});
        if (anchorMode == QLatin1String("pinned")) {
            session = std::make_shared<RadioSession>(
                std::move(pool), std::move(affinities), sources.genreIdf(genreAliases, ignoredRadioGenres),
                seedCandidate, exploration, nowSecs, nullptr, request.weights,
                std::move(embeddings), request.sessionDecay);
        } else {
            session = std::make_shared<RadioSession>(
                std::move(pool), std::move(affinities), sources.genreIdf(genreAliases, ignoredRadioGenres),
                QVector<TrackScorer::Candidate>{seedCandidate}, RadioSession::ContextMode::MovingContext,
                exploration, nowSecs, nullptr, request.weights, std::move(embeddings), request.sessionDecay);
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
        const QJsonObject saved = root.value(QStringLiteral("tasteSeed")).toObject();
        const QString name = saved.value(QStringLiteral("name")).toString();
        if (!TasteProfiles::validName(name)
            || !TasteProfiles::parse(QJsonDocument(saved.value(QStringLiteral("profile")).toObject()).toJson(),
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
