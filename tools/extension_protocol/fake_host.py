"""Live subprocess harness and bidirectional fake host for protocol-2 conformance."""

from __future__ import annotations

import contextlib
from dataclasses import dataclass, field
from hashlib import sha256
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import math
import os
from pathlib import Path
import select
import selectors
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any
from urllib.parse import parse_qs, urlsplit

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from extension_protocol.schema_check import load_registry
    from extension_protocol.wire import WireSession, WireViolation
else:
    from .schema_check import load_registry
    from .wire import WireSession, WireViolation

INHERITED_ENV_EXACT = {
    "DBUS_SESSION_BUS_ADDRESS",
    "DISPLAY",
    "LANG",
    "PATH",
    "WAYLAND_DISPLAY",
}

AUTH_FORM_KINDS = {
    "choose",
    "confirm",
    "device-code",
    "loopback-wait",
    "masked-input",
    "open-url",
    "text-input",
}
TEXT_INPUT_FIELDS = {"email", "identifier", "username"}
MASKED_CREDENTIALS = {"one-time-code", "password", "token"}


@dataclass
class CredentialRecord:
    credential_id: str
    scope: str
    service: str
    provision: str
    value: str | None = None
    revision: str = "rev-1"
    expires_at_ms: int | None = None
    fault: str | None = None


@dataclass
class LoopbackServerHandle:
    server: ThreadingHTTPServer
    thread: threading.Thread
    path: str
    state: str
    redirect_uri: str
    result_event: threading.Event = field(default_factory=threading.Event)
    outcome: str | None = None
    answer: dict[str, Any] = field(default_factory=dict)

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=1.0)


def build_filtered_env(scratch_root: Path, base_env: dict[str, str] | None = None) -> tuple[dict[str, str], dict[str, Path]]:
    """Construct the exact filtered environment of ExtensionProcess::start() under private roots."""
    src = os.environ if base_env is None else base_env
    dirs = {
        "home": scratch_root / "home",
        "xdg_config": scratch_root / "xdg_config",
        "xdg_data": scratch_root / "xdg_data",
        "xdg_state": scratch_root / "xdg_state",
        "xdg_cache": scratch_root / "xdg_cache",
        "xdg_runtime": scratch_root / "xdg_runtime",
        "data": scratch_root / "data",
        "state": scratch_root / "state",
        "cache": scratch_root / "cache",
    }
    for key, path in dirs.items():
        path.mkdir(parents=True, exist_ok=True)
        if key == "xdg_runtime":
            os.chmod(path, 0o700)

    env: dict[str, str] = {}
    for k, v in src.items():
        if k in INHERITED_ENV_EXACT or k.startswith("LC_") or k.startswith("XDG_"):
            env[k] = v
    env["HOME"] = str(dirs["home"])
    env["XDG_CONFIG_HOME"] = str(dirs["xdg_config"])
    env["XDG_DATA_HOME"] = str(dirs["xdg_data"])
    env["XDG_STATE_HOME"] = str(dirs["xdg_state"])
    env["XDG_CACHE_HOME"] = str(dirs["xdg_cache"])
    env["XDG_RUNTIME_DIR"] = str(dirs["xdg_runtime"])
    env["MUZAITEN_EXTENSION_DATA_DIR"] = str(dirs["data"])
    env["MUZAITEN_EXTENSION_STATE_DIR"] = str(dirs["state"])
    env["MUZAITEN_EXTENSION_CACHE_DIR"] = str(dirs["cache"])
    return env, dirs


def _start_loopback_callback(path: str, state: str) -> LoopbackServerHandle:
    holder: dict[str, LoopbackServerHandle] = {}

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
            return

        def do_GET(self) -> None:  # noqa: N802
            handle = holder["handle"]
            parsed = urlsplit(self.path)
            qs = parse_qs(parsed.query, keep_blank_values=True)
            states = qs.get("state", [])
            codes = qs.get("code", [])
            errors = qs.get("error", [])
            denied = not codes and len(errors) == 1 and bool(errors[0])
            succeeded = not errors and len(codes) == 1 and 1 <= len(codes[0].encode("utf-8")) <= 2048
            if parsed.path != handle.path or len(states) != 1 or states[0] != handle.state or (not denied and not succeeded):
                self.send_response(400)
                self.send_header("Content-Length", "0")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            handle.outcome = "denied" if denied else "callback"
            handle.answer = {} if denied else {"code": codes[0]}
            handle.result_event.set()
            self.send_response(204)
            self.send_header("Cache-Control", "no-store")
            self.send_header("Referrer-Policy", "no-referrer")
            self.send_header("Connection", "close")
            self.end_headers()

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.005}, daemon=True)
    handle = LoopbackServerHandle(
        server=server,
        thread=thread,
        path=path,
        state=state,
        redirect_uri=f"http://127.0.0.1:{port}{path}",
    )
    holder["handle"] = handle
    thread.start()
    return handle


def verify_loopback_gateway(url: str) -> dict[str, Any]:
    """Check HTTP/1.1 origin-form and absolute-form Range 206 support on a literal loopback gateway."""
    parsed = urlsplit(url)
    if parsed.scheme != "http" or parsed.hostname not in ("127.0.0.1", "localhost"):
        raise WireViolation("GATEWAY_INVALID_URL", "loopback-gateway must use http://127.0.0.1")
    host = "127.0.0.1"
    port = parsed.port or 80
    origin_target = parsed.path + (f"?{parsed.query}" if parsed.query else "")
    abs_target = f"http://{host}:{port}{origin_target}"
    results: dict[str, int] = {}
    for form_name, target in (("origin", origin_target), ("absolute", abs_target)):
        req = (
            f"GET {target} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Range: bytes=0-15\r\n"
            f"Connection: close\r\n\r\n"
        ).encode("ascii")
        with socket.create_connection((host, port), timeout=2.0) as sock:
            sock.sendall(req)
            resp = b""
            while b"\r\n\r\n" not in resp and len(resp) < 8192:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                resp += chunk
        status_line = resp.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
        parts = status_line.split(" ")
        status = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 0
        if status != 206:
            raise WireViolation("GATEWAY_RANGE_FAILED", f"{form_name}-form request returned HTTP {status}, expected 206")
        results[form_name] = status
    return results


