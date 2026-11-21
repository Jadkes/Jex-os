# FIXED-010 — stale build artifacts and wrong ISO

Status: FIXED
First seen: multiple times
Commit: `d9bc5a0`, `9fe6828`, `b5ad8df`
Severity: confusing test result / guest dirties artifact
Subsystem: Makefile / build

## Symptom

- `run-debug` and `run-boottime` could boot the wrong ISO because every
  flavor stages `/boot/jexos.bin` under the same name.
- Changing compiler flags did not always rebuild objects.
- A guest boot could dirty the shared rootfs image artifact.

## Evidence

Stale staged kernels and stale objects produced results that did not match
the source tree. `jexos.img` md5 changed after a normal boot.

## Root cause

GRUB config hardcodes `/boot/jexos.bin`, so each flavor must stage its own
kernel into a fresh tree. Make dependency tracking did not include flags.
`run` attached the build artifact directly as a writable disk.

## Fix

- Each flavor stages under its own ISO tree and writes `GRUB_TIMEOUT`.
- Object rebuilds depend on the flags in use.
- `run` boots `build/run-jexos.img`, a throwaway copy of `jexos.img`.

## Verification

`make run`, `make run-debug`, `make measure-boot`, `make run-test`.
Guest writes no longer change `jexos.img` md5.

## Prevention

Before trusting a test result, verify the artifact name, flavor, and build
time. Never attach a build artifact directly as a writable guest disk.

## Search tags

`stale ISO` `jexos.bin` `GRUB` `flags` `rebuild` `run-jexos.img` `md5`

## Related

- `bugs/FIXED-002-slow-boot-rootfs-module-and-ide-wait.md`
