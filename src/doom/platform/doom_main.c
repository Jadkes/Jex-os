/*
 * doom_main.c - JexOS platform backend for doomgeneric
 *
 * Purpose: Bind doomgeneric's eight platform hooks to the kernel: the VBE
 *          linear framebuffer, the shared input queue, PIT ticks, and a
 *          kernel task so quitting Doom returns to the shell.
 *
 * Design: Doom renders into an 8-bit 320x200 buffer (CMAP256).  DG_DrawFrame
 *         expands that through i_video.c's palette into the 32-bpp LFB with
 *         integer scaling and letterboxing, so it works on any mode gfx_mode
 *         hands us.  The game runs in a kernel_fork'd child: I_Quit/I_Error
 *         call exit(), which makes that child a zombie, and the shell's
 *         waitpid() reaps it and restores text mode.
 *
 * Thread-safety: Only the Doom task touches the buffer and palette.  The
 *         input queue and timer are IRQ-safe by their own contracts.
 */

#include "apps.h"

#ifdef JEXOS_DOOM

#define pr_fmt(fmt) "[DOOM] " fmt
#include "kernel/printk.h"

#include "gfx.h"
#include "input.h"
#include "keyboard.h"

/* keyboard.h and doomkeys.h both spell KEY_HOME/KEY_END, with different
 * values.  Drop the kernel copies before doomgeneric defines its own; Doom
 * has no default binding that needs them. */
#undef KEY_HOME
#undef KEY_END

#include "d_event.h"
#include "doomgeneric.h"
#include "doomkeys.h"
#include "i_video.h"
#include "z_zone.h"

#include "serial.h"
#include "task.h"
#include "timer.h"

#include <stdint.h>
#include <string.h>

#include <jexos/errno.h>

#define DOOM_SRC_WIDTH   320
#define DOOM_SRC_HEIGHT  200
#define DOOM_MAX_EVENTS  16

/* Doom's native tic rate is 35 Hz.  Rendering faster than that only forces
 * QEMU to rescale the guest framebuffer more often -- and with GTK's
 * zoom-to-fit the scale is done on the host CPU, so an uncapped loop makes
 * the whole machine feel laggy in a large window. */
#define DOOM_TARGET_FPS  35
#define DOOM_FRAME_MS    (1000 / DOOM_TARGET_FPS)

/* Doom posts key transitions from its own task; the shell's input queue is
 * the only producer, so a small ring is enough to absorb a burst. */
static unsigned char event_keys[DOOM_MAX_EVENTS];
static unsigned char event_pressed[DOOM_MAX_EVENTS];
static int event_head;
static int event_tail;

static uint8_t last_modifiers;

/* Doom consumes mouse motion as ev_mouse deltas; the PS/2 driver already
 * reports framebuffer-relative dx/dy, so no pointer position is needed.
 * i_video.c enables the acceleration/speed path from this flag. */
extern int usemouse;

/* QEMU's PS/2 relative units are far smaller than the SDL port's pixels, so
 * the raw counts need amplification to feel like a normal mouse.  Doom's
 * Options -> Mouse Sensitivity slider scales this further (0.5x .. 1.4x). */
#define DOOM_MOUSE_SCALE 8

/* BuildNewTic() drains the whole event queue at 35 Hz and G_Responder()
 * *assigns* mousex/mousey per ev_mouse, so posting one event per PS/2 packet
 * discarded all but the last packet's motion.  Accumulate instead and post a
 * single event when the queue runs dry. */
static int pending_dx;
static int pending_dy;
static int pending_buttons;
static int pending_dirty;

static void accumulate_mouse(int buttons, int dx, int dy)
{
    pending_buttons = buttons & 0x07;
    pending_dx += dx;
    pending_dy += dy;
    pending_dirty = 1;
}

