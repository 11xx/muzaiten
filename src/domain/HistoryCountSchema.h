#pragma once

namespace muzaiten::domain::detail {

inline constexpr auto historyCountComponentV3 = R"(CREATE TABLE history_count_component(
        root INTEGER PRIMARY KEY REFERENCES history_listen,
        listener TEXT NOT NULL,
        exclusion INTEGER NOT NULL,
        ambiguous INTEGER NOT NULL,
        rule TEXT NOT NULL
    ))";
inline constexpr auto historyCountScopeV3 = "CREATE INDEX history_count_scope ON history_count_component(listener,root)";
inline constexpr auto historyCountSubjectV3 = "CREATE INDEX history_count_subject ON history_assertion_key(kind,second,third,first)";

inline constexpr auto historyCountEditOriginSchema = R"(CREATE TABLE history_count_edit_origin(
        origin TEXT NOT NULL,
        edit TEXT NOT NULL,
        PRIMARY KEY(origin,edit)
    ) WITHOUT ROWID)";

inline constexpr const char *historyCountSchema[] = {
    R"(CREATE TABLE history_count_base(
        history_rid INTEGER NOT NULL REFERENCES history_identity,
        recording TEXT NOT NULL,
        entries INTEGER NOT NULL CHECK(entries>=0),
        PRIMARY KEY(history_rid,recording)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE history_count_lineage(
        history_rid INTEGER PRIMARY KEY REFERENCES history_identity,
        entries INTEGER NOT NULL CHECK(entries>0)
    ))",
    R"(CREATE TABLE history_count_cut(
        singleton INTEGER PRIMARY KEY CHECK(singleton=1),
        sequence INTEGER NOT NULL,
        frontier INTEGER NOT NULL,
        dirty INTEGER NOT NULL CHECK(dirty IN (0,1))
    ))",
    R"(CREATE TABLE history_count_dirty(
        listen TEXT PRIMARY KEY NOT NULL
    ) WITHOUT ROWID)",
    R"(CREATE TABLE history_count_member(
        rid INTEGER PRIMARY KEY REFERENCES history_listen,
        root INTEGER NOT NULL REFERENCES history_count_component,
        neighbourhood TEXT NOT NULL
    ))",
    "CREATE INDEX history_count_root ON history_count_member(root,rid)",
    "CREATE INDEX history_count_neighbourhood ON history_count_member(neighbourhood,rid)",
    R"(CREATE TABLE history_count_target(
        root INTEGER NOT NULL REFERENCES history_count_component,
        recording TEXT NOT NULL,
        PRIMARY KEY(root,recording)
    ) WITHOUT ROWID)",
    R"(CREATE TABLE history_count_link(
        k INTEGER PRIMARY KEY REFERENCES history_assertion_key,
        state INTEGER NOT NULL,
        reason INTEGER,
        first_listener TEXT NOT NULL,
        third_listener TEXT NOT NULL
    ))",
    "CREATE INDEX history_count_link_from ON history_count_link(first_listener,k)",
    "CREATE INDEX history_count_link_to ON history_count_link(third_listener,k)",
    R"(CREATE TABLE history_count_edit(
        edit TEXT NOT NULL,
        rid INTEGER NOT NULL REFERENCES history_revision,
        PRIMARY KEY(edit,rid)
    ) WITHOUT ROWID)",
    "CREATE INDEX history_count_qualified ON history_evidence(subject_rid) WHERE kind='qualified/1'",
    "CREATE INDEX history_count_effect ON ops_dirty_listen(listen_id,seq)",
    R"(CREATE TRIGGER history_count_listen_insert AFTER INSERT ON history_listen BEGIN
        INSERT INTO history_count_base VALUES(new.history_rid,COALESCE(new.recording_id,''),1)
            ON CONFLICT(history_rid,recording) DO UPDATE SET entries=entries+1;
        INSERT INTO history_count_lineage VALUES(new.history_rid,1)
            ON CONFLICT(history_rid) DO UPDATE SET entries=entries+1;
        INSERT INTO history_count_dirty SELECT new.public_id WHERE (
            EXISTS(SELECT 1 FROM history_assertion_key WHERE kind='link' AND first=new.public_id
                AND second IN ('same-listen','listen-of'))
            OR EXISTS(SELECT 1 FROM history_assertion_key WHERE kind='link' AND second='same-listen' AND third=new.public_id)
            OR EXISTS(SELECT 1 FROM history_assertion_key WHERE kind='annotation' AND second=new.public_id AND third='excluded/1')
        ) ON CONFLICT(listen) DO NOTHING;
    END)",
    R"(CREATE TRIGGER history_count_listen_update AFTER UPDATE OF recording_id ON history_listen
        WHEN old.recording_id IS NOT new.recording_id BEGIN
        UPDATE history_count_base SET entries=entries-1 WHERE history_rid=old.history_rid AND recording=COALESCE(old.recording_id,'');
        DELETE FROM history_count_base WHERE history_rid=old.history_rid AND recording=COALESCE(old.recording_id,'') AND entries=0;
        INSERT INTO history_count_base VALUES(new.history_rid,COALESCE(new.recording_id,''),1)
            ON CONFLICT(history_rid,recording) DO UPDATE SET entries=entries+1;
        INSERT INTO history_count_dirty SELECT new.public_id
            WHERE EXISTS(SELECT 1 FROM history_count_member WHERE rid=new.rid)
        ON CONFLICT(listen) DO NOTHING;
    END)",
    R"(CREATE TRIGGER history_count_lineage_insert AFTER INSERT ON history_lineage BEGIN
        INSERT INTO history_count_dirty SELECT l.public_id FROM history_listen l WHERE l.history_rid=new.rid
            AND (EXISTS(SELECT 1 FROM history_assertion_key WHERE kind='link' AND first=l.public_id
                    AND second IN ('same-listen','listen-of'))
                OR EXISTS(SELECT 1 FROM history_assertion_key WHERE kind='link' AND second='same-listen' AND third=l.public_id)
                OR EXISTS(SELECT 1 FROM history_assertion_key WHERE kind='annotation' AND second=l.public_id AND third='excluded/1'))
        ON CONFLICT(listen) DO NOTHING;
    END)",
    R"(CREATE TRIGGER history_count_revision_insert AFTER INSERT ON history_revision BEGIN
        INSERT INTO history_count_dirty
            SELECT CASE k.kind WHEN 'link' THEN k.first ELSE k.second END FROM history_assertion_key k
            WHERE k.k IN (SELECT new.k UNION SELECT p.k FROM history_parent p WHERE p.parent=new.rid)
                AND (k.kind='link' AND k.second IN ('same-listen','listen-of')
                    OR k.kind='annotation' AND k.third='excluded/1')
            UNION SELECT k.third FROM history_assertion_key k
            WHERE k.k=new.k AND k.kind='link' AND k.second='same-listen'
        ON CONFLICT(listen) DO NOTHING;
    END)",
    R"(CREATE TRIGGER history_count_revision_update AFTER UPDATE OF body ON history_record
        WHEN new.kind IN ('link','annotation') BEGIN
        INSERT INTO history_count_dirty
            SELECT CASE k.kind WHEN 'link' THEN k.first ELSE k.second END
            FROM history_revision v JOIN history_assertion_key k USING(k) WHERE v.rid=new.rid
                AND (k.kind='link' AND k.second IN ('same-listen','listen-of')
                    OR k.kind='annotation' AND k.third='excluded/1')
            UNION SELECT k.second FROM history_count_edit changed JOIN history_count_edit e USING(edit)
                JOIN history_revision v ON v.rid=e.rid JOIN history_assertion_key k USING(k)
                WHERE changed.rid=new.rid AND k.third='excluded/1'
        ON CONFLICT(listen) DO NOTHING;
    END)",
    R"(CREATE TRIGGER history_count_edit_insert AFTER INSERT ON history_count_edit BEGIN
        INSERT INTO history_count_dirty
            SELECT k.second FROM history_count_edit e JOIN history_revision v USING(rid)
                JOIN history_assertion_key k USING(k) WHERE e.edit=new.edit AND k.third='excluded/1'
        ON CONFLICT(listen) DO NOTHING;
    END)",
};

