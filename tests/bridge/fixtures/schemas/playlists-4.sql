-- Written by releases 2026.06.20 to 2026.10.11.
CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL);
CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, comment TEXT, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL);
CREATE TABLE playlist_items (id INTEGER PRIMARY KEY AUTOINCREMENT, playlist_id INTEGER NOT NULL, ordinal INTEGER NOT NULL, track_path TEXT, title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, duration_ms INTEGER NOT NULL DEFAULT 0, added_at INTEGER NOT NULL, modified_at INTEGER NOT NULL, comment TEXT, query TEXT, status TEXT NOT NULL DEFAULT 'matched', candidates TEXT, external_id TEXT, source_text TEXT, FOREIGN KEY(playlist_id) REFERENCES playlists(id) ON DELETE CASCADE);
CREATE INDEX idx_playlist_items_playlist ON playlist_items(playlist_id, ordinal);
INSERT INTO schema_migrations(version, applied_at) VALUES
(1, '2026-01-01 00:00:00'),
(2, '2026-01-01 00:00:00'),
(3, '2026-01-01 00:00:00'),
(4, '2026-01-01 00:00:00');
