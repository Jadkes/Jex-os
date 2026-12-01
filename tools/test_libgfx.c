/*
 * test_libgfx.c - Host-side tests for the integer drawing library
 *
 * Purpose: Exercise clipping, primitives, blitting, text and widget dispatch
 *          against ordinary memory, so geometry regressions show up without a
 *          QEMU boot.  Build with ASan/UBSan through `make test-libgfx`.
 */

#include "libgfx.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int condition, int line, const char* what)
{
    if (condition)
        return;
    failures++;
    printf("FAIL line %d: %s\n", line, what);
}

#define CHECK(condition) check((condition), __LINE__, #condition)

static void test_clipping(void)
{
    static uint32_t pixels[64 * 48];
    lg_surface_t surface;

    lg_surface_init(&surface, pixels, 64, 48, 64, 16, 8, 0);
    lg_surface_clear(&surface, LG_BLACK);

    lg_surface_fill_rect(&surface, -5, -5, 10, 10, LG_RED);
    CHECK(lg_surface_get(&surface, 0, 0) == LG_RED);
    CHECK(lg_surface_get(&surface, 4, 4) == LG_RED);
    CHECK(lg_surface_get(&surface, 5, 5) == LG_BLACK);

    lg_surface_clear(&surface, LG_BLACK);
    lg_surface_fill_rect(&surface, 60, 40, 20, 20, LG_GREEN);
    CHECK(lg_surface_get(&surface, 63, 47) == LG_GREEN);
    CHECK(lg_surface_get(&surface, 59, 39) == LG_BLACK);

    lg_surface_fill_rect(&surface, 100, 100, 10, 10, LG_BLUE);
    lg_surface_fill_rect(&surface, 0, 0, 0, 10, LG_BLUE);
    lg_surface_pixel(&surface, -1, 0, LG_BLUE);
    lg_surface_pixel(&surface, 64, 0, LG_BLUE);
    CHECK(lg_surface_get(&surface, 63, 47) == LG_GREEN);

    /* Fully off the left edge: len <= -pos leaves nothing. */
    lg_surface_fill_rect(&surface, -80, 10, 10, 10, LG_RED);
    CHECK(lg_surface_get(&surface, 0, 10) == LG_BLACK);
}

static void test_primitives(void)
{
    static uint32_t pixels[64 * 48];
    lg_surface_t surface;

    lg_surface_init(&surface, pixels, 64, 48, 64, 16, 8, 0);
    lg_surface_clear(&surface, LG_BLACK);

    lg_surface_line(&surface, 0, 0, 63, 47, LG_WHITE);
    CHECK(lg_surface_get(&surface, 0, 0) == LG_WHITE);
    CHECK(lg_surface_get(&surface, 63, 47) == LG_WHITE);
    int lit = 0;
    for (int32_t x = 0; x < 64; x++)
        for (int32_t y = 0; y < 48; y++)
            if (lg_surface_get(&surface, x, y) == LG_WHITE)
                lit++;
    CHECK(lit == 64);

    lg_surface_clear(&surface, LG_BLACK);
    lg_surface_rect(&surface, 10, 10, 20, 10, LG_BLUE);
    CHECK(lg_surface_get(&surface, 10, 10) == LG_BLUE);
    CHECK(lg_surface_get(&surface, 29, 19) == LG_BLUE);
    CHECK(lg_surface_get(&surface, 15, 15) == LG_BLACK);

    lg_surface_clear(&surface, LG_BLACK);
    lg_surface_circle(&surface, 20, 20, 8, LG_RED);
    CHECK(lg_surface_get(&surface, 20, 12) == LG_RED);
    CHECK(lg_surface_get(&surface, 20, 28) == LG_RED);
    CHECK(lg_surface_get(&surface, 12, 20) == LG_RED);
    CHECK(lg_surface_get(&surface, 28, 20) == LG_RED);
    CHECK(lg_surface_get(&surface, 20, 20) == LG_BLACK);

    lg_surface_clear(&surface, LG_BLACK);
    lg_surface_fill_circle(&surface, 40, 10, 5, LG_GREEN);
    CHECK(lg_surface_get(&surface, 40, 10) == LG_GREEN);
    CHECK(lg_surface_get(&surface, 45, 10) == LG_GREEN);
    CHECK(lg_surface_get(&surface, 46, 10) == LG_BLACK);

    lg_surface_clear(&surface, LG_BLACK);
    lg_surface_fill_triangle(&surface, 30, 30, 50, 30, 40, 46, LG_WHITE);
    CHECK(lg_surface_get(&surface, 40, 34) == LG_WHITE);
    CHECK(lg_surface_get(&surface, 30, 45) == LG_BLACK);

    lg_surface_clear(&surface, LG_BLACK);
    lg_surface_triangle(&surface, 2, 2, 30, 2, 16, 20, LG_BLUE);
    CHECK(lg_surface_get(&surface, 2, 2) == LG_BLUE);
    CHECK(lg_surface_get(&surface, 16, 20) == LG_BLUE);
}

