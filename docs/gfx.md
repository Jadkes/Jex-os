# Graphics — DOS-style shell and graphics app platform

The goal is **not** a desktop environment. It is a DOS-like text shell that
stays the normal boot experience, plus a reusable graphics library and apps
that the user launches by typing their name. The shell owns the screen in
text mode; a graphics app switches modes, takes over, and returns to the
text shell on exit.

Phase 0 is committed (`ad6d0ee`, `2e27110`, `d956572`, `48d2995`) and phase 1
is done: headless checks pass and the user confirmed `help` and `free` are
readable in `make run-gfx` with no ghosting. This document records the
decisions made so they are not relitigated, the architecture, and the exit
criteria for later phases. The phase table itself lives in `TODO.md` under
"Graphics (DOS-style app platform)".

## Decisions (locked)

| Topic | Decision | Reason |
|---|---|---|
| App model | **Hybrid**: built-in apps registered with the shell first, ring-3 ELF apps later | Gets the DOS-style UX working with the current kernel; migrate once the syscall surface exists |
| Screen model | **Runtime VBE switch**: text shell calls BIOS to enter 640x480x32 on app launch, back to text on exit | Authentic DOS behaviour; the normal boot never requests a graphics mode |
| Library scope | **Core primitives + input events + widgets** | Enough to build several real apps; each app does not reinvent buttons and menus |
| Default boot | Text shell stays the default; graphics is entered per-app | Matches the DOS model; no silent switch of `make run` |
| Phase 2 order | Prove the BIOS/LFB/text round trip on one CPU first, then add AP quiescing | Keeps the first spike small; the multi-CPU switch reuses the same thunk with APs parked around each BIOS call |
| Phase 2 trigger | Automatic selftest markers, not a user-visible shell command | Phase 5 owns the real launch path; the spike stays a test-only contract |

Explicit non-goals: full DE, window manager, splash screen, saving app data
to JexFS unless asked, and switching the default boot without a separate
decision.

## Phase table

| Phase | Work | Exit criterion | Status |
|---|---|---|---|
| 0 | VBE request isolation, LFB mapping, primitives, pixel readback + screendump | `test-gfx` / `gfx-shot` green; normal boot unchanged; boot-to-shell < 1 s | done |
| 1 | Framebuffer text console: 8x16 font, scrolling, software cursor | `help` / `free` readable in GTK; `run-test` green | done |
| 2 | **Runtime VBE mode switch spike**: text → LFB → text round trip on the BSP | Headless screendump proves both modes; failed switch leaves text shell alive; APs parked around each BIOS call | done (1 and 2 CPUs) |
| 3 | PS/2 mouse driver + input event queue | Pointer follows QEMU mouse, events reported on serial, clipped to screen | done (headless `test-gfx-input`) |
| 4 | `libgfx`: core primitives, text, blit, offscreen buffer, then widgets | Documented API; host ASan/UBSan tests; headless widget-demo screendump | done |
| 5 | App registry + first built-in apps, launched by name from the shell | Typing `paint` enters graphics and exit returns to the text shell with the prompt intact | done (headless `test-gfx-apps`) |
| 6 | Ring-3 ELF apps: graphics/input syscalls + userspace lib + rootfs injection | An app built as ELF launches by name and uses the same lib; a crash does not kill the kernel | planned |
| 7 | Decide whether graphics ever becomes the default boot | Explicit choice recorded here, no silent switch | open |

Phase 2 is first because every later phase depends on entering graphics
from the text shell. It is a **spike with a fallback**, not a feature: if the
BIOS path cannot be made reliable, the plan pauses for a decision rather
than silently reverting to a separate gfx flavor.

## Build and boot contract

| Flavor | Kernel | Video request | Ends at |
|---|---|---|---|
| default / debug / test / boottime | `jexos*.bin` | none, VGA text stays | shell or selftest exit |
| `gfx` | `jexos-gfx.bin` | Multiboot `VIDEO`, 640x480x32 | shell |
| `gfx-test` | `jexos-gfx-test.bin` | same | `isa-debug-exit` after the pixel selftest |
| `gfx-apps` | `jexos-gfx-apps.bin` | none at boot; per-command switch | text shell; `paint`/`demo` enter LFB and return |

