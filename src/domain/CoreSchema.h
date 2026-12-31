#pragma once

#include "musicdata/ClaimGraph.h"

namespace muzaiten::domain::detail {

inline constexpr int applicationId = 0x4d5a434f; // MZCO
inline constexpr int catalogueSchemaVersion = 1;
inline constexpr int assertionSchemaVersion = 2;
inline constexpr int viewSchemaVersion = 3;
inline constexpr int commandSchemaVersion = 4;
inline constexpr int pairSchemaVersion = 5;
inline constexpr int observationSchemaVersion = 6;
inline constexpr int sourceSchemaVersion = 7;
inline constexpr int placementSchemaVersion = 8;
inline constexpr int captureSchemaVersion = 9;
inline constexpr int scannerSourceSchemaVersion = 10;
inline constexpr int bindingSchemaVersion = 11;
inline constexpr int ratingIntentSchemaVersion = 12;
inline constexpr int catalogueRevisionSchemaVersion = 13;
inline constexpr int playlistSchemaVersion = 14;
inline constexpr int queueSchemaVersion = 15;
inline constexpr int mpdSchemaVersion = 16;
inline constexpr int portableSchemaVersion = 17;
inline constexpr int portableProvenanceSchemaVersion = 18;
inline constexpr int restoreProposalSchemaVersion = 19;
inline constexpr int genreSettingsSchemaVersion = 20;
inline constexpr int privateDerivedIndexSchemaVersion = 21;
inline constexpr int pairEventIndexSchemaVersion = 22;
inline constexpr int fileLocatorIndexSchemaVersion = 23;
inline constexpr int adHocFileSchemaVersion = 24;
inline constexpr int exactContentIdentitySchemaVersion = 25;
inline constexpr int adHocContentProofSchemaVersion = 26;
inline constexpr int chromaprintMatchSchemaVersion = 27;
inline constexpr int fileSummarySchemaVersion = 28;
inline constexpr int fileSummaryRadioSchemaVersion = 29;
inline constexpr int observationCoordinateSchemaVersion = 30;
inline constexpr int fileSummaryPendingSchemaVersion = 31;
inline constexpr int draft5HeaderSchemaVersion = 32;
inline constexpr int artworkIndexSchemaVersion = 33;
inline constexpr int observationRetirementSchemaVersion = 34;
// Its upgrade also rebuilds the stored source groups of moved files.
inline constexpr int movedSourceSchemaVersion = 35;
inline constexpr int schemaVersion = movedSourceSchemaVersion;

inline constexpr const char *observationRetirementSchema[] = {
    R"(CREATE TABLE ops_retired_listing_owner(
        public_id TEXT NOT NULL COLLATE BINARY,
        extension TEXT NOT NULL COLLATE BINARY,
        account TEXT NOT NULL COLLATE BINARY,
        PRIMARY KEY(public_id,extension,account)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_observation_identity_v29_retired(
        extension TEXT NOT NULL COLLATE BINARY,
        account TEXT NOT NULL COLLATE BINARY,
        service TEXT NOT NULL COLLATE BINARY,
        item TEXT NOT NULL COLLATE BINARY,
        opaque_key TEXT NOT NULL COLLATE BINARY,
        subject_kind INTEGER NOT NULL,
        record_kind TEXT NOT NULL COLLATE BINARY,
        PRIMARY KEY(extension,account,service,item,opaque_key,subject_kind,record_kind),
        FOREIGN KEY(extension,account,service,item,opaque_key,subject_kind,record_kind)
            REFERENCES ops_observation_identity_v29(extension,account,service,item,opaque_key,subject_kind,record_kind)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_observation_identity_conversion(
        plan_digest TEXT PRIMARY KEY COLLATE BINARY,
        sentinel_id TEXT NOT NULL UNIQUE COLLATE BINARY,
        applied_at INTEGER NOT NULL,
        frontier_after INTEGER NOT NULL
    ) WITHOUT ROWID)",
};

inline constexpr const char *artworkIndexSchema[] = {
    R"(CREATE TABLE ops_artwork_index(
        evidence_rid INTEGER PRIMARY KEY,
        artwork_rid INTEGER NOT NULL,
        sha256 BLOB NOT NULL,
        width INTEGER NOT NULL DEFAULT 0,
        height INTEGER NOT NULL DEFAULT 0,
        pdq2 BLOB,
        placeholder BLOB,
        palette BLOB,
        source_kind TEXT NOT NULL,
        updated_at INTEGER NOT NULL
    ))",
    "CREATE INDEX idx_ops_artwork_sha256 ON ops_artwork_index(sha256)",
    "CREATE INDEX idx_ops_artwork_artwork ON ops_artwork_index(artwork_rid)",
};

