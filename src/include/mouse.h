/*
 * mouse.h - PS/2 mouse and framebuffer pointer
 *
 * Purpose: Expose the auxiliary-input device state to graphics code.
 *
 * Thread-safety: Position and button reads are atomic snapshots.  The pointer
 *          is redrawn from the mouse interrupt, so callers must not write the
 *          framebuffer region it occupies while mouse input is enabled.
 */

#ifndef MOUSE_H
#define MOUSE_H

#include <stdint.h>

/** True once the PS/2 auxiliary device answered its reset and streamed. */
int mouse_is_ready(void);

/** Copy the clipped pointer position into the supplied outputs. */
void mouse_position(uint16_t* x, uint16_t* y);

/** Return the current INPUT_BUTTON_* mask. */
uint8_t mouse_buttons(void);

/**
 * mouse_redraw - Save the background and draw the pointer at its position
 *
 * Call after painting content, not before: the pointer saves the pixels
 * underneath so it can restore them on the next move.  Redrawing before the
 * app paints leaves a stale save buffer that later overwrites fresh content.
 * Safe to call from task context.
 */
void mouse_redraw(void);

#endif /* MOUSE_H */