`src/arch/i386/boot.s` emits the multiboot header fields only under
`JEXOS_GFX`. The normal test kernel's header flags are `0x00000003`; the
gfx test kernel's are `0x00000007` with mode `640`, `480`, `32`.
Gating matters: an unconditional VIDEO request would take the VGA text
console away from every boot before a framebuffer console exists.

These flavors are the **verification controls** for the pixel path, not the
product. Phase 2 adds a runtime switch so the normal text-flavor shell can
enter graphics. Until that exists, `make run-gfx` is the only way to see the
framebuffer console.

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
RGB field positions fail with a serial error and no drawing. The runtime
switch in phase 2 reuses this validation by feeding a freshly read mode
block into `gfx_init()`.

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

Phase 4 grows a stable `src/include/libgfx.h` on top of these primitives;
apps must not poke the LFB directly.

## Verification contract

Headless evidence (existing checks, must stay green):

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
confirmed visually; the kernel readback and the screendump agree. With
phase 1 the `gfx` flavor clears the bars and shows the framebuffer console;
`gfx-test` still exits before that, so `gfx-shot` keeps its pattern. This
is the only routine target allowed to open a GUI window.

Regression checks after any graphics change: `make run-test` (normal text
boot, no `[GFX]` lines, `SELFTEST PASS`), `make all` (no new warnings;
pre-existing `paging.c` strict-aliasing warnings still appear on a full
rebuild), `make check-v3` (0 failures), `make test-libgfx` (`libgfx: PASS`),
`make test-gfx-widgets` (`libgfx-demo: PASS`), `make test-gfx-apps`
(`gfx-apps: PASS`), `make test-gfx-apps-smp` (`gfx-apps: PASS` on four
CPUs), `make test-gfx-input` (`gfx-input: PASS`), and
`make test-gfx-console`.
(`gfx-console: PASS`, `gfx-console-help: PASS`). The latter types `help`,
waits for the pager, decodes the screendump with the kernel's 8x16 font, and
fails if scrolled lines are duplicated, overwritten, or left as ghosts.

Per-phase checks:

- Phase 2: `make test-gfx-runtime` boots the **text** flavor headless,
  switches modes from an automatic selftest, screendumps, verifies text
  before and the known pattern during LFB, then verifies text again. An
  invalid-mode query exercises the failure path without leaving text.
  `make test-gfx-runtime-smp` repeats it with two CPUs to cover AP parking.
- Phase 3: `make test-gfx-input` injects `mouse_move` / `mouse_button` through
  the QEMU monitor, checks two screendumps for the pointer outline at the
  reported coordinates, and verifies the old outline was restored.
- Phase 4: `make test-libgfx` runs clipping/primitive/widget tests under
  ASan and UBSan on the host; `make test-gfx-widgets` boots the real LFB and
  verifies a widget-demo screendump.
- Phase 5: `make test-gfx-apps` boots the `gfx-apps` flavor into the normal
  VGA text shell, types `paint`, injects a real PS/2 stroke, verifies the
  paint and restored-text screendumps, quits through Escape, then launches
  `demo` and verifies the shared-widget gallery before quitting again.
  `make test-gfx-apps-smp` reruns the round trip with `-smp 4`.
- Phase 6: launch the ELF version the same way and confirm a deliberate
  fault in it does not take down the shell.

## Phase 1 design: framebuffer text console

The existing `terminal_*` API is unchanged — roughly 600 call sites depend
on it. The framebuffer backend is selected by `gfx_is_ready()` inside
`terminal_initialize()`, `terminal_putchar()`, `terminal_write()` and
`terminal_setcolor()`; the VGA text path stays the default.
`gfx_console_init()` is called after `gfx_init()` to switch the backend,
clear the grid and redraw what has already been logged. Messages logged
before that switch are not redrawn; they remain in serial/klog and
`dmesg` can replay them.

Decisions made during implementation:

- **Font.** Rasterized Noto Sans Mono Regular, 8x16, SIL OFL 1.1. The
  generated glyph data lives in `src/include/gfx_font.h` with source and
  licence attribution; `third_party/NOTO-SANS-MONO-OFL.txt` carries the
  licence. No IBM VGA ROM was copied.
- **Grid.** 640x480 with 8x16 glyphs gives 80x30 cells, but the terminal
  constants stay at 80x25 so shell layout does not change; the bottom
  80 px are unused by the console.
