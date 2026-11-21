# Bug fixes harvested from TODO.md and git log

This is a searchable index of historical failures recorded in `TODO.md` and
visible commit messages. Entries here are intentionally compact; detailed
journal files exist for the failures with full diagnosis. Where no commit is
listed, the source of truth is the `TODO.md` bullet.

## Graphics / framebuffer

| Failure | Root cause / fix | Status / commit |
|---|---|---|
| `help` output overwrites and ghosts previous text in `make run-gfx` | `gfb_scroll()` advanced by 16 raster lines but copied only 1; copy `GFB_CELL_H * stride` per text row | FIXED `91b3fd9` / `54830e3` — [FIXED-001](FIXED-001-gfx-console-scroll-one-raster-line.md) |
| Mapping LFB at a 4 MB boundary would corrupt recursive page-table scratch | Use `0xF0001000`, one page off the PDE base | AVOIDED — [AVOIDED-001](AVOIDED-001-gfx-lfb-pte0-self-map-collision.md) |
| Duplicate first prompt in gfx startup capture | Likely `shell_init()` + `shell_loop()` both print a prompt | OPEN — [OPEN-002](OPEN-002-gfx-startup-duplicate-prompt.md) |

## Boot / IDE / build

| Failure | Root cause / fix | Status / commit |
|---|---|---|
| GRUB read the 64 MB rootfs module on every disk boot | Disk run ISOs omit the module; disk is mounted from `-hda` | FIXED `056176e`, `1415f99` — [FIXED-002](FIXED-002-slow-boot-rootfs-module-and-ide-wait.md) |
| Empty IDE channel burned four long poll timeouts | Bare PIIX returns `0x00`; waits now accept `0x00`/`0xFF` as no drive | FIXED `32886fd` — [FIXED-002](FIXED-002-slow-boot-rootfs-module-and-ide-wait.md) |
| IDE wait timeout could look like success | Propagate wait failures to block I/O callers | FIXED `ad6d0ee` — [FIXED-012](FIXED-012-ide-wait-failure-propagation.md) |
| `run-debug` / `run-boottime` booted stale or wrong kernel | Flavor-specific staging into fixed `/boot/jexos.bin` path | FIXED `d9bc5a0` — [FIXED-010](FIXED-010-stale-build-artifacts-and-wrong-iso.md) |
| Compiler flag changes did not rebuild objects | Make dependencies now track flags | FIXED `9fe6828` — [FIXED-010](FIXED-010-stale-build-artifacts-and-wrong-iso.md) |
| Guest boot dirtied build rootfs image | `run` uses throwaway `build/run-jexos.img` | FIXED `b5ad8df` — [FIXED-010](FIXED-010-stale-build-artifacts-and-wrong-iso.md) |
| Rootfs state did not survive reboot | Persistence mirror, later replaced by direct disk-first mount | FIXED v0.7.9/v0.8.0 |
| `ide_init()` was never called | Persistence path became its user-driven init point | FIXED v0.7.9 |

## Memory / allocator

| Failure | Root cause / fix | Status / commit |
|---|---|---|
| "Mystery hang" on later allocation | `kmalloc` OOM and invalid `kfree` returned with `kheap_lock` held and IRQs off | FIXED `584a064` — [FIXED-003](FIXED-003-kheap-lock-leaks-mystery-hang.md) |
| Same-object double free silently aliased freelist entries | Added per-slab in-use bitmap | FIXED `584a064` — [FIXED-004](FIXED-004-slab-same-object-double-free.md) |
| `slab_free` accepted bad offsets/indices | Reject negative/misaligned offsets, out-of-range indices and double frees | FIXED audit |
| PMM returned kernel image frames to free pool | Exclude kernel image from reclaimable frames | FIXED `0e843bf` — [FIXED-011](FIXED-011-smp-memory-and-switch-hardening.md) |
| Recycled kernel stack aliased stale remote TLB | IPI TLB shootdown before returning frames | FIXED `4cca0c4` — [FIXED-011](FIXED-011-smp-memory-and-switch-hardening.md) |
| Kernel floats could leak into `-mno-80387` build | Build rejects float in kernel C; only `mp3.o` opts in | FIXED `35c504d` |

## SMP / scheduler / sync

