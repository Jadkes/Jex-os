/*
 * input.c - Keyboard and mouse event queue
 *
 * Purpose: Multiplex both PS/2 interrupt sources into a single event stream
 *          that graphics apps consume.
 *
 * Design: A fixed 64-slot ring lives in BSS, so it is ready before initcalls
 *          run.  Producers take an IRQ-saving spinlock because a keyboard and
 *          a mouse interrupt can arrive on different CPUs.  The completion
 *          is signalled after releasing the ring lock; signal-before-wait is
 *          not lost, so a consumer cannot sleep through the last event.
 *
 * Thread-safety: Every public function is safe to call from any context
 *          except input_wait(), which may sleep and is task-only.
 */

#include "input.h"
#include "init.h"
#include "kernel/completion.h"
#include "spinlock.h"
#include <jexos/errno.h>
#include <stdint.h>

#define INPUT_QUEUE_SIZE 64u
#define INPUT_QUEUE_MASK (INPUT_QUEUE_SIZE - 1u)

static input_event_t input_events[INPUT_QUEUE_SIZE];
static volatile uint16_t input_head;
static volatile uint16_t input_tail;
static spinlock_t input_lock = SPINLOCK_INIT;
static completion_t input_ready;

void input_init(void)
{
    input_head = 0;
    input_tail = 0;
    completion_init(&input_ready);
}

int input_submit(const input_event_t* event)
{
    uint32_t flags;

    if (!event)
        return -EINVAL;

    spin_lock_irqsave(&input_lock, &flags);
    uint16_t next = (uint16_t)((input_head + 1u) & INPUT_QUEUE_MASK);
    if (next == input_tail) {
        spin_unlock_irqrestore(&input_lock, flags);
        return -1;   /* full -- preserve the head/tail full marker */
    }
    input_events[input_head] = *event;
    input_head = next;
    spin_unlock_irqrestore(&input_lock, flags);

    completion_signal(&input_ready);
    return 0;
}

int input_poll(input_event_t* event)
{
    uint32_t flags;

    if (!event)
        return -EINVAL;

    spin_lock_irqsave(&input_lock, &flags);
    if (input_head == input_tail) {
        spin_unlock_irqrestore(&input_lock, flags);
        return -1;
    }
    *event = input_events[input_tail];
    input_tail = (uint16_t)((input_tail + 1u) & INPUT_QUEUE_MASK);
    spin_unlock_irqrestore(&input_lock, flags);
    return 0;
}

int input_wait(input_event_t* event)
{
    if (!event)
        return -EINVAL;

    for (;;) {
        if (input_poll(event) == 0)
            return 0;
        completion_wait(&input_ready);
    }
}

void input_flush(void)
{
    uint32_t flags;

    spin_lock_irqsave(&input_lock, &flags);
    input_head = 0;
    input_tail = 0;
    spin_unlock_irqrestore(&input_lock, flags);
}

early_init(input_init);
