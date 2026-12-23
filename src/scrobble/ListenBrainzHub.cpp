#include "scrobble/ListenBrainzHub.h"

#include "native/EventLoop.h"
#include "scrobble/ListenBrainzScrobbler.h"

#include <pthread.h>
#include <unordered_set>
#include <utility>

ListenBrainzHub::ListenBrainzHub(muzaiten::native::EventLoop *ownerLoop)
    : m_ownerLoop(ownerLoop != nullptr ? ownerLoop : &muzaiten::native::EventLoop::requireCurrent())
{
    m_workerThread = std::jthread([this]() {
        ::pthread_setname_np(::pthread_self(), "listenbrainz");
        m_workerLoop.run();
        std::vector<std::function<void()>> callbacks;
        {
            std::scoped_lock lock(m_shutdownMutex);
            m_workerFinished = true;
            callbacks = std::move(m_shutdownCallbacks);
        }
        if (!callbacks.empty() && m_alive.token().alive()) {
            muzaiten::native::postGuarded(*m_ownerLoop, m_alive.token(),
                                          [this, callbacks = std::move(callbacks)]() mutable {
                if (m_workerThread.joinable() && std::this_thread::get_id() != m_workerThread.get_id()) {
                    m_workerThread.join();
                }
                for (auto &cb : callbacks) {
                    if (cb) cb();
                }
            });
        }
    });
    m_probe = createScrobbler();
}

ListenBrainzHub::~ListenBrainzHub()
{
    m_alive.invalidate();
    std::vector<std::shared_ptr<ListenBrainzScrobbler>> toDestroy;
    bool needPostQuit = false;
    {
        std::scoped_lock lock(m_shutdownMutex);
        if (!m_stopping) {
            m_stopping = true;
            needPostQuit = !m_workerFinished;
        }
    }
    for (auto &[id, scrobbler] : m_scrobblers) {
        if (scrobbler) toDestroy.push_back(std::move(scrobbler));
    }
    m_scrobblers.clear();
    if (m_probe) toDestroy.push_back(std::move(m_probe));
    if (needPostQuit) {
        m_workerLoop.post([dead = std::move(toDestroy), loop = &m_workerLoop]() mutable {
            dead.clear();
            loop->quit();
        });
    } else if (!toDestroy.empty()) {
        m_workerLoop.post([dead = std::move(toDestroy)]() mutable { dead.clear(); });
    }
    if (m_workerThread.joinable() && std::this_thread::get_id() != m_workerThread.get_id()) {
        m_workerThread.join();
    }
}

void ListenBrainzHub::shutdown(std::function<void()> done)
{
    std::vector<std::shared_ptr<ListenBrainzScrobbler>> toDestroy;
    bool alreadyFinished = false;
    bool firstStop = false;
    {
        std::scoped_lock lock(m_shutdownMutex);
        alreadyFinished = m_workerFinished;
        if (!m_stopping) {
            m_stopping = true;
            firstStop = true;
        }
        if (!alreadyFinished && done) {
            m_shutdownCallbacks.push_back(std::move(done));
        }
    }
    if (alreadyFinished) {
        if (m_workerThread.joinable() && std::this_thread::get_id() != m_workerThread.get_id()) {
            m_workerThread.join();
        }
        if (done) {
            muzaiten::native::postGuarded(*m_ownerLoop, m_alive.token(), std::move(done));
        }
        return;
    }
    if (firstStop) {
        for (auto &[id, scrobbler] : m_scrobblers) {
            if (scrobbler) toDestroy.push_back(std::move(scrobbler));
        }
        m_scrobblers.clear();
        if (m_probe) toDestroy.push_back(std::move(m_probe));
        m_workerLoop.post([dead = std::move(toDestroy), loop = &m_workerLoop]() mutable {
            dead.clear();
            loop->quit();
        });
    }
}

std::shared_ptr<ListenBrainzScrobbler> ListenBrainzHub::createScrobbler()
{
    auto scrobbler = std::make_shared<ListenBrainzScrobbler>(&m_workerLoop);
    auto *ownerLoop = m_ownerLoop;
    const auto alive = m_alive.token();

    scrobbler->submissionFailed.connect(alive, [this, ownerLoop, alive](std::string id, std::string message) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, id = std::move(id), message = std::move(message)]() {
            submissionFailed(id, message);
        });
    });
    scrobbler->backlogProcessed.connect(alive, [this, ownerLoop, alive](std::string id, int sent, int skipped, int remaining) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, id = std::move(id), sent, skipped, remaining]() {
            backlogProcessed(id, sent, skipped, remaining);
        });
    });
    scrobbler->disabledAfterFailures.connect(alive, [this, ownerLoop, alive](std::string id, std::string message) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, id = std::move(id), message = std::move(message)]() {
            disabledAfterFailures(id, message);
        });
    });
    scrobbler->tokenValidated.connect(alive, [this, ownerLoop, alive](std::string id, std::uint64_t requestId, ScrobbleTestResult result) {
        muzaiten::native::postGuarded(*ownerLoop, alive,
                                      [this, id = std::move(id), requestId, result = std::move(result)]() {
            tokenValidated(id, requestId, result);
        });
    });
    return scrobbler;
}

