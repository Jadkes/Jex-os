# MM Overhaul (medium)

Status: implemented (verified on v2 and v3 test roots)
Date: 2026-12-06

## Goal

Tighten the kernel memory manager without changing its architecture: keep the
4 KB PMM bitmap, the slab kheap, and the existing paging model, but remove the
obvious O(n)/missing-API/locking gaps and make failures observable.

Out of scope: a new virtual memory allocator, user address-space redesign,
demand paging, per-CPU slabs, or buddy allocation.

## Current state

- `src/mm/pmm.c` - bitmap PMM (4 KB frames). `bitmap_first_free()` scans from
  frame 0 on every allocation; contiguous alloc scans linearly. Double frees are
  silently ignored (kernel-image frees are warned).
- `src/mm/kheap.c` - 8 power-of-two slab classes (16..2048) plus PMM-backed
  large allocations. No `kzalloc`/`krealloc`. `kheap_reclaim()` and the heap
  stat readers do not take `kheap_lock`, while alloc/free do. `heapcheck` only
  reports committed/free-inside-slabs.
- `src/mm/sbrk.c` - global program break, no lock. Growth maps pages; shrink
  only moves the break and never unmaps/frees pages. Used by the `sbrk` syscall.
- `src/mm/paging.c` - identity map + recursive/scratch windows + PDE[1023]
  kernel-stack pool + TLB shootdown. No small range helpers.

## Plan

### 1. PMM: next-fit + louder bad frees

- Add a next-fit cursor (`last_free`) so single-frame allocation resumes where
  the previous scan stopped; wrap to 0 when it reaches the end.
- Reset/advance the cursor on free so freshly freed frames are reusable.
- Keep `bitmap_first_free_contiguous()` simple (correctness first); it may still
  scan linearly.
- Make invalid/double frees visible under debug (`pr_debug`/`pr_warn`) with the
  caller address, while keeping the kernel-image guard as a hard refusal.
- No change to the multiboot reservation logic.

Files: `src/mm/pmm.c`, `src/include/pmm.h` (only if API grows).

### 2. kheap: API + stats + locking

- Add `kzalloc(size)` and `krealloc(ptr, size)`.
  - `kzalloc`: kmalloc + memset.
  - `krealloc`: NULL -> kmalloc; size == 0 -> kfree/NULL; grow/shrink by
    allocating a new object when the existing slab/large block cannot satisfy
    the request, copy min(old_usable, new), free old. Old usable size comes
    from the slab object size or the large header page count.
- Add allocator stats (under `kheap_lock`): alloc/free call counts, live bytes,
  peak live bytes, large-allocation bytes/count.
- Fix missing locking: `kheap_reclaim()` and heap stat readers take
  `kheap_lock`; keep lock ordering `kheap_lock` -> PMM lock (same as existing
  free path).
- Keep `kheap_reclaim()` manual/safe (reclaim only completely empty slabs) and
  expose it through `heapcheck`/a small shell hook only if useful; do not run it
  automatically from the allocator hot path.
- Optional debug poison on free is left off by default unless it proves cheap.

Files: `src/mm/kheap.c`, `src/include/kheap.h`.

### 3. sbrk: lock + real shrink

- Guard the global break with a spinlock (sbrk can be reached from syscall
  context).
- On shrink, unmap whole pages that moved above the new break and return their
  frames to PMM. Read the mapped frame before clearing the PTE; skip pages that
  are not present.
- Keep the existing growth path and OOM rollback behavior.

Files: `src/mm/sbrk.c`, `src/mm/paging.c`/`src/include/paging.h` only if a small
helper is needed.

### 4. Paging: small helper

- Add a small helper to unmap a page and return its physical frame (or 0 if not
  mapped), so sbrk shrink does not duplicate PTE-walking logic.
- No clone/switch/TLB-shootdown redesign.

Files: `src/mm/paging.c`, `src/include/paging.h`.

### 5. Shell visibility

- Extend `heapcheck` to print kheap stats and PMM totals (total/used/free), so
  the change is observable without a debugger.

Files: `src/bin/shell.c`.

## Outcome

- PMM now picks up from a next-fit cursor, resets it on free, and warns on
  out-of-range/double frees instead of silently ignoring them. The bitmap word
  scan uses `ctz` on the inverted word, so a mostly-full word yields the first
  free frame in one instruction instead of 32 bit tests.
