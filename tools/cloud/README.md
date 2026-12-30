# Build and test on a cloud machine

`setup.sh` installs a pinned toolchain on x86_64 Linux. It takes about a minute
and 2 GB. It needs curl, dpkg-deb, and either root or unprivileged user
namespaces. It first prints a short report about the machine and stops with the
reason if something is missing.

Run it from a checkout:

```sh
tools/cloud/setup.sh
```

For the Setup script field of a Claude Code cloud environment, paste this line:

```sh
cd "$(mktemp -d)" && curl -fsSL --remote-name-all https://raw.githubusercontent.com/11xx/muzaiten/master/tools/cloud/{setup.sh,packages.lock} && bash setup.sh
```

Put `tools/cloud/run` before any command that needs the toolchain:

```sh
tools/cloud/run make build BUILD_TESTING=ON
tools/cloud/run make test
tools/cloud/run make test-all
tools/cloud/run tools/test-session build ctest --test-dir build --no-tests=error -R '^test_radio$' --output-on-failure
```

The checkout, home and `/tmp` are the machine's own. The system directories are
the toolchain's and are read-only. Use the machine's own git, gh and curl for
anything that needs the network.

Checks started as root run as an ordinary user without capabilities, so the
file permission checks are real.

To move to newer packages, change the snapshot time in `setup.sh` and run
`tools/cloud/setup.sh --lock` on an Ubuntu machine.

## Known gaps

- `test_host_stream_fetcher` gives a stalled stream 2 seconds to be noticed and can fail on a busy machine. Run it again alone.
- The first build on 4 CPUs takes 10 to 15 minutes. Run it in the background.
