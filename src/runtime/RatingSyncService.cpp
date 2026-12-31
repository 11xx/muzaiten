#include "runtime/RatingSyncService.h"

#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/Utf8.h"
#include "player/PlayerCore.h"
#include "runtime/CoreRatingWorker.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <format>
#include <unordered_set>
#include <utility>

namespace {

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

constexpr std::size_t kMaxFlushInFlight = 4;
constexpr int kMaxFlushBusyRetries = 40;

std::vector<std::string> sortedHeadIds(const muzaiten::domain::AnnotationView &view)
{
    std::vector<std::string> ids;
    ids.reserve(view.heads.size());
    for (const auto &head : view.heads) ids.push_back(head.id);
    std::ranges::sort(ids);
    return ids;
}

bool flushEditEquivalent(const muzaiten::domain::PersonalView &view, const RatingSyncService::PendingFlushEdit &item)
{
    using muzaiten::domain::PersonalState;
    using muzaiten::domain::Preference;
    if (item.isPreference) {
        if (item.preference == "like")
            return view.preference.state == PersonalState::Set && view.preference.value == Preference::Like;
        if (item.preference == "dislike")
            return view.preference.state == PersonalState::Set && view.preference.value == Preference::Dislike;
        return view.preference.state == PersonalState::Cleared || view.preference.state == PersonalState::Unobserved;
    }
    if (item.rating >= 0) {
        return view.active.state == PersonalState::Set && view.active.score
            && static_cast<int>(*view.active.score) == item.rating;
    }
    return view.active.state == PersonalState::Cleared
        || (view.active.state == PersonalState::Unobserved && item.track.rating0To100 < 0);
}

std::optional<muzaiten::domain::AnnotationValue> personalAnnotationValue(std::string_view preference, int rating)
{
    using namespace muzaiten::domain;
    if (preference.empty()) {
        if (rating < -1 || rating > 100) return std::nullopt;
        return RatingEdit{rating < 0 ? std::nullopt : std::optional(static_cast<unsigned>(rating))};
    }
    if (preference == "like") return PreferenceEdit{Preference::Like};
    if (preference == "dislike") return PreferenceEdit{Preference::Dislike};
    if (preference == "clear") return PreferenceEdit{};
    return std::nullopt;
}

} // namespace

RatingSyncService::RatingSyncService(StoreFile databasePath, Database &database, PlayerCore &player, bool isolated)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_isolated(isolated)
    , m_databasePath(std::move(databasePath))
    , m_database(database)
    , m_player(player)
{
}

RatingSyncService::~RatingSyncService()
{
    m_alive.invalidate();
    if (m_thread.joinable()) m_thread.join();
    m_coreReadPool.waitForIdle();
    assert(!running());
}

bool RatingSyncService::running() const
{
    return m_worker != nullptr || m_activeCoreReads > 0 || m_activeCoreCommits > 0 || !m_flushQueue.empty()
        || m_flushRetryScheduled || (m_publication && m_publication->running());
}

std::uint64_t RatingSyncService::publicationPasses() const
{
    return m_publication ? m_publication->passes() : 0;
}

void RatingSyncService::maybeEmitStopped()
{
    if (m_stopping && !m_stoppedEmitted && !running()) {
        m_stoppedEmitted = true;
        stopped(shutdownClean());
    }
}

void RatingSyncService::recordFlushFailure(const std::string &subject, bool isPreference, const std::string &error)
{
    m_failedFlushEdits.push_back({subject, isPreference,
        error.empty() ? std::string("Pending rating or preference edit could not be saved") : error});
}

void RatingSyncService::eraseUnackedFailure(std::uint64_t editToken)
{
    if (editToken == 0) return;
    const auto it = m_unackedEditFailures.find(editToken);
    if (it == m_unackedEditFailures.end()) return;
    m_unackedFailureOrder.erase(it->second.orderIt);
    m_unackedEditFailures.erase(it);
}

void RatingSyncService::recordTrackedEditOutcome(std::uint64_t editToken, const std::string &subject, bool isPreference,
    const std::string &error, bool allowDuringShutdown)
{
    if (editToken != 0) m_activeTrackedTokens.erase(editToken);
    if (error.empty()) {
        if (editToken != 0) {
            eraseUnackedFailure(editToken);
            m_shutdownWatchedTokens.erase(editToken);
            m_supersededTokens.erase(editToken);
        }
        return;
    }
    if (allowDuringShutdown) return;
    if (editToken != 0 && m_supersededTokens.erase(editToken) > 0) {
        m_shutdownWatchedTokens.erase(editToken);
        eraseUnackedFailure(editToken);
        return;
    }
    const bool watched = editToken != 0 && m_shutdownWatchedTokens.erase(editToken) > 0;
    if (watched || m_stopping) {
        eraseUnackedFailure(editToken);
        recordFlushFailure(subject, isPreference, error);
        return;
    }
    if (editToken != 0) {
        eraseUnackedFailure(editToken);
        m_unackedFailureOrder.push_back(editToken);
        const auto orderIt = std::prev(m_unackedFailureOrder.end());
        m_unackedEditFailures.emplace(editToken, UnackedEditFailure{
            {
                subject,
                isPreference,
                error.empty() ? std::string("Pending rating or preference edit could not be saved") : error,
            },
            orderIt,
        });
        constexpr std::size_t kMaxUnackedFailures = 4096;
        while (m_unackedEditFailures.size() > kMaxUnackedFailures && !m_unackedFailureOrder.empty()) {
            eraseUnackedFailure(m_unackedFailureOrder.front());
        }
    }
}

void RatingSyncService::acknowledgeEditFailure(std::uint64_t editToken)
{
    eraseUnackedFailure(editToken);
}