- **Cursor.** The VGA hardware cursor does not apply to an LFB. A software
  underline cursor is drawn into the cell; `update_cursor()` is a no-op
  for the framebuffer backend.
- **Scrolling and colour.** Rows move with a bulk copy through the mapped
  LFB, not `putpixel` loops. The copy covers all 16 raster lines of every
  character cell; copying only the first line leaves the rest of each glyph
  behind and corrupts the previous text row. The 16 VGA attribute colours
  map through a table built from `gfx_rgb()`; fg/bg come from the existing
  attribute byte.
- **Repeated init.** `clear`, `panic` and the editor call
  `terminal_initialize()` again; each call clears the framebuffer console
  just like the VGA one, without reinitialising the LFB.

Phase 1 is done: `help` and `free` were confirmed readable in the
`make run-gfx` window, `run-test` is green, and the normal boot still has no
`[GFX]` output.

## Architecture

```
text shell (VGA, normal boot)
    │  user types "paint"
    ▼
app registry lookup ──► needs_gfx? ──► gfx_mode_enter()
                                          │  BSP only, APs quiet
                                          │  int 10h AX=4F02 BX=4142
                                          │  re-read VBE mode block
                                          │  map LFB, switch console
                                          ▼
                                    app->run(argc, argv)
                                          │  libgfx core / input / widgets
                                          ▼
                                     gfx_mode_leave()
                                          │  int 10h AX=4F02 BX=0003
                                          │  re-init VGA terminal, redraw prompt
                                          ▼
text shell prompt restored
```

## Phase 2 — runtime VBE switch (foundation)

There is no protected-mode BIOS call path in the tree today. Only the
bootloader (`bootsect.s`, `loader.s`) and SMP trampoline contain real-mode
code. The switch therefore needs new assembly infrastructure:

- A low-memory thunk page (candidate: physical `0x9000`, one page) copied
  from the kernel. It must not collide with the SMP trampoline at `0x1000`
  or the loader's kernel buffer at `0x10000`.
- BSP-only execution with interrupts off and paging temporarily disabled;
  save/restore CR0, CR3, GDT and IDT. All APs must be quiet while the BSP is
  in real mode, so graphics apps are pinned to the BSP.
- VBE calls via `int 0x10`: `AX=0x4F02, BX=0x4142` to set the mode,
  `AX=0x4F01` with `ES:DI` pointing at a low-memory buffer to read the mode
  block back. The returned block is copied into kernel memory and fed to a
  refactored `gfx_init()` that accepts mode info rather than fetching it
  only from the multiboot structure.
- Restore with `AX=0x4F02, BX=0x0003` (80x25 text), then
  `terminal_initialize()` and a shell redraw.

Fallback contract: if the mode set or mode-info read fails, log the failure
on serial, leave the VGA text console untouched, and have the app launch
return an error. The shell never dies because a graphics call failed.

Implementation order:

1. Refactor `gfx_init()` so a freshly read `vbe_mode_info_t` can be validated
   and mapped without multiboot info, and add an unmap path for leaving LFB.
2. Add the low-memory thunk and a C wrapper for `4F01h` / `4F02h`.
3. Add `gfx_mode_enter()` / `gfx_mode_leave()`.
4. Add a `gfx-runtime` flavor whose selftest performs text → LFB → text and
   prints markers for headless screendumps.
5. Add `smp_quiesce()` / `smp_resume()` with a dedicated IPI and per-CPU LAPIC
   timer save/restore, then rerun with more than one CPU.

Risks to prove in the spike: low-memory conflicts, BIOS availability (QEMU
supports VBE 0x4142; real hardware may differ), and paging restore
correctness. No app, library or widget code is written until this round
trip is proven.

**Result:** the thunk lives at physical `0x9000`; its register block is at
`0x9400` and the 256-byte mode-info buffer at `0x9500`. `4F01h` uses the bare
mode `0x0142`; bit 14 is added only for the `4F02h` set-mode call (`0x4142`).
`make test-gfx-runtime` boots the `gfx-runtime` flavor in VGA text, waits for
`GFXRT text-before`, switches to the LFB and checks `GFXRT gfx-active`, then
checks `GFXRT text-restored` and `GFXRT fallback-ok` before `GFXRT PASS`. The
host script fails fast on any `GFXRT FAIL` marker.

