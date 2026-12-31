#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "db/PlaylistDatabase.h"
#include "native/BinaryStream.h"
#include "native/Deadline.h"
#include "native/SqliteDb.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

class TestPlaylistDatabase final {
public:
    NT_SUITE(TestPlaylistDatabase)
        NT_CASE(createListRenameDelete)
        NT_CASE(itemOrderingAndRemoval)
        NT_CASE(reorderItems)
        NT_CASE(updateItemFields)
        NT_CASE(addedAtRoundTrips)
        NT_CASE(markItemsMissingKeepsPlaylistRows)
        NT_CASE(candidatesRoundTripAndV1Migration)
        NT_CASE(externalIdRoundTripAndV2Migration)
        NT_CASE(sourceTextRoundTripAndImmutability)
        NT_CASE(openInitializesWalBeforeFirstEdit)
        NT_CASE(concurrentOpenersShareOneMigration)
        NT_CASE(addingItemsKeepsTheWalCheckpointed)
        NT_CASE(appendWaitsForAnotherWriter)
        NT_CASE(removeWaitsForAnotherWriter)
    NT_END_SUITE()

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
    void concurrentOpenersShareOneMigration();
    void addingItemsKeepsTheWalCheckpointed();
    void appendWaitsForAnotherWriter();
    void removeWaitsForAnotherWriter();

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
    nt::TempDir dir;
    PlaylistDatabase db("pl-test-1");
    NT_VERIFY(db.open(dir.filePathString("playlists.sqlite")));

    NT_VERIFY(db.playlists().empty());
    const std::int64_t id = db.createPlaylist("Roadtrip");
    NT_VERIFY(id > 0);

    std::vector<Playlist> all = db.playlists();
    NT_COMPARE(all.size(), std::size_t{1});
    NT_COMPARE(all.front().name, std::string("Roadtrip"));
    NT_COMPARE(all.front().itemCount, 0);
    NT_VERIFY(all.front().createdAt > 0);

    NT_VERIFY(db.renamePlaylist(id, "Roadtrip 2024"));
    NT_COMPARE(db.playlist(id).name, std::string("Roadtrip 2024"));

    NT_VERIFY(db.deletePlaylist(id));
    NT_VERIFY(db.playlists().empty());
}

void TestPlaylistDatabase::itemOrderingAndRemoval()
{
    nt::TempDir dir;
    PlaylistDatabase db("pl-test-2");
    NT_VERIFY(db.open(dir.filePathString("playlists.sqlite")));
    const std::int64_t id = db.createPlaylist("Mix");

    const std::int64_t a = db.addItem(id, makeItem("/a.flac", "A"));
    const std::int64_t b = db.addItem(id, makeItem("/b.flac", "B"));
    db.addItem(id, makeItem("/c.flac", "C"));
    NT_VERIFY(a > 0 && b > 0);

    std::vector<PlaylistItem> items = db.items(id);
    NT_COMPARE(items.size(), std::size_t{3});
    NT_COMPARE(items.at(0).ordinal, 0);
    NT_COMPARE(items.at(1).ordinal, 1);
    NT_COMPARE(items.at(2).ordinal, 2);
    NT_COMPARE(items.at(0).titleSnapshot, std::string("A"));
    NT_COMPARE(db.playlist(id).itemCount, 3); // single-playlist lookup carries the live count
    const auto allPlaylists = db.playlists();
    NT_COMPARE(allPlaylists.front().itemCount, 3);

    // Removing the middle item compacts ordinals to stay contiguous.
    NT_VERIFY(db.removeItem(b));
    items = db.items(id);
    NT_COMPARE(items.size(), std::size_t{2});
    NT_COMPARE(items.at(0).titleSnapshot, std::string("A"));
    NT_COMPARE(items.at(1).titleSnapshot, std::string("C"));
    NT_COMPARE(items.at(0).ordinal, 0);
    NT_COMPARE(items.at(1).ordinal, 1);
}

