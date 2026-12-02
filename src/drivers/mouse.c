/*
 * mouse.c - PS/2 auxiliary mouse driver and framebuffer pointer
 *
 * Purpose: Decode the 3-byte relative mouse packets delivered on IRQ12 and
 *          maintain a small pointer drawn directly into the linear
 *          framebuffer.
 *
 * Design: Controller setup is a read-modify-write of the configuration byte
 *          so the keyboard port, A20-independent flags and scan-code
 *          translation are preserved.  The pointer saves the pixels behind
 *          it before drawing and restores them on every move, which keeps
 *          the cursor from smearing across the screen.  Framebuffer access
 *          happens only while gfx_is_ready(); in text mode the driver still
 *          tracks coordinates but draws nothing.
 *
 * Thread-safety: The mouse ISR is the only packet producer.  A spinlock
 *          covers the pointer state because mouse_redraw() may be called
 *          from task context when a graphics mode starts.
 */

#define pr_fmt(fmt) "[MOUSE] " fmt
#include "kernel/printk.h"
#include "mouse.h"
#include "input.h"
#include "gfx.h"
#include "init.h"
#include "irq.h"
#include "ports.h"
#include "spinlock.h"
#include <stdint.h>

/* PS/2 controller ports and status bits */
#define PS2_DATA_PORT          0x60u
#define PS2_CMD_PORT           0x64u
#define PS2_STATUS_PORT        0x64u
#define PS2_STATUS_OUT_FULL    0x01u
#define PS2_STATUS_IN_FULL     0x02u
#define PS2_STATUS_MOUSE_OBF   0x20u

/* Controller commands */
#define PS2_CMD_DISABLE_KBD    0xADu
#define PS2_CMD_DISABLE_AUX    0xA7u
#define PS2_CMD_ENABLE_AUX     0xA8u
#define PS2_CMD_ENABLE_KBD     0xAEu
#define PS2_CMD_READ_CONFIG    0x20u
#define PS2_CMD_WRITE_CONFIG   0x60u
#define PS2_CMD_WRITE_MOUSE    0xD4u

/* Configuration byte bits */
#define PS2_CFG_KBD_IRQ        0x01u
#define PS2_CFG_AUX_IRQ        0x02u
#define PS2_CFG_KBD_DISABLE    0x10u
#define PS2_CFG_AUX_DISABLE    0x20u

/* Auxiliary device commands and replies */
#define AUX_CMD_RESET          0xFFu
#define AUX_CMD_SAMPLE_RATE    0xF3u
#define AUX_CMD_STREAM_ON      0xF4u
#define AUX_SAMPLE_100         100u
#define AUX_ACK                0xFAu
#define AUX_RESET_OK           0xAAu
#define PS2_SPIN_LIMIT         100000u

/* First packet byte flags */
#define PKT_LEFT               0x01u
#define PKT_RIGHT              0x02u
#define PKT_MIDDLE             0x04u
#define PKT_X_SIGN             0x10u
#define PKT_Y_SIGN             0x20u
#define PKT_X_OVERFLOW         0x40u
#define PKT_Y_OVERFLOW         0x80u
#define PKT_PACKET_SIZE        3u

/* Pointer geometry.  Both icons share this box so the saved-background
 * buffer and the clipping rules stay one size. */
#define POINTER_W              12u
#define POINTER_H              16u

/*
 * White outline over a black core: the outline separates the icon from dark
 * pixels, the core separates it from light ones, so a single bitmap stays
 * legible on the toolbar and on the white canvas.  'W' paints white, 'B'
 * paints black, anything else leaves the saved pixel alone.
 */
static const char cursor_arrow[POINTER_H][POINTER_W + 1] = {
    "W...........",
    "WW..........",
    "WBW.........",
    "WBBW........",
    "WBBBW.......",
    "WBBBBW......",
    "WBBBBBW.....",
    "WBBBBBBW....",
    "WBBBBBBBW...",
    "WBBBBBBBBW..",
    "WBBBBBBBBBW.",
    "WBBBBBBW....",
    "WBBW.BBW....",
    "WBW...BBW...",
    "WW....BBW...",
    "W......WW...",
};