`vbe_bios_call()` parks every online AP with interrupts masked on the BSP
before entering the thunk, and releases them afterwards. A dedicated IPI
(vector 50) carries the park request; release is a shared-flag write that the
parked APs poll. Each AP saves and masks its LAPIC LVT timer before
acknowledging the park, and restores the exact value on release. This keeps
AP task switches and IPIs away from the window where the BSP's IDTR points at
the real-mode IVT and paging is torn down. `make test-gfx-runtime-smp` runs
the same round trip with `-smp 2`; both CPU counts pass headlessly.

A four-CPU run later exposed a latent bug in that path:
`lapic_send_fixed_ipi()` wrote the destination into `ICR_LOW`'s reserved bits
instead of `ICR_HIGH`, so every park IPI went to whatever LAPIC the last
INIT/STARTUP send had left in `ICR_HIGH`. With two CPUs that happened to be
the target; with four the BSP spun forever waiting for APs that were never
interrupted, wedging `gfx_mode_enter()` before the app started. The same
misrouting silently starved TLB-shootdown IPIs. The destination now goes to
`ICR[63:56]`, and `make test-gfx-apps-smp` runs the paint/demo round trip
with `-smp 4`.

## Phase 3 — input

Implemented in `drivers/mouse.c`, `drivers/input.c`, and the existing
keyboard path.

- PS/2 mouse: the controller probe disables both ports, enables the
  keyboard and auxiliary interrupt bits, then sends commands with the
  `0xD4` "next byte is for the mouse" prefix. Without that prefix QEMU (and
  real hardware) routes the reset and stream commands to the keyboard.
  Mouse replies are read only when status bit 5 says the auxiliary output
  buffer is full; polling plain OBF can return a keyboard byte instead.
- Packets are the standard 3-byte relative format. X/Y signs and overflow
  bits are decoded, Y is inverted for framebuffer rows, and the position is
  clipped to `width - POINTER_W` / `height - POINTER_H`. The pointer is a
  12x16 bitmap whose background pixels are saved before drawing and restored
  before each move. Two icons share the box and the clipping rules: an arrow
  and a brush. Both use a white outline over a black core, so the icon stays
  legible on the dark toolbar and the white canvas without per-frame
  background sampling; `mouse_set_cursor()` swaps them in place.
- Keyboard press/release codes are submitted as `INPUT_KEY` events while the
  existing `keyboard_read()` ring buffer keeps feeding the shell
  unchanged. Controller protocol replies (`0xFA`, `0xAA`, `0xFE`) are
  filtered so a mouse probe cannot surface as a phantom keystroke.
- `input_event_t` carries `INPUT_KEY`, `INPUT_MOUSE_MOVE`, and
  `INPUT_MOUSE_BUTTON` through one 64-slot ring. `input_poll()` is
  non-blocking; `input_wait()` parks on a completion. Both PS/2 interrupts
  submit under an IRQ-saving lock, and the completion survives a signal
  that arrives before a waiter.
- `make test-gfx-input` boots the `gfx-input` flavor, which holds LFB for
  ten seconds while the host injects relative motion and button changes.
  The host reads the `INPUT mouse` coordinates from serial, screendumps
  twice, and verifies that the arrow's outline and core cells are painted
  at the new position and absent from the old one with
  `tools/check_gfx_pointer.py`.

## Phase 4 — `libgfx`

Implemented in `src/include/libgfx.h`, `src/lib/libgfx.c` and
`src/lib/libgfx_widgets.c`. The kernel is built with `-mno-80387`, so the
whole library is integer-only: no floats, no libc, and no 64-bit arithmetic
(the kernel links with `-nostdlib`, so `__muldi3`/`__udivdi3` would be
undefined).

**Core.** `lg_surface_t` wraps caller-owned pixels with width, height, stride
and RGB field positions. Colours are canonical `0x00RRGGBB`; every read and
write converts through the surface's positions, so the same drawing code
works on the LFB (whose positions come from VBE) and on a canonical offscreen
buffer. The surface is never allocated by the library: the caller supplies
the buffer, which keeps `libgfx` usable from kernel, userspace and the host
test without an allocator dependency.