inline constexpr const char *fileSummaryPendingSchema[] = {
    R"(CREATE TABLE ops_file_summary_pending(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_capture(file_rid) ON DELETE CASCADE
    ))",
    R"(CREATE TRIGGER ops_file_summary_pending_capture_ins
    AFTER INSERT ON ops_file_capture
    BEGIN
        INSERT OR IGNORE INTO ops_file_summary_pending(file_rid)
        SELECT NEW.file_rid
        WHERE NOT EXISTS (
            SELECT 1 FROM ops_file_summary s
            WHERE s.file_rid=NEW.file_rid AND s.version=NEW.version
        );
    END)",
    R"(CREATE TRIGGER ops_file_summary_pending_capture_upd
    AFTER UPDATE OF file_rid,version ON ops_file_capture
    BEGIN
        DELETE FROM ops_file_summary_pending WHERE file_rid=OLD.file_rid;
        INSERT OR IGNORE INTO ops_file_summary_pending(file_rid)
        SELECT NEW.file_rid
        WHERE NOT EXISTS (
            SELECT 1 FROM ops_file_summary s
            WHERE s.file_rid=NEW.file_rid AND s.version=NEW.version
        );
    END)",
    R"(CREATE TRIGGER ops_file_summary_pending_capture_del
    AFTER DELETE ON ops_file_capture
    BEGIN
        DELETE FROM ops_file_summary_pending WHERE file_rid=OLD.file_rid;
    END)",
    R"(CREATE TRIGGER ops_file_summary_pending_summary_ins
    AFTER INSERT ON ops_file_summary
    BEGIN
        DELETE FROM ops_file_summary_pending
        WHERE file_rid=NEW.file_rid
          AND EXISTS (
              SELECT 1 FROM ops_file_capture c
              WHERE c.file_rid=NEW.file_rid AND c.version=NEW.version
          );
        INSERT OR IGNORE INTO ops_file_summary_pending(file_rid)
        SELECT c.file_rid FROM ops_file_capture c
        WHERE c.file_rid=NEW.file_rid AND c.version<>NEW.version;
    END)",
    R"(CREATE TRIGGER ops_file_summary_pending_summary_upd
    AFTER UPDATE OF file_rid,version ON ops_file_summary
    BEGIN
        INSERT OR IGNORE INTO ops_file_summary_pending(file_rid)
        SELECT c.file_rid FROM ops_file_capture c
        WHERE c.file_rid=OLD.file_rid AND OLD.file_rid<>NEW.file_rid;
        DELETE FROM ops_file_summary_pending
        WHERE file_rid=NEW.file_rid
          AND EXISTS (
              SELECT 1 FROM ops_file_capture c
              WHERE c.file_rid=NEW.file_rid AND c.version=NEW.version
          );
        INSERT OR IGNORE INTO ops_file_summary_pending(file_rid)
        SELECT c.file_rid FROM ops_file_capture c
        WHERE c.file_rid=NEW.file_rid AND c.version<>NEW.version;
    END)",
    R"(CREATE TRIGGER ops_file_summary_pending_summary_del
    AFTER DELETE ON ops_file_summary
    BEGIN
        INSERT OR IGNORE INTO ops_file_summary_pending(file_rid)
        SELECT c.file_rid FROM ops_file_capture c
        WHERE c.file_rid=OLD.file_rid;
    END)",
};

inline constexpr const char *fileSummarySchema = R"(CREATE TABLE ops_file_summary(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_capture(file_rid) ON DELETE CASCADE,
        version INTEGER NOT NULL CHECK(version>0),
        title TEXT NOT NULL,
        artist_name TEXT NOT NULL,
        album_artist_name TEXT NOT NULL,
        album_title TEXT NOT NULL,
        title_sort TEXT NOT NULL,
        artist_sort TEXT NOT NULL,
        album_artist_sort TEXT NOT NULL,
        album_sort TEXT NOT NULL,
        date TEXT NOT NULL,
        original_date TEXT NOT NULL,
        track_number INTEGER NOT NULL,
        disc_number INTEGER NOT NULL,
        duration_ms INTEGER NOT NULL,
        sample_rate_hz INTEGER NOT NULL,
        bitrate_kbps INTEGER NOT NULL,
        channels INTEGER NOT NULL,
        bit_depth INTEGER NOT NULL,
        codec TEXT NOT NULL,
        file_rating INTEGER NOT NULL
    ))";

inline constexpr const char *fileSummaryRadioSchema = R"(CREATE TABLE ops_file_summary(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_capture(file_rid) ON DELETE CASCADE,
        version INTEGER NOT NULL CHECK(version>0),
        title TEXT NOT NULL,
        artist_name TEXT NOT NULL,
        album_artist_name TEXT NOT NULL,
        album_title TEXT NOT NULL,
        title_sort TEXT NOT NULL,
        artist_sort TEXT NOT NULL,
        album_artist_sort TEXT NOT NULL,
        album_sort TEXT NOT NULL,
        date TEXT NOT NULL,
        original_date TEXT NOT NULL,
        track_number INTEGER NOT NULL,
        disc_number INTEGER NOT NULL,
        duration_ms INTEGER NOT NULL,
        sample_rate_hz INTEGER NOT NULL,
        bitrate_kbps INTEGER NOT NULL,
        channels INTEGER NOT NULL,
        bit_depth INTEGER NOT NULL,
        codec TEXT NOT NULL,
        file_rating INTEGER NOT NULL,
        genres TEXT NOT NULL DEFAULT '',
        media_tags TEXT NOT NULL DEFAULT '',
        mb_recording_id TEXT NOT NULL DEFAULT '',
        mb_release_group_id TEXT NOT NULL DEFAULT ''
    ))";

inline constexpr const char *chromaprintMatchSchema[] = {
    R"(CREATE TABLE ops_chromaprint_index(
        file_rid INTEGER PRIMARY KEY REFERENCES identity(rid),
        evidence_rid INTEGER NOT NULL REFERENCES evidence(rid),
        algorithm INTEGER NOT NULL,
        duration_ms INTEGER NOT NULL CHECK(duration_ms>0),
        frames INTEGER NOT NULL CHECK(frames>0),
        fingerprint BLOB NOT NULL
    ))",
    R"(CREATE TABLE ops_chromaprint_band(
        band INTEGER NOT NULL,
        hash INTEGER NOT NULL,
        file_rid INTEGER NOT NULL REFERENCES ops_chromaprint_index(file_rid) ON DELETE CASCADE,
        PRIMARY KEY(band,hash,file_rid)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_chromaprint_band_file ON ops_chromaprint_band(file_rid)",
};

inline constexpr const char *adHocContentProofSchema[] = {
    R"(CREATE TABLE ops_adhoc_content(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_adhoc_file(file_rid) ON DELETE CASCADE,
        whole TEXT,
        audio_basis TEXT,
        audio_digest TEXT,
        rate INTEGER,
        frames INTEGER,
        channels INTEGER,
        bit_depth INTEGER
    ))",
    "CREATE INDEX ops_adhoc_content_audio ON ops_adhoc_content(audio_basis,audio_digest,rate,frames,channels,bit_depth) WHERE audio_digest IS NOT NULL",
    "CREATE INDEX ops_adhoc_content_whole ON ops_adhoc_content(whole) WHERE whole IS NOT NULL",
};

