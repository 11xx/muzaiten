#pragma once

#include "app/StoreFile.h"
#include "domain/DomainCommands.h"
#include "domain/RatingIntents.h"
#include "extensions/ServiceRouting.h"

#include "scanner/RatingTagSyncWorker.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "native/ThreadPool.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

class Database;
class CoreRatingWorker;
class PlayerCore;
namespace muzaiten::domain { class DomainCoordinator; }

struct RatingChange {
    Track track;
    bool hadOldUserRating = false;
    int oldUserRating0To100 = -1;
    int oldEffectiveRating0To100 = -1;
    int newRating0To100 = -1;
    std::string sourceSurface;
    std::string annotation = {};
};

struct RatingEditAck {
    std::string error, edit, file, recording;
    int rating = -1;
    std::vector<std::string> revisions = {};
};

class RatingSyncService final {
public:
    RatingSyncService(StoreFile databasePath, Database &database, PlayerCore &player,
                      bool isolated = false);
    ~RatingSyncService();

    RatingSyncService(const RatingSyncService &) = delete;
    RatingSyncService &operator=(const RatingSyncService &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    bool running() const;
    // Completed passes of the Core rating publication worker.
    std::uint64_t publicationPasses() const;
    void bindCoreOwner(muzaiten::domain::DomainCoordinator &owner);
    void startCoreRatingWorker();
    void selectTrackForRating(std::string path, std::function<void(Track, std::string)> reply);
    void applyIsolatedRating(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
                             std::string surface = {}, std::function<bool()> stillCurrent = {},
                             std::optional<std::vector<std::string>> expectedHeads = {},
                             std::string expectedSubject = {}, bool immediateRead = false,
                             std::uint64_t editToken = 0);
    void editPersonalAnnotation(std::string subject, const std::string &preference, int rating,
        std::optional<std::vector<std::string>> expectedHeads, std::function<void(std::string, std::string)> reply,
        std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt,
        std::optional<muzaiten::QueueRevision::Fence> queueRevision = {});
    void editPersonalAnnotation(std::string subject, const std::string &preference, int rating,
        std::optional<std::vector<std::string>> expectedHeads,
        std::function<void(std::string, std::vector<std::string>, std::string)> reply,
        std::uint64_t editToken = 0, std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt);
    using ObservationAnnotationReply = std::function<void(std::string, muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome>)>;
    void admitAndEditPersonalAnnotation(muzaiten::domain::AdmitObservation admission,
        const std::string &preference, int rating, std::optional<ExtensionTrackOwnerKey> ownerKey,
        std::optional<muzaiten::QueueRevision::Fence> queueRevision,
        ObservationAnnotationReply reply);
    struct PendingFlushEdit {
        Track track;
        std::string rawSubject;
        std::optional<ExtensionTrackOwnerKey> ownerKey;
        bool isPreference = false;
        bool isRelease = false;
        bool initialized = false;
        bool forceCommit = false;
        bool waitForIdle = false;
        bool hasExpectedHeads = false;
        std::vector<std::string> expectedHeads;
        std::string preference;
        int rating = -1;
        std::string source;
        int busyRetries = 0;
    };
    struct FailedFlushEdit {
        std::string subject;
        bool isPreference = false;
        std::string error;
    };
    void flushEdits(std::vector<PendingFlushEdit> edits,
                    std::vector<std::uint64_t> inFlightTokens = {},
                    std::vector<std::uint64_t> supersededTokens = {});
    void acknowledgeEditFailure(std::uint64_t editToken);
    struct TrackedTokenCounts {
        std::size_t active = 0;
        std::size_t unackedFailures = 0;
        std::size_t unackedOrder = 0;
        std::size_t watched = 0;
        std::size_t superseded = 0;
    };
    TrackedTokenCounts trackedTokenCounts() const;
    bool shutdownClean() const { return m_failedFlushEdits.empty(); }
    const std::vector<FailedFlushEdit> &failedFlushEdits() const { return m_failedFlushEdits; }
    bool isolated() const { return m_isolated; }
    using ReviewReply = std::function<void(std::vector<muzaiten::domain::RatingReviewRow>, std::string)>;
    void review(std::optional<std::int64_t> before, ReviewReply reply);
    using RecordingReviewReply = std::function<void(std::string, std::vector<muzaiten::domain::RatingReviewRow>,
        std::vector<muzaiten::domain::RatingSplitChoice>, std::string)>;
    void reviewRecording(Track track, std::string recording, std::optional<std::string> split, RecordingReviewReply reply);
    void splitRecording(std::string link, std::function<void(std::string, std::string)> reply);
    void resolve(const muzaiten::domain::RatingReviewRow &row, bool apply, std::function<void(std::string)> reply);
    void applyTrackRating(const Track &track, int rating0To100, const std::string &sourceSurface);
    // Rates an album through the releases of its songs, all in one edit.
    void rateReleases(std::vector<std::string> releases, int rating,
        std::function<void(std::string id, std::string error)> reply);
    void applyAlbumRating(const std::string &artist, const std::string &album, int rating0To100);
    void start(std::vector<Track> tracks, RatingTagSyncRequest::Scope scope);
    void syncCurrentTrack();
    void syncArtist(const std::string &artist);
    void syncAll();
    void retryPending();
    void schedulePending();
    void setLocalSource(bool local);
    void shutdown();
    muzaiten::native::Signal<std::string, int, bool> ratingChanged;
    muzaiten::native::Signal<RatingChange> ratingEvent;
    muzaiten::native::Signal<> albumRatingChanged;
    muzaiten::native::Signal<int, int> progress;
    muzaiten::native::Signal<RatingTagSyncSummary, std::string> finished;
    muzaiten::native::Signal<> queueChanged;
    muzaiten::native::Signal<std::string, int> notice;
    muzaiten::native::Signal<bool> stopped;

private:
    struct PreparedRating;
    struct LocalRatingAttempt;
    static std::shared_ptr<PreparedRating> prepareLocalRating(const LocalRatingAttempt &attempt);
    void submitPreparedRating(std::shared_ptr<LocalRatingAttempt> attempt,
                              std::shared_ptr<PreparedRating> prepared,
                              bool retried, bool *syncBusy, bool allowDuringShutdown);
    void recordFlushFailure(const std::string &subject, bool isPreference, const std::string &error);
    void eraseUnackedFailure(std::uint64_t editToken);
    void recordTrackedEditOutcome(std::uint64_t editToken, const std::string &subject, bool isPreference,
                                  const std::string &error, bool allowDuringShutdown);
    bool legacySyncAvailable();
    void applyIsolatedRatingInternal(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
                                     std::string surface, std::optional<std::vector<std::string>> expectedHeads,
                                     std::string expectedSubject, bool immediateRead, bool allowDuringShutdown,
                                     bool *busyOut = nullptr, std::uint64_t editToken = 0);
    void editPersonalAnnotationInternal(std::string subject, const std::string &preference, int rating,
                                        std::optional<std::vector<std::string>> expectedHeads,
                                        std::function<void(std::string, std::vector<std::string>, std::string)> reply,
                                        bool allowDuringShutdown, bool *busyOut = nullptr,
                                        std::uint64_t editToken = 0,
                                        std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt,
                                        std::optional<muzaiten::QueueRevision::Fence> queueRevision = {});
    void projectPersonalRating(const std::string &subject, int rating, const std::optional<ExtensionTrackOwnerKey> &ownerKey);
    void pumpFlushQueue();
    void maybeEmitStopped();
    bool hasCoreOwner() const noexcept { return m_coreOwner != nullptr && m_coreOwnerAlive.alive(); }
    muzaiten::native::EventLoop *m_loop = nullptr;
    const bool m_isolated;
    muzaiten::domain::DomainCoordinator *m_coreOwner = nullptr;
    muzaiten::native::AliveToken m_coreOwnerAlive;
    StoreFile m_databasePath;
    Database &m_database;
    PlayerCore &m_player;
    std::unique_ptr<CoreRatingWorker> m_publication;
    std::vector<muzaiten::native::ScopedConnection> m_publicationConns;
    muzaiten::native::ThreadPool m_coreReadPool{1, "mzt-rating-sync"};
    int m_activeCoreReads = 0;
    std::size_t m_activeCoreCommits = 0;
    std::deque<PendingFlushEdit> m_flushQueue;
    std::vector<FailedFlushEdit> m_failedFlushEdits;
    struct UnackedEditFailure {
        FailedFlushEdit edit;
        std::list<std::uint64_t>::iterator orderIt;
    };
    std::map<std::uint64_t, UnackedEditFailure> m_unackedEditFailures;
    std::list<std::uint64_t> m_unackedFailureOrder;
    std::set<std::uint64_t> m_activeTrackedTokens;
    std::set<std::uint64_t> m_shutdownWatchedTokens;
    std::set<std::uint64_t> m_supersededTokens;
    bool m_flushRetryScheduled = false;
    bool m_stoppedEmitted = false;
    std::jthread m_thread;
    std::shared_ptr<RatingTagSyncWorker> m_worker;
    bool m_pending = false;
    bool m_local = true;
    bool m_stopping = false;
    muzaiten::native::AliveGuard m_alive;
};
