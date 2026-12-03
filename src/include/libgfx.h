/*
 * libgfx.h - Integer-only drawing library for kernel graphics apps
 *
 * Purpose: Give apps one stable surface abstraction instead of letting them
 *          touch the linear framebuffer or reimplement clipping.  The same
 *          code runs against the real LFB, an offscreen buffer, and the host
 *          test harness, so drawing bugs can be caught without booting.
 *
 * Design: Colours are canonical 0x00RRGGBB values; each surface knows its
 *          RGB field positions and converts on read/write.  Every primitive
 *          clips against the surface, so callers never need a "can I draw
 *          here?" check.  All geometry is integer arithmetic: no FPU state
 *          is touched, which keeps the kernel's integer-only rule intact.
 *
 * Thread-safety: Surfaces belong to whoever draws them.  The widget layer is
 *          not thread-safe; dispatch and draw from one task.
 */

#ifndef LIBGFX_H
#define LIBGFX_H

#include <stdint.h>

/* Canonical 0x00RRGGBB colour. */
typedef uint32_t lg_color_t;

#define LG_RGB(r, g, b) \
    (((lg_color_t)(uint8_t)(r) << 16) | \
     ((lg_color_t)(uint8_t)(g) << 8) | \
     (lg_color_t)(uint8_t)(b))

#define LG_BLACK        0x00000000u
#define LG_WHITE        0x00FFFFFFu
#define LG_RED          0x00FF0000u
#define LG_GREEN        0x0000FF00u
#define LG_BLUE         0x000000FFu
#define LG_GRAY         0x00808080u
#define LG_LIGHT_GRAY   0x00C0C0C0u

#define LG_GLYPH_W      8
#define LG_GLYPH_H      16

/* ------------------------------------------------------------------ */
/* Surfaces                                                            */
/* ------------------------------------------------------------------ */

typedef struct lg_surface {
    volatile uint32_t* pixels;   /**< First pixel of the top row. */
    int32_t width;
    int32_t height;
    int32_t stride;              /**< Pixels per row, including padding. */
    uint8_t red_pos;
    uint8_t green_pos;
    uint8_t blue_pos;
} lg_surface_t;

/*
 * Wrap caller-owned memory.  Use positions 16/8/0 for a canonical offscreen
 * buffer; pass the mode's field positions when wrapping a real framebuffer.
 */
void lg_surface_init(lg_surface_t* surface, void* pixels, int32_t width,
                     int32_t height, int32_t stride, uint8_t red_pos,
                     uint8_t green_pos, uint8_t blue_pos);

void lg_surface_clear(lg_surface_t* surface, lg_color_t color);
void lg_surface_pixel(lg_surface_t* surface, int32_t x, int32_t y,
                      lg_color_t color);
lg_color_t lg_surface_get(const lg_surface_t* surface, int32_t x, int32_t y);

void lg_surface_fill_rect(lg_surface_t* surface, int32_t x, int32_t y,
                          int32_t width, int32_t height, lg_color_t color);
void lg_surface_rect(lg_surface_t* surface, int32_t x, int32_t y,
                     int32_t width, int32_t height, lg_color_t color);
void lg_surface_line(lg_surface_t* surface, int32_t x0, int32_t y0,
                     int32_t x1, int32_t y1, lg_color_t color);
void lg_surface_circle(lg_surface_t* surface, int32_t cx, int32_t cy,
                       int32_t radius, lg_color_t color);
void lg_surface_fill_circle(lg_surface_t* surface, int32_t cx, int32_t cy,
                            int32_t radius, lg_color_t color);
void lg_surface_triangle(lg_surface_t* surface, int32_t x0, int32_t y0,
                         int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                         lg_color_t color);
void lg_surface_fill_triangle(lg_surface_t* surface, int32_t x0, int32_t y0,
                              int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                              lg_color_t color);

/*
 * Copy a rectangle, converting between the two surfaces' pixel formats.
 * Any part outside either surface is clipped.
 */
void lg_surface_blit(lg_surface_t* dst, int32_t dst_x, int32_t dst_y,
                     const lg_surface_t* src, int32_t src_x, int32_t src_y,
                     int32_t width, int32_t height);

/* Draw printable ASCII; non-printable bytes are skipped. */
void lg_surface_text(lg_surface_t* surface, int32_t x, int32_t y,
                     const char* text, lg_color_t color);
void lg_surface_text_bg(lg_surface_t* surface, int32_t x, int32_t y,
                        const char* text, lg_color_t color,
                        lg_color_t background);
int32_t lg_text_width(const char* text);
int32_t lg_text_height(void);

/* ------------------------------------------------------------------ */
/* Widgets                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    LG_WIDGET_BASE = 0,
    LG_WIDGET_WINDOW,
    LG_WIDGET_BUTTON,
    LG_WIDGET_MENU,
    LG_WIDGET_TEXTFIELD,
} lg_widget_type_t;

typedef enum {
    LG_EVENT_NONE = 0,
    LG_EVENT_POINTER_MOVE,
    LG_EVENT_POINTER_DOWN,
    LG_EVENT_POINTER_UP,
    LG_EVENT_KEY,
} lg_event_type_t;

/* Keys that have no printable ASCII representation.  These values are the
 * pseudo-ASCII codes the keyboard driver puts in input_event_t.key, so an
 * event can be passed straight to libgfx without translation.  They used to
 * be a separate, shifted numbering, which silently broke every arrow-key
 * consumer (menu navigation, the music list). */
