"""Exercise extension source switches while an earlier gateway body is held."""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import threading
import time
from urllib.parse import urlsplit


if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("QT_QPA_PLATFORM")) != (
        "/tmp/home", "/tmp/profile", "offscreen"):
    sys.exit("Run inside tools/test-session.")

BUILD = Path(sys.argv[1]).resolve()
EXT = "example.switch-stall"
SLOW_STATE = r'''
#define _GNU_SOURCE
#include <gst/gst.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>

static _Atomic(GstElement *) held_sink;
static atomic_int armed = 0;
static atomic_uintptr_t first_playbin = 0;
GstStateChangeReturn gst_element_set_state(GstElement *element, GstState state)
{
    static GstStateChangeReturn (*real_set_state)(GstElement *, GstState);
    if (!real_set_state) real_set_state = dlsym(RTLD_NEXT, "gst_element_set_state");
    if (element && getenv("MUZAITEN_TEST_EXCLUSIVE") && held_sink
        && (uintptr_t)element != atomic_load(&first_playbin)
        && strcmp(GST_OBJECT_NAME(element), "muzaiten-playbin") == 0 && state >= GST_STATE_READY) {
        GstState old;
        gst_element_get_state(held_sink, &old, NULL, 0);
        if (old != GST_STATE_NULL) {
            write(2, "DEVICE BUSY\n", 12);
            return GST_STATE_CHANGE_FAILURE;
        }
        write(2, "DEVICE AVAILABLE\n", 17);
    }
    if (element && strcmp(GST_OBJECT_NAME(element), "muzaiten-playbin") == 0) {
        if (state == GST_STATE_PLAYING) {
            int expected = 0;
            if (atomic_compare_exchange_strong(&armed, &expected, 1))
                atomic_store(&first_playbin, (uintptr_t)element);
        }
        if ((state == GST_STATE_NULL || state == GST_STATE_READY)
            && atomic_load(&first_playbin) == (uintptr_t)element) {
            int expected = 1;
            if (atomic_compare_exchange_strong(&armed, &expected, 2)) {
                void *stack[32];
                int frames = backtrace(stack, 32);
                backtrace_symbols_fd(stack, frames, 2);
                if (getenv("MUZAITEN_TEST_EXCLUSIVE")) {
                    GstElement *sink = NULL;
                    g_object_get(element, "audio-sink", &sink, NULL);
                    atomic_store(&held_sink, sink);
                    GstState old;
                    gst_element_get_state(held_sink, &old, NULL, 0);
                    if (old == GST_STATE_PLAYING) write(2, "DEVICE HELD\n", 12);
                }
                write(2, "RETIRING\n", 9);
                struct timespec delay = {getenv("MUZAITEN_TEST_SHORT_RETIREMENT") ? 2 : 9, 0};
                nanosleep(&delay, 0);
                int result = real_set_state(element, state);
                write(2, "RETIRED\n", 8);
                return result;
            }
        }
    }
    return real_set_state(element, state);
}
'''


def media():
    return subprocess.check_output(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=440",
                                    "-t", "30", "-c:a", "libmp3lame", "-b:a", "128k", "-f", "mp3", "pipe:1"])


def slow_state_library(directory):
    source = directory / "slow-state.c"
    library = directory / "slow-state.so"
    source.write_text(SLOW_STATE)
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "gstreamer-1.0"], text=True).split()
    subprocess.run(["cc", "-shared", "-fPIC", str(source), "-o", str(library), *flags, "-ldl"], check=True)
    return library


