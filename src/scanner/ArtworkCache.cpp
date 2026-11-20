#include "scanner/ArtworkCache.h"

#include "extensions/ExtensionArtwork.h"
#include "scanner/ArtworkSizing.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QPainter>
#include <QRegularExpression>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QThread>
#include <QTimer>
#include <QVariant>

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

bool isBusy(const QSqlError &error)
{
    const int code = error.nativeErrorCode().toInt() & 0xff;
    return code == 5 || code == 6; // SQLITE_BUSY, SQLITE_LOCKED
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

const QSet<QString> &supportedImageExtensions()
{
    static const QSet<QString> extensions = {
        QStringLiteral("jpg"),
        QStringLiteral("jpeg"),
        QStringLiteral("png"),
        QStringLiteral("webp"),
        QStringLiteral("bmp"),
        QStringLiteral("gif"),
        QStringLiteral("tif"),
        QStringLiteral("tiff"),
    };
    return extensions;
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
    return info.isFile() && info.isReadable() && supportedImageExtensions().contains(info.suffix().toLower());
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

bool isOpaque(const QImage &image)
{
    if (!image.hasAlphaChannel()) return true;
    const QImage argb = image.convertToFormat(QImage::Format_ARGB32);
    for (int y = 0; y < argb.height(); ++y) {
        const auto *row = reinterpret_cast<const QRgb *>(argb.constScanLine(y));
        if (!std::all_of(row, row + argb.width(), [](QRgb pixel) { return qAlpha(pixel) == 255; })) return false;
    }
    return true;
}

QImage squareArt(const QImage &source, int artSize)
{
    if (source.isNull()) {
        return {};
    }
    const QImage scaled = source.scaled(artSize, artSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    // A cover that fills the square opaquely is encoded without the alpha
    // channel, which PNG would otherwise store for every pixel.
    if (scaled.size() == QSize(artSize, artSize) && isOpaque(scaled)) {
        return scaled.convertToFormat(QImage::Format_RGB32);
    }
    QImage square(artSize, artSize, QImage::Format_ARGB32);
    square.fill(Qt::transparent);
    QPainter painter(&square);
    painter.drawImage((artSize - scaled.width()) / 2, (artSize - scaled.height()) / 2, scaled);
    painter.end();
    return square;
}

QByteArray toPng(const QImage &image)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

// Decode through QImageReader, pre-scaling so neither dimension exceeds maxDim.
// size() reads only the header, so an oversized (decompression-bomb) image is
// never fully decoded to native resolution just to be downscaled to the cached
// art size moments later.
QImage decodeBounded(QImageReader &reader, int maxDim)
{
    const QSize native = reader.size();
    if (native.isValid() && (native.width() > maxDim || native.height() > maxDim)) {
        reader.setScaledSize(native.scaled(maxDim, maxDim, Qt::KeepAspectRatio));
    }
    return reader.read();
}

QImage folderArtImage(const QString &path, int maxDim)
{
    QImageReader reader(path);
    return decodeBounded(reader, maxDim);
}

QImage embeddedArt(const QString &filePath, int maxDim)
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
    QByteArray bytes(data.data(), static_cast<qsizetype>(data.size()));
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    return decodeBounded(reader, maxDim);
}

} // namespace

ArtworkCacheWorker::ArtworkCacheWorker(QString dbPath, QObject *parent)
    : QObject(parent)
    , m_dbPath(std::move(dbPath))
    , m_connectionName(QStringLiteral("artwork-cache-%1").arg(reinterpret_cast<quintptr>(this)))
    , m_limits{.payloadBytes = std::numeric_limits<qint64>::max(), .rows = std::numeric_limits<qint64>::max(),
               .fileBytes = std::numeric_limits<qint64>::max()}
{
    start();
}

ArtworkCacheWorker::ArtworkCacheWorker(QString dbPath, ArtworkRetentionLimits limits, QObject *parent)
    : QObject(parent)
    , m_dbPath(std::move(dbPath))
    , m_connectionName(QStringLiteral("artwork-cache-%1").arg(reinterpret_cast<quintptr>(this)))
    , m_budgetKnown(true)
    , m_limits(limits)
{
    start();
}

void ArtworkCacheWorker::start()
{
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
        QSqlDatabase::removeDatabase(m_connectionName);
        QThread::currentThread()->quit();
    }, Qt::QueuedConnection);
}

