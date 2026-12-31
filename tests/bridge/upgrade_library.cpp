// Seeds the four old databases of a synthetic profile through the owners that
// create their schemas, then fills them with rows a long-used library holds.

#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "scrobble/ListenHistoryStore.h"

#include <sqlite3.h>

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

namespace fs = std::filesystem;
using muzaiten::native::Json;
using Field = std::variant<std::monostate, std::int64_t, double, std::string, std::vector<std::uint8_t>>;

constexpr std::int64_t epoch = 1'500'000'000;
constexpr auto stamp = "2024-01-02 03:04:05";

class Writer {
public:
    explicit Writer(const fs::path &file)
    {
        sqlite3 *raw = nullptr;
        const int status = sqlite3_open_v2(file.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        m_db.reset(raw);
        if (status != SQLITE_OK) throw std::runtime_error("cannot open " + file.string());
        exec("PRAGMA synchronous=OFF; BEGIN IMMEDIATE");
    }

    void exec(const char *sql) const
    {
        if (sqlite3_exec(m_db.get(), sql, nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string(sqlite3_errmsg(m_db.get())) + ": " + sql);
    }

    class Insert {
    public:
        Insert(const Writer &owner, const char *sql) : m_db(owner.m_db.get())
        {
            sqlite3_stmt *raw = nullptr;
            const int status = sqlite3_prepare_v2(m_db, sql, -1, &raw, nullptr);
            m_statement.reset(raw);
            if (status != SQLITE_OK) throw std::runtime_error(std::string(sqlite3_errmsg(m_db)) + ": " + sql);
        }

        void operator()(const std::vector<Field> &row) const
        {
            auto *statement = m_statement.get();
            for (std::size_t i = 0; i < row.size(); ++i) {
                const int at = static_cast<int>(i) + 1;
                if (const auto *n = std::get_if<std::int64_t>(&row[i])) sqlite3_bind_int64(statement, at, *n);
                else if (const auto *d = std::get_if<double>(&row[i])) sqlite3_bind_double(statement, at, *d);
                else if (const auto *s = std::get_if<std::string>(&row[i]))
                    sqlite3_bind_text(statement, at, s->data(), static_cast<int>(s->size()), SQLITE_TRANSIENT);
                else if (const auto *b = std::get_if<std::vector<std::uint8_t>>(&row[i]))
                    sqlite3_bind_blob(statement, at, b->data(), static_cast<int>(b->size()), SQLITE_TRANSIENT);
                else sqlite3_bind_null(statement, at);
            }
            if (sqlite3_step(statement) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(m_db));
            sqlite3_reset(statement);
        }

    private:
        sqlite3 *m_db;
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> m_statement{nullptr, sqlite3_finalize};
    };

    void finish() const { exec("COMMIT; PRAGMA wal_checkpoint(TRUNCATE)"); }

private:
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> m_db{nullptr, sqlite3_close};
};

std::int64_t number(std::string_view text)
{
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < 0)
        throw std::runtime_error("expected a count");
    return value;
}

struct Song {
    std::int64_t id;
    std::string artist, album, title, file, path, folder, mbid;
};

Song song(const std::string &media, std::int64_t n)
{
    const auto album = n / 12, artist = album / 3;
    Song out{n + 1, "Artist " + std::to_string(artist), "Album " + std::to_string(album) + " of many words",
        "Song number " + std::to_string(n), {}, {}, {}, {}};
    out.file = std::to_string(n % 12 + 1) + " " + out.title + ".flac";
    out.folder = media + "/" + out.artist + "/" + out.album;
    out.path = out.folder + "/" + out.file;
    auto digits = std::to_string(n);
    out.mbid = "00000000-0000-4000-8000-" + std::string(12 - digits.size(), '0') + digits;
    return out;
}

Json snapshot(const Song &track)
{
    return {{"path", track.path}, {"filename", track.file}, {"title", track.title}, {"artist", track.artist},
        {"albumArtist", track.artist}, {"album", track.album}, {"date", "2001-02-03"}, {"trackNumber", 3},
        {"durationMs", 200'000 + track.id}, {"mbRecordingId", track.mbid}, {"codec", "FLAC"}, {"sampleRateHz", 44'100}};
}

void create(const fs::path &data, const fs::path &state)
{
    fs::create_directories(data);
    fs::create_directories(state);
    for (const auto &directory : {data.parent_path(), data, state})
        fs::permissions(directory, fs::perms::owner_all);
    muzaiten::native::EventLoop loop;
    const muzaiten::native::EventLoopScope scope(&loop);
    Database library("seed");
    PlaylistDatabase playlists("seed-playlists");
    if (!library.open((data / "library.sqlite").string())) throw std::runtime_error(library.lastError());
    if (!playlists.open((data / "playlists.sqlite").string())) throw std::runtime_error(playlists.lastError());
    const ListenHistoryStore history((data / "history.sqlite").string());
    if (!history.isOpen()) throw std::runtime_error(history.lastError());
    const auto settings = SettingsStore::openStorage((state / "state.sqlite").string());
    if (!settings.ready) throw std::runtime_error(settings.lastError);
}

void fillLibrary(const fs::path &file, const std::string &media, std::int64_t songs)
{
    const Writer db(file);
    Writer::Insert(db, "INSERT INTO scan_roots(path,name,scan_enabled,library_enabled,created_at) VALUES(?,'Music',1,1,?)")(
        {media, stamp});
    const Writer::Insert artist(db, "INSERT INTO artists(id,name) VALUES(?,?)");
    const Writer::Insert album(db, "INSERT INTO albums(id,title,album_artist_id,date) VALUES(?,?,?,'2001')");
    const Writer::Insert track(db, R"(INSERT INTO tracks(id,path,parent_dir,filename,title,artist_name,album_artist_name,
        album_title,album_id,track_number,duration_ms,rating_0_100,rating_source,date,musicbrainz_recording_id,file_size,
        file_mtime,scanned_at,sample_rate_hz,bitrate_kbps,channels,codec,metadata_scanned,bit_depth)
        VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,'2001-02-03',?,?,?,?,44100,900,2,'FLAC',1,16))");
    const Writer::Insert metadata(db, "INSERT INTO track_metadata(track_id,format,raw_size,data) VALUES(?,1,?,?)");
    const Writer::Insert genre(db, "INSERT INTO track_genres VALUES(?,?,?)");
    const Writer::Insert rated(db, "INSERT INTO user_track_ratings VALUES(?,?,?)");
    const Writer::Insert flagged(db, "INSERT INTO user_track_flags VALUES(?,?,?,?)");
    const Writer::Insert rateAlbum(db, "INSERT INTO user_album_ratings VALUES(?,?,?,?)");
    for (std::int64_t n = 0; n < songs; ++n) {
        const auto row = song(media, n);
        const auto albumId = n / 12 + 1, artistId = n / 36 + 1;
        if (n % 36 == 0) artist({artistId, row.artist});
        if (n % 12 == 0) {
            album({albumId, row.album, artistId});
            if (n % 120 == 0) rateAlbum({row.artist, row.album, std::int64_t{80}, stamp});
        }
        const bool scanned = n % 5 == 0;
        track({row.id, row.path, row.folder, row.file, row.title, row.artist, row.artist, row.album, albumId,
            n % 12 + 1, 200'000 + n, scanned ? Field{std::int64_t{60}} : Field{}, scanned ? "musicbee-compatible" : "none",
            row.mbid, 30'000'000 + n, epoch, stamp});
        MetadataBlob::FullMetadata tags;
        for (const auto *key : {"ALBUM", "ALBUMARTIST", "ARTIST", "ARTISTSORT", "BARCODE", "CATALOGNUMBER", "COMPOSER",
                "DATE", "DISCNUMBER", "LABEL", "LANGUAGE", "MEDIA", "MUSICBRAINZ_ALBUMID", "MUSICBRAINZ_ARTISTID",
                "MUSICBRAINZ_TRACKID", "ORIGINALDATE", "RELEASECOUNTRY", "SCRIPT", "TITLE", "TRACKNUMBER"})
            tags.tags[key] = {row.title + " " + key + " " + row.mbid};
        tags.tags["GENRE"] = {"Genre " + std::to_string(n % 200)};
        if (scanned) tags.tags["RATING"] = {"60"};
        tags.codec = "FLAC";
        tags.rawRatingFields = true;
        const auto blob = MetadataBlob::encode(tags);
        metadata({row.id, blob.rawSize, blob.data});
        genre({row.id, "Genre " + std::to_string(n % 200), "genre " + std::to_string(n % 200)});
        if (n % 5 == 1 || n % 5 == 2) rated({row.path, n % 11 * 10, stamp});
        if (n % 50 == 7) flagged({row.path, std::int64_t{n % 100 == 7}, std::int64_t{n % 100 != 7}, stamp});
    }
    Writer::Insert(db, "INSERT INTO app_settings VALUES('lastfm.sessionKey','synthetic-session',?)")({stamp});
    db.finish();
}

