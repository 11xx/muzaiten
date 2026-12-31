"""Exercise the ordinary legacy and selected workers against loopback."""
from collections import Counter
from contextlib import closing, contextmanager, ExitStack
import hashlib
import http.server
import json
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import threading
import time
import unittest
import wave
from urllib.parse import parse_qs

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_cutover as cutover

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from check_umber_ipc import UnixJsonClient, wait_for_runtime_ready

prep = cutover.prep
AUTHORITY = Path(sys.argv.pop(1)).resolve()
STAMP = 1700000000
IDS = [f"00000000-0000-4000-8000-{i:012}" for i in range(1, 5)]
ACCOUNTS = {f"private-fixture-{name}": str(name) for name in (*range(4), "rotated")}


def wait_for(predicate):
    until = time.monotonic() + 15
    while time.monotonic() < until:
        result = predicate()
        if result:
            return result
        time.sleep(0.04)
    raise AssertionError("Delivery or selected runtime did not reach the expected state")


@contextmanager
def loopback(first_reply=None, *, hold=None):
    events = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            raw = self.rfile.read(int(self.headers.get("Content-Length", "0")))
            body = json.loads(raw)
            token = self.headers.get("Authorization", "").removeprefix("Token ")
            account = ACCOUNTS.get(token, "unrecognized")
            events.extend((self.path, account, row["listened_at"]) for row in body["payload"])
            if hold is not None and any(row["listened_at"] == hold[0] for row in body["payload"]):
                hold[1].wait(timeout=15)
            if first_reply is not None and len(events) == 1:
                first_reply.wait(timeout=15)
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(b'{"status":"ok"}')

    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as service:
        worker = threading.Thread(target=service.serve_forever, daemon=True)
        worker.start()
        try:
            yield service.server_port, events
        finally:
            service.shutdown()
            worker.join(timeout=5)


