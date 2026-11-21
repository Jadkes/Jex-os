#!/usr/bin/env python3
"""Verify that a framebuffer-console screendump shows scrolled `help` output.

The startup console check only proves that glyphs render.  This one drives the
shell's `help` command far enough to scroll the screen, then decodes the
screendump with the same 8x16 font the kernel uses and checks that lines are
appended cleanly instead of being redrawn over old text.
"""

import re
import sys

from check_gfx_ppm import read_ppm, pixel_at

WIDTH = 640
HEIGHT = 480
CELL_W = 8
CELL_H = 16
ROWS = 25
FONT_PATH = "src/include/gfx_font.h"


def load_font():
    """Return the 95 printable-ASCII glyphs from the C font header."""
    with open(FONT_PATH, encoding="utf-8") as font_file:
        source = font_file.read()
    body = source.split("gfx_font_8x16[95][16]", 1)[1]
    glyphs = []
    for block in re.findall(r"\{([^{}]*)\}", body):
        rows = [int(value, 0) for value in
                re.findall(r"0x[0-9a-fA-F]+|\b\d+\b", block)]
        if len(rows) == CELL_H:
            glyphs.append(rows)
    return glyphs


def decode_cell(pixels, width, col, row, font):
    """Decode one 8x16 cell, returning its character or '?' if unreadable."""
    x0 = col * CELL_W
    y0 = row * CELL_H
    colors = [pixel_at(pixels, width, x0 + x, y0 + y)
              for y in range(CELL_H) for x in range(CELL_W)]
    nonblack = [color for color in colors if color != (0, 0, 0)]
    if not nonblack:
        return " "

    foreground = max(set(nonblack), key=nonblack.count)
    bits = []
    for y in range(CELL_H):
        byte = 0
        for x in range(CELL_W):
            if pixel_at(pixels, width, x0 + x, y0 + y) == foreground:
                byte |= 0x80 >> x
        bits.append(byte)

    best_score = -1
    best_char = "?"
    for index, glyph in enumerate(font):
        score = sum(a == b for a, b in zip(bits, glyph))
        if score > best_score:
            best_score = score
            best_char = chr(0x20 + index)
    return best_char if best_score >= 12 else "?"


def decode_screen(pixels, width, font):
    """Return 25 decoded text rows."""
    lines = []
    for row in range(ROWS):
        line = "".join(decode_cell(pixels, width, col, row, font)
                       for col in range(width // CELL_W))
        lines.append(line.rstrip())
    return lines


def main():
    if len(sys.argv) != 2:
        print("usage: check_gfx_console_help.py <screendump.ppm>", file=sys.stderr)
        return 2

    width, height, pixels = read_ppm(sys.argv[1])
    if width != WIDTH or height != HEIGHT:
        print(f"gfx-console-help: FAIL resolution {width}x{height}")
        return 1

    font = load_font()
    if len(font) != 95:
        print(f"gfx-console-help: FAIL font has {len(font)} glyphs")
        return 1
    lines = decode_screen(pixels, width, font)

    failures = 0
    if lines[0]:
        print(f"gfx-console-help: FAIL stale text above command: {lines[0]!r}")
        failures += 1
    if lines[1] != "JexOS:/$ help":
        print(f"gfx-console-help: FAIL command line: {lines[1]!r}")
        failures += 1
    if lines[2] != "Available commands:":
        print(f"gfx-console-help: FAIL first help line: {lines[2]!r}")
        failures += 1
    if "Show this help message" not in lines[3]:
        print(f"gfx-console-help: FAIL help detail line: {lines[3]!r}")
        failures += 1
    if lines[24] != "--- more (press key) ---":
        print(f"gfx-console-help: FAIL pager prompt: {lines[24]!r}")
        failures += 1

    if failures:
        print(f"gfx-console-help: FAIL ({failures} check(s))")
        return 1
    print("gfx-console-help: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"gfx-console-help: FAIL {error}", file=sys.stderr)
        sys.exit(1)
