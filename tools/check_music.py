#!/usr/bin/env python3
"""Verify music-player screendumps: list, selection, panel and progress bar.

Usage: check_music.py paused|stopped <screendump.ppm> <selected-row>

The paused shot is taken after a real seek to the middle of the track, so the
green fill proves the player's reported position reached the UI.  The stopped
shot proves Stop rewinds the bar as well as halting audio.  The row comes from
the caller because the image may hold any number of real tracks; the harness
reads it from the app's sorted track list.
"""

import sys

from check_gfx_ppm import pixel_at, read_ppm

WIDTH = 640
HEIGHT = 480

TITLE = (64, 80, 96)
WINDOW = (48, 56, 64)
FIELD = (255, 255, 255)
HIGHLIGHT = (0, 0, 128)
PROGRESS = (64, 176, 96)

# Layout mirrors src/apps/music.c.
LIST_X, LIST_Y, LIST_W, LIST_H = 12, 52, 356, 372
PANEL_X, PANEL_Y, PANEL_W = 380, 52, 248
BAR_X, BAR_Y, BAR_W, BAR_H = 392, 168, 224, 18
ROW_H, LIST_PAD = 26, 4


def count_color(pixels, width, x0, y0, x1, y1, color):
    return sum(pixel_at(pixels, width, x, y) == color
               for y in range(y0, y1) for x in range(x0, x1))


def check_point(pixels, width, label, x, y, expected, failures):
    actual = pixel_at(pixels, width, x, y)
    if actual != expected:
        print(f"music: FAIL {label} at ({x},{y}) = {actual}, "
              f"expected {expected}")
        return failures + 1
    print(f"music: {label:<14} ok {actual}")
    return failures


def check_common(pixels, mode, selected_row):
    failures = 0
    failures = check_point(pixels, WIDTH, "header", 5, 5, TITLE, failures)
    # Bottom padding of the list, below every possible row, so the sample
    # stays blank whatever the image holds.
    failures = check_point(pixels, WIDTH, "list-pad", 200, LIST_Y + LIST_H - 3,
                           FIELD, failures)
    failures = check_point(pixels, WIDTH, "panel", 600, 230, WINDOW, failures)

    # The selected row is filled with the highlight colour; x=30 lands in the
    # gap between the play marker and the first filename glyph.
    row_top = LIST_Y + LIST_PAD + selected_row * ROW_H
    failures = check_point(pixels, WIDTH, "selection", 30, row_top + 13,
                           HIGHLIGHT, failures)

    title_pixels = count_color(pixels, WIDTH, 0, 8, 220, 30, (255, 255, 255))
    if title_pixels < 20:
        print(f"music: FAIL {mode} header text only {title_pixels} pixels")
        failures += 1
    else:
        print(f"music: header-text    ok ({title_pixels} pixels)")

    state_pixels = count_color(pixels, WIDTH, PANEL_X + 12, PANEL_Y + 60,
                               PANEL_X + PANEL_W - 12, PANEL_Y + 78,
                               (255, 255, 255))
    if state_pixels < 20:
        print(f"music: FAIL {mode} state text only {state_pixels} pixels")
        failures += 1
    else:
        print(f"music: state-text     ok ({state_pixels} pixels)")

    return failures


def check_paused(pixels, selected_row):
    failures = check_common(pixels, "paused", selected_row)
    fill = count_color(pixels, WIDTH, BAR_X, BAR_Y, BAR_X + BAR_W,
                       BAR_Y + BAR_H, PROGRESS)
    if fill < 500:
        print(f"music: FAIL paused progress fill only {fill} pixels")
        failures += 1
    elif fill > BAR_W * (BAR_H - 4):
        print(f"music: FAIL paused progress overfilled ({fill} pixels)")
        failures += 1
    else:
        print(f"music: progress       ok ({fill} pixels)")
    return failures


def check_stopped(pixels, selected_row):
    failures = check_common(pixels, "stopped", selected_row)
    fill = count_color(pixels, WIDTH, BAR_X, BAR_Y, BAR_X + BAR_W,
                       BAR_Y + BAR_H, PROGRESS)
    if fill > 100:
        print(f"music: FAIL stopped progress still {fill} pixels")
        failures += 1
    else:
        print(f"music: progress       ok ({fill} pixels)")
    return failures


def main():
    if len(sys.argv) != 4 or sys.argv[1] not in ("paused", "stopped"):
        print("usage: check_music.py paused|stopped <screendump.ppm> "
              "<selected-row>", file=sys.stderr)
        return 2

    mode, path = sys.argv[1], sys.argv[2]
    try:
        selected_row = int(sys.argv[3])
    except ValueError:
        print(f"music: FAIL bad row {sys.argv[3]!r}", file=sys.stderr)
        return 2
    if selected_row < 0:
        print(f"music: FAIL bad row {selected_row}", file=sys.stderr)
        return 2

    width, height, pixels = read_ppm(path)
    if width != WIDTH or height != HEIGHT:
        print(f"music: FAIL {mode} resolution {width}x{height}")
        return 1

    failures = (check_paused(pixels, selected_row) if mode == "paused"
                else check_stopped(pixels, selected_row))
    if failures:
        print(f"music: FAIL ({failures} check(s))")
        return 1
    print(f"music: {mode} PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as error:
        print(f"music: FAIL {error}", file=sys.stderr)
        sys.exit(1)