@contextmanager
def runtime(case, env, selected=None, crash=False):
    with subprocess.Popen([prep.APP], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as app:
        def active():
            assert app.poll() is None, "Native app exited during startup"
            status = subprocess.run([prep.CTL, "--json", "status"], env=env, capture_output=True, timeout=6)
            return status.returncode == 0 and json.loads(status.stdout)
        try:
            status = wait_for(active)
            if selected:
                unittest.TestCase().assertEqual(status.get("generation"), selected)
            yield app
        finally:
            if app.poll() is None:
                app.kill() if crash else app.terminate()
            app.communicate(timeout=18)


def source_routes(case, port, *, enabled=True):
    document = {"version": 1, "destinations": [
        {"id": target, "name": "Same name" if i < 2 else f"Unavailable {i}",
         "apiRoot": f"http://127.0.0.1:{port}/service-{i}/1", "enabled": enabled, "type": "listenbrainz"}
        for i, target in enumerate(IDS)]}
    with prep.connect(case.library) as db, db:
        db.execute("INSERT INTO app_settings VALUES('scrobble.destinations',?,'2026-01-01')", (json.dumps(document),))
        for i, target in enumerate(IDS):
            key = f"scrobble.destination.{target}.token"
            db.execute("INSERT INTO app_settings VALUES(?,?,'2026-01-01')", (key, f"private-fixture-{i}"))
        db.execute("CREATE TABLE scrobbler_session_routes(id TEXT PRIMARY KEY, backend TEXT NOT NULL,"
                   " slot TEXT NOT NULL, account TEXT NOT NULL)")
        db.executemany("INSERT INTO scrobbler_session_routes VALUES(?,?,?,?)", [
            (IDS[2], "session-memory", "initial", "retained-private-label"),
            (IDS[3], "disconnected", "initial", ""),
        ])


def add_listen(case, row, targets):
    display = {"title": f"Synthetic listen {row}", "artist": "Fixture", "durationMs": 100000}
    with prep.connect(case.history) as db, db:
        db.execute("INSERT INTO listens(id,listened_at,title,artist,path,duration_ms,track_json) VALUES(?,?,?,'Fixture',?,100000,?)",
                   (row, STAMP + row, display["title"], prep.legacy_fixture.track(1), json.dumps(display)))
        db.executemany("INSERT INTO listen_deliveries VALUES(?,?,0)", [(row, target) for target in targets])


def states(file, *, legacy=False):
    with closing(sqlite3.connect(file.as_uri() + "?mode=ro", uri=True)) as db:
        if legacy:
            return dict((target, sent) for target, sent in db.execute(
                "SELECT destination_id,sent FROM listen_deliveries WHERE listen_id=31"))
        return {(listen, target): (ready, sent) for listen, target, ready, sent in db.execute(
            "SELECT listen_id,destination_id,ready,sent FROM scrobble_delivery"
            " WHERE generation_id='legacy-installation'")}


@contextmanager
def history_client(case, env):
    suffix = hashlib.sha1(str(case.state).encode()).hexdigest()[:8]
    sock = Path(env["XDG_RUNTIME_DIR"]) / f"muzaiten-{suffix}.sock"
    with ExitStack() as stack:
        proc = stack.enter_context(subprocess.Popen([prep.CTL.with_name("muzaiten-runtime")], env=env))
        stack.callback(proc.terminate)
        wait_for_runtime_ready(sock, proc)
        client = stack.enter_context(UnixJsonClient(str(sock)))

        def request(command, **args):
            return client.request({"command": command, "args": args})

        assert request("hello", client_id="history-test", actor_id="history-test", access_tier="admin")["ok"]
        yield request


class LegacyDelivery(unittest.TestCase):
    def test_ordinary_desktop_follows_confirmed_library(self):
        with cutover.LegacyCutover().fixture() as case:
            env = dict(case.env)
            for key in ("MUZAITEN_STATE_ROOT", "MUZAITEN_DEV_STATE", "MUZAITEN_STORE_GENERATION",
                        "MUZAITEN_DATA_DIR", "MUZAITEN_STATE_DIR", "MUZAITEN_CONFIG_DIR", "MUZAITEN_CACHE_DIR"):
                env.pop(key, None)
            for category in ("data", "state", "config", "cache"):
                parent = case.root / ("xdg-" + category)
                parent.mkdir()
                env["XDG_" + category.upper() + "_HOME"] = str(parent)
                source = case.root / category
                target = parent / "muzaiten"
                if source.exists():
                    source.rename(target)
                else:
                    target.mkdir()
            case.env = env
            case.data = Path(env["XDG_DATA_HOME"]) / "muzaiten"
            case.state = Path(env["XDG_STATE_HOME"]) / "muzaiten"
            with prep.connect(case.state / "state.sqlite") as db, db:
                db.execute("INSERT OR REPLACE INTO settings VALUES('view.fixture','retained','2000-01-01')")
            music = case.root / "music"
            music.mkdir()
            with prep.connect(case.data / "library.sqlite") as db, db:
                db.execute("INSERT INTO scan_roots(path,scan_enabled,created_at) VALUES(?,1,datetime('now'))",
                           (str(music),))
            preview = case.prepare("ordinary")
            generation = preview["generation"]
            self.assertTrue(preview["reviewable"])
            self.assertEqual(case.cutover("confirm")["selected"], generation)
            private_state = case.data / "generations" / generation / "bridge-runtime/state/state.sqlite"
            with prep.connect(private_state) as db:
                self.assertEqual(db.execute("SELECT value FROM settings WHERE key='view.fixture'").fetchone(),
                                 ("retained",))
            with prep.connect(private_state.parent.parent / "data/library.sqlite") as db:
                self.assertEqual(db.execute("SELECT scan_enabled FROM scan_roots WHERE path=?",
                                            (str(music),)).fetchone(), (1,))
            pointer = case.data / "generations/selected.cbor"
            pointer.unlink()
            witness = private_state.parent / ".legacy-playback.sqlite"
            witness.unlink()
            staged_witness = private_state.parent / ".legacy-playback.sqlite.stage"
            staged_witness.write_bytes(b"interrupted")
            staged_witness.chmod(0o600)
            for label, selector in (("unset", None), ("selected", "selected"),
                                    ("explicit", generation), ("legacy", "legacy")):
                probe_env = dict(env)
                if selector is not None:
                    probe_env["MUZAITEN_STORE_GENERATION"] = selector
                with self.subTest(ordinary_selector=label):
                    failure = case.run_cli(prep.APP, "--check-storage", env=probe_env, expected=2)
                    self.assertIn("interrupted legacy adoption", failure.stderr + failure.stdout)
                    ctl_failure = case.run_cli(prep.CTL, "genre-alias", "set", "blocked", label,
                                               env=probe_env, expected=1)
                    self.assertIn("interrupted legacy adoption", ctl_failure.stderr + ctl_failure.stdout)
            recovered = case.cutover("confirm")
            self.assertEqual(recovered["selected"], generation)
            self.assertFalse(recovered["replayed"])
            self.assertTrue(pointer.is_file())
            self.assertTrue(witness.is_file())
            self.assertEqual(witness.stat().st_mode & 0o777, 0o600)
            self.assertFalse(staged_witness.exists())
            with runtime(case, env, generation):
                refused = case.run_cli(*case.command, "inspect", expected=2)
                self.assertFalse(json.loads(refused.stdout)["ok"])
            self.assertEqual(case.cutover("rollback")["selected"], "legacy")
            rollback_file = case.data / "generations/.legacy-rollback.cbor"
            valid_rollback = rollback_file.read_bytes()
            rollback_file.write_bytes(b"")
            rollback_file.chmod(0o600)
            for label, selector in (("unset", None), ("legacy", "legacy"), ("explicit", generation)):
                probe_env = dict(env)
                if selector is not None:
                    probe_env["MUZAITEN_STORE_GENERATION"] = selector
                with self.subTest(ordinary_malformed_rollback=label):
                    case.run_cli(prep.APP, "--check-storage", env=probe_env, expected=2)
                    case.run_cli(prep.CTL, "genre-alias", "set", "blocked", label, env=probe_env, expected=1)
            self.assertEqual(rollback_file.read_bytes(), b"")
            rollback_file.write_bytes(valid_rollback)
            rollback_file.chmod(0o600)
            self.assertTrue(json.loads(case.run_cli(prep.APP, "--check-storage", env=env).stdout)["ok"])
            refused = case.run_cli(*case.command, "facts", expected=2)
            self.assertFalse(json.loads(refused.stdout)["ok"])
            self.assertEqual(case.cutover("resume")["selected"], generation)
            self.assertTrue(json.loads(case.run_cli(*case.command, "facts").stdout)["ok"])
            case.run_cli(AUTHORITY, "ordinarySharedSecrets",
                         env=dict(env, MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root)))

    def test_unknown_reply_remains_pending(self):
        release = threading.Event()
        with cutover.LegacyCutover().fixture() as case, loopback(release) as (port, events):
            source_routes(case, port)
            old_key = f"scrobble.destination.{IDS[0]}.token"
            case.run_cli(sys.executable, "-c", """
import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("PRAGMA journal_mode=WAL")
db.execute("PRAGMA wal_autocheckpoint=0")
db.execute("UPDATE app_settings SET value='private-fixture-rotated' WHERE key=?", (sys.argv[2],))
db.commit()
os._exit(0)
""", case.library, old_key)
            with closing(sqlite3.connect(case.library.as_uri() + "?immutable=1", uri=True)) as main:
                self.assertEqual(main.execute("SELECT value='private-fixture-rotated' FROM app_settings WHERE key=?",
                                              (old_key,)).fetchone(), (0,))
            add_listen(case, 32, IDS[:1])
            before = case.originals()
            generation = case.prepare("unknown-reply")["generation"]
            case.cutover("confirm")
            ledger = case.data / "generations" / generation / "bridge-runtime/state/scrobble-delivery.sqlite"
            try:
                with runtime(case, case.selected(), generation, crash=True):
                    wait_for(lambda: len(events) == 1)
                    self.assertEqual(states(ledger)["legacy:32", IDS[0]], (1, 0))
            finally:
                release.set()
            with runtime(case, case.selected(), generation):
                wait_for(lambda: states(ledger)["legacy:32", IDS[0]] == (1, 1))
            self.assertEqual(events, [("/service-0/1/submit-listens", "rotated", STAMP + 32)] * 2)
            self.assertEqual(case.originals(), before)

    def test_restart_rollback_and_portable_refusal(self):
        with cutover.LegacyCutover().fixture() as case, loopback() as (port, events):
            source_routes(case, port)
            add_listen(case, 31, IDS[:1])
            with runtime(case, case.env):
                wait_for(lambda: states(case.history, legacy=True).get(IDS[0]) == 1)
            self.assertEqual(events, [("/service-0/1/submit-listens", "0", STAMP + 31)])
            add_listen(case, 32, IDS)
            before = case.originals()
            receipt = case.prepare("continuity")
            generation = receipt["generation"]
            self.assertEqual(case.cutover("confirm")["delivery"], "local-ledger")
            self.assertEqual(case.originals(), before)
            ledger = case.data / "generations" / generation / "bridge-runtime/state/scrobble-delivery.sqlite"
            with runtime(case, case.selected(), generation, crash=True):
                wait_for(lambda: all(states(ledger).get(("legacy:32", target)) == (1, 1) for target in IDS[:2]))
            expected = Counter((f"/service-{i}/1/submit-listens", str(i), STAMP + row)
                               for i, row in ((0, 31), (0, 32), (1, 32)))
            self.assertEqual(Counter(events), expected)
            observed = states(ledger)
            self.assertEqual([observed["legacy:32", target] for target in IDS[2:]], [(1, 0), (1, 0)])
            with runtime(case, case.selected(), generation):
                contender = dict(case.env, MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root))
                case.run_cli(AUTHORITY, "competingOwner", env=contender)
                time.sleep(0.5)
            self.assertEqual(Counter(events), expected)
            self.assertEqual(case.originals(), before)
            case.cutover("rollback")
            with runtime(case, case.env):
                time.sleep(0.5)
            self.assertEqual(Counter(events), expected)
            old = case.source_digest
            current = case.digest()
            resumed = case.run_cli(*case.command, "resume", case.workspace, case.operation, old,
                receipt["preparation_digest"], "--prior", "legacy", "--current-source", current)
            self.assertEqual(json.loads(resumed.stdout)["selected"], generation)

            carrier = case.root.parent / "history.mhm"
            case.run_cli(prep.CTL, "export", "history", receipt["listener"], carrier, env=case.selected())
            for token in [f"private-fixture-{i}".encode() for i in range(4)]:
                self.assertNotIn(token, carrier.read_bytes())
            with cutover.LegacyCutover().fixture() as foreign:
                unrelated = foreign.prepare("foreign")
                other = Path(unrelated["output"])
                env = dict(foreign.selected(unrelated["generation"]), MUZAITEN_STATE_ROOT=str(other))
                foreign.run_cli(prep.CTL, "import", carrier, env=env)
                with runtime(foreign, env, unrelated["generation"]):
                    time.sleep(0.5)
            duplicate = case.root.parent / "clone"
            shutil.copytree(case.root, duplicate)
            copy_env = dict(case.selected(), MUZAITEN_STATE_ROOT=str(duplicate))
            with runtime(case, copy_env, generation):
                time.sleep(0.5)
            self.assertEqual(Counter(events), expected)

    def test_copied_profiles_deliver_waiting_listens_alike(self):
        """A copy sends what still waited when it was made, with or without an adoption behind the pair."""
        def arrives_from_both(case, env, generation, library, name, listen):
            def offline(root, value):
                with prep.connect(root / library) as db, db:
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline',?,'2026-01-01')", (value,))

            root = Path(env["MUZAITEN_STATE_ROOT"])
            copied = root.parent / f"{name}-copy"
            shutil.copytree(root, copied)
            if name == "adopted":
                for old in ("library", "playlists", "history"):
                    (copied / f"data/{old}.sqlite").unlink()
                (copied / "state/state.sqlite").unlink()
            offline(root, "false")
            offline(copied, "false")
            copy_env = dict(env, MUZAITEN_STATE_ROOT=str(copied))
            sent = ("/service-0/1/submit-listens", "0", listen)
            for _ in range(2):
                with runtime(case, env, generation), runtime(case, copy_env, generation):
                    wait_for(lambda: Counter(events)[sent] >= 2)
                    time.sleep(0.5)
                # Each ledger keeps its own acknowledgement, so neither repeats it.
                self.assertEqual(Counter(events)[sent], 2)

        with cutover.LegacyCutover().fixture() as case, loopback() as (port, events):
            source_routes(case, port)
            with prep.connect(case.library) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            add_listen(case, 32, IDS[:1])
            plain = case.prepare("plain")
            with prep.connect(case.library) as db:
                settings = db.execute("SELECT * FROM app_settings WHERE key IN ('scrobble.destinations',"
                                      "'scrobble.offline',?)", (f"scrobble.destination.{IDS[0]}.token",)).fetchall()
            plain_env = dict(case.selected(plain["generation"]), MUZAITEN_STATE_ROOT=plain["output"])
            with runtime(case, plain_env, plain["generation"]):
                pass
            output = Path(plain["output"])
            with prep.connect(output / "data/library.sqlite") as db, db:
                db.executemany("INSERT OR REPLACE INTO app_settings VALUES(?,?,?)", settings)
            with prep.connect(output / "state/scrobble-delivery.sqlite") as db, db:
                db.execute("INSERT INTO scrobble_delivery VALUES(?,'listen_waiting',?,?,?,1,0)",
                           (plain["generation"], IDS[0], STAMP + 40,
                            json.dumps({"title": "Waiting", "artist": "Fixture", "durationMs": 100000}).encode()))
            arrives_from_both(case, plain_env, plain["generation"], "data/library.sqlite", "plain", STAMP + 40)

            generation = case.prepare("adopted")["generation"]
            self.assertTrue(case.cutover("confirm")["settled"])
            arrives_from_both(case, case.selected(), generation,
                              f"data/generations/{generation}/bridge-runtime/data/library.sqlite", "adopted", STAMP + 32)

    def test_killed_owner_never_blocks_the_next_start(self):
        with cutover.LegacyCutover().fixture() as case, cutover.LegacyCutover().fixture() as other:
            generation = case.prepare("killed")["generation"]
            case.cutover("confirm")
            lock = case.data / "generations" / generation / "bridge-runtime/state/.legacy-delivery.lock"
            with runtime(case, case.selected(), generation, crash=True) as owner:
                record = lock.read_text()
                self.assertEqual(record.split("\n")[0], str(owner.pid))
            with runtime(other, other.env) as namesake:
                # Small process numbers repeat in every container: the recorded one is
                # alive again and runs the same program.
                for left in (record.replace(str(owner.pid), str(namesake.pid), 1), record, ""):
                    lock.write_text(left)
                    lock.chmod(0o600)
                    with runtime(case, case.selected(), generation):
                        self.assertNotEqual(lock.read_text(), left)
                        case.run_cli(AUTHORITY, "competingOwner",
                                     env=dict(case.env, MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root)))
                    self.assertFalse(lock.exists())

    def test_owned_vault(self):
        with cutover.LegacyCutover().fixture() as case, loopback() as (port, events):
            source_routes(case, port)
            with prep.connect(case.library) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            seed = dict(case.env, MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root))
            case.run_cli(AUTHORITY, "seed", env=seed)
            add_listen(case, 32, IDS[1:2])
            before = case.originals()
            generation = case.prepare("vault")["generation"]
            case.cutover("confirm")
            selected = dict(seed, MUZAITEN_STORE_GENERATION="selected")
            ledger = case.data / "generations" / generation / "bridge-runtime/state/scrobble-delivery.sqlite"
            with runtime(case, case.selected(), generation):
                time.sleep(0.4)
            self.assertEqual(events, [])
            self.assertEqual(states(ledger)["legacy:32", IDS[1]], (1, 0))
            case.run_cli(AUTHORITY, "lockedAndRotate", env=selected)
            self.assertEqual(events, [("/service-1/1/submit-listens", "rotated", STAMP + 32)])
            case.run_cli(AUTHORITY, "disconnected", env=selected)
            with runtime(case, case.selected(), generation):
                time.sleep(0.4)
            self.assertEqual(events, [("/service-1/1/submit-listens", "rotated", STAMP + 32)])
            self.assertEqual(case.originals(), before)

    def test_bridged_lastfm_env_credentials_and_storage_selector(self):
        requests = []

        class LastFmHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                raw = self.rfile.read(int(self.headers.get("Content-Length", "0"))).decode("utf-8")
                fields = {k: v[0] for k, v in parse_qs(raw, keep_blank_values=True).items()}
                requests.append(fields)
                expected_sig = hashlib.md5(
                    ("".join(f"{k}{fields[k]}" for k in sorted(fields) if k not in {"format", "callback", "api_sig"})
                     + "synthetic-bridge-env-secret").encode("utf-8")
                ).hexdigest()
                ok = (fields.get("method") == "track.scrobble"
                      and fields.get("api_key") == "synthetic-bridge-env-key"
                      and fields.get("sk") == "private-lastfm-session"
                      and fields.get("api_sig") == expected_sig)
                if ok:
                    body = b'<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>'
                else:
                    body = b'<lfm status="failed"><error code="10">Invalid API key</error></lfm>'
                self.send_response(200)
                self.send_header("Content-Type", "application/xml")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        with cutover.LegacyCutover().fixture() as case, \
                http.server.ThreadingHTTPServer(("127.0.0.1", 0), LastFmHandler) as service:
            worker = threading.Thread(target=service.serve_forever, daemon=True)
            worker.start()
            try:
                endpoint = f"http://127.0.0.1:{service.server_port}/2.0/"
                document = {"version": 1, "destinations": [
                    {"id": "lastfm", "name": "Last.fm", "apiRoot": "", "enabled": True, "type": "lastfm"},
                    {"id": "listenbrainz", "name": "ListenBrainz", "apiRoot": "https://api.listenbrainz.org/1",
                     "enabled": False, "type": "listenbrainz"},
                ]}
                with prep.connect(case.library) as db, db:
                    db.execute("DELETE FROM app_settings WHERE key IN ('lastfm.apiKey','lastfm.sharedSecret')")
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.destinations',?,'2026-01-01')", (json.dumps(document),))
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.sessionKey','private-lastfm-session','2026-01-01')")
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.username','fixture','2026-01-01')")
                add_listen(case, 31, ["lastfm"])
                before = case.originals()
                generation = case.prepare("lastfm-env")["generation"]
                case.cutover("confirm")
                ledger = case.data / "generations" / generation / "bridge-runtime/state/scrobble-delivery.sqlite"

                base_env = dict(case.env,
                                MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root),
                                MUZAITEN_BRIDGE_LASTFM_ENDPOINT=endpoint,
                                LASTFM_API_KEY="synthetic-bridge-env-key",
                                LASTFM_SHARED_SECRET="synthetic-bridge-env-secret")
                selected_env = dict(base_env, MUZAITEN_STORE_GENERATION="selected")
                case.run_cli(AUTHORITY, "bridgedLastFmEnvUpload", env=selected_env)
                self.assertEqual(len(requests), 1)
                self.assertEqual(requests[0].get("api_key"), "synthetic-bridge-env-key")
                self.assertEqual(requests[0].get("track[0]"), "Synthetic listen 31")
                self.assertEqual(states(ledger)[("legacy:31", "lastfm")], (1, 1))
                self.assertEqual(case.originals(), before)

                case.cutover("rollback")
                add_listen(case, 32, ["lastfm"])
                case.run_cli(AUTHORITY, "bridgedLastFmEnvUploadRollback", env=base_env)
                self.assertEqual(len(requests), 2)
                self.assertEqual(requests[1].get("api_key"), "synthetic-bridge-env-key")
                self.assertEqual(requests[1].get("track[0]"), "Synthetic listen 32")
                with closing(sqlite3.connect(case.history.as_uri() + "?mode=ro", uri=True)) as db:
                    self.assertEqual(db.execute("SELECT sent FROM listen_deliveries WHERE listen_id=32 AND destination_id='lastfm'").fetchone(), (1,))

                case.run_cli(AUTHORITY, "bridgedLastFmStorageAfterDisconnect", env=base_env)
            finally:
                service.shutdown()
                worker.join(timeout=5)

    def test_adopted_lastfm_explicit_credentials_shared_with_login_and_dialog(self):
        requests = []

        class LastFmHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                raw = self.rfile.read(int(self.headers.get("Content-Length", "0"))).decode("utf-8")
                fields = {k: v[0] for k, v in parse_qs(raw, keep_blank_values=True).items()}
                requests.append(fields)
                expected_sig = hashlib.md5(
                    ("".join(f"{k}{fields[k]}" for k in sorted(fields) if k not in {"format", "callback", "api_sig"})
                     + "source-explicit-lastfm-secret").encode("utf-8")
                ).hexdigest()
                method = fields.get("method")
                key_ok = (fields.get("api_key") == "source-explicit-lastfm-key"
                          and fields.get("api_sig") == expected_sig)
                if method == "track.scrobble" and key_ok and fields.get("sk") == "private-lastfm-session":
                    body = b'<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>'
                elif method == "auth.getToken" and key_ok:
                    body = b'<lfm status="ok"><token>synthetic-auth-token</token></lfm>'
                else:
                    body = b'<lfm status="failed"><error code="10">Invalid API key</error></lfm>'
                self.send_response(200)
                self.send_header("Content-Type", "application/xml")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        with cutover.LegacyCutover().fixture() as case, \
                http.server.ThreadingHTTPServer(("127.0.0.1", 0), LastFmHandler) as service:
            worker = threading.Thread(target=service.serve_forever, daemon=True)
            worker.start()
            try:
                endpoint = f"http://127.0.0.1:{service.server_port}/2.0/"
                document = {"version": 1, "destinations": [
                    {"id": "lastfm", "name": "Last.fm", "apiRoot": "", "enabled": True, "type": "lastfm"},
                    {"id": "listenbrainz", "name": "ListenBrainz", "apiRoot": "https://api.listenbrainz.org/1",
                     "enabled": False, "type": "listenbrainz"},
                ]}
                with prep.connect(case.library) as db, db:
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.apiKey','source-explicit-lastfm-key','2026-01-01')")
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.sharedSecret','source-explicit-lastfm-secret','2026-01-01')")
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.destinations',?,'2026-01-01')", (json.dumps(document),))
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.sessionKey','private-lastfm-session','2026-01-01')")
                    db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.username','fixture','2026-01-01')")
                add_listen(case, 31, ["lastfm"])
                before = case.originals()
                generation = case.prepare("lastfm-explicit")["generation"]
                case.cutover("confirm")
                selected_env = dict(case.env,
                                    MUZAITEN_STORE_GENERATION="selected",
                                    MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root),
                                    MUZAITEN_BRIDGE_LASTFM_ENDPOINT=endpoint,
                                    LASTFM_API_KEY="competing-env-lastfm-key",
                                    LASTFM_SHARED_SECRET="competing-env-lastfm-secret")
                case.run_cli(AUTHORITY, "adoptedLastFmExplicitLoginMatchesDelivery", env=selected_env)
                methods = [r.get("method") for r in requests]
                self.assertIn("track.scrobble", methods)
                self.assertIn("auth.getToken", methods)
                for req in requests:
                    if req.get("method") in {"track.scrobble", "auth.getToken"}:
                        self.assertEqual(req.get("api_key"), "source-explicit-lastfm-key")
                self.assertEqual(case.originals(), before)
            finally:
                service.shutdown()
                worker.join(timeout=5)

        with cutover.LegacyCutover().fixture() as case:
            document = {"version": 1, "destinations": [
                {"id": "lastfm", "name": "Last.fm", "apiRoot": "", "enabled": True, "type": "lastfm"},
                {"id": "listenbrainz", "name": "ListenBrainz", "apiRoot": "https://api.listenbrainz.org/1",
                 "enabled": False, "type": "listenbrainz"},
            ]}
            with prep.connect(case.library) as db, db:
                db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
                db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.destinations',?,'2026-01-01')", (json.dumps(document),))
                db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.sessionKey','private-lastfm-session','2026-01-01')")
                db.execute("INSERT OR REPLACE INTO app_settings VALUES('lastfm.username','fixture','2026-01-01')")
            before = case.originals()
            case.prepare("lastfm-creds-dialog")
            case.cutover("confirm")
            selected_env = dict(case.env,
                                MUZAITEN_STORE_GENERATION="selected",
                                MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root))
            case.run_cli(AUTHORITY, "adoptedLastFmCredentialsDialogBeforeAndAfterDisconnect", env=selected_env)
            self.assertEqual(case.originals(), before)

    def test_retry_dispatches_only_requested_workers(self):
        release = threading.Event()
        with cutover.LegacyCutover().fixture() as case, loopback(hold=(STAMP + 32, release)) as (port, events), ExitStack() as stack:
            a, b = IDS[:2]
            source_routes(case, port)
            add_listen(case, 31, [a, b])
            suffix = hashlib.sha1(str(case.state).encode()).hexdigest()[:8]
            sock = Path(case.env["XDG_RUNTIME_DIR"]) / f"muzaiten-{suffix}.sock"
            proc = stack.enter_context(subprocess.Popen([prep.CTL.with_name("muzaiten-runtime")], env=case.env))
            stack.callback(proc.terminate)
            stack.callback(release.set)
            wait_for_runtime_ready(sock, proc)
            wait_for(lambda: states(case.history, legacy=True) == {a: 1, b: 1})
            client = stack.enter_context(UnixJsonClient(str(sock)))

            def request(command, **args):
                return client.request({"command": command, "args": args})

            def flags():
                with prep.connect(case.history) as db:
                    return dict(db.execute("SELECT destination_id,sent FROM listen_deliveries WHERE listen_id=32"))

            def uploads():
                return [account for _, account, stamp in events if stamp == STAMP + 32]

            self.assertTrue(request("hello", client_id="retry-test", actor_id="retry-test", access_tier="admin")["ok"])
            self.assertTrue(request("subscribe", domains=["scrobble"])["ok"])
            add_listen(case, 32, [a, b])
            command = "scrobbler-retry-pending"
            with UnixJsonClient(str(sock)) as reader:
                self.assertTrue(reader.request({"command": "hello", "args": {
                    "client_id": "reader", "actor_id": "reader", "access_tier": "diagnostic"}})["ok"])
                for verb in (command, "scrobbler-clear-backlog"):
                    denied = reader.request({"command": verb, "args": {"destination_ids": [b]}})
                    self.assertEqual(denied["code"], "unauthorized-tier")
            for invalid in ({}, {"id": ""}, {"destination_ids": []}, {"destination_ids": [a, "gone"]},
                            {"destination_ids": [b, None]}, {"id": a, "destination_ids": [b]}, {"id": "lastfm"}):
                self.assertFalse(request(command, **invalid)["ok"], invalid)
            self.assertEqual(uploads(), [])
            self.assertEqual(flags(), {a: 0, b: 0})
            reply = request(command, destination_ids=[a, a, "lastfm"])
            self.assertTrue(reply["ok"] and reply["retried"])
            self.assertEqual(reply["destinations"], [a, "lastfm"])
            self.assertEqual(reply["enabled_destinations"], [a])
            wait_for(uploads)
            self.assertEqual(uploads(), ["0"])
            self.assertTrue(request(command, id=a)["ok"])
            self.assertEqual(flags(), {a: 0, b: 0})
            release.set()
            wait_for(lambda: flags() == {a: 1, b: 0})
            event = client.read_event(lambda ev: "backlog" in ev.get("changed_keys", []) and ev.get("destination_id") == a)
            self.assertIsNotNone(event)
            counts = {d["id"]: d["pending"] for d in request("scrobblers-status")["destinations"]}
            self.assertEqual((counts[a], counts[b]), (0, 1))
            self.assertEqual(uploads(), ["0"])
            self.assertTrue(request("scrobblers-set-offline", offline=True)["ok"])
            self.assertFalse(request(command, id=b)["ok"])
            self.assertEqual(flags(), {a: 1, b: 0})
            self.assertEqual(uploads(), ["0"])
            self.assertTrue(request("scrobbler-set-enabled", id=b, enabled=False)["ok"])
            clear = request("scrobbler-clear-backlog", destination_ids=[b], require_configured=True)
            self.assertEqual(clear["cleared"], 1)
            self.assertEqual(flags(), {a: 1})
            self.assertEqual(states(case.history, legacy=True), {a: 1, b: 1})
            with prep.connect(case.history) as db:
                self.assertEqual(db.execute("SELECT COUNT(*) FROM listens WHERE id IN (31,32)").fetchone(), (2,))

    def test_queue_legacy_listens(self):
        a, b = IDS[:2]
        with cutover.LegacyCutover().fixture() as case, loopback() as (port, events):
            source_routes(case, port)
            add_listen(case, 31, [a, b])
            with history_client(case, case.env) as request:
                wait_for(lambda: states(case.history, legacy=True) == {a: 1, b: 1})
                add_listen(case, 32, [b])
                add_listen(case, 33, [])
                command = "history-scrobble-selected"
                for bad in ({"ids": [32, 0]}, {"ids": [32, 987654321]}, {"ids": [32, 33.5]},
                            {"ids": [32], "listen_ids": []}, {"ids": [32], "store_generation": None},
                            {"listen_ids": ["invalid"]}):
                    self.assertFalse(request(command, destination_id=a, **bad)["ok"], bad)
                with prep.connect(case.history) as db, db:
                    db.execute("CREATE TRIGGER reject_second BEFORE INSERT ON listen_deliveries "
                               "WHEN NEW.listen_id=33 BEGIN SELECT RAISE(ABORT,'second failed'); END")
                self.assertFalse(request(command, ids=[32, 33], destination_id=a)["ok"])
                with prep.connect(case.history) as db, db:
                    self.assertEqual(db.execute("SELECT destination_id,sent FROM listen_deliveries "
                                                "WHERE listen_id IN (32,33)").fetchall(), [(b, 0)])
                    db.execute("DROP TRIGGER reject_second")
                result = request(command, ids=[31, 32, 32, 33], destination_id=a)
                self.assertEqual(result["marked"], 2)
                self.assertEqual(request(command, ids=[32, 33], destination_ids=[a])["marked"], 0)

                def sent():
                    with prep.connect(case.history) as db:
                        return db.execute("SELECT COUNT(*) FROM listen_deliveries WHERE listen_id IN (32,33) "
                                          "AND sent=1 AND destination_id=?", (a,)).fetchone() == (2,)
                wait_for(sent)
            self.assertCountEqual([(user, at) for _, user, at in events if at in (STAMP + 32, STAMP + 33)],
                                  [("0", STAMP + 32), ("0", STAMP + 33)])
            with prep.connect(case.history) as db:
                self.assertEqual(db.execute("SELECT sent FROM listen_deliveries WHERE listen_id=32 "
                                            "AND destination_id=?", (b,)).fetchone(), (0,))

    def test_derived_queue_replacement(self):
        with cutover.LegacyCutover().fixture() as case:
            with prep.connect(case.library) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            gen = case.prepare("derived-queue")["generation"]
            self.assertEqual(case.cutover("confirm")["selected"], gen)
            media = case.root / "audio"
            media.mkdir()
            a, b, p, x = paths = [str(media / f"{name}.wav") for name in "ABPX"]
            for path in paths:
                with wave.open(path, "wb") as audio:
                    audio.setparams((1, 2, 44100, 0, "NONE", ""))
                    audio.writeframes(b"\x11\x00" * 44100 * 30)

            with history_client(case, dict(case.selected(), MUZAITEN_DEMO_SILENT_AUDIO="1")) as request:
                def ok(command, **args):
                    reply = request(command, **args)
                    self.assertTrue(reply["ok"], reply)
                    return reply

                def ids(state):
                    return [row["occurrence_id"] for row in state["tracks"]]

                ok("library-roots-add", path=str(media), scan_enabled=True, library_enabled=True)
                ok("library-scan-start")
                wait_for(lambda: not (s := ok("library-scan-status"))["running"]
                         and isinstance(s.get("last_outcome"), dict))
                playlist = ok("playlist-create", name="twins", paths=[a, b, a, p])["core_id"]
                ok("playlist-play", core_id=playlist, index=2)
                wait_for(lambda: ok("sync")["status"]["timebase"]["state"] == "playing")
                seed = ok("sync")
                rows = seed["tracks"]
                self.assertEqual([row["path"] for row in rows], [a, b, a, p])
                self.assertEqual(len(set(ids(seed))), 4)
                instance = seed["status"]["play_instance_id"]
                self.assertTrue(instance)
                ok("queue-append", paths=[x])
                before = ok("sync")
                self.assertEqual(ids(before)[:4], ids(seed))
                self.assertEqual(len(ids(before)), 5)
                history = ok("queue-history")["entries"]
                basis = dict(derived=True, expected_queue_revision=before["revision"])

                def assert_playing(state, expected):
                    self.assertEqual(ids(state), ids(expected))
                    self.assertEqual(state["index"], 2)
                    self.assertEqual(state["status"]["portable"]["occurrence_id"], ids(seed)[2])
                    self.assertEqual(state["status"]["play_instance_id"], instance)
                    self.assertEqual(state["status"]["timebase"]["state"], "playing")

                missing = request("queue-replace", derived=True, tracks=rows)
                self.assertEqual(missing["code"], "missing-precondition")
                stale = request("queue-replace", derived=True, tracks=rows, expected_queue_revision=seed["revision"])
                self.assertEqual(stale["code"], "stale-precondition")
                for bad in (dict(tracks=rows, expected_queue_revision=None),
                            dict(tracks=rows, revision=seed["revision"]),
                            dict(paths=[a, str(media / "absent.wav")]), dict(paths=[a, ""]),
                            dict(tracks=[rows[0], {"path": "/absent"}]),
                            dict(tracks=[rows[0], rows[0]]), dict(tracks=[rows[0] | {"path": b}]),
                            dict(tracks=[rows[0] | {"source_file": "other"}]),
                            dict(tracks=[rows[0] | {"portable": rows[2]["portable"]}]),
                            dict(tracks=[rows[0] | {"occurrence_id": "unknown"}]),
                            dict(tracks=[], paths=[a]), dict(tracks=None), {}):
                    with self.subTest(bad=bad):
                        self.assertFalse(request("queue-replace", **(basis | bad))["ok"])
                        unchanged = ok("sync")
                        self.assertEqual(unchanged["revision"], before["revision"])
                        assert_playing(unchanged, before)
                        self.assertEqual(ok("queue-history")["entries"], history)

                ok("queue-replace", tracks=rows, index=0, **basis)
                after = ok("sync")
                assert_playing(after, seed)
                self.assertEqual([row["portable"] for row in after["tracks"]], [row["portable"] for row in rows])
                self.assertTrue(ok("queue-undo")["applied"])
                assert_playing(ok("sync"), before)
                ok("stop")

                for edit, expected in ((dict(paths=[b, a]), [b, a]), (dict(tracks=[]), []),
                                       (dict(paths=[a]), [a]), (dict(paths=[]), [])):
                    ok("queue-replace", derived=True, expected_queue_revision=ok("sync")["revision"], **edit)
                    self.assertEqual([row["path"] for row in ok("sync")["tracks"]], expected)
                ok("queue-replace", paths=[a, b])
                self.assertEqual([row["path"] for row in ok("sync")["tracks"]], [a, b])
                ok("queue-replace")
                self.assertEqual(ok("sync")["tracks"], [])

    def test_queue_selected_listens(self):
        a, b, c = IDS[:3]
        command = "history-scrobble-selected"
        with cutover.LegacyCutover().fixture() as case, loopback() as (port, events):
            source_routes(case, port, enabled=False)
            with prep.connect(case.library) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            gen = case.prepare("selected-listens")["generation"]
            self.assertEqual(case.cutover("confirm")["selected"], gen)
            env = dict(case.selected(), MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root))
            case.run_cli(AUTHORITY, "recordLocalListens", env=env)
            ledger = case.data / "generations" / gen / "bridge-runtime/state/scrobble-delivery.sqlite"

            def persisted():
                with closing(sqlite3.connect(ledger.as_uri() + "?mode=ro", uri=True)) as db:
                    return {(key, dest): (at, json.loads(track), ready, sent) for key, dest, at, track, ready, sent
                            in db.execute("SELECT listen_id,destination_id,listened_at,track,ready,sent "
                                          "FROM scrobble_delivery WHERE generation_id=?", (gen,))}

            with history_client(case, case.selected()) as request:
                self.assertTrue(request("scrobblers-set-offline", offline=True)["offline"])
                for key in (a, b):
                    self.assertTrue(request("scrobbler-set-enabled", id=key, enabled=True)["enabled"])
                page = request("history-list", limit=10, delivery_scope_only=True, destination_id=a,
                               store_generation=gen)
                local = [row for row in page["rows"] if row["locally_recorded"]]
                imported = [row["listen_id"] for row in page["rows"] if not row["locally_recorded"]]
                self.assertTrue(imported)
                self.assertEqual([row["listened_at_secs"] for row in local], [1710100140, 1710100040])
                self.assertTrue(all(not row["deliveries"] and row["id"] == 0 for row in local))
                ids = [row["listen_id"] for row in local]
                self.assertNotEqual(*ids)
                valid = {"destination_ids": [a], "listen_ids": ids, "store_generation": gen}
                for bad in ({"listen_ids": [ids[0], imported[0]]}, {"listen_ids": [ids[0], None]},
                            {"listen_ids": [ids[0], "listen_0123456789abcdef0123456789"]},
                            {"listen_ids": []}, {"ids": [31]}, {"store_generation": "stale"},
                            {"destination_ids": [a, c]}, {"destination_ids": [a, "missing"]},
                            {"destination_ids": [a, ""]}, {"destination_id": b}):
                    reply = request(command, **(valid | bad))
                    self.assertFalse(reply["ok"], bad)
                    self.assertNotIn("marked", reply)
                self.assertFalse(request(command, ids=[31], destination_id=a)["ok"])
                self.assertEqual(persisted(), {})
                for failure in ("ABORT,'second failed'", "IGNORE"):
                    with prep.connect(ledger) as db, db:
                        db.execute("CREATE TRIGGER reject_second BEFORE INSERT ON scrobble_delivery "
                                   f"WHEN NEW.listen_id='{ids[1]}' BEGIN SELECT RAISE({failure}); END")
                    reply = request(command, **valid)
                    self.assertFalse(reply["ok"])
                    self.assertNotIn("marked", reply)
                    self.assertEqual(persisted(), {})
                    with prep.connect(ledger) as db, db:
                        db.execute("DROP TRIGGER reject_second")
                reply = request(command, **valid, title="Wrong", artist="Wrong", album="Wrong",
                                path="/caller", listened_at_secs=1)
                self.assertEqual((reply["marked"], reply["destinations"]), (2, [a]))
                first = persisted()
                self.assertEqual(set(first), {(key, a) for key in ids})
                self.assertTrue(all(row[2:] == (1, 0) for row in first.values()))
                with prep.connect(ledger) as db, db:
                    db.execute("UPDATE scrobble_delivery SET sent=1 WHERE generation_id=? AND listen_id=?",
                               (gen, ids[0]))
                self.assertEqual(request(command, **valid)["marked"], 0)
                reply = request(command, listen_ids=ids + ids, destination_ids=[a, b, b])
                self.assertEqual((reply["marked"], reply["destinations"]), (2, [a, b]))
                scoped = request("history-list", limit=2, delivery_scope_only=True, destination_id=b)
                self.assertEqual([row["deliveries"] for row in scoped["rows"]],
                                 [[{"destination_id": b, "sent": False}]] * 2)
            after = persisted()
            self.assertEqual(set(after), {(key, dest) for key in ids for dest in (a, b)})
            for (key, dest), (at, track, ready, sent) in after.items():
                i = int(key == ids[0])
                self.assertEqual((at, ready, sent), (1710100040 + i * 100, 1, int(i and dest == a)))
                self.assertEqual(track, {"title": f"Play {i}", "artist": "Fixture", "album": "Local album",
                                         "trackNumber": i + 1, "durationMs": 120000 + i,
                                         "mbRecordingId": "00000000-0000-4000-8000-000000000111"})

            self.assertEqual(events, [])
            with history_client(case, case.selected()) as request:
                self.assertFalse(request("scrobblers-set-offline", offline=False)["offline"])
                wait_for(lambda: sum(row[3] for row in persisted().values()) == 4)
                self.assertCountEqual([(user, at) for _, user, at in events],
                                      [("0", 1710100040), ("1", 1710100040), ("1", 1710100140)])
                events.clear()
                # One new obligation for A and an existing pending pair for B.
                with prep.connect(ledger) as db, db:
                    db.execute("DELETE FROM scrobble_delivery WHERE generation_id=? AND listen_id=? AND destination_id=?",
                               (gen, ids[0], a))
                    db.execute("UPDATE scrobble_delivery SET sent=0 WHERE generation_id=? AND listen_id=? AND destination_id=?",
                               (gen, ids[1], b))
                both = dict(valid, destination_ids=[a, b])
                self.assertEqual(request(command, **both)["marked"], 1)
                self.assertEqual(request(command, **both)["marked"], 0)
                wait_for(lambda: persisted()[ids[0], a][3] == 1)
            self.assertEqual(events, [("/service-0/1/submit-listens", "0", 1710100140)])
            self.assertEqual(persisted()[ids[1], b][3], 0)

    def test_selected_clear_is_atomic(self):
        with cutover.LegacyCutover().fixture() as case, ExitStack() as stack:
            a, b, c = IDS[:3]
            with prep.connect(case.library) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            add_listen(case, 31, [a, b, c])
            add_listen(case, 32, [a, b, c])
            with prep.connect(case.history) as db, db:
                db.execute("UPDATE listen_deliveries SET sent=1 WHERE listen_id=32")
            generation = case.prepare("clear-backlog")["generation"]
            self.assertEqual(case.cutover("confirm")["selected"], generation)
            ledger = case.data / "generations" / generation / "bridge-runtime/state/scrobble-delivery.sqlite"
            env = dict(case.selected(), MUZAITEN_DEMO_SILENT_AUDIO="1", MUZAITEN_AUDIO_SINK="fakesink")
            suffix = hashlib.sha1(str(case.state).encode()).hexdigest()[:8]
            sock = Path(env["XDG_RUNTIME_DIR"]) / f"muzaiten-{suffix}.sock"
            proc = stack.enter_context(subprocess.Popen([prep.CTL.with_name("muzaiten-runtime")], env=env))
            stack.callback(proc.terminate)
            wait_for_runtime_ready(sock, proc)
            client = stack.enter_context(UnixJsonClient(str(sock)))

            def request(command, **args):
                return client.request({"command": command, "args": args})

            self.assertTrue(request("hello", client_id="clear-test", actor_id="clear-test", access_tier="admin")["ok"])
            self.assertTrue(request("subscribe", domains=["scrobble"])["ok"])
            with prep.connect(ledger) as db, db:
                for dest in (a, b, c):
                    db.execute("INSERT INTO scrobble_delivery VALUES(?,?,?,?,?,1,0)",
                               (generation, "listen_0123456789abcdef0123456789", dest, STAMP + 50,
                                b'{"title":"Adopted track","artist":"Fixture"}'))
                    for gen, epoch in ((generation, "3"), ("legacy-installation", "7")):
                        db.execute("INSERT INTO scrobble_meta VALUES(?,?,?)", (gen, "pending-ack/" + dest, "marker"))
                        db.execute("INSERT INTO scrobble_meta VALUES(?,?,?)", (gen, "queue-epoch/" + dest, epoch))
                db.execute(f"CREATE TRIGGER reject_b BEFORE DELETE ON scrobble_delivery WHEN OLD.destination_id='{b}' "
                           "BEGIN SELECT RAISE(ABORT,'second destination rejected'); END")

            def snapshot(dest):
                with prep.connect(ledger) as db:
                    rows = db.execute("SELECT generation_id,listen_id,ready,sent FROM scrobble_delivery "
                                      "WHERE destination_id=? ORDER BY 1,2", (dest,)).fetchall()
                    meta = db.execute("SELECT * FROM scrobble_meta WHERE key IN (?,?) ORDER BY 1,2",
                                      ("pending-ack/" + dest, "queue-epoch/" + dest)).fetchall()
                    return rows, meta

            command = "scrobbler-clear-backlog"
            _, listens = case.pair_ids(case.data)
            self.assertGreaterEqual(len(listens), 2)
            before = [snapshot(dest) for dest in (a, b, c)]
            self.assertFalse(request(command, destination_ids=[])["ok"])
            for invalid in ([a, 1], [a, " " + b], [a, None]):
                self.assertFalse(request(command, destination_ids=invalid)["ok"])
            self.assertFalse(request(command, destination_ids=[a, "lastfm"], require_configured=True)["ok"])
            self.assertEqual([snapshot(dest) for dest in (a, b, c)], before)
            failed = request(command, destination_ids=[a, b])
            self.assertFalse(failed["ok"])
            self.assertIn("second destination rejected", failed["error"])
            self.assertNotIn("cleared", failed)
            self.assertEqual([snapshot(dest) for dest in (a, b, c)], before)
            self.assertEqual(case.pair_ids(case.data)[1], listens)
            self.assertTrue(request("runtime-info")["ok"])
            self.assertFalse(any("backlog" in ev.get("changed_keys", []) for ev in client.events))

            with prep.connect(ledger) as db, db:
                db.execute("DROP TRIGGER reject_b")
            reply = request(command, destination_ids=[a, a, b, ""])
            self.assertTrue(reply["ok"])
            self.assertEqual(reply["destinations"], [a, b])
            self.assertEqual(reply["cleared"], 4)
            event = client.read_event(lambda ev: "backlog" in ev.get("changed_keys", []))
            self.assertIsNotNone(event)
            self.assertEqual(event["cleared"], 4)
            for dest in (a, b):
                rows, meta = snapshot(dest)
                self.assertEqual(rows, [("legacy-installation", "legacy:31", 0, 0),
                                        ("legacy-installation", "legacy:32", 1, 1)])
                self.assertEqual(meta, [(gen, "queue-epoch/" + dest, "8")
                                        for gen in ("legacy-installation", generation)])
            self.assertEqual(snapshot(c), before[2])
            self.assertEqual(request(command, id=c)["cleared"], 2)
            self.assertEqual(case.pair_ids(case.data)[1], listens)

    def test_rolled_back_remove_destination_purges_bridged_ledger(self):
        with cutover.LegacyCutover().fixture() as case, loopback() as (port, _events):
            source_routes(case, port)
            with prep.connect(case.library) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            add_listen(case, 31, IDS[:2])
            generation = case.prepare("rollback-remove")["generation"]
            case.cutover("confirm")
            ledger = case.data / "generations" / generation / "bridge-runtime/state/scrobble-delivery.sqlite"
            with prep.connect(ledger) as db, db:
                for target in IDS[:2]:
                    db.execute(
                        "INSERT INTO scrobble_delivery(generation_id,listen_id,destination_id,listened_at,track,ready,sent)"
                        " VALUES(?,?,?,?,?,1,0)",
                        (generation, "listen_0123456789abcdef0123456789", target, STAMP + 50,
                         b'{"title":"Adopted track","artist":"Fixture"}'),
                    )
            case.cutover("rollback")
            add_listen(case, 32, IDS[:2])

            rollback_env = dict(case.env, MUZAITEN_BRIDGE_DELIVERY_FIXTURE=str(case.root))
            case.run_cli(AUTHORITY, "rolledBackRemoveDestination", env=rollback_env)

            with closing(sqlite3.connect(case.history.as_uri() + "?mode=ro", uri=True)) as db:
                self.assertEqual(db.execute("SELECT COUNT(*) FROM listen_deliveries WHERE destination_id=?",
                                            (IDS[0],)).fetchone(), (0,))
                self.assertEqual(db.execute("SELECT COUNT(*) FROM listen_deliveries WHERE destination_id=?",
                                            (IDS[1],)).fetchone(), (2,))
                self.assertEqual(db.execute("SELECT COUNT(*) FROM listens WHERE id IN (31, 32)").fetchone(), (2,))
            with closing(sqlite3.connect(ledger.as_uri() + "?mode=ro", uri=True)) as db:
                self.assertEqual(db.execute("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id=?",
                                            (IDS[0],)).fetchone(), (0,))
                self.assertEqual(db.execute("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id=?",
                                            (IDS[1],)).fetchone(), (2,))


if __name__ == "__main__":
    unittest.main()