inline constexpr const char *exactContentIdentitySchema[] = {
    R"(CREATE TABLE ops_binding_audio_proof(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_capture,
        version INTEGER NOT NULL,
        audio_basis TEXT NOT NULL,
        audio_digest TEXT NOT NULL,
        rate INTEGER NOT NULL,
        frames INTEGER NOT NULL,
        channels INTEGER NOT NULL,
        bit_depth INTEGER NOT NULL
    ))",
    "CREATE INDEX ops_binding_audio_proof_match ON ops_binding_audio_proof(audio_basis,audio_digest,rate,frames,channels,bit_depth)",
    R"(CREATE TABLE ops_binding_content_match_policy(
        singleton INTEGER PRIMARY KEY CHECK(singleton=1),
        local_content_match INTEGER NOT NULL
    ))",
    R"(CREATE TABLE ops_binding_content_work(
        content_key TEXT PRIMARY KEY,
        pending INTEGER NOT NULL,
        reason TEXT NOT NULL
    ))",
    "CREATE INDEX ops_binding_content_work_pending ON ops_binding_content_work(pending,content_key)",
};

inline constexpr const char *adHocFileSchema[] = {
    R"(CREATE TABLE ops_adhoc_file(
        file_rid INTEGER PRIMARY KEY REFERENCES entity(rid),
        native_path TEXT NOT NULL UNIQUE COLLATE BINARY,
        version INTEGER NOT NULL CHECK(version>=1),
        byte_size INTEGER NOT NULL CHECK(byte_size>0),
        mtime_seconds INTEGER NOT NULL,
        mtime_nanoseconds INTEGER NOT NULL CHECK(mtime_nanoseconds>=0 AND mtime_nanoseconds<1000000000),
        file_device TEXT NOT NULL,
        file_inode TEXT NOT NULL,
        ctime_seconds INTEGER NOT NULL,
        ctime_nanoseconds INTEGER NOT NULL CHECK(ctime_nanoseconds>=0 AND ctime_nanoseconds<1000000000),
        recording TEXT NOT NULL,
        evidence TEXT NOT NULL,
        duration_ms INTEGER NOT NULL DEFAULT 0,
        archive BLOB NOT NULL,
        archive_size INTEGER NOT NULL CHECK(archive_size>=0),
        subject_evidence BLOB NOT NULL
    ))",
    "CREATE INDEX ops_adhoc_file_recording ON ops_adhoc_file(recording,file_rid)",
};

inline constexpr const char *fileLocatorIndexSchema[] = {
    R"(CREATE TABLE ops_file_locator(
        file_rid INTEGER PRIMARY KEY REFERENCES entity(rid),
        native_path TEXT NOT NULL COLLATE BINARY
    ))",
    "CREATE INDEX ops_file_locator_path ON ops_file_locator(native_path,file_rid)",
};

inline constexpr auto pairEventStateIndexSchema =
    "CREATE INDEX ops_pair_event_state ON ops_pair_event(state,seq)";

inline constexpr auto queueHintSchema = R"(CREATE TABLE ops_queue_occurrence_hint(
    occurrence_rid INTEGER PRIMARY KEY REFERENCES occurrence,
    body BLOB NOT NULL
))";

inline constexpr auto genreSettingsSchema = R"(CREATE TABLE ops_genre_settings(
    singleton INTEGER PRIMARY KEY CHECK(singleton=1),
    body BLOB NOT NULL
))";

inline constexpr auto restoreProposalSchema = R"(CREATE TABLE ops_portable_proposal_carrier(
    playlist_rid INTEGER NOT NULL,
    digest BLOB NOT NULL,
    carrier INTEGER NOT NULL,
    PRIMARY KEY(playlist_rid,digest),
    FOREIGN KEY(playlist_rid,digest) REFERENCES ops_portable_proposal
) WITHOUT ROWID)";

inline constexpr const char *portableProvenanceSchema[] = {
    R"(CREATE TABLE ops_portable_scope(
        digest BLOB PRIMARY KEY,
        carrier TEXT NOT NULL,
        scope BLOB NOT NULL
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_portable_extension_source(
        digest BLOB NOT NULL REFERENCES ops_portable_scope,
        seq INTEGER NOT NULL,
        ext_rid INTEGER NOT NULL REFERENCES ext,
        body BLOB NOT NULL,
        PRIMARY KEY(digest,seq)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_portable_extension_holding ON ops_portable_extension_source(ext_rid,digest,seq)",
    R"(CREATE TABLE ops_portable_proposal_segment(
        playlist_rid INTEGER NOT NULL,
        digest BLOB NOT NULL,
        segment BLOB NOT NULL,
        PRIMARY KEY(playlist_rid,digest),
        FOREIGN KEY(playlist_rid,digest) REFERENCES ops_portable_proposal
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_portable_listing_key(
        rid INTEGER PRIMARY KEY REFERENCES entity,
        service TEXT NOT NULL,
        instance TEXT NOT NULL,
        opaque_key TEXT NOT NULL
    ))",
    "CREATE INDEX ops_portable_listing_lookup ON ops_portable_listing_key(service,instance,opaque_key,rid)",
    "CREATE INDEX ops_portable_private_origin ON link(private_rid,rid) WHERE private_derived=1 AND private_rid IS NOT NULL",
};

