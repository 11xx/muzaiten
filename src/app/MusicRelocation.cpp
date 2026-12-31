#include "app/MusicRelocation.h"

#include "db/Schema.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "scanner/DirectoryWalker.h"
#include "scanner/TagReader.h"

#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace MusicRelocation {
namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;
using muzaiten::native::Json;
using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteTransaction;
using Failure = std::unexpected<std::string>;
using Moves = std::unordered_map<std::string, std::string>;

// Two readers can round the length of one file differently.
constexpr std::int64_t lengthToleranceMs = 1000;

struct Known {
    std::string title, artist, album, recording;
    std::int64_t durationMs = 0, size = 0, mtime = 0;
    int track = 0, disc = 0;
    bool tagsRead = false;
};

struct Added {
    std::optional<std::string> rating; // an empty text is a cleared rating
    std::optional<std::string> flags;
};

std::expected<SqliteDb, std::string> openStore(const std::string &path, bool readOnly)
{
    SqliteOpenOptions options;
    options.readOnly = readOnly;
    options.createIfMissing = false;
    options.walMode = false;
    return SqliteDb::open(path, options);
}

bool below(std::string_view path, std::string_view folder)
{
    return path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/';
}

// Rows of `sql` with the two bounds of all paths below a folder as ?1 and ?2.
std::expected<void, std::string> eachBelow(const SqliteDb &db, const std::string &sql, const std::string &folder,
    const std::function<void(const nj::SqliteStmt &)> &row)
{
    auto statement = db.prepare(sql);
    if (!statement) return Failure(statement.error());
    statement->bind(1, std::string_view(folder + "/"));
    statement->bind(2, std::string_view(folder + "0")); // the character after a slash
    for (;;) {
        const auto more = statement->step();
        if (!more) return Failure(more.error());
        if (!*more) return {};
        row(*statement);
    }
}

std::string plain(std::string_view text) { return nj::toLowerAscii(nj::trimUnicode(text)); }

// Without tags the title comes from the file name and the artist reads as
// unknown, which says nothing about what is inside.
bool tagged(const Known &song)
{
    return !song.title.empty() && !song.artist.empty() && song.artist != "[unknown artist]";
}

std::string tagKey(const Known &song)
{
    return std::format("{}\x1f{}\x1f{}\x1f{}\x1f{}", plain(song.artist), plain(song.title), plain(song.album), song.disc, song.track);
}

std::optional<Known> readFile(const std::string &path)
{
    const auto track = TagReader().read(path);
    if (!track.scanError.empty()) return std::nullopt;
    return Known{track.title, track.artistName, track.albumTitle, track.musicBrainz.recordingId, track.durationMs,
                 track.fileSize, track.fileMtime, track.trackNumber, track.discNumber, true};
}

// Why the file may hold another song, or nothing when it is the same one.
std::string difference(const Known &song, const Known &file, bool sameName)
{
    if (song.durationMs > 0 && file.durationMs > 0) {
        if (std::abs(song.durationMs - file.durationMs) > lengthToleranceMs) return "the file has another length";
    } else if (song.size != file.size) {
        return "the length is unknown";
    }
    if (!song.recording.empty() && !file.recording.empty())
        return song.recording == file.recording ? "" : "the file is another recording";
    if (!tagged(song)) return sameName && song.size == file.size ? "" : "the song has no tags to compare";
    if (plain(song.title) != plain(file.title) || plain(song.artist) != plain(file.artist)
        || plain(song.album) != plain(file.album))
        return "the file has other tags";
    return {};
}

std::string codeOf(const Plan &plan)
{
    muzaiten::native::Sha256Hasher hash;
    const auto add = [&hash](const std::string &text) { hash.update(std::string_view(std::format("{}:{}", text.size(), text))); };
    add(plan.from);
    add(plan.to);
    for (const auto &song : plan.songs) {
        if (!song.moves()) continue;
        add(song.from);
        add(song.to);
    }
    return hash.finalizeHex().substr(0, 12);
}