RatingSyncService::TrackedTokenCounts RatingSyncService::trackedTokenCounts() const
{
    return {
        m_activeTrackedTokens.size(),
        m_unackedEditFailures.size(),
        m_unackedFailureOrder.size(),
        m_shutdownWatchedTokens.size(),
        m_supersededTokens.size(),
    };
}

void RatingSyncService::setLocalSource(bool local) { m_local = local; }

void RatingSyncService::bindCoreOwner(muzaiten::domain::DomainCoordinator &owner)
{
    assert(m_isolated);
    m_coreOwner = &owner;
    m_coreOwnerAlive = owner.aliveToken();
    m_publicationConns.clear();
    m_publication = std::make_unique<CoreRatingWorker>(owner);
    const auto alive = m_alive.token();
    m_publicationConns.push_back(m_publication->notice.connectScoped(alive, [this](std::string msg, int ms) {
        notice(std::move(msg), ms);
    }));
    m_publicationConns.push_back(m_publication->changed.connectScoped(alive, [this] {
        queueChanged();
    }));
    m_publicationConns.push_back(m_publication->stopped.connectScoped(alive, [this] {
        maybeEmitStopped();
    }));
}

void RatingSyncService::startCoreRatingWorker()
{
    if (m_publication && !m_stopping) m_publication->wake();
}

void RatingSyncService::selectTrackForRating(std::string path, std::function<void(Track, std::string)> reply)
{
    using namespace muzaiten::domain;
    if (!hasCoreOwner() || m_stopping || !m_local || !muzaiten::native::isValidUtf8(path)) {
        reply({}, "The local file cannot be selected");
        return;
    }
    auto track = std::make_shared<Track>();
    track->path = path;
    auto read = m_coreOwner->readPair(m_alive.token(), [path = std::move(path), track]
        (const PairedRead &snapshot, const auto &) -> CoreResult<void> {
        auto selection = snapshot.core.ratingSelection(path);
        if (!selection) return std::unexpected(selection.error());
        if (*selection) {
            const auto &selected = **selection;
            auto capture = snapshot.core.currentFileCapture(selected.file);
            if (!capture) return std::unexpected(capture.error());
            const auto native = scanPathWitness(path);
            if (*capture && native && scanWitnessMatchesPersisted((*capture)->witness, native)
                && (*capture)->version == selected.version) {
                const auto &current = **capture;
                const auto metadata = MetadataBlob::decodeChecked(
                    std::span<const std::uint8_t>(current.archive.data(), current.archive.size()),
                    current.archiveSize, 256 * 1024);
                if (metadata) {
                    const auto firstTag = [&](const char *key) -> std::string {
                        const auto it = metadata->tags.find(key);
                        return (it != metadata->tags.end() && !it->second.empty())
                            ? it->second.front()
                            : std::string{};
                    };
                    track->title = firstTag("TITLE");
                    track->albumTitle = firstTag("ALBUM");
                    track->localFile = LocalFileIdentity{selected.file, selected.version, *native};
                    auto &identity = track->localCatalogue.emplace();
                    identity.recording = selected.recording;
                    identity.observedRecording = current.recording;
                    if (const auto group = snapshot.core.canonical(AliasRelation::SameAs, selected.recording))
                        identity.canonicalRecording = group->canonical;
                    else
                        identity.canonicalRecording = identity.recording;
                    return {};
                }
            }
        }
        return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "The file needs a current accepted capture"});
    }, [track, reply](CoreResult<PairedCut> result) {
        if (!result) return reply({}, result.error().detail);
        reply(std::move(*track), {});
    });
    if (!read) reply({}, read.error().detail);
}

void RatingSyncService::applyIsolatedRating(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
    std::string surface, std::function<bool()>, std::optional<std::vector<std::string>> expectedHeads,
    std::string expectedSubject, bool immediateRead, std::uint64_t editToken)
{
    applyIsolatedRatingInternal(track, rating, std::move(reply), std::move(surface), std::move(expectedHeads),
        std::move(expectedSubject), immediateRead, /*allowDuringShutdown=*/false, nullptr, editToken);
}

struct RatingSyncService::PreparedRating {
    struct Value {
        std::optional<muzaiten::domain::RatingSelection> selected;
        std::optional<unsigned> previous;
    };
    muzaiten::domain::CoreResult<Value> result;
};

struct RatingSyncService::LocalRatingAttempt {
    muzaiten::domain::CorePath corePath;
    std::string path;
    LocalFileIdentity held;
    std::string recording;
    Track track;
    int rating = -1;
    std::string surface;
    std::optional<std::vector<std::string>> expectedHeads;
    std::function<void(RatingEditAck)> reply;
    std::uint64_t editToken = 0;
};

std::shared_ptr<RatingSyncService::PreparedRating> RatingSyncService::prepareLocalRating(
    const LocalRatingAttempt &attempt)
{
    using namespace muzaiten::domain;
    const auto finish = [](CoreResult<PreparedRating::Value> value) {
        return std::make_shared<PreparedRating>(PreparedRating{std::move(value)});
    };
    const auto core = CoreStore::open(attempt.corePath);
    if (!core) return finish(std::unexpected(core.error()));
    auto selection = core->ratingSelection(attempt.path);
    if (!selection) return finish(std::unexpected(selection.error()));
    PreparedRating::Value prepared;
    if (*selection) {
        auto &current = **selection;
        const auto liveWitness = scanPathWitness(attempt.path);
        const bool witnessCurrent = [&] {
            if (!liveWitness) return false;
            if (current.version == attempt.held.placementVersion)
                return scanWitnessMatchesPersisted(attempt.held.observed, *liveWitness)
                    && (!current.selectedSource || scanWitnessMatchesPersisted(*current.selectedSource, *liveWitness));
            if (current.version < attempt.held.placementVersion) return false;
            if (!current.selectedSource || !scanWitnessMatchesPersisted(*current.selectedSource, *liveWitness)) return false;
            const auto published = core->isRatingPublicationSuccessor(
                current.file, attempt.held.observed, *liveWitness);
            return published && *published;
        }();
        if (current.file != attempt.held.id || !witnessCurrent)
            return finish(std::unexpected(CoreError{CoreErrorCode::StaleRevision, "This file changed since the library read it. Scan the library, then rate it."}));
        if (!attempt.recording.empty()) {
            const auto group = core->canonical(AliasRelation::SameAs, attempt.recording);
            if (!group) return finish(std::unexpected(group.error()));
            if (!std::ranges::binary_search(group->members, current.recording))
                return finish(std::unexpected(CoreError{CoreErrorCode::StaleRevision, "The selected recording binding changed"}));
        }
        current.selectedSource = *liveWitness;
        const std::array subjects{current.recording};
        if (const auto views = core->personalViews(current.listener, subjects); views && !views->empty())
            prepared.previous = views->front().active.score;
        prepared.selected = std::move(current);
    }
    return finish(std::move(prepared));
}

