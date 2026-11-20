#include "db/PlaylistDatabase.h"

#include <QFile>
#include <QFileInfo>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

class TestPlaylistDatabase final : public QObject {
    Q_OBJECT

private slots:
    void createListRenameDelete();
    void itemOrderingAndRemoval();
    void reorderItems();
    void updateItemFields();
    void addedAtRoundTrips();
    void markItemsMissingKeepsPlaylistRows();
    void candidatesRoundTripAndV1Migration();
    void externalIdRoundTripAndV2Migration();
    void sourceTextRoundTripAndImmutability();
    void openInitializesWalBeforeFirstEdit();
    void addingItemsKeepsTheWalCheckpointed();
    void appendWaitsForAnotherWriter();

private:
    static PlaylistItem makeItem(const QString &path, const QString &title,
                                 const QString &query = {})
    {
        PlaylistItem item;
        item.trackPath = path;
        item.titleSnapshot = title;
        item.artistSnapshot = QStringLiteral("Artist");
        item.query = query;
        return item;
    }
};

void TestPlaylistDatabase::createListRenameDelete()
{
    QTemporaryDir dir;
    PlaylistDatabase db(QStringLiteral("pl-test-1"));
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));

    QVERIFY(db.playlists().isEmpty());
    const qint64 id = db.createPlaylist(QStringLiteral("Roadtrip"));
    QVERIFY(id > 0);

    QVector<Playlist> all = db.playlists();
    QCOMPARE(all.size(), 1);
    QCOMPARE(all.first().name, QStringLiteral("Roadtrip"));
    QCOMPARE(all.first().itemCount, 0);
    QVERIFY(all.first().createdAt > 0);

    QVERIFY(db.renamePlaylist(id, QStringLiteral("Roadtrip 2024")));
    QCOMPARE(db.playlist(id).name, QStringLiteral("Roadtrip 2024"));

    QVERIFY(db.deletePlaylist(id));
    QVERIFY(db.playlists().isEmpty());
}

void TestPlaylistDatabase::itemOrderingAndRemoval()
{
    QTemporaryDir dir;
    PlaylistDatabase db(QStringLiteral("pl-test-2"));
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
    const qint64 id = db.createPlaylist(QStringLiteral("Mix"));

    const qint64 a = db.addItem(id, makeItem(QStringLiteral("/a.flac"), QStringLiteral("A")));
    const qint64 b = db.addItem(id, makeItem(QStringLiteral("/b.flac"), QStringLiteral("B")));
    db.addItem(id, makeItem(QStringLiteral("/c.flac"), QStringLiteral("C")));
    QVERIFY(a > 0 && b > 0);

    QVector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.size(), 3);
    QCOMPARE(items.at(0).ordinal, 0);
    QCOMPARE(items.at(1).ordinal, 1);
    QCOMPARE(items.at(2).ordinal, 2);
    QCOMPARE(items.at(0).titleSnapshot, QStringLiteral("A"));
    QCOMPARE(db.playlist(id).itemCount, 3); // single-playlist lookup carries the live count
    QCOMPARE(db.playlists().first().itemCount, 3);

    // Removing the middle item compacts ordinals to stay contiguous.
    QVERIFY(db.removeItem(b));
    items = db.items(id);
    QCOMPARE(items.size(), 2);
    QCOMPARE(items.at(0).titleSnapshot, QStringLiteral("A"));
    QCOMPARE(items.at(1).titleSnapshot, QStringLiteral("C"));
    QCOMPARE(items.at(0).ordinal, 0);
    QCOMPARE(items.at(1).ordinal, 1);
}

void TestPlaylistDatabase::reorderItems()
{
    QTemporaryDir dir;
    PlaylistDatabase db(QStringLiteral("pl-test-3"));
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
    const qint64 id = db.createPlaylist(QStringLiteral("Mix"));
    const qint64 a = db.addItem(id, makeItem(QStringLiteral("/a.flac"), QStringLiteral("A")));
    const qint64 b = db.addItem(id, makeItem(QStringLiteral("/b.flac"), QStringLiteral("B")));
    const qint64 c = db.addItem(id, makeItem(QStringLiteral("/c.flac"), QStringLiteral("C")));

    QVERIFY(db.reorderItems(id, {c, a, b}));
    const QVector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.at(0).titleSnapshot, QStringLiteral("C"));
    QCOMPARE(items.at(1).titleSnapshot, QStringLiteral("A"));
    QCOMPARE(items.at(2).titleSnapshot, QStringLiteral("B"));
}

