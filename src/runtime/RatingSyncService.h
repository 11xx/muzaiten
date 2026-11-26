#pragma once

#include "app/StoreFile.h"
#include "domain/RatingIntents.h"

#include "scanner/RatingTagSyncWorker.h"
#include <QObject>
#include <QThreadPool>
#include <functional>
#include <QPointer>
#include <string>
#include <vector>

class Database;
class CoreRatingWorker;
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
    QString annotation = {};
};
Q_DECLARE_METATYPE(RatingChange)

struct RatingEditAck {
    QString error, edit, file, recording;
    int rating = -1;
    std::vector<std::string> revisions = {};
};

class RatingSyncService final : public QObject {
    Q_OBJECT
public:
    RatingSyncService(StoreFile databasePath, Database &database, PlayerCore &player,
                      QObject *parent = nullptr, bool isolated = false);
    ~RatingSyncService() override;
    bool running() const;
    void bindCoreOwner(muzaiten::domain::DomainCoordinator &owner);
    void startCoreRatingWorker();
    void selectTrackForRating(QString path, std::function<void(Track, QString)> reply);
    void applyIsolatedRating(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
                             QString surface = {}, std::function<bool()> stillCurrent = {},
                             std::optional<std::vector<std::string>> expectedHeads = {},
                             QString expectedSubject = {}, bool immediateRead = false);
    void editPersonalAnnotation(QString subject, const QString &preference, int rating,
        std::optional<std::vector<std::string>> expectedHeads, std::function<void(QString, QString)> reply);
    void editPersonalAnnotation(QString subject, const QString &preference, int rating,
        std::optional<std::vector<std::string>> expectedHeads,
        std::function<void(QString, std::vector<std::string>, QString)> reply);
    bool isolated() const { return m_isolated; }
    using ReviewReply = std::function<void(std::vector<muzaiten::domain::RatingReviewRow>, QString)>;
    void review(std::optional<std::int64_t> before, ReviewReply reply);
    using RecordingReviewReply = std::function<void(std::string, std::vector<muzaiten::domain::RatingReviewRow>,
        std::vector<muzaiten::domain::RatingSplitChoice>, QString)>;
    void reviewRecording(Track track, std::string recording, std::optional<std::string> split, RecordingReviewReply reply);
    void splitRecording(std::string link, std::function<void(std::string, QString)> reply);
    void resolve(const muzaiten::domain::RatingReviewRow &row, bool apply, std::function<void(QString)> reply);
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
    CoreRatingWorker *m_publication = nullptr;
    QThreadPool m_coreReadPool;
    int m_activeCoreReads = 0;
    QThread *m_thread = nullptr;
    RatingTagSyncWorker *m_worker = nullptr;
    bool m_pending = false;
    bool m_local = true;
    bool m_stopping = false;
};
