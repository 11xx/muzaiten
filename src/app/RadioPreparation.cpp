#include "app/RadioPreparation.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "features/FeatureStore.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "reco/AffinityPool.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioSession.h"
#include "scrobble/ListenHistoryStore.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

#include <algorithm>
#include <cmath>

namespace {

constexpr int kRadioNeighborAugmentLimit = 200;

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

QStringList RadioSources::foldedGenresForTrack(const QString &path, const QHash<QString, QString> &genreAliases,
                                               const QSet<QString> &ignoredRadioGenres) const
{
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

    const auto rows = m_library->trackMatchRows();
    QStringList paths;
    paths.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        Q_UNUSED(artist);
        Q_UNUSED(title);
        Q_UNUSED(recordingMbid);
        paths.push_back(path);
    }

    const QHash<QString, qint64> contentGroups =
        m_features != nullptr ? m_features->contentGroupsForPaths(paths) : QHash<QString, qint64>{};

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
    if (m_features == nullptr || candidates.isEmpty()) {
        return;
    }

    QStringList paths;
    paths.reserve(candidates.size());
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (!candidate.path.isEmpty()) {
            paths.push_back(candidate.path);
        }
    }
    const QHash<QString, qint64> groups = m_features->contentGroupsForPaths(paths);
    if (groups.isEmpty()) {
        return;
    }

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
    const QHash<qint64, FeatureStore::Scalars> scalarsByGroup = m_features->scalarsForGroups(groupIds);

    for (TrackScorer::Candidate &candidate : candidates) {
        const qint64 groupId = groups.value(candidate.path, -1);
        candidate.contentGroupId = groupId;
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
    if (m_library == nullptr || m_features == nullptr || anchorPaths.isEmpty()) {
        return paths;
    }

    const QHash<QString, qint64> anchorGroups = m_features->contentGroupsForPaths(anchorPaths);
    QSet<qint64> seenAnchorGroups;
    QSet<QString> seenPaths;
    for (auto it = anchorGroups.cbegin(); it != anchorGroups.cend(); ++it) {
        const qint64 anchorGroup = it.value();
        if (anchorGroup < 0 || seenAnchorGroups.contains(anchorGroup)) {
            continue;
        }
        seenAnchorGroups.insert(anchorGroup);

        const QList<QPair<qint64, double>> neighbors =
            m_features->neighborsOfGroup(anchorGroup, kRadioNeighborAugmentLimit);
        for (const auto &neighbor : neighbors) {
            const QStringList groupPaths = m_features->pathsInGroup(neighbor.first);
            if (groupPaths.isEmpty()) {
                continue;
            }
            Track representative = m_library->trackForPath(groupPaths.first());
            if (representative.path.isEmpty()) {
                continue;
            }
            m_library->enrichTrackForStatus(representative);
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
    if (m_features == nullptr) {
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
    return m_features->embeddingsForGroups(groupIds);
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
        rows = m_library->radioFallbackCandidates(2000);
    } else {
        // Genre-matched candidates, plus a random slice of the library blended
        // in unconditionally: no session may be trapped inside one genre
        // cohort. The random slice gives novelty and the rolling context an
        // escape route; IDF-weighted scoring (TrackScorer) keeps it honest by
        // still favoring genuine genre matches over the noise.
        rows = m_library->radioCandidates(informativeGenres, 2000);
        const QVector<RadioCandidateRow> randomSlice = m_library->radioFallbackCandidates(500);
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
        const QVector<RadioCandidateRow> neighborRows = m_library->radioCandidatesForPaths(neighborPaths);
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
        pool, m_library->flaggedPaths(Database::TrackFlag::NeverRadio));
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

    const QVector<RadioCandidateRow> rows = m_library->radioFallbackCandidates(limit);
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        pool.push_back(candidateFromRow(row, genreAliases, ignoredRadioGenres, resolvedSongKeys));
    }
    pool = RadioFilters::excludeFlaggedCandidates(
        pool, m_library->flaggedPaths(Database::TrackFlag::NeverRadio));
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
    const QHash<QString, int> genreDf = m_library->genreTrackCounts(&taggedTrackTotal);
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
    if (m_library == nullptr || m_history == nullptr) {
        return affinities;
    }

    const QSet<QString> noLearnPaths = m_library->flaggedPaths(Database::TrackFlag::NoLearn);
    const QHash<QString, ListenHistoryStore::TrackAffinityRow> affinityRows = m_history->trackAffinities();
    affinities.reserve(affinityRows.size());
    for (auto it = affinityRows.cbegin(); it != affinityRows.cend(); ++it) {
        if (noLearnPaths.contains(it.key())) {
            continue;
        }
        affinities.insert(it.key(), affinityFromRow(it.value()));
    }

    QHash<QString, QString> pathToSongKey = RadioFilters::excludeFlaggedPathMappings(resolvedSongKeys, noLearnPaths);
    return RadioFilters::excludeFlaggedAffinities(
        AffinityPool::poolBySongKey(affinities, pathToSongKey), noLearnPaths);
}

Track RadioSources::bestCopyForPick(const Track &track, const QSet<QString> &blockedPaths) const
{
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
    Track track = m_library->trackForPath(path);
    if (track.path.isEmpty()) {
        return {};
    }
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
    m_libraryRevision = m_library->searchContentState().revision;
    if (paths.featuresOpen) {
        m_features = std::make_unique<FeatureStore>(paths.features);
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
    return RadioSources(m_library.get(), m_features.get(), m_history.get());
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
        const Track seed = library->trackForPath(path);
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

    const QHash<QString, QString> genreAliases = library->genreAliases();
    const QSet<QString> ignoredRadioGenres = library->ignoredRadioGenres();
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

    const QHash<QString, QString> genreAliases = library->genreAliases();
    const QSet<QString> ignoredRadioGenres = library->ignoredRadioGenres();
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
    const QSet<QString> neverRadioPaths = library->flaggedPaths(Database::TrackFlag::NeverRadio);
    QVector<Track> picks = session->nextTracks(request.batchSize, {}, [&sources, &neverRadioPaths](const QString &path) {
        return sources.resolvePick(path, neverRadioPaths);
    });
    if (picks.isEmpty()) {
        return start;
    }
    start.session = std::move(session);
    start.picks = std::move(picks);
    return start;
}

ArtistRadioInputs prepareArtistRadio(const RadioSources &sources, const QString &artistName)
{
    ArtistRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        return inputs;
    }
    const QVector<Track> artistTracks = library->tracksForArtist(artistName);
    if (artistTracks.isEmpty()) {
        return inputs;
    }
    const QHash<QString, QString> genreAliases = library->genreAliases();
    const QSet<QString> ignoredRadioGenres = library->ignoredRadioGenres();
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    const QStringList seedGenresFolded = ArtistRadio::aggregateSeedGenres(
        library->genreCountsForArtist(artistName), genreAliases, ignoredRadioGenres);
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
    return inputs;
}

ShuffleRadioInputs prepareShuffleRadio(const RadioSources &sources, const QString &currentPath)
{
    ShuffleRadioInputs inputs;
    const Database *library = sources.library();
    if (library == nullptr) {
        return inputs;
    }
    const QHash<QString, QString> genreAliases = library->genreAliases();
    const QSet<QString> ignoredRadioGenres = library->ignoredRadioGenres();
    const QHash<QString, QString> resolvedSongKeys = sources.resolvedSongKeys();
    inputs.seed = currentPath.isEmpty() ? Track{} : library->trackForPath(currentPath);
    const Track &seed = inputs.seed;
    const QStringList seedGenresFolded = seed.path.isEmpty()
        ? QStringList{}
        : sources.foldedGenresForTrack(seed.path, genreAliases, ignoredRadioGenres);
    inputs.pool = sources.candidatePool(GenreTags::informative(seedGenresFolded), genreAliases, ignoredRadioGenres,
                                        resolvedSongKeys, seed.path.isEmpty() ? QStringList{} : QStringList{seed.path});
    if (!seed.path.isEmpty()) {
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
    const QHash<QString, QString> genreAliases = library->genreAliases();
    const QSet<QString> ignoredRadioGenres = library->ignoredRadioGenres();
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
            const Track seed = library->trackForPath(path);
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
        const QVector<Track> artistTracks = library->tracksForArtist(artistName);
        if (artistName.isEmpty() || artistTracks.isEmpty()) {
            restored.discardReason = QStringLiteral("stale artist session; artist is no longer in the library");
            return restored;
        }
        const QStringList seedGenresFolded = ArtistRadio::aggregateSeedGenres(
            library->genreCountsForArtist(artistName), genreAliases, ignoredRadioGenres);
        QHash<QString, TrackScorer::Affinity> affinities = sources.affinities(resolvedSongKeys);
        const Track representative = ArtistRadio::representativeTrack(artistTracks, affinities);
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
    return restored;
}
