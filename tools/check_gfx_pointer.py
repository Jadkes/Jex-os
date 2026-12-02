#!/usr/bin/env python3
"""Verify the PS/2 pointer in a QEMU screendump of the graphics selftest.

The kernel draws a 12x16 bitmap at the clipped pointer position: a white
outline over a black core so the icon stays visible on both light and dark
content.  This checks that every bitmap cell is painted as specified, or that
a previous position no longer shows the icon when the ``absent`` argument is
given.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_gfx_ppm import EXPECTED_HEIGHT, EXPECTED_WIDTH, close, pixel_at, read_ppm  # noqa: E402

POINTER_W = 12
POINTER_H = 16
WHITE = (255, 255, 255)
BLACK = (0, 0, 0)

# Keep in sync with cursor_arrow in src/drivers/mouse.c.
ARROW = [
    "W...........",
    "WW..........",
    "WBW.........",
    "WBBW........",
    "WBBBW.......",
    "WBBBBW......",
    "WBBBBBW.....",
    "WBBBBBBW....",
    "WBBBBBBBW...",
    "WBBBBBBBBW..",
    "WBBBBBBBBBW.",
    "WBBBBBBW....",
    "WBBW.BBW....",
    "WBW...BBW...",
    "WW....BBW...",
    "W......WW...",
]


def icon_matches(pixels, width, x, y):
    """True when the arrow's white outline and black core are both present."""
    for row, line in enumerate(ARROW):
        for col, cell in enumerate(line):
            actual = pixel_at(pixels, width, x + col, y + row)
            if cell == "W" and not close(actual, WHITE):
                return False
            if cell == "B" and not close(actual, BLACK):
                return False
    return True


def main():
    if len(sys.argv) not in (4, 5):
        print("usage: check_gfx_pointer.py <ppm> <x> <y> [absent]",
              file=sys.stderr)
        return 2

    ppm, x_text, y_text = sys.argv[1:4]
    mode = sys.argv[4] if len(sys.argv) == 5 else "present"
    if mode not in ("present", "absent"):
        print(f"gfx-pointer: FAIL bad mode {mode}", file=sys.stderr)
        return 2

    x, y = int(x_text), int(y_text)
    width, height, pixels = read_ppm(ppm)
    if width != EXPECTED_WIDTH or height != EXPECTED_HEIGHT:
        print(f"gfx-pointer: FAIL resolution {width}x{height}")
        return 1

    if x < 0 or y < 0 or x + POINTER_W > width or y + POINTER_H > height:
        print(f"gfx-pointer: FAIL pointer at ({x},{y}) outside framebuffer")
        return 1

    if mode == "present":
        if icon_matches(pixels, width, x, y):
            print(f"gfx-pointer: icon at ({x},{y}) ok")
            return 0
        print(f"gfx-pointer: FAIL icon at ({x},{y}) missing or wrong")
        return 1

    if not icon_matches(pixels, width, x, y):
        print(f"gfx-pointer: old icon at ({x},{y}) restored ok")
        return 0
    print(f"gfx-pointer: FAIL old icon at ({x},{y}) still drawn")
    return 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"gfx-pointer: FAIL {error}", file=sys.stderr)
        sys.exit(1)