void RatingSyncService::submitPreparedRating(std::shared_ptr<LocalRatingAttempt> attempt,
    std::shared_ptr<PreparedRating> prepared, bool retried, bool *syncBusy, bool allowDuringShutdown)
{
    using namespace muzaiten::domain;
    const auto reject = [this, &attempt, allowDuringShutdown](std::string error) {
        const std::string subject = !attempt->recording.empty()
            ? attempt->recording
            : attempt->track.path;
        recordTrackedEditOutcome(attempt->editToken, subject, false, error, allowDuringShutdown);
        if (attempt->reply) attempt->reply({std::move(error), {}, {}, {}, -1, {}});
    };
    if (!prepared || !prepared->result) {
        reject(prepared ? prepared->result.error().detail
                        : std::string("Core recording rating is unavailable"));
        return;
    }
    if (!prepared->result->selected || !hasCoreOwner()) {
        reject("The library has no current reading of this file. Scan the library, then rate it.");
        return;
    }
    const auto selected = std::make_shared<RatingSelection>(std::move(*prepared->result->selected));
    const auto previous = prepared->result->previous;
    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    const auto at = nowEpochMs();
    const RatingEdit value{attempt->rating < 0 ? std::nullopt : std::optional(static_cast<unsigned>(attempt->rating))};
    const auto subject = attempt->recording.empty() ? std::nullopt : std::optional<std::string>(attempt->recording);
    ++m_activeCoreCommits;
    auto sent = m_coreOwner->submit(m_alive.token(), {id, EditLocalRating{*selected, at, value, attempt->expectedHeads, subject}, {}},
        [this, attempt, selected, previous, id, retried, allowDuringShutdown]
            (CoreResult<CoreCommandOutcome> saved) mutable {
            assert(m_activeCoreCommits > 0);
            --m_activeCoreCommits;
            if (!saved) {
                // Retry once if a concurrent rating tag publication advanced the
                // placement version between the Core-only pre-read and commit.
                if (!retried && hasCoreOwner()
                    && saved.error().code == CoreErrorCode::StaleRevision
                    && saved.error().detail != "Personal annotations changed before the edit"
                    && saved.error().detail != "The selected recording binding changed") {
                    auto refreshed = prepareLocalRating(*attempt);
                    if (refreshed && refreshed->result && refreshed->result->selected
                        && refreshed->result->selected->version > selected->version) {
                        submitPreparedRating(std::move(attempt), std::move(refreshed), true, nullptr, allowDuringShutdown);
                        pumpFlushQueue();
                        maybeEmitStopped();
                        return;
                    }
                }
                const std::string &detail = saved.error().detail;
                const std::string failedSubject = !attempt->recording.empty()
                    ? attempt->recording
                    : attempt->track.path;
                recordTrackedEditOutcome(attempt->editToken, failedSubject, false, detail, allowDuringShutdown);
                if (attempt->reply) attempt->reply({detail, {}, {}, {}, -1, {}});
                pumpFlushQueue();
                maybeEmitStopped();
                return;
            }
            recordTrackedEditOutcome(attempt->editToken, {}, false, {}, allowDuringShutdown);
            if (!saved->replayed && !saved->revisions.empty()) {
                const int explicitScore = previous ? static_cast<int>(*previous) : Rating::unset;
                const int effectiveScore = previous ? explicitScore : attempt->track.effectiveRating0To100;
                ratingEvent({attempt->track, previous.has_value(), explicitScore, effectiveScore,
                    attempt->rating, attempt->surface, saved->revisions.front()});
            }
            const auto &displayPath = attempt->track.path;
            if (scanPathWitness(displayPath) == selected->selectedSource) {
                m_player.updateTrackRating(displayPath, attempt->rating, attempt->rating >= 0, /*useFileFallback=*/false,
                                           selected->recording);
                ratingChanged(displayPath, attempt->rating, attempt->rating >= 0);
            }
            queueChanged();
            startCoreRatingWorker();
            if (attempt->reply) {
                attempt->reply({{}, id, selected->file, selected->recording, attempt->rating, std::move(saved->revisions)});
            }
            pumpFlushQueue();
            maybeEmitStopped();
        });
    if (!sent) {
        assert(m_activeCoreCommits > 0);
        --m_activeCoreCommits;
        if (syncBusy && sent.error().code == CoreErrorCode::Busy) {
            if (attempt->editToken != 0) m_activeTrackedTokens.erase(attempt->editToken);
            *syncBusy = true;
            return;
        }
        reject(sent.error().detail);
    }
}