// The text columns that hold the path of a song.
struct Place {
    std::string_view table, column;
};
constexpr Place historyPlaces[]{
    {"listens", "path"}, {"play_events", "track_path"}, {"play_events", "previous_track_path"},
    {"rating_events", "track_path"}, {"rating_events", "playing_track_path"}, {"queue_removals", "track_path"},
    {"radio_picks", "track_path"}, {"imported_listens", "matched_track_path"},
    {"playcount_baselines", "matched_track_path"},
};
constexpr Place historyJson[]{{"listens", "track_json"}, {"play_events", "track_json"}, {"rating_events", "track_json"}};
constexpr Place playlistPlaces[]{{"playlist_items", "track_path"}};
constexpr Place playlistJson[]{{"playlist_items", "candidates"}};
// One row per song. Tracks are handled apart, because their rows hold more.
constexpr Place libraryKeys[]{
    {"user_track_ratings", "track_path"}, {"user_track_flags", "track_path"}, {"pending_track_rating_writes", "track_path"}};
constexpr Place libraryPlaces[]{
    {"content_group_pins", "pinned_path"}, {"playlist_tracks", "track_path"}, {"artwork", "source_path"}};

std::expected<void, std::string> runAll(SqliteDb &db, const std::vector<std::string> &statements)
{
    for (const auto &sql : statements) {
        if (auto done = db.exec(sql); !done) return done;
    }
    return {};
}

std::expected<void, std::string> listMoves(SqliteDb &db, const Plan &plan)
{
    if (auto made = db.exec("CREATE TEMP TABLE moved(old TEXT PRIMARY KEY, new TEXT NOT NULL UNIQUE, dir TEXT NOT NULL, "
                            "name TEXT NOT NULL) WITHOUT ROWID"); !made) return made;
    auto insert = db.prepare("INSERT INTO moved VALUES(?1, ?2, ?3, ?4)");
    if (!insert) return Failure(insert.error());
    for (const auto &song : plan.songs) {
        if (!song.moves()) continue;
        const fs::path target(song.to);
        insert->resetAndClear();
        insert->bind(1, std::string_view(song.from));
        insert->bind(2, std::string_view(song.to));
        insert->bind(3, std::string_view(target.parent_path().string()));
        insert->bind(4, std::string_view(target.filename().string()));
        if (auto done = insert->exec(); !done) return done;
    }
    return {};
}

std::string movePath(const Place &place)
{
    return std::format("UPDATE {0} SET {1} = (SELECT new FROM moved WHERE old = {0}.{1}) WHERE {1} IN (SELECT old FROM moved)",
                       place.table, place.column);
}

// Replaces song paths wherever they appear as a value, with the directory and
// file name beside them.
bool movePaths(Json &value, const Moves &moves)
{
    bool changed = false;
    if (value.is_object()) {
        if (const auto *path = nj::findField(value, "path"); path != nullptr && path->is_string()) {
            if (const auto found = moves.find(path->get<std::string>()); found != moves.end()) {
                const fs::path target(found->second);
                if (nj::hasField(value, "parentDir")) value["parentDir"] = target.parent_path().string();
                if (nj::hasField(value, "filename")) value["filename"] = target.filename().string();
            }
        }
    }
    if (value.is_structured()) {
        for (auto &part : value) changed = movePaths(part, moves) || changed;
    } else if (value.is_string()) {
        if (const auto found = moves.find(value.get<std::string>()); found != moves.end()) {
            value = found->second;
            changed = true;
        }
    }
    return changed;
}

std::expected<void, std::string> moveJson(SqliteDb &db, const Place &place, const Moves &moves)
{
    if (!db.tableHasColumn(place.table, place.column)) return {};
    std::vector<std::int64_t> rows;
    // Text that cannot hold a moved path is skipped before it is parsed.
    auto list = db.prepare(std::format("SELECT rowid FROM {} WHERE {} LIKE '%/%'", place.table, place.column));
    if (!list) return Failure(list.error());
    for (;;) {
        const auto more = list->step();
        if (!more) return Failure(more.error());
        if (!*more) break;
        rows.push_back(list->columnInt64(0));
    }
    auto read = db.prepare(std::format("SELECT {} FROM {} WHERE rowid = ?1", place.column, place.table));
    auto write = db.prepare(std::format("UPDATE {} SET {} = ?2 WHERE rowid = ?1", place.table, place.column));
    if (!read || !write) return Failure("cannot read the stored songs");
    for (const auto row : rows) {
        read->resetAndClear();
        read->bind(1, row);
        const auto found = read->step();
        if (!found) return Failure(found.error());
        const auto text = read->columnText(0);
        if (text.empty() || (text.front() != '{' && text.front() != '[')) continue;
        auto value = nj::parseJson(text);
        if (!value || !movePaths(*value, moves)) continue;
        write->resetAndClear();
        write->bind(1, row);
        write->bind(2, std::string_view(nj::dumpJsonSafe(*value)));
        if (auto done = write->exec(); !done) return done;
    }
    return {};
}

