"""Generate byte-deterministic C++26 protocol tables and Markdown docs from registry.json."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys
from typing import Any

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from extension_protocol.schema_check import REGISTRY_PATH, RegistryValidationError, validate_registry_file
else:
    from .schema_check import REGISTRY_PATH, RegistryValidationError, validate_registry_file

DOC_BEGIN_MARKER = "<!-- BEGIN GENERATED: extension-protocol-reference -->"
DOC_END_MARKER = "<!-- END GENERATED: extension-protocol-reference -->"

DIRECTION_CPP = {
    "host_to_extension": "Direction::HostToExtension",
    "extension_to_host": "Direction::ExtensionToHost",
    "bidirectional": "Direction::Bidirectional",
}

DIRECTION_DOC = {
    "host_to_extension": "H -> E",
    "extension_to_host": "E -> H",
    "bidirectional": "Bi",
}

CAP_STATUS_CPP = {
    "active": "CapabilityStatus::Active",
    "reserved": "CapabilityStatus::Reserved",
}

CONN_REQ_CPP = {
    "never": "ConnectionsRequirement::Never",
    "always": "ConnectionsRequirement::Always",
    "account_credential_declared": "ConnectionsRequirement::AccountCredentialDeclared",
}

SCOPE_POLICY_CPP = {
    "none": "ScopePolicy::None",
    "required": "ScopePolicy::Required",
    "when_connections_granted": "ScopePolicy::WhenConnectionsGranted",
    "conditional_menu_or_catalogue": "ScopePolicy::ConditionalMenuOrCatalogue",
    "per_credential_declaration": "ScopePolicy::PerCredentialDeclaration",
    "account_only": "ScopePolicy::AccountOnly",
}

READINESS_POLICY_CPP = {
    "hello_only": "ReadinessPolicy::HelloOnly",
    "connection_bound": "ReadinessPolicy::ConnectionBound",
    "capability_ready": "ReadinessPolicy::CapabilityReady",
    "per_credential_scope": "ReadinessPolicy::PerCredentialScope",
    "conditional_placement": "ReadinessPolicy::ConditionalPlacement",
}

DEADLINE_MODEL_CPP = {
    "fixed": "DeadlineModel::Fixed",
    "shared_job": "DeadlineModel::SharedJob",
    "reverse_cap": "DeadlineModel::ReverseCap",
    "reverse_cap_with_core_read": "DeadlineModel::ReverseCapWithCoreRead",
    "reverse_cap_with_flow": "DeadlineModel::ReverseCapWithFlow",
}

LINE_LIMIT_CPP = {
    "default": "ReplyLineLimit::Default",
    "bulk": "ReplyLineLimit::Bulk",
}

UNKNOWN_PARAM_CPP = {
    "ignore": "UnknownParamPolicy::Ignore",
    "reject": "UnknownParamPolicy::Reject",
}

ERROR_GROUP_CPP = {
    "common": "ErrorGroup::Common",
    "scoped": "ErrorGroup::Scoped",
    "service": "ErrorGroup::Service",
    "store": "ErrorGroup::Store",
    "domain": "ErrorGroup::Domain",
}

WIRE_TYPE_CPP = {
    "hello": "FrameWireType::Hello",
    "cancel": "FrameWireType::Cancel",
    "notify": "FrameWireType::Notify",
    "event": "FrameWireType::Event",
    "ack": "FrameWireType::Ack",
    "log": "FrameWireType::Log",
}


def _cpp_str(text: str) -> str:
    escaped = text.replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


def _cpp_bool(flag: bool) -> str:
    return "true" if flag else "false"


def _error_mask(codes: set[str], error_bits: dict[str, int]) -> tuple[int, int]:
    lo = 0
    hi = 0
    for code in sorted(codes):
        bit = error_bits[code]
        if bit < 64:
            lo |= 1 << bit
        else:
            hi |= 1 << (bit - 64)
    return lo, hi


def _cap_mask(names: list[str], cap_bits: dict[str, int]) -> int:
    mask = 0
    for name in names:
        mask |= 1 << cap_bits[name]
    return mask


def render_cpp(registry: dict[str, Any]) -> str:
    """Render byte-deterministic C++26 ExtensionProtocolTables.inc content."""
    t = registry["transport"]
    m = registry["manifest"]
    f = registry["features"]
    error_groups = registry["error_groups"]

    cap_bits = {c["name"]: idx for idx, c in enumerate(registry["capabilities"])}
    error_bits = {e["code"]: idx for idx, e in enumerate(registry["errors"])}

    lines: list[str] = [
        "// Generated from tools/extension_protocol/registry.json. Do not edit directly.",
        "",
        "inline constexpr TransportLimits kTransport{",
        f"    .protocolVersion = {t['protocol_version']}U,",
        f"    .manifestVersion = {t['manifest_version']}U,",
        f"    .defaultLineBytes = {t['default_line_bytes']}UZ,",
        f"    .bulkLineBytes = {t['bulk_line_bytes']}UZ,",
        f"    .maxInflightPerDirection = {t['max_inflight_per_direction']}U,",
        f"    .maxSafeId = {t['max_safe_id']}ULL,",
        f"    .helloDeadlineMs = {t['hello_deadline_ms']}U,",
        f"    .cancelReplyDeadlineMs = {t['cancel_reply_deadline_ms']}U,",
        f"    .reverseRpcMaxDeadlineMs = {t['reverse_rpc_max_deadline_ms']}U,",
        f"    .cursorMaxBytes = {t['cursor_max_bytes']}UZ,",
        f"    .eofShutdownGraceMs = {t['eof_shutdown_grace_ms']}U,",
        f"    .maxJsonDepth = {t['max_json_depth']}U,",
        f"    .tombstoneMaxEntries = {t['tombstone_max_entries']}U,",
        f"    .tombstoneTtlMs = {t['tombstone_ttl_ms']}U,",
        "};",
        "",
        "inline constexpr ManifestLimits kManifestLimits{",
        f"    .manifestVersion = {m['manifest_version']}U,",
        f"    .maxFileBytes = {m['max_file_bytes']}UZ,",
        f"    .maxNameChars = {m['max_name_chars']}U,",
        f"    .maxVersionChars = {m['max_version_chars']}U,",
        f"    .maxPublisherChars = {m['max_publisher_chars']}U,",
        f"    .maxArgs = {m['max_args']}U,",
        f"    .maxArgChars = {m['max_arg_chars']}U,",
        f"    .maxCapabilities = {m['max_capabilities']}U,",
        f"    .maxServices = {m['max_services']}U,",
        f"    .maxServiceTokenBytes = {m['max_service_token_bytes']}UZ,",
        f"    .maxItemTokenBytes = {m['max_item_token_bytes']}UZ,",
        f"    .credentialsMinEntries = {m['credentials']['min_entries']}U,",
        f"    .credentialsMaxEntries = {m['credentials']['max_entries']}U,",
        f"    .credentialMaxLabelChars = {m['credentials']['max_label_chars']}U,",
        f"    .credentialMaxPurposeChars = {m['credentials']['max_purpose_chars']}U,",
        f"    .credentialMinBytes = {m['credentials']['min_max_bytes']}UZ,",
        f"    .credentialMaxBytesCeiling = {m['credentials']['max_bytes_ceiling']}UZ,",
        f"    .appConfigMaxEntries = {m['application_config']['max_entries']}U,",
        f"    .appConfigMaxValueBytes = {m['application_config']['max_value_bytes']}UZ,",
        f"    .destinationsMinEntries = {m['destinations']['min_entries']}U,",
        f"    .destinationsMaxEntries = {m['destinations']['max_entries']}U,",
        f"    .destinationMaxLabelChars = {m['destinations']['max_label_chars']}U,",
        f"    .actionsMaxEntries = {m['actions']['max_entries']}U,",
        f"    .actionMaxLabelChars = {m['actions']['max_label_chars']}U,",
        f"    .actionMaxFormFields = {m['actions']['max_form_fields']}U,",
        f"    .actionMaxFormLabelBytes = {m['actions']['max_form_label_bytes']}UZ,",
        f"    .actionMaxFormValueBytes = {m['actions']['max_form_value_bytes']}UZ,",
        f"    .cataloguePageMaxItems = {m['limits']['catalogue.page']['max_items_ceiling']}U,",
        f"    .catalogueSearchMaxItems = {m['limits']['catalogue.search']['max_items_ceiling']}U,",
        f"    .catalogueDetailMaxItems = {m['limits']['catalogue.detail']['max_items_ceiling']}U,",
        f"    .catalogueDetailDefaultItems = {m['limits']['catalogue.detail']['default_items']}U,",
        f"    .catalogueHydrateMaxRefs = {m['limits']['catalogue.hydrate']['max_refs_ceiling']}U,",
        f"    .catalogueHydrateMaxRefsBytes = {m['limits']['catalogue.hydrate']['max_refs_bytes_ceiling']}UZ,",
        f"    .itemUrlMaxBytes = {m['item_url']['max_bytes']}UZ,",
        f"    .presentationFeatureVersion = {f['presentation']['current_version']}U,",
        "};",
        "",
        "inline constexpr CapabilityEntry kCapabilities[]{",
    ]

    for idx, cap in enumerate(registry["capabilities"]):
        prereq_mask = _cap_mask(cap["requires_capabilities"], cap_bits)
        req_creds = "credentials" in cap["manifest_requirements"]
        req_fb = "feedback.values" in cap["manifest_requirements"]
        lines.append(
            f"    {{{_cpp_str(cap['name'])}, {CAP_STATUS_CPP[cap['status']]}, "
            f"{_cpp_bool(cap['optional_only'])}, {CONN_REQ_CPP[cap['requires_connections_when']]}, "
            f"0x{prereq_mask:08x}U, {idx}U, {len(cap['mandatory_methods'])}U, "
            f"{len(cap['optional_methods'])}U, {_cpp_bool(req_creds)}, {_cpp_bool(req_fb)}}},"
        )
    lines.append("};")
    lines.append("")
    lines.append("inline constexpr ErrorEntry kErrors[]{")
    for idx, err in enumerate(registry["errors"]):
        detail = err["detail_schema"]
        fields = detail.get("fields", {}) if isinstance(detail, dict) else {}
        has_detail = detail is not None
        has_retry = "retry_after_ms" in fields
        has_cred_rev = "credential" in fields and "revision" in fields
        lines.append(
            f"    {{{_cpp_str(err['code'])}, {ERROR_GROUP_CPP[err['group']]}, {idx}U, "
            f"{_cpp_bool(has_detail)}, {_cpp_bool(has_retry)}, {_cpp_bool(has_cred_rev)}}},"
        )
    lines.append("};")
    lines.append("")
    lines.append("inline constexpr MethodEntry kMethods[]{")
    for method in registry["methods"]:
        allowed_codes = {c for g in method["error_groups"] for c in error_groups[g]}
        allowed_codes.update(method["extra_errors"])
        scoped_codes = {c for g in method["scoped_error_groups"] for c in error_groups[g]}
        per_ref_codes = set(method["per_ref_errors"])

        allo_lo, allo_hi = _error_mask(allowed_codes, error_bits)
        scop_lo, scop_hi = _error_mask(scoped_codes, error_bits)
        pref_lo, pref_hi = _error_mask(per_ref_codes, error_bits)
        extra_cap_mask = _cap_mask(method["extra_capabilities"], cap_bits)

        lines.append(
            f"    {{{_cpp_str(method['name'])}, {DIRECTION_CPP[method['direction']]}, "
            f"{_cpp_str(method['capability'])}, 0x{extra_cap_mask:08x}U, "
            f"{_cpp_bool(method['optional_in_capability'])}, "
            f"{SCOPE_POLICY_CPP[method['scope_policy']]}, "
            f"{READINESS_POLICY_CPP[method['readiness_policy']]}, "
            f"{method['deadline_ms']}U, {DEADLINE_MODEL_CPP[method['deadline_model']]}, "
            f"{LINE_LIMIT_CPP[method['reply_line_limit']]}, "
            f"{UNKNOWN_PARAM_CPP[method['unknown_param_policy']]}, "
            f"ErrorMask{{0x{allo_lo:016x}ULL, 0x{allo_hi:016x}ULL}}, "
            f"ErrorMask{{0x{scop_lo:016x}ULL, 0x{scop_hi:016x}ULL}}, "
            f"ErrorMask{{0x{pref_lo:016x}ULL, 0x{pref_hi:016x}ULL}}}},"
        )
    lines.append("};")
    lines.append("")
    lines.append("inline constexpr FrameEntry kFrames[]{")
    for frame in registry["frames"]:
        lines.append(
            f"    {{{_cpp_str(frame['name'])}, {WIRE_TYPE_CPP[frame['wire_type']]}, "
            f"{_cpp_str(frame['wire_name'])}, {DIRECTION_CPP[frame['direction']]}, "
            f"{_cpp_str(frame['capability'])}, {SCOPE_POLICY_CPP[frame['scope_policy']]}, "
            f"{frame['deadline_ms']}U, {LINE_LIMIT_CPP[frame['reply_line_limit']]}}},"
        )
    lines.append("};")
    lines.append("")
    return "\n".join(lines)


def _md_escape(text: str) -> str:
    return text.replace("|", "\\|").replace("\n", " ")


def _format_kv_map(mapping: dict[str, Any]) -> str:
    if not mapping:
        return "-"
    parts: list[str] = []
    for key in sorted(mapping.keys()):
        val = mapping[key]
        if isinstance(val, list):
            formatted = "[" + ", ".join(str(x) for x in val) + "]"
        elif isinstance(val, dict):
            inner = ", ".join(f"{ik}={_format_kv_value(iv)}" for ik, iv in sorted(val.items()))
            formatted = "{" + inner + "}"
        elif isinstance(val, bool):
            formatted = str(val).lower()
        else:
            formatted = str(val)
        parts.append(f"`{key}={_md_escape(formatted)}`")
    return ", ".join(parts)


def _format_kv_value(val: Any) -> str:
    if isinstance(val, list):
        return "[" + ",".join(str(x) for x in val) + "]"
    if isinstance(val, bool):
        return str(val).lower()
    return str(val)


def render_doc(registry: dict[str, Any]) -> str:
    """Render deterministic Markdown reference wrapped in generated-section markers."""
    t = registry["transport"]
    m = registry["manifest"]
    feats = registry["features"]

    out: list[str] = [
        DOC_BEGIN_MARKER,
        "## Protocol 2 Reference (Generated from Registry)",
        "",
        "### Transport and Framing Bounds",
        "",
        "| Constant | Value |",
        "| --- | --- |",
    ]
    for key in sorted(t.keys()):
        out.append(f"| `{key}` | `{t[key]}` |")

    out.extend([
        "",
        "### Capabilities",
        "",
        "| Capability | Status | Optional only | Requires | Connections rule | Manifest requirements | Mandatory methods | Optional methods |",
        "| --- | --- | --- | --- | --- | --- | --- | --- |",
    ])
    for cap in registry["capabilities"]:
        reqs = ", ".join(f"`{r}`" for r in cap["requires_capabilities"]) or "-"
        mreqs = ", ".join(f"`{r}`" for r in cap["manifest_requirements"]) or "-"
        mand = ", ".join(f"`{r}`" for r in cap["mandatory_methods"]) or "-"
        opt = ", ".join(f"`{r}`" for r in cap["optional_methods"]) or "-"
        out.append(
            f"| `{cap['name']}` | `{cap['status']}` | `{str(cap['optional_only']).lower()}` "
            f"| {reqs} | `{cap['requires_connections_when']}` | {mreqs} | {mand} | {opt} |"
        )

    out.extend([
        "",
        "### RPC Methods",
        "",
        "| Method | Direction | Capability | Scope & readiness | Deadline (ms) | Line limit | Unknown params | Limits | Error groups and extras | Paging |",
        "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |",
    ])
    for method in registry["methods"]:
        groups = [f"`{g}`" for g in method["error_groups"]]
        if method["scoped_error_groups"]:
            groups.extend(f"`+{g}`" for g in method["scoped_error_groups"])
        extras = [f"`{e}`" for e in method["extra_errors"]]
        err_text = ", ".join(groups + extras)
        if method["per_ref_errors"]:
            err_text += " (per-ref: " + ", ".join(f"`{e}`" for e in method["per_ref_errors"]) + ")"
        cap_text = f"`{method['capability']}`"
        if method["optional_in_capability"]:
            cap_text += " (optional)"
        if method["extra_capabilities"]:
            cap_text += " (+" + ", ".join(f"`{c}`" for c in method["extra_capabilities"]) + ")"
        limits_text = _format_kv_map(method["limits"])
        paging_text = _format_kv_map(method["paging"])
        out.append(
            f"| `{method['name']}` | {DIRECTION_DOC[method['direction']]} | {cap_text} "
            f"| `{method['scope_policy']}` / `{method['readiness_policy']}` | `{method['deadline_ms']}` (`{method['deadline_model']}`) "
            f"| `{method['reply_line_limit']}` | `{method['unknown_param_policy']}` "
            f"| {limits_text} | {err_text} | {paging_text} |"
        )

    out.extend([
        "",
        "### Non-RPC Frames",
        "",
        "| Frame | Direction | Capability | Scope | Deadline (ms) | Line limit | Payload schema | Summary |",
        "| --- | --- | --- | --- | --- | --- | --- | --- |",
    ])
    for frame in registry["frames"]:
        deadline = str(frame["deadline_ms"]) if frame["deadline_ms"] > 0 else "-"
        payload_text = _format_kv_map(frame.get("payload_schema", {}))
        out.append(
            f"| `{frame['name']}` | {DIRECTION_DOC[frame['direction']]} | `{frame['capability']}` "
            f"| `{frame['scope_policy']}` | `{deadline}` | `{frame['reply_line_limit']}` "
            f"| {payload_text} | {_md_escape(frame['summary'])} |"
        )

    out.extend([
        "",
        "Shutdown contract: closing helper stdin (`EOF`) initiates clean exit within "
        f"`{t['eof_shutdown_grace_ms']}` ms before kill/reap.",
        "",
        "### Canonical Error Taxonomy",
        "",
        "| Code | Group | Detail | Host behavior |",
        "| --- | --- | --- | --- |",
    ])
    for err in registry["errors"]:
        detail = err["detail_schema"]
        if detail is None:
            detail_str = "-"
        else:
            field_parts = []
            for fname, fspec in sorted(detail.get("fields", {}).items()):
                part = f"`{fname}` ({fspec['type']}"
                if "min" in fspec and "max" in fspec:
                    part += f" {fspec['min']}..{fspec['max']}"
                if "required" in fspec:
                    part += ", required" if fspec["required"] else ", optional"
                part += ")"
                field_parts.append(part)
            extra_flags = {k: v for k, v in detail.items() if k != "fields"}
            if extra_flags:
                field_parts.append(_format_kv_map(extra_flags))
            detail_str = ", ".join(field_parts)
        out.append(
            f"| `{err['code']}` | `{err['group']}` | {detail_str} | {_md_escape(err['host_behavior'])} |"
        )

    out.extend([
        "",
        "### Retired v1 Errors",
        "",
        "| Retired v1 code | Canonical v2 replacements | Disposition |",
        "| --- | --- | --- |",
    ])
    for ret in registry["retired_v1_errors"]:
        reps = ", ".join(f"`{r}`" for r in ret["replacements"])
        out.append(f"| `{ret['code']}` | {reps} | {_md_escape(ret['disposition'])} |")

    creds = m["credentials"]
    app_cfg = m["application_config"]
    mlims = m["limits"]
    out.extend([
        "",
        "### Manifest, Credential, and Feature Bounds",
        "",
        f"- `manifest_version`: `{m['manifest_version']}`; `protocol_versions`: `[{t['protocol_version']}]`; "
        f"max file size `{m['max_file_bytes']}` B; name `<= {m['max_name_chars']}` chars; "
        f"version `<= {m['max_version_chars']}` chars; publisher `<= {m['max_publisher_chars']}` chars; "
        f"args `<= {m['max_args']}` (each `<= {m['max_arg_chars']}` chars); capabilities `<= {m['max_capabilities']}`; "
        f"services `<= {m['max_services']}` (service token `<= {m['max_service_token_bytes']}` B, item token `<= {m['max_item_token_bytes']}` B).",
        f"- `credentials`: `{creds['min_entries']}`..`{creds['max_entries']}` entries; "
        f"scopes `{', '.join(creds['scopes'])}`; kinds `{', '.join(creds['kinds'])}` "
        f"(unmaskable: `{', '.join(creds['unmaskable_kinds'])}`); "
        f"provision `{', '.join(creds['provisions'])}` (`flow` restricted to `{', '.join(creds['flow_allowed_scopes'])}`; "
        f"`service` restricted to `{', '.join(creds['service_allowed_provisions'])}`); "
        f"access `{', '.join(creds['access_modes'])}`; "
        f"plain-text non-URL `label <= {creds['max_label_chars']}` chars, `purpose <= {creds['max_purpose_chars']}` chars, "
        f"`max_bytes` `{creds['min_max_bytes']}`..`{creds['max_bytes_ceiling']}`.",
        f"- `application_config`: up to `{app_cfg['max_entries']}` token keys, values up to `{app_cfg['max_value_bytes']}` UTF-8 B.",
        f"- `feedback.values`: `{m['feedback']['min_values']}`+ subset of `{', '.join(m['feedback']['allowed_values'])}`.",
        f"- `destinations`: `{m['destinations']['min_entries']}`..`{m['destinations']['max_entries']}` entries, "
        f"label `<= {m['destinations']['max_label_chars']}` chars, "
        f"roles `{', '.join(m['destinations']['roles'])}`, pagination `{', '.join(m['destinations']['pagination_modes'])}`.",
        f"- `actions`: up to `{m['actions']['max_entries']}` entries, label `<= {m['actions']['max_label_chars']}` chars, "
        f"form fields `<= {m['actions']['max_form_fields']}` (label `<= {m['actions']['max_form_label_bytes']}` B, "
        f"value `<= {m['actions']['max_form_value_bytes']}` B), placements `{', '.join(m['actions']['placements'])}`, "
        f"inputs `{', '.join(m['actions']['inputs'])}`, roles `{', '.join(m['actions']['roles'])}`, "
        f"outcomes `{', '.join(m['actions']['catalogue_outcomes'])}`.",
        f"- `limits`: "
        + "; ".join(f"`{k}`: {_format_kv_map(v)}" for k, v in sorted(mlims.items()))
        + ".",
        f"- `item_url`: `{', '.join(m['item_url']['schemes'])}` only, up to `{m['item_url']['max_bytes']}` B, no userinfo or controls.",
        f"- `hello.features`: `presentation: {feats['presentation']['current_version']}` "
        f"(supported: `{', '.join(str(v) for v in feats['presentation']['supported_versions'])}`).",
        DOC_END_MARKER,
        "",
    ])
    return "\n".join(out)


def _replace_marker_block(existing: str, generated: str) -> str:
    start = existing.find(DOC_BEGIN_MARKER)
    end = existing.find(DOC_END_MARKER)
    if start < 0 or end < 0 or end < start:
        raise ValueError("document does not contain valid BEGIN/END generated markers")
    if existing.find(DOC_BEGIN_MARKER, start + len(DOC_BEGIN_MARKER)) >= 0:
        raise ValueError("document contains duplicate BEGIN generated markers")
    if existing.find(DOC_END_MARKER, end + len(DOC_END_MARKER)) >= 0:
        raise ValueError("document contains duplicate END generated markers")
    end_after = end + len(DOC_END_MARKER)
    if end_after < len(existing) and existing[end_after] == "\n":
        end_after += 1
    return existing[:start] + generated + existing[end_after:]


def check_doc_content(existing: str, generated: str) -> bool:
    if existing == generated:
        return True
    try:
        updated = _replace_marker_block(existing, generated)
    except ValueError:
        return False
    return existing == updated


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate or drift-check protocol-2 C++ and Markdown artifacts.")
    parser.add_argument("--registry", type=Path, default=REGISTRY_PATH, help="Path to registry.json")
    parser.add_argument("--cpp-out", type=Path, help="Write ExtensionProtocolTables.inc to this path")
    parser.add_argument("--check-cpp", type=Path, help="Check existing C++ .inc matches generated output")
    parser.add_argument("--doc-out", type=Path, help="Write standalone Markdown reference fragment to this path")
    parser.add_argument("--update-doc", type=Path, help="Update marker block inside an existing Markdown file")
    parser.add_argument("--check-doc", type=Path, help="Check standalone or marker-embedded Markdown matches generated output")
    args = parser.parse_args(argv)

    if not any([args.cpp_out, args.check_cpp, args.doc_out, args.update_doc, args.check_doc]):
        parser.error("specify at least one of --cpp-out, --check-cpp, --doc-out, --update-doc, --check-doc")

    try:
        registry = validate_registry_file(args.registry)
    except RegistryValidationError as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 1

    cpp_text = render_cpp(registry)
    doc_text = render_doc(registry)

    if args.cpp_out:
        args.cpp_out.parent.mkdir(parents=True, exist_ok=True)
        args.cpp_out.write_bytes(cpp_text.encode("utf-8"))

    if args.check_cpp:
        try:
            actual = args.check_cpp.read_bytes()
        except OSError as exc:
            sys.stderr.write(f"error: cannot read {args.check_cpp}: {exc}\n")
            return 1
        if actual != cpp_text.encode("utf-8"):
            sys.stderr.write(f"error: C++ table drift detected in {args.check_cpp}\n")
            return 1

    if args.doc_out:
        args.doc_out.parent.mkdir(parents=True, exist_ok=True)
        args.doc_out.write_bytes(doc_text.encode("utf-8"))

    if args.update_doc:
        try:
            existing = args.update_doc.read_text(encoding="utf-8")
            updated = _replace_marker_block(existing, doc_text)
        except (OSError, ValueError) as exc:
            sys.stderr.write(f"error: cannot update {args.update_doc}: {exc}\n")
            return 1
        args.update_doc.write_bytes(updated.encode("utf-8"))

    if args.check_doc:
        try:
            existing = args.check_doc.read_text(encoding="utf-8")
        except OSError as exc:
            sys.stderr.write(f"error: cannot read {args.check_doc}: {exc}\n")
            return 1
        if not check_doc_content(existing, doc_text):
            sys.stderr.write(f"error: Markdown reference drift detected in {args.check_doc}\n")
            return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