void RatingSyncService::applyIsolatedRatingInternal(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
    std::string surface, std::optional<std::vector<std::string>> expectedHeads,
    std::string expectedSubject, bool immediateRead, bool allowDuringShutdown, bool *busyOut, std::uint64_t editToken)
{
    using namespace muzaiten::domain;
    if (busyOut) *busyOut = false;
    if (!allowDuringShutdown && editToken != 0) m_activeTrackedTokens.insert(editToken);
    const std::string fallbackSubject = !expectedSubject.empty() ? expectedSubject : track.path;
    const auto reject = [this, reply, editToken, fallbackSubject, allowDuringShutdown](std::string error) {
        recordTrackedEditOutcome(editToken, fallbackSubject, false, error, allowDuringShutdown);
        if (reply) reply({std::move(error), {}, {}, {}, -1, {}});
    };
    if ((!allowDuringShutdown && m_stopping) || !hasCoreOwner() || rating < -1 || rating > 100) {
        reject("Core recording rating is unavailable");
        return;
    }
    if (!track.localFile || !muzaiten::native::isValidUtf8(track.path)) {
        reject("Select the current file before editing its rating");
        return;
    }

    auto attempt = std::make_shared<LocalRatingAttempt>(LocalRatingAttempt{
        m_coreOwner->ratingCorePath(),
        track.path,
        *track.localFile,
        !expectedSubject.empty()
            ? expectedSubject
            : (track.localCatalogue ? track.localCatalogue->recording : std::string{}),
        track,
        rating,
        std::move(surface),
        std::move(expectedHeads),
        std::move(reply),
        editToken,
    });

    if (immediateRead) {
        auto prepared = prepareLocalRating(*attempt);
        submitPreparedRating(std::move(attempt), std::move(prepared), false, busyOut, allowDuringShutdown);
        if (!busyOut) maybeEmitStopped();
        return;
    }
    ++m_activeCoreReads;
    const auto alive = m_alive.token();
    auto *loop = m_loop;
    m_coreReadPool.submitDetached([this, loop, alive, attempt = std::move(attempt), allowDuringShutdown]() mutable {
        auto prepared = prepareLocalRating(*attempt);
        if (!alive.alive()) return;
        muzaiten::native::postGuarded(*loop, alive,
            [this, attempt = std::move(attempt), prepared = std::move(prepared), allowDuringShutdown]() mutable {
            assert(m_activeCoreReads > 0);
            --m_activeCoreReads;
            submitPreparedRating(std::move(attempt), std::move(prepared), false, nullptr, allowDuringShutdown);
            pumpFlushQueue();
            maybeEmitStopped();
        });
    });
}

void RatingSyncService::editPersonalAnnotation(std::string subject, const std::string &preference, int rating,
    std::optional<std::vector<std::string>> expectedHeads, std::function<void(std::string, std::string)> reply,
    std::optional<ExtensionTrackOwnerKey> ownerKey, std::optional<muzaiten::QueueRevision::Fence> queueRevision)
{
    editPersonalAnnotationInternal(std::move(subject), preference, rating, std::move(expectedHeads),
        [reply = std::move(reply)](std::string id, std::vector<std::string>, std::string error) {
            reply(std::move(id), std::move(error));
        }, /*allowDuringShutdown=*/false, nullptr, 0, std::move(ownerKey), std::move(queueRevision));
}

void RatingSyncService::editPersonalAnnotation(std::string subject, const std::string &preference, int rating,
    std::optional<std::vector<std::string>> expectedHeads,
    std::function<void(std::string, std::vector<std::string>, std::string)> reply, std::uint64_t editToken,
    std::optional<ExtensionTrackOwnerKey> ownerKey)
{
    editPersonalAnnotationInternal(std::move(subject), preference, rating, std::move(expectedHeads),
        std::move(reply), /*allowDuringShutdown=*/false, nullptr, editToken, std::move(ownerKey));
}

void RatingSyncService::editPersonalAnnotationInternal(std::string subject, const std::string &preference, int rating,
    std::optional<std::vector<std::string>> expectedHeads,
    std::function<void(std::string, std::vector<std::string>, std::string)> reply,
    bool allowDuringShutdown, bool *busyOut, std::uint64_t editToken,
    std::optional<ExtensionTrackOwnerKey> ownerKey, std::optional<muzaiten::QueueRevision::Fence> queueRevision)
{
    using namespace muzaiten::domain;
    if (busyOut) *busyOut = false;
    if (!allowDuringShutdown && editToken != 0) m_activeTrackedTokens.insert(editToken);
    const bool isRating = preference.empty();
    const bool isPreference = !isRating;
    const auto reject = [this, reply, editToken, subject, isPreference, allowDuringShutdown](const std::string &why) {
        recordTrackedEditOutcome(editToken, subject, isPreference, why, allowDuringShutdown);
        reply({}, {}, why);
    };
    if (!hasCoreOwner() || (!allowDuringShutdown && m_stopping))
        return reject("Core annotations are unavailable");
    if (subject.empty()) return reject("Select an accepted Core subject");
    const auto core = CoreStore::open(m_coreOwner->ratingCorePath());
    if (!core) return reject("Core recordings are unavailable");
    const auto installation = core->installation();
    const auto held = core->find(subject);
    if (!installation || !held || !*held
        || ((*held)->kind != "recording" && !(isRating && (*held)->kind == "release")))
        return reject("Unknown Core annotation subject");
    const auto value = personalAnnotationValue(preference, rating);
    if (!value) return reject("Invalid personal annotation");
    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    EditAnnotation edit{installation->listener, subject, nowEpochMs(), *value, std::move(expectedHeads)};
    ++m_activeCoreCommits;
    const auto result = m_coreOwner->submit(m_alive.token(), CoreCommand{id, std::move(edit), {}, std::move(queueRevision)},
        [this, reply, reject, id, editToken, isPreference, allowDuringShutdown, isRating, subject, rating,
         ownerKey = std::move(ownerKey)](CoreResult<CoreCommandOutcome> saved) {
            assert(m_activeCoreCommits > 0);
            --m_activeCoreCommits;
            if (!saved) {
                reject(saved.error().detail);
            } else {
                if (isRating) projectPersonalRating(subject, rating, ownerKey);
                recordTrackedEditOutcome(editToken, {}, isPreference, {}, allowDuringShutdown);
                reply(id, std::move(saved->revisions), {});
            }
            pumpFlushQueue();
            maybeEmitStopped();
        });
    if (!result) {
        assert(m_activeCoreCommits > 0);
        --m_activeCoreCommits;
        if (busyOut && result.error().code == CoreErrorCode::Busy) {
            if (editToken != 0) m_activeTrackedTokens.erase(editToken);
            *busyOut = true;
            return;
        }
        reject(result.error().detail);
        if (!busyOut) maybeEmitStopped();
    }
}

