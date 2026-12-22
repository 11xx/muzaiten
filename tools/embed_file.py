#!/usr/bin/env python3
"""Generate a C++ translation unit embedding a file as a byte span."""

import pathlib
import sys


def main() -> int:
    if len(sys.argv) != 5:
        sys.stderr.write("usage: embed_file.py <input> <output> <namespace> <symbol>\n")
        return 2

    input_path = pathlib.Path(sys.argv[1])
    output_path = pathlib.Path(sys.argv[2])
    namespace_name = sys.argv[3]
    symbol_name = sys.argv[4]

    data = input_path.read_bytes()
    output_path.parent.mkdir(parents=True, exist_ok=True)

    lines = [
        "#include <cstdint>",
        "#include <span>",
        "",
        f"namespace {namespace_name} {{",
        "",
        "namespace {",
        "constexpr uint8_t kEmbeddedBytes[] = {",
    ]

    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        hex_vals = ", ".join(f"0x{b:02x}u" for b in chunk)
        lines.append(f"    {hex_vals},")

    lines.extend([
        "};",
        "} // namespace",
        "",
        f"std::span<const uint8_t> {symbol_name}() noexcept",
        "{",
        "    return kEmbeddedBytes;",
        "}",
        "",
        f"}} // namespace {namespace_name}",
        "",
    ])

    rendered = "\n".join(lines)
    if output_path.exists() and output_path.read_text(encoding="utf-8") == rendered:
        return 0
    output_path.write_text(rendered, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