inline constexpr const char *historySingletonCountSchema[] = {
    R"(CREATE TABLE history_count_component(
        root INTEGER PRIMARY KEY REFERENCES history_listen,
        listener TEXT NOT NULL,
        exclusion INTEGER NOT NULL,
        ambiguous INTEGER NOT NULL,
        rule TEXT NOT NULL,
        singleton_recording TEXT
    ))",

    R"(CREATE INDEX history_count_groups ON history_count_component(listener,root)
        WHERE singleton_recording IS NULL)",
    R"(CREATE TABLE history_count_singleton_delta(
        history_rid INTEGER NOT NULL REFERENCES history_identity,
        recording TEXT NOT NULL,
        bucket INTEGER NOT NULL CHECK((recording='' AND bucket BETWEEN 2 AND 4)
            OR (recording<>'' AND bucket IN (0,1))),
        entries INTEGER NOT NULL,
        PRIMARY KEY(history_rid,recording,bucket)
    ) WITHOUT ROWID)",
    R"(CREATE TRIGGER history_count_delta_compact AFTER UPDATE OF entries ON history_count_singleton_delta
        WHEN new.entries=0 BEGIN
        DELETE FROM history_count_singleton_delta
        WHERE history_rid=new.history_rid AND recording=new.recording AND bucket=new.bucket;
    END)",
};

}