void RatingSyncService::rateReleases(std::vector<std::string> releases, int rating,
    std::function<void(std::string, std::string)> reply)
{
    using namespace muzaiten::domain;
    if (!hasCoreOwner() || m_stopping) return reply({}, "Core annotations are unavailable");
    const auto core = CoreStore::open(m_coreOwner->ratingCorePath());
    const auto installation = core ? core->installation() : std::unexpected(core.error());
    if (!installation) return reply({}, "Core recordings are unavailable");
    if (rating > 100) return reply({}, "Invalid album rating");
    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    RateReleases edit{installation->listener, std::move(releases), nowEpochMs(),
        {rating >= 0 ? std::optional(static_cast<unsigned>(rating)) : std::nullopt}};
    ++m_activeCoreCommits;
    const auto sent = m_coreOwner->submit(m_alive.token(), CoreCommand{id, std::move(edit)},
        [this, reply, id](CoreResult<CoreCommandOutcome> saved) {
            assert(m_activeCoreCommits > 0);
            --m_activeCoreCommits;
            reply(id, saved ? std::string() : saved.error().detail);
            pumpFlushQueue();
            maybeEmitStopped();
        });
    if (!sent) {
        assert(m_activeCoreCommits > 0);
        --m_activeCoreCommits;
        reply({}, sent.error().detail);
        maybeEmitStopped();
    }
}

void RatingSyncService::projectPersonalRating(const std::string &subject, int rating,
    const std::optional<ExtensionTrackOwnerKey> &ownerKey)
{
    std::unordered_set<std::string> matchingPaths;
    const auto matches = [&](const Track &track) {
        return track.localCatalogue && (track.localCatalogue->recording == subject
            || track.localCatalogue->canonicalRecording == subject
            || track.localCatalogue->observedRecording == subject);
    };
    for (const Track &queued : m_player.queue()) {
        if (matches(queued)) matchingPaths.insert(queued.path);
    }
    if (matches(m_player.currentTrack())) matchingPaths.insert(m_player.currentTrack().path);
    if (ownerKey && ownerKey->valid()) matchingPaths.insert(ownerKey->uri);
    for (const std::string &path : matchingPaths) {
        m_player.updateTrackRating(path, rating, rating >= 0, /*useFileFallback=*/false,
                                   subject, ownerKey);
    }
}

