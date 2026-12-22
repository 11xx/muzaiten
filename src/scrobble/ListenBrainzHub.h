#pragma once

#include "app/StoreFile.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include "core/Track.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "scrobble/ScrobbleDestination.h"

#include <QHash>
#include <QString>

#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class ListenBrainzScrobbler;

// Owns every ListenBrainz-compatible scrobbler and the single worker thread
// they share. One thread, not one per destination: these objects spend their
// time waiting on network replies, so a thread each would buy nothing and cost
// a thread per server the user adds.
//
// The hub fans player events out to all live scrobblers and relays their
// signals back with the destination attached. It owns lifetime and routing
// only; retry, backoff, and failure counting stay inside each scrobbler, which
// is what keeps one destination's trouble to itself.
class ListenBrainzHub final {
public:
    explicit ListenBrainzHub(muzaiten::native::EventLoop *ownerLoop = nullptr);
    ~ListenBrainzHub();

    ListenBrainzHub(const ListenBrainzHub &) = delete;
    ListenBrainzHub &operator=(const ListenBrainzHub &) = delete;

    void shutdown(std::function<void()> done = {});

    // Brings the live scrobbler set in line with `destinations`. A destination
    // that is still present keeps its existing object, and with it its backoff
    // and in-flight state, so saving unrelated settings does not reset a
    // backing-off server. Destinations that disappeared are destroyed.
    void configure(const ScrobbleDestinationSet &destinations,
                   const std::function<QString(const QString &destinationId)> &tokenFor,
                   bool uploadAllowed, const StoreFile &history);

    void configureDestination(const ScrobbleDestination &destination, bool uploadAllowed, const QString &token,
                              const StoreFile &history, ScrobblePermit permit,
                              const ScrobbleDeliveryPath &delivery = {}, bool preserveSameRouteInFlight = false,
                              bool credentialPending = false);
    void retireInFlight(const QString &id);
    void removeDestination(const QString &id);

    void trackStarted(const Track &track);
    void resumeTrack(const Track &track, qint64 elapsedMs, bool playing);
    // Tells every destination what is playing right now. Destinations that were
    // just enabled or added announce it; the rest, having announced it already,
    // send nothing.
    void adoptCurrentTrack(const Track &track, bool playing);
    void playbackStateChanged(bool playing);
    void resendNowPlaying();
    void uploadBacklog();
    void uploadBacklog(const QString &destinationId);

    // Tests a URL and token that need not belong to a configured destination
    // yet, so the manager can validate before saving.
    // `requestId` is echoed back with the result, so a caller that issued more
    // than one test can tell which one an answer belongs to.
    void validateToken(const QString &destinationId, quint64 requestId, const QString &apiRoot, const QString &token, ScrobblePermit permit = {});

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<QString, QString> submissionFailed;
    muzaiten::native::Signal<QString, int, int, int> backlogProcessed;
    muzaiten::native::Signal<QString, QString> disabledAfterFailures;
    muzaiten::native::Signal<QString, quint64, ScrobbleTestResult> tokenValidated;

private:
    std::shared_ptr<ListenBrainzScrobbler> createScrobbler();

    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::EventLoop m_workerLoop;
    std::mutex m_shutdownMutex;
    bool m_stopping = false;
    bool m_workerFinished = false;
    std::vector<std::function<void()>> m_shutdownCallbacks;
    QHash<QString, std::shared_ptr<ListenBrainzScrobbler>> m_scrobblers;
    // Serves validation requests for destinations that have no scrobbler yet.
    std::shared_ptr<ListenBrainzScrobbler> m_probe;
    std::jthread m_workerThread;
};
