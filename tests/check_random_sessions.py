"""Random sessions keep every promise that a listener relies on.

A made-up listener queues songs, saves queues, edits playlists, rates, takes steps back and restarts the
player, in a random order that a seed repeats. After each step the queue, the saved queues, the playlists and
the ratings are read again and compared with a plain model of what the step should do. A step may change what
it names and nothing else, and a step that is refused may change nothing.

Run with: tools/test-session BUILD python3 -IB tests/check_random_sessions.py ABSOLUTE_CLI
          [--core] [--seed N] [--steps N] [--seconds N] [--keep-going] [--trace]
"""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import random
import socket
import subprocess as sp
import sys
import tempfile
import time

# Folder, file name, title and artist. Songs 5 to 7 have no tags and share a file name, as "01.flac" does in
# the folders of untagged albums. Songs 3 and 4 are one song on two albums.
SONGS = [("Low Tides", "01", "Glass Harbour", "Mira Vell"), ("Low Tides", "02", "Second Lantern", "Mira Vell"),
         ("Low Tides", "03", "Night Ferry", "Mira Vell"), ("Moss", "01 corridor", "Corridor", "Pia Moss"),
         ("Odd Rooms", "07 corridor", "Corridor", "Pia Moss"), ("Tape A", "side", "", ""), ("Tape B", "side", "", ""),
         ("Tape C", "side", "", ""), ("Fern", "01", "Paper Moons", "The Quiet Ferns"),
         ("Fern", "02", "Björk Hollow", "The Quiet Ferns")]


def make_songs(folder):
    paths = []
    for i, (album, name, title, artist) in enumerate(SONGS):
        path = folder / album / f"{name}.flac"
        path.parent.mkdir(parents=True, exist_ok=True)
        tags = {"title": title, "artist": artist, "album": album if title else ""}
        sp.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"sine=frequency={200 + i * 30}:duration={600 + i}:"
                "sample_rate=8000", "-ac", "1", *(part for tag, value in tags.items() if value
                for part in ("-metadata", f"{tag}={value}")), path], check=True, timeout=60)
        paths.append(str(path))
    return paths


