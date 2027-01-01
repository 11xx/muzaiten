#include "app/AppCoreInternal.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Utf8.h"
#include "native/Json.h"

namespace {

using namespace muzaiten::app_core_detail;

std::optional<Database::TrackFlag> trackFlagFromName(const std::string &flag)
{
    if (flag == "never_radio") {
        return Database::TrackFlag::NeverRadio;
    }
    if (flag == "no_learn") {
        return Database::TrackFlag::NoLearn;
    }
    return std::nullopt;
}

std::unordered_set<std::string> stringSetFromJson(const muzaiten::native::Json &value)
{
    std::unordered_set<std::string> strings;
    if (!value.is_array()) return strings;
    strings.reserve(static_cast<std::ptrdiff_t>(value.size()));
    for (const auto &item : value) {
        const std::string text = muzaiten::native::getStringOr(item);
        if (!text.empty()) {
            strings.insert(text);
        }
    }
    return strings;
}

} // namespace

std::vector<std::string> AppCore::pathsForSongKeyOfTrack(const std::string &trackPath) const
{
    if (m_database == nullptr || trackPath.empty()) {
        return {};
    }
    const std::string trackPathStd = trackPath;

    if (m_selectedHistory) {
        const auto keys = radioSources().resolvedSongKeys();
        const auto selected = keys.find(trackPathStd);
        if (selected == keys.end()) return {};
        std::vector<std::string> paths;
        for (const auto &[p, key] : keys) {
            if (key == selected->second) paths.push_back(p);
        }
        std::ranges::sort(paths);
        return paths;
    }

    std::unordered_map<std::string, SongIdentity::TrackIdentity> identities;
    std::vector<std::string> pendingPaths{trackPathStd};
    std::vector<std::string> pendingMbids;
    std::vector<std::string> pendingFallbacks;
    std::unordered_set<std::string> scheduledPaths{trackPathStd};
    std::unordered_set<std::string> scheduledMbids;
    std::unordered_set<std::string> scheduledFallbacks;
    std::unordered_set<std::int64_t> expandedGroups;

    const auto schedule = [](const std::string &value, std::vector<std::string> &pending,
                             std::unordered_set<std::string> &scheduled) {
        if (!value.empty() && !scheduled.contains(value)) {
            scheduled.insert(value);
            pending.push_back(value);
        }
    };

    while (!pendingPaths.empty() || !pendingMbids.empty() || !pendingFallbacks.empty()) {
        const auto rows = m_database->trackMatchRowsForIdentityKeys(
            std::exchange(pendingPaths, {}),
            std::exchange(pendingMbids, {}),
            std::exchange(pendingFallbacks, {}));
        std::vector<std::string> rowPaths;
        rowPaths.reserve(rows.size());
        for (const auto &[path, artist, title, recordingMbid] : rows) {
            (void)artist;
            (void)title;
            (void)recordingMbid;
            if (!identities.contains(path)) {
                rowPaths.push_back(path);
            }
        }
        const auto contentGroups =
            (m_features != nullptr && m_features->isOpen())
                ? m_features->contentGroupsForPaths(rowPaths)
                : std::unordered_map<std::string, std::int64_t>{};

        for (const auto &[path, artist, title, recordingMbid] : rows) {
            if (identities.contains(path)) {
                continue;
            }
            const auto git = contentGroups.find(path);
            const bool known = textIdentifiesSong(artist);
            const SongIdentity::TrackIdentity identity{
                path,
                known ? artist : std::string{},
                known ? title : std::string{},
                recordingMbid,
                git == contentGroups.end() ? -1 : git->second,
            };
            identities.emplace(path, identity);

            if (!recordingMbid.empty()) {
                schedule(recordingMbid, pendingMbids, scheduledMbids);
            } else if (known) {
                schedule(FoldKey::songKey({}, artist, title), pendingFallbacks, scheduledFallbacks);
            }
            if (identity.contentGroupId >= 0 && !expandedGroups.contains(identity.contentGroupId)) {
                expandedGroups.insert(identity.contentGroupId);
                for (const std::string &groupPath : m_features->pathsInGroup(identity.contentGroupId)) {
                    schedule(groupPath, pendingPaths, scheduledPaths);
                }
            }
        }
    }

    std::vector<SongIdentity::TrackIdentity> idList;
    idList.reserve(identities.size());
    for (const auto &[_, id] : identities) idList.push_back(id);
    const auto stdPaths = SongIdentity::pathsConnectedToTrack(idList, trackPathStd);
    if (stdPaths.empty()) return std::vector<std::string>{trackPath};
    return stdPaths;
}

RadioSources AppCore::radioSources() const
{
    if (m_selectedHistory) return RadioSources(m_database.get(), m_features.get(), m_selectedHistory, m_radioGroupPeers);
    return RadioSources(m_database.get(), m_features.get(), m_listenHistory.get());
}

RadioStorePaths AppCore::radioStorePaths() const
{
    return RadioStorePaths{
        m_stores.library(false),
        featuresPath(),
        legacyHistoryFile(),
        m_features != nullptr && m_features->isOpen(),
        m_selectedHistory,
    };
}

std::int64_t AppCore::liveLibraryRevision() const
{
    return radioSources().revision();
}

bool AppCore::radioPreparationOutdated(std::int64_t snapshotRevision, int attempt) const
{
    return attempt < kRadioPreparationRetries && snapshotRevision != liveLibraryRevision();
}

TrackScorer::Weights AppCore::radioScoringWeights() const
{
    return m_radioProfileStore.activeProfile().weights;
}

TrackScorer::RadioSessionDecay AppCore::radioSessionDecay() const
{
    return m_radioProfileStore.activeProfile().sessionDecay;
}

const std::vector<RadioProfile> &AppCore::radioProfiles() const
{
    return m_radioProfileStore.profiles();
}

const RadioProfile &AppCore::activeRadioProfile() const
{
    return m_radioProfileStore.activeProfile();
}

void AppCore::applyActiveRadioProfile()
{
    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    if (m_radioSession != nullptr) {
        m_radioSession->setWeights(m_radioSessionWeights);
        m_radioSession->setSessionDecay(m_radioSessionDecay);
        ++m_radioSessionRevision;
    }
}

