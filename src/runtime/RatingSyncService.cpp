#include "runtime/RatingSyncService.h"
#include "db/Database.h"
#include "player/PlayerCore.h"
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <utility>

RatingSyncService::RatingSyncService(StoreFile databasePath, Database &database, PlayerCore &player, QObject *parent)
    : QObject(parent), m_databasePath(std::move(databasePath)), m_database(database), m_player(player) {}
RatingSyncService::~RatingSyncService() { Q_ASSERT(!running()); }
bool RatingSyncService::running() const { return m_thread != nullptr; }
void RatingSyncService::setLocalSource(bool local) { m_local = local; }
void RatingSyncService::applyTrackRating(const Track &track, int rating, const QString &surface)
{
    if (m_stopping) return;
    const auto old = m_database.trackRatingSnapshot(track.path);
    const bool ok = rating < 0 ? m_database.clearUserTrackRating(track.path) : m_database.setUserTrackRating(track.path, rating);
    if (!ok) { emit notice(QStringLiteral("Rating could not be saved: %1").arg(m_database.lastError()), 10000); return; }
    const bool queued = rating >= 0 ? m_database.setPendingTrackRatingWrite(track.path, rating, QStringLiteral("pending"))
                                    : m_database.clearPendingTrackRatingWrite(track.path);
    if (!queued) emit notice(QStringLiteral("Rating tag intent could not be saved: %1").arg(m_database.lastError()), 10000);
    Track eventTrack = track;
    if (eventTrack.musicBrainz.recordingId.isEmpty()) eventTrack.musicBrainz.recordingId = old.mbRecordingId;
    emit ratingEvent({eventTrack,old.hasUserRating,old.userRating0To100,old.effectiveRating0To100,rating,surface});
    const int effective = rating >= 0 ? rating : track.rating0To100;
    m_player.updateTrackRating(track.path,effective,rating >= 0);
    emit ratingChanged(track.path,effective,rating >= 0);
    emit queueChanged();
    if (rating >= 0 && m_local && queued) schedulePending();
}
void RatingSyncService::applyAlbumRating(const QString &artist, const QString &album, int rating)
{
    if (m_stopping) return;
    const bool ok = rating < 0 ? m_database.clearUserAlbumRating(artist,album) : m_database.setUserAlbumRating(artist,album,rating);
    if (ok) emit albumRatingChanged();
    else emit notice(QStringLiteral("Album rating could not be saved: %1").arg(m_database.lastError()),10000);
}
void RatingSyncService::start(QVector<Track> tracks, RatingTagSyncRequest::Scope scope)
{
    if (m_stopping) return;
    if (running()) {
        m_pending = true;
        emit notice(QStringLiteral("Rating tag sync already running; queued latest pending writes"), 5000);
        return;
    }
    if (tracks.isEmpty()) { emit notice(QStringLiteral("No rating tags to sync"),5000); return; }
    RatingTagSyncRequest request;
    request.scope = scope; request.tracks = std::move(tracks); request.linkRoots = m_database.linkRoots();
    auto *thread = new QThread(this);
    auto *worker = new RatingTagSyncWorker(m_databasePath,std::move(request));
    m_thread = thread; m_worker = worker;
    worker->moveToThread(thread);
    connect(thread,&QThread::started,worker,&RatingTagSyncWorker::run);
    connect(worker,&RatingTagSyncWorker::progress,this,[this](int checked,int total,const QString &) { emit progress(checked,total); });
    connect(worker,&RatingTagSyncWorker::finished,this,[this,thread](const RatingTagSyncSummary &summary,const QString &error) {
        m_worker = nullptr;
        for (const auto &update : summary.updates) {
            const auto current = m_database.trackRatingSnapshot(update.path);
            if (!current.found) continue;
            m_player.applyRatingSync(update.path,update.effectiveRating0To100);
            m_player.updateTrackRating(update.path,current.effectiveRating0To100,current.hasUserRating);
            emit ratingChanged(update.path,current.effectiveRating0To100,current.hasUserRating);
        }
        if (!summary.updates.isEmpty()) emit queueChanged();
        emit finished(summary,error);
        thread->quit();
    });
    connect(thread,&QThread::finished,worker,&QObject::deleteLater);
    connect(thread,&QThread::finished,thread,&QObject::deleteLater);
    connect(thread,&QThread::finished,this,[this] {
        m_thread = nullptr; m_worker = nullptr;
        if (m_stopping) { emit stopped(); return; }
        if (std::exchange(m_pending,false)) QTimer::singleShot(0,this,&RatingSyncService::retryPending);
    });
    thread->start();
}
void RatingSyncService::syncCurrentTrack()
{
    const auto track = m_player.currentTrack();
    if (!m_local || track.path.isEmpty() || track.effectiveRating0To100 < 0) {
        emit notice(QStringLiteral("No current local rated track to sync"), 5000);
        return;
    }
    start({track},RatingTagSyncRequest::Scope::Track);
}
void RatingSyncService::syncArtist(const QString &artist)
{
    if (!m_local || artist.isEmpty()) {
        emit notice(QStringLiteral("No current local artist to sync"), 5000);
        return;
    }
    QVector<Track> tracks;
    for (const auto &track : m_database.tracksWithUserRatings() + m_database.tracksWithPendingRatingWrites()) {
        if (track.albumArtistName == artist && std::none_of(tracks.cbegin(),tracks.cend(),[&track](const Track &queued) { return queued.path == track.path; })) tracks.append(track);
    }
    start(std::move(tracks),RatingTagSyncRequest::Scope::CurrentArtist);
}
void RatingSyncService::syncAll() { start(m_database.tracksWithUserRatings(),RatingTagSyncRequest::Scope::SavedRatedTracks); }
void RatingSyncService::retryPending() { start(m_database.tracksWithPendingRatingWrites(),RatingTagSyncRequest::Scope::PendingWrites); }
void RatingSyncService::schedulePending()
{
    emit notice(QStringLiteral("Queued rating tag write"), 3000);
    m_pending = true;
    QTimer::singleShot(0,this,[this] {
        if (m_stopping || running() || !std::exchange(m_pending,false)) return;
        retryPending();
    });
}
void RatingSyncService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true; m_pending = false;
    if (m_worker) m_worker->cancel();
    if (!m_thread) emit stopped();
}