void TestPlaylistDatabase::updateItemFields()
{
    QTemporaryDir dir;
    PlaylistDatabase db(QStringLiteral("pl-test-4"));
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
    const qint64 id = db.createPlaylist(QStringLiteral("Mix"));
    const qint64 a = db.addItem(id, makeItem(QStringLiteral("/a.flac"), QStringLiteral("A"),
                                             QStringLiteral("orig query")));

    PlaylistItem item = db.items(id).first();
    QCOMPARE(item.status, PlaylistItemStatus::Matched);
    QCOMPARE(item.query, QStringLiteral("orig query"));

    item.id = a;
    item.playlistId = id;
    item.comment = QStringLiteral("from youtube");
    item.query = QStringLiteral("new query");
    item.status = PlaylistItemStatus::Pending;
    QVERIFY(db.updateItem(item));

    const PlaylistItem reloaded = db.items(id).first();
    QCOMPARE(reloaded.comment, QStringLiteral("from youtube"));
    QCOMPARE(reloaded.query, QStringLiteral("new query"));
    QCOMPARE(reloaded.status, PlaylistItemStatus::Pending);
}

void TestPlaylistDatabase::addedAtRoundTrips()
{
    QTemporaryDir dir;
    PlaylistDatabase db(QStringLiteral("pl-test-added-at"));
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
    const qint64 id = db.createPlaylist(QStringLiteral("Imported"));

    PlaylistItem item = makeItem(QStringLiteral("/a.flac"), QStringLiteral("A"));
    item.addedAt = 1604954896;
    QVERIFY(db.addItem(id, item) > 0);

    QCOMPARE(db.items(id).first().addedAt, qint64(1604954896));
}

void TestPlaylistDatabase::markItemsMissingKeepsPlaylistRows()
{
    QTemporaryDir dir;
    PlaylistDatabase db(QStringLiteral("pl-test-missing"));
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
    const qint64 id = db.createPlaylist(QStringLiteral("Mix"));
    QVERIFY(db.addItem(id, makeItem(QStringLiteral("/missing.flac"), QStringLiteral("Missing"))) > 0);
    QVERIFY(db.addItem(id, makeItem(QStringLiteral("/kept.flac"), QStringLiteral("Kept"))) > 0);

    QCOMPARE(db.markItemsMissing({QStringLiteral("/missing.flac")}), 1);

    const QVector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.size(), 2);
    QCOMPARE(items.at(0).trackPath, QStringLiteral("/missing.flac"));
    QCOMPARE(items.at(0).status, PlaylistItemStatus::Missing);
    QCOMPARE(items.at(1).trackPath, QStringLiteral("/kept.flac"));
    QCOMPARE(items.at(1).status, PlaylistItemStatus::Matched);

    const QStringList itemPaths{items.at(0).trackPath, items.at(1).trackPath};
    const QStringList kept{items.at(1).trackPath};
    QCOMPARE(db.setItemsScanMissing(kept, true), 1);
    PlaylistItem edited = db.items(id).at(1);
    edited.comment = QStringLiteral("Edited while missing");
    QVERIFY(db.updateItem(edited));
    QCOMPARE(db.setItemsScanMissing(itemPaths, false), 1);
    QCOMPARE(db.items(id).at(1).comment, edited.comment);
    QCOMPARE(db.items(id).at(0).status, PlaylistItemStatus::Missing);
    QCOMPARE(db.items(id).at(1).status, PlaylistItemStatus::Matched);

    QCOMPARE(db.setItemsScanMissing(kept, true), 1);
    QCOMPARE(db.markItemsMissing(kept), 1);
    QCOMPARE(db.setItemsScanMissing(itemPaths, false), 0);
    QCOMPARE(db.items(id).at(1).status, PlaylistItemStatus::Missing);
}

