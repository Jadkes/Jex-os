# OPEN-001 — lockdep always-on crash

Status: OPEN
First seen: recorded in `TODO.md` Debug Suite
Commit: none
Severity: crash / hang
Subsystem: lockdep / mutex / task switch

## Symptom

With lockdep hooks live on the mutex hot path, `make run-test` dies in
`mutex_exclusion` with GP/PF and exit 124. Hooks off or stubbed leaves the
suite green.

## Evidence from TODO.md

Faulting frames consume half-words of stack/return addresses as segment
selectors: `CS=0xDA89` came from return `0x11DA89`; `err=0xFFA4` came from
stack address `0xFFC2FFA4`. That fingerprints a frame misparse, not a
lock-order cycle.

Bisected past validation and BFS: plain slot claim plus push/pop bookkeeping
alone still kills it. Link-map layout was checked collision-free.

## Current theory

Something in the switch/trampoline path misparses frame contents once real
acquire/release bodies run. Do not assume it is the graph algorithm.

## Next probe

Serial breadcrumbs at lockdep entry/exit plus `cur_task()` identity per call
on a debug ISO, ideally on real 2-CPU hardware.

## Prevention until fixed

Keep lockdep compiled in but default-OFF (`lockdep_enabled`), and enable it
only for targeted runs.

## Search tags

`lockdep` `mutex_exclusion` `GP` `PF` `CS=0xDA89` `frame` `trampoline`

## Related

- `TODO.md` — Debug Suite