inline constexpr const char *portableSchema[] = {
    R"(CREATE TABLE ops_portable_import(
        digest BLOB PRIMARY KEY,
        carrier INTEGER NOT NULL,
        playlists INTEGER NOT NULL,
        proposals INTEGER NOT NULL,
        listens INTEGER NOT NULL,
        core_frontier INTEGER NOT NULL,
        history_frontier INTEGER NOT NULL
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_portable_order(
        playlist_rid INTEGER PRIMARY KEY REFERENCES playlist,
        revision BLOB NOT NULL,
        segment BLOB NOT NULL
    ))",
    R"(CREATE TABLE ops_portable_proposal(
        playlist_rid INTEGER NOT NULL REFERENCES playlist,
        digest BLOB NOT NULL,
        header BLOB NOT NULL,
        retired INTEGER NOT NULL CHECK(retired IN (0,1)),
        PRIMARY KEY(playlist_rid,digest)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_portable_proposal_record(
        playlist_rid INTEGER NOT NULL,
        digest BLOB NOT NULL,
        seq INTEGER NOT NULL,
        kind TEXT NOT NULL,
        body BLOB NOT NULL,
        PRIMARY KEY(playlist_rid,digest,seq),
        FOREIGN KEY(playlist_rid,digest) REFERENCES ops_portable_proposal
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_portable_inert(
        digest BLOB NOT NULL,
        seq INTEGER NOT NULL,
        carrier INTEGER NOT NULL,
        kind TEXT NOT NULL,
        body BLOB NOT NULL,
        PRIMARY KEY(digest,seq)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_portable_occurrence_owner(
        id TEXT PRIMARY KEY,
        owner TEXT NOT NULL
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_portable_meaning(
        id TEXT PRIMARY KEY,
        digest BLOB NOT NULL
    ) WITHOUT ROWID)",
};

inline constexpr const char *queueSchema[] = {
    R"(CREATE TABLE ops_queue_doc(
        playlist_rid INTEGER PRIMARY KEY REFERENCES playlist,
        role TEXT NOT NULL CHECK(role IN ('current','saved','auto','radio')),
        retired INTEGER NOT NULL DEFAULT 0 CHECK(retired IN (0,1)),
        queue_key TEXT NOT NULL,
        name TEXT NOT NULL,
        current_index INTEGER NOT NULL,
        play_next_index INTEGER NOT NULL,
        source_kind TEXT NOT NULL CHECK(source_kind IN ('queue','album','playlist')),
        source_playlist TEXT REFERENCES identity(public_id),
        source_name TEXT NOT NULL,
        saved_at INTEGER NOT NULL,
        ring_seq INTEGER NOT NULL,
        radio_session TEXT NOT NULL
    ))",
    "CREATE UNIQUE INDEX ops_queue_current ON ops_queue_doc(role) WHERE role='current' AND retired=0",
    "CREATE UNIQUE INDEX ops_queue_key ON ops_queue_doc(queue_key) WHERE retired=0",
    "CREATE UNIQUE INDEX ops_queue_name ON ops_queue_doc(name) WHERE role='saved' AND retired=0",
    "CREATE INDEX ops_queue_ring ON ops_queue_doc(role,ring_seq DESC) WHERE retired=0",
};

inline constexpr const char *playlistSchema[] = {
    R"(CREATE TABLE playlist(
        playlist_rid INTEGER PRIMARY KEY REFERENCES identity,
        kind TEXT NOT NULL,
        retired INTEGER NOT NULL DEFAULT 0 CHECK(retired IN (0,1)),
        current_revision TEXT NOT NULL,
        updated_at INTEGER NOT NULL,
        header BLOB NOT NULL
    ))",
    R"(CREATE TABLE occurrence(
        occurrence_rid INTEGER PRIMARY KEY REFERENCES identity,
        playlist_rid INTEGER NOT NULL REFERENCES playlist,
        current INTEGER NOT NULL CHECK(current IN (0,1)),
        place INTEGER CHECK((current=1 AND place IS NOT NULL AND place>=0) OR (current=0 AND place IS NULL)),
        recording_rid INTEGER REFERENCES identity,
        bound_to_rid INTEGER REFERENCES identity,
        status TEXT NOT NULL CHECK(status IN ('resolved','unresolved','missing')),
        body BLOB NOT NULL,
        CHECK((status='resolved')=(recording_rid IS NOT NULL))
    ))",
    "CREATE INDEX occurrence_playlist_order ON occurrence(playlist_rid,current,place)",
    "CREATE UNIQUE INDEX occurrence_current_place ON occurrence(playlist_rid,place) WHERE current=1",
    R"(CREATE TABLE playlist_history(
        playlist_rid INTEGER NOT NULL REFERENCES playlist,
        seq INTEGER NOT NULL,
        kind TEXT NOT NULL,
        record_id TEXT,
        body BLOB NOT NULL,
        PRIMARY KEY(playlist_rid,seq)
    ) WITHOUT ROWID)",
};

inline constexpr const char *catalogueRevisionSchema = R"(CREATE TABLE ops_catalogue_revision(
    singleton INTEGER PRIMARY KEY CHECK(singleton=1),
    revision INTEGER NOT NULL DEFAULT 0
))";

// The exact definitions are also the constant-size installation check.
inline constexpr const char *catalogueSchema[] = {
    R"(CREATE TABLE core_meta(
        singleton INTEGER PRIMARY KEY CHECK(singleton=1),
        local_generation TEXT NOT NULL,
        listener_id TEXT NOT NULL,
        writer_origin TEXT NOT NULL,
        frontier INTEGER NOT NULL CHECK(typeof(frontier)='integer' AND frontier>=0)
    ))",
    R"(CREATE TABLE identity(
        rid INTEGER PRIMARY KEY,
        public_id TEXT COLLATE BINARY UNIQUE,
        required_kind TEXT
    ))",
    R"(CREATE TABLE principal_trust(
        origin_rid INTEGER NOT NULL REFERENCES identity,
        basis TEXT NOT NULL,
        PRIMARY KEY(origin_rid,basis)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE record(
        rid INTEGER PRIMARY KEY REFERENCES identity,
        kind TEXT NOT NULL,
        body BLOB NOT NULL
    ))",
    R"(CREATE TABLE entity(
        rid INTEGER PRIMARY KEY REFERENCES record,
        kind TEXT NOT NULL
    ))",
    "CREATE INDEX entity_kind ON entity(kind,rid)",
    R"(CREATE TABLE track_owner(
        track_rid INTEGER PRIMARY KEY REFERENCES identity,
        release_rid INTEGER NOT NULL REFERENCES record
    ))",
    R"(CREATE TABLE track(
        track_rid INTEGER PRIMARY KEY REFERENCES track_owner,
        release_rid INTEGER NOT NULL REFERENCES record,
        body BLOB NOT NULL
    ))",
    "CREATE INDEX track_release ON track(release_rid,track_rid)",
    R"(CREATE TABLE evidence(
        rid INTEGER PRIMARY KEY REFERENCES record,
        subject_rid INTEGER NOT NULL REFERENCES identity,
        kind TEXT NOT NULL,
        origin_rid INTEGER REFERENCES identity
    ))",
    "CREATE INDEX evidence_subject ON evidence(subject_rid,kind,rid)",
    "CREATE INDEX evidence_origin ON evidence(origin_rid,rid)",
    R"(CREATE TABLE ext(
        rid INTEGER PRIMARY KEY REFERENCES record,
        kind TEXT NOT NULL,
        anonymous_digest BLOB UNIQUE
    ))",
    "CREATE INDEX ext_kind ON ext(kind,rid)",
    R"(CREATE TABLE ext_about(
        ext_rid INTEGER NOT NULL REFERENCES ext,
        target_rid INTEGER NOT NULL REFERENCES identity,
        PRIMARY KEY(ext_rid,target_rid)
    ) WITHOUT ROWID)",
    "CREATE INDEX ext_about_target ON ext_about(target_rid,ext_rid)",
    R"(CREATE TABLE claim(
        signature BLOB PRIMARY KEY NOT NULL,
        evidence_rid INTEGER NOT NULL UNIQUE REFERENCES evidence,
        subject_rid INTEGER NOT NULL REFERENCES identity,
        field TEXT NOT NULL,
        value BLOB NOT NULL,
        source_origin_rid INTEGER REFERENCES identity,
        source_generation TEXT NOT NULL,
        source_playlist_rid INTEGER REFERENCES identity,
        lineage TEXT NOT NULL,
        carrier INTEGER NOT NULL
    ) WITHOUT ROWID)",
};