static void flush_mouse(void)
{
    if (!pending_dirty)
        return;

    static int logs;
    event_t event;

    if (logs < 2) {
        pr_info("mouse dx=%d dy=%d buttons=%d\n",
                pending_dx * DOOM_MOUSE_SCALE, pending_dy * DOOM_MOUSE_SCALE,
                pending_buttons);
        logs++;
    }

    memset(&event, 0, sizeof(event));
    event.type = ev_mouse;
    event.data1 = pending_buttons;
    event.data2 = pending_dx * DOOM_MOUSE_SCALE;
    event.data3 = -pending_dy * DOOM_MOUSE_SCALE;  /* Doom's Y is up */
    D_PostEvent(&event);

    pending_dx = pending_dy = 0;
    pending_dirty = 0;
}

static void enqueue_event(int pressed, unsigned char key)
{
    int next = (event_tail + 1) % DOOM_MAX_EVENTS;
    if (next == event_head)
        return;   /* Dropping is better than overwriting unread input. */
    event_keys[event_tail] = key;
    event_pressed[event_tail] = (unsigned char)(pressed ? 1 : 0);
    event_tail = next;
}

static int dequeue_event(int* pressed, unsigned char* key)
{
    if (event_head == event_tail)
        return 0;
    *key = event_keys[event_head];
    *pressed = event_pressed[event_head];
    event_head = (event_head + 1) % DOOM_MAX_EVENTS;
    return 1;
}

/* Sync Doom's modifier keys with the keyboard driver's held-key state.
 * The driver consumes Shift/Ctrl/Alt keydowns instead of posting them, so
 * Doom would never see the fire button without this. */
static void sync_modifiers(void)
{
    uint8_t now = keyboard_modifier_state();
    uint8_t changed = now ^ last_modifiers;

    if (changed & INPUT_MOD_SHIFT) {
        enqueue_event((now & INPUT_MOD_SHIFT) != 0, KEY_RSHIFT);
    }
    if (changed & INPUT_MOD_CTRL) {
        enqueue_event((now & INPUT_MOD_CTRL) != 0, KEY_FIRE);
    }
    if (changed & INPUT_MOD_ALT) {
        enqueue_event((now & INPUT_MOD_ALT) != 0, KEY_LALT);
    }

    last_modifiers = now;
}

static unsigned char map_key(uint8_t key)
{
    switch (key) {
    case KEY_UP:
        return KEY_UPARROW;
    case KEY_DOWN:
        return KEY_DOWNARROW;
    case KEY_LEFT:
        return KEY_LEFTARROW;
    case KEY_RIGHT:
        return KEY_RIGHTARROW;
    case KEY_PAGE_UP:
        return KEY_PGUP;
    case KEY_PAGE_DOWN:
        return KEY_PGDN;
    case 27:
        return KEY_ESCAPE;
    case '\n':
    case '\r':
        return KEY_ENTER;
    case '\t':
        return KEY_TAB;
    case '\b':
    case 127:
        return KEY_BACKSPACE;
    case ' ':
        return KEY_USE;
    /* WASD: forward/back and strafe, leaving the arrows as turn controls. */
    case 'w':
    case 'W':
        return KEY_UPARROW;
    case 's':
    case 'S':
        return KEY_DOWNARROW;
    case 'a':
    case 'A':
        return KEY_STRAFE_L;
    case 'd':
    case 'D':
        return KEY_STRAFE_R;
    default:
        break;
    }

    if (key >= 32 && key < 127)
        return (unsigned char)(key >= 'A' && key <= 'Z' ? key + 32 : key);
    return 0;
}

void DG_Init(void)
{
    event_head = event_tail = 0;
    last_modifiers = keyboard_modifier_state();
    usemouse = 1;
    gfx_clear(0x00000000);
}

