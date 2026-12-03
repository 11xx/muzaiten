"""Validate the protocol-2 registry and pin a SHA-256 manifest over the bundle."""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sys
from typing import Any

BUNDLE_DIR = Path(__file__).resolve().parent
REGISTRY_PATH = BUNDLE_DIR / "registry.json"

REQUIRED_TOP_KEYS = {
    "capabilities",
    "error_groups",
    "errors",
    "features",
    "frames",
    "manifest",
    "methods",
    "retired_v1_errors",
    "schema_version",
    "transport",
}

REQUIRED_TRANSPORT_KEYS = {
    "bulk_line_bytes",
    "cancel_reply_deadline_ms",
    "cursor_max_bytes",
    "default_line_bytes",
    "eof_shutdown_grace_ms",
    "hello_deadline_ms",
    "manifest_version",
    "max_inflight_per_direction",
    "max_json_depth",
    "max_safe_id",
    "protocol_version",
    "reverse_rpc_max_deadline_ms",
    "tombstone_max_entries",
    "tombstone_ttl_ms",
}

VALID_CAP_STATUS = {"active", "reserved"}
VALID_CONN_WHEN = {"always", "never", "account_credential_declared"}
VALID_DIRECTIONS = {"host_to_extension", "extension_to_host"}
VALID_FRAME_DIRECTIONS = {"host_to_extension", "extension_to_host", "bidirectional"}
VALID_SCOPE_POLICIES = {
    "none",
    "required",
    "when_connections_granted",
    "conditional_menu_or_catalogue",
    "per_credential_declaration",
    "account_only",
}
VALID_READINESS_POLICIES = {
    "hello_only",
    "connection_bound",
    "capability_ready",
    "per_credential_scope",
    "conditional_placement",
}
VALID_DEADLINE_MODELS = {
    "fixed",
    "shared_job",
    "reverse_cap",
    "reverse_cap_with_core_read",
    "reverse_cap_with_flow",
}
VALID_LINE_LIMITS = {"default", "bulk"}
VALID_UNKNOWN_PARAM_POLICIES = {"ignore", "reject"}
VALID_ERROR_GROUPS = {"common", "scoped", "service", "store", "domain"}
VALID_WIRE_TYPES = {"hello", "cancel", "notify", "event", "ack", "log"}
VALID_PAGING_MODES = {
    "none",
    "cursor",
    "optional_child_cursor",
    "caller_chunked",
    "snapshot",
    "snapshot_cursor",
    "session_cursor",
    "ticket_chain",
}
VALID_PAGING_KEYS = {"bound_to", "continue_field", "cursor_field", "cursor_max_bytes", "mode", "next_field"}

LIMIT_UPPER_BOUNDS: dict[str, int] = {
    "core_read_deadline_ms": 8000,
    "cursor_max_bytes": 512,
    "default_items": 200,
    "default_rows": 64,
    "max_account_bytes": 512,
    "max_account_id_bytes": 512,
    "max_accounts": 500,
    "max_args_depth": 16,
    "max_callback_code_bytes": 2048,
    "max_chips": 32,
    "max_choice_id_bytes": 64,
    "max_choice_label_bytes": 160,
    "max_choices": 8,
    "max_destination_bytes": 512,
    "max_device_code_bytes": 64,
    "max_dimension_px": 32768,
    "max_display_chars": 120,
    "max_encoded_bytes": 8 * 1024 * 1024,
    "max_enqueue_entries": 200,
    "max_expanded_rows": 256,
    "max_flow_ms": 300000,
    "max_input_bytes": 16384,
    "max_item_id_bytes": 512,
    "max_item_url_bytes": 4096,
    "max_items": 5000,
    "max_lease_token_bytes": 512,
    "max_loopback_path_bytes": 128,
    "max_message_bytes": 1024,
    "max_name_chars": 80,
    "max_occurrences": 5000,
    "max_page_bytes": 524288,
    "max_path_bytes": 512,
    "max_path_components": 16,
    "max_prompt_ms": 120000,
    "max_purpose_bytes": 512,
    "max_query_bytes": 4096,
    "max_refs": 200,
    "max_refs_bytes_ceiling": 65536,
    "max_report_context_bytes": 4096,
    "max_row_bytes": 65536,
    "max_rows": 64,
    "max_source_attribution_chars": 256,
    "max_summaries": 500,
    "max_switch_id_bytes": 128,
    "max_tickets": 16,
    "max_total_count": 1000000,
    "max_tracks": 500,
    "max_url_bytes": 16384,
    "max_value_bytes": 16384,
    "min_expiry_margin_ms": 300000,
    "min_input_bytes": 1024,
    "min_value_bytes": 16384,
}
LIMIT_LIST_KEYS = {
    "allowed_commands",
    "allowed_kinds",
    "allowed_mimes",
    "allowed_ops",
    "allowed_queries",
    "allowed_seed_kinds",
    "allowed_values",
    "masked_input_credentials",
    "text_input_fields",
}
LIMIT_KEY_REF_KEYS = {
    "declared_limit_key",
    "declared_max_refs_bytes_key",
    "declared_max_refs_key",
}
REQUIRED_METHOD_LIMIT_KEYS: dict[str, set[str]] = {
    "accounts.list": {"max_account_id_bytes", "max_accounts", "max_display_chars"},
    "accounts.switch": {"max_account_id_bytes", "max_switch_id_bytes"},
    "actions.invoke": {"cursor_max_bytes", "max_input_bytes", "max_item_id_bytes", "max_items", "max_message_bytes"},
    "auth.answer": {"max_callback_code_bytes", "max_input_bytes", "min_input_bytes"},
    "auth.begin": {"max_flow_ms", "max_tickets"},
    "auth.interaction": {
        "allowed_kinds",
        "masked_input_credentials",
        "max_choice_id_bytes",
        "max_choice_label_bytes",
        "max_choices",
        "max_device_code_bytes",
        "max_flow_ms",
        "max_loopback_path_bytes",
        "max_prompt_ms",
        "max_purpose_bytes",
        "max_tickets",
        "max_url_bytes",
        "text_input_fields",
    },
    "catalogue.detail": {"cursor_max_bytes", "declared_limit_key", "default_items", "max_items", "max_total_count"},
    "catalogue.hydrate": {"declared_max_refs_bytes_key", "declared_max_refs_key", "max_refs", "max_refs_bytes_ceiling"},
    "catalogue.page": {"cursor_max_bytes", "declared_limit_key", "max_destination_bytes", "max_items", "max_total_count"},
    "catalogue.search": {"cursor_max_bytes", "declared_limit_key", "max_items", "max_query_bytes", "max_total_count"},
    "connections.open": {"max_account_bytes", "max_name_chars"},
    "lease.check": {"max_lease_token_bytes"},
    "lease.release": {"max_lease_token_bytes"},
    "library.command": {"allowed_commands", "max_args_depth", "max_enqueue_entries"},
    "library.read": {
        "allowed_queries",
        "core_read_deadline_ms",
        "cursor_max_bytes",
        "default_rows",
        "max_expanded_rows",
        "max_page_bytes",
        "max_row_bytes",
        "max_rows",
    },
    "media.resolve": {
        "max_item_url_bytes",
        "max_report_context_bytes",
        "max_source_attribution_chars",
        "max_url_bytes",
        "min_expiry_margin_ms",
    },
    "playlists.apply_diff": {"allowed_ops"},
    "playlists.list": {"cursor_max_bytes", "max_summaries"},
    "playlists.read": {"cursor_max_bytes", "max_occurrences"},
    "radio.next": {"cursor_max_bytes", "max_chips", "max_tracks"},
    "radio.start": {"allowed_seed_kinds", "cursor_max_bytes", "max_chips", "max_tracks"},
    "radio.tune": {"cursor_max_bytes", "max_chips", "max_tracks"},
    "resource.consumed": set(),
    "resource.fetch": {"allowed_mimes", "max_dimension_px", "max_encoded_bytes", "max_path_bytes", "max_path_components"},
    "secrets.delete": set(),
    "secrets.get": {"max_value_bytes"},
    "secrets.put": {"max_value_bytes", "min_value_bytes"},
    "track.feedback": {"allowed_values"},
}
CURSOR_PAGING_MODES = {"cursor", "optional_child_cursor", "snapshot_cursor", "session_cursor"}
CURSOR_PAGING_REQUIRED_KEYS = {"bound_to", "cursor_field", "cursor_max_bytes", "mode", "next_field"}

