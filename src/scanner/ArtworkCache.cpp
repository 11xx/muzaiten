#include "scanner/ArtworkCache.h"

#include "db/SqlUtil.h"
#include "extensions/ExtensionArtwork.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkSizing.h"

#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaType>
#include <QRegularExpression>
#include <QSet>
#include <QSize>
#include <QStorageInfo>
#include <QThread>
#include <QTimer>

#include <taglib/fileref.h>
#include <taglib/tlist.h>
#include <taglib/tvariant.h>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr int kSourceFolder = 0;
constexpr int kSourceEmbedded = 1;
constexpr int kSourceExtension = 2;
constexpr qint64 kReclaimPagesPerPass = 256;
// Writes since the last checkpoint are checkpointed once the worker has been
// idle this long, or at once when the WAL reaches a quarter of its brake.
constexpr int kIdleCheckpointMs = 1000;
constexpr int kCheckpointRetryMs = 1000;
// Another connection's write lock is waited on briefly, then the write is
// retried on a later worker turn.
constexpr int kBusyTimeoutMs = 50;
constexpr int kBusyRetryMs = 250;
constexpr int kInitializeRetryMs = 1000;
constexpr qsizetype kMaxPendingAdmissions = 16;

using FileIdentity = std::pair<quint64, quint64>;

FileIdentity identity(const struct stat &file)
{
    return {quint64(file.st_dev), quint64(file.st_ino)};
}

std::optional<FileIdentity> cacheFileIdentity(const QString &path)
{
    struct stat file{};
    if (::lstat(QFile::encodeName(path).constData(), &file) == 0 && S_ISREG(file.st_mode)) return identity(file);
    return {};
}

bool privateCache(const QString &path, const std::optional<FileIdentity> &openedFile)
{
    if (!openedFile || !QDir::isAbsolutePath(path) || QDir::cleanPath(path) != path) return false;
    const QFileInfo file(path);
    const QDir directory = file.absoluteDir();
    if (directory.canonicalPath() != directory.absolutePath()) return false;
    struct stat info{};
    if (::lstat(QFile::encodeName(directory.absolutePath()).constData(), &info) != 0
        || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & 0022)) return false;
    const bool privateDirectory = !(info.st_mode & 0077);
    for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")}) {
        if (::lstat(QFile::encodeName(path + suffix).constData(), &info) != 0) {
            if (!suffix.isEmpty() && errno == ENOENT) continue;
            return false;
        }
        if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1
            || (info.st_mode & (privateDirectory ? 0022 : 0077))) return false;
        if (suffix.isEmpty() && identity(info) != *openedFile) return false;
    }
    return true;
}

QString extensionBlobKey(const ExtensionArtwork::CacheKey &key)
{
    return QStringLiteral("extension:1:") + key.digest;
}

QStringList folderArtCandidates()
{
    return {
        QStringLiteral("cover.jpg"),  QStringLiteral("Cover.jpg"),  QStringLiteral("cover.jpeg"),
        QStringLiteral("Cover.jpeg"), QStringLiteral("cover.png"),  QStringLiteral("Cover.png"),
        QStringLiteral("folder.jpg"), QStringLiteral("Folder.jpg"), QStringLiteral("folder.png"),
        QStringLiteral("Folder.png"), QStringLiteral("front.jpg"),  QStringLiteral("Front.jpg"),
        QStringLiteral("front.jpeg"), QStringLiteral("Front.jpeg"), QStringLiteral("front.png"),
        QStringLiteral("Front.png"),  QStringLiteral("album.jpg"),  QStringLiteral("Album.jpg"),
        QStringLiteral("artwork.jpg"), QStringLiteral("Artwork.jpg"),
    };
}

QString normalizedArtName(QString text)
{
    text = QFileInfo(text).completeBaseName().toLower();
    static const QRegularExpression bracketed(QStringLiteral("[\\[(][^\\])]*[\\])]"));
    text.remove(bracketed);
    static const QRegularExpression separators(QStringLiteral("[^\\p{L}\\p{N}]+"));
    text.replace(separators, QStringLiteral(" "));
    static const QRegularExpression whitespace(QStringLiteral("\\s{2,}"));
    text.replace(whitespace, QStringLiteral(" "));
    return text.trimmed();
}

bool isSupportedImageFile(const QFileInfo &info)
{
    return info.isFile() && info.isReadable() && ArtworkCodec::supportedImageExtensions().contains(info.suffix().toLower());
}

int artCandidateScore(const QFileInfo &info, const QString &albumHint)
{
    const QString name = normalizedArtName(info.fileName());
    if (name.isEmpty()) {
        return 0;
    }

    int score = 1; // any image in the album dir is a last-resort fallback
    if (name == QStringLiteral("cover") || name == QStringLiteral("folder") || name == QStringLiteral("front")) {
        score = 100;
    } else if (name.startsWith(QStringLiteral("cover")) || name.startsWith(QStringLiteral("front"))) {
        score = 90;
    } else if (name.contains(QStringLiteral("cover")) || name.contains(QStringLiteral("front"))
               || name.contains(QStringLiteral("folder")) || name.contains(QStringLiteral("album"))
               || name.contains(QStringLiteral("artwork"))) {
        score = 75;
    }
    if (!albumHint.isEmpty() && (name == albumHint || name.contains(albumHint) || albumHint.contains(name))) {
        score += 20;
    }
    if (name.contains(QStringLiteral("back")) || name.contains(QStringLiteral("booklet"))
        || name.contains(QStringLiteral("obi")) || name.contains(QStringLiteral("insert"))
        || name.contains(QStringLiteral("scan"))) {
        score -= 25;
    }
    return score;
}

QString bestImageInDirectory(const QDir &dir, const QString &albumHint)
{
    QFileInfo best;
    int bestScore = 0;
    const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Readable | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (!isSupportedImageFile(entry)) {
            continue;
        }
        const int score = artCandidateScore(entry, albumHint);
        if (score > bestScore || (score == bestScore && best.isFile() && entry.fileName() < best.fileName())) {
            best = entry;
            bestScore = score;
        }
    }
    return bestScore > 0 ? best.absoluteFilePath() : QString();
}

bool isLikelyArtDirectory(const QFileInfo &info)
{
    if (!info.isDir() || !info.isReadable() || info.isSymLink()) {
        return false;
    }
    const QString name = normalizedArtName(info.fileName());
    return name == QStringLiteral("cover") || name == QStringLiteral("covers")
        || name == QStringLiteral("art") || name == QStringLiteral("artwork")
        || name == QStringLiteral("scan") || name == QStringLiteral("scans")
        || name == QStringLiteral("image") || name == QStringLiteral("images")
        || name == QStringLiteral("booklet") || name == QStringLiteral("booklets")
        || name.startsWith(QStringLiteral("cover ")) || name.startsWith(QStringLiteral("covers "));
}

QString folderArtPath(const QString &directory)
{
    if (directory.isEmpty()) {
        return {};
    }
    const QDir dir(directory);
    for (const QString &name : folderArtCandidates()) {
        const QFileInfo candidate(dir.filePath(name));
        if (candidate.isFile() && candidate.isReadable()) {
            return candidate.absoluteFilePath();
        }
    }
    const QString albumHint = normalizedArtName(dir.dirName());
    const QString direct = bestImageInDirectory(dir, albumHint);
    if (!direct.isEmpty()) {
        return direct;
    }
    const QFileInfoList subdirs = dir.entryInfoList(QDir::Dirs | QDir::Readable | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &subdir : subdirs) {
        if (!isLikelyArtDirectory(subdir)) {
            continue;
        }
        const QString nested = bestImageInDirectory(QDir(subdir.absoluteFilePath()), albumHint);
        if (!nested.isEmpty()) {
            return nested;
        }
    }
    return {};
}

