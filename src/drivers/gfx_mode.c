/**
 * @file gfx_mode.c
 * @brief Runtime text ↔ linear-framebuffer video-mode switching.
 *
 * The switch uses the low-memory VBE thunk, maps the reported LFB, and
 * hands the screen to the framebuffer console.  Leaving unmaps the LFB,
 * restores VGA text mode, and returns terminal ownership to the VGA backend.
 *
 * Thread-safety: BSP-only.  APs are parked around every VBE call, so the
 * real-mode thunk never overlaps another CPU's scheduling or IPIs.
 */

#define pr_fmt(fmt) "[GFXMODE] " fmt
#include "kernel/printk.h"

#ifdef JEXOS_GFX

#include "gfx.h"
#include "gfx_mode.h"
#include "input.h"
#include "mouse.h"
#include "vbe.h"
#include "terminal.h"
#include "smp.h"
#include <jexos/errno.h>

#ifdef JEXOS_GFX_RUNTIME
#include "timer.h"
#endif

#ifdef JEXOS_GFX_WIDGETS_TEST
#include "libgfx.h"
#endif

/**
 * Switch from VGA text to the 640x480x32 linear framebuffer.
 *
 * Return: 0 on success, negative errno otherwise.  A failed switch never
 * touches the terminal backend because the mapping is installed last.
 */
int gfx_mode_enter(void)
{
    vbe_mode_info_t info;
    int ret;

    if (gfx_is_ready())
        return 0;

    if (cpu_id() != 0) {
        pr_err("gfx_mode_enter: BSP only\n");
        return -EINVAL;
    }

    ret = vbe_get_mode_info(VBE_MODE_LFB_32_QUERY, &info);
    if (ret)
        return ret;
    ret = gfx_validate_mode(&info);
    if (ret)
        return ret;

    ret = vbe_set_mode(VBE_MODE_LFB_32);
    if (ret)
        return ret;

    /* Re-read after the set: the BIOS is allowed to normalise the block. */
    ret = vbe_get_mode_info(VBE_MODE_LFB_32_QUERY, &info);
    if (ret)
        goto restore_text;
    ret = gfx_init_from_mode(&info);
    if (ret)
        goto restore_text;

    gfx_console_init();
    pr_serial("entered LFB mode\n");
    return 0;

restore_text:
    if (vbe_set_mode(VBE_MODE_TEXT) < 0)
        pr_err("failed to restore text mode after enter error\n");
    return ret;
}

/**
 * Leave graphics mode and give the screen back to the VGA text console.
 */
int gfx_mode_leave(void)
{
    int ret = 0;

    if (!gfx_is_ready())
        return 0;

    /* Drop the pointer's saved pixels while the LFB is still mapped. */
    mouse_suspend();

    gfx_unmap();
    if (vbe_set_mode(VBE_MODE_TEXT) < 0) {
        pr_err("failed to restore text mode\n");
        ret = -EIO;
    }
    terminal_initialize();
    return ret;
}

#ifdef JEXOS_GFX_RUNTIME

#define GFXRT_DWELL_MS      2000u
#define GFXRT_INPUT_SLICE_MS 20u

/* The input-capture flavor dwells longer so the host can inject mouse
 * motion and button changes through QEMU's monitor while LFB is active. */
#ifdef JEXOS_GFX_INPUT_TEST
#define GFXRT_INPUT_DWELL_MS 10000u
#else
#define GFXRT_INPUT_DWELL_MS GFXRT_DWELL_MS
#endif

#ifdef JEXOS_GFX_WIDGETS_TEST
#define GFXRT_WIDGET_DWELL_MS 4000u

static void widget_demo_action(lg_widget_t* widget)
{
    (void)widget;
}

/*
 * Draw the phase-4 widget demo into the real framebuffer.  The host takes a
 * screendump while the kernel dwells, so this is the end-to-end proof that
 * libgfx renders through the same surface code the host tests exercise.
 */
static void gfx_widgets_demo(void)
{
    static char field_text[] = "hello";
    static const char* const menu_items[] = { "File", "Edit", "View" };

    const gfx_info_t* info = gfx_get_info();
    lg_surface_t surface;
    lg_ui_t ui;
    lg_widget_t window;
    lg_button_t button;
    lg_textfield_t field;
    lg_menu_t menu;

    lg_surface_init(&surface, (void*)info->lfb, (int32_t)info->width,
                    (int32_t)info->height, (int32_t)(info->pitch >> 2),
                    info->red_pos, info->green_pos, info->blue_pos);
    lg_surface_clear(&surface, LG_RGB(0x20, 0x40, 0x60));

    lg_window_init(&window, 60, 60, 500, 300, "libgfx demo");
    lg_button_init(&button, 80, 100, 120, 30, "OK");
    lg_textfield_init(&field, 220, 100, 200, 30, field_text,
                      (uint16_t)sizeof(field_text));
    lg_menu_init(&menu, 80, 150, 120, 22, menu_items, 3);

    /* Open the dropdown so the capture covers menu rows and the highlight. */
    menu.open = 1;
    menu.selected = 1;

    lg_widget_add(&window, &button.base);
    lg_widget_add(&window, &field.base);
    lg_widget_add(&window, &menu.base);
    lg_button_set_action(&button, widget_demo_action);
    lg_menu_set_action(&menu, widget_demo_action);

    lg_ui_init(&ui, &window);
    lg_ui_focus(&ui, &field.base);
    lg_ui_draw(&ui, &surface);
    lg_surface_text(&surface, 80, 240, "integer-only widgets", LG_WHITE);
    pr_serial("libgfx widgets demo drawn\n");
}
#endif