bool AppCore::selectRadioProfile(const std::string &name)
{
    if (!m_radioProfileStore.setActiveProfileName(name)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::previewActiveRadioProfile(const RadioProfile &profile)
{
    if (!m_radioProfileStore.previewActiveProfile(profile)) {
        return false;
    }
    applyActiveRadioProfile();
    return true;
}

bool AppCore::commitActiveRadioProfilePreview()
{
    if (!m_radioProfileStore.commitActivePreview()) {
        return false;
    }
    return m_radioProfileStore.save();
}

bool AppCore::restoreActiveRadioProfile(const RadioProfile &profile)
{
    if (!m_radioProfileStore.restoreActiveProfile(profile)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::undoRadioProfile()
{
    if (!m_radioProfileStore.undo()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::redoRadioProfile()
{
    if (!m_radioProfileStore.redo()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::canUndoRadioProfile() const { return m_radioProfileStore.canUndo(); }
bool AppCore::canRedoRadioProfile() const { return m_radioProfileStore.canRedo(); }

bool AppCore::createRadioProfile(const std::string &name, bool duplicateActive)
{
    if (!m_radioProfileStore.createProfile(name, duplicateActive)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::renameActiveRadioProfile(const std::string &name)
{
    if (!m_radioProfileStore.renameActiveProfile(name)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::deleteActiveRadioProfile()
{
    if (!m_radioProfileStore.deleteActiveProfile()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::resetActiveRadioProfile()
{
    if (!m_radioProfileStore.resetActiveProfile()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::importRadioProfile(const RadioProfile &profile, bool replace, std::string *error)
{
    std::string stdError;
    if (!m_radioProfileStore.importProfile(profile, replace, false, error ? &stdError : nullptr)) {
        if (error) *error = stdError;
        return false;
    }
    applyActiveRadioProfile();
    return true;
}

void AppCore::recordRadioPicks(const std::vector<Track> &picks)
{
    if ((!m_listenHistory && !m_selectedHistory) || m_radioSession == nullptr || picks.empty()) {
        return;
    }

    const std::int64_t nowSecs = nowEpochSecs();
    const std::string sessionKind = m_radioSessionKind.empty()
        ? std::string("anchorless")
        : m_radioSessionKind;
    const std::string weightsJson = TrackScorer::weightsToJson(m_radioSessionWeights);
    std::vector<ListenHistoryStore::RadioPickEvent> events;
    for (const Track &track : picks) {
        if (track.path.empty()) {
            continue;
        }
        const auto components = m_radioSession->reasonComponentsFor(track.path);
        std::vector<ListenHistoryStore::RadioPickComponent> persistedComponents;
        persistedComponents.reserve(components.size());
        double score = 0.0;
        for (const TrackScorer::Component &component : components) {
            persistedComponents.push_back({component.name, component.value});
            score += component.value;
        }

        ListenHistoryStore::RadioPickEvent event;
        event.occurredAtSecs = nowSecs;
        event.track = track;
        event.sessionKind = sessionKind;
        event.exploration0To100 = m_radioSessionExploration;
        event.weightsJson = weightsJson;
        event.components = std::move(persistedComponents);
        event.score = score;
        events.push_back(std::move(event));
    }
    if (m_selectedHistory) {
        using muzaiten::native::Json;
        namespace nj = muzaiten::native;
        for (const auto &event : events) {
            Json components = Json::array();
            for (const auto &component : event.components)
                components.push_back(Json{{"name", component.name}, {"value", component.value}});
            recordSelectedHistoryEvent("org.muzaiten.radio-pick/1", Json{
                {"occurred_at", event.occurredAtSecs},
                {"track", ListenHistoryStore::trackSnapshot(event.track)},
                {"recording", event.track.localCatalogue ? event.track.localCatalogue->recording : std::string{}},
                {"occurrence", event.track.queueOccurrenceId},
                {"session_kind", event.sessionKind},
                {"exploration", event.exploration0To100},
                {"weights", nj::parseJsonObject(event.weightsJson).value_or(Json::object())},
                {"components", std::move(components)},
                {"score", event.score},
            });
        }
        return;
    }
    m_historyWriter->write([events = std::move(events)](ListenHistoryStore &store) {
        std::int64_t count = 0;
        for (const auto &event : events) {
            if (!store.recordRadioPick(event)) return std::int64_t(-1);
            ++count;
        }
        return count;
    });
}

Track AppCore::resolveRadioPick(const std::string &path, const std::unordered_set<std::string> &blockedPaths) const
{
    return radioSources().resolvePick(path, blockedPaths);
}

void AppCore::saveRadioSessionState()
{
    if (m_state == nullptr || m_player == nullptr || !m_player->radioActive() || !m_radioSession) {
        return;
    }

    using muzaiten::native::Json;
    namespace nj = muzaiten::native;
    Json root = m_radioSession->constraintState();
    root["active"] = true;
    root["kind"] = m_radioSessionKind.empty() ? "anchorless" : m_radioSessionKind;
    root["seedPath"] = m_radioSessionSeedPath;
    root["seedPaths"] = nj::toJsonStringArray(m_radioSessionSeedPaths);
    std::vector<std::string> sortedRadioPickPaths(m_radioPickPaths.begin(), m_radioPickPaths.end());
    std::ranges::sort(sortedRadioPickPaths);
    root["radioPickPaths"] = nj::toJsonStringArray(sortedRadioPickPaths);
    root["anchorMode"] = m_radioSessionAnchorMode;
    root["artistName"] = m_radioSessionArtistName;
    root["exploration"] = m_radioSessionExploration;
    m_state->setSetting("radio.session.state", muzaiten::native::dumpJson(root));
}

void AppCore::clearRadioSessionState()
{
    if (m_state != nullptr) {
        m_state->removeSetting("radio.session.state");
    }
}

void AppCore::reconcileRadioPendingState()
{
    if (m_radioSession == nullptr || m_player == nullptr || !m_player->radioActive()) {
        return;
    }

    std::vector<std::string> orderedPaths;
    const auto &queue = m_player->queue();
    const int firstPendingRow = std::max(0, m_player->queueIndex() + 1);
    for (int row = firstPendingRow; row < static_cast<int>(queue.size()); ++row) {
        const std::string &path = queue[static_cast<std::size_t>(row)].path;
        if (m_radioPickPaths.contains(path)) {
            orderedPaths.push_back(path);
        }
    }
    if (m_radioSession->retainPendingPaths(orderedPaths)) {
        ++m_radioSessionRevision;
        saveRadioSessionState();
    }
}

void AppCore::maybeRestoreRadioSession()
{
    if (m_radioRestoreDone) {
        return;
    }
    m_radioRestoreDone = true;
    if (m_state == nullptr || m_database == nullptr || m_player == nullptr) {
        return;
    }

    const std::string rawState = m_state->setting("radio.session.state");
    if (rawState.empty()) {
        return;
    }
    namespace nj = muzaiten::native;
    const auto parsedRoot = nj::parseJsonObject(rawState);
    if (!parsedRoot) {
        muzaiten::native::logInfof("radio-restore: clearing malformed session state JSON");
        clearRadioSessionState();
        return;
    }
    const auto &root = *parsedRoot;
    if (!nj::getBool(root, "active", false)) {
        clearRadioSessionState();
        return;
    }

    RestoredRadioRequest request;
    request.state = root;
    request.kind = nj::getString(root, "kind");
    request.anchorMode = nj::getString(root, "anchorMode") == "drift"
        ? std::string("drift")
        : std::string("pinned");
    request.exploration = std::clamp(nj::getInt(root, "exploration", kDefaultRadioExploration),
                                     0, 100);
    request.nowSecs = nowEpochSecs();
    request.weights = radioScoringWeights();
    request.sessionDecay = radioSessionDecay();
    request.currentPath = m_player->currentTrack().path;
    prepareRestoredRadioSession(request, m_radioRequestId, 0);
}

void AppCore::prepareRestoredRadioSession(const RestoredRadioRequest &request, std::uint64_t requestId,
                                          int attempt, int artistRevalidations)
{
    prepareRadioOnWorker<RestoredRadio>(
        [request](const RadioSources &sources) { return prepareRestoredRadio(sources, request); },
        [this, request, requestId, attempt, artistRevalidations](RadioPrepared<RestoredRadio> prepared) {
            // A start or Stop since the restore began owns radio and its saved state.
            if (requestId != m_radioRequestId || m_player == nullptr || m_player->radioActive()) {
                return;
            }
            if (!prepared.storesOpen) {
                if (m_selectedHistory) {
                    muzaiten::native::logWarnf("radio-restore: worker stores unavailable (%s); skipping selected restore",
                             prepared.error.c_str());
                    return;
                }
                muzaiten::native::logWarnf("radio-restore: preparing on the runtime thread; worker stores unavailable: %s",
                         prepared.error.c_str());
                prepared.result = prepareRestoredRadio(radioSources(), request);
            } else if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareRestoredRadioSession(request, requestId, attempt + 1, artistRevalidations);
                return;
            } else if (m_selectedHistory && prepared.result.session && request.kind == "artist") {
                const auto sources = radioSources();
                const Track liveRep = prepared.result.representativePath.empty()
                    ? Track{}
                    : sources.trackForPath(prepared.result.representativePath);
                const bool repValid = sources.isByArtist(liveRep, prepared.result.artistName);
                if (!repValid && artistRevalidations < kRadioArtistRestoreRevalidations) {
                    prepareRestoredRadioSession(request, requestId, attempt, artistRevalidations + 1);
                    return;
                }
            }
            finishRestoredRadioSession(request, std::move(prepared.result));
        });
}

void AppCore::finishRestoredRadioSession(const RestoredRadioRequest &request, RestoredRadio restored)
{
    // The snapshot may predate the removal of the anchors the session needs.
    const auto sources = radioSources();
    if (restored.session && request.kind == "seeded") {
        for (const std::string &path : restored.seedPaths) {
            if (sources.trackForPath(path).path.empty()) {
                restored.session.reset();
                restored.discardReason = "stale seeded session; an anchor is no longer in the library";
                break;
            }
        }
    } else if (restored.session && request.kind == "artist") {
        bool artistPresent = false;
        if (m_selectedHistory) {
            std::vector<std::string> witnesses = restored.artistWitnessPaths;
            if (!restored.representativePath.empty() && !std::ranges::contains(witnesses, restored.representativePath)) {
                witnesses.insert(witnesses.begin(), restored.representativePath);
            }
            for (const std::string &path : witnesses) {
                if (sources.isByArtist(sources.trackForPath(path), restored.artistName)) {
                    artistPresent = true;
                    break;
                }
            }
        } else {
            artistPresent = !sources.tracksForArtist(restored.artistName).empty();
        }
        if (!artistPresent) {
            restored.session.reset();
            restored.discardReason = "stale artist session; artist is no longer in the library";
        }
    }
    if (!restored.session) {
        if (!restored.discardReason.empty()) {
            muzaiten::native::logInfof("radio-restore: clearing %s", restored.discardReason.c_str());
        }
        clearRadioSessionState();
        return;
    }

    const muzaiten::native::Json &root = request.state;
    namespace nj = muzaiten::native;
    replaceRadioSession(std::make_unique<RadioSession>(std::move(*restored.session)));
    if (!restored.groupPeers.empty()) {
        m_radioGroupPeers = std::make_shared<const RadioSources::GroupPeersMap>(std::move(restored.groupPeers));
    }
    m_radioSessionWeights = request.weights;
    m_radioSessionDecay = request.sessionDecay;
    m_radioSessionKind = request.kind;
    m_radioSessionSeedPaths = restored.seedPaths;
    m_radioSessionSeedPath = restored.seedPath;
    m_radioSessionAnchorMode = request.anchorMode;
    m_radioSessionArtistName = restored.artistName;
    m_radioSessionExploration = request.exploration;
    m_radioAdventurous = false;
    m_radioShuffleSessionActive = false;
    m_radioPickPaths.clear();
    const std::unordered_set<std::string> persistedRadioPickPaths = nj::hasField(root, "radioPickPaths")
        ? stringSetFromJson(nj::getArrayOrEmpty(root, "radioPickPaths"))
        : nj::hasField(root, "pendingPaths")
            ? stringSetFromJson(nj::getArrayOrEmpty(root, "pendingPaths"))
            : stringSetFromJson(nj::getArrayOrEmpty(root, "usedPaths"));
    const std::unordered_set<std::string> anchorPaths(restored.seedPaths.begin(), restored.seedPaths.end());
    for (const Track &track : m_player->queue()) {
        const std::string qPath = track.path;
        if (!anchorPaths.contains(track.path) && persistedRadioPickPaths.contains(qPath)) {
            m_radioPickPaths.insert(qPath);
        }
    }

    installRadioProvider(/*markPicksAsRadio=*/true);
    m_player->setRadioActive(true);
    reconcileRadioPendingState();
}

void AppCore::replaceRadioSession(std::unique_ptr<RadioSession> session)
{
    m_radioSession = std::move(session);
    if (m_radioSession) {
        m_radioSession->setThrottlesGiveWay(true);
    }
    m_radioGroupPeers.reset();
    m_radioProposal.reset();
    ++m_radioSessionRevision;
}

void AppCore::installRadioProvider(bool markPicksAsRadio)
{
    if (m_player == nullptr) {
        return;
    }
    m_radioProposal.reset();
    m_player->setRadioProvider(
        [this, markPicksAsRadio](int count, const std::unordered_set<std::string> &excludePaths) {
            return proposeRadioPicks(count, excludePaths, markPicksAsRadio);
        },
        [this](const Track &pick) { return commitRadioPicks(pick); },
        [this](const Track &pick) { return canCommitRadioPick(pick); });
}

std::vector<Track> AppCore::proposeRadioPicks(int count, const std::unordered_set<std::string> &excludePaths,
                                              bool markPicksAsRadio)
{
    m_radioProposal.reset();
    if (!m_radioSession || (markPicksAsRadio && !automaticAdvanceAllowed())) {
        return {};
    }
    const auto sources = radioSources();
    std::unordered_set<std::string> blockedPaths = m_selectedHistory
        ? std::unordered_set<std::string>{}
        : sources.flaggedPaths(Database::TrackFlag::NeverRadio);
    blockedPaths.insert(excludePaths.begin(), excludePaths.end());
    auto proposed = std::make_unique<RadioSession>(*m_radioSession);
    // The session's candidates predate a song marked while it runs, so the
    // draw leaves blocked songs out instead of spending a pick on them.
    auto picks = proposed->nextTracks(count, blockedPaths, [&sources, &blockedPaths](const std::string &path) {
        return sources.resolvePick(path, blockedPaths);
    });
    if (!picks.empty()) {
        m_radioProposal = RadioProposal{std::move(proposed), picks, m_radioSessionRevision, markPicksAsRadio};
        return picks;
    }
    return {};
}

bool AppCore::canCommitRadioPick(const Track &pick) const
{
    const auto allowed = [&] {
        if (m_database == nullptr) return true;
        const auto sources = radioSources();
        return !sources.trackFlag(pick, Database::TrackFlag::NeverRadio)
            && !sources.isExcluded(pick.artistName, pick.albumTitle);
    };
    return m_radioProposal.has_value() && m_radioSession
        && (!m_radioProposal->markPicksAsRadio || automaticAdvanceAllowed())
        && m_radioProposal->sessionRevision == m_radioSessionRevision
        && std::ranges::any_of(m_radioProposal->picks, [&pick](const Track &track) { return track.path == pick.path; })
        && allowed();
}

bool AppCore::commitRadioPicks(const Track &pick)
{
    // A proposal is stale once the session changed, or once its pick was
    // excluded from radio after it was drawn.
    const bool current = canCommitRadioPick(pick);
    std::optional<RadioProposal> proposal = std::exchange(m_radioProposal, std::nullopt);
    if (!current || !proposal.has_value()) {
        return false;
    }
    *m_radioSession = std::move(*proposal->session);
    ++m_radioSessionRevision;
    recordRadioPicks(proposal->picks);
    if (proposal->markPicksAsRadio) {
        for (const Track &track : proposal->picks) {
            m_radioPickPaths.insert(track.path);
        }
    }
    // After the picks are marked, since the saved document carries the pick
    // set: saving earlier would persist a set one pick behind and a restart
    // would not recognize the newest pick as radio's.
    saveRadioSessionState();
    return true;
}

void AppCore::syncRadioShuffleSession()
{
    if (m_shutdownStarted) return;
    if (m_player == nullptr || m_database == nullptr) {
        return;
    }
    if (m_player->shuffleMode() != ShuffleMode::Radio || m_player->radioActive()) {
        ++m_radioShuffleSyncId;
        m_radioShuffleAwaitingInitialTrack = false;
        if (m_radioShuffleSessionActive) {
            m_radioShuffleSessionActive = false;
            replaceRadioSession({});
            m_radioSessionKind.clear();
            m_radioSessionSeedPaths.clear();
            m_radioSessionSeedPath.clear();
            m_radioSessionAnchorMode = "pinned";
            m_radioSessionArtistName.clear();
            m_player->setRadioProvider({});
        }
        return;
    }

    const std::string currentPath = m_player->currentTrack().path;
    m_radioShuffleAwaitingInitialTrack =
        currentPath.empty() || radioSources().trackForPath(currentPath).path.empty();
    prepareRadioShuffleSession(currentPath, ++m_radioShuffleSyncId, 0);
}

void AppCore::prepareRadioShuffleSession(const std::string &currentPath, std::uint64_t syncId, int attempt)
{
    prepareRadioOnWorker<ShuffleRadioInputs>(
        [currentPath](const RadioSources &sources) { return prepareShuffleRadio(sources, currentPath); },
        [this, currentPath, syncId, attempt](RadioPrepared<ShuffleRadioInputs> prepared) {
            if (syncId != m_radioShuffleSyncId || m_player == nullptr
                || m_player->shuffleMode() != ShuffleMode::Radio || m_player->radioActive()) {
                return;
            }
            if (!prepared.storesOpen) {
                if (m_selectedHistory) {
                    muzaiten::native::logWarnf("radio shuffle: worker stores unavailable (%s); skipping selected shuffle preparation",
                             prepared.error.c_str());
                    finishRadioShuffleSession({});
                    return;
                }
                muzaiten::native::logWarnf("radio shuffle: preparing on the runtime thread; worker stores unavailable: %s",
                         prepared.error.c_str());
                prepared.result = prepareShuffleRadio(radioSources(), currentPath);
            } else if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareRadioShuffleSession(currentPath, syncId, attempt + 1);
                return;
            }
            finishRadioShuffleSession(std::move(prepared.result));
        });
}

void AppCore::finishRadioShuffleSession(ShuffleRadioInputs inputs)
{
    if (inputs.pool.empty()) {
        m_radioShuffleSessionActive = false;
        replaceRadioSession({});
        m_radioSessionKind.clear();
        m_radioSessionSeedPaths.clear();
        m_radioSessionSeedPath.clear();
        m_radioSessionAnchorMode = "pinned";
        m_radioSessionArtistName.clear();
        m_player->setRadioProvider({});
        return;
    }

    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    replaceRadioSession(std::make_unique<RadioSession>(
        std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf), radioExploration(),
        nowEpochSecs(), nullptr, m_radioSessionWeights, std::move(inputs.embeddings),
        m_radioSessionDecay));
    if (!inputs.groupPeers.empty()) {
        m_radioGroupPeers = std::make_shared<const RadioSources::GroupPeersMap>(std::move(inputs.groupPeers));
    }
    m_radioSessionKind = "anchorless";
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = "pinned";
    m_radioSessionArtistName.clear();
    m_radioSessionExploration = radioExploration();
    m_radioShuffleSessionActive = true;
    installRadioProvider(/*markPicksAsRadio=*/false);
    if (!inputs.seed.path.empty()) {
        m_radioSession->notePlayed(inputs.seed);
    }
}

bool AppCore::startRadio(const std::string &seedPath)
{
    return startRadio(std::vector<std::string>{seedPath}, false);
}

bool AppCore::startRadio(const std::vector<std::string> &requestedSeedPaths, bool preserveQueueHistory)
{
    if (m_database == nullptr || m_player == nullptr) {
        return false;
    }

    std::vector<std::string> seedPaths;
    std::vector<Track> seedTracks;
    std::unordered_set<std::string> seenRequestedPaths;
    std::unordered_set<std::string> seenResolvedPaths;
    const auto sources = radioSources();
    for (const std::string &requestedPathQ : requestedSeedPaths) {
        const std::string requestedPath = requestedPathQ;
        if (requestedPath.empty() || seenRequestedPaths.contains(requestedPath)) {
            continue;
        }
        seenRequestedPaths.insert(requestedPath);
        const Track seed = sources.trackForPath(requestedPath);
        if (seed.path.empty() || (m_selectedHistory && seed.missing)) {
            if (m_selectedHistory) continue;
            return false;
        }
        if (seenResolvedPaths.contains(seed.path)) {
            continue;
        }
        seenResolvedPaths.insert(seed.path);
        seedPaths.push_back(seed.path);
        seedTracks.push_back(seed);
    }
    if (seedTracks.empty()) {
        return false;
    }

    m_queueSession->pushQueueSnapshotToBacklog(
        m_queueSession->captureCurrentQueueSnapshot("radio"));
    const std::uint64_t requestId = ++m_radioRequestId;
    ++m_radioQueueRevision;
    cancelRadioStartPreparation();
    replaceRadioSession({});
    m_radioPickPaths.clear();
    m_radioShuffleSessionActive = false;
    m_radioSessionKind = "seeded";
    m_radioSessionSeedPaths = seedPaths;
    m_radioSessionSeedPath = seedPaths.front();
    m_radioSessionAnchorMode = radioAnchorMode();
    m_radioSessionArtistName.clear();
    m_radioBatchSize = std::clamp(
        parseIntOr(m_database->setting("radio.batchSize", std::to_string(kDefaultRadioBatchSize)), kDefaultRadioBatchSize),
        1, 100);
    m_radioRefillThreshold = std::clamp(
        parseIntOr(m_database->setting("radio.refillThreshold",
                                       std::to_string(kDefaultRadioRefillThreshold)), kDefaultRadioRefillThreshold),
        0, 100);

    m_player->setRadioProvider({});
    m_player->setRadioActive(true);
    m_radioTopUpInProgress = false;
    const Track &seed = seedTracks.front();
    const bool seedAlreadyPlaying = m_player->currentTrack().path == seed.path
        && m_playback != nullptr && m_playback->hasSource()
        && m_playback->state() != PlaybackBackend::State::Stopped;
    if (seedAlreadyPlaying) {
        if (!preserveQueueHistory) {
            // Starting radio from the audible track is a queue-mode migration, not
            // a new play. Keep the backend and timeline untouched while replacing
            // the old queue tail with the radio tail that is about to arrive.
            m_player->clearKeepingCurrent();
        }
    } else {
        m_player->clearAll();
        m_player->appendAndPlay(seed);
    }

    setRadioLoading(true);
    prepareSeededRadioStart(seedPaths, requestId, 0);
    return true;
}

void AppCore::startRadioWork(std::function<void()> work, std::function<void()> finished, bool duringShutdown)
{
    if (m_shutdownStarted && !duringShutdown) return;
    const std::uint64_t workerId = ++m_nextRadioWorkerId;
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    m_radioWorkers.emplace(workerId, std::jthread([this, loop, alive, workerId, duringShutdown, work = std::move(work),
                                                      finished = std::move(finished)]() mutable {
        try { work(); }
        catch (...) { /* The preparation result remains unavailable. */ }
        muzaiten::native::postGuarded(*loop, alive, [this, workerId, duringShutdown, finished = std::move(finished)]() mutable {
            if (auto it = m_radioWorkers.find(workerId); it != m_radioWorkers.end()) {
                if (it->second.joinable()) it->second.join();
                m_radioWorkers.erase(it);
            }
            if ((!m_shutdownStarted || duringShutdown) && finished) finished();
            if (m_radioWorkers.empty()) radioWorkersIdle();
        });
    }));
}

template <typename Result, typename Prepare, typename Finish>
void AppCore::prepareRadioOnWorker(Prepare prepare, Finish finish)
{
    auto prepared = std::make_shared<RadioPrepared<Result>>();
    auto paths = radioStorePaths();
    paths.cancelled = [stop = m_radioWorkStop] { return stop->load(std::memory_order_acquire); };
    startRadioWork([paths = std::move(paths), prepared, prepare, workerHook = m_radioPreparationWorkerHook] {
        const RadioWorkerStores stores(paths);
        if (!stores.isOpen()) {
            prepared->error = stores.error();
            return;
        }
        prepared->libraryRevision = stores.libraryRevision();
        const auto sources = stores.sources();
        prepared->result = prepare(sources);
        prepared->storesOpen = sources.isOpen();
        prepared->error = sources.error();
        if (workerHook) workerHook();
    }, [this, prepared, finish] {
        if (m_radioPreparationFinishedHook) m_radioPreparationFinishedHook();
        finish(std::move(*prepared));
    });
}

template <typename Result, typename Prepare, typename Usable, typename Install>
void AppCore::prepareRadioStart(Prepare prepare, Usable usable, Install install, RadioStartHooks hooks)
{
    cancelRadioStartPreparation();
    setRadioStartPreparing(true);
    prepareRadioStartAttempt<Result>(std::move(prepare), std::move(usable), std::move(install), std::move(hooks),
                                     m_radioRequestId, m_radioStartPreparationId, 0);
}

template <typename Result, typename Prepare, typename Usable, typename Install>
void AppCore::prepareRadioStartAttempt(Prepare prepare, Usable usable, Install install, RadioStartHooks hooks,
                                       std::uint64_t requestId, std::uint64_t preparationId, int attempt)
{
    prepareRadioOnWorker<Result>(
        prepare,
        [this, prepare, usable, install, hooks, requestId, preparationId, attempt](RadioPrepared<Result> prepared) {
            const auto report = [&hooks](RadioStartOutcome outcome) {
                if (hooks.finished) {
                    hooks.finished(outcome);
                }
            };
            if (requestId != m_radioRequestId || preparationId != m_radioStartPreparationId) {
                report(RadioStartOutcome::Canceled);
                return;
            }
            if (hooks.stillAccepted && !hooks.stillAccepted()) {
                cancelRadioStartPreparation(preparationId);
                report(RadioStartOutcome::Canceled);
                return;
            }
            if (!prepared.storesOpen) {
                if (m_selectedHistory) {
                    muzaiten::native::logWarnf("radio: worker stores unavailable (%s); failing selected radio start",
                             prepared.error.c_str());
                    setRadioStartPreparing(false);
                    report(RadioStartOutcome::Unavailable);
                    return;
                }
                muzaiten::native::logWarnf("radio: preparing on the runtime thread; worker stores unavailable: %s",
                         prepared.error.c_str());
                prepared.result = prepare(radioSources());
            } else if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareRadioStartAttempt<Result>(prepare, usable, install, hooks, requestId, preparationId,
                                                 attempt + 1);
                return;
            }
            setRadioStartPreparing(false);
            if (!usable(prepared.result)) {
                report(RadioStartOutcome::Unavailable);
                return;
            }
            const muzaiten::native::Json backlogSnapshot = m_queueSession->captureCurrentQueueSnapshot("radio");
            if (m_radioPreparationBeforeCommitHook) {
                m_radioPreparationBeforeCommitHook();
            }
            const bool accepted = hooks.commitAcceptance
                ? hooks.commitAcceptance()
                : (!hooks.stillAccepted || hooks.stillAccepted());
            if (!accepted) {
                cancelRadioStartPreparation(preparationId);
                report(RadioStartOutcome::Canceled);
                return;
            }
            m_queueSession->pushQueueSnapshotToBacklog(backlogSnapshot);
            if (hooks.beforeQueueReplaced) {
                hooks.beforeQueueReplaced();
            }
            install(std::move(prepared.result));
            report(RadioStartOutcome::Started);
        });
}

void AppCore::prepareSeededRadioStart(const std::vector<std::string> &seedPaths, std::uint64_t requestId, int attempt)
{
    prepareRadioOnWorker<SeededRadioInputs>(
        [seedPaths](const RadioSources &sources) { return prepareSeededRadio(sources, seedPaths); },
        [this, seedPaths, requestId, attempt](RadioPrepared<SeededRadioInputs> prepared) {
            if (requestId != m_radioRequestId || m_database == nullptr || m_player == nullptr
                || !m_player->radioActive()) {
                return;
            }
            if (!prepared.storesOpen) {
                if (m_selectedHistory) {
                    muzaiten::native::logWarnf("radio: worker stores unavailable (%s); stopping selected seeded radio start",
                             prepared.error.c_str());
                    stopRadio();
                    return;
                }
                muzaiten::native::logWarnf("radio: preparing on the runtime thread; worker stores unavailable: %s",
                         prepared.error.c_str());
                finishSeededRadioStart(prepareSeededRadio(radioSources(), seedPaths));
                return;
            }
            if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareSeededRadioStart(seedPaths, requestId, attempt + 1);
                return;
            }
            finishSeededRadioStart(std::move(prepared.result));
        });
}

void AppCore::finishSeededRadioStart(SeededRadioInputs inputs)
{
    // The snapshot may predate a seed's removal; the pool needs no such check,
    // since resolveRadioPick drops a candidate that has left the library.
    const auto sources = radioSources();
    const bool seedsLive = std::ranges::all_of(inputs.seedPaths, [&sources](const std::string &path) {
        return !sources.trackForPath(path).path.empty();
    });
    if (inputs.seedsMissing || !seedsLive) {
        stopRadio();
        return;
    }

    // Dedicated exploration knob so radio never touches the shuffle settings.
    // An armed "adventurous" boost wins over the persisted value for this
    // session's start (one-shot: consumed below regardless of which branch fires).
    const int persistedExploration = std::clamp(
        parseIntOr(m_database->setting("radio.exploration", std::to_string(kDefaultRadioExploration)), kDefaultRadioExploration),
        0, 100);
    const int exploration = m_radioAdventurous ? kAdventurousExploration : persistedExploration;
    m_radioAdventurous = false;

    m_radioSessionSeedPaths = inputs.seedPaths;
    m_radioSessionSeedPath = inputs.seedPaths.front();
    m_radioSessionExploration = exploration;
    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    const std::string anchorMode = m_radioSessionAnchorMode == "drift"
        ? "drift"
        : "pinned";
    if (anchorMode == "pinned" && inputs.anchors.size() == 1) {
        replaceRadioSession(m_radioSessionFactory.makeSeeded
            ? m_radioSessionFactory.makeSeeded(
                  std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
                  inputs.anchors.front(), exploration, nowEpochSecs(),
                  m_radioSessionWeights, std::move(inputs.embeddings), m_radioSessionDecay)
            : std::make_unique<RadioSession>(
                  std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
                  inputs.anchors.front(), exploration, nowEpochSecs(), nullptr,
                  m_radioSessionWeights, std::move(inputs.embeddings), m_radioSessionDecay));
    } else {
        const RadioSession::ContextMode contextMode = anchorMode == "drift"
            ? RadioSession::ContextMode::MovingContext
            : RadioSession::ContextMode::PermanentAnchor;
        replaceRadioSession(std::make_unique<RadioSession>(
            std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
            std::move(inputs.anchors), contextMode, exploration, nowEpochSecs(), nullptr,
            m_radioSessionWeights, std::move(inputs.embeddings), m_radioSessionDecay));
    }
    if (!inputs.groupPeers.empty()) {
        m_radioGroupPeers = std::make_shared<const RadioSources::GroupPeersMap>(std::move(inputs.groupPeers));
    }
    // Install the scored provider; it resolves each pick to a full Track by
    // path. Stays installed regardless of batch size: it is the safety net for
    // when the queue runs dry (e.g. the user deleted rows ahead of playback).
    installRadioProvider(/*markPicksAsRadio=*/true);
    const Track current = m_player->currentTrack();
    if (!current.path.empty()) {
        m_radioSession->notePlayed(current);
        ++m_radioSessionRevision;
    }
    // batchSize == 1 reproduces the original just-in-time behaviour exactly: no
    // batch append here, and maybeTopUpRadioQueue() is a no-op in that mode too.
    // The JIT provider above is the only source of
    // picks, generated exactly when decideAutoNext() needs one.
    if (m_radioBatchSize > 1) {
        appendRadioBatch(m_radioBatchSize - 1);
    } else {
        setRadioLoading(false);
    }
    saveRadioSessionState();
}

bool AppCore::startArtistRadio(const std::string &artistName, RadioStartHooks hooks)
{
    if (m_database == nullptr || m_player == nullptr) {
        return false;
    }
    const std::string trimmedArtist = muzaiten::native::trimUnicode(artistName);
    const std::string trimmedArtistStd = trimmedArtist;
    if (trimmedArtistStd.empty() || (!m_selectedHistory && radioSources().tracksForArtist(trimmedArtistStd).empty())) {
        return false;
    }
    prepareRadioStart<ArtistRadioInputs>(
        [trimmedArtistStd](const RadioSources &sources) { return prepareArtistRadio(sources, trimmedArtistStd); },
        [this, trimmedArtistStd](ArtistRadioInputs &inputs) {
            // The representative opens the queue, so it must still be in the
            // library; the pool may keep tracks removed after the snapshot, as
            // resolveRadioPick drops them at pick time.
            const auto sources = radioSources();
            if (!inputs.representative.path.empty()) {
                inputs.representative = sources.trackForPath(inputs.representative.path);
            }
            return !inputs.representative.path.empty()
                && (!m_selectedHistory || sources.isByArtist(inputs.representative, trimmedArtistStd))
                && sources.canOpenArtistRadio(inputs.representative, trimmedArtistStd);
        },
        [this, trimmedArtist](ArtistRadioInputs inputs) { finishArtistRadioStart(trimmedArtist, std::move(inputs)); },
        std::move(hooks));
    return true;
}

void AppCore::finishArtistRadioStart(const std::string &artistName, ArtistRadioInputs inputs)
{
    ++m_radioRequestId;
    ++m_radioQueueRevision;
    setRadioLoading(false);

    const int persistedExploration = std::clamp(
        parseIntOr(m_database->setting("radio.exploration", std::to_string(kDefaultRadioExploration)), kDefaultRadioExploration),
        0, 100);
    const int exploration = m_radioAdventurous ? kAdventurousExploration : persistedExploration;
    m_radioAdventurous = false;

    m_radioBatchSize = std::clamp(
        parseIntOr(m_database->setting("radio.batchSize", std::to_string(kDefaultRadioBatchSize)), kDefaultRadioBatchSize),
        1, 100);
    m_radioPickPaths.clear();
    m_radioPickPaths.insert(inputs.representative.path);
    m_radioShuffleSessionActive = false;
    m_radioSessionKind = "artist";
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = radioAnchorMode();
    m_radioSessionArtistName = artistName;
    m_radioSessionExploration = exploration;

    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    if (m_radioSessionAnchorMode == "drift") {
        replaceRadioSession(std::make_unique<RadioSession>(
            std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
            std::vector<TrackScorer::Candidate>{inputs.seedCandidate}, RadioSession::ContextMode::MovingContext,
            exploration, nowEpochSecs(), nullptr, m_radioSessionWeights,
            std::move(inputs.embeddings), m_radioSessionDecay));
    } else {
        replaceRadioSession(std::make_unique<RadioSession>(
            std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf), inputs.seedCandidate,
            exploration, nowEpochSecs(), nullptr, m_radioSessionWeights,
            std::move(inputs.embeddings), m_radioSessionDecay));
    }
    if (!inputs.groupPeers.empty()) {
        m_radioGroupPeers = std::make_shared<const RadioSources::GroupPeersMap>(std::move(inputs.groupPeers));
    }
    installRadioProvider(/*markPicksAsRadio=*/true);
    m_player->setRadioActive(true);
    m_radioTopUpInProgress = true;
    m_player->clearAll();
    m_player->appendAndPlay(inputs.representative);
    m_radioTopUpInProgress = false;
    if (m_radioBatchSize > 1) {
        appendRadioBatch(m_radioBatchSize - 1);
    }
    saveRadioSessionState();
}

std::string AppCore::activeTasteSeedName() const
{
    return m_radioSession == nullptr ? std::string{} : m_radioSession->tasteProfileName();
}

AppCore::TasteRadioStart AppCore::startTasteRadio(const std::string &name, RadioStartHooks hooks)
{
    std::map<std::string, TasteProfile> profiles;
    std::string error;
    const std::string nameStd = name;
    if (!TasteProfiles::load(&profiles, &error) || !profiles.contains(nameStd) || m_database == nullptr) {
        return TasteRadioStart::Unavailable;
    }
    // Alias canonicalization renormalizes shares, which can lengthen a seed
    // accepted near the bound past it. Say so instead of reporting the seed absent.
    const auto settings = radioSources().genreSettings();
    if (!settings) return TasteRadioStart::Unavailable;
    std::unordered_map<std::string, std::string> aliases(settings->aliases.begin(), settings->aliases.end());
    if (TasteProfiles::exceedsBound(TasteProfiles::withAliases(profiles[nameStd], aliases))) {
        return TasteRadioStart::TooLarge;
    }
    return startPoolRadio("taste", &profiles[nameStd], name, std::move(hooks))
        ? TasteRadioStart::Started : TasteRadioStart::Unavailable;
}

bool AppCore::startMix(const std::string &mode, RadioStartHooks hooks)
{
    if (!RadioMix::modeFromString(mode)) {
        return false;
    }
    return startPoolRadio(mode, nullptr, {}, std::move(hooks));
}

bool AppCore::startPoolRadio(const std::string &mode, const TasteProfile *taste, const std::string &name,
                             RadioStartHooks hooks)
{
    const std::string modeStd = mode;
    const std::optional<RadioMix::Mode> mixMode = RadioMix::modeFromString(modeStd);
    if ((!mixMode && taste == nullptr) || m_database == nullptr || m_player == nullptr) {
        return false;
    }

    PoolRadioRequest request;
    request.mode = modeStd;
    if (taste != nullptr) {
        request.taste = *taste;
    }
    request.tasteName = name;
    request.batchSize = std::clamp(
        parseIntOr(m_database->setting("radio.batchSize", std::to_string(kDefaultRadioBatchSize)), kDefaultRadioBatchSize),
        1, 100);
    const int persistedExploration = std::clamp(
        parseIntOr(m_database->setting("radio.exploration", std::to_string(kDefaultRadioExploration)), kDefaultRadioExploration),
        0, 100);
    request.exploration = m_radioAdventurous ? kAdventurousExploration : persistedExploration;
    request.weights = radioScoringWeights();
    request.sessionDecay = radioSessionDecay();
    request.nowSecs = nowEpochSecs();
    request.sessionFactory = m_radioSessionFactory;

    prepareRadioStart<PoolRadioStart>(
        [request](const RadioSources &sources) { return preparePoolRadio(sources, request); },
        [this](PoolRadioStart &start) {
            // The opening picks go straight to the queue, so each is resolved
            // again against the live library; the pool may keep tracks removed
            // after the snapshot, as resolveRadioPick drops them at pick time.
            if (start.session == nullptr) {
                return false;
            }
            const auto peers = m_selectedHistory && !start.groupPeers.empty()
                ? std::make_shared<const RadioSources::GroupPeersMap>(start.groupPeers)
                : std::shared_ptr<const RadioSources::GroupPeersMap>{};
            const auto sources = m_selectedHistory
                ? RadioSources(m_database.get(), m_features.get(), m_selectedHistory, peers)
                : radioSources();
            std::unordered_set<std::string> blocked = m_selectedHistory
                ? std::unordered_set<std::string>{}
                : sources.flaggedPaths(Database::TrackFlag::NeverRadio);
            std::vector<Track> livePicks;
            for (const Track &pick : start.picks) {
                Track live = m_selectedHistory ? sources.bestCopyForPick(pick, blocked) : resolveRadioPick(pick.path, blocked);
                if (m_selectedHistory && !live.path.empty()) blocked.insert(live.path);
                if (!live.path.empty()) {
                    livePicks.push_back(std::move(live));
                }
            }
            start.picks = std::move(livePicks);
            return !start.picks.empty();
        },
        [this, request](PoolRadioStart start) { finishPoolRadioStart(request, std::move(start)); },
        std::move(hooks));
    return true;
}

void AppCore::finishPoolRadioStart(const PoolRadioRequest &request, PoolRadioStart start)
{
    ++m_radioRequestId;
    ++m_radioQueueRevision;
    setRadioLoading(false);
    m_radioBatchSize = request.batchSize;
    m_radioSessionWeights = request.weights;
    m_radioSessionDecay = request.sessionDecay;
    m_radioAdventurous = false;
    m_radioPickPaths.clear();
    m_radioShuffleSessionActive = false;
    m_radioSessionKind = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(request.mode));
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = "pinned";
    m_radioSessionArtistName.clear();
    m_radioSessionExploration = request.exploration;
    replaceRadioSession(std::make_unique<RadioSession>(std::move(*start.session)));
    if (!start.groupPeers.empty()) {
        m_radioGroupPeers = std::make_shared<const RadioSources::GroupPeersMap>(std::move(start.groupPeers));
    }
    recordRadioPicks(start.picks);
    for (const Track &track : start.picks) {
        if (!track.path.empty()) {
            m_radioPickPaths.insert(track.path);
        }
    }

    installRadioProvider(/*markPicksAsRadio=*/true);
    m_player->setRadioActive(true);
    m_radioTopUpInProgress = true;
    m_player->clearAll();
    if (m_queueSession) m_queueSession->beginGeneratedBatch("radio", true);
    m_player->injectTracks(start.picks);
    m_player->playAt(0, true, false, /*explicitJump=*/true);
    m_radioTopUpInProgress = false;
    saveRadioSessionState();
}

void AppCore::cancelRadioStartPreparation()
{
    ++m_radioStartPreparationId;
    setRadioStartPreparing(false);
}

void AppCore::cancelRadioStartPreparation(std::uint64_t preparationId)
{
    if (preparationId == 0 || preparationId != m_radioStartPreparationId) {
        return;
    }
    cancelRadioStartPreparation();
}

void AppCore::stopRadio()
{
    ++m_radioRequestId;
    ++m_radioQueueRevision;
    cancelRadioStartPreparation();
    m_radioTopUpInProgress = false;
    setRadioLoading(false);
    if (m_player != nullptr) {
        m_player->setRadioActive(false);
        m_player->setRadioProvider({});
    }
    replaceRadioSession({});
    m_radioPickPaths.clear();
    m_radioSessionKind.clear();
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = "pinned";
    m_radioSessionArtistName.clear();
    // "Resets when a session ends" -- see setRadioAdventurous's doc comment.
    m_radioAdventurous = false;
    clearRadioSessionState();
    syncRadioShuffleSession();
}

void AppCore::setRadioLoading(bool loading)
{
    m_radioBatchLoading = loading;
    setRadioStartPreparing(m_radioStartPreparing);
}

void AppCore::setRadioStartPreparing(bool preparing)
{
    m_radioStartPreparing = preparing;
    const bool loading = m_radioBatchLoading || m_radioStartPreparing;
    if (m_radioLoading == loading) {
        return;
    }
    m_radioLoading = loading;
    radioLoadingChanged(loading);
    if (m_player && m_player->radioActive()) dynamicQueueStateChanged();
}

std::string AppCore::radioPickReason(const std::string &path) const
{
    if (!m_radioSession) {
        return {};
    }

    const auto components = m_radioSession->reasonComponentsFor(path);
    if (components.empty()) {
        return {};
    }

    const std::string sentence = ReasonText::sentence(components);
    const std::string breakdown = ReasonText::breakdown(components);
    if (sentence.empty()) {
        return breakdown;
    }
    if (breakdown.empty()) {
        return sentence;
    }
    return sentence + '\n' + breakdown;
}

std::unordered_map<std::string, std::string> AppCore::radioPickReasonsForPaths(const std::unordered_set<std::string> &paths) const
{
    std::unordered_map<std::string, std::string> reasons;
    if (!m_radioSession) return reasons;
    for (const auto &path : paths) {
        const auto reason = radioPickReason(path);
        if (!reason.empty()) reasons.insert_or_assign(path, reason);
    }
    return reasons;
}

bool AppCore::trackFlag(const std::string &trackPath, const std::string &flag) const
{
    if (m_database == nullptr) {
        return false;
    }
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) {
        return false;
    }
    return radioSources().trackFlag(trackPath, *parsed);
}

void AppCore::editGenreSettings(muzaiten::domain::GenreSettingsEdit edit, muzaiten::native::AliveToken requester,
    std::function<void(muzaiten::domain::CoreResult<std::string>)> reply)
{
    using namespace muzaiten::domain;
    if (!m_catalogueOwner || m_shutdownStarted) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "The selected genre settings owner is unavailable"}));
        return;
    }
    auto submitted = m_catalogueOwner->submit(std::move(requester), std::move(edit),
        [reply = std::move(reply)](CoreResult<std::string> res) {
            if (res) reply(*res);
            else reply(std::unexpected(res.error()));
        });
    if (!submitted) reply(std::unexpected(submitted.error()));
}

namespace {

// The edit that prefers one copy of a content group, or none for an empty
// path. Reads the whole library and the analysis store: worker threads only.
muzaiten::domain::CoreResult<muzaiten::domain::EditRadioAnnotations> contentPinEdit(
    const RadioStorePaths &paths, std::int64_t groupId, const std::string &path, std::int64_t at)
{
    using namespace muzaiten::domain;
    const RadioWorkerStores stores(paths);
    if (!stores.isOpen()) return std::unexpected(CoreError{CoreErrorCode::Unopened, stores.error()});
    const auto sources = stores.sources();
    FeatureStore features(paths.features);
    if (!features.isOpen()) {
        return std::unexpected(CoreError{CoreErrorCode::Unopened, "Analysis features are unavailable"});
    }
    const auto corePath = paths.selected->corePath();
    const auto core = CoreStore::open(corePath);
    if (!core) return std::unexpected(core.error());
    const auto files = SelectedRadioLibrary::read(*core, *sources.library(), &corePath);
    if (!files) return std::unexpected(files.error());
    const auto analysis = SelectedRadioLibrary::analysis(features, *files);
    if (!analysis || !analysis->isOpen()) {
        return std::unexpected(CoreError{CoreErrorCode::Storage, "Selected analysis view is unavailable"});
    }
    EditRadioAnnotations edit{RadioAnnotation::ContentPin, at, {}};
    std::unordered_set<std::string> seenFiles;
    bool matched = path.empty();
    for (const auto &member : analysis->pathsInGroup(groupId)) {
        const auto file = files->find(member);
        if (file == files->end() || !file->second.track.localFile) continue;
        const std::string &fileId = file->second.track.localFile->id;
        if (fileId.empty() || seenFiles.contains(fileId)) continue;
        seenFiles.insert(fileId);
        const bool chosen = member == path;
        matched |= chosen;
        edit.values.emplace_back(fileId, chosen);
    }
    if (!matched) {
        return std::unexpected(CoreError{CoreErrorCode::Rejected, "The selected copy is not a current Core file in this content group"});
    }
    return edit;
}

} // namespace

void AppCore::editContentGroupPin(std::int64_t groupId, const std::string &path, muzaiten::native::AliveToken requester,
    std::function<void(muzaiten::domain::CoreResult<void>)> reply)
{
    using namespace muzaiten::domain;
    if (!m_selectedHistory || !m_catalogueOwner || m_shutdownStarted || !m_database) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "The selected Core library owner is unavailable"}));
        return;
    }
    if (groupId < 0) {
        reply(std::unexpected(CoreError{CoreErrorCode::Rejected, "Content group id must be non-negative"}));
        return;
    }
    m_contentPinEdits.push_back({groupId, path, std::move(requester), std::move(reply)});
    startNextContentPinEdit();
}

