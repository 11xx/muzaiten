#pragma once

#include "domain/DomainCoordinator.h"
#include "scanner/RatingFilePublication.h"

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "native/ThreadPool.h"

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

class CoreRatingWorker final {
public:
    explicit CoreRatingWorker(muzaiten::domain::DomainCoordinator &owner);
    ~CoreRatingWorker();

    CoreRatingWorker(const CoreRatingWorker &) = delete;
    CoreRatingWorker &operator=(const CoreRatingWorker &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    bool running() const { return active; }
    // Passes that have run to completion, whatever woke them.
    std::uint64_t passes() const { return finishedPasses; }
    void wake();
    void shutdown();

    muzaiten::native::Signal<> changed;
    muzaiten::native::Signal<std::string, int> notice;
    muzaiten::native::Signal<> stopped;

private:
    using Claim = muzaiten::domain::RatingMirrorClaim;
    using Publication = muzaiten::scanner::RatingFilePublication;
    using State = muzaiten::domain::RatingIntentState;

    template<class Work, class Reply> void onFileLane(Work work, Reply reply);
    void next();
    void work(muzaiten::domain::RatingIntentStatus row);
    void prepare(std::int64_t intent, std::string attempt);
    void publish(Claim claim, std::shared_ptr<Publication> proof);
    void verify(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof,
        Publication::State operation, std::string rootPath = {}, std::string rootDevice = {},
        std::string rootInode = {}, std::vector<std::pair<std::string, std::string>> confirmedRoots = {},
        bool allowOfflineRoot = false);
    void complete(std::int64_t intent, std::string attempt, State state, std::shared_ptr<Publication> proof = {},
        bool untouched = false, std::string preservedOriginal = {},
        std::shared_ptr<const muzaiten::domain::RatingPublicationRead> published = {},
        std::optional<muzaiten::domain::RatingConflictWitness> conflictWitness = {});
    void retire(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof);
    void cleanup(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof);
    void recoverConflict(std::int64_t intent, std::string attempt, std::shared_ptr<Publication> proof);
    void deferJournal(std::int64_t intent, const muzaiten::domain::CoreError &error);
    void failed(const muzaiten::domain::CoreError &error);
    void idle();

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::domain::DomainCoordinator &owner;
    muzaiten::native::ThreadPool files{1, "mzt-rating-file"};
    std::int64_t cursor = 0, retriedIntent = 0;
    std::uint64_t finishedPasses = 0;
    std::set<std::int64_t> deferredJournals;
    bool active = false, requested = false, closing = false, recovering = true, recoveryNeeded = true;
    muzaiten::native::AliveGuard m_alive;
};
