#pragma once

#include "core/AsyncResult.h"

#include <QObject>
#include <QJsonObject>
#include <QStringList>
#include <QVector>
#include <functional>

class CoreClient;
class SettingsMirror;
struct Track;

// Frontend queue presentation. Durable queue policy belongs to QueueSession.
class QueueSnapshotStore final : public QObject {
    Q_OBJECT
public:
    QueueSnapshotStore(CoreClient &client, SettingsMirror &state, QObject *parent = nullptr);
    QString queueId() const;
    QString sourceKind() const;
    qint64 sourcePlaylistId() const;
    QString sourcePlaylistCoreId() const;
    QString sourceName() const;
    bool playlistLiveMirror() const;
    int playlistDiffAdded() const;
    int playlistDiffRemoved() const;
    int playlistDiffMoved() const;
    int playlistDiffEphemeral() const;
    void setQueueIdentity(const QString &id, const QString &kind = QStringLiteral("queue"),
                          qint64 playlistId = 0, const QString &name = {}, const QString &coreId = {});
    void setBasePlaylistTracks(const QVector<Track> &tracks);
    void setPlaylistLiveMirror(bool enabled);
    void setPlaylistMirrorSuppressed(bool suppressed);
    void saveQueueState();
    void scheduleQueueStateSave(bool immediate = false);
    QJsonObject queueSnapshotObject(const QString &name, const QString &source = {}) const;
    QJsonObject loadQueueSnapshotsRoot() const;
    QJsonObject queueSnapshotByKey(const QString &key) const;
    void ensureLoaded();
    void withSnapshots(QObject *context, std::function<void(QJsonObject)> done);
    int savedQueueLimitSetting() const;
    int radioSavedQueueLimitSetting() const;
    bool savedQueueUnlimitedSetting() const;
    bool radioSavedQueueUnlimitedSetting() const;
    void ensureCurrentQueueIdentity();
    bool currentQueueBacklogEligible() const;
    QJsonObject captureCurrentQueueSnapshot(const QString &source = {});
    void pushQueueSnapshotToBacklog(const QJsonObject &snapshot);
    void pushCurrentQueueToBacklog(const QString &name, const QString &source = {});
    void snapshotCurrentQueueAsPrevious(const QString &source = {});
    void markQueueAsSpontaneous(const QString &id = {});
    void restoreSnapshot(const QJsonObject &snapshot, const QString &snapshotKey, int playIndex);
    Async::RequestId removeSnapshots(QObject *context, const QStringList &keys, std::function<void(int)> done);
    void applySavedQueueLimits(bool regularUnlimited, bool radioUnlimited);
    void saveCurrentQueueAs(const QString &name);
signals:
    void sourceChanged();
    void snapshotsChanged();
    void playlistItemsChanged();
private:
    CoreClient &m_client;
    SettingsMirror &m_state;
};
