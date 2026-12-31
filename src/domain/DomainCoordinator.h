#pragma once

#include "domain/DomainCommands.h"
#include "domain/HistoryCounts.h"
#include "domain/PortableCommands.h"
#include "native/EventLoop.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <thread>

namespace muzaiten::domain {

enum class DomainOpen { ExistingPair, InitializePair };

struct DomainIdentity {
    std::string installation, localListener, coreOrigin, historyOrigin;
    auto operator<=>(const DomainIdentity &) const = default;
};

class DomainRequest {
public:
    // A cancellation observed before commit rolls back. Cancellation after
    // commit does not undo a durable result.
    void cancel() const { cancelled->store(true); }

private:
    friend class DomainCoordinator;
    explicit DomainRequest(std::shared_ptr<std::atomic_bool> flag) : cancelled(std::move(flag)) {}
    std::shared_ptr<std::atomic_bool> cancelled;
};

enum class PairReadAccounting { Timing, WalGrowth };

struct PairedWalBytes {
    std::uint64_t core, history;
};

struct PairedReadTiming {
    std::chrono::steady_clock::duration drain, pin;
    std::chrono::steady_clock::time_point pinStarted;
    std::optional<PairedWalBytes> walAtPin = {};
};

// Borrowed by a scan on the coordinator's reader lane. Each store is pinned
// at the advertised cut. The references expire when the scan returns.
class PairedRead {
public:
    const CoreStore &core;
    const HistoryStore &history;
    const PairedCut &cut;
    const PairedReadTiming timing;

    CoreResult<std::vector<std::string>> affectedListens(std::uint64_t sequence,
        std::string_view after = {}, unsigned limit = 1000) const;
    CoreResult<std::optional<PairOperation>> operation(std::uint64_t sequence) const;

    CoreResult<ListenBinding> binding(std::string_view listen, const CoreViewOptions &options = {}) const;
    CoreResult<ListenCount> count(const CountSelection &selection, std::string_view recording = {},
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<RecordingCounts> recordingCounts(const CountSelection &selection,
        const std::function<bool()> &cancelled = {}) const;

private:
    friend class DomainCoordinator;
    PairedRead(const CoreStore &coreStore, const HistoryStore &historyStore, const PairedCut &position, PairedReadTiming cost)
        : core(coreStore), history(historyStore), cut(position), timing(cost) {}
    PairedRead(const PairedRead &) = delete;
};

// Frontend-thread client for one private generation. Runtime and offline
// callers use the same lease and commands. Open, writes and connection
// teardown run on the two owner lanes.
class DomainCoordinator final {
public:
    using Ready = std::function<void(CoreResult<void>)>;
    using CoreReply = std::function<void(CoreResult<CoreCommandOutcome>)>;
    using ListenReply = std::function<void(CoreResult<NativeListenOutcome>)>;
    using PortableReply = std::function<void(CoreResult<PortableImportOutcome>)>;
    using CrossReply = std::function<void(CoreResult<CrossStoreOutcome>)>;
    using Scan = std::function<CoreResult<void>(const PairedRead &, const std::function<bool()> &)>;
    using FinishRead = std::function<CoreResult<void>(const PairedCut &, const std::function<bool()> &)>;
    using ReadReply = std::function<void(CoreResult<PairedCut>)>;

    DomainCoordinator(HistoryPath path, DomainOpen mode, Ready ready,
                      muzaiten::native::EventLoop *loop = nullptr);
    ~DomainCoordinator();

