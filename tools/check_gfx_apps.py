#!/usr/bin/env python3
"""Verify Phase-5 app screendumps: paint rendering and the widget gallery.

Usage: check_gfx_apps.py paint|demo <screendump.ppm>

The paint check also covers a real injected mouse stroke, so a passing run
proves input dispatch -> incremental canvas drawing -> LFB, not just that
the app painted once at startup.
"""

import sys

from check_gfx_ppm import pixel_at, read_ppm

WIDTH = 640
HEIGHT = 480

TOOLBAR = (48, 56, 64)
FACE = (192, 192, 192)
WHITE = (255, 255, 255)
RED = (255, 0, 0)
HIGHLIGHT = (0, 0, 128)
DESKTOP = (32, 64, 96)
TITLE = (64, 80, 96)
WINDOW = (48, 56, 64)
FIELD_FOCUS = (240, 240, 255)
BORDER = (0, 0, 0)


def count_color(pixels, width, x0, y0, x1, y1, color):
    return sum(pixel_at(pixels, width, x, y) == color
               for y in range(y0, y1) for x in range(x0, x1))


def check_point(pixels, width, label, x, y, expected, failures):
    actual = pixel_at(pixels, width, x, y)
    if actual != expected:
        print(f"gfx-apps: FAIL {label} at ({x},{y}) = {actual}, "
              f"expected {expected}")
        return failures + 1
    print(f"gfx-apps: {label:<14} ok {actual}")
    return failures


def check_paint(pixels):
    failures = 0
    failures = check_point(pixels, WIDTH, "toolbar", 5, 5, TOOLBAR, failures)
    failures = check_point(pixels, WIDTH, "canvas", 320, 300, WHITE, failures)
    failures = check_point(pixels, WIDTH, "swatch-red", 42, 30, RED, failures)
    failures = check_point(pixels, WIDTH, "selection", 38, 26, WHITE, failures)
    failures = check_point(pixels, WIDTH, "clear-face", 400, 25, FACE, failures)
    failures = check_point(pixels, WIDTH, "stroke-start", 100, 100, RED, failures)
    failures = check_point(pixels, WIDTH, "stroke-mid", 140, 130, RED, failures)
    failures = check_point(pixels, WIDTH, "off-stroke", 140, 150, WHITE, failures)

    title_pixels = count_color(pixels, WIDTH, 0, 0, 200, 22, WHITE)
    if title_pixels < 10:
        print(f"gfx-apps: FAIL paint title text only {title_pixels} pixels")
        failures += 1
    else:
        print(f"gfx-apps: title-text     ok ({title_pixels} pixels)")
    return failures


def check_paint_cleared(pixels):
    failures = 0
    failures = check_point(pixels, WIDTH, "toolbar", 5, 5, TOOLBAR, failures)
    failures = check_point(pixels, WIDTH, "cleared-start", 100, 100, WHITE,
                           failures)
    failures = check_point(pixels, WIDTH, "cleared-mid", 140, 130, WHITE,
                           failures)
    failures = check_point(pixels, WIDTH, "canvas", 320, 300, WHITE, failures)
    failures = check_point(pixels, WIDTH, "clear-face", 400, 25, FACE, failures)
    return failures


def check_demo(pixels):
    failures = 0
    failures = check_point(pixels, WIDTH, "desktop", 20, 20, DESKTOP, failures)
    failures = check_point(pixels, WIDTH, "title", 400, 65, TITLE, failures)
    failures = check_point(pixels, WIDTH, "window", 500, 350, WINDOW, failures)
    failures = check_point(pixels, WIDTH, "button", 100, 120, FACE, failures)
    failures = check_point(pixels, WIDTH, "field", 380, 120, FIELD_FOCUS,
                           failures)
    failures = check_point(pixels, WIDTH, "menu-bar", 100, 170, FACE, failures)
    failures = check_point(pixels, WIDTH, "menu-row", 100, 205, HIGHLIGHT,
                           failures)
    failures = check_point(pixels, WIDTH, "border", 60, 60, BORDER, failures)

    title_pixels = count_color(pixels, WIDTH, 60, 60, 580, 78, WHITE)
    if title_pixels < 20:
        print(f"gfx-apps: FAIL demo title text only {title_pixels} pixels")
        failures += 1
    else:
        print(f"gfx-apps: title-text     ok ({title_pixels} pixels)")
    return failures


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("paint", "paint-cleared",
                                                 "demo"):
        print("usage: check_gfx_apps.py paint|paint-cleared|demo "
              "<screendump.ppm>", file=sys.stderr)
        return 2

    mode, path = sys.argv[1], sys.argv[2]
    width, height, pixels = read_ppm(path)
    if width != WIDTH or height != HEIGHT:
        print(f"gfx-apps: FAIL {mode} resolution {width}x{height}")
        return 1

    if mode == "paint":
        failures = check_paint(pixels)
    elif mode == "paint-cleared":
        failures = check_paint_cleared(pixels)
    else:
        failures = check_demo(pixels)
    if failures:
        print(f"gfx-apps: FAIL ({failures} check(s))")
        return 1
    print(f"gfx-apps: {mode} PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"gfx-apps: FAIL {error}", file=sys.stderr)
        sys.exit(1)
