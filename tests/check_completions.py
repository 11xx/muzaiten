"""Complete commands in the shells that are installed, and match the words with the help text."""

import os
from pathlib import Path
import shutil
import subprocess
import sys

FILES = Path(__file__).resolve().parents[1] / "packaging/completions"


def main():
    cli = Path(sys.argv[1]).resolve(strict=True)
    listed = subprocess.run([cli, "help", "--words"], capture_output=True, text=True, check=True).stdout
    commands = {line.split()[0]: line.split()[1:] for line in listed.splitlines()}
    assert commands["runtime"] == ["start", "status", "stop"], commands["runtime"]
    assert {"play", "pause", "stop", "enqueue", "queue", "jump", "status"} <= set(commands), commands
    assert not {"one", "library", "dislike", "group-id", "also"} & set(commands), commands
    assert commands["enqueue"] == commands["seek"] == [], commands
    assert "enable" in commands["extensions"] and "update" in commands["extensions"], commands

    env = dict(os.environ, PATH=f"{cli.parent}{os.pathsep}{os.environ['PATH']}")
    cases = [(["ex"], [name for name in commands if name.startswith("ex")]), (["--json", "pau"], ["pause"]),
             (["--state-root", "/tmp/x", "runtime", ""], commands["runtime"]), (["enqueue", ""], [])]
    shells = []
    if shutil.which("bash"):
        shells.append("bash")
        script = (f'source "{FILES}/muzaiten"\nCOMP_WORDS=(muzaiten "$@"); COMP_CWORD=$#\n_muzaiten\n'
                  'printf "%s\\n" "${COMPREPLY[@]}"\n')
        for typed, expected in cases:
            done = subprocess.run(["bash", "--norc", "-c", script, "bash", *typed], env=env, capture_output=True,
                                  text=True, check=True)
            assert sorted(done.stdout.split()) == sorted(expected), (typed, done)
    if shutil.which("fish"):
        shells.append("fish")
        for typed, expected in cases[:3]:
            line = " ".join(["muzaiten", *typed])
            done = subprocess.run(["fish", "--no-config", "-c", f'source "{FILES}/muzaiten.fish"; complete -C "{line}"'],
                                  env=env, capture_output=True, text=True, check=True)
            assert sorted(done.stdout.split()) == sorted(expected), (typed, done)
    if shutil.which("zsh"):
        shells.append("zsh")
        subprocess.run(["zsh", "-n", FILES / "_muzaiten"], check=True)
    print(f"{len(commands)} commands complete in {', '.join(shells) or 'no installed shell'}")


if __name__ == "__main__":
    main()