#ifndef JEXOS_GFX_WIDGETS_TEST
/**
 * Drain the shared input queue for a dwell window, logging each event.
 *
 * The host injects mouse motion through QEMU's monitor and waits for the
 * INPUT markers, so input can be verified without a GUI window.
 */
static void gfx_runtime_input_dwell(uint32_t milliseconds)
{
    for (uint32_t elapsed = 0; elapsed < milliseconds;
         elapsed += GFXRT_INPUT_SLICE_MS) {
        input_event_t event;
        while (input_poll(&event) == 0) {
            if (event.type == INPUT_MOUSE_MOVE) {
                pr_serial("INPUT mouse dx=%d dy=%d x=%u y=%u buttons=0x%x\n",
                          event.dx, event.dy, (unsigned)event.x,
                          (unsigned)event.y, (unsigned)event.buttons);
            } else if (event.type == INPUT_MOUSE_BUTTON) {
                pr_serial("INPUT button pressed=%u buttons=0x%x x=%u y=%u\n",
                          (unsigned)event.pressed, (unsigned)event.buttons,
                          (unsigned)event.x, (unsigned)event.y);
            } else if (event.type == INPUT_KEY) {
                pr_serial("INPUT key %u pressed=%u mods=0x%x\n",
                          (unsigned)event.key, (unsigned)event.pressed,
                          (unsigned)event.modifiers);
            }
        }
        sleep(GFXRT_INPUT_SLICE_MS);
    }
}
#endif /* !JEXOS_GFX_WIDGETS_TEST */

/**
 * Automatic phase-2 round trip used by `make test-gfx-runtime`.
 *
 * Markers are serial-only: the host script watches each one and asks QEMU
 * for a screendump while the kernel is dwelling in that mode.
 */
int gfx_runtime_selftest(void)
{
    vbe_mode_info_t invalid;
    int failures = 0;
    int pixel_failures;
    int ret;

    terminal_initialize();
    terminal_writestring("JexOS runtime VBE test\n");
    terminal_writestring("text mode before graphics switch\n");
    pr_serial("GFXRT text-before\n");
    sleep(GFXRT_DWELL_MS);

    ret = gfx_mode_enter();
    if (ret) {
        pr_serial("GFXRT FAIL enter=%d\n", ret);
        terminal_initialize();
        terminal_writestring("graphics enter failed\n");
        return ret;
    }

#ifdef JEXOS_GFX_WIDGETS_TEST
    gfx_widgets_demo();
    pixel_failures = 0;
    mouse_redraw();
    pr_serial("GFXRT gfx-active\n");
    sleep(GFXRT_WIDGET_DWELL_MS);
#else
    pixel_failures = gfx_selftest();
    mouse_redraw();
    pr_serial("GFXRT gfx-active\n");
    gfx_runtime_input_dwell(GFXRT_INPUT_DWELL_MS);
#endif

    ret = gfx_mode_leave();
    if (ret) {
        pr_serial("GFXRT WARN leave=%d\n", ret);
        failures++;
    }

    terminal_initialize();
    terminal_writestring("JexOS runtime VBE test\n");
    terminal_writestring("text mode restored after graphics switch\n");
    pr_serial("GFXRT text-restored\n");
    sleep(GFXRT_DWELL_MS);

    /* An invalid mode-info query must fail without changing the screen. */
    ret = vbe_get_mode_info(0xFFFFu, &invalid);
    if (ret == 0) {
        pr_serial("GFXRT FAIL invalid mode accepted\n");
        failures++;
    } else {
        pr_serial("GFXRT fallback-ok\n");
    }

    if (pixel_failures) {
        pr_serial("GFXRT FAIL %d pixel(s)\n", pixel_failures);
        failures += pixel_failures;
    }

    if (failures) {
        pr_serial("GFXRT FAIL (%d issue(s))\n", failures);
        return -EIO;
    }
    pr_serial("GFXRT PASS\n");
    return 0;
}

#endif /* JEXOS_GFX_RUNTIME */

#endif /* JEXOS_GFX */
