#include "runtime/ImportService.h"
#include "domain/DomainCoordinator.h"
#include "mpd/MpdImportWorker.h"
#include "playlist/PlaylistDropImportWorker.h"

#include <QPointer>
#include <QThread>
#include <chrono>
#include <condition_variable>
#include <utility>

struct ImportService::MpdWriterReply {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool aborted = false;
    muzaiten::domain::CoreResult<bool> result{false};

    void complete(muzaiten::domain::CoreResult<bool> value)
    {
        {
            std::scoped_lock lock(mutex);
            if (done) return;
            result = std::move(value);
            done = true;
        }
        cv.notify_all();
    }

    void abort()
    {
        {
            std::scoped_lock lock(mutex);
            if (done) return;
            aborted = true;
            done = true;
        }
        cv.notify_all();
    }
};

ImportService::ImportService(StoreFile databasePath, StoreFile playlistDatabasePath, bool selectedMpd, QObject *parent)
    : QObject(parent), m_databasePath(std::move(databasePath)), m_legacyPlaylistDatabasePath(std::move(playlistDatabasePath)),
      m_selectedMpd(selectedMpd) {}
ImportService::~ImportService()
{
    m_mpdStopping.store(true, std::memory_order_release);
    wakeActiveMpdReply();
    Q_ASSERT(idle());
}