Primitives: `lg_surface_clear`, `pixel`, `fill_rect`, `rect`, Bresenham
`line`, midpoint `circle`, `fill_circle`, `triangle`, `fill_triangle`
(half-space rasterisation), clipped `blit` with format conversion, and
`text` / `text_bg` using the existing 8x16 raster font. Every primitive clips
against the surface, including negative and fully-off-screen rectangles and
source/destination blit rectangles. Offscreen rendering is
`lg_surface_init()` on a local buffer followed by `lg_surface_blit()` to the
framebuffer.

**Widgets.** `lg_ui_t` owns the root widget, focus, the pointer-capture target
and an `lg_theme_t`. `lg_window_t`, `lg_button_t`, `lg_menu_t` and
`lg_textfield_t` all embed `lg_widget_t` and draw only through the core.
Windows draw a body, border and title bar; buttons track press state and
activate on click or Enter/Space; menus open a dropdown, support arrow-key
selection and dismiss on an outside click; text fields edit a caller-owned
buffer with cursor movement, Backspace and Delete. `lg_ui_dispatch()` routes
pointer and key events, Tab/Shift-Tab move focus in draw order, and later
siblings are topmost for hit-testing so popups can extend outside a parent.

Deliberate scope choices: no alpha blending yet (opaque apps do not need it),
no window manager or overlapping-window damage tracking, no widget
allocation, and menu rows are the fixed 18 px used by the demo and checker.

**Verification.**

```
make test-libgfx
  libgfx: PASS
```

`tools/test_libgfx.c` builds the library on the host with
`-fsanitize=address,undefined` and checks clipping in all four directions,
line/rect/circle/triangle output, source- and destination-clipped blits,
canonical and BGR pixel packing, glyph pixels, Tab focus order, button
click/keyboard activation, text-field editing, menu open/select/dismiss and
hover tracking.

```
make test-gfx-widgets
  libgfx-demo: desktop        ok (32, 64, 96)
  libgfx-demo: title          ok (64, 80, 96)
  libgfx-demo: window         ok (48, 56, 64)
  libgfx-demo: button         ok (192, 192, 192)
  libgfx-demo: field          ok (240, 240, 255)
  libgfx-demo: menu-bar       ok (192, 192, 192)
  libgfx-demo: menu-highlight ok (0, 0, 128)
  libgfx-demo: border         ok (0, 0, 0)
  libgfx-demo: button-label   ok (43 pixels)
  libgfx-demo: field-text     ok (103 pixels)
  libgfx-demo: PASS
```

The `gfx-widgets` flavor switches to the LFB, draws a libgfx window with a
button, focused text field and open menu, dwells for a screendump, then
restores VGA text. `tools/check_libgfx_demo.py` verifies the same colours
and text pixels through QEMU's output, so host tests and the real
framebuffer path cannot drift apart silently.

## Phase 5 — built-in apps, DOS style

```c
typedef struct {
    const char* name;       /* typed in the shell */
    const char* description;
    int         needs_gfx;
    int       (*run)(int argc, char** argv);
} app_desc_t;
```

`src/include/apps.h` declares the descriptor and the registry;
`src/apps/apps.c` holds the static table (`paint`, `demo`, `music`). Apps are
compiled only under `JEXOS_GFX`, so the text-only kernel pays nothing for
the registry.

`execute_command()` in `src/bin/shell.c` calls `shell_try_app()` after its
built-in `strcmp` chain and before the "Unknown" branch. `app_lookup_line()`
matches the first token, so `paint` and `paint foo` both resolve without
changing the existing parser. `app_launch()` owns the mode transition:
`gfx_mode_enter()` when `needs_gfx`, stale input is flushed so the launching
Enter cannot press an app button, the entry point runs, then
`gfx_mode_leave()` restores VGA text and the prompt even when the app
returns an error. Serial markers (`APP launch`, `<APP> active`, `APP exit`)
make the round trip observable headlessly.

The `gfx-apps` flavor (`-DJEXOS_GFX -DJEXOS_GFX_APPS`, without
`JEXOS_GFX_RUNTIME`) skips the boot-time `gfx_init()`, so the normal boot
stays in VGA text with the shell until a command asks for graphics. The
`demo` and `gfx-widgets` flavors still request the LFB at boot for their
own selftests.

