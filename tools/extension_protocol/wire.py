"""Registry-driven UTF-8 JSONL framing, negotiation, error, scope, and leak validator."""

from __future__ import annotations

from collections import OrderedDict
from dataclasses import dataclass, field
import json
import math
from pathlib import Path
import re
import sys
from typing import Any
from urllib.parse import urlsplit

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from extension_protocol.schema_check import load_registry
else:
    from .schema_check import load_registry

SECRET_KEY_NAMES = {
    "access_token",
    "authorization",
    "credential",
    "credentials",
    "lease",
    "lease_id",
    "password",
    "refresh_token",
    "secret",
    "token",
    "uri",
    "url",
}

CATALOGUE_SUBJECT_KINDS = {
    "artist",
    "genre",
    "link",
    "playlist",
    "recording",
    "release",
    "release_group",
    "track",
    "work",
}


class WireViolation(ValueError):
    """Protocol-2 framing, negotiation, error, scope, payload, or leak violation."""

    def __init__(self, code: str, message: str, *, method: str | None = None) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message
        self.method = method


@dataclass
class PendingCall:
    wire_id: int
    method: str
    direction: str
    scoped: bool
    scope: tuple[str, int] | None
    is_bulk: bool
    credential_id: str | None = None
    credential_scope: str | None = None
    credential_provision: str | None = None
    credential_max_bytes: int | None = None
    credential_undeclared: bool = False
    switch_id: str | None = None
    target_account_id: str | None = None
    canceled: bool = False
    params: dict[str, Any] = field(default_factory=dict)


@dataclass
class PendingSwitch:
    wire_id: int
    account_id: str
    old_scope: tuple[str, int]
    replacement_scope: tuple[str, int] | None = None


@dataclass
class ConnectionState:
    active_scope: tuple[str, int] | None
    retired_scopes: set[tuple[str, int]]
    accounts: dict[str, str]
    generations: dict[str, int]
    switch_replacements: dict[str, tuple[str, int] | None]


@dataclass
class DirectionState:
    last_id: int = 0
    pending: dict[int, PendingCall] = field(default_factory=dict)
    cancel_pending: dict[int, PendingCall] = field(default_factory=dict)
    tombstones: OrderedDict[int, str] = field(default_factory=OrderedDict)

    def active_slots(self) -> int:
        return len(self.pending) + len(self.cancel_pending)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _has_control_chars(text: str) -> bool:
    return any(ord(ch) < 0x20 or ord(ch) == 0x7F or ch in ("\u2028", "\u2029") for ch in text)


def _reject_json_constant(token: str) -> Any:
    raise WireViolation("WIRE_INVALID_JSON", "non-standard JSON constant is forbidden")


def _check_json_depth(value: Any, max_depth: int, current: int = 0) -> None:
    if isinstance(value, float) and (math.isnan(value) or math.isinf(value)):
        raise WireViolation("WIRE_INVALID_JSON", "non-finite JSON number is forbidden")
    if isinstance(value, (dict, list)):
        if current >= max_depth:
            raise WireViolation("WIRE_DEPTH_EXCEEDED", f"JSON nesting exceeds depth limit {max_depth}")
        children = value.values() if isinstance(value, dict) else value
        for child in children:
            _check_json_depth(child, max_depth, current + 1)


def _valid_https_url(url: Any, max_bytes: int) -> bool:
    if not isinstance(url, str) or not url or len(url.encode("utf-8")) > max_bytes or _has_control_chars(url):
        return False
    parsed = urlsplit(url)
    if parsed.scheme != "https" or not parsed.hostname:
        return False
    if "@" in parsed.netloc:
        return False
    return True


def _extract_scope(obj: dict[str, Any]) -> tuple[str, int] | None:
    has_conn = "connection" in obj
    has_gen = "generation" in obj
    if not has_conn and not has_gen:
        return None
    if has_conn != has_gen:
        raise WireViolation("WIRE_BAD_SCOPE_ECHO", "partial connection/generation scope is forbidden")
    conn = obj["connection"]
    gen = obj["generation"]
    if not isinstance(conn, str) or not conn or not _is_int(gen) or gen < 1:
        raise WireViolation("WIRE_BAD_SCOPE_ECHO", "connection must be non-empty string and generation >= 1")
    return (conn, gen)