void AppCore::startNextContentPinEdit()
{
    using namespace muzaiten::domain;
    // Accepted choices are still saved during a shutdown, which waits for this reader.
    if (m_contentPinEdits.empty() || m_contentPinReading) return;
    m_contentPinReading = true;
    const auto &next = m_contentPinEdits.front();
    auto prepared = std::make_shared<std::optional<CoreResult<EditRadioAnnotations>>>();
    startRadioWork([paths = radioStorePaths(), prepared, groupId = next.groupId, path = next.path, at = nowEpochMs()] {
        *prepared = contentPinEdit(paths, groupId, path, at);
    }, [this, prepared] {
        const auto finished = std::move(m_contentPinEdits.front());
        m_contentPinEdits.pop_front();
        // The owner commits in submission order, so the next edit can be read
        // as soon as this one is on its way.
        const auto advance = muzaiten::native::makeScopeGuard([this] {
            m_contentPinReading = false;
            startNextContentPinEdit();
        });
        const auto answer = [&finished](CoreResult<void> result) {
            if (finished.requester.alive() && finished.reply) finished.reply(std::move(result));
        };
        if (!prepared->has_value()) {
            return answer(std::unexpected(CoreError{CoreErrorCode::Storage, "The copies could not be read"}));
        }
        auto &edit = **prepared;
        if (!edit) return answer(std::unexpected(edit.error()));
        if (edit->values.empty()) return answer({});
        const auto submitted = m_catalogueOwner->submit(finished.requester,
            muzaiten::domain::CoreCommand{muzaiten::native::randomUuidV4(), std::move(*edit), {}},
            [reply = finished.reply](CoreResult<CoreCommandOutcome> saved) {
                if (!reply) return;
                if (!saved) reply(std::unexpected(saved.error()));
                else reply({});
            });
        if (!submitted) answer(std::unexpected(submitted.error()));
    }, /*duringShutdown=*/true);
}

std::optional<muzaiten::domain::CorePath> AppCore::selectedCorePath() const
{
    if (!m_selectedHistory) return std::nullopt;
    return m_selectedHistory->corePath();
}

std::string AppCore::resolveExtensionFlagRecording(const muzaiten::domain::CoreStore &core,
                                                   const ServiceRoutingTable &routing,
                                                   const TrackFlagEdit &edit) const
{
    if (!routing.observationOwnersReady()) return {};
    const auto heldInCore = [&](const std::string &id) -> std::string {
        if (id.empty()) return {};
        if (const auto found = core.find(id); found && *found) return id;
        return {};
    };
    const auto resolveTrack = [&](const Track &candidate) -> std::string {
        if (candidate.localCatalogue) {
            if (auto id = heldInCore(candidate.localCatalogue->recording); !id.empty()) return id;
            if (auto id = heldInCore(candidate.localCatalogue->observedRecording); !id.empty()) return id;
        }
        const auto match = resolveExtensionObservation(core, routing, candidate);
        return match.found() ? match.recordingId : std::string{};
    };

    if (auto id = heldInCore(edit.recordingId); !id.empty()) return id;

    const std::string editListingStd = edit.extensionListingId;
    const std::string editOccStd = edit.queueOccurrenceId;
    const std::string editPathStd = edit.path;
    const bool hasExplicitOwner = edit.ownerKey.has_value()
        || !editListingStd.empty()
        || !editOccStd.empty();

    if (hasExplicitOwner) {
        if (m_player) {
            const auto checkCandidate = [&](const Track &candidate) -> std::string {
                if (!candidate.hasServiceSource()) return {};
                if (!editOccStd.empty()) {
                    if (candidate.queueOccurrenceId != editOccStd) return {};
                    if (edit.ownerKey && edit.ownerKey->valid()) {
                        const auto candOwner = extensionTrackOwnerKey(candidate, &routing);
                        if (candOwner && *candOwner != *edit.ownerKey) return {};
                    }
                    return resolveTrack(candidate);
                }
                if (edit.ownerKey && edit.ownerKey->valid()) {
                    const auto candOwner = extensionTrackOwnerKey(candidate, &routing);
                    if (!candOwner || *candOwner != *edit.ownerKey) return {};
                    if (!editListingStd.empty() && !candidate.extensionListingId.empty()
                        && candidate.extensionListingId != editListingStd) {
                        return {};
                    }
                    return resolveTrack(candidate);
                }
                if (!editListingStd.empty() && candidate.extensionListingId == editListingStd) {
                    return resolveTrack(candidate);
                }
                return {};
            };
            if (auto id = checkCandidate(m_player->currentTrack()); !id.empty()) return id;
            for (const Track &queued : m_player->queue()) {
                if (auto id = checkCandidate(queued); !id.empty()) return id;
            }
        }
        Track probe;
        probe.path = (edit.ownerKey && !edit.ownerKey->uri.empty()) ? edit.ownerKey->uri : editPathStd;
        probe.extensionListingId = editListingStd;
        if (edit.ownerKey && edit.ownerKey->valid()) {
            const auto ref = MediaRef::fromUri(edit.ownerKey->uri);
            const std::string key = ref ? ref->item : std::string{};
            const std::string primarySvc = routing.primaryService(edit.ownerKey->extension);
            const std::string service = !primarySvc.empty() ? primarySvc : edit.ownerKey->extension;
            if (edit.ownerKey->isPublic()) {
                probe.extensionListing = TrackListingIdentity{
                    .service = service,
                    .key = key,
                    .ownerExtension = {},
                    .ownerAccount = {},
                    .instance = {},
                    .accountScoped = false,
                };
            } else if (edit.ownerKey->account == ExtensionCatalogue::extensionOwnerAccountToken
                       || edit.ownerKey->account == "media") {
                probe.extensionListing = TrackListingIdentity{
                    .service = service,
                    .key = key,
                    .ownerExtension = edit.ownerKey->extension,
                    .ownerAccount = edit.ownerKey->account,
                    .instance = {},
                    .accountScoped = true,
                };
            } else {
                probe.extensionConnectionId = edit.ownerKey->account;
            }
        }
        const auto match = resolveExtensionObservation(core, routing, probe);
        return match.found() ? match.recordingId : std::string{};
    }

    const auto ref = MediaRef::fromUri(editPathStd);
    if (!ref) return {};
    if (m_player) {
        std::optional<ExtensionTrackOwnerKey> uniqueOwner;
        std::string uniqueRec;
        bool sawMatch = false;
        bool ambiguous = false;
        const auto inspectLive = [&](const Track &candidate) {
            if (ambiguous || !candidate.hasServiceSource()) return;
            bool pathMatches = candidate.path == editPathStd;
            if (!pathMatches) {
                const auto route = routing.routeTrack(candidate, ServiceRoutingTable::TrackUse::ExtensionAction);
                pathMatches = route.status == ServiceRouteResult::Status::Routed && route.uri == editPathStd;
            }
            if (!pathMatches) return;
            const auto owner = extensionTrackOwnerKey(candidate, &routing);
            const std::string rec = resolveTrack(candidate);
            if (!sawMatch) {
                sawMatch = true;
                uniqueOwner = owner;
                uniqueRec = rec;
            } else {
                if (owner != uniqueOwner || (!rec.empty() && !uniqueRec.empty() && rec != uniqueRec)) {
                    ambiguous = true;
                } else if (uniqueRec.empty() && !rec.empty()) {
                    uniqueRec = rec;
                }
            }
        };
        inspectLive(m_player->currentTrack());
        for (const Track &queued : m_player->queue()) {
            inspectLive(queued);
        }
        if (ambiguous) return {};
        if (!uniqueRec.empty()) return uniqueRec;
    }
    const auto match = resolveExtensionObservation(core, routing, *ref);
    return match.found() ? match.recordingId : std::string{};
}

bool AppCore::setTrackFlagForSong(const Track &track, const std::string &flag, bool on, std::vector<std::string> *changedPaths)
{
    if (!track.hasServiceSource()) {
        return setTrackFlagForSong(track.path, flag, on, changedPaths);
    }
    if (m_database == nullptr) return false;
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) return false;
    if (!m_selectedHistory || !m_catalogueOwner || m_shutdownStarted) return false;

    using namespace muzaiten::domain;
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return false;
    const auto routing = serviceRouting();
    TrackFlagEdit flagEdit;
    flagEdit.path = track.path;
    flagEdit.on = on;
    flagEdit.ownerKey = extensionTrackOwnerKey(track, routing.get());
    if (track.localCatalogue) {
        flagEdit.recordingId = !track.localCatalogue->recording.empty()
            ? track.localCatalogue->recording
            : track.localCatalogue->observedRecording;
    }
    flagEdit.extensionListingId = track.extensionListingId;
    flagEdit.queueOccurrenceId = track.queueOccurrenceId;
    std::string recordingId = resolveExtensionFlagRecording(*core, *routing, flagEdit);
    if (recordingId.empty()) return false;

    const auto key = *parsed == Database::TrackFlag::NeverRadio ? RadioAnnotation::NeverRadio : RadioAnnotation::NoLearn;
    EditRadioAnnotations edit{key, nowEpochMs(), {}};
    edit.values.emplace_back(std::move(recordingId), on);

    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    struct WaitState {
        bool committed = false;
        bool finished = false;
    };
    auto waitState = std::make_shared<WaitState>();
    const auto command = CoreCommand{muzaiten::native::randomUuidV4(), std::move(edit), {}};
    const auto sent = m_catalogueOwner->submit(m_alive.token(), command, [waitState](CoreResult<CoreCommandOutcome> outcome) {
        waitState->committed = outcome.has_value();
        waitState->finished = true;
    });
    if (sent) {
        while (!waitState->finished && !loop.quitRequested()) {
            loop.runOnce(50);
        }
    }
    if (waitState->committed && changedPaths) *changedPaths = std::vector<std::string>{track.path};
    return waitState->committed;
}

bool AppCore::setTrackFlagForSong(const std::string &trackPath, const std::string &flag, bool on, std::vector<std::string> *changedPaths)
{
    if (m_database == nullptr) {
        return false;
    }
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) {
        return false;
    }

    const std::vector<std::string> paths = pathsForSongKeyOfTrack(trackPath);
    if (paths.empty() && !isExtensionMedia(trackPath)) {
        return false;
    }
    if (m_selectedHistory) {
        using namespace muzaiten::domain;
        if (!m_catalogueOwner || m_shutdownStarted) return false;
        const auto key = *parsed == Database::TrackFlag::NeverRadio ? RadioAnnotation::NeverRadio : RadioAnnotation::NoLearn;
        EditRadioAnnotations edit{key, nowEpochMs(), {}};
        if (paths.empty()) {
            const auto core = CoreStore::open(m_selectedHistory->corePath());
            if (!core) return false;
            const auto routing = serviceRouting();
            TrackFlagEdit flagEdit;
            flagEdit.path = trackPath;
            flagEdit.on = on;
            std::string recordingId = resolveExtensionFlagRecording(*core, *routing, flagEdit);
            if (recordingId.empty()) return false;
            edit.values.emplace_back(std::move(recordingId), on);
        } else {
            const auto sources = radioSources();
            std::unordered_set<std::string> subjects;
            for (const auto &path : paths) {
                const auto track = sources.trackForPath(path);
                if (!track.localCatalogue) return false;
                const auto &recording = track.localCatalogue->observedRecording;
                if (!subjects.contains(recording)) {
                    subjects.insert(recording);
                    edit.values.emplace_back(recording, on);
                }
            }
        }
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        struct WaitState {
            bool committed = false;
            bool finished = false;
        };
        auto waitState = std::make_shared<WaitState>();
        const auto command = CoreCommand{muzaiten::native::randomUuidV4(), std::move(edit), {}};
        const auto sent = m_catalogueOwner->submit(m_alive.token(), command, [waitState](CoreResult<CoreCommandOutcome> outcome) {
            waitState->committed = outcome.has_value();
            waitState->finished = true;
        });
        if (sent) {
            while (!waitState->finished && !loop.quitRequested()) {
                loop.runOnce(50);
            }
        }
        if (waitState->committed && changedPaths) *changedPaths = paths.empty() ? std::vector<std::string>{trackPath} : paths;
        return waitState->committed;
    }
    for (const std::string &path : paths) {
        if (!m_database->setTrackFlag(path, parsed.value(), on)) {
            return false;
        }
    }
    if (changedPaths) *changedPaths = paths;
    return true;
}

void AppCore::setTrackFlagForSongAsync(const std::string &trackPath, const std::string &flag, bool on,
                                       std::function<void(bool, std::vector<std::string>)> reply)
{
    setTrackFlagsForSongsAsync(flag, {{trackPath, on}},
        [reply = std::move(reply)](std::vector<TrackFlagEditResult> results) {
            if (!reply) return;
            if (!results.empty() && results.front().ok) reply(true, results.front().changedPaths);
            else reply(false, {});
        });
}

