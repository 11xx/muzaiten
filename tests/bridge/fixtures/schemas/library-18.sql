-- Written by releases 2026.07.19 to 2026.08.19.
CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL);
CREATE TABLE scan_roots (id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, name TEXT, scan_enabled INTEGER NOT NULL DEFAULT 1, library_enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT, last_scanned_at TEXT, last_error TEXT);
CREATE TABLE artists (id INTEGER PRIMARY KEY, name TEXT NOT NULL, sort_name TEXT, musicbrainz_artist_id TEXT, UNIQUE(name, musicbrainz_artist_id));
CREATE TABLE albums (id INTEGER PRIMARY KEY, title TEXT NOT NULL, album_artist_id INTEGER, sort_title TEXT, date TEXT, original_date TEXT, musicbrainz_release_id TEXT, musicbrainz_release_group_id TEXT, artwork_cache_key TEXT, FOREIGN KEY(album_artist_id) REFERENCES artists(id));
CREATE TABLE tracks (id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, parent_dir TEXT NOT NULL, filename TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, album_id INTEGER, track_number INTEGER, track_total INTEGER, disc_number INTEGER, disc_total INTEGER, duration_ms INTEGER, rating_0_100 INTEGER, rating_source TEXT NOT NULL DEFAULT 'none', play_count INTEGER, date TEXT, original_date TEXT, musicbrainz_recording_id TEXT, musicbrainz_track_id TEXT, musicbrainz_release_id TEXT, file_size INTEGER NOT NULL, file_mtime INTEGER NOT NULL, scanned_at TEXT NOT NULL, scan_error TEXT, missing INTEGER NOT NULL DEFAULT 0, missing_since TEXT, sample_rate_hz INTEGER, bitrate_kbps INTEGER, channels INTEGER, codec TEXT, metadata_scanned INTEGER NOT NULL DEFAULT 1, bit_depth INTEGER, title_sort TEXT, artist_sort TEXT, album_artist_sort TEXT, album_sort TEXT, FOREIGN KEY(album_id) REFERENCES albums(id));
CREATE TABLE artwork (id INTEGER PRIMARY KEY, album_id INTEGER, source_type TEXT NOT NULL, source_path TEXT, cache_path TEXT, width INTEGER, height INTEGER, content_hash TEXT, updated_at TEXT NOT NULL, FOREIGN KEY(album_id) REFERENCES albums(id));
CREATE INDEX idx_artists_name ON artists(name);
CREATE INDEX idx_albums_album_artist ON albums(album_artist_id);
CREATE INDEX idx_tracks_album ON tracks(album_id);
CREATE INDEX idx_tracks_album_artist ON tracks(album_artist_name);
CREATE INDEX idx_tracks_rating ON tracks(rating_0_100);
CREATE TABLE user_track_ratings (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER, updated_at TEXT NOT NULL);
CREATE TABLE user_album_ratings (album_artist_name TEXT NOT NULL, album_title TEXT NOT NULL, rating_0_100 INTEGER, updated_at TEXT NOT NULL, PRIMARY KEY(album_artist_name, album_title));
CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE media_sources (id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, name TEXT NOT NULL, root_hint TEXT, config_path TEXT, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE link_roots (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, source_prefix TEXT NOT NULL, target_prefix TEXT NOT NULL, priority INTEGER NOT NULL, readable INTEGER NOT NULL DEFAULT 1, writable INTEGER NOT NULL DEFAULT 0, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE mpd_tracks (id INTEGER PRIMARY KEY AUTOINCREMENT, source_id INTEGER NOT NULL, uri TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, track_number INTEGER, disc_number INTEGER, duration_ms INTEGER, date TEXT, musicbrainz_artist_id TEXT, musicbrainz_album_artist_id TEXT, musicbrainz_album_id TEXT, musicbrainz_recording_id TEXT, musicbrainz_release_track_id TEXT, last_seen_at TEXT NOT NULL, UNIQUE(source_id, uri));
CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, source_kind TEXT NOT NULL, source_id INTEGER, name TEXT NOT NULL, external_path TEXT, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE playlist_tracks (playlist_id INTEGER NOT NULL, position INTEGER NOT NULL, source_kind TEXT NOT NULL, source_uri TEXT NOT NULL, track_path TEXT, title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, duration_ms INTEGER, PRIMARY KEY(playlist_id, position));
CREATE TABLE pending_track_rating_writes (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER NOT NULL, status TEXT NOT NULL, last_error TEXT, updated_at TEXT NOT NULL);
CREATE INDEX idx_scan_roots_scan_enabled ON scan_roots(scan_enabled);
CREATE INDEX idx_scan_roots_library_enabled ON scan_roots(library_enabled);
CREATE INDEX idx_tracks_path ON tracks(path);
CREATE INDEX idx_tracks_parent_dir ON tracks(parent_dir);
CREATE TABLE track_metadata (track_id INTEGER PRIMARY KEY, format INTEGER NOT NULL DEFAULT 1, raw_size INTEGER NOT NULL, data BLOB NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE);
CREATE INDEX idx_tracks_missing ON tracks(missing);
CREATE INDEX idx_tracks_metadata_scanned ON tracks(metadata_scanned);
CREATE TABLE track_genres (track_id INTEGER NOT NULL, genre TEXT NOT NULL, genre_folded TEXT NOT NULL, PRIMARY KEY(track_id, genre_folded), FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE);
CREATE INDEX idx_track_genres_folded ON track_genres(genre_folded);
CREATE TABLE user_track_flags (track_path TEXT PRIMARY KEY, never_radio INTEGER NOT NULL DEFAULT 0, no_learn INTEGER NOT NULL DEFAULT 0, updated_at TEXT NOT NULL);
CREATE TABLE genre_aliases (alias_folded TEXT PRIMARY KEY, canonical_folded TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE radio_ignored_genres (genre_folded TEXT PRIMARY KEY, updated_at TEXT NOT NULL);
CREATE TABLE radio_weight_profiles (name TEXT PRIMARY KEY, weights_json TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE content_group_pins (content_group_id INTEGER PRIMARY KEY, pinned_path TEXT NOT NULL, updated_at TEXT NOT NULL);
CREATE TABLE track_song_identity_keys (track_id INTEGER PRIMARY KEY, fallback_key TEXT NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE);
CREATE TABLE track_song_identity_meta (slot INTEGER PRIMARY KEY CHECK(slot = 1), key_version INTEGER NOT NULL);
CREATE INDEX idx_tracks_recording_mbid ON tracks(musicbrainz_recording_id);
CREATE INDEX idx_track_song_identity_fallback ON track_song_identity_keys(fallback_key);
INSERT INTO schema_migrations(version, applied_at) VALUES
(1, '2026-01-01 00:00:00'),
(2, '2026-01-01 00:00:00'),
(3, '2026-01-01 00:00:00'),
(4, '2026-01-01 00:00:00'),
(5, '2026-01-01 00:00:00'),
(6, '2026-01-01 00:00:00'),
(7, '2026-01-01 00:00:00'),
(8, '2026-01-01 00:00:00'),
(9, '2026-01-01 00:00:00'),
(10, '2026-01-01 00:00:00'),
(11, '2026-01-01 00:00:00'),
(12, '2026-01-01 00:00:00'),
(13, '2026-01-01 00:00:00'),
(14, '2026-01-01 00:00:00'),
(15, '2026-01-01 00:00:00'),
(16, '2026-01-01 00:00:00'),
(17, '2026-01-01 00:00:00'),
(18, '2026-01-01 00:00:00');
