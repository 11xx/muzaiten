#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QObject>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include "scanner/ArtworkCache.h"
#include "scanner/ArtworkSizing.h"

#include <memory>
#include <unistd.h>

namespace {
class Connection {
public:
    explicit Connection(const QString &path)
        : name(QUuid::createUuid().toString()), db(QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name))
    {
        db.setDatabaseName(path);
        db.open();
    }
    ~Connection()
    {
        db.close();
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(name);
    }
    qint64 scalar(const QString &sql)
    {
        QSqlQuery q(db);
        if (!q.exec(sql) || !q.next()) return -1;
        return q.value(0).toLongLong();
    }
    bool exec(const QString &sql) { return QSqlQuery(db).exec(sql); }
    QString name;
    QSqlDatabase db;
};

QByteArray pngBytes(const QImage &image)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

QString source(const QTemporaryDir &root, const QString &name, QRgb color, bool noise = false)
{
    const QString directory = root.filePath(name);
    QDir().mkpath(directory);
    QImage image(128, 128, QImage::Format_ARGB32);
    image.fill(color);
    if (noise) {
        quint32 value = static_cast<quint32>(color);
        for (int y = 0; y < image.height(); ++y) {
            auto *row = reinterpret_cast<QRgb *>(image.scanLine(y));
            for (int x = 0; x < image.width(); ++x) {
                value = value * 1664525U + 1013904223U;
                row[x] = value | 0xff000000U;
            }
        }
    }
    if (!image.save(directory + QStringLiteral("/cover.png"))) return {};
    return directory;
}

struct CacheDeleter {
    void operator()(ArtworkCache *value) const
    {
        if (!value) return;
        QSignalSpy stopped(value, &ArtworkCache::stopped);
        value->beginShutdown();
        if (!QTest::qWaitFor([&] { return !stopped.isEmpty(); }, 5000))
            QTest::qFail("The artwork worker did not stop", __FILE__, __LINE__);
        delete value;
    }
};
using CachePtr = std::unique_ptr<ArtworkCache, CacheDeleter>;

void waitInitialized(ArtworkCache &value)
{
    QSignalSpy usage(&value, &ArtworkCache::usageChanged);
    value.requestUsage();
    if (!QTest::qWaitFor([&] { return !usage.isEmpty(); }, 5000))
        QTest::qFail("The artwork worker did not initialize", __FILE__, __LINE__);
}

CachePtr cache(const QString &path, ArtworkRetentionLimits limits)
{
    CachePtr result(new ArtworkCache(path, limits));
    waitInitialized(*result);
    return result;
}

CachePtr cache(const QString &path, qint64 bytes = 4 * 1024 * 1024, qint64 rows = 2)
{
    return cache(path, {.payloadBytes = bytes, .rows = rows, .fileBytes = 8 * 1024 * 1024});
}

QImage request(ArtworkCache &cache, const QString &directory, quint64 generation = 1, int size = 128)
{
    QSignalSpy ready(&cache, &ArtworkCache::artworkReady);
    cache.requestArtwork(QStringLiteral("cover"), directory, {}, size, generation);
    if (ready.isEmpty() && !ready.wait(5000)) return {};
    if (ready.first().at(2).toULongLong() != generation) return {};
    return ready.first().at(1).value<QImage>();
}

QString entryKey(int index)
{
    return QStringLiteral("!entry-%1").arg(index, 5, 10, QLatin1Char('0'));
}

// Fills the store with `count` entries in insertion order, so later entries sit
// nearer the end of the file. The first `cold` entries keep the lowest
// retention priority; the rest take their index. Retention accounts for the
// size the ledger records, so `accounted` can declare payload at full scale
// while each stored blob stays `stored` bytes.
bool seed(Connection &connection, int count, int cold, int stored = 524288, qint64 accounted = 524288)
{
    if (!connection.db.transaction()) return false;
    QSqlQuery blob(connection.db);
    blob.prepare(QStringLiteral("INSERT INTO artwork_blobs VALUES(?, 0, 128, 128, 0, zeroblob(?), '2000-01-01')"));
    QSqlQuery retention(connection.db);
    retention.prepare(QStringLiteral("INSERT INTO artwork_retention VALUES(?, ?, ?)"));
    for (int i = 0; i < count; ++i) {
        blob.addBindValue(entryKey(i));
        blob.addBindValue(stored);
        retention.addBindValue(entryKey(i));
        retention.addBindValue(i < cold ? 0 : i);
        retention.addBindValue(accounted);
        if (!blob.exec() || !retention.exec()) return false;
    }
    blob.finish();
    retention.finish();
    return connection.db.commit() && connection.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"));
}