void TestPlaylistDatabase::reorderItems()
{
    nt::TempDir dir;
    PlaylistDatabase db("pl-test-3");
    NT_VERIFY(db.open(dir.filePathString("playlists.sqlite")));
    const std::int64_t id = db.createPlaylist("Mix");
    const std::int64_t a = db.addItem(id, makeItem("/a.flac", "A"));
    const std::int64_t b = db.addItem(id, makeItem("/b.flac", "B"));
    const std::int64_t c = db.addItem(id, makeItem("/c.flac", "C"));

    NT_VERIFY(db.reorderItems(id, {c, a, b}));
    const std::vector<PlaylistItem> items = db.items(id);
    NT_COMPARE(items.at(0).titleSnapshot, std::string("C"));
    NT_COMPARE(items.at(1).titleSnapshot, std::string("A"));
    NT_COMPARE(items.at(2).titleSnapshot, std::string("B"));
}

void TestPlaylistDatabase::updateItemFields()
{
    nt::TempDir dir;
    PlaylistDatabase db("pl-test-4");
    NT_VERIFY(db.open(dir.filePathString("playlists.sqlite")));
    const std::int64_t id = db.createPlaylist("Mix");
    const std::int64_t a = db.addItem(id, makeItem("/a.flac", "A", "orig query"));

    PlaylistItem item = db.items(id).front();
    NT_COMPARE(item.status, PlaylistItemStatus::Matched);
    NT_COMPARE(item.query, std::string("orig query"));

    item.id = a;
    item.playlistId = id;
    item.comment = "from youtube";
    item.query = "new query";
    item.status = PlaylistItemStatus::Pending;
    NT_VERIFY(db.updateItem(item));

    const PlaylistItem reloaded = db.items(id).front();
    NT_COMPARE(reloaded.comment, std::string("from youtube"));
    NT_COMPARE(reloaded.query, std::string("new query"));
    NT_COMPARE(reloaded.status, PlaylistItemStatus::Pending);
}

void TestPlaylistDatabase::addedAtRoundTrips()
{
    nt::TempDir dir;
    PlaylistDatabase db("pl-test-added-at");
    NT_VERIFY(db.open(dir.filePathString("playlists.sqlite")));
    const std::int64_t id = db.createPlaylist("Imported");

    PlaylistItem item = makeItem("/a.flac", "A");
    item.addedAt = 1604954896;
    NT_VERIFY(db.addItem(id, item) > 0);

    const auto reloadedItems = db.items(id);
    NT_COMPARE(reloadedItems.front().addedAt, std::int64_t{1604954896});
}

void TestPlaylistDatabase::markItemsMissingKeepsPlaylistRows()
{
    nt::TempDir dir;
    PlaylistDatabase db("pl-test-missing");
    NT_VERIFY(db.open(dir.filePathString("playlists.sqlite")));
    const std::int64_t id = db.createPlaylist("Mix");
    NT_VERIFY(db.addItem(id, makeItem("/missing.flac", "Missing")) > 0);
    NT_VERIFY(db.addItem(id, makeItem("/kept.flac", "Kept")) > 0);

    NT_COMPARE(db.markItemsMissing({"/missing.flac"}), 1);

    const std::vector<PlaylistItem> items = db.items(id);
    NT_COMPARE(items.size(), std::size_t{2});
    NT_COMPARE(items.at(0).trackPath, std::string("/missing.flac"));
    NT_COMPARE(items.at(0).status, PlaylistItemStatus::Missing);
    NT_COMPARE(items.at(1).trackPath, std::string("/kept.flac"));
    NT_COMPARE(items.at(1).status, PlaylistItemStatus::Matched);

    const std::vector<std::string> itemPaths{items.at(0).trackPath, items.at(1).trackPath};
    const std::vector<std::string> kept{items.at(1).trackPath};
    NT_COMPARE(db.setItemsScanMissing(kept, true), 1);
    PlaylistItem edited = db.items(id).at(1);
    edited.comment = "Edited while missing";
    NT_VERIFY(db.updateItem(edited));
    NT_COMPARE(db.setItemsScanMissing(itemPaths, false), 1);
    const auto afterClear = db.items(id);
    NT_COMPARE(afterClear.at(1).comment, edited.comment);
    NT_COMPARE(afterClear.at(0).status, PlaylistItemStatus::Missing);
    NT_COMPARE(afterClear.at(1).status, PlaylistItemStatus::Matched);

    NT_COMPARE(db.setItemsScanMissing(kept, true), 1);
    NT_COMPARE(db.markItemsMissing(kept), 1);
    NT_COMPARE(db.setItemsScanMissing(itemPaths, false), 0);
    const auto afterMark = db.items(id);
    NT_COMPARE(afterMark.at(1).status, PlaylistItemStatus::Missing);
}