QString cacheKeyFor(const QString &path, char kind, int artSize)
{
    const QFileInfo info(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(info.absoluteFilePath().toUtf8());
    hash.addData(QByteArray::number(info.lastModified().toSecsSinceEpoch()));
    hash.addData(QByteArray::number(info.size()));
    hash.addData(QByteArray(1, kind));
    hash.addData(QByteArray::number(artSize)); // size is part of the identity
    return QString::fromLatin1(hash.result().toHex());
}

ArtworkImage embeddedArt(const QString &filePath, int maxDim)
{
    if (filePath.isEmpty()) {
        return {};
    }
    TagLib::FileRef file(filePath.toUtf8().constData(), false);
    if (file.isNull()) {
        return {};
    }
    const auto pictures = file.complexProperties("PICTURE");
    if (pictures.isEmpty()) {
        return {};
    }
    const TagLib::VariantMap picture = pictures.front();
    const TagLib::ByteVector data = picture.value("data").value<TagLib::ByteVector>();
    if (data.isEmpty()) {
        return {};
    }
    return ArtworkCodec::decodeBytes(QByteArrayView(data.data(), static_cast<qsizetype>(data.size())), maxDim);
}

} // namespace

ArtworkCacheWorker::ArtworkCacheWorker(QString dbPath, QObject *parent)
    : QObject(parent)
    , m_dbPath(std::move(dbPath))
    , m_limits{.payloadBytes = std::numeric_limits<qint64>::max(), .rows = std::numeric_limits<qint64>::max(),
               .fileBytes = std::numeric_limits<qint64>::max()}
{
    start();
}

ArtworkCacheWorker::ArtworkCacheWorker(QString dbPath, ArtworkRetentionLimits limits, QObject *parent)
    : QObject(parent)
    , m_dbPath(std::move(dbPath))
    , m_budgetKnown(true)
    , m_limits(limits)
{
    start();
}

void ArtworkCacheWorker::start()
{
    qRegisterMetaType<ArtworkImage>("ArtworkImage");
    qRegisterMetaType<ArtworkCacheUsage>("ArtworkCacheUsage");
    if (QObject *owner = parent()) {
        setParent(nullptr);
        connect(owner, &QObject::destroyed, this, &ArtworkCacheWorker::beginShutdown, Qt::DirectConnection);
    }
    m_thread = new QThread;
    moveToThread(m_thread);
    connect(m_thread, &QThread::started, this, &ArtworkCacheWorker::initialize);
    connect(m_thread, &QThread::finished, this, [this] {
        m_thread = nullptr;
        emit stopped();
    }, Qt::DirectConnection);
    connect(m_thread, &QThread::finished, this, &QObject::deleteLater);
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    m_thread->start();
}

ArtworkCacheWorker::~ArtworkCacheWorker()
{
    if (m_thread) qFatal("ArtworkCache must finish beginShutdown before destruction");
}

void ArtworkCacheWorker::beginShutdown()
{
    if (m_stopping.exchange(true)) return;
    QMetaObject::invokeMethod(this, [this] {
        shutdown();
        QThread::currentThread()->quit();
    }, Qt::QueuedConnection);
}

void ArtworkCacheWorker::shutdown()
{
    if (m_persistent && m_db.isOpen()) {
        flushPendingAccess();
    }
    delete m_checkpointTimer;
    m_checkpointTimer = nullptr;
    m_db.close();
    m_persistent = false;
    m_walDirty = false;
    m_cacheFileIdentity.reset();
    m_dataVersion.reset();
    m_pendingAdmissions.clear();
    m_pendingAccess.clear();
}

bool ArtworkCacheWorker::loadLedgerState(SqlError *error)
{
    qint64 version = 0;
    qint64 rows = 0;
    qint64 payloadBytes = 0;
    qint64 dbAccess = 0;
    QHash<int, ArtworkSizing::SizeSample> sizes;
    {
        auto dv = m_db.prepare("PRAGMA data_version;");
        if (!dv) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(dv.error())};
            return false;
        }
        auto row = dv->step();
        if (!row) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
            return false;
        }
        if (!*row) {
            *error = {m_db.lastErrorCode(), QStringLiteral("PRAGMA data_version returned no row")};
            return false;
        }
        version = dv->columnInt64(0);
    }
    {
        // Overall retention totals and local-cover samples for the recommendation.
        auto stmt = m_db.prepare(
            "SELECT coalesce(b.width, 0), coalesce(b.source, -1), count(*), coalesce(sum(r.blob_bytes), 0) "
            "FROM artwork_retention r LEFT JOIN artwork_blobs b ON b.cache_key = r.cache_key GROUP BY 1, 2;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
            return false;
        }
        while (true) {
            auto row = stmt->step();
            if (!row) {
                *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
                return false;
            }
            if (!*row) break;
            const qint64 covers = stmt->columnInt64(2), bytes = stmt->columnInt64(3);
            if (stmt->columnInt(1) != kSourceExtension) {
                auto &sample = sizes[stmt->columnInt(0)];
                sample.covers += covers;
                sample.bytes += bytes;
            }
            rows += covers;
            payloadBytes += bytes;
        }
    }
    {
        auto stmt = m_db.prepare("SELECT coalesce(max(last_access), 0) FROM artwork_retention;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
            return false;
        }
        auto row = stmt->step();
        if (!row) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
            return false;
        }
        if (!*row) {
            *error = {m_db.lastErrorCode(), QStringLiteral("Failed reading artwork_retention max access")};
            return false;
        }
        dbAccess = stmt->columnInt64(0);
    }
    m_rows = rows;
    m_payloadBytes = payloadBytes;
    m_sizes = std::move(sizes);
    if (m_pendingAccess.isEmpty()) {
        m_access = std::max(m_access, dbAccess);
    } else {
        QList<std::pair<qint64, QString>> ordered;
        ordered.reserve(m_pendingAccess.size());
        for (auto it = m_pendingAccess.cbegin(); it != m_pendingAccess.cend(); ++it) {
            ordered.append({it.value(), it.key()});
        }
        std::sort(ordered.begin(), ordered.end());
        m_access = std::max(m_access, dbAccess);
        for (const auto &[oldAccess, key] : ordered) {
            Q_UNUSED(oldAccess);
            m_pendingAccess.insert(key, ++m_access);
        }
    }
    m_dataVersion = version;
    return true;
}

bool ArtworkCacheWorker::syncLedgerInTransaction(SqlError *error)
{
    qint64 version = 0;
    {
        auto stmt = m_db.prepare("PRAGMA data_version;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
            return false;
        }
        auto row = stmt->step();
        if (!row) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
            return false;
        }
        if (!*row) {
            *error = {m_db.lastErrorCode(), QStringLiteral("PRAGMA data_version returned no row")};
            return false;
        }
        version = stmt->columnInt64(0);
    }
    if (m_dataVersion && version == *m_dataVersion) return true;
    return loadLedgerState(error);
}

