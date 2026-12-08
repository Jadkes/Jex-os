# Doom on JexOS

Doom runs as a built-in ring-0 app, like `paint` and `music`.  That is the
short path: the kernel already owns the framebuffer and the input queue, so
the game needs no new syscalls, no ring-3 libc, and no user-space port.

## Layout

| Path | Contents |
|------|----------|
| `doomgeneric/` | Vendored [doomgeneric](https://github.com/ozkl/doomgeneric) (`e257a09`), minus the SDL/X11/Windows/Linux-vt platform files.  `Makefile` and `README.md` are upstream. |
| `include/` | Freestanding libc headers the engine includes, injected ahead of the system ones for Doom objects only. |
| `platform/doom_libc.c` | `FILE` over the VFS, printf/scanf, malloc family over kheap, POSIX stubs. |
| `platform/doom_main.c` | The `DG_*` hooks, palette blit, key mapping, and the app entry point. |
| `platform/doom_math64.c` | `__divdi3`/`__udivdi3`/`__moddi3`/`__umoddi3`; the kernel links no libgcc. |

## Game data

The shareware IWAD is not committed (`rootfs/` is gitignored).  The build
fetches it on demand:

```sh
make doom-wad            # rootfs/doom1.wad
make test-gfx-doom       # build, boot, play-check, quit, verify text mode
```

`doom1.wad` is 4,196,020 bytes, md5 `f0cefca49926d00903cf57551d901abe`.

Doom is compiled only into the `gfx-apps` flavor (`-DJEXOS_DOOM`), so the
default kernel stays lean.  Boot that image and type `doom`; Escape opens
the menu and "Quit Game" returns to the shell.

## How it fits the kernel

Doom is built with `-m80387` because the map code divides floats.  Per-task
x87 state save/restore makes that safe; see `src/arch/i386/fpu.c`.

The engine renders 320x200 at 8 bpp (`-DCMAP256`) into `DG_ScreenBuffer`.
`DG_DrawFrame` expands the palette into the 32-bpp VBE LFB with integer
scaling and letterboxing, so any mode `gfx_mode_enter()` provides works.

`DG_DrawFrame` holds a 35 fps budget, which is Doom's native tic rate.  The
guest side is not the limiting factor: in QEMU it sustains ~25-35 fps with the
blit as the only meaningful cost.  QEMU's GTK display, however, rescales the
guest surface on the *host* once per guest frame, and with `Zoom To Fit` on a
large window that host-side rescale - not JexOS - is what makes the picture
feel slow.  Cap the guest harder only costs smoothness; the useful knobs are
`-display gtk,gl=on` (GPU scaling, when the host driver supports it) and a
smaller window.

`doom_app_run` starts the game in a `kernel_fork_on(..., 0)` child.  Doom
exits from arbitrary depth (`I_Quit`, `I_Error`), so `exit()` becomes
`_task_exit()` and the shell's `waitpid()` reaps the task, then swaps the
console back to text mode.  The platform layer releases the zone, the screen
buffer and any leaked file handles after the reap so `doom` can be run again.

The keyboard driver consumes Shift/Ctrl/Alt keydowns, so `DG_GetKey()` polls
`keyboard_modifier_state()` and synthesizes the corresponding Doom key
transitions.  That is what turns Ctrl into `KEY_FIRE`.  W/A/S/D map to
forward/back and strafe; the arrows still turn, and Space is use.

Sound effects run through the AC'97 driver.  `doom_sound.c` caches the DMX
lumps as 8-bit PCM, mixes up to 16 channels, and resamples to the codec's
fixed 44.1 kHz stereo with a 16.16 step.  `Update()` mixes only the wall-clock
time since the previous call, so Doom's variable frame rate cannot flood the
ring, and `ac97_write()`'s back-pressure paces the mixer.

Music is MUS in the IWAD, which needs a synthesiser, so the build renders each
track once: `tools/mus2midi.py` converts the lump to SMF, `fluidsynth` renders
it through `$(SOUNDFONT)`, and `ffmpeg` packs a mono 48 kbit/s MP3.  At runtime
`doom_sound.c` streams that file with minimp3 inside the same mixer, so music
and effects reach AC'97 through one writer — no second task, no shared-ring
interleaving.  This needs `fluidsynth`, a SoundFont and `ffmpeg` on the build
host; only the `gfx-apps` flavor builds and packs the tracks.

Mouse motion and buttons arrive from the PS/2 driver as `INPUT_MOUSE_*`
events; `DG_GetKey()` accumulates them and posts one `ev_mouse` delta per tic.
That matters because `G_Responder()` assigns `mousex` rather than adding, so
posting per PS/2 packet threw away all but the last packet's motion (the
original "huge turn radius").  Deltas are scaled 8x for QEMU's small PS/2
units; Doom's Options -> Mouse Sensitivity slider still tunes it.  `apps.c`
already suspends the framebuffer pointer for graphics apps, so no cursor is
drawn over the game.

## Patches to the vendored engine

Three small changes, all in `doomgeneric/`:

* `i_system.c` - `I_Quit()` calls `exit(0)` unconditionally.  Upstream relied
  on the platform main loop to return; here exiting the task is the exit.
* `z_zone.c`, `z_zone.h` - add `Z_Shutdown()`.  Upstream freed the zone by
  dying with the process; the kernel outlives the game.
* `s_sound.c` - calls `DG_SetMusicName()` before `I_RegisterSong()`.  The
  music-module API gets the lump data but not its name, and the MP3 backend
  needs the name to find `/doom-<lump>.mp3`.

Everything else is upstream, including the GPLv2 text in `LICENSE`.
`include/SDL_mixer.h` is an empty shim because `i_sound.c` includes it for a
mixer constant that only the SDL backend uses.

## Not done yet

* Savegames: the VFS exposes no mkdir/unlink, so `.savegame/` cannot be
  created yet.  Loading a WAD and playing works.
