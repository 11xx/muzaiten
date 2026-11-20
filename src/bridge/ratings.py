"""Recover rating acts from their predecessor values and retain other evidence."""

from datetime import datetime, timezone

from capture import require

OVERLAYS = {"pending", "failed", "blocked_no_writable_path"}


def score(value):
    require(value is None or type(value) is int and 0 <= value <= 100, "invalid legacy rating")
    return value


def sqlite_utc(text):
    return int(datetime.strptime(text, "%Y-%m-%d %H:%M:%S").replace(tzinfo=timezone.utc).timestamp()) * 1000


def reconstruct(builder, path, track, rows, current, pending, tag):
    subject = builder.subject(path)
    scanned = score(track["rating_0_100"])
    snapshot = score(current["rating_0_100"]) if current else None
    overlay = pending and pending["status"] in OVERLAYS
    legacy = snapshot if snapshot is not None and (overlay or scanned is None) else scanned
    previous = None
    heads = {}
    reasons = []
    for event in rows:
        old = score(event["old_user_rating"])
        new = score(event["new_rating"])
        # The owner assigns event IDs. An immediately preceding event is
        # usable only if its resulting explicit value matches the observed old
        # value. A gap or mismatch leaves an independent head.
        parents = [previous] if previous in heads and heads[previous] == old else []
        revision = builder.rating(subject, ("event", event["id"]), new, event["occurred_at"] * 1000,
                                  parents, edit=True)
        if parents:
            del heads[previous]
        heads[revision] = new
        previous = revision
        fields = {"old_explicit": old, "old_effective": event["old_effective_rating"],
                  "surface": event["source_surface"], "radio": bool(event["radio_active"])}
        if event["playing_source"] is not None:
            fields["playing_source"] = event["playing_source"]
        builder.evidence(revision, "rating-context/1", fields, at=event["occurred_at"] * 1000)
        builder.evidence(revision, "org.muzaiten.native-row/1",
                         {"table": "rating_events", "rowid": event["id"], "columns": dict(event)})
    if current:
        if not rows or snapshot not in heads.values():
            revision = builder.rating(subject, ("snapshot", path), snapshot, sqlite_utc(current["updated_at"]))
            heads[revision] = snapshot
            if rows:
                reasons.append("snapshot-disagrees")
        builder.evidence(subject, "org.muzaiten.library-row/1",
                         {"table": "library.user_track_ratings", "columns": dict(current)})
    elif heads and None not in heads.values():
        reasons.append("absent-snapshot-unexplained")
    if pending:
        score(pending["rating_0_100"])
        builder.evidence(subject, "org.muzaiten.library-row/1",
                         {"table": "library.pending_track_rating_writes", "columns": dict(pending)})
        if current is None or snapshot != pending["rating_0_100"]:
            reasons.append("pending-disagrees")

    if tag:
        raw = tag["text"]
        builder.evidence(builder.file(path), "org.muzaiten.raw-rating/1", tag)
        known = tag["scale"] == "musicbee-compatible" and raw.isascii() and raw.isdecimal() and int(raw) <= 100
        if not known:
            reasons.append("unknown-tag-scale")
        elif not heads and not pending and scanned == min(100, ((int(raw) + 5) // 10) * 10):
            revision = builder.rating(subject, ("tag-observation", path), int(raw), 0)
            heads[revision] = int(raw)
        elif not heads:
            reasons.append("tag-scan-disagrees")
        elif None in heads.values():
            reasons.append("stale-tag-after-clear")
        elif heads and any(value != int(raw) for value in heads.values()):
            if not pending and rows and len(heads) == 1 and previous in heads and tag.get("completion") == {
                    "event": rows[-1]["id"], "accepted": heads[previous]}:
                reasons.append("completed-explicit-diverges")
            elif not pending:
                reasons.append("write-completion-unknown")
            else:
                reasons.append("tag-disagrees")
    if len(heads) > 1:
        reasons.append("competing-heads")
    builder.evidence(subject, "org.muzaiten.rating-reconstruction/1",
                     {"legacy_effective": legacy, "reasons": reasons, "heads": sorted(heads)})
    return {"legacy_effective": legacy, "reasons": reasons, "heads": heads}