class Gateway(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_HEAD(self):
        self.deliver(False)

    def do_GET(self):
        self.deliver(True)

    def deliver(self, body):
        data = self.server.media
        path = urlsplit(self.path).path
        self.server.requests.append((self.command, path))
        held = path.startswith("/native-delayed/1/")
        self.send_response(200)
        self.send_header("Content-Type", "audio/mpeg")
        if not held:
            self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if not body:
            return
        if held:
            prefix = int(os.getenv("MUZAITEN_SWITCH_STALL_PREFIX", "131072"))
            self.wfile.write(data[:prefix])
            self.wfile.flush()
            self.server.held.set()
            self.server.release.wait(11)
            data = data[prefix:]
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass


def ctl(env, *args, timeout=3, optional=False):
    result = subprocess.run([BUILD / "muzaiten", "--json", *args], env=env,
                            capture_output=True, text=True, timeout=timeout)
    if optional and result.returncode:
        return {}
    assert result.returncode == 0, (args, result.returncode, result.stdout, result.stderr)
    return json.loads(result.stdout)


def until(predicate, label, timeout=6):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(.025)
    raise AssertionError(f"Timed out waiting for {label}")


def stages(env, correlation):
    result = ctl(env, "playback-timing", "--correlation", correlation)
    plays = result["plays"]
    return {row["stage"]: row for play in plays for row in play["rows"] if row["process"] == "host"}


def latest_render(env, previous):
    plays = ctl(env, "playback-timing", "--last")["plays"]
    if not plays or plays[0]["correlation"] == previous:
        return None
    rows = {row["stage"]: row for row in plays[0]["rows"] if row["process"] == "host"}
    return rows if rows.get("first-audio-rendered", {}).get("ok") else None


@contextmanager
def desktop(env, trace):
    with trace.open("w") as output, subprocess.Popen([BUILD / "muzaiten", "gui"], env=env,
                                                       stderr=output, stdout=subprocess.DEVNULL) as host:
        try:
            yield host
        finally:
            if host.poll() is None:
                host.terminate()
                try:
                    host.wait(5)
                except subprocess.TimeoutExpired:
                    host.kill()
                    host.wait()


def main():
    with TemporaryDirectory() as temporary, ThreadingHTTPServer(("127.0.0.1", 0), Gateway) as gateway:
        root = Path(temporary)
        gateway.media = media()
        gateway.held = threading.Event()
        gateway.release = threading.Event()
        gateway.requests = []
        helper = root / "helper.py"
        shutil.copy2(Path(__file__).parent / "fixtures/extension_e1b_fixture.py", helper)
        helper.chmod(0o700)
        (root / "fixture.extension.json").write_text(json.dumps(dict(
            manifest_version=1, id=EXT, name="Switch fixture", version="1.0",
            executable=str(helper), args=["--id", EXT], protocol_versions=[1],
            capabilities=["media.resolve", "playback.report", "connections", "lease"])))
        env = dict(os.environ, MUZAITEN_STATE_ROOT=str(root / "profile"),
                   MUZAITEN_EXTENSIONS_PATH=str(root), MUZAITEN_AUDIO_SINK="fakesink",
                   MUZAITEN_PLAYBACK_TIMING="1", MUZAITEN_REFUSE_SECOND_INSTANCE="1")
        desktop_env = dict(env, LD_PRELOAD=str(slow_state_library(root)))
        quitting = "--quit-during-retirement" in sys.argv
        if quitting:
            desktop_env["MUZAITEN_TEST_SHORT_RETIREMENT"] = "1"
        if "--boot-only" in sys.argv:
            desktop_env = env
        trace = root / "desktop.log"
        if "--exclusive" in sys.argv:
            exclusive_env = dict(os.environ, LD_PRELOAD=desktop_env["LD_PRELOAD"],
                                 MUZAITEN_TEST_EXCLUSIVE="1", MUZAITEN_TEST_SHORT_RETIREMENT="1")
            for case in ("direct", "native", "missing"):
                result = subprocess.run([BUILD / "tests/test_gstreamer_playback",
                                         "exclusiveSourceReplacement:" + case], env=exclusive_env,
                                        text=True, capture_output=True, timeout=15)
                assert result.returncode == 0, (result.stdout, result.stderr)
                assert "DEVICE HELD" in result.stderr and "RETIRED" in result.stderr, result.stderr
                assert "DEVICE BUSY" not in result.stderr, result.stderr
                if case == "direct":
                    assert "DEVICE AVAILABLE" in result.stderr, result.stderr
            return
        threading.Thread(target=gateway.serve_forever, daemon=True).start()
        try:
            with desktop(desktop_env, trace) as host:
                until(lambda: ctl(env, "instance", timeout=2, optional=True).get("startup_complete"),
                      "desktop startup", 15)
                ctl(env, "extensions", "enable", EXT)
                ctl(env, "extensions", "connect", EXT)
                until(lambda: any(c.get("connected") for e in ctl(env, "extensions", "status", EXT)["extensions"]
                                  for c in e["connections"]), "fixture connection")
                state = Path(env["MUZAITEN_STATE_ROOT"]) / "state/extensions" / EXT
                until(state.exists, "fixture state directory")
                (state / "fixture-http").write_text(str(gateway.server_port))

                if "--boot-only" in sys.argv:
                    attempt = ctl(env, "play-extension", EXT, "native-http")["correlation"]
                    until(lambda: stages(env, attempt).get("first-audio-rendered", {}).get("ok"), "initial render")
                    until(lambda: ctl(env, "status")["playback"]["elapsed"] >= 1, "position to restore")
                    ctl(env, "pause")
                    until(lambda: ctl(env, "status")["playback"]["state"] == "paused", "saved pause")
                    ctl(env, "quit", "--wait")
                    assert host.wait(5) == 0
                    with desktop(env, trace) as restored:
                        until(lambda: ctl(env, "instance", optional=True).get("startup_complete"), "restored desktop", 15)
                        def paused_preroll():
                            plays = ctl(env, "playback-timing", "--last")["plays"]
                            if plays and any(row["stage"] == "preroll" and row["ok"] for row in plays[0]["rows"]):
                                return plays[0]["correlation"]
                        boot = until(paused_preroll, "restored occurrence preroll", 12)
                        assert ctl(env, "status")["playback"]["state"] == "paused", "restored preroll must report paused"
                        assert "first-audio-rendered" not in stages(env, boot), stages(env, boot)
                        ctl(env, "play")
                        rows = until(lambda: (r if (r := stages(env, boot)).get("first-audio-rendered", {}).get("ok")
                                              else None), "first rendered audio after resume")
                        assert rows["preroll"]["ms"] <= rows["resume-request"]["ms"] < rows["first-audio-rendered"]["ms"]
                        ctl(env, "quit", "--wait")
                        assert restored.wait(5) == 0
                    return

                first = ctl(env, "play-extension", EXT, "native-delayed")["correlation"]
                until(lambda: gateway.held.is_set() and "first-audio-rendered" in stages(env, first),
                      "first held stream rendering")
                second = ctl(env, "play-extension", EXT, "native-delayed")["correlation"]
                assert second != first
                # A queued IPC request must be served while the previous gateway read is held.
                started = time.monotonic()
                assert ctl(env, "instance", timeout=.7)["pid"] == host.pid
                assert time.monotonic() - started < .7
                rows = until(lambda: (r if (r := stages(env, second)).get("first-audio-rendered") else None),
                             "second stream rendering", 4)
                assert rows["first-audio-rendered"]["ok"], rows
                delay = rows["backend-open"]["ms"] - rows["durable-start-committed"]["ms"]
                assert 0 <= delay < 150, (delay, rows)
                assert gateway.held.is_set() and not gateway.release.is_set()

                if quitting:
                    until(lambda: "RETIRING" in trace.read_text(), "retirement start")
                    assert "RETIRED" not in trace.read_text()
                    ctl(env, "quit", "--wait", "--timeout", "15000", timeout=18)
                    assert host.wait(5) == 0
                    assert "RETIRED" in trace.read_text(), "desktop exited before retiring pipeline released"
                    return

                before = ctl(env, "status")
                time.sleep(8.2)
                after = ctl(env, "status")
                assert after["playback"]["state"] == "playing", after
                assert after["playback"]["elapsed"] > before["playback"]["elapsed"] + 6, (before, after)
                assert ctl(env, "playback-timing", "--last")["plays"][0]["correlation"] == second
                assert after["portable"]["occurrence_id"] == before["portable"]["occurrence_id"]
                # Replay a stable gateway URL after its first open.
                third = ctl(env, "play-extension", EXT, "native-http")["correlation"]
                rows = until(lambda: (r if (r := stages(env, third)).get("first-audio-rendered") else None),
                             "fast replay rendering", 4)
                assert rows["first-audio-rendered"]["ok"], rows
                assert rows["backend-open"]["ms"] - rows["durable-start-committed"]["ms"] < 150, rows
                replay = ctl(env, "play-extension", EXT, "native-http")["correlation"]
                rows = until(lambda: (r if (r := stages(env, replay)).get("first-audio-rendered") else None),
                             "same-URL replay rendering", 4)
                assert rows["first-audio-rendered"]["ok"], rows
                assert rows["backend-open"]["ms"] - rows["durable-start-committed"]["ms"] < 150, rows

                local = root / "local.mp3"
                local.write_bytes(gateway.media)
                ctl(env, "play-file", str(local))
                until(lambda: latest_render(env, replay), "local file rendering", 4)
                until(lambda: ctl(env, "instance")["pid"] == host.pid, "local source IPC")
                fourth = ctl(env, "play-extension", EXT, "native-http")["correlation"]
                rows = until(lambda: (r if (r := stages(env, fourth)).get("first-audio-rendered") else None),
                             "extension after local file", 4)
                assert rows["first-audio-rendered"]["ok"], rows
                ctl(env, "play-file", str(local))
                until(lambda: latest_render(env, fourth), "local file after extension", 4)
                assert ctl(env, "instance")["pid"] == host.pid

                retired = until(lambda: stages(env, first).get("previous-source-retired"),
                                "slow source retirement", 2)
                assert retired["ms"] > stages(env, second)["backend-open"]["ms"] + 8000
                gateway.release.set()
                ctl(env, "quit", "--wait", "--timeout", "15000", timeout=18)
                assert host.wait(5) == 0
                print(f"held switch {delay:.1f} ms; IPC, replay, local crossings and open watchdog passed")
        except Exception:
            print(f"gateway requests: {gateway.requests}", file=sys.stderr)
            print(trace.read_text(), file=sys.stderr)
            raise
        finally:
            gateway.release.set()
            gateway.shutdown()


if __name__ == "__main__":
    main()
