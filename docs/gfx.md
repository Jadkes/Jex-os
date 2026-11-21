# Graphics — linear framebuffer path

Graphics is a separate, flavor-gated build. The normal kernel keeps the
VGA text console and never asks GRUB to switch video modes; `FLAVOR=gfx`
requests a 640x480x32 linear framebuffer, maps it, and draws. Phase 0 is
complete and committed (`ad6d0ee`, `2e27110`, `d956572`, `48d2995`).

This document records the decisions already made so they are not relitigated,
and the exit criteria for the phases after phase 0. The phase table itself
lives in `TODO.md` under "Graphics (flavor-gated)".

## Phase table

| Phase | Work | Exit criterion | Status |
|---|---|---|---|
| 0 | VBE request isolation, LFB mapping, primitives, pixel readback + screendump | `test-gfx` / `gfx-shot` green; normal boot unchanged; boot-to-shell < 1 s | done |
| 1 | Framebuffer text console: 8x16 font, scrolling, software cursor, so the shell is usable in gfx mode | `help` / `free` readable in the GTK window; `run-test` still green | planned |
| 2 | PS/2 mouse driver + pointer drawing | Cursor tracks the QEMU mouse, coordinates reported on serial | planned |
| 3 | Tiny paint app (mouse-driven canvas) | Draw / clear works in the gfx flavor | planned |
| 4 | Decide whether gfx becomes the default boot | Explicit choice recorded here, no silent switch | open |

Phase 1 is the priority: without a visible shell the gfx build is only a
test pattern. Phases 2–3 are a single interactive feature split in two so
the input path can be verified before the app is written.

## Build and boot contract

| Flavor | Kernel | Video request | Ends at |
|---|---|---|---|
| default / debug / test / boottime | `jexos*.bin` | none, VGA text stays | shell or selftest exit |
| `gfx` | `jexos-gfx.bin` | Multiboot `VIDEO`, 640x480x32 | shell |
| `gfx-test` | `jexos-gfx-test.bin` | same | `isa-debug-exit` after the pixel selftest |

`src/arch/i386/boot.s` emits the multiboot header fields only under
`JEXOS_GFX`. The normal test kernel's header flags are `0x00000003`; the
gfx test kernel's are `0x00000007` with mode `640`, `480`, `32`.
Gating matters: an unconditional VIDEO request would take the VGA text
console away from every boot before a framebuffer console exists.

`make run-gfx` boots `build/run-jexos-gfx.iso` (no rootfs module) with the
rootfs attached as `-hda`, and `GRUB_TIMEOUT=0`. Do not replace that with
`jexos-gfx.iso`: embedding the 64 MB rootfs module in the CD image makes
GRUB read all of it off the ISO, which cost ~6.6 s of boot time. The
module-free layout plus a zero menu wait brings kernel entry to ~0.74 s
and shell ready to ~0.94 s. This is the same trap already documented for
the normal `run` target under "Boot Performance" in `TODO.md`.

The graphics code itself is not a boot-time cost: the boottime flavor with
`JEXOS_GFX` enabled measured 347 ms kernel entry to shell, versus 359 ms
baseline. LFB mapping and the selftest take under 2 ms together.

## Hardware handoff

Observed from GRUB in QEMU: VBE mode `0x4142`, 640x480, 32 bpp, pitch 2560
bytes, LFB physical `0xfd000000`, memory model 6 (direct color), masks
`r=8/16 g=8/8 b=8/0` — XRGB8888 in a little-endian 32-bit word.

`vbe_mode_info_t` in `src/include/multiboot.h` follows the VBE 3.0 layout.
The offsets used by the driver are checked host-side: `bytes_per_scan_line`
16, `bits_per_pixel` 25, `memory_model` 27, `phys_base_addr` 40. The
pointer in `multiboot_info` is physical; `gfx_init()` dereferences it after
paging is active, where the low physical memory is identity-mapped.

`0xfd000000` lies above the kernel's 512 MB identity map, so `gfx_init()`
maps `(fb_bytes + 4095) / 4096` pages (300 for this mode) with
`map_page(PAGE_PRESENT | PAGE_RW)` and `invlpg` per page. The virtual base
is `0xF0001000`, deliberately one page off a 4 MB boundary:
`get_table_in()` self-maps PTE[0] of every new page table for the scratch
window, so mapping the LFB at a PDE base would overwrite that self-map and
break later non-current page-table access.

Only direct-color 32 bpp is accepted. Text mode, packed 24 bpp and missing
RGB field positions fail with a serial error and no drawing.

## Driver API

`src/include/gfx.h` exposes:

