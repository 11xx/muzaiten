-- Written by releases 2026.08.19 to 2026.10.11.
CREATE TABLE listens ( id INTEGER PRIMARY KEY, listened_at INTEGER NOT NULL, title TEXT NOT NULL, artist TEXT NOT NULL, album TEXT, path TEXT, duration_ms INTEGER, track_json TEXT NOT NULL, owed_lastfm INTEGER NOT NULL DEFAULT 0, sent_lastfm INTEGER NOT NULL DEFAULT 0, owed_listenbrainz INTEGER NOT NULL DEFAULT 0, sent_listenbrainz INTEGER NOT NULL DEFAULT 0, UNIQUE(listened_at, artist, title));
CREATE TABLE listen_deliveries ( listen_id INTEGER NOT NULL, destination_id TEXT NOT NULL, sent INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(listen_id, destination_id)) WITHOUT ROWID;
CREATE INDEX idx_listen_deliveries_pending ON listen_deliveries(destination_id, listen_id) WHERE sent = 0;
CREATE INDEX idx_listen_deliveries_listen ON listen_deliveries(listen_id);
CREATE TABLE play_events ( id INTEGER PRIMARY KEY, started_at INTEGER NOT NULL, ended_at INTEGER, played_ms INTEGER NOT NULL, duration_ms INTEGER, completion REAL, outcome TEXT NOT NULL, user_initiated INTEGER NOT NULL DEFAULT 0, source TEXT NOT NULL, shuffle_mode TEXT, track_path TEXT NOT NULL, mb_recording_id TEXT, previous_track_path TEXT, session_id TEXT NOT NULL, track_json TEXT NOT NULL);
CREATE INDEX idx_play_events_track ON play_events(track_path, started_at);
CREATE INDEX idx_play_events_session ON play_events(session_id);
CREATE TABLE rating_events ( id INTEGER PRIMARY KEY AUTOINCREMENT, occurred_at INTEGER NOT NULL, track_path TEXT NOT NULL, mb_recording_id TEXT, old_user_rating INTEGER, old_effective_rating INTEGER, new_rating INTEGER, source_surface TEXT NOT NULL, playing_track_path TEXT, playing_source TEXT, radio_active INTEGER NOT NULL DEFAULT 0, track_json TEXT);
CREATE TABLE queue_removals ( id INTEGER PRIMARY KEY AUTOINCREMENT, occurred_at INTEGER NOT NULL, track_path TEXT NOT NULL, mb_recording_id TEXT, was_radio_pick INTEGER NOT NULL, was_unheard INTEGER NOT NULL, radio_active INTEGER NOT NULL);
CREATE TABLE radio_picks ( id INTEGER PRIMARY KEY AUTOINCREMENT, occurred_at INTEGER NOT NULL, track_path TEXT NOT NULL, mb_recording_id TEXT, session_kind TEXT NOT NULL, exploration INTEGER NOT NULL, weights_json TEXT NOT NULL, components_json TEXT NOT NULL, score REAL NOT NULL);
CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE imported_listens ( id INTEGER PRIMARY KEY, source TEXT NOT NULL, listened_at INTEGER NOT NULL, title TEXT NOT NULL, artist TEXT NOT NULL, album TEXT, mb_recording_id TEXT, matched_track_path TEXT, UNIQUE(source, listened_at, artist, title));
CREATE INDEX idx_imported_listens_track ON imported_listens(matched_track_path, listened_at);
CREATE TABLE playcount_baselines ( source TEXT NOT NULL, artist TEXT NOT NULL, title TEXT NOT NULL, mb_recording_id TEXT, matched_track_path TEXT, count INTEGER NOT NULL, synced_at INTEGER NOT NULL, PRIMARY KEY(source, artist, title));
INSERT INTO meta(key, value) VALUES('schemaVersion', '8');
INSERT INTO meta(key, value) VALUES('deliveriesMigratedFromLegacyFlags', '1');