**Applets.** `src/apps/paint.c` is the first app: a 64 px toolbar with eight
colour swatches, Clear and Quit buttons, and a freehand canvas. Strokes are
drawn incrementally with Bresenham instead of repainting the canvas, so the
test proves input dispatch → incremental drawing → LFB. The pointer switches
to the brush icon while it is over the canvas and returns to the arrow over
the toolbar. `src/apps/demo.c` is the second app and reuses the same widget
set (window, buttons, focused text field, open menu) without touching paint
code.

**Button releases.** The mouse driver reports each button event with the
mask *after* the change, so a release carries `INPUT_BUTTON_LEFT` clear.
Paint originally dispatched only events where that bit was set (or a stroke
was active), which silently dropped every release over a toolbar button:
`lg_ui_dispatch()` never received `LG_EVENT_POINTER_UP`, so Clear and Quit
did nothing while demo's unconditional dispatch worked. Paint now tracks the
left-button transition and forwards both edges, and `make test-gfx-apps`
clicks Clear and Quit with the injected mouse instead of leaving through
Escape.

**Pointer damage.** Both apps bracket every canvas repaint with
`mouse_suspend()` / `mouse_resume()`, and `gfx_mode_leave()` suspends the
pointer while the LFB is still mapped. Without this, the pixels saved under
the pointer at its old position are written back after the app has already
painted, leaving a stale patch. Movement and button state keep updating
while suspended, so the pointer simply reappears at its current position on
resume.

**Name collisions.** `shell_try_app()` sits *after* the built-in `strcmp`
chain, so an app whose name is also a built-in never launches. That is
exactly what happened when the player took the name `music`: the shell
matched its old four-note jingle first and the app looked like a no-op. The
jingle is now `tune`, and `music` belongs to the player.

**MP3 player.** `src/apps/music.c` is the third app and deliberately stresses
the whole stack at once. `jexfs_readdir()` enumerates the root, the list is
sorted by name in the app so image build order cannot move a row, and
selecting a track hands it to `src/drivers/player.c`. The transport runs in
its own kernel task, requested on CPU 1 with `kernel_fork_on(..., 1)`, so on
an SMP machine CPU 1 decodes while the UI on CPU 0 keeps drawing; on a
single-CPU machine the fork falls back to load placement and the two tasks
time-share. `PLAYER decode cpu=` in the boot log records where it actually
landed, so the test can assert `1` for SMP and `0` for the fallback.

The decoder blocks for real time and needs ~24 KB of stack, which is why it
does not run on the shell task. The player bridges the existing blocking
`mp3_decode_file()` with a shared control block, a PCM sink that publishes
position, and a per-frame stop callback: pause is a sleep loop inside that
callback, and stop/seek abort the decode with `-EINTR`. Seek is a byte-offset
restart through `fs_seek` (`mp3_decode_file_at()`), so a jump costs one
decoder resync instead of decoding the whole prefix. `ac97_flush()` halts
the bus master and drops the software ring, making stop/pause/seek immediate
instead of draining the queued tail. Duration is estimated from the file
size and the 96 kbit/s image bitrate; a true frame scan is deferred.

`make test-gfx-music` boots the `gfx-apps` flavor with `-device AC97` and a
null backend (`out.mixing-engine=off`, so the voice still advances at the
programmed rate), types `music`, clicks the first row (proving the list
hit-test), walks down with the arrow keys to the four-second `test.mp3`,
plays it, seeks by clicking the bar, pauses, resumes, stops and quits. The
row is read from the app's own sorted track list rather than assumed, so a
new file in `rootfs/` does not move the target. The long real tracks are
skipped on purpose: playback is paced by the ring, so a four-minute song
would make the test take four minutes. Serial markers gate every step, and
`tools/check_music.py` verifies the list field, the selected-row highlight,
the panel, and that the progress fill is present after the seek and gone
after stop. `make test-gfx-music-smp` reruns it on two CPUs.

**Input bugs the player exposed.** Pressing and releasing Shift inside the
app left the shell in uppercase: the keyboard driver dropped `0xAA` as the
controller's self-test reply, but `0xAA` is also the left-Shift break code,
so `shift_held` never cleared. The filter now drops only replies that cannot
be scancodes (`0xFA`, `0xFE`, `0x00`). The same pass found the libgfx key
constants on a shifted numbering of their own (`LG_KEY_UP 0x83` where the
driver sends `KEY_UP 0x80`), which had silently broken arrow navigation in
menus and the track list. The constants now mirror `keyboard.h`, and
`libgfx_widgets.c` static-asserts the match. The harness now presses and
releases Shift before quitting and then relaunches the player from the
shell, so a latched modifier fails the run instead of shipping.

