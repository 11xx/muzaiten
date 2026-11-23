#pragma once

#include "app/StoreFile.h"

#include "core/Playlist.h"
#include "playlist/PlaylistDropImportWorker.h"
#include <QObject>
#include <QPointer>
#include <QSet>

class QThread;
class MpdImportWorker;
class PlaylistParseWorker;
class PlaylistDatabase;
namespace muzaiten::domain { class DomainCoordinator; }

struct MpdImportRequest {
    QString configPath;
    QString musicDirectory;
    QString host = QStringLiteral("127.0.0.1");
    quint16 port = 6600;
    int timeoutMs = 5000;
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
    void importDroppedPlaylists(QVector<DropImportJob> jobs);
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
    void dropFinished(bool interrupted);
    void notice(QString message, int timeoutMs);
    void stopped();
private:
    void startDropWorker();
    void runDrops(QVector<DropImportJob> jobs);
    void finishDrops(bool interrupted);
    void maybeStopped();
    StoreFile m_databasePath;
    StoreFile m_playlistDatabasePath;
    const bool m_selectedMpd;
    QThread *m_mpdThread = nullptr;
    MpdImportWorker *m_mpdWorker = nullptr;
    QThread *m_dropThread = nullptr;
    PlaylistDropImportWorker *m_dropWorker = nullptr;
    QVector<DropImportJob> m_pendingJobs;
    QStringList m_pendingFiles;
    QSet<qint64> m_importing;
    bool m_dropBusy = false;
    bool m_dropRetiring = false;
    muzaiten::domain::DomainCoordinator *m_mpdOwner = nullptr;
    bool m_stopping = false;
};