bool ArtworkCacheWorker::refreshLedgerIfChanged()
{
    if (!m_persistent || !m_db.isOpen()) return false;
    qint64 version = 0;
    SqlError error;
    {
        auto stmt = m_db.prepare("PRAGMA data_version;");
        if (!stmt) {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
        } else if (auto row = stmt->step(); !row) {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
        } else if (!*row) {
            error = {m_db.lastErrorCode(), QStringLiteral("PRAGMA data_version returned no row")};
        } else {
            version = stmt->columnInt64(0);
        }
    }
    if (error.isValid()) {
        writeFailed(error);
        return false;
    }
    if (m_dataVersion && version == *m_dataVersion) return true;
    if (auto res = m_db.exec("BEGIN;"); !res) {
        writeFailed({m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())});
        return false;
    }
    bool committed = false;
    if (syncLedgerInTransaction(&error)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return false;
    }
    return true;
}

void ArtworkCacheWorker::initialize()
{
    if (m_stopping.load()) return;
    if (m_dbPath.isEmpty()) return;
    QFileInfo info(m_dbPath);
    QDir().mkpath(info.absolutePath());

    QString openError;
    const auto openCache = [&] {
        m_dataVersion.reset();
        m_db.close();
        // SQLite creates its sidecars with the main file's permissions.
        const int created = ::open(QFile::encodeName(m_dbPath).constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (created >= 0) ::close(created);
        const auto beforeOpen = cacheFileIdentity(m_dbPath);
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = kBusyTimeoutMs;
        auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(m_dbPath), opts);
        if (!opened) {
            openError = SqlUtil::fromUtf8(opened.error());
            return false;
        }
        m_db = std::move(*opened);
        m_cacheFileIdentity = beforeOpen == cacheFileIdentity(m_dbPath) ? beforeOpen : std::nullopt;
        return true;
    };
    if (!openCache()) {
        m_error = openError;
        return;
    }

    auto execute = [&](std::string_view sql) {
        if (auto res = m_db.exec(sql); res) return true;
        else {
            initializationFailed({m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())});
            return false;
        }
    };
    auto readPragma = [&](std::string_view sql, qint64 *value) {
        auto stmt = m_db.prepare(sql);
        if (!stmt) {
            initializationFailed({m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())});
            return false;
        }
        auto row = stmt->step();
        if (!row) {
            initializationFailed({m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())});
            return false;
        }
        if (!*row) {
            initializationFailed({m_db.lastErrorCode(), QStringLiteral("PRAGMA returned no row")});
            return false;
        }
        *value = stmt->columnInt64(0);
        return true;
    };
    qint64 version = 0;
    if (!readPragma("PRAGMA user_version;", &version)) return;
    if (version > 1) {
        disablePersistence(QStringLiteral("Unsupported artwork cache schema version: %1").arg(version));
        return;
    }
    qint64 pageCount = 0;
    if (!readPragma("PRAGMA page_count;", &pageCount)) return;
    qint64 vacuumMode = 0;
    if (!readPragma("PRAGMA auto_vacuum;", &vacuumMode)) return;
    // A store without retention, or without incremental auto-vacuum, holds
    // covers at one size the views no longer request; converting it would
    // rewrite gigabytes, so it is replaced by an empty store.
    if (pageCount > 0 && (version == 0 || vacuumMode != 2)) {
        m_db.close();
        m_dataVersion.reset();
        for (const QString &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")}) {
            QFile::remove(m_dbPath + suffix);
        }
        if (QFileInfo::exists(m_dbPath) || !openCache()) {
            disablePersistence(QStringLiteral("Cannot replace legacy artwork cache"));
            return;
        }
    }
    // A short busy timeout keeps optional cache work from waiting long behind another connection.
    if (!execute("PRAGMA busy_timeout=" + std::to_string(kBusyTimeoutMs) + ";")
        || !execute("PRAGMA auto_vacuum=INCREMENTAL;")
        || !execute("PRAGMA journal_mode=WAL;")
        || !execute("PRAGMA synchronous=NORMAL;")
        || !execute("PRAGMA journal_size_limit=8388608;")
        // Zeroing evicted covers would write their payload a second time.
        || !execute("PRAGMA secure_delete=FAST;")) return;

    SqlError beginError;
    if (!beginWrite(&beginError)) {
        initializationFailed(beginError);
        return;
    }
    auto execInTx = [&](std::string_view sql) {
        if (auto res = m_db.exec(sql); res) return true;
        else {
            beginError = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
            return false;
        }
    };
    const bool schemaReady =
        execInTx("CREATE TABLE IF NOT EXISTS artwork_blobs (cache_key TEXT PRIMARY KEY, source INTEGER NOT NULL, "
                 "width INTEGER, height INTEGER, format INTEGER NOT NULL DEFAULT 0, data BLOB NOT NULL, updated_at TEXT NOT NULL);")
        && execInTx("CREATE TABLE IF NOT EXISTS artwork_retention (cache_key TEXT PRIMARY KEY, "
                    "last_access INTEGER NOT NULL, blob_bytes INTEGER NOT NULL) WITHOUT ROWID;")
        && execInTx("CREATE INDEX IF NOT EXISTS artwork_lru ON artwork_retention(last_access, cache_key);")
        && execInTx("PRAGMA user_version=1;");
    bool committed = false;
    if (schemaReady && loadLedgerState(&beginError)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            beginError = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        initializationFailed(beginError);
        return;
    }
    qint64 pageSize = 4096;
    if (!readPragma("PRAGMA page_size;", &pageSize)) return;
    m_pageSize = std::max<qint64>(512, pageSize);
    if (!applyFileLimit()) return;
    if (m_checkpointTimer == nullptr) {
        m_checkpointTimer = new QTimer(this);
        m_checkpointTimer->setSingleShot(true);
        m_checkpointTimer->setInterval(kIdleCheckpointMs);
        connect(m_checkpointTimer, &QTimer::timeout, this, [this] {
            if (m_stopping.load() || !m_persistent || !m_db.isOpen()) return;
            if (checkpoint() && m_persistent && m_db.isOpen() && m_checkpointTimer != nullptr) {
                m_checkpointTimer->start(kCheckpointRetryMs);
            }
        });
    }
    m_persistent = true;
    m_walDirty = true;
    applyBudget();
    emitUsageIfChanged();
    scheduleMaintenance();
}

bool ArtworkCacheWorker::applyFileLimit()
{
    if (!m_db.isOpen()) return false;
    // SQLite page numbers are 32-bit; it keeps the limit at or above the current size.
    const qint64 pages = std::min<qint64>(m_limits.fileBytes / m_pageSize, 0xfffffffeLL);
    if (auto res = m_db.exec("PRAGMA max_page_count=" + std::to_string(pages) + ";"); res) return true;
    else {
        disablePersistence(SqlUtil::fromUtf8(res.error()));
        return false;
    }
}

void ArtworkCacheWorker::setBudgetInputs(const ArtworkBudgetInputs &inputs)
{
    if (m_stopping.load()) return;
    QMetaObject::invokeMethod(this, [this, inputs] {
        if (m_stopping.load()) return;
        m_inputs = inputs;
        m_inputsKnown = true;
        applyBudget();
        emitUsageIfChanged();
        scheduleMaintenance();
    }, Qt::QueuedConnection);
}