/* Brush: diamond bristle head at the hotspot with a thin pen handle. */
static const char cursor_brush[POINTER_H][POINTER_W + 1] = {
    "W...........",
    "WW..........",
    "WBW.........",
    "WBBW........",
    "WBBBW.......",
    "WBBBBW......",
    ".WBBW.......",
    "..WW........",
    "...WBW......",
    "....WBW.....",
    ".....WBW....",
    "......WBW...",
    ".......WBW..",
    "........WBW.",
    ".........WWW",
    "............",
};

static uint8_t packet[PKT_PACKET_SIZE];
static uint32_t packet_index;
static uint16_t pointer_x;
static uint16_t pointer_y;
static uint8_t pointer_buttons;
static mouse_cursor_t pointer_cursor;
static uint32_t pointer_placed;
static uint32_t pointer_saved;
static uint32_t pointer_suspended;
static uint32_t pointer_backup[POINTER_W * POINTER_H];
static spinlock_t pointer_lock = SPINLOCK_INIT;
static int mouse_ready;

static void ps2_wait_input_empty(void)
{
    for (uint32_t i = 0; i < PS2_SPIN_LIMIT; i++)
        if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_IN_FULL))
            return;
}

static void ps2_write_command(uint8_t command)
{
    ps2_wait_input_empty();
    outb(PS2_CMD_PORT, command);
}

static void ps2_write_data(uint8_t value)
{
    ps2_wait_input_empty();
    outb(PS2_DATA_PORT, value);
}

/* Port 0x60 routes data to the auxiliary device only after the controller
 * has been told that the next byte is for the mouse. */
static void ps2_write_aux(uint8_t value)
{
    ps2_write_command(PS2_CMD_WRITE_MOUSE);
    ps2_write_data(value);
}

/* Return -1 if the device did not answer inside the bounded wait. */
static int ps2_read_data(uint32_t limit)
{
    for (uint32_t i = 0; i < limit; i++)
        if (inb(PS2_STATUS_PORT) & PS2_STATUS_OUT_FULL) {
            return inb(PS2_DATA_PORT);
        }
    return -1;
}

static void ps2_flush_output(void)
{
    while (inb(PS2_STATUS_PORT) & PS2_STATUS_OUT_FULL) {
        (void)inb(PS2_DATA_PORT);
    }
}

/* Auxiliary replies live in the controller's mouse output buffer.  Waiting
 * for OBF alone can read the keyboard queue instead on controllers that
 * multiplex both devices behind port 0x60. */
static int ps2_aux_expect(uint8_t expected)
{
    for (uint32_t i = 0; i < PS2_SPIN_LIMIT; i++) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if (status & PS2_STATUS_MOUSE_OBF) {
            uint8_t value = inb(PS2_DATA_PORT);
            return value == expected;
        }
    }
    return 0;
}

/**
 * Restore the pixels the pointer covered at its current position.
 *
 * The caller holds pointer_lock with interrupts masked so no mouse packet
 * can change the position between restore and draw.
 */
static void mouse_restore_locked(const gfx_info_t* info)
{
    uint32_t stride = info->pitch >> 2;

    if (!pointer_saved)
        return;

    for (uint32_t row = 0; row < POINTER_H; row++) {
        uint32_t screen_y = pointer_y + row;
        if (screen_y >= info->height)
            continue;
        for (uint32_t col = 0; col < POINTER_W; col++) {
            uint32_t screen_x = pointer_x + col;
            if (screen_x < info->width)
                info->lfb[screen_y * stride + screen_x] =
                    pointer_backup[row * POINTER_W + col];
        }
    }
    pointer_saved = 0;
}

/**
 * Save the pixels under the pointer and draw its icon at the current
 * position.  Caller holds pointer_lock.
 */