void ArtworkCacheWorker::shutdown()
{
    if (m_db.isOpen()) {
        flushPendingAccess();
    }
    delete m_checkpointTimer;
    m_checkpointTimer = nullptr;
    if (m_db.isValid()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
    m_persistent = false;
    m_pendingAdmissions.clear();
    m_pendingAccess.clear();
}

void ArtworkCacheWorker::initialize()
{
    if (m_stopping.load()) return;
    if (m_dbPath.isEmpty()) return;
    QFileInfo info(m_dbPath);
    QDir().mkpath(info.absolutePath());

    if (!m_db.isValid()) {
        m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
        m_db.setDatabaseName(m_dbPath);
        m_db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=%1").arg(kBusyTimeoutMs));
    }
    const auto openCache = [&] {
        // SQLite creates its sidecars with the main file's permissions.
        const int created = ::open(QFile::encodeName(m_dbPath).constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (created >= 0) ::close(created);
        const auto beforeOpen = cacheFileIdentity(m_dbPath);
        if (!m_db.open()) return false;
        m_cacheFileIdentity = beforeOpen == cacheFileIdentity(m_dbPath) ? beforeOpen : std::nullopt;
        return true;
    };
    if (!openCache()) {
        m_error = m_db.lastError().text();
        return;
    }

    QSqlQuery query(m_db);
    auto execute = [&](const QString &sql) {
        if (query.exec(sql)) {
            query.finish();
            return true;
        }
        initializationFailed(query.lastError());
        return false;
    };
    if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next()) {
        initializationFailed(query.lastError());
        return;
    }
    const int version = query.value(0).toInt();
    query.finish();
    if (version > 1) {
        disablePersistence(QStringLiteral("Unsupported artwork cache schema version: %1").arg(version));
        m_db.close();
        return;
    }
    if (!query.exec(QStringLiteral("PRAGMA page_count")) || !query.next()) {
        initializationFailed(query.lastError());
        return;
    }
    const qint64 pageCount = query.value(0).toLongLong();
    query.finish();
    if (!query.exec(QStringLiteral("PRAGMA auto_vacuum")) || !query.next()) {
        initializationFailed(query.lastError());
        return;
    }
    const int vacuumMode = query.value(0).toInt();
    query.finish();
    // A store without retention, or without incremental auto-vacuum, holds
    // covers at one size the views no longer request; converting it would
    // rewrite gigabytes, so it is replaced by an empty store.
    if (pageCount > 0 && (version == 0 || vacuumMode != 2)) {
        m_db.close();
        for (const QString &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")}) {
            QFile::remove(m_dbPath + suffix);
        }
        if (QFileInfo::exists(m_dbPath) || !openCache()) {
            disablePersistence(QStringLiteral("Cannot replace legacy artwork cache"));
            return;
        }
    }
    // A short busy timeout keeps optional cache work from waiting long behind another connection.
    if (!execute(QStringLiteral("PRAGMA busy_timeout=%1").arg(kBusyTimeoutMs))
        || !execute(QStringLiteral("PRAGMA auto_vacuum=INCREMENTAL"))
        || !execute(QStringLiteral("PRAGMA journal_mode=WAL"))
        || !execute(QStringLiteral("PRAGMA synchronous=NORMAL"))
        || !execute(QStringLiteral("PRAGMA journal_size_limit=8388608"))
        // Zeroing evicted covers would write their payload a second time.
        || !execute(QStringLiteral("PRAGMA secure_delete=FAST"))) return;

    QSqlError beginError;
    if (!beginWrite(&beginError)) {
        initializationFailed(beginError);
        return;
    }
    const bool schemaReady = query.exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS artwork_blobs (cache_key TEXT PRIMARY KEY, source INTEGER NOT NULL, "
        "width INTEGER, height INTEGER, format INTEGER NOT NULL DEFAULT 0, data BLOB NOT NULL, updated_at TEXT NOT NULL)"))
        && query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS artwork_retention (cache_key TEXT PRIMARY KEY, "
            "last_access INTEGER NOT NULL, blob_bytes INTEGER NOT NULL) WITHOUT ROWID"))
        && query.exec(QStringLiteral(
            "CREATE INDEX IF NOT EXISTS artwork_lru ON artwork_retention(last_access, cache_key)"))
        && query.exec(QStringLiteral("PRAGMA user_version=1"));
    if (!schemaReady || !m_db.commit()) {
        const QSqlError error = query.lastError().isValid() ? query.lastError() : m_db.lastError();
        m_db.rollback();
        initializationFailed(error);
        return;
    }
    // Overall retention totals and local-cover samples for the recommendation.
    if (!query.exec(QStringLiteral(
            "SELECT coalesce(b.width, 0), coalesce(b.source, -1), count(*), coalesce(sum(r.blob_bytes), 0) "
            "FROM artwork_retention r LEFT JOIN artwork_blobs b ON b.cache_key = r.cache_key GROUP BY 1, 2"))) {
        initializationFailed(query.lastError());
        return;
    }
    m_rows = 0;
    m_payloadBytes = 0;
    m_sizes.clear();
    while (query.next()) {
        const qint64 covers = query.value(2).toLongLong(), bytes = query.value(3).toLongLong();
        if (query.value(1).toInt() != kSourceExtension) {
            auto &sample = m_sizes[query.value(0).toInt()];
            sample.covers += covers;
            sample.bytes += bytes;
        }
        m_rows += covers;
        m_payloadBytes += bytes;
    }
    query.finish();
    if (!query.exec(QStringLiteral("SELECT coalesce(max(last_access), 0) FROM artwork_retention")) || !query.next()) {
        initializationFailed(query.lastError());
        return;
    }
    m_access = query.value(0).toLongLong();
    query.finish();
    if (!query.exec(QStringLiteral("PRAGMA page_size")) || !query.next()) {
        initializationFailed(query.lastError());
        return;
    }
    m_pageSize = std::max<qint64>(512, query.value(0).toLongLong());
    query.finish();
    if (!applyFileLimit()) return;
    m_checkpointTimer = new QTimer(this);
    m_checkpointTimer->setSingleShot(true);
    m_checkpointTimer->setInterval(kIdleCheckpointMs);
    connect(m_checkpointTimer, &QTimer::timeout, this, [this] {
        if (m_stopping.load()) return;
        if (checkpoint()) m_checkpointTimer->start(kCheckpointRetryMs);
    });
    m_persistent = true;
    m_walDirty = true;
    applyBudget();
    emitUsageIfChanged();
    scheduleMaintenance();
}

