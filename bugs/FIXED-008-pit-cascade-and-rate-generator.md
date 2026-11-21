# FIXED-008 — PIT cascade line and rate-generator mode

Status: FIXED
First seen: SMP / clock bring-up
Commit: documented in `TODO.md` "Clock & Timing"
Severity: wrong timekeeping
Subsystem: timer / PIT / IOAPIC

## Symptom

PIT ticks arrived on the wrong line and at roughly twice the expected rate on
the cascade path.

## Evidence

- QEMU PIIX3 delivers PIT ticks on GSI 2 (vector 34), not GSI 0.
- Mode 3 square wave produced two edges on the cascade path.

## Root cause

The timer was registered only on GSI 0, and mode 3's waveform was treated as
one edge per period.

## Fix

Register the timer on both GSI slots and use mode 2 (rate generator) for one
edge per tick. Added a boot self-test that compares delivered ticks against a
50 ms channel-2 stopwatch.

## Verification

Boot line: `clock self-test: 5 ticks in a 50 ms window (expected 5)`.

## Prevention

Timer bring-up must verify delivered ticks against an independent source;
interrupt routing and PIT mode are both easy to get subtly wrong.

## Search tags

`PIT` `GSI 2` `vector 34` `mode 3` `mode 2` `clock self-test` `double ticks`

## Related

- `bugs/HARVEST-todo-bug-fixes.md`