inline constexpr const char *assertionSchema[] = {
    R"(CREATE TABLE link_key(
        k INTEGER PRIMARY KEY,
        from_rid INTEGER NOT NULL REFERENCES identity,
        relation TEXT NOT NULL,
        to_term TEXT NOT NULL,
        to_rid INTEGER REFERENCES identity,
        state INTEGER NOT NULL DEFAULT 0,
        negative INTEGER NOT NULL DEFAULT 0,
        verifies INTEGER NOT NULL DEFAULT 0,
        UNIQUE(from_rid,relation,to_term)
    ))",
    "CREATE INDEX link_to ON link_key(to_rid,relation,k) WHERE to_rid IS NOT NULL",
    "CREATE INDEX alias_from_active ON link_key(from_rid,relation,k) WHERE to_rid IS NOT NULL AND state>=2",
    "CREATE INDEX alias_to_active ON link_key(to_rid,relation,k) WHERE to_rid IS NOT NULL AND state>=2",
    "CREATE INDEX link_verified ON link_key(from_rid) WHERE verifies=1",
    R"(CREATE TABLE annotation_key(
        k INTEGER PRIMARY KEY,
        listener_rid INTEGER NOT NULL REFERENCES identity,
        subject_rid INTEGER NOT NULL REFERENCES identity,
        kind TEXT NOT NULL,
        UNIQUE(listener_rid,subject_rid,kind)
    ))",
    "CREATE INDEX annotation_subject ON annotation_key(subject_rid,kind,listener_rid)",
    R"(CREATE TABLE link(
        rid INTEGER PRIMARY KEY REFERENCES record,
        k INTEGER NOT NULL REFERENCES link_key,
        origin_rid INTEGER NOT NULL REFERENCES identity,
        state TEXT NOT NULL,
        private_rid INTEGER REFERENCES identity,
        private_derived INTEGER NOT NULL
    ))",
    "CREATE INDEX link_revision ON link(k,rid)",
    "CREATE INDEX link_origin ON link(origin_rid,k)",
    R"(CREATE TABLE annotation(
        rid INTEGER PRIMARY KEY REFERENCES record,
        k INTEGER NOT NULL REFERENCES annotation_key,
        origin_rid INTEGER NOT NULL REFERENCES identity,
        state TEXT NOT NULL,
        edit_rid INTEGER REFERENCES identity
    ))",
    "CREATE INDEX annotation_revision ON annotation(k,rid)",
    "CREATE INDEX annotation_origin ON annotation(origin_rid,k)",
    "CREATE INDEX annotation_edit ON annotation(edit_rid,rid)",
    R"(CREATE TABLE link_parent(
        child INTEGER NOT NULL REFERENCES link,
        parent INTEGER NOT NULL REFERENCES identity,
        k INTEGER NOT NULL REFERENCES link_key,
        disposition INTEGER NOT NULL DEFAULT 0,
        PRIMARY KEY(child,parent)
    ) WITHOUT ROWID)",
    "CREATE INDEX link_parent_reverse ON link_parent(parent,child,k)",
    "CREATE INDEX link_parent_key ON link_parent(k,child,parent)",
    "CREATE INDEX link_void ON link_parent(k,child,parent,disposition) WHERE disposition>=2",
    R"(CREATE TABLE annotation_parent(
        child INTEGER NOT NULL REFERENCES annotation,
        parent INTEGER NOT NULL REFERENCES identity,
        k INTEGER NOT NULL REFERENCES annotation_key,
        disposition INTEGER NOT NULL DEFAULT 0,
        PRIMARY KEY(child,parent)
    ) WITHOUT ROWID)",
    "CREATE INDEX annotation_parent_reverse ON annotation_parent(parent,child,k)",
    "CREATE INDEX annotation_parent_key ON annotation_parent(k,child,parent)",
    "CREATE INDEX annotation_void ON annotation_parent(k,child,parent,disposition) WHERE disposition>=2",
    R"(CREATE TABLE cites(
        revision_rid INTEGER NOT NULL REFERENCES record,
        cited_rid INTEGER NOT NULL REFERENCES identity,
        PRIMARY KEY(revision_rid,cited_rid)
    ) WITHOUT ROWID)",
    "CREATE INDEX cites_reverse ON cites(cited_rid,revision_rid)",
    R"(CREATE TABLE link_head(
        k INTEGER NOT NULL REFERENCES link_key,
        rid INTEGER NOT NULL REFERENCES link,
        PRIMARY KEY(k,rid)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE annotation_head(
        k INTEGER NOT NULL REFERENCES annotation_key,
        rid INTEGER NOT NULL REFERENCES annotation,
        PRIMARY KEY(k,rid)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE alias(
        relation TEXT NOT NULL,
        member_rid INTEGER NOT NULL REFERENCES identity,
        pre_rid INTEGER NOT NULL REFERENCES identity,
        canon_rid INTEGER NOT NULL REFERENCES identity,
        PRIMARY KEY(relation,member_rid)
    ) WITHOUT ROWID)",
    "CREATE INDEX alias_canon ON alias(relation,canon_rid,member_rid)",
    "CREATE INDEX alias_pre ON alias(relation,pre_rid,member_rid)",
    R"(CREATE TABLE alias_inert(
        relation TEXT NOT NULL,
        pre_rid INTEGER NOT NULL REFERENCES identity,
        k INTEGER NOT NULL REFERENCES link_key,
        reason INTEGER NOT NULL,
        PRIMARY KEY(relation,pre_rid,k)
    ) WITHOUT ROWID)",
};

