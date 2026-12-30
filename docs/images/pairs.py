"""Draw the README search examples with Noto Sans, Noto Sans CJK, Noto Sans Thai and rsvg-convert."""

from pathlib import Path
import subprocess
from xml.sax.saxutils import escape

ROOT = Path(__file__).resolve().parent
ROWS = (
    ("guo qian shan", "過千山", "Noto Sans CJK TC"),
    ("sanshin no hana", "三線の花", "Noto Sans CJK JP"),
    ("ak dan chil", "악단광칠", "Noto Sans CJK KR"),
    ("lao duang duean", "ลาวดวงเดือน", "Noto Sans Thai"),
    ("milo mou kokkino", "Μήλο μου κόκκινο", "Noto Sans"),
    ("ne lamai kalinu", "Не ламай калину", "Noto Sans"),
)
# Ink, secondary ink and the moon in the corresponding window illustration.
PALETTE = {
    "dark": ("#e6edf3", "#b0bac6", "#ffcf6b"),
    "light": ("#1f2328", "#505964", "#f2653a"),
}


def draw(theme, narrow):
    ink, secondary, moon = PALETTE[theme]
    width, step, axis, gap, small, large = (
        (390, 34, 166, 21, 15, 21) if narrow else (840, 45, 365, 39, 22, 30)
    )
    height = step * len(ROWS) + 10
    parts = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
             f'viewBox="0 0 {width} {height}">']
    for index, (query, title, font) in enumerate(ROWS):
        y = 5 + (index + 0.5) * step
        size = large + (2 if font != "Noto Sans" else 0)
        parts.append(
            f'<text x="{axis - gap}" y="{y + small * .34}" text-anchor="end" '
            f'font-family="Noto Sans" font-size="{small}" font-weight="500" '
            f'fill="{secondary}">{escape(query)}</text>'
        )
        parts.append(
            f'<path transform="translate({axis} {y}) scale({.72 if narrow else 1})" '
            f'd="M-12 0H11M5 -6L11 0 5 6" stroke="{moon}" stroke-width="2.4" '
            'stroke-linejoin="round" stroke-linecap="round" fill="none"/>'
        )
        parts.append(
            f'<text x="{axis + gap}" y="{y + size * .35}" font-family="{font}" '
            f'font-size="{size}" font-weight="700" fill="{ink}">{escape(title)}</text>'
        )
    parts.append("</svg>")
    svg = subprocess.check_output(["rsvg-convert", "-f", "svg"], input="".join(parts).encode())
    if b"<text" in svg or b"<path" not in svg:
        raise ValueError("Expected outlined glyphs")
    name = "pairs-narrow" if narrow else "pairs"
    (ROOT / f"{name}-{theme}.svg").write_bytes(svg)


if __name__ == "__main__":
    for theme in PALETTE:
        draw(theme, False)
        draw(theme, True)
