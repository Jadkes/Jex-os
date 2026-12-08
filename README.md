# JexOS v0.9.0

A 32-bit x86 hobby OS written from scratch: freestanding C, a full network
stack, symmetric multiprocessing, multitasking, a journaled filesystem, and a
self-hosting TCC compiler.

Feature status and roadmap: [STATUS.md](STATUS.md).

## Screenshots

![Pinging google.com from JexOS](assets/jexos-ping.png)

![Editing a C file with vix inside JexOS](assets/jexos-vix.png)

## Quick start

```bash
make              # build kernel + disk + boot image
make run          # boot in QEMU via GRUB (default)
make run-native   # boot via the custom two-stage bootloader
make run-gfx      # graphics console in a QEMU window
make run-test     # headless selftest; exit 33 = pass, 7 = fail, 124 = hang
```

`make help` lists every target, including the graphics, filesystem and
boot-timing checks.  `make FLAVOR=debug iso` builds a verbose serial build;
`make FLAVOR=test iso` builds the selftest kernel.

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

## Contributing

Educational project. Network protocol bugs, driver improvements, and shell
features are all welcome.