def validate_manifest(manifest: Any, registry: dict[str, Any]) -> dict[str, Any]:
    """Validate a protocol-2 extension manifest against registry.json bounds."""
    if not isinstance(manifest, dict):
        raise WireViolation("MANIFEST_INVALID", "manifest must be a JSON object")

    t = registry["transport"]
    m_spec = registry["manifest"]
    caps_by_name = {c["name"]: c for c in registry["capabilities"]}

    if manifest.get("manifest_version") != m_spec["manifest_version"]:
        raise WireViolation("MANIFEST_BAD_VERSION", "unsupported manifest_version")
    proto_versions = manifest.get("protocol_versions")
    if not isinstance(proto_versions, list) or t["protocol_version"] not in proto_versions:
        raise WireViolation("MANIFEST_BAD_PROTOCOL_VERSION", "manifest must advertise protocol_version 2")

    id_re = re.compile(m_spec["id_pattern"])
    service_re = re.compile(m_spec["service_token_pattern"])
    item_re = re.compile(m_spec["item_token_pattern"])

    ext_id = manifest.get("id")
    if not isinstance(ext_id, str) or not id_re.fullmatch(ext_id):
        raise WireViolation("MANIFEST_INVALID_ID", "invalid extension id")
    name = manifest.get("name")
    version = manifest.get("version")
    publisher = manifest.get("publisher", "")
    if (
        not isinstance(name, str)
        or not name
        or len(name) > m_spec["max_name_chars"]
        or not isinstance(version, str)
        or not version
        or len(version) > m_spec["max_version_chars"]
        or not isinstance(publisher, str)
        or len(publisher) > m_spec["max_publisher_chars"]
    ):
        raise WireViolation("MANIFEST_INVALID_METADATA", "invalid extension name, version, or publisher")

    if "secret_slots" in manifest:
        raise WireViolation("MANIFEST_RETIRED_SECRET_SLOTS", "protocol 2 replaces secret_slots with credentials")

    req_caps = manifest.get("capabilities", [])
    opt_caps = manifest.get("optional_capabilities", [])
    if not isinstance(req_caps, list) or not isinstance(opt_caps, list):
        raise WireViolation("MANIFEST_INVALID_CAPABILITIES", "capabilities lists must be arrays")
    if len(req_caps) > m_spec["max_capabilities"] or len(opt_caps) > m_spec["max_capabilities"]:
        raise WireViolation("MANIFEST_INVALID_CAPABILITIES", "too many declared capabilities")

    declared: set[str] = set()
    for cap in req_caps:
        if not isinstance(cap, str) or cap in declared:
            raise WireViolation("MANIFEST_INVALID_CAPABILITIES", f"invalid or duplicate capability {cap!r}")
        entry = caps_by_name.get(cap)
        if entry is None or entry["status"] != "active" or entry["optional_only"]:
            raise WireViolation("MANIFEST_UNSUPPORTED_REQUIRED_CAPABILITY",
                                f"capability {cap!r} cannot be required")
        declared.add(cap)
    for cap in opt_caps:
        if not isinstance(cap, str) or cap in declared or not id_re.fullmatch(cap):
            raise WireViolation("MANIFEST_INVALID_CAPABILITIES", f"invalid or duplicate optional capability {cap!r}")
        entry = caps_by_name.get(cap)
        if entry is not None and entry["status"] == "reserved":
            raise WireViolation("MANIFEST_RESERVED_CAPABILITY", f"reserved capability {cap!r} cannot be declared")
        declared.add(cap)

    for cap in declared:
        entry = caps_by_name.get(cap)
        if entry is None:
            continue
        for prereq in entry["requires_capabilities"]:
            if prereq not in declared:
                raise WireViolation("MANIFEST_MISSING_PREREQUISITE",
                                    f"capability {cap!r} requires {prereq!r}")

    # Credentials declaration (protocol 2)
    cred_spec = m_spec["credentials"]
    has_secrets = "secrets" in declared
    creds = manifest.get("credentials")
    if has_secrets:
        if not isinstance(creds, list) or not (cred_spec["min_entries"] <= len(creds) <= cred_spec["max_entries"]):
            raise WireViolation("MANIFEST_INVALID_CREDENTIALS", "secrets requires 1..16 credentials entries")
        seen_creds: set[str] = set()
        needs_connections = False
        for entry in creds:
            if not isinstance(entry, dict):
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", "credential entry must be an object")
            missing = set(cred_spec["required_fields"]) - set(entry.keys())
            if missing:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"credential missing fields: {sorted(missing)}")
            cid = entry["id"]
            if not isinstance(cid, str) or not id_re.fullmatch(cid) or cid in seen_creds:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid or duplicate credential id {cid!r}")
            seen_creds.add(cid)
            scope = entry["scope"]
            if scope not in cred_spec["scopes"]:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid credential scope {scope!r}")
            svc = entry["service"]
            if not isinstance(svc, str) or len(svc.encode("utf-8")) > m_spec["max_service_token_bytes"] or not service_re.fullmatch(svc):
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid credential service {svc!r}")
            kind = entry["kind"]
            if kind not in cred_spec["kinds"]:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid credential kind {kind!r}")
            provision = entry["provision"]
            if provision not in cred_spec["provisions"]:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid credential provision {provision!r}")
            if provision == "flow" and scope not in cred_spec["flow_allowed_scopes"]:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS",
                                    f"provision='flow' is forbidden for scope={scope!r}")
            if scope == "service" and provision not in cred_spec["service_allowed_provisions"]:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", "service credentials must use provision='user'")
            if entry["access"] not in cred_spec["access_modes"]:
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"unsupported credential access {entry['access']!r}")
            label = entry["label"]
            purpose = entry["purpose"]
            if (
                not isinstance(label, str)
                or not label.strip()
                or len(label) > cred_spec["max_label_chars"]
                or _has_control_chars(label)
                or "://" in label
            ):
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid credential label on {cid!r}")
            if (
                not isinstance(purpose, str)
                or not purpose.strip()
                or len(purpose) > cred_spec["max_purpose_chars"]
                or _has_control_chars(purpose)
                or "://" in purpose
            ):
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid credential purpose on {cid!r}")
            max_bytes = entry["max_bytes"]
            if not _is_int(max_bytes) or not (cred_spec["min_max_bytes"] <= max_bytes <= cred_spec["max_bytes_ceiling"]):
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid max_bytes on {cid!r}")
            req_for = entry["required_for"]
            if not isinstance(req_for, list) or any(not isinstance(c, str) or c not in declared for c in req_for):
                raise WireViolation("MANIFEST_INVALID_CREDENTIALS", f"invalid required_for on {cid!r}")
            if scope == "account":
                needs_connections = True
        if needs_connections and "connections" not in declared:
            raise WireViolation("MANIFEST_MISSING_PREREQUISITE",
                                "account-scoped credential requires 'connections' capability")
    elif creds is not None:
        raise WireViolation("MANIFEST_INVALID_CREDENTIALS", "credentials requires optional 'secrets' capability")

    # application_config
    if "application_config" in manifest:
        cfg = manifest["application_config"]
        cfg_spec = m_spec["application_config"]
        cfg_key_re = re.compile(cfg_spec["key_pattern"])
        if not isinstance(cfg, dict) or len(cfg) > cfg_spec["max_entries"]:
            raise WireViolation("MANIFEST_INVALID_APP_CONFIG", "application_config must be an object with <= 16 keys")
        for k, v in cfg.items():
            if not isinstance(k, str) or not cfg_key_re.fullmatch(k):
                raise WireViolation("MANIFEST_INVALID_APP_CONFIG", f"invalid application_config key {k!r}")
            if not isinstance(v, str) or len(v.encode("utf-8")) > cfg_spec["max_value_bytes"] or _has_control_chars(v):
                raise WireViolation("MANIFEST_INVALID_APP_CONFIG", f"invalid application_config value for {k!r}")

    # feedback.values
    if "feedback" in declared:
        fb = manifest.get("feedback")
        fb_spec = m_spec["feedback"]
        if not isinstance(fb, dict):
            raise WireViolation("MANIFEST_INVALID_FEEDBACK", "feedback capability requires manifest feedback.values")
        vals = fb.get("values")
        if (
            not isinstance(vals, list)
            or len(vals) < fb_spec["min_values"]
            or len(set(vals)) != len(vals)
            or any(v not in fb_spec["allowed_values"] for v in vals)
        ):
            raise WireViolation("MANIFEST_INVALID_FEEDBACK", "feedback.values must be a non-empty subset of like|dislike|clear")

    # destinations
    if "destinations" in manifest:
        if "catalogue" not in declared:
            raise WireViolation("MANIFEST_INVALID_DESTINATIONS", "destinations requires catalogue capability")
        dest_spec = m_spec["destinations"]
        dests = manifest["destinations"]
        if not isinstance(dests, list) or not (dest_spec["min_entries"] <= len(dests) <= dest_spec["max_entries"]):
            raise WireViolation("MANIFEST_INVALID_DESTINATIONS", "destinations must have 1..16 entries")
        seen_dests: set[str] = set()
        seen_roles: set[str] = set()
        for d in dests:
            if not isinstance(d, dict):
                raise WireViolation("MANIFEST_INVALID_DESTINATIONS", "destination entry must be object")
            did = d.get("id")
            label = d.get("label")
            if not isinstance(did, str) or not id_re.fullmatch(did) or did in seen_dests:
                raise WireViolation("MANIFEST_INVALID_DESTINATIONS", f"invalid or duplicate destination id {did!r}")
            if not isinstance(label, str) or not label.strip() or len(label) > dest_spec["max_label_chars"] or _has_control_chars(label):
                raise WireViolation("MANIFEST_INVALID_DESTINATIONS", f"invalid destination label on {did!r}")
            if "roles" in d:
                roles = d["roles"]
                if not isinstance(roles, list) or any(not isinstance(r, str) for r in roles):
                    raise WireViolation("MANIFEST_INVALID_DESTINATIONS", f"invalid destination roles on {did!r}")
                for r in roles:
                    if r in dest_spec["roles"]:
                        if r in seen_roles:
                            raise WireViolation("MANIFEST_DUPLICATE_ROLE", f"duplicate destination role {r!r}")
                        seen_roles.add(r)
            if "pagination" in d and d["pagination"] not in dest_spec["pagination_modes"]:
                raise WireViolation("MANIFEST_INVALID_DESTINATIONS", f"invalid destination pagination on {did!r}")
            seen_dests.add(did)

    # actions
    if "actions" in manifest:
        act_spec = m_spec["actions"]
        acts = manifest["actions"]
        if not isinstance(acts, list) or len(acts) > act_spec["max_entries"]:
            raise WireViolation("MANIFEST_INVALID_ACTIONS", "invalid actions list")
        seen_acts: set[str] = set()
        seen_act_roles: set[str] = set()
        for a in acts:
            if not isinstance(a, dict) or "actions" not in declared:
                raise WireViolation("MANIFEST_INVALID_ACTIONS", "action requires actions capability")
            aid = a.get("id")
            if not isinstance(aid, str) or not id_re.fullmatch(aid) or aid in seen_acts:
                raise WireViolation("MANIFEST_INVALID_ACTIONS", f"invalid or duplicate action id {aid!r}")
            seen_acts.add(aid)
            if a.get("placement") not in act_spec["placements"] or a.get("input") not in act_spec["inputs"]:
                raise WireViolation("MANIFEST_INVALID_ACTIONS", f"invalid placement/input on action {aid!r}")
            cat = a.get("catalogue")
            if cat is not None:
                if not isinstance(cat, dict) or cat.get("outcome") not in act_spec["catalogue_outcomes"]:
                    raise WireViolation("MANIFEST_INVALID_ACTIONS", f"invalid catalogue action config on {aid!r}")
                role = cat.get("role")
                if role is not None and role in act_spec["roles"]:
                    if role in seen_act_roles:
                        raise WireViolation("MANIFEST_DUPLICATE_ROLE", f"duplicate action role {role!r}")
                    seen_act_roles.add(role)

    # limits
    if "limits" in manifest:
        lims = manifest["limits"]
        lim_spec = m_spec["limits"]
        if not isinstance(lims, dict):
            raise WireViolation("MANIFEST_INVALID_LIMITS", "limits must be an object")
        for key in ("catalogue.page", "catalogue.search", "catalogue.detail"):
            if key in lims:
                entry = lims[key]
                if not isinstance(entry, dict) or not _is_int(entry.get("max_items")):
                    raise WireViolation("MANIFEST_INVALID_LIMITS", f"invalid limits[{key}]")
                if not (1 <= entry["max_items"] <= lim_spec[key]["max_items_ceiling"]):
                    raise WireViolation("MANIFEST_INVALID_LIMITS", f"limits[{key}].max_items out of bounds")
        if "catalogue.hydrate" in lims:
            entry = lims["catalogue.hydrate"]
            hspec = lim_spec["catalogue.hydrate"]
            if not isinstance(entry, dict):
                raise WireViolation("MANIFEST_INVALID_LIMITS", "invalid limits[catalogue.hydrate]")
            if "max_refs" in entry and (not _is_int(entry["max_refs"]) or not (1 <= entry["max_refs"] <= hspec["max_refs_ceiling"])):
                raise WireViolation("MANIFEST_INVALID_LIMITS", "limits[catalogue.hydrate].max_refs out of bounds")
            if "max_refs_bytes" in entry and (
                not _is_int(entry["max_refs_bytes"]) or not (1 <= entry["max_refs_bytes"] <= hspec["max_refs_bytes_ceiling"])
            ):
                raise WireViolation("MANIFEST_INVALID_LIMITS", "limits[catalogue.hydrate].max_refs_bytes out of bounds")

    # services & service_items
    if "services" in manifest:
        svcs = manifest["services"]
        if not isinstance(svcs, list) or not (1 <= len(svcs) <= m_spec["max_services"]):
            raise WireViolation("MANIFEST_INVALID_SERVICES", "services must contain 1..16 tokens")
        if len(set(svcs)) != len(svcs) or any(
            not isinstance(s, str) or len(s.encode("utf-8")) > m_spec["max_service_token_bytes"] or not service_re.fullmatch(s)
            for s in svcs
        ):
            raise WireViolation("MANIFEST_INVALID_SERVICES", "invalid or duplicate service token")
    if "service_items" in manifest:
        if not manifest.get("services"):
            raise WireViolation("MANIFEST_INVALID_SERVICES", "service_items requires services")
        sitems = manifest["service_items"]
        if not isinstance(sitems, dict):
            raise WireViolation("MANIFEST_INVALID_SERVICES", "service_items must be an object")
        for skind, entry in sitems.items():
            if skind not in CATALOGUE_SUBJECT_KINDS or not isinstance(entry, dict):
                raise WireViolation("MANIFEST_INVALID_SERVICES", f"invalid service_items[{skind!r}]")
            itok = entry.get("item")
            if not isinstance(itok, str) or len(itok.encode("utf-8")) > m_spec["max_item_token_bytes"] or not item_re.fullmatch(itok):
                raise WireViolation("MANIFEST_INVALID_SERVICES", f"invalid item token in service_items[{skind!r}]")
            svc = entry.get("service", manifest["services"][0])
            if svc not in manifest["services"]:
                raise WireViolation("MANIFEST_INVALID_SERVICES", f"undeclared service {svc!r} in service_items[{skind!r}]")

    return manifest


