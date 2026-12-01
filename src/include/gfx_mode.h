/**
 * @file gfx_mode.h
 * @brief Runtime graphics-mode enter/leave API.
 *
 * Entry runs on the BSP; APs are parked around every VBE call and released
 * afterwards.  The mode switch does not paint the mouse pointer: callers draw
 * their content first and then call mouse_redraw().  The test-only selftest
 * marker API is compiled into the gfx-runtime flavor so headless captures can
 * observe the text → LFB → text round trip without a shell command.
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