void AppCore::setTrackFlagsForSongsAsync(const std::string &flag, const std::vector<TrackFlagEdit> &edits,
                                         std::function<void(std::vector<TrackFlagEditResult>)> reply)
{
    const auto failAll = [&] {
        if (!reply) return;
        std::vector<TrackFlagEditResult> results;
        results.reserve(edits.size());
        for (const auto &edit : edits) results.push_back({edit.path, false, {}});
        reply(std::move(results));
    };
    if (edits.empty()) {
        if (reply) reply({});
        return;
    }
    if (m_database == nullptr || m_shutdownStarted) {
        failAll();
        return;
    }
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) {
        failAll();
        return;
    }
    if (!m_selectedHistory) {
        std::vector<TrackFlagEditResult> results;
        results.reserve(edits.size());
        for (const auto &edit : edits) {
            const std::vector<std::string> paths = pathsForSongKeyOfTrack(edit.path);
            bool ok = !paths.empty();
            for (const std::string &path : paths) {
                if (!m_database->setTrackFlag(path, parsed.value(), edit.on)) {
                    ok = false;
                    break;
                }
            }
            results.push_back({edit.path, ok, ok ? paths : std::vector<std::string>{}});
        }
        if (reply) reply(std::move(results));
        return;
    }
    if (!m_catalogueOwner) {
        failAll();
        return;
    }
    m_queuedFlagBatches.push_back({flag, edits, std::move(reply)});
    pumpFlagBatches();
}

struct AppCore::FlagBatchRun {
    std::string flag;
    muzaiten::domain::RadioAnnotation key;
    std::vector<std::pair<std::string, bool>> values;
    std::size_t offset = 0;
    int busyRetries = 0;
    std::vector<TrackFlagEditResult> results;
    std::vector<std::ptrdiff_t> validIndices;
    std::vector<std::vector<std::string>> validChangedPaths;
    std::function<void(std::vector<TrackFlagEditResult>)> reply;
};

void AppCore::pumpFlagBatches()
{
    using namespace muzaiten::domain;
    for (;;) {
        auto nextIt = std::find_if(m_queuedFlagBatches.begin(), m_queuedFlagBatches.end(),
            [this](const QueuedFlagBatch &queued) { return !m_inFlightFlagKinds.contains(queued.flag); });
        if (nextIt == m_queuedFlagBatches.end()) break;

        QueuedFlagBatch batch = std::move(*nextIt);
        m_queuedFlagBatches.erase(nextIt);

        std::vector<TrackFlagEditResult> results;
        results.reserve(batch.edits.size());
        for (const auto &edit : batch.edits) results.push_back({edit.path, false, {}});

        if (!m_catalogueOwner || !m_database || !trackFlagFromName(batch.flag).has_value()) {
            if (batch.reply) batch.reply(std::move(results));
            continue;
        }
        m_inFlightFlagKinds.insert(batch.flag);
        ++m_activeFlagSubmits;
        readFlagBatch(std::move(batch));
    }

    if (m_activeFlagSubmits == 0 && m_queuedFlagBatches.empty() && m_flagWritesDrained) {
        auto done = std::exchange(m_flagWritesDrained, {});
        done();
    }
}

void AppCore::readFlagBatch(QueuedFlagBatch batch)
{
    // Every copy of a song shares its flags. Finding the copies reads the whole
    // library, so it happens once per batch and on a worker. Shutdown waits for
    // the edit like for any other, so this is no startRadioWork.
    const bool local = std::ranges::any_of(batch.edits, [](const TrackFlagEdit &edit) {
        return !isExtensionMedia(edit.path);
    });
    auto copies = std::make_shared<std::vector<FlagCopies>>(batch.edits.size());
    if (!local) {
        submitFlagBatch(std::move(batch), *copies);
        return;
    }
    const std::uint64_t readerId = ++m_nextFlagReaderId;
    std::vector<std::string> wanted;
    wanted.reserve(batch.edits.size());
    for (const auto &edit : batch.edits) wanted.push_back(edit.path);
    m_flagReaders.emplace(readerId, std::jthread([this, readerId, copies, wanted = std::move(wanted), paths = radioStorePaths(),
                                                  loop = m_loop, alive = m_alive.token(), batch = std::move(batch)]() mutable {
        try {
            const RadioWorkerStores stores(paths);
            if (stores.isOpen()) {
                const auto sources = stores.sources();
                const auto keys = sources.resolvedSongKeys();
                std::unordered_map<std::string, std::vector<std::string>> pathsByKey;
                for (const auto &path : wanted) {
                    if (const auto key = keys.find(path); key != keys.end()) pathsByKey.try_emplace(key->second);
                }
                for (const auto &[path, key] : keys) {
                    if (const auto song = pathsByKey.find(key); song != pathsByKey.end()) song->second.push_back(path);
                }
                for (auto &[_, songPaths] : pathsByKey) std::ranges::sort(songPaths);
                for (std::size_t i = 0; i < wanted.size(); ++i) {
                    const auto key = keys.find(wanted[i]);
                    if (key == keys.end()) continue;
                    // A file can be replaced before the edit is saved, so its
                    // recording comes from the same read as the list of copies.
                    FlagCopies song{pathsByKey.at(key->second), {}};
                    for (const auto &path : song.paths) {
                        const auto track = sources.trackForPath(path);
                        if (!track.localCatalogue || track.localCatalogue->observedRecording.empty()) {
                            song.recordings.clear();
                            break;
                        }
                        song.recordings.push_back(track.localCatalogue->observedRecording);
                    }
                    (*copies)[i] = std::move(song);
                }
            }
        } catch (...) { /* The edits without copies are reported as failed. */ }
        muzaiten::native::postGuarded(*loop, alive, [this, readerId, copies, batch = std::move(batch)]() mutable {
            m_flagReaders.erase(readerId);
            submitFlagBatch(std::move(batch), *copies);
        });
    }));
}

void AppCore::submitFlagBatch(QueuedFlagBatch batch, const std::vector<FlagCopies> &copies)
{
    using namespace muzaiten::domain;
    auto run = std::make_shared<FlagBatchRun>();
    run->flag = batch.flag;
    run->key = trackFlagFromName(batch.flag) == Database::TrackFlag::NeverRadio
        ? RadioAnnotation::NeverRadio : RadioAnnotation::NoLearn;
    run->reply = std::move(batch.reply);
    run->results.reserve(batch.edits.size());
    for (const auto &edit : batch.edits) run->results.push_back({edit.path, false, {}});

    auto &values = run->values;
    std::unordered_map<std::string, std::size_t> subjectIndex;
    run->validIndices.reserve(batch.edits.size());
    run->validChangedPaths.reserve(batch.edits.size());

    for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(batch.edits.size()); ++i) {
        const auto &edit = batch.edits.at(i);
        const auto &[paths, recordings] = copies.at(i);
        if (paths.empty()) {
            const bool isServiceEdit = isExtensionMedia(edit.path)
                || edit.ownerKey.has_value()
                || !edit.extensionListingId.empty()
                || !edit.recordingId.empty();
            if (isServiceEdit && m_selectedHistory) {
                if (const auto core = CoreStore::open(m_selectedHistory->corePath())) {
                    const auto routing = serviceRouting();
                    std::string recordingId = resolveExtensionFlagRecording(*core, *routing, edit);
                    if (!recordingId.empty()) {
                        const std::string recId = recordingId;
                        const auto existing = subjectIndex.find(recId);
                        if (existing != subjectIndex.cend()) {
                            values[existing->second].second = edit.on;
                        } else {
                            subjectIndex.insert_or_assign(recId, values.size());
                            values.emplace_back(std::move(recordingId), edit.on);
                        }
                        run->validIndices.push_back(i);
                        run->validChangedPaths.push_back({edit.path});
                    }
                }
            }
            continue;
        }
        if (recordings.empty()) continue;
        for (const auto &recording : recordings) {
            const std::string recQ = recording;
            const auto existing = subjectIndex.find(recQ);
            if (existing != subjectIndex.cend()) {
                values[existing->second].second = edit.on;
            } else {
                subjectIndex.insert_or_assign(recQ, values.size());
                values.emplace_back(recording, edit.on);
            }
        }
        run->validIndices.push_back(i);
        run->validChangedPaths.push_back(paths);
    }

    if (values.empty()) finishFlagBatchRun(run, false);
    else submitFlagBatchChunk(std::move(run));
}

void AppCore::finishFlagBatchRun(const std::shared_ptr<FlagBatchRun> &run, bool ok)
{
    if (ok) {
        for (std::ptrdiff_t idx = 0; idx < static_cast<std::ptrdiff_t>(run->validIndices.size()); ++idx) {
            auto &res = run->results[run->validIndices.at(idx)];
            res.ok = true;
            res.changedPaths = run->validChangedPaths.at(idx);
        }
    }
    auto reply = std::move(run->reply);
    auto results = std::move(run->results);
    if (reply) reply(std::move(results));
    m_inFlightFlagKinds.erase(run->flag);
    assert(m_activeFlagSubmits > 0);
    --m_activeFlagSubmits;
    pumpFlagBatches();
}

void AppCore::submitFlagBatchChunk(std::shared_ptr<FlagBatchRun> run)
{
    using namespace muzaiten::domain;
    if (!m_catalogueOwner) {
        finishFlagBatchRun(run, false);
        return;
    }
    const std::size_t chunkEnd = std::min(run->values.size(), run->offset + CatalogueBatch::maxRecords);
    EditRadioAnnotations edit{run->key, nowEpochMs(), {}};
    edit.values.assign(run->values.begin() + static_cast<std::ptrdiff_t>(run->offset),
                       run->values.begin() + static_cast<std::ptrdiff_t>(chunkEnd));
    const auto command = CoreCommand{muzaiten::native::randomUuidV4(), std::move(edit), {}};
    const auto sent = m_catalogueOwner->submit(m_alive.token(), command,
        [this, run, chunkEnd](CoreResult<CoreCommandOutcome> outcome) {
            if (!outcome.has_value()) {
                finishFlagBatchRun(run, false);
                return;
            }
            run->offset = chunkEnd;
            if (run->offset < run->values.size()) {
                submitFlagBatchChunk(std::move(run));
            } else {
                finishFlagBatchRun(run, true);
            }
        });
    if (!sent) {
        if (sent.error().code == CoreErrorCode::Busy && run->busyRetries < 40) {
            ++run->busyRetries;
            m_loop->scheduleAfter(std::chrono::milliseconds(10), [this, alive = m_alive.token(), run = std::move(run)]() mutable {
                if (!alive) return;
                submitFlagBatchChunk(std::move(run));
            });
            return;
        }
        finishFlagBatchRun(run, false);
    }
}

int AppCore::forgetTrackBehaviorForSong(const std::string &trackPath, bool includeImportedListens)
{
    const std::vector<std::string> paths = pathsForSongKeyOfTrack(trackPath);
    if (paths.empty()) return 0;
    const auto stdPaths = paths;
    if (m_selectedHistory) {
        const auto track = radioSources().trackForPath(trackPath);
        const std::int64_t occurredAt = nowEpochSecs();
        muzaiten::native::Json body{
            {"occurred_at", occurredAt},
            {"paths", stdPaths},
            {"include_imported", includeImportedListens},
        };
        std::vector<std::string> recsUtf8;
        if (track.localCatalogue) {
            const auto &identity = *track.localCatalogue;
            body["recording"] = identity.recording;
            if (!identity.canonicalRecording.empty()) recsUtf8.push_back(identity.canonicalRecording);
            if (!identity.recording.empty()) recsUtf8.push_back(identity.recording);
            if (identity.observedRecording != identity.recording) {
                body["observed_recording"] = identity.observedRecording;
                if (!identity.observedRecording.empty()) recsUtf8.push_back(identity.observedRecording);
            }
        }
        if (!recordSelectedHistoryEvent("org.muzaiten.forget-behavior/1", body)) return 0;
        const std::string projPath = muzaiten::projections::historyAffinityProjectionPath(*m_selectedHistory);
        if (const auto delta = muzaiten::projections::HistoryAffinityRegistry::deltaFor(projPath)) {
            delta->recordForget(stdPaths, recsUtf8, occurredAt, includeImportedListens);
        }
        return static_cast<int>(paths.size());
    }
    return m_listenHistory ? m_listenHistory->forgetTrackBehavior(stdPaths, includeImportedListens) : 0;
}

int AppCore::radioExploration() const
{
    return m_database
        ? std::clamp(
              parseIntOr(m_database->setting("radio.exploration", std::to_string(kDefaultRadioExploration)), kDefaultRadioExploration), 0, 100)
        : kDefaultRadioExploration;
}

void AppCore::setRadioExploration(int value0To100, bool persist)
{
    const int clamped = std::clamp(value0To100, 0, 100);
    if (m_radioSession) {
        m_radioSession->setExploration(clamped);
        m_radioSessionExploration = clamped;
        ++m_radioSessionRevision;
        saveRadioSessionState();
    }
    if (persist && m_database != nullptr) {
        m_database->setSetting("radio.exploration", std::to_string(clamped));
    }
}

int AppCore::radioBatchSize() const
{
    return m_radioBatchSize;
}

void AppCore::setRadioBatchSize(int value1To100)
{
    m_radioBatchSize = std::clamp(value1To100, 1, 100);
    if (m_database != nullptr) {
        m_database->setSetting("radio.batchSize", std::to_string(m_radioBatchSize));
    }
}

int AppCore::radioRefillThreshold() const
{
    return m_radioRefillThreshold;
}

void AppCore::setRadioRefillThreshold(int value0To100)
{
    m_radioRefillThreshold = std::clamp(value0To100, 0, 100);
    if (m_database != nullptr) {
        m_database->setSetting("radio.refillThreshold", std::to_string(m_radioRefillThreshold));
    }
    maybeTopUpRadioQueue();
}

std::string AppCore::radioAnchorMode() const
{
    if (m_database != nullptr
        && m_database->setting("radio.anchorMode") == "drift") {
        return "drift";
    }
    return "pinned";
}

void AppCore::setRadioAnchorMode(const std::string &mode)
{
    if (m_database == nullptr) {
        return;
    }
    m_database->setSetting("radio.anchorMode",
                           mode == "drift" ? "drift" : "pinned");
}

bool AppCore::radioAdventurous() const
{
    return m_radioAdventurous;
}

void AppCore::setRadioAdventurous(bool on)
{
    m_radioAdventurous = on;
    if (m_radioSession) {
        // Live session: reflect the toggle immediately. Turning it off falls
        // back to the persisted setting, not whatever the session started at.
        m_radioSessionExploration = on ? kAdventurousExploration : radioExploration();
        m_radioSession->setExploration(m_radioSessionExploration);
        ++m_radioSessionRevision;
        saveRadioSessionState();
    }
    // No session yet: just arms the next startRadio (consumed + reset there).
}

void AppCore::appendRadioBatch(int count, bool automatic)
{
    if (m_shutdownStarted) return;
    if (!m_radioSession || m_player == nullptr || count <= 0 || m_radioTopUpInProgress) {
        return;
    }
    std::unordered_set<std::string> exclude;
    const auto &queue = m_player->queue();
    exclude.reserve(queue.size());
    for (const Track &track : queue) {
        exclude.insert(track.path);
    }
    if (!m_selectedHistory) {
        // The session's candidates predate a song marked while it runs.
        exclude.merge(radioSources().flaggedPaths(Database::TrackFlag::NeverRadio));
    }
    const std::uint64_t requestId = m_radioRequestId;
    const std::uint64_t sessionRevision = m_radioSessionRevision;
    const std::uint64_t queueRevision = m_radioQueueRevision;
    auto session = std::make_shared<RadioSession>(*m_radioSession);
    auto candidatePicks = std::make_shared<std::vector<Track>>();
    m_radioTopUpInProgress = true;
    setRadioLoading(true);
    startRadioWork([session, candidatePicks, count, exclude] {
        *candidatePicks = session->nextTracks(count, exclude, [](const std::string &path) {
            Track placeholder;
            placeholder.path = path;
            return placeholder;
        });
    }, [this, session, candidatePicks, exclude, requestId, sessionRevision, queueRevision,
        automatic, intent = m_playbackIntent] {
        // A newer radio start owns both the loading indicator and the shared
        // in-progress flag. Its batch may already be running, so an older
        // worker's completion must not clear either one.
        if (requestId != m_radioRequestId) {
            return;
        }
        m_radioTopUpInProgress = false;
        if (automatic && (intent != m_playbackIntent || !automaticAdvanceAllowed())) {
            setRadioLoading(false);
            return;
        }
        if (sessionRevision != m_radioSessionRevision || queueRevision != m_radioQueueRevision
            || m_player == nullptr || !m_player->radioActive() || !m_radioSession) {
            if (m_player != nullptr && m_player->radioActive() && m_radioSession) {
                maybeTopUpRadioQueue();
                if (!m_radioTopUpInProgress) {
                    setRadioLoading(false);
                }
            } else {
                setRadioLoading(false);
            }
            return;
        }

        const auto sources = radioSources();
        auto blockedPaths = m_selectedHistory
            ? std::unordered_set<std::string>{}
            : sources.flaggedPaths(Database::TrackFlag::NeverRadio);
        blockedPaths.insert(exclude.begin(), exclude.end());
        std::vector<std::string> orderedPendingPaths;
        const auto &liveQueue = m_player->queue();
        const int firstPendingRow = std::max(0, m_player->queueIndex() + 1);
        for (int row = firstPendingRow; row < static_cast<int>(liveQueue.size()); ++row) {
            const std::string &path = liveQueue[static_cast<std::size_t>(row)].path;
            if (m_radioPickPaths.contains(path)) {
                orderedPendingPaths.push_back(path);
            }
        }
        std::vector<Track> picks;
        picks.reserve(candidatePicks->size());
        for (const Track &candidate : *candidatePicks) {
            const Track resolved = m_selectedHistory ? sources.bestCopyForPick(candidate, blockedPaths)
                                                      : resolveRadioPick(candidate.path, blockedPaths);
            if (resolved.path.empty()) {
                continue;
            }
            session->aliasResolvedPath(candidate.path, resolved.path);
            blockedPaths.insert(resolved.path);
            picks.push_back(resolved);
            orderedPendingPaths.push_back(resolved.path);
        }
        session->retainPendingPaths(orderedPendingPaths);

        m_radioSession = std::make_unique<RadioSession>(*session);
        ++m_radioSessionRevision;
        recordRadioPicks(picks);
        for (const Track &track : picks) {
            m_radioPickPaths.insert(track.path);
        }
        if (!picks.empty()) {
            // Radio picks are queue-only: PlayerCore::injectTracks reuses the
            // single-JIT injection signal without mirroring into a playlist.
            if (m_queueSession) m_queueSession->beginGeneratedBatch("radio", false);
            m_player->injectTracks(picks);
        }
        saveRadioSessionState();
        setRadioLoading(false);
    });
}

void AppCore::maybeTopUpRadioQueue()
{
    if (m_radioTopUpInProgress || !m_radioSession || m_player == nullptr || !m_player->radioActive()
        || !automaticAdvanceAllowed()) {
        return;
    }
    if (m_radioBatchSize <= 1) {
        return; // pure JIT mode: no queued-ahead rows to keep topped up
    }
    const int remaining = static_cast<int>(m_player->queue().size()) - 1 - m_player->queueIndex();
    if (remaining > m_radioRefillThreshold) {
        return;
    }
    appendRadioBatch(m_radioBatchSize, true);
}

bool AppCore::refreshRadioPicksBelow(int queueRow)
{
    if (!m_radioSession || m_player == nullptr || !m_player->radioActive()
        || m_radioTopUpInProgress) {
        return false;
    }

    const auto &queue = m_player->queue();
    const int currentIndex = m_player->queueIndex();
    if (queueRow < currentIndex || queueRow < 0 || queueRow >= static_cast<int>(queue.size())) {
        return false;
    }

    std::vector<int> staleRows;
    std::vector<std::string> stalePaths;
    for (int row = queueRow + 1; row < static_cast<int>(queue.size()); ++row) {
        const std::string qPath = queue[static_cast<std::size_t>(row)].path;
        if (m_radioPickPaths.contains(qPath)) {
            staleRows.push_back(row);
            stalePaths.push_back(qPath);
        }
    }
    if (staleRows.empty()) {
        return false;
    }

    for (const std::string &path : stalePaths) {
        m_radioPickPaths.erase(path);
    }
    m_player->removeRows(staleRows);
    appendRadioBatch(static_cast<int>(staleRows.size()));
    return true;
}


Track AppCore::ipcPathTrack(const RadioSources &sources, const std::string &input) const
{
    const std::string inputStd = input;
    if (inputStd.empty() || TrackJson::publicPath(inputStd) != inputStd || isExtensionMedia(inputStd)) return {};
    if (!isRegularFile(input)) return {};
    const auto path = absoluteFilePath(input);
    const std::string pathStd = path;
    auto track = sources.trackForPath(pathStd);
    if (m_selectedHistory) return track;
    if (track.path.empty()) {
        track.path = pathStd;
        track.parentDir = parentDirPath(path);
        track.filename = fileNameOf(path);
        track.title = completeBaseNameOf(path);
    }
    return track;
}

std::string AppCore::queuePrecondition(const muzaiten::native::Json &args) const
{
    const auto *expected = muzaiten::native::findField(args, "revision");
    if (!expected) return {};
    const auto revision = muzaiten::native::getInt64Or(*expected, -1);
    if (revision < 0 || static_cast<std::uint64_t>(revision) != m_player->queueRevision())
        return "Queue revision is stale or invalid";
    return {};
}

