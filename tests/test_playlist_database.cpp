#include "db/PlaylistDatabase.h"
#include "TestSqlUtilQt.h"

#include <QFile>
#include <QFileInfo>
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
    static PlaylistItem makeItem(const std::string &path, const std::string &title,
                                 const std::string &query = {})
    {
        PlaylistItem item;
        item.trackPath = path;
        item.titleSnapshot = title;
        item.artistSnapshot = "Artist";
        item.query = query;
        return item;
    }
};

void TestPlaylistDatabase::createListRenameDelete()
{
    QTemporaryDir dir;
    PlaylistDatabase db("pl-test-1");
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));

    QVERIFY(db.playlists().empty());
    const std::int64_t id = db.createPlaylist("Roadtrip");
    QVERIFY(id > 0);

    std::vector<Playlist> all = db.playlists();
    QCOMPARE(all.size(), std::size_t{1});
    QCOMPARE(all.front().name, std::string("Roadtrip"));
    QCOMPARE(all.front().itemCount, 0);
    QVERIFY(all.front().createdAt > 0);

    QVERIFY(db.renamePlaylist(id, "Roadtrip 2024"));
    QCOMPARE(db.playlist(id).name, std::string("Roadtrip 2024"));

    QVERIFY(db.deletePlaylist(id));
    QVERIFY(db.playlists().empty());
}

void TestPlaylistDatabase::itemOrderingAndRemoval()
{
    QTemporaryDir dir;
    PlaylistDatabase db("pl-test-2");
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));
    const std::int64_t id = db.createPlaylist("Mix");

    const std::int64_t a = db.addItem(id, makeItem("/a.flac", "A"));
    const std::int64_t b = db.addItem(id, makeItem("/b.flac", "B"));
    db.addItem(id, makeItem("/c.flac", "C"));
    QVERIFY(a > 0 && b > 0);

    std::vector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.size(), std::size_t{3});
    QCOMPARE(items.at(0).ordinal, 0);
    QCOMPARE(items.at(1).ordinal, 1);
    QCOMPARE(items.at(2).ordinal, 2);
    QCOMPARE(items.at(0).titleSnapshot, std::string("A"));
    QCOMPARE(db.playlist(id).itemCount, 3); // single-playlist lookup carries the live count
    QCOMPARE(db.playlists().front().itemCount, 3);

    // Removing the middle item compacts ordinals to stay contiguous.
    QVERIFY(db.removeItem(b));
    items = db.items(id);
    QCOMPARE(items.size(), std::size_t{2});
    QCOMPARE(items.at(0).titleSnapshot, std::string("A"));
    QCOMPARE(items.at(1).titleSnapshot, std::string("C"));
    QCOMPARE(items.at(0).ordinal, 0);
    QCOMPARE(items.at(1).ordinal, 1);
}

void TestPlaylistDatabase::reorderItems()
{
    QTemporaryDir dir;
    PlaylistDatabase db("pl-test-3");
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));
    const std::int64_t id = db.createPlaylist("Mix");
    const std::int64_t a = db.addItem(id, makeItem("/a.flac", "A"));
    const std::int64_t b = db.addItem(id, makeItem("/b.flac", "B"));
    const std::int64_t c = db.addItem(id, makeItem("/c.flac", "C"));

    QVERIFY(db.reorderItems(id, {c, a, b}));
    const std::vector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.at(0).titleSnapshot, std::string("C"));
    QCOMPARE(items.at(1).titleSnapshot, std::string("A"));
    QCOMPARE(items.at(2).titleSnapshot, std::string("B"));
}

void TestPlaylistDatabase::updateItemFields()
{
    QTemporaryDir dir;
    PlaylistDatabase db("pl-test-4");
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));
    const std::int64_t id = db.createPlaylist("Mix");
    const std::int64_t a = db.addItem(id, makeItem("/a.flac", "A", "orig query"));

    PlaylistItem item = db.items(id).front();
    QCOMPARE(item.status, PlaylistItemStatus::Matched);
    QCOMPARE(item.query, std::string("orig query"));

    item.id = a;
    item.playlistId = id;
    item.comment = "from youtube";
    item.query = "new query";
    item.status = PlaylistItemStatus::Pending;
    QVERIFY(db.updateItem(item));

    const PlaylistItem reloaded = db.items(id).front();
    QCOMPARE(reloaded.comment, std::string("from youtube"));
    QCOMPARE(reloaded.query, std::string("new query"));
    QCOMPARE(reloaded.status, PlaylistItemStatus::Pending);
}