void TestPlaylistDatabase::candidatesRoundTripAndV1Migration()
{
    QTemporaryDir dir;
    const QString dbPath = dir.filePath(QStringLiteral("playlists.sqlite"));

    // Build a v1-shaped database (no candidates column) to exercise the ALTER
    // path in migrate(), not just the fresh CREATE.
    {
        QSqlDatabase v1 = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("pl-test-v1"));
        v1.setDatabaseName(dbPath);
        QVERIFY(v1.open());
        QSqlQuery q(v1);
        QVERIFY(q.exec(QStringLiteral("CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)")));
        QVERIFY(q.exec(QStringLiteral("CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
                                      "comment TEXT, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL)")));
        QVERIFY(q.exec(QStringLiteral("CREATE TABLE playlist_items (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                                      "playlist_id INTEGER NOT NULL, ordinal INTEGER NOT NULL, track_path TEXT, "
                                      "title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, "
                                      "duration_ms INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, "
                                      "modified_at INTEGER NOT NULL, comment TEXT, query TEXT, "
                                      "status TEXT NOT NULL DEFAULT 'matched', "
                                      "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE)")));
        QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))")));
        v1.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("pl-test-v1"));

    PlaylistDatabase db(QStringLiteral("pl-test-5"));
    QVERIFY(db.open(dbPath));  // migrate() must add the candidates column

    const qint64 id = db.createPlaylist(QStringLiteral("Imported"));
    PlaylistItem item = makeItem(QString(), QStringLiteral("Hey Jude"));
    item.status = PlaylistItemStatus::MultiMatch;
    item.candidatePaths = {QStringLiteral("/a/hey jude.flac"), QStringLiteral("/b/hey jude.mp3")};
    QVERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).first();
    QCOMPARE(reloaded.status, PlaylistItemStatus::MultiMatch);
    QCOMPARE(reloaded.candidatePaths,
             QStringList({QStringLiteral("/a/hey jude.flac"), QStringLiteral("/b/hey jude.mp3")}));

    // Resolving the pick clears the candidates.
    reloaded.playlistId = id;
    reloaded.trackPath = reloaded.candidatePaths.first();
    reloaded.status = PlaylistItemStatus::Matched;
    reloaded.candidatePaths.clear();
    QVERIFY(db.updateItem(reloaded));
    QCOMPARE(db.items(id).first().candidatePaths, QStringList());
}

void TestPlaylistDatabase::externalIdRoundTripAndV2Migration()
{
    QTemporaryDir dir;
    const QString dbPath = dir.filePath(QStringLiteral("playlists.sqlite"));

    // Build a v2-shaped database (has candidates, lacks external_id) to exercise
    // the v3 ALTER path in migrate().
    {
        QSqlDatabase v2 = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("pl-test-v2"));
        v2.setDatabaseName(dbPath);
        QVERIFY(v2.open());
        QSqlQuery q(v2);
        QVERIFY(q.exec(QStringLiteral("CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)")));
        QVERIFY(q.exec(QStringLiteral("CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
                                      "comment TEXT, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL)")));
        QVERIFY(q.exec(QStringLiteral("CREATE TABLE playlist_items (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                                      "playlist_id INTEGER NOT NULL, ordinal INTEGER NOT NULL, track_path TEXT, "
                                      "title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, "
                                      "duration_ms INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, "
                                      "modified_at INTEGER NOT NULL, comment TEXT, query TEXT, "
                                      "status TEXT NOT NULL DEFAULT 'matched', candidates TEXT, "
                                      "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE)")));
        QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))")));
        QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_migrations(version, applied_at) VALUES(2, datetime('now'))")));
        v2.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("pl-test-v2"));

    PlaylistDatabase db(QStringLiteral("pl-test-extid"));
    QVERIFY(db.open(dbPath));  // migrate() must add the external_id column

    const qint64 id = db.createPlaylist(QStringLiteral("Imported"));
    PlaylistItem item = makeItem(QStringLiteral("/a.flac"), QStringLiteral("Nightcall"));
    item.externalId = QStringLiteral("youtube:MV_3Dpw");
    QVERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).first();
    QCOMPARE(reloaded.externalId, QStringLiteral("youtube:MV_3Dpw"));

    // updateItem round-trips external_id too.
    reloaded.playlistId = id;
    reloaded.externalId = QStringLiteral("youtube:changed");
    QVERIFY(db.updateItem(reloaded));
    QCOMPARE(db.items(id).first().externalId, QStringLiteral("youtube:changed"));
}

void TestPlaylistDatabase::sourceTextRoundTripAndImmutability()
{
    QTemporaryDir dir;
    PlaylistDatabase db(QStringLiteral("pl-test-src"));
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite"))));
    const qint64 id = db.createPlaylist(QStringLiteral("Imported"));

    PlaylistItem item = makeItem(QStringLiteral("/a.flac"), QStringLiteral("Skinnyman"));
    item.sourceText = QStringLiteral("Static-X - Skinnyman (Clean)");
    QVERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).first();
    QCOMPARE(reloaded.sourceText, QStringLiteral("Static-X - Skinnyman (Clean)"));

    // Replacing the matched track must not drop the original imported string when
    // the caller carries it through (mirrors the edit modal's itemChosen path).
    reloaded.playlistId = id;
    reloaded.trackPath = QStringLiteral("/b.flac");
    reloaded.titleSnapshot = QStringLiteral("Different Title");
    QVERIFY(db.updateItem(reloaded));

    const PlaylistItem after = db.items(id).first();
    QCOMPARE(after.titleSnapshot, QStringLiteral("Different Title"));
    QCOMPARE(after.sourceText, QStringLiteral("Static-X - Skinnyman (Clean)"));
}