void TestPlaylistDatabase::candidatesRoundTripAndV1Migration()
{
    nt::TempDir dir;
    const std::filesystem::path dbPath = dir.filePath("playlists.sqlite");

    // Build a v1-shaped database (no candidates column) to exercise the ALTER
    // path in migrate(), not just the fresh CREATE.
    {
        auto v1 = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(v1.has_value());
        NT_VERIFY(v1->exec("CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)").has_value());
        NT_VERIFY(v1->exec("CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
                           "comment TEXT, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL)").has_value());
        NT_VERIFY(v1->exec("CREATE TABLE playlist_items (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                           "playlist_id INTEGER NOT NULL, ordinal INTEGER NOT NULL, track_path TEXT, "
                           "title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, "
                           "duration_ms INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, "
                           "modified_at INTEGER NOT NULL, comment TEXT, query TEXT, "
                           "status TEXT NOT NULL DEFAULT 'matched', "
                           "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE)").has_value());
        NT_VERIFY(v1->exec("INSERT INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))").has_value());
    }

    PlaylistDatabase db("pl-test-5");
    NT_VERIFY(db.open(dbPath.string())); // migrate() must add the candidates column

    const std::int64_t id = db.createPlaylist("Imported");
    PlaylistItem item = makeItem({}, "Hey Jude");
    item.status = PlaylistItemStatus::MultiMatch;
    item.candidatePaths = {"/a/hey jude.flac", "/b/hey jude.mp3"};
    NT_VERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).front();
    NT_COMPARE(reloaded.status, PlaylistItemStatus::MultiMatch);
    NT_COMPARE(reloaded.candidatePaths,
        (std::vector<std::string>{"/a/hey jude.flac", "/b/hey jude.mp3"}));

    // Resolving the pick clears the candidates.
    reloaded.playlistId = id;
    reloaded.trackPath = reloaded.candidatePaths.front();
    reloaded.status = PlaylistItemStatus::Matched;
    reloaded.candidatePaths.clear();
    NT_VERIFY(db.updateItem(reloaded));
    const auto clearedItems = db.items(id);
    NT_COMPARE(clearedItems.front().candidatePaths, std::vector<std::string>{});
}

void TestPlaylistDatabase::externalIdRoundTripAndV2Migration()
{
    nt::TempDir dir;
    const std::filesystem::path dbPath = dir.filePath("playlists.sqlite");

    // Build a v2-shaped database (has candidates, lacks external_id) to exercise
    // the v3 ALTER path in migrate().
    {
        auto v2 = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(v2.has_value());
        NT_VERIFY(v2->exec("CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)").has_value());
        NT_VERIFY(v2->exec("CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
                           "comment TEXT, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL)").has_value());
        NT_VERIFY(v2->exec("CREATE TABLE playlist_items (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                           "playlist_id INTEGER NOT NULL, ordinal INTEGER NOT NULL, track_path TEXT, "
                           "title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, "
                           "duration_ms INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, "
                           "modified_at INTEGER NOT NULL, comment TEXT, query TEXT, "
                           "status TEXT NOT NULL DEFAULT 'matched', candidates TEXT, "
                           "FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE)").has_value());
        NT_VERIFY(v2->exec("INSERT INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))").has_value());
        NT_VERIFY(v2->exec("INSERT INTO schema_migrations(version, applied_at) VALUES(2, datetime('now'))").has_value());
    }

    PlaylistDatabase db("pl-test-extid");
    NT_VERIFY(db.open(dbPath.string())); // migrate() must add the external_id column

    const std::int64_t id = db.createPlaylist("Imported");
    PlaylistItem item = makeItem("/a.flac", "Nightcall");
    item.externalId = "youtube:MV_3Dpw";
    NT_VERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).front();
    NT_COMPARE(reloaded.externalId, std::string("youtube:MV_3Dpw"));

    // updateItem round-trips external_id too.
    reloaded.playlistId = id;
    reloaded.externalId = "youtube:changed";
    NT_VERIFY(db.updateItem(reloaded));
    const auto updatedItems = db.items(id);
    NT_COMPARE(updatedItems.front().externalId, std::string("youtube:changed"));
}

