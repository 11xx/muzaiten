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
    QString sourceSurface;
    QString annotation = {};
};

struct RatingEditAck {
    QString error, edit, file, recording;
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
    void selectTrackForRating(QString path, std::function<void(Track, QString)> reply);
    void applyIsolatedRating(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
                             QString surface = {}, std::function<bool()> stillCurrent = {},
                             std::optional<std::vector<std::string>> expectedHeads = {},
                             QString expectedSubject = {}, bool immediateRead = false,
                             quint64 editToken = 0);
    void editPersonalAnnotation(QString subject, const QString &preference, int rating,
        std::optional<std::vector<std::string>> expectedHeads, std::function<void(QString, QString)> reply,
        std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt,
        std::optional<muzaiten::QueueRevision::Fence> queueRevision = {});
    void editPersonalAnnotation(QString subject, const QString &preference, int rating,
        std::optional<std::vector<std::string>> expectedHeads,
        std::function<void(QString, std::vector<std::string>, QString)> reply,
        quint64 editToken = 0, std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt);
    using ObservationAnnotationReply = std::function<void(QString, muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome>)>;
    void admitAndEditPersonalAnnotation(muzaiten::domain::AdmitObservation admission,
        const QString &preference, int rating, std::optional<ExtensionTrackOwnerKey> ownerKey,
        std::optional<muzaiten::QueueRevision::Fence> queueRevision,
        ObservationAnnotationReply reply);
    struct PendingFlushEdit {
        Track track;
        QString rawSubject;
        std::optional<ExtensionTrackOwnerKey> ownerKey;
        bool isPreference = false;
        bool isRelease = false;
        bool initialized = false;
        bool forceCommit = false;
        bool waitForIdle = false;
        bool hasExpectedHeads = false;
        std::vector<std::string> expectedHeads;
        QString preference;
        int rating = -1;
        QString source;
        int busyRetries = 0;
    };
    struct FailedFlushEdit {
        QString subject;
        bool isPreference = false;
        QString error;
    };
    void flushEdits(std::vector<PendingFlushEdit> edits,
                    std::vector<quint64> inFlightTokens = {},
                    std::vector<quint64> supersededTokens = {});
    void acknowledgeEditFailure(quint64 editToken);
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
    using ReviewReply = std::function<void(std::vector<muzaiten::domain::RatingReviewRow>, QString)>;
    void review(std::optional<std::int64_t> before, ReviewReply reply);
    using RecordingReviewReply = std::function<void(std::string, std::vector<muzaiten::domain::RatingReviewRow>,
        std::vector<muzaiten::domain::RatingSplitChoice>, QString)>;
    void reviewRecording(Track track, std::string recording, std::optional<std::string> split, RecordingReviewReply reply);
    void splitRecording(std::string link, std::function<void(std::string, QString)> reply);
    void resolve(const muzaiten::domain::RatingReviewRow &row, bool apply, std::function<void(QString)> reply);
    void applyTrackRating(const Track &track, int rating0To100, const QString &sourceSurface);
    void applyAlbumRating(const QString &artist, const QString &album, int rating0To100);
    void start(QVector<Track> tracks, RatingTagSyncRequest::Scope scope);
    void syncCurrentTrack();
    void syncArtist(const QString &artist);
    void syncAll();
    void retryPending();
    void schedulePending();
    void setLocalSource(bool local);
    void shutdown();
    muzaiten::native::Signal<QString, int, bool> ratingChanged;
    muzaiten::native::Signal<RatingChange> ratingEvent;
    muzaiten::native::Signal<> albumRatingChanged;
    muzaiten::native::Signal<int, int> progress;
    muzaiten::native::Signal<RatingTagSyncSummary, QString> finished;
    muzaiten::native::Signal<> queueChanged;
    muzaiten::native::Signal<QString, int> notice;
    muzaiten::native::Signal<bool> stopped;

private:
    struct PreparedRating;
    struct LocalRatingAttempt;
    static std::shared_ptr<PreparedRating> prepareLocalRating(const LocalRatingAttempt &attempt);
    void submitPreparedRating(std::shared_ptr<LocalRatingAttempt> attempt,
                              std::shared_ptr<PreparedRating> prepared,
                              bool retried, bool *syncBusy, bool allowDuringShutdown);
    void recordFlushFailure(const QString &subject, bool isPreference, const QString &error);
    void eraseUnackedFailure(quint64 editToken);
    void recordTrackedEditOutcome(quint64 editToken, const QString &subject, bool isPreference,
                                  const QString &error, bool allowDuringShutdown);
    bool legacySyncAvailable();
    void applyIsolatedRatingInternal(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
                                     QString surface, std::optional<std::vector<std::string>> expectedHeads,
                                     QString expectedSubject, bool immediateRead, bool allowDuringShutdown,
                                     bool *busyOut = nullptr, quint64 editToken = 0);
    void editPersonalAnnotationInternal(QString subject, const QString &preference, int rating,
                                        std::optional<std::vector<std::string>> expectedHeads,
                                        std::function<void(QString, std::vector<std::string>, QString)> reply,
                                        bool allowDuringShutdown, bool *busyOut = nullptr,
                                        quint64 editToken = 0,
                                        std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt,
                                        std::optional<muzaiten::QueueRevision::Fence> queueRevision = {});
    void projectPersonalRating(const QString &subject, int rating, const std::optional<ExtensionTrackOwnerKey> &ownerKey);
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
        std::list<quint64>::iterator orderIt;
    };
    std::map<quint64, UnackedEditFailure> m_unackedEditFailures;
    std::list<quint64> m_unackedFailureOrder;
    std::set<quint64> m_activeTrackedTokens;
    std::set<quint64> m_shutdownWatchedTokens;
    std::set<quint64> m_supersededTokens;
    bool m_flushRetryScheduled = false;
    bool m_stoppedEmitted = false;
    std::jthread m_thread;
    std::shared_ptr<RatingTagSyncWorker> m_worker;
    bool m_pending = false;
    bool m_local = true;
    bool m_stopping = false;
    muzaiten::native::AliveGuard m_alive;
};