- `gfx_init()` — validate mode, map LFB, record geometry and RGB positions.
- `gfx_is_ready()` / `gfx_get_info()` — backend selection and geometry.
- `gfx_rgb(r, g, b)` — pack components using the mode's field positions.
- `gfx_putpixel()`, `gfx_fill_rect()`, `gfx_clear()` — clipped primitives;
  rectangles use row stride from `bytes_per_scan_line`, not width * 4.
- `gfx_selftest()` — draw the pattern and read four pixels back; returns
  the number of failures.

`kernel_main()` calls `gfx_init()` immediately after `initcalls_run()`,
because paging is live only after the early initcalls. `terminal_initialize()`
runs earlier (before the initcalls), which matters for phase 1: a
framebuffer backend must be enabled after `gfx_init()` and must also work
for later `terminal_initialize()` calls from `clear`, `panic` and the
editor.

## Verification contract

Headless evidence (both must stay green):

```
make test-gfx
  [GFX] ready: 640x480 32bpp pitch=2560 phys=0xfd000000 virt=0xf0001000 pages=300
  [GFX] selftest PASS (4/4 pixels)
  GFX SELFTEST PASS                      (QEMU exit 33)

make gfx-shot
  gfx-shot: red   at (10,10) ok (255, 0, 0)
  gfx-shot: green at (223,10) ok (0, 255, 0)
  gfx-shot: blue  at (436,10) ok (0, 0, 255)
  gfx-shot: white at (320,240) ok (255, 255, 255)
  gfx-shot: PASS (4/4 pixels)
```

`gfx-shot.sh` boots headless, waits for the serial selftest marker, asks
the QEMU monitor for a PPM, and `check_gfx_ppm.py` verifies the four
points. It needs `socat` and `python3`. `test-gfx` needs neither.

Visual evidence: `make run-gfx` opens a GTK window on purpose. The pattern
is three full-height vertical bars — red (left), green (middle), blue
(right) — with a 16x16 white square at the centre. Leftmost red was
confirmed visually; the kernel readback and the screendump agree. This is
the only target allowed to open a GUI window during routine verification.

Regression checks after any graphics change: `make run-test` (normal text
boot, no `[GFX]` lines, `SELFTEST PASS`), `make all` (0 warnings),
`make check-v3` (0 failures).

## Phase 1 design: framebuffer text console

Keep the existing `terminal_*` API — roughly 600 call sites depend on it.
Add a framebuffer backend selected by `gfx_is_ready()` inside
`terminal_initialize()`, `terminal_putchar()`, `terminal_write()` and
`terminal_setcolor()`, and leave the VGA text path as the default. Add a
late `gfx_console_init()` after `gfx_init()` that switches the backend,
clears the grid and redraws whatever has already been logged.

Open details to settle before writing code:

- **Font.** No glyph data exists in the tree today. Either vendor a freely
  licensed 8x16 face with its source and licence recorded, or generate a
  small 5x7 ASCII set in-tree. Do not copy an unclear-licence IBM VGA ROM.
- **Grid.** 640x480 with 8x16 glyphs gives 80x30 cells, while the current
  terminal constants are 80x25. Either keep the 80x25 contract and leave
  the bottom 80 px unused, or introduce separate console dimensions.
  Prefer keeping 80x25 so shell layout does not change.
- **Cursor.** The VGA hardware cursor does not apply to an LFB. Draw a
  software cursor (inverse cell or underline) and make `update_cursor()`
  a no-op or redirect it.
- **Scrolling and colour.** Move rows with a bulk copy through the mapped
  LFB, not `putpixel` loops. Map the 16 VGA attribute colours through a
  table built from `gfx_rgb()`; fg/bg come from the existing attribute byte.

Phase 1 is done when `help` and `free` are readable in the `make run-gfx`
window, `run-test` is still green, and the normal boot still has no
`[GFX]` output.

## Phases 2–4

- **Phase 2 — PS/2 mouse.** Decode the 3-byte packet (buttons, X/Y deltas),
  clip to the framebuffer, track a pointer as a small rectangle with
  save/restore behind it. The PS/2 controller already exists; only the
  mouse device and packet decoding are new. QEMU's default PS/2 mouse is
  relative, so no absolute-coordinate shortcut.
- **Phase 3 — Paint.** Mouse-driven canvas: colour selection from the
  keyboard, draw/clear, and a small status line. Persistence through
  JexFS is out of scope until someone asks for it.
- **Phase 4 — Default boot.** Keep the builds separate until this phase is
  explicitly decided. Switching the default boot is a visible change and
  must not happen as a side effect of finishing the console.

## Constraints

- Kernel stays integer-only except `drivers/mp3.o`; the framebuffer path
  uses no floating point.
- Never commit `config/` or `data/`.
- Do not start a live v3 rootfs switch as part of graphics work.
- Keep tests headless and serial-based; only `make run-gfx` opens a window.
- Commit only on an explicit ask, split by concern, with no co-authored or
  assisted-by tags.
