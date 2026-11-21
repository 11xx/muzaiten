# muzaiten

- **Stack:** Qt 6 Widgets / **C++26** / CMake+Ninja, wrapped by a `Makefile`. `make build` = incremental build; `make test` = prepare and run the landing witnesses; `make dev` = build + run against an isolated `./dev-state`; `make rebuild` = clean build (only for CMake/cache changes or stale-build symptoms). A compiler, Qt, or packaged dependency upgrade is handled by `make build` itself: it records the toolchain each configure and recompiles from scratch when it changes.
- **Build in the repo's `build/` dir (the `make` default) and keep it** — it's shared between user and agent, so Ninja recompiles only what changed (seconds, not a full rebuild). Don't spin up throwaway `/tmp/*-build` trees; besides being slower, they pile into `/tmp`'s per-user quota (a gcc `Disk quota exceeded` writing to `/tmp/cc*.s` is *that quota*, not a code error or a full disk).
- **Worktrees share compiled objects through ccache.** When `ccache` is installed, `make build` configures it with the checkout as its `base_dir`, so the main checkout and every git worktree draw on one cache: a new worktree's first `make build` compiles little beyond the files its branch changed, then links. Keep absolute checkout paths out of compile definitions and generated sources; ccache's `base_dir` rewrites paths in arguments, not in `-D` values, so one such path makes its files compile anew in every checkout. Without ccache, each worktree compiles everything once. When several worktrees build at once, cap each with `CMAKE_BUILD_PARALLEL_LEVEL`; unbounded parallel builds have run the host out of memory.
- **Verify each meaningful slice:** `make test` prepares the affected binaries and runs the landing witnesses. Exercise the area touched by the change with its targeted CTests. See [verification](docs/verification.md) for the release checks and full suite.
- **Never run the app against the user's data.** The agent shares the user's UID, so a bare `./build/muzaiten`, `make run`/`make smoke`, and `make dev` all open real or dev stores that are off-limits. Run with a private, isolated root and a private D-Bus session: `env QT_QPA_PLATFORM=offscreen MUZAITEN_STATE_ROOT="$PWD/agent-state" dbus-run-session -- ./build/muzaiten` (`agent-state/` is gitignored and outranks `MUZAITEN_DEV_STATE`). On the user's session bus an app or test instance registers an MPRIS player that appears in their desktop's media controls; `make test` runs its witnesses under a private `dbus-run-session`, and a test binary or probe run directly needs the same prefix. Test binaries draw offscreen whatever platform they inherit; `MUZAITEN_TEST_DISPLAY=1` keeps the inherited one, to watch a test draw. Need real data? **Copy** it in (`cp ~/.local/share/muzaiten/library.sqlite agent-state/data/`, likewise `state.sqlite`→`agent-state/state/`, `artwork.sqlite`→`agent-state/cache/`), never open in place.

# Release documentation and tags

- Record every notable user-facing change in `CHANGELOG.md` under **Unreleased**
  before creating a release tag. Treat it as the canonical detailed change
  record; release pages should instead summarize highlights, distribution
  assets/checksums, upgrade notes, and link to the matching changelog section.
- Entries through 2026.06.20 are reconstructed development milestones from the
  `master` log, not corresponding upstream releases or date-version tags.
- Check whether README already describes a released behavior; update it only
  when its user-facing documentation is stale or incomplete.
- Create an annotated tag only on the clean, tested release commit. Use the UTC
  date as unpadded PEP 440 `YYYY.M.D`; for another release on that date, inspect existing tags
  and use the next iteration (`YYYY.M.D.1`, then `.2`, and so on). This
  suffix is a release iteration, never a commit count; do not derive release
  tags from the application's `a0.devN+g<sha>` development identifier. Native
  builds and packaging share `tools/version.py`. Preserve published historical
  tags and references.

# Documentation

- `README.md` is a front page: what the app is, install, quick orientation,
  and a docs index. Keep it concise and inviting — depth belongs in `docs/`.
- `docs/` holds the guides (search, radio, playlists, controls, cli,
  state-and-paths, data-safety, features-schema, distribution). When a
  change alters user-facing behavior, update the matching guide in the same
  slice — the same rule as the changelog, and the two complement each
  other: the changelog says what changed, the guides describe the current
  behavior.
- Menu paths, key tables, and CLI verbs quoted in README/docs must match
  the shipped UI exactly; treat a stale doc as a bug, not a nice-to-have.

# UI copy style

- Em-dashes are long-form-prose punctuation, and reaching for them everywhere
  is an LLM tell. Never put them in UI copy (status messages, tooltips,
  headers, menu labels, dialog text, CLI errors); rewrite with a colon,
  comma, period, semicolon, or parentheses. The literal "—" survives only
  where it is functional: the empty-value placeholder in tables and the
  import-format separator tokens. Prose surfaces (docs/, CHANGELOG.md, code
  comments) may keep an em-dash where it genuinely earns its place.

# Boiling pond

- Proactive Mentorship: When answering questions or implementing code, do not just answer literally. If you spot a fragile pattern (like hardcoded variables or string manipulation for IPs/paths), proactively suggest a more robust, idiomatic, or native tool/filter that achieves the goal safely.

- Assume Growth Mindset: Treat technical queries as a desire to learn the best way, not just "any way that works". If the user's implementation implies unfamiliarity with advanced ecosystem tools, introduce those tools constructively with brief, high-utility examples.
