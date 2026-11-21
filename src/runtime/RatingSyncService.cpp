#include "runtime/RatingSyncService.h"
#include "db/Database.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/TypeId.h"
#include <QDateTime>
#include "player/PlayerCore.h"
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <utility>

RatingSyncService::RatingSyncService(StoreFile databasePath, Database &database, PlayerCore &player, QObject *parent, bool isolated)
    : QObject(parent), m_isolated(isolated), m_databasePath(std::move(databasePath)), m_database(database), m_player(player) {}
RatingSyncService::~RatingSyncService() { Q_ASSERT(!running()); }
bool RatingSyncService::running() const { return m_thread != nullptr; }
void RatingSyncService::setLocalSource(bool local) { m_local = local; }
void RatingSyncService::bindCoreOwner(muzaiten::domain::DomainCoordinator &owner)
{
    Q_ASSERT(m_isolated);
    m_coreOwner = &owner;
}

void RatingSyncService::applyIsolatedRating(const Track &track, int rating, std::function<void(QString)> reply)
{
    using namespace muzaiten::domain;
    if (m_stopping || !m_coreOwner || !m_local || rating < -1 || rating > 100) {
        reply(QStringLiteral("Core recording rating is unavailable"));
        return;
    }
    const auto path = track.path.toUtf8().toStdString();
    auto selected = std::make_shared<std::optional<RatingSelection>>();
    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    const auto at = QDateTime::currentMSecsSinceEpoch();
    auto read = m_coreOwner->readPair(this, [path, selected](const PairedRead &snapshot, const auto &) -> CoreResult<void> {
        auto selection = snapshot.core.ratingSelection(path);
        if (!selection) return std::unexpected(selection.error());
        *selected = std::move(*selection);
        return {};
    }, [this, selected, reply, id, at, rating, path = track.path](CoreResult<PairedCut> result) {
        if (!result) {
            reply(QString::fromStdString(result.error().detail));
            return;
        }
        if (!*selected || !m_coreOwner || m_stopping) {
            reply(QStringLiteral("The selected file has no current accepted Core recording"));
            return;
        }
        const RatingEdit value{rating < 0 ? std::nullopt : std::optional(static_cast<unsigned>(rating))};
        auto sent = m_coreOwner->submit(this, {id, EditLocalRating{**selected, at, value}, {}},
            [this, reply, path, rating](CoreResult<CoreCommandOutcome> saved) {
                if (!saved) {
                    reply(QString::fromStdString(saved.error().detail));
                    return;
                }
                m_player.updateTrackRating(path, rating, rating >= 0, /*useFileFallback=*/false);
                emit ratingChanged(path, rating, rating >= 0);
                emit queueChanged();
                reply({});
            });
        if (!sent) reply(QString::fromStdString(sent.error().detail));
    });
    if (!read) reply(QString::fromStdString(read.error().detail));
}

bool RatingSyncService::legacySyncAvailable()
{
    if (!m_isolated) return true;
    emit notice(QStringLiteral("Rating tag Apply is unavailable in the isolated catalogue"), 5000);
    return false;
}

void RatingSyncService::applyTrackRating(const Track &track, int rating, const QString &surface)
{
    if (m_stopping) return;
    if (m_isolated) {
        applyIsolatedRating(track, rating, [this](QString error) {
            if (!error.isEmpty()) emit notice(QStringLiteral("Rating could not be saved. %1").arg(error), 10000);
        });
        return;
    }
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
    if (m_isolated) {
        emit notice(QStringLiteral("Album rating requires an explicit Core release selection"), 5000);
        return;
    }
    const bool ok = rating < 0 ? m_database.clearUserAlbumRating(artist,album) : m_database.setUserAlbumRating(artist,album,rating);
    if (ok) emit albumRatingChanged();
    else emit notice(QStringLiteral("Album rating could not be saved: %1").arg(m_database.lastError()),10000);
}
void RatingSyncService::start(QVector<Track> tracks, RatingTagSyncRequest::Scope scope)
{
    if (m_stopping || !legacySyncAvailable()) return;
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
    if (!legacySyncAvailable()) return;
    const auto track = m_player.currentTrack();
    if (!m_local || track.path.isEmpty() || track.effectiveRating0To100 < 0) {
        emit notice(QStringLiteral("No current local rated track to sync"), 5000);
        return;
    }
    start({track},RatingTagSyncRequest::Scope::Track);
}
void RatingSyncService::syncArtist(const QString &artist)
{
    if (!legacySyncAvailable()) return;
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
void RatingSyncService::syncAll()
{
    if (legacySyncAvailable()) start(m_database.tracksWithUserRatings(), RatingTagSyncRequest::Scope::SavedRatedTracks);
}
void RatingSyncService::retryPending()
{
    if (legacySyncAvailable()) start(m_database.tracksWithPendingRatingWrites(), RatingTagSyncRequest::Scope::PendingWrites);
}
void RatingSyncService::schedulePending()
{
    if (!legacySyncAvailable()) return;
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