#define LG_KEY_TAB        0x09
#define LG_KEY_ENTER      0x0D
#define LG_KEY_BACKSPACE  0x08
#define LG_KEY_ESCAPE     0x1B
#define LG_KEY_UP         0x80
#define LG_KEY_DOWN       0x81
#define LG_KEY_LEFT       0x82
#define LG_KEY_RIGHT      0x83
#define LG_KEY_HOME       0x84
#define LG_KEY_END        0x86
#define LG_KEY_DELETE     0x87

#define LG_MOD_SHIFT      0x01
#define LG_MOD_CTRL       0x02

#define LG_BUTTON_LEFT    0x01
#define LG_BUTTON_RIGHT   0x02
#define LG_BUTTON_MIDDLE  0x04

typedef struct lg_event {
    lg_event_type_t type;
    int32_t x;
    int32_t y;
    uint8_t button;
    uint8_t pressed;
    uint8_t key;
    uint8_t modifiers;
} lg_event_t;

typedef struct lg_theme {
    lg_color_t window;
    lg_color_t title;
    lg_color_t title_text;
    lg_color_t face;
    lg_color_t face_active;
    lg_color_t border;
    lg_color_t text;
    lg_color_t text_disabled;
    lg_color_t field;
    lg_color_t field_focus;
    lg_color_t highlight;
    lg_color_t highlight_text;
    int32_t border_width;
    int32_t title_height;
    int32_t padding;
} lg_theme_t;

void lg_theme_default(lg_theme_t* theme);

typedef struct lg_widget lg_widget_t;
typedef void (*lg_widget_draw_fn)(lg_widget_t*, lg_surface_t*,
                                  const lg_theme_t*);
typedef int (*lg_widget_event_fn)(lg_widget_t*, const lg_event_t*);
typedef void (*lg_action_fn)(lg_widget_t*);

struct lg_widget {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    lg_widget_type_t type;
    int32_t id;
    const char* label;
    void* user;

    uint8_t visible;
    uint8_t enabled;
    uint8_t focusable;
    uint8_t focused;
    uint8_t hovered;
    uint8_t pressed;

    lg_widget_draw_fn draw;
    lg_widget_event_fn event;

    lg_widget_t* parent;
    lg_widget_t* children;
    lg_widget_t* next;
};

void lg_widget_init(lg_widget_t* widget, lg_widget_type_t type, int32_t x,
                    int32_t y, int32_t width, int32_t height,
                    const char* label);
void lg_widget_add(lg_widget_t* parent, lg_widget_t* child);
void lg_widget_draw_tree(lg_widget_t* widget, lg_surface_t* surface,
                         const lg_theme_t* theme);
lg_widget_t* lg_widget_hit_test(lg_widget_t* widget, int32_t x, int32_t y);
int lg_widget_contains(const lg_widget_t* widget, int32_t x, int32_t y);

/* Window: body, one-pixel border, optional title bar and label. */
void lg_window_init(lg_widget_t* widget, int32_t x, int32_t y, int32_t width,
                    int32_t height, const char* title);

/* Button: activates on click or Enter/Space while focused. */
typedef struct lg_button {
    lg_widget_t base;
    lg_action_fn action;
} lg_button_t;

void lg_button_init(lg_button_t* button, int32_t x, int32_t y, int32_t width,
                    int32_t height, const char* label);
void lg_button_set_action(lg_button_t* button, lg_action_fn action);

/* Menu: a bar that opens a dropdown list; arrow keys and clicks select. */
typedef struct lg_menu {
    lg_widget_t base;
    const char* const* items;
    uint16_t count;
    uint16_t selected;
    uint8_t open;
    lg_action_fn action;
} lg_menu_t;

void lg_menu_init(lg_menu_t* menu, int32_t x, int32_t y, int32_t width,
                  int32_t height, const char* const* items, uint16_t count);
void lg_menu_set_action(lg_menu_t* menu, lg_action_fn action);

/* Text field: caller owns the NUL-terminated buffer and its capacity. */
typedef struct lg_textfield {
    lg_widget_t base;
    char* text;
    uint16_t capacity;
    uint16_t length;
    uint16_t cursor;
} lg_textfield_t;

void lg_textfield_init(lg_textfield_t* field, int32_t x, int32_t y,
                       int32_t width, int32_t height, char* buffer,
                       uint16_t capacity);

/* ------------------------------------------------------------------ */
/* UI context: focus and hit-test dispatch                             */
/* ------------------------------------------------------------------ */

typedef struct lg_ui {
    lg_widget_t* root;
    lg_widget_t* focus;
    lg_widget_t* pointer_target;
    lg_theme_t theme;
} lg_ui_t;

void lg_ui_init(lg_ui_t* ui, lg_widget_t* root);
void lg_ui_draw(lg_ui_t* ui, lg_surface_t* surface);
void lg_ui_dispatch(lg_ui_t* ui, lg_surface_t* surface, const lg_event_t* event);
void lg_ui_focus(lg_ui_t* ui, lg_widget_t* widget);
void lg_ui_focus_next(lg_ui_t* ui, int direction);

#endif /* LIBGFX_H */
