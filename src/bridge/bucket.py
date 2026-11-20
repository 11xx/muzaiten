"""Qualify a whole synthetic MBID bucket before a separately attributed acceptance."""

from itertools import combinations

from capture import require


def qualify(copies, anchors, *, accept=False, prior=()):
    members = sorted(copy["id"] for copy in copies)
    require(len(set(members)) == len(members), "duplicate MBID bucket member")
    keys = {copy["key"] for copy in copies}
    require(len(keys) <= 1, "mixed MBID bucket")
    # Only independently verified authority or human decisions enter this
    # input. This rule's prior aliases never become independent destinations.
    destinations = {anchor["component"] for anchor in anchors if anchor["qualified"]}
    durations = [copy["duration_ms"] for copy in copies]
    reasons = []
    if len(destinations) > 1:
        reasons.append("competing-destinations")
    if not destinations:
        reasons.append("no-qualified-destination")
    if any(value is None or value <= 0 for value in durations):
        reasons.append("missing-duration")
    if any(abs(a - b) > 2000 for a, b in combinations((n for n in durations if n), 2)):
        reasons.append("incompatible-duration")
    if any(copy.get("negative", False) for copy in copies):
        reasons.append("standing-negative")
    if not accept:
        reasons.append("no-acceptance-act")
    aliases = [[member, next(iter(destinations))] for member in members if not reasons and member not in destinations]
    retractions = [edge for edge in prior if edge not in aliases]
    return {"members": members, "anchors": sorted(destinations), "reasons": reasons,
            "aliases": aliases, "retractions": retractions}
