#pragma once

#include "app/StoreFile.h"

#include "core/Playlist.h"
#include "native/EventLoop.h"
#include <QObject>
#include <QSet>
#include <QStringList>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

class QThread;
class MpdImportWorker;
class PlaylistDropImportWorker;
namespace muzaiten::domain { class DomainCoordinator; }

struct MpdImportRequest {
    QString configPath;
    QString musicDirectory;
    QString host = QStringLiteral("127.0.0.1");
    quint16 port = 6600;
    int timeoutMs = 5000;
    QString password;
};
Q_DECLARE_METATYPE(MpdImportRequest)

class ImportService final : public QObject {
    Q_OBJECT
public:
    ImportService(StoreFile databasePath, StoreFile playlistDatabasePath, bool selectedMpd, QObject *parent = nullptr);
    ~ImportService() override;
    void bindCore(muzaiten::domain::DomainCoordinator &owner) { m_mpdOwner = &owner; }
    bool mpdRunning() const;
    bool dropRunning() const;
    bool idle() const;
    void importMpd(MpdImportRequest request);
    void importDroppedFiles(QStringList paths);
    void stopPlaylistImport(qint64 playlistId);
    void cancelMpd();
    void cancelDrops();
    void shutdown();
signals:
    void mpdProgress(int imported, int total);
    void mpdFinished(int imported, QString error, bool canceled);
    void playlistsCreated(QVector<Playlist> playlists);
    void playlistItemsAppended(qint64 playlistId, QVector<PlaylistItem> items);
    void playlistFinished(qint64 playlistId);
    void dropFinished(bool interrupted, const QString &error);
    void notice(QString message, int timeoutMs);
    void stopped();
private:
    struct MpdWriterReply;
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
    QStringList m_pendingFiles;
    QString m_dropError;
    QSet<qint64> m_importing;
    bool m_dropBusy = false;
    bool m_dropRetiring = false;
    muzaiten::domain::DomainCoordinator *m_mpdOwner = nullptr;
    bool m_stopping = false;
    muzaiten::native::AliveGuard m_alive;
};