std::vector<Track> AppCore::portableTracks(const std::string &kind, const std::string &id) const
{
    using namespace muzaiten::domain;
    using muzaiten::musicdata::textMember;
    if (!m_selectedHistory || id.empty() || id.size() > 128) return {};
    const std::string idStd = id;
    if (kind == "occurrence") {
        const auto &queue = m_player->queue();
        const auto row = std::ranges::find(queue, idStd, &Track::queueOccurrenceId);
        return row == queue.end() || row->path.empty() ? std::vector<Track>{} : std::vector<Track>{*row};
    }
    const auto corePath = m_selectedHistory->corePath();
    const auto core = CoreStore::open(corePath);
    if (!core) return {};
    const auto files = SelectedRadioLibrary::read(*core, *m_database, &corePath);
    if (!files) return {};
    const auto recordingMatch = [](const Track &track, const std::string &recording) {
        return track.localCatalogue && (track.localCatalogue->recording == recording
            || track.localCatalogue->canonicalRecording == recording
            || track.localCatalogue->observedRecording == recording);
    };
    if (kind == "file" || kind == "recording") {
        for (const auto &[_, file] : *files) {
            const auto &track = file.track;
            const bool matches = kind == "file" ? track.localFile && track.localFile->id == idStd
                                                : recordingMatch(track, idStd);
            // The disk is asked last, since it may be slow or asleep.
            if (matches && isRegularFile(track.path)) return {track};
        }
        return {};
    }
    if (kind != "playlist") return {};
    const auto rows = core->playlistOccurrences(idStd);
    if (!rows || rows->empty() || rows->size() > 5000) return {};
    std::vector<Track> tracks;
    tracks.reserve(static_cast<std::ptrdiff_t>(rows->size()));
    const auto roots = LocalCatalogue::configuredLocalRoots(*m_database, {});
    for (const auto &row : *rows) {
        const auto recording = textMember(row.body, "recording");
        if (textMember(row.body, "status") != "resolved" || recording.empty()) return {};
        Track track;
        const auto canonical = core->resolvePlaylistRecording(recording, textMember(row.body, "bound_to"),
            roots, [&](const LocalDirectoryFile &capture) {
                const auto path = LocalCatalogue::representablePath(capture.path);
                const auto file = files->find(path);
                if (file != files->end() && isRegularFile(path)) track = file->second.track;
            }, {});
        if (!canonical || track.path.empty()) return {};
        tracks.push_back(std::move(track));
    }
    return tracks;
}

int AppCore::intendedAppendRow() const
{
    const auto &queue = m_player->queue();
    const auto &generated = m_queueSession->generatedOccurrenceIds();
    int row = static_cast<int>(queue.size());
    while (row > m_player->queueIndex() + 1
           && generated.contains(queue[static_cast<std::size_t>(row - 1)].queueOccurrenceId)) {
        --row;
    }
    return row;
}

int AppCore::appendIntendedTracks(const std::vector<Track> &tracks, const std::string &actor)
{
    const auto &queue = m_player->queue();
    const int row = intendedAppendRow();
    const std::vector<Track> stdTracks(tracks.cbegin(), tracks.cend());
    if (row == static_cast<int>(queue.size())) m_player->appendTracks(stdTracks, actor);
    else m_player->insertTracksAt(row, stdTracks, actor);
    return row;
}

muzaiten::native::Json AppCore::submitQueueTracks(const std::vector<Track> &tracks, QueuePlacement placement, bool play,
                                                  int replaceStartIndex, const std::string &actorId)
{
    std::vector<Track> hydrated = tracks;
    hydrateExtensionTracks(hydrated);
    const std::vector<Track> stdHydrated(hydrated.cbegin(), hydrated.cend());
    const std::string actorStd = actorId;
    const bool replace = placement == QueuePlacement::Replace;
    const bool next = placement == QueuePlacement::Next;
    const bool start = replace || placement == QueuePlacement::Play || play;
    int startIndex = replace
        ? std::clamp(replaceStartIndex, 0, std::max(0, static_cast<int>(hydrated.size()) - 1))
        : static_cast<int>(m_player->queue().size());
    if (next && m_player->queueIndex() >= 0) {
        const int nextIndex = m_player->playNextInsertIndex();
        startIndex = nextIndex > m_player->queueIndex() && nextIndex <= static_cast<int>(m_player->queue().size())
            ? nextIndex : m_player->queueIndex() + 1;
    }
    if (start) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
    }
    std::uint64_t attempt = 0;
    if (replace) {
        m_queueSession->snapshotCurrentQueueAsPrevious();
        stopRadio();
        m_queueSession->markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
        m_player->resetQueue(stdHydrated, startIndex, -1, PlayerCore::QueueResetIntent::IntentionalReplace, actorStd, false);
    } else if (placement == QueuePlacement::Play && hydrated.size() == 1) {
        attempt = PlaybackTiming::request(true);
        m_player->appendAndPlay(hydrated.front(), actorStd, intendedAppendRow(), attempt);
    } else if (next) {
        m_player->playTracksNext(stdHydrated, actorStd);
    } else {
        const int appendBase = appendIntendedTracks(hydrated, actorId);
        const int offset = hydrated.empty()
            ? 0
            : std::clamp(replaceStartIndex, 0, static_cast<int>(hydrated.size()) - 1);
        startIndex = appendBase + offset;
    }
    if (start && !(placement == QueuePlacement::Play && hydrated.size() == 1)) {
        attempt = PlaybackTiming::request(startIndex >= 0 && startIndex < static_cast<int>(m_player->queue().size()));
        m_player->playAt(startIndex, true, false, /*explicitJump=*/true, true, ResolvePurpose::Play, attempt);
    }
    scheduleExtensionQueueBackfill();
    muzaiten::native::Json receipt{
        {"status", ipcStatus()},
        {"revision", static_cast<int64_t>(m_player->queueRevision())},
    };
    if (attempt) receipt["correlation"] = PlaybackTiming::attemptToken(attempt);
    return receipt;
}

bool AppCore::dynamicQueueHasMore() const
{
    return (m_serviceRadio.has_value() && resolveQueueAutoplay().continueServiceRadio)
        || (m_dynamicQueueContinuation && !m_dynamicQueueContinuation->nextCursor.empty());
}

bool AppCore::dynamicQueueLoading() const
{
    return m_queueRequest.has_value() || (m_player && m_player->radioActive() && radioLoading());
}

bool AppCore::dynamicQueueIsGenerated() const
{
    return queueContinuationKind() == "generated";
}

std::string AppCore::queueContinuationKind() const
{
    if ((m_serviceRadio && resolveQueueAutoplay().continueServiceRadio)
        || (m_player && m_player->radioActive())) {
        return "generated";
    }
    return m_dynamicQueueContinuation ? m_dynamicQueueContinuation->kind : "none";
}

int AppCore::queueGeneratedStartIndex() const
{
    if (m_player == nullptr) {
        return -1;
    }
    const auto &queue = m_player->queue();
    if (queue.size() < 2) {
        return -1;
    }
    const auto *generated = m_queueSession != nullptr ? &m_queueSession->generatedOccurrenceIds() : nullptr;
    const auto isGenerated = [this, generated](const Track &track) {
        if (generated != nullptr && !track.queueOccurrenceId.empty()
            && generated->contains(track.queueOccurrenceId)) {
            return true;
        }
        return !track.path.empty() && m_radioPickPaths.contains(track.path);
    };
    bool prevGenerated = isGenerated(queue[0]);
    for (int i = 1; i < static_cast<int>(queue.size()); ++i) {
        const bool curGenerated = isGenerated(queue[static_cast<std::size_t>(i)]);
        if (!prevGenerated && curGenerated) {
            return i;
        }
        prevGenerated = curGenerated;
    }
    return -1;
}

std::optional<std::string> AppCore::normalizeAutoplaySourcePreference(const std::string &raw)
{
    const std::string trimmed = muzaiten::native::trimUnicode(raw);
    if (trimmed.empty() || muzaiten::native::equalsIgnoreCaseAscii(trimmed, "auto")) {
        return "auto";
    }
    if (muzaiten::native::equalsIgnoreCaseAscii(trimmed, "local")) {
        return "local";
    }
    if (trimmed.starts_with("extension:")) {
        const std::string extId = trimmed.substr(10);
        if (extId.empty() || extId.size() > 64) return std::nullopt;
        const char first = extId.at(0);
        const bool firstOk = (first >= 'a' && first <= 'z')
            || (first >= '0' && first <= '9');
        if (!firstOk) return std::nullopt;
        for (std::size_t i = 1; i < extId.size(); ++i) {
            const char c = extId.at(i);
            const bool ok = (c >= 'a' && c <= 'z')
                || (c >= '0' && c <= '9')
                || c == '.' || c == '-';
            if (!ok) return std::nullopt;
        }
        return "extension:" + extId;
    }
    return std::nullopt;
}

bool AppCore::isGeneratedQueueRow(const Track &track) const
{
    if (m_queueSession != nullptr && !track.queueOccurrenceId.empty()
        && m_queueSession->generatedOccurrenceIds().contains(track.queueOccurrenceId)) {
        return true;
    }
    return !track.path.empty() && m_radioPickPaths.contains(track.path);
}

bool AppCore::isEligibleLocalAutoplaySeed(const Track &track) const
{
    if (track.hasServiceSource() || track.missing || track.path.empty()) return false;
    // Selected queues carry admitted library identity. Opening the catalogue
    // for each status event would put storage reads on the playback path.
    if (m_selectedHistory) return track.localFile && !track.localFile->adHoc && track.localCatalogue;
    const auto local = radioSources().trackForPath(track.path);
    return !local.path.empty() && !local.missing && !local.hasServiceSource();
}

std::string AppCore::extensionIdForTrack(const Track &track) const
{
    if (const auto media = MediaRef::fromUri(track.path)) {
        if (!media->extensionId.empty()) return media->extensionId;
    }
    if (track.extensionListing && !track.extensionListing->ownerExtension.empty()) {
        return track.extensionListing->ownerExtension;
    }
    if (track.hasServiceSource() && m_extensions) {
        if (const auto session = m_extensions->readyTrackSession(track, "radio")) {
            return session->extension;
        }
        const auto route = serviceRouting()->routeTrack(track);
        if (!route.extensionId.empty()) return route.extensionId;
        if (const auto routed = MediaRef::fromUri(route.uri)) return routed->extensionId;
    }
    return {};
}

std::string AppCore::extensionDisplayName(const std::string &extensionId) const
{
    if (extensionId.empty()) return {};
    if (m_extensions) {
        for (const auto &st : m_extensions->extensions()) {
            if (st.id == extensionId) {
                const std::string display = muzaiten::native::trimUnicode(st.name);
                return display.empty() ? extensionId : display;
            }
        }
    }
    return extensionId;
}

std::string AppCore::extensionRecommendationLabel(const std::string &extensionId) const
{
    if (extensionId.empty() || !m_extensions) return {};
    for (const auto &st : m_extensions->extensions()) {
        if (st.id == extensionId) return st.recommendationLabel;
    }
    return {};
}

AppCore::AutoplayResolution AppCore::resolveQueueAutoplay() const
{
    AutoplayResolution out;
    if (!m_player || m_shutdownStarted) return out;

    if (m_player->radioActive()) {
        out.canGenerate = true;
        out.explicitStartRadio = true;
        out.origin = "local";
        out.sourceName = "Local Radio";
        return out;
    }

    const auto extensionRadioProblem = [this](const std::string &extId) -> std::string {
        if (!m_extensions) return "Extensions are unavailable";
        const auto statuses = m_extensions->extensions();
        const ExtensionStatus *found = nullptr;
        for (const auto &st : statuses) {
            if (st.id == extId) {
                found = &st;
                break;
            }
        }
        if (!found) {
            return std::format("Selected Autoplay source ({}) is not installed", extId);
        }
        const std::string name = muzaiten::native::trimUnicode(found->name).empty() ? extId : muzaiten::native::trimUnicode(found->name);
        if (!extensionCanInvokeActions(found->state)) {
            if (found->state == ExtensionStatus::State::Disabled) {
                return std::format("{} is disabled", name);
            }
            if (found->state == ExtensionStatus::State::NeedsApproval) {
                return std::format("{} needs approval", name);
            }
            if (found->state == ExtensionStatus::State::NeedsUpdate) {
                return std::format("{} needs an update", name);
            }
            return std::format("{} is unavailable", name);
        }
        if (!vecContains(found->granted, "radio")
            || !vecContains(found->granted, "media.resolve")) {
            return std::format("{} does not provide radio recommendations", name);
        }
        if (found->state == ExtensionStatus::State::NeedsSignIn) {
            return std::format("{} needs sign-in", name);
        }
        for (const auto &r : found->readiness) {
            if (r.capability != "radio" && r.capability != "media.resolve") {
                continue;
            }
            if (r.state == ExtensionReadiness::State::NeedsSignIn) {
                return std::format("{} needs sign-in", name);
            }
            if (r.state == ExtensionReadiness::State::Degraded
                || r.state == ExtensionReadiness::State::Unavailable) {
                return std::format("{} recommendations are unavailable", name);
            }
        }
        if (vecContains(found->granted, "connections")
            && m_extensions->activeConnectionId(extId).empty()) {
            return std::format("{} is not connected", name);
        }
        return {};
    };

    const auto &queue = m_player->queue();
    const bool explicitServiceRadio = m_radioAutoplay.has_value();
    const std::string &pref = m_queueAutoplaySourcePref;
    const bool isAuto = pref.empty() || pref == "auto";
    const bool isLocalPref = pref == "local";
    const std::string prefExtId = pref.starts_with("extension:") ? pref.substr(10) : std::string{};

    // Explicit Start Radio stays explicit regardless of Autoplay source preference.
    if (explicitServiceRadio) {
        if (m_serviceRadio) {
            const std::string &extId = m_serviceRadio->session.extension;
            out.canGenerate = true;
            out.continueServiceRadio = true;
            out.explicitStartRadio = true;
            out.seedIndex = m_player->continuationSeedIndex();
            out.origin = "extension:" + extId;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            return out;
        }
        if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == "generated"
            && !m_dynamicQueueContinuation->extensionId.empty()) {
            const std::string &extId = m_dynamicQueueContinuation->extensionId;
            out.canGenerate = true;
            out.continueGeneratedCatalogue = true;
            out.explicitStartRadio = true;
            out.seedIndex = m_player->continuationSeedIndex();
            out.origin = "extension:" + extId;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            return out;
        }
    }

    // Finite or unknown collection continuations run ahead of Autoplay generation.
    if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind != "generated") {
        return out;
    }

    // Continue an intact generated Autoplay session when compatible with current preference.
    if (m_serviceRadio) {
        const std::string &extId = m_serviceRadio->session.extension;
        const std::string radioOrigin = "extension:" + extId;
        if (isAuto || pref == radioOrigin) {
            out.origin = radioOrigin;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            const std::string problem = extensionRadioProblem(extId);
            if (!problem.empty()) {
                out.reason = problem;
                return out;
            }
            const int tailIdx = m_player->continuationSeedIndex();
            if (tailIdx >= 0 && tailIdx < static_cast<int>(queue.size())) {
                const auto liveSession = m_extensions
                    ? m_extensions->readyTrackSession(queue[static_cast<std::size_t>(tailIdx)], "radio")
                    : std::nullopt;
                if (liveSession && *liveSession == m_serviceRadio->session) {
                    out.canGenerate = true;
                    out.continueServiceRadio = true;
                    out.seedIndex = tailIdx;
                    return out;
                }
            }
            out.reason = std::format("{} radio session is no longer active", out.sourceName);
            return out;
        }
    }
    if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == "generated"
        && !m_dynamicQueueContinuation->extensionId.empty()) {
        const std::string &extId = m_dynamicQueueContinuation->extensionId;
        const std::string contOrigin = "extension:" + extId;
        if (isAuto || pref == contOrigin) {
            out.canGenerate = true;
            out.continueGeneratedCatalogue = true;
            out.seedIndex = m_player->continuationSeedIndex();
            out.origin = contOrigin;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            return out;
        }
    }

    if (queue.empty()) return out;

    const int tailIdx = m_player->continuationSeedIndex();
    const std::string tailOcc = (tailIdx >= 0 && tailIdx < static_cast<int>(queue.size()))
        ? queue[static_cast<std::size_t>(tailIdx)].queueOccurrenceId : std::string{};

    // Polling transport status normally needs just the tail. Iterate lazily
    // and visit the final shuffled row first without copying the whole queue.
    const int count = static_cast<int>(queue.size());
    const int shuffledLast = m_player->shuffleMode() != ShuffleMode::Off && !m_player->radioActive()
        && m_player->queueIndex() >= 0 && m_player->queueIndex() < count && !m_player->shuffleHasPendingRows()
        ? m_player->queueIndex() : -1;
    const auto scanOrder = std::views::iota(0, count) | std::views::transform([count, shuffledLast](int offset) {
        if (shuffledLast < 0) return count - offset - 1;
        if (offset == 0) return shuffledLast;
        const int row = count - offset;
        return row > shuffledLast ? row : row - 1;
    });

    const auto isPlayableRow = [](const Track &track) {
        return !track.missing && !track.path.empty() && track.extensionListingError.empty();
    };
    const auto originForTrack = [this](const Track &track) -> std::string {
        if (!track.hasServiceSource()) return "local";
        const std::string extId = extensionIdForTrack(track);
        return extId.empty() ? std::string{} : ("extension:" + extId);
    };
    const auto isExhausted = [&](const std::string &origin, const std::string &seedOcc) {
        if (m_exhaustedTail.empty() || tailOcc.empty() || m_exhaustedTail != tailOcc) return false;
        if (!m_exhaustedOrigin.empty() && m_exhaustedOrigin != origin) return false;
        if (!m_exhaustedSeed.empty() && m_exhaustedSeed != seedOcc) return false;
        return true;
    };

    if (isLocalPref) {
        out.origin = "local";
        out.sourceName = "Local Radio";
        bool sawLocal = false;
        bool sawMissingLocal = false;
        for (int idx : scanOrder) {
            const Track &track = queue[static_cast<std::size_t>(idx)];
            if (isGeneratedQueueRow(track) || track.hasServiceSource()) continue;
            sawLocal = true;
            if (!isPlayableRow(track)) {
                sawMissingLocal = true;
                continue;
            }
            if (!isEligibleLocalAutoplaySeed(track)) continue;
            if (isExhausted(out.origin, track.queueOccurrenceId)) {
                out.reason = "No more recommendations from Local Radio";
                return out;
            }
            out.canGenerate = true;
            out.seedIndex = idx;
            return out;
        }
        if (sawLocal) {
            out.reason = sawMissingLocal
                ? "Local tracks in the queue are unavailable for Local Radio"
                : "Local tracks in the queue are not in the library";
        } else {
            out.reason = "No local library track in the queue";
        }
        return out;
    }

    if (!prefExtId.empty()) {
        out.origin = pref;
        out.extensionId = prefExtId;
        out.sourceName = extensionDisplayName(prefExtId);
        out.label = extensionRecommendationLabel(prefExtId);
        const std::string problem = extensionRadioProblem(prefExtId);
        if (!problem.empty()) {
            out.reason = problem;
            return out;
        }
        const std::string activeConnId = m_extensions ? m_extensions->activeConnectionId(prefExtId) : std::string{};
        bool sawOrigin = false;
        bool sawMissing = false;
        bool sawOtherAccount = false;
        for (int idx : scanOrder) {
            const Track &track = queue[static_cast<std::size_t>(idx)];
            if (isGeneratedQueueRow(track) || !track.hasServiceSource()) continue;
            if (extensionIdForTrack(track) != prefExtId) continue;
            sawOrigin = true;
            if (!isPlayableRow(track)) {
                sawMissing = true;
                continue;
            }
            if (m_extensions && m_extensions->canStartTrackRadio(track)) {
                if (isExhausted(out.origin, track.queueOccurrenceId)) {
                    out.reason = std::format("No more recommendations from {}", out.sourceName);
                    return out;
                }
                out.canGenerate = true;
                out.seedIndex = idx;
                return out;
            }
            if (!track.extensionConnectionId.empty() && !activeConnId.empty()
                && track.extensionConnectionId != activeConnId) {
                sawOtherAccount = true;
            }
        }
        if (sawOtherAccount) {
            out.reason = std::format("{} tracks in the queue belong to another account", out.sourceName);
        } else if (sawOrigin && sawMissing) {
            out.reason = std::format("{} tracks in the queue are unavailable", out.sourceName);
        } else if (sawOrigin) {
            out.reason = std::format("No eligible {} track in the queue", out.sourceName);
        } else {
            out.reason = std::format("No {} track in the queue", out.sourceName);
        }
        return out;
    }

    int explicitIdx = -1;
    for (int idx : scanOrder) {
        const Track &track = queue[static_cast<std::size_t>(idx)];
        if (!isGeneratedQueueRow(track) && isPlayableRow(track)) {
            explicitIdx = idx;
            break;
        }
    }
    int chosenIdx = tailIdx;
    if (explicitIdx >= 0 && tailIdx >= 0 && tailIdx < static_cast<int>(queue.size())
        && isGeneratedQueueRow(queue[static_cast<std::size_t>(tailIdx)])) {
        const std::string tailOrigin = originForTrack(queue[static_cast<std::size_t>(tailIdx)]);
        const std::string explicitOrigin = originForTrack(queue[static_cast<std::size_t>(explicitIdx)]);
        if (!explicitOrigin.empty() && tailOrigin != explicitOrigin) {
            chosenIdx = explicitIdx;
        }
    } else if (chosenIdx < 0 || chosenIdx >= static_cast<int>(queue.size())
               || !isPlayableRow(queue[static_cast<std::size_t>(chosenIdx)])) {
        chosenIdx = explicitIdx;
    }

    if (chosenIdx < 0 || chosenIdx >= static_cast<int>(queue.size())) {
        out.reason = "No playable track in the queue";
        return out;
    }
    const Track &seed = queue[static_cast<std::size_t>(chosenIdx)];
    const std::string seedOrigin = originForTrack(seed);

    if (seed.hasServiceSource()) {
        const std::string extId = extensionIdForTrack(seed);
        out.origin = seedOrigin;
        out.extensionId = extId;
        out.sourceName = extensionDisplayName(extId);
        out.label = extensionRecommendationLabel(extId);
        if (isExhausted(out.origin, seed.queueOccurrenceId)) {
            out.reason = std::format("No more recommendations from {}", out.sourceName);
            return out;
        }
        if (m_extensions && m_extensions->canStartTrackRadio(seed)) {
            out.canGenerate = true;
            out.seedIndex = chosenIdx;
            return out;
        }
        if (!extId.empty()) {
            const std::string problem = extensionRadioProblem(extId);
            if (!problem.empty()) {
                out.reason = problem;
            } else {
                const std::string activeConnId = m_extensions ? m_extensions->activeConnectionId(extId) : std::string{};
                if (!seed.extensionConnectionId.empty() && !activeConnId.empty()
                    && seed.extensionConnectionId != activeConnId) {
                    out.reason = std::format("{} track belongs to another account", out.sourceName);
                } else {
                    out.reason = std::format("{} cannot start radio from this track", out.sourceName);
                }
            }
        } else {
            out.reason = "Extension radio is unavailable for this track";
        }
        return out;
    }

    out.origin = "local";
    out.sourceName = "Local Radio";
    if (isExhausted(out.origin, seed.queueOccurrenceId)) {
        out.reason = "No more recommendations from Local Radio";
        return out;
    }
    if (isEligibleLocalAutoplaySeed(seed)) {
        out.canGenerate = true;
        out.seedIndex = chosenIdx;
        return out;
    }
    out.reason = "Track is not in the library";
    return out;
}

