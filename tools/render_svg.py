#!/usr/bin/env python3
"""Render an SVG to PNG so it can be viewed or checked.

Usage:
    ~/.local/share/svg-render/venv/bin/python tools/render_svg.py IN.svg [OUT.png] [--scale N]

If OUT.png isn't given, the PNG goes to $XDG_RUNTIME_DIR/svg-render/<name>.png
(outside the repo). The script prints the output path and the image size.

One-time setup:
    python3 -m venv ~/.local/share/svg-render/venv
    ~/.local/share/svg-render/venv/bin/pip install cairosvg
"""
import argparse
import os
import sys
from pathlib import Path

try:
    import cairosvg
except ImportError:
    sys.exit("cairosvg not found: run this with ~/.local/share/svg-render/venv/bin/python (see the setup steps in this file)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("svg", type=Path)
    ap.add_argument("png", type=Path, nargs="?")
    ap.add_argument("--scale", type=float, default=1.0, help="output scale factor (default 1)")
    args = ap.parse_args()

    if not args.svg.is_file():
        sys.exit(f"not found: {args.svg}")

    out = args.png
    if out is None:
        base = Path(os.environ.get("XDG_RUNTIME_DIR") or Path.home() / ".cache") / "svg-render"
        base.mkdir(parents=True, exist_ok=True)
        out = base / (args.svg.stem + ".png")

    cairosvg.svg2png(url=str(args.svg), write_to=str(out), scale=args.scale, background_color="white")

    # PNG width/height live at bytes 16-24 of the IHDR chunk.
    with open(out, "rb") as f:
        head = f.read(24)
    w, h = int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big")
    print(f"{out}  ({w}x{h})")


if __name__ == "__main__":
    main()