bool ArtworkCacheWorker::applyFileLimit()
{
    // SQLite page numbers are 32-bit; it keeps the limit at or above the current size.
    const qint64 pages = std::min<qint64>(m_limits.fileBytes / m_pageSize, 0xfffffffeLL);
    QSqlQuery query(m_db);
    if (query.exec(QStringLiteral("PRAGMA max_page_count=%1").arg(pages))) return true;
    disablePersistence(query.lastError().text());
    return false;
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
    if (m_db.isOpen()) applyFileLimit();
}

bool ArtworkCacheWorker::trimBatch()
{
    constexpr qint64 kTrimBatch = 256;
    // Deleting never grows the file, so a file over a lowered cap is trimmed too.
    if (!m_budgetKnown || (m_rows <= m_limits.rows && m_payloadBytes <= m_limits.payloadBytes) || !m_persistent
        || walOverBrake()) {
        return false;
    }
    QSqlError error;
    if (!beginWrite(&error)) {
        writeFailed(error);
        return false;
    }
    qint64 freedRows = 0;
    qint64 freedBytes = 0;
    QHash<int, ArtworkSizing::SizeSample> freedBySize;
    if (!writePendingAccess(&error)
        || !evict(m_rows, m_payloadBytes, {}, kTrimBatch, &freedRows, &freedBytes, &freedBySize, &error)
        || !m_db.commit()) {
        if (!error.isValid()) error = m_db.lastError();
        m_db.rollback();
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
    if (m_stopping.load() || !m_db.isOpen()) {
        return;
    }

    QSqlQuery query(m_db);
    query.exec(QStringLiteral("PRAGMA shrink_memory"));
}

void ArtworkCacheWorker::requestArtwork(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                                  quint64 generation)
{
    if (m_stopping.load()) return;
    QMetaObject::invokeMethod(this, "handleRequest", Qt::QueuedConnection,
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
        QImage cached = lookupBlob(key);
        if (cached.isNull()) {
            cached = squareArt(folderArtImage(folder, artSize), artSize);
            if (!cached.isNull()) {
                storeBlob(key, kSourceFolder, cached, toPng(cached));
            }
        }
        if (!cached.isNull()) {
            emit artworkReady(token, cached, generation);
            return;
        }
    }

    // Embedded art fallback (lazy; only on navigation, never during scans).
    if (!filePath.isEmpty()) {
        const QString key = cacheKeyFor(filePath, 'e', artSize);
        QImage cached = lookupBlob(key);
        if (cached.isNull()) {
            cached = squareArt(embeddedArt(filePath, artSize), artSize);
            if (!cached.isNull()) {
                storeBlob(key, kSourceEmbedded, cached, toPng(cached));
            }
        }
        if (!cached.isNull()) {
            emit artworkReady(token, cached, generation);
            return;
        }
    }

    emit artworkMissing(token, generation);
}

QImage ArtworkCacheWorker::lookupBlob(const QString &cacheKey)
{
    if (!m_db.isOpen()) return {};
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT data FROM artwork_blobs WHERE cache_key = ?"));
    query.addBindValue(cacheKey);
    QImage image;
    if (query.exec() && query.next()) image = QImage::fromData(query.value(0).toByteArray(), "PNG");
    query.finish();
    if (!image.isNull() && m_persistent) {
        // Recency is written in one transaction per worker turn, not per hit.
        m_pendingAccess.insert(cacheKey, ++m_access);
        scheduleMaintenance();
    }
    return image;
}

void ArtworkCacheWorker::lookupExtensionRendition(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key)
{
    QImage image;
    if (m_persistent && privateCache(m_dbPath, m_cacheFileIdentity)) {
        const int side = static_cast<int>(key.size);
        const auto blob = extensionBlobKey(key);
        QSqlQuery query(m_db);
        query.prepare(QStringLiteral("SELECT data FROM artwork_blobs WHERE cache_key=? AND source=? "
                                     "AND width=? AND height=? AND length(data)<=?"));
        query.addBindValue(blob);
        query.addBindValue(kSourceExtension);
        query.addBindValue(side);
        query.addBindValue(side);
        query.addBindValue(side * side * 5 + 1024);
        if (query.exec() && query.next()) {
            QBuffer buffer;
            buffer.setData(query.value(0).toByteArray());
            buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer, "PNG");
            if (reader.size() == QSize(side, side)) image = reader.read();
        }
        if (!image.isNull()) {
            m_pendingAccess.insert(blob, ++m_access);
            scheduleMaintenance();
        }
    }
    emit extensionRenditionReady(route, token, std::move(image));
}