void DG_DrawFrame(void)
{
    uint32_t frame_start = DG_GetTicksMs();
    const gfx_info_t* info = gfx_get_info();
    if (!info || !info->lfb || !DG_ScreenBuffer)
        return;

    uint32_t palette[256];
    for (int i = 0; i < 256; i++)
        palette[i] = gfx_rgb(colors[i].r, colors[i].g, colors[i].b);

    uint32_t scale_x = info->width / DOOM_SRC_WIDTH;
    uint32_t scale_y = info->height / DOOM_SRC_HEIGHT;
    uint32_t scale = scale_x < scale_y ? scale_x : scale_y;
    if (scale == 0)
        scale = 1;

    uint32_t dst_width = DOOM_SRC_WIDTH * scale;
    uint32_t dst_height = DOOM_SRC_HEIGHT * scale;
    uint32_t offset_x = (info->width - dst_width) / 2;
    uint32_t offset_y = (info->height - dst_height) / 2;
    uint32_t stride = info->pitch / 4;

    for (uint32_t y = 0; y < DOOM_SRC_HEIGHT; y++) {
        const uint8_t* source = DG_ScreenBuffer + y * DOOM_SRC_WIDTH;
        uint32_t* row = (uint32_t*)info->lfb +
                        (offset_y + y * scale) * stride + offset_x;

        for (uint32_t x = 0; x < DOOM_SRC_WIDTH; x++) {
            uint32_t color = palette[source[x]];
            uint32_t* pixel = row + x * scale;
            for (uint32_t sx = 0; sx < scale; sx++)
                pixel[sx] = color;
        }

        /* Fill the remaining scanlines of this source row from the first. */
        for (uint32_t sy = 1; sy < scale; sy++)
            memcpy(row + sy * stride, row, dst_width * sizeof(uint32_t));
    }

    /* Yield for the rest of the frame budget.  The PIT is 100 Hz, so sleep()
     * takes ticks; rounding up keeps the average at or under DOOM_TARGET_FPS
     * even when the blit itself already consumed a tick or two. */
    uint32_t elapsed = DG_GetTicksMs() - frame_start;
    if (elapsed < DOOM_FRAME_MS) {
        uint32_t ticks = (DOOM_FRAME_MS - elapsed + MS_PER_TICK - 1) / MS_PER_TICK;
        sleep(ticks);
    }
}

void DG_SleepMs(uint32_t ms)
{
    if (ms)
        sleep(ms);
}

uint32_t DG_GetTicksMs(void)
{
    return get_ticks() * MS_PER_TICK;
}

int DG_GetKey(int* pressed, unsigned char* key)
{
    if (!pressed || !key)
        return 0;

    for (;;) {
        sync_modifiers();

        if (dequeue_event(pressed, key))
            return 1;

        input_event_t event;
        if (input_poll(&event) != 0) {
            flush_mouse();
            return 0;
        }

        if (event.type == INPUT_MOUSE_MOVE) {
            accumulate_mouse(event.buttons, event.dx, event.dy);
            continue;
        }
        if (event.type == INPUT_MOUSE_BUTTON) {
            accumulate_mouse(event.buttons, 0, 0);
            continue;
        }
        if (event.type != INPUT_KEY)
            continue;

        unsigned char mapped = map_key(event.key);
        if (mapped == 0)
            continue;

        *pressed = event.pressed ? 1 : 0;
        *key = mapped;
        return 1;
    }
}

void DG_SetWindowTitle(const char* title)
{
    (void)title;
}

static void doom_thread(void* arg)
{
    (void)arg;

    static char* doom_argv[] = {
        "doom",
        "-iwad", "/doom1.wad",
        "-mb", "16",
        "-scaling", "1",
        NULL
    };

    pr_info("starting doomgeneric\n");
    doomgeneric_Create(7, doom_argv);

    for (;;)
        doomgeneric_Tick();
}

int doom_app_run(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    /* Pin the game to the BSP: gfx_mode_enter() runs there, and keeping the
     * render loop on the same core avoids cross-CPU LFB surprises. */
    int child = kernel_fork_on(doom_thread, NULL, 0);
    if (child < 0) {
        pr_err("kernel_fork failed: %d\n", child);
        return child;
    }

    int status = 0;
    int reaped = waitpid(child, &status, 0);
    if (reaped < 0)
        return reaped;

    /* Doom exits from arbitrary depth, so release what it allocated rather
     * than leaking a 16 MB zone and its file handles into the shell's. */
    extern void doom_libc_reset(void);
    doom_libc_reset();
    free(DG_ScreenBuffer);
    DG_ScreenBuffer = NULL;
    Z_Shutdown();

    pr_info("doom exited with status %d\n", status);
    return status;
}

const app_desc_t doom_app = {
    .name = "doom",
    .description = "Doom (shareware)",
    .needs_gfx = 1,
    .run = doom_app_run,
};

#endif /* JEXOS_DOOM */
