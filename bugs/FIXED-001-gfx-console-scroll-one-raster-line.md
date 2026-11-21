# FIXED-001 — framebuffer console scroll copied one raster line

Status: FIXED (visual confirmation still owed by user)
First seen: 2026-11-21
Commit: uncommitted at time of writing
Severity: wrong output / visible corruption
Subsystem: drivers/terminal.c, gfx framebuffer console

## Symptom

`help` output in `make run-gfx` did not append cleanly. It looked like text
was rewritten in place and corrupted the current or previous line; only one
line of output was legible. A headless capture after typing `help` showed the
pager prompt but badly mixed glyph rows.

## Reproduction

```sh
make run-gfx
# at the shell prompt: help
```

Headless equivalent now encoded in `make test-gfx-console`: boot the `gfx`
flavor, dismiss the logo pager, type `help`, capture a PPM, decode it with the
kernel's 8x16 font.

The startup capture alone did not catch it because it never scrolled far
enough after the shell prompt.

## Evidence

- Decoded the PPM with `src/include/gfx_font.h` and saw rows of help text
  mixed with old rows instead of sequential lines.
- Temporary serial traces showed `terminal_row` advancing and `gfb_scroll()`
  being called correctly; the terminal state was not the problem.
- Pixel probes inside `gfb_scroll()` showed that only the first raster line
  of each character cell moved. Font decoding was ruled out: individual
  glyphs were correct.

## Root cause

`gfb_scroll()` shifted `gfb_grid` by 80x25 cells, then copied:

```c
row_words = GFB_COLS * GFB_CELL_W;  /* 640 pixels = one raster line */
dst = lfb + y * GFB_CELL_H * stride;
src = lfb + (y + 1) * GFB_CELL_H * stride;
for (word = 0; word < row_words; word++)
    dst[word] = src[word];
```

For each text row it advanced the destination by 16 raster lines but copied
only 1 raster line. The other 15 lines of every glyph stayed where they were,
so the logical screen and the physical framebuffer disagreed after the first
scroll.

## Fix

Copy a whole cell block:

```c
for (word = 0; word < GFB_CELL_H * stride; word++)
    dst[word] = src[word];
```

Using `stride` rather than the visible width keeps the copy correct if pitch
ever exceeds width. All temporary `GFBTRACE` serial probes were removed.

## Verification

```sh
make test-gfx-console
```

Actual pass output:

```text
gfx-console: terminal-colour pixels ok (6121)
gfx-console: text scanlines ok (241)
gfx-console: selftest pattern cleared ok
gfx-console: PASS
gfx-console-help: PASS
```

Decoded help capture:

```text
JexOS:/$ help
Available commands:
  help      - Show this help message
  ...
--- more (press key) ---
```

Also green after the fix: `make test-gfx`, `make run-test`, `make all`,
`make check-v3`, `make gfx-shot`, `git diff --check`.

## Prevention

- `tools/check_gfx_console_help.py` decodes the post-scroll screen with the
  same font the kernel uses. It fails on duplicated prompt, missing first
  help line, missing pager prompt, or stale text above the command.
- `tools/gfx-console-shot.sh` now drives input before capture; startup-only
  PPMs cannot hide scroll regressions again.
- Invariant to remember: if a shadow grid moves, every pixel row backed by
  that grid must move with it. `CELL_H * stride` is the unit for a text-row
  copy; `COLS * CELL_W` is only one scanline.

## Search tags

`help` `scroll` `ghost` `overwrite` `framebuffer` `terminal` `putpixel`
`CELL_H` `stride` `gfx-console-help`

## Related

- `docs/gfx.md` — phase 1 design and regression contract
- `bugs/OPEN-002-gfx-startup-duplicate-prompt.md` — separate startup line issue
