# FIXED-002 — slow boot from rootfs module + empty IDE wait

Status: FIXED
First seen: before 2026-11-21
Commit: `056176e`, `32886fd`, documented in `1415f99`
Severity: performance
Subsystem: boot / IDE / build

## Symptom

Boot to shell felt slow: about 7.87 s host total on the normal disk boot.
GRUB appeared to hang while reading the 64 MB rootfs module off the ISO even
though the kernel mounted the disk copy and abandoned the module.

## Reproduction

```sh
make measure-boot
```

## Evidence

- Two independent costs stacked:
  1. GRUB loaded `/boot/jexos.img` as a multiboot module on every disk boot.
  2. An empty IDE channel made `ide_wait_busy()` / `ide_wait_drq()` spin
     four 10-million-iteration poll timeouts (~4.6 s).

- QEMU's bare PIIX channel returns `0x00` at status port `0x1F7`, not the
  `0xFF` the old floating-bus check tested for.

## Root cause

The disk-boot path still carried a CD-only fallback module, and the IDE
probe treated only `0xFF` as "no drive". `0x00` was accepted as a live but
slow device, so every wait loop burned its full timeout.

## Fix

- Disk boot ISOs omit the rootfs module; the disk is mounted from `-hda`.
- `ide_init()` probes once and caches `ide_present`.
- IDE waits treat `0x00` or `0xFF` as no drive and return `-ENODEV`.
- `FLAVOR=boottime` and `make measure-boot` keep the regression measurable.

Result: ~1.29 s host / 355 ms kernel for disk boot; no measurable cost from
the graphics code (347 ms vs 359 ms boottime baseline).

## Verification

```sh
make measure-boot
make run-test
```

## Prevention

Do not embed the 64 MB rootfs in `run-*.iso` flavors. The module is only for
CD-only `make iso`. Every new boot flavor must state whether it carries the
module and what its GRUB menu timeout is.

## Search tags

`slow boot` `GRUB` `module` `ide_wait_busy` `0x00` `0xFF` `measure-boot`

## Related

- `TODO.md` — "Boot Performance" section
- `docs/gfx.md` — explains why `run-gfx` uses a module-free ISO