void ArtworkCacheWorker::requestUsage()
{
    if (m_stopping.load()) return;
    QMetaObject::invokeMethod(this, [this] {
        if (m_stopping.load()) return;
        if (m_persistent && m_db.isOpen()) {
            refreshLedgerIfChanged();
        }
        m_lastUsage = usage();
        emit usageChanged(m_lastUsage);
    }, Qt::QueuedConnection);
}

void ArtworkCacheWorker::applyBudget()
{
    if (!m_inputsKnown) return;
    constexpr qint64 kFreeSpaceRefreshMs = 10000;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_freeBytes < 0 || now - m_freeBytesCheckedMs >= kFreeSpaceRefreshMs) {
        const QStorageInfo volume(QFileInfo(m_dbPath).absolutePath());
        m_freeBytes = volume.isValid() ? volume.bytesAvailable() : -1;
        m_freeBytesCheckedMs = now;
    }
    const ArtworkSizing::BudgetInputs budget{
        .albumCount = m_inputs.albumCount,
        .gridSize = m_inputs.gridSize,
        .grid = m_sizes.value(m_inputs.gridSize),
        .nowPlayingSize = m_inputs.nowPlayingSize,
        .nowPlaying = m_sizes.value(m_inputs.nowPlayingSize),
        // The cache can reuse the space its own covers hold.
        .availableBytes = m_freeBytes >= 0 ? m_freeBytes + m_payloadBytes : -1,
    };
    m_recommendation = ArtworkSizing::recommendBudget(budget);
    const qint64 payload = m_inputs.userBudgetBytes > 0 ? m_inputs.userBudgetBytes : m_recommendation.bytes;
    if (m_budgetKnown && payload == m_limits.payloadBytes) return;
    const qint64 walBytes = m_limits.walBytes;
    m_limits = ArtworkRetentionLimits::forBudget(payload);
    m_limits.walBytes = walBytes;
    m_budgetKnown = true;
    if (m_persistent && m_db.isOpen()) applyFileLimit();
}

bool ArtworkCacheWorker::trimBatch()
{
    constexpr qint64 kTrimBatch = 256;
    // Deleting never grows the file, so a file over a lowered cap is trimmed too.
    if (!m_budgetKnown || (m_rows <= m_limits.rows && m_payloadBytes <= m_limits.payloadBytes)
        || !m_persistent || !m_db.isOpen() || walOverBrake()) {
        return false;
    }
    SqlError error;
    if (!beginWrite(&error)) {
        writeFailed(error);
        return false;
    }
    qint64 freedRows = 0;
    qint64 freedBytes = 0;
    QHash<int, ArtworkSizing::SizeSample> freedBySize;
    bool committed = false;
    if (syncLedgerInTransaction(&error)
        && writePendingAccess(&error)
        && evict(m_rows, m_payloadBytes, {}, kTrimBatch, &freedRows, &freedBytes, &freedBySize, &error)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return false;
    }
    m_pendingAccess.clear();
    m_rows -= freedRows;
    m_payloadBytes -= freedBytes;
    for (auto it = freedBySize.cbegin(); it != freedBySize.cend(); ++it) {
        ArtworkSizing::SizeSample &sample = m_sizes[it.key()];
        sample.covers -= it.value().covers;
        sample.bytes -= it.value().bytes;
        if (sample.covers <= 0) m_sizes.remove(it.key());
    }
    m_walDirty = true;
    return m_rows > m_limits.rows || m_payloadBytes > m_limits.payloadBytes;
}

ArtworkCacheUsage ArtworkCacheWorker::usage() const
{
    return {
        .persistent = m_persistent,
        .covers = m_rows,
        .payloadBytes = m_payloadBytes,
        .diskBytes = QFileInfo(m_dbPath).size() + QFileInfo(m_dbPath + QStringLiteral("-wal")).size(),
        .budgetBytes = m_budgetKnown && m_inputsKnown ? m_limits.payloadBytes : 0,
        .inputs = m_inputs,
        .recommendation = m_recommendation,
    };
}

void ArtworkCacheWorker::emitUsageIfChanged()
{
    const ArtworkCacheUsage current = usage();
    const auto same = [](const ArtworkCacheUsage &a, const ArtworkCacheUsage &b) {
        return a.persistent == b.persistent && a.covers == b.covers && a.payloadBytes == b.payloadBytes
            && a.budgetBytes == b.budgetBytes && a.inputs == b.inputs
            && a.recommendation.bytes == b.recommendation.bytes
            && a.recommendation.gridCoverBytes == b.recommendation.gridCoverBytes
            && a.recommendation.limitedByFreeSpace == b.recommendation.limitedByFreeSpace;
    };
    if (same(current, m_lastUsage)) return;
    m_lastUsage = current;
    emit usageChanged(current);
}

void ArtworkCacheWorker::reportStatus()
{
    if (m_stopping.load()) return;
    if (!m_error.isEmpty()) emit cacheUnavailable(m_dbPath, m_error);
}

void ArtworkCacheWorker::releaseCacheMemory()
{
    if (m_stopping.load() || !m_persistent || !m_db.isOpen()) {
        return;
    }

    (void)m_db.exec("PRAGMA shrink_memory;");
}

void ArtworkCacheWorker::clearCache()
{
    if (m_stopping.load()) return;
    QMetaObject::invokeMethod(this, [this] {
        if (m_stopping.load()) return;
        m_pendingAdmissions.clear();
        m_pendingAccess.clear();
        if (m_persistent && m_db.isOpen()) {
            SqlError error;
            if (beginWrite(&error)) {
                auto execInTx = [&](std::string_view sql) {
                    if (auto res = m_db.exec(sql); res) return true;
                    else {
                        error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
                        return false;
                    }
                };
                bool committed = false;
                if (execInTx("DELETE FROM artwork_blobs;") && execInTx("DELETE FROM artwork_retention;")) {
                    if (auto res = m_db.exec("COMMIT;"); res) {
                        committed = true;
                    } else {
                        error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
                    }
                }
                if (committed) {
                    m_rows = 0;
                    m_payloadBytes = 0;
                    m_sizes.clear();
                    m_walDirty = true;
                    scheduleMaintenance();
                } else {
                    (void)m_db.exec("ROLLBACK;");
                    writeFailed(error);
                }
            } else {
                writeFailed(error);
            }
        }
        emitUsageIfChanged();
    }, Qt::QueuedConnection);
}

void ArtworkCacheWorker::requestArtwork(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                                  quint64 generation)
{
    if (m_stopping.load()) return;
    QMetaObject::invokeMethod(this, "handleRequest", Qt::QueuedConnection,
                              Q_ARG(QString, token), Q_ARG(QString, directory),
                              Q_ARG(QString, filePath), Q_ARG(int, pixelSize), Q_ARG(quint64, generation));
}

void ArtworkCacheWorker::requestArtworkPng(const QString &token, const QString &directory, const QString &filePath,
                                           int pixelSize, quint64 generation)
{
    if (m_stopping.load()) return;
    QMetaObject::invokeMethod(this, "handleRequestPng", Qt::QueuedConnection,
                              Q_ARG(QString, token), Q_ARG(QString, directory),
                              Q_ARG(QString, filePath), Q_ARG(int, pixelSize), Q_ARG(quint64, generation));
}