std::optional<std::string> movedFolder(const std::string &path, const Plan &plan)
{
    if (path != plan.from && !below(path, plan.from)) return std::nullopt;
    auto target = plan.to + path.substr(plan.from.size());
    std::error_code ec;
    if (!fs::is_directory(target, ec)) return std::nullopt;
    return target;
}

// Settings that name folders: a list in JSON, or one path.
std::expected<void, std::string> moveFolderSettings(SqliteDb &db, std::string_view table, const Plan &plan)
{
    for (const std::string_view key : {"scan.excludedDirectories", "mpd.musicDirectory"}) {
        auto read = db.prepare(std::format("SELECT value FROM {} WHERE key = ?1", table));
        if (!read) return Failure(read.error());
        read->bind(1, key);
        const auto found = read->step();
        if (!found) return Failure(found.error());
        if (!*found) continue;
        auto text = read->columnText(0);
        const auto before = text;
        read->reset();
        if (auto list = nj::parseJson(text); list && list->is_array()) {
            for (auto &one : *list) {
                if (!one.is_string()) continue;
                if (const auto moved = movedFolder(one.get<std::string>(), plan)) one = *moved;
            }
            text = nj::dumpJsonSafe(*list);
        } else if (const auto moved = movedFolder(text, plan)) {
            text = *moved;
        }
        if (text == before) continue;
        auto write = db.prepare(std::format("UPDATE {} SET value = ?2 WHERE key = ?1", table));
        if (!write) return Failure(write.error());
        write->bind(1, key);
        write->bind(2, std::string_view(text));
        if (auto done = write->exec(); !done) return done;
    }
    return {};
}

std::expected<void, std::string> moveScanRoots(SqliteDb &db, const Plan &plan)
{
    struct Root {
        std::int64_t id;
        std::string path;
    };
    std::vector<Root> roots;
    auto list = db.prepare("SELECT id, path FROM scan_roots ORDER BY id");
    if (!list) return Failure(list.error());
    for (;;) {
        const auto more = list->step();
        if (!more) return Failure(more.error());
        if (!*more) break;
        roots.push_back({list->columnInt64(0), list->columnText(1)});
    }
    std::set<std::string> known;
    for (const auto &root : roots) known.insert(root.path);
    for (const auto &root : roots) {
        const auto target = movedFolder(root.path, plan);
        if (!target) continue;
        const bool twice = !known.insert(*target).second;
        auto change = db.prepare(twice ? "DELETE FROM scan_roots WHERE id = ?1"
                                       : "UPDATE scan_roots SET path = ?2, updated_at = datetime('now') WHERE id = ?1");
        if (!change) return Failure(change.error());
        change->bind(1, root.id);
        if (!twice) change->bind(2, std::string_view(*target));
        if (auto done = change->exec(); !done) return done;
        known.erase(root.path);
    }
    // A folder that was part of a source can now lie outside all of them.
    const auto covers = [](const std::string &root, const std::string &folder) { return folder == root || below(folder, root); };
    if (std::ranges::none_of(roots, [&](const Root &root) { return below(plan.from, root.path); })
        || std::ranges::any_of(known, [&](const std::string &root) { return covers(root, plan.to) || below(root, plan.to); })) return {};
    auto add = db.prepare("INSERT INTO scan_roots(path, name, scan_enabled, library_enabled, created_at, updated_at) "
                          "VALUES(?1, ?2, 1, 1, datetime('now'), datetime('now'))");
    if (!add) return Failure(add.error());
    add->bind(1, std::string_view(plan.to));
    add->bind(2, std::string_view(fs::path(plan.to).filename().string()));
    return add->exec();
}

// A song that did not move and whose old file is gone reads as missing, as after a scan.
std::expected<void, std::string> markMissing(SqliteDb &db, const Plan &plan)
{
    auto mark = db.prepare("UPDATE tracks SET missing = 1, missing_since = datetime('now') WHERE path = ?1 AND missing = 0");
    if (!mark) return Failure(mark.error());
    for (const auto &song : plan.songs) {
        std::error_code ec;
        if (song.moves() || fs::exists(song.from, ec) || ec) continue;
        mark->resetAndClear();
        mark->bind(1, std::string_view(song.from));
        if (auto done = mark->exec(); !done) return done;
    }
    return {};
}

