#!/usr/bin/env python3
"""Verify the QEMU screendump of the framebuffer text console.

The gfx shell flavor clears the selftest pattern and draws text through the
framebuffer backend.  This checks for rendered glyphs in the console colours,
not just that the framebuffer is mapped.
"""

import sys

from check_gfx_ppm import read_ppm, pixel_at

EXPECTED_WIDTH = 640
EXPECTED_HEIGHT = 480
TEXT_BOTTOM = 400           # 25 rows * 16 px; the rest of the screen is unused
LIGHT_GREEN = (85, 255, 85) # default terminal foreground


def main():
    if len(sys.argv) != 2:
        print("usage: check_gfx_console.py <screendump.ppm>", file=sys.stderr)
        return 2

    width, height, pixels = read_ppm(sys.argv[1])
    if width != EXPECTED_WIDTH or height != EXPECTED_HEIGHT:
        print(f"gfx-console: FAIL resolution {width}x{height}")
        return 1

    failures = 0
    green_count = 0
    rows_with_text = 0

    for y in range(TEXT_BOTTOM):
        row_has_text = False
        for x in range(width):
            color = pixel_at(pixels, width, x, y)
            if color == LIGHT_GREEN:
                green_count += 1
            if color != (0, 0, 0):
                row_has_text = True
        if row_has_text:
            rows_with_text += 1

    if green_count < 100:
        print(f"gfx-console: FAIL only {green_count} terminal-colour pixels")
        failures += 1
    else:
        print(f"gfx-console: terminal-colour pixels ok ({green_count})")

    if rows_with_text < 16:
        print(f"gfx-console: FAIL text in only {rows_with_text} scanlines")
        failures += 1
    else:
        print(f"gfx-console: text scanlines ok ({rows_with_text})")

    # The console must have replaced the selftest bars.
    bar_x = [10, 223, 436]
    for x in bar_x:
        color = pixel_at(pixels, width, x, 10)
        if color != (0, 0, 0):
            print(f"gfx-console: FAIL selftest bar still at ({x},10): {color}")
            failures += 1
    if not failures:
        print("gfx-console: selftest pattern cleared ok")

    if failures:
        print(f"gfx-console: FAIL ({failures} check(s))")
        return 1
    print("gfx-console: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"gfx-console: FAIL {error}", file=sys.stderr)
        sys.exit(1)
