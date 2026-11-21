# FIXED-006 — JexFS directory holes and block boundary

Status: FIXED
First seen: v0.7.9 / post-v0.7.4
Commit: `2baeb4b`, `0d7ef59`, `8ff6ab3`
Severity: wrong lookup / livelock / filesystem corruption
Subsystem: JexFS

## Symptom

- A zeroed directory entry was treated as end-of-directory. Anything
  appended past a gap could be created but not opened or removed.
- A directory scan ending exactly on a block boundary skipped the next
  block.
- A directory entry was sometimes written so that it straddled two blocks.

## Evidence

`open` and `remove` returned ENOENT for files that `create` had just made.
A scan could also spin instead of progressing across blocks.

## Root cause

Directory scanners conflated "empty slot" with "end", and block-boundary
math advanced past the next valid block. `dir_insert()` did not check that
the whole entry fit before writing.

## Fix

- Zeroed entries are holes; scanners step over them and continue.
- Scans clamp to the next block boundary after each walk.
- `list_dir` skips holes instead of truncating the listing.
- `dir_insert` requires the entry to fit; `write_entry` returns `-EIO`
  instead of crossing a block.

## Verification

`make run-test` JexFS suites and `make check-v3`.

## Prevention

On-disk variable-length records need explicit fit checks and end/hole
distinction. A "zero means end" convention is unsafe once deletion or
creation can leave gaps.

## Search tags

`JexFS` `directory` `hole` `zeroed entry` `ENOENT` `block boundary` `straddle`

## Related

- `bugs/HARVEST-todo-bug-fixes.md`