static void mouse_draw_locked(const gfx_info_t* info)
{
    uint32_t stride = info->pitch >> 2;

    uint32_t max_x = info->width > POINTER_W ? info->width - POINTER_W : 0;
    uint32_t max_y = info->height > POINTER_H ? info->height - POINTER_H : 0;
    if (pointer_x > max_x)
        pointer_x = (uint16_t)max_x;
    if (pointer_y > max_y)
        pointer_y = (uint16_t)max_y;

    const char (*bitmap)[POINTER_W + 1] =
        pointer_cursor == MOUSE_CURSOR_BRUSH ? cursor_brush : cursor_arrow;
    uint32_t white = gfx_rgb(255, 255, 255);
    uint32_t black = gfx_rgb(0, 0, 0);

    for (uint32_t row = 0; row < POINTER_H; row++) {
        uint32_t screen_y = pointer_y + row;
        if (screen_y >= info->height)
            continue;
        for (uint32_t col = 0; col < POINTER_W; col++) {
            uint32_t screen_x = pointer_x + col;
            if (screen_x >= info->width)
                continue;
            uint32_t index = row * POINTER_W + col;
            volatile uint32_t* pixel =
                &info->lfb[screen_y * stride + screen_x];
            pointer_backup[index] = *pixel;

            if (bitmap[row][col] == 'W')
                *pixel = white;
            else if (bitmap[row][col] == 'B')
                *pixel = black;
        }
    }
    pointer_saved = 1;
}

/* Restore the old position, then save and draw at the current one. */
static void mouse_paint_locked(const gfx_info_t* info)
{
    mouse_restore_locked(info);
    mouse_draw_locked(info);
}

void mouse_set_cursor(mouse_cursor_t cursor)
{
    uint32_t flags;

    if (cursor != MOUSE_CURSOR_ARROW && cursor != MOUSE_CURSOR_BRUSH)
        return;

    spin_lock_irqsave(&pointer_lock, &flags);
    if (cursor != pointer_cursor) {
        pointer_cursor = cursor;
        const gfx_info_t* info = gfx_get_info();
        if (pointer_saved && !pointer_suspended && gfx_is_ready() && info)
            mouse_paint_locked(info);
    }
    spin_unlock_irqrestore(&pointer_lock, flags);
}

void mouse_redraw(void)
{
    uint32_t flags;

    spin_lock_irqsave(&pointer_lock, &flags);
    pointer_suspended = 0;
    const gfx_info_t* info = gfx_get_info();
    if (!gfx_is_ready() || !info) {
        pointer_saved = 0;
    } else {
        if (!pointer_placed) {
            pointer_x = info->width > POINTER_W ? (info->width - POINTER_W) / 2 : 0;
            pointer_y = info->height > POINTER_H ? (info->height - POINTER_H) / 2 : 0;
            pointer_placed = 1;
        }
        mouse_paint_locked(info);
    }
    spin_unlock_irqrestore(&pointer_lock, flags);
}

void mouse_suspend(void)
{
    uint32_t flags;

    spin_lock_irqsave(&pointer_lock, &flags);
    const gfx_info_t* info = gfx_get_info();
    if (pointer_saved && gfx_is_ready() && info)
        mouse_restore_locked(info);
    pointer_saved = 0;
    pointer_suspended = 1;
    spin_unlock_irqrestore(&pointer_lock, flags);
}

void mouse_resume(void)
{
    uint32_t flags;

    spin_lock_irqsave(&pointer_lock, &flags);
    pointer_suspended = 0;
    const gfx_info_t* info = gfx_get_info();
    if (gfx_is_ready() && info) {
        if (!pointer_placed) {
            pointer_x = info->width > POINTER_W ? (info->width - POINTER_W) / 2 : 0;
            pointer_y = info->height > POINTER_H ? (info->height - POINTER_H) / 2 : 0;
            pointer_placed = 1;
        }
        pointer_saved = 0;
        mouse_draw_locked(info);
    }
    spin_unlock_irqrestore(&pointer_lock, flags);
}