void TestPlaylistDatabase::addedAtRoundTrips()
{
    QTemporaryDir dir;
    PlaylistDatabase db("pl-test-added-at");
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));
    const std::int64_t id = db.createPlaylist("Imported");

    PlaylistItem item = makeItem("/a.flac", "A");
    item.addedAt = 1604954896;
    QVERIFY(db.addItem(id, item) > 0);

    QCOMPARE(db.items(id).front().addedAt, std::int64_t(1604954896));
}

void TestPlaylistDatabase::markItemsMissingKeepsPlaylistRows()
{
    QTemporaryDir dir;
    PlaylistDatabase db("pl-test-missing");
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));
    const std::int64_t id = db.createPlaylist("Mix");
    QVERIFY(db.addItem(id, makeItem("/missing.flac", "Missing")) > 0);
    QVERIFY(db.addItem(id, makeItem("/kept.flac", "Kept")) > 0);

    QCOMPARE(db.markItemsMissing({"/missing.flac"}), 1);

    const std::vector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.size(), std::size_t{2});
    QCOMPARE(items.at(0).trackPath, std::string("/missing.flac"));
    QCOMPARE(items.at(0).status, PlaylistItemStatus::Missing);
    QCOMPARE(items.at(1).trackPath, std::string("/kept.flac"));
    QCOMPARE(items.at(1).status, PlaylistItemStatus::Matched);

    const std::vector<std::string> itemPaths{items.at(0).trackPath, items.at(1).trackPath};
    const std::vector<std::string> kept{items.at(1).trackPath};
    QCOMPARE(db.setItemsScanMissing(kept, true), 1);
    PlaylistItem edited = db.items(id).at(1);
    edited.comment = "Edited while missing";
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
        auto v1 = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(v1.has_value());
        QVERIFY(v1->exec("CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)").has_value());
        QVERIFY(v1->exec("CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
                         "comment TEXT, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL)").has_value());
        QVERIFY(v1->exec("CREATE TABLE playlist_items (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                         "playlist_id INTEGER NOT NULL, ordinal INTEGER NOT NULL, track_path TEXT, "
                         "title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, "
                         "duration_ms INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, "
                         "modified_at INTEGER NOT NULL, comment TEXT, query TEXT, "
                         "status TEXT NOT NULL DEFAULT 'matched', "
                         "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE)").has_value());
        QVERIFY(v1->exec("INSERT INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))").has_value());
    }

    PlaylistDatabase db("pl-test-5");
    QVERIFY(db.open(dbPath.toStdString()));  // migrate() must add the candidates column

    const std::int64_t id = db.createPlaylist("Imported");
    PlaylistItem item = makeItem({}, "Hey Jude");
    item.status = PlaylistItemStatus::MultiMatch;
    item.candidatePaths = {"/a/hey jude.flac", "/b/hey jude.mp3"};
    QVERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).front();
    QCOMPARE(reloaded.status, PlaylistItemStatus::MultiMatch);
    QCOMPARE(reloaded.candidatePaths,
             (std::vector<std::string>{"/a/hey jude.flac", "/b/hey jude.mp3"}));

    // Resolving the pick clears the candidates.
    reloaded.playlistId = id;
    reloaded.trackPath = reloaded.candidatePaths.front();
    reloaded.status = PlaylistItemStatus::Matched;
    reloaded.candidatePaths.clear();
    QVERIFY(db.updateItem(reloaded));
    QCOMPARE(db.items(id).front().candidatePaths, std::vector<std::string>{});
}

void TestPlaylistDatabase::externalIdRoundTripAndV2Migration()
{
    QTemporaryDir dir;
    const QString dbPath = dir.filePath(QStringLiteral("playlists.sqlite"));

    // Build a v2-shaped database (has candidates, lacks external_id) to exercise
    // the v3 ALTER path in migrate().
    {
        auto v2 = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(v2.has_value());
        QVERIFY(v2->exec("CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)").has_value());
        QVERIFY(v2->exec("CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
                         "comment TEXT, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL)").has_value());
        QVERIFY(v2->exec("CREATE TABLE playlist_items (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                         "playlist_id INTEGER NOT NULL, ordinal INTEGER NOT NULL, track_path TEXT, "
                         "title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, "
                         "duration_ms INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, "
                         "modified_at INTEGER NOT NULL, comment TEXT, query TEXT, "
                         "status TEXT NOT NULL DEFAULT 'matched', candidates TEXT, "
                         "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE)").has_value());
        QVERIFY(v2->exec("INSERT INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))").has_value());
        QVERIFY(v2->exec("INSERT INTO schema_migrations(version, applied_at) VALUES(2, datetime('now'))").has_value());
    }

    PlaylistDatabase db("pl-test-extid");
    QVERIFY(db.open(dbPath.toStdString()));  // migrate() must add the external_id column

    const std::int64_t id = db.createPlaylist("Imported");
    PlaylistItem item = makeItem("/a.flac", "Nightcall");
    item.externalId = "youtube:MV_3Dpw";
    QVERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).front();
    QCOMPARE(reloaded.externalId, std::string("youtube:MV_3Dpw"));

    // updateItem round-trips external_id too.
    reloaded.playlistId = id;
    reloaded.externalId = "youtube:changed";
    QVERIFY(db.updateItem(reloaded));
    QCOMPARE(db.items(id).front().externalId, std::string("youtube:changed"));
}