inline constexpr const char *viewSchema[] = {
    R"(CREATE TABLE identifier_link(
        normalized TEXT NOT NULL,
        k INTEGER NOT NULL REFERENCES link_key,
        PRIMARY KEY(normalized,k)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE identifier_observation(
        literal TEXT NOT NULL,
        rid INTEGER NOT NULL REFERENCES evidence,
        kind INTEGER NOT NULL CHECK(kind IN (0,1)),
        PRIMARY KEY(literal,rid,kind)
    ) WITHOUT ROWID)",
};

inline constexpr const char *commandSchema[] = {
    R"(CREATE TABLE ops_command(
        client_id TEXT PRIMARY KEY NOT NULL,
        kind TEXT NOT NULL CHECK(kind IN ('catalogue','trust','annotation')),
        body BLOB NOT NULL,
        result BLOB NOT NULL,
        accepted_frontier INTEGER NOT NULL CHECK(typeof(accepted_frontier)='integer' AND accepted_frontier>=0)
    ) WITHOUT ROWID)",
};

inline constexpr const char *observationSchema[] = {
    R"(CREATE TABLE ops_observation_identity(
        extension TEXT NOT NULL COLLATE BINARY,
        account TEXT NOT NULL COLLATE BINARY,
        service TEXT NOT NULL COLLATE BINARY,
        item TEXT NOT NULL COLLATE BINARY,
        opaque_key TEXT NOT NULL COLLATE BINARY,
        subject_kind INTEGER NOT NULL,
        record_kind TEXT NOT NULL COLLATE BINARY,
        public_id TEXT NOT NULL COLLATE BINARY UNIQUE REFERENCES identity(public_id),
        PRIMARY KEY(extension,account,service,item,opaque_key,subject_kind,record_kind)
    ) WITHOUT ROWID)",
};

inline constexpr const char *observationCoordinateSchema[] = {
    R"(CREATE TABLE ops_observation_identity(
        scope INTEGER NOT NULL CHECK(scope IN (0,1)),
        extension TEXT NOT NULL COLLATE BINARY,
        account TEXT NOT NULL COLLATE BINARY,
        service TEXT NOT NULL COLLATE BINARY,
        item TEXT NOT NULL COLLATE BINARY,
        opaque_key TEXT NOT NULL COLLATE BINARY,
        record_kind TEXT NOT NULL COLLATE BINARY,
        public_id TEXT NOT NULL COLLATE BINARY REFERENCES identity(public_id),
        PRIMARY KEY(scope,extension,account,service,item,opaque_key,record_kind),
        CHECK((scope=0 AND extension='' AND account='') OR (scope=1 AND extension<>'' AND account<>''))
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_observation_by_id ON ops_observation_identity(public_id,record_kind)",
    R"(CREATE TABLE ops_observation_identity_v29(
        extension TEXT NOT NULL COLLATE BINARY,
        account TEXT NOT NULL COLLATE BINARY,
        service TEXT NOT NULL COLLATE BINARY,
        item TEXT NOT NULL COLLATE BINARY,
        opaque_key TEXT NOT NULL COLLATE BINARY,
        subject_kind INTEGER NOT NULL,
        record_kind TEXT NOT NULL COLLATE BINARY,
        public_id TEXT NOT NULL COLLATE BINARY REFERENCES identity(public_id),
        PRIMARY KEY(extension,account,service,item,opaque_key,subject_kind,record_kind)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_observation_v29_coordinate ON ops_observation_identity_v29(extension,account,service,item,opaque_key,record_kind)",
    "CREATE INDEX ops_observation_v29_by_id ON ops_observation_identity_v29(public_id,record_kind)",
    R"(CREATE TABLE ops_local_credit_artist(
        subject_id TEXT NOT NULL COLLATE BINARY REFERENCES identity(public_id),
        slot_index INTEGER NOT NULL CHECK(slot_index>=0),
        credit_name TEXT NOT NULL COLLATE BINARY,
        artist_id TEXT NOT NULL COLLATE BINARY REFERENCES identity(public_id),
        PRIMARY KEY(subject_id,slot_index,credit_name)
    ) WITHOUT ROWID)",
};

inline constexpr const char *filePlacementSchema[] = {
    R"(CREATE TABLE ops_file_root(
        root INTEGER PRIMARY KEY,
        absolute_path TEXT COLLATE BINARY NOT NULL UNIQUE,
        epoch INTEGER NOT NULL CHECK(typeof(epoch)='integer' AND epoch>0)
    ))",
    R"(CREATE TABLE ops_file_placement(
        root INTEGER NOT NULL REFERENCES ops_file_root,
        relative_path TEXT COLLATE BINARY NOT NULL,
        file_rid INTEGER NOT NULL UNIQUE REFERENCES identity,
        version INTEGER NOT NULL CHECK(typeof(version)='integer' AND version>0),
        byte_size INTEGER NOT NULL CHECK(typeof(byte_size)='integer' AND byte_size>=0),
        mtime_seconds INTEGER NOT NULL CHECK(typeof(mtime_seconds)='integer'),
        mtime_nanoseconds INTEGER CHECK(mtime_nanoseconds IS NULL OR
            (typeof(mtime_nanoseconds)='integer' AND mtime_nanoseconds BETWEEN 0 AND 999999999)),
        present INTEGER NOT NULL CHECK(present IN (0,1)),
        pending INTEGER NOT NULL CHECK(pending IN (0,1)),
        PRIMARY KEY(root,relative_path)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_file_pending ON ops_file_placement(root,relative_path) WHERE present=1 AND pending=1"
};

