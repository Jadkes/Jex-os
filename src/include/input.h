/*
 * input.h - Shared keyboard and mouse event queue
 *
 * Purpose: Give graphics apps one place to consume input instead of reading
 *          the PS/2 hardware directly.  Keyboard and mouse ISRs submit
 *          events; a task polls or blocks on the same queue.
 *
 * Design: Events are value-copy structs, so there are no lifetime rules for
 *          the caller.  The ring is protected by an IRQ-saving spinlock
 *          because both PS/2 ports have independent interrupt sources.  A
 *          completion parks consumers until the next event arrives.
 *
 * Thread-safety: input_submit() is safe from ISR or task context.  input_wait()
 *          may sleep and must be called from task context only.
 */

#ifndef INPUT_H
#define INPUT_H

#include <stdint.h>

typedef enum {
    INPUT_KEY = 0,
    INPUT_MOUSE_MOVE,
    INPUT_MOUSE_BUTTON,
} input_event_type_t;

#define INPUT_MOD_SHIFT      0x01u
#define INPUT_MOD_CTRL       0x02u
#define INPUT_MOD_ALT        0x04u

#define INPUT_BUTTON_LEFT    0x01u
#define INPUT_BUTTON_RIGHT   0x02u
#define INPUT_BUTTON_MIDDLE  0x04u

typedef struct {
    uint8_t  type;       /**< input_event_type_t */
    uint8_t  pressed;    /**< 1 for key/button down, 0 for up */
    uint8_t  key;        /**< ASCII or KEY_* code for INPUT_KEY */
    uint8_t  modifiers;  /**< INPUT_MOD_* mask */
    uint8_t  buttons;    /**< INPUT_BUTTON_* mask for mouse events */
    int16_t  dx;         /**< relative motion in framebuffer coordinates */
    int16_t  dy;
    uint16_t x;          /**< clipped pointer position */
    uint16_t y;
} input_event_t;

/** Prepare the queue.  Called once from an early initcall. */
void input_init(void);

/**
 * input_submit - Enqueue one event from an ISR or task
 * @event: event to copy into the queue
 * @return 0 on success, -1 when the queue is full (event dropped)
 */
int input_submit(const input_event_t* event);

/**
 * input_poll - Take the next event without blocking
 * @event: destination for the event
 * @return 0 when an event was returned, -1 when the queue is empty
 */
int input_poll(input_event_t* event);

/**
 * input_wait - Block until an event is available
 * @event: destination for the event
 * @return 0 (always; an event is returned)
 *
 * Must not be called from an ISR.
 */
int input_wait(input_event_t* event);

/** Discard all pending events.  Safe from either context. */
void input_flush(void);

#endif /* INPUT_H */
