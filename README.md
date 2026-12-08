# JexOS v0.9.0

A 32-bit x86 hobby OS written from scratch: freestanding C, a full network
stack, symmetric multiprocessing, multitasking, a journaled filesystem, and a
self-hosting TCC compiler.

## Screenshots

![Pinging google.com from JexOS](assets/jexos-ping.png)

![Editing a C file with vix inside JexOS](assets/jexos-vix.png)

## Features

- **Network stack** — ARP, IP, ICMP, UDP, TCP from scratch; RTL8139 driver
  (DMA ring buffer, interrupt-driven)
- **HTTP** — `serve` (TCP server) and `fetch` (client); DHCP and DNS clients
- **Compiler** — self-hosting TCC with `if`/`else`, `while`/`for`, and hex printing
- **JexFS v3** — the default live rootfs: 32-bit block numbers, 4 KB blocks,
  extents, crc32c metadata and data checksums, a backup superblock, a
  single-transaction metadata journal with ordered data writes, hard links,
  symbolic links, and optional hashed directories. `mkjexfs3` builds images,
  `jexfsck3` verifies them, `j3crash` crashes the real writer at every
  block-write boundary, and `jexfs2to3` converts v2 images. The disk copy is
  mounted directly and the GRUB module's pages are returned to the PMM.
- **Audio** — AC'97 bus-master PCM at 44.1 kHz/16-bit stereo, and `play` for
  MP3 files decoded straight out of JexFS; MP3s dropped in `rootfs/` are
  transcoded at image-build time
- **Multitasking** — round-robin scheduler, `fork`/`waitpid`, signals,
  per-process page tables, per-task FPU state
- **SMP** — both CPUs run the scheduler: ACPI MADT discovery, INIT-SIPI
  bring-up, per-CPU run queues with load spreading, per-CPU LAPIC timers,
  spinlock-guarded allocators and task lists, one TSS per core, IOAPIC routing,
  and TLB shootdown IPIs for safe kstack recycling
- **Memory** — 4 KB bitmap PMM with next-fit allocation, an 8-class slab kheap
  with O(1) alloc/free and O(1) stats, and paged kernel/user address spaces
- **Synchronization** — sleeping mutexes, completions for task↔ISR handshakes,
  spinlocks for short sections, and atomics for shared state; illegal sleeps
  panic loudly instead of deadlocking quietly
- **Graphics** — DOS-style app platform: boot stays in VGA text mode and
  `paint`/`demo`/`doom` switch into a linear framebuffer on launch, restoring
  the prompt on exit; integer-only `libgfx` supplies primitives, input events
  and retained widgets
- **Shell** — tab completion, command history, `ps`/`kill`/`top`, vix editor
- **Debugging** — panic screen with register dump and stack trace, `dmesg`,
  GDB stub, ftrace-lite, a double-fault landing pad, a serial boot log, a
  spinlock watchdog in the debug flavor, `sym <addr>`, and a live lock-order
  validator (`lockdep`)

## Build & Run

```bash
make              # build kernel + disk + boot image
make run          # boot in QEMU via GRUB (default)
make run-native   # boot via the custom two-stage bootloader
make iso          # build the GRUB ISO only
make FLAVOR=debug iso   # verbose serial boot log
make FLAVOR=test iso    # build the self-test suite
make run-test    # headless qemu; exit 33=pass 7=fail 124=hang
make run-test-v3 # boot the production v3 image and self-test it
make check-v3    # build and verify the JexFS v3 test image on the host
make crash-sim   # crash the v3 writer and journal at every write, then verify
make run-boottime  # boot the timing build with the normal GRUB menu
make measure-boot  # headless boot timing: kernel ms + host ms incl. GRUB
make run-gfx           # graphics console in a QEMU window
make test-gfx-apps     # headless paint/demo round trip (screendumps)
make test-gfx-apps-smp # same round trip on four CPUs
make test-gfx-doom     # headless Doom round trip (fetches the shareware WAD)
make test-gfx-doom-smp # same round trip on two CPUs
```

Boots with GRUB by default, which gives the kernel a proper memory map and
keeps the JexFS data disk on hda. `make run-native` instead boots through
JexOS's own stage-1/stage-2 bootloader (BIOS → bootsect → loader → protected
mode).

The disk image is 64 MB. `make iso` embeds it as a multiboot module so a
diskless boot works, but the kernel prefers the disk: it validates a
superblock at LBA 0 (or at the tail of a `make deliver` image), switches block
I/O there, and hands the module's pages back to the allocator. `make run` and
`make run-debug` boot a disk-only ISO against a throwaway
`build/run-jexos.img` copy, so guest writes do not dirty the build artifact.

Anything in `rootfs/` is staged into the image at build time. `*.mp3` in
`rootfs/` is re-encoded to 44.1 kHz, 96 kbit/s (the only rate the kernel
decoder accepts) without touching the originals; override with
`make ROOTFS_MP3_BITRATE=128`. Other files are copied through. If ffmpeg is
missing or fails on a file, the original is packed with a warning rather than
failing the build.

Requires `gcc` (i386), `binutils`, `python3`, `grub2-tools`, and
`qemu-system-i386`; `ffmpeg` for build-time MP3 transcoding (optional).

## Roadmap

- [x] Self-hosting TCC
- [x] TCP server (passive open)
- [x] SMP scheduling on all CPUs (spinlocks, per-CPU timers, load spreading)
- [x] JexFS persistence: `make deliver` builds a hybrid ISO with the rootfs
  appended at the tail; the kernel mounts that tail directly, so history and
  files survive reboots from read-only media
- [x] Disk-first rootfs: mount the on-disk copy and return the GRUB module to
  the PMM
- [x] JexFS v3 as the default live rootfs: 32-bit block numbers, 4 KB blocks,
  extents, journal, crc32c, hard links, symbolic links and hashed directories
- [x] TLB shootdown IPIs before returning kernel stacks to the PMM
- [x] Graphics app platform: a VGA-text shell that switches into a linear
  framebuffer for `paint` and `demo`, backed by integer-only `libgfx`
- [x] Doom shareware as a built-in ring-0 app, with WASD/mouse controls,
  AC'97 sound effects and build-time-rendered music
- [x] 64 MB disk image
- [x] Audio: AC'97 44.1 kHz stereo PCM, MP3 playback from JexFS, and build-time
  MP3 transcoding
- [x] Memory manager overhaul: next-fit PMM, O(1) slab alloc/free, O(1) stats,
  reclaim, serialized `sbrk`, and MM regression tests
- [ ] PID 2 boot stack page: give the BSP task a proper kernel stack page so
  ISR frames never land on the real boot stack
- [ ] Pipes & redirection

## Contributing

Educational project. Network protocol bugs, driver improvements, and shell
features are all welcome.