void TestPlaylistDatabase::sourceTextRoundTripAndImmutability()
{
    nt::TempDir dir;
    PlaylistDatabase db("pl-test-src");
    NT_VERIFY(db.open(dir.filePathString("playlists.sqlite")));
    const std::int64_t id = db.createPlaylist("Imported");

    PlaylistItem item = makeItem("/a.flac", "Skinnyman");
    item.sourceText = "Static-X - Skinnyman (Clean)";
    NT_VERIFY(db.addItem(id, item) > 0);

    PlaylistItem reloaded = db.items(id).front();
    NT_COMPARE(reloaded.sourceText, std::string("Static-X - Skinnyman (Clean)"));

    // Replacing the matched track must not drop the original imported string when
    // the caller carries it through (mirrors the edit modal's itemChosen path).
    reloaded.playlistId = id;
    reloaded.trackPath = "/b.flac";
    reloaded.titleSnapshot = "Different Title";
    NT_VERIFY(db.updateItem(reloaded));

    const PlaylistItem after = db.items(id).front();
    NT_COMPARE(after.titleSnapshot, std::string("Different Title"));
    NT_COMPARE(after.sourceText, std::string("Static-X - Skinnyman (Clean)"));
}

// Claim: connections that open the same new or older store together all
// succeed, because one migrates it while the others wait.
void TestPlaylistDatabase::concurrentOpenersShareOneMigration()
{
    const auto openTogether = [](const std::string &path) {
        std::vector<std::string> errors(6);
        std::vector<std::thread> threads;
        for (std::size_t i = 0; i < errors.size(); ++i) {
            threads.emplace_back([&errors, &path, i] {
                PlaylistDatabase db("pl-test-together-" + std::to_string(i));
                if (!db.open(path)) errors[i] = db.lastError();
            });
        }
        for (std::thread &thread : threads) thread.join();
        std::erase(errors, std::string());
        return errors;
    };
    for (int round = 0; round < 10; ++round) {
        nt::TempDir dir;
        const std::string path = dir.filePathString("playlists.sqlite");
        NT_COMPARE(openTogether(path), std::vector<std::string>{});

        auto raw = muzaiten::native::SqliteDb::open(std::filesystem::path(path));
        NT_VERIFY(raw.has_value());
        NT_VERIFY(raw->exec("DELETE FROM schema_migrations WHERE version > 3").has_value());
        raw->close();
        NT_COMPARE(openTogether(path), std::vector<std::string>{});
    }
}

// Claim: opening a current store leaves a WAL frame behind, so the session's
// first playlist edit appends to a live WAL instead of starting one (which
// syncs the WAL header and its directory on the editing thread). Rejects an
// open whose migration commits no frame and leaves the WAL empty.
void TestPlaylistDatabase::openInitializesWalBeforeFirstEdit()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("playlists.sqlite");
    const std::filesystem::path wal = path + "-wal";
    {
        PlaylistDatabase db("pl-test-wal-1");
        NT_VERIFY(db.open(path));
        NT_VERIFY(db.createPlaylist("Kept") > 0);
    }
    NT_VERIFY2(!nt::fileExists(wal), "closing the last connection checkpoints and removes the WAL");

    PlaylistDatabase db("pl-test-wal-2");
    NT_VERIFY(db.open(path));
    const auto walSz = nt::fileSize(wal);
    NT_VERIFY2(walSz.has_value() && *walSz > 0, "the open must leave a WAL frame behind");
    NT_COMPARE(db.playlists().size(), std::size_t{1});
}