class FakeHost:
    """Bidirectional fake Muzaiten protocol-2 host driving an extension subprocess."""

    def __init__(
        self,
        registry: dict[str, Any],
        manifest: dict[str, Any],
        argv: list[str],
        *,
        granted: list[str],
        scenario: dict[str, Any] | None = None,
        scratch_root: Path | None = None,
        net_sandbox: str = "none",
    ) -> None:
        self.registry = registry
        self.manifest = manifest
        self.argv = list(argv)
        self.granted = list(granted)
        self.scenario = scenario or {}
        self.net_sandbox = net_sandbox

        self._owned_tmpdir: tempfile.TemporaryDirectory[str] | None = None
        if scratch_root is None:
            self._owned_tmpdir = tempfile.TemporaryDirectory(prefix="muzaiten-s2-host-")
            self.scratch_root = Path(self._owned_tmpdir.name)
        else:
            self.scratch_root = Path(scratch_root)
            self.scratch_root.mkdir(parents=True, exist_ok=True)

        self.env, self.dirs = build_filtered_env(self.scratch_root)
        self.session = WireSession(
            registry,
            manifest=manifest,
            granted=self.granted,
            leak_sentinels=self.scenario.get("leak_sentinels"),
        )

        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._proc: subprocess.Popen[bytes] | None = None
        self._stdout_thread: threading.Thread | None = None
        self._stderr_thread: threading.Thread | None = None
        self._reverse_threads: list[threading.Thread] = []
        self._eof = False
        self._write_lock = threading.Lock()
        self._shutting_down = False
        self._wake_r: int | None
        self._wake_w: int | None
        self._wake_r, self._wake_w = os.pipe()
        os.set_blocking(self._wake_r, False)
        os.set_blocking(self._wake_w, False)
        self._write_ctx = threading.local()

        self._next_req_id = 0
        self._next_event_seq = 0
        self._replies: dict[int, dict[str, Any]] = {}
        self._pending_deadlines: dict[int, float] = {}
        self._cancel_deadlines: dict[int, float] = {}
        self._notifications: list[dict[str, Any]] = []
        self._acks: list[int] = []
        self._incoming_requests: list[dict[str, Any]] = []
        self._reverse_outcomes: list[dict[str, Any]] = []
        self.violations: list[WireViolation] = []
        self.stderr_bytes: bytearray = bytearray()

        # Connection state
        self._conn_counter = 0
        self._account_to_conn: dict[str, tuple[str, int]] = {}
        self._conn_to_account: dict[str, str] = {}
        self.active_connection: tuple[str, int] | None = None
        self.active_account: str | None = None
        self.pending_switch_id: str | None = None
        self._pending_switch: tuple[int, str, str, tuple[str, int] | None] | None = None
        self._correlated_switches: dict[str, tuple[str, tuple[str, int]]] = {}
        self.connections_open_gate: threading.Event | None = None
        self.connections_open_inflight = threading.Event()
        self.connections_open_done = threading.Event()

        # Credential store seeded from manifest + scenario, keyed by (cid, scope, owner_id)
        self._creds: dict[tuple[str, str, str], CredentialRecord] = {}
        self._seed_credentials()

        # Auth flow state
        self.active_flow: str | None = None
        self._ticket_counter = 0
        self._tickets: dict[str, dict[str, Any]] = {}
        self._loopbacks: dict[str, LoopbackServerHandle] = {}
        self.auth_interactions: list[dict[str, Any]] = []

        # Library state
        lib_seed = self.scenario.get("library", {})
        self.library_revision: str = str(lib_seed.get("revision", "lib-rev-1"))
        self.library_sources: list[dict[str, Any]] = list(lib_seed.get("sources", []))
        self.library_personal: list[dict[str, Any]] = list(lib_seed.get("personal", []))
        self.library_queue: list[dict[str, Any]] = list(lib_seed.get("queue_occurrences", []))
        self._lib_cursors: dict[str, tuple[str, str, tuple[str, int] | None, int]] = {}
        self._lib_ops: dict[str, tuple[str, dict[str, Any], dict[str, Any]]] = {}

    def _seed_credentials(self) -> None:
        decls = {c["id"]: c for c in self.manifest.get("credentials", [])}
        seeded = self.scenario.get("credentials", {})
        for cid, decl in decls.items():
            info = seeded.get(cid, {})
            scope = decl["scope"]
            if scope != "account":
                owner = "__installation__" if scope == "application" else "__service_grant__"
                self._creds[(cid, scope, owner)] = CredentialRecord(
                    credential_id=cid,
                    scope=scope,
                    service=decl["service"],
                    provision=decl["provision"],
                    value=info.get("value"),
                    revision=str(info.get("revision", "rev-1")),
                    expires_at_ms=info.get("expires_at_ms"),
                    fault=info.get("fault"),
                )
            else:
                per_account = info.get("accounts")
                if isinstance(per_account, dict):
                    for acct_id, acct_info in per_account.items():
                        if isinstance(acct_id, str) and acct_id and isinstance(acct_info, dict):
                            self._creds[(cid, "account", acct_id)] = CredentialRecord(
                                credential_id=cid,
                                scope="account",
                                service=decl["service"],
                                provision=decl["provision"],
                                value=acct_info.get("value"),
                                revision=str(acct_info.get("revision", "rev-1")),
                                expires_at_ms=acct_info.get("expires_at_ms"),
                                fault=acct_info.get("fault"),
                            )
                elif isinstance(info.get("account"), str) and info["account"]:
                    acct_id = info["account"]
                    self._creds[(cid, "account", acct_id)] = CredentialRecord(
                        credential_id=cid,
                        scope="account",
                        service=decl["service"],
                        provision=decl["provision"],
                        value=info.get("value"),
                        revision=str(info.get("revision", "rev-1")),
                        expires_at_ms=info.get("expires_at_ms"),
                        fault=info.get("fault"),
                    )

    def _spawn_command(self) -> list[str]:
        if self.net_sandbox == "none":
            return list(self.argv)
        if self.net_sandbox == "unshare-lo":
            bwrap = shutil.which("bwrap")
            if not bwrap:
                raise RuntimeError("bwrap not available for --net-sandbox=unshare-lo")
            return [
                bwrap,
                "--die-with-parent",
                "--unshare-net",
                "--ro-bind", "/", "/",
                "--bind", str(self.scratch_root), str(self.scratch_root),
                "--dev", "/dev",
                "--proc", "/proc",
                "--tmpfs", "/tmp",
                "--",
                *self.argv,
            ]
        raise ValueError(f"unsupported net_sandbox mode: {self.net_sandbox!r}")

    def start(self, *, application_config: dict[str, str] | None = None, hello_features: dict[str, int] | None = None) -> dict[str, Any]:
        """Spawn the helper subprocess and complete the protocol-2 hello handshake."""
        cmd = self._spawn_command()
        self._proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(self.dirs["data"]),
            env=self.env,
            shell=False,
        )
        if isinstance(self._proc.stdin, io.BufferedWriter):
            self._proc.stdin = self._proc.stdin.detach()
        self._stdout_thread = threading.Thread(target=self._read_stdout_loop, daemon=True)
        self._stderr_thread = threading.Thread(target=self._read_stderr_loop, daemon=True)
        self._stdout_thread.start()
        self._stderr_thread.start()

        deadline = time.monotonic() + (self.registry["transport"]["hello_deadline_ms"] / 1000.0)
        hello = self.session.build_host_hello(
            granted=self.granted,
            features=hello_features,
            application_config=application_config,
        )
        with self._write_deadline(deadline):
            self._send_frame(hello)

        with self._cond:
            while self.session.extension_hello is None and not self.violations and not self._eof:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation("HOST_HELLO_TIMEOUT", "helper did not answer hello within deadline")
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            if self.session.extension_hello is None:
                raise WireViolation("HOST_EOF_BEFORE_HELLO", "helper exited before completing hello")
            return dict(self.session.extension_hello)

    def _raise_if_violated(self) -> None:
        if self.violations:
            raise self.violations[0]

    @contextlib.contextmanager
    def _write_deadline(self, deadline: float | None, *, on_before_write: Any = None):
        prev_dl = getattr(self._write_ctx, "deadline", None)
        prev_cb = getattr(self._write_ctx, "on_before_write", None)
        self._write_ctx.deadline = deadline
        self._write_ctx.on_before_write = on_before_write
        try:
            yield
        finally:
            self._write_ctx.deadline = prev_dl
            self._write_ctx.on_before_write = prev_cb

    def _signal_shutdown(self) -> None:
        self._shutting_down = True
        wake_w = self._wake_w
        if wake_w is not None:
            try:
                os.write(wake_w, b"\x01")
            except (BlockingIOError, OSError):
                pass

    def _close_stdin_stream(self, stdin: Any) -> None:
        if stdin is None or stdin.closed:
            return
        try:
            stdin.close()
        except OSError:
            raw_stream = getattr(stdin, "raw", None)
            if raw_stream is not None and not raw_stream.closed:
                try:
                    raw_stream.close()
                except OSError:
                    pass

    def _wait_writable(self, fd: int, deadline: float) -> bool:
        """Wait until fd is writable, shutdown is signaled, or deadline expires."""
        if self._shutting_down:
            raise BrokenPipeError("helper shutdown in progress")
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise WireViolation("HOST_WRITE_TIMEOUT", "helper stopped reading stdin before write deadline")
        wake_r = self._wake_r
        if hasattr(select, "poll"):
            poller = select.poll()
            try:
                poller.register(fd, select.POLLOUT)
                if wake_r is not None:
                    poller.register(wake_r, select.POLLIN)
            except (OSError, ValueError) as exc:
                raise BrokenPipeError("helper stdin is closed") from exc
            timeout_ms = max(1, int(math.ceil(remaining * 1000.0)))
            try:
                events = poller.poll(timeout_ms)
            except InterruptedError:
                return False
            except (OSError, ValueError) as exc:
                raise BrokenPipeError("helper stdin is closed") from exc
            if self._shutting_down:
                raise BrokenPipeError("helper shutdown in progress")
            w_ready = False
            for ev_fd, mask in events:
                if wake_r is not None and ev_fd == wake_r:
                    raise BrokenPipeError("helper shutdown in progress")
                if ev_fd == fd:
                    if mask & (select.POLLNVAL | select.POLLERR | select.POLLHUP):
                        raise BrokenPipeError("helper stdin is closed")
                    if mask & select.POLLOUT:
                        w_ready = True
            return w_ready

        with selectors.DefaultSelector() as sel:
            try:
                sel.register(fd, selectors.EVENT_WRITE, data="stdin")
                if wake_r is not None:
                    sel.register(wake_r, selectors.EVENT_READ, data="wake")
            except (OSError, ValueError) as exc:
                raise BrokenPipeError("helper stdin is closed") from exc
            try:
                ready = sel.select(timeout=remaining)
            except InterruptedError:
                return False
            except (OSError, ValueError) as exc:
                raise BrokenPipeError("helper stdin is closed") from exc
            if self._shutting_down:
                raise BrokenPipeError("helper shutdown in progress")
            w_ready = False
            for key, _ in ready:
                if key.data == "wake":
                    raise BrokenPipeError("helper shutdown in progress")
                if key.data == "stdin":
                    w_ready = True
            return w_ready

    def _write_all_bounded(self, stdin: Any, raw: bytes, deadline: float) -> None:
        """Write raw bytes without blocking past deadline or shutdown."""
        try:
            fd = stdin.fileno()
        except (AttributeError, OSError, ValueError, io.UnsupportedOperation):
            stdin.write(raw)
            stdin.flush()
            return
        try:
            os.set_blocking(fd, False)
        except OSError:
            stdin.write(raw)
            stdin.flush()
            return

        total = len(raw)
        offset = 0
        while offset < total:
            if not self._wait_writable(fd, deadline):
                continue
            try:
                written = stdin.write(raw[offset:])
            except BlockingIOError as exc:
                written = exc.characters_written or 0
            if written is None or written == 0:
                continue
            offset += written

        if isinstance(stdin, io.BufferedIOBase):
            while True:
                if self._shutting_down:
                    raise BrokenPipeError("helper shutdown in progress")
                try:
                    stdin.flush()
                    break
                except BlockingIOError:
                    self._wait_writable(fd, deadline)
        else:
            try:
                stdin.flush()
            except BlockingIOError:
                pass

    def _send_frame(self, msg: dict[str, Any]) -> None:
        deadline = getattr(self._write_ctx, "deadline", None)
        on_before_write = getattr(self._write_ctx, "on_before_write", None)
        with self._write_lock:
            if self._shutting_down:
                raise BrokenPipeError("helper shutdown in progress")
            if self._proc is None or self._proc.stdin is None or self._proc.stdin.closed:
                raise BrokenPipeError("helper stdin is closed")
            write_deadline = (
                time.monotonic() + (self.registry["transport"]["cancel_reply_deadline_ms"] / 1000.0)
                if deadline is None
                else deadline
            )
            undelivered_state = self.session.connection_state() if msg.get("type") == "reply" else None
            self.session.feed_frame("host_to_extension", msg)
            try:
                raw = (json.dumps(msg, separators=(",", ":"), ensure_ascii=False, allow_nan=False) + "\n").encode("utf-8")
                if on_before_write is not None:
                    on_before_write()
                self._write_all_bounded(self._proc.stdin, raw, write_deadline)
            except BaseException:
                if undelivered_state is not None:
                    self.session.restore_connection_state(undelivered_state)
                raise

    def _read_stderr_loop(self) -> None:
        assert self._proc is not None and self._proc.stderr is not None
        max_sentinel = max(
            (len(v.encode("utf-8")) for v in self.session.leak_sentinels.values() if v),
            default=0,
        )
        carry = b""
        try:
            while True:
                chunk = self._proc.stderr.read(4096)
                if not chunk:
                    break
                window = carry + chunk
                if max_sentinel > 0:
                    carry = window[-max_sentinel:]
                with self._cond:
                    if len(self.stderr_bytes) < 65536:
                        self.stderr_bytes.extend(chunk[: 65536 - len(self.stderr_bytes)])
                    try:
                        self.session.scan_sentinels("stderr", window)
                    except WireViolation as exc:
                        self.violations.append(exc)
                        self._cond.notify_all()
        except Exception as exc:  # noqa: BLE001
            with self._cond:
                self.violations.append(
                    WireViolation("HOST_READER_FAILURE", f"stderr reader failed: {type(exc).__name__}")
                )
                self._cond.notify_all()

    def _read_stdout_loop(self) -> None:
        assert self._proc is not None and self._proc.stdout is not None
        max_read = self.registry["transport"]["bulk_line_bytes"] + 64
        try:
            while True:
                raw = self._proc.stdout.readline(max_read)
                if not raw:
                    break
                try:
                    msg = self.session.feed_raw_line("extension_to_host", raw)
                except WireViolation as exc:
                    with self._cond:
                        self.violations.append(exc)
                        self._cond.notify_all()
                    if exc.code == "WIRE_OVERSIZED_BULK_LINE":
                        break
                    continue

                ftype = msg["type"]
                if ftype == "hello":
                    with self._cond:
                        self._cond.notify_all()
                elif ftype == "reply":
                    now_mono = time.monotonic()
                    with self._cond:
                        rid = msg["id"]
                        if self._pending_switch is not None and self._pending_switch[0] == rid:
                            self._pending_switch = None
                            self.pending_switch_id = None
                        req_dl = self._pending_deadlines.pop(rid, None)
                        can_dl = self._cancel_deadlines.pop(rid, None)
                        if can_dl is not None and now_mono > can_dl:
                            self.violations.append(WireViolation("HOST_CANCEL_TIMEOUT", "helper replied past cancel deadline"))
                        elif req_dl is not None and now_mono > req_dl:
                            self.violations.append(WireViolation("HOST_DEADLINE_EXCEEDED", "helper replied past request deadline"))
                        self._replies[rid] = msg
                        self._cond.notify_all()
                elif ftype == "notify":
                    with self._cond:
                        self._notifications.append(msg)
                        self._cond.notify_all()
                elif ftype == "ack":
                    with self._cond:
                        self._acks.append(msg["seq"])
                        self._cond.notify_all()
                elif ftype == "request":
                    with self._cond:
                        self._incoming_requests.append(msg)
                        self._cond.notify_all()
                    worker = threading.Thread(target=self._handle_reverse_rpc, args=(msg,), daemon=True)
                    with self._cond:
                        self._reverse_threads.append(worker)
                    worker.start()
                elif ftype == "cancel":
                    with self._cond:
                        self._cond.notify_all()
        except Exception as exc:  # noqa: BLE001
            with self._cond:
                self.violations.append(
                    WireViolation("HOST_READER_FAILURE", f"stdout reader failed: {type(exc).__name__}")
                )
                self._cond.notify_all()
        finally:
            with self._cond:
                self._eof = True
                self._cond.notify_all()

    def _handle_reverse_rpc(self, req: dict[str, Any]) -> None:
        wire_id = req["id"]
        method = req["method"]
        params = req["params"]
        method_row = self.session.methods_by_name.get(method)
        max_ms = method_row["deadline_ms"] if method_row is not None else self.registry["transport"]["reverse_rpc_max_deadline_ms"]
        capped_ms = min(int(req["deadline_ms"]), int(max_ms))
        rev_deadline = time.monotonic() + (capped_ms / 1000.0)
        post_reply_scope: tuple[str, int] | None = None
        try:
            if method == "connections.open":
                reply_body, post_reply_scope = self._serve_connections_open(params, deadline=rev_deadline)
            elif method == "secrets.get":
                reply_body = self._serve_secrets_get(params)
            elif method == "secrets.put":
                reply_body = self._serve_secrets_put(params)
            elif method == "secrets.delete":
                reply_body = self._serve_secrets_delete(params)
            elif method == "auth.interaction":
                reply_body = self._serve_auth_interaction(params)
            elif method == "library.read":
                reply_body = self._serve_library_read(params)
            elif method == "library.command":
                reply_body = self._serve_library_command(params)
            else:
                reply_body = {"error": {"code": "unsupported"}}
        except (BrokenPipeError, OSError):
            return
        except WireViolation as exc:
            with self._cond:
                self.violations.append(exc)
                self._cond.notify_all()
            return
        except Exception as exc:  # noqa: BLE001
            with self._cond:
                self.violations.append(
                    WireViolation("HOST_REVERSE_RPC_ERROR", f"reverse RPC handler failed: {type(exc).__name__}")
                )
                self._cond.notify_all()
            return
        if time.monotonic() > rev_deadline:
            reply_body = {"error": {"code": "timeout"}}
            post_reply_scope = None
        outcome: dict[str, Any] | None = None
        prev_conn: tuple[str, int] | None = None
        prev_acct: str | None = None
        committed = False

        def commit_before_write() -> None:
            nonlocal outcome, prev_conn, prev_acct, committed
            with self._cond:
                outcome = {
                    "id": wire_id,
                    "method": method,
                    "params": dict(params),
                    "reply": dict(reply_body),
                    "pre_connection": self.active_connection is None,
                }
                self._reverse_outcomes.append(outcome)
                if post_reply_scope is not None:
                    prev_conn = self.active_connection
                    prev_acct = self.active_account
                    self.active_connection = post_reply_scope
                    self.active_account = self._conn_to_account.get(post_reply_scope[0])
                committed = True

        try:
            with self._write_deadline(None, on_before_write=commit_before_write):
                self._send_frame({"v": self.registry["transport"]["protocol_version"], "type": "reply", "id": wire_id, **reply_body})
            if not committed:
                commit_before_write()
            with self._cond:
                if post_reply_scope is not None:
                    self.connections_open_done.set()
                self._cond.notify_all()
        except (BrokenPipeError, OSError, ValueError, WireViolation) as exc:
            if committed:
                with self._cond:
                    if outcome is not None and outcome in self._reverse_outcomes:
                        self._reverse_outcomes.remove(outcome)
                    if post_reply_scope is not None and self.active_connection == post_reply_scope:
                        self.active_connection = prev_conn
                        self.active_account = prev_acct
                    self._cond.notify_all()
            if isinstance(exc, WireViolation):
                with self._cond:
                    self.violations.append(exc)
                    self._cond.notify_all()

    def _serve_connections_open(self, params: dict[str, Any], *, deadline: float | None = None) -> tuple[dict[str, Any], tuple[str, int] | None]:
        account = params.get("account")
        name = params.get("name", "")
        switch_id = params.get("switch_id")
        if not isinstance(account, str) or not account or len(account.encode("utf-8")) > 512:
            return {"error": {"code": "invalid_connection"}}, None
        if not isinstance(name, str) or len(name) > 80:
            return {"error": {"code": "invalid_connection"}}, None
        if switch_id is not None and (not isinstance(switch_id, str) or not switch_id or len(switch_id.encode("utf-8")) > 128):
            return {"error": {"code": "invalid_connection"}}, None

        with self._cond:
            psw = self._pending_switch
        if psw is not None:
            _, exp_sw_id, exp_account, _ = psw
            if switch_id != exp_sw_id or account != exp_account:
                return {"error": {"code": "invalid_connection"}}, None
        elif switch_id is not None:
            return {"error": {"code": "invalid_connection"}}, None

        # Optional deterministic pause while connections.open is in flight
        self.connections_open_inflight.set()
        gate = self.connections_open_gate
        if gate is not None:
            wait_budget = 4.0 if deadline is None else max(0.0, deadline - time.monotonic())
            if not gate.wait(timeout=wait_budget):
                return {"error": {"code": "timeout"}}, None
        if deadline is not None and time.monotonic() > deadline:
            return {"error": {"code": "timeout"}}, None

        old_scope: tuple[str, int] | None = None
        with self._cond:
            prev = self._account_to_conn.get(account)
            if prev is not None:
                cid, gen = prev[0], prev[1] + 1
            else:
                self._conn_counter += 1
                cid = f"conn-{self._conn_counter:04d}"
                gen = 1
            new_scope = (cid, gen)
            if self.active_connection is not None and self.active_connection != new_scope:
                old_scope = self.active_connection
            self._account_to_conn[account] = new_scope
            self._conn_to_account[cid] = account
            if switch_id is not None:
                self._correlated_switches[switch_id] = (account, new_scope)

        if old_scope is not None:
            self._send_frame({
                "v": self.registry["transport"]["protocol_version"],
                "type": "notify",
                "name": "connection.retired",
                "data": {"connection": old_scope[0], "generation": old_scope[1]},
            })
        return {"result": {"connection": new_scope[0], "generation": new_scope[1]}}, new_scope

    def _find_cred(
        self,
        cid: str,
        scope_obj: tuple[str, int] | None,
        *,
        create: bool = False,
    ) -> tuple[dict[str, Any] | None, CredentialRecord | None]:
        decl = next((c for c in self.manifest.get("credentials", []) if c["id"] == cid), None)
        if decl is None:
            return None, None
        scope = decl["scope"]
        if scope == "account":
            if scope_obj is None:
                return decl, None
            account = self._conn_to_account.get(scope_obj[0])
            if not account:
                return decl, None
            key = (cid, "account", account)
        else:
            owner = "__installation__" if scope == "application" else "__service_grant__"
            key = (cid, scope, owner)
        rec = self._creds.get(key)
        if rec is None and create:
            rec = CredentialRecord(
                credential_id=cid,
                scope=scope,
                service=decl["service"],
                provision=decl["provision"],
            )
            self._creds[key] = rec
        return decl, rec

    def _serve_secrets_get(self, params: dict[str, Any]) -> dict[str, Any]:
        cid = params.get("credential")
        if not isinstance(cid, str) or not cid:
            return {"error": {"code": "invalid_secret_request"}}
        decl = next((c for c in self.manifest.get("credentials", []) if c["id"] == cid), None)
        if decl is None:
            return {"error": {"code": "invalid_secret_request"}}
        has_scope = "connection" in params or "generation" in params
        if decl["scope"] == "account":
            if "connection" not in params or "generation" not in params:
                return {"error": {"code": "invalid_secret_request"}}
            req_scope = (params["connection"], params["generation"])
            if self.active_connection != req_scope or req_scope[0] not in self._conn_to_account:
                return {"error": {"code": "stale_connection"}}
        else:
            if has_scope:
                return {"error": {"code": "invalid_secret_request"}}
            req_scope = None

        _, rec = self._find_cred(cid, req_scope, create=False)
        if rec is None:
            return {"error": {"code": "secret_missing"}}
        if rec.fault:
            return {"error": {"code": rec.fault}}
        if rec.value is None:
            return {"error": {"code": "secret_missing"}}
        now_ms = int(time.time() * 1000)
        if rec.expires_at_ms is not None and rec.expires_at_ms <= now_ms:
            return {"error": {"code": "credential_expired", "credential": cid, "revision": rec.revision}}
        res: dict[str, Any] = {"value": rec.value, "revision": rec.revision}
        if decl["scope"] == "account" and req_scope is not None:
            res["connection"] = req_scope[0]
            res["generation"] = req_scope[1]
        return {"result": res}

    def _serve_secrets_put(self, params: dict[str, Any]) -> dict[str, Any]:
        cid = params.get("credential")
        val = params.get("value")
        if not isinstance(cid, str) or not isinstance(val, str):
            return {"error": {"code": "invalid_secret_request"}}
        decl = next((c for c in self.manifest.get("credentials", []) if c["id"] == cid), None)
        if decl is None:
            return {"error": {"code": "invalid_secret_request"}}
        if decl["scope"] != "account" or decl["provision"] != "flow":
            return {"error": {"code": "secret_denied"}}
        if not (1 <= len(val.encode("utf-8")) <= decl["max_bytes"]):
            return {"error": {"code": "invalid_secret_request"}}
        if "connection" not in params or "generation" not in params:
            return {"error": {"code": "invalid_secret_request"}}
        req_scope = (params["connection"], params["generation"])
        if self.active_connection != req_scope or req_scope[0] not in self._conn_to_account:
            return {"error": {"code": "stale_connection"}}
        _, rec = self._find_cred(cid, req_scope, create=True)
        if rec is None:
            return {"error": {"code": "stale_connection"}}
        if rec.fault:
            return {"error": {"code": rec.fault}}
        rec.value = val
        rec.expires_at_ms = None
        rev_num = int(rec.revision.split("-")[-1]) + 1 if "-" in rec.revision and rec.revision.split("-")[-1].isdigit() else 2
        rec.revision = f"rev-{rev_num}"
        return {"result": {"connection": req_scope[0], "generation": req_scope[1], "revision": rec.revision}}

    def _serve_secrets_delete(self, params: dict[str, Any]) -> dict[str, Any]:
        cid = params.get("credential")
        if not isinstance(cid, str):
            return {"error": {"code": "invalid_secret_request"}}
        decl = next((c for c in self.manifest.get("credentials", []) if c["id"] == cid), None)
        if decl is None:
            return {"error": {"code": "invalid_secret_request"}}
        if decl["scope"] != "account" or decl["provision"] != "flow":
            return {"error": {"code": "secret_denied"}}
        if "connection" not in params or "generation" not in params:
            return {"error": {"code": "invalid_secret_request"}}
        req_scope = (params["connection"], params["generation"])
        if self.active_connection != req_scope or req_scope[0] not in self._conn_to_account:
            return {"error": {"code": "stale_connection"}}
        _, rec = self._find_cred(cid, req_scope, create=False)
        if rec is None:
            return {"error": {"code": "secret_missing"}}
        if rec.fault:
            return {"error": {"code": rec.fault}}
        if rec.value is None:
            return {"error": {"code": "secret_missing"}}
        rec.value = None
        return {"result": {"connection": req_scope[0], "generation": req_scope[1]}}

    def _serve_auth_interaction(self, params: dict[str, Any]) -> dict[str, Any]:
        if self.active_connection is None or (params.get("connection"), params.get("generation")) != self.active_connection:
            return {"error": {"code": "stale_connection"}}
        flow = params.get("flow")
        if self.active_flow is None or flow != self.active_flow:
            return {"error": {"code": "stale_interaction"}}
        kind = params.get("kind")
        purpose = params.get("purpose")
        if kind not in AUTH_FORM_KINDS or not isinstance(purpose, str) or not purpose or len(purpose.encode("utf-8")) > 512:
            return {"error": {"code": "invalid_interaction"}}
        if self._ticket_counter >= 16:
            return {"error": {"code": "interaction_busy"}}
        if kind == "text-input" and params.get("field") not in TEXT_INPUT_FIELDS:
            return {"error": {"code": "invalid_interaction"}}
        if kind == "masked-input" and params.get("credential") not in MASKED_CREDENTIALS:
            return {"error": {"code": "invalid_interaction"}}

        self._ticket_counter += 1
        ticket = f"tkt-{self._ticket_counter}"
        expires_in_ms = min(int(params.get("expires_in_ms", 60000)), 120000)
        res: dict[str, Any] = {
            "connection": self.active_connection[0],
            "generation": self.active_connection[1],
            "ticket": ticket,
            "expires_in_ms": expires_in_ms,
        }
        if kind == "loopback-wait":
            cb_path = params.get("path", "/callback")
            cb_state = f"state-{self._ticket_counter}"
            handle = _start_loopback_callback(cb_path, cb_state)
            self._loopbacks[ticket] = handle
            res["redirect_uri"] = handle.redirect_uri
            res["state"] = cb_state

        with self._cond:
            self._tickets[ticket] = {"flow": flow, "kind": kind, "params": params, "reply": res}
            self.auth_interactions.append(self._tickets[ticket])
            self._cond.notify_all()
        return {"result": res}

    def _serve_library_read(self, params: dict[str, Any]) -> dict[str, Any]:
        req_scope = (params["connection"], params["generation"]) if "connection" in params else None
        if "connections" in self.granted and req_scope is None:
            return {"error": {"code": "invalid_library_request"}}
        if req_scope is not None and req_scope != self.active_connection:
            return {"error": {"code": "stale_connection"}}
        query = params.get("query")
        if query not in ("sources", "personal", "queue-occurrences"):
            return {"error": {"code": "invalid_library_request"}}
        include_locators = bool(params.get("include_file_locators", False))
        if include_locators and "library.files" not in self.granted:
            return {"error": {"code": "capability_denied"}}
        limit = int(params.get("limit", 50))
        if not (1 <= limit <= 64):
            return {"error": {"code": "invalid_library_request"}}

        start_idx = 0
        cursor = params.get("cursor")
        if cursor is not None:
            meta = self._lib_cursors.pop(cursor, None)
            if meta is None or meta[0] != query or meta[1] != self.library_revision or meta[2] != req_scope:
                return {"error": {"code": "stale_cursor"}}
            start_idx = meta[3]

        if query == "sources":
            rows = []
            for row in self.library_sources:
                copied = dict(row)
                if not include_locators:
                    copied.pop("locator", None)
                rows.append(copied)
        elif query == "personal":
            rows = list(self.library_personal)
        else:
            rows = list(self.library_queue)

        page = rows[start_idx : start_idx + limit]
        next_cursor: str | None = None
        if start_idx + limit < len(rows):
            next_cursor = f"lib-cur-{len(self._lib_cursors) + 1}"
            self._lib_cursors[next_cursor] = (query, self.library_revision, req_scope, start_idx + limit)

        res: dict[str, Any] = {"revision": self.library_revision, "items": page, "next": next_cursor}
        if req_scope is not None:
            res["connection"] = req_scope[0]
            res["generation"] = req_scope[1]
        return {"result": res}

    def _serve_library_command(self, params: dict[str, Any]) -> dict[str, Any]:
        req_scope = (params["connection"], params["generation"]) if "connection" in params else None
        if "connections" in self.granted and req_scope is None:
            return {"error": {"code": "invalid_library_request"}}
        if req_scope is not None and req_scope != self.active_connection:
            return {"error": {"code": "stale_connection"}}
        op_id = params.get("operation_id")
        command = params.get("command")
        exp_rev = params.get("expected_revision")
        args = params.get("args")
        if not isinstance(op_id, str) or not op_id or command not in ("enqueue", "propose-link") or not isinstance(args, dict):
            return {"error": {"code": "invalid_library_request"}}
        if command == "enqueue" and len(args.get("items", [])) > 200:
            return {"error": {"code": "resource_limit"}}

        prev = self._lib_ops.get(op_id)
        if prev is not None:
            if prev[0] != command or prev[1] != args:
                return {"error": {"code": "command_conflict"}}
            replayed = dict(prev[2])
            replayed["replayed"] = True
            return {"result": replayed}

        if exp_rev != self.library_revision:
            return {"error": {"code": "stale_revision"}}

        rev_num = int(self.library_revision.split("-")[-1]) + 1 if self.library_revision.split("-")[-1].isdigit() else 2
        self.library_revision = f"lib-rev-{rev_num}"
        receipt: dict[str, Any] = {
            "operation_id": op_id,
            "revision": self.library_revision,
            "replayed": False,
        }
        if command == "enqueue":
            receipt["occurrences"] = [f"occ-{i + 1}" for i in range(len(args.get("items", [])))]
        if req_scope is not None:
            receipt["connection"] = req_scope[0]
            receipt["generation"] = req_scope[1]
        self._lib_ops[op_id] = (command, args, receipt)
        return {"result": receipt}

    # --- Host -> Extension control methods ---

    def send_request(self, method: str, params: dict[str, Any], *, deadline_ms: int | None = None) -> int:
        row = self.session.methods_by_name.get(method)
        if row is None:
            raise WireViolation("WIRE_UNKNOWN_METHOD", "unknown RPC method")
        row_ms = int(row["deadline_ms"])
        ms = row_ms if deadline_ms is None else int(deadline_ms)
        if ms <= 0 or ms > row_ms:
            raise WireViolation("WIRE_INVALID_DEADLINE", "request deadline_ms exceeds method registry deadline", method=method)
        req_deadline = time.monotonic() + (ms / 1000.0)
        with self._cond:
            self._next_req_id += 1
            wire_id = self._next_req_id
            self._pending_deadlines[wire_id] = req_deadline
            if method == "accounts.switch":
                sw_id = params.get("switch_id")
                acct_id = params.get("account_id")
                if isinstance(sw_id, str) and isinstance(acct_id, str):
                    self.pending_switch_id = sw_id
                    self._pending_switch = (wire_id, sw_id, acct_id, self.active_connection)
        with self._write_deadline(req_deadline):
            self._send_frame({
                "v": self.registry["transport"]["protocol_version"],
                "type": "request",
                "id": wire_id,
                "method": method,
                "params": params,
                "deadline_ms": ms,
            })
        return wire_id

    def wait_reply(self, wire_id: int, *, timeout_s: float | None = None) -> dict[str, Any]:
        with self._cond:
            tracked_dl = self._pending_deadlines.get(wire_id)
        if timeout_s is not None:
            deadline = time.monotonic() + timeout_s
            if tracked_dl is not None:
                deadline = min(deadline, tracked_dl)
        elif tracked_dl is not None:
            deadline = tracked_dl
        else:
            deadline = time.monotonic() + 5.0
        with self._cond:
            while wire_id not in self._replies and not self.violations and not self._eof:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation("HOST_REPLY_TIMEOUT", f"timed out waiting for reply id={wire_id}")
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            if wire_id not in self._replies:
                raise WireViolation("HOST_EOF_BEFORE_REPLY", f"helper exited before replying to id={wire_id}")
            return self._replies[wire_id]

    def call(self, method: str, params: dict[str, Any], *, deadline_ms: int | None = None, timeout_s: float | None = None) -> dict[str, Any]:
        wire_id = self.send_request(method, params, deadline_ms=deadline_ms)
        return self.wait_reply(wire_id, timeout_s=timeout_s)

    def send_cancel(self, wire_id: int) -> None:
        cancel_deadline = time.monotonic() + (
            self.registry["transport"]["cancel_reply_deadline_ms"] / 1000.0
        )
        with self._cond:
            if self._pending_switch is not None and self._pending_switch[0] == wire_id:
                self._pending_switch = None
                self.pending_switch_id = None
            self._cancel_deadlines[wire_id] = cancel_deadline
        with self._write_deadline(cancel_deadline):
            self._send_frame({
                "v": self.registry["transport"]["protocol_version"],
                "type": "cancel",
                "id": wire_id,
            })

    def connection_account(self, scope: tuple[str, int] | None) -> str | None:
        with self._cond:
            return self._conn_to_account.get(scope[0]) if scope is not None else None

    def correlated_switch(self, switch_id: str) -> tuple[str, tuple[str, int]] | None:
        with self._cond:
            return self._correlated_switches.get(switch_id)

    def send_credential_changed(
        self,
        credential_id: str,
        change: str,
        *,
        revision: str | None = None,
        scope: tuple[str, int] | None = None,
    ) -> None:
        data: dict[str, Any] = {"credential": credential_id, "change": change}
        if revision is not None:
            data["revision"] = revision
        if scope is not None:
            data["connection"] = scope[0]
            data["generation"] = scope[1]
        self._send_frame({
            "v": self.registry["transport"]["protocol_version"],
            "type": "notify",
            "name": "credential.changed",
            "data": data,
        })

    def send_playback_event(self, data: dict[str, Any], *, seq: int | None = None) -> int:
        if seq is None:
            self._next_event_seq += 1
            seq = self._next_event_seq
        self._send_frame({
            "v": self.registry["transport"]["protocol_version"],
            "type": "event",
            "seq": seq,
            "name": "playback.session",
            "data": data,
        })
        return seq

    def wait_ack(self, seq: int, *, timeout_s: float = 2.0) -> int:
        deadline = time.monotonic() + timeout_s
        with self._cond:
            while seq not in self._acks and not self.violations and not self._eof:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation("HOST_ACK_TIMEOUT", f"timed out waiting for ack seq={seq}")
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            if seq not in self._acks:
                raise WireViolation("HOST_EOF_BEFORE_ACK", f"helper exited before ack seq={seq}")
            return seq

    def wait_connection(self, *, min_generation: int = 1, expected_conn_not: str | None = None, timeout_s: float = 4.0) -> tuple[str, int]:
        deadline = time.monotonic() + timeout_s
        with self._cond:
            while not self.violations and not self._eof:
                conn = self.active_connection
                if conn is not None and conn[1] >= min_generation and (expected_conn_not is None or conn[0] != expected_conn_not):
                    return conn
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation("HOST_CONNECTION_TIMEOUT", "helper did not open expected connection")
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            raise WireViolation("HOST_EOF_BEFORE_CONNECTION", "helper exited before opening connection")

    def wait_notification(self, name: str, *, predicate: Any = None, timeout_s: float = 3.0) -> dict[str, Any]:
        deadline = time.monotonic() + timeout_s
        with self._cond:
            while not self.violations:
                for n in self._notifications:
                    if n["name"] == name and (predicate is None or predicate(n["data"])):
                        return n
                if self._eof:
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation("HOST_NOTIFY_TIMEOUT", f"timed out waiting for notify:{name}")
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            raise WireViolation("HOST_EOF_BEFORE_NOTIFY", f"helper exited before notify:{name}")

    def reverse_outcomes(self, method: str | None = None) -> list[dict[str, Any]]:
        with self._cond:
            if method is None:
                return list(self._reverse_outcomes)
            return [o for o in self._reverse_outcomes if o["method"] == method]

    def wait_reverse_outcome(self, method: str, *, predicate: Any = None, timeout_s: float = 3.0) -> dict[str, Any]:
        deadline = time.monotonic() + timeout_s
        with self._cond:
            while not self.violations:
                for outcome in self._reverse_outcomes:
                    if outcome["method"] == method and (predicate is None or predicate(outcome)):
                        return outcome
                if self._eof:
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation("HOST_REVERSE_RPC_TIMEOUT", f"timed out waiting for reverse RPC outcome {method}")
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            raise WireViolation("HOST_EOF_BEFORE_REVERSE_RPC", f"helper exited before reverse RPC outcome {method}")

    def wait_incoming_request(self, method: str, *, timeout_s: float = 3.0) -> dict[str, Any]:
        deadline = time.monotonic() + timeout_s
        with self._cond:
            while not self.violations:
                for r in self._incoming_requests:
                    if r["method"] == method:
                        return r
                if self._eof:
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation("HOST_REVERSE_RPC_TIMEOUT", f"timed out waiting for reverse RPC {method}")
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            raise WireViolation("HOST_EOF_BEFORE_REVERSE_RPC", f"helper exited before reverse RPC {method}")

    def get_loopback(self, ticket: str) -> LoopbackServerHandle | None:
        return self._loopbacks.get(ticket)

    def get_auth_interaction(self, ticket: str, *, flow: str | None = None) -> dict[str, Any] | None:
        with self._cond:
            for item in self.auth_interactions:
                if item["reply"]["ticket"] == ticket and (flow is None or item["flow"] == flow):
                    return item
            return None

    def _default_auth_continuation_timeout_s(self) -> float:
        methods = self.session.methods_by_name
        answer_ms = int(methods["auth.answer"]["deadline_ms"])
        ticket_row = methods["auth.interaction"]
        ticket_ms = int(ticket_row["deadline_ms"])
        max_flow_ms = int(ticket_row["limits"]["max_flow_ms"])
        return min(answer_ms, ticket_ms, max_flow_ms) / 1000.0

    def wait_next_auth_interaction(
        self,
        seen_tickets: set[str],
        *,
        flow: str,
        timeout_s: float | None = None,
    ) -> dict[str, Any]:
        effective_timeout_s = self._default_auth_continuation_timeout_s() if timeout_s is None else timeout_s
        deadline = time.monotonic() + effective_timeout_s
        with self._cond:
            while not self.violations:
                for item in self.auth_interactions:
                    if item["flow"] == flow and item["reply"]["ticket"] not in seen_tickets:
                        return item
                if self._eof:
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise WireViolation(
                        "CASE_AUTH_CONTINUATION_MISSING",
                        "continuing auth.answer was not followed by another auth.interaction",
                        method="auth.interaction",
                    )
                self._cond.wait(timeout=remaining)
            self._raise_if_violated()
            raise WireViolation(
                "HOST_EOF_BEFORE_AUTH_INTERACTION",
                "helper exited before opening expected auth.interaction",
                method="auth.interaction",
            )

    def verify_staged_artwork(self, descriptor: dict[str, Any]) -> Path:
        """Verify staged PNG/JPEG path containment, magic bytes, size, sha256, and leak sentinels."""
        rel = descriptor.get("path")
        if not isinstance(rel, str) or not rel or rel.startswith("/") or "\\" in rel or ".." in rel.split("/"):
            raise WireViolation("ARTWORK_BAD_PATH", "invalid relative staged path")
        cache_root = self.dirs["cache"].resolve()
        staged = (cache_root / rel).resolve()
        if not staged.is_relative_to(cache_root) or not staged.is_file():
            raise WireViolation("ARTWORK_MISSING_FILE", "staged artwork missing or escapes cache root")
        data = staged.read_bytes()
        if len(data) != descriptor.get("size") or len(data) > 8 * 1024 * 1024:
            raise WireViolation("ARTWORK_SIZE_MISMATCH", "staged artwork size mismatch")
        if sha256(data).hexdigest() != descriptor.get("sha256"):
            raise WireViolation("ARTWORK_HASH_MISMATCH", "staged artwork sha256 mismatch")
        mime = descriptor.get("mime")
        if mime == "image/png" and not data.startswith(b"\x89PNG\r\n\x1a\n"):
            raise WireViolation("ARTWORK_BAD_MAGIC", "staged file does not have PNG signature")
        elif mime == "image/jpeg" and not data.startswith(b"\xff\xd8\xff"):
            raise WireViolation("ARTWORK_BAD_MAGIC", "staged file does not have JPEG signature")
        elif mime not in ("image/png", "image/jpeg"):
            raise WireViolation("ARTWORK_BAD_MIME", "disallowed artwork mime")
        self.session.scan_sentinels("staged_artwork", data)
        return staged

    def shutdown(self) -> float:
        """Close stdin (EOF) and enforce clean exit within eof_shutdown_grace_ms."""
        for lb in self._loopbacks.values():
            lb.close()
        self._loopbacks.clear()

        if self._proc is None:
            return 0.0
        grace_s = self.registry["transport"]["eof_shutdown_grace_ms"] / 1000.0
        start = time.monotonic()
        eof_deadline = start + grace_s
        self._signal_shutdown()

        acquired = self._write_lock.acquire(timeout=max(0.0, eof_deadline - time.monotonic()))
        if acquired:
            try:
                self._close_stdin_stream(self._proc.stdin)
            finally:
                self._write_lock.release()
        remaining = max(0.0, eof_deadline - time.monotonic())
        try:
            returncode = self._proc.wait(timeout=remaining)
        except subprocess.TimeoutExpired:
            self._proc.kill()
            self._proc.wait(timeout=2.0)
            raise WireViolation("HOST_EOF_SHUTDOWN_TIMEOUT",
                                f"helper did not exit within {self.registry['transport']['eof_shutdown_grace_ms']} ms of EOF")
        elapsed = time.monotonic() - start
        if self._stdout_thread is not None:
            self._stdout_thread.join(timeout=1.0)
        if self._stderr_thread is not None:
            self._stderr_thread.join(timeout=1.0)
        with self._cond:
            rev_threads = list(self._reverse_threads)
        for worker in rev_threads:
            worker.join(timeout=1.0)
        with self._cond:
            self._raise_if_violated()
        if returncode != 0:
            raise WireViolation("HOST_NONZERO_EXIT", f"helper exited with status {returncode}")
        return elapsed

    def cleanup(self) -> None:
        self._signal_shutdown()
        if self._proc is not None:
            if self._proc.poll() is None:
                self._proc.kill()
                self._proc.wait(timeout=2.0)
            if self._stdout_thread is not None and self._stdout_thread.is_alive():
                self._stdout_thread.join(timeout=1.0)
            if self._stderr_thread is not None and self._stderr_thread.is_alive():
                self._stderr_thread.join(timeout=1.0)
            with self._cond:
                rev_threads = list(self._reverse_threads)
            for worker in rev_threads:
                if worker.is_alive():
                    worker.join(timeout=1.0)
            acquired = self._write_lock.acquire(timeout=1.0)
            if acquired:
                try:
                    self._close_stdin_stream(self._proc.stdin)
                    for stream in (self._proc.stdout, self._proc.stderr):
                        if stream is not None and not stream.closed:
                            try:
                                stream.close()
                            except OSError:
                                pass
                finally:
                    self._write_lock.release()
        for lb in self._loopbacks.values():
            lb.close()
        self._loopbacks.clear()
        for attr in ("_wake_r", "_wake_w"):
            fd = getattr(self, attr)
            if fd is not None:
                setattr(self, attr, None)
                try:
                    os.close(fd)
                except OSError:
                    pass
        if self._owned_tmpdir is not None:
            self._owned_tmpdir.cleanup()
            self._owned_tmpdir = None
