#!/usr/bin/env python3
"""Verify that a QEMU screendump is a VGA text console, not LFB colour bars."""

import sys

from check_gfx_ppm import pixel_at, read_ppm

MIN_WIDTH = 640
MIN_HEIGHT = 400
BAR_COLORS = ((255, 0, 0), (0, 255, 0), (0, 0, 255))
MAX_BAR_PIXELS = 1000


def main():
    if len(sys.argv) != 3:
        print("usage: check_gfx_text_mode.py <screendump.ppm> <label>",
              file=sys.stderr)
        return 2

    path, label = sys.argv[1], sys.argv[2]
    width, height, pixels = read_ppm(path)
    if width < MIN_WIDTH or height < MIN_HEIGHT:
        print(f"gfx-text[{label}]: FAIL resolution {width}x{height}")
        return 1

    failures = 0
    nonblack = 0
    rows_with_text = 0
    bar_counts = [0, 0, 0]
    text_bottom = min(height, 400)

    for y in range(text_bottom):
        row_has_text = False
        for x in range(width):
            color = pixel_at(pixels, width, x, y)
            if color != (0, 0, 0):
                nonblack += 1
                row_has_text = True
            for index, bar_color in enumerate(BAR_COLORS):
                if color == bar_color:
                    bar_counts[index] += 1
        if row_has_text:
            rows_with_text += 1

    if nonblack < 200:
        print(f"gfx-text[{label}]: FAIL only {nonblack} non-black pixels")
        failures += 1
    else:
        print(f"gfx-text[{label}]: text pixels ok ({nonblack})")

    if rows_with_text < 8:
        print(f"gfx-text[{label}]: FAIL text in only {rows_with_text} scanlines")
        failures += 1
    else:
        print(f"gfx-text[{label}]: text scanlines ok ({rows_with_text})")

    for name, count in zip(("red", "green", "blue"), bar_counts):
        if count > MAX_BAR_PIXELS:
            print(f"gfx-text[{label}]: FAIL {name} LFB bar present ({count} px)")
            failures += 1
    if not failures:
        print(f"gfx-text[{label}]: no LFB colour bars")

    if failures:
        print(f"gfx-text[{label}]: FAIL ({failures} check(s))")
        return 1
    print(f"gfx-text[{label}]: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"gfx-text: FAIL {error}", file=sys.stderr)
        sys.exit(1)