bool AppCore::queueCanGenerate() const
{
    return resolveQueueAutoplay().canGenerate;
}

std::string AppCore::queueAutoplaySource() const
{
    const auto resolved = resolveQueueAutoplay();
    if (resolved.canGenerate && !resolved.sourceName.empty()) {
        return resolved.sourceName;
    }
    if (m_serviceRadio && resolved.continueServiceRadio) {
        return extensionDisplayName(m_serviceRadio->session.extension);
    }
    if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == "generated"
        && !m_dynamicQueueContinuation->extensionId.empty()) {
        return extensionDisplayName(m_dynamicQueueContinuation->extensionId);
    }
    if (m_player && m_player->radioActive()) {
        return "Local Radio";
    }
    if (m_player && m_queueSession) {
        const auto &generated = m_queueSession->generatedOccurrenceIds();
        if (!generated.empty()) {
            const auto &queue = m_player->queue();
            bool hasLocalGenerated = false;
            for (std::size_t i = queue.size(); i-- > 0;) {
                const auto &track = queue[i];
                if (track.queueOccurrenceId.empty()
                    || !generated.contains(track.queueOccurrenceId)) {
                    continue;
                }
                const std::string extId = extensionIdForTrack(track);
                if (!extId.empty()) {
                    return extensionDisplayName(extId);
                }
                hasLocalGenerated = true;
            }
            if (hasLocalGenerated) {
                return "Local Radio";
            }
        }
    }
    if (m_player && !m_radioPickPaths.empty()) {
        for (const auto &track : m_player->queue()) {
            if (m_radioPickPaths.contains(track.path)) {
                return "Local Radio";
            }
        }
    }
    return {};
}

std::string AppCore::queueAutoplaySourceId() const
{
    const auto resolved = resolveQueueAutoplay();
    if (resolved.canGenerate && !resolved.origin.empty()) {
        return resolved.origin;
    }
    if (m_player && m_player->radioActive()) {
        return "local";
    }
    if (m_player && m_queueSession) {
        const auto &generated = m_queueSession->generatedOccurrenceIds();
        if (!generated.empty()) {
            const auto &queue = m_player->queue();
            bool hasLocalGenerated = false;
            for (std::size_t i = queue.size(); i-- > 0;) {
                const auto &track = queue[i];
                if (track.queueOccurrenceId.empty()
                    || !generated.contains(track.queueOccurrenceId)) {
                    continue;
                }
                const std::string extId = extensionIdForTrack(track);
                if (!extId.empty()) {
                    return "extension:" + extId;
                }
                hasLocalGenerated = true;
            }
            if (hasLocalGenerated) return "local";
        }
    }
    return {};
}

std::string AppCore::queueAutoplayLabel() const
{
    const std::string sourceId = queueAutoplaySourceId();
    if (sourceId.starts_with("extension:")) {
        return extensionRecommendationLabel(sourceId.substr(10));
    }
    return {};
}

std::string AppCore::queueAutoplayReason() const
{
    const auto resolved = resolveQueueAutoplay();
    return resolved.canGenerate ? std::string{} : resolved.reason;
}

muzaiten::native::Json AppCore::queueAutoplaySourcesJson() const
{
    using muzaiten::native::Json;
    namespace nj = muzaiten::native;
    Json out = Json::array();
    const std::string &pref = m_queueAutoplaySourcePref;
    out.push_back(Json{
        {"id", "auto"},
        {"label", "Automatic"},
        {"recommendation_label", ""},
        {"available", true},
        {"selected", pref.empty() || pref == "auto"},
        {"reason", ""},
    });
    out.push_back(Json{
        {"id", "local"},
        {"label", "Local Radio"},
        {"recommendation_label", ""},
        {"available", true},
        {"selected", pref == "local"},
        {"reason", ""},
    });
    const std::string prefExtId = pref.starts_with("extension:") ? pref.substr(10) : std::string{};
    bool prefIncluded = pref.empty() || pref == "auto" || pref == "local";
    if (m_extensions) {
        auto statuses = m_extensions->extensions();
        std::ranges::sort(statuses, [](const ExtensionStatus &a, const ExtensionStatus &b) {
            const std::string na = muzaiten::native::trimUnicode(a.name).empty() ? a.id : muzaiten::native::trimUnicode(a.name);
            const std::string nb = muzaiten::native::trimUnicode(b.name).empty() ? b.id : muzaiten::native::trimUnicode(b.name);
            const int cmp = muzaiten::native::toLowerAscii(na).compare(muzaiten::native::toLowerAscii(nb));
            return cmp != 0 ? cmp < 0 : a.id < b.id;
        });
        for (const auto &st : statuses) {
            const bool isSelected = !prefExtId.empty() && st.id == prefExtId;
            const bool enabled = extensionCanInvokeActions(st.state);
            const bool hasRadio = vecContains(st.granted, "radio")
                && vecContains(st.granted, "media.resolve");
            if ((!enabled || !hasRadio) && !isSelected) continue;
            const std::string name = muzaiten::native::trimUnicode(st.name).empty() ? st.id : muzaiten::native::trimUnicode(st.name);
            std::string reason;
            if (!enabled) {
                reason = st.state == ExtensionStatus::State::Disabled
                    ? "Disabled" : "Unavailable";
            } else if (!hasRadio) {
                reason = "Radio not granted";
            } else if (st.state == ExtensionStatus::State::NeedsSignIn) {
                reason = "Needs sign-in";
            } else {
                for (const auto &r : st.readiness) {
                    if (r.capability != "radio"
                        && r.capability != "media.resolve") {
                        continue;
                    }
                    if (r.state == ExtensionReadiness::State::NeedsSignIn) {
                        reason = "Needs sign-in";
                        break;
                    }
                    if (r.state == ExtensionReadiness::State::Degraded
                        || r.state == ExtensionReadiness::State::Unavailable) {
                        reason = "Unavailable";
                        break;
                    }
                }
                if (reason.empty() && vecContains(st.granted, "connections")
                    && m_extensions->activeConnectionId(st.id).empty()) {
                    reason = "Not connected";
                }
            }
            out.push_back(Json{
                {"id", "extension:" + st.id},
                {"label", name},
                {"recommendation_label", st.recommendationLabel},
                {"available", reason.empty()},
                {"selected", isSelected},
                {"reason", reason},
            });
            if (isSelected) prefIncluded = true;
        }
    }
    if (!prefIncluded && !prefExtId.empty()) {
        out.push_back(Json{
            {"id", pref},
            {"label", prefExtId},
            {"recommendation_label", ""},
            {"available", false},
            {"selected", true},
            {"reason", "Not installed"},
        });
    }
    return out;
}

bool AppCore::setQueueAutoplaySource(const std::string &source, std::string *error)
{
    const auto normalized = normalizeAutoplaySourcePreference(source);
    if (!normalized) {
        if (error) *error = "Invalid Autoplay source";
        return false;
    }
    if (m_queueAutoplaySourcePref == *normalized) return true;
    if (m_state && !m_state->setSetting("queue.autoplay.source", *normalized)) {
        if (error) *error = "Could not save the Autoplay source";
        return false;
    }
    m_queueAutoplaySourcePref = *normalized;
    ++m_playbackIntent;
    m_exhaustedTail.clear();
    m_exhaustedSeed.clear();
    m_exhaustedOrigin.clear();
    if (!m_radioAutoplay) {
        m_serviceRadio.reset();
        if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == "generated") {
            m_dynamicQueueContinuation.reset();
            if (m_extensions) m_extensions->closeCatalogue(m_dynamicQueueOwner);
        }
    }
    dynamicQueueStateChanged();
    if (queueAutoplay() && m_player && !m_player->radioActive()) {
        maybeTopUpDynamicQueue(m_player->queueIndex());
    }
    return true;
}

std::string AppCore::queueAutoplayRun() const
{
    return m_queueSession ? m_queueSession->autoplayRun() : std::string{};
}

void AppCore::startRadioAutoplay()
{
    ++m_playbackIntent;
    m_radioAutoplay = true;
    queueAutoplayChanged(true);
}

void AppCore::endRadioAutoplay()
{
    if (!m_radioAutoplay) return;
    ++m_playbackIntent;
    m_radioAutoplay.reset();
    queueAutoplayChanged(queueAutoplay());
}

void AppCore::setQueueAutoplay(bool enabled)
{
    if (queueAutoplay() == enabled) return;
    ++m_playbackIntent;
    if (m_radioAutoplay) {
        m_radioAutoplay = enabled;
    } else {
        m_queueAutoplay = enabled;
        if (m_state)
            m_state->setSetting("queue.autoplay", enabled ? "1" : "0");
    }
    queueAutoplayChanged(enabled);
    if (m_player && m_player->radioActive() && m_radioSession) installRadioProvider(true);
    if (enabled && m_player) {
        maybeTopUpRadioQueue();
        maybeTopUpDynamicQueue(m_player->queueIndex());
    }
}


void AppCore::installDynamicQueueContinuation(DynamicQueueContinuation continuation)
{
    if (!m_player || m_player->queue().empty()) {
        clearDynamicQueueContinuation();
        return;
    }
    clearDynamicQueueContinuation();
    continuation.continuationId = ++m_dynamicQueueContinuationSerial;
    const auto &queue = m_player->queue();
    continuation.tail = queue.back().queueOccurrenceId;
    if (continuation.kind != "generated") {
        continuation.finiteOccurrences.reserve(static_cast<std::ptrdiff_t>(queue.size()));
        for (const Track &track : queue) {
            if (!track.queueOccurrenceId.empty()) {
                continuation.finiteOccurrences.insert(track.queueOccurrenceId);
            }
        }
    }
    m_dynamicQueueContinuation = std::move(continuation);
    dynamicQueueStateChanged();
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
}

int AppCore::lastFiniteOccurrenceIndex(const DynamicQueueContinuation &continuation) const
{
    if (!m_player) return -1;
    const auto &queue = m_player->queue();
    if (!continuation.finiteOccurrences.empty()) {
        for (int i = static_cast<int>(queue.size()) - 1; i >= 0; --i) {
            if (continuation.finiteOccurrences.contains(
                    queue[static_cast<std::size_t>(i)].queueOccurrenceId)) {
                return i;
            }
        }
        return -1;
    }
    return continuation.tail.empty() ? -1 : m_player->indexOfOccurrence(continuation.tail);
}

int AppCore::finiteContinuationInsertIndex(const DynamicQueueContinuation &continuation) const
{
    if (!m_player) return 0;
    const auto &queue = m_player->queue();
    const int lastFinite = lastFiniteOccurrenceIndex(continuation);
    if (lastFinite < 0) return static_cast<int>(queue.size());
    int pos = lastFinite + 1;
    const int cur = m_player->queueIndex();
    const int pnEnd = m_player->playNextInsertIndex();
    while (pos < static_cast<int>(queue.size())) {
        if (cur >= 0 && pnEnd > cur + 1 && pos >= cur + 1 && pos < pnEnd) {
            ++pos;
        } else if (cur >= 0 && pos <= cur
                   && continuation.playNextDetours.contains(
                          queue[static_cast<std::size_t>(pos)].queueOccurrenceId)) {
            ++pos;
        } else {
            break;
        }
    }
    return pos;
}

void AppCore::clearDynamicQueueContinuation()
{
    const bool changed = m_dynamicQueueContinuation || m_queueRequest || m_serviceRadio || !m_exhaustedTail.empty();
    m_queueRequest.reset();
    m_serviceRadio.reset();
    m_exhaustedTail.clear();
    m_exhaustedSeed.clear();
    m_exhaustedOrigin.clear();
    if (m_dynamicQueueContinuation) {
        m_dynamicQueueContinuation.reset();
        if (m_extensions && !m_settingDynamicQueue) m_extensions->closeCatalogue(m_dynamicQueueOwner);
    }
    if (changed) dynamicQueueStateChanged();
}

bool AppCore::automaticAdvanceAllowed() const
{
    return queueAutoplay() && m_player && m_player->repeatMode() == RepeatMode::Off
        && m_player->stopAfterStatus().mode == PlayerCore::StopAfterMode::None;
}

void AppCore::maybeTopUpDynamicQueue(int currentIndex)
{
    if (m_shutdownStarted || m_settingDynamicQueue || m_appendingContinuation || radioStartPending()
        || !m_player || m_player->radioActive() || dynamicQueueLoading() || currentIndex < 0
        || !m_playback || m_playback->state() != PlaybackBackend::State::Playing
        || m_player->repeatMode() == RepeatMode::One
        || m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None) return;
    if (m_dynamicQueueContinuation && (m_dynamicQueueContinuation->retryManually
        || m_dynamicQueueContinuation->kind == "unknown")) return;
    if (m_serviceRadio && m_serviceRadio->retryManually) return;
    const bool finite = queueContinuationKind() == "finite";
    if (finite) {
        if (!m_dynamicQueueContinuation) return;
        const int lastFinite = lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation);
        if (lastFinite < 0) return;
        const int insertAt = finiteContinuationInsertIndex(*m_dynamicQueueContinuation);
        const int triggerRow = std::max(lastFinite, insertAt - 1);
        const bool nearBoundary = (currentIndex <= triggerRow && triggerRow - currentIndex <= 2)
            || (m_player->shuffleMode() != ShuffleMode::Off && !m_player->shuffleHasPendingRows());
        if (nearBoundary) requestQueueContinuation(true);
        return;
    }
    if (m_player->repeatMode() != RepeatMode::Off || !queueAutoplay()
        || m_player->shuffleHasPendingRows()) return;
    const int index = m_player->continuationSeedIndex();
    if (index >= 0 && index - currentIndex <= 2) requestQueueContinuation(true);
}

void AppCore::requestMoreDynamicQueueTracks()
{
    requestQueueContinuation(false);
}

void AppCore::requestQueueContinuation(bool automatic)
{
    if (m_shutdownStarted || !m_player || dynamicQueueLoading() || radioStartPending()) return;
    if (m_player->radioActive()) {
        if (!automatic) appendRadioBatch(m_radioBatchSize);
        return;
    }
    // Finite membership is anchored to the collection. Recommendation
    // requests also pin the selected seed, which can precede the tail.
    const bool collection = m_dynamicQueueContinuation
        && m_dynamicQueueContinuation->kind != "generated";
    const bool finite = collection && m_dynamicQueueContinuation->kind == "finite";
    const int tailIndex = finite ? lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation)
                                 : m_player->continuationSeedIndex();
    if (tailIndex < 0) {
        if (finite) clearDynamicQueueContinuation();
        return;
    }
    const Track &tailTrack = m_player->queue()[static_cast<std::size_t>(tailIndex)];
    const auto resolved = collection ? AutoplayResolution{} : resolveQueueAutoplay();
    if (!collection && !resolved.canGenerate) return;
    if (collection || resolved.continueGeneratedCatalogue) {
        if (!m_dynamicQueueContinuation || m_dynamicQueueContinuation->nextCursor.empty()) return;
        const auto request = ++m_queueRequestSerial;
        const std::string tailOccQ = tailTrack.queueOccurrenceId;
        m_queueRequest = QueueRequest{request, m_player->queueRevision(), tailOccQ,
                                      tailOccQ, tailTrack.path, automatic,
                                      m_playbackIntent, m_queueAutoplaySourcePref, resolved.origin, true,
                                      m_dynamicQueueContinuation->continuationId, m_transportIntent};
        dynamicQueueStateChanged();
        if (!acceptQueueRequest(request)) return finishQueueRequest(request);
        requestCataloguePage(request);
        return;
    }
    if (resolved.seedIndex < 0 || resolved.seedIndex >= static_cast<int>(m_player->queue().size())) return;
    const Track seed = m_player->queue()[static_cast<std::size_t>(resolved.seedIndex)];
    const auto request = ++m_queueRequestSerial;
    m_queueRequest = QueueRequest{request, m_player->queueRevision(), tailTrack.queueOccurrenceId,
                                  seed.queueOccurrenceId, seed.path, automatic,
                                  m_playbackIntent, m_queueAutoplaySourcePref, resolved.origin, false, 0, m_transportIntent};
    dynamicQueueStateChanged();
    if (!acceptQueueRequest(request)) return finishQueueRequest(request);
    if (resolved.continueServiceRadio || !resolved.extensionId.empty()) {
        requestServiceRecommendations(seed, request);
    } else {
        requestLocalRecommendations(seed, request);
    }
}

bool AppCore::acceptQueueRequest(std::uint64_t request) const
{
    if (m_shutdownStarted || !m_player || !m_queueRequest || m_queueRequest->id != request
        || m_player->radioActive()) return false;
    const bool finite = queueContinuationKind() == "finite";
    if (finite) {
        if (!m_dynamicQueueContinuation
            || m_dynamicQueueContinuation->continuationId != m_queueRequest->continuationId
            || lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation) < 0) {
            return false;
        }
        const bool blockedByRepeat = m_player->repeatMode() == RepeatMode::One;
        const bool blockedByStopAfter = m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None;
        if (m_queueRequest->transportIntent != m_transportIntent && (blockedByRepeat || blockedByStopAfter)) {
            return false;
        }
        if (m_queueRequest->automatic && (!m_playback || m_playback->state() != PlaybackBackend::State::Playing
            || blockedByRepeat || blockedByStopAfter)) {
            return false;
        }
        return true;
    }
    if (m_queueRequest->revision != m_player->queueRevision()) return false;
    const bool blockedByRepeat = m_player->repeatMode() != RepeatMode::Off;
    if (m_queueRequest->intent != m_playbackIntent && (blockedByRepeat
        || m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None)) return false;
    if (m_queueRequest->automatic && (m_queueRequest->intent != m_playbackIntent
        || !m_playback || m_playback->state() != PlaybackBackend::State::Playing
        || blockedByRepeat
        || m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None
        || !queueAutoplay())) return false;
    const int tailIndex = m_player->continuationSeedIndex();
    if (tailIndex < 0
        || m_player->queue()[static_cast<std::size_t>(tailIndex)].queueOccurrenceId != m_queueRequest->tail) {
        return false;
    }
    if (m_queueRequest->catalogueContinuation) {
        return m_dynamicQueueContinuation
            && m_dynamicQueueContinuation->continuationId == m_queueRequest->continuationId
            && m_queueRequest->preference == m_queueAutoplaySourcePref
            && m_player->queue()[static_cast<std::size_t>(tailIndex)].path == m_queueRequest->path;
    }
    if (m_queueRequest->preference != m_queueAutoplaySourcePref) return false;
    const auto resolved = resolveQueueAutoplay();
    if (!resolved.canGenerate || resolved.origin != m_queueRequest->origin
        || resolved.seedIndex < 0 || resolved.seedIndex >= static_cast<int>(m_player->queue().size())) {
        return false;
    }
    const Track &liveSeed = m_player->queue()[static_cast<std::size_t>(resolved.seedIndex)];
    return liveSeed.queueOccurrenceId == m_queueRequest->seedOccurrenceId
        && liveSeed.path == m_queueRequest->path;
}

void AppCore::finishQueueRequest(std::uint64_t request)
{
    if (!m_queueRequest || m_queueRequest->id != request) return;
    const bool superseded = m_queueRequest->automatic
        && (m_queueRequest->intent != m_playbackIntent || m_queueRequest->transportIntent != m_transportIntent);
    m_queueRequest.reset();
    dynamicQueueStateChanged();
    if (superseded && !m_shutdownStarted)
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
}

std::vector<std::string> AppCore::appendContinuation(std::vector<Track> tracks, bool generated, int insertAt)
{
    if (tracks.empty()) return {};
    muzaiten::native::ScopedValueRollback appending(m_appendingContinuation, true);
    if (tracks.front().hasServiceSource()) hydrateExtensionTracks(tracks);
    m_queueSession->setPlaylistMirrorSuppressed(true);
    std::vector<std::string> ids;
    const std::vector<Track> stdTracks(tracks.cbegin(), tracks.cend());
    if (generated) {
        m_player->injectTracks(stdTracks);
    } else {
        const int target = insertAt >= 0 ? insertAt : static_cast<int>(m_player->queue().size());
        ids = m_player->insertContinuationTracksAt(target, stdTracks);
    }
    m_queueSession->setPlaylistMirrorSuppressed(false);
    if (tracks.front().hasServiceSource()) scheduleExtensionQueueBackfill();
    return ids;
}

void AppCore::requestLocalRecommendations(const Track &seed, std::uint64_t request)
{
    std::unordered_set<std::string> excluded;
    for (const auto &track : m_player->queue()) {
        if (!track.hasServiceSource()) excluded.insert(track.path);
    }
    prepareRadioOnWorker<std::vector<Track>>(
        [seed, excluded, count = m_radioBatchSize, exploration = radioExploration(),
         weights = radioScoringWeights(), decay = radioSessionDecay()](const RadioSources &sources) {
            auto inputs = prepareSeededRadio(sources, {seed.path});
            if (inputs.seedsMissing || inputs.anchors.empty()) return std::vector<Track>{};
            RadioSession session(std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
                                 inputs.anchors.front(), exploration, nowEpochSecs(),
                                 nullptr, weights, std::move(inputs.embeddings), decay);
            session.notePlayed(sources.trackForPath(seed.path));
            auto blocked = excluded;
            return session.nextTracks(count, excluded, [&](const std::string &path) {
                auto pick = sources.resolvePick(path, blocked);
                if (!pick.path.empty()) blocked.insert(pick.path);
                return pick;
            });
        },
        [this, request, seed](RadioPrepared<std::vector<Track>> prepared) {
            if (!acceptQueueRequest(request) || !prepared.storesOpen
                || prepared.libraryRevision != liveLibraryRevision()) return finishQueueRequest(request);
            const auto sources = radioSources();
            const auto live = sources.trackForPath(seed.path);
            if (live.path.empty() || live.missing || live.hasServiceSource()
                || (seed.localFile && (!live.localFile || live.localFile->id != seed.localFile->id
                    || live.localFile->placementVersion != seed.localFile->placementVersion)))
                return finishQueueRequest(request);
            std::erase_if(prepared.result, [&](const Track &track) {
                return track.hasServiceSource() || track.path == seed.path || track.missing
                    || sources.trackFlag(track, Database::TrackFlag::NeverRadio);
            });
            if (prepared.result.empty()) {
                const int tailIdx = m_player->continuationSeedIndex();
                m_exhaustedTail = (tailIdx >= 0 && tailIdx < static_cast<int>(m_player->queue().size()))
                    ? m_player->queue()[static_cast<std::size_t>(tailIdx)].queueOccurrenceId
                    : seed.queueOccurrenceId;
                m_exhaustedSeed = seed.queueOccurrenceId;
                m_exhaustedOrigin = "local";
            }
            if (m_queueSession) m_queueSession->beginGeneratedBatch("autoplay", false);
            std::vector<Track> qtResult(prepared.result.begin(), prepared.result.end());
            appendContinuation(std::move(qtResult), true);
            finishQueueRequest(request);
        });
}