// Claim: opening a current store leaves a WAL frame behind, so the session's
// first playlist edit appends to a live WAL instead of starting one (which
// syncs the WAL header and its directory on the editing thread). Rejects an
// open whose migration commits no frame and leaves the WAL empty.
void TestPlaylistDatabase::openInitializesWalBeforeFirstEdit()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("playlists.sqlite"));
    const QString wal = path + QStringLiteral("-wal");
    {
        PlaylistDatabase db(QStringLiteral("pl-test-wal-1"));
        QVERIFY(db.open(path));
        QVERIFY(db.createPlaylist(QStringLiteral("Kept")) > 0);
    }
    QVERIFY2(!QFileInfo::exists(wal), "closing the last connection checkpoints and removes the WAL");

    PlaylistDatabase db(QStringLiteral("pl-test-wal-2"));
    QVERIFY(db.open(path));
    QVERIFY2(QFileInfo(wal).size() > 0, "the open must leave a WAL frame behind");
    QCOMPARE(db.playlists().size(), 1);
}

// Claim: appending 2,000 items keeps the WAL near SQLite's automatic
// checkpoint threshold of 1,000 frames, because each addition finishes its
// read before it writes. Rejects an addItem whose ordinal SELECT stays active
// across its INSERT and commit: the connection then never leaves its read
// transaction, no checkpoint runs, and the WAL grows with every item (three
// frames each) until the store closes.
void TestPlaylistDatabase::addingItemsKeepsTheWalCheckpointed()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("playlists.sqlite"));
    PlaylistDatabase db(QStringLiteral("pl-test-wal-bound"));
    QVERIFY(db.open(path));
    const qint64 id = db.createPlaylist(QStringLiteral("Long"));
    QVERIFY(id > 0);

    QFile wal(path + QStringLiteral("-wal"));
    QVERIFY(wal.open(QIODevice::ReadOnly));
    const QByteArray header = wal.read(32);
    QCOMPARE(header.size(), 32);
    // The WAL header stores the page size at offset 8; each frame is a page
    // plus a 24-byte frame header.
    const qint64 frameBytes = qFromBigEndian<quint32>(header.constData() + 8) + 24;
    qint64 mostFrames = 0;
    for (int i = 0; i < 2000; ++i) {
        QVERIFY(db.addItem(id, makeItem(QStringLiteral("/music/%1.flac").arg(i), QStringLiteral("Song %1").arg(i))) > 0);
        mostFrames = std::max(mostFrames, (QFileInfo(wal.fileName()).size() - 32) / frameBytes);
    }

    QVERIFY2(mostFrames < 1100, qPrintable(QStringLiteral("the WAL reached %1 frames").arg(mostFrames)));
    const QVector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.size(), 2000);
    QCOMPARE(items.last().ordinal, 1999);
    QCOMPARE(items.last().trackPath, QStringLiteral("/music/1999.flac"));
}

// Claim: an append that is its own transaction waits for another playlist
// writer through the busy handler. A deferred savepoint reads its ordinal
// snapshot first and then fails the write upgrade at once.
void TestPlaylistDatabase::appendWaitsForAnotherWriter()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("playlists.sqlite"));
    PlaylistDatabase db(QStringLiteral("pl-test-append-wait"));
    QVERIFY(db.open(path));
    const qint64 id = db.createPlaylist(QStringLiteral("Mix"));
    QVERIFY(id > 0);

    std::atomic_bool holding = false;
    std::atomic_bool release = false;
    std::thread locker([&] {
        PlaylistDatabase lock(QStringLiteral("pl-test-append-lock"));
        if (!lock.open(path) || !lock.beginBatch()) return;
        holding = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        lock.commitBatch();
    });
    QElapsedTimer started;
    started.start();
    while (!holding && started.elapsed() < 5000) QThread::msleep(1);
    QVERIFY(holding);

    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        release = true;
    });
    const QVector<PlaylistItem> rows =
        db.appendItemsWithRows(id, {makeItem(QStringLiteral("/late.flac"), QStringLiteral("Late"))});
    releaser.join();
    locker.join();

    QCOMPARE(rows.size(), 1);
    QCOMPARE(db.items(id).size(), 1);
}

QTEST_MAIN(TestPlaylistDatabase)
#include "test_playlist_database.moc"
