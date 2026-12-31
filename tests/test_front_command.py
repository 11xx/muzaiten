"""Exercise front-command selection and desktop exec with a synthetic host."""

import json
import hashlib
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import unittest


BINARY = Path(sys.argv.pop(1)).resolve()


class FrontCommandTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-front-", dir=BINARY.parent)
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.front = self.root / "muzaiten"
        os.link(BINARY, self.front)
        self.record = self.root / "desktop.json"
        self.env = os.environ.copy()
        self.env.update(PATH="/usr/bin:/bin", MUZAITEN_STUB_RECORD=str(self.record),
                        DISPLAY="", WAYLAND_DISPLAY="")

    def stub(self, directory=None):
        host = (directory or self.root) / "muzaiten-umber"
        host.write_text(
            "#!/usr/bin/python3\n"
            "import json, os, sys\n"
            "with open(os.environ['MUZAITEN_STUB_RECORD'], 'w') as output:\n"
            "    json.dump({'pid': os.getpid(), 'args': sys.argv[1:]}, output)\n"
            "print('desktop launched')\n"
        )
        host.chmod(0o700)

    def run_front(self, *args):
        return subprocess.run([str(self.front), *args], env=self.env,
                              text=True, capture_output=True, timeout=10)

    def test_wrong_arguments_are_named(self):
        for command, code, reason in (
            (("ui",), 2, "ui needs the subcommand state"),
            (("ui", "stat"), 2, "ui needs the subcommand state"),
            (("identity", "matches", "--state", "accept"), 1,
             "--state requires candidate, accepted, rejected, retracted, or all"),
        ):
            with self.subTest(command=command):
                result = self.run_front(*command)
                self.assertEqual((result.returncode, result.stdout, result.stderr),
                                 (code, "", f"muzaiten: {reason}\n"))

    def serve(self):
        """Stand in for the player and return the requests that reach it."""
        state = self.root / "profile"
        self.env["MUZAITEN_STORE_GENERATION"] = "legacy"
        identity = hashlib.sha1(str(state / "state").encode()).hexdigest()[:8]
        path = Path(self.env["XDG_RUNTIME_DIR"]) / f"muzaiten-{identity}.sock"
        self.addCleanup(path.unlink)
        listener = socket.socket(socket.AF_UNIX)
        self.addCleanup(listener.close)
        listener.bind(str(path))
        listener.listen()
        requests = []

        def answer():
            while True:
                try:
                    connection, _ = listener.accept()
                except OSError:
                    return
                with connection, connection.makefile("rb") as lines:
                    requests.append(json.loads(lines.readline()))
                    connection.sendall(b'{"ok":true}\n')

        threading.Thread(target=answer, daemon=True).start()
        return state, requests

    def test_help_after_a_command_does_nothing(self):
        state, requests = self.serve()
        for words in (("queue-clear", "--help"), ("queue-clear", "-h"), ("stop", "--help"), ("--json", "next", "--help"),
                      ("rate", "5", "--help"), ("volume", "0", "-h"), ("enqueue", "--play", "song.flac", "--help"),
                      ("jump", "2", "--help"), ("extensions", "disable", "sample", "--help"),
                      ("runtime", "stop", "--help"), ("runtime", "--help"), ("quit", "--force", "--help"),
                      ("raise", "--help"), ("search", "--clear-cache", "--help"), ("genre-alias", "list", "--help"),
                      ("legacy-bridge", "upgrade", "--help"), ("checkpoint", "advance", "folder", "--help"),
                      ("import", "file", "--help"), ("features", "refresh", "--help"), ("gui", "--help")):
            with self.subTest(words=words):
                result = self.run_front("--state-root", str(state), *words)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("Usage: ", result.stdout + result.stderr)
        self.assertEqual(requests, [])

    def test_words_that_a_command_does_not_take_are_refused(self):
        state, requests = self.serve()
        for words in (("queue-clear", "now"), ("queue-clear", "--all"), ("next", "2"), ("stop-radio", "x"),
                      ("status", "x"), ("toggle", "x")):
            with self.subTest(words=words):
                result = self.run_front("--state-root", str(state), *words)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(f'takes no "{words[1]}"', result.stderr)
        self.assertEqual(requests, [])
        for words in (("queue-clear",), ("extensions", "connect", "sample"), ("extensions-log", "sample"),
                      ("play-extension", "sample", "song"), ("queue", "3"), ("rate", "4")):
            with self.subTest(words=words):
                requests.clear()
                result = self.run_front("--state-root", str(state), *words)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(len(requests), 1)

    def test_bare_command_uses_display_selection_and_exec(self):
        self.stub()
        bare = self.run_front()
        self.assertEqual(bare.returncode, 0, bare.stderr)
        self.assertIn("Usage: muzaiten", bare.stderr)
        self.assertFalse(self.record.exists())

        self.env["DISPLAY"] = ":synthetic"
        process = subprocess.Popen([str(self.front)], env=self.env, text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        output, error = process.communicate(timeout=10)
        self.assertEqual((process.returncode, output, error), (0, "desktop launched\n", ""))
        self.assertEqual(json.loads(self.record.read_text()), {"pid": process.pid, "args": []})

    def test_lost_output_is_an_error(self):
        for command in (("--version",), ("--json", "radio-weights", "list")):
            with self.subTest(command=command), open("/dev/full", "w") as full:
                result = subprocess.run([str(self.front), *command], env=self.env, text=True,
                                        stdout=full, stderr=subprocess.PIPE, timeout=10)
                self.assertEqual((result.returncode, result.stderr),
                                 (1, "muzaiten: Could not write the output\n"))

    def test_gui_help_and_graphical_version_do_not_start_host(self):
        self.stub()
        self.env["WAYLAND_DISPLAY"] = "synthetic"
        help_result = self.run_front("gui", "--help")
        self.assertEqual(help_result.returncode, 0)
        self.assertIn("Usage: muzaiten", help_result.stdout)
        version = self.run_front("--version")
        self.assertEqual(version.returncode, 0, version.stderr)
        self.assertTrue(version.stdout.startswith("muzaiten "))
        self.assertFalse(self.record.exists())

    def test_missing_desktop_refuses(self):
        result = self.run_front("gui")
        self.assertEqual(result.returncode, 1)
        self.assertIn("GUI is not installed", result.stderr)

    def test_desktop_falls_back_to_path(self):
        directory = self.root / "path"
        directory.mkdir()
        self.stub(directory)
        self.env["PATH"] = f"{directory}:/usr/bin:/bin"
        result = self.run_front("gui")
        self.assertEqual((result.returncode, result.stdout), (0, "desktop launched\n"))
        self.assertEqual(json.loads(self.record.read_text())["args"], [])

    def test_cli_rejects_gui_flag(self):
        result = self.run_front("status", "--check-storage")
        self.assertEqual(result.returncode, 2)
        self.assertIn("muzaiten gui", result.stderr)

    def test_shared_flags_reach_desktop_byte_for_byte(self):
        self.stub()
        result = self.run_front("--state-root=relative-state", "gui", "--data-dir", "relative-data")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(self.record.read_text())["args"],
                         ["--state-root=relative-state", "--data-dir", "relative-data"])

    def test_profile_flags_bind_to_the_real_desktop_owner(self):
        home = self.root / "home"
        home.mkdir()
        env = self.env | {"HOME": str(home), "MUZAITEN_REFUSE_SECOND_INSTANCE": "1",
                          "DISPLAY": os.environ["DISPLAY"], "SDL_VIDEO_DRIVER": "x11",
                          "SDL_RENDER_DRIVER": "software", "SDL_AUDIO_DRIVER": "dummy",
                          "MUZAITEN_AUDIO_SINK": "fakesink", "MUZAITEN_DEMO_SILENT_AUDIO": "1"}
        for options, absolute in (
            (["--state-root", "~/selected"], ["--state-root", home / "selected"]),
            (["--state-root=relative"], ["--state-root", self.root / "relative"]),
            (["--state-dir", "~/state"], ["--state-dir", home / "state"]),
        ):
            with self.subTest(options=options), subprocess.Popen(
                    [BINARY, "gui", "--backend", "cpu", "--no-tray", *options], env=env, cwd=self.root) as host:
                try:
                    for spelling in (options, absolute):
                        client = subprocess.run([BINARY, *spelling, "--json", "instance", "--wait",
                                                 "--timeout", "20000"], env=env, cwd=self.root,
                                                capture_output=True, text=True, timeout=25)
                        self.assertEqual(client.returncode, 0, (client.stdout, client.stderr))
                        self.assertEqual(json.loads(client.stdout)["pid"], host.pid)
                finally:
                    host.terminate()
                    host.wait(timeout=12)

    def test_wait_retries_a_bound_socket_before_listen(self):
        profile = self.root / "starting"
        identity = hashlib.sha256(str(profile / "state").encode()).hexdigest()[:24]
        endpoint = Path(self.env["XDG_RUNTIME_DIR"]) / f"mzt-ctl-{identity}"
        with socket.socket(socket.AF_UNIX) as server:
            server.bind(str(endpoint))
            server.settimeout(5)
            with subprocess.Popen([self.front, "--state-root", profile, "--json", "instance", "--wait"],
                                  env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as client:
                # Hold the socket between bind and listen while the caller waits.
                with self.assertRaises(subprocess.TimeoutExpired):
                    client.wait(timeout=0.2)
                server.listen(1)
                connection, _ = server.accept()
                with connection:
                    connection.settimeout(5)
                    with connection.makefile("rb") as stream:
                        request = json.loads(stream.readline())
                    self.assertEqual(request["command"], "instance")
                    connection.sendall(b'{"ok":true,"pid":42}\n')
                output, error = client.communicate(timeout=5)
                self.assertEqual(client.returncode, 0, (output, error))
                self.assertEqual(json.loads(output)["pid"], 42)

    def test_older_storage_is_named_in_requests(self):
        profile = self.root / "older"
        identity = hashlib.sha1(str(profile / "state").encode()).hexdigest()[:8]
        endpoint = Path(self.env["XDG_RUNTIME_DIR"]) / f"muzaiten-{identity}.sock"
        self.env["MUZAITEN_STORE_GENERATION"] = "legacy"
        with socket.socket(socket.AF_UNIX) as server:
            server.bind(str(endpoint))
            self.addCleanup(endpoint.unlink)
            server.settimeout(5)
            server.listen(1)
            with subprocess.Popen([self.front, "--state-root", profile, "--json", "rate", "3"], env=self.env,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as client:
                connection, _ = server.accept()
                with connection:
                    connection.settimeout(5)
                    with connection.makefile("rb") as stream:
                        request = json.loads(stream.readline())
                    connection.sendall(b'{"ok":false,"error":"refused"}\n')
                client.communicate(timeout=5)
        # A player on Core compares this with its own name and refuses the rating.
        self.assertEqual(request["args"].get("store_generation"), "")

    def test_state_root_selects_cli_socket(self):
        profile = self.root / "isolated-profile"
        result = self.run_front("--state-root", str(profile), "status", "--json")
        self.assertEqual(result.returncode, 1)
        socket_id = hashlib.sha1(str(profile / "state").encode()).hexdigest()[:8]
        self.assertIn(f"muzaiten-{socket_id}.sock", json.loads(result.stdout)["error"])

    def test_json_errors_are_json(self):
        profile = str(self.root / "json-errors")
        for command, status in ((("rate", "abc"), 1), (("seek",), 1), (("search", "--limit", "0"), 1),
                                (("radio-weights", "get", "extra"), 1), (("checkpoint", "survivor"), 1),
                                (("status",), 1)):
            with self.subTest(command=command):
                plain = self.run_front("--state-root", profile, *command)
                self.assertEqual((plain.returncode, plain.stdout), (status, ""))
                self.assertTrue(plain.stderr.startswith("muzaiten: "), plain.stderr)
                for arguments in (("--json", *command), (*command, "--json")):
                    result = self.run_front("--state-root", profile, *arguments)
                    self.assertEqual((result.returncode, result.stderr), (status, ""))
                    self.assertEqual(json.loads(result.stdout),
                                     {"ok": False, "error": plain.stderr[len("muzaiten: "):-1]})


if __name__ == "__main__":
    unittest.main()