// Claim: appending 2,000 items keeps the WAL near SQLite's automatic
// checkpoint threshold of 1,000 frames, because each addition finishes its
// read before it writes. Rejects an addItem whose ordinal SELECT stays active
// across its INSERT and commit: the connection then never leaves its read
// transaction, no checkpoint runs, and the WAL grows with every item (three
// frames each) until the store closes.
void TestPlaylistDatabase::addingItemsKeepsTheWalCheckpointed()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("playlists.sqlite");
    PlaylistDatabase db("pl-test-wal-bound");
    NT_VERIFY(db.open(path));
    const std::int64_t id = db.createPlaylist("Long");
    NT_VERIFY(id > 0);

    const std::filesystem::path walPath = path + "-wal";
    const auto headerBytes = nt::readFileBytes(walPath);
    NT_VERIFY(headerBytes.has_value() && headerBytes->size() >= 32);
    // The WAL header stores the page size at offset 8; each frame is a page
    // plus a 24-byte frame header.
    const std::int64_t frameBytes = static_cast<std::int64_t>(muzaiten::native::readBe32(headerBytes->data() + 8)) + 24;
    std::int64_t mostFrames = 0;
    for (int i = 0; i < 2000; ++i) {
        NT_VERIFY(db.addItem(id, makeItem("/music/" + std::to_string(i) + ".flac", "Song " + std::to_string(i))) > 0);
        const auto sz = nt::fileSize(walPath).value_or(0);
        const std::int64_t frames = sz >= 32 ? static_cast<std::int64_t>(sz - 32) / frameBytes : 0;
        mostFrames = std::max(mostFrames, frames);
    }

    NT_VERIFY2(mostFrames < 1100, "the WAL reached " + std::to_string(mostFrames) + " frames");
    const std::vector<PlaylistItem> items = db.items(id);
    NT_COMPARE(items.size(), std::size_t{2000});
    NT_COMPARE(items.back().ordinal, 1999);
    NT_COMPARE(items.back().trackPath, std::string("/music/1999.flac"));
}

// Claim: an append that is its own transaction waits for another playlist
// writer through the busy handler. A deferred savepoint reads its ordinal
// snapshot first and then fails the write upgrade at once.
void TestPlaylistDatabase::appendWaitsForAnotherWriter()
{
    nt::TempDir dir;
    const std::string pathStd = dir.filePathString("playlists.sqlite");
    PlaylistDatabase db("pl-test-append-wait");
    NT_VERIFY(db.open(pathStd));
    const std::int64_t id = db.createPlaylist("Mix");
    NT_VERIFY(id > 0);

    std::atomic_bool holding = false;
    std::atomic_bool release = false;
    std::thread locker([&] {
        PlaylistDatabase lock("pl-test-append-lock");
        if (!lock.open(pathStd) || !lock.beginBatch()) return;
        holding = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        lock.commitBatch();
    });
    muzaiten::native::ElapsedTimer started;
    started.start();
    while (!holding && started.elapsedMs() < 5000) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    NT_VERIFY(holding.load());

    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        release = true;
    });
    const std::vector<PlaylistItem> rows =
        db.appendItemsWithRows(id, {makeItem("/late.flac", "Late")});
    releaser.join();
    locker.join();

    NT_COMPARE(rows.size(), std::size_t{1});
    NT_COMPARE(db.items(id).size(), std::size_t{1});
}

// Claim: removing an item outside a batch waits for a writer on another
// connection, such as a drop import. Rejects a removal that reads first and
// then fails at once with "database is locked".
void TestPlaylistDatabase::removeWaitsForAnotherWriter()
{
    nt::TempDir dir;
    const std::string pathStd = dir.filePathString("playlists.sqlite");
    PlaylistDatabase db("pl-test-remove-wait");
    NT_VERIFY(db.open(pathStd));
    const std::int64_t id = db.createPlaylist("Mix");
    const std::int64_t first = db.addItem(id, makeItem("/a.flac", "A"));
    const std::int64_t second = db.addItem(id, makeItem("/b.flac", "B"));
    NT_VERIFY(first > 0 && second > 0);

    std::atomic_bool holding = false;
    std::thread locker([&] {
        PlaylistDatabase lock("pl-test-remove-lock");
        if (!lock.open(pathStd) || !lock.beginBatch()) return;
        lock.createPlaylist("Import");
        holding = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        lock.commitBatch();
    });
    muzaiten::native::ElapsedTimer started;
    started.start();
    while (!holding && started.elapsedMs() < 5000) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool removed = db.removeItem(first);
    const std::string error = db.lastError();
    locker.join();

    NT_VERIFY(holding.load());
    NT_VERIFY2(removed, error);
    const std::vector<PlaylistItem> items = db.items(id);
    NT_COMPARE(items.size(), std::size_t{1});
    NT_COMPARE(items.front().id, second);
    NT_COMPARE(items.front().ordinal, 0);

    // Inside a batch the removal joins the open transaction.
    NT_VERIFY(db.beginBatch());
    NT_VERIFY2(db.removeItem(second), db.lastError());
    db.rollbackBatch();
    NT_COMPARE(db.items(id).size(), std::size_t{1});
}

NT_MAIN(TestPlaylistDatabase)
