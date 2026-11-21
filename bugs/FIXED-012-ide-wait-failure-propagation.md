# FIXED-012 — IDE wait failures were swallowed

Status: FIXED
First seen: review before phase 0 graphics work
Commit: `ad6d0ee`
Severity: silent I/O failure / corruption risk
Subsystem: IDE driver

## Symptom

An IDE wait timeout did not reliably become an error for upper layers. A
failed read/write could look successful enough for a filesystem mount to
trust bad data.

## Evidence

The wait helpers had paths that did not propagate their failure code to the
caller. This was found by code review, not a visible crash.

## Root cause

Error translation between low-level polling and block I/O callers was
incomplete. A timeout was effectively a silent success at one boundary.

## Fix

Propagate IDE wait failures as real errors from the wait helper through the
driver entry points.

## Verification

`make run-test`, `make check-v3`, disk boot checks.

## Prevention

At every driver boundary, trace timeout/error values to the caller. Never
normalize a hardware failure to `0` unless "success" is semantically correct.

## Search tags

`IDE` `wait` `timeout` `ENODEV` `error propagation` `silent failure`

## Related

- `bugs/FIXED-002-slow-boot-rootfs-module-and-ide-wait.md`
