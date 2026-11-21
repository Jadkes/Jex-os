# JexOS Bug Journal

Purpose: keep a searchable memory of failures we have already diagnosed, how
they were found, what actually caused them, which check now catches them, and
what prevents the same class from returning.

This is not a changelog. A changelog says "fixed X"; this journal says "the
screen did Y, the state that lied was Z, the check that would have caught it
is W."

## How to use it

```sh
grep -Rni "ghost\|scroll\|framebuffer" bugs/
grep -Rni "deadlock\|hang\|lock" bugs/
grep -Rni "todo" bugs/HARVEST-todo-bug-fixes.md
```

Start with `HARVEST-todo-bug-fixes.md` for old bugs recovered from `TODO.md`
and git history. Use the detailed `FIXED-*` / `OPEN-*` files when the symptom
matches something current.

## File naming

| Prefix | Meaning |
|---|---|
| `FIXED-NNN-name.md` | Diagnosed, fixed, and verified with a named check |
| `OPEN-NNN-name.md` | Reproduced or observed, not fixed yet |
| `PARKED-NNN-name.md` | Known crash/failure deliberately not being pursued right now |
| `AVOIDED-NNN-name.md` | Latent trap identified before it became a bug |
| `HARVEST-*.md` | Compact index of older fixes recovered from project history |
| `TEMPLATE.md` | Copy this when adding a new entry |

## Rules for new entries

1. Write the **symptom before the theory** — what the human or test saw.
2. Record the evidence that distinguished the real cause from the plausible
   one: serial lines, decoded pixels, register dumps, bisect result.
3. Name the exact invariant that was broken, not just the file that changed.
4. Add the verification command and its actual pass output.
5. Add a prevention note: test, assertion, build guard, or design rule.
6. Never mark a bug fixed because the code "looks right". Run the check.
7. Link the commit only after it exists; otherwise write `uncommitted`.

## Index — detailed fixed bugs

- [FIXED-001 — framebuffer console scroll copied one raster line](FIXED-001-gfx-console-scroll-one-raster-line.md)
- [FIXED-002 — slow boot from rootfs module + empty IDE wait](FIXED-002-slow-boot-rootfs-module-and-ide-wait.md)
- [FIXED-003 — kheap lock leaks / mystery allocation hang](FIXED-003-kheap-lock-leaks-mystery-hang.md)
- [FIXED-004 — same-object slab double free](FIXED-004-slab-same-object-double-free.md)
- [FIXED-005 — global ISR depth lied across preemption](FIXED-005-global-isr-depth-across-preemption.md)
- [FIXED-006 — JexFS directory holes and block boundary](FIXED-006-jexfs-directory-holes-and-block-boundary.md)
- [FIXED-007 — scheduler ignored running tasks](FIXED-007-scheduler-ignored-running-tasks.md)
- [FIXED-008 — PIT cascade line and rate-generator mode](FIXED-008-pit-cascade-and-rate-generator.md)
- [FIXED-009 — AC'97 32-entry descriptor ring](FIXED-009-ac97-descriptor-ring-wrap.md)
- [FIXED-010 — stale build artifacts and wrong ISO](FIXED-010-stale-build-artifacts-and-wrong-iso.md)
- [FIXED-011 — SMP memory and switch-path hardening](FIXED-011-smp-memory-and-switch-hardening.md)
- [FIXED-012 — IDE wait failures were swallowed](FIXED-012-ide-wait-failure-propagation.md)

## Index — latent traps avoided

- [AVOIDED-001 — LFB mapped on a 4 MB PDE boundary](AVOIDED-001-gfx-lfb-pte0-self-map-collision.md)

## Index — open, parked, and known risks

- [OPEN-001 — lockdep always-on crash](OPEN-001-lockdep-always-on-crash.md)
- [OPEN-002 — duplicate prompt on first framebuffer shell line](OPEN-002-gfx-startup-duplicate-prompt.md)
- [OPEN-003 — remaining ring-3/SMP sharp edges](OPEN-003-ring3-smp-sharp-edges.md)
- [PARKED-001 — 4-CPU `make run` panic](PARKED-001-4cpu-make-run-panic.md)
- [PARKED-002 — `panic [D]ump` crash log crash](PARKED-002-panic-dump-crash-log.md)

## Index — harvested history

- [Bug fixes harvested from TODO.md and git log](HARVEST-todo-bug-fixes.md)