static void test_blit_and_text(void)
{
    static uint32_t src_pixels[8 * 8];
    static uint32_t dst_pixels[64 * 48];
    lg_surface_t src;
    lg_surface_t dst;

    lg_surface_init(&src, src_pixels, 8, 8, 8, 16, 8, 0);
    lg_surface_init(&dst, dst_pixels, 64, 48, 64, 16, 8, 0);
    lg_surface_clear(&src, LG_RED);
    lg_surface_fill_rect(&src, 3, 3, 2, 2, LG_BLUE);
    lg_surface_clear(&dst, LG_BLACK);

    lg_surface_blit(&dst, 10, 10, &src, 0, 0, 8, 8);
    CHECK(lg_surface_get(&dst, 10, 10) == LG_RED);
    CHECK(lg_surface_get(&dst, 13, 13) == LG_BLUE);
    CHECK(lg_surface_get(&dst, 18, 18) == LG_BLACK);

    lg_surface_clear(&dst, LG_BLACK);
    lg_surface_blit(&dst, -2, -2, &src, 0, 0, 8, 8);
    CHECK(lg_surface_get(&dst, 0, 0) == LG_RED);
    CHECK(lg_surface_get(&dst, 1, 1) == LG_BLUE);
    CHECK(lg_surface_get(&dst, 5, 5) == LG_RED);
    CHECK(lg_surface_get(&dst, 6, 6) == LG_BLACK);

    /* Clip in source space too: the first two rows/columns are lost. */
    lg_surface_clear(&dst, LG_BLACK);
    lg_surface_blit(&dst, 10, 10, &src, -2, -2, 8, 8);
    CHECK(lg_surface_get(&dst, 10, 10) == LG_BLACK);
    CHECK(lg_surface_get(&dst, 12, 12) == LG_RED);
    CHECK(lg_surface_get(&dst, 15, 15) == LG_BLUE);
    CHECK(lg_surface_get(&dst, 17, 17) == LG_RED);
    CHECK(lg_surface_get(&dst, 18, 18) == LG_BLACK);

    lg_surface_clear(&dst, LG_BLACK);
    lg_surface_blit(&dst, 60, 44, &src, 0, 0, 8, 8);
    CHECK(lg_surface_get(&dst, 60, 44) == LG_RED);
    CHECK(lg_surface_get(&dst, 63, 47) == LG_BLUE);

    CHECK(lg_text_width("AB") == 16);
    CHECK(lg_text_height() == 16);

    lg_surface_clear(&dst, LG_BLACK);
    lg_surface_text(&dst, 0, 0, "A", LG_WHITE);
    int lit = 0;
    for (int32_t y = 0; y < 16; y++)
        for (int32_t x = 0; x < 8; x++)
            if (lg_surface_get(&dst, x, y) == LG_WHITE)
                lit++;
    CHECK(lit > 0);

    lg_surface_text_bg(&dst, 8, 0, "B", LG_WHITE, LG_BLUE);
    CHECK(lg_surface_get(&dst, 8, 0) == LG_BLUE ||
          lg_surface_get(&dst, 8, 0) == LG_WHITE);

    /* A BGR surface must pack and unpack through canonical colours. */
    lg_surface_t bgr;
    static uint32_t bgr_pixels[4 * 4];
    lg_surface_init(&bgr, bgr_pixels, 4, 4, 4, 0, 8, 16);
    lg_surface_clear(&bgr, LG_RGB(1, 2, 3));
    CHECK(bgr_pixels[0] == 0x00030201u);
    CHECK(lg_surface_get(&bgr, 0, 0) == LG_RGB(1, 2, 3));
}

static int button_clicks;
static int menu_selections;

static void on_button(lg_widget_t* widget)
{
    (void)widget;
    button_clicks++;
}

static void on_menu(lg_widget_t* widget)
{
    lg_menu_t* menu = (lg_menu_t*)widget;
    (void)menu;
    menu_selections++;
}

static void send_pointer(lg_ui_t* ui, lg_surface_t* surface,
                         lg_event_type_t type, int32_t x, int32_t y)
{
    lg_event_t event = { 0 };
    event.type = type;
    event.x = x;
    event.y = y;
    event.button = LG_BUTTON_LEFT;
    event.pressed = type == LG_EVENT_POINTER_DOWN;
    lg_ui_dispatch(ui, surface, &event);
}

static void send_key(lg_ui_t* ui, lg_surface_t* surface, uint8_t key,
                     uint8_t modifiers)
{
    lg_event_t event = { 0 };
    event.type = LG_EVENT_KEY;
    event.key = key;
    event.pressed = 1;
    event.modifiers = modifiers;
    lg_ui_dispatch(ui, surface, &event);
}

