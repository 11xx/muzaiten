#include "scanner/ArtworkCache.h"

#include "scanner/ArtworkSizing.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QPainter>
#include <QRegularExpression>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QThread>
#include <QTimer>
#include <QVariant>

#include <taglib/fileref.h>
#include <taglib/tlist.h>
#include <taglib/tvariant.h>

#include <algorithm>
#include <limits>

namespace {

constexpr int kSourceFolder = 0;
constexpr int kSourceEmbedded = 1;
constexpr qint64 kReclaimPagesPerPass = 256;
// Writes since the last checkpoint are checkpointed once the worker has been
// idle this long, or at once when the WAL reaches a quarter of its brake.
constexpr int kIdleCheckpointMs = 1000;
constexpr int kCheckpointRetryMs = 1000;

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

ArtworkCache::ArtworkCache(QString dbPath, ArtworkRetentionLimits limits, QObject *parent)
    : QObject(parent)
    , m_dbPath(std::move(dbPath))
    , m_connectionName(QStringLiteral("artwork-cache-%1").arg(reinterpret_cast<quintptr>(this)))
    , m_limits(limits)
{
    m_thread = new QThread(this);
    moveToThread(m_thread);
    connect(m_thread, &QThread::started, this, &ArtworkCache::initialize);
    m_thread->start();
}

ArtworkCache::~ArtworkCache()
{
    if (m_thread != nullptr) {
        if (m_thread->isRunning()) {
            // A QSqlDatabase connection may only be touched from the thread that
            // created it (here, the worker via initialize()). Close and release
            // the handle on that thread while its event loop is still running,
            // before we stop it.
            QMetaObject::invokeMethod(this, "shutdown", Qt::BlockingQueuedConnection);
        }
        m_thread->quit();
        m_thread->wait(5000);
    }
    // Safe from any thread now that no QSqlDatabase object references the
    // connection (shutdown() reset m_db on the worker thread).
    QSqlDatabase::removeDatabase(m_connectionName);
}

void ArtworkCache::shutdown()
{
    if (m_db.isOpen()) {
        flushPendingAccess();
    }
    if (m_db.isValid()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
}

void ArtworkCache::initialize()
{
    if (m_dbPath.isEmpty()) return;
    QFileInfo info(m_dbPath);
    QDir().mkpath(info.absolutePath());

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(m_dbPath);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=0"));
    if (!m_db.open()) {
        m_error = m_db.lastError().text();
        return;
    }

    QSqlQuery query(m_db);
    auto execute = [&](const QString &sql) {
        if (query.exec(sql)) {
            query.finish();
            return true;
        }
        disablePersistence(query.lastError().text());
        return false;
    };
    if (!query.exec(QStringLiteral("PRAGMA user_version")) || !query.next()) {
        disablePersistence(query.lastError().text());
        return;
    }
    const int version = query.value(0).toInt();
    query.finish();
    if (version > 1) {
        disablePersistence(QStringLiteral("Unsupported artwork cache schema version: %1").arg(version));
        m_db.close();
        return;
    }
    // Zero busy timeout keeps optional cache work from waiting behind another connection.
    if (!execute(QStringLiteral("PRAGMA busy_timeout=0"))
        || !execute(QStringLiteral("PRAGMA auto_vacuum=INCREMENTAL"))
        || !execute(QStringLiteral("PRAGMA journal_mode=WAL"))
        || !execute(QStringLiteral("PRAGMA synchronous=NORMAL"))
        || !execute(QStringLiteral("PRAGMA journal_size_limit=8388608"))
        // Zeroing evicted covers would write their payload a second time.
        || !execute(QStringLiteral("PRAGMA secure_delete=FAST"))) return;

    if (!m_db.transaction()) {
        disablePersistence(m_db.lastError().text());
        return;
    }
    const bool schemaReady = execute(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS artwork_blobs (cache_key TEXT PRIMARY KEY, source INTEGER NOT NULL, "
        "width INTEGER, height INTEGER, format INTEGER NOT NULL DEFAULT 0, data BLOB NOT NULL, updated_at TEXT NOT NULL)"))
        && execute(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS artwork_retention (cache_key TEXT PRIMARY KEY, "
            "last_access INTEGER NOT NULL, blob_bytes INTEGER NOT NULL) WITHOUT ROWID"))
        && execute(QStringLiteral(
            "CREATE INDEX IF NOT EXISTS artwork_lru ON artwork_retention(last_access, cache_key)"))
        && (version != 0 || execute(QStringLiteral(
            "INSERT OR IGNORE INTO artwork_retention SELECT cache_key, 0, length(data) FROM artwork_blobs")))
        && query.exec(QStringLiteral("SELECT count(*), coalesce(sum(blob_bytes), 0) FROM artwork_retention"))
        && query.next();
    qint64 freedRows = 0;
    qint64 freedBytes = 0;
    if (schemaReady) {
        m_rows = query.value(0).toLongLong();
        m_payloadBytes = query.value(1).toLongLong();
        query.finish();
    }
    const bool trimmed = schemaReady
        && evict(m_rows, m_payloadBytes, {}, std::numeric_limits<qint64>::max(), &freedRows, &freedBytes)
        && execute(QStringLiteral("PRAGMA user_version=1"));
    if (!trimmed || !m_db.commit()) {
        const QString error = query.lastError().isValid() ? query.lastError().text() : m_db.lastError().text();
        m_db.rollback();
        disablePersistence(m_error.isEmpty() ? error : m_error);
        return;
    }
    m_rows -= freedRows;
    m_payloadBytes -= freedBytes;
    if (!query.exec(QStringLiteral("SELECT coalesce(max(last_access), 0) FROM artwork_retention")) || !query.next()) {
        disablePersistence(query.lastError().text());
        return;
    }
    m_access = query.value(0).toLongLong();
    query.finish();
    if (!query.exec(QStringLiteral("PRAGMA auto_vacuum")) || !query.next()) {
        disablePersistence(query.lastError().text());
        return;
    }
    const int vacuumMode = query.value(0).toInt();
    query.finish();
    // A legacy NONE-mode file needs one rebuild to acquire page back-pointers.
    if (vacuumMode == 0 && !execute(QStringLiteral("VACUUM"))) return;
    if (!query.exec(QStringLiteral("PRAGMA page_size")) || !query.next()) {
        disablePersistence(query.lastError().text());
        return;
    }
    const qint64 pageSize = query.value(0).toLongLong();
    query.finish();
    if (!execute(QStringLiteral("PRAGMA max_page_count=%1").arg(m_limits.fileBytes / pageSize))) return;
    m_checkpointTimer = new QTimer(this);
    m_checkpointTimer->setSingleShot(true);
    m_checkpointTimer->setInterval(kIdleCheckpointMs);
    connect(m_checkpointTimer, &QTimer::timeout, this, [this] {
        if (checkpoint()) m_checkpointTimer->start(kCheckpointRetryMs);
    });
    m_persistent = true;
    m_walDirty = true;
    scheduleMaintenance();
}

void ArtworkCache::reportStatus()
{
    if (!m_error.isEmpty()) emit cacheUnavailable(m_dbPath, m_error);
}

void ArtworkCache::releaseCacheMemory()
{
    if (!m_db.isOpen()) {
        return;
    }

    QSqlQuery query(m_db);
    query.exec(QStringLiteral("PRAGMA shrink_memory"));
}

void ArtworkCache::requestArtwork(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                                  quint64 generation)
{
    QMetaObject::invokeMethod(this, "handleRequest", Qt::QueuedConnection,
                              Q_ARG(QString, token), Q_ARG(QString, directory),
                              Q_ARG(QString, filePath), Q_ARG(int, pixelSize), Q_ARG(quint64, generation));
}

void ArtworkCache::handleRequest(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                                 quint64 generation)
{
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

QImage ArtworkCache::lookupBlob(const QString &cacheKey)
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

bool ArtworkCache::canWrite() const
{
    return m_persistent && QFileInfo(m_dbPath).size() <= m_limits.fileBytes && !walOverBrake();
}

bool ArtworkCache::walOverBrake() const
{
    return QFileInfo(m_dbPath + QStringLiteral("-wal")).size() >= m_limits.walBytes;
}

void ArtworkCache::disablePersistence(const QString &error)
{
    m_persistent = false;
    if (m_error.isEmpty()) {
        m_error = error;
        emit cacheUnavailable(m_dbPath, m_error);
    }
}

bool ArtworkCache::evict(qint64 rows, qint64 bytes, const QString &protectedKey, qint64 maxVictims, qint64 *freedRows,
                         qint64 *freedBytes)
{
    *freedRows = 0;
    *freedBytes = 0;
    if (rows <= m_limits.rows && bytes <= m_limits.payloadBytes) return true;
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "SELECT cache_key, blob_bytes FROM artwork_retention WHERE cache_key != ? ORDER BY last_access, cache_key"));
    query.addBindValue(protectedKey.isEmpty() ? QStringLiteral("") : protectedKey);
    if (!query.exec()) return false;
    QStringList victims;
    while ((rows - *freedRows > m_limits.rows || bytes - *freedBytes > m_limits.payloadBytes)
           && victims.size() < maxVictims && query.next()) {
        victims.append(query.value(0).toString());
        *freedBytes += query.value(1).toLongLong();
        ++*freedRows;
    }
    if (query.lastError().isValid()) return false;
    query.finish();
    for (const QString &key : victims) {
        for (const QString &table : {QStringLiteral("artwork_blobs"), QStringLiteral("artwork_retention")}) {
            query.prepare(QStringLiteral("DELETE FROM %1 WHERE cache_key=?").arg(table));
            query.addBindValue(key);
            if (!query.exec()) return false;
        }
        m_pendingAccess.remove(key);
    }
    return true;
}

bool ArtworkCache::writePendingAccess()
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE artwork_retention SET last_access=? WHERE cache_key=?"));
    for (auto it = m_pendingAccess.cbegin(); it != m_pendingAccess.cend(); ++it) {
        query.addBindValue(it.value());
        query.addBindValue(it.key());
        if (!query.exec()) return false;
    }
    return true;
}

