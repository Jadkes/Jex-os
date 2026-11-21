# FIXED-011 — SMP memory and switch-path hardening

Status: FIXED
First seen: SMP follow-up audits
Commit: `0e843bf`, `4cca0c4`, `e6afa71`, `b59d32e`, `76089e3`, `3edca4b`
Severity: memory corruption / interrupt corruption / deadlock
Subsystem: SMP, PMM, paging, task switch, sync

## Symptom

Several latent SMP failures were found by audit rather than one visible
crash: kernel image frames could be returned to the free pool, recycled
kernel stacks could alias stale remote TLB entries, IRQ frames could be
misparsed, mutex/completion wakeups could be lost, and switch bookkeeping
could claim the same task on two CPUs.

## Evidence

- PMM needed to exclude the kernel image from reclaimable frames.
- Freeing a kernel stack required IPI TLB shootdown before returning frames.
- IRQ frame had to be passed by pointer so `iret` restores IF correctly.
- Mutex/completion needed explicit close of the lost-wakeup window.
- Scheduler needed per-CPU task claiming and hardened switch path.
- Debug lock reporting needed lock-holder names and BSS-wipe traps.

## Root cause

Correct single-CPU assumptions became unsafe once APs ran the scheduler:
remote caches, shared task lists, interrupt frames, and wakeup ordering all
needed explicit ownership rules.

## Fix

Apply the invariants named above in their respective subsystems; add spinlocks,
atomics, per-CPU TSSes, TLB shootdown IPIs, and opt-in lockdep.

## Verification

`make run-test`, two-core boot with `armed=2`, lockdep opt-in checks.

## Prevention

When adding SMP behavior, ask: who owns this frame/stack/page/wakeup, and
which other CPU still has a cached copy? Add IPIs or atomics where needed.

## Search tags

`SMP` `TLB` `shootdown` `kernel stack` `IRQ frame` `lost wakeup` `spinlock`
`switch path` `BSS wipe`

## Related

- `bugs/OPEN-003-ring3-smp-sharp-edges.md`
- `bugs/PARKED-001-4cpu-make-run-panic.md`