void ImportService::wakeActiveMpdReply()
{
    std::shared_ptr<MpdWriterReply> active;
    {
        std::scoped_lock lock(m_mpdReplyMutex);
        active = m_activeMpdReply.lock();
    }
    if (active) active->abort();
}
bool ImportService::mpdRunning() const { return m_mpdThread != nullptr; }
bool ImportService::dropRunning() const { return m_dropThread != nullptr; }
bool ImportService::idle() const { return !mpdRunning() && !dropRunning(); }
void ImportService::importMpd(MpdImportRequest request)
{
    if (m_stopping || mpdRunning()) { emit notice(QStringLiteral("MPD import is already running"),5000); return; }
    if (request.musicDirectory.isEmpty()) { emit notice(QStringLiteral("Configure an MPD source first."),5000); return; }
    if (m_selectedMpd && !m_mpdOwner) {
        emit mpdFinished(0, QStringLiteral("The selected MPD store is unavailable"), false);
        return;
    }
    emit notice(QStringLiteral("Starting MPD import from %1:%2").arg(request.host).arg(request.port), 0);
    MpdImportWorker::Writer writer;
    if (m_mpdOwner) {
        // The transport thread waits for exactly one writer step. The
        // runtime event loop and the Core lane remain free between steps.
        writer = [this, self = QPointer<ImportService>(this)](MpdCatalogue::Step step, const auto &cancelled, bool &more, QString &error) {
            using namespace muzaiten::domain;
            if (m_mpdStopping.load(std::memory_order_acquire) || (cancelled && cancelled->load(std::memory_order_acquire))) {
                error = QStringLiteral("MPD import canceled");
                return false;
            }
            auto reply = std::make_shared<MpdWriterReply>();
            {
                std::scoped_lock lock(m_mpdReplyMutex);
                if (m_mpdStopping.load(std::memory_order_acquire)) {
                    error = QStringLiteral("MPD import canceled");
                    return false;
                }
                m_activeMpdReply = reply;
            }
            const auto clearActive = [this, reply]() {
                std::scoped_lock lock(m_mpdReplyMutex);
                if (m_activeMpdReply.lock() == reply) {
                    m_activeMpdReply.reset();
                }
            };
            struct CompletionGuard {
                std::shared_ptr<MpdWriterReply> reply;
                ~CompletionGuard()
                {
                    if (reply) reply->abort();
                }
            };
            auto guard = std::make_shared<CompletionGuard>(CompletionGuard{reply});
            const bool queued = QMetaObject::invokeMethod(this, [this, self, reply, guard = std::move(guard), step = std::move(step), cancelled]() mutable {
                if (!self || m_stopping || !m_mpdOwner) {
                    reply->abort();
                    return;
                }
                const auto complete = [reply, guard](CoreResult<bool> result) mutable {
                    reply->complete(std::move(result));
                    guard.reset();
                };
                const auto admitted = m_mpdOwner->submitMpdImport(this, std::move(step), cancelled, std::move(complete));
                if (!admitted) {
                    reply->complete(std::unexpected(admitted.error()));
                    guard.reset();
                }
            }, Qt::QueuedConnection);
            if (!queued) {
                clearActive();
                error = QStringLiteral("Could not reach the selected MPD writer");
                return false;
            }
            {
                std::unique_lock lock(reply->mutex);
                while (!reply->done) {
                    if (m_mpdStopping.load(std::memory_order_acquire) || (cancelled && cancelled->load(std::memory_order_acquire))) {
                        reply->aborted = true;
                        reply->done = true;
                        break;
                    }
                    reply->cv.wait_for(lock, std::chrono::milliseconds(50));
                }
            }
            clearActive();
            if (reply->aborted || !reply->result) {
                error = reply->aborted
                    ? QStringLiteral("MPD import canceled")
                    : QString::fromStdString(reply->result.error().detail);
                return false;
            }
            more = *reply->result;
            return true;
        };
    }
    auto *thread = new QThread(this);
    auto *worker = new MpdImportWorker(m_databasePath, request.configPath, request.musicDirectory,
        request.host, request.port, request.timeoutMs, std::move(writer), std::move(request.password));
    m_mpdThread = thread;
    m_mpdWorker = worker;
    worker->moveToThread(thread);
    connect(thread, &QThread::started, worker, &MpdImportWorker::run);
    connect(worker, &MpdImportWorker::progress, this, &ImportService::mpdProgress);
    connect(worker, &MpdImportWorker::finished, this, [this, thread, worker](int imported, const QString &error) {
        const bool cancelled = worker->wasCancelled();
        m_mpdWorker = nullptr;
        connect(thread, &QThread::finished, this, [this, imported, error, cancelled] {
            m_mpdThread = nullptr;
            emit mpdFinished(imported, error, cancelled);
            maybeStopped();
        });
        thread->quit();
    });
    connect(thread, &QThread::finished, worker, &QObject::deleteLater);
    connect(thread, &QThread::finished, thread, [thread] {
        thread->wait();
        thread->deleteLater();
    });
    thread->start();
}
void ImportService::startDropWorker()
{
    if (m_dropThread) return;
    auto *thread = new QThread(this);
    auto *worker = new PlaylistDropImportWorker(m_databasePath,m_legacyPlaylistDatabasePath);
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
    connect(worker, &PlaylistDropImportWorker::error, this, [this](const QString &message) {
        m_dropError = message;
    });
    connect(worker,&PlaylistDropImportWorker::finished,this,&ImportService::finishDrops);
    connect(thread,&QThread::finished,worker,&QObject::deleteLater);
    connect(thread, &QThread::finished, thread, [thread] {
        thread->wait();
        thread->deleteLater();
    });
    connect(thread,&QThread::finished,this,[this] {
        m_dropThread = nullptr; m_dropWorker = nullptr; m_dropBusy = false; m_dropRetiring = false;
        if (!m_stopping && !m_pendingFiles.isEmpty()) importDroppedFiles(std::exchange(m_pendingFiles,{}));
        maybeStopped();
    });
    thread->start();
}
void ImportService::importDroppedFiles(QStringList paths)
{
    if (m_stopping || m_legacyPlaylistDatabasePath.isEmpty() || paths.isEmpty()) return;
    if (m_dropBusy || m_dropRetiring) { m_pendingFiles.append(paths); return; }
    startDropWorker();
    m_dropBusy = true;
    QMetaObject::invokeMethod(m_dropWorker,[worker = m_dropWorker,paths = std::move(paths)]() mutable { worker->runFiles(std::move(paths)); },Qt::QueuedConnection);
}
void ImportService::finishDrops(bool interrupted)
{
    m_dropBusy = false;
    if (!interrupted && !m_stopping) {
        if (!m_pendingFiles.isEmpty()) { importDroppedFiles(std::exchange(m_pendingFiles,{})); return; }
    }
    for (qint64 id : std::as_const(m_importing)) emit playlistFinished(id);
    m_importing.clear();
    m_pendingFiles.clear();
    emit dropFinished(interrupted, std::exchange(m_dropError, {}));
    m_dropRetiring = m_dropThread != nullptr;
    m_dropWorker = nullptr;
    if (m_dropThread) m_dropThread->quit();
}
void ImportService::stopPlaylistImport(qint64 id)
{
    if (m_dropWorker) m_dropWorker->skipPlaylist(id);
    m_importing.remove(id);
    emit playlistFinished(id);
}
void ImportService::cancelMpd()
{
    if (m_mpdWorker) m_mpdWorker->cancel();
    wakeActiveMpdReply();
}
void ImportService::cancelDrops()
{
    m_pendingFiles.clear();
    if (m_dropWorker) m_dropWorker->requestStop();
}
void ImportService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true;
    m_mpdStopping.store(true, std::memory_order_release);
    cancelMpd(); cancelDrops();
    if (m_dropThread && !m_dropBusy) m_dropThread->quit();
    maybeStopped();
}
void ImportService::maybeStopped() { if (m_stopping && idle()) emit stopped(); }
