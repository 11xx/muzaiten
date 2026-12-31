#include "runtime/ImportService.h"
#include "native/EventLoop.h"
#include "domain/DomainCoordinator.h"
#include "mpd/MpdImportWorker.h"
#include "playlist/PlaylistDropImportWorker.h"

#include <cassert>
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

// Ends the wait of the transport thread when a step is dropped unanswered.
struct ImportService::MpdWriterGuard {
    std::shared_ptr<MpdWriterReply> reply;
    ~MpdWriterGuard()
    {
        if (reply) reply->abort();
    }
};

struct ImportService::DropRunner {
    muzaiten::native::EventLoop loop;
    std::unique_ptr<PlaylistDropImportWorker> worker;
    std::jthread thread;
};

ImportService::ImportService(StoreFile databasePath, StoreFile playlistDatabasePath, bool selectedMpd)
    : m_databasePath(std::move(databasePath)), m_legacyPlaylistDatabasePath(std::move(playlistDatabasePath)),
      m_selectedMpd(selectedMpd) {}
ImportService::~ImportService()
{
    m_alive.invalidate();
    m_mpdStopping.store(true, std::memory_order_release);
    wakeActiveMpdReply();
    if (m_mpdThread.joinable()) {
        m_mpdThread.join();
    }
    assert(idle());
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
void ImportService::submitMpdStep(std::shared_ptr<MpdWriterGuard> guard, std::shared_ptr<const MpdCatalogue::Step> step,
                                  std::shared_ptr<const std::atomic_bool> cancelled)
{
    using namespace muzaiten::domain;
    if (m_stopping || !m_mpdOwner || (cancelled && cancelled->load(std::memory_order_acquire))) return;
    const auto admitted = m_mpdOwner->submitMpdImport(m_alive.token(), *step, cancelled,
        [guard](CoreResult<bool> result) { guard->reply->complete(std::move(result)); });
    if (admitted) return;
    if (admitted.error().code != CoreErrorCode::Busy) {
        guard->reply->complete(std::unexpected(admitted.error()));
        return;
    }
    // Scans and edits share the writer. A full writer has not taken the step,
    // so the import waits for its turn instead of failing.
    muzaiten::native::EventLoop::requireCurrent().scheduleAfter(std::chrono::milliseconds(50),
        [this, alive = m_alive.token(), guard = std::move(guard), step = std::move(step), cancelled = std::move(cancelled)]() mutable {
            if (!alive.alive()) return;
            submitMpdStep(std::move(guard), std::move(step), std::move(cancelled));
        });
}
bool ImportService::mpdRunning() const { return m_mpdWorker != nullptr; }
bool ImportService::dropRunning() const { return m_dropRunner != nullptr; }
bool ImportService::idle() const { return !mpdRunning() && !dropRunning(); }
void ImportService::importMpd(MpdImportRequest request)
{
    if (m_stopping || mpdRunning()) { notice("MPD import is already running", 5000); return; }
    if (request.musicDirectory.empty()) { notice("Configure an MPD source first.", 5000); return; }
    if (m_selectedMpd && !m_mpdOwner) {
        mpdFinished(0, "The selected MPD store is unavailable", false);
        return;
    }
    notice("Starting MPD import from " + request.host + ":" + std::to_string(request.port), 0);
    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto alive = m_alive.token();
    MpdImportWorker::Writer writer;
    if (m_mpdOwner) {
        // The transport thread waits for exactly one writer step. The
        // runtime event loop and the Core lane remain free between steps.
        writer = [this, ownerLoop, alive](MpdCatalogue::Step step, const auto &cancelled, bool &more, std::string &error) {
            using namespace muzaiten::domain;
            if (m_mpdStopping.load(std::memory_order_acquire) || (cancelled && cancelled->load(std::memory_order_acquire))) {
                error = "MPD import canceled";
                return false;
            }
            auto reply = std::make_shared<MpdWriterReply>();
            {
                std::scoped_lock lock(m_mpdReplyMutex);
                if (m_mpdStopping.load(std::memory_order_acquire)) {
                    error = "MPD import canceled";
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
            auto guard = std::make_shared<MpdWriterGuard>(reply);
            if (!alive.alive()) {
                clearActive();
                error = "Could not reach the selected MPD writer";
                return false;
            }
            ownerLoop->post([this, alive, guard = std::move(guard),
                             step = std::make_shared<const MpdCatalogue::Step>(std::move(step)), cancelled]() mutable {
                if (!alive.alive()) return;
                submitMpdStep(std::move(guard), std::move(step), std::move(cancelled));
            });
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
                    ? std::string("MPD import canceled")
                    : reply->result.error().detail;
                return false;
            }
            more = *reply->result;
            return true;
        };
    }
    auto worker = std::make_shared<MpdImportWorker>(m_databasePath, request.configPath,
        request.musicDirectory, request.host, request.port,
        request.timeoutMs, std::move(writer), request.password);
    m_mpdWorker = worker;
    worker->progress.connect(alive, [this, ownerLoop, alive](int imported, int total) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, imported, total]() {
            mpdProgress(imported, total);
        });
    });
    auto finishedResult = std::make_shared<std::pair<int, std::string>>();
    worker->finished.connect(alive, [finishedResult](int imported, const std::string &error) {
        finishedResult->first = imported;
        finishedResult->second = error;
    });
    if (m_mpdThread.joinable()) {
        m_mpdThread.join();
    }
    m_mpdThread = std::jthread([this, worker, finishedResult, ownerLoop, alive]() {
        worker->run();
        const bool cancelled = worker->wasCancelled();
        const int imported = finishedResult->first;
        const std::string error = finishedResult->second;
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, imported, error, cancelled]() {
            if (m_mpdThread.joinable()) {
                m_mpdThread.join();
            }
            m_mpdWorker.reset();
            mpdFinished(imported, error, cancelled);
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
    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto alive = m_alive.token();
    m_dropWorker->playlistsCreated.connect(alive, [this, ownerLoop, alive](std::vector<Playlist> playlists) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, playlists = std::move(playlists)]() mutable {
            for (const auto &playlist : playlists) m_importing.insert(playlist.id);
            playlistsCreated(std::move(playlists));
        });
    });
    m_dropWorker->itemsCommitted.connect(alive, [this, ownerLoop, alive](std::int64_t id, std::vector<PlaylistItem> items) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, id, items = std::move(items)]() mutable {
            if (m_importing.contains(id))
                playlistItemsAppended(id, std::move(items));
        });
    });
    m_dropWorker->playlistFinished.connect(alive, [this, ownerLoop, alive](std::int64_t id) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, id]() {
            m_importing.erase(id);
            playlistFinished(id);
        });
    });
    m_dropWorker->error.connect(alive, [this, ownerLoop, alive](const std::string &message) {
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
                if (!m_stopping && !m_pendingFiles.empty()) importDroppedFiles(std::exchange(m_pendingFiles, {}));
                maybeStopped();
            }
        });
    });
}
void ImportService::importDroppedFiles(std::vector<std::string> paths)
{
    if (m_stopping || m_legacyPlaylistDatabasePath.isEmpty() || paths.empty()) return;
    if (m_dropBusy || m_dropRetiring) {
        m_pendingFiles.insert(m_pendingFiles.end(),
            std::make_move_iterator(paths.begin()), std::make_move_iterator(paths.end()));
        return;
    }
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
        if (!m_pendingFiles.empty()) { importDroppedFiles(std::exchange(m_pendingFiles, {})); return; }
    }
    for (std::int64_t id : std::as_const(m_importing)) playlistFinished(id);
    m_importing.clear();
    m_pendingFiles.clear();
    dropFinished(interrupted, std::exchange(m_dropError, {}));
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
void ImportService::stopPlaylistImport(std::int64_t id)
{
    if (m_dropWorker) m_dropWorker->skipPlaylist(id);
    m_importing.erase(id);
    playlistFinished(id);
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
void ImportService::maybeStopped() { if (m_stopping && idle()) stopped(); }