class Player:
    def __init__(self, cli, root, generation):
        self.cli, self.sent, self.core = cli, 0, generation == "selected"
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")} | {
            "MUZAITEN_STATE_ROOT": str(root), "MUZAITEN_STORE_GENERATION": generation,
            "MUZAITEN_DEMO_SILENT_AUDIO": "1", "MUZAITEN_AUDIO_SINK": "fakesink"}
        self.start()

    def command(self, *arguments):
        result = sp.run([self.cli, "--json", *arguments], env=self.env, capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, (arguments, result.stdout, result.stderr)
        return json.loads(result.stdout)

    def start(self):
        started = self.command("runtime", "start", "--wait")
        self.peer = socket.socket(socket.AF_UNIX)
        self.peer.settimeout(30)
        self.peer.connect(started["runtime_socket"])
        self.replies = self.peer.makefile("rb")

    def stop(self):
        self.replies.close()
        self.peer.close()
        self.command("runtime", "stop", "--wait")

    def ask(self, name, /, **args):
        self.sent += 1
        self.peer.sendall(json.dumps({"request_id": self.sent, "command": name, "args": args}).encode() + b"\n")
        while (reply := json.loads(self.replies.readline())).get("request_id") != self.sent:
            pass
        return reply

    def scan(self, folder, songs):
        self.ask("library-roots-add", path=str(folder), scan_enabled=True, library_enabled=True)
        self.ask("library-scan-start", force=True)
        deadline = time.monotonic() + 60
        while (self.ask("library-tracks", limit=100)["total_count"] != songs or (status := self.ask(
                "library-scan-status"))["running"] or not status["idle"]):
            assert time.monotonic() < deadline, "The scan did not finish"
            time.sleep(0.1)


def convert(cli, root, workspace, seed):
    """Core profiles come from the reviewed conversion of an older one."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")} | {
        "MUZAITEN_STATE_ROOT": str(root), "MUZAITEN_STORE_GENERATION": "legacy"}

    def bridge(verb, *arguments):
        result = sp.run([cli, "--json", "legacy-bridge", verb, *arguments], env=env, capture_output=True,
                        text=True, timeout=60)
        assert result.returncode == 0, (verb, result.stdout, result.stderr)
        return json.loads(result.stdout)

    source = bridge("inspect")["source_digest"]
    prepared = bridge("prepare", workspace, "random", source, "--media-root", seed)["preparation_digest"]
    bridge("confirm", workspace, "random", source, prepared, "--prior", "legacy", "--media-root", seed)


class Listener:
    """Chooses steps and knows what each should do."""

    def __init__(self, player, songs, dice):
        self.player, self.songs, self.dice = player, songs, dice
        self.number = {path: i for i, path in enumerate(songs)}
        self.steps = [(6, self.append), (4, self.play_next), (5, self.remove), (4, self.move), (1, self.clear),
                      (3, self.jump), (4, self.undo_queue), (3, self.create), (6, self.add), (4, self.take_out),
                      (3, self.reorder), (2, self.no_doubles), (2, self.rename), (1, self.delete),
                      (3, self.undo_playlist), (3, self.play_playlist), (3, self.queue_playlist),
                      (3, self.save_over), (2, self.load_over), (3, self.keep_queue), (3, self.restore),
                      (2, self.forget), (3, self.rate), (2, self.restart)]
        self.names, self.copied = 0, None
        self.seen = self.look()

    # What a listener sees.
    def rows(self, name):
        found = self.lists[name]
        reply = self.player.ask("playlist-tracks", limit=500, **found)
        assert reply["ok"], reply
        return reply["items"]

    def song(self, row):
        return self.number.get((row.get("track") or row).get("path"), -1)

    def look(self):
        queue = self.player.ask("queue-slice", offset=0, limit=500)
        self.queue_rows = queue["tracks"]
        lists = self.player.ask("playlists-list")["playlists"]
        self.lists = {p["name"]: {"core_id": p["core_id"]} if p.get("core_id") else {"id": p["id"]} for p in lists}
        saved = self.player.ask("queue-snapshots-list")["snapshots"]
        kept, self.keys, recent = {}, {}, []
        for entry in saved:
            tracks = self.player.ask("queue-snapshot-tracks", key=entry["key"], limit=500).get("tracks", [])
            held = [self.song(t) for t in tracks]
            if entry["kind"] == "saved":
                kept[entry["name"]] = held
                self.keys[entry["name"]] = entry["key"]
            else:
                recent.append(held)
        self.recent = recent
        ratings = {self.song(t): t.get("rating") if t.get("has_user_rating") else None
                   for t in self.player.ask("library-tracks", limit=100)["tracks"]}
        return {"queue": [self.song(t) for t in self.queue_rows], "saved queues": kept,
                "playlists": {name: [self.song(row) for row in self.rows(name)] for name in self.lists},
                "ratings": {k: v for k, v in ratings.items() if v}}

    def current(self):
        return self.player.ask("status").get("queue_index", -1)

    def pick(self, least=1, most=4):
        return [self.dice.randrange(len(self.songs)) for _ in range(self.dice.randint(least, most))]

    def some_list(self, filled=True):
        names = sorted(n for n, rows in self.seen["playlists"].items() if rows or not filled)
        return self.dice.choice(names) if names else None

    # Steps. Each returns its description, the request that did it and what should be there afterwards.
    def append(self):
        songs = self.pick()
        reply = self.player.ask("queue-append", paths=[self.songs[i] for i in songs])
        return f"add {songs} to the queue", reply, {"queue": self.seen["queue"] + songs}

    def play_next(self):
        songs, before = self.pick(1, 2), self.seen["queue"]
        at = self.current() + 1
        reply = self.player.ask("queue-play-next", paths=[self.songs[i] for i in songs])

        def placed(now):
            right = any(now == before[:i] + songs + before[i:] for i in range(max(at, 0), len(before) + 1))
            if right and before == self.copied:
                self.copied = now
            return right
        return f"play {songs} next", reply, {"queue": placed}

    def remove(self):
        rows = self.dice.sample(range(len(self.seen["queue"])), min(len(self.seen["queue"]), self.dice.randint(1, 3)))
        if not rows:
            return None
        reply = self.player.ask("queue-remove", rows=rows)
        return f"remove queue rows {rows}", reply, {"queue": [s for i, s in enumerate(self.seen["queue"]) if i not in rows]}

    def move(self):
        queue = self.seen["queue"]
        if len(queue) < 2:
            return None
        rows = sorted(self.dice.sample(range(len(queue)), self.dice.randint(1, min(3, len(queue)))))
        to = self.dice.randint(0, len(queue))
        reply = self.player.ask("queue-move", rows=rows, destination=to)
        rest = lambda part: [queue[i] for i in part if i not in rows]
        after = rest(range(to)) + [queue[i] for i in rows] + rest(range(to, len(queue)))
        return f"move queue rows {rows} to {to}", reply, {"queue": after}

    def clear(self):
        return "clear the queue", self.player.ask("queue-clear"), {"queue": []}

    def jump(self):
        if not self.seen["queue"]:
            return None
        row = self.dice.randrange(len(self.seen["queue"]))
        reply = self.player.ask("queue-jump", index=row)
        self.player.ask("pause")
        return f"play queue row {row} and pause", reply, {}

    def undo_queue(self):
        """A step back after an edit brings the queue back, and a step forward repeats the edit."""
        before = self.seen
        done = self.dice.choice([self.append, self.play_next, self.remove, self.move, self.clear])()
        if not done or not done[1]["ok"]:
            return done
        after = self.look()
        wrong = self.compare(done, before, after)
        if wrong or after["queue"] == before["queue"]:
            self.seen = after
            return wrong and (done[0], done[1], done[2], wrong)
        back = self.player.ask("queue-undo")
        middle = self.look()
        if not back["ok"]:  # Taking back the song that plays is refused on purpose.
            return f"{done[0]}, then undo", back, {}, self.compare((None, back, {}), after, middle)
        if middle["queue"] != before["queue"]:
            return f"{done[0]}, then undo", back, {"queue": before["queue"]}
        again = self.player.ask("queue-redo")
        return f"{done[0]}, then undo and redo", again, {"queue": after["queue"]}

    def create(self):
        self.names += 1
        name = f"List {self.names}"
        songs = self.dice.choice([[], self.pick()])
        reply = self.player.ask("playlist-create", name=name, **({"paths": [self.songs[i] for i in songs]} if songs else {}))
        return f"make {name!r} with {songs}", reply, {"playlists": self.seen["playlists"] | {name: songs}}

    def edit(self, name, songs):
        return {"playlists": self.seen["playlists"] | {name: songs}}

    def add(self):
        name, songs = self.some_list(False), self.pick()
        if not name:
            return None
        reply = self.player.ask("playlist-add-items", paths=[self.songs[i] for i in songs], **self.lists[name])
        return f"add {songs} to {name!r}", reply, self.edit(name, self.seen["playlists"][name] + songs)

    def handles(self, rows):
        key = "occurrence_ids" if rows[0].get("occurrence_id") and "core_id" in next(iter(self.lists.values())) else "item_ids"
        return key, [row["occurrence_id"] if key == "occurrence_ids" else row["item_id"] for row in rows]

    def take_out(self):
        name = self.some_list()
        if not name:
            return None
        rows, held = self.rows(name), self.seen["playlists"][name]
        out = self.dice.sample(range(len(rows)), self.dice.randint(1, min(3, len(rows))))
        key, ids = self.handles([rows[i] for i in out])
        reply = self.player.ask("playlist-remove-items", **{key: ids}, **self.lists[name])
        return f"remove rows {out} of {name!r}", reply, self.edit(name, [s for i, s in enumerate(held) if i not in out])

    def reorder(self):
        name = self.some_list()
        if not name:
            return None
        rows, held = self.rows(name), self.seen["playlists"][name]
        order = self.dice.sample(range(len(rows)), len(rows))
        key, ids = self.handles([rows[i] for i in order])
        reply = self.player.ask("playlist-reorder-items", **{key: ids}, **self.lists[name])
        return f"order {name!r} as {order}", reply, self.edit(name, [held[i] for i in order])

    def no_doubles(self):
        """Different files stay, whatever their names are."""
        name = self.some_list()
        if not name:
            return None
        held = self.seen["playlists"][name]
        reply = self.player.ask("playlist-remove-duplicates", **self.lists[name])
        return f"remove duplicates from {name!r}", reply, self.edit(name, list(dict.fromkeys(held)))

    def rename(self):
        name = self.some_list(False)
        if not name:
            return None
        self.names += 1
        fresh = f"List {self.names}"
        reply = self.player.ask("playlist-rename", name=fresh, **self.lists[name])
        lists = {fresh if n == name else n: rows for n, rows in self.seen["playlists"].items()}
        return f"rename {name!r} to {fresh!r}", reply, {"playlists": lists}

    def delete(self):
        name = self.some_list(False)
        if not name:
            return None
        reply = self.player.ask("playlist-delete", **self.lists[name])
        return f"delete {name!r}", reply, {"playlists": {n: r for n, r in self.seen["playlists"].items() if n != name}}

    def undo_playlist(self):
        before = self.seen
        done = self.dice.choice([self.add, self.take_out, self.reorder, self.no_doubles, self.save_over])()
        if not done or not done[1]["ok"]:
            return done
        after = self.look()
        wrong = self.compare(done, before, after)
        changed = [n for n in before["playlists"] if after["playlists"].get(n) != before["playlists"][n]]
        if wrong or len(changed) != 1:
            self.seen = after
            return wrong and (done[0], done[1], done[2], wrong)
        back = self.player.ask("playlist-undo", **self.lists[changed[0]])
        middle = self.look()
        if middle["playlists"] != before["playlists"]:
            return f"{done[0]}, then undo", back, {"playlists": before["playlists"]}
        again = self.player.ask("playlist-redo", **self.lists[changed[0]])
        return f"{done[0]}, then undo and redo", again, {"playlists": after["playlists"]}

    def replaced(self):
        """A queue that is replaced can be found again: among the recent, saved and listed ones, or with undo.

        The player keeps no single songs and no copies of a playlist, with or without songs to play next.
        """
        old, copy = self.seen["queue"], self.copied

        def found(now):
            if len(old) < 2 or old in (copy, now["queue"]) or old in self.recent \
                    or old in now["saved queues"].values() or old in now["playlists"].values():
                return True
            if not self.player.ask("queue-undo")["ok"]:
                return False
            back = [self.song(t) for t in self.player.ask("queue-slice", offset=0, limit=500)["tracks"]]
            assert self.player.ask("queue-redo")["ok"], "A step back could not be repeated"
            return back == old
        return found

    def play_playlist(self):
        name = self.some_list()
        if not name:
            return None
        reply = self.player.ask("playlist-play", index=0, **self.lists[name])
        self.player.ask("pause")
        after = {"queue": self.seen["playlists"][name], "found again": self.replaced()}
        self.copied = self.seen["playlists"][name]
        return f"play {name!r}", reply, after

    def queue_playlist(self):
        name = self.some_list()
        if not name:
            return None
        reply = self.player.ask("playlist-enqueue", **self.lists[name])
        return f"add {name!r} to the queue", reply, {"queue": self.seen["queue"] + self.seen["playlists"][name]}

    def linked(self, name):
        found = self.lists[name]
        return {"core_id": found["core_id"]} if "core_id" in found else {"playlist_id": found["id"]}

    def save_over(self):
        name = self.some_list(False)
        if not name or not self.seen["queue"]:
            return None
        reply = self.player.ask("queue-playlist-sync", direction="queue_to_playlist", **self.linked(name))
        self.copied = self.seen["queue"]
        return f"save the queue over {name!r}", reply, self.edit(name, self.seen["queue"])

    def load_over(self):
        name = self.some_list()
        if not name:
            return None
        reply = self.player.ask("queue-playlist-sync", direction="playlist_to_queue", **self.linked(name))
        after = {"queue": self.seen["playlists"][name], "found again": self.replaced()}
        self.copied = self.seen["playlists"][name]
        return f"load {name!r} into the queue", reply, after

    def keep_queue(self):
        if not self.seen["queue"]:
            return None
        self.names += 1
        name = f"Kept {self.names}"
        reply = self.player.ask("queue-snapshot-save-as", name=name)
        return f"keep the queue as {name!r}", reply, {"saved queues": self.seen["saved queues"] | {name: self.seen["queue"]}}

    def restore(self):
        if not self.keys:
            return None
        name = self.dice.choice(sorted(self.keys))
        reply = self.player.ask("queue-snapshot-restore", key=self.keys[name])
        self.player.ask("pause")
        return f"open the saved queue {name!r}", reply, {"queue": self.seen["saved queues"][name], "found again": self.replaced()}

    def forget(self):
        if not self.keys:
            return None
        name = self.dice.choice(sorted(self.keys))
        reply = self.player.ask("queue-snapshots-remove", keys=[self.keys[name]])
        return f"remove the saved queue {name!r}", reply, {
            "saved queues": {n: r for n, r in self.seen["saved queues"].items() if n != name}}

    def rate(self):
        song, stars = self.dice.randrange(len(self.songs)), self.dice.randint(1, 10) * 10
        reply = self.player.ask("rate", path=self.songs[song], rating=stars)
        # Core reads the file again after it wrote the stars. For about 40 ms the song has no path.
        time.sleep(0.3 if self.player.core else 0.05)
        return f"rate song {song} {stars}", reply, {"ratings": self.seen["ratings"] | {song: stars}}

    def restart(self):
        self.player.stop()
        self.player.start()
        return "restart the player", {"ok": True}, {}

    def compare(self, done, before, now):
        """The parts that are not as they should be, as (part, expected, found)."""
        _, reply, expected = done[:3]
        ok = reply.get("ok", False) and not reply.get("error")
        wrong = []
        for part, held in before.items():
            wish = expected.get(part, held) if ok else held
            if not (wish(now[part]) if callable(wish) else wish == now[part]):
                wrong.append((part, "another place" if callable(wish) else wish, now[part]))
        if ok and "found again" in expected and not expected["found again"](now):
            wrong.append(("found again", before["queue"], "nowhere"))
        return wrong

    def step(self):
        weights, choices = zip(*self.steps)
        before = self.seen
        done = self.dice.choices(choices, weights)[0]()
        if not done:
            return None, None
        now = self.look()
        wrong = done[3] if len(done) > 3 else self.compare(done, before, now)
        deadline = time.monotonic() + 2  # Some changes are saved just after the answer.
        while wrong and len(done) == 3 and time.monotonic() < deadline:
            time.sleep(0.1)
            now = self.look()
            wrong = self.compare(done, before, now)
        self.seen = now
        ok = done[1].get("ok", False) and not done[1].get("error")
        return done[0] + ("" if ok else f" (refused: {str(done[1].get('message') or done[1].get('error'))[:90]})"), wrong


def kind(text):
    """The step without its names and numbers, to count one problem once."""
    words = text.split(" (refused")[0]
    return " ".join(w for w in "".join(c if c.isalpha() or c in ", " else " " for c in words).split()
                    if w not in ("List", "Kept"))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cli")
    parser.add_argument("--core", action="store_true", help="use Core storage")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--steps", type=int, default=400)
    parser.add_argument("--seconds", type=float, default=1e9, help="stop after this time")
    parser.add_argument("--keep-going", action="store_true", help="count every kind of problem")
    parser.add_argument("--trace", action="store_true", help="print each step")
    options = parser.parse_args()
    problems, examples, refused, steps, start = Counter(), {}, Counter(), 0, time.monotonic()
    with tempfile.TemporaryDirectory(prefix="random-sessions-") as scratch:
        scratch = Path(scratch)
        songs = make_songs(scratch / "music")
        root = scratch / "state"
        player = Player(options.cli, root, "legacy")
        player.scan(scratch / "music", len(SONGS))
        if options.core:
            player.stop()
            (scratch / "workspace").mkdir(mode=0o700)
            convert(options.cli, root, scratch / "workspace", scratch / "music")
            player = Player(options.cli, root, "selected")
            player.scan(scratch / "music", len(SONGS))
        try:
            listener = Listener(player, songs, random.Random(options.seed))
            recent = []
            while steps < options.steps and time.monotonic() - start < options.seconds:
                text, wrong = listener.step()
                if text is None:
                    continue
                steps += 1
                recent = recent[-5:] + [text]
                if options.trace:
                    print(steps, text)
                if "(refused" in text:
                    refused[kind(text) + ": " + text.split("(refused: ")[1][:-1]] += 1
                for part, expected, found in wrong or []:
                    key = (kind(text), part)
                    problems[key] += 1
                    examples.setdefault(key, (steps, list(recent), expected, found))
                if wrong and not options.keep_going:
                    break
        finally:
            player.stop()
    spent = time.monotonic() - start
    for (step, part), count in problems.most_common():
        at, before, expected, found = examples[step, part]
        print(f"{count} x after {step!r}, the {part} differ. First at step {at}:")
        print(*("    " + line for line in before), sep="\n")
        print(f"    expected {expected}\n    found    {found}")
    if options.keep_going or options.trace:
        for text, count in refused.most_common():
            print(f"refused {count} x {text}")
    print(f"{'FAIL' if problems else 'PASS'} {steps} steps in {spent:.0f} s with seed {options.seed}, "
          f"{len(problems)} kinds of problem")
    sys.exit(1 if problems else 0)


main()
