#include "runtime/ImportService.h"
#include "mpd/MpdImportWorker.h"
#include <QThread>
#include <algorithm>
#include <utility>

ImportService::ImportService(StoreFile databasePath, StoreFile playlistDatabasePath, QObject *parent)
    : QObject(parent), m_databasePath(std::move(databasePath)), m_playlistDatabasePath(std::move(playlistDatabasePath)) {}
ImportService::~ImportService() { Q_ASSERT(idle()); }
bool ImportService::mpdRunning() const { return m_mpdThread != nullptr; }
bool ImportService::dropRunning() const { return m_dropThread != nullptr; }
bool ImportService::idle() const { return !mpdRunning() && !dropRunning(); }
void ImportService::importMpd(MpdImportRequest request)
{
    if (m_stopping || mpdRunning()) { emit notice(QStringLiteral("MPD import is already running"),5000); return; }
    if (request.musicDirectory.isEmpty()) { emit notice(QStringLiteral("Configure an MPD source first."),5000); return; }
    emit notice(QStringLiteral("Starting MPD import from %1:%2").arg(request.host).arg(request.port), 0);
    auto *thread = new QThread(this);
    auto *worker = new MpdImportWorker(m_databasePath,request.configPath,request.musicDirectory,request.host,request.port,request.timeoutMs);
    m_mpdThread = thread; m_mpdWorker = worker; m_mpdCanceled = false;
    worker->moveToThread(thread);
    connect(thread,&QThread::started,worker,&MpdImportWorker::run);
    connect(worker,&MpdImportWorker::progress,this,&ImportService::mpdProgress);
    connect(worker,&MpdImportWorker::finished,this,[this,thread](int imported,const QString &error) {
        m_mpdWorker = nullptr;
        emit mpdFinished(imported,error,m_mpdCanceled);
        thread->quit();
    });
    connect(thread,&QThread::finished,worker,&QObject::deleteLater);
    connect(thread,&QThread::finished,thread,&QObject::deleteLater);
    connect(thread,&QThread::finished,this,[this] { m_mpdThread = nullptr; m_mpdWorker = nullptr; maybeStopped(); });
    thread->start();
}
void ImportService::startDropWorker()
{
    if (m_dropThread) return;
    auto *thread = new QThread(this);
    auto *worker = new PlaylistDropImportWorker(m_databasePath,m_playlistDatabasePath);
    m_dropThread = thread; m_dropWorker = worker;
    worker->moveToThread(thread);
    connect(worker,&PlaylistDropImportWorker::playlistsCreated,this,[this](QVector<Playlist> playlists) {
        for (const auto &playlist : playlists) m_importing.insert(playlist.id);
        emit playlistsCreated(std::move(playlists));
    });
    connect(worker,&PlaylistDropImportWorker::itemsCommitted,this,[this](qint64 id,QVector<PlaylistItem> items) {
        if (m_importing.contains(id)) emit playlistItemsAppended(id,std::move(items));
    });
    connect(worker,&PlaylistDropImportWorker::playlistFinished,this,[this](qint64 id) { m_importing.remove(id); emit playlistFinished(id); });
    connect(worker,&PlaylistDropImportWorker::error,this,[this](const QString &message) { emit notice(QStringLiteral("Import error: %1").arg(message),6000); });
    connect(worker,&PlaylistDropImportWorker::finished,this,&ImportService::finishDrops);
    connect(thread,&QThread::finished,worker,&QObject::deleteLater);
    connect(thread,&QThread::finished,thread,&QObject::deleteLater);
    connect(thread,&QThread::finished,this,[this] {
        m_dropThread = nullptr; m_dropWorker = nullptr; m_dropBusy = false; m_dropRetiring = false;
        if (!m_stopping && !m_pendingFiles.isEmpty()) importDroppedFiles(std::exchange(m_pendingFiles,{}));
        else if (!m_stopping && !m_pendingJobs.isEmpty()) importDroppedPlaylists(std::exchange(m_pendingJobs,{}));
        maybeStopped();
    });
    thread->start();
}
void ImportService::importDroppedFiles(QStringList paths)
{
    if (m_stopping || paths.isEmpty()) return;
    if (m_dropBusy || m_dropRetiring) { m_pendingFiles.append(paths); return; }
    startDropWorker();
    m_dropBusy = true;
    QMetaObject::invokeMethod(m_dropWorker,[worker = m_dropWorker,paths = std::move(paths)]() mutable { worker->runFiles(std::move(paths)); },Qt::QueuedConnection);
}
void ImportService::runDrops(QVector<DropImportJob> jobs)
{
    m_dropBusy = true;
    QMetaObject::invokeMethod(m_dropWorker,[worker = m_dropWorker,jobs = std::move(jobs)]() mutable { worker->run(std::move(jobs)); },Qt::QueuedConnection);
}
void ImportService::importDroppedPlaylists(QVector<DropImportJob> jobs)
{
    if (m_stopping || jobs.isEmpty()) return;
    for (const auto &job : jobs) m_importing.insert(job.playlistId);
    if (m_dropBusy || m_dropRetiring) { m_pendingJobs.append(jobs); return; }
    startDropWorker(); runDrops(std::move(jobs));
}
void ImportService::finishDrops(bool interrupted)
{
    m_dropBusy = false;
    if (!interrupted && !m_stopping) {
        if (!m_pendingFiles.isEmpty()) { importDroppedFiles(std::exchange(m_pendingFiles,{})); return; }
        if (!m_pendingJobs.isEmpty()) { runDrops(std::exchange(m_pendingJobs,{})); return; }
    }
    for (qint64 id : std::as_const(m_importing)) emit playlistFinished(id);
    m_importing.clear();
    m_pendingJobs.clear(); m_pendingFiles.clear();
    emit dropFinished(interrupted);
    m_dropRetiring = m_dropThread != nullptr;
    m_dropWorker = nullptr;
    if (m_dropThread) m_dropThread->quit();
}
void ImportService::stopPlaylistImport(qint64 id)
{
    m_pendingJobs.erase(std::remove_if(m_pendingJobs.begin(),m_pendingJobs.end(),[id](const auto &job) { return job.playlistId == id; }),m_pendingJobs.end());
    if (m_dropWorker) m_dropWorker->skipPlaylist(id);
    m_importing.remove(id);
    emit playlistFinished(id);
}
void ImportService::cancelMpd() { m_mpdCanceled = true; if (m_mpdWorker) m_mpdWorker->cancel(); }
void ImportService::cancelDrops()
{
    m_pendingFiles.clear();
    for (const auto &job : std::as_const(m_pendingJobs)) {
        m_importing.remove(job.playlistId);
        emit playlistFinished(job.playlistId);
    }
    m_pendingJobs.clear();
    if (m_dropWorker) m_dropWorker->requestStop();
}
void ImportService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true; cancelMpd(); cancelDrops();
    if (m_dropThread && !m_dropBusy) m_dropThread->quit();
    maybeStopped();
}
void ImportService::maybeStopped() { if (m_stopping && idle()) emit stopped(); }
