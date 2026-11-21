# FIXED-009 — AC'97 32-entry descriptor ring

Status: FIXED
First seen: v0.8.0
Commit: documented in `TODO.md` "AC'97 Descriptor Ring"
Severity: audible wrong output
Subsystem: AC'97 audio

## Symptom

Music alternated between audio and silence. A 4 s tone did not record as one
continuous block.

## Evidence

With `out.mixing-engine=off`, the backend filled its period with silence as
soon as the descriptor list stopped. The recorded capture showed the exact
audio/silence alternation.

## Root cause

CIV and LVI are 5-bit indices that wrap at 32, but the driver published an
8-entry list and wrapped its own arithmetic at 8. Past the first cycle, the
bus master fetched descriptors 8–31 out of bounds and halted at LVI.

## Fix

- Use 32 descriptors.
- Treat LVI as an absolute index.
- Queue only descriptors the ring can actually fill.
- Leave the engine halted only when the ring is truly empty.

## Verification

4 s tone records as one continuous 4040 ms block; music playback records
continuous audio for the full capture.

## Prevention

Hardware index width is a contract. When a ring wraps at N, the software
list length and index arithmetic must use the same N.

## Search tags

`AC97` `CIV` `LVI` `5-bit` `descriptor ring` `silence` `underrun`

## Related

- `bugs/HARVEST-todo-bug-fixes.md`
