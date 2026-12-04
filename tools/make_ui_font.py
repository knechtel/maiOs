#!/usr/bin/env python3
"""Rasterize a TrueType font into the maiOS UI glyph format.

Each glyph for Latin-1 characters 32..255 takes 721 bytes: one advance byte
(pixels at a 24 px em) followed by a 24x30 alpha bitmap with the baseline at
row 23. This is the layout of assets/login-font.bin, which the desktop renders
with bilinear scaling to any size.

Usage: make_ui_font.py FONT.ttf OUTPUT.bin ADVANCE
Requires ImageMagick (magick)."""
import subprocess
import sys
import tempfile
from pathlib import Path

WIDTH, HEIGHT, EM, BASELINE = 24, 30, 24, 23


def glyph(font: str, character: str, work: Path) -> bytes:
    if character.isprintable() and character != " ":
        text = work / "glyph.txt"
        text.write_text(character, encoding="utf-8")
        return subprocess.run(
            ["magick", "-size", f"{WIDTH}x{HEIGHT}", "xc:black", "-font", font,
             "-pointsize", str(EM), "-fill", "white", "-annotate", f"+0+{BASELINE}",
             f"@{text}", "-depth", "8", "gray:-"],
            check=True, stdout=subprocess.PIPE).stdout
    return bytes(WIDTH * HEIGHT)


def main():
    font, output, advance = sys.argv[1], Path(sys.argv[2]), int(sys.argv[3])
    data = bytearray()
    with tempfile.TemporaryDirectory() as name:
        for code in range(32, 256):
            data.append(advance)
            data += glyph(font, chr(code), Path(name))
    output.write_bytes(data)


if __name__ == "__main__":
    main()
