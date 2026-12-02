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

/** Cursor shapes the framebuffer pointer can wear. */
typedef enum {
    MOUSE_CURSOR_ARROW = 0,
    MOUSE_CURSOR_BRUSH,
} mouse_cursor_t;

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
 * Resumes pointer drawing if it was suspended.  Safe from task context.
 */
void mouse_redraw(void);

/**
 * mouse_suspend - Restore the pointer and stop drawing it
 *
 * Apps call this before repainting their content so the saved background
 * cannot be written back over fresh pixels.  Movement and button state keep
 * updating, so mouse_suspend()/mouse_resume() can bracket any redraw.
 */
void mouse_suspend(void);

/** Resume pointer drawing and re-save the background under it. */
void mouse_resume(void);

/**
 * mouse_set_cursor - Choose the pointer icon
 *
 * The pointer is repainted in place when it is visible.  Callers that bracket
 * a redraw with mouse_suspend()/mouse_resume() can set the shape in between:
 * the new icon is drawn on resume.  Unknown shapes are ignored.
 */
void mouse_set_cursor(mouse_cursor_t cursor);

#endif /* MOUSE_H */
