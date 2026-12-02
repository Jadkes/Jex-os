#!/usr/bin/env python3
"""Verify the QEMU screendump of the JexOS graphics self-test.

The kernel draws three vertical bars (red, green, blue) and a white square
in the middle.  This checks the same four points the kernel checks, but
through QEMU's display output rather than the mapped framebuffer.
"""

import sys

EXPECTED_WIDTH = 640
EXPECTED_HEIGHT = 480
TOLERANCE = 8


def read_ppm(path):
    """Return (width, height, rgb_bytes) from a binary P6 PPM."""
    with open(path, "rb") as f:
        data = f.read()

    tokens = []
    index = 0
    while len(tokens) < 4:
        while index < len(data) and data[index] in b" \t\r\n":
            index += 1
        if index < len(data) and data[index:index + 1] == b"#":
            while index < len(data) and data[index] not in b"\r\n":
                index += 1
            continue
        start = index
        while index < len(data) and data[index] not in b" \t\r\n":
            index += 1
        if start == index:
            raise ValueError("truncated PPM header")
        tokens.append(data[start:index])

    if tokens[0] != b"P6":
        raise ValueError("not a binary PPM (expected P6)")

    width = int(tokens[1])
    height = int(tokens[2])
    maxval = int(tokens[3])
    if maxval != 255:
        raise ValueError(f"unsupported PPM maxval {maxval}")

    # Exactly one whitespace byte follows the maxval token.
    index += 1
    expected = width * height * 3
    pixels = data[index:index + expected]
    if len(pixels) != expected:
        raise ValueError(f"short pixel data: {len(pixels)} != {expected}")
    return width, height, pixels


def pixel_at(pixels, width, x, y):
    offset = (y * width + x) * 3
    return tuple(pixels[offset:offset + 3])


def close(actual, expected):
    return all(abs(a - e) <= TOLERANCE for a, e in zip(actual, expected))


def main():
    if len(sys.argv) != 2:
        print("usage: check_gfx_ppm.py <screendump.ppm>", file=sys.stderr)
        return 2

    width, height, pixels = read_ppm(sys.argv[1])
    if width != EXPECTED_WIDTH or height != EXPECTED_HEIGHT:
        print(f"gfx-shot: FAIL resolution {width}x{height}, "
              f"expected {EXPECTED_WIDTH}x{EXPECTED_HEIGHT}")
        return 1

    third = width // 3
    checks = [
        ("red", 10, 10, (255, 0, 0)),
        ("green", third + 10, 10, (0, 255, 0)),
        ("blue", 2 * third + 10, 10, (0, 0, 255)),
        # The 16x16 white square is centred, and the 12x16 pointer is parked
        # on top of it.  Sample the square's left edge instead of its middle,
        # which the pointer's black core covers.
        ("white", width // 2 - 8, height // 2, (255, 255, 255)),
    ]

    failures = 0
    for name, x, y, expected in checks:
        actual = pixel_at(pixels, width, x, y)
        if close(actual, expected):
            print(f"gfx-shot: {name:5s} at ({x},{y}) ok {actual}")
        else:
            print(f"gfx-shot: {name:5s} at ({x},{y}) FAIL "
                  f"expected {expected}, got {actual}")
            failures += 1

    if failures:
        print(f"gfx-shot: FAIL ({failures}/{len(checks)} pixels)")
        return 1

    print(f"gfx-shot: PASS ({len(checks)}/{len(checks)} pixels)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"gfx-shot: FAIL {error}", file=sys.stderr)
        sys.exit(1)
