#pragma once

#include "app/StoreFile.h"

#include "core/Playlist.h"
#include "mpd/MpdCatalogue.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

class MpdImportWorker;
class PlaylistDropImportWorker;
namespace muzaiten::domain { class DomainCoordinator; }

struct MpdImportRequest {
    std::string configPath;
    std::string musicDirectory;
    std::string host = "127.0.0.1";
    std::uint16_t port = 6600;
    int timeoutMs = 5000;
    std::string password;
};

class ImportService final {
public:
    ImportService(StoreFile databasePath, StoreFile playlistDatabasePath, bool selectedMpd);
    ~ImportService();

    ImportService(const ImportService &) = delete;
    ImportService &operator=(const ImportService &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void bindCore(muzaiten::domain::DomainCoordinator &owner) { m_mpdOwner = &owner; }
    bool mpdRunning() const;
    bool dropRunning() const;
    bool idle() const;
    void importMpd(MpdImportRequest request);
    void importDroppedFiles(std::vector<std::string> paths);
    void stopPlaylistImport(std::int64_t playlistId);
    void cancelMpd();
    void cancelDrops();
    void shutdown();

    muzaiten::native::Signal<int, int> mpdProgress;
    muzaiten::native::Signal<int, std::string, bool> mpdFinished;
    muzaiten::native::Signal<std::vector<Playlist>> playlistsCreated;
    muzaiten::native::Signal<std::int64_t, std::vector<PlaylistItem>> playlistItemsAppended;
    muzaiten::native::Signal<std::int64_t> playlistFinished;
    muzaiten::native::Signal<bool, const std::string &> dropFinished;
    muzaiten::native::Signal<std::string, int> notice;
    muzaiten::native::Signal<> stopped;

private:
    struct MpdWriterReply;
    struct MpdWriterGuard;
    void submitMpdStep(std::shared_ptr<MpdWriterGuard> guard, std::shared_ptr<const MpdCatalogue::Step> step,
                       std::shared_ptr<const std::atomic_bool> cancelled);
    void wakeActiveMpdReply();
    void startDropWorker();
    void finishDrops(bool interrupted);
    void maybeStopped();
    StoreFile m_databasePath;
    StoreFile m_legacyPlaylistDatabasePath;
    const bool m_selectedMpd;
    std::shared_ptr<MpdImportWorker> m_mpdWorker;
    std::jthread m_mpdThread;
    std::mutex m_mpdReplyMutex;
    std::weak_ptr<MpdWriterReply> m_activeMpdReply;
    std::atomic_bool m_mpdStopping{false};
    struct DropRunner;
    std::shared_ptr<DropRunner> m_dropRunner;
    PlaylistDropImportWorker *m_dropWorker = nullptr;
    std::vector<std::string> m_pendingFiles;
    std::string m_dropError;
    std::unordered_set<std::int64_t> m_importing;
    bool m_dropBusy = false;
    bool m_dropRetiring = false;
    muzaiten::domain::DomainCoordinator *m_mpdOwner = nullptr;
    bool m_stopping = false;
    muzaiten::native::AliveGuard m_alive;
};
