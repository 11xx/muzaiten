#include "runtime/ImportService.h"
#include "core/QtEventLoopBridge.h"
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

struct ImportService::DropRunner {
    muzaiten::native::EventLoop loop;
    std::unique_ptr<PlaylistDropImportWorker> worker;
    std::jthread thread;
};

ImportService::ImportService(StoreFile databasePath, StoreFile playlistDatabasePath, bool selectedMpd, QObject *parent)
    : QObject(parent), m_databasePath(std::move(databasePath)), m_legacyPlaylistDatabasePath(std::move(playlistDatabasePath)),
      m_selectedMpd(selectedMpd) {}
ImportService::~ImportService()
{
    m_alive.invalidate();
    m_mpdStopping.store(true, std::memory_order_release);
    wakeActiveMpdReply();
    if (m_mpdThread.joinable()) {
        m_mpdThread.join();
    }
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
bool ImportService::mpdRunning() const { return m_mpdWorker != nullptr; }
bool ImportService::dropRunning() const { return m_dropRunner != nullptr; }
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
                const auto admitted = m_mpdOwner->submitMpdImport(m_alive.token(), std::move(step), cancelled, std::move(complete));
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
    auto worker = std::make_shared<MpdImportWorker>(m_databasePath, request.configPath, request.musicDirectory,
        request.host, request.port, request.timeoutMs, std::move(writer), std::move(request.password));
    m_mpdWorker = worker;
    auto *ownerLoop = &muzaiten::core::currentOrQtBridgedEventLoop();
    const auto alive = m_alive.token();
    worker->progress.connect(alive, [this, ownerLoop, alive](int imported, int total) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, imported, total]() {
            emit mpdProgress(imported, total);
        });
    });
    auto finishedResult = std::make_shared<std::pair<int, QString>>();
    worker->finished.connect(alive, [finishedResult](int imported, QString error) {
        finishedResult->first = imported;
        finishedResult->second = std::move(error);
    });
    if (m_mpdThread.joinable()) {
        m_mpdThread.join();
    }
    m_mpdThread = std::jthread([this, worker, finishedResult, ownerLoop, alive]() {
        worker->run();
        const bool cancelled = worker->wasCancelled();
        const int imported = finishedResult->first;
        const QString error = finishedResult->second;
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, imported, error, cancelled]() {
            if (m_mpdThread.joinable()) {
                m_mpdThread.join();
            }
            m_mpdWorker.reset();
            emit mpdFinished(imported, error, cancelled);
            maybeStopped();
        });
    });
}
void ImportService::startDropWorker()
{
    if (m_dropRunner != nullptr) return;
    auto runner = std::make_shared<DropRunner>();
    runner->worker = std::make_unique<PlaylistDropImportWorker>(m_databasePath, m_legacyPlaylistDatabasePath);
    m_dropRunner = runner;
    m_dropWorker = runner->worker.get();
    auto *ownerLoop = &muzaiten::core::currentOrQtBridgedEventLoop();
    const auto alive = m_alive.token();
    m_dropWorker->playlistsCreated.connect(alive, [this, ownerLoop, alive](QVector<Playlist> playlists) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, playlists = std::move(playlists)]() mutable {
            for (const auto &playlist : playlists) m_importing.insert(playlist.id);
            emit playlistsCreated(std::move(playlists));
        });
    });
    m_dropWorker->itemsCommitted.connect(alive, [this, ownerLoop, alive](qint64 id, QVector<PlaylistItem> items) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, id, items = std::move(items)]() mutable {
            if (m_importing.contains(id)) emit playlistItemsAppended(id, std::move(items));
        });
    });
    m_dropWorker->playlistFinished.connect(alive, [this, ownerLoop, alive](qint64 id) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, id]() {
            m_importing.remove(id);
            emit playlistFinished(id);
        });
    });
    m_dropWorker->error.connect(alive, [this, ownerLoop, alive](const QString &message) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, message]() {
            m_dropError = message;
        });
    });
    m_dropWorker->finished.connect(alive, [this, ownerLoop, alive](bool interrupted) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, interrupted]() {
            finishDrops(interrupted);
        });
    });
    runner->thread = std::jthread([this, runner, ownerLoop, alive]() {
        runner->loop.run();
        runner->worker.reset();
        ownerLoop->post([this, runner, alive]() {
            if (runner->thread.joinable()) runner->thread.join();
            if (!alive.alive()) return;
            if (m_dropRunner == runner) {
                m_dropRunner.reset();
                m_dropWorker = nullptr;
                m_dropBusy = false;
                m_dropRetiring = false;
                if (!m_stopping && !m_pendingFiles.isEmpty()) importDroppedFiles(std::exchange(m_pendingFiles, {}));
                maybeStopped();
            }
        });
    });
}
void ImportService::importDroppedFiles(QStringList paths)
{
    if (m_stopping || m_legacyPlaylistDatabasePath.isEmpty() || paths.isEmpty()) return;
    if (m_dropBusy || m_dropRetiring) { m_pendingFiles.append(paths); return; }
    startDropWorker();
    m_dropBusy = true;
    auto runner = m_dropRunner;
    auto *worker = m_dropWorker;
    runner->loop.post([worker, paths = std::move(paths)]() mutable {
        worker->runFiles(std::move(paths));
    });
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
    m_dropRetiring = m_dropRunner != nullptr;
    m_dropWorker = nullptr;
    if (m_dropRunner != nullptr) {
        auto runner = m_dropRunner;
        runner->loop.post([runner]() {
            runner->worker.reset();
            runner->loop.quit();
        });
    }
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
    if (m_dropRunner != nullptr && !m_dropBusy) {
        auto runner = m_dropRunner;
        runner->loop.post([runner]() {
            runner->worker.reset();
            runner->loop.quit();
        });
    }
    maybeStopped();
}
void ImportService::maybeStopped() { if (m_stopping && idle()) emit stopped(); }