void RatingSyncService::admitAndEditPersonalAnnotation(muzaiten::domain::AdmitObservation admission,
    const std::string &preference, int rating, std::optional<ExtensionTrackOwnerKey> ownerKey,
    std::optional<muzaiten::QueueRevision::Fence> queueRevision,
    ObservationAnnotationReply reply)
{
    using namespace muzaiten::domain;
    if (!hasCoreOwner() || m_stopping)
        return reply({}, std::unexpected(CoreError{CoreErrorCode::Unopened, "Core annotations are unavailable"}));
    const auto value = personalAnnotationValue(preference, rating);
    if (!value)
        return reply({}, std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid personal annotation"}));

    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    AdmitObservationAnnotation edit{std::move(admission), nowEpochMs(), *value};
    ++m_activeCoreCommits;
    const auto sent = m_coreOwner->submit(m_alive.token(), CoreCommand{id, std::move(edit), {}, std::move(queueRevision)},
        [this, reply, id, ownerKey = std::move(ownerKey), isRating = preference.empty(), rating]
        (CoreResult<CoreCommandOutcome> saved) {
            assert(m_activeCoreCommits > 0);
            --m_activeCoreCommits;
            if (saved && isRating && saved->observation)
                projectPersonalRating(saved->observation->subject, rating, ownerKey);
            reply(id, std::move(saved));
            pumpFlushQueue();
            maybeEmitStopped();
        });
    if (!sent) {
        assert(m_activeCoreCommits > 0);
        --m_activeCoreCommits;
        reply({}, std::unexpected(sent.error()));
        maybeEmitStopped();
    }
}

void RatingSyncService::flushEdits(std::vector<PendingFlushEdit> edits,
    std::vector<std::uint64_t> inFlightTokens, std::vector<std::uint64_t> supersededTokens)
{
    for (const std::uint64_t token : supersededTokens) {
        if (token == 0) continue;
        eraseUnackedFailure(token);
        m_shutdownWatchedTokens.erase(token);
        if (m_activeTrackedTokens.contains(token)) {
            m_supersededTokens.insert(token);
        }
    }
    for (const std::uint64_t token : inFlightTokens) {
        if (token == 0) continue;
        const auto failedIt = m_unackedEditFailures.find(token);
        if (failedIt != m_unackedEditFailures.end()) {
            m_failedFlushEdits.push_back(std::move(failedIt->second.edit));
            m_unackedFailureOrder.erase(failedIt->second.orderIt);
            m_unackedEditFailures.erase(failedIt);
        } else if (m_activeTrackedTokens.contains(token)) {
            m_shutdownWatchedTokens.insert(token);
        }
    }
    if (edits.empty()) {
        maybeEmitStopped();
        return;
    }
    if (m_stopping) {
        for (const auto &edit : edits) {
            const std::string subject = !edit.rawSubject.empty() ? edit.rawSubject : edit.track.path;
            recordFlushFailure(subject, edit.isPreference, "Rating service is already shutting down");
        }
        return;
    }
    for (auto &edit : edits) m_flushQueue.push_back(std::move(edit));
    pumpFlushQueue();
}

void RatingSyncService::pumpFlushQueue()
{
    using namespace muzaiten::domain;
    if (m_flushRetryScheduled) return;
    while (!m_flushQueue.empty()) {
        if (!hasCoreOwner()) {
            for (const auto &remaining : m_flushQueue) {
                const std::string subject = !remaining.rawSubject.empty() ? remaining.rawSubject : remaining.track.path;
                recordFlushFailure(subject, remaining.isPreference, "Core owner is unavailable");
            }
            m_flushQueue.clear();
            break;
        }
        const std::size_t inFlight = m_activeCoreCommits + static_cast<std::size_t>(std::max(0, m_activeCoreReads));
        if (inFlight >= kMaxFlushInFlight) break;
        if (m_flushQueue.front().waitForIdle && inFlight > 0) break;

        PendingFlushEdit item = std::move(m_flushQueue.front());
        m_flushQueue.pop_front();
        const std::string itemSubject = !item.rawSubject.empty() ? item.rawSubject : item.track.path;

        if (!item.initialized) {
            const auto store = CoreStore::open(m_coreOwner->ratingCorePath());
            if (!store) {
                recordFlushFailure(itemSubject, item.isPreference, store.error().detail);
                continue;
            }
            const auto install = store->installation();
            if (!install) {
                recordFlushFailure(itemSubject, item.isPreference, install.error().detail);
                continue;
            }
            std::string subject = item.rawSubject.starts_with("file:")
                ? std::string{} : item.rawSubject;
            if (subject.empty() && item.track.localFile) {
                if (item.track.localFile->adHoc) {
                    if (item.track.localCatalogue && !item.track.localCatalogue->recording.empty()) {
                        subject = item.track.localCatalogue->recording;
                    } else {
                        const auto capture = store->currentFileCapture(item.track.localFile->id);
                        if (!capture) {
                            recordFlushFailure(itemSubject, item.isPreference, capture.error().detail);
                            continue;
                        }
                        if (!*capture || (*capture)->recording.empty()) {
                            recordFlushFailure(itemSubject, item.isPreference,
                                "The library has no current reading of this file. Scan the library, then rate it.");
                            continue;
                        }
                        subject = (*capture)->recording;
                    }
                } else {
                    const auto sel = store->ratingSelection(item.track.path);
                    if (!sel) {
                        recordFlushFailure(itemSubject, item.isPreference, sel.error().detail);
                        continue;
                    }
                    if (!*sel) {
                        recordFlushFailure(itemSubject, item.isPreference,
                            "The library has no current reading of this file. Scan the library, then rate it.");
                        continue;
                    }
                    subject = (*sel)->recording;
                }
            }
            if (subject.empty()) {
                recordFlushFailure(itemSubject, item.isPreference,
                    "Pending edit subject could not be resolved");
                continue;
            }
            const std::array subjects{subject};
            const auto views = store->personalViews(install->listener, subjects);
            if (!views) {
                recordFlushFailure(subject, item.isPreference, views.error().detail);
                continue;
            }
            if (views->empty()) {
                recordFlushFailure(subject, item.isPreference,
                    "Personal annotation state could not be loaded");
                continue;
            }
            const auto &view = views->front();
            const auto &group = item.isPreference ? view.preference.group : view.ratings;
            if (group.conflict() && !item.forceCommit) {
                recordFlushFailure(subject, item.isPreference,
                    "Personal annotations have an unresolved conflict");
                continue;
            }
            if (!item.forceCommit && flushEditEquivalent(view, item)) continue;
            item.rawSubject = subject;
            item.expectedHeads = sortedHeadIds(group);
            item.hasExpectedHeads = true;
            item.initialized = true;
        }

        const std::string resolvedSubject = !item.rawSubject.empty() ? item.rawSubject : item.track.path;
        const auto expected = item.hasExpectedHeads
            ? std::optional<std::vector<std::string>>(item.expectedHeads) : std::nullopt;
        bool busy = false;
        if (!item.isPreference && item.track.localFile && !item.track.localFile->adHoc) {
            applyIsolatedRatingInternal(item.track, item.rating,
                [this, resolvedSubject](RatingEditAck ack) {
                    if (!ack.error.empty()) recordFlushFailure(resolvedSubject, false, ack.error);
                },
                item.source, expected, item.rawSubject, /*immediateRead=*/true,
                /*allowDuringShutdown=*/true, &busy);
        } else if (!item.rawSubject.starts_with("file:")) {
            const std::string prefText = item.isPreference ? item.preference : std::string();
            const int score = item.isPreference ? -1 : item.rating;
            auto ownerKey = item.ownerKey;
            if (!ownerKey && item.track.hasServiceSource()) {
                const auto routing = m_player.mediaResolver() ? m_player.mediaResolver()->serviceRouting() : nullptr;
                ownerKey = extensionTrackOwnerKey(item.track, routing.get());
            }
            editPersonalAnnotationInternal(item.rawSubject, prefText, score, expected,
                [this, resolvedSubject, isPreference = item.isPreference](std::string, std::vector<std::string>, std::string error) {
                    if (!error.empty()) recordFlushFailure(resolvedSubject, isPreference, error);
                },
                /*allowDuringShutdown=*/true, &busy, 0, std::move(ownerKey));
        } else {
            recordFlushFailure(resolvedSubject, item.isPreference,
                "Pending edit target could not be resolved");
        }
        if (busy) {
            if (item.busyRetries < kMaxFlushBusyRetries) {
                ++item.busyRetries;
                m_flushQueue.push_front(std::move(item));
                m_flushRetryScheduled = true;
                const auto alive = m_alive.token();
                m_loop->scheduleAfter(std::chrono::milliseconds(10), [this, alive] {
                    if (!alive.alive()) return;
                    m_flushRetryScheduled = false;
                    pumpFlushQueue();
                });
                return;
            }
            recordFlushFailure(resolvedSubject, item.isPreference,
                "Generation command queue remained busy during shutdown");
        }
    }
    maybeEmitStopped();
}

void RatingSyncService::review(std::optional<std::int64_t> before, ReviewReply reply)
{
    using namespace muzaiten::domain;
    if (!hasCoreOwner() || m_stopping) {
        reply({}, "Core recording ratings are unavailable");
        return;
    }
    auto rows = std::make_shared<std::vector<RatingReviewRow>>();
    auto read = m_coreOwner->readPair(m_alive.token(), [before, rows](const PairedRead &snapshot, const auto &) -> CoreResult<void> {
        auto page = snapshot.core.ratingReview(before);
        if (!page) return std::unexpected(page.error());
        *rows = std::move(*page);
        return {};
    }, [rows, reply](CoreResult<PairedCut> result) {
        if (result) reply(std::move(*rows), {});
        else reply({}, result.error().detail);
    });
    if (!read) reply({}, read.error().detail);
}

void RatingSyncService::reviewRecording(Track track, std::string recording, std::optional<std::string> split,
    RecordingReviewReply reply)
{
    using namespace muzaiten::domain;
    if (!hasCoreOwner() || m_stopping || !m_local) {
        reply({}, {}, {}, "Core recording ratings are unavailable");
        return;
    }
    struct Review {
        std::string recording;
        std::vector<RatingReviewRow> rows;
        std::vector<RatingSplitChoice> splits;
    };
    auto page = std::make_shared<Review>();
    page->recording = std::move(recording);
    auto read = m_coreOwner->readPair(m_alive.token(), [page, track = std::move(track), split]
        (const PairedRead &snapshot, const auto &) -> CoreResult<void> {
        if (page->recording.empty()) {
            if (track.path.empty() || !muzaiten::native::isValidUtf8(track.path))
                return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Choose a current local recording"});
            const auto selected = snapshot.core.ratingSelection(track.path);
            if (!selected) return std::unexpected(selected.error());
            if (!*selected || (track.localFile && ((*selected)->file != track.localFile->id
                    || (*selected)->version != track.localFile->placementVersion
                    || !(*selected)->selectedSource
                    || !scanWitnessMatchesPersisted(*(*selected)->selectedSource, track.localFile->observed))))
                return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "Choose a current accepted local recording"});
            page->recording = (*selected)->recording;
        }
        auto rows = snapshot.core.ratingDifferences(page->recording, split ? std::optional<std::string_view>(*split) : std::nullopt);
        if (!rows) return std::unexpected(rows.error());
        auto splits = snapshot.core.ratingSplits(page->recording);
        if (!splits) return std::unexpected(splits.error());
        page->rows = std::move(*rows);
        page->splits = std::move(*splits);
        return {};
    }, [page, reply](CoreResult<PairedCut> result) {
        if (!result) return reply({}, {}, {}, result.error().detail);
        reply(std::move(page->recording), std::move(page->rows), std::move(page->splits), {});
    });
    if (!read) reply({}, {}, {}, read.error().detail);
}