std::expected<void, std::string> change(const std::string &path, const Plan &plan,
    const std::function<std::expected<void, std::string>(SqliteDb &)> &work)
{
    std::error_code ec;
    if (!fs::exists(path, ec)) return {};
    auto db = openStore(path, false);
    if (!db) return Failure(db.error());
    if (auto listed = listMoves(*db, plan); !listed) return listed;
    auto transaction = SqliteTransaction::begin(*db);
    if (!transaction) return Failure(transaction.error());
    if (auto done = work(*db); !done) return done;
    return transaction->commit();
}

std::expected<std::string, std::string> folderPath(const fs::path &folder)
{
    // The stores hold paths as the scanner saw them, so links stay as they are.
    if (!folder.is_absolute()) return Failure("give both folders as absolute paths");
    auto text = folder.lexically_normal().string();
    while (text.size() > 1 && text.back() == '/') text.pop_back();
    if (text == "/") return Failure("choose a folder below the top of the file system");
    return text;
}

} // namespace

std::int64_t Plan::count(Verdict verdict) const
{
    return std::ranges::count(songs, verdict, &Song::verdict);
}

std::expected<Plan, std::string> plan(const StoreGeneration &generation, const fs::path &from, const fs::path &to,
    const std::function<void(std::size_t, std::size_t)> &progress)
{
    if (generation.selectedHistory())
        return Failure("this library uses Core storage, which follows moved files by itself. Add the new folder and scan it");
    Plan plan;
    if (auto folder = folderPath(from)) plan.from = *folder;
    else return Failure(folder.error());
    if (auto folder = folderPath(to)) plan.to = *folder;
    else return Failure(folder.error());
    if (plan.from == plan.to) return Failure("both folders are the same");
    std::error_code ec;
    if (!fs::is_directory(plan.to, ec)) return Failure(std::format("{} is not a folder", plan.to));
    plan.oldFolderExists = fs::is_directory(plan.from, ec);

    auto library = openStore(generation.library(false).path(), true);
    if (!library) return Failure("this profile has no library");
    if (auto version = library->prepare("SELECT MAX(version) FROM schema_migrations");
        !version || !version->step().value_or(false) || version->columnInt(0) != Schema::currentVersion)
        return Failure("open the player once with this version first, so that it can bring the library up to date");

    std::map<std::string, Known> songs;
    auto read = eachBelow(*library,
        "SELECT path, title, artist_name, album_title, musicbrainz_recording_id, duration_ms, file_size, file_mtime, "
        "track_number, disc_number, metadata_scanned FROM tracks WHERE path > ?1 AND path < ?2", plan.from,
        [&](const nj::SqliteStmt &row) {
            const auto path = row.columnText(0);
            if (below(path, plan.to)) return; // the new folder lies inside the old one
            songs.emplace(path, Known{row.columnText(1), row.columnText(2), row.columnText(3), row.columnText(4),
                                      row.columnInt64(5), row.columnInt64(6), row.columnInt64(7), row.columnInt(8),
                                      row.columnInt(9), row.columnInt(10) != 0});
        });
    if (!read) return Failure(read.error());
    std::unordered_map<std::string, Added> added;
    for (const auto &folder : {plan.from, plan.to}) {
        if (auto done = eachBelow(*library, "SELECT track_path, IFNULL(rating_0_100, '') FROM user_track_ratings "
                "WHERE track_path > ?1 AND track_path < ?2", folder,
                [&](const auto &row) { added[row.columnText(0)].rating = row.columnText(1); }); !done)
            return Failure(done.error());
        if (auto done = eachBelow(*library, "SELECT track_path, never_radio || ' ' || no_learn FROM user_track_flags "
                "WHERE track_path > ?1 AND track_path < ?2", folder,
                [&](const auto &row) { added[row.columnText(0)].flags = row.columnText(1); }); !done)
            return Failure(done.error());
    }

    // Songs that were cleared from the library after an earlier move still have
    // ratings, playlist places and plays, and their tags are in the history.
    std::set<std::string> forgotten;
    const auto remember = [&](const std::string &path, Known song) {
        if (songs.contains(path) || below(path, plan.to)) return;
        songs.emplace(path, std::move(song));
        forgotten.insert(path);
    };
    if (auto history = openStore(generation.history(false).path(), true)) {
        for (const std::string_view table : {"rating_events", "play_events"}) {
            auto told = eachBelow(*history, std::format("SELECT track_path, track_json FROM {} WHERE track_path > ?1 "
                "AND track_path < ?2 ORDER BY id DESC", table), plan.from, [&](const nj::SqliteStmt &row) {
                    const auto path = row.columnText(0);
                    if (songs.contains(path)) return;
                    const auto track = nj::parseJson(row.columnTextView(1));
                    if (!track || !track->is_object()) return;
                    remember(path, {nj::getString(*track, "title"), nj::getString(*track, "artist"), nj::getString(*track, "album"),
                                    {}, nj::getInt64(*track, "durationMs"), 0, 0, 0, 0, true});
                });
            if (!told) return Failure(told.error());
        }
    }
    if (auto playlists = openStore(generation.playlists(false).path(), true)) {
        auto told = eachBelow(*playlists, "SELECT track_path, title_snapshot, artist_snapshot, album_snapshot, duration_ms "
            "FROM playlist_items WHERE track_path > ?1 AND track_path < ?2", plan.from, [&](const nj::SqliteStmt &row) {
                remember(row.columnText(0), {row.columnText(1), row.columnText(2), row.columnText(3), {}, row.columnInt64(4),
                                             0, 0, 0, 0, true});
            });
        if (!told) return Failure(told.error());
    }
    for (const auto &[path, mine] : added) {
        if (below(path, plan.from)) remember(path, {});
    }
    if (songs.empty()) return Failure(std::format("the library has no songs in {}", plan.from));

    std::unordered_map<std::string, Song *> byOldPath;
    plan.songs.reserve(songs.size());
    for (const auto &[path, song] : songs) plan.songs.push_back({.from = path, .to = {}, .reason = {}});
    for (auto &song : plan.songs) byOldPath[song.from] = &song;

    // First the same place below the new folder.
    std::set<std::string> taken;
    std::vector<Song *> absent;
    std::size_t done = 0;
    for (auto &song : plan.songs) {
        if (progress) progress(done++, plan.songs.size());
        const auto &known = songs.at(song.from);
        const auto target = plan.to + song.from.substr(plan.from.size());
        struct stat info {};
        if (::stat(target.c_str(), &info) != 0) {
            song.reason = "there is no such file in the new folder";
            absent.push_back(&song);
            continue;
        }
        song.verdict = Verdict::Doubtful;
        if (below(target, plan.from)) {
            song.reason = "its new place lies inside the old folder";
            continue;
        }
        if (!S_ISREG(info.st_mode)) {
            song.reason = "something else has its place";
            continue;
        }
        if (info.st_size != known.size || info.st_mtim.tv_sec != known.mtime) {
            if (!known.tagsRead) {
                song.reason = "the player has not read its tags yet";
                continue;
            }
            const auto file = readFile(target);
            song.reason = file ? difference(known, *file, true) : "the file cannot be read as audio";
            if (!song.reason.empty()) continue;
        }
        song.verdict = Verdict::SamePlace;
        song.to = target;
        taken.insert(target);
    }

    // Then a new name, by tags and length. It has to be the only candidate from both sides.
    if (!absent.empty()) {
        std::unordered_map<std::string, std::vector<std::pair<std::string, Known>>> files;
        for (const auto &found : DirectoryWalker({}).enumerate(plan.to)) {
            if (taken.contains(found.path) || below(found.path, plan.from)) continue;
            auto file = readFile(found.path);
            if (file && tagged(*file)) files[tagKey(*file)].emplace_back(found.path, std::move(*file));
        }
        std::unordered_map<std::string, std::size_t> wanted;
        for (const auto *song : absent) ++wanted[tagKey(songs.at(song->from))];
        for (auto *song : absent) {
            const auto &known = songs.at(song->from);
            if (!known.tagsRead || !tagged(known)) continue;
            const auto found = files.find(tagKey(known));
            if (found == files.end()) continue;
            song->verdict = Verdict::Doubtful;
            if (found->second.size() > 1 || wanted[found->first] > 1) {
                song->reason = "several files have the same tags";
                continue;
            }
            const auto &[path, file] = found->second.front();
            song->reason = difference(known, file, false);
            if (!song->reason.empty()) continue;
            song->verdict = Verdict::Renamed;
            song->to = path;
        }
    }

    // A copy that was scanned already can have a rating of its own.
    for (auto &song : plan.songs) {
        const auto old = added.find(song.from);
        if (old != added.end()) {
            song.rated = old->second.rating.has_value() && !old->second.rating->empty();
            song.flagged = old->second.flags.has_value() && *old->second.flags != "0 0";
        }
        if (!song.moves() || old == added.end()) continue;
        const auto fresh = added.find(song.to);
        if (fresh == added.end()) continue;
        const auto differ = [](const auto &a, const auto &b) { return a && b && *a != *b; };
        if (!differ(old->second.rating, fresh->second.rating) && !differ(old->second.flags, fresh->second.flags)) continue;
        song.verdict = Verdict::Doubtful;
        song.reason = "both copies have a rating or choice of their own";
        song.to.clear();
    }

    const auto countBelow = [&](const std::string &file, const std::string &sql, std::int64_t Song::*field) {
        auto db = openStore(file, true);
        if (!db) return;
        // Without the counts the plan is still right.
        (void)eachBelow(*db, sql, plan.from, [&](const nj::SqliteStmt &row) {
            if (const auto song = byOldPath.find(row.columnText(0)); song != byOldPath.end())
                song->second->*field = row.columnInt64(1);
        });
    };
    countBelow(generation.playlists(false).path(),
        "SELECT track_path, COUNT(*) FROM playlist_items WHERE track_path > ?1 AND track_path < ?2 GROUP BY track_path",
        &Song::playlistPlaces);
    countBelow(generation.history(false).path(),
        "SELECT track_path, COUNT(*) FROM play_events WHERE track_path > ?1 AND track_path < ?2 GROUP BY track_path", &Song::plays);
    // A song that is long gone and has nothing left to lose is no news.
    std::erase_if(plan.songs, [&](const Song &song) {
        return !song.moves() && forgotten.contains(song.from) && !song.rated && !song.flagged && song.playlistPlaces == 0;
    });
    plan.code = codeOf(plan);
    return plan;
}

