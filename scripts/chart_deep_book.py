#!/usr/bin/env python3
"""Draws docs/deep-book-{light,dark}.svg from docs/deep-book.txt (scripts/record_deep_book.sh)."""
import math, re
from pathlib import Path

DOCS = Path(__file__).resolve().parent.parent / "docs"
THEMES = {"light": {"ink": "#1f2328", "muted": "#59636e", "grid": "#d1d9e0", "before": "#b3261e", "after": "#1955a5"},
          "dark":  {"ink": "#f0f6fc", "muted": "#9198a1", "grid": "#3d444d", "before": "#ff7b72", "after": "#79b8ff"}}
W, H, L, R, T, B = 800, 400, 76, 140, 64, 46


def read(section: str) -> dict[str, int]:
    """Places from the best price -> ns per add + cancel at a new price."""
    part = (DOCS / "deep-book.txt").read_text().split(f"== {section}\n", 1)[1].split("\n== ", 1)[0]
    return {f"{int(a):,} to {int(b):,}": int(v) for a, b, v in re.findall(r"^ *(\d+) to (\d+) +\d+ +(\d+)$", part, re.M)}


def draw(c: dict, before: dict, after: dict) -> str:
    places = list(after)
    assert list(before) == places and len(places) > 2, "both runs must cover the same places"
    lo, hi = 1.5, 4.1                                        # log10 of about 30 ns and 12 us
    x = lambda p: L + 30 + (W - L - R - 30) * places.index(p) / (len(places) - 1)
    y = lambda v: T + (H - T - B) * (hi - math.log10(v)) / (hi - lo)
    t = lambda px, py, s, size, fill, anchor="start", weight=400: (
        f'<text x="{px:.1f}" y="{py:.1f}" font-size="{size}" fill="{fill}" text-anchor="{anchor}" font-weight="{weight}">{s}</text>')
    out = [t(0, 20, "Add and cancel an order at a new price", 18, c["ink"], weight=600),
           t(0, 42, "A book with 5,000 price levels, as AAPL has. Each gridline is 10 times the one below.", 14, c["muted"])]
    for v, name in ((100, "100 ns"), (1000, "1 µs"), (10000, "10 µs")):
        out += [f'<line x1="{L}" x2="{W - R}" y1="{y(v):.1f}" y2="{y(v):.1f}" stroke="{c["grid"]}"/>',
                t(L - 10, y(v) + 5, name, 14, c["muted"], "end")]
    for p in places:
        out.append(t(x(p), H - 20, p, 13, c["muted"], "middle"))
    out.append(t((L + W - R) / 2, H - 2, "price levels away from the best price", 14, c["muted"], "middle"))
    for name, data in (("before", before), ("after", after)):
        pts = " ".join(f"{x(p):.1f},{y(data[p]):.1f}" for p in places)
        out.append(f'<polyline points="{pts}" fill="none" stroke="{c[name]}" stroke-width="2.5" stroke-linejoin="round"/>')
        for p in places:
            out += [f'<circle cx="{x(p):.1f}" cy="{y(data[p]):.1f}" r="4" fill="{c[name]}"/>',
                    t(x(p), y(data[p]) - 12, f"{data[p]:,}", 14, c["ink"], "middle", 600)]
        out.append(t(x(places[-1]) + 30, y(data[places[-1]]) + 5, f"{name} (ns)", 15, c["muted"]))
    font = "-apple-system, 'Segoe UI', Helvetica, Arial, sans-serif"
    return f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" font-family="{font}">{"".join(out)}</svg>\n'


if __name__ == "__main__":
    old, new = read("before"), read("after")
    for theme, colors in THEMES.items():
        (DOCS / f"deep-book-{theme}.svg").write_text(draw(colors, old, new))
