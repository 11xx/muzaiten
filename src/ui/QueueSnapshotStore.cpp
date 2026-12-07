#include "ui/QueueSnapshotStore.h"

#include "app/AppCore.h"
#include "core/Track.h"
#include "db/SettingsMirror.h"
#include "runtime/CoreClient.h"
#include "runtime/QueueSession.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <algorithm>

QueueSnapshotStore::QueueSnapshotStore(CoreClient &client, SettingsMirror &state, QObject *parent)
    : QObject(parent), m_client(client), m_state(state)
{
    connect(&client, &CoreClient::snapshotChanged, this,
        [this, previous = client.snapshot().queue](const PlayerSnapshot &snapshot) mutable {
            const auto &queue = snapshot.queue;
            if (previous.id == queue.id && previous.sourceKind == queue.sourceKind
                && previous.sourcePlaylistId == queue.sourcePlaylistId
                && previous.sourcePlaylistCoreId == queue.sourcePlaylistCoreId && previous.sourceName == queue.sourceName
                && previous.playlistLiveMirror == queue.playlistLiveMirror
                && previous.playlistDiffAdded == queue.playlistDiffAdded
                && previous.playlistDiffRemoved == queue.playlistDiffRemoved
                && previous.playlistDiffMoved == queue.playlistDiffMoved
                && previous.playlistDiffEphemeral == queue.playlistDiffEphemeral) return;
            previous = queue;
            emit sourceChanged();
        });
    connect(&client, &CoreClient::queueSnapshotsChanged, this, &QueueSnapshotStore::snapshotsChanged);
    connect(&state, &SettingsMirror::changed, this, [this](const QString &key) {
        if (!m_client.environment().localCatalogue && key == QStringLiteral("queue.snapshots")) emit snapshotsChanged();
    });
    connect(&client, &CoreClient::playlistsChanged, this, &QueueSnapshotStore::playlistItemsChanged);
}
QString QueueSnapshotStore::queueId() const { return m_client.snapshot().queue.id; }
QString QueueSnapshotStore::sourceKind() const { return m_client.snapshot().queue.sourceKind; }
qint64 QueueSnapshotStore::sourcePlaylistId() const { return m_client.snapshot().queue.sourcePlaylistId; }
QString QueueSnapshotStore::sourcePlaylistCoreId() const { return m_client.snapshot().queue.sourcePlaylistCoreId; }
QString QueueSnapshotStore::sourceName() const { return m_client.snapshot().queue.sourceName; }
bool QueueSnapshotStore::playlistLiveMirror() const { return m_client.snapshot().queue.playlistLiveMirror; }
int QueueSnapshotStore::playlistDiffAdded() const { return m_client.snapshot().queue.playlistDiffAdded; }
int QueueSnapshotStore::playlistDiffRemoved() const { return m_client.snapshot().queue.playlistDiffRemoved; }
int QueueSnapshotStore::playlistDiffMoved() const { return m_client.snapshot().queue.playlistDiffMoved; }
int QueueSnapshotStore::playlistDiffEphemeral() const { return m_client.snapshot().queue.playlistDiffEphemeral; }
void QueueSnapshotStore::setQueueIdentity(const QString &id, const QString &kind, qint64 playlistId, const QString &name, const QString &coreId)
{
    m_client.post([id, kind, playlistId, name, coreId](AppCore &core) {
        core.queueSession()->setQueueIdentity(id, kind, playlistId, name, coreId);
    });
}
void QueueSnapshotStore::setBasePlaylistTracks(const QVector<Track> &tracks)
{
    m_client.post([tracks](AppCore &core) {
        core.queueSession()->setBasePlaylistTracks(tracks);
    });
}
void QueueSnapshotStore::setPlaylistLiveMirror(bool enabled)
{
    m_client.post([enabled](AppCore &core) {
        core.queueSession()->setPlaylistSyncMode(enabled ? PlaylistSyncMode::LiveMirror : PlaylistSyncMode::Staged);
    });
}
void QueueSnapshotStore::setPlaylistMirrorSuppressed(bool suppressed)
{
    m_client.post([suppressed](AppCore &core) { core.queueSession()->setPlaylistMirrorSuppressed(suppressed); });
}
void QueueSnapshotStore::saveQueueState() { scheduleQueueStateSave(true); }
void QueueSnapshotStore::scheduleQueueStateSave(bool immediate)
{
    m_client.post([immediate](AppCore &core) { core.queueSession()->scheduleQueueStateSave(immediate); });
}
QJsonObject QueueSnapshotStore::queueSnapshotObject(const QString &name, const QString &source) const
{
    const auto &queue = m_client.snapshot().queue;
    QJsonArray tracks;
    for (const Track &track : queue.tracks) tracks.append(QueueSession::snapshotTrackToJson(track, bool(m_client.environment().localCatalogue)));
    QJsonObject result{{QStringLiteral("id"), queue.id}, {QStringLiteral("name"), name},
                       {QStringLiteral("savedAt"), QDateTime::currentSecsSinceEpoch()},
                       {QStringLiteral("tracks"), tracks}, {QStringLiteral("index"), queue.currentIndex},
                       {QStringLiteral("playNextInsertIndex"), queue.playNextInsertIndex},
                       {QStringLiteral("sourceKind"), queue.sourceKind},
                       {QStringLiteral("sourcePlaylistId"), QString::number(queue.sourcePlaylistId)},
                       {QStringLiteral("sourceName"), queue.sourceName}};
    if (!queue.sourcePlaylistCoreId.isEmpty())
        result.insert(QStringLiteral("sourcePlaylistCoreId"), queue.sourcePlaylistCoreId);
    if (!source.isEmpty()) result.insert(QStringLiteral("source"), source);
    return result;
}
QJsonObject QueueSnapshotStore::loadQueueSnapshotsRoot() const
{
    if (m_client.environment().localCatalogue) return m_client.queueSnapshots();
    return QJsonDocument::fromJson(m_state.setting(QStringLiteral("queue.snapshots")).toUtf8()).object();
}
void QueueSnapshotStore::ensureLoaded()
{
    if (m_client.environment().localCatalogue && !m_client.queueSnapshotsLoaded()) {
        m_client.requestQueueSnapshots();
    }
}
void QueueSnapshotStore::withSnapshots(QObject *context, std::function<void(QJsonObject)> done)
{
    if (!done) return;
    if (!m_client.environment().localCatalogue || m_client.queueSnapshotsLoaded()) {
        done(loadQueueSnapshotsRoot());
        return;
    }
    m_client.query(context ? context : this, [](AppCore &core) {
        return core.queueSession()->loadQueueSnapshotsRoot();
    }, [done = std::move(done)](Async::Result<QJsonObject> result) {
        if (result.ok()) done(std::move(*result.value));
    });
}
QJsonObject QueueSnapshotStore::queueSnapshotByKey(const QString &key) const
{
    const auto root = loadQueueSnapshotsRoot();
    const auto matches = [&key](const QJsonObject &value) {
        return value.value(QStringLiteral("id")).toString() == key
            || value.value(QStringLiteral("key")).toString() == key
            || QStringLiteral("%1|%2|%3").arg(value.value(QStringLiteral("id")).toString(),
                QString::number(value.value(QStringLiteral("savedAt")).toVariant().toLongLong()),
                value.value(QStringLiteral("name")).toString()) == key;
    };
    for (const QString &collection : {QStringLiteral("backlog"), QStringLiteral("radioBacklog"), QStringLiteral("saved")})
        for (const auto &item : root.value(collection).toArray()) if (matches(item.toObject())) return item.toObject();
    const auto previous = root.value(QStringLiteral("previous")).toObject();
    return matches(previous) ? previous : QJsonObject{};
}
int QueueSnapshotStore::savedQueueLimitSetting() const { return savedQueueUnlimitedSetting() ? 0 : 15; }
int QueueSnapshotStore::radioSavedQueueLimitSetting() const { return radioSavedQueueUnlimitedSetting() ? 0 : 15; }
bool QueueSnapshotStore::savedQueueUnlimitedSetting() const { const auto value = m_state.setting(QStringLiteral("queue.savedQueueUnlimited")).trimmed(); return value == QStringLiteral("1") || value == QStringLiteral("true"); }
bool QueueSnapshotStore::radioSavedQueueUnlimitedSetting() const { const auto value = m_state.setting(QStringLiteral("queue.radioSavedQueueUnlimited")).trimmed(); return value == QStringLiteral("1") || value == QStringLiteral("true"); }
void QueueSnapshotStore::ensureCurrentQueueIdentity() { m_client.post([](AppCore &core) { core.queueSession()->ensureCurrentQueueIdentity(); }); }
bool QueueSnapshotStore::currentQueueBacklogEligible() const { return m_client.snapshot().queue.tracks.size() >= 2 && sourceKind() == QStringLiteral("queue"); }
QJsonObject QueueSnapshotStore::captureCurrentQueueSnapshot(const QString &source) { return currentQueueBacklogEligible() ? queueSnapshotObject({}, source) : QJsonObject{}; }
void QueueSnapshotStore::pushQueueSnapshotToBacklog(const QJsonObject &snapshot)
{
    m_client.post([snapshot](AppCore &core) { core.queueSession()->pushQueueSnapshotToBacklog(snapshot); });
}
void QueueSnapshotStore::pushCurrentQueueToBacklog(const QString &name, const QString &source)
{
    m_client.post([name, source](AppCore &core) { core.queueSession()->pushCurrentQueueToBacklog(name, source); });
}
void QueueSnapshotStore::snapshotCurrentQueueAsPrevious(const QString &source)
{
    m_client.post([source](AppCore &core) { core.queueSession()->snapshotCurrentQueueAsPrevious(source); });
}
void QueueSnapshotStore::markQueueAsSpontaneous(const QString &id)
{
    m_client.post([id](AppCore &core) { core.queueSession()->markQueueAsSpontaneous(id); });
}
void QueueSnapshotStore::restoreSnapshot(const QJsonObject &snapshot, const QString &snapshotKey, int playIndex)
{
    m_client.post([snapshot, snapshotKey, playIndex](AppCore &core) {
        core.queueSession()->restoreSnapshot(snapshot, snapshotKey, playIndex);
    });
}
Async::RequestId QueueSnapshotStore::removeSnapshots(QObject *context, const QStringList &keys,
                                                     std::function<void(int)> done)
{
    return m_client.queryValue(context, [keys](AppCore &core) {
        return core.queueSession()->removeSnapshots(keys);
    }, [done = std::move(done)](Async::Result<int> result) {
        if (result.ok() && done) done(*result.value);
    });
}
void QueueSnapshotStore::applySavedQueueLimits(bool regularUnlimited, bool radioUnlimited)
{
    m_client.post([regularUnlimited, radioUnlimited](AppCore &core) {
        core.queueSession()->applySavedQueueLimits(regularUnlimited, radioUnlimited);
    });
}
void QueueSnapshotStore::saveCurrentQueueAs(const QString &name)
{
    m_client.post([name](AppCore &core) { core.queueSession()->saveCurrentQueueAs(name); });
}