inline constexpr const char *fileCaptureSchema[] = {
    R"(CREATE TABLE ops_file_capture(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_placement(file_rid),
        version INTEGER NOT NULL CHECK(version>0),
        byte_size INTEGER NOT NULL CHECK(byte_size>=0),
        mtime_seconds INTEGER NOT NULL,
        mtime_nanoseconds INTEGER NOT NULL CHECK(mtime_nanoseconds BETWEEN 0 AND 999999999),
        recording TEXT NOT NULL REFERENCES identity(public_id),
        track TEXT REFERENCES identity(public_id),
        assignments BLOB NOT NULL,
        evidence TEXT NOT NULL REFERENCES identity(public_id),
        archive BLOB NOT NULL,
        archive_size INTEGER NOT NULL CHECK(archive_size>0),
        comparable BLOB NOT NULL,
        subject_evidence BLOB NOT NULL,
        observed_at INTEGER NOT NULL
    ))",
    R"(CREATE TABLE ops_file_failure(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_placement(file_rid),
        version INTEGER NOT NULL CHECK(version>0)
    ))",
    R"(CREATE TABLE ops_file_scan_result(
        root INTEGER PRIMARY KEY REFERENCES ops_file_root,
        epoch INTEGER NOT NULL CHECK(epoch>0),
        at INTEGER NOT NULL,
        succeeded INTEGER NOT NULL CHECK(succeeded IN (0,1))
    ))"
};

inline constexpr const char *scannerSourceSchema[] = {
    R"(CREATE TABLE ops_file_root_unavailable(
        root INTEGER PRIMARY KEY REFERENCES ops_file_root
    ))",
    R"(CREATE TABLE ops_file_slot_assertion(
        file_rid INTEGER NOT NULL REFERENCES ops_file_placement(file_rid),
        track_rid INTEGER NOT NULL REFERENCES track(track_rid),
        revision_rid INTEGER NOT NULL REFERENCES link,
        PRIMARY KEY(file_rid,track_rid)
    ) WITHOUT ROWID)"
};

inline constexpr const char *bindingSchema[] = {
    R"(CREATE TABLE ops_binding_scan_recording(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_placement(file_rid),
        revision_rid INTEGER NOT NULL REFERENCES link
    ))",
    R"(CREATE TABLE ops_binding_installation(
        singleton INTEGER PRIMARY KEY CHECK(singleton=1),
        device TEXT NOT NULL,
        inode TEXT NOT NULL
    ))",
    R"(CREATE TABLE ops_binding_restore(
        file_rid INTEGER NOT NULL REFERENCES identity,
        target TEXT NOT NULL REFERENCES identity(public_id),
        recording TEXT NOT NULL REFERENCES identity(public_id),
        evidence TEXT NOT NULL REFERENCES identity(public_id),
        root TEXT NOT NULL,
        relative_path TEXT NOT NULL,
        root_device TEXT NOT NULL,
        root_inode TEXT NOT NULL,
        digest TEXT NOT NULL,
        source_generation TEXT NOT NULL,
        source_origin TEXT NOT NULL,
        source_stamp TEXT NOT NULL,
        bundle_digest TEXT NOT NULL,
        heads BLOB NOT NULL,
        play_heads BLOB NOT NULL,
        status TEXT NOT NULL,
        PRIMARY KEY(file_rid,target)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_binding_restore_evidence ON ops_binding_restore(evidence,file_rid,target)",
    "CREATE INDEX ops_binding_restore_digest ON ops_binding_restore(digest)",
    "CREATE INDEX ops_binding_restore_root ON ops_binding_restore(root)",
    "CREATE INDEX ops_binding_restore_pending ON ops_binding_restore(file_rid,target) WHERE status='pending'",
    R"(CREATE TABLE ops_binding_work(
        scope TEXT NOT NULL,
        subject TEXT NOT NULL,
        pending INTEGER NOT NULL,
        reason TEXT NOT NULL,
        PRIMARY KEY(scope,subject)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_binding_tag_value(
        file_rid INTEGER NOT NULL REFERENCES ops_file_capture,
        claim TEXT NOT NULL,
        evidence TEXT NOT NULL REFERENCES identity(public_id),
        PRIMARY KEY(file_rid,claim)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_binding_tag_claim ON ops_binding_tag_value(claim,evidence)",
    "CREATE INDEX ops_binding_candidate ON ops_binding_work(subject) WHERE scope='recording' AND reason<>'qualified'",
    "CREATE INDEX ops_binding_pending ON ops_binding_work(scope,pending,subject)",
    R"(CREATE TABLE ops_binding_member(
        key TEXT NOT NULL,
        file_rid INTEGER NOT NULL REFERENCES ops_file_capture(file_rid),
        current INTEGER NOT NULL CHECK(current IN (0,1)),
        PRIMARY KEY(key,file_rid)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_binding_member_file ON ops_binding_member(file_rid,key)",
    R"(CREATE TABLE ops_binding_blocked_root(
        root INTEGER NOT NULL REFERENCES ops_file_root,
        key TEXT NOT NULL,
        PRIMARY KEY(root,key)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_binding_blocked_key ON ops_binding_blocked_root(key,root)",
    "CREATE INDEX ops_binding_capture_recording ON ops_file_capture(recording,file_rid)",
    "CREATE INDEX ops_binding_observation_record ON identifier_observation(rid,kind,literal)",
    "CREATE INDEX ops_binding_head_revision ON link_head(rid)",
    R"(CREATE TABLE ops_binding_revision(
        revision INTEGER PRIMARY KEY REFERENCES link,
        rule TEXT NOT NULL,
        subject TEXT NOT NULL,
        command TEXT NOT NULL
    ))",
    "CREATE INDEX ops_binding_revision_scope ON ops_binding_revision(rule,subject,revision)",
    R"(CREATE TABLE ops_binding_failed(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_placement(file_rid),
        root INTEGER NOT NULL REFERENCES ops_file_root(root)
    ))",
    "CREATE INDEX ops_binding_failed_root ON ops_binding_failed(root,file_rid)",
    R"(CREATE TABLE ops_binding_root(
        root INTEGER PRIMARY KEY REFERENCES ops_file_root,
        epoch INTEGER NOT NULL,
        device TEXT NOT NULL,
        inode TEXT NOT NULL,
        overflow INTEGER NOT NULL
    ))",
    R"(CREATE TABLE ops_binding_content(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_capture,
        first_serial INTEGER NOT NULL,
        version INTEGER NOT NULL,
        root_device TEXT,
        root_inode TEXT,
        file_device TEXT,
        file_inode TEXT,
        ctime_seconds INTEGER,
        ctime_nanoseconds INTEGER,
        whole TEXT,
        pcm TEXT,
        rate INTEGER,
        frames INTEGER,
        duration INTEGER,
        description BLOB
    ))",
    "CREATE INDEX ops_binding_unproved_content ON ops_binding_content(first_serial) WHERE whole IS NULL",
    "CREATE INDEX ops_binding_content_whole ON ops_binding_content(whole) WHERE whole IS NOT NULL",
    "CREATE INDEX ops_binding_content_pcm ON ops_binding_content(pcm,rate,frames) WHERE pcm IS NOT NULL",
    R"(CREATE TABLE ops_binding_loss(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_placement(file_rid),
        root INTEGER NOT NULL REFERENCES ops_file_root,
        epoch INTEGER NOT NULL,
        version INTEGER NOT NULL,
        serial INTEGER NOT NULL,
        reason TEXT NOT NULL
    ))",
    "CREATE INDEX ops_binding_loss_pending ON ops_binding_loss(reason,file_rid)",
    "CREATE INDEX ops_binding_loss_root ON ops_binding_loss(root)",
    R"(CREATE TABLE ops_binding_source(
        file_rid INTEGER NOT NULL REFERENCES ops_file_capture,
        target TEXT NOT NULL REFERENCES identity(public_id),
        capture_evidence TEXT NOT NULL REFERENCES identity(public_id),
        digest TEXT NOT NULL,
        former_rid INTEGER NOT NULL REFERENCES identity,
        rule TEXT NOT NULL,
        command TEXT NOT NULL,
        PRIMARY KEY(file_rid,target)
    ) WITHOUT ROWID)",
    "CREATE INDEX ops_binding_source_former ON ops_binding_source(former_rid,target,file_rid)",
    "CREATE INDEX ops_binding_source_command ON ops_binding_source(command,file_rid)",
    R"(CREATE TABLE ops_binding_policy(
        singleton INTEGER PRIMARY KEY CHECK(singleton=1),
        file_tags INTEGER NOT NULL,
        recording_mbids INTEGER NOT NULL,
        local_moves INTEGER NOT NULL,
        restored_bindings INTEGER NOT NULL,
        change_limit INTEGER NOT NULL
    ))"
};