    DomainCoordinator(const DomainCoordinator &) = delete;
    DomainCoordinator &operator=(const DomainCoordinator &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Admission failures are synchronous. An admitted command gets exactly
    // one outcome if its requester and coordinator are still alive.
    // Queue projection observes durable effects even when their publication fails.
    using QueueProjection = std::function<void(const CoreCommandOutcome *)>;
    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, CoreCommand command, CoreReply reply,
        QueueProjection projectEnqueue = {});
    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, ListenCommand command, ListenReply reply);
    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, RetireNativeListenAssociation command, Ready reply);
    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, HistoryRuntimeRecord event, Ready reply);
    CoreResult<DomainRequest> appendHistoryObservations(muzaiten::native::AliveToken requester, std::vector<CatalogueItem> records,
        std::function<void(CoreResult<HistoryCommit>)> reply);
    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, ExportPortable command, ReadReply reply);
    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, ImportPortable command, PortableReply reply);
    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, CrossStoreCommand command, CrossReply reply);

    CoreResult<DomainRequest> submit(muzaiten::native::AliveToken requester, GenreSettingsEdit edit,
        std::function<void(CoreResult<std::string>)> reply);

    CoreResult<DomainRequest> submitMpdImport(muzaiten::native::AliveToken requester, MpdCatalogue::Step step,
        std::shared_ptr<const std::atomic_bool> cancelled, std::function<void(CoreResult<bool>)> reply);

    using SettlementReply = std::function<void(CoreResult<RatingPublicationSettlement>)>;
    CoreResult<DomainRequest> finishRatingRetirement(muzaiten::native::AliveToken requester, std::int64_t intent, std::string attempt, Ready reply);
    CoreResult<DomainRequest> finishRatingCleanup(muzaiten::native::AliveToken requester, std::int64_t intent, std::string attempt, Ready reply);
    CoreResult<DomainRequest> recordRatingJournal(muzaiten::native::AliveToken requester, RatingMirrorClaim claim, std::string manifest, Ready reply);
    CoreResult<DomainRequest> fenceRatingPublication(muzaiten::native::AliveToken requester, RatingMirrorClaim claim,
        std::function<void()> publish, Ready reply);
    CoreResult<DomainRequest> settleRatingPublication(muzaiten::native::AliveToken requester, std::int64_t intent, std::string attempt,
        RatingIntentState state, bool journal, std::shared_ptr<const RatingPublicationRead> published, SettlementReply reply,
        bool fileModified = true, std::optional<RatingConflictWitness> conflictWitness = {});
    const CorePath &ratingCorePath() const { return selected.corePath(); }
    std::filesystem::path ratingStageDirectory() const { return selected.corePath().file.parent_path() / "rating-staging"; }

    // Reserves both writer queues through both snapshots' first table reads.
    // The optional scan runs off the frontend with writers free to proceed.
    // Additional reads while one is active queue FIFO up to the pending limit,
    // after which admission returns Busy.
    // Finish runs on the reader lane after both snapshots close.
    CoreResult<DomainRequest> readPair(muzaiten::native::AliveToken requester, Scan scan, ReadReply reply, FinishRead finish = {},
        PairReadAccounting accounting = PairReadAccounting::Timing);

    // Fences admitted work on each lane, independently. Close first stops
    // admission, then drains work and releases the generation lease.
    void flush(muzaiten::native::AliveToken requester, std::function<void(bool)> done);
    void backfillFileSummaries(muzaiten::native::AliveToken requester, unsigned limit,
        std::function<void(CoreResult<std::size_t>)> reply);
    // Deletes songs that left the queue long ago and that neither store refers
    // to. The newest `keep` changes stay whole, and nothing happens until at
    // least `batch` older ones are due. Holds both writers, so no listen can
    // start to refer to a song between the check and the delete. The reply says
    // if it ran.
    void forgetEndedQueues(muzaiten::native::AliveToken requester, std::size_t keep, std::size_t batch,
        std::function<void(CoreResult<bool>)> reply = {});
    void releaseIdleMemory();
    void close(std::function<void()> done = {});

    // Frontend acquisition. The returned view is immutable and can outlive
    // the owner. Null while the generation has no ready writer.
    std::shared_ptr<const SourceIndex> sourceIndex() const;
    std::optional<DomainIdentity> identity() const;
    // A frontend with an observer merges writer acknowledgements for dirty
    // observation. Only readPair pins and validates a publication cut.
    std::optional<PairedCut> currentCut() const;
    std::uint64_t coreCommitEpoch() const noexcept
    {
        return coreCommitEpochCounter->load(std::memory_order_acquire);
    }

    void observeBindingEvidence(muzaiten::native::AliveToken receiver, std::function<void()> observe);
    void observeQueueChanges(muzaiten::native::AliveToken receiver, std::function<void(bool)> observe);
    void observeSavedQueueInvalidation(muzaiten::native::AliveToken receiver, std::function<void(bool)> observe);
    void observePlaylistChanges(muzaiten::native::AliveToken receiver, std::function<void()> observe);
    void observeCatalogueChanges(muzaiten::native::AliveToken receiver, std::function<void()> observe);
    void observeRatingChanges(muzaiten::native::AliveToken receiver, std::function<void()> observe);
    void observeDurableFrontiers(muzaiten::native::AliveToken receiver, std::function<void(const PairedCut &)> observe);

