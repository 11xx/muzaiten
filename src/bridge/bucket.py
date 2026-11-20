"""Qualify a whole synthetic MBID bucket before a separately attributed acceptance."""

from itertools import combinations
from uuid import UUID

from capture import require


def well_formed_key(key):
    namespace, _, code = key.partition(":")
    if namespace != "musicbrainz-recording":
        return False
    try:
        value = UUID(code)
    except ValueError:
        return False
    return bool(value.int) and str(value) == code


def compatible(left, right):
    gap = abs(left - right)
    return gap <= 3000 or gap * 50 <= min(left, right)


def qualify(copies, anchors, *, accept=False, prior=()):
    members = sorted(copy["id"] for copy in copies)
    require(len(set(members)) == len(members), "duplicate MBID bucket member")
    keys = {copy["key"] for copy in copies}
    require(len(keys) <= 1, "mixed MBID bucket")
    # Only independently verified authority or human decisions enter this
    # input. This rule's prior aliases never become independent destinations.
    qualified = [anchor for anchor in anchors if anchor["qualified"]]
    destinations = {anchor["component"] for anchor in qualified}
    durations = [member.get("duration_ms") for member in [*copies, *qualified]]
    known = [value for value in durations if type(value) is int and value > 0]
    reasons = []
    if not all(well_formed_key(key) for key in keys):
        reasons.append("malformed-key")
    if len(destinations) > 1:
        reasons.append("competing-destinations")
    if not destinations:
        reasons.append("no-qualified-destination")
    if len(known) != len(durations):
        reasons.append("missing-duration")
    if any(not compatible(a, b) for a, b in combinations(known, 2)):
        reasons.append("incompatible-duration")
    if any(copy.get("negative", False) for copy in copies):
        reasons.append("standing-negative")
    if not accept:
        reasons.append("no-acceptance-act")
    aliases = [[member, next(iter(destinations))] for member in members if not reasons and member not in destinations]
    retractions = [edge for edge in prior if edge not in aliases]
    return {"members": members, "anchors": sorted(destinations), "reasons": reasons,
            "aliases": aliases, "retractions": retractions}