void ListenBrainzHub::configure(const ScrobbleDestinationSet &destinations,
                                const std::function<std::string(const std::string &)> &tokenFor,
                                bool uploadAllowed, const StoreFile &history)
{
    if (m_stopping) return;
    std::unordered_set<std::string> live;
    for (const ScrobbleDestination &destination : destinations.items) {
        if (destination.type != ScrobbleDestination::Type::ListenBrainzCompatible) {
            continue;
        }
        live.insert(destination.id);

        configureDestination(destination, uploadAllowed, tokenFor(destination.id), history, {},
                             {}, /*preserveSameRouteInFlight=*/true);
    }

    for (auto it = m_scrobblers.begin(); it != m_scrobblers.end();) {
        if (live.contains(it->first)) {
            ++it;
            continue;
        }
        // Destroyed on its own thread, so a reply handler mid-flight is not
        // pulled out from under it.
        auto dead = std::move(it->second);
        it = m_scrobblers.erase(it);
        m_workerLoop.post([dead = std::move(dead)]() mutable { dead.reset(); });
    }
}

void ListenBrainzHub::configureDestination(const ScrobbleDestination &destination, bool uploadAllowed,
                                           const std::string &token, const StoreFile &history, ScrobblePermit permit,
                                           const ScrobbleDeliveryPath &delivery, bool preserveSameRouteInFlight,
                                           bool credentialPending)
{
    if (m_stopping) return;
    std::shared_ptr<ListenBrainzScrobbler> scrobbler;
    if (const auto it = m_scrobblers.find(destination.id); it != m_scrobblers.end()) {
        scrobbler = it->second;
    } else {
        scrobbler = createScrobbler();
        m_scrobblers.emplace(destination.id, scrobbler);
    }
    m_workerLoop.post(
        [scrobbler, destination, uploadAllowed, token, history, permit, delivery,
         preserveSameRouteInFlight, credentialPending]() {
        if (!scrobbleCurrent(permit)) {
            if (!preserveSameRouteInFlight) scrobbler->retireInFlight();
            return;
        }
        scrobbler->configureWithPermit(permit, destination.id, destination.name, destination.apiRoot,
                                       destination.enabled, uploadAllowed, token, history, delivery,
                                       preserveSameRouteInFlight, credentialPending);
    });
}

void ListenBrainzHub::retireInFlight(const std::string &id)
{
    if (m_stopping) return;
    if (const auto it = m_scrobblers.find(id); it != m_scrobblers.end() && it->second) {
        auto scrobbler = it->second;
        m_workerLoop.post([scrobbler]() { scrobbler->retireInFlight(); });
    }
}

void ListenBrainzHub::removeDestination(const std::string &id)
{
    if (const auto it = m_scrobblers.find(id); it != m_scrobblers.end()) {
        auto scrobbler = std::move(it->second);
        m_scrobblers.erase(it);
        if (scrobbler) {
            m_workerLoop.post([dead = std::move(scrobbler)]() mutable { dead.reset(); });
        }
    }
}

void ListenBrainzHub::trackStarted(const Track &track)
{
    if (m_stopping) return;
    for (const auto &[id, scrobbler] : m_scrobblers) {
        m_workerLoop.post([scrobbler, track]() { scrobbler->trackStarted(track); });
    }
}

void ListenBrainzHub::resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing)
{
    if (m_stopping) return;
    for (const auto &[id, scrobbler] : m_scrobblers) {
        m_workerLoop.post([scrobbler, track, elapsedMs, playing]() {
            scrobbler->resumeTrack(track, elapsedMs, playing);
        });
    }
}

void ListenBrainzHub::adoptCurrentTrack(const Track &track, bool playing)
{
    if (m_stopping) return;
    for (const auto &[id, scrobbler] : m_scrobblers) {
        m_workerLoop.post([scrobbler, track, playing]() {
            scrobbler->adoptCurrentTrack(track, playing);
        });
    }
}

void ListenBrainzHub::playbackStateChanged(bool playing)
{
    if (m_stopping) return;
    for (const auto &[id, scrobbler] : m_scrobblers) {
        m_workerLoop.post([scrobbler, playing]() { scrobbler->playbackStateChanged(playing); });
    }
}

void ListenBrainzHub::resendNowPlaying()
{
    if (m_stopping) return;
    for (const auto &[id, scrobbler] : m_scrobblers) {
        m_workerLoop.post([scrobbler]() { scrobbler->resendNowPlaying(); });
    }
}

void ListenBrainzHub::uploadBacklog()
{
    if (m_stopping) return;
    for (const auto &[id, scrobbler] : m_scrobblers) {
        m_workerLoop.post([scrobbler]() { scrobbler->uploadBacklog(); });
    }
}

void ListenBrainzHub::uploadBacklog(const std::string &destinationId)
{
    if (m_stopping) return;
    if (const auto it = m_scrobblers.find(destinationId); it != m_scrobblers.end() && it->second) {
        auto scrobbler = it->second;
        m_workerLoop.post([scrobbler]() { scrobbler->uploadBacklog(); });
    }
}

void ListenBrainzHub::validateToken(const std::string &destinationId, std::uint64_t requestId,
                                    const std::string &apiRoot, const std::string &token,
                                    ScrobblePermit permit)
{
    if (m_stopping) return;
    auto scrobbler = m_probe;
    if (const auto it = m_scrobblers.find(destinationId); it != m_scrobblers.end() && it->second) {
        scrobbler = it->second;
    }
    if (!scrobbler) return;
    m_workerLoop.post([scrobbler, destinationId, requestId, apiRoot, token, permit]() {
        scrobbler->validateToken(destinationId, requestId, apiRoot, token, permit);
    });
}