void fillPlaylists(const fs::path &file, const std::string &media, std::int64_t songs)
{
    const Writer db(file);
    const Writer::Insert list(db, "INSERT INTO playlists VALUES(?,?,?,?,?)");
    const Writer::Insert item(db, R"(INSERT INTO playlist_items(playlist_id,ordinal,track_path,title_snapshot,artist_snapshot,
        album_snapshot,duration_ms,added_at,modified_at,status,source_text) VALUES(?,?,?,?,?,?,?,?,?,?,?))");
    const auto lists = std::min<std::int64_t>(60, songs / 10 + 1);
    for (std::int64_t n = 0; n < lists; ++n) {
        list({n + 1, "Playlist " + std::to_string(n), Field{}, epoch, epoch + n});
        const auto places = std::min(songs, n ? 100 + n * 10 : 6'000);
        for (std::int64_t at = 0; at < places; ++at) {
            const auto row = song(media, (at * 7919 + n) % songs);
            const bool missing = at % 97 == 96;
            item({n + 1, at, row.path, row.title, row.artist, row.album, 200'000 + row.id, epoch, epoch,
                missing ? "missing" : "matched", row.artist + " - " + row.title});
        }
    }
    db.finish();
}

void fillHistory(const fs::path &file, const std::string &media, std::int64_t songs, std::int64_t listens)
{
    const Writer db(file);
    const Writer::Insert listen(db, "INSERT INTO listens(id,listened_at,title,artist,album,path,duration_ms,track_json)"
        " VALUES(?,?,?,?,?,?,?,?)");
    const Writer::Insert delivery(db, "INSERT INTO listen_deliveries VALUES(?,?,?)");
    const Writer::Insert play(db, R"(INSERT INTO play_events(started_at,ended_at,played_ms,duration_ms,completion,outcome,
        user_initiated,source,shuffle_mode,track_path,previous_track_path,session_id,track_json)
        VALUES(?,?,?,?,?,?,?,'queue_manual','off',?,?,?,?))");
    const Writer::Insert rating(db, R"(INSERT INTO rating_events(occurred_at,track_path,old_user_rating,old_effective_rating,
        new_rating,source_surface,playing_track_path,playing_source,radio_active) VALUES(?,?,?,?,?,'library',?,'queue',0))");
    const Writer::Insert imported(db, "INSERT INTO imported_listens(source,listened_at,title,artist,album,matched_track_path)"
        " VALUES('lastfm',?,?,?,?,?)");
    const Writer::Insert removal(db, "INSERT INTO queue_removals(occurred_at,track_path,was_radio_pick,was_unheard,radio_active)"
        " VALUES(?,?,1,1,1)");
    const Writer::Insert baseline(db, "INSERT INTO playcount_baselines VALUES('lastfm',?,?,?,?,?,?)");
    for (std::int64_t n = 0; n < listens; ++n) {
        const auto row = song(media, (n * 7919) % songs), before = song(media, ((n + songs - 1) * 7919) % songs);
        const auto at = epoch + n * 240;
        const auto json = muzaiten::native::dumpJson(snapshot(row));
        listen({n + 1, at, row.title, row.artist, row.album, row.path, 200'000 + row.id, json});
        delivery({n + 1, "lastfm", std::int64_t{n < listens - listens / 1000 - 1}});
        play({at, at + 200, std::int64_t{200'000}, 200'000 + row.id, 0.97, "finished", std::int64_t{n % 9 == 0}, row.path,
            before.path, "session-" + std::to_string(n / 15), json});
        if (n % 10 == 0) imported({at - 100'000'000, row.title, row.artist, row.album, row.path});
        if (n % 100 == 0) removal({at, row.path});
    }
    for (std::int64_t n = 0; n < songs; ++n) {
        const auto row = song(media, n);
        if (n % 5 == 1) {
            rating({epoch + n, row.path, Field{}, Field{}, std::int64_t{20}, row.path});
            rating({epoch + n + 1, row.path, std::int64_t{20}, std::int64_t{20}, n % 11 * 10, row.path});
        }
        if (n % 5 == 3) baseline({row.artist, row.title, Field{}, row.path, n % 40, epoch});
    }
    db.finish();
}

void fillState(const fs::path &file, const std::string &media, std::int64_t songs)
{
    const Writer db(file);
    const auto tracks = [&](std::int64_t count, std::int64_t offset) {
        Json out = Json::array();
        for (std::int64_t n = 0; n < std::min(count, songs); ++n) {
            const auto row = song(media, (n * 31 + offset) % songs);
            out.push_back({{"path", row.path}, {"title", row.title}, {"artistName", row.artist},
                {"albumTitle", row.album}, {"durationMs", 200'000 + row.id}});
        }
        return out;
    };
    const Writer::Insert setting(db, "INSERT INTO settings VALUES(?,?,?) ON CONFLICT(key) DO UPDATE SET value=excluded.value");
    const auto put = [&](const char *key, const Json &value) { setting({key, muzaiten::native::dumpJson(value), stamp}); };
    put("queue.state", {{"queueId", "current"}, {"queueSourcePlaylistId", "1"}, {"tracks", tracks(5'000, 0)}});
    put("queue.cursor", {{"queueId", "current"}, {"index", 1}, {"playNextInsertIndex", 2}});
    put("queue.snapshots", {{"saved", Json::array({{{"id", "saved"}, {"name", "Saved"}, {"savedAt", epoch},
        {"tracks", tracks(300, 5)}, {"index", 0}, {"playNextInsertIndex", 1}}})}});
    for (std::int64_t n = 0; n < 40; ++n) setting({"view.column." + std::to_string(n), std::to_string(n * 10), stamp});
    db.finish();
}

}

int main(int argc, char **argv)
try {
    if (argc != 5) throw std::runtime_error("usage: test_legacy_upgrade_library ROOT MEDIA SONGS LISTENS");
    const fs::path root(argv[1]);
    const std::string media(argv[2]);
    const auto songs = number(argv[3]), listens = number(argv[4]);
    create(root / "data", root / "state");
    if (!songs) return 0;
    fillLibrary(root / "data/library.sqlite", media, songs);
    fillPlaylists(root / "data/playlists.sqlite", media, songs);
    fillHistory(root / "data/history.sqlite", media, songs, listens);
    fillState(root / "state/state.sqlite", media, songs);
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
