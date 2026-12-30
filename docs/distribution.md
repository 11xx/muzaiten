## Installing from source (local)

`make install` is **user-space by default**: with no `PREFIX` it installs into
`~/.local`, so a normal install needs no root.

```sh
make build CMAKE_BUILD_TYPE=Release
make install                  # -> ~/.local (no sudo)
sudo make install PREFIX=/usr # system-wide instead

make uninstall                # reverse the last install
```

For a manual upgrade from a Widgets build, use its original install manifest
to uninstall before replacing it. A fresh V2 install omits the old desktop
executable. An existing copy left in the prefix is ignored by the launcher.
Package-managed upgrades follow the package manager's file list.

`make uninstall` deletes exactly the files the last `make install` recorded in
`<BUILD_DIR>/install_manifest.txt`. Because that manifest stores absolute paths,
uninstall is **prefix-agnostic** — it cleans whichever prefix you installed into,
whether the `~/.local` default or a custom `PREFIX` (use `sudo` for a system
prefix). Only files are removed, never the shared directories
(`share/applications`, `icons/hicolor`, …) that other packages also populate.
Distro packages do not use this path: they stage into `$pkgdir`/`DESTDIR` and let
the package manager own removal.
