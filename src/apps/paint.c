/*
 * paint.c - Mouse painting app built on libgfx widgets
 *
 * Purpose: First real graphics app: colour swatches, a widget toolbar and a
 *          freehand canvas.  It also proves the app registry and the
 *          text -> LFB -> text transition from the shell.
 *
 * Design: Strokes are drawn incrementally instead of repainting the canvas.
 *          Every canvas update brackets mouse_suspend()/mouse_resume() so the
 *          pointer's saved background can never overwrite fresh pixels.
 *
 * Thread-safety: Runs in the shell task; input arrives through the shared
 *          queue, not by reading PS/2 hardware.
 */

#include "apps.h"

#ifdef JEXOS_GFX

#define pr_fmt(fmt) "[PAINT] " fmt
#include "kernel/printk.h"
#include "libgfx.h"
#include "gfx.h"
#include "input.h"
#include "mouse.h"
#include <jexos/errno.h>

#define PAINT_TOOLBAR_H   64
/* Strokes are 3x3, so keep the first plottable row clear of the toolbar. */
#define PAINT_CANVAS_TOP  (PAINT_TOOLBAR_H + 1)
#define PAINT_SWATCH_X    8
#define PAINT_SWATCH_Y    28
#define PAINT_SWATCH_SIZE 24
#define PAINT_SWATCH_STEP 32
#define PAINT_COLOR_COUNT 8

#define CLEAR_BUTTON_X    380
#define CLEAR_BUTTON_Y    18
#define CLEAR_BUTTON_W    90
#define CLEAR_BUTTON_H    28
#define QUIT_BUTTON_X     490
#define QUIT_BUTTON_Y     18
#define QUIT_BUTTON_W     100
#define QUIT_BUTTON_H     28

typedef struct paint_state {
    const gfx_info_t* info;
    lg_surface_t surface;
    lg_ui_t ui;
    lg_widget_t root;
    lg_button_t clear_button;
    lg_button_t quit_button;
    lg_color_t color;
    int color_index;
    int running;
    int clear_request;
    int drawing;
    int left_down;
    int last_x;
    int last_y;
} paint_state_t;

static paint_state_t paint;

static const lg_color_t paint_colors[PAINT_COLOR_COUNT] = {
    LG_BLACK,
    LG_RED,
    LG_GREEN,
    LG_BLUE,
    LG_RGB(0xFF, 0xFF, 0x00),
    LG_RGB(0xFF, 0x00, 0xFF),
    LG_RGB(0x00, 0xFF, 0xFF),
    LG_WHITE,
};

static int abs_i32(int value)
{
    return value < 0 ? -value : value;
}

static void paint_clear_action(lg_widget_t* widget)
{
    paint_state_t* state = (paint_state_t*)widget->user;
    if (state) {
        state->clear_request = 1;
        pr_serial("PAINT clear\n");
    }
}

static void paint_quit_action(lg_widget_t* widget)
{
    paint_state_t* state = (paint_state_t*)widget->user;
    if (state)
        state->running = 0;
}

static void paint_draw_swatches(void)
{
    for (int index = 0; index < PAINT_COLOR_COUNT; index++) {
        int x = PAINT_SWATCH_X + index * PAINT_SWATCH_STEP;
        lg_surface_fill_rect(&paint.surface, x, PAINT_SWATCH_Y,
                             PAINT_SWATCH_SIZE, PAINT_SWATCH_SIZE,
                             paint_colors[index]);
        lg_surface_rect(&paint.surface, x, PAINT_SWATCH_Y, PAINT_SWATCH_SIZE,
                        PAINT_SWATCH_SIZE, LG_BLACK);
    }

    int selected_x = PAINT_SWATCH_X + paint.color_index * PAINT_SWATCH_STEP;
    lg_surface_rect(&paint.surface, selected_x - 2, PAINT_SWATCH_Y - 2,
                    PAINT_SWATCH_SIZE + 4, PAINT_SWATCH_SIZE + 4, LG_WHITE);
}

static void paint_draw_toolbar(void)
{
    lg_surface_fill_rect(&paint.surface, 0, 0, paint.info->width,
                         PAINT_TOOLBAR_H, paint.ui.theme.window);
    lg_surface_text(&paint.surface, 8, 4, "JexOS Paint",
                    paint.ui.theme.title_text);
    paint_draw_swatches();
}

