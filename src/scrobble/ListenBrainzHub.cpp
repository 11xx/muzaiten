#include "scrobble/ListenBrainzHub.h"

#include "scrobble/ListenBrainzScrobbler.h"

#include <QThread>

ListenBrainzHub::ListenBrainzHub(QObject *parent)
    : QObject(parent)
{
    m_thread = new QThread(this);
    m_thread->setObjectName(QStringLiteral("listenbrainz"));
    m_thread->start();
    m_probe = createScrobbler();
}

ListenBrainzHub::~ListenBrainzHub()
{
    if (m_thread != nullptr && m_thread->isRunning()) {
        disconnect(m_thread, nullptr, this, nullptr);
        m_thread->setParent(nullptr);
        connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
        m_thread->quit();
    }
}

void ListenBrainzHub::shutdown(std::function<void()> done)
{
    m_stopping = true;
    if (!m_thread->isRunning()) {
        if (done) QMetaObject::invokeMethod(this, std::move(done), Qt::QueuedConnection);
        return;
    }
    if (done) connect(m_thread, &QThread::finished, this, [thread = m_thread, done = std::move(done)] {
        thread->wait();
        done();
    }, Qt::SingleShotConnection);
    m_thread->quit();
}

ListenBrainzScrobbler *ListenBrainzHub::createScrobbler()
{
    auto *scrobbler = new ListenBrainzScrobbler;
    scrobbler->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, scrobbler, &QObject::deleteLater);

    connect(scrobbler, &ListenBrainzScrobbler::submissionFailed, this, &ListenBrainzHub::submissionFailed);
    connect(scrobbler, &ListenBrainzScrobbler::backlogProcessed, this, &ListenBrainzHub::backlogProcessed);
    connect(scrobbler, &ListenBrainzScrobbler::disabledAfterFailures, this, &ListenBrainzHub::disabledAfterFailures);
    connect(scrobbler, &ListenBrainzScrobbler::tokenValidated, this, &ListenBrainzHub::tokenValidated);
    return scrobbler;
}

void ListenBrainzHub::configure(const ScrobbleDestinationSet &destinations,
                                const std::function<QString(const QString &)> &tokenFor,
                                bool uploadAllowed, const StoreFile &history)
{
    if (m_stopping) return;
    QSet<QString> live;
    for (const ScrobbleDestination &destination : destinations.items) {
        if (destination.type != ScrobbleDestination::Type::ListenBrainzCompatible) {
            continue;
        }
        live.insert(destination.id);

        configureDestination(destination, uploadAllowed, tokenFor(destination.id), history, {},
                             {}, /*preserveSameRouteInFlight=*/true);
    }

    for (auto it = m_scrobblers.begin(); it != m_scrobblers.end();) {
        if (live.contains(it.key())) {
            ++it;
            continue;
        }
        // Destroyed on its own thread, so a reply handler mid-flight is not
        // pulled out from under it.
        (*it)->deleteLater();
        it = m_scrobblers.erase(it);
    }
}

void ListenBrainzHub::configureDestination(const ScrobbleDestination &destination, bool uploadAllowed,
                                           const QString &token, const StoreFile &history, ScrobblePermit permit,
                                           const ScrobbleDeliveryPath &delivery, bool preserveSameRouteInFlight,
                                           bool credentialPending)
{
    if (m_stopping) return;
    auto *scrobbler = m_scrobblers.value(destination.id);
    if (!scrobbler) {
        scrobbler = createScrobbler();
        m_scrobblers.insert(destination.id, scrobbler);
    }
    QMetaObject::invokeMethod(scrobbler,
        [scrobbler, destination, uploadAllowed, token, history, permit, delivery,
         preserveSameRouteInFlight, credentialPending] {
        if (!scrobbleCurrent(permit)) {
            if (!preserveSameRouteInFlight) scrobbler->retireInFlight();
            return;
        }
        scrobbler->configureWithPermit(permit, destination.id, destination.name, destination.apiRoot,
                                       destination.enabled, uploadAllowed, token, history, delivery,
                                       preserveSameRouteInFlight, credentialPending);
    }, Qt::QueuedConnection);
}

void ListenBrainzHub::retireInFlight(const QString &id)
{
    if (m_stopping) return;
    if (auto *scrobbler = m_scrobblers.value(id)) {
        QMetaObject::invokeMethod(scrobbler, &ListenBrainzScrobbler::retireInFlight, Qt::QueuedConnection);
    }
}

void ListenBrainzHub::removeDestination(const QString &id)
{
    auto *scrobbler = m_scrobblers.take(id);
    if (scrobbler) scrobbler->deleteLater();
}

void ListenBrainzHub::trackStarted(const Track &track)
{
    if (m_stopping) return;
    for (ListenBrainzScrobbler *scrobbler : std::as_const(m_scrobblers)) {
        QMetaObject::invokeMethod(scrobbler, "trackStarted", Qt::QueuedConnection, Q_ARG(Track, track));
    }
}

void ListenBrainzHub::resumeTrack(const Track &track, qint64 elapsedMs, bool playing)
{
    if (m_stopping) return;
    for (ListenBrainzScrobbler *scrobbler : std::as_const(m_scrobblers)) {
        QMetaObject::invokeMethod(scrobbler, "resumeTrack", Qt::QueuedConnection, Q_ARG(Track, track),
                                  Q_ARG(qint64, elapsedMs), Q_ARG(bool, playing));
    }
}

void ListenBrainzHub::adoptCurrentTrack(const Track &track, bool playing)
{
    if (m_stopping) return;
    for (ListenBrainzScrobbler *scrobbler : std::as_const(m_scrobblers)) {
        QMetaObject::invokeMethod(scrobbler, "adoptCurrentTrack", Qt::QueuedConnection, Q_ARG(Track, track),
                                  Q_ARG(bool, playing));
    }
}

void ListenBrainzHub::playbackStateChanged(bool playing)
{
    if (m_stopping) return;
    for (ListenBrainzScrobbler *scrobbler : std::as_const(m_scrobblers)) {
        QMetaObject::invokeMethod(scrobbler, "playbackStateChanged", Qt::QueuedConnection, Q_ARG(bool, playing));
    }
}

void ListenBrainzHub::resendNowPlaying()
{
    if (m_stopping) return;
    for (ListenBrainzScrobbler *scrobbler : std::as_const(m_scrobblers)) {
        QMetaObject::invokeMethod(scrobbler, "resendNowPlaying", Qt::QueuedConnection);
    }
}

void ListenBrainzHub::uploadBacklog()
{
    if (m_stopping) return;
    for (ListenBrainzScrobbler *scrobbler : std::as_const(m_scrobblers)) {
        QMetaObject::invokeMethod(scrobbler, "uploadBacklog", Qt::QueuedConnection);
    }
}

void ListenBrainzHub::uploadBacklog(const QString &destinationId)
{
    if (m_stopping) return;
    if (ListenBrainzScrobbler *scrobbler = m_scrobblers.value(destinationId)) {
        QMetaObject::invokeMethod(scrobbler, "uploadBacklog", Qt::QueuedConnection);
    }
}

void ListenBrainzHub::validateToken(const QString &destinationId, quint64 requestId, const QString &apiRoot,
                                    const QString &token, ScrobblePermit permit)
{
    if (m_stopping) return;
    ListenBrainzScrobbler *scrobbler = m_scrobblers.value(destinationId, m_probe);
    QMetaObject::invokeMethod(scrobbler, [scrobbler, destinationId, requestId, apiRoot, token, permit] {
        scrobbler->validateToken(destinationId, requestId, apiRoot, token, permit);
    }, Qt::QueuedConnection);
}
