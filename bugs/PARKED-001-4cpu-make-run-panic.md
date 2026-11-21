# PARKED-001 — 4-CPU `make run` panic

Status: PARKED (explicitly not being pursued)
First seen: before 2026-11-21
Commit: none
Severity: crash
Subsystem: SMP

## Symptom

Running normal `make run` with 4 CPUs panics. The agent-side QEMU usually
finds 1 CPU via ACPI, so headless tests do not reproduce it.

## Known constraint

User explicitly said not to pursue this panic right now. Do not burn time on
it unless asked.

## Why it matters later

It may share a root cause with the other SMP sharp edges: boot stacks,
per-CPU state, LAPIC timer arming, or stack/TSS setup on APs beyond CPU 1.

## Search tags

`4 CPU` `make run` `panic` `SMP` `LAPIC` `AP` `TSS`

## Related

- `bugs/OPEN-003-ring3-smp-sharp-edges.md`
- `bugs/PARKED-002-panic-dump-crash-log.md`