void RatingSyncService::splitRecording(std::string link, std::function<void(std::string, std::string)> reply)
{
    using namespace muzaiten::domain;
    if (!hasCoreOwner() || m_stopping || !m_local) {
        reply({}, "Core recording bindings are unavailable");
        return;
    }
    const auto id = muzaiten::musicdata::TypeId::mint("link").format();
    auto sent = m_coreOwner->submit(m_alive.token(), {id, SplitRatingBinding{std::move(link)}, {}},
        [this, id, reply](CoreResult<CoreCommandOutcome> result) {
            if (!result) return reply({}, result.error().detail);
            queueChanged();
            reply(id, {});
        });
    if (!sent) reply({}, sent.error().detail);
}

void RatingSyncService::resolve(const muzaiten::domain::RatingReviewRow &row, bool apply, std::function<void(std::string)> reply)
{
    using namespace muzaiten::domain;
    if (!hasCoreOwner() || m_stopping || !m_local || (apply && !row.version)) {
        reply("The selected file needs a current local capture");
        return;
    }
    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    using Action = ChangeRatingIntent::Action;
    CoreCommand command{id, ChangeRatingIntent{apply ? Action::Apply : Action::Cancel,
        row.target.id, row.attempt, apply ? row.version : std::nullopt, apply ? row.observedBasis : std::string{}}, {}};
    if (row.difference) command.body = ResolveRatingDifference{*row.difference, apply};
    auto sent = m_coreOwner->submit(m_alive.token(), std::move(command),
        [this, reply, apply](CoreResult<CoreCommandOutcome> result) {
            if (!result) return reply(result.error().detail);
            if (apply) startCoreRatingWorker();
            queueChanged();
            reply({});
        });
    if (!sent) reply(sent.error().detail);
}

bool RatingSyncService::legacySyncAvailable()
{
    if (!m_isolated) return true;
    notice("Choose a file under Rating tags → Pending rating writes", 5000);
    return false;
}