void ArtworkCacheWorker::storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const QImage &image)
{
    const int side = static_cast<int>(key.size);
    if (m_budgetKnown && image.size() == QSize(side, side) && canWrite() && privateCache(m_dbPath, m_cacheFileIdentity))
        storeBlob(extensionBlobKey(key), kSourceExtension, image, toPng(image));
}

bool ArtworkCacheWorker::canWrite() const
{
    return m_persistent && QFileInfo(m_dbPath).size() <= m_limits.fileBytes && !walOverBrake();
}

bool ArtworkCacheWorker::walOverBrake() const
{
    return QFileInfo(m_dbPath + QStringLiteral("-wal")).size() >= m_limits.walBytes;
}

bool ArtworkCacheWorker::beginWrite(QSqlError *error)
{
    QSqlQuery query(m_db);
    if (query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return true;
    *error = query.lastError();
    return false;
}

void ArtworkCacheWorker::writeFailed(const QSqlError &error)
{
    if (isBusy(error)) {
        scheduleMaintenance(kBusyRetryMs);
        return;
    }
    disablePersistence(error.text());
}

void ArtworkCacheWorker::initializationFailed(const QSqlError &error)
{
    if (!isBusy(error)) {
        disablePersistence(error.text());
        return;
    }
    // Lookups bypass the closed store until another connection lets it open.
    m_db.close();
    QTimer::singleShot(kInitializeRetryMs, this, [this] {
        if (m_db.isValid() && !m_db.isOpen() && !m_stopping.load()) initialize();
    });
}

void ArtworkCacheWorker::retryPendingAdmissions()
{
    const QList<PendingAdmission> pending = std::exchange(m_pendingAdmissions, {});
    for (const PendingAdmission &admission : pending) {
        storeBlob(admission.key, admission.source, admission.image, admission.png);
    }
}

void ArtworkCacheWorker::disablePersistence(const QString &error)
{
    m_persistent = false;
    if (m_error.isEmpty()) {
        m_error = error;
        emit cacheUnavailable(m_dbPath, m_error);
    }
}

bool ArtworkCacheWorker::evict(qint64 rows, qint64 bytes, const QString &protectedKey, qint64 maxVictims, qint64 *freedRows,
                         qint64 *freedBytes, QHash<int, ArtworkSizing::SizeSample> *freedBySize, QSqlError *error)
{
    *freedRows = 0;
    *freedBytes = 0;
    if (rows <= m_limits.rows && bytes <= m_limits.payloadBytes) return true;
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "SELECT r.cache_key, r.blob_bytes, coalesce(b.width, 0), coalesce(b.source, -1) FROM artwork_retention r "
        "LEFT JOIN artwork_blobs b ON b.cache_key = r.cache_key WHERE r.cache_key != ? "
        "ORDER BY r.last_access, r.cache_key"));
    query.addBindValue(protectedKey.isEmpty() ? QStringLiteral("") : protectedKey);
    if (!query.exec()) {
        *error = query.lastError();
        return false;
    }
    QStringList victims;
    while ((rows - *freedRows > m_limits.rows || bytes - *freedBytes > m_limits.payloadBytes)
           && victims.size() < maxVictims && query.next()) {
        victims.append(query.value(0).toString());
        const qint64 victimBytes = query.value(1).toLongLong();
        if (query.value(3).toInt() != kSourceExtension) {
            ArtworkSizing::SizeSample &freed = (*freedBySize)[query.value(2).toInt()];
            ++freed.covers;
            freed.bytes += victimBytes;
        }
        *freedBytes += victimBytes;
        ++*freedRows;
    }
    if (query.lastError().isValid()) {
        *error = query.lastError();
        return false;
    }
    query.finish();
    for (const QString &key : victims) {
        for (const QString &table : {QStringLiteral("artwork_blobs"), QStringLiteral("artwork_retention")}) {
            query.prepare(QStringLiteral("DELETE FROM %1 WHERE cache_key=?").arg(table));
            query.addBindValue(key);
            if (!query.exec()) {
                *error = query.lastError();
                return false;
            }
        }
        m_pendingAccess.remove(key);
    }
    return true;
}