// Leaves 16 MiB of free pages at the front of the file and 4 MiB of live
// entries behind them, so reclaiming the free pages relocates live ones.
bool fragment(const QString &path)
{
    Connection connection(path);
    return seed(connection, 40, 32)
        && connection.exec(QStringLiteral("DELETE FROM artwork_blobs WHERE cache_key IN "
                                          "(SELECT cache_key FROM artwork_retention WHERE last_access = 0)"))
        && connection.exec(QStringLiteral("DELETE FROM artwork_retention WHERE last_access = 0"))
        && connection.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"));
}

QList<QRgb> colors(Connection &connection)
{
    QList<QRgb> result;
    QSqlQuery query(connection.db);
    if (!query.exec(QStringLiteral("SELECT data FROM artwork_blobs"))) return {};
    while (query.next()) {
        const QImage image = QImage::fromData(query.value(0).toByteArray(), "PNG");
        if (!image.isNull()) result.append(image.pixel(0, 0));
    }
    return result;
}
} // namespace

class ArtworkCacheTest final : public QObject {
    Q_OBJECT
private slots:
    void hitsProtectRecentCoversAndEvictedCoversRegenerate()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path);
        Connection db(path);
        QCOMPARE(request(*worker, red).pixel(0, 0), qRgb(255, 0, 0));
        QVERIFY(!request(*worker, green).isNull());
        // Keep the cache identity while making a source decode impossible.
        QFile redFile(red + QStringLiteral("/cover.png"));
        const QDateTime modified = QFileInfo(redFile).lastModified();
        QVERIFY(redFile.open(QIODevice::ReadWrite));
        QCOMPARE(redFile.write(QByteArray(8, '\0')), 8);
        // Restore the time after the bytes reach the file, or closing would stamp it anew.
        QVERIFY(redFile.flush());
        QVERIFY(redFile.setFileTime(modified, QFileDevice::FileModificationTime));
        redFile.close();
        QCOMPARE(request(*worker, red, 44).pixel(0, 0), qRgb(255, 0, 0));
        QVERIFY(!request(*worker, blue).isNull());
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 2);
        const auto retained = colors(db);
        QVERIFY(retained.contains(qRgb(255, 0, 0)));
        QVERIFY(retained.contains(qRgb(0, 0, 255)));
        QVERIFY(!retained.contains(qRgb(0, 255, 0)));
        QCOMPARE(request(*worker, green).pixel(0, 0), qRgb(0, 255, 0));
    }

    // Claim: hit recency buffered within a worker turn reaches the ledger
    // without a later admission to carry it. Rejects losing those hits, which
    // would evict a just-viewed cover after a restart.
    void bufferedHitsReachTheLedger()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        {
            auto worker = cache(path);
            QVERIFY(!request(*worker, red).isNull());
            QVERIFY(!request(*worker, green).isNull());
            QVERIFY(!request(*worker, red).isNull());
        }
        auto worker = cache(path);
        QVERIFY(!request(*worker, source(root, QStringLiteral("blue"), qRgb(0, 0, 255))).isNull());
        Connection db(path);
        const auto retained = colors(db);
        QVERIFY(retained.contains(qRgb(255, 0, 0)));
        QVERIFY(!retained.contains(qRgb(0, 255, 0)));
    }

    void revisionsSizesAndOversizedImagesStayBounded()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString directory = source(root, QStringLiteral("noise"), qRgb(4, 9, 30), true);
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, 80 * 1024, 100);
        Connection db(path);
        for (int revision = 0; revision < 8; ++revision) {
            QVERIFY(!source(root, QStringLiteral("noise"), qRgb(revision, 9, 30), true).isEmpty());
            QFile file(directory + QStringLiteral("/cover.png"));
            QVERIFY(file.open(QIODevice::ReadWrite));
            QVERIFY(file.setFileTime(QDateTime::fromSecsSinceEpoch(1700000000 + revision), QFileDevice::FileModificationTime));
            file.close();
            const QImage result = request(*worker, directory);
            QVERIFY(!result.isNull());
            QVERIFY(db.scalar(QStringLiteral("SELECT coalesce(sum(length(data)), 0) FROM artwork_blobs")) <= 80 * 1024);
            QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        }
        QCOMPARE(request(*worker, directory, 1, 256).size(), QSize(256, 256));
        QVERIFY(db.scalar(QStringLiteral("SELECT coalesce(sum(length(data)), 0) FROM artwork_blobs")) <= 80 * 1024);
        QCOMPARE(request(*worker, directory, 1, 128).size(), QSize(128, 128));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size() == 0, 5000);
        QVERIFY(QFileInfo(path).size() < 2 * 1024 * 1024);
    }

    // Claim: an opaque square cover is stored as an RGB PNG, and a letterboxed
    // one keeps its transparent bars. Rejects storing an alpha channel for
    // every pixel of an opaque cover, about 13% of its PNG size.
    void opaqueCoversAreStoredWithoutAlpha()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, 4 * 1024 * 1024, 10);
        const QString square = source(root, QStringLiteral("square"), qRgb(20, 40, 60), true);
        const QString wide = root.filePath(QStringLiteral("wide"));
        QDir().mkpath(wide);
        QImage banner(256, 128, QImage::Format_RGB32);
        banner.fill(qRgb(90, 10, 10));
        QVERIFY(banner.save(wide + QStringLiteral("/cover.png")));
        QVERIFY(!request(*worker, square).hasAlphaChannel());
        const QImage letterboxed = request(*worker, wide);
        QCOMPARE(qAlpha(letterboxed.pixel(0, 0)), 0);
        QCOMPARE(qAlpha(letterboxed.pixel(64, 64)), 255);
        Connection db(path);
        QSqlQuery query(db.db);
        QVERIFY(query.exec(QStringLiteral("SELECT width, data FROM artwork_blobs ORDER BY rowid")));
        QList<int> colorTypes;
        while (query.next()) colorTypes.append(static_cast<unsigned char>(query.value(1).toByteArray().at(25)));
        // PNG IHDR color type: 2 is RGB, 6 is RGB with alpha.
        QCOMPARE(colorTypes, (QList<int>{2, 6}));
    }

    // Claim: a store from before retention (or one whose conversion never
    // finished) is replaced by an empty store at open, without rewriting its
    // pages, and covers regenerate on request. Rejects converting it with a
    // VACUUM, which held the worker, and a quit, for seconds on large stores.
    void legacyCacheIsReplacedByAnEmptyStore()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString directory = source(root, QStringLiteral("current"), qRgb(13, 29, 47));
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        for (const bool retentionLedger : {false, true}) {
            QFile::remove(path);
            {
                Connection db(path);
                QVERIFY(db.exec(QStringLiteral("PRAGMA auto_vacuum=NONE")));
                QVERIFY(db.exec(QStringLiteral(
                    "CREATE TABLE artwork_blobs (cache_key TEXT PRIMARY KEY, source INTEGER NOT NULL, width INTEGER, "
                    "height INTEGER, format INTEGER NOT NULL DEFAULT 0, data BLOB NOT NULL, updated_at TEXT NOT NULL)")));
                if (retentionLedger) {
                    QVERIFY(db.exec(QStringLiteral(
                        "CREATE TABLE artwork_retention (cache_key TEXT PRIMARY KEY, last_access INTEGER NOT NULL, "
                        "blob_bytes INTEGER NOT NULL) WITHOUT ROWID")));
                    QVERIFY(db.exec(QStringLiteral("PRAGMA user_version=1")));
                }
                QVERIFY(db.db.transaction());
                for (int i = 0; i < 64; ++i) {
                    QSqlQuery query(db.db);
                    query.prepare(QStringLiteral("INSERT INTO artwork_blobs VALUES(?, 0, 1024, 1024, 0, zeroblob(524288), '2000-01-01')"));
                    query.addBindValue(QStringLiteral("!obsolete-%1").arg(i));
                    QVERIFY(query.exec());
                }
                QVERIFY(db.db.commit());
            }
            QVERIFY(QFileInfo(path).size() > 32 * 1024 * 1024);
            // A budget that holds every legacy cover, so nothing is pruned.
            auto worker = cache(path, {.payloadBytes = 64 * 1024 * 1024, .rows = 100, .fileBytes = 96 * 1024 * 1024});
            QVERIFY(QFileInfo(path).size() < 1024 * 1024);
            Connection db(path);
            QCOMPARE(db.scalar(QStringLiteral("PRAGMA user_version")), 1);
            QCOMPARE(db.scalar(QStringLiteral("PRAGMA auto_vacuum")), 2);
            QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 0);
            QCOMPARE(request(*worker, directory).pixel(0, 0), qRgb(13, 29, 47));
            QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        }
    }

    void failedAdmissionRollsBackEvictionAndReturnsSourceArt()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path);
        Connection db(path);
        QVERIFY(!request(*worker, source(root, QStringLiteral("red"), qRgb(255, 0, 0))).isNull());
        QVERIFY(!request(*worker, source(root, QStringLiteral("green"), qRgb(0, 255, 0))).isNull());
        QVERIFY(db.exec(QStringLiteral(
            "CREATE TRIGGER reject_admission BEFORE INSERT ON artwork_retention BEGIN SELECT RAISE(ABORT, 'fixture failure'); END")));
        QSignalSpy errors(worker.get(), &ArtworkCache::cacheUnavailable);
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));
        QCOMPARE(request(*worker, blue).pixel(0, 0), qRgb(0, 0, 255));
        QTRY_COMPARE(errors.size(), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 2);
        QCOMPARE(colors(db).size(), 2);
        QVERIFY(colors(db).contains(qRgb(255, 0, 0)));
        QVERIFY(colors(db).contains(qRgb(0, 255, 0)));
        QVERIFY(!request(*worker, blue).isNull());
        QCOMPARE(errors.size(), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 2);
    }

    void readerSnapshotSurvivesEvictionAndReclamationRetries()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, 80 * 1024, 1);
        Connection db(path);
        const QString first = source(root, QStringLiteral("first"), qRgb(1, 2, 3), true);
        QVERIFY(!request(*worker, first).isNull());
        QVERIFY(db.db.transaction());
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        const auto oldColors = colors(db);
        QVERIFY(!request(*worker, source(root, QStringLiteral("second"), qRgb(9, 8, 7), true)).isNull());
        QCOMPARE(colors(db), oldColors);
        QVERIFY(QFileInfo(path + QStringLiteral("-wal")).size() > 0);
        QVERIFY(db.db.commit());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        QVERIFY(colors(db) != oldColors);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
    }

    // Claim: another connection's write lock delays cache writes, at open and
    // at admission, without turning persistence off. Rejects disabling the
    // cache for the run on the first SQLITE_BUSY.
    void busyWriterDelaysWritesWithoutDisablingPersistence()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        Connection writer(path);
        QVERIFY(writer.exec(QStringLiteral("BEGIN IMMEDIATE")));
        auto worker = cache(path);
        QSignalSpy errors(worker.get(), &ArtworkCache::cacheUnavailable);
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        QCOMPARE(request(*worker, red).pixel(0, 0), qRgb(255, 0, 0));
        QVERIFY(writer.exec(QStringLiteral("COMMIT")));
        QTest::qWait(1500);
        QVERIFY(writer.exec(QStringLiteral("BEGIN IMMEDIATE")));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        QCOMPARE(request(*worker, green).pixel(0, 0), qRgb(0, 255, 0));
        QTest::qWait(600);
        QCOMPARE(writer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 0);
        QVERIFY(writer.exec(QStringLiteral("COMMIT")));
        QTRY_COMPARE_WITH_TIMEOUT(writer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1, 5000);
        QVERIFY(colors(writer).contains(qRgb(0, 255, 0)));
        QVERIFY(!request(*worker, red).isNull());
        QTRY_COMPARE_WITH_TIMEOUT(writer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 2, 5000);
        QCOMPARE(errors.size(), 0);
    }

    void newerSchemaIsBypassedWithoutChanges()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        {
            Connection db(path);
            QVERIFY(db.exec(QStringLiteral("PRAGMA user_version=9")));
            QVERIFY(db.exec(QStringLiteral("CREATE TABLE future_data(value TEXT)")));
            QVERIFY(db.exec(QStringLiteral("INSERT INTO future_data VALUES('retained')")));
        }
        auto worker = cache(path);
        QVERIFY(!request(*worker, source(root, QStringLiteral("red"), qRgb(255, 0, 0))).isNull());
        Connection db(path);
        QCOMPARE(db.scalar(QStringLiteral("PRAGMA user_version")), 9);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM future_data")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE name='artwork_blobs'")), 0);
    }

    void walPressurePausesAdmissionUntilReaderReleases()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        auto worker = cache(path, {.payloadBytes = 80 * 1024, .rows = 1, .fileBytes = 8 * 1024 * 1024, .walBytes = 128 * 1024});
        const QString first = source(root, QStringLiteral("first"), qRgb(1, 2, 3), true);
        QVERIFY(!request(*worker, first).isNull());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        Connection reader(path);
        QVERIFY(reader.db.transaction());
        QCOMPARE(reader.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QString last;
        QImage lastImage;
        for (int i = 0; i < 6; ++i) {
            last = source(root, QStringLiteral("image-%1").arg(i), qRgb(i + 20, 8, 7), true);
            lastImage = request(*worker, last);
            QVERIFY(!lastImage.isNull());
        }
        QVERIFY(QFileInfo(path + QStringLiteral("-wal")).size() >= 128 * 1024);
        Connection observer(path);
        QVERIFY(!colors(observer).contains(lastImage.pixel(0, 0)));
        QVERIFY(reader.db.commit());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        QCOMPARE(request(*worker, last).pixel(0, 0), lastImage.pixel(0, 0));
        QVERIFY(colors(observer).contains(lastImage.pixel(0, 0)));
    }


    // Claim: eviction frees pages without rewriting them. Rejects a store that
    // zeroes every evicted page through the WAL (SQLite builds with
    // SQLITE_SECURE_DELETE), doubling eviction writes and filling the WAL a
    // reader has pinned with zeros.
    void evictionDoesNotRewriteEvictedPages()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        Connection pin(path);
        QVERIFY(seed(pin, 32, 32));
        QVERIFY(pin.db.transaction());
        QCOMPARE(pin.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 32);
        // Opening under a 4 MiB budget evicts 24 entries, 12 MiB of payload.
        auto worker = cache(path, {.payloadBytes = 8 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        Connection observer(path);
        QTRY_COMPARE_WITH_TIMEOUT(observer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8, 5000);
        const qint64 pinnedWal = QFileInfo(path + QStringLiteral("-wal")).size();
        QVERIFY2(pinnedWal < 6 * 1024 * 1024, qPrintable(QStringLiteral("WAL %1 bytes").arg(pinnedWal)));
        QVERIFY(pin.db.commit());
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() < 6 * 1024 * 1024, 10000);
    }

    // Claim: a reclamation pass frees a batch of up to 256 pages. Rejects a
    // pass that frees a single page, which a reader pinning the WAL (one
    // checkpoint retry per second) turns into a page per second.
    void reclamationFreesBatchesWhileReaderPinsWal()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        QVERIFY(fragment(path));
        Connection observer(path);
        const qint64 freePages = observer.scalar(QStringLiteral("PRAGMA freelist_count"));
        QVERIFY(freePages >= 4096);
        Connection pin(path);
        QVERIFY(pin.db.transaction());
        QCOMPARE(pin.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        QTRY_VERIFY_WITH_TIMEOUT(observer.scalar(QStringLiteral("PRAGMA freelist_count")) <= freePages - 256, 5000);
        QVERIFY(pin.db.commit());
        QTRY_COMPARE_WITH_TIMEOUT(observer.scalar(QStringLiteral("PRAGMA freelist_count")), 0, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() < 6 * 1024 * 1024, 5000);
        QCOMPARE(observer.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
    }

    // Claim: reclamation honors the WAL brake like admission does. Rejects a
    // worker that keeps relocating pages into a WAL a reader has pinned.
    void reclamationPausesWhileWalIsOverBrake()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path);
        QVERIFY(fragment(path));
        Connection observer(path);
        const qint64 freePages = observer.scalar(QStringLiteral("PRAGMA freelist_count"));
        Connection pin(path);
        QVERIFY(pin.db.transaction());
        QCOMPARE(pin.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
        constexpr qint64 brake = 512 * 1024;
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024, .walBytes = brake});
        // Checkpoint retries come once a second; three give an unbraked worker three more passes.
        QTest::qWait(3500);
        // The first pass starts below the brake and may cross it by its own 256 pages.
        const qint64 pinnedWal = QFileInfo(path + QStringLiteral("-wal")).size();
        QVERIFY2(pinnedWal < brake + 1536 * 1024, qPrintable(QStringLiteral("WAL %1 bytes").arg(pinnedWal)));
        QVERIFY(observer.scalar(QStringLiteral("PRAGMA freelist_count")) > freePages - 512);
        QVERIFY(pin.db.commit());
        QTRY_COMPARE_WITH_TIMEOUT(observer.scalar(QStringLiteral("PRAGMA freelist_count")), 0, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
    }

    // Claim: a payload budget derives the other limits: the main file may
    // reach 1.5 times it, and rows are capped at one per 8 KiB of it, never
    // below 4,096.
    void budgetDerivesFileAndRowLimits()
    {
        const auto large = ArtworkRetentionLimits::forBudget(512LL * 1024 * 1024);
        QCOMPARE(large.payloadBytes, 512LL * 1024 * 1024);
        QCOMPARE(large.fileBytes, 768LL * 1024 * 1024);
        QCOMPARE(large.rows, 65536);
        const auto small = ArtworkRetentionLimits::forBudget(1024 * 1024);
        QCOMPARE(small.rows, 4096);
        QCOMPARE(small.fileBytes, 16LL * 1024 * 1024);
    }

    // Claim: without a user budget the cache enforces the recommendation for
    // the library it is told about, and a user budget overrides it. Rejects a
    // fixed built-in budget and an ignored user setting.
    void budgetFollowsRecommendationUnlessSet()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        CachePtr worker(new ArtworkCache(path));
        QSignalSpy usage(worker.get(), &ArtworkCache::usageChanged);
        worker->setBudgetInputs({.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024});
        auto latest = [&] { return usage.last().at(0).value<ArtworkCacheUsage>(); };
        QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty() && latest().budgetBytes > 0, 5000);
        const ArtworkSizing::Recommendation expected = ArtworkSizing::recommendBudget(
            {.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024});
        QCOMPARE(latest().recommendation.unboundedBytes, expected.unboundedBytes);
        QCOMPARE(latest().budgetBytes, latest().recommendation.bytes);
        QVERIFY(latest().budgetBytes > 0);
        worker->setBudgetInputs({.albumCount = 1000, .gridSize = 192, .nowPlayingSize = 1024,
                                 .userBudgetBytes = 3 * 1024 * 1024});
        QTRY_COMPARE_WITH_TIMEOUT(latest().budgetBytes, 3LL * 1024 * 1024, 5000);
        QCOMPARE(latest().recommendation.unboundedBytes, expected.unboundedBytes);
    }

    // Claim: nothing is evicted before the budget is known, and a lowered
    // budget is enforced on the following maintenance turns, oldest first,
    // even when the file already exceeds the lowered file cap, and the freed
    // pages are returned. Rejects evicting against a placeholder at startup,
    // a budget change that waits for a restart or an admission, and a trim
    // that the oversized file blocks.
    void loweredBudgetTrimsOldestOnMaintenance()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = root.filePath(QStringLiteral("artwork.sqlite"));
        cache(path, ArtworkRetentionLimits::forBudget(64 * 1024 * 1024));
        {
            Connection db(path);
            QVERIFY(seed(db, 512, 0, 65536, 65536));
        }
        QVERIFY(QFileInfo(path).size() > 32 * 1024 * 1024);
        CachePtr worker(new ArtworkCache(path));
        waitInitialized(*worker);
        Connection db(path);
        QTest::qWait(300);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 512);
        const ArtworkBudgetInputs inputs{.albumCount = 10, .gridSize = 192, .nowPlayingSize = 1024,
                                         .userBudgetBytes = 64 * 1024 * 1024};
        worker->setBudgetInputs(inputs);
        QTest::qWait(300);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 512);
        ArtworkBudgetInputs lowered = inputs;
        lowered.userBudgetBytes = 4 * 1024 * 1024;
        worker->setBudgetInputs(lowered);
        QTRY_COMPARE_WITH_TIMEOUT(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 64, 10000);
        QCOMPARE(db.scalar(QStringLiteral("SELECT sum(blob_bytes) FROM artwork_retention")), 4LL * 1024 * 1024);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs WHERE cache_key = '%1'").arg(entryKey(447))), 0);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs WHERE cache_key = '%1'").arg(entryKey(448))), 1);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() < 8 * 1024 * 1024, 10000);
        QCOMPARE(request(*worker, source(root, QStringLiteral("red"), qRgb(255, 0, 0))).pixel(0, 0), qRgb(255, 0, 0));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs WHERE cache_key = '%1'").arg(entryKey(448))), 0);
    }

    // Claim: once a non-busy SQLite error disables persistence, maintenance and
    // budget changes stop touching the database, never spin, and still serve
    // decoded source art.
    void disabledPersistenceStopsMaintenanceAndDoesNotWriteOrSpin()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));

        // Init-time non-busy failure after open succeeds (read-only schema-v1 store).
        if (::geteuid() != 0) {
            const QString roPath = root.filePath(QStringLiteral("readonly-init.sqlite"));
            {
                auto setup = cache(roPath, 4 * 1024 * 1024, 10);
                QVERIFY(!request(*setup, red).isNull());
            }
            QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(roPath + QStringLiteral("-wal")).size(), 0, 5000);
            QVERIFY(QFile::setPermissions(roPath, QFileDevice::ReadOwner));
            const auto restorePerms = qScopeGuard([&] {
                QFile::setPermissions(roPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            });
            CachePtr worker(new ArtworkCache(roPath));
            QSignalSpy errors(worker.get(), &ArtworkCache::cacheUnavailable);
            QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 5000);
            worker->setBudgetInputs({.albumCount = 10, .gridSize = 128, .nowPlayingSize = 256,
                                     .userBudgetBytes = 2 * 1024 * 1024});
            QSignalSpy usage(worker.get(), &ArtworkCache::usageChanged);
            worker->requestUsage();
            QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty(), 5000);
            QCOMPARE(usage.last().at(0).value<ArtworkCacheUsage>().persistent, false);
            QCOMPARE(request(*worker, green).pixel(0, 0), qRgb(0, 255, 0));
            QTest::qWait(200);
            QCOMPARE(errors.size(), 1);
            // Worker remains responsive (no 0 ms maintenance spin) and closes cleanly.
            usage.clear();
            worker->requestUsage();
            QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty(), 5000);
            QCOMPARE(usage.last().at(0).value<ArtworkCacheUsage>().persistent, false);
        }

        // Runtime non-busy failure while free pages remain pending reclamation.
        const QString path = root.filePath(QStringLiteral("runtime-disabled.sqlite"));
        auto worker = cache(path, {.payloadBytes = 16 * 524288, .rows = 100, .fileBytes = 64 * 1024 * 1024});
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path + QStringLiteral("-wal")).size(), 0, 5000);
        QVERIFY(fragment(path));
        Connection db(path);
        const qint64 freeBefore = db.scalar(QStringLiteral("PRAGMA freelist_count"));
        QVERIFY(freeBefore >= 4096);
        QVERIFY(db.exec(QStringLiteral(
            "CREATE TRIGGER reject_runtime BEFORE INSERT ON artwork_retention "
            "BEGIN SELECT RAISE(ABORT, 'runtime failure'); END")));
        QSignalSpy errors(worker.get(), &ArtworkCache::cacheUnavailable);
        QCOMPARE(request(*worker, blue).pixel(0, 0), qRgb(0, 0, 255));
        QTRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 5000);
        const qint64 freeAfterDisable = db.scalar(QStringLiteral("PRAGMA freelist_count"));
        QCOMPARE(freeAfterDisable, freeBefore);
        worker->setBudgetInputs({.albumCount = 10, .gridSize = 128, .nowPlayingSize = 256,
                                 .userBudgetBytes = 524288});
        QTest::qWait(300);
        QCOMPARE(db.scalar(QStringLiteral("PRAGMA freelist_count")), freeAfterDisable);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 8);
        QSignalSpy usage(worker.get(), &ArtworkCache::usageChanged);
        worker->requestUsage();
        QTRY_VERIFY_WITH_TIMEOUT(!usage.isEmpty(), 5000);
        QCOMPARE(usage.last().at(0).value<ArtworkCacheUsage>().persistent, false);
        QCOMPARE(errors.size(), 1);
    }

    // Claim: two open workers sharing one cache file refresh retention totals
    // under the write lock after external commits and enforce row and byte limits.
    void twoWorkersSharingOneCacheEnforceRetentionLimit()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString red = source(root, QStringLiteral("red"), qRgb(255, 0, 0));
        const QString green = source(root, QStringLiteral("green"), qRgb(0, 255, 0));
        const QString blue = source(root, QStringLiteral("blue"), qRgb(0, 0, 255));

        const QString rowPath = root.filePath(QStringLiteral("shared-rows.sqlite"));
        const ArtworkRetentionLimits oneRow{.payloadBytes = 4 * 1024 * 1024, .rows = 1, .fileBytes = 8 * 1024 * 1024};
        auto workerA = cache(rowPath, oneRow);
        auto workerB = cache(rowPath, oneRow);
        Connection db(rowPath);

        QCOMPARE(request(*workerA, red).pixel(0, 0), qRgb(255, 0, 0));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QCOMPARE(colors(db), (QList<QRgb>{qRgb(255, 0, 0)}));
        const qint64 accessAfterA = db.scalar(QStringLiteral("SELECT max(last_access) FROM artwork_retention"));

        QCOMPARE(request(*workerB, green).pixel(0, 0), qRgb(0, 255, 0));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QCOMPARE(colors(db), (QList<QRgb>{qRgb(0, 255, 0)}));
        const qint64 accessAfterB = db.scalar(QStringLiteral("SELECT max(last_access) FROM artwork_retention"));
        QVERIFY(accessAfterB > accessAfterA);

        QCOMPARE(request(*workerA, blue).pixel(0, 0), qRgb(0, 0, 255));
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QCOMPARE(db.scalar(QStringLiteral("SELECT count(*) FROM artwork_blobs")), 1);
        QCOMPARE(colors(db), (QList<QRgb>{qRgb(0, 0, 255)}));
        QVERIFY(db.scalar(QStringLiteral("SELECT max(last_access) FROM artwork_retention")) > accessAfterB);

        const QString bytePath = root.filePath(QStringLiteral("shared-bytes.sqlite"));
        const QString noiseA = source(root, QStringLiteral("noise-a"), qRgb(11, 22, 33), true);
        const QString noiseB = source(root, QStringLiteral("noise-b"), qRgb(44, 55, 66), true);
        const ArtworkRetentionLimits byteCap{.payloadBytes = 80 * 1024, .rows = 100, .fileBytes = 8 * 1024 * 1024};
        auto workerC = cache(bytePath, byteCap);
        auto workerD = cache(bytePath, byteCap);
        Connection byteDb(bytePath);
        QVERIFY(!request(*workerC, noiseA).isNull());
        QVERIFY(!request(*workerD, noiseB).isNull());
        QCOMPARE(byteDb.scalar(QStringLiteral("SELECT count(*) FROM artwork_retention")), 1);
        QVERIFY(byteDb.scalar(QStringLiteral("SELECT coalesce(sum(blob_bytes), 0) FROM artwork_retention")) <= 80 * 1024);
    }
};

QTEST_GUILESS_MAIN(ArtworkCacheTest)
#include "test_artwork_cache.moc"