void ArtworkCacheWorker::handleRequest(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                                 quint64 generation)
{
    if (m_stopping.load()) return;
    const int artSize = std::clamp(pixelSize, ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize);

    // Folder art first (preferred, shared across an album's tracks).
    const QString folder = folderArtPath(directory);
    if (!folder.isEmpty()) {
        const QString key = cacheKeyFor(folder, 'f', artSize);
        ArtworkImage cached = lookupBlob(key);
        if (cached.isNull()) {
            cached = ArtworkCodec::squareArt(ArtworkCodec::decodeFile(folder, artSize), artSize);
            if (!cached.isNull()) {
                storeBlob(key, kSourceFolder, cached.width, cached.height, ArtworkCodec::encodePng(cached));
            }
        }
        if (!cached.isNull()) {
            emit artworkReady(token, std::move(cached), generation);
            return;
        }
    }

    // Embedded art fallback (lazy; only on navigation, never during scans).
    if (!filePath.isEmpty()) {
        const QString key = cacheKeyFor(filePath, 'e', artSize);
        ArtworkImage cached = lookupBlob(key);
        if (cached.isNull()) {
            cached = ArtworkCodec::squareArt(embeddedArt(filePath, artSize), artSize);
            if (!cached.isNull()) {
                storeBlob(key, kSourceEmbedded, cached.width, cached.height, ArtworkCodec::encodePng(cached));
            }
        }
        if (!cached.isNull()) {
            emit artworkReady(token, std::move(cached), generation);
            return;
        }
    }

    emit artworkMissing(token, generation);
}

void ArtworkCacheWorker::handleRequestPng(const QString &token, const QString &directory, const QString &filePath,
                                          int pixelSize, quint64 generation)
{
    if (m_stopping.load()) return;
    const int artSize = std::clamp(pixelSize, ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize);

    // Folder art first (preferred, shared across an album's tracks).
    const QString folder = folderArtPath(directory);
    if (!folder.isEmpty()) {
        const QString key = cacheKeyFor(folder, 'f', artSize);
        if (auto cached = lookupBlobPng(key)) {
            if (m_persistent) {
                m_pendingAccess.insert(key, ++m_access);
                scheduleMaintenance();
            }
            emit artworkPngReady(token, key, cached->width, cached->height, std::move(cached->png), generation);
            return;
        }
        const ArtworkImage rendered = ArtworkCodec::squareArt(ArtworkCodec::decodeFile(folder, artSize), artSize);
        if (!rendered.isNull()) {
            QByteArray png = ArtworkCodec::encodePng(rendered);
            if (!png.isEmpty()) {
                storeBlob(key, kSourceFolder, rendered.width, rendered.height, png);
                emit artworkPngReady(token, key, rendered.width, rendered.height, std::move(png), generation);
                return;
            }
        }
    }

    // Embedded art fallback (lazy; only on navigation, never during scans).
    if (!filePath.isEmpty()) {
        const QString key = cacheKeyFor(filePath, 'e', artSize);
        if (auto cached = lookupBlobPng(key)) {
            if (m_persistent) {
                m_pendingAccess.insert(key, ++m_access);
                scheduleMaintenance();
            }
            emit artworkPngReady(token, key, cached->width, cached->height, std::move(cached->png), generation);
            return;
        }
        const ArtworkImage rendered = ArtworkCodec::squareArt(embeddedArt(filePath, artSize), artSize);
        if (!rendered.isNull()) {
            QByteArray png = ArtworkCodec::encodePng(rendered);
            if (!png.isEmpty()) {
                storeBlob(key, kSourceEmbedded, rendered.width, rendered.height, png);
                emit artworkPngReady(token, key, rendered.width, rendered.height, std::move(png), generation);
                return;
            }
        }
    }

    emit artworkPngMissing(token, generation);
}

std::optional<ArtworkCacheWorker::CachedBlob> ArtworkCacheWorker::lookupBlobPng(const QString &cacheKey)
{
    if (!m_persistent || !m_db.isOpen()) return std::nullopt;
    auto stmt = m_db.prepare("SELECT data FROM artwork_blobs WHERE cache_key = ?;");
    if (!stmt) return std::nullopt;
    SqlUtil::bindText(*stmt, 1, cacheKey);
    std::optional<CachedBlob> result;
    if (auto row = stmt->step(); row && *row) {
        QByteArray data = SqlUtil::columnBytes(*stmt, 0);
        if (const auto dims = ArtworkCodec::decodePngSize(data)) {
            result = CachedBlob{dims->width(), dims->height(), std::move(data)};
        }
    }
    return result;
}

ArtworkImage ArtworkCacheWorker::lookupBlob(const QString &cacheKey)
{
    const auto blob = lookupBlobPng(cacheKey);
    if (!blob) return {};
    ArtworkImage image = ArtworkCodec::decodePng(blob->png);
    if (!image.isNull() && m_persistent) {
        // Recency is written in one transaction per worker turn, not per hit.
        m_pendingAccess.insert(cacheKey, ++m_access);
        scheduleMaintenance();
    }
    return image;
}

void ArtworkCacheWorker::lookupExtensionRendition(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key)
{
    ArtworkImage image;
    if (m_persistent && privateCache(m_dbPath, m_cacheFileIdentity)) {
        const int side = static_cast<int>(key.size);
        const auto blob = extensionBlobKey(key);
        if (auto stmt = m_db.prepare("SELECT data FROM artwork_blobs WHERE cache_key=? AND source=? "
                                     "AND width=? AND height=? AND length(data)<=?;")) {
            SqlUtil::bindText(*stmt, 1, blob);
            stmt->bind(2, kSourceExtension);
            stmt->bind(3, side);
            stmt->bind(4, side);
            stmt->bind(5, side * side * 5 + 1024);
            if (auto row = stmt->step(); row && *row) {
                const QByteArray data = SqlUtil::columnBytes(*stmt, 0);
                if (ArtworkCodec::decodePngSize(data) == QSize(side, side)) {
                    ArtworkImage decoded = ArtworkCodec::decodePng(data);
                    if (decoded.size() == QSize(side, side)) image = std::move(decoded);
                }
            }
        }
        if (!image.isNull()) {
            m_pendingAccess.insert(blob, ++m_access);
            scheduleMaintenance();
        }
    }
    emit extensionRenditionReady(route, token, std::move(image));
}

void ArtworkCacheWorker::lookupExtensionRenditionPng(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key)
{
    QString cacheKey;
    int width = 0;
    int height = 0;
    QByteArray png;
    if (m_persistent && privateCache(m_dbPath, m_cacheFileIdentity)) {
        const int side = static_cast<int>(key.size);
        const auto blob = extensionBlobKey(key);
        if (auto stmt = m_db.prepare("SELECT data FROM artwork_blobs WHERE cache_key=? AND source=? "
                                     "AND width=? AND height=? AND length(data)<=?;")) {
            SqlUtil::bindText(*stmt, 1, blob);
            stmt->bind(2, kSourceExtension);
            stmt->bind(3, side);
            stmt->bind(4, side);
            stmt->bind(5, side * side * 5 + 1024);
            if (auto row = stmt->step(); row && *row) {
                QByteArray data = SqlUtil::columnBytes(*stmt, 0);
                if (ArtworkCodec::decodePngSize(data) == QSize(side, side)) {
                    cacheKey = blob;
                    width = side;
                    height = side;
                    png = std::move(data);
                    m_pendingAccess.insert(blob, ++m_access);
                    scheduleMaintenance();
                }
            }
        }
    }
    emit extensionRenditionPngReady(route, token, std::move(cacheKey), width, height, std::move(png));
}

