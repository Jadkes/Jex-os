# OPEN-003 — remaining ring-3/SMP sharp edges

Status: OPEN (known risks, not one reproduced failure)
First seen: TODO.md Current Goals
Commit: none
Severity: potential corruption / isolation failure
Subsystem: SMP, paging, FPU, apps

## Symptom

No single visible failure, but the following gaps remain:

- PID 2 still uses the boot stack; ISR frames can land there on SMP.
- `waitpid` leaks cloned page directories on reap.
- Ring-3 float from TCC is not exercised by the suite.
- No `#NM` / `CR0.TS` lazy FPU path; eager save/restore is the whole policy.
- Generic page unmaps still flush locally, not remotely.
- Kernel-resident apps can take down the kernel.
- No IPI reschedule; wakeups can be polled instead of delivered.

## Evidence

Listed as open in `TODO.md` "Current Goals" and "Debug Suite".

## Prevention / next steps

Treat these as a checklist before trusting long SMP/ring-3 runs. Track each
one in its own file when it becomes a concrete failure.

## Search tags

`PID 2` `boot stack` `page directory` `waitpid` `FPU` `CR0.TS` `TLB`
`ring-3` `IPI` `kernel-resident apps`

## Related

- `bugs/FIXED-011-smp-memory-and-switch-hardening.md`
- `bugs/PARKED-001-4cpu-make-run-panic.md`
