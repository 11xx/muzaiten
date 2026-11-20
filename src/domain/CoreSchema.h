#pragma once

namespace muzaiten::domain::detail {

inline constexpr int applicationId = 0x4d5a434f; // MZCO
inline constexpr int schemaVersion = 1;

// The exact definitions are also the constant-size installation check.
inline constexpr const char *schema[] = {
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

}