static void test_widgets(void)
{
    static uint32_t pixels[240 * 160];
    static const char* const menu_items[] = { "File", "Edit", "View" };
    char field_text[16] = "seed";
    lg_surface_t surface;
    lg_ui_t ui;
    lg_widget_t window;
    lg_button_t button;
    lg_textfield_t field;
    lg_menu_t menu;

    lg_surface_init(&surface, pixels, 240, 160, 240, 16, 8, 0);
    lg_surface_clear(&surface, LG_RGB(0x10, 0x10, 0x10));

    lg_window_init(&window, 0, 0, 240, 160, "Demo");
    lg_button_init(&button, 10, 30, 70, 20, "OK");
    lg_textfield_init(&field, 95, 30, 120, 20, field_text,
                      (uint16_t)sizeof(field_text));
    lg_menu_init(&menu, 10, 60, 90, 18, menu_items, 3);

    CHECK(field.length == 4);
    CHECK(field.cursor == 4);

    lg_widget_add(&window, &button.base);
    lg_widget_add(&window, &field.base);
    lg_widget_add(&window, &menu.base);

    lg_button_set_action(&button, on_button);
    lg_menu_set_action(&menu, on_menu);

    lg_ui_init(&ui, &window);
    CHECK(ui.focus == &button.base);

    lg_ui_draw(&ui, &surface);
    CHECK(lg_surface_get(&surface, 0, 0) == ui.theme.border);
    CHECK(lg_surface_get(&surface, 5, 5) == ui.theme.title);
    CHECK(lg_surface_get(&surface, 200, 100) != LG_RGB(0x10, 0x10, 0x10));

    /* Button click and release inside activates once. */
    send_pointer(&ui, &surface, LG_EVENT_POINTER_DOWN, 20, 40);
    CHECK(button.base.pressed);
    send_pointer(&ui, &surface, LG_EVENT_POINTER_UP, 20, 40);
    CHECK(button_clicks == 1);
    CHECK(!button.base.pressed);

    /* Press inside, release outside: no activation. */
    send_pointer(&ui, &surface, LG_EVENT_POINTER_DOWN, 20, 40);
    send_pointer(&ui, &surface, LG_EVENT_POINTER_UP, 120, 140);
    CHECK(button_clicks == 1);

    /* Keyboard activation on the focused button. */
    send_key(&ui, &surface, LG_KEY_ENTER, 0);
    CHECK(button_clicks == 2);

    /* Tab order: button -> field -> menu -> button; Shift-Tab reverses. */
    send_key(&ui, &surface, LG_KEY_TAB, 0);
    CHECK(ui.focus == &field.base);
    send_key(&ui, &surface, LG_KEY_TAB, 0);
    CHECK(ui.focus == &menu.base);
    send_key(&ui, &surface, LG_KEY_TAB, 0);
    CHECK(ui.focus == &button.base);
    send_key(&ui, &surface, LG_KEY_TAB, LG_MOD_SHIFT);
    CHECK(ui.focus == &menu.base);

    /* Text field editing and caret movement. */
    lg_ui_focus(&ui, &field.base);
    field_text[0] = '\0';
    field.length = 0;
    field.cursor = 0;

    send_key(&ui, &surface, 'H', 0);
    send_key(&ui, &surface, 'i', 0);
    CHECK(strcmp(field_text, "Hi") == 0);
    CHECK(field.length == 2);
    send_key(&ui, &surface, LG_KEY_BACKSPACE, 0);
    CHECK(strcmp(field_text, "H") == 0);
    send_key(&ui, &surface, LG_KEY_HOME, 0);
    CHECK(field.cursor == 0);
    send_key(&ui, &surface, LG_KEY_DELETE, 0);
    CHECK(strcmp(field_text, "") == 0);
    send_key(&ui, &surface, LG_KEY_END, 0);
    CHECK(field.cursor == 0);

    /* Menu opens on click, selects by row, and invokes the action. */
    lg_surface_clear(&surface, LG_BLACK);
    send_pointer(&ui, &surface, LG_EVENT_POINTER_DOWN, 20, 65);
    CHECK(menu.open);
    CHECK(lg_widget_hit_test(&window, 20, 65) == &menu.base);

    lg_ui_draw(&ui, &surface);
    CHECK(lg_surface_get(&surface, 12, 78 + 2) == ui.theme.highlight);

    send_pointer(&ui, &surface, LG_EVENT_POINTER_DOWN, 20, 100);
    CHECK(!menu.open);
    CHECK(menu.selected == 1);
    CHECK(menu_selections == 1);

    /* A click on another widget dismisses an open menu. */
    send_pointer(&ui, &surface, LG_EVENT_POINTER_DOWN, 20, 65);
    CHECK(menu.open);
    send_pointer(&ui, &surface, LG_EVENT_POINTER_DOWN, 120, 130);
    CHECK(!menu.open);

    /* Hover tracking only marks the widget under the pointer. */
    lg_event_t move = { 0 };
    move.type = LG_EVENT_POINTER_MOVE;
    move.x = 20;
    move.y = 40;
    lg_ui_dispatch(&ui, &surface, &move);
    CHECK(button.base.hovered);
    move.x = 200;
    move.y = 130;
    lg_ui_dispatch(&ui, &surface, &move);
    CHECK(!button.base.hovered);
}

int main(void)
{
    test_clipping();
    test_primitives();
    test_blit_and_text();
    test_widgets();

    if (failures) {
        printf("libgfx: FAIL (%d assertion(s))\n", failures);
        return 1;
    }
    printf("libgfx: PASS\n");
    return 0;
}