bool ArtworkCacheWorker::writePendingAccess(QSqlError *error)
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE artwork_retention SET last_access=? WHERE cache_key=?"));
    for (auto it = m_pendingAccess.cbegin(); it != m_pendingAccess.cend(); ++it) {
        query.addBindValue(it.value());
        query.addBindValue(it.key());
        if (!query.exec()) {
            *error = query.lastError();
            return false;
        }
    }
    return true;
}

void ArtworkCacheWorker::flushPendingAccess()
{
    if (m_pendingAccess.isEmpty() || !canWrite()) return;
    QSqlError error;
    if (!beginWrite(&error)) {
        writeFailed(error);
        return;
    }
    if (!writePendingAccess(&error) || !m_db.commit()) {
        if (!error.isValid()) error = m_db.lastError();
        m_db.rollback();
        writeFailed(error);
        return;
    }
    m_pendingAccess.clear();
    m_walDirty = true;
}

void ArtworkCacheWorker::storeBlob(const QString &cacheKey, int source, const QImage &image, const QByteArray &png)
{
    if (!canWrite() || png.isEmpty() || png.size() > m_limits.payloadBytes) return;
    if (source == kSourceExtension && !privateCache(m_dbPath, m_cacheFileIdentity)) return;
    QSqlError error;
    bool stored = beginWrite(&error);
    if (!stored) {
        if (isBusy(error)) {
            m_pendingAdmissions.removeIf([&](const PendingAdmission &pending) { return pending.key == cacheKey; });
            if (m_pendingAdmissions.size() >= kMaxPendingAdmissions) m_pendingAdmissions.removeFirst();
            m_pendingAdmissions.append({cacheKey, source, image, png});
        }
        writeFailed(error);
        return;
    }
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT blob_bytes FROM artwork_retention WHERE cache_key=?"));
    query.addBindValue(cacheKey);
    stored = query.exec();
    const bool replacing = stored && query.next();
    const qint64 replacedBytes = replacing ? query.value(0).toLongLong() : 0;
    if (!stored) error = query.lastError();
    query.finish();
    const qint64 rows = m_rows + (replacing ? 0 : 1);
    const qint64 bytes = m_payloadBytes - replacedBytes + png.size();
    qint64 freedRows = 0;
    qint64 freedBytes = 0;
    QHash<int, ArtworkSizing::SizeSample> freedBySize;
    // Recency goes first so eviction sees every hit of this turn.
    stored = stored && writePendingAccess(&error)
        && evict(rows, bytes, cacheKey, std::numeric_limits<qint64>::max(), &freedRows, &freedBytes, &freedBySize,
                 &error);
    if (stored && (rows - freedRows > m_limits.rows || bytes - freedBytes > m_limits.payloadBytes)) {
        stored = false;
        error = QSqlError(QStringLiteral("Cannot enforce artwork cache budget"), {}, QSqlError::UnknownError);
    }
    if (stored) {
        query.prepare(QStringLiteral(
            "INSERT INTO artwork_blobs(cache_key, source, width, height, format, data, updated_at) "
            "VALUES(?, ?, ?, ?, 0, ?, datetime('now')) "
            "ON CONFLICT(cache_key) DO UPDATE SET source=excluded.source, width=excluded.width, "
            "height=excluded.height, data=excluded.data, updated_at=excluded.updated_at"));
        query.addBindValue(cacheKey);
        query.addBindValue(source);
        query.addBindValue(image.width());
        query.addBindValue(image.height());
        query.addBindValue(png);
        stored = query.exec();
    }
    if (stored) {
        query.prepare(QStringLiteral(
            "INSERT INTO artwork_retention VALUES(?, ?, ?) ON CONFLICT(cache_key) DO UPDATE SET "
            "last_access=excluded.last_access, blob_bytes=excluded.blob_bytes"));
        query.addBindValue(cacheKey);
        query.addBindValue(m_access + 1);
        query.addBindValue(png.size());
        stored = query.exec();
    }
    if (!stored && !error.isValid()) error = query.lastError();
    query.finish();
    if (!stored || !m_db.commit()) {
        if (!error.isValid()) error = m_db.lastError();
        m_db.rollback();
        writeFailed(error);
        return;
    }
    ++m_access;
    m_pendingAccess.clear();
    m_rows = rows - freedRows;
    m_payloadBytes = bytes - freedBytes;
    if (source != kSourceExtension) {
        ArtworkSizing::SizeSample &admitted = m_sizes[image.width()];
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
    if (m_stopping.load() || m_maintenanceScheduled || !m_db.isOpen()) return;
    m_maintenanceScheduled = true;
    QTimer::singleShot(delayMs, this, [this] {
        m_maintenanceScheduled = false;
        maintainStorage();
    });
}

bool ArtworkCacheWorker::checkpoint()
{
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")) || !query.next()) {
        if (isBusy(query.lastError())) return true;
        disablePersistence(query.lastError().text());
        return false;
    }
    const bool busy = query.value(0).toInt() != 0;
    query.finish();
    if (!busy) m_walDirty = false;
    return busy;
}