muzaiten::native::Json AppCore::installServiceRadio(std::vector<Track> tracks, std::string seedPath,
                                                    const ExtensionCatalogue::Session &session,
                                                    std::optional<DynamicQueueContinuation> cursor,
                                                    const std::string &actor)
{
    using muzaiten::native::Json;
    if (tracks.empty() || m_shutdownStarted) return Json{{"error", "Empty radio"}};
    if (m_pendingRadioStart) {
        discardPendingRadioStart(/*emitEvent=*/true, /*closeStashedCatalogue=*/!cursor.has_value());
    }
    muzaiten::native::ScopedValueRollback setting(m_settingDynamicQueue, true);
    clearDynamicQueueContinuation();
    const std::string seedPathStd = seedPath;
    const Track current = m_player->currentTrack();
    const bool keep = m_playback->hasSource() && m_playback->state() != PlaybackBackend::State::Stopped
        && (current.path == seedPathStd || current.path == tracks.front().path)
        && (m_extensions->readyTrackSession(current, "radio") == session
            || m_extensions->readyTrackSession(current, "catalogue") == session);
    Json receipt = Json::object();
    if (keep) {
        if (!m_queueSession->detachObservedQueue())
            return Json{{"error", "Could not save the playlist draft."}};
        stopRadio();
        m_queueSession->pushQueueSnapshotToBacklog(
            m_queueSession->captureCurrentQueueSnapshot("radio"));
        m_player->clearKeepingCurrent(actor);
        std::erase_if(tracks, [&](const Track &track) { return track.path == current.path; });
        m_queueSession->beginGeneratedBatch("radio", true);
        appendContinuation(std::move(tracks), true);
    } else {
        receipt = submitQueueTracks(tracks, QueuePlacement::Replace, true, 0, actor);
        std::vector<std::string> ids;
        for (const auto &row : m_player->queue())
            if (row.path != seedPathStd) ids.push_back(row.queueOccurrenceId);
        m_queueSession->beginGeneratedBatch("radio", true);
        m_queueSession->markGenerated(ids);
    }
    if (cursor && !m_player->queue().empty()) {
        cursor->continuationId = ++m_dynamicQueueContinuationSerial;
        cursor->tail = m_player->queue().back().queueOccurrenceId;
        m_dynamicQueueContinuation = std::move(cursor);
    }
    startRadioAutoplay();
    dynamicQueueStateChanged();
    receipt["status"] = ipcStatus();
    receipt["revision"] = static_cast<int64_t>(m_player->queueRevision());
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
    return receipt;
}

muzaiten::native::Json AppCore::startServiceRadioQueue(const ExtensionCatalogue::Session &session, const Track &seed,
                                                       const ExtensionRadioPage &page, const std::string &actor)
{
    using muzaiten::native::Json;
    if (page.accountPin != session.connection.id)
        return Json{{"error", "Radio account changed"}};
    auto receipt = installServiceRadio(page.tracks, seed.path, session, {}, actor);
    if (!muzaiten::native::hasField(receipt, "error") && !m_player->queue().empty()) {
        const auto tail = m_player->queue().back().queueOccurrenceId;
        if (!page.nextCursor.empty())
            m_serviceRadio = ServiceRadioContinuation{session, page.sessionId, page.nextCursor, tail};
        else {
            m_exhaustedTail = tail;
            m_exhaustedSeed = tail;
            m_exhaustedOrigin = "extension:" + session.extension;
        }
        dynamicQueueStateChanged();
        receipt["status"] = ipcStatus();
    }
    return receipt;
}

bool AppCore::radioStartPending() const
{
    return m_pendingRadioStart && m_pendingRadioStart->state == "pending";
}

void AppCore::setRadioStartTimeoutMs(int timeoutMs)
{
    m_radioStartTimeoutMs = std::clamp(timeoutMs, 20, 120000);
}

muzaiten::native::Json AppCore::queueRadioStartJson() const
{
    using muzaiten::native::Json;
    if (!m_pendingRadioStart) return Json(nullptr);
    return Json{
        {"id", static_cast<std::int64_t>(m_pendingRadioStart->id)},
        {"state", m_pendingRadioStart->state},
        {"seed_occurrence_id", m_pendingRadioStart->seedOccurrenceId},
        {"source", m_pendingRadioStart->source},
        {"label", m_pendingRadioStart->label},
        {"error", m_pendingRadioStart->error},
    };
}

void AppCore::discardPendingRadioStart(bool emitEvent, bool closeStashedCatalogue, bool pushBacklog)
{
    if (!m_pendingRadioStart) return;
    auto pending = std::move(m_pendingRadioStart);
    if (m_radioStartTimer) m_radioStartTimer->stop();
    if (pending->rollback) {
        if (pending->rollback->hasObservedStash && m_queueSession) {
            m_queueSession->commitDetachedObservedStash(pending->rollback->queueSession.observed);
        }
        if (pushBacklog && m_queueSession && !pending->rollback->backlogSnapshot.empty()) {
            m_queueSession->pushQueueSnapshotToBacklog(pending->rollback->backlogSnapshot);
        }
        if (closeStashedCatalogue && pending->rollback->dynamicQueueContinuation && m_extensions) {
            m_extensions->closeCatalogue(m_dynamicQueueOwner);
        }
    }
    if (emitEvent) dynamicQueueStateChanged();
}

bool AppCore::restorePendingRadioRollback(bool emitNotice, const std::string &noticeMessage)
{
    if (!m_pendingRadioStart || !m_pendingRadioStart->rollback || !m_player) {
        discardPendingRadioStart(/*emitEvent=*/true);
        return false;
    }
    auto pending = std::move(m_pendingRadioStart);
    if (m_radioStartTimer) m_radioStartTimer->stop();
    auto rollback = std::move(*pending->rollback);

    // Drop the initial switch undo entry and restore without stamping new
    // occurrence touches so earlier undo operations remain valid.
    m_player->discardTopUndoOp(pending->undoActor, pending->initialUndoOpSeq);

    {
        muzaiten::native::ScopedValueRollback setting(m_settingDynamicQueue, true);
        std::optional<Track> liveSeed;
        for (const Track &t : m_player->queue()) {
            if (t.queueOccurrenceId == pending->seedOccurrenceId) {
                liveSeed = t;
                break;
            }
        }
        if (liveSeed) {
            for (Track &t : rollback.queue) {
                if (t.queueOccurrenceId == pending->seedOccurrenceId) {
                    t = *liveSeed;
                    break;
                }
            }
        }
        const std::string curOcc = m_player->currentOccurrenceId();
        int restoreIdx = rollback.currentIndex;
        if (!curOcc.empty()) {
            for (int i = 0; i < static_cast<int>(rollback.queue.size()); ++i) {
                if (rollback.queue[static_cast<std::size_t>(i)].queueOccurrenceId == curOcc) {
                    restoreIdx = i;
                    break;
                }
            }
        }
        m_player->resetQueue(rollback.queue, restoreIdx, rollback.playNextInsertIndex,
                             PlayerCore::QueueResetIntent::DerivedEdit, {},
                             /*recordUndo=*/false, /*touchOccurrences=*/false);
    }

    m_serviceRadio = std::move(rollback.serviceRadio);
    m_dynamicQueueContinuation = std::move(rollback.dynamicQueueContinuation);
    m_exhaustedTail = std::move(rollback.exhaustedTail);
    m_exhaustedSeed = std::move(rollback.exhaustedSeed);
    m_exhaustedOrigin = std::move(rollback.exhaustedOrigin);
    const bool autoplayBefore = queueAutoplay();
    if (rollback.wasLocalRadioActive && !m_player->radioActive()) {
        m_radioAutoplay.reset();
    } else {
        m_radioAutoplay = rollback.radioAutoplay;
    }
    if (queueAutoplay() != autoplayBefore) {
        queueAutoplayChanged(queueAutoplay());
    }
    if (m_queueSession) {
        m_queueSession->restoreRadioRollbackStash(rollback.queueSession);
    }
    dynamicQueueStateChanged();
    if (emitNotice && !noticeMessage.empty()) {
        notice(noticeMessage, 6000);
    }
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
        if (!m_shutdownStarted && m_player) maybeTopUpDynamicQueue(m_player->queueIndex());
    });
    return true;
}

void AppCore::handlePendingRadioUndoApplied(std::uint64_t opSeq)
{
    if (!m_pendingRadioStart || opSeq == 0 || opSeq != m_pendingRadioStart->initialUndoOpSeq) return;
    if (m_pendingRadioStart->state == "pending" && !m_pendingRadioStart->editedSinceStart
        && m_pendingRadioStart->rollback) {
        auto pending = std::move(m_pendingRadioStart);
        if (m_radioStartTimer) m_radioStartTimer->stop();
        auto rollback = std::move(*pending->rollback);
        m_serviceRadio = std::move(rollback.serviceRadio);
        m_dynamicQueueContinuation = std::move(rollback.dynamicQueueContinuation);
        m_exhaustedTail = std::move(rollback.exhaustedTail);
        m_exhaustedSeed = std::move(rollback.exhaustedSeed);
        m_exhaustedOrigin = std::move(rollback.exhaustedOrigin);
        const bool autoplayBefore = queueAutoplay();
        if (rollback.wasLocalRadioActive && (!m_player || !m_player->radioActive())) {
            m_radioAutoplay.reset();
        } else {
            m_radioAutoplay = rollback.radioAutoplay;
        }
        if (queueAutoplay() != autoplayBefore) {
            queueAutoplayChanged(queueAutoplay());
        }
        if (m_queueSession) {
            m_queueSession->restoreRadioRollbackStash(rollback.queueSession);
        }
        dynamicQueueStateChanged();
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
            if (!m_shutdownStarted && m_player) maybeTopUpDynamicQueue(m_player->queueIndex());
        });
        return;
    }
    discardPendingRadioStart(/*emitEvent=*/true);
}

muzaiten::native::Json AppCore::beginServiceRadioStart(const ExtensionCatalogue::Session &session, const Track &seed,
                                                       const std::string &actor)
{
    using muzaiten::native::Json;
    if (m_shutdownStarted || !m_player || !m_extensions) {
        return Json{{"error", "Extension radio is unavailable"}, {"code", "unavailable"}};
    }
    const auto media = MediaRef::fromUri(seed.path);
    if (!media) {
        return Json{{"error", "Extension radio is unavailable for this track"}, {"code", "unavailable"}};
    }
    const int seedIdx = m_player->indexOfOccurrence(seed.queueOccurrenceId);
    if (seedIdx < 0 || seedIdx >= static_cast<int>(m_player->queue().size())) {
        return Json{{"error", "Target queue occurrence was not found"}, {"code", "not-found"}};
    }

    const Track liveSeed = m_player->queue().at(static_cast<std::size_t>(seedIdx));
    PendingRadioStart::RollbackStash stash;
    std::string undoActor = actor;
    std::uint64_t initialUndoOpSeq = 0;
    bool inheritedPendingPlayOnArrival = false;
    bool inheritedUserExplicitlyStopped = false;

    // A second radio start while the prior start is still pending and unedited
    // inherits the original rollback stash (and undo entry when targeting the
    // same seed) so double-clicks never clobber the previous queue.
    const bool inheritPendingStash = m_pendingRadioStart
        && m_pendingRadioStart->state == "pending"
        && !m_pendingRadioStart->editedSinceStart
        && m_pendingRadioStart->rollback.has_value();
    if (inheritPendingStash) {
        auto prior = std::move(m_pendingRadioStart);
        if (m_radioStartTimer) m_radioStartTimer->stop();
        stash = std::move(*prior->rollback);
        undoActor = prior->undoActor;
        initialUndoOpSeq = prior->initialUndoOpSeq;
        if (prior->seedOccurrenceId == liveSeed.queueOccurrenceId && m_player->queue().size() == 1) {
            inheritedPendingPlayOnArrival = prior->pendingPlayOnArrival;
            inheritedUserExplicitlyStopped = prior->userExplicitlyStopped;
        }
        if (prior->seedOccurrenceId != liveSeed.queueOccurrenceId || m_player->queue().size() != 1) {
            muzaiten::native::ScopedValueRollback setting(m_settingDynamicQueue, true);
            const bool alreadyCurrent = (seedIdx == m_player->queueIndex());
            if (alreadyCurrent) {
                m_player->resetQueue({liveSeed}, 0, 1,
                                     PlayerCore::QueueResetIntent::DerivedEdit,
                                     actor, /*recordUndo=*/false, /*touchOccurrences=*/false);
            } else {
                m_player->playAt(seedIdx, true, false, /*explicitJump=*/true, /*userInitiated=*/true);
                const auto intent = (m_player->currentOccurrenceId() == liveSeed.queueOccurrenceId)
                    ? PlayerCore::QueueResetIntent::DerivedEdit
                    : PlayerCore::QueueResetIntent::IntentionalReplace;
                m_player->resetQueue({liveSeed}, 0, 1, intent, actor, /*recordUndo=*/false, /*touchOccurrences=*/false);
                if (intent == PlayerCore::QueueResetIntent::IntentionalReplace) {
                    m_player->playAt(0, true, false, /*explicitJump=*/true, /*userInitiated=*/true);
                }
            }
        }
    } else {
        if (m_pendingRadioStart) {
            discardPendingRadioStart(/*emitEvent=*/false, /*closeStashedCatalogue=*/true, /*pushBacklog=*/true);
        }
        stash.queue = m_player->queue();
        stash.currentIndex = m_player->queueIndex();
        stash.currentOccurrenceId = m_player->currentOccurrenceId();
        stash.playNextInsertIndex = m_player->playNextInsertIndex();
        stash.serviceRadio = m_serviceRadio;
        stash.dynamicQueueContinuation = m_dynamicQueueContinuation;
        stash.exhaustedTail = m_exhaustedTail;
        stash.exhaustedSeed = m_exhaustedSeed;
        stash.exhaustedOrigin = m_exhaustedOrigin;
        stash.radioAutoplay = m_radioAutoplay;
        stash.wasLocalRadioActive = m_player->radioActive();
        if (m_queueSession) {
            stash.backlogSnapshot = m_queueSession->captureCurrentQueueSnapshot("radio");
            stash.queueSession = m_queueSession->captureRadioRollbackStash();
            stash.hasObservedStash = stash.queueSession.hadObservedLink;
        }

        const bool alreadyCurrent = (seedIdx == m_player->queueIndex());
        {
            muzaiten::native::ScopedValueRollback setting(m_settingDynamicQueue, true);
            // Delay closeCatalogue until commit or discard so rollback stays exact.
            clearDynamicQueueContinuation();
            if (m_player->radioActive()) stopRadio();
            if (alreadyCurrent) {
                m_player->resetQueue({liveSeed}, 0, 1,
                                     PlayerCore::QueueResetIntent::DerivedEdit,
                                     actor, /*recordUndo=*/true);
            } else {
                m_player->playAt(seedIdx, true, false, /*explicitJump=*/true, /*userInitiated=*/true);
                const auto intent = (m_player->currentOccurrenceId() == liveSeed.queueOccurrenceId)
                    ? PlayerCore::QueueResetIntent::DerivedEdit
                    : PlayerCore::QueueResetIntent::IntentionalReplace;
                m_player->resetQueue({liveSeed}, 0, 1, intent, actor, /*recordUndo=*/true);
                if (intent == PlayerCore::QueueResetIntent::IntentionalReplace) {
                    m_player->playAt(0, true, false, /*explicitJump=*/true, /*userInitiated=*/true);
                }
            }
        }
        initialUndoOpSeq = m_player->lastUndoOpSeqForActor(actor);
    }

    const std::uint64_t requestId = ++m_pendingRadioStartSerial;
    auto pending = std::make_unique<PendingRadioStart>();
    pending->id = requestId;
    pending->state = "pending";
    pending->seedOccurrenceId = liveSeed.queueOccurrenceId;
    pending->seedPath = liveSeed.path;
    pending->session = session;
    pending->source = extensionDisplayName(session.extension);
    if (pending->source.empty()) pending->source = session.extension;
    pending->label = extensionRecommendationLabel(session.extension);
    if (pending->label.empty()) pending->label = "Autoplay";
    pending->undoActor = std::move(undoActor);
    pending->initialUndoOpSeq = initialUndoOpSeq;
    pending->pendingPlayOnArrival = inheritedPendingPlayOnArrival;
    pending->userExplicitlyStopped = inheritedUserExplicitlyStopped;
    pending->rollback = std::move(stash);
    m_pendingRadioStart = std::move(pending);

    if (!m_radioStartTimer) {
        m_radioStartTimer = std::make_unique<muzaiten::native::NativeTimer>(*m_loop);
        m_radioStartTimer->setSingleShot(true);
    }
    const auto alive = m_alive.token();
    m_radioStartTimer->onTimeout([this, alive, requestId] {
        if (!alive) return;
        failPendingServiceRadioStart(requestId, /*isEmpty=*/false, "Radio request timed out.");
    });
    m_radioStartTimer->start(m_radioStartTimeoutMs);

    ExtensionRadioSeed radioSeed;
    radioSeed.kind = "item";
    radioSeed.id = media->item;
    m_extensions->startExtensionRadio(
        session.extension, radioSeed, {},
        [this, alive, requestId](Async::Result<ExtensionRadioPage> result) {
            if (!alive) return;
            completePendingServiceRadioStart(requestId, std::move(result));
        },
        session.connection.id);

    dynamicQueueStateChanged();
    return Json{
        {"started", true},
        {"pending", true},
        {"request_id", static_cast<std::int64_t>(requestId)},
        {"revision", static_cast<std::int64_t>(m_player->queueRevision())},
        {"seed_occurrence_id", liveSeed.queueOccurrenceId},
        {"status", ipcStatus()},
    };
}

void AppCore::failPendingServiceRadioStart(std::uint64_t requestId, bool isEmpty, const std::string &errorDetail)
{
    if (!m_pendingRadioStart || m_pendingRadioStart->id != requestId || m_pendingRadioStart->state != "pending") {
        return;
    }
    if (m_radioStartTimer) m_radioStartTimer->stop();
    const std::string sourceName = m_pendingRadioStart->source.empty()
        ? std::string("Extension")
        : m_pendingRadioStart->source;
    const std::string restoreMsg = isEmpty
        ? std::format("{} returned no radio tracks. Previous queue restored.", sourceName)
        : std::string("Could not start radio. Previous queue restored.");
    const std::string editedMsg = isEmpty
        ? std::format("{} returned no radio tracks.", sourceName)
        : (errorDetail.empty() ? std::string("Could not load radio.") : errorDetail);

    if (!m_pendingRadioStart->editedSinceStart) {
        restorePendingRadioRollback(/*emitNotice=*/true, restoreMsg);
        return;
    }

    // Queue was edited while pending: preserve previous queue in backlog, keep
    // user edits, and expose failed state.
    if (m_pendingRadioStart->rollback) {
        if (m_pendingRadioStart->rollback->hasObservedStash && m_queueSession) {
            m_queueSession->commitDetachedObservedStash(m_pendingRadioStart->rollback->queueSession.observed);
        }
        if (m_queueSession && !m_pendingRadioStart->rollback->backlogSnapshot.empty()) {
            m_queueSession->pushQueueSnapshotToBacklog(m_pendingRadioStart->rollback->backlogSnapshot);
        }
        if (m_pendingRadioStart->rollback->dynamicQueueContinuation && m_extensions) {
            m_extensions->closeCatalogue(m_dynamicQueueOwner);
        }
        m_pendingRadioStart->rollback.reset();
    }
    m_pendingRadioStart->state = "failed";
    m_pendingRadioStart->error = editedMsg;
    dynamicQueueStateChanged();
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
        if (!m_shutdownStarted && m_player) maybeTopUpDynamicQueue(m_player->queueIndex());
    });
}