void ArtworkCache::flushPendingAccess()
{
    if (m_pendingAccess.isEmpty() || !canWrite()) return;
    if (!m_db.transaction()) {
        disablePersistence(m_db.lastError().text());
        return;
    }
    if (!writePendingAccess() || !m_db.commit()) {
        const QString error = m_db.lastError().text();
        m_db.rollback();
        disablePersistence(error);
        return;
    }
    m_pendingAccess.clear();
    m_walDirty = true;
}

void ArtworkCache::storeBlob(const QString &cacheKey, int source, const QImage &image, const QByteArray &png)
{
    if (!canWrite() || png.isEmpty() || png.size() > m_limits.payloadBytes) return;
    if (!m_db.transaction()) {
        disablePersistence(m_db.lastError().text());
        return;
    }
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT blob_bytes FROM artwork_retention WHERE cache_key=?"));
    query.addBindValue(cacheKey);
    bool stored = query.exec();
    const bool replacing = stored && query.next();
    const qint64 replacedBytes = replacing ? query.value(0).toLongLong() : 0;
    query.finish();
    const qint64 rows = m_rows + (replacing ? 0 : 1);
    const qint64 bytes = m_payloadBytes - replacedBytes + png.size();
    qint64 freedRows = 0;
    qint64 freedBytes = 0;
    // Recency goes first so eviction sees every hit of this turn.
    stored = stored && writePendingAccess()
        && evict(rows, bytes, cacheKey, std::numeric_limits<qint64>::max(), &freedRows, &freedBytes)
        && rows - freedRows <= m_limits.rows && bytes - freedBytes <= m_limits.payloadBytes;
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
        query.addBindValue(++m_access);
        query.addBindValue(png.size());
        stored = query.exec();
    }
    const QString error = query.lastError().text();
    query.finish();
    if (!stored || !m_db.commit()) {
        const QString commitError = m_db.lastError().text();
        m_db.rollback();
        disablePersistence(!error.isEmpty() ? error : !commitError.isEmpty()
                               ? commitError : QStringLiteral("Cannot enforce artwork cache budget"));
        return;
    }
    m_pendingAccess.clear();
    m_rows = rows - freedRows;
    m_payloadBytes = bytes - freedBytes;
    m_walDirty = true;
    scheduleMaintenance();
}