inline constexpr const char *ratingIntentSchema[] = {
    R"(CREATE TABLE ops_rating_act(
        edit TEXT PRIMARY KEY REFERENCES identity(public_id),
        listener TEXT NOT NULL REFERENCES identity(public_id),
        recording TEXT NOT NULL REFERENCES identity(public_id),
        score INTEGER CHECK(score BETWEEN 0 AND 100),
        generation TEXT NOT NULL,
        installation TEXT NOT NULL,
        basis BLOB NOT NULL,
        revisions BLOB NOT NULL
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_rating_intent(
        intent INTEGER PRIMARY KEY,
        edit TEXT NOT NULL REFERENCES ops_rating_act,
        file_rid INTEGER NOT NULL REFERENCES identity,
        disposition INTEGER NOT NULL CHECK(disposition BETWEEN 0 AND 15),
        version INTEGER,
        evidence TEXT REFERENCES identity(public_id),
        binding BLOB NOT NULL,
        native BLOB CHECK(length(native)=56),
        attempt TEXT,
        claimed_frontier INTEGER,
        delivered_native BLOB CHECK(length(delivered_native)=56),
        UNIQUE(edit,file_rid)
    ))",
    "CREATE INDEX ops_rating_edit_page ON ops_rating_intent(edit,intent)",
    "CREATE INDEX ops_rating_file_history ON ops_rating_intent(file_rid,intent DESC)",
    "CREATE INDEX ops_rating_file_pending ON ops_rating_intent(file_rid) WHERE disposition=0",
    "CREATE INDEX ops_rating_queue ON ops_rating_intent(intent) WHERE disposition=0",
    R"(CREATE TABLE ops_rating_publication(
        intent INTEGER PRIMARY KEY REFERENCES ops_rating_intent,
        attempt TEXT NOT NULL,
        manifest BLOB NOT NULL CHECK(length(manifest) BETWEEN 1 AND 8192),
        settled INTEGER NOT NULL DEFAULT 0 CHECK(settled IN (0,1))
    ))",
    "CREATE INDEX ops_rating_recovery ON ops_rating_publication(intent) WHERE settled=0"
};

// Whether anything but a scan stands behind a recording is asked for each moved
// file, so none of these questions may read a whole table.
inline constexpr const char *movedSourceSchema[] = {
    "CREATE INDEX ops_track_owner_release ON track_owner(release_rid)",
    "CREATE INDEX occurrence_recording ON occurrence(recording_rid) WHERE recording_rid IS NOT NULL",
    "CREATE INDEX occurrence_bound ON occurrence(bound_to_rid) WHERE bound_to_rid IS NOT NULL",
    "CREATE INDEX ops_rating_act_recording ON ops_rating_act(recording)",
    "CREATE INDEX ops_binding_restore_target ON ops_binding_restore(target)",
    "CREATE INDEX ops_binding_restore_recording ON ops_binding_restore(recording)"
};

inline constexpr const char *sourceSchema = R"(CREATE TABLE ops_source_group(
    canonical TEXT PRIMARY KEY NOT NULL COLLATE BINARY REFERENCES identity(public_id),
    body BLOB NOT NULL CHECK(typeof(body)='blob' AND length(body)>0)
) WITHOUT ROWID)";

static_assert(static_cast<int>(musicdata::LinkState::Inactive) == 0);
static_assert(static_cast<int>(musicdata::LinkState::Candidate) == 1);
static_assert(static_cast<int>(musicdata::LinkState::Rejected) == 2);
static_assert(static_cast<int>(musicdata::LinkState::Accepted) == 3);
static_assert(static_cast<int>(musicdata::LinkState::Conflicted) == 4);

}