int mouse_is_ready(void)
{
    return mouse_ready;
}

void mouse_position(uint16_t* x, uint16_t* y)
{
    uint32_t flags;

    spin_lock_irqsave(&pointer_lock, &flags);
    if (x)
        *x = pointer_x;
    if (y)
        *y = pointer_y;
    spin_unlock_irqrestore(&pointer_lock, flags);
}

uint8_t mouse_buttons(void)
{
    uint32_t flags;

    spin_lock_irqsave(&pointer_lock, &flags);
    uint8_t buttons = pointer_buttons;
    spin_unlock_irqrestore(&pointer_lock, flags);
    return buttons;
}

/**
 * Submit one event per button that changed in this packet.
 */
static void mouse_report_buttons(uint8_t old_buttons, uint8_t new_buttons,
                                 uint16_t x, uint16_t y)
{
    static const uint8_t masks[3] = {
        INPUT_BUTTON_LEFT, INPUT_BUTTON_RIGHT, INPUT_BUTTON_MIDDLE
    };

    for (uint32_t i = 0; i < 3; i++) {
        if ((old_buttons & masks[i]) == (new_buttons & masks[i]))
            continue;
        input_event_t event = {
            .type = INPUT_MOUSE_BUTTON,
            .pressed = (new_buttons & masks[i]) ? 1 : 0,
            .buttons = new_buttons,
            .x = x,
            .y = y,
        };
        (void)input_submit(&event);
    }
}

/**
 * Decode a complete 3-byte packet and update pointer state.
 */
static void mouse_handle_packet(void)
{
    uint8_t bits = packet[0];
    int dx = (bits & PKT_X_SIGN) ? (int)packet[1] - 256 : (int)packet[1];
    int dy = (bits & PKT_Y_SIGN) ? (int)packet[2] - 256 : (int)packet[2];

    /* PS/2 reports positive Y upward; framebuffer rows grow downward. */
    dy = -dy;

    const gfx_info_t* info = gfx_get_info();
    uint32_t width = gfx_is_ready() && info ? info->width : 0;
    uint32_t height = gfx_is_ready() && info ? info->height : 0;

    if (bits & PKT_X_OVERFLOW)
        dx = (dx < 0) ? -(int)width : (int)width;
    if (bits & PKT_Y_OVERFLOW)
        dy = (dy < 0) ? -(int)height : (int)height;

    int new_x = (int)pointer_x + dx;
    int new_y = (int)pointer_y + dy;
    if (new_x < 0)
        new_x = 0;
    if (new_y < 0)
        new_y = 0;
    if (width && (uint32_t)new_x > (width > POINTER_W ? width - POINTER_W : 0))
        new_x = (int)(width > POINTER_W ? width - POINTER_W : 0);
    if (height && (uint32_t)new_y > (height > POINTER_H ? height - POINTER_H : 0))
        new_y = (int)(height > POINTER_H ? height - POINTER_H : 0);

    /* Erase the old outline while pointer_x/y still name its position. */
    if (gfx_is_ready() && info)
        mouse_restore_locked(info);

    pointer_x = (uint16_t)new_x;
    pointer_y = (uint16_t)new_y;

    uint8_t buttons = 0;
    if (bits & PKT_LEFT)
        buttons |= INPUT_BUTTON_LEFT;
    if (bits & PKT_RIGHT)
        buttons |= INPUT_BUTTON_RIGHT;
    if (bits & PKT_MIDDLE)
        buttons |= INPUT_BUTTON_MIDDLE;

    uint8_t old_buttons = pointer_buttons;
    pointer_buttons = buttons;

    if (dx || dy) {
        input_event_t event = {
            .type = INPUT_MOUSE_MOVE,
            .buttons = buttons,
            .dx = (int16_t)dx,
            .dy = (int16_t)dy,
            .x = pointer_x,
            .y = pointer_y,
        };
        (void)input_submit(&event);
    }
    mouse_report_buttons(old_buttons, buttons, pointer_x, pointer_y);

    /* The spinlock is already held with IF clear by the IRQ path. */
    if (!pointer_suspended && gfx_is_ready() && info)
        mouse_draw_locked(info);
}