void ArtworkCache::scheduleMaintenance(int delayMs)
{
    if (m_maintenanceScheduled || !m_db.isOpen()) return;
    m_maintenanceScheduled = true;
    QTimer::singleShot(delayMs, this, [this] {
        m_maintenanceScheduled = false;
        maintainStorage();
    });
}

bool ArtworkCache::checkpoint()
{
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")) || !query.next()) {
        disablePersistence(query.lastError().text());
        return false;
    }
    const bool busy = query.value(0).toInt() != 0;
    query.finish();
    if (!busy) m_walDirty = false;
    return busy;
}

void ArtworkCache::maintainStorage()
{
    if (!m_db.isOpen()) return;
    flushPendingAccess();
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("PRAGMA freelist_count")) || !query.next()) {
        disablePersistence(query.lastError().text());
        return;
    }
    const qint64 batch = std::min(query.value(0).toLongLong(), kReclaimPagesPerPass);
    query.finish();
    // Relocating pages writes the WAL, so reclamation waits out the brake with admission.
    const bool reclaim = batch > 0 && !walOverBrake();
    if (reclaim) {
        if (!m_db.transaction()) {
            disablePersistence(m_db.lastError().text());
            return;
        }
        // QSqlQuery finishes a column-less pragma after its first step, so each
        // execution frees one page and a pass repeats it in one transaction.
        query.prepare(QStringLiteral("PRAGMA incremental_vacuum(1)"));
        bool reclaimed = true;
        for (qint64 page = 0; page < batch && reclaimed; ++page) reclaimed = query.exec();
        const QString error = query.lastError().text();
        query.finish();
        if (!reclaimed || !m_db.commit()) {
            const QString commitError = m_db.lastError().text();
            m_db.rollback();
            disablePersistence(error.isEmpty() ? commitError : error);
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
        disablePersistence(query.lastError().text());
        return;
    }
    const bool morePages = query.value(0).toLongLong() > 0;
    query.finish();
    if (!morePages) {
        if (!query.exec(QStringLiteral("PRAGMA page_size")) || !query.next()) {
            disablePersistence(query.lastError().text());
            return;
        }
        const qint64 pageSize = query.value(0).toLongLong();
        query.finish();
        if (!query.exec(QStringLiteral("PRAGMA max_page_count=%1").arg(m_limits.fileBytes / pageSize))) {
            disablePersistence(query.lastError().text());
            return;
        }
        query.finish();
    }
    if (busy || morePages) scheduleMaintenance(busy ? kCheckpointRetryMs : 0);
}