void ArtworkCacheWorker::storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const ArtworkImage &image)
{
    const int side = static_cast<int>(key.size);
    if (m_budgetKnown && !image.isNull() && image.size() == QSize(side, side)
        && canWrite() && privateCache(m_dbPath, m_cacheFileIdentity)) {
        storeBlob(extensionBlobKey(key), kSourceExtension, image.width, image.height,
                  ArtworkCodec::encodePng(image));
    }
}

void ArtworkCacheWorker::storeExtensionRenditionRgba(const ExtensionArtwork::CacheKey &key, int side,
                                                     const QByteArray &rgba)
{
    if (side <= 0
        || static_cast<quint64>(rgba.size()) != static_cast<quint64>(side) * static_cast<quint64>(side) * 4ULL) {
        return;
    }
    storeExtensionRendition(key, ArtworkImage{side, side, ArtworkImage::Format::Rgba8888, rgba});
}

bool ArtworkCacheWorker::canWrite() const
{
    return m_persistent && m_db.isOpen() && QFileInfo(m_dbPath).size() <= m_limits.fileBytes && !walOverBrake();
}

bool ArtworkCacheWorker::walOverBrake() const
{
    return QFileInfo(m_dbPath + QStringLiteral("-wal")).size() >= m_limits.walBytes;
}

bool ArtworkCacheWorker::beginWrite(SqlError *error)
{
    if (auto res = m_db.exec("BEGIN IMMEDIATE;"); res) return true;
    else {
        *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
        return false;
    }
}

void ArtworkCacheWorker::writeFailed(const SqlError &error)
{
    if (error.isBusy()) {
        scheduleMaintenance(kBusyRetryMs);
        return;
    }
    disablePersistence(error.text);
}

void ArtworkCacheWorker::initializationFailed(const SqlError &error)
{
    if (!error.isBusy()) {
        disablePersistence(error.text);
        return;
    }
    // Lookups bypass the closed store until another connection lets it open.
    m_dataVersion.reset();
    m_db.close();
    QTimer::singleShot(kInitializeRetryMs, this, [this] {
        if (!m_db.isOpen() && !m_stopping.load() && m_error.isEmpty()) initialize();
    });
}

void ArtworkCacheWorker::retryPendingAdmissions()
{
    const QList<PendingAdmission> pending = std::exchange(m_pendingAdmissions, {});
    for (const PendingAdmission &admission : pending) {
        if (!m_persistent || !m_db.isOpen()) break;
        storeBlob(admission.key, admission.source, admission.width, admission.height, admission.png);
    }
}

void ArtworkCacheWorker::disablePersistence(const QString &error)
{
    const bool wasPersistent = m_persistent;
    m_persistent = false;
    m_walDirty = false;
    m_pendingAdmissions.clear();
    m_pendingAccess.clear();
    m_cacheFileIdentity.reset();
    m_dataVersion.reset();
    if (m_checkpointTimer != nullptr) {
        m_checkpointTimer->stop();
    }
    if (m_db.isOpen()) {
        m_db.close();
    }
    if (m_error.isEmpty()) {
        m_error = error;
        emit cacheUnavailable(m_dbPath, m_error);
    }
    if (wasPersistent && !m_stopping.load()) {
        emitUsageIfChanged();
    }
}

bool ArtworkCacheWorker::evict(qint64 rows, qint64 bytes, const QString &protectedKey, qint64 maxVictims, qint64 *freedRows,
                         qint64 *freedBytes, QHash<int, ArtworkSizing::SizeSample> *freedBySize, SqlError *error)
{
    *freedRows = 0;
    *freedBytes = 0;
    if (rows <= m_limits.rows && bytes <= m_limits.payloadBytes) return true;
    QStringList victims;
    {
        auto stmt = m_db.prepare(
            "SELECT r.cache_key, r.blob_bytes, coalesce(b.width, 0), coalesce(b.source, -1) FROM artwork_retention r "
            "LEFT JOIN artwork_blobs b ON b.cache_key = r.cache_key WHERE r.cache_key != ? "
            "ORDER BY r.last_access, r.cache_key;");
        if (!stmt) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
            return false;
        }
        SqlUtil::bindText(*stmt, 1, protectedKey.isEmpty() ? QStringLiteral("") : protectedKey);
        while ((rows - *freedRows > m_limits.rows || bytes - *freedBytes > m_limits.payloadBytes)
               && victims.size() < maxVictims) {
            auto row = stmt->step();
            if (!row) {
                *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
                return false;
            }
            if (!*row) break;
            victims.append(SqlUtil::columnString(*stmt, 0));
            const qint64 victimBytes = stmt->columnInt64(1);
            if (stmt->columnInt(3) != kSourceExtension) {
                ArtworkSizing::SizeSample &freed = (*freedBySize)[stmt->columnInt(2)];
                ++freed.covers;
                freed.bytes += victimBytes;
            }
            *freedBytes += victimBytes;
            ++*freedRows;
        }
    }
    if (!victims.isEmpty()) {
        auto delBlob = m_db.prepare("DELETE FROM artwork_blobs WHERE cache_key=?;");
        auto delRet = m_db.prepare("DELETE FROM artwork_retention WHERE cache_key=?;");
        if (!delBlob || !delRet) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(!delBlob ? delBlob.error() : delRet.error())};
            return false;
        }
        for (const QString &key : victims) {
            delBlob->resetAndClear();
            SqlUtil::bindText(*delBlob, 1, key);
            if (auto res = delBlob->exec(); !res) {
                *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
                return false;
            }
            delRet->resetAndClear();
            SqlUtil::bindText(*delRet, 1, key);
            if (auto res = delRet->exec(); !res) {
                *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
                return false;
            }
            m_pendingAccess.remove(key);
        }
    }
    return true;
}

bool ArtworkCacheWorker::writePendingAccess(SqlError *error)
{
    if (m_pendingAccess.isEmpty()) return true;
    auto stmt = m_db.prepare("UPDATE artwork_retention SET last_access=? WHERE cache_key=?;");
    if (!stmt) {
        *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
        return false;
    }
    for (auto it = m_pendingAccess.cbegin(); it != m_pendingAccess.cend(); ++it) {
        stmt->resetAndClear();
        stmt->bind(1, it.value());
        SqlUtil::bindText(*stmt, 2, it.key());
        if (auto res = stmt->exec(); !res) {
            *error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
            return false;
        }
    }
    return true;
}

void ArtworkCacheWorker::flushPendingAccess()
{
    if (m_pendingAccess.isEmpty() || !canWrite()) return;
    SqlError error;
    if (!beginWrite(&error)) {
        writeFailed(error);
        return;
    }
    bool committed = false;
    if (syncLedgerInTransaction(&error) && writePendingAccess(&error)) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return;
    }
    m_pendingAccess.clear();
    m_walDirty = true;
}

