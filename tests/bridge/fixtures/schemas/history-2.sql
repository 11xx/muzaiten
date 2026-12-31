-- Written by releases 2026.06.11 to 2026.07.01.2.
CREATE TABLE listens ( id INTEGER PRIMARY KEY, listened_at INTEGER NOT NULL, title TEXT NOT NULL, artist TEXT NOT NULL, album TEXT, path TEXT, duration_ms INTEGER, track_json TEXT NOT NULL, owed_lastfm INTEGER NOT NULL DEFAULT 0, sent_lastfm INTEGER NOT NULL DEFAULT 0, owed_listenbrainz INTEGER NOT NULL DEFAULT 0, sent_listenbrainz INTEGER NOT NULL DEFAULT 0, UNIQUE(listened_at, artist, title));
CREATE INDEX idx_listens_unsent_lastfm ON listens(listened_at) WHERE owed_lastfm = 1 AND sent_lastfm = 0;
CREATE INDEX idx_listens_unsent_listenbrainz ON listens(listened_at) WHERE owed_listenbrainz = 1 AND sent_listenbrainz = 0;
CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
INSERT INTO meta(key, value) VALUES('schemaVersion', '2');
