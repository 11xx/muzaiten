#include "mpd/MpdImportWorker.h"

#include "db/Database.h"
#include "mpd/MpdClient.h"

#include <QLockFile>
#include <QUuid>

#include <limits>

MpdImportWorker::MpdImportWorker(StoreFile databasePath,
                                 QString configPath,
                                 QString musicDirectory,
                                 QString host,
                                 quint16 port,
                                 int timeoutMs,
                                 Writer writer, QString password)
    : m_databasePath(std::move(databasePath))
    , m_configPath(std::move(configPath))
    , m_musicDirectory(std::move(musicDirectory))
    , m_host(std::move(host))
    , m_password(std::move(password))
    , m_port(port)
    , m_timeoutMs(timeoutMs)
    , m_writer(std::move(writer))
{
}

void MpdImportWorker::run()
{
    QString error;
    const auto fail = [&](int imported = 0) {
        m_aborted = m_cancel->load();
        emit finished(m_aborted ? 0 : imported, m_aborted ? QString{} : error);
    };
    MpdClient client;
    client.setCancelFlag(m_cancel.get());
    if (!client.connectToServer(m_host, m_port, m_timeoutMs, &error)
        || !client.authenticate(m_password, m_timeoutMs, &error)) {
        fail();
        return;
    }

    Database database(QStringLiteral("mpd-import-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    std::unique_ptr<QLockFile> importLock;
    auto writer = m_writer;
    if (!writer) {
        importLock = std::make_unique<QLockFile>(m_databasePath.path() + QStringLiteral(".mpd-import.lock"));
        importLock->setStaleLockTime(0);
        if (!importLock->tryLock()) {
            error = QStringLiteral("Could not reserve the MPD import for this library");
            fail();
            return;
        }
        if (!database.open(m_databasePath.path())) {
            error = database.lastError();
            fail();
            return;
        }
        writer = [&database](MpdCatalogue::Step step, const auto &cancelled, bool &more, QString &failure) {
            if (database.applyMpdImport(step, *cancelled, more)) return true;
            failure = database.lastError();
            return false;
        };
    }

    bool more = false;
    do {
        if (!writer(MpdCatalogue::Prune{}, m_cancel, more, error)) {
            fail();
            return;
        }
    } while (more);

    const QString batchId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QVector<MpdTrack> tracks;
    qsizetype batchBytes = 0;
    int imported = 0;
    const auto flush = [&] {
        if (tracks.isEmpty()) return true;
        const auto count = tracks.size();
        if (!writer(MpdCatalogue::Stage{batchId, std::move(tracks)}, m_cancel, more, error)) return false;
        tracks.clear();
        batchBytes = 0;
        imported += static_cast<int>(count);
        emit progress(imported, 0);
        return true;
    };
    const auto receive = [&](MpdTrack track) {
        const auto bytes = MpdCatalogue::bytes(track);
        if (bytes > MpdCatalogue::batchBytes || imported > std::numeric_limits<int>::max() - tracks.size() - 1) {
            error = QStringLiteral("MPD catalogue exceeds the import size limit");
            return false;
        }
        if (batchBytes + bytes > MpdCatalogue::batchBytes && !flush()) return false;
        batchBytes += bytes;
        tracks.push_back(std::move(track));
        return tracks.size() < MpdCatalogue::batchRows || flush();
    };
    if (!client.streamListAllInfo(receive, &error) || !flush()
        || !writer(MpdCatalogue::Publish{batchId, QStringLiteral("local"), m_musicDirectory, m_configPath},
            m_cancel, more, error)) {
        fail(imported);
        return;
    }

    emit progress(imported, imported);
    emit finished(imported, {});
}
