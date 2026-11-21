# FIXED-004 — same-object slab double free

Status: FIXED
First seen: v0.7.9 bug harvest
Commit: `584a064`
Severity: memory corruption
Subsystem: slab allocator

## Symptom

A double free of the same object did not trip the existing whole-slab
counter, so two freelist entries could alias one object.

## Evidence

`free_count` only detected over-freeing an entire slab, not freeing the same
object twice inside a partially used slab.

## Root cause

The allocator tracked how many objects were free but not which objects were
currently in use. Releasing an already-free object pushed a duplicate node
onto the freelist.

## Fix

Added a per-slab in-use bitmap. Double frees are rejected, and corrupt
freelists are caught outright.

## Verification

`make run-test` — heap double-free suite.

## Prevention

Counters detect quantity errors; bitmaps detect identity errors. Free paths
need identity state when objects can be reclaimed individually.

## Search tags

`double free` `slab` `freelist` `bitmap` `free_count` `corruption`

## Related

- `bugs/FIXED-003-kheap-lock-leaks-mystery-hang.md`
