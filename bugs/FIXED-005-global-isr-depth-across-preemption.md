# FIXED-005 — global ISR depth lied across preemption

Status: FIXED
First seen: v0.7.9 bug harvest
Commit: `de57403`
Severity: false assert / deadlock risk
Subsystem: interrupt context tracking

## Symptom

A task frozen in `irq_handler` left the global `in_isr` counter positive.
Unrelated tasks then failed the "can sleep" assert even though they were not
in interrupt context.

## Evidence

The counter was global but preemption could switch away from a task while it
was inside an IRQ frame. Another task inherited a stale positive depth.

## Root cause

Interrupt nesting depth was process-independent state. With real SMP and
preemption, ISR context is per task.

## Fix

Every task tracks its own ISR depth. The global counter remains only as a
printk guard.

## Verification

`make run-test` with mutex sleep asserts enabled.

## Prevention

Any state that describes execution context must be per task/CPU, not global,
once preemption and SMP are live.

## Search tags

`in_isr` `ISR depth` `preemption` `sleep assert` `mutex` `context`

## Related

- `bugs/FIXED-011-smp-memory-and-switch-hardening.md`