/**
 * IRQ12 callback: read one data byte and assemble 3-byte packets.
 */
static void mouse_callback(registers_t* regs)
{
    (void)regs;
    uint32_t flags;

    if (!(inb(PS2_STATUS_PORT) & PS2_STATUS_OUT_FULL))
        return;

    uint8_t byte = inb(PS2_DATA_PORT);
    spin_lock_irqsave(&pointer_lock, &flags);

    /* A packet always starts with bit 3 set; resynchronise after noise. */
    if (packet_index == 0 && !(byte & 0x08u)) {
        spin_unlock_irqrestore(&pointer_lock, flags);
        return;
    }

    packet[packet_index++] = byte;
    if (packet_index == PKT_PACKET_SIZE) {
        packet_index = 0;
        mouse_handle_packet();
    }
    spin_unlock_irqrestore(&pointer_lock, flags);
}

/**
 * Enable the auxiliary port, reset the mouse and turn on stream mode.
 *
 * A failed probe leaves the driver silent; the keyboard and shell must keep
 * working on machines without a PS/2 mouse.
 */
static void mouse_probe(void)
{
    /* Controller replies also assert IRQ1.  With the keyboard ISR live, it
     * can consume the auxiliary device's ACKs before ps2_read_data() sees
     * them, leaving the mouse in command mode. */
    uint32_t flags = irq_save();

    ps2_write_command(PS2_CMD_DISABLE_KBD);
    ps2_write_command(PS2_CMD_DISABLE_AUX);
    ps2_flush_output();

    ps2_write_command(PS2_CMD_READ_CONFIG);
    int config = ps2_read_data(PS2_SPIN_LIMIT);
    if (config < 0) {
        pr_warn("controller configuration read failed\n");
        goto restore_keyboard;
    }

    uint8_t cfg = (uint8_t)config;
    cfg &= (uint8_t)~(PS2_CFG_KBD_DISABLE | PS2_CFG_AUX_DISABLE);
    cfg |= PS2_CFG_KBD_IRQ | PS2_CFG_AUX_IRQ;
    ps2_write_command(PS2_CMD_WRITE_CONFIG);
    ps2_write_data(cfg);
    ps2_write_command(PS2_CMD_READ_CONFIG);
    (void)ps2_read_data(PS2_SPIN_LIMIT);

    ps2_write_command(PS2_CMD_ENABLE_AUX);
    ps2_write_aux(AUX_CMD_RESET);
    if (!ps2_aux_expect(AUX_ACK) || !ps2_aux_expect(AUX_RESET_OK)) {
        pr_warn("auxiliary device reset failed\n");
        goto restore_keyboard;
    }
    /* Some mice append a device-id byte after the self-test result. */
    ps2_flush_output();

    ps2_write_aux(AUX_CMD_SAMPLE_RATE);
    if (!ps2_aux_expect(AUX_ACK)) {
        pr_warn("sample-rate command rejected\n");
        goto restore_keyboard;
    }
    ps2_write_aux(AUX_SAMPLE_100);
    if (!ps2_aux_expect(AUX_ACK)) {
        pr_warn("sample-rate value rejected\n");
        goto restore_keyboard;
    }

    ps2_write_aux(AUX_CMD_STREAM_ON);
    if (!ps2_aux_expect(AUX_ACK)) {
        pr_warn("stream mode rejected\n");
        goto restore_keyboard;
    }

    ps2_write_command(PS2_CMD_ENABLE_KBD);
    mouse_ready = 1;
    register_interrupt_handler(12, mouse_callback);
    pr_serial("PS/2 mouse ready\n");
    goto done;

restore_keyboard:
    ps2_write_command(PS2_CMD_ENABLE_KBD);
    ps2_write_command(PS2_CMD_ENABLE_AUX);

done:
    irq_restore(flags);
}

device_init(mouse_probe);