class WireSession:
    """Stateful protocol-2 validator for raw byte streams and live/offline transcripts."""

    def __init__(
        self,
        registry: dict[str, Any] | None = None,
        *,
        manifest: dict[str, Any] | None = None,
        granted: list[str] | None = None,
        leak_sentinels: dict[str, str] | None = None,
    ) -> None:
        self.registry = registry if registry is not None else load_registry()
        self.transport = self.registry["transport"]
        self.caps_by_name = {c["name"]: c for c in self.registry["capabilities"]}
        self.methods_by_name = {m["name"]: m for m in self.registry["methods"]}
        self.frames_by_name = {f["name"]: f for f in self.registry["frames"]}
        self.errors_by_code = {e["code"]: e for e in self.registry["errors"]}
        self.retired_v1_codes = {e["code"] for e in self.registry["retired_v1_errors"]}
        self.error_groups = self.registry["error_groups"]

        self.manifest = validate_manifest(manifest, self.registry) if manifest is not None else None
        self.credentials_by_id: dict[str, dict[str, Any]] = {}
        if self.manifest and "credentials" in self.manifest:
            for cred in self.manifest["credentials"]:
                self.credentials_by_id[cred["id"]] = cred

        self.leak_sentinels: dict[str, str] = dict(leak_sentinels or {})
        self.host_hello: dict[str, Any] | None = None
        self.extension_hello: dict[str, Any] | None = None
        self.granted: set[str] = set(granted or [])
        self.offered_methods: dict[str, set[str]] = {"host_to_extension": set(), "extension_to_host": set()}
        self.negotiated_methods: dict[str, set[str]] = {"host_to_extension": set(), "extension_to_host": set()}
        self.offered_features: dict[str, int] = {}
        self.negotiated_features: dict[str, int] = {}

        self.directions: dict[str, DirectionState] = {
            "host_to_extension": DirectionState(),
            "extension_to_host": DirectionState(),
        }
        self.delivered_event_seqs: list[int] = []
        self.acked_event_seq: int = 0
        self.active_scope: tuple[str, int] | None = None
        self.retired_scopes: set[tuple[str, int]] = set()
        self.connection_accounts: dict[str, str] = {}
        self.connection_generations: dict[str, int] = {}
        self.pending_switches: dict[str, PendingSwitch] = {}
        self.observed_credential_revisions: dict[tuple[str, str | None], set[str]] = {}

    def build_host_hello(
        self,
        *,
        granted: list[str],
        host_version: str = "0.0.0-conformance",
        features: dict[str, int] | None = None,
        application_config: dict[str, str] | None = None,
    ) -> dict[str, Any]:
        """Construct a canonical protocol-2 host hello envelope derived from registry.json."""
        granted_set = set(granted)
        h2e: list[str] = []
        e2h: list[str] = []
        for method in self.registry["methods"]:
            if method["capability"] in granted_set:
                if method["direction"] == "host_to_extension":
                    h2e.append(method["name"])
                else:
                    e2h.append(method["name"])
        feat_map = (
            dict(features)
            if features is not None
            else {"presentation": self.registry["features"]["presentation"]["current_version"]}
        )
        msg: dict[str, Any] = {
            "v": self.transport["protocol_version"],
            "type": "hello",
            "protocol_versions": [self.transport["protocol_version"]],
            "host": {"name": "muzaiten", "version": host_version},
            "granted": list(granted),
            "features": feat_map,
            "methods": {
                "host_to_extension": sorted(h2e),
                "extension_to_host": sorted(e2h),
            },
        }
        if application_config:
            msg["application_config"] = dict(application_config)
        elif self.manifest and self.manifest.get("application_config"):
            msg["application_config"] = dict(self.manifest["application_config"])
        return msg

    def scan_sentinels(self, surface: str, value: Any) -> None:
        """Scan untrusted surfaces for synthetic leak sentinels; report only tag names."""
        if not self.leak_sentinels:
            return
        if isinstance(value, bytes):
            for tag, secret in self.leak_sentinels.items():
                if secret and secret.encode("utf-8") in value:
                    raise WireViolation("WIRE_SECRET_LEAK", f"sentinel {tag!r} leaked via {surface}")
            return
        if isinstance(value, str):
            for tag, secret in self.leak_sentinels.items():
                if secret and secret in value:
                    raise WireViolation("WIRE_SECRET_LEAK", f"sentinel {tag!r} leaked via {surface}")
            return
        if isinstance(value, dict):
            for k, v in value.items():
                self.scan_sentinels(surface, k)
                self.scan_sentinels(surface, v)
        elif isinstance(value, list):
            for item in value:
                self.scan_sentinels(surface, item)

    def _effective_limit(self, method_name: str, ceiling_key: str, manifest_key: str) -> int:
        ceiling = int(self.methods_by_name[method_name]["limits"][ceiling_key])
        if self.manifest is not None:
            declared = self.manifest.get("limits", {}).get(method_name, {}).get(manifest_key)
            if _is_int(declared) and declared > 0:
                return min(ceiling, declared)
        return ceiling

    def _allowed_errors_for(self, method_name: str, scoped: bool) -> set[str]:
        m = self.methods_by_name[method_name]
        allowed = {c for g in m["error_groups"] for c in self.error_groups[g]}
        allowed.update(m["extra_errors"])
        if scoped:
            allowed.update(c for g in m["scoped_error_groups"] for c in self.error_groups[g])
        return allowed

    def _record_credential_revision(
        self,
        cred_id: str,
        scope: tuple[str, int] | None,
        revision: str,
        *,
        cred_scope: str | None = None,
    ) -> None:
        if cred_scope is None:
            decl = self.credentials_by_id.get(cred_id)
            cred_scope = decl["scope"] if decl is not None else None
        owner_key = scope[0] if (scope is not None and (cred_scope == "account" or cred_scope is None)) else None
        self.observed_credential_revisions.setdefault((cred_id, owner_key), set()).add(revision)

    def _remember_tombstone(self, state: DirectionState, wire_id: int, reason: str) -> None:
        max_entries = self.transport["tombstone_max_entries"]
        while len(state.tombstones) >= max_entries:
            state.tombstones.popitem(last=False)
        state.tombstones[wire_id] = reason

    def connection_state(self) -> ConnectionState:
        """Capture what a connections.open reply changes, so that an undelivered reply can be undone."""
        return ConnectionState(
            active_scope=self.active_scope,
            retired_scopes=set(self.retired_scopes),
            accounts=dict(self.connection_accounts),
            generations=dict(self.connection_generations),
            switch_replacements={sid: psw.replacement_scope for sid, psw in self.pending_switches.items()},
        )

    def restore_connection_state(self, state: ConnectionState) -> None:
        """Return to a captured connection state after the reply that changed it was not delivered."""
        self.active_scope = state.active_scope
        self.retired_scopes = set(state.retired_scopes)
        self.connection_accounts = dict(state.accounts)
        self.connection_generations = dict(state.generations)
        for switch_id, replacement in state.switch_replacements.items():
            pending = self.pending_switches.get(switch_id)
            if pending is not None:
                pending.replacement_scope = replacement

    def feed_raw_line(self, direction: str, raw: bytes) -> dict[str, Any]:
        """Validate strict UTF-8, LF framing, byte limits, and protocol semantics on one raw JSONL frame."""
        raw_len = len(raw)
        if raw_len > self.transport["bulk_line_bytes"]:
            raise WireViolation("WIRE_OVERSIZED_BULK_LINE", f"line length {raw_len} exceeds bulk limit")
        if not raw.endswith(b"\n") or b"\n" in raw[:-1]:
            raise WireViolation("WIRE_MISSING_LF", "frame must be terminated by exactly one trailing LF")
        try:
            text = raw.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise WireViolation("WIRE_INVALID_UTF8", "frame is not valid UTF-8") from exc
        try:
            obj = json.loads(text, parse_constant=_reject_json_constant)
        except json.JSONDecodeError as exc:
            raise WireViolation("WIRE_INVALID_JSON", "frame is not valid JSON") from exc
        if not isinstance(obj, dict):
            raise WireViolation("WIRE_INVALID_JSON", "frame must be a JSON object")
        return self.feed_frame(direction, obj, raw_len=raw_len)

    def feed_frame(self, direction: str, msg: dict[str, Any], *, raw_len: int | None = None) -> dict[str, Any]:
        """Validate a parsed protocol-2 JSON frame in the given direction."""
        if direction not in ("host_to_extension", "extension_to_host"):
            raise WireViolation("WIRE_WRONG_DIRECTION", "invalid frame direction")
        if not isinstance(msg, dict):
            raise WireViolation("WIRE_INVALID_JSON", "frame must be a JSON object")

        _check_json_depth(msg, self.transport["max_json_depth"])

        if raw_len is None:
            raw_len = len(json.dumps(msg, separators=(",", ":"), ensure_ascii=False, allow_nan=False).encode("utf-8")) + 1

        v_val = msg.get("v")
        if not _is_int(v_val) or v_val != self.transport["protocol_version"]:
            raise WireViolation("WIRE_BAD_PROTOCOL_VERSION", "unsupported protocol version")

        ftype = msg.get("type")
        if ftype not in ("hello", "request", "reply", "cancel", "notify", "event", "ack", "log"):
            raise WireViolation("WIRE_UNKNOWN_FRAME_TYPE", "unknown frame type")

        if ftype != "reply" and raw_len > self.transport["default_line_bytes"]:
            raise WireViolation("WIRE_OVERSIZED_DEFAULT_LINE",
                                "non-reply frame size exceeds default limit")

        if ftype == "hello":
            self._handle_hello(direction, msg)
            return msg

        if self.host_hello is None or self.extension_hello is None:
            raise WireViolation("WIRE_HELLO_REQUIRED", "frame received before hello completed")

        if ftype == "request":
            self._handle_request(direction, msg)
        elif ftype == "reply":
            self._handle_reply(direction, msg, raw_len=raw_len)
        elif ftype == "cancel":
            self._handle_cancel(direction, msg)
        elif ftype == "notify":
            self._handle_notify(direction, msg)
        elif ftype == "event":
            self._handle_event(direction, msg)
        elif ftype == "ack":
            self._handle_ack(direction, msg)
        elif ftype == "log":
            self._handle_log(direction, msg)
        return msg

    def _handle_hello(self, direction: str, msg: dict[str, Any]) -> None:
        pv = self.transport["protocol_version"]
        if direction == "host_to_extension":
            if self.host_hello is not None:
                raise WireViolation("WIRE_HELLO_DUPLICATE", "duplicate host hello")
            pvs = msg.get("protocol_versions")
            if not isinstance(pvs, list) or not all(_is_int(x) for x in pvs) or pv not in pvs:
                raise WireViolation("WIRE_BAD_PROTOCOL_VERSION", "host hello must offer protocol version 2")
            host_info = msg.get("host")
            if (
                not isinstance(host_info, dict)
                or not isinstance(host_info.get("name"), str)
                or not host_info["name"]
                or not isinstance(host_info.get("version"), str)
                or not host_info["version"]
            ):
                raise WireViolation("WIRE_HELLO_MISMATCH", "host hello must carry host.{name,version}")
            granted = msg.get("granted")
            if not isinstance(granted, list) or len(set(granted)) != len(granted) or any(not isinstance(c, str) for c in granted):
                raise WireViolation("WIRE_HELLO_MISMATCH", "host hello granted must be a unique string list")
            granted_set = set(granted)
            declared_caps = (
                set(self.manifest.get("capabilities", [])) | set(self.manifest.get("optional_capabilities", []))
                if self.manifest is not None
                else None
            )
            for cname in sorted(granted_set):
                cap = self.caps_by_name.get(cname)
                if cap is None or cap["status"] != "active":
                    raise WireViolation("WIRE_HELLO_MISMATCH", "host hello granted unknown or reserved capability")
                if declared_caps is not None and cname not in declared_caps:
                    raise WireViolation("WIRE_HELLO_MISMATCH", "host hello granted undeclared capability")
                for prereq in cap["requires_capabilities"]:
                    if prereq not in granted_set:
                        raise WireViolation("WIRE_HELLO_MISMATCH", "host hello missing capability prerequisite")
                if cap["requires_connections_when"] == "account_credential_declared" and self.manifest is not None:
                    if any(c["scope"] == "account" for c in self.credentials_by_id.values()) and "connections" not in granted_set:
                        raise WireViolation("WIRE_HELLO_MISMATCH", "secrets with account credential requires connections grant")
            self.granted = granted_set
            methods_obj = msg.get("methods")
            if not isinstance(methods_obj, dict):
                raise WireViolation("WIRE_HELLO_MISMATCH", "host hello must include methods offer")
            for dkey in ("host_to_extension", "extension_to_host"):
                mlist = methods_obj.get(dkey, [])
                if not isinstance(mlist, list) or any(not isinstance(m, str) for m in mlist):
                    raise WireViolation("WIRE_HELLO_MISMATCH", f"host hello methods.{dkey} must be string list")
                self.offered_methods[dkey] = set(mlist)
            feats = msg.get("features", {})
            if not isinstance(feats, dict) or any(not isinstance(k, str) or not _is_int(v) for k, v in feats.items()):
                raise WireViolation("WIRE_HELLO_MISMATCH", "host hello features must map strings to integers")
            self.offered_features = dict(feats)
            self.host_hello = msg
            return

        # extension_to_host hello
        if self.host_hello is None:
            raise WireViolation("WIRE_HELLO_REQUIRED", "extension hello sent before host hello")
        if self.extension_hello is not None:
            raise WireViolation("WIRE_HELLO_DUPLICATE", "duplicate extension hello")
        ext_pv = msg.get("protocol_version")
        if not _is_int(ext_pv) or ext_pv != pv:
            raise WireViolation("WIRE_BAD_PROTOCOL_VERSION", "extension selected incompatible protocol_version")
        ext = msg.get("extension")
        if not isinstance(ext, dict) or not isinstance(ext.get("id"), str) or not isinstance(ext.get("version"), str):
            raise WireViolation("WIRE_HELLO_MISMATCH", "extension hello must carry extension.{id,version}")
        if self.manifest is not None:
            if ext["id"] != self.manifest["id"] or ext["version"] != self.manifest["version"]:
                raise WireViolation("WIRE_HELLO_MISMATCH", "extension hello identity does not match manifest")
        caps = msg.get("capabilities")
        if not isinstance(caps, list) or len(set(caps)) != len(caps) or set(caps) != self.granted:
            raise WireViolation("WIRE_HELLO_MISMATCH", "extension hello capabilities must equal host granted set")

        # Features subset check
        feats = msg.get("features", {})
        if not isinstance(feats, dict):
            raise WireViolation("WIRE_HELLO_MISMATCH", "extension hello features must be an object")
        for fk, fv in feats.items():
            if fk not in self.offered_features or not _is_int(fv) or fv != self.offered_features[fk]:
                raise WireViolation("WIRE_HELLO_MISMATCH", "extension selected unoffered feature")
        self.negotiated_features = dict(feats)

        # Methods subset + mandatory check
        methods_obj = msg.get("methods")
        if not isinstance(methods_obj, dict):
            raise WireViolation("WIRE_HELLO_MISMATCH", "extension hello must negotiate methods")
        for dkey in ("host_to_extension", "extension_to_host"):
            selected = methods_obj.get(dkey)
            if not isinstance(selected, list) or len(set(selected)) != len(selected):
                raise WireViolation("WIRE_HELLO_MISMATCH", f"invalid methods.{dkey} selection")
            sel_set = set(selected)
            unoffered = sel_set - self.offered_methods[dkey]
            if unoffered:
                raise WireViolation("WIRE_HELLO_MISMATCH", "extension selected unoffered methods")
            self.negotiated_methods[dkey] = sel_set

        for cname in sorted(self.granted):
            cap = self.caps_by_name.get(cname)
            if cap is None:
                continue
            for mname in cap["mandatory_methods"]:
                mdir = self.methods_by_name[mname]["direction"]
                if mname not in self.negotiated_methods[mdir]:
                    raise WireViolation("WIRE_HELLO_MISMATCH",
                                        f"granted capability {cname!r} missing mandatory method {mname!r}")

        self.extension_hello = msg

    def _validate_wire_id(self, value: Any) -> int:
        if not _is_int(value) or not (1 <= value <= self.transport["max_safe_id"]):
            raise WireViolation("WIRE_INVALID_ID", "wire id outside valid range")
        return value

    def _handle_request(self, direction: str, msg: dict[str, Any]) -> None:
        wire_id = self._validate_wire_id(msg.get("id"))
        state = self.directions[direction]
        if wire_id <= state.last_id:
            raise WireViolation("WIRE_ID_NOT_INCREASING", "request id is not strictly increasing")
        if state.active_slots() >= self.transport["max_inflight_per_direction"]:
            raise WireViolation("WIRE_INFLIGHT_LIMIT", "in-flight limit exceeded")

        method_name = msg.get("method")
        if not isinstance(method_name, str) or method_name not in self.methods_by_name:
            raise WireViolation("WIRE_UNKNOWN_METHOD", "unknown RPC method")
        method = self.methods_by_name[method_name]
        if method["direction"] != direction:
            raise WireViolation("WIRE_WRONG_DIRECTION",
                                f"method {method_name!r} requires direction {method['direction']!r}",
                                method=method_name)
        if method["capability"] not in self.granted or method_name not in self.negotiated_methods[direction]:
            raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED",
                                f"method {method_name} is not negotiated in hello",
                                method=method_name)
        cap_entry = self.caps_by_name[method["capability"]]
        for prereq in cap_entry["requires_capabilities"]:
            if prereq not in self.granted:
                raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED",
                                    f"method {method_name} prerequisite capability is not granted",
                                    method=method_name)

        deadline_ms = msg.get("deadline_ms")
        if not _is_int(deadline_ms) or deadline_ms <= 0:
            raise WireViolation("WIRE_INVALID_DEADLINE", "invalid deadline_ms", method=method_name)
        if deadline_ms > method["deadline_ms"]:
            raise WireViolation("WIRE_INVALID_DEADLINE",
                                f"request deadline_ms exceeds {method_name} registry deadline",
                                method=method_name)
        if direction == "extension_to_host" and deadline_ms > self.transport["reverse_rpc_max_deadline_ms"]:
            raise WireViolation("WIRE_INVALID_DEADLINE",
                                "reverse RPC deadline_ms exceeds reverse_rpc_max_deadline_ms",
                                method=method_name)

        params = msg.get("params")
        if not isinstance(params, dict):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "request params must be an object", method=method_name)

        scope = _extract_scope(params)
        cred_id: str | None = None
        cred_scope: str | None = None
        cred_provision: str | None = None
        cred_max_bytes: int | None = None
        cred_undeclared = False

        # Strict unknown-param enforcement where unknown_param_policy == "reject" (secrets.*)
        if method["unknown_param_policy"] == "reject":
            allowed_keys = {"credential", "connection", "generation"}
            if method_name == "secrets.put":
                allowed_keys.add("value")
            extra_keys = set(params.keys()) - allowed_keys
            if extra_keys:
                raise WireViolation("WIRE_UNKNOWN_PARAM_REJECTED",
                                    f"unexpected parameter(s) on {method_name}",
                                    method=method_name)
            cid = params.get("credential")
            if isinstance(cid, str):
                cred_id = cid
                decl = self.credentials_by_id.get(cid)
                if decl is not None:
                    cred_scope = decl["scope"]
                    cred_provision = decl["provision"]
                    cred_max_bytes = decl["max_bytes"]
                    if cred_scope in ("application", "service") and scope is not None:
                        raise WireViolation("WIRE_UNKNOWN_PARAM_REJECTED",
                                            "non-account credential must not pass connection/generation",
                                            method=method_name)
                elif self.manifest is not None:
                    cred_undeclared = True

        if method_name == "library.command" and "args" in params:
            max_args_depth = method["limits"].get("max_args_depth", 8)
            _check_json_depth(params["args"], max_args_depth)
        elif method_name == "catalogue.hydrate":
            refs = params.get("refs")
            if not isinstance(refs, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue.hydrate requires refs list", method=method_name)
            eff_max_refs = self._effective_limit("catalogue.hydrate", "max_refs", "max_refs")
            eff_max_refs_bytes = self._effective_limit("catalogue.hydrate", "max_refs_bytes_ceiling", "max_refs_bytes")
            if len(refs) > eff_max_refs:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "catalogue.hydrate refs count exceeds effective limit", method=method_name)
            seen_refs: set[tuple[str, str, str]] = set()
            for r in refs:
                if not isinstance(r, dict) or not all(isinstance(r.get(k), str) and r[k] for k in ("service", "item", "key")):
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue.hydrate ref must carry service, item, key", method=method_name)
                key_t = (r["service"], r["item"], r["key"])
                if key_t in seen_refs:
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue.hydrate refs must be distinct", method=method_name)
                seen_refs.add(key_t)
            refs_bytes = len(json.dumps(refs, separators=(",", ":"), ensure_ascii=False).encode("utf-8"))
            if refs_bytes > eff_max_refs_bytes:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "catalogue.hydrate encoded refs exceed effective byte limit", method=method_name)
        elif method_name == "catalogue.page":
            dest = params.get("destination")
            if isinstance(dest, str) and len(dest.encode("utf-8")) > method["limits"]["max_destination_bytes"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "catalogue.page destination exceeds max_destination_bytes", method=method_name)
        elif method_name == "catalogue.search":
            q = params.get("query")
            if isinstance(q, str) and len(q.encode("utf-8")) > method["limits"]["max_query_bytes"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "catalogue.search query exceeds max_query_bytes", method=method_name)
        elif method_name == "actions.invoke" and "input" in params:
            inp_bytes = len(json.dumps(params["input"], separators=(",", ":"), ensure_ascii=False).encode("utf-8"))
            if inp_bytes > method["limits"]["max_input_bytes"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "actions.invoke input exceeds max_input_bytes", method=method_name)
        elif method_name in ("lease.check", "lease.release"):
            ltok = params.get("lease")
            if isinstance(ltok, str) and len(ltok.encode("utf-8")) > method["limits"]["max_lease_token_bytes"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", f"{method_name} lease token exceeds max_lease_token_bytes", method=method_name)
        elif method_name == "auth.answer":
            ans = params.get("answer")
            if isinstance(ans, dict):
                if "value" in ans and isinstance(ans["value"], str):
                    vbytes = len(ans["value"].encode("utf-8"))
                    if not (method["limits"]["min_input_bytes"] <= vbytes <= method["limits"]["max_input_bytes"]) or _has_control_chars(ans["value"]):
                        raise WireViolation("WIRE_LIMIT_EXCEEDED", "auth.answer value out of bounds", method=method_name)
                if "code" in ans and isinstance(ans["code"], str):
                    cbytes = len(ans["code"].encode("utf-8"))
                    if not (1 <= cbytes <= method["limits"]["max_callback_code_bytes"]):
                        raise WireViolation("WIRE_LIMIT_EXCEEDED", "auth.answer code out of bounds", method=method_name)

        cursor = params.get("cursor")
        if cursor is not None:
            if not isinstance(cursor, str) or len(cursor.encode("utf-8")) > self.transport["cursor_max_bytes"]:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                    f"cursor exceeds {self.transport['cursor_max_bytes']} UTF-8 bytes",
                                    method=method_name)

        scope_policy = method["scope_policy"]
        if scope_policy == "none" and scope is not None:
            raise WireViolation("WIRE_BAD_SCOPE_ECHO", f"method {method_name} forbids connection and generation",
                                method=method_name)
        elif scope_policy == "required" and scope is None:
            raise WireViolation("WIRE_BAD_SCOPE_ECHO", f"method {method_name} requires connection and generation",
                                method=method_name)
        elif scope_policy == "when_connections_granted":
            if "connections" in self.granted and scope is None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                    f"method {method_name} requires connection and generation when connections is granted",
                                    method=method_name)
            if "connections" not in self.granted and scope is not None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                    f"method {method_name} forbids connection and generation without connections grant",
                                    method=method_name)
        elif scope_policy == "conditional_menu_or_catalogue":
            action_id = params.get("action")
            action_decl = None
            if self.manifest is not None and isinstance(action_id, str):
                action_decl = next((a for a in self.manifest.get("actions", []) if a.get("id") == action_id), None)
            if action_decl is not None and action_decl.get("placement") == "catalogue":
                if "catalogue" not in self.granted or "connections" not in self.granted:
                    raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED",
                                        "catalogue action requires catalogue and connections grants",
                                        method=method_name)
                if scope is None:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                        "catalogue action requires connection and generation",
                                        method=method_name)
            elif "connections" not in self.granted and scope is not None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                    "actions.invoke forbids connection and generation without connections grant",
                                    method=method_name)

        scoped = (
            scope is not None
            or scope_policy in ("required", "account_only")
            or (scope_policy == "when_connections_granted" and "connections" in self.granted)
            or cred_scope == "account"
        )

        switch_id: str | None = None
        target_account_id: str | None = None
        if method_name == "accounts.switch":
            sw_id = params.get("switch_id")
            acct_id = params.get("account_id")
            max_sw = method["limits"].get("max_switch_id_bytes", 128)
            max_acct = method["limits"].get("max_account_id_bytes", 512)
            if not isinstance(sw_id, str) or not sw_id or len(sw_id.encode("utf-8")) > max_sw:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "accounts.switch requires bounded non-empty switch_id",
                                    method=method_name)
            if not isinstance(acct_id, str) or not acct_id or len(acct_id.encode("utf-8")) > max_acct:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "accounts.switch requires bounded non-empty account_id",
                                    method=method_name)
            if sw_id in self.pending_switches:
                raise WireViolation("WIRE_SWITCH_CORRELATION", "duplicate in-flight switch_id", method=method_name)
            assert scope is not None
            switch_id = sw_id
            target_account_id = acct_id
            self.pending_switches[sw_id] = PendingSwitch(wire_id=wire_id, account_id=acct_id, old_scope=scope)
        elif method_name == "connections.open":
            acct = params.get("account")
            if isinstance(acct, str):
                target_account_id = acct
            if "switch_id" in params and params["switch_id"] is not None:
                sw_id = params["switch_id"]
                if not isinstance(sw_id, str) or not sw_id or len(sw_id.encode("utf-8")) > 128:
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "connections.open switch_id must be a bounded string",
                                        method=method_name)
                switch_id = sw_id

        state.last_id = wire_id
        state.pending[wire_id] = PendingCall(
            wire_id=wire_id,
            method=method_name,
            direction=direction,
            scoped=scoped,
            scope=scope,
            is_bulk=(method["reply_line_limit"] == "bulk"),
            credential_id=cred_id,
            credential_scope=cred_scope,
            credential_provision=cred_provision,
            credential_max_bytes=cred_max_bytes,
            credential_undeclared=cred_undeclared,
            switch_id=switch_id,
            target_account_id=target_account_id,
            params=params,
        )

    def _handle_cancel(self, direction: str, msg: dict[str, Any]) -> None:
        wire_id = self._validate_wire_id(msg.get("id"))
        state = self.directions[direction]
        call = state.pending.pop(wire_id, None)
        if call is None:
            if wire_id in state.cancel_pending or wire_id in state.tombstones:
                return
            raise WireViolation("WIRE_BAD_CANCEL", f"cancel for unknown request id {wire_id}")
        call.canceled = True
        if call.method == "accounts.switch" and call.switch_id:
            psw = self.pending_switches.get(call.switch_id)
            if psw is not None and psw.wire_id == call.wire_id:
                self.pending_switches.pop(call.switch_id, None)
        state.cancel_pending[wire_id] = call

    def _handle_reply(self, direction: str, msg: dict[str, Any], *, raw_len: int) -> None:
        wire_id = self._validate_wire_id(msg.get("id"))
        req_dir = "extension_to_host" if direction == "host_to_extension" else "host_to_extension"
        state = self.directions[req_dir]

        call = state.pending.pop(wire_id, None)
        from_cancel = False
        if call is None:
            call = state.cancel_pending.pop(wire_id, None)
            from_cancel = call is not None
        if call is None:
            if wire_id in state.tombstones:
                raise WireViolation("WIRE_DUPLICATE_REPLY", f"duplicate reply for retired id {wire_id}")
            raise WireViolation("WIRE_UNSOLICITED_REPLY", f"unsolicited reply for unknown id {wire_id}")

        has_result = "result" in msg
        has_error = "error" in msg
        if has_result == has_error:
            raise WireViolation("WIRE_REPLY_RESULT_ERROR_XOR",
                                "reply must contain strictly one of 'result' or 'error'",
                                method=call.method)

        if has_result:
            result = msg["result"]
            if not isinstance(result, dict):
                raise WireViolation("WIRE_REPLY_RESULT_ERROR_XOR", "reply result must be an object", method=call.method)
            max_line = self.transport["bulk_line_bytes"] if call.is_bulk else self.transport["default_line_bytes"]
            if raw_len > max_line:
                code = "WIRE_OVERSIZED_BULK_LINE" if call.is_bulk else "WIRE_OVERSIZED_DEFAULT_LINE"
                raise WireViolation(code, f"reply length {raw_len} exceeds limit {max_line}", method=call.method)
            self._validate_success_reply(call, result)
        else:
            if raw_len > self.transport["default_line_bytes"]:
                raise WireViolation("WIRE_OVERSIZED_DEFAULT_LINE",
                                    f"error reply length {raw_len} exceeds default limit",
                                    method=call.method)
            error = msg["error"]
            if not isinstance(error, dict):
                raise WireViolation("WIRE_REPLY_RESULT_ERROR_XOR", "reply error must be an object", method=call.method)
            self._validate_error_reply(call, error)

        self._remember_tombstone(state, wire_id, "canceled" if from_cancel else "replied")

    def _validate_success_reply(self, call: PendingCall, result: dict[str, Any]) -> None:
        method = self.methods_by_name[call.method]
        reply_scope = _extract_scope(result)

        # Scope echo rules and retirement fencing on successful replies
        if call.method == "connections.open":
            if reply_scope is None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO", "connections.open result must carry connection and generation",
                                    method=call.method)
            conn_id, gen = reply_scope
            if (
                reply_scope == self.active_scope
                or reply_scope in self.retired_scopes
                or gen <= self.connection_generations.get(conn_id, 0)
            ):
                raise WireViolation("WIRE_RETIRED_SCOPE_REPLY",
                                    "connections.open must allocate or advance connection scope",
                                    method=call.method)
            acct = call.target_account_id
            if not acct:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                    "connections.open success requires non-empty account",
                                    method=call.method)
            bound_acct = self.connection_accounts.get(conn_id)
            if bound_acct is not None and bound_acct != acct:
                err_code = "WIRE_SWITCH_CORRELATION" if call.switch_id is not None else "WIRE_BAD_SCOPE_ECHO"
                raise WireViolation(err_code,
                                    "connections.open cannot bind a different account to an existing connection",
                                    method=call.method)
            if call.switch_id is not None:
                psw = self.pending_switches.get(call.switch_id)
                if (
                    psw is None
                    or psw.account_id != acct
                    or psw.replacement_scope is not None
                    or reply_scope == psw.old_scope
                ):
                    raise WireViolation("WIRE_SWITCH_CORRELATION",
                                        "connections.open switch_id, account, or replacement scope does not match pending accounts.switch",
                                        method=call.method)
                psw.replacement_scope = reply_scope
                self.retired_scopes.add(psw.old_scope)
            if self.active_scope is not None:
                self.retired_scopes.add(self.active_scope)
            self.active_scope = reply_scope
            self.connection_generations[conn_id] = gen
            self.connection_accounts[conn_id] = acct
        elif call.method == "accounts.switch":
            psw = self.pending_switches.pop(call.switch_id, None) if call.switch_id else None
            if (
                psw is None
                or psw.wire_id != call.wire_id
                or psw.replacement_scope is None
                or psw.replacement_scope == psw.old_scope
                or psw.old_scope not in self.retired_scopes
                or reply_scope != call.scope
                or result.get("switch_id") != call.switch_id
                or result.get("account_id") != call.target_account_id
            ):
                raise WireViolation("WIRE_SWITCH_CORRELATION",
                                    "accounts.switch receipt failed switch correlation",
                                    method=call.method)
        elif call.method in ("secrets.get", "secrets.put", "secrets.delete"):
            if call.scope is not None and call.scope in self.retired_scopes:
                raise WireViolation("WIRE_RETIRED_SCOPE_REPLY",
                                    f"{call.method} cannot succeed after its connection scope was retired",
                                    method=call.method)
            if not call.credential_id or call.credential_undeclared:
                raise WireViolation("WIRE_INVALID_CREDENTIAL_CONTRACT",
                                    f"{call.method} success requires a declared credential",
                                    method=call.method)
            ceiling = method["limits"].get("max_value_bytes", self.registry["manifest"]["credentials"]["max_bytes_ceiling"])
            max_val_bytes = min(call.credential_max_bytes, ceiling) if call.credential_max_bytes is not None else ceiling
            if call.method == "secrets.get":
                if call.credential_scope in ("application", "service"):
                    if call.scope is not None or reply_scope is not None:
                        raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                            "application/service secrets.get must omit connection/generation",
                                            method=call.method)
                elif call.credential_scope == "account":
                    if call.scope is None or reply_scope != call.scope:
                        raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                            "account secrets.get requires and must echo exact scope",
                                            method=call.method)
                elif call.scope is not None:
                    if reply_scope != call.scope:
                        raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                            "secrets.get reply must echo exact scope",
                                            method=call.method)
                elif reply_scope is not None:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                        "unscoped secrets.get reply must omit connection/generation",
                                        method=call.method)
                val = result.get("value")
                rev = result.get("revision")
                if not isinstance(val, str) or not (1 <= len(val.encode("utf-8")) <= max_val_bytes):
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                        "secrets.get reply value must satisfy declared byte bounds",
                                        method=call.method)
                if not isinstance(rev, str) or not rev:
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                        "secrets.get reply requires non-empty revision",
                                        method=call.method)
                self._record_credential_revision(call.credential_id, call.scope, rev, cred_scope=call.credential_scope)
            else:
                if call.credential_scope is not None and (
                    call.credential_scope != "account" or call.credential_provision != "flow"
                ):
                    raise WireViolation("WIRE_CREDENTIAL_WRITE_FORBIDDEN",
                                        f"{call.method} is permitted only for account flow credentials",
                                        method=call.method)
                if call.scope is None or reply_scope != call.scope:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                        f"{call.method} requires and must echo exact account scope",
                                        method=call.method)
                if call.method == "secrets.put":
                    req_val = call.params.get("value")
                    min_val_bytes = method["limits"].get("min_value_bytes", 1)
                    if not isinstance(req_val, str) or not (min_val_bytes <= len(req_val.encode("utf-8")) <= max_val_bytes):
                        raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                            "secrets.put value must satisfy declared byte bounds",
                                            method=call.method)
                    rev = result.get("revision")
                    if not isinstance(rev, str) or not rev:
                        raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                            "secrets.put reply requires non-empty revision",
                                            method=call.method)
                    self._record_credential_revision(call.credential_id, call.scope, rev, cred_scope=call.credential_scope)
        elif call.scope is not None:
            if call.scope in self.retired_scopes:
                raise WireViolation("WIRE_RETIRED_SCOPE_REPLY",
                                    f"{call.method} cannot succeed after its connection scope was retired",
                                    method=call.method)
            if reply_scope != call.scope:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                    f"{call.method} reply scope mismatch",
                                    method=call.method)
        elif reply_scope is not None:
            raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                f"unscoped {call.method} reply must not echo connection/generation",
                                method=call.method)

        # Cursor length check
        next_field = method["paging"].get("next_field")
        if next_field and result.get(next_field) is not None:
            nxt = result[next_field]
            if not isinstance(nxt, str) or len(nxt.encode("utf-8")) > self.transport["cursor_max_bytes"]:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                    f"{call.method} {next_field!r} exceeds cursor_max_bytes",
                                    method=call.method)

        # Domain-specific v2 canonical shape and payload-limit checks
        if call.method == "media.resolve":
            self._validate_media_resolve_result(result)
        elif call.method == "catalogue.hydrate":
            self._validate_catalogue_hydrate_result(call, result)
        elif call.method in ("catalogue.page", "catalogue.search", "catalogue.detail"):
            self._validate_catalogue_result(call, result)
        elif call.method == "playlists.list":
            playlists = result.get("playlists")
            if not isinstance(playlists, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "playlists.list requires playlists list", method=call.method)
            if len(playlists) > method["limits"]["max_summaries"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "playlists.list exceeds max_summaries", method=call.method)
        elif call.method == "playlists.read":
            items = result.get("items")
            if not isinstance(items, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "playlists.read requires items list", method=call.method)
            if len(items) > method["limits"]["max_occurrences"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "playlists.read exceeds max_occurrences", method=call.method)
        elif call.method == "actions.invoke":
            if "items" in result and result["items"] is not None:
                if not isinstance(result["items"], list):
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "actions.invoke items must be a list", method=call.method)
                if len(result["items"]) > method["limits"]["max_items"]:
                    raise WireViolation("WIRE_LIMIT_EXCEEDED", "actions.invoke exceeds max_items", method=call.method)
            for msg_key in ("text", "message"):
                if msg_key in result and result[msg_key] is not None:
                    if not isinstance(result[msg_key], str):
                        raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "actions.invoke message must be a string", method=call.method)
                    if len(result[msg_key].encode("utf-8")) > method["limits"]["max_message_bytes"]:
                        raise WireViolation("WIRE_LIMIT_EXCEEDED", "actions.invoke message exceeds max_message_bytes", method=call.method)
        elif call.method == "accounts.list":
            accounts = result.get("accounts")
            if not isinstance(accounts, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "accounts.list requires accounts list", method=call.method)
            if len(accounts) > method["limits"]["max_accounts"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "accounts.list exceeds max_accounts", method=call.method)
            max_id_bytes = method["limits"]["max_account_id_bytes"]
            max_disp = method["limits"]["max_display_chars"]
            for acct in accounts:
                if not isinstance(acct, dict):
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "accounts.list entry must be an object", method=call.method)
                aid = acct.get("id")
                label = acct.get("label")
                if not isinstance(aid, str) or not aid:
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "accounts.list entry requires non-empty id", method=call.method)
                if len(aid.encode("utf-8")) > max_id_bytes:
                    raise WireViolation("WIRE_LIMIT_EXCEEDED", "accounts.list account id exceeds max_account_id_bytes", method=call.method)
                if not isinstance(label, str) or len(label) > max_disp:
                    raise WireViolation("WIRE_LIMIT_EXCEEDED", "accounts.list label exceeds max_display_chars", method=call.method)
                if "handle" in acct and acct["handle"] is not None:
                    if not isinstance(acct["handle"], str) or len(acct["handle"]) > max_disp:
                        raise WireViolation("WIRE_LIMIT_EXCEEDED", "accounts.list handle exceeds max_display_chars", method=call.method)
        elif call.method in ("radio.start", "radio.next", "radio.tune"):
            tracks = result.get("tracks")
            if not isinstance(tracks, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", f"{call.method} requires tracks list", method=call.method)
            if len(tracks) > method["limits"]["max_tracks"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", f"{call.method} exceeds max_tracks", method=call.method)
            if "chips" in result and result["chips"] is not None:
                if not isinstance(result["chips"], list):
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", f"{call.method} chips must be a list", method=call.method)
                if len(result["chips"]) > method["limits"]["max_chips"]:
                    raise WireViolation("WIRE_LIMIT_EXCEEDED", f"{call.method} exceeds max_chips", method=call.method)
        elif call.method == "library.read":
            if call.params.get("include_file_locators") and "library.files" not in self.granted:
                raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED",
                                    "library.read locators require library.files grant",
                                    method=call.method)
            items = result.get("items")
            if not isinstance(items, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "library.read requires items list", method=call.method)
            if len(items) > method["limits"]["max_rows"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "library.read exceeds max_rows", method=call.method)
            max_row = method["limits"]["max_row_bytes"]
            for row in items:
                if "library.files" not in self.granted and isinstance(row, dict) and "locator" in row:
                    raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED",
                                        "library.read returned file locator without library.files grant",
                                        method=call.method)
                if len(json.dumps(row, separators=(",", ":"), ensure_ascii=False).encode("utf-8")) > max_row:
                    raise WireViolation("WIRE_LIMIT_EXCEEDED", "library.read row exceeds max_row_bytes", method=call.method)
            if len(json.dumps(items, separators=(",", ":"), ensure_ascii=False).encode("utf-8")) > method["limits"]["max_page_bytes"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "library.read page exceeds max_page_bytes", method=call.method)
        elif call.method == "library.command":
            if call.params.get("command") == "enqueue":
                req_items = call.params.get("args", {}).get("items", [])
                max_enq = method["limits"]["max_enqueue_entries"]
                if isinstance(req_items, list) and len(req_items) > max_enq:
                    raise WireViolation("WIRE_LIMIT_EXCEEDED", "library.command enqueue exceeds max_enqueue_entries", method=call.method)
                occ = result.get("occurrences")
                if isinstance(occ, list) and len(occ) > max_enq:
                    raise WireViolation("WIRE_LIMIT_EXCEEDED", "library.command occurrences exceed max_enqueue_entries", method=call.method)
        elif call.method == "resource.fetch":
            lims = method["limits"]
            mime = result.get("mime")
            if mime not in lims["allowed_mimes"]:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "resource.fetch disallowed mime", method=call.method)
            size = result.get("size")
            if not _is_int(size) or not (1 <= size <= lims["max_encoded_bytes"]):
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "resource.fetch size out of bounds", method=call.method)
            path_val = result.get("path")
            if not isinstance(path_val, str) or not path_val or len(path_val.encode("utf-8")) > lims["max_path_bytes"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "resource.fetch path out of bounds", method=call.method)
            if len([p for p in path_val.split("/") if p]) > lims["max_path_components"]:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "resource.fetch path exceeds max_path_components", method=call.method)

    def _validate_media_resolve_result(self, result: dict[str, Any]) -> None:
        if "delivery" in result:
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                "protocol 2 uses canonical 'handle', not v1 alias 'delivery'",
                                method="media.resolve")
        handle = result.get("handle")
        if not isinstance(handle, dict):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "media.resolve requires handle object", method="media.resolve")
        media_lims = self.methods_by_name["media.resolve"]["limits"]
        if "url" in handle and isinstance(handle["url"], str) and len(handle["url"].encode("utf-8")) > media_lims["max_url_bytes"]:
            raise WireViolation("WIRE_LIMIT_EXCEEDED", "media.resolve handle.url exceeds max_url_bytes", method="media.resolve")
        if "lease" in result and not isinstance(result["lease"], str):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "protocol 2 requires string lease token", method="media.resolve")
        lease_tok = result.get("lease")
        report_ctx = handle.get("report_context")
        if report_ctx is not None:
            if not isinstance(report_ctx, dict):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "handle.report_context must be an object",
                                    method="media.resolve")
            if len(json.dumps(report_ctx, separators=(",", ":")).encode("utf-8")) > media_lims["max_report_context_bytes"]:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "handle.report_context exceeds max_report_context_bytes",
                                    method="media.resolve")
            self._check_report_context(report_ctx, lease_tok)
            self.scan_sentinels("media.resolve.report_context", report_ctx)

        artwork = result.get("artwork")
        if artwork is not None:
            if not isinstance(artwork, dict) or "width" in artwork or "height" in artwork:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                    "protocol 2 top-level artwork uses canonical w/h, not width/height",
                                    method="media.resolve")
        meta = result.get("metadata")
        if isinstance(meta, dict):
            if "released" in meta:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                    "protocol 2 media.resolve metadata uses canonical 'date', not 'released'",
                                    method="media.resolve")
            if "url" in meta and not _valid_https_url(meta["url"], self.registry["manifest"]["item_url"]["max_bytes"]):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "invalid item url in media.resolve metadata",
                                    method="media.resolve")

    def _check_report_context(self, obj: Any, lease_tok: str | None) -> None:
        if isinstance(obj, dict):
            for k, v in obj.items():
                if not isinstance(k, str) or k.lower() in SECRET_KEY_NAMES:
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                        "disallowed secret key in report_context",
                                        method="media.resolve")
                if lease_tok and lease_tok in k:
                    raise WireViolation("WIRE_SECRET_LEAK", "lease token leaked in report_context key",
                                        method="media.resolve")
                self._check_report_context(v, lease_tok)
        elif isinstance(obj, list):
            for item in obj:
                self._check_report_context(item, lease_tok)
        elif isinstance(obj, str):
            if "://" in obj:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "URL forbidden in report_context", method="media.resolve")
            if lease_tok and lease_tok in obj:
                raise WireViolation("WIRE_SECRET_LEAK", "lease token leaked in report_context value",
                                    method="media.resolve")

    def _validate_catalogue_item(self, item: Any, method_name: str) -> None:
        if not isinstance(item, dict):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue item must be an object", method=method_name)
        ref = item.get("ref")
        if not isinstance(ref, dict) or not all(isinstance(ref.get(k), str) and ref[k] for k in ("service", "item", "key")):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue item requires ref.{service,item,key}",
                                method=method_name)
        if item.get("subject_kind") not in CATALOGUE_SUBJECT_KINDS:
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "invalid subject_kind",
                                method=method_name)
        if not isinstance(item.get("fields"), dict):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue item requires fields object", method=method_name)
        if "url" in item and item["url"] is not None:
            if not _valid_https_url(item["url"], self.registry["manifest"]["item_url"]["max_bytes"]):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "invalid item url", method=method_name)
        if "artwork" in item and item["artwork"] is not None:
            art = item["artwork"]
            if not isinstance(art, dict) or "width" in art or "height" in art:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue artwork uses w/h", method=method_name)
        if "work" in item and item["work"] is not None:
            w = item["work"]
            if not isinstance(w, dict) or not all(isinstance(w.get(k), str) and w[k] for k in ("service", "item", "key")):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "item.work must be {service,item,key}", method=method_name)
        if "listing" in item and item["listing"] is not None:
            lst = item["listing"]
            if not isinstance(lst, dict) or not all(isinstance(lst.get(k), str) and lst[k] for k in ("service", "item", "key")):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "item.listing must carry {service,item,key}",
                                    method=method_name)

    def _validate_catalogue_result(self, call: PendingCall, result: dict[str, Any]) -> None:
        method_name = call.method
        method = self.methods_by_name[method_name]
        eff_max_items = self._effective_limit(method_name, "max_items", "max_items")
        if "total_count" in result and result["total_count"] is not None:
            tc = result["total_count"]
            if not _is_int(tc) or not (0 <= tc <= method["limits"]["max_total_count"]):
                raise WireViolation("WIRE_LIMIT_EXCEEDED", f"{method_name} total_count out of bounds", method=method_name)
        if method_name == "catalogue.detail":
            item = result.get("item")
            self._validate_catalogue_item(item, method_name)
            req_ref = call.params.get("ref")
            if isinstance(req_ref, dict) and item.get("ref") != req_ref:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue.detail item ref mismatch", method=method_name)
            children = result.get("items", [])
            if not isinstance(children, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue.detail items must be a list", method=method_name)
            req_limit = call.params.get("limit")
            if _is_int(req_limit) and req_limit > 0:
                eff_max_items = min(eff_max_items, req_limit)
            if len(children) > eff_max_items:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", "catalogue.detail items exceed effective limit", method=method_name)
            for child in children:
                self._validate_catalogue_item(child, method_name)
        else:
            items = result.get("items")
            if not isinstance(items, list):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", f"{method_name} requires items list", method=method_name)
            if len(items) > eff_max_items:
                raise WireViolation("WIRE_LIMIT_EXCEEDED", f"{method_name} items exceed effective limit", method=method_name)
            for item in items:
                self._validate_catalogue_item(item, method_name)

    def _validate_catalogue_hydrate_result(self, call: PendingCall, result: dict[str, Any]) -> None:
        entries = result.get("entries")
        req_refs = call.params.get("refs")
        if not isinstance(entries, list):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "catalogue.hydrate requires entries list", method=call.method)
        eff_max_refs = self._effective_limit("catalogue.hydrate", "max_refs", "max_refs")
        if len(entries) > eff_max_refs:
            raise WireViolation("WIRE_LIMIT_EXCEEDED", "catalogue.hydrate entries exceed effective limit", method=call.method)
        if isinstance(req_refs, list) and len(entries) != len(req_refs):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE",
                                "catalogue.hydrate entry count mismatch",
                                method=call.method)
        allowed_per_ref = set(self.methods_by_name["catalogue.hydrate"]["per_ref_errors"])
        for idx, entry in enumerate(entries):
            if not isinstance(entry, dict):
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "hydrate entry must be object", method=call.method)
            if isinstance(req_refs, list) and entry.get("ref") != req_refs[idx]:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "hydrate entry ref/order mismatch", method=call.method)
            has_item = "item" in entry
            has_err = "error" in entry
            if has_item == has_err:
                raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "hydrate entry must have item xor error",
                                    method=call.method)
            if has_item:
                self._validate_catalogue_item(entry["item"], call.method)
                if entry["item"].get("ref") != entry.get("ref"):
                    raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "hydrate item ref does not match entry ref",
                                        method=call.method)
            else:
                err = entry["error"]
                if not isinstance(err, dict):
                    raise WireViolation("WIRE_INVALID_PER_REF_ERROR", "per-ref error must be object",
                                        method=call.method)
                code = err.get("code")
                if code in self.retired_v1_codes:
                    raise WireViolation("WIRE_RETIRED_V1_ERROR", "retired v1 error in per-ref error",
                                        method=call.method)
                if code not in allowed_per_ref:
                    raise WireViolation("WIRE_INVALID_PER_REF_ERROR",
                                        "disallowed per-ref error code",
                                        method=call.method)
                self._validate_error_detail(code, err, call)

    def _validate_error_reply(self, call: PendingCall, error: dict[str, Any]) -> None:
        self.scan_sentinels(f"{call.method}.error", error)
        reply_scope = _extract_scope(error)
        if reply_scope is not None:
            if call.scope is None or reply_scope != call.scope:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                    "error reply echoed foreign scope",
                                    method=call.method)

        code = error.get("code")
        if not isinstance(code, str) or not code:
            raise WireViolation("WIRE_UNKNOWN_ERROR_CODE", "error reply missing string code", method=call.method)
        if code in self.retired_v1_codes:
            raise WireViolation("WIRE_RETIRED_V1_ERROR",
                                "retired v1 error code is forbidden on protocol 2",
                                method=call.method)
        if code not in self.errors_by_code:
            raise WireViolation("WIRE_UNKNOWN_ERROR_CODE", "unknown error code", method=call.method)

        allowed = self._allowed_errors_for(call.method, call.scoped)
        if code not in allowed:
            raise WireViolation("WIRE_DISALLOWED_METHOD_ERROR",
                                f"error code is not allowed for {call.method}",
                                method=call.method)
        self._validate_error_detail(code, error, call)
        if call.method == "accounts.switch" and call.switch_id:
            psw = self.pending_switches.get(call.switch_id)
            if psw is not None and psw.wire_id == call.wire_id:
                self.pending_switches.pop(call.switch_id, None)

    def _validate_error_detail(self, code: str, error: dict[str, Any], call: PendingCall) -> None:
        method_name = call.method
        err_spec = self.errors_by_code[code]
        schema = err_spec["detail_schema"]
        if schema is None:
            return
        fields = schema.get("fields", {})
        if code == "rate_limited" and "retry_after_ms" in error:
            val = error["retry_after_ms"]
            fspec = fields["retry_after_ms"]
            if not _is_int(val) or not (fspec["min"] <= val <= fspec["max"]):
                raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                    "rate_limited.retry_after_ms out of range",
                                    method=method_name)
        if code in ("credential_invalid", "credential_expired"):
            cred = error.get("credential")
            rev = error.get("revision")
            if not isinstance(cred, str) or not cred:
                raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                    f"{code} requires non-empty string credential",
                                    method=method_name)
            if self.manifest is not None and cred not in self.credentials_by_id:
                raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                    f"{code} names undeclared credential",
                                    method=method_name)
            if not isinstance(rev, str) or not rev:
                raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                    f"{code} requires non-empty string revision",
                                    method=method_name)
            if method_name == "secrets.get":
                if not call.credential_id or call.credential_undeclared or cred != call.credential_id:
                    raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                        f"{code} must name the requested credential",
                                        method=method_name)
                if call.credential_scope == "account" and call.scope is None:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                        "account secrets.get requires connection and generation",
                                        method=method_name)
                self._record_credential_revision(cred, call.scope, rev, cred_scope=call.credential_scope)
            else:
                if "secrets" not in self.granted:
                    raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                        f"{code} requires secrets grant",
                                        method=method_name)
                decl = self.credentials_by_id.get(cred)
                cred_scope = decl["scope"] if decl is not None else None
                if cred_scope == "account" and call.scope is None:
                    raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                        f"{code} cannot name an account credential on an unscoped call",
                                        method=method_name)
                if cred_scope == "account":
                    observed = self.observed_credential_revisions.get((cred, call.scope[0])) if call.scope is not None else None
                elif cred_scope is not None:
                    observed = self.observed_credential_revisions.get((cred, None))
                else:
                    observed = set()
                    if call.scope is not None:
                        observed.update(self.observed_credential_revisions.get((cred, call.scope[0]), ()))
                    observed.update(self.observed_credential_revisions.get((cred, None), ()))
                if not observed or rev not in observed:
                    raise WireViolation("WIRE_INVALID_ERROR_DETAIL",
                                        f"{code} revision does not match a disclosed credential revision",
                                        method=method_name)

    def _handle_notify(self, direction: str, msg: dict[str, Any]) -> None:
        name = msg.get("name")
        data = msg.get("data")
        if not isinstance(name, str) or not isinstance(data, dict):
            raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "notify requires string name and object data")
        frame_key = f"notify:{name}"
        frame = self.frames_by_name.get(frame_key)
        if frame is None:
            raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "unknown notification")
        if frame["direction"] != direction:
            raise WireViolation("WIRE_WRONG_DIRECTION", "notify sent in wrong direction")
        if frame["capability"] != "core" and frame["capability"] not in self.granted:
            raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED", "notify capability is not granted")

        scope = _extract_scope(data)
        self.scan_sentinels(f"notify:{name}", data)

        if name == "status":
            schema = frame["payload_schema"]
            state = data.get("state")
            if "capability" in data:
                cap = data["capability"]
                if not isinstance(cap, str) or cap not in self.granted:
                    raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "status capability is not granted")
                if state not in schema["capability_states"]:
                    raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "invalid capability status state")
                non_account_cred = False
                if state == "needs-credential":
                    cid = data.get("credential")
                    if not isinstance(cid, str) or not cid:
                        raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "needs-credential requires non-empty credential id")
                    if self.manifest is not None and cid not in self.credentials_by_id:
                        raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "needs-credential names undeclared credential id")
                    decl = self.credentials_by_id.get(cid)
                    if decl is not None and decl["scope"] != "account":
                        non_account_cred = True
                if "connections" not in self.granted and scope is not None:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO", "status forbids scope without connections grant")
                if "connections" in self.granted and scope is None and not non_account_cred:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO", "capability status requires scope when connections is granted")
            else:
                if scope is not None:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO", "root status must omit connection and generation")
                if state not in schema["root_states"]:
                    raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "invalid root status state")
        elif name == "credential.changed":
            schema = frame["payload_schema"]
            cid = data.get("credential")
            change = data.get("change")
            if not isinstance(cid, str) or not cid or change not in schema["changes"]:
                raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "credential.changed requires credential and valid change")
            if change in schema["revision_on_changes"]:
                if not isinstance(data.get("revision"), str) or not data["revision"]:
                    raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "credential.changed requires non-empty revision")
            decl = self.credentials_by_id.get(cid)
            if self.manifest is not None and decl is None:
                raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "credential.changed names undeclared credential id")
            if decl is not None:
                if decl["scope"] == "account" and scope is None:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                        "account credential.changed requires connection and generation")
                if decl["scope"] != "account" and scope is not None:
                    raise WireViolation("WIRE_BAD_SCOPE_ECHO",
                                        "non-account credential.changed must omit connection and generation")
            if isinstance(data.get("revision"), str) and data["revision"]:
                self._record_credential_revision(cid, scope, data["revision"], cred_scope=decl["scope"] if decl is not None else None)
        elif name == "work.status":
            if scope is None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO", "work.status requires connection and generation")
            active = data.get("active")
            pending = data.get("pending")
            unknown = data.get("unknown")
            if not _is_int(active) or active < 0 or not _is_int(pending) or pending < 0:
                raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "work.status active/pending must be non-negative ints")
            if unknown is not None:
                if not _is_int(unknown) or unknown < 0 or unknown > pending:
                    raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "work.status unknown must satisfy 0 <= unknown <= pending")
            if "next_wake_ms" in data and data["next_wake_ms"] is not None:
                if not _is_int(data["next_wake_ms"]) or data["next_wake_ms"] < 0:
                    raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "work.status next_wake_ms must be a non-negative int")
        elif name == "lease.invalidated":
            if "connections" in self.granted and scope is None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO", "lease.invalidated requires scope when connections is granted")
            if "connections" not in self.granted and scope is not None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO", "lease.invalidated forbids scope without connections grant")
            lease_tok = data.get("lease")
            all_flag = data.get("all")
            if lease_tok is not None and (not isinstance(lease_tok, str) or not lease_tok or len(lease_tok.encode("utf-8")) > 512):
                raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "lease.invalidated lease token is invalid")
            if all_flag is not None and not isinstance(all_flag, bool):
                raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "lease.invalidated all flag must be a bool")
            if lease_tok is None and all_flag is not True:
                raise WireViolation("WIRE_BAD_NOTIFY_SHAPE", "lease.invalidated requires lease or all=true")
        elif name == "connection.retired":
            if scope is None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO", "connection.retired requires connection and generation")
            self.retired_scopes.add(scope)
            if self.active_scope == scope:
                self.active_scope = None

    def _handle_event(self, direction: str, msg: dict[str, Any]) -> None:
        if direction != "host_to_extension":
            raise WireViolation("WIRE_WRONG_DIRECTION", "event frames are host_to_extension only")
        name = msg.get("name")
        frame = self.frames_by_name.get(f"event:{name}")
        if frame is None:
            raise WireViolation("WIRE_BAD_EVENT_OR_ACK", "unknown event")
        if frame["capability"] not in self.granted:
            raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED", "event capability is not granted")
        seq = self._validate_wire_id(msg.get("seq"))
        data = msg.get("data")
        if not isinstance(data, dict):
            raise WireViolation("WIRE_BAD_EVENT_OR_ACK", "event data must be an object")
        scope = _extract_scope(data)
        if frame["scope_policy"] == "when_connections_granted":
            if "connections" in self.granted and scope is None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO", "event requires scope when connections is granted")
            if "connections" not in self.granted and scope is not None:
                raise WireViolation("WIRE_BAD_SCOPE_ECHO", "event forbids scope without connections grant")
        if name == "playback.session" and "prospective" in data:
            prospective = data["prospective"]
            if not isinstance(prospective, bool):
                raise WireViolation("WIRE_BAD_EVENT_OR_ACK", "playback.session prospective must be a bool")
            if prospective and data.get("kind") != "started":
                raise WireViolation("WIRE_BAD_EVENT_OR_ACK", "playback.session prospective:true is only valid on started events")
        self.delivered_event_seqs.append(seq)

    def _handle_ack(self, direction: str, msg: dict[str, Any]) -> None:
        if direction != "extension_to_host":
            raise WireViolation("WIRE_WRONG_DIRECTION", "ack frames are extension_to_host only")
        if "playback.report" not in self.granted:
            raise WireViolation("WIRE_METHOD_NOT_NEGOTIATED", "ack requires playback.report grant")
        seq = self._validate_wire_id(msg.get("seq"))
        if seq not in self.delivered_event_seqs:
            raise WireViolation("WIRE_BAD_EVENT_OR_ACK", f"unsolicited ack seq {seq}")
        if seq < self.acked_event_seq:
            raise WireViolation("WIRE_BAD_EVENT_OR_ACK", f"ack seq {seq} regressed below {self.acked_event_seq}")
        self.acked_event_seq = seq

    def _handle_log(self, direction: str, msg: dict[str, Any]) -> None:
        if direction != "extension_to_host":
            raise WireViolation("WIRE_WRONG_DIRECTION", "log frames are extension_to_host only")
        self.scan_sentinels("log", msg)
        if "level" in msg and not isinstance(msg["level"], str):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "log level must be a string")
        if "message" in msg and not isinstance(msg["message"], str):
            raise WireViolation("WIRE_BAD_PAYLOAD_SHAPE", "log message must be a string")


def replay_transcript(registry: dict[str, Any], case: dict[str, Any]) -> None:
    """Replay a declarative JSONL case (exemplar or negative) through WireSession."""
    session = WireSession(
        registry,
        manifest=case.get("manifest"),
        granted=case.get("granted"),
        leak_sentinels=case.get("leak_sentinels"),
    )
    for step in case["steps"]:
        direction = step["dir"]
        if "raw_utf8_hex" in step:
            session.feed_raw_line(direction, bytes.fromhex(step["raw_utf8_hex"]))
        elif "raw_text" in step:
            session.feed_raw_line(direction, step["raw_text"].encode("utf-8"))
        elif "raw_oversize_bytes" in step:
            base = dict(step["frame"])
            pad_len = int(step["raw_oversize_bytes"])
            base["pad"] = "x" * pad_len
            raw = (json.dumps(base, separators=(",", ":")) + "\n").encode("utf-8")
            session.feed_raw_line(direction, raw)
        elif "stderr_text" in step:
            session.scan_sentinels("stderr", step["stderr_text"])
        else:
            session.feed_frame(direction, step["frame"])
