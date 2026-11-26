#pragma once

namespace muzaiten::domain::detail {

inline constexpr unsigned historyApplicationId = 0x4d5a4849; // MZHI
inline constexpr unsigned initialHistorySchemaVersion = 1;
inline constexpr unsigned pairedHistorySchemaVersion = 2;
inline constexpr unsigned componentHistorySchemaVersion = 3;
inline constexpr unsigned singletonHistorySchemaVersion = 4;
inline constexpr unsigned runtimeHistorySchemaVersion = 5;
inline constexpr unsigned timelineHistorySchemaVersion = 6;
inline constexpr unsigned selectionHistorySchemaVersion = 7;
inline constexpr unsigned recoveryOccurrenceHistorySchemaVersion = 8;
inline constexpr unsigned historySchemaVersion = 9;

inline constexpr auto recoveryOccurrenceSchema = R"(CREATE TABLE history_recovery_occurrence(
    listen TEXT PRIMARY KEY REFERENCES history_identity(public_id),
    occurrence TEXT NOT NULL
) WITHOUT ROWID)";

inline constexpr const char *historySelectionIndexes[] = {
    "CREATE INDEX history_lineage_listener ON history_lineage(listener_id,rid)",
    "CREATE INDEX history_link_target ON history_assertion_key(second,third,k) WHERE kind='link'",
};

inline constexpr const char *historyTimelineSchema[] = {
    R"(CREATE TABLE history_timeline(
        rid INTEGER PRIMARY KEY REFERENCES history_listen,
        utc_order BLOB NOT NULL,
        public_id TEXT NOT NULL,
        locally_recorded INTEGER NOT NULL CHECK(locally_recorded IN (0,1))
    ))",
    "CREATE INDEX history_timeline_recent ON history_timeline((utc_order<X'02') DESC,utc_order DESC,public_id DESC)",
    R"(CREATE TRIGGER history_timeline_native AFTER INSERT ON ops_command
        WHEN new.kind='native-listen' BEGIN
        INSERT INTO history_timeline SELECT rid,utc_order,public_id,1 FROM history_listen WHERE public_id=new.listen_id;
    END)",
};

inline constexpr const char *historyRuntimeSchema[] = {
    R"(CREATE TABLE history_runtime(
        sequence INTEGER PRIMARY KEY,
        event_id TEXT NOT NULL UNIQUE,
        kind TEXT NOT NULL,
        body BLOB NOT NULL
    ))",
    "CREATE INDEX history_runtime_kind ON history_runtime(kind,sequence DESC)",
};

inline constexpr const char *historySchema[] = {
    R"(CREATE TABLE history_meta(
        singleton INTEGER PRIMARY KEY CHECK(singleton=1),
        local_generation TEXT NOT NULL,
        listener_id TEXT NOT NULL,
        writer_origin TEXT NOT NULL,
        core_writer_origin TEXT NOT NULL,
        frontier INTEGER NOT NULL CHECK(typeof(frontier)='integer' AND frontier>=0),
        native_history TEXT REFERENCES history_identity(public_id)
    ))",
    R"(CREATE TABLE history_identity(
        rid INTEGER PRIMARY KEY,
        public_id TEXT NOT NULL COLLATE BINARY UNIQUE,
        required_kind TEXT NOT NULL
    ))",
    R"(CREATE TABLE history_record(
        rid INTEGER PRIMARY KEY REFERENCES history_identity,
        kind TEXT NOT NULL,
        body BLOB NOT NULL
    ))",
    R"(CREATE TABLE history_lineage(
        rid INTEGER PRIMARY KEY REFERENCES history_record,
        listener_id TEXT NOT NULL,
        kind TEXT NOT NULL
    ))",
    R"(CREATE TABLE history_listen(
        rid INTEGER PRIMARY KEY REFERENCES history_record,
        history_rid INTEGER NOT NULL REFERENCES history_identity,
        utc_order BLOB NOT NULL,
        public_id TEXT NOT NULL,
        witness TEXT NOT NULL,
        recording_id TEXT,
        file_id TEXT,
        listing_id TEXT,
        connection_id TEXT
    ))",
    "CREATE INDEX history_listen_page ON history_listen(history_rid,utc_order,public_id)",
    "CREATE INDEX history_listen_witness ON history_listen(history_rid,witness)",
    R"(CREATE TABLE history_evidence(
        rid INTEGER PRIMARY KEY REFERENCES history_record,
        subject_rid INTEGER NOT NULL REFERENCES history_identity,
        kind TEXT NOT NULL
    ))",
    "CREATE INDEX history_evidence_subject ON history_evidence(subject_rid,kind,rid)",
    R"(CREATE TABLE history_assertion_key(
        k INTEGER PRIMARY KEY,
        kind TEXT NOT NULL,
        first TEXT NOT NULL,
        second TEXT NOT NULL,
        third TEXT NOT NULL,
        UNIQUE(kind,first,second,third)
    ))",
    R"(CREATE TABLE history_revision(
        rid INTEGER PRIMARY KEY REFERENCES history_record,
        k INTEGER NOT NULL REFERENCES history_assertion_key,
        state TEXT NOT NULL
    ))",
    "CREATE INDEX history_revision_key ON history_revision(k,rid)",
    R"(CREATE TABLE history_parent(
        child INTEGER NOT NULL REFERENCES history_revision,
        parent INTEGER NOT NULL REFERENCES history_identity,
        k INTEGER NOT NULL REFERENCES history_assertion_key,
        disposition INTEGER NOT NULL DEFAULT 0,
        PRIMARY KEY(child,parent)
    ) WITHOUT ROWID)",
    "CREATE INDEX history_parent_key ON history_parent(k,child,parent)",
    "CREATE INDEX history_parent_target ON history_parent(parent,k)",
    R"(CREATE TABLE history_head(
        k INTEGER NOT NULL REFERENCES history_assertion_key,
        rid INTEGER NOT NULL REFERENCES history_revision,
        PRIMARY KEY(k,rid)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE history_citation(
        revision INTEGER NOT NULL REFERENCES history_revision,
        position INTEGER NOT NULL,
        target_id TEXT NOT NULL,
        PRIMARY KEY(revision,position)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_command(
        client_id TEXT PRIMARY KEY NOT NULL,
        kind TEXT NOT NULL,
        body BLOB NOT NULL,
        listen_id TEXT NOT NULL REFERENCES history_identity(public_id),
        history_id TEXT NOT NULL REFERENCES history_identity(public_id),
        accepted_frontier INTEGER NOT NULL CHECK(accepted_frontier>0)
    ) WITHOUT ROWID)",
};

}
