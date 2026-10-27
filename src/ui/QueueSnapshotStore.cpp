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

namespace {
QJsonObject trackToJson(const Track &track)
{
    QJsonObject root;
    root.insert(QStringLiteral("path"), track.path);
    root.insert(QStringLiteral("parentDir"), track.parentDir);
    root.insert(QStringLiteral("filename"), track.filename);
    root.insert(QStringLiteral("title"), track.title);
    root.insert(QStringLiteral("artistName"), track.artistName);
    root.insert(QStringLiteral("albumArtistName"), track.albumArtistName);
    root.insert(QStringLiteral("albumTitle"), track.albumTitle);
    root.insert(QStringLiteral("date"), track.date);
    root.insert(QStringLiteral("originalDate"), track.originalDate);
    root.insert(QStringLiteral("trackNumber"), track.trackNumber);
    root.insert(QStringLiteral("discNumber"), track.discNumber);
    root.insert(QStringLiteral("durationMs"), QString::number(track.durationMs));
    root.insert(QStringLiteral("rating0To100"), track.rating0To100);
    root.insert(QStringLiteral("effectiveRating0To100"), track.effectiveRating0To100);
    root.insert(QStringLiteral("hasUserRating"), track.hasUserRating);
    root.insert(QStringLiteral("fileSize"), QString::number(track.fileSize));
    root.insert(QStringLiteral("missing"), track.missing);
    // Technical fields the playback path needs — codec especially, since the DSD
    // output strategy (native vs PCM) keys off it. Without these a restored queue
    // would lose its codec and silently fall back to PCM for DSD.
    root.insert(QStringLiteral("codec"), track.codec);
    root.insert(QStringLiteral("sampleRateHz"), track.sampleRateHz);
    root.insert(QStringLiteral("bitrateKbps"), track.bitrateKbps);
    root.insert(QStringLiteral("channels"), track.channels);
    root.insert(QStringLiteral("bitDepth"), track.bitDepth);
    return root;
}

}

QueueSnapshotStore::QueueSnapshotStore(CoreClient &client, SettingsMirror &state, QObject *parent)
    : QObject(parent), m_client(client), m_state(state)
{
    connect(&client, &CoreClient::snapshotChanged, this,
        [this, previous = client.snapshot().queue](const PlayerSnapshot &snapshot) mutable {
            const auto &queue = snapshot.queue;
            if (previous.id == queue.id && previous.sourceKind == queue.sourceKind
                && previous.sourcePlaylistId == queue.sourcePlaylistId && previous.sourceName == queue.sourceName) return;
            previous = queue;
            emit sourceChanged();
        });
    connect(&state, &SettingsMirror::changed, this, [this](const QString &key) {
        if (key == QStringLiteral("queue.snapshots")) emit snapshotsChanged();
    });
    connect(&client, &CoreClient::playlistsChanged, this, &QueueSnapshotStore::playlistItemsChanged);
}
QString QueueSnapshotStore::queueId() const { return m_client.snapshot().queue.id; }
QString QueueSnapshotStore::sourceKind() const { return m_client.snapshot().queue.sourceKind; }
qint64 QueueSnapshotStore::sourcePlaylistId() const { return m_client.snapshot().queue.sourcePlaylistId; }
QString QueueSnapshotStore::sourceName() const { return m_client.snapshot().queue.sourceName; }
void QueueSnapshotStore::setQueueIdentity(const QString &id, const QString &kind, qint64 playlistId, const QString &name)
{
    m_client.post([id, kind, playlistId, name](AppCore &core) {
        core.queueSession()->setQueueIdentity(id, kind, playlistId, name);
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
    for (const Track &track : queue.tracks) tracks.append(trackToJson(track));
    QJsonObject result{{QStringLiteral("id"), queue.id}, {QStringLiteral("name"), name},
                       {QStringLiteral("savedAt"), QDateTime::currentSecsSinceEpoch()},
                       {QStringLiteral("tracks"), tracks}, {QStringLiteral("index"), queue.currentIndex},
                       {QStringLiteral("playNextInsertIndex"), queue.playNextInsertIndex},
                       {QStringLiteral("sourceKind"), queue.sourceKind},
                       {QStringLiteral("sourcePlaylistId"), QString::number(queue.sourcePlaylistId)},
                       {QStringLiteral("sourceName"), queue.sourceName}};
    if (!source.isEmpty()) result.insert(QStringLiteral("source"), source);
    return result;
}
QJsonObject QueueSnapshotStore::loadQueueSnapshotsRoot() const
{
    return QJsonDocument::fromJson(m_state.setting(QStringLiteral("queue.snapshots")).toUtf8()).object();
}
QJsonObject QueueSnapshotStore::queueSnapshotByKey(const QString &key) const
{
    const auto root = loadQueueSnapshotsRoot();
    const auto matches = [&key](const QJsonObject &value) {
        return value.value(QStringLiteral("id")).toString() == key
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
bool QueueSnapshotStore::currentQueueBacklogEligible() const { return !m_client.snapshot().queue.tracks.isEmpty() && sourceKind() == QStringLiteral("queue"); }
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