void TestPlaylistDatabase::sourceTextRoundTripAndImmutability()
{
    QTemporaryDir dir;
    PlaylistDatabase db("pl-test-src");
    QVERIFY(db.open(dir.filePath(QStringLiteral("playlists.sqlite")).toStdString()));
    const std::int64_t id = db.createPlaylist("Imported");

    PlaylistItem item = makeItem("/a.flac", "Skinnyman");
    item.sourceText = "Static-X - Skinnyman (Clean)";
    QVERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).front();
    QCOMPARE(reloaded.sourceText, std::string("Static-X - Skinnyman (Clean)"));

    // Replacing the matched track must not drop the original imported string when
    // the caller carries it through (mirrors the edit modal's itemChosen path).
    reloaded.playlistId = id;
    reloaded.trackPath = "/b.flac";
    reloaded.titleSnapshot = "Different Title";
    QVERIFY(db.updateItem(reloaded));

    const PlaylistItem after = db.items(id).front();
    QCOMPARE(after.titleSnapshot, std::string("Different Title"));
    QCOMPARE(after.sourceText, std::string("Static-X - Skinnyman (Clean)"));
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
        PlaylistDatabase db("pl-test-wal-1");
        QVERIFY(db.open(path.toStdString()));
        QVERIFY(db.createPlaylist("Kept") > 0);
    }
    QVERIFY2(!QFileInfo::exists(wal), "closing the last connection checkpoints and removes the WAL");

    PlaylistDatabase db("pl-test-wal-2");
    QVERIFY(db.open(path.toStdString()));
    QVERIFY2(QFileInfo(wal).size() > 0, "the open must leave a WAL frame behind");
    QCOMPARE(db.playlists().size(), std::size_t{1});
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
    PlaylistDatabase db("pl-test-wal-bound");
    QVERIFY(db.open(path.toStdString()));
    const std::int64_t id = db.createPlaylist("Long");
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
        QVERIFY(db.addItem(id, makeItem("/music/" + std::to_string(i) + ".flac", "Song " + std::to_string(i))) > 0);
        mostFrames = std::max(mostFrames, (QFileInfo(wal.fileName()).size() - 32) / frameBytes);
    }

    QVERIFY2(mostFrames < 1100, qPrintable(QStringLiteral("the WAL reached %1 frames").arg(mostFrames)));
    const std::vector<PlaylistItem> items = db.items(id);
    QCOMPARE(items.size(), std::size_t{2000});
    QCOMPARE(items.back().ordinal, 1999);
    QCOMPARE(items.back().trackPath, std::string("/music/1999.flac"));
}

// Claim: an append that is its own transaction waits for another playlist
// writer through the busy handler. A deferred savepoint reads its ordinal
// snapshot first and then fails the write upgrade at once.
void TestPlaylistDatabase::appendWaitsForAnotherWriter()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("playlists.sqlite"));
    const std::string pathStd = path.toStdString();
    PlaylistDatabase db("pl-test-append-wait");
    QVERIFY(db.open(pathStd));
    const std::int64_t id = db.createPlaylist("Mix");
    QVERIFY(id > 0);

    std::atomic_bool holding = false;
    std::atomic_bool release = false;
    std::thread locker([&] {
        PlaylistDatabase lock("pl-test-append-lock");
        if (!lock.open(pathStd) || !lock.beginBatch()) return;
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
    const std::vector<PlaylistItem> rows =
        db.appendItemsWithRows(id, {makeItem("/late.flac", "Late")});
    releaser.join();
    locker.join();

    QCOMPARE(rows.size(), std::size_t{1});
    QCOMPARE(db.items(id).size(), std::size_t{1});
}

QTEST_MAIN(TestPlaylistDatabase)
#include "test_playlist_database.moc"