static void paint_fill_canvas(void)
{
    lg_surface_fill_rect(&paint.surface, 0, PAINT_TOOLBAR_H,
                         paint.info->width,
                         paint.info->height - PAINT_TOOLBAR_H, LG_WHITE);
}

static void paint_select_color(int index)
{
    if (index < 0 || index >= PAINT_COLOR_COUNT)
        return;
    paint.color_index = index;
    paint.color = paint_colors[index];
}

static int paint_swatch_at(int x, int y)
{
    for (int index = 0; index < PAINT_COLOR_COUNT; index++) {
        int left = PAINT_SWATCH_X + index * PAINT_SWATCH_STEP;
        if (x >= left && x < left + PAINT_SWATCH_SIZE &&
            y >= PAINT_SWATCH_Y && y < PAINT_SWATCH_Y + PAINT_SWATCH_SIZE)
            return index;
    }
    return -1;
}

static void paint_plot(int x, int y)
{
    if (y < PAINT_CANVAS_TOP || x < 1)
        return;
    lg_surface_fill_rect(&paint.surface, x - 1, y - 1, 3, 3, paint.color);
}

/* Bresenham with the canvas clip applied per point, not just to endpoints. */
static void paint_line(int x0, int y0, int x1, int y1)
{
    int dx = abs_i32(x1 - x0);
    int dy = -abs_i32(y1 - y0);
    int step_x = x0 < x1 ? 1 : -1;
    int step_y = y0 < y1 ? 1 : -1;
    int error = dx + dy;

    for (;;) {
        paint_plot(x0, y0);
        if (x0 == x1 && y0 == y1)
            break;
        int doubled = error * 2;
        if (doubled >= dy) {
            error += dy;
            x0 += step_x;
        }
        if (doubled <= dx) {
            error += dx;
            y0 += step_y;
        }
    }
}

static void paint_redraw_toolbar(void)
{
    paint_draw_toolbar();
    lg_ui_draw(&paint.ui, &paint.surface);
}

static void paint_update_cursor(int y)
{
    mouse_set_cursor(y >= PAINT_CANVAS_TOP ? MOUSE_CURSOR_BRUSH
                                           : MOUSE_CURSOR_ARROW);
}

static void paint_handle_button(const input_event_t* event, int pressed)
{
    lg_event_t ui_event = { 0 };
    ui_event.type = pressed ? LG_EVENT_POINTER_DOWN : LG_EVENT_POINTER_UP;
    ui_event.x = event->x;
    ui_event.y = event->y;
    ui_event.button = LG_BUTTON_LEFT;
    ui_event.pressed = pressed;

    mouse_suspend();
    lg_ui_dispatch(&paint.ui, &paint.surface, &ui_event);

    if (pressed) {
        pr_serial("PAINT down x=%d y=%d\n", event->x, event->y);
        int swatch = paint_swatch_at(event->x, event->y);
        if (swatch >= 0) {
            paint_select_color(swatch);
            pr_serial("PAINT color %d\n", paint.color_index);
            paint_redraw_toolbar();
        } else if (event->y >= PAINT_CANVAS_TOP) {
            paint.drawing = 1;
            paint.last_x = event->x;
            paint.last_y = event->y;
            paint_plot(event->x, event->y);
        } else {
            paint_redraw_toolbar();
        }
    } else {
        pr_serial("PAINT up x=%d y=%d\n", event->x, event->y);
        if (paint.drawing) {
            paint.drawing = 0;
            pr_serial("PAINT stroke x0=%d y0=%d x1=%d y1=%d "
                      "color=0x%06x\n",
                      paint.last_x, paint.last_y, event->x, event->y,
                      (unsigned)paint.color);
        }
        paint_redraw_toolbar();
    }

    paint_update_cursor(event->y);
    mouse_resume();
}

static void paint_handle_move(const input_event_t* event)
{
    lg_event_t ui_event = { 0 };
    ui_event.type = LG_EVENT_POINTER_MOVE;
    ui_event.x = event->x;
    ui_event.y = event->y;

    pr_serial("PAINT pointer x=%d y=%d\n", event->x, event->y);

    mouse_suspend();
    lg_ui_dispatch(&paint.ui, &paint.surface, &ui_event);
    if (paint.drawing && (event->buttons & INPUT_BUTTON_LEFT) &&
        event->y >= PAINT_CANVAS_TOP) {
        paint_line(paint.last_x, paint.last_y, event->x, event->y);
        paint.last_x = event->x;
        paint.last_y = event->y;
    }
    paint_update_cursor(event->y);
    mouse_resume();
}