private:
    [[nodiscard]] muzaiten::native::AliveToken resolveInterest(const muzaiten::native::AliveToken &requester) const noexcept
    {
        return requester.isEmpty() ? m_alive.token() : requester;
    }

    void notifyBindingEvidence();
    void notifyCatalogueChange();
    void notifySavedQueueInvalidation(bool immediate);
    void notifyRatingChange();
    void updateCoreProgress(std::uint64_t frontier, std::uint64_t admitted, std::uint64_t settled,
        std::uint64_t quarantined, std::optional<std::string> firstQuarantine);
    void updateHistoryProgress(std::uint64_t frontier, std::uint64_t applied);
    void updatePairedCut(const PairedCut &cut);
    void notifyFrontiers();
    enum class Phase { Starting, Ready, Closing, Closed };

    template<class Outcome, class Worker, class Work>
    DomainRequest dispatch(Worker &worker, muzaiten::native::AliveToken requester, Work work,
        std::function<void(CoreResult<Outcome>)> reply, unsigned &pending, std::size_t scanBytes = 0,
        std::shared_ptr<bool> invalidated = {});
    void start(HistoryPath path, DomainOpen mode);
    void markHistoryActive();
    void scheduleHistoryIdleClose();
    void closeIdleHistory();
    void propagate();
    void stop(CoreError reason);
    void laneStopped();
    void assertFrontend() const;

    struct PendingRead {
        muzaiten::native::AliveToken interest;
        bool hasRequester = false;
        std::shared_ptr<std::atomic_bool> cancelled;
        Scan scan;
        ReadReply reply;
        FinishRead finish;
        PairReadAccounting accounting = PairReadAccounting::Timing;
    };
    void startReadPair(PendingRead entry);
    void drainPendingReads();

    struct Lanes;
    muzaiten::native::EventLoop *m_loop = nullptr;
    std::thread::id m_frontendThread;
    muzaiten::native::AliveGuard m_alive;
    std::unique_ptr<Lanes> lanes;
    HistoryPath selected;
    std::shared_ptr<std::atomic<std::shared_ptr<const SourceIndex>>> publishedSources;
    std::shared_ptr<std::atomic_bool> openingCancelled = std::make_shared<std::atomic_bool>(false);
    std::weak_ptr<detail::GenerationLease> generationLease;
    Ready opened;
    std::optional<DomainIdentity> domainIdentity;
    std::optional<PairedCut> observedCut;
    muzaiten::native::AliveToken bindingReceiver;
    std::function<void()> bindingObserver;
    muzaiten::native::AliveToken queueReceiver;
    std::function<void(bool)> queueObserver;
    muzaiten::native::AliveToken savedQueueReceiver;
    std::function<void(bool)> savedQueueObserver;
    muzaiten::native::AliveToken playlistReceiver;
    std::function<void()> playlistObserver;
    muzaiten::native::AliveToken catalogueReceiver;
    std::function<void()> catalogueObserver;
    muzaiten::native::AliveToken ratingReceiver;
    std::function<void()> ratingObserver;
    muzaiten::native::AliveToken frontierReceiver;
    std::function<void(const PairedCut &)> frontierObserver;
    Phase phase = Phase::Starting;
    unsigned stoppingLanes = 0;
    unsigned pendingCore = 0, pendingHistory = 0, pendingScans = 0;
    std::size_t pendingScanBytes = 0;
    bool propagationQueued = false, propagationNeeded = false;
    bool fileSummaryBackfillNeeded = false;
    bool destroying = false;
    muzaiten::native::NativeTimer historyIdleTimer;
    int historyIdleCloseMs = 30000;
    std::shared_ptr<std::atomic<std::uint64_t>> historyActivityEpoch = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::shared_ptr<std::atomic<std::uint64_t>> coreCommitEpochCounter = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::shared_ptr<std::atomic_bool> reading, importing;
    std::deque<PendingRead> pendingReads;
    std::vector<std::function<void()>> closeCallbacks;
    CoreError openingError{CoreErrorCode::Cancelled, "Generation owner closed during startup"};
};

}
