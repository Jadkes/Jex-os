# TITLE — short symptom, not component name

Status: OPEN | FIXED | PARKED | AVOIDED
First seen: YYYY-MM-DD
Commit: `<hash>` or `uncommitted`
Severity: crash | corruption | hang | wrong output | performance | latent
Subsystem: kernel / driver / fs / build / tools / docs

## Symptom

What the user, serial log, screendump, or selftest actually showed. Include
the exact visible text or pixels when possible.

## Reproduction

Smallest known command sequence. Include flavor, QEMU flags, and injected
input. If reproduction is flaky, say so and give the observed rate.

## Evidence

What was measured, not guessed:

- serial line / register dump / decoded cell / bisect result
- intermediate state that proved which layer was lying
- false leads that were ruled out

## Root cause

Name the exact broken invariant. Example shape: "the shadow state advanced
by one row but the pixel state copied only one raster line, so the two
representations disagreed."

## Fix

The minimal change that restores the invariant. Do not paste the whole diff;
name the function and the decision.

## Verification

```sh
command that proves the fix
```

Actual pass output:

```text
paste it here
```

## Prevention

Test, assertion, build guard, or design rule that stops recurrence.

## Search tags

`symptom-word` `component` `invariant` `check-name`

## Related

Links to other journal entries or docs that share the same failure class.
