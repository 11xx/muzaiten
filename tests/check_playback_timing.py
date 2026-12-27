"""Check one playable lease and one refused redirect on the native player."""
import hashlib
import os
import re
import subprocess
import sys
from decimal import Decimal


def capture(binary, enabled, case="nativeLoopbackDeliveryRefusesRedirects"):
    env = os.environ.copy()
    env.pop("MUZAITEN_PLAYBACK_TIMING", None)
    if enabled:
        env["MUZAITEN_PLAYBACK_TIMING"] = "1"
    result = subprocess.run([binary, case],
                            env=env, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert "private-stderr-canary" not in result.stderr
    return [line for line in result.stderr.splitlines() if line.startswith("playback ")]


def playback_rows(lines):
    rows = []
    retired = set()
    for line in lines:
        match = re.fullmatch(r"playback (\d+\.\d{3}) (host|ext:example\.loopback) (\S+) ([a-z.-]+) ([01])", line)
        assert match, line
        stamp, process, token, stage, ok = match.groups()
        # A slow close belongs to the old attempt even if the next one has started.
        if stage == "previous-source-retired":
            assert process == "host" and ok == "1" and token not in retired, line
            assert any(r[2] == token and r[0] <= Decimal(stamp)
                       and (r[3] == "first-audio-rendered" or r[4] == "0") for r in rows), line
            retired.add(token)
        else:
            rows.append((Decimal(stamp), process, token, stage, ok))
    return rows


def check(binary):
    assert capture(binary, False) == []
    rows = playback_rows(capture(binary, True))
    starts = [r for r in rows if r[3] == "play-request"]
    assert len(starts) >= 2, rows
    assert len({r[2] for r in starts}) == len(starts)
    for i, (_, _, attempt, _, _) in enumerate(starts):
        assert re.fullmatch(r"attempt-\d+", attempt)
        end = starts[i + 1][0] if i + 1 < len(starts) else Decimal("Infinity")
        records = [r for r in rows if starts[i][0] <= r[0] < end]
        link, = [r for r in records if r[3] == "resolve-link"]
        wire = link[2].removeprefix(f"{attempt}/ext:example.loopback/")
        assert wire.isdecimal(), link
        digest = hashlib.sha256(f"lease-{i + 1}".encode()).hexdigest()[:16]
        correlations = {
            "resolve-link": link[2], "resolve-dispatch": wire, "resolve-reply": wire,
            "resolve.received": wire, "lease-link": f"{attempt}/lease-{digest}",
        }
        for _, process, token, stage, ok in records:
            assert token == correlations.get(stage, attempt), (stage, token)
            assert process == ("ext:example.loopback" if stage == "resolve.received" else "host")
            assert ok == "1" or i > 0, (stage, ok)
        stages = [r[3] for r in sorted(records, key=lambda row: row[0])]
        if i > 1:
            # A redirect can schedule a retry before fixture shutdown.
            assert not any(r[3:] == ("first-audio-rendered", "1") for r in records), records
            continue
        # The host stamps dispatch after posting the write to its worker.
        # The helper can receive it before that stamp. Both precede the reply.
        assert stages[:2] == ["play-request", "resolve-link"], records
        assert sorted(stages[2:4]) == ["resolve-dispatch", "resolve.received"], records
        admission = ["resolve-reply", "lease-link", "handle-accepted", "durable-start-submitted",
                     "durable-start-committed", "track-presented", "pipeline-ready", "backend-open"]
        assert stages[4:4 + len(admission)] == admission, records
        if i == 0:
            tail = [stage for stage in stages[4 + len(admission):] if stage != "network-continuation-progress"]
            assert "fetcher-open" in tail, records
            assert "fetcher-first-byte" in tail, records
            assert "fetcher-low-watermark" in tail, records
            core = [stage for stage in tail
                    if stage not in ("fetcher-open", "fetcher-first-byte", "fetcher-low-watermark")]
            assert core == ["source-headers", "source-first-buffer", "preroll", "first-audio-rendered"], records
            assert tail.index("fetcher-open") < tail.index("source-headers"), records
            assert tail.index("source-headers") < tail.index("fetcher-first-byte"), records
        else:
            assert any(r[4] == "0" for r in records), records
            assert all(r[3] != "first-audio-rendered" or r[4] == "0" for r in records), records


def check_held_body(binary):
    rows = playback_rows(capture(binary, True, "stalledHttpOpenPausesUntilExplicitPlay"))
    first, retry = (row[2] for row in rows if row[3] == "play-request")
    assert first != retry
    held = [row[3:] for row in rows if row[2] == first]
    assert held[-4:] == [("backend-open", "1"), ("fetcher-open", "1"),
                         ("source-headers", "1"), ("source-first-buffer", "0")], held
    assert any(row[2:] == (retry, "first-audio-rendered", "1") for row in rows), rows


if __name__ == "__main__":
    check(sys.argv[1])
    check_held_body(sys.argv[2])
