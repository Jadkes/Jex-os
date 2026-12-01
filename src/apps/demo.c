/*
 * demo.c - Widget gallery app for libgfx
 *
 * Purpose: Second Phase-5 app, and the proof that the widget toolkit is
 *          genuinely shared: it uses the same window, button, menu, text
 *          field and UI context as the paint app without touching any of
 *          paint's code.
 *
 * Design: The gallery is a retained widget tree.  Every event that can
 *          change what is on screen triggers a full redraw, which keeps the
 *          demo readable; the paint app shows the incremental-update path.
 *          Esc or the Quit button returns to the text shell.
 *
 * Thread-safety: Shell task only.  Input comes from the shared queue.
 */

#include "apps.h"

#ifdef JEXOS_GFX

#define pr_fmt(fmt) "[DEMO] " fmt
#include "kernel/printk.h"
#include "libgfx.h"
#include "gfx.h"
#include "input.h"
#include "mouse.h"
#include <jexos/errno.h>

#define DEMO_DESKTOP     LG_RGB(0x20, 0x40, 0x60)
#define DEMO_WINDOW_X    60
#define DEMO_WINDOW_Y    60
#define DEMO_WINDOW_W    520
#define DEMO_WINDOW_H    320

#define DEMO_BUTTON_X    90
#define DEMO_BUTTON_Y    110
#define DEMO_BUTTON_W    120
#define DEMO_BUTTON_H    30

#define DEMO_QUIT_X      430
#define DEMO_QUIT_Y      110
#define DEMO_QUIT_W      110
#define DEMO_QUIT_H      30

#define DEMO_FIELD_X     240
#define DEMO_FIELD_Y     110
#define DEMO_FIELD_W     170
#define DEMO_FIELD_H     30

#define DEMO_MENU_X      90
#define DEMO_MENU_Y      160
#define DEMO_MENU_W      120
#define DEMO_MENU_H      22

#define DEMO_STATUS_X    90
#define DEMO_STATUS_Y    300

typedef struct demo_state {
    const gfx_info_t* info;
    lg_surface_t surface;
    lg_ui_t ui;
    lg_widget_t window;
    lg_button_t click_button;
    lg_button_t quit_button;
    lg_textfield_t field;
    lg_menu_t menu;
    const char* status;
    int clicks;
    int running;
} demo_state_t;

static demo_state_t demo;

static void demo_click_action(lg_widget_t* widget)
{
    demo_state_t* state = (demo_state_t*)widget->user;
    if (!state)
        return;

    state->clicks++;
    state->status = state->clicks == 1 ? "button clicked"
                                       : "button clicked again";
    pr_serial("DEMO click count=%d\n", state->clicks);
}

static void demo_quit_action(lg_widget_t* widget)
{
    demo_state_t* state = (demo_state_t*)widget->user;
    if (state)
        state->running = 0;
}

static void demo_menu_action(lg_widget_t* widget)
{
    demo_state_t* state = (demo_state_t*)widget->user;
    lg_menu_t* menu = (lg_menu_t*)widget;
    if (!state || !menu->items || menu->selected >= menu->count)
        return;

    state->status = menu->items[menu->selected];
    pr_serial("DEMO menu item=%s\n", state->status);
}

static void demo_draw(void)
{
    lg_surface_clear(&demo.surface, DEMO_DESKTOP);
    lg_ui_draw(&demo.ui, &demo.surface);
    lg_surface_text(&demo.surface, DEMO_STATUS_X, DEMO_STATUS_Y,
                    demo.status, LG_WHITE);
}

static int demo_run(int argc, char** argv)
{
    static char field_text[] = "shared";
    static const char* const menu_items[] = { "File", "Edit", "View" };

    (void)argc;
    (void)argv;

    demo.info = gfx_get_info();
    if (!demo.info)
        return -EIO;

    demo.running = 1;
    demo.clicks = 0;
    demo.status = "libgfx widgets shared";

    lg_surface_init(&demo.surface, (void*)demo.info->lfb,
                    (int32_t)demo.info->width, (int32_t)demo.info->height,
                    (int32_t)(demo.info->pitch >> 2), demo.info->red_pos,
                    demo.info->green_pos, demo.info->blue_pos);

    lg_window_init(&demo.window, DEMO_WINDOW_X, DEMO_WINDOW_Y,
                   DEMO_WINDOW_W, DEMO_WINDOW_H, "Widget Gallery");
    lg_button_init(&demo.click_button, DEMO_BUTTON_X, DEMO_BUTTON_Y,
                   DEMO_BUTTON_W, DEMO_BUTTON_H, "Click");
    lg_button_init(&demo.quit_button, DEMO_QUIT_X, DEMO_QUIT_Y,
                   DEMO_QUIT_W, DEMO_QUIT_H, "Quit");
    lg_textfield_init(&demo.field, DEMO_FIELD_X, DEMO_FIELD_Y,
                      DEMO_FIELD_W, DEMO_FIELD_H, field_text,
                      (uint16_t)sizeof(field_text));
    lg_menu_init(&demo.menu, DEMO_MENU_X, DEMO_MENU_Y, DEMO_MENU_W,
                 DEMO_MENU_H, menu_items, 3);
    demo.menu.open = 1;
    demo.menu.selected = 1;

    demo.click_button.base.user = &demo;
    demo.quit_button.base.user = &demo;
    demo.menu.base.user = &demo;
    lg_button_set_action(&demo.click_button, demo_click_action);
    lg_button_set_action(&demo.quit_button, demo_quit_action);
    lg_menu_set_action(&demo.menu, demo_menu_action);

    lg_widget_add(&demo.window, &demo.click_button.base);
    lg_widget_add(&demo.window, &demo.quit_button.base);
    lg_widget_add(&demo.window, &demo.field.base);
    lg_widget_add(&demo.window, &demo.menu.base);

    lg_ui_init(&demo.ui, &demo.window);
    lg_ui_focus(&demo.ui, &demo.field.base);

    mouse_suspend();
    demo_draw();
    pr_serial("DEMO active\n");
    mouse_resume();

    while (demo.running) {
        input_event_t event;
        if (input_wait(&event) != 0)
            continue;

        if (event.type == INPUT_KEY && event.pressed &&
            event.key == LG_KEY_ESCAPE) {
            demo.running = 0;
            break;
        }

        lg_event_t ui_event = { 0 };
        if (event.type == INPUT_KEY) {
            ui_event.type = LG_EVENT_KEY;
            ui_event.key = event.key;
            ui_event.pressed = event.pressed;
            ui_event.modifiers = event.modifiers;
        } else if (event.type == INPUT_MOUSE_MOVE) {
            ui_event.type = LG_EVENT_POINTER_MOVE;
            ui_event.x = event.x;
            ui_event.y = event.y;
        } else if (event.type == INPUT_MOUSE_BUTTON) {
            ui_event.type = event.pressed ? LG_EVENT_POINTER_DOWN
                                          : LG_EVENT_POINTER_UP;
            ui_event.x = event.x;
            ui_event.y = event.y;
            ui_event.button = LG_BUTTON_LEFT;
            ui_event.pressed = event.pressed;
        } else {
            continue;
        }

        mouse_suspend();
        lg_ui_dispatch(&demo.ui, &demo.surface, &ui_event);
        if (demo.running)
            demo_draw();
        mouse_resume();
    }

    mouse_suspend();
    pr_serial("DEMO exit\n");
    return 0;
}

const app_desc_t demo_app = {
    .name = "demo",
    .description = "Widget gallery shared with the paint app",
    .needs_gfx = 1,
    .run = demo_run,
};

#endif /* JEXOS_GFX */
