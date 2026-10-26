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
    if (done) connect(m_thread, &QThread::finished, this, std::move(done), Qt::SingleShotConnection);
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
                                bool uploadAllowed, const QString &historyPath)
{
    if (m_stopping) return;
    QSet<QString> live;
    for (const ScrobbleDestination &destination : destinations.items) {
        if (destination.type != ScrobbleDestination::Type::ListenBrainzCompatible) {
            continue;
        }
        live.insert(destination.id);

        ListenBrainzScrobbler *scrobbler = m_scrobblers.value(destination.id);
        if (scrobbler == nullptr) {
            scrobbler = createScrobbler();
            m_scrobblers.insert(destination.id, scrobbler);
        }
        QMetaObject::invokeMethod(scrobbler, "configure", Qt::QueuedConnection,
                                  Q_ARG(QString, destination.id), Q_ARG(QString, destination.name),
                                  Q_ARG(QString, destination.apiRoot), Q_ARG(bool, destination.enabled),
                                  Q_ARG(bool, uploadAllowed), Q_ARG(QString, tokenFor(destination.id)),
                                  Q_ARG(QString, historyPath));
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
                                    const QString &token)
{
    if (m_stopping) return;
    ListenBrainzScrobbler *scrobbler = m_scrobblers.value(destinationId, m_probe);
    QMetaObject::invokeMethod(scrobbler, "validateToken", Qt::QueuedConnection, Q_ARG(QString, destinationId),
                              Q_ARG(quint64, requestId), Q_ARG(QString, apiRoot), Q_ARG(QString, token));
}