void ArtworkCacheWorker::storeBlob(const QString &cacheKey, int source, int width, int height, const QByteArray &png)
{
    if (!canWrite() || png.isEmpty() || png.size() > m_limits.payloadBytes) return;
    if (source == kSourceExtension && !privateCache(m_dbPath, m_cacheFileIdentity)) return;
    SqlError error;
    bool stored = beginWrite(&error);
    if (!stored) {
        if (error.isBusy()) {
            m_pendingAdmissions.removeIf([&](const PendingAdmission &pending) { return pending.key == cacheKey; });
            if (m_pendingAdmissions.size() >= kMaxPendingAdmissions) m_pendingAdmissions.removeFirst();
            m_pendingAdmissions.append({cacheKey, source, width, height, png});
        }
        writeFailed(error);
        return;
    }
    stored = syncLedgerInTransaction(&error);
    bool replacing = false;
    qint64 replacedBytes = 0;
    qint64 rows = 0;
    qint64 bytes = 0;
    qint64 freedRows = 0;
    qint64 freedBytes = 0;
    QHash<int, ArtworkSizing::SizeSample> freedBySize;
    if (stored) {
        {
            auto stmt = m_db.prepare("SELECT blob_bytes FROM artwork_retention WHERE cache_key=?;");
            if (!stmt) {
                stored = false;
                error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
            } else {
                SqlUtil::bindText(*stmt, 1, cacheKey);
                auto row = stmt->step();
                if (!row) {
                    stored = false;
                    error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
                } else {
                    replacing = *row;
                    replacedBytes = replacing ? stmt->columnInt64(0) : 0;
                }
            }
        }
        rows = m_rows + (replacing ? 0 : 1);
        bytes = m_payloadBytes - replacedBytes + png.size();
        // Recency goes first so eviction sees every hit of this turn.
        stored = stored && writePendingAccess(&error)
            && evict(rows, bytes, cacheKey, std::numeric_limits<qint64>::max(), &freedRows, &freedBytes, &freedBySize,
                     &error);
        if (stored && (rows - freedRows > m_limits.rows || bytes - freedBytes > m_limits.payloadBytes)) {
            stored = false;
            error = {0, QStringLiteral("Cannot enforce artwork cache budget")};
        }
        if (stored) {
            auto blobStmt = m_db.prepare(
                "INSERT INTO artwork_blobs(cache_key, source, width, height, format, data, updated_at) "
                "VALUES(?, ?, ?, ?, 0, ?, datetime('now')) "
                "ON CONFLICT(cache_key) DO UPDATE SET source=excluded.source, width=excluded.width, "
                "height=excluded.height, data=excluded.data, updated_at=excluded.updated_at;");
            if (!blobStmt) {
                stored = false;
                error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(blobStmt.error())};
            } else {
                SqlUtil::bindText(*blobStmt, 1, cacheKey);
                blobStmt->bind(2, source);
                blobStmt->bind(3, width);
                blobStmt->bind(4, height);
                SqlUtil::bindBlob(*blobStmt, 5, png);
                if (auto res = blobStmt->exec(); !res) {
                    stored = false;
                    error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
                }
            }
            if (stored) {
                auto retStmt = m_db.prepare(
                    "INSERT INTO artwork_retention VALUES(?, ?, ?) ON CONFLICT(cache_key) DO UPDATE SET "
                    "last_access=excluded.last_access, blob_bytes=excluded.blob_bytes;");
                if (!retStmt) {
                    stored = false;
                    error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(retStmt.error())};
                } else {
                    SqlUtil::bindText(*retStmt, 1, cacheKey);
                    retStmt->bind(2, m_access + 1);
                    retStmt->bind(3, static_cast<int64_t>(png.size()));
                    if (auto res = retStmt->exec(); !res) {
                        stored = false;
                        error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
                    }
                }
            }
        }
    }
    bool committed = false;
    if (stored) {
        if (auto res = m_db.exec("COMMIT;"); res) {
            committed = true;
        } else {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
        }
    }
    if (!committed) {
        (void)m_db.exec("ROLLBACK;");
        writeFailed(error);
        return;
    }
    ++m_access;
    m_pendingAccess.clear();
    m_rows = rows - freedRows;
    m_payloadBytes = bytes - freedBytes;
    if (source != kSourceExtension) {
        ArtworkSizing::SizeSample &admitted = m_sizes[width];
        admitted.covers += replacing ? 0 : 1;
        admitted.bytes += png.size() - replacedBytes;
    }
    for (auto it = freedBySize.cbegin(); it != freedBySize.cend(); ++it) {
        ArtworkSizing::SizeSample &sample = m_sizes[it.key()];
        sample.covers -= it.value().covers;
        sample.bytes -= it.value().bytes;
        if (sample.covers <= 0) m_sizes.remove(it.key());
    }
    m_walDirty = true;
    scheduleMaintenance();
}

void ArtworkCacheWorker::scheduleMaintenance(int delayMs)
{
    if (m_stopping.load() || m_maintenanceScheduled || !m_persistent || !m_db.isOpen()) return;
    m_maintenanceScheduled = true;
    QTimer::singleShot(delayMs, this, [this] {
        m_maintenanceScheduled = false;
        maintainStorage();
    });
}

bool ArtworkCacheWorker::checkpoint()
{
    if (!m_persistent || !m_db.isOpen()) return false;
    bool busy = false;
    bool ok = false;
    SqlError error;
    {
        auto stmt = m_db.prepare("PRAGMA wal_checkpoint(TRUNCATE);");
        if (!stmt) {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
        } else if (auto row = stmt->step(); !row) {
            error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
        } else if (!*row) {
            error = {m_db.lastErrorCode(), QStringLiteral("PRAGMA wal_checkpoint returned no row")};
        } else {
            busy = stmt->columnInt(0) != 0;
            ok = true;
        }
    }
    if (!ok) {
        if (error.isBusy()) return true;
        disablePersistence(error.text);
        return false;
    }
    if (!busy) m_walDirty = false;
    return busy;
}

