# muzaiten

The runtime uses C++26 and the desktop uses C11. Both are Qt-free.

- Never run against real or shared state. Use `tools/test-session` or a private `MUZAITEN_STATE_ROOT` and a private D-Bus session.
- Copy live stores with SQLite’s `.backup` command. Never use `cp` on a live database.
- Keep each checkout’s `build/` directory. Cap concurrent builds with `CMAKE_BUILD_PARALLEL_LEVEL`.
- Run the targeted tests for the affected area alongside `make test`.
- Commit user-facing behaviour changes with an entry under **Unreleased** in `CHANGELOG.md` and an update to the matching guide. Quoted labels and commands must match the app exactly.
- Sign release tags with the unpadded UTC date `YYYY.M.D`. Append `.1`, `.2` and so on for further releases that day. Never move a release tag.
