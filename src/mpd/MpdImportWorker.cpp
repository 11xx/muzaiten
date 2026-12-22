#include "mpd/MpdImportWorker.h"

#include "db/Database.h"
#include "mpd/MpdClient.h"
#include "native/Fs.h"

#include "native/Crypto.h"

#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <string>
#include <sys/file.h>
#include <unistd.h>

namespace {

class AdvisoryFileLock final {
public:
    AdvisoryFileLock() = default;
    ~AdvisoryFileLock() { unlock(); }

    AdvisoryFileLock(const AdvisoryFileLock &) = delete;
    AdvisoryFileLock &operator=(const AdvisoryFileLock &) = delete;

    bool tryLock(const std::filesystem::path &path)
    {
        unlock();
        if (const auto parent = path.parent_path(); !parent.empty()) {
            (void)muzaiten::native::ensureDir(parent);
        }
        const int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) {
            return false;
        }
        int rc = 0;
        do {
            rc = ::flock(fd, LOCK_EX | LOCK_NB);
        } while (rc != 0 && errno == EINTR);
        if (rc != 0) {
            ::close(fd);
            return false;
        }
        m_fd = fd;
        return true;
    }

    void unlock()
    {
        if (m_fd >= 0) {
            (void)::flock(m_fd, LOCK_UN);
            ::close(m_fd);
            m_fd = -1;
        }
    }

private:
    int m_fd = -1;
};

} // namespace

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

    Database database(QStringLiteral("mpd-import-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
    AdvisoryFileLock importLock;
    auto writer = m_writer;
    if (!writer) {
        const QByteArray lockPathBytes = (m_databasePath.path() + QStringLiteral(".mpd-import.lock")).toUtf8();
        const std::filesystem::path lockPath(
            std::string(lockPathBytes.constData(), static_cast<std::size_t>(lockPathBytes.size())));
        if (!importLock.tryLock(lockPath)) {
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

    const QString batchId = QString::fromStdString(muzaiten::native::randomUuidV4());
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