- kheap has `kzalloc`/`krealloc`, locked stats readers, and a `kheap_stats_t`
  snapshot (alloc/free calls, live/peak bytes, committed, large count/bytes,
  slab count). `krealloc` reuses the block when it stays in the same slab class
  or large-block page budget, otherwise copies `min(old, new)`.
- Free bytes and slab count are maintained incrementally, so `kheap_get_free()`
  and `kheap_get_stats()` are O(1) and no longer walk every slab.
- The slab header is padded to 64 bytes, keeping every object 16-byte aligned
  (four bytes of padding, no object-count loss for the classes in use).
- Slab caches keep a partial-slab list. Allocation always pops a slab that has
  free objects, so it never walks past full slabs; freeing the last object in a
  full slab re-inserts it at the partial head. Object alloc and free are both
  O(1) (free still does a constant 8-entry size-to-cache lookup).
- `kheap_reclaim()` returns the number of slabs returned and keeps the free-byte
  and slab counters consistent; `heaptrim` exposes it from the shell.
- Contiguous PMM allocation (`count > 1`) remains a linear bitmap scan. A
  cursor-offset scan can miss runs that straddle the cursor, so correctness was
  preferred over a marginal gain there; single-frame allocation is next-fit.
- sbrk is serialized and now unmaps/frees pages on shrink; a failed grow tears
  down only the pages that call mapped (the old rollback leaked the mappings).
  The break is per-task and copied on fork, so forked processes do not share a
  heap high-water mark.
- Review follow-ups: `large_pages_for()` returns 0 when adding the header would
  wrap a near-`SIZE_MAX` size, so the request fails instead of turning into a
  one-page allocation; `pmm_free_blocks()` moves the next-fit cursor only when
  the run's first frame really became free; `clone_page_directory()` frees the
  user pages it copied when an allocation fails mid-clone.
- Paging exposes `paging_unmap_page_phys()` so sbrk shrink does not duplicate
  PTE-walking logic.
- `heapcheck` reports the allocator snapshot plus PMM total/used/free in KB.

### Bug surfaced and fixed

The louder free diagnostics caught a pre-existing double free in
`resolve_nolock()` (`src/fs/jexfs3.c`): symlink expansion swapped the `work`
and `spare` pointers, so on an odd number of swaps `spare == work` and the
`out:` path called `kfree()` twice on one buffer while leaking the other. The
two buffers now stay in stable `work`/`spare` bases and only the `current_path`
/`scratch` cursors swap. Covered by the existing `jexfs3_symlink` test (the
double-free warning disappeared after the fix).

New regression tests: `heap_kzalloc`, `heap_realloc`, `heap_stats`,
`heap_fragmentation`, `heap_reclaim`, `pmm_next_fit`, `pmm_contiguous` (the old
`pmm_alloc` test also leaked its frame and now frees it).

## Verification

Build and test after each logical change:

```sh
make all
timeout 420 make run-test      # expect exit 33 / SELFTEST PASS
timeout 480 make run-test-v3   # expect exit 33 / V3 ROOT SELFTEST PASS
```

Manual smoke (debug image): boot, run `heapcheck`, exercise shell commands that
allocate (`ls`, `cat`, `tcc`/normal commands), confirm no PMM/kheap panic.

## Commits (when asked)

Split dependency-first, one concern each:

1. `mm/pmm: next-fit allocation and clearer free diagnostics`
2. `mm/kheap: add kzalloc/realloc and allocator stats`
3. `mm/sbrk: serialize break and free pages on shrink`
4. `shell/mm: report heap and PMM stats`
5. `jexfs3: stop double-freeing the symlink path buffer`
6. `tests: cover the new MM APIs and next-fit reuse`
7. `mm/kheap: keep a partial-slab list for O(1) allocation`
8. `tests: stress partial-slab reuse under fragmentation`
9. `mm/pmm: find the first free frame with ctz`
10. `mm/kheap: keep O(1) stats and 16-byte-align slab objects`
11. `shell: expose heaptrim and free heap bytes`
12. `tests: cover empty-slab reclaim`

Do not include unrelated files (e.g. `src/apps/music.c`).