std::expected<void, std::string> apply(const StoreGeneration &generation, const Plan &plan)
{
    Moves moves;
    for (const auto &song : plan.songs) {
        if (song.moves()) moves.emplace(song.from, song.to);
    }
    if (moves.empty()) return Failure("there is nothing to move");

    const auto moveAll = [&](SqliteDb &db, std::span<const Place> texts, std::span<const Place> values) -> std::expected<void, std::string> {
        for (const auto &place : values) {
            if (auto done = moveJson(db, place, moves); !done) return done;
        }
        for (const auto &place : texts) {
            if (!db.tableHasColumn(place.table, place.column)) continue;
            if (auto done = db.exec(movePath(place)); !done) return done;
        }
        return {};
    };
    if (auto done = change(generation.history(false).path(), plan, [&](SqliteDb &db) {
            return moveAll(db, historyPlaces, historyJson); }); !done)
        return Failure("the history could not be changed: " + done.error());
    if (auto done = change(generation.playlists(false).path(), plan, [&](SqliteDb &db) {
            return moveAll(db, playlistPlaces, playlistJson); }); !done)
        return Failure("the playlists could not be changed: " + done.error());
    if (auto done = change(generation.settings(false).path(), plan, [&](SqliteDb &db) -> std::expected<void, std::string> {
            if (auto queue = moveJson(db, {"settings", "value"}, moves); !queue) return queue;
            return moveFolderSettings(db, "settings", plan); }); !done)
        return Failure("the queue could not be changed: " + done.error());
    const auto library = [&](SqliteDb &db) -> std::expected<void, std::string> {
        // Where the new copy was scanned already, its row is the newer one.
        std::vector<std::string> statements{
            "DELETE FROM tracks WHERE path IN (SELECT old FROM moved JOIN tracks fresh ON fresh.path = moved.new)",
            "UPDATE tracks SET (path, parent_dir, filename, missing, missing_since) = "
            "(SELECT new, dir, name, 0, NULL FROM moved WHERE old = tracks.path) WHERE path IN (SELECT old FROM moved)",
        };
        for (const auto &key : libraryKeys) {
            // Equal on both sides, because a plan refuses a song where they differ.
            statements.push_back(std::format(
                "DELETE FROM {0} WHERE {1} IN (SELECT new FROM moved JOIN {0} old_row ON old_row.{1} = moved.old)", key.table, key.column));
            statements.push_back(movePath(key));
        }
        if (auto done = runAll(db, statements); !done) return done;
        if (auto done = moveAll(db, libraryPlaces, {}); !done) return done;
        if (auto done = moveJson(db, {"app_settings", "value"}, moves); !done) return done;
        if (auto done = moveFolderSettings(db, "app_settings", plan); !done) return done;
        if (auto done = moveScanRoots(db, plan); !done) return done;
        return markMissing(db, plan);
    };
    if (auto done = change(generation.library(false).path(), plan, library); !done)
        return Failure("the library could not be changed: " + done.error());
    return {};
}

} // namespace MusicRelocation
