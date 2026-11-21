# FIXED-003 — kheap lock leaks / mystery allocation hang

Status: FIXED
First seen: v0.7.9 bug harvest
Commit: `584a064`
Severity: hang
Subsystem: kheap

## Symptom

An allocation would freeze forever later in boot with no useful owner. The
bug was known as "the mystery hang" before the error paths were inspected.

## Evidence

`kmalloc()` OOM and `kfree()` invalid-pointer exits returned while
`kheap_lock` was still held with IRQs disabled.

## Root cause

Error paths did not unwind their locking state. The next allocation on any
CPU tried to take a lock already owned with interrupts off, so it slept or
spun with no timer progress.

## Fix

Release `kheap_lock` and restore IRQ state on every OOM/invalid-pointer
return. Added allocator tests for OOM and double-free paths.

## Verification

`make run-test` includes heap OOM and double-free suites.

## Prevention

Every early return in a locked region must release the lock. Prefer a single
exit path or explicit lock-unwind audit when changing allocator code.

## Search tags

`mystery hang` `kmalloc` `kfree` `kheap_lock` `OOM` `IRQs off`

## Related

- `bugs/FIXED-004-slab-same-object-double-free.md`
