#pragma once

namespace muzaiten::domain::detail {

inline constexpr const char *stampSchema = R"(CREATE TABLE ops_stamp(
        serial INTEGER PRIMARY KEY CHECK(serial>0),
        token TEXT NOT NULL
    ))";

inline constexpr const char *corePairSchema[] = {
    stampSchema,
    R"(CREATE TABLE ops_pair_event(
        seq INTEGER NOT NULL UNIQUE CHECK(typeof(seq)='integer' AND seq>0),
        token TEXT PRIMARY KEY NOT NULL,
        command_id TEXT UNIQUE,
        request BLOB,
        effect BLOB NOT NULL,
        core_frontier INTEGER NOT NULL,
        core_changed INTEGER NOT NULL,
        state INTEGER NOT NULL DEFAULT 0 CHECK(state IN (0,1,2)),
        CHECK((command_id IS NULL)=(request IS NULL))
    ))",
    R"(CREATE TABLE ops_pair_progress(
        singleton INTEGER PRIMARY KEY CHECK(singleton=1),
        history_origin TEXT NOT NULL,
        settled INTEGER NOT NULL DEFAULT 0 CHECK(settled>=0),
        quarantined INTEGER NOT NULL DEFAULT 0 CHECK(quarantined BETWEEN 0 AND settled),
        first_quarantine TEXT,
        CHECK((first_quarantine IS NULL)=(quarantined=0))
    ))",
};

inline constexpr const char *historyPairSchema[] = {
    stampSchema,
    R"(CREATE TABLE ops_pair_receipt(
        seq INTEGER NOT NULL UNIQUE CHECK(typeof(seq)='integer' AND seq>0),
        token TEXT PRIMARY KEY NOT NULL,
        core_frontier INTEGER NOT NULL,
        history_frontier INTEGER NOT NULL,
        history_changed INTEGER NOT NULL,
        diagnostic TEXT
    ))",
    R"(CREATE TABLE ops_dirty_listen(
        seq INTEGER NOT NULL REFERENCES ops_pair_receipt(seq),
        listen_id TEXT NOT NULL,
        PRIMARY KEY(seq,listen_id)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE ops_history_provenance(
        origin TEXT NOT NULL,
        subject TEXT NOT NULL,
        PRIMARY KEY(origin,subject)
    ) WITHOUT ROWID)",
    "CREATE INDEX history_by_listener ON history_lineage(listener_id,rid)",
    "CREATE INDEX history_by_recording ON history_listen(recording_id,public_id)",
    "CREATE INDEX history_by_file ON history_listen(file_id,public_id)",
    "CREATE INDEX history_by_listing ON history_listen(listing_id,public_id)",
    "CREATE INDEX history_by_connection ON history_listen(connection_id,public_id)",
    "CREATE INDEX ops_history_binding_target ON history_assertion_key(kind,second,third,first)",
};

}