void ArtworkCacheWorker::maintainStorage()
{
    if (!m_db.isOpen() || m_stopping.load()) return;
    flushPendingAccess();
    retryPendingAdmissions();
    applyBudget();
    const bool overBudget = trimBatch();
    emitUsageIfChanged();
    if (overBudget) scheduleMaintenance();
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("PRAGMA freelist_count")) || !query.next()) {
        writeFailed(query.lastError());
        return;
    }
    const qint64 batch = std::min(query.value(0).toLongLong(), kReclaimPagesPerPass);
    query.finish();
    // Relocating pages writes the WAL, so reclamation waits out the brake with admission.
    const bool reclaim = batch > 0 && !walOverBrake();
    if (reclaim) {
        QSqlError error;
        if (!beginWrite(&error)) {
            writeFailed(error);
            return;
        }
        // QSqlQuery finishes a column-less pragma after its first step, so each
        // execution frees one page and a pass repeats it in one transaction.
        query.prepare(QStringLiteral("PRAGMA incremental_vacuum(1)"));
        bool reclaimed = true;
        for (qint64 page = 0; page < batch && reclaimed; ++page) reclaimed = query.exec();
        if (!reclaimed) error = query.lastError();
        query.finish();
        if (!reclaimed || !m_db.commit()) {
            if (!error.isValid()) error = m_db.lastError();
            m_db.rollback();
            writeFailed(error);
            return;
        }
        m_walDirty = true;
    }
    // Hits and admissions leave their WAL to an idle checkpoint; reclamation,
    // pending free pages and a large WAL are checkpointed at once.
    const bool walLarge = QFileInfo(m_dbPath + QStringLiteral("-wal")).size() >= m_limits.walBytes / 4;
    if (!reclaim && batch == 0 && !walLarge) {
        if (m_walDirty && m_checkpointTimer != nullptr) m_checkpointTimer->start(kIdleCheckpointMs);
        return;
    }
    if (m_checkpointTimer != nullptr) m_checkpointTimer->stop();
    const bool busy = checkpoint();
    if (!query.exec(QStringLiteral("PRAGMA freelist_count")) || !query.next()) {
        writeFailed(query.lastError());
        return;
    }
    const bool morePages = query.value(0).toLongLong() > 0;
    query.finish();
    // Reclaimed pages lower the file below the limit SQLite last kept.
    if (!morePages && !applyFileLimit()) return;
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
    m_worker = worker;
    connect(worker, &ArtworkCacheWorker::cacheUnavailable, this, &ArtworkCache::cacheUnavailable);
    connect(worker, &ArtworkCacheWorker::artworkReady, this, &ArtworkCache::artworkReady);
    connect(worker, &ArtworkCacheWorker::artworkMissing, this, &ArtworkCache::artworkMissing);
    connect(worker, &ArtworkCacheWorker::extensionRenditionReady, this, &ArtworkCache::extensionRenditionReady);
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

void ArtworkCache::storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const QImage &image)
{
    if (m_worker && !m_stopping.load())
        QMetaObject::invokeMethod(m_worker, [worker = m_worker.data(), key, image] {
            worker->storeExtensionRendition(key, image);
        }, Qt::QueuedConnection);
}

void ArtworkCache::releaseCacheMemory()
{
    if (m_worker && !m_stopping.load()) QMetaObject::invokeMethod(m_worker, &ArtworkCacheWorker::releaseCacheMemory, Qt::QueuedConnection);
}

void ArtworkCache::beginShutdown()
{
    if (m_stopping.exchange(true)) return;
    if (m_worker) m_worker->beginShutdown();
    else QMetaObject::invokeMethod(this, [this] { emit stopped(); }, Qt::QueuedConnection);
}