void RatingSyncService::applyTrackRating(const Track &track, int rating, const std::string &surface)
{
    if (m_stopping) return;
    if (m_isolated) {
        applyIsolatedRating(track, rating, [this](RatingEditAck result) {
            if (!result.error.empty()) notice(std::format("Rating could not be saved. {}", result.error), 10000);
        }, surface);
        return;
    }
    if (track.localFile || track.localCatalogue) {
        notice("Rating edits require the Core rating service", 5000);
        return;
    }
    const auto old = m_database.trackRatingSnapshot(track.path);
    const bool ok = rating < 0 ? m_database.clearUserTrackRating(track.path) : m_database.setUserTrackRating(track.path, rating);
    if (!ok) { notice(std::format("Rating could not be saved: {}", m_database.lastError()), 10000); return; }
    const bool queued = rating >= 0 ? m_database.setPendingTrackRatingWrite(track.path, rating, "pending")
                                    : m_database.clearPendingTrackRatingWrite(track.path);
    if (!queued) notice(std::format("Rating tag intent could not be saved: {}", m_database.lastError()), 10000);
    Track eventTrack = track;
    if (eventTrack.musicBrainz.recordingId.empty()) eventTrack.musicBrainz.recordingId = old.mbRecordingId;
    ratingEvent({eventTrack, old.hasUserRating, old.userRating0To100, old.effectiveRating0To100, rating, surface});
    const int effective = rating >= 0 ? rating : track.rating0To100;
    m_player.updateTrackRating(track.path, effective, rating >= 0);
    ratingChanged(track.path, effective, rating >= 0);
    queueChanged();
    if (rating >= 0 && m_local && queued) schedulePending();
}

void RatingSyncService::applyAlbumRating(const std::string &artist, const std::string &album, int rating)
{
    if (m_stopping) return;
    if (m_isolated) {
        notice("Album rating requires an explicit Core release selection", 5000);
        return;
    }
    const bool ok = rating < 0 ? m_database.clearUserAlbumRating(artist, album) : m_database.setUserAlbumRating(artist, album, rating);
    if (ok) albumRatingChanged();
    else notice(std::format("Album rating could not be saved: {}", m_database.lastError()), 10000);
}

void RatingSyncService::start(std::vector<Track> tracks, RatingTagSyncRequest::Scope scope)
{
    if (m_stopping || !legacySyncAvailable()) return;
    if (std::ranges::any_of(tracks, [](const Track &track) { return track.localFile || track.localCatalogue; })) {
        notice("Rating edits require the Core rating service", 5000);
        return;
    }
    if (running()) {
        m_pending = true;
        notice("Rating tag sync already running; queued latest pending writes", 5000);
        return;
    }
    if (tracks.empty()) { notice("No rating tags to sync", 5000); return; }
    RatingTagSyncRequest request;
    request.scope = scope;
    request.tracks = std::move(tracks);
    request.linkRoots = m_database.linkRoots();
    if (m_thread.joinable()) m_thread.join();
    auto worker = std::make_shared<RatingTagSyncWorker>(m_databasePath, std::move(request));
    m_worker = worker;
    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto alive = m_alive.token();
    worker->progress.connect(alive, [this, ownerLoop, alive](int checked, int total, const std::string &) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, checked, total]() {
            progress(checked, total);
        });
    });
    worker->finished.connect(alive, [this, ownerLoop, alive](RatingTagSyncSummary summary, std::string error) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, summary = std::move(summary), error = std::move(error)]() mutable {
            if (m_thread.joinable()) m_thread.join();
            m_worker.reset();
            for (const auto &update : summary.updates) {
                const auto current = m_database.trackRatingSnapshot(update.path);
                if (!current.found) continue;
                m_player.applyRatingSync(update.path, update.effectiveRating0To100);
                m_player.updateTrackRating(update.path, current.effectiveRating0To100, current.hasUserRating);
                ratingChanged(update.path, current.effectiveRating0To100, current.hasUserRating);
            }
            if (!summary.updates.empty()) queueChanged();
            finished(summary, error);
            if (m_stopping) { maybeEmitStopped(); return; }
            if (std::exchange(m_pending, false)) {
                muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { retryPending(); });
            }
        });
    });
    m_thread = std::jthread([worker]() { worker->run(); });
}

void RatingSyncService::syncCurrentTrack()
{
    if (!legacySyncAvailable()) return;
    const auto track = m_player.currentTrack();
    if (!m_local || track.path.empty() || track.effectiveRating0To100 < 0) {
        notice("No current local rated track to sync", 5000);
        return;
    }
    start({track}, RatingTagSyncRequest::Scope::Track);
}

void RatingSyncService::syncArtist(const std::string &artist)
{
    if (!legacySyncAvailable()) return;
    if (!m_local || artist.empty()) {
        notice("No current local artist to sync", 5000);
        return;
    }
    std::vector<Track> tracks;
    const auto collect = [&](const std::vector<Track> &list) {
        for (const auto &track : list) {
            if (track.albumArtistName == artist && std::none_of(tracks.cbegin(), tracks.cend(),
                [&track](const Track &queued) { return queued.path == track.path; })) {
                tracks.push_back(track);
            }
        }
    };
    collect(m_database.tracksWithUserRatings());
    collect(m_database.tracksWithPendingRatingWrites());
    start(std::move(tracks), RatingTagSyncRequest::Scope::CurrentArtist);
}

void RatingSyncService::syncAll()
{
    if (legacySyncAvailable()) {
        start(m_database.tracksWithUserRatings(), RatingTagSyncRequest::Scope::SavedRatedTracks);
    }
}

void RatingSyncService::retryPending()
{
    if (legacySyncAvailable()) {
        start(m_database.tracksWithPendingRatingWrites(), RatingTagSyncRequest::Scope::PendingWrites);
    }
}

void RatingSyncService::schedulePending()
{
    if (!legacySyncAvailable()) return;
    notice("Queued rating tag write", 3000);
    m_pending = true;
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
        if (m_stopping || running() || !std::exchange(m_pending, false)) return;
        retryPending();
    });
}

void RatingSyncService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true;
    m_pending = false;
    if (m_publication) {
        m_publication->shutdown();
    }
    if (m_worker) m_worker->cancel();
    maybeEmitStopped();
}
