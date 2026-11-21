/**
 * @file gfx_mode.h
 * @brief Runtime graphics-mode enter/leave API.
 *
 * Phase 2 is BSP-only and single-CPU.  The test-only selftest marker API is
 * compiled into the gfx-runtime flavor so headless captures can observe the
 * text → LFB → text round trip without a shell command.
 */

#ifndef GFX_MODE_H
#define GFX_MODE_H

#ifdef JEXOS_GFX

int gfx_mode_enter(void);
int gfx_mode_leave(void);

#ifdef JEXOS_GFX_RUNTIME
int gfx_runtime_selftest(void);
#endif

#endif /* JEXOS_GFX */

#endif /* GFX_MODE_H */
