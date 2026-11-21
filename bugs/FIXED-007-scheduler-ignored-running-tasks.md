# FIXED-007 — scheduler ignored running tasks

Status: FIXED
First seen: SMP bring-up
Commit: `48b7212`
Severity: boot hang
Subsystem: scheduler

## Symptom

The first timer tick could `hlt` forever during boot.

## Evidence

Pick loops required `STATE_READY`, but a task executing across preemption is
`STATE_RUNNING`. No task looked runnable to the scheduler.

## Root cause

Runnable-state predicate did not include the running state. The design
assumed current tasks were not candidates for the run queue.

## Fix

`task_is_runnable()` accepts both `STATE_READY` and `STATE_RUNNING`.
Verified with a full two-core boot (`armed=2`, selftest 5/5).

## Verification

`make run-test` on QEMU TCG (`1 CPU`) and human SMP boot (`2 CPUs`).

## Prevention

Define runnable state once and call it from every pick loop. Do not repeat
inline `state == READY` checks in scheduler code.

## Search tags

`scheduler` `STATE_RUNNING` `STATE_READY` `hlt` `first timer tick` `SMP`

## Related

- `bugs/FIXED-011-smp-memory-and-switch-hardening.md`
