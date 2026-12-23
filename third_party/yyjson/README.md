# yyjson

Vendored upstream release of [yyjson](https://github.com/ibireme/yyjson), an
RFC 8259 compliant JSON reader written in ANSI C.

- Version: `0.13.0`
- Upstream commit: `6447536015f3d600f3d65323b10976103b337ca7`
- License: MIT (see `LICENSE`)
- Files: `yyjson.h`, `yyjson.c`, `LICENSE` (unmodified upstream release files)

Used privately by `muzaiten_native` (`src/native/Json.cpp`) as the strict UTF-8
JSON parser backend for `muzaiten::native::Json`.
