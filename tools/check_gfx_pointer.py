#!/usr/bin/env python3
"""Verify the PS/2 pointer in a QEMU screendump of the graphics selftest.

The kernel draws a 12x16 white outline at the clipped pointer position.  This
checks the outline corners, or that a previous position was restored when the
``absent`` argument is given.
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_gfx_ppm import EXPECTED_HEIGHT, EXPECTED_WIDTH, close, pixel_at, read_ppm  # noqa: E402

POINTER_W = 12
POINTER_H = 16
WHITE = (255, 255, 255)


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

    corners = [
        (x, y),
        (x + POINTER_W - 1, y),
        (x, y + POINTER_H - 1),
        (x + POINTER_W - 1, y + POINTER_H - 1),
    ]
    if any(cx >= width or cy >= height for cx, cy in corners):
        print(f"gfx-pointer: FAIL pointer at ({x},{y}) outside framebuffer")
        return 1

    white_corners = [close(pixel_at(pixels, width, cx, cy), WHITE)
                     for cx, cy in corners]
    if mode == "present":
        if all(white_corners):
            print(f"gfx-pointer: outline at ({x},{y}) ok")
            return 0
        print(f"gfx-pointer: FAIL outline at ({x},{y}) got {white_corners}")
        return 1

    if not any(white_corners):
        print(f"gfx-pointer: old outline at ({x},{y}) restored ok")
        return 0
    print(f"gfx-pointer: FAIL old outline at ({x},{y}) still drawn")
    return 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"gfx-pointer: FAIL {error}", file=sys.stderr)
        sys.exit(1)
