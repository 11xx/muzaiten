#pragma once

#include "app/StoreFile.h"

#include "scanner/RatingTagSyncWorker.h"
#include <QObject>
#include <functional>
#include <QPointer>

class Database;
class PlayerCore;
class QThread;
namespace muzaiten::domain { class DomainCoordinator; }

struct RatingChange {
    Track track;
    bool hadOldUserRating = false;
    int oldUserRating0To100 = -1;
    int oldEffectiveRating0To100 = -1;
    int newRating0To100 = -1;
    QString sourceSurface;
};
Q_DECLARE_METATYPE(RatingChange)

class RatingSyncService final : public QObject {
    Q_OBJECT
public:
    RatingSyncService(StoreFile databasePath, Database &database, PlayerCore &player,
                      QObject *parent = nullptr, bool isolated = false);
    ~RatingSyncService() override;
    bool running() const;
    void bindCoreOwner(muzaiten::domain::DomainCoordinator &owner);
    void applyIsolatedRating(const Track &track, int rating, std::function<void(QString)> reply);
    void applyTrackRating(const Track &track, int rating0To100, const QString &sourceSurface);
    void applyAlbumRating(const QString &artist, const QString &album, int rating0To100);
    void start(QVector<Track> tracks, RatingTagSyncRequest::Scope scope);
    void syncCurrentTrack();
    void syncArtist(const QString &artist);
    void syncAll();
    void retryPending();
    void schedulePending();
    void setLocalSource(bool local);
    void shutdown();
signals:
    void ratingChanged(QString path, int effectiveRating, bool hasUserRating);
    void ratingEvent(RatingChange value);
    void albumRatingChanged();
    void progress(int checked, int total);
    void finished(RatingTagSyncSummary summary, QString error);
    void queueChanged();
    void notice(QString message, int timeoutMs);
    void stopped();
private:
    bool legacySyncAvailable();
    const bool m_isolated;
    QPointer<muzaiten::domain::DomainCoordinator> m_coreOwner;
    StoreFile m_databasePath;
    Database &m_database;
    PlayerCore &m_player;
    QThread *m_thread = nullptr;
    RatingTagSyncWorker *m_worker = nullptr;
    bool m_pending = false;
    bool m_local = true;
    bool m_stopping = false;
};
