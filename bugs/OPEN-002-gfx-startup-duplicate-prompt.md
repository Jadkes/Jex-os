# OPEN-002 — duplicate prompt on first framebuffer shell line

Status: OPEN
First seen: 2026-11-21 during FIXED-001 capture
Commit: none
Severity: cosmetic / confusing
Subsystem: shell startup

## Symptom

Before entering a command, the startup screen can show:

```text
JexOS:/$ JexOS:/$
```

on the same row.

## Evidence

Decoded framebuffer capture after dismissing the logo pager showed two
prompts on row 24. After typing `help`, the first command row is correct
(`JexOS:/$ help`), so this is a startup redraw issue, not a scroll issue.

## Root cause (likely)

`shell_init()` prints a prompt, then `shell_loop()` immediately calls
`print_prompt()` again before reading input. The second prompt is written at
the current cursor position instead of replacing or respecting the first.

## Caveat

`src/bin/shell.c` has user in-progress changes. Do not change it as part of
graphics work without asking.

## Possible fix

Print the prompt in exactly one place, or have `shell_loop()` return to a
known column before redrawing. Verify both VGA and gfx flavors.

## Search tags

`duplicate prompt` `shell_init` `shell_loop` `print_prompt` `startup` `gfx`

## Related

- `bugs/FIXED-001-gfx-console-scroll-one-raster-line.md`