void AppCore::completePendingServiceRadioStart(std::uint64_t requestId, Async::Result<ExtensionRadioPage> result)
{
    if (m_shutdownStarted || !m_player || !m_pendingRadioStart
        || m_pendingRadioStart->id != requestId || m_pendingRadioStart->state != "pending") {
        return;
    }
    if (m_radioStartTimer) m_radioStartTimer->stop();

    if (!result.ok() || !result.value) {
        const std::string detail = result.error.message.empty()
            ? std::string("Could not load radio.")
            : result.error.message;
        failPendingServiceRadioStart(requestId, /*isEmpty=*/false, detail);
        return;
    }
    auto &page = *result.value;
    if (page.tracks.empty()) {
        failPendingServiceRadioStart(requestId, /*isEmpty=*/true, {});
        return;
    }
    if (page.accountPin != m_pendingRadioStart->session.connection.id) {
        failPendingServiceRadioStart(requestId, /*isEmpty=*/false, "Radio account changed");
        return;
    }

    const int seedIdx = m_player->indexOfOccurrence(m_pendingRadioStart->seedOccurrenceId);
    if (seedIdx < 0 || seedIdx >= static_cast<int>(m_player->queue().size())) {
        discardPendingRadioStart(/*emitEvent=*/true);
        return;
    }
    const auto liveSession = m_extensions
        ? m_extensions->readyTrackSession(m_player->queue().at(static_cast<std::size_t>(seedIdx)), "radio")
        : std::nullopt;
    if (!liveSession || *liveSession != m_pendingRadioStart->session) {
        failPendingServiceRadioStart(requestId, /*isEmpty=*/false, "Extension radio target changed");
        return;
    }

    std::unordered_set<std::string> seen;
    seen.insert(m_pendingRadioStart->seedPath);
    for (const Track &row : m_player->queue()) {
        if (!row.path.empty()) seen.insert(row.path);
    }
    std::vector<Track> tracks = std::move(page.tracks);
    std::erase_if(tracks, [&](const Track &track) {
        if (track.path.empty() || seen.contains(track.path)) return true;
        seen.insert(track.path);
        return false;
    });
    if (tracks.empty()) {
        failPendingServiceRadioStart(requestId, /*isEmpty=*/true, {});
        return;
    }

    // Commit: clear pending state before mutating/publishing so the new queue
    // revision and null queue_radio_start ship together.
    auto pending = std::move(m_pendingRadioStart);
    if (pending->rollback) {
        if (pending->rollback->hasObservedStash && m_queueSession) {
            m_queueSession->commitDetachedObservedStash(pending->rollback->queueSession.observed);
        }
        if (pending->rollback->dynamicQueueContinuation && m_extensions) {
            m_extensions->closeCatalogue(m_dynamicQueueOwner);
        }
        if (m_queueSession && !pending->rollback->backlogSnapshot.empty()) {
            m_queueSession->pushQueueSnapshotToBacklog(pending->rollback->backlogSnapshot);
        }
    }

    const int firstNewRow = static_cast<int>(m_player->queue().size());
    {
        muzaiten::native::ScopedValueRollback setting(m_settingDynamicQueue, true);
        if (m_queueSession) m_queueSession->beginGeneratedBatch("radio", true);
        startRadioAutoplay();
        appendContinuation(std::move(tracks), /*generated=*/true);
    }

    const auto &queueAfter = m_player->queue();
    if (firstNewRow >= 0 && firstNewRow < static_cast<int>(queueAfter.size())) {
        std::vector<Track> appended;
        appended.reserve(queueAfter.size() - static_cast<std::size_t>(firstNewRow));
        for (int i = firstNewRow; i < static_cast<int>(queueAfter.size()); ++i) {
            appended.push_back(queueAfter[static_cast<std::size_t>(i)]);
        }
        m_player->extendReplaceUndoOpWithInjected(pending->undoActor, pending->initialUndoOpSeq, appended);
    }

    if (!queueAfter.empty()) {
        const auto tail = queueAfter.back().queueOccurrenceId;
        if (!page.nextCursor.empty()) {
            m_serviceRadio = ServiceRadioContinuation{
                pending->session, page.sessionId, page.nextCursor, tail, false,
                pending->undoActor, pending->initialUndoOpSeq};
        } else {
            m_exhaustedTail = tail;
            m_exhaustedSeed = tail;
            m_exhaustedOrigin = "extension:" + pending->session.extension;
        }
    }
    dynamicQueueStateChanged();

    if (pending->pendingPlayOnArrival && !pending->userExplicitlyStopped
        && firstNewRow >= 0 && firstNewRow < static_cast<int>(m_player->queue().size())
        && m_playback && m_playback->state() == PlaybackBackend::State::Stopped) {
        m_player->playAt(firstNewRow, true, false, /*explicitJump=*/false, /*userInitiated=*/false);
    }
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
        if (!m_shutdownStarted && m_player) maybeTopUpDynamicQueue(m_player->queueIndex());
    });
}

muzaiten::native::Json AppCore::cancelPendingServiceRadioStart(std::optional<std::uint64_t> id)
{
    using muzaiten::native::Json;
    if (!m_pendingRadioStart) {
        return Json{
            {"cancelled", false},
            {"restored", false},
            {"revision", static_cast<std::int64_t>(m_player ? m_player->queueRevision() : 0)},
            {"status", ipcStatus()},
        };
    }
    if (id && *id != 0 && m_pendingRadioStart->id != *id) {
        return Json{
            {"cancelled", false},
            {"restored", false},
            {"revision", static_cast<std::int64_t>(m_player ? m_player->queueRevision() : 0)},
            {"status", ipcStatus()},
        };
    }
    bool restored = false;
    if (m_pendingRadioStart->state == "pending" && !m_pendingRadioStart->editedSinceStart
        && m_pendingRadioStart->rollback) {
        restored = restorePendingRadioRollback(/*emitNotice=*/false, {});
    } else {
        discardPendingRadioStart(/*emitEvent=*/true);
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
            if (!m_shutdownStarted && m_player) maybeTopUpDynamicQueue(m_player->queueIndex());
        });
    }
    return Json{
        {"cancelled", true},
        {"restored", restored},
        {"revision", static_cast<std::int64_t>(m_player ? m_player->queueRevision() : 0)},
        {"status", ipcStatus()},
    };
}

void AppCore::requestServiceRecommendations(const Track &seed, std::uint64_t request)
{
    const auto media = MediaRef::fromUri(seed.path);
    if (!m_extensions || !media) return finishQueueRequest(request);
    const auto initialSession = m_extensions->readyTrackSession(seed, "radio");
    std::string targetExtension;
    std::string targetConnectionId;
    if (initialSession) {
        if (m_serviceRadio && m_serviceRadio->session != *initialSession) {
            return finishQueueRequest(request);
        }
        targetExtension = initialSession->extension;
        targetConnectionId = initialSession->connection.id;
    } else {
        if (m_serviceRadio || !m_extensions->canStartTrackRadio(seed)) {
            return finishQueueRequest(request);
        }
        const auto routing = serviceRouting();
        const auto route = routing->routeTrack(seed, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId) {
            return finishQueueRequest(request);
        }
        targetExtension = route.extensionId;
        targetConnectionId = m_extensions->extensionUsesConnections(targetExtension)
            ? routing->artworkConnection(route)
            : std::string{};
    }
    const auto alive = m_alive.token();
    auto done = [guard = this, alive, request, initialSession, targetExtension, targetConnectionId](Async::Result<ExtensionRadioPage> result) {
        if (!alive) return;
        const auto finish = muzaiten::native::makeScopeGuard([&] { guard->finishQueueRequest(request); });
        if (!guard->acceptQueueRequest(request) || !result.ok() || !result.value) return;
        const auto &queue = guard->m_player->queue();
        const std::string seedOcc = guard->m_queueRequest->seedOccurrenceId;
        const auto seedIt = std::ranges::find(queue, seedOcc, &Track::queueOccurrenceId);
        if (seedIt == queue.end()) return;
        const auto &live = *seedIt;
        const auto liveSession = guard->m_extensions->readyTrackSession(live, "radio");
        if (!liveSession) return;
        if (initialSession) {
            if (*liveSession != *initialSession) return;
        } else if (liveSession->extension != targetExtension || liveSession->connection.id != targetConnectionId) {
            return;
        }
        const auto &session = *liveSession;
        auto &page = *result.value;
        if (page.accountPin != session.connection.id || (guard->m_serviceRadio
            && (guard->m_serviceRadio->id != page.sessionId || guard->m_serviceRadio->cursor == page.nextCursor))) return;
        std::unordered_set<std::string> existing;
        for (const auto &row : queue) existing.insert(row.path);
        std::erase_if(page.tracks, [&](const Track &track) {
            if (existing.contains(track.path)) return true;
            existing.insert(track.path);
            return false;
        });
        const std::string radioUndoActor = guard->m_serviceRadio ? guard->m_serviceRadio->undoActor : std::string{};
        const std::uint64_t radioUndoOpSeq = guard->m_serviceRadio ? guard->m_serviceRadio->undoOpSeq : 0;
        const auto before = queue.size();
        if (guard->m_queueSession) {
            guard->m_queueSession->beginGeneratedBatch(
                guard->m_serviceRadio ? "radio" : "autoplay", false);
        }
        guard->appendContinuation(std::move(page.tracks), true);
        if (radioUndoOpSeq != 0 && queue.size() > before) {
            std::vector<Track> appended;
            appended.reserve(queue.size() - before);
            for (std::size_t i = before; i < queue.size(); ++i) {
                appended.push_back(queue[i]);
            }
            guard->m_player->extendReplaceUndoOpWithInjected(radioUndoActor, radioUndoOpSeq, appended);
        }
        guard->m_serviceRadio.reset();
        if (queue.empty()) return;
        if (page.nextCursor.empty()) {
            const std::string lastOcc = queue.back().queueOccurrenceId;
            guard->m_exhaustedTail = lastOcc;
            guard->m_exhaustedOrigin = "extension:" + session.extension;
            if (guard->m_queueAutoplaySourcePref.empty()
                || guard->m_queueAutoplaySourcePref == "auto") {
                guard->m_exhaustedSeed = lastOcc;
            } else {
                std::string explicitSeedOcc = seedOcc;
                for (std::size_t i = queue.size(); i-- > 0;) {
                    const Track &row = queue[i];
                    if (!guard->isGeneratedQueueRow(row) && row.hasServiceSource()
                        && guard->extensionIdForTrack(row) == session.extension) {
                        explicitSeedOcc = row.queueOccurrenceId;
                        break;
                    }
                }
                guard->m_exhaustedSeed = explicitSeedOcc;
            }
        } else {
            guard->m_serviceRadio = ServiceRadioContinuation{session, page.sessionId, page.nextCursor,
                                                            queue.back().queueOccurrenceId, false,
                                                            radioUndoActor, radioUndoOpSeq};
            if (queue.size() == before) guard->m_serviceRadio->retryManually = true;
        }
    };
    if (m_serviceRadio) {
        m_extensions->nextExtensionRadio(targetExtension, m_serviceRadio->id, m_serviceRadio->cursor,
                                         std::move(done), targetConnectionId);
    } else {
        ExtensionRadioSeed radioSeed;
        radioSeed.kind = "item";
        radioSeed.id = media->item;
        m_extensions->startExtensionRadio(targetExtension, radioSeed, {}, std::move(done), targetConnectionId);
    }
}

void AppCore::requestCataloguePage(std::uint64_t request)
{
    using namespace ExtensionCatalogue;
    const auto cont = *m_dynamicQueueContinuation;
    Query query;
    if (cont.detailRef) query = Detail{*cont.detailRef, cont.detailKind, cont.nextCursor, cont.limit};
    else if (!cont.search.empty()) query = ExtensionCatalogue::Search{cont.search, cont.nextCursor};
    else if (!cont.destination.empty()) query = Browse{cont.destination, cont.nextCursor};
    else return finishQueueRequest(request);
    const auto alive = m_alive.token();
    auto deliver = [guard = this, alive, request, cont](Async::Result<Result> reply) {
        if (!alive) return;
        const auto finish = muzaiten::native::makeScopeGuard([&] { guard->finishQueueRequest(request); });
        if (!guard->m_queueRequest || guard->m_queueRequest->id != request || guard->m_shutdownStarted
            || !guard->m_dynamicQueueContinuation
            || guard->m_dynamicQueueContinuation->continuationId != cont.continuationId
            || guard->m_dynamicQueueContinuation->nextCursor != cont.nextCursor)
            return;
        auto &live = *guard->m_dynamicQueueContinuation;
        live.retryManually = true;
        if (!reply.ok() || !reply.value) return;
        const auto &res = *reply.value;
        if (res.session.extension != cont.extensionId || res.session.connection != cont.connection) return;
        if (!cont.observedId.empty()) {
            const auto *root = std::get_if<Item>(&res.content);
            if (res.session != cont.observedSession || !root || root->kind != SubjectKind::Playlist
                || root->source.ref != cont.detailRef) return;
        }
        const auto *page = std::get_if<Page>(&res.content);
        const auto &items = page ? page->items : res.detailItems;
        const auto next = page ? page->next : res.detailNext;
        if (next == cont.nextCursor) return;
        if (res.detailDynamic || res.collectionKind == "generated")
            live.kind = "generated";
        else if (live.kind == "unknown" && res.collectionKind == "finite")
            live.kind = "finite";
        const bool generated = live.kind == "generated";
        // A successful host read consumes its cursor. Keep finite membership
        // buffered through a transport change. Discard superseded picks.
        if (!guard->acceptQueueRequest(request)) {
            if (!generated) {
                live.bufferedPage = res;
                live.retryManually = false;
            } else if (!next.empty()) {
                live.nextCursor = next;
                live.retryManually = false;
            } else {
                guard->m_exhaustedTail = live.tail;
                guard->m_exhaustedSeed = live.tail;
                guard->m_exhaustedOrigin = "extension:" + cont.extensionId;
                guard->m_dynamicQueueContinuation.reset();
                guard->m_extensions->closeCatalogue(guard->m_dynamicQueueOwner);
            }
            return;
        }
        live.bufferedPage.reset();
        const auto routing = guard->serviceRouting();
        std::unordered_set<std::string> existing;
        if (generated) {
            for (const auto &track : guard->m_player->queue())
                existing.insert(trackFlagCacheKey(track, routing.get()));
        }
        std::vector<Track> tracks;
        std::vector<std::ptrdiff_t> sourceRows;
        for (std::ptrdiff_t row = 0; row < static_cast<std::ptrdiff_t>(items.size()); ++row) {
            const auto &item = items.at(row);
            auto track = projectTrackFromItem(cont.extensionId, cont.connection.id, routing.get(), item, true);
            if (!track) continue;
            if (generated) {
                const auto key = trackFlagCacheKey(*track, routing.get());
                if (existing.contains(key)) continue;
                existing.insert(key);
            }
            tracks.push_back(std::move(*track));
            sourceRows.push_back(row);
        }
        live.nextCursor = next;
        live.retryManually = false;
        live.consecutiveEmptyPages = tracks.empty() ? live.consecutiveEmptyPages + 1 : 0;
        const bool finite = live.kind == "finite";
        const bool empty = tracks.empty();
        if (finite && empty && !next.empty() && live.consecutiveEmptyPages >= 8) {
            muzaiten::native::logWarnf("Stopping finite queue continuation for %s after %d consecutive empty pages",
                                       (cont.extensionId).c_str(), live.consecutiveEmptyPages);
            live.retryManually = true;
            live.consecutiveEmptyPages = 0;
        }
        if (generated && empty) live.retryManually = true;
        const bool automatic = guard->m_queueRequest->automatic;
        const bool follow = finite && empty && !next.empty() && !live.retryManually;
        if (generated && guard->m_queueSession) {
            guard->m_queueSession->beginGeneratedBatch("autoplay", false);
        }
        const int insertAt = finite ? guard->finiteContinuationInsertIndex(live) : -1;
        const auto ids = guard->appendContinuation(std::move(tracks), generated, insertAt);
        if (!guard->m_dynamicQueueContinuation || guard->m_player->queue().empty()
            || !guard->m_queueRequest || guard->m_queueRequest->id != request) return;
        if (!generated) {
            if (live.finiteOccurrences.empty() && !live.tail.empty()) {
                live.finiteOccurrences.insert(live.tail);
            }
            for (const std::string &occId : ids) {
                if (!occId.empty()) live.finiteOccurrences.insert(occId);
            }
        }
        if (finite && !cont.observedRevision.empty()) {
            const auto accepted = guard->m_queueSession->appendObservedPage(
                ObservedPlaylists(guard->m_stores.profile()), cont.observedId, cont.observedRevision,
                catalogueObservation(res), ids, sourceRows);
            if (!guard->m_dynamicQueueContinuation || !guard->m_queueRequest || guard->m_queueRequest->id != request) return;
            live.observedRevision = accepted;
        } else if (!generated) {
            // Never splice a later page across a gap in the source evidence.
            live.observedRevision.clear();
            if (guard->m_queueSession->hasObservedLink()) guard->m_queueSession->markDetours(ids);
        }
        if (finite) {
            const int lastFinite = guard->lastFiniteOccurrenceIndex(live);
            live.tail = lastFinite >= 0
                ? guard->m_player->queue()[static_cast<std::size_t>(lastFinite)].queueOccurrenceId
                : guard->m_player->queue().back().queueOccurrenceId;
        } else {
            live.tail = guard->m_player->queue().back().queueOccurrenceId;
        }
        if (next.empty()) {
            if (generated) {
                guard->m_exhaustedTail = live.tail;
                guard->m_exhaustedSeed = live.tail;
                guard->m_exhaustedOrigin = "extension:" + cont.extensionId;
            }
            guard->m_dynamicQueueContinuation.reset();
            guard->m_extensions->closeCatalogue(guard->m_dynamicQueueOwner);
        }
        if (follow || (automatic && finite && next.empty())) {
            muzaiten::native::postGuarded(*guard->m_loop, alive, [guard, follow, contId = cont.continuationId, next, automatic,
                                          revision = guard->m_player->queueRevision()] {
                if (guard->m_shutdownStarted) return;
                if (follow) {
                    if (guard->m_dynamicQueueContinuation
                        && guard->m_dynamicQueueContinuation->continuationId == contId
                        && guard->m_dynamicQueueContinuation->nextCursor == next) {
                        guard->requestQueueContinuation(automatic);
                    }
                } else if (guard->m_player->queueRevision() == revision) {
                    guard->maybeTopUpDynamicQueue(guard->m_player->queueIndex());
                }
            });
        }
    };
    if (cont.bufferedPage) {
        // An intervening local append can put a different source at the tail.
        const std::string contConnStd = cont.connection.id;
        if (!std::ranges::any_of(m_player->queue(), [&](const Track &track) {
            if (!cont.finiteOccurrences.empty()
                && !cont.finiteOccurrences.contains(track.queueOccurrenceId)) {
                return false;
            }
            return track.hasServiceSource() && track.extensionConnectionId == contConnStd
                && m_extensions->readyTrackSession(track, "catalogue") == cont.bufferedPage->session;
        })) return finishQueueRequest(request);
        deliver({0, 0, Async::Status::Ok, cont.bufferedPage, {}});
    } else {
        m_extensions->requestCatalogue(m_dynamicQueueOwner, cont.extensionId, cont.connection,
                                       std::move(query), std::move(deliver));
    }
}

void AppCore::editPortableAnnotation(const Track &track, std::string recording, const std::string &preference,
    int rating, AnnotationReply reply, std::optional<muzaiten::QueueRevision::Fence> queueRevision)
{
    using namespace muzaiten::domain;
    using muzaiten::native::Json;
    namespace nj = muzaiten::native;
    const auto reject = [reply](const std::string &why) { reply(Json{{"error", why}}); };
    if (!m_catalogueOwner || !m_selectedHistory) return reject("Core annotations are unavailable");
    const auto stillCurrent = [queueRevision] { return !queueRevision || queueRevision->stillCurrent(); };
    if (!stillCurrent()) return reject("Queue revision is stale or invalid");
    if (preference.empty() && recording.empty() && track.localFile && !track.localFile->adHoc) {
        m_ratingSyncService->applyIsolatedRating(track, rating, [this, reply, reject, track](RatingEditAck result) {
            if (!result.error.empty()) return reject(result.error);
            Json receipt{
                {"id", result.edit},
                {"file", result.file},
                {"recording", result.recording},
                {"value", result.rating < 0 ? Json(nullptr) : Json(result.rating)},
            };
            if (!track.path.empty()) receipt["path"] = TrackJson::publicPath(track.path);
            if (!track.extensionConnectionId.empty())
                receipt["extension_connection_id"] = track.extensionConnectionId;
            reply(Json{{"status", ipcStatus()}, {"ratingEdit", std::move(receipt)}});
        }, "ipc", stillCurrent);
        return;
    }

    const bool isRating = preference.empty();
    const auto finish = [this, reply, reject, isRating, rating, preference]
        (const Track &target, const std::string &subject, const std::optional<ExtensionTrackOwnerKey> &owner,
         std::string id, std::string error) {
        if (!error.empty()) return reject(error);
        if (!isRating) {
            if (m_player != nullptr) {
                m_player->updateTrackPreference(target.path, preference, subject, owner);
            }
            propagatePreferenceToExtension(target, subject, preference, /*playbackCheckOnly=*/false);
        } else {
            if (m_player != nullptr && !target.path.empty()) {
                m_player->updateTrackRating(target.path, rating, rating >= 0, /*useFileFallback=*/false,
                                            subject, owner);
            }
            if (m_runtimeIpcV2 != nullptr) {
                m_runtimeIpcV2->notifyRatingChanged(target.path, rating, subject,
                                                    target.extensionConnectionId);
            }
        }
        const Json value = isRating ? (rating < 0 ? Json(nullptr) : Json(rating))
            : (preference == "clear" ? Json(nullptr) : Json(preference));
        Json receipt{
            {"id", id},
            {isRating ? "recording" : "subject", subject},
            {"value", value},
        };
        if (!target.path.empty()) receipt["path"] = TrackJson::publicPath(target.path);
        if (!target.extensionConnectionId.empty())
            receipt["extension_connection_id"] = target.extensionConnectionId;
        reply(Json{{"status", ipcStatus()},
            {isRating ? "ratingEdit" : "preferenceEdit", std::move(receipt)}});
    };

    Track target = track;
    if (recording.empty() && target.localCatalogue) recording = target.localCatalogue->recording;
    if (!recording.starts_with("recording_")
        && (target.hasServiceSource() || MediaRef::fromUri(target.path).has_value())) {
        auto prepared = prepareExtensionAdmission(std::move(target));
        if (!stillCurrent()) return reject("Queue revision is stale or invalid");
        if (!prepared) return reject(prepared.error());
        if (prepared->command) {
            auto command = std::move(*prepared->command);
            prepared->command.reset();
            const auto owner = prepared->owner;
            m_ratingSyncService->admitAndEditPersonalAnnotation(std::move(command), preference, rating,
                owner, std::move(queueRevision), [this, finish, reject, prepared = std::move(*prepared)]
                (std::string id, CoreResult<CoreCommandOutcome> result) mutable {
                    if (!result) return reject(result.error().detail);
                    assert(result->observation);
                    const auto &obs = *result->observation;
                    const auto core = CoreStore::open(m_selectedHistory->corePath());
                    assignExtensionIdentity(prepared.track, core ? &*core : nullptr, obs.subject, obs.listing);
                    patchAdmittedExtensionTrack(prepared);
                    finish(prepared.track, prepared.track.localCatalogue->recording,
                           prepared.owner, std::move(id), {});
                });
            return;
        }
        patchAdmittedExtensionTrack(*prepared);
        target = std::move(prepared->track);
        recording = target.localCatalogue->recording;
    }
    if (!recording.starts_with("recording_"))
        return reject("Select an accepted Core recording");
    const auto ownerKey = target.hasServiceSource()
        ? extensionTrackOwnerKey(target, serviceRouting().get())
        : std::nullopt;
    m_ratingSyncService->editPersonalAnnotation(recording, preference, rating, {},
        [finish, target, recording, ownerKey](std::string id, std::string error) {
            finish(target, recording, ownerKey, std::move(id), std::move(error));
        }, ownerKey, std::move(queueRevision));
}

