#!/usr/bin/env python3
"""Verify the QEMU screendump of the libgfx widget demo.

The kernel draws a desktop with one window, a button, a focused text field
and an open menu.  Every coordinate and colour here comes from
``gfx_widgets_demo()`` in ``src/drivers/gfx_mode.c`` and the default theme in
``src/lib/libgfx_widgets.c``; keep the three in sync if the demo moves.
"""

import sys

sys.path.insert(0, "tools")
from check_gfx_ppm import close, pixel_at, read_ppm  # noqa: E402

EXPECTED_WIDTH = 640
EXPECTED_HEIGHT = 480

DESKTOP = (32, 64, 96)
WINDOW = (48, 56, 64)
TITLE = (64, 80, 96)
FACE = (192, 192, 192)
FIELD_FOCUS = (240, 240, 255)
HIGHLIGHT = (0, 0, 128)
BORDER = (0, 0, 0)


def main():
    if len(sys.argv) != 2:
        print("usage: check_libgfx_demo.py <screendump.ppm>", file=sys.stderr)
        return 2

    width, height, pixels = read_ppm(sys.argv[1])
    if width != EXPECTED_WIDTH or height != EXPECTED_HEIGHT:
        print(f"libgfx-demo: FAIL resolution {width}x{height}")
        return 1

    checks = [
        ("desktop", 5, 5, DESKTOP),
        ("title", 360, 65, TITLE),
        ("window", 460, 310, WINDOW),
        ("button", 85, 105, FACE),
        ("field", 370, 105, FIELD_FOCUS),
        ("menu-bar", 140, 155, FACE),
        ("menu-highlight", 140, 195, HIGHLIGHT),
        ("border", 60, 60, BORDER),
    ]

    failures = 0
    for name, x, y, expected in checks:
        actual = pixel_at(pixels, width, x, y)
        if close(actual, expected):
            print(f"libgfx-demo: {name:14s} ok {actual}")
        else:
            print(f"libgfx-demo: {name:14s} FAIL expected {expected}, "
                  f"got {actual}")
            failures += 1

    # The button label must actually be rasterized, not just a face rectangle.
    label_pixels = 0
    for y in range(107, 123):
        for x in range(125, 160):
            if close(pixel_at(pixels, width, x, y), BORDER):
                label_pixels += 1
    if label_pixels > 10:
        print(f"libgfx-demo: button-label   ok ({label_pixels} pixels)")
    else:
        print(f"libgfx-demo: button-label   FAIL ({label_pixels} pixels)")
        failures += 1

    # Text field contents sit left of the checked background point.
    text_pixels = 0
    for y in range(107, 123):
        for x in range(224, 268):
            if close(pixel_at(pixels, width, x, y), BORDER):
                text_pixels += 1
    if text_pixels > 10:
        print(f"libgfx-demo: field-text     ok ({text_pixels} pixels)")
    else:
        print(f"libgfx-demo: field-text     FAIL ({text_pixels} pixels)")
        failures += 1

    if failures:
        print(f"libgfx-demo: FAIL ({failures} check(s))")
        return 1

    print("libgfx-demo: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"libgfx-demo: FAIL {error}", file=sys.stderr)
        sys.exit(1)