TOKEN_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,63}$")
IGNORED_BUNDLE_NAMES = {"__pycache__", ".DS_Store", "BUNDLE.sha256"}
IGNORED_BUNDLE_SUFFIXES = {".pyc", ".pyo"}


class RegistryValidationError(ValueError):
    """Structured error raised when registry.json violates schema or invariants."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message


def _require(condition: bool, code: str, message: str) -> None:
    if not condition:
        raise RegistryValidationError(code, message)


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _check_sorted_unique(items: list[dict[str, Any]], key: str, table: str) -> dict[str, dict[str, Any]]:
    _require(isinstance(items, list) and len(items) > 0, "EMPTY_TABLE", f"{table} must be a non-empty list")
    keys: list[str] = []
    index: dict[str, dict[str, Any]] = {}
    for entry in items:
        _require(isinstance(entry, dict), "INVALID_ENTRY", f"{table} entry must be an object")
        name = entry.get(key)
        _require(isinstance(name, str) and bool(name), "MISSING_KEY", f"{table} entry missing string {key!r}")
        _require(name not in index, "DUPLICATE_ENTRY", f"duplicate {key!r} {name!r} in {table}")
        keys.append(name)
        index[name] = entry
    _require(keys == sorted(keys), "UNSORTED_TABLE", f"{table} must be strictly sorted by {key!r}")
    return index


def _check_string_list(value: Any, code: str, label: str, *, sorted_unique: bool = True) -> list[str]:
    _require(isinstance(value, list), code, f"{label} must be a list")
    for item in value:
        _require(isinstance(item, str) and bool(item), code, f"{label} entries must be non-empty strings")
    if sorted_unique:
        _require(len(set(value)) == len(value), "DUPLICATE_ENTRY", f"{label} contains duplicates")
        _require(value == sorted(value), "UNSORTED_LIST", f"{label} must be sorted")
    return value


def _check_regex_pattern(value: Any, code: str, label: str) -> str:
    _require(isinstance(value, str) and bool(value), code, f"{label} must be a non-empty regex string")
    try:
        re.compile(value)
    except re.error as exc:
        raise RegistryValidationError(code, f"{label} is not a valid regex: {exc}") from exc
    return value


def _validate_method_paging(name: str, paging: Any, transport: dict[str, Any]) -> None:
    _require(isinstance(paging, dict), "INVALID_PAGING", f"method {name!r} paging must be an object")
    extra = set(paging.keys()) - VALID_PAGING_KEYS
    _require(not extra, "INVALID_PAGING", f"method {name!r} paging has unknown keys: {sorted(extra)}")
    mode = paging.get("mode")
    _require(isinstance(mode, str) and mode in VALID_PAGING_MODES, "INVALID_PAGING", f"method {name!r} invalid paging.mode")
    if mode in CURSOR_PAGING_MODES:
        missing = CURSOR_PAGING_REQUIRED_KEYS - set(paging.keys())
        _require(not missing, "INVALID_PAGING", f"method {name!r} paging missing required key(s): {sorted(missing)}")
    elif mode == "ticket_chain":
        _require("continue_field" in paging, "INVALID_PAGING", f"method {name!r} paging missing continue_field")
    for str_key in ("bound_to", "continue_field", "cursor_field", "next_field"):
        if str_key in paging:
            val = paging[str_key]
            _require(isinstance(val, str) and bool(val), "INVALID_PAGING", f"method {name!r} paging.{str_key} must be non-empty string")
    if "cursor_max_bytes" in paging:
        cmax = paging["cursor_max_bytes"]
        _require(
            _is_int(cmax) and cmax == transport["cursor_max_bytes"],
            "INVALID_PAGING",
            f"method {name!r} paging.cursor_max_bytes must equal transport.cursor_max_bytes",
        )


def _validate_method_limits(name: str, method: dict[str, Any], transport: dict[str, Any]) -> None:
    limits = method.get("limits")
    _require(isinstance(limits, dict), "INVALID_LIMITS", f"method {name!r} limits must be an object")
    required_keys = REQUIRED_METHOD_LIMIT_KEYS.get(name)
    if required_keys is not None:
        missing = required_keys - set(limits.keys())
        _require(
            not missing,
            "MISSING_REQUIRED_LIMIT",
            f"methods[{name}].limits missing required key(s): {sorted(missing)}",
        )
        unexpected = set(limits.keys()) - required_keys
        _require(
            not unexpected,
            "INVALID_LIMITS",
            f"methods[{name}].limits has unexpected key(s): {sorted(unexpected)}",
        )
    for k, v in limits.items():
        _require(isinstance(k, str) and bool(k), "INVALID_LIMITS", f"method {name!r} limits keys must be non-empty strings")
        if k in LIMIT_LIST_KEYS:
            checked = _check_string_list(v, "INVALID_LIMITS", f"methods[{name}].limits.{k}")
            _require(len(checked) > 0, "INVALID_LIMITS", f"methods[{name}].limits.{k} must be non-empty")
        elif k in LIMIT_KEY_REF_KEYS:
            _require(
                isinstance(v, str) and v.startswith(f"{name}.") and len(v) > len(name) + 1,
                "INVALID_LIMITS",
                f"methods[{name}].limits.{k} must reference a manifest limit key for {name!r}",
            )
        elif k in LIMIT_UPPER_BOUNDS:
            _require(_is_int(v) and v > 0, "INVALID_LIMITS", f"methods[{name}].limits.{k} must be a positive integer")
            upper = LIMIT_UPPER_BOUNDS[k]
            if k == "max_items" and method["reply_line_limit"] != "bulk":
                upper = min(upper, 200)
            _require(
                v <= upper,
                "INVALID_LIMITS",
                f"methods[{name}].limits.{k}={v} exceeds documented upper bound {upper}",
            )
        else:
            raise RegistryValidationError("INVALID_LIMITS", f"methods[{name}].limits has unknown key {k!r}")

    if "cursor_max_bytes" in limits:
        _require(
            limits["cursor_max_bytes"] == transport["cursor_max_bytes"],
            "LIMIT_CEILING_MISMATCH",
            f"methods[{name}].limits.cursor_max_bytes must equal transport.cursor_max_bytes",
        )
    if "max_args_depth" in limits:
        _require(
            limits["max_args_depth"] <= transport["max_json_depth"],
            "INVALID_LIMITS",
            f"methods[{name}].limits.max_args_depth exceeds transport.max_json_depth",
        )
    if "core_read_deadline_ms" in limits:
        _require(
            limits["core_read_deadline_ms"] <= method["deadline_ms"],
            "INVALID_LIMITS",
            f"methods[{name}].limits.core_read_deadline_ms exceeds method deadline_ms",
        )
    if "default_items" in limits and "max_items" in limits:
        _require(limits["default_items"] <= limits["max_items"], "INVALID_LIMITS", f"{name} default_items > max_items")
    if "default_rows" in limits and "max_rows" in limits:
        _require(limits["default_rows"] <= limits["max_rows"], "INVALID_LIMITS", f"{name} default_rows > max_rows")
    if "max_rows" in limits and "max_expanded_rows" in limits:
        _require(limits["max_rows"] <= limits["max_expanded_rows"], "INVALID_LIMITS", f"{name} max_rows > max_expanded_rows")
    if "max_row_bytes" in limits and "max_page_bytes" in limits:
        _require(
            limits["max_row_bytes"] <= limits["max_page_bytes"] <= transport["default_line_bytes"],
            "INVALID_LIMITS",
            f"{name} row/page byte limits out of order or exceed default_line_bytes",
        )
    if "min_input_bytes" in limits and "max_input_bytes" in limits:
        _require(limits["min_input_bytes"] <= limits["max_input_bytes"], "INVALID_LIMITS", f"{name} min_input_bytes > max_input_bytes")
    if "min_value_bytes" in limits and "max_value_bytes" in limits:
        _require(limits["min_value_bytes"] <= limits["max_value_bytes"], "INVALID_LIMITS", f"{name} min_value_bytes > max_value_bytes")
    if "max_prompt_ms" in limits and "max_flow_ms" in limits:
        _require(limits["max_prompt_ms"] <= limits["max_flow_ms"], "INVALID_LIMITS", f"{name} max_prompt_ms > max_flow_ms")


def _reject_json_constant(token: str) -> Any:
    raise RegistryValidationError("INVALID_JSON", f"non-standard JSON constant {token!r} is forbidden")


def _check_acyclic(graph: dict[str, list[str]]) -> None:
    visiting: set[str] = set()
    visited: set[str] = set()

    def dfs(node: str) -> None:
        if node in visited:
            return
        _require(node not in visiting, "CAPABILITY_CYCLE", f"cyclic capability prerequisite at {node!r}")
        visiting.add(node)
        for dep in graph.get(node, []):
            dfs(dep)
        visiting.remove(node)
        visited.add(node)

    for node in graph:
        dfs(node)


def validate_registry(data: Any) -> dict[str, Any]:
    """Validate an in-memory registry object and return it on success."""
    _require(isinstance(data, dict), "INVALID_ROOT", "registry root must be a JSON object")
    missing_top = REQUIRED_TOP_KEYS - set(data.keys())
    extra_top = set(data.keys()) - REQUIRED_TOP_KEYS
    _require(not missing_top, "MISSING_SECTION", f"missing top-level sections: {sorted(missing_top)}")
    _require(not extra_top, "UNKNOWN_SECTION", f"unknown top-level sections: {sorted(extra_top)}")
    _require(_is_int(data["schema_version"]) and data["schema_version"] == 1,
             "INVALID_SCHEMA_VERSION", "schema_version must be 1")

    # 1. Transport bounds
    transport = data["transport"]
    _require(isinstance(transport, dict), "INVALID_TRANSPORT", "transport must be an object")
    _require(set(transport.keys()) == REQUIRED_TRANSPORT_KEYS,
             "INVALID_TRANSPORT_KEYS",
             f"transport keys mismatch: expected {sorted(REQUIRED_TRANSPORT_KEYS)}, got {sorted(transport.keys())}")
    for key, val in transport.items():
        _require(_is_int(val) and val > 0, "INVALID_TRANSPORT_VALUE", f"transport.{key} must be a positive integer")
    _require(transport["protocol_version"] == 2, "INVALID_PROTOCOL_VERSION", "protocol_version must be 2")
    _require(transport["manifest_version"] == 1, "INVALID_MANIFEST_VERSION", "manifest_version must be 1")
    _require(transport["default_line_bytes"] < transport["bulk_line_bytes"],
             "INVALID_LINE_BOUNDS", "default_line_bytes must be smaller than bulk_line_bytes")
    _require(transport["max_safe_id"] == (1 << 53) - 1,
             "INVALID_MAX_SAFE_ID", "max_safe_id must equal 2^53 - 1")

    # 2. Errors and error_groups
    errors_by_code = _check_sorted_unique(data["errors"], "code", "errors")
    _require(len(errors_by_code) <= 128, "TOO_MANY_ERRORS", "errors table exceeds 128-bit ErrorMask capacity")
    group_members_from_errors: dict[str, list[str]] = {g: [] for g in VALID_ERROR_GROUPS}
    for code, entry in errors_by_code.items():
        _require(TOKEN_RE.match(code) is not None, "INVALID_ERROR_CODE", f"bad error code {code!r}")
        group = entry.get("group")
        _require(group in VALID_ERROR_GROUPS, "INVALID_ERROR_GROUP", f"error {code!r} has unknown group {group!r}")
        _require(isinstance(entry.get("host_behavior"), str) and bool(entry["host_behavior"]),
                 "MISSING_HOST_BEHAVIOR", f"error {code!r} missing host_behavior")
        _require("detail_schema" in entry and (entry["detail_schema"] is None or isinstance(entry["detail_schema"], dict)),
                 "INVALID_DETAIL_SCHEMA", f"error {code!r} has invalid detail_schema")
        if code == "rate_limited":
            dschema = entry["detail_schema"]
            _require(isinstance(dschema, dict), "INVALID_DETAIL_SCHEMA", "rate_limited must declare detail_schema")
            rf = dschema.get("fields", {}).get("retry_after_ms")
            _require(
                isinstance(rf, dict)
                and rf.get("type") == "integer"
                and _is_int(rf.get("min"))
                and _is_int(rf.get("max"))
                and 0 <= rf["min"] <= rf["max"],
                "INVALID_DETAIL_SCHEMA",
                "rate_limited detail_schema.fields.retry_after_ms requires integer min/max bounds",
            )
        if code in ("credential_expired", "credential_invalid"):
            dschema = entry["detail_schema"]
            _require(isinstance(dschema, dict), "INVALID_DETAIL_SCHEMA", f"error {code!r} must declare detail_schema")
            _require(not dschema.get("optional_on_secrets_get"), "INVALID_DETAIL_SCHEMA",
                     f"error {code!r} must always require credential and revision detail")
            dfields = dschema.get("fields", {})
            for req_field in ("credential", "revision"):
                fspec = dfields.get(req_field)
                _require(
                    isinstance(fspec, dict) and fspec.get("type") == "string" and fspec.get("required") is True,
                    "INVALID_DETAIL_SCHEMA",
                    f"error {code!r} must require string detail field {req_field!r}",
                )
        group_members_from_errors[group].append(code)

    error_groups = data["error_groups"]
    _require(isinstance(error_groups, dict), "INVALID_ERROR_GROUPS", "error_groups must be an object")
    _require(set(error_groups.keys()) == {"common", "scoped", "service", "store"},
             "INVALID_ERROR_GROUPS", "error_groups must define common, scoped, service, store")
    for gname, codes in error_groups.items():
        checked = _check_string_list(codes, "INVALID_ERROR_GROUP_LIST", f"error_groups.{gname}")
        _require(checked == sorted(group_members_from_errors[gname]),
                 "ERROR_GROUP_MISMATCH",
                 f"error_groups.{gname} does not match errors entries tagged with group {gname!r}")

    # 3. Retired v1 errors
    retired_by_code = _check_sorted_unique(data["retired_v1_errors"], "code", "retired_v1_errors")
    for code, entry in retired_by_code.items():
        _require(code not in errors_by_code, "RETIRED_ERROR_COLLISION",
                 f"retired v1 error {code!r} collides with canonical error")
        replacements = _check_string_list(entry.get("replacements"), "INVALID_REPLACEMENTS",
                                          f"retired_v1_errors[{code}].replacements")
        _require(len(replacements) > 0, "INVALID_REPLACEMENTS",
                 f"retired v1 error {code!r} must list at least one canonical replacement")
        for rep in replacements:
            _require(rep in errors_by_code, "BROKEN_ERROR_REF",
                     f"retired v1 error {code!r} references unknown canonical error {rep!r}")
        _require(isinstance(entry.get("disposition"), str) and bool(entry["disposition"]),
                 "MISSING_DISPOSITION", f"retired v1 error {code!r} missing disposition")

    # 4. Capabilities
    caps_by_name = _check_sorted_unique(data["capabilities"], "name", "capabilities")
    active_caps = {name for name, c in caps_by_name.items() if c.get("status") == "active"}
    prereq_graph: dict[str, list[str]] = {}
    for name, cap in caps_by_name.items():
        _require(TOKEN_RE.match(name) is not None, "INVALID_CAPABILITY_NAME", f"bad capability name {name!r}")
        _require(cap.get("status") in VALID_CAP_STATUS, "INVALID_CAPABILITY_STATUS",
                 f"capability {name!r} has invalid status {cap.get('status')!r}")
        _require(isinstance(cap.get("optional_only"), bool), "INVALID_CAPABILITY_FIELD",
                 f"capability {name!r} optional_only must be bool")
        _require(cap.get("requires_connections_when") in VALID_CONN_WHEN, "INVALID_CAPABILITY_FIELD",
                 f"capability {name!r} has invalid requires_connections_when")
        reqs = _check_string_list(cap.get("requires_capabilities"), "INVALID_CAPABILITY_FIELD",
                                  f"capabilities[{name}].requires_capabilities")
        for dep in reqs:
            _require(dep in active_caps, "BROKEN_CAPABILITY_REF",
                     f"capability {name!r} requires unknown or inactive capability {dep!r}")
        if cap["requires_connections_when"] == "always":
            _require("connections" in reqs, "INCONSISTENT_CONNECTIONS_PREREQ",
                     f"capability {name!r} sets requires_connections_when='always' without requiring 'connections'")
        if cap["status"] == "reserved":
            _require(not cap["optional_only"] and not reqs
                     and not cap.get("mandatory_methods") and not cap.get("optional_methods")
                     and not cap.get("notifications") and not cap.get("events"),
                     "INVALID_RESERVED_CAPABILITY",
                     f"reserved capability {name!r} must not declare methods, frames, or prerequisites")
        _check_string_list(cap.get("manifest_requirements"), "INVALID_CAPABILITY_FIELD",
                           f"capabilities[{name}].manifest_requirements")
        _check_string_list(cap.get("mandatory_methods"), "INVALID_CAPABILITY_FIELD",
                           f"capabilities[{name}].mandatory_methods")
        _check_string_list(cap.get("optional_methods"), "INVALID_CAPABILITY_FIELD",
                           f"capabilities[{name}].optional_methods")
        _check_string_list(cap.get("notifications"), "INVALID_CAPABILITY_FIELD",
                           f"capabilities[{name}].notifications")
        _check_string_list(cap.get("events"), "INVALID_CAPABILITY_FIELD",
                           f"capabilities[{name}].events")
        _require(isinstance(cap.get("summary"), str) and bool(cap["summary"]),
                 "MISSING_SUMMARY", f"capability {name!r} missing summary")
        prereq_graph[name] = reqs
    _check_acyclic(prereq_graph)

    # 5. Methods
    methods_by_name = _check_sorted_unique(data["methods"], "name", "methods")
    expected_mandatory: dict[str, list[str]] = {c: [] for c in caps_by_name}
    expected_optional: dict[str, list[str]] = {c: [] for c in caps_by_name}
    for name, m in methods_by_name.items():
        _require(TOKEN_RE.match(name) is not None, "INVALID_METHOD_NAME", f"bad method name {name!r}")
        direction = m.get("direction")
        _require(direction in VALID_DIRECTIONS, "INVALID_DIRECTION", f"method {name!r} has invalid direction")
        cap = m.get("capability")
        _require(cap in active_caps, "BROKEN_CAPABILITY_REF", f"method {name!r} references unknown capability {cap!r}")
        extras = _check_string_list(m.get("extra_capabilities"), "INVALID_EXTRA_CAPABILITIES",
                                    f"methods[{name}].extra_capabilities")
        for extra in extras:
            _require(extra in active_caps, "BROKEN_CAPABILITY_REF",
                     f"method {name!r} extra_capability {extra!r} is not an active capability")
            _require(extra != cap, "DUPLICATE_CAPABILITY",
                     f"method {name!r} repeats primary capability {cap!r} in extra_capabilities")
        opt = m.get("optional_in_capability")
        _require(isinstance(opt, bool), "INVALID_METHOD_FIELD", f"method {name!r} optional_in_capability must be bool")
        (expected_optional if opt else expected_mandatory)[cap].append(name)

        scope_policy = m.get("scope_policy")
        _require(scope_policy in VALID_SCOPE_POLICIES, "INVALID_SCOPE_POLICY",
                 f"method {name!r} invalid scope_policy {scope_policy!r}")
        _require(m.get("readiness_policy") in VALID_READINESS_POLICIES, "INVALID_READINESS_POLICY",
                 f"method {name!r} invalid readiness_policy")
        _require(m.get("deadline_model") in VALID_DEADLINE_MODELS, "INVALID_DEADLINE_MODEL",
                 f"method {name!r} invalid deadline_model")
        deadline_ms = m.get("deadline_ms")
        _require(_is_int(deadline_ms) and deadline_ms > 0, "INVALID_DEADLINE",
                 f"method {name!r} deadline_ms must be positive int")
        if direction == "extension_to_host":
            _require(deadline_ms <= transport["reverse_rpc_max_deadline_ms"], "REVERSE_DEADLINE_EXCEEDED",
                     f"reverse RPC {name!r} deadline_ms exceeds reverse_rpc_max_deadline_ms")
        line_limit = m.get("reply_line_limit")
        _require(line_limit in VALID_LINE_LIMITS, "INVALID_LINE_LIMIT", f"method {name!r} invalid reply_line_limit")
        if line_limit == "bulk":
            _require(direction == "host_to_extension", "INVALID_BULK_DIRECTION",
                     f"reverse RPC {name!r} cannot use bulk reply_line_limit")
        unknown_policy = m.get("unknown_param_policy")
        _require(unknown_policy in VALID_UNKNOWN_PARAM_POLICIES, "INVALID_UNKNOWN_PARAM_POLICY",
                 f"method {name!r} invalid unknown_param_policy")
        if name.startswith("secrets."):
            _require(unknown_policy == "reject", "SECRETS_STRICT_KEYS_REQUIRED",
                     f"method {name!r} must enforce unknown_param_policy='reject'")

        egroups = _check_string_list(m.get("error_groups"), "INVALID_ERROR_GROUPS", f"methods[{name}].error_groups")
        sgroups = _check_string_list(m.get("scoped_error_groups"), "INVALID_ERROR_GROUPS",
                                     f"methods[{name}].scoped_error_groups")
        _require("common" in egroups, "MISSING_COMMON_ERRORS", f"method {name!r} must include 'common' error group")
        for g in egroups + sgroups:
            _require(g in error_groups, "BROKEN_ERROR_GROUP_REF",
                     f"method {name!r} references unknown error group {g!r}")
        _require(not (set(egroups) & set(sgroups)), "OVERLAPPING_ERROR_GROUPS",
                 f"method {name!r} repeats an error group across error_groups and scoped_error_groups")
        if scope_policy in {"required", "account_only"}:
            _require("scoped" in egroups, "MISSING_SCOPED_ERROR",
                     f"always-scoped method {name!r} must include 'scoped' in error_groups")
        elif scope_policy in {"when_connections_granted", "conditional_menu_or_catalogue", "per_credential_declaration"}:
            _require("scoped" in sgroups, "MISSING_SCOPED_ERROR",
                     f"conditionally-scoped method {name!r} must include 'scoped' in scoped_error_groups")

        extra_errs = _check_string_list(m.get("extra_errors"), "INVALID_EXTRA_ERRORS", f"methods[{name}].extra_errors")
        group_codes = {c for g in egroups + sgroups for c in error_groups[g]}
        for code in extra_errs:
            _require(code in errors_by_code, "BROKEN_ERROR_REF",
                     f"method {name!r} extra_errors references unknown error {code!r}")
            _require(code not in group_codes, "DUPLICATE_ERROR_IN_METHOD",
                     f"method {name!r} repeats error {code!r} already in error_groups")

        per_ref = _check_string_list(m.get("per_ref_errors"), "INVALID_PER_REF_ERRORS",
                                     f"methods[{name}].per_ref_errors")
        for code in per_ref:
            _require(code in errors_by_code, "BROKEN_ERROR_REF",
                     f"method {name!r} per_ref_errors references unknown error {code!r}")

        _validate_method_paging(name, m.get("paging"), transport)
        _validate_method_limits(name, m, transport)
        _require(isinstance(m.get("summary"), str) and bool(m["summary"]),
                 "MISSING_SUMMARY", f"method {name!r} missing summary")

    for cname, cap in caps_by_name.items():
        _require(cap["mandatory_methods"] == sorted(expected_mandatory[cname]),
                 "CAPABILITY_METHOD_MISMATCH",
                 f"capability {cname!r} mandatory_methods {cap['mandatory_methods']} != {sorted(expected_mandatory[cname])}")
        _require(cap["optional_methods"] == sorted(expected_optional[cname]),
                 "CAPABILITY_METHOD_MISMATCH",
                 f"capability {cname!r} optional_methods {cap['optional_methods']} != {sorted(expected_optional[cname])}")

    # 6. Frames
    frames_by_name = _check_sorted_unique(data["frames"], "name", "frames")
    expected_notifies: dict[str, list[str]] = {c: [] for c in caps_by_name}
    expected_events: dict[str, list[str]] = {c: [] for c in caps_by_name}
    for name, f in frames_by_name.items():
        _require(f.get("wire_type") in VALID_WIRE_TYPES, "INVALID_WIRE_TYPE",
                 f"frame {name!r} invalid wire_type {f.get('wire_type')!r}")
        _require(f.get("direction") in VALID_FRAME_DIRECTIONS, "INVALID_DIRECTION",
                 f"frame {name!r} invalid direction")
        cap = f.get("capability")
        _require(cap == "core" or cap in active_caps, "BROKEN_CAPABILITY_REF",
                 f"frame {name!r} references unknown capability {cap!r}")
        for extra in _check_string_list(f.get("extra_capabilities"), "INVALID_EXTRA_CAPABILITIES",
                                        f"frames[{name}].extra_capabilities"):
            _require(extra in active_caps, "BROKEN_CAPABILITY_REF",
                     f"frame {name!r} extra_capability {extra!r} is not an active capability")
        _require(f.get("scope_policy") in VALID_SCOPE_POLICIES, "INVALID_SCOPE_POLICY",
                 f"frame {name!r} invalid scope_policy")
        _require(_is_int(f.get("deadline_ms")) and f["deadline_ms"] >= 0, "INVALID_DEADLINE",
                 f"frame {name!r} deadline_ms must be non-negative int")
        _require(f.get("reply_line_limit") == "default", "INVALID_FRAME_LINE_LIMIT",
                 f"frame {name!r} must use default reply_line_limit")
        _require(isinstance(f.get("wire_name"), str), "INVALID_WIRE_NAME", f"frame {name!r} wire_name must be string")
        _require(isinstance(f.get("summary"), str) and bool(f["summary"]),
                 "MISSING_SUMMARY", f"frame {name!r} missing summary")
        if f["wire_type"] == "notify":
            _require(name == f"notify:{f['wire_name']}" and bool(f["wire_name"]), "INVALID_FRAME_NAME",
                     f"notify frame {name!r} must match notify:<wire_name>")
            if cap != "core":
                expected_notifies[cap].append(f["wire_name"])
        elif f["wire_type"] == "event":
            _require(name == f"event:{f['wire_name']}" and bool(f["wire_name"]), "INVALID_FRAME_NAME",
                     f"event frame {name!r} must match event:<wire_name>")
            if cap != "core":
                expected_events[cap].append(f["wire_name"])
        else:
            _require(name == f["wire_type"] and f["wire_name"] == "", "INVALID_FRAME_NAME",
                     f"frame {name!r} must match wire_type with empty wire_name")
        if name == "notify:status":
            pschema = f.get("payload_schema")
            _require(isinstance(pschema, dict), "INVALID_FRAME_SCHEMA", "notify:status requires payload_schema")
            root_states = _check_string_list(pschema.get("root_states"), "INVALID_FRAME_SCHEMA", "notify:status.root_states")
            cap_states = _check_string_list(pschema.get("capability_states"), "INVALID_FRAME_SCHEMA", "notify:status.capability_states")
            _require(len(root_states) > 0 and len(cap_states) > 0, "INVALID_FRAME_SCHEMA",
                     "notify:status requires non-empty root_states and capability_states")
            opt_fields = pschema.get("optional_fields", [])
            _require("credential" not in opt_fields, "INVALID_FRAME_SCHEMA",
                     "notify:status must not mark credential as optional for needs-credential")
            req_by_state = pschema.get("required_fields_for_state", {})
            _require(
                isinstance(req_by_state, dict) and "credential" in req_by_state.get("needs-credential", []),
                "INVALID_FRAME_SCHEMA",
                "notify:status must require credential for needs-credential state",
            )
        elif name == "notify:credential.changed":
            pschema = f.get("payload_schema")
            _require(isinstance(pschema, dict), "INVALID_FRAME_SCHEMA", "notify:credential.changed requires payload_schema")
            changes = _check_string_list(pschema.get("changes"), "INVALID_FRAME_SCHEMA", "notify:credential.changed.changes")
            rev_on = _check_string_list(
                pschema.get("revision_on_changes"),
                "INVALID_FRAME_SCHEMA",
                "notify:credential.changed.revision_on_changes",
            )
            _require(len(changes) > 0 and len(rev_on) > 0 and set(rev_on).issubset(changes),
                     "INVALID_FRAME_SCHEMA",
                     "notify:credential.changed requires non-empty changes and revision_on_changes subset")

    for cname, cap in caps_by_name.items():
        _require(cap["notifications"] == sorted(expected_notifies[cname]),
                 "CAPABILITY_FRAME_MISMATCH",
                 f"capability {cname!r} notifications mismatch")
        _require(cap["events"] == sorted(expected_events[cname]),
                 "CAPABILITY_FRAME_MISMATCH",
                 f"capability {cname!r} events mismatch")

    # 7. Manifest and features
    manifest = data["manifest"]
    _require(isinstance(manifest, dict), "INVALID_MANIFEST", "manifest section must be an object")
    _require(manifest.get("manifest_version") == transport["manifest_version"],
             "MANIFEST_VERSION_MISMATCH", "manifest.manifest_version must match transport.manifest_version")
    creds = manifest.get("credentials")
    _require(isinstance(creds, dict), "INVALID_CREDENTIALS_SCHEMA", "manifest.credentials must be an object")
    _require(creds.get("min_entries") == 1 and creds.get("max_entries") == 16,
             "INVALID_CREDENTIALS_SCHEMA", "credentials entry bounds must be 1..16")
    _require(creds.get("scopes") == ["account", "application", "service"],
             "INVALID_CREDENTIALS_SCHEMA", "credentials scopes must freeze account|application|service")
    _require(creds.get("access_modes") == ["disclose"],
             "INVALID_CREDENTIALS_SCHEMA", "credentials access_modes must freeze ['disclose']")
    _require(creds.get("flow_allowed_scopes") == ["account"],
             "INVALID_CREDENTIALS_SCHEMA", "only account scope may use flow provision")
    _require(creds.get("service_allowed_provisions") == ["user"],
             "INVALID_CREDENTIALS_SCHEMA", "service credentials must be user-provisioned")
    _require(creds.get("max_label_chars") == 80 and creds.get("max_purpose_chars") == 256,
             "INVALID_CREDENTIALS_SCHEMA", "credential label/purpose caps must be 80/256")
    _require(creds.get("max_bytes_ceiling") == 16384 and creds.get("forbid_url_in_text") is True,
             "INVALID_CREDENTIALS_SCHEMA", "credential max_bytes ceiling must be 16384 with URL rejection")
    for ckey in ("kinds", "provisions", "required_fields", "unmaskable_kinds"):
        clist = _check_string_list(creds.get(ckey), "INVALID_CREDENTIALS_SCHEMA", f"manifest.credentials.{ckey}")
        _require(len(clist) > 0, "INVALID_CREDENTIALS_SCHEMA", f"manifest.credentials.{ckey} must be non-empty")

    app_cfg = manifest.get("application_config")
    _require(isinstance(app_cfg, dict) and app_cfg.get("max_entries") == 16 and app_cfg.get("max_value_bytes") == 256,
             "INVALID_APP_CONFIG_SCHEMA", "application_config bounds must be <=16 entries and <=256 B values")
    _check_regex_pattern(app_cfg.get("key_pattern"), "INVALID_APP_CONFIG_SCHEMA", "manifest.application_config.key_pattern")

    for pkey in ("id_pattern", "service_token_pattern", "item_token_pattern"):
        _check_regex_pattern(manifest.get(pkey), "INVALID_MANIFEST", f"manifest.{pkey}")

    for mkey in (
        "max_arg_chars",
        "max_args",
        "max_capabilities",
        "max_file_bytes",
        "max_item_token_bytes",
        "max_name_chars",
        "max_publisher_chars",
        "max_service_token_bytes",
        "max_services",
        "max_version_chars",
    ):
        _require(_is_int(manifest.get(mkey)) and manifest[mkey] > 0, "INVALID_MANIFEST", f"manifest.{mkey} must be positive int")
    _require(_is_int(creds.get("min_max_bytes")) and 1 <= creds["min_max_bytes"] <= creds["max_bytes_ceiling"],
             "INVALID_CREDENTIALS_SCHEMA", "credentials min_max_bytes out of bounds")

    mlimits = manifest.get("limits")
    _require(isinstance(mlimits, dict), "INVALID_MANIFEST", "manifest.limits must be an object")
    for cat_method in ("catalogue.page", "catalogue.search", "catalogue.detail"):
        entry = mlimits.get(cat_method)
        _require(isinstance(entry, dict), "INVALID_MANIFEST", f"manifest.limits[{cat_method}] must be an object")
        ceil_val = entry.get("max_items_ceiling")
        _require(_is_int(ceil_val) and 1 <= ceil_val <= 200, "INVALID_MANIFEST", f"manifest.limits[{cat_method}].max_items_ceiling invalid")
        if cat_method in methods_by_name:
            _require(
                ceil_val == methods_by_name[cat_method]["limits"].get("max_items"),
                "LIMIT_CEILING_MISMATCH",
                f"manifest.limits[{cat_method}].max_items_ceiling != methods[{cat_method}].limits.max_items",
            )
    det_default = mlimits["catalogue.detail"].get("default_items")
    _require(
        _is_int(det_default) and 1 <= det_default <= mlimits["catalogue.detail"]["max_items_ceiling"],
        "INVALID_MANIFEST",
        "manifest.limits[catalogue.detail].default_items out of bounds",
    )
    if "catalogue.detail" in methods_by_name:
        _require(
            det_default == methods_by_name["catalogue.detail"]["limits"].get("default_items"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.limits[catalogue.detail].default_items != methods[catalogue.detail].limits.default_items",
        )
    hyd_lim = mlimits.get("catalogue.hydrate")
    _require(isinstance(hyd_lim, dict), "INVALID_MANIFEST", "manifest.limits[catalogue.hydrate] must be an object")
    _require(
        _is_int(hyd_lim.get("max_refs_ceiling")) and 1 <= hyd_lim["max_refs_ceiling"] <= 200,
        "INVALID_MANIFEST",
        "manifest.limits[catalogue.hydrate].max_refs_ceiling out of bounds",
    )
    _require(
        _is_int(hyd_lim.get("max_refs_bytes_ceiling")) and 1 <= hyd_lim["max_refs_bytes_ceiling"] <= transport["default_line_bytes"],
        "INVALID_MANIFEST",
        "manifest.limits[catalogue.hydrate].max_refs_bytes_ceiling out of bounds",
    )
    if "catalogue.hydrate" in methods_by_name:
        _require(
            hyd_lim["max_refs_ceiling"] == methods_by_name["catalogue.hydrate"]["limits"].get("max_refs"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.limits[catalogue.hydrate].max_refs_ceiling != methods[catalogue.hydrate].limits.max_refs",
        )
        _require(
            hyd_lim["max_refs_bytes_ceiling"] == methods_by_name["catalogue.hydrate"]["limits"].get("max_refs_bytes_ceiling"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.limits[catalogue.hydrate].max_refs_bytes_ceiling != methods[catalogue.hydrate].limits.max_refs_bytes_ceiling",
        )
    if "secrets.get" in methods_by_name:
        _require(
            creds["max_bytes_ceiling"] == methods_by_name["secrets.get"]["limits"].get("max_value_bytes"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.credentials.max_bytes_ceiling != methods[secrets.get].limits.max_value_bytes",
        )
    if "secrets.put" in methods_by_name:
        _require(
            creds["max_bytes_ceiling"] == methods_by_name["secrets.put"]["limits"].get("max_value_bytes"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.credentials.max_bytes_ceiling != methods[secrets.put].limits.max_value_bytes",
        )
        _require(
            creds["min_max_bytes"] == methods_by_name["secrets.put"]["limits"].get("min_value_bytes"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.credentials.min_max_bytes != methods[secrets.put].limits.min_value_bytes",
        )
    if "media.resolve" in methods_by_name:
        item_url = manifest.get("item_url")
        _require(isinstance(item_url, dict) and _is_int(item_url.get("max_bytes")) and item_url["max_bytes"] > 0,
                 "INVALID_MANIFEST", "manifest.item_url.max_bytes must be positive int")
        schemes = _check_string_list(item_url.get("schemes"), "INVALID_MANIFEST", "manifest.item_url.schemes")
        _require(len(schemes) > 0, "INVALID_MANIFEST", "manifest.item_url.schemes must be non-empty")
        _require(
            isinstance(item_url.get("forbid_controls"), bool) and isinstance(item_url.get("forbid_userinfo"), bool),
            "INVALID_MANIFEST",
            "manifest.item_url forbid_controls and forbid_userinfo must be booleans",
        )
        _require(
            item_url["max_bytes"] == methods_by_name["media.resolve"]["limits"].get("max_item_url_bytes"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.item_url.max_bytes != methods[media.resolve].limits.max_item_url_bytes",
        )
    if "track.feedback" in methods_by_name:
        fb = manifest.get("feedback")
        _require(isinstance(fb, dict) and _is_int(fb.get("min_values")) and fb["min_values"] >= 1,
                 "INVALID_MANIFEST", "manifest.feedback.min_values must be positive int")
        fb_vals = _check_string_list(fb.get("allowed_values"), "INVALID_MANIFEST", "manifest.feedback.allowed_values")
        _require(len(fb_vals) > 0, "INVALID_MANIFEST", "manifest.feedback.allowed_values must be non-empty")
        _require(
            fb_vals == methods_by_name["track.feedback"]["limits"].get("allowed_values"),
            "LIMIT_CEILING_MISMATCH",
            "manifest.feedback.allowed_values != methods[track.feedback].limits.allowed_values",
        )
    dests = manifest.get("destinations")
    _require(
        isinstance(dests, dict)
        and _is_int(dests.get("min_entries")) and _is_int(dests.get("max_entries"))
        and 1 <= dests["min_entries"] <= dests["max_entries"]
        and _is_int(dests.get("max_label_chars")) and dests["max_label_chars"] > 0,
        "INVALID_MANIFEST",
        "manifest.destinations bounds invalid",
    )
    for dkey in ("roles", "pagination_modes"):
        dlist = _check_string_list(dests.get(dkey), "INVALID_MANIFEST", f"manifest.destinations.{dkey}")
        _require(len(dlist) > 0, "INVALID_MANIFEST", f"manifest.destinations.{dkey} must be non-empty")
    acts = manifest.get("actions")
    _require(
        isinstance(acts, dict)
        and all(_is_int(acts.get(k)) and acts[k] > 0 for k in ("max_entries", "max_label_chars", "max_form_fields", "max_form_label_bytes", "max_form_value_bytes")),
        "INVALID_MANIFEST",
        "manifest.actions bounds invalid",
    )
    for akey in ("placements", "inputs", "roles", "catalogue_outcomes"):
        alist = _check_string_list(acts.get(akey), "INVALID_MANIFEST", f"manifest.actions.{akey}")
        _require(len(alist) > 0, "INVALID_MANIFEST", f"manifest.actions.{akey} must be non-empty")

    features = data["features"]
    _require(isinstance(features, dict) and "presentation" in features,
             "INVALID_FEATURES", "features must define presentation")
    pres = features["presentation"]
    _require(isinstance(pres, dict) and pres.get("current_version") == 1 and pres.get("supported_versions") == [1],
             "INVALID_FEATURES", "features.presentation must support version 1")

    return data


def validate_registry_file(path: Path = REGISTRY_PATH) -> dict[str, Any]:
    """Read, UTF-8/JSON-parse, canonical-format-check, and validate registry.json."""
    try:
        raw = path.read_bytes()
    except OSError as exc:
        raise RegistryValidationError("READ_FAILED", f"cannot read {path}: {exc}") from exc
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise RegistryValidationError("INVALID_UTF8", f"registry is not valid UTF-8: {exc}") from exc
    try:
        data = json.loads(text, parse_constant=_reject_json_constant)
    except json.JSONDecodeError as exc:
        raise RegistryValidationError("INVALID_JSON", f"registry is not valid JSON: {exc}") from exc
    validate_registry(data)
    canonical = json.dumps(data, sort_keys=True, indent=2, ensure_ascii=False) + "\n"
    _require(text == canonical, "NON_CANONICAL_JSON",
             "registry.json is not in canonical sorted-key 2-space UTF-8 JSON format")
    return data


def load_registry(path: Path = REGISTRY_PATH) -> dict[str, Any]:
    """Load and validate the canonical protocol registry."""
    return validate_registry_file(path)


def compute_bundle_manifest(bundle_dir: Path = BUNDLE_DIR) -> tuple[dict[str, str], str, str]:
    """Compute sorted per-file SHA-256 digests and combined bundle digest over non-cache bundle files."""
    files: dict[str, str] = {}
    root = bundle_dir.resolve()
    for path in sorted(root.rglob("*")):
        rel_parts = path.relative_to(root).parts
        if any(part in IGNORED_BUNDLE_NAMES for part in rel_parts):
            continue
        if path.is_dir() or path.suffix in IGNORED_BUNDLE_SUFFIXES:
            continue
        if not path.is_file():
            continue
        rel = path.relative_to(root).as_posix()
        files[rel] = sha256(path.read_bytes()).hexdigest()
    manifest_text = "".join(f"{digest}  {name}\n" for name, digest in sorted(files.items()))
    combined = sha256(manifest_text.encode("utf-8")).hexdigest()
    return files, manifest_text, combined


def bundle_digest(bundle_dir: Path = BUNDLE_DIR) -> str:
    """Return the combined SHA-256 digest of the shareable protocol bundle."""
    _, _, combined = compute_bundle_manifest(bundle_dir)
    return combined


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Validate protocol-2 registry and pin bundle digest.")
    parser.add_argument("--registry", type=Path, default=REGISTRY_PATH, help="Path to registry.json")
    parser.add_argument("--bundle-manifest", action="store_true", help="Print per-file and combined SHA-256 manifest")
    parser.add_argument("--json", action="store_true", help="Emit JSON output for --bundle-manifest")
    parser.add_argument("--verify-digest", metavar="HEX", help="Verify combined bundle SHA-256 matches HEX")
    args = parser.parse_args(argv)

    try:
        reg = validate_registry_file(args.registry)
    except RegistryValidationError as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 1

    bundle_dir = args.registry.resolve().parent
    files, manifest_text, combined = compute_bundle_manifest(bundle_dir)

    if args.verify_digest is not None:
        if args.verify_digest.strip().lower() != combined:
            sys.stderr.write(f"error: bundle digest mismatch: expected {args.verify_digest}, got {combined}\n")
            return 1
        print(f"ok {combined} ({len(files)} files)")
        return 0

    if args.bundle_manifest:
        if args.json:
            print(json.dumps({"bundle_sha256": combined, "files": files}, sort_keys=True, indent=2))
        else:
            sys.stdout.write(manifest_text)
            sys.stdout.write(f"bundle  {combined}\n")
        return 0

    active_caps = sum(1 for c in reg["capabilities"] if c["status"] == "active")
    reserved_caps = sum(1 for c in reg["capabilities"] if c["status"] == "reserved")
    print(
        f"ok: protocol={reg['transport']['protocol_version']} "
        f"methods={len(reg['methods'])} frames={len(reg['frames'])} "
        f"capabilities={active_caps}+{reserved_caps} "
        f"errors={len(reg['errors'])} retired_v1={len(reg['retired_v1_errors'])} "
        f"bundle_sha256={combined}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