| Failure | Root cause / fix | Status / commit |
|---|---|---|
| Global `in_isr` stranded positive across preemption | Per-task ISR depth; global only gates printk | FIXED `de57403` — [FIXED-005](FIXED-005-global-isr-depth-across-preemption.md) |
| First timer tick `hlt`'d forever | Pick loops rejected `STATE_RUNNING`; `task_is_runnable()` accepts it | FIXED `48b7212` — [FIXED-007](FIXED-007-scheduler-ignored-running-tasks.md) |
| Duplicate PIDs depended on boot ordering | `next_pid` via atomic increment | FIXED v0.7.9 |
| Lost wakeup in mutex/completion | Close the lost-wakeup window | FIXED `b59d32e` — [FIXED-011](FIXED-011-smp-memory-and-switch-hardening.md) |
| Sleeping from ISR/IRQs-off region deadlocked silently | Sleep asserts panic and name the lock | FIXED v0.7.9 |
| IRQ frame handling corrupted interrupt state | Pass IRQ frame by pointer, let `iret` restore IF | FIXED `e6afa71` — [FIXED-011](FIXED-011-smp-memory-and-switch-hardening.md) |
| Switch path let CPUs claim the same task | Claim tasks per CPU and harden switch | FIXED `76089e3` — [FIXED-011](FIXED-011-smp-memory-and-switch-hardening.md) |
| Lockdep always-on crashes in `mutex_exclusion` | Frame contents misparsed as selectors; not yet root-caused | OPEN — [OPEN-001](OPEN-001-lockdep-always-on-crash.md) |
| 4-CPU normal `make run` panics | Not reproduced in 1-CPU agent QEMU; parked by user request | PARKED — [PARKED-001](PARKED-001-4cpu-make-run-panic.md) |

## Filesystem / JexFS

| Failure | Root cause / fix | Status / commit |
|---|---|---|
| Zeroed directory entry ended the scan, hiding later files | Treat as hole and continue; clamp at block boundaries | FIXED `2baeb4b` — [FIXED-006](FIXED-006-jexfs-directory-holes-and-block-boundary.md) |
| Directory scan skipped block after ending on boundary | Next-block clamp fixed | FIXED `0d7ef59` — [FIXED-006](FIXED-006-jexfs-directory-holes-and-block-boundary.md) |
| Directory entry could straddle two blocks | `dir_insert` fit check; `write_entry` returns `-EIO` | FIXED `8ff6ab3` — [FIXED-006](FIXED-006-jexfs-directory-holes-and-block-boundary.md) |
| Concurrent directory walks/bitmaps torn | One coarse JexFS metadata mutex; wrappers around `_nolock` cores | FIXED v0.7.9 |
| JexFS v3 crash windows could tear files | Journal, ordered data, deterministic crash simulation | FIXED phases 2a–2e |
| Page directories leak on reap | `waitpid` still leaks cloned address spaces | OPEN — [OPEN-003](OPEN-003-ring3-smp-sharp-edges.md) |

## Clock / timing

| Failure | Root cause / fix | Status / commit |
|---|---|---|
| PIT ticks on wrong GSI | QEMU PIIX3 uses GSI 2 / vector 34; register both slots | FIXED `TODO.md` — [FIXED-008](FIXED-008-pit-cascade-and-rate-generator.md) |
| Cascade path double-delivered ticks | Mode 3 square wave; switched to mode 2 rate generator | FIXED `TODO.md` — [FIXED-008](FIXED-008-pit-cascade-and-rate-generator.md) |
| `sleep()` could `hlt` with IF clear | Capture and restore caller IF | FIXED v0.7.9 |

## Drivers / network / audio

| Failure | Root cause / fix | Status / commit |
|---|---|---|
| AC'97 music/silence alternation | 8-entry software ring vs 5-bit hardware wrap at 32 | FIXED v0.8.0 — [FIXED-009](FIXED-009-ac97-descriptor-ring-wrap.md) |
| RTL8139 ISR and poll paths drained RX differently | Unified `rtl8139_drain_rx()`, full wrap lap, CAPR gap, frame cap | FIXED audit |
| IP frames shorter than header or larger than arrival accepted | `handle_ip` length validation; TCP segment offset sanity | FIXED audit |
| Serial lines torn between BSP and AP | `log_serial` holds a lock per message | FIXED audit |
| RTL8139 TX descriptor claim raced with ISR ACK sends | Atomic claim / TX descriptor lock | FIXED v0.7.9 |
| UDP callbacks nested interrupts mid-ISR | Dispatch under lock with IF=0 | FIXED v0.7.9 |
| `top` percentages wrong | Queued-current task counted once | FIXED v0.7.9 |
| Syscall user pointers trusted | Range and page-mapping validation for buffers/strings/argv | FIXED audit |

## Cross-cutting prevention checklist

Collected from all of the above:

- If two representations exist (shadow grid vs pixels, metadata vs data,
  logical row vs raster row), write a test that compares them after the
  operation, not just after boot.
- Hardware width is a contract: descriptor rings, bit fields, GSI lines, and
  index wraps must use the hardware's modulus.
- Error paths need explicit unwind for locks, IRQ state, and references.
- Once SMP is live, "global" context state is almost always wrong.
- On-disk records need holes, fit checks, and crash-boundary tests.
- Build artifacts must be flavor-specific; never trust a stale kernel.
- Panic paths must not allocate, sleep, or depend on the state they diagnose.
- A visual bug needs a visual or decoded-pixel regression test; serial logs
  alone will not catch framebuffer corruption.

## Search tags

`harvest` `TODO` `historical` `bug audit` `v0.7.9` `v0.8.0`