**Scheduler fix exposed by Phase 5.** The original idle path called `hlt`
inside an interrupt-nested `task_switch_impl`. Each timer tick then nested
another switch frame, growing the kernel stack by `0x9C` per tick until the
blocked task's saved context was corrupted and `iret` jumped through garbage
(`CS=0x2cb4`, `IP=0`). The fix is twofold: an interrupt-driven switch with
nothing runnable returns to the interrupted `hlt` instead of halting in the
nested frame, and a scan that picks the already-running task continues on
the live stack instead of reloading a saved `eip`/`esp` that may point into
an interrupt frame which has since unwound.

**Verification.**

```
make test-gfx-apps
  gfx-apps: toolbar        ok (48, 56, 64)
  gfx-apps: canvas         ok (255, 255, 255)
  gfx-apps: swatch-red     ok (255, 0, 0)
  gfx-apps: selection      ok (255, 255, 255)
  gfx-apps: clear-face     ok (192, 192, 192)
  gfx-apps: stroke-start   ok (255, 0, 0)
  gfx-apps: stroke-mid     ok (255, 0, 0)
  gfx-apps: off-stroke     ok (255, 255, 255)
  gfx-apps: title-text     ok (181 pixels)
  gfx-apps: paint PASS
  gfx-apps: cleared-start  ok (255, 255, 255)
  gfx-apps: cleared-mid    ok (255, 255, 255)
  gfx-apps: canvas         ok (255, 255, 255)
  gfx-apps: clear-face     ok (192, 192, 192)
  gfx-apps: paint-cleared PASS
  gfx-text[restored]: PASS
  gfx-apps: demo PASS
  gfx-apps: PASS

make test-gfx-music
  music: header         ok (64, 80, 96)
  music: selection      ok (0, 0, 128)
  music: progress       ok (3080 pixels)
  music: paused PASS
  music: progress       ok (0 pixels)
  music: stopped PASS
  music: PASS
```

`tools/gfx-apps-shot.sh` drives the round trip through the QEMU monitor. It
walks the pointer home in `-127` single-packet steps before the stroke:
QEMU caps a PS/2 delta at 127 and keeps the remainder pending, so a large
negative move followed immediately by a positive one merges them and the
positive part is swallowed by the clamp at the origin. The script also
waits for the reported position after each step, so the stroke starts at a
known `(100,100)` and `tools/check_gfx_apps.py` can check exact pixels.
After the stroke it clicks Clear, verifies the canvas went white through a
second screendump, then clicks Quit and verifies the text mode came back —
so a dropped button release fails the suite instead of shipping silently.

## Phase 6 — ring-3 ELF apps

- Add syscalls wrapping the stable `libgfx` and input surfaces. Kernel apps
  call the library directly; ELF apps call the same operations through
  syscalls.
- Build a userspace `libgfx_user.a` with the same headers, and link sample
  apps into ELF binaries injected into the v2 rootfs by `mkjexfs`.
- The shell already has `execve_file()` and a `./` fork path; add a small
  app-directory lookup so typing a name finds the ELF without `./`.
- Keep the built-in registry for tools that must stay in-kernel. A buggy
  ELF app dies on its own; this is the point of the migration.

## Phase 7 — default boot decision

Record an explicit choice in this document: stay text-boot with per-app
graphics, or make graphics the default. No code changes happen in this
phase until that choice is made.

## Constraints

- Kernel stays integer-only except `drivers/mp3.o`; `libgfx` uses integer
  and fixed-point math only.
- Runtime VBE switching is BSP-only with APs quiet; graphics apps are pinned
  to the BSP.
- Never commit `config/` or `data/`.
- Do not start a live v3 rootfs switch as part of graphics work; the v2 rootfs
  stays live.
- Keep routine verification headless and serial-based; only `make run-gfx`
  and a future DOS-style visual check may open a GUI window.
- Commit only on an explicit ask, split by concern, with no co-authored or
  assisted-by tags.
