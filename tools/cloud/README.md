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

Put `tools/cloud/run` before any command that needs the toolchain. Allow
about 15 minutes for the first build on four CPUs. Set the build limit to
match the machine.

```sh
export CMAKE_BUILD_PARALLEL_LEVEL=4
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

## GitHub checks

[Check](../../.github/workflows/check.yml) runs when a pull request opens,
reopens or receives a push, and on pushes to `master`. A newer push to the
same pull request cancels the older run. The build job runs `make test`
and shares the linked binaries and generated fixtures. Three fresh runners
each run every third CTest entry in a private session. To repeat part 2
after a full build, run

```sh
tools/cloud/run tools/test-session build ctest --test-dir build -I 2,,3 -j1 --no-tests=error --output-on-failure
```

Only pushes to `master` save the toolchain and compiler caches. The
checkout uses a read-only token and does not retain Git credentials.

## Updating the toolchain

Change the snapshot time in `setup.sh` and run `tools/cloud/setup.sh --lock`
on Ubuntu. Review the lockfile diff, install the result and run the full
suite. The GStreamer PipeWire plugin comes from Ubuntu 24.04 updates.
The 1.6.8 plugin can block when a stream stops before the first buffer
plays. Check both PulseAudio and native PipeWire cases in
`test_shared_output_routing` when changing this pin.
