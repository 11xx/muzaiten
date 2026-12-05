#!/usr/bin/python3 -I
"""Launch a built YouTube Music helper with a synthetic account on a loopback upstream.

Usage: ytm_session_launcher.py UPSTREAM HELPER

The helper reads its account from the host's `session` secret slot. This
launcher answers that read with a synthetic cookie and points the helper's
InnerTube client and PO-token provider at UPSTREAM, so the helper plays
without a real account or network access. Every other message passes
unchanged between the host and the helper, and the helper's stderr goes
straight to the host.
"""
import json
import os
import signal
import subprocess
import sys
import threading

SESSION = "SAPISID=fixture-sapisid; __Secure-1PSID=fixture-psid"


def main():
    upstream, helper = sys.argv[1:]
    env = dict(os.environ, MUZAITEN_YTM_BGUTIL_URL=upstream, MUZAITEN_YTM_BGUTILS_SCRIPT="off")
    child = subprocess.Popen([helper, "--base-url", upstream, "--no-pace"], env=env,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    signal.signal(signal.SIGTERM, lambda *_: child.terminate())
    lock = threading.Lock()

    def to_helper(line):
        with lock:
            child.stdin.write(line)
            child.stdin.flush()

    def relay_host():
        try:
            for line in sys.stdin.buffer:
                to_helper(line)
        except (BrokenPipeError, ValueError):
            pass
        finally:
            with lock:
                try:
                    child.stdin.close()
                except BrokenPipeError:
                    pass

    threading.Thread(target=relay_host, daemon=True).start()
    for line in child.stdout:
        if b'"secrets.get"' in line:
            message = json.loads(line)
            params = message.get("params", {})
            if message.get("type") == "request" and params.get("slot") == "session":
                result = {key: params[key] for key in ("connection", "generation") if key in params}
                reply = dict(v=1, type="reply", id=message["id"], result=dict(result, value=SESSION))
                try:
                    to_helper(json.dumps(reply).encode() + b"\n")
                except (BrokenPipeError, ValueError):
                    pass
                continue
        try:
            sys.stdout.buffer.write(line)
            sys.stdout.buffer.flush()
        except BrokenPipeError:
            child.terminate()
            break
    code = child.wait()
    # Every relayed line is already flushed. Exiting without interpreter
    # finalization leaves the host relay thread blocked on stdin.
    os._exit(128 - code if code < 0 else code)


if __name__ == "__main__":
    main()