static void paint_handle_key(const input_event_t* event)
{
    lg_event_t ui_event = { 0 };

    if (!event->pressed)
        return;

    if (event->key == LG_KEY_ESCAPE || event->key == 'q') {
        paint.running = 0;
        return;
    }
    if (event->key == 'c') {
        paint.clear_request = 1;
        return;
    }
    if (event->key >= '1' && event->key < '1' + PAINT_COLOR_COUNT) {
        pr_serial("PAINT color %d\n", event->key - '1');
        mouse_suspend();
        paint_select_color(event->key - '1');
        paint_redraw_toolbar();
        mouse_resume();
        return;
    }

    ui_event.type = LG_EVENT_KEY;
    ui_event.key = event->key;
    ui_event.pressed = event->pressed;
    ui_event.modifiers = event->modifiers;
    mouse_suspend();
    lg_ui_dispatch(&paint.ui, &paint.surface, &ui_event);
    paint_redraw_toolbar();
    mouse_resume();
}

static void paint_handle_event(const input_event_t* event)
{
    if (event->type == INPUT_KEY) {
        paint_handle_key(event);
    } else if (event->type == INPUT_MOUSE_BUTTON) {
        /* Button events carry the mask *after* the change, so a release has
         * LEFT clear.  Comparing transitions keeps the pointer-up that the
         * widget needs to activate a button, instead of dropping it when no
         * stroke is in progress. */
        int left = (event->buttons & INPUT_BUTTON_LEFT) != 0;
        if (left != paint.left_down) {
            paint.left_down = left;
            paint_handle_button(event, left);
        }
    } else if (event->type == INPUT_MOUSE_MOVE) {
        paint_handle_move(event);
    }
}

static int paint_run(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    paint.info = gfx_get_info();
    if (!paint.info)
        return -EIO;

    paint.running = 1;
    paint.clear_request = 0;
    paint.drawing = 0;
    paint.left_down = 0;
    paint_select_color(0);

    lg_surface_init(&paint.surface, (void*)paint.info->lfb,
                    (int32_t)paint.info->width, (int32_t)paint.info->height,
                    (int32_t)(paint.info->pitch >> 2), paint.info->red_pos,
                    paint.info->green_pos, paint.info->blue_pos);

    mouse_suspend();
    paint_fill_canvas();
    paint_draw_toolbar();

    lg_widget_init(&paint.root, LG_WIDGET_BASE, 0, 0,
                   (int32_t)paint.info->width, (int32_t)paint.info->height, 0);
    lg_button_init(&paint.clear_button, CLEAR_BUTTON_X, CLEAR_BUTTON_Y,
                   CLEAR_BUTTON_W, CLEAR_BUTTON_H, "Clear");
    lg_button_init(&paint.quit_button, QUIT_BUTTON_X, QUIT_BUTTON_Y,
                   QUIT_BUTTON_W, QUIT_BUTTON_H, "Quit");
    paint.clear_button.base.user = &paint;
    paint.quit_button.base.user = &paint;
    lg_button_set_action(&paint.clear_button, paint_clear_action);
    lg_button_set_action(&paint.quit_button, paint_quit_action);
    lg_widget_add(&paint.root, &paint.clear_button.base);
    lg_widget_add(&paint.root, &paint.quit_button.base);

    lg_ui_init(&paint.ui, &paint.root);
    /* The toolbar buttons should not grab focus on launch: the leftover
     * Enter from the launching command would otherwise press them. */
    lg_ui_focus(&paint.ui, 0);
    lg_ui_draw(&paint.ui, &paint.surface);
    paint_draw_swatches();

    pr_serial("PAINT active\n");
    mouse_resume();

    uint16_t pointer_y;
    mouse_position(0, &pointer_y);
    paint_update_cursor((int)pointer_y);

    while (paint.running) {
        input_event_t event;
        if (input_wait(&event) != 0)
            continue;

        paint_handle_event(&event);

        if (paint.clear_request) {
            paint.clear_request = 0;
            mouse_suspend();
            paint_fill_canvas();
            paint_redraw_toolbar();
            mouse_resume();
        }
    }

    mouse_suspend();
    mouse_set_cursor(MOUSE_CURSOR_ARROW);
    pr_serial("PAINT exit\n");
    return 0;
}

const app_desc_t paint_app = {
    .name = "paint",
    .description = "Mouse painting with colour swatches",
    .needs_gfx = 1,
    .run = paint_run,
};

#endif /* JEXOS_GFX */
