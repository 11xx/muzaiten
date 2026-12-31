#pragma once

#include "domain/DomainCoordinator.h"
#include "native/EventLoop.h"
#include "scanner/ScanStore.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class Database;

// ScanService owns this adapter on the runtime thread. Each producer gates its
// next delivery on a receipt from the selected generation's Core writer.
class CoreScanStore final : public ScanStore {
public:
    CoreScanStore(muzaiten::domain::CorePath path, Database &configuration);

    void bind(muzaiten::domain::DomainCoordinator &owner);
    void refreshPendingCount() const;
    void setRootAvailableCallback(std::function<void()> callback) { m_onRootAvailable = std::move(callback); }
    bool ownsFilePlacements() const override { return true; }
    std::int64_t committedCaptures(std::uint64_t run) const override;
    std::int64_t deferredCaptures(std::uint64_t run) const override;
    void cancelRun(std::uint64_t run) override;
    std::vector<ScanRoot> enabledRoots() const override;
    std::vector<std::string> pendingPaths(const std::string &, int) const override { return {}; }
    int pendingCount() const override;
    void clearPendingFill(std::function<void(bool ok, std::string error)> done) override;
    std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> fingerprints(
        const std::string &) const override;
    void beginSession() override { m_contentBudget = std::make_shared<std::atomic_uint64_t>(0); }
    void endSession() override { m_contentBudget.reset(); }
    void configurePipeline(ScanPipeline *pipeline, const Run &run,
        const std::shared_ptr<ScanDelivery> &delivery) override;
    void stampRoot(const Run &run, std::string error, ScanRootAvailability availability) override;
    void settleBindings(std::uint64_t run, bool completed, std::function<void()> done) override;
    void whenCommitted(std::function<void()> done) override;
    void shutdown() override;
    bool isStopped() const override { return m_stopped; }

    void submitPlaceholders(const Run &, std::vector<Track>, std::shared_ptr<ScanDelivery>) override;
    void submitTracks(const Run &, std::vector<Track>, std::shared_ptr<ScanDelivery>) override;
    void submitMissing(const Run &, std::vector<std::string>, std::shared_ptr<ScanDelivery>) override;
    void submitPresent(const Run &, std::vector<std::string>, std::shared_ptr<ScanDelivery>) override;

private:
    struct EnumeratedRoot;
    using Request = muzaiten::domain::DomainRequest;
    using Token = muzaiten::domain::FileScanToken;
    using Reply = muzaiten::domain::DomainCoordinator::CoreReply;

    // A command the writer has no room for yet, or a commit barrier behind one.
    struct Held {
        std::uint64_t run = 0;
        muzaiten::domain::CoreCommand command;
        Reply reply;
        std::function<void()> barrier;
    };

    // A song that was read and waits for the group in flight to be stored.
    struct Capture {
        std::uint64_t run = 0;
        std::shared_ptr<const muzaiten::domain::CompleteFileCapture> body;
        std::shared_ptr<const Track> track;
        std::shared_ptr<ScanDelivery> delivery;
        bool alone = false;
    };

    void send(std::uint64_t run, muzaiten::domain::CoreCommand command, Reply reply);
    void sendCaptures();
    void captured(const Capture &capture);
    void dropCaptures(std::optional<std::uint64_t> onlyRun = std::nullopt);
    bool admitted(Held &held);
    void retryHeld();
    void dropHeld(std::optional<std::uint64_t> onlyRun = std::nullopt);
    void flushOwner(std::function<void()> done);
    void commitPlacements(std::uint64_t run, const std::shared_ptr<std::optional<Token>> &token,
        const std::shared_ptr<EnumeratedRoot> &walkedRoot,
        std::string root, const std::shared_ptr<ScanDelivery> &delivery,
        ScanFileChanges changes, int remainingRetries);
    void admit(std::uint64_t run, const std::shared_ptr<ScanDelivery> &delivery,
        muzaiten::domain::PendingFileRead file, std::optional<ScanReadWitness> witness,
        std::shared_ptr<const Track> track, std::shared_ptr<const muzaiten::domain::binding::FileContentProof> content,
        std::optional<muzaiten::domain::binding::RootIdentity> rootIdentity);
    void defer(std::uint64_t run, const std::shared_ptr<ScanDelivery> &delivery,
        muzaiten::domain::FileCaptureTarget target);
    void reconcileEvidence();
    void settleBindingsAtCut(std::uint64_t run, int remainingRetries, std::function<void()> done);
    void finishBindingPass(bool emitNotices, bool hadError, std::string errorMsg, bool changeLimited, bool pending,
                           std::function<void()> done);
    void scheduleTracksFlush();
    void flushCommittedTracks(std::optional<std::uint64_t> onlyRun = std::nullopt);
    bool enabled(std::string_view rule) const;
    void refuse(std::uint64_t run, const std::shared_ptr<ScanDelivery> &delivery, std::string error);

    bool hasOwner() const noexcept { return m_owner != nullptr && m_ownerAlive.alive(); }

    const muzaiten::domain::CorePath m_path;
    Database &m_configuration;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::domain::DomainCoordinator *m_owner = nullptr;
    muzaiten::native::AliveToken m_ownerAlive;
    std::shared_ptr<std::optional<Token>> m_activeRoot;
    std::shared_ptr<EnumeratedRoot> m_enumeratedRoot;
    std::optional<muzaiten::domain::binding::PlacementWalk> m_walk;
    std::unordered_map<std::string, std::optional<ScanFileChange>> m_revalidatedChanges;
    bool m_rootChanged = false;
    bool m_rootChangeUnavailable = false;
    std::deque<Capture> m_captures;
    bool m_capturing = false;
    std::uint64_t m_nextRequestToken = 0;
    std::unordered_map<std::uint64_t, std::unordered_map<std::uint64_t, Request>> m_inFlight;
    std::deque<Held> m_held;
    std::unordered_map<std::uint64_t, std::vector<Track>> m_bufferedTracks;
    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::NativeTimer m_tracksFlushTimer;
    muzaiten::native::NativeTimer m_heldTimer;
    mutable int m_pendingCount = 0;
    mutable bool m_pendingCountKnown = false;
    bool m_bindingInFlight = false;
    bool m_bindingPending = false;
    std::uint64_t m_pendingBindingRun = 0;
    std::vector<std::function<void()>> m_bindingWaiters;
    struct CaptureCounts { std::int64_t committed = 0, deferred = 0; };
    std::unordered_map<std::uint64_t, CaptureCounts> m_counts;
    std::uint64_t m_previousScan = 0, m_previousFill = 0;
    std::shared_ptr<std::atomic_uint64_t> m_contentBudget;
    std::function<void()> m_onRootAvailable;
    bool m_reconcileQueued = false, m_evidenceChanged = false;
    bool m_stopped = false;
};