void ArtworkCacheWorker::maintainStorage()
{
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    flushPendingAccess();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    retryPendingAdmissions();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    if (!refreshLedgerIfChanged()) return;
    applyBudget();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    const bool overBudget = trimBatch();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    emitUsageIfChanged();
    if (overBudget) scheduleMaintenance();
    qint64 freelistCount = 0;
    SqlError freelistError;
    {
        auto stmt = m_db.prepare("PRAGMA freelist_count;");
        if (!stmt) {
            freelistError = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
        } else if (auto row = stmt->step(); !row) {
            freelistError = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
        } else if (!*row) {
            freelistError = {m_db.lastErrorCode(), QStringLiteral("PRAGMA freelist_count returned no row")};
        } else {
            freelistCount = stmt->columnInt64(0);
        }
    }
    if (freelistError.isValid()) {
        writeFailed(freelistError);
        return;
    }
    const qint64 batch = std::min(freelistCount, kReclaimPagesPerPass);
    // Relocating pages writes the WAL, so reclamation waits out the brake with admission.
    const bool reclaim = batch > 0 && !walOverBrake();
    if (reclaim) {
        SqlError error;
        if (!beginWrite(&error)) {
            writeFailed(error);
            return;
        }
        bool reclaimed = true;
        {
            auto stmt = m_db.prepare("PRAGMA incremental_vacuum(1);");
            if (!stmt) {
                reclaimed = false;
                error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
            } else {
                for (qint64 page = 0; page < batch && reclaimed; ++page) {
                    stmt->reset();
                    if (auto res = stmt->exec(); !res) {
                        reclaimed = false;
                        error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
                    }
                }
            }
        }
        bool committed = false;
        if (reclaimed) {
            if (auto res = m_db.exec("COMMIT;"); res) {
                committed = true;
            } else {
                error = {m_db.lastErrorCode(), SqlUtil::fromUtf8(res.error())};
            }
        }
        if (!committed) {
            (void)m_db.exec("ROLLBACK;");
            writeFailed(error);
            return;
        }
        m_walDirty = true;
    }
    // Hits and admissions leave their WAL to an idle checkpoint; reclamation,
    // pending free pages and a large WAL are checkpointed at once.
    const bool walLarge = QFileInfo(m_dbPath + QStringLiteral("-wal")).size() >= m_limits.walBytes / 4;
    if (!reclaim && batch == 0 && !walLarge) {
        if (m_walDirty && m_persistent && m_db.isOpen() && m_checkpointTimer != nullptr) {
            m_checkpointTimer->start(kIdleCheckpointMs);
        }
        return;
    }
    if (m_checkpointTimer != nullptr) m_checkpointTimer->stop();
    const bool busy = checkpoint();
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    bool morePages = false;
    SqlError morePagesError;
    {
        auto stmt = m_db.prepare("PRAGMA freelist_count;");
        if (!stmt) {
            morePagesError = {m_db.lastErrorCode(), SqlUtil::fromUtf8(stmt.error())};
        } else if (auto row = stmt->step(); !row) {
            morePagesError = {m_db.lastErrorCode(), SqlUtil::fromUtf8(row.error())};
        } else if (!*row) {
            morePagesError = {m_db.lastErrorCode(), QStringLiteral("PRAGMA freelist_count returned no row")};
        } else {
            morePages = stmt->columnInt64(0) > 0;
        }
    }
    if (morePagesError.isValid()) {
        writeFailed(morePagesError);
        return;
    }
    // Reclaimed pages lower the file below the limit SQLite last kept.
    if (!morePages && !applyFileLimit()) return;
    if (!m_persistent || !m_db.isOpen() || m_stopping.load()) return;
    if (busy || morePages) scheduleMaintenance(busy ? kCheckpointRetryMs : 0);
}

ArtworkCache::ArtworkCache(QString dbPath, QObject *parent) : QObject(parent)
{
    attach(new ArtworkCacheWorker(std::move(dbPath)));
}

ArtworkCache::ArtworkCache(QString dbPath, ArtworkRetentionLimits limits, QObject *parent) : QObject(parent)
{
    attach(new ArtworkCacheWorker(std::move(dbPath), limits));
}

void ArtworkCache::attach(ArtworkCacheWorker *worker)
{
    qRegisterMetaType<ArtworkImage>("ArtworkImage");
    qRegisterMetaType<ArtworkCacheUsage>("ArtworkCacheUsage");
    m_worker = worker;
    connect(worker, &ArtworkCacheWorker::cacheUnavailable, this, &ArtworkCache::cacheUnavailable);
    connect(worker, &ArtworkCacheWorker::artworkReady, this, &ArtworkCache::artworkReady);
    connect(worker, &ArtworkCacheWorker::artworkMissing, this, &ArtworkCache::artworkMissing);
    connect(worker, &ArtworkCacheWorker::artworkPngReady, this, &ArtworkCache::artworkPngReady);
    connect(worker, &ArtworkCacheWorker::artworkPngMissing, this, &ArtworkCache::artworkPngMissing);
    connect(worker, &ArtworkCacheWorker::extensionRenditionReady, this, &ArtworkCache::extensionRenditionReady);
    connect(worker, &ArtworkCacheWorker::extensionRenditionPngReady, this, &ArtworkCache::extensionRenditionPngReady);
    connect(worker, &ArtworkCacheWorker::usageChanged, this, &ArtworkCache::usageChanged);
    connect(worker, &ArtworkCacheWorker::stopped, this, [this] {
        m_worker = nullptr;
        emit stopped();
    });
}

ArtworkCache::~ArtworkCache()
{
    beginShutdown();
}

void ArtworkCache::setBudgetInputs(const ArtworkBudgetInputs &inputs)
{
    if (m_worker && !m_stopping.load()) m_worker->setBudgetInputs(inputs);
}

void ArtworkCache::requestUsage()
{
    if (m_worker && !m_stopping.load()) m_worker->requestUsage();
}

void ArtworkCache::requestArtwork(const QString &token, const QString &directory,
                                 const QString &filePath, int pixelSize, quint64 generation)
{
    if (m_worker && !m_stopping.load()) m_worker->requestArtwork(token, directory, filePath, pixelSize, generation);
}

void ArtworkCache::requestArtworkPng(const QString &token, const QString &directory,
                                     const QString &filePath, int pixelSize, quint64 generation)
{
    if (m_worker && !m_stopping.load()) m_worker->requestArtworkPng(token, directory, filePath, pixelSize, generation);
}

void ArtworkCache::reportStatus()
{
    if (m_worker && !m_stopping.load()) QMetaObject::invokeMethod(m_worker, &ArtworkCacheWorker::reportStatus, Qt::QueuedConnection);
}

void ArtworkCache::lookupExtensionRendition(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key)
{
    if (!m_worker || m_stopping.load()) {
        emit extensionRenditionReady(route, token, {});
        return;
    }
    QMetaObject::invokeMethod(m_worker, [worker = m_worker.data(), route, token, key] {
        worker->lookupExtensionRendition(route, token, key);
    }, Qt::QueuedConnection);
}

void ArtworkCache::lookupExtensionRenditionPng(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key)
{
    if (!m_worker || m_stopping.load()) {
        emit extensionRenditionPngReady(route, token, {}, 0, 0, {});
        return;
    }
    QMetaObject::invokeMethod(m_worker, [worker = m_worker.data(), route, token, key] {
        worker->lookupExtensionRenditionPng(route, token, key);
    }, Qt::QueuedConnection);
}

void ArtworkCache::storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const ArtworkImage &image)
{
    if (m_worker && !m_stopping.load())
        QMetaObject::invokeMethod(m_worker, [worker = m_worker.data(), key, image] {
            worker->storeExtensionRendition(key, image);
        }, Qt::QueuedConnection);
}

void ArtworkCache::storeExtensionRenditionRgba(const ExtensionArtwork::CacheKey &key, int side, const QByteArray &rgba)
{
    if (m_worker && !m_stopping.load())
        QMetaObject::invokeMethod(m_worker, [worker = m_worker.data(), key, side, rgba] {
            worker->storeExtensionRenditionRgba(key, side, rgba);
        }, Qt::QueuedConnection);
}

void ArtworkCache::releaseCacheMemory()
{
    if (m_worker && !m_stopping.load()) QMetaObject::invokeMethod(m_worker, &ArtworkCacheWorker::releaseCacheMemory, Qt::QueuedConnection);
}

void ArtworkCache::clearCache()
{
    if (m_worker && !m_stopping.load()) m_worker->clearCache();
}

void ArtworkCache::beginShutdown()
{
    if (m_stopping.exchange(true)) return;
    if (m_worker) m_worker->beginShutdown();
    else QMetaObject::invokeMethod(this, [this] { emit stopped(); }, Qt::QueuedConnection);
}
