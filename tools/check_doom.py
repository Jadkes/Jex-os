#!/usr/bin/env python3
"""Verify the JexOS Doom screendumps: attract mode and pause menu.

Usage: check_doom.py game|menu <screendump.ppm>

The game is drawn at Doom's native 320x200 and expanded 2x into the top of
the 640x480 LFB, so every sample below is expressed in screen pixels and
stays clear of the letterbox bars.
"""

import sys

from check_gfx_ppm import pixel_at, read_ppm

WIDTH = 640
HEIGHT = 480

# Doom only occupies 640x400, vertically centred.
TOP = 40
BOTTOM = 440


def count(pixels, width, x0, y0, x1, y1, predicate):
    return sum(1 for y in range(y0, y1)
               for x in range(x0, x1)
               if predicate(pixel_at(pixels, width, x, y)))


def is_red(pixel):
    red, green, blue = pixel
    return red > 120 and green < 80 and blue < 80


def is_logo_yellow(pixel):
    red, green, blue = pixel
    return red > 200 and green > 180 and blue < 130


def check_game(pixels, width):
    """A rendered frame: full-colour view plus the red status-bar digits."""
    failures = 0

    distinct = len(set(pixels))
    if distinct < 24:
        print(f"doom: FAIL only {distinct} distinct colours")
        failures += 1
    else:
        print(f"doom: colours      ok ({distinct})")

    nonblack = count(pixels, width, 0, TOP, WIDTH, BOTTOM,
                     lambda p: p != (0, 0, 0))
    area = WIDTH * (BOTTOM - TOP)
    if nonblack * 4 < area:
        print(f"doom: FAIL only {nonblack}/{area} non-black pixels")
        failures += 1
    else:
        print(f"doom: coverage     ok ({100 * nonblack // area}%)")

    # AMMO/HEALTH/ARMOR digits are red wherever the demo happens to be.
    red = count(pixels, width, 0, TOP, WIDTH, BOTTOM, is_red)
    if red < 300:
        print(f"doom: FAIL only {red} status red pixels")
        failures += 1
    else:
        print(f"doom: status bar   ok ({red} red pixels)")

    return failures


def check_menu(pixels, width):
    """Pause menu: the DOOM banner sits above the red item list."""
    failures = 0
    # Banner occupies roughly x=250..390, y=58..145 on screen.
    yellow = count(pixels, width, 240, 60, 400, 150, is_logo_yellow)
    if yellow < 200:
        print(f"doom: FAIL menu banner missing ({yellow} yellow pixels)")
        failures += 1
    else:
        print(f"doom: menu banner  ok ({yellow} yellow pixels)")

    # "New Game" .. "Quit Game" are red; the frozen game behind them has far
    # less red in this band.
    red = count(pixels, width, 190, 170, 420, 350, is_red)
    if red < 8000:
        print(f"doom: FAIL menu items missing ({red} red pixels)")
        failures += 1
    else:
        print(f"doom: menu items   ok ({red} red pixels)")

    return failures


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ("game", "menu"):
        print("usage: check_doom.py game|menu <screendump.ppm>", file=sys.stderr)
        return 2

    mode, path = sys.argv[1], sys.argv[2]
    width, height, pixels = read_ppm(path)
    if (width, height) != (WIDTH, HEIGHT):
        print(f"doom: FAIL resolution {width}x{height}, "
              f"expected {WIDTH}x{HEIGHT}")
        return 1

    failures = check_game(pixels, width) if mode == "game" \
        else check_menu(pixels, width)

    if failures:
        print(f"doom: FAIL ({mode})")
        return 1
    print(f"doom: {mode} PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"doom: FAIL {error}", file=sys.stderr)
        sys.exit(1)
