#pragma once

namespace MpdCatalogue::Sql {

inline constexpr const char *schema[] = {
    R"(CREATE TABLE IF NOT EXISTS mpd_import_batches(batch TEXT PRIMARY KEY NOT NULL))",
    R"(CREATE TABLE IF NOT EXISTS mpd_import_tracks(
        batch TEXT NOT NULL REFERENCES mpd_import_batches(batch),
        uri TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT,
        track_number INTEGER, disc_number INTEGER, duration_ms INTEGER, date TEXT,
        musicbrainz_artist_id TEXT, musicbrainz_album_artist_id TEXT, musicbrainz_album_id TEXT,
        musicbrainz_recording_id TEXT, musicbrainz_release_track_id TEXT,
        payload_bytes INTEGER NOT NULL,
        PRIMARY KEY(batch, uri)))",
    R"(CREATE INDEX IF NOT EXISTS mpd_import_browse
        ON mpd_import_tracks(batch, album_artist_name, album_title))",
    R"(CREATE TABLE IF NOT EXISTS mpd_catalogues(
        id INTEGER PRIMARY KEY, source TEXT UNIQUE NOT NULL,
        batch TEXT UNIQUE NOT NULL REFERENCES mpd_import_batches(batch),
        music_directory TEXT NOT NULL, config_path TEXT NOT NULL))",
    R"(CREATE VIEW IF NOT EXISTS published_mpd_catalogue AS
        SELECT c.id AS catalogue_id, c.source, c.music_directory, t.*
        FROM mpd_catalogues c JOIN mpd_import_tracks t ON t.batch = c.batch)",
};

inline constexpr char beginBatch[] = "INSERT OR IGNORE INTO mpd_import_batches(batch) VALUES(?)";

inline constexpr char stage[] = R"(INSERT INTO mpd_import_tracks(batch, uri, title, artist_name,
    album_artist_name, album_title, track_number, disc_number, duration_ms, date,
    musicbrainz_artist_id, musicbrainz_album_artist_id, musicbrainz_album_id,
    musicbrainz_recording_id, musicbrainz_release_track_id, payload_bytes)
    VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    ON CONFLICT(batch, uri) DO UPDATE SET title=excluded.title, artist_name=excluded.artist_name,
    album_artist_name=excluded.album_artist_name, album_title=excluded.album_title,
    track_number=excluded.track_number, disc_number=excluded.disc_number, duration_ms=excluded.duration_ms,
    date=excluded.date, musicbrainz_artist_id=excluded.musicbrainz_artist_id,
    musicbrainz_album_artist_id=excluded.musicbrainz_album_artist_id,
    musicbrainz_album_id=excluded.musicbrainz_album_id, musicbrainz_recording_id=excluded.musicbrainz_recording_id,
    musicbrainz_release_track_id=excluded.musicbrainz_release_track_id, payload_bytes=excluded.payload_bytes)";

inline constexpr char publish[] = R"(INSERT INTO mpd_catalogues(batch, source, music_directory, config_path)
    VALUES(?, ?, coalesce(?, ''), coalesce(?, '')) ON CONFLICT(source) DO UPDATE SET batch=excluded.batch,
    music_directory=excluded.music_directory, config_path=excluded.config_path)";

inline constexpr char retiredBatch[] = R"(SELECT batch FROM mpd_import_batches b
    WHERE NOT EXISTS(SELECT 1 FROM mpd_catalogues c WHERE c.batch=b.batch) ORDER BY batch LIMIT 1)";

inline constexpr char pruneTracks[] = R"(DELETE FROM mpd_import_tracks WHERE rowid IN (
    SELECT rowid FROM (
        SELECT rowid, sum(payload_bytes) OVER (ORDER BY uri ROWS UNBOUNDED PRECEDING) AS total
        FROM (SELECT rowid, uri, payload_bytes FROM mpd_import_tracks WHERE batch=? ORDER BY uri LIMIT ?)
    ) WHERE total<=?))";

inline constexpr char pruneBatch[] = R"(DELETE FROM mpd_import_batches WHERE batch=?
    AND NOT EXISTS(SELECT 1 FROM mpd_import_tracks WHERE batch=?))";

}
