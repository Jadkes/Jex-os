# PARKED-002 — `panic [D]ump` crash log crash

Status: PARKED (explicitly not being pursued)
First seen: before 2026-11-21
Commit: none
Severity: crash in crash-reporting path
Subsystem: panic / dump command

## Symptom

Invoking the crash-log dump path from a panic can itself crash. Exact repro
was not included in the current session context.

## Known constraint

User explicitly said not to pursue the `panic [D]ump crash log` crash right
now. Do not investigate unless asked.

## Why it matters later

Crash reporting must be simpler than the code it diagnoses. A panic path
that faults while reading its own log hides the original failure.

## Next probe when reopened

Capture raw serial before the first fault, then narrow to `panic.c` /
`dump` command paths with breadcrumbs that do not allocate or sleep.

## Search tags

`panic` `dump` `crash log` `double fault` `raw serial`

## Related

- `bugs/PARKED-001-4cpu-make-run-panic.md`
