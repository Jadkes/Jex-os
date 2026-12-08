# JexOS status

What works today and what is still open.  Build and run instructions live in
[README.md](README.md); this file is the honest feature and roadmap list.

## Working

- **Network stack** — ARP, IP, ICMP, UDP and TCP from scratch; an RTL8139
  driver with a DMA ring buffer and interrupts.
- **HTTP** — `serve` (TCP server, passive open) and `fetch` (client), plus
  DHCP and DNS clients.
- **Compiler** — self-hosting TCC with `if`/`else`, `while`/`for`, and hex
  printing.
- **JexFS v3** — the default live rootfs: 32-bit block numbers, 4 KB blocks,
  extents, crc32c metadata and data checksums, a backup superblock, a
  single-transaction metadata journal with ordered data writes, hard links,
  symbolic links, and optional hashed directories.  `mkjexfs3` builds images,
  `jexfsck3` verifies them, `j3crash` crashes the real writer at every
  block-write boundary, and `jexfs2to3` converts v2 images.  The disk copy is
  mounted directly and the GRUB module's pages are returned to the PMM.
- **Persistence** — `make deliver` builds a hybrid ISO with the rootfs
  appended at the tail, so history and files survive reboots from read-only
  media.
- **Audio** — AC'97 bus-master PCM at 44.1 kHz/16-bit stereo, and `play` for
  MP3 files decoded straight out of JexFS; MP3s dropped in `rootfs/` are
  transcoded at image-build time.
- **Multitasking** — round-robin scheduler, `fork`/`waitpid`, signals,
  per-process page tables, per-task FPU state.
- **SMP** — both CPUs run the scheduler: ACPI MADT discovery, INIT-SIPI
  bring-up, per-CPU run queues with load spreading, per-CPU LAPIC timers,
  spinlock-guarded allocators and task lists, one TSS per core, IOAPIC routing,
  and TLB shootdown IPIs for safe kstack recycling.
- **Memory** — 4 KB bitmap PMM with next-fit allocation, an 8-class slab kheap
  with O(1) alloc/free and O(1) stats, paged kernel/user address spaces,
  reclaim, serialized `sbrk`, and MM regression tests.
- **Synchronization** — sleeping mutexes, completions for task↔ISR handshakes,
  spinlocks for short sections, and atomics for shared state; illegal sleeps
  panic loudly instead of deadlocking quietly.
- **Graphics** — DOS-style app platform: boot stays in VGA text mode and
  `paint`, `demo` and `doom` switch into a linear framebuffer on launch,
  restoring the prompt on exit.  Integer-only `libgfx` supplies primitives,
  input events and retained widgets.
- **Doom** — shareware as a built-in ring-0 app: WASD/mouse controls, AC'97
  sound effects, and build-time-rendered music.  See `src/doom/README.md`.
- **Shell** — tab completion, command history, `ps`/`kill`/`top`, and the vix
  editor.
- **Debugging** — panic screen with register dump and stack trace, `dmesg`,
  a GDB stub, ftrace-lite, a double-fault landing pad, a serial boot log, a
  spinlock watchdog in the debug flavor, `sym <addr>`, and a live lock-order
  validator (`lockdep`).
- **Disk image** — 64 MB, built by `make`.

## Verification

The suite has to stay green before feature work ships:

```bash
make run-test          # headless selftest, v2 root; exit 33 = pass
make run-test-v3       # production v3 image through the compat layer
make test-gfx-apps     # paint/demo screendumps, plus -smp on four CPUs
make test-gfx-doom     # Doom gameplay, pause menu, audio, mouse, text restore
make test-libgfx       # host ASan/UBSan tests for libgfx
make check-v3          # build and verify a v3 image on the host
make crash-sim         # crash the v3 writer/journal at every write boundary
```

## Not done

- [ ] PID 2 boot stack page: give the BSP task a proper kernel stack page so
  ISR frames never land on the real boot stack.
- [ ] Pipes and redirection.
- [ ] Ring-3 ELF apps: graphics/input syscalls and a userspace `libgfx_user.a`.
- [ ] Doom savegames: the VFS exposes no mkdir/unlink yet, so `.savegame/`
  cannot be created.
