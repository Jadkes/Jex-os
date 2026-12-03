/*
 * libgfx_widgets.c - Retained widgets and focus dispatch for libgfx
 *
 * Purpose: Give graphics apps windows, buttons, menus and text fields without
 *          each app inventing its own hit-testing and focus rules.
 *
 * Design: Widgets are plain structs linked into a parent/child tree, drawn in
 *          insertion order (later siblings are on top).  Hit-testing walks the
 *          tree in reverse order and can find popup areas that extend outside
 *          a parent's rectangle.  The UI context owns focus and the widget
 *          that captured a pointer press.
 *
 * Thread-safety: Single-task only; the caller must not dispatch and draw
 *          concurrently.
 */

#include "libgfx.h"
#include "keyboard.h"

/* Event keys are the keyboard driver's pseudo-ASCII codes.  Keep the two
 * sets pinned together: a silent divergence here means arrows and Home/End
 * reach widgets as unrelated keys. */
_Static_assert(LG_KEY_UP == KEY_UP, "LG_KEY_UP must match the driver");
_Static_assert(LG_KEY_DOWN == KEY_DOWN, "LG_KEY_DOWN must match the driver");
_Static_assert(LG_KEY_LEFT == KEY_LEFT, "LG_KEY_LEFT must match the driver");
_Static_assert(LG_KEY_RIGHT == KEY_RIGHT, "LG_KEY_RIGHT must match the driver");
_Static_assert(LG_KEY_HOME == KEY_HOME, "LG_KEY_HOME must match the driver");
_Static_assert(LG_KEY_END == KEY_END, "LG_KEY_END must match the driver");

#define LG_MENU_ITEM_HEIGHT 18
#define LG_MENU_MARKER_W    8
#define LG_FIELD_PADDING    4

void lg_theme_default(lg_theme_t* theme)
{
    theme->window = LG_RGB(0x30, 0x38, 0x40);
    theme->title = LG_RGB(0x40, 0x50, 0x60);
    theme->title_text = LG_WHITE;
    theme->face = LG_RGB(0xC0, 0xC0, 0xC0);
    theme->face_active = LG_RGB(0x90, 0x90, 0x90);
    theme->border = LG_BLACK;
    theme->text = LG_BLACK;
    theme->text_disabled = LG_GRAY;
    theme->field = LG_WHITE;
    theme->field_focus = LG_RGB(0xF0, 0xF0, 0xFF);
    theme->highlight = LG_RGB(0x00, 0x00, 0x80);
    theme->highlight_text = LG_WHITE;
    theme->border_width = 1;
    theme->title_height = 18;
    theme->padding = 4;
}

void lg_widget_init(lg_widget_t* widget, lg_widget_type_t type, int32_t x,
                    int32_t y, int32_t width, int32_t height,
                    const char* label)
{
    lg_widget_t empty = { 0 };

    *widget = empty;
    widget->type = type;
    widget->x = x;
    widget->y = y;
    widget->width = width;
    widget->height = height;
    widget->label = label;
    widget->visible = 1;
    widget->enabled = 1;
}

void lg_widget_add(lg_widget_t* parent, lg_widget_t* child)
{
    if (!parent || !child)
        return;

    child->parent = parent;
    child->next = 0;

    if (!parent->children) {
        parent->children = child;
        return;
    }

    lg_widget_t* tail = parent->children;
    while (tail->next)
        tail = tail->next;
    tail->next = child;
}

int lg_widget_contains(const lg_widget_t* widget, int32_t x, int32_t y)
{
    if (!widget || !widget->visible)
        return 0;

    int32_t height = widget->height;
    if (widget->type == LG_WIDGET_MENU) {
        const lg_menu_t* menu = (const lg_menu_t*)widget;
        if (menu->open)
            height += (int32_t)menu->count * LG_MENU_ITEM_HEIGHT;
    }

    return x >= widget->x && y >= widget->y &&
           x < widget->x + widget->width && y < widget->y + height;
}

static lg_widget_t* hit_recursive(lg_widget_t* widget, int32_t x, int32_t y)
{
    if (!widget || !widget->visible)
        return 0;

    /* Later siblings are drawn last, so search them last-and-keep. */
    lg_widget_t* found = 0;
    for (lg_widget_t* child = widget->children; child; child = child->next) {
        lg_widget_t* hit = hit_recursive(child, x, y);
        if (hit)
            found = hit;
    }

    if (found)
        return found;
    return lg_widget_contains(widget, x, y) ? widget : 0;
}

lg_widget_t* lg_widget_hit_test(lg_widget_t* widget, int32_t x, int32_t y)
{
    return hit_recursive(widget, x, y);
}

static void draw_window(lg_widget_t* widget, lg_surface_t* surface,
                        const lg_theme_t* theme)
{
    int32_t border = theme->border_width;

    lg_surface_fill_rect(surface, widget->x, widget->y, widget->width,
                         widget->height, theme->window);
    lg_surface_rect(surface, widget->x, widget->y, widget->width,
                    widget->height, theme->border);

    if (theme->title_height <= 0)
        return;

    lg_surface_fill_rect(surface, widget->x + border, widget->y + border,
                         widget->width - border * 2, theme->title_height,
                         theme->title);
    if (widget->label) {
        int32_t text_y = widget->y + border +
                         (theme->title_height - LG_GLYPH_H) / 2;
        lg_surface_text(surface, widget->x + border + theme->padding, text_y,
                        widget->label, theme->title_text);
    }
}

void lg_window_init(lg_widget_t* widget, int32_t x, int32_t y, int32_t width,
                    int32_t height, const char* title)
{
    lg_widget_init(widget, LG_WIDGET_WINDOW, x, y, width, height, title);
    widget->draw = draw_window;
}

static void draw_centered(lg_surface_t* surface, const lg_widget_t* widget,
                          lg_color_t color)
{
    if (!widget->label)
        return;

    int32_t text_x = widget->x +
                     (widget->width - lg_text_width(widget->label)) / 2;
    int32_t text_y = widget->y + (widget->height - LG_GLYPH_H) / 2;
    lg_surface_text(surface, text_x, text_y, widget->label, color);
}

static void draw_button(lg_widget_t* widget, lg_surface_t* surface,
                        const lg_theme_t* theme)
{
    lg_color_t face = widget->pressed ? theme->face_active : theme->face;
    if (!widget->enabled)
        face = LG_GRAY;

    lg_surface_fill_rect(surface, widget->x, widget->y, widget->width,
                         widget->height, face);
    lg_surface_rect(surface, widget->x, widget->y, widget->width,
                    widget->height, theme->border);

    if (widget->focused) {
        lg_surface_rect(surface, widget->x + 2, widget->y + 2,
                        widget->width - 4, widget->height - 4,
                        theme->highlight);
    }

    draw_centered(surface, widget,
                  widget->enabled ? theme->text : theme->text_disabled);
}

static void draw_menu(lg_widget_t* widget, lg_surface_t* surface,
                      const lg_theme_t* theme)
{
    lg_menu_t* menu = (lg_menu_t*)widget;
    const char* label = widget->label;

    if (menu->items && menu->selected < menu->count)
        label = menu->items[menu->selected];

    lg_surface_fill_rect(surface, widget->x, widget->y, widget->width,
                         widget->height, theme->face);
    lg_surface_rect(surface, widget->x, widget->y, widget->width,
                    widget->height, theme->border);
    if (label) {
        int32_t text_y = widget->y + (widget->height - LG_GLYPH_H) / 2;
        lg_surface_text(surface, widget->x + theme->padding, text_y, label,
                        theme->text);
    }

    /* Small down-pointing marker on the right edge. */
    int32_t marker_x = widget->x + widget->width - theme->padding -
                       LG_MENU_MARKER_W;
    int32_t marker_y = widget->y + (widget->height - 4) / 2;
    lg_surface_fill_triangle(surface, marker_x, marker_y, marker_x + 7,
                             marker_y, marker_x + 3, marker_y + 4,
                             theme->text);

    if (!menu->open || !menu->items)
        return;

    int32_t list_y = widget->y + widget->height;
    for (uint16_t index = 0; index < menu->count; index++) {
        int32_t row_y = list_y + (int32_t)index * LG_MENU_ITEM_HEIGHT;
        lg_color_t row_color =
            index == menu->selected ? theme->highlight : theme->field;
        lg_color_t text_color =
            index == menu->selected ? theme->highlight_text : theme->text;

        lg_surface_fill_rect(surface, widget->x, row_y, widget->width,
                             LG_MENU_ITEM_HEIGHT, row_color);
        lg_surface_rect(surface, widget->x, row_y, widget->width,
                        LG_MENU_ITEM_HEIGHT, theme->border);
        lg_surface_text(surface, widget->x + theme->padding,
                        row_y + (LG_MENU_ITEM_HEIGHT - LG_GLYPH_H) / 2,
                        menu->items[index], text_color);
    }
}

static void draw_textfield(lg_widget_t* widget, lg_surface_t* surface,
                           const lg_theme_t* theme)
{
    lg_textfield_t* field = (lg_textfield_t*)widget;
    lg_color_t background = widget->focused ? theme->field_focus : theme->field;

    lg_surface_fill_rect(surface, widget->x, widget->y, widget->width,
                         widget->height, background);
    lg_surface_rect(surface, widget->x, widget->y, widget->width,
                    widget->height,
                    widget->focused ? theme->highlight : theme->border);

    int32_t text_x = widget->x + LG_FIELD_PADDING;
    int32_t text_y = widget->y + (widget->height - LG_GLYPH_H) / 2;
    if (field->text)
        lg_surface_text(surface, text_x, text_y, field->text, theme->text);

    if (widget->focused) {
        int32_t caret_x = text_x + (int32_t)field->cursor * LG_GLYPH_W;
        lg_surface_fill_rect(surface, caret_x, text_y, 1, LG_GLYPH_H,
                             theme->text);
    }
}

static void button_activate(lg_button_t* button)
{
    if (button->action)
        button->action(&button->base);
}

static int button_event(lg_widget_t* widget, const lg_event_t* event)
{
    lg_button_t* button = (lg_button_t*)widget;

    if (!widget->enabled)
        return 0;

    if (event->type == LG_EVENT_POINTER_DOWN &&
        event->button == LG_BUTTON_LEFT) {
        widget->pressed = 1;
        return 1;
    }

    if (event->type == LG_EVENT_POINTER_UP &&
        event->button == LG_BUTTON_LEFT) {
        uint8_t was_pressed = widget->pressed;
        widget->pressed = 0;
        if (was_pressed && lg_widget_contains(widget, event->x, event->y)) {
            button_activate(button);
            return 1;
        }
        return was_pressed;
    }

    if (event->type == LG_EVENT_KEY && event->pressed &&
        (event->key == LG_KEY_ENTER || event->key == ' ')) {
        button_activate(button);
        return 1;
    }

    return 0;
}

void lg_button_init(lg_button_t* button, int32_t x, int32_t y, int32_t width,
                    int32_t height, const char* label)
{
    lg_widget_init(&button->base, LG_WIDGET_BUTTON, x, y, width, height, label);
    button->base.focusable = 1;
    button->base.draw = draw_button;
    button->base.event = button_event;
    button->action = 0;
}

void lg_button_set_action(lg_button_t* button, lg_action_fn action)
{
    button->action = action;
}

static void menu_select(lg_menu_t* menu, uint16_t index)
{
    if (!menu->items || index >= menu->count)
        return;

    menu->selected = index;
    menu->open = 0;
    if (menu->action)
        menu->action(&menu->base);
}

static int menu_event(lg_widget_t* widget, const lg_event_t* event)
{
    lg_menu_t* menu = (lg_menu_t*)widget;

    if (event->type == LG_EVENT_KEY && event->pressed) {
        if (event->key == LG_KEY_ESCAPE && menu->open) {
            menu->open = 0;
            return 1;
        }
        if (!menu->open || menu->count == 0)
            return 0;
        if (event->key == LG_KEY_UP) {
            menu->selected = menu->selected == 0 ? menu->count - 1
                                                 : menu->selected - 1;
            return 1;
        }
        if (event->key == LG_KEY_DOWN) {
            menu->selected++;
            if (menu->selected >= menu->count)
                menu->selected = 0;
            return 1;
        }
        if (event->key == LG_KEY_ENTER) {
            menu_select(menu, menu->selected);
            return 1;
        }
        return 0;
    }

    if (event->type != LG_EVENT_POINTER_DOWN ||
        event->button != LG_BUTTON_LEFT)
        return 0;

    if (!menu->open) {
        menu->open = 1;
        return 1;
    }

    int32_t list_y = widget->y + widget->height;
    if (event->y >= list_y && event->y < list_y + menu->count *
                                                 LG_MENU_ITEM_HEIGHT) {
        uint16_t index = (uint16_t)((event->y - list_y) /
                                    LG_MENU_ITEM_HEIGHT);
        menu_select(menu, index);
        return 1;
    }

    menu->open = 0;
    return 1;
}

void lg_menu_init(lg_menu_t* menu, int32_t x, int32_t y, int32_t width,
                  int32_t height, const char* const* items, uint16_t count)
{
    lg_widget_init(&menu->base, LG_WIDGET_MENU, x, y, width, height,
                   (items && count) ? items[0] : "menu");
    menu->base.focusable = 1;
    menu->base.draw = draw_menu;
    menu->base.event = menu_event;
    menu->items = items;
    menu->count = count;
    menu->selected = 0;
    menu->open = 0;
    menu->action = 0;
}

void lg_menu_set_action(lg_menu_t* menu, lg_action_fn action)
{
    menu->action = action;
}

static void field_insert(lg_textfield_t* field, char character)
{
    if (!field->text || field->length + 1 >= field->capacity)
        return;

    for (uint16_t index = field->length; index > field->cursor; index--)
        field->text[index] = field->text[index - 1];
    field->text[field->cursor] = character;
    field->cursor++;
    field->length++;
    field->text[field->length] = '\0';
}

static void field_backspace(lg_textfield_t* field)
{
    if (!field->text || field->cursor == 0)
        return;

    for (uint16_t index = field->cursor - 1; index < field->length; index++)
        field->text[index] = field->text[index + 1];
    field->cursor--;
    field->length--;
}

static void field_delete(lg_textfield_t* field)
{
    if (!field->text || field->cursor >= field->length)
        return;

    for (uint16_t index = field->cursor; index < field->length; index++)
        field->text[index] = field->text[index + 1];
    field->length--;
}

static int textfield_event(lg_widget_t* widget, const lg_event_t* event)
{
    lg_textfield_t* field = (lg_textfield_t*)widget;

    if (event->type == LG_EVENT_POINTER_DOWN &&
        event->button == LG_BUTTON_LEFT) {
        int32_t caret = (event->x - widget->x - LG_FIELD_PADDING) / LG_GLYPH_W;
        if (caret < 0)
            caret = 0;
        if (caret > field->length)
            caret = field->length;
        field->cursor = (uint16_t)caret;
        return 1;
    }

    if (event->type != LG_EVENT_KEY || !event->pressed)
        return 0;

    switch (event->key) {
    case LG_KEY_BACKSPACE:
        field_backspace(field);
        return 1;
    case LG_KEY_DELETE:
        field_delete(field);
        return 1;
    case LG_KEY_LEFT:
        if (field->cursor > 0)
            field->cursor--;
        return 1;
    case LG_KEY_RIGHT:
        if (field->cursor < field->length)
            field->cursor++;
        return 1;
    case LG_KEY_HOME:
        field->cursor = 0;
        return 1;
    case LG_KEY_END:
        field->cursor = field->length;
        return 1;
    default:
        break;
    }

    if (event->key >= 0x20 && event->key <= 0x7E) {
        field_insert(field, (char)event->key);
        return 1;
    }
    return 0;
}

void lg_textfield_init(lg_textfield_t* field, int32_t x, int32_t y,
                       int32_t width, int32_t height, char* buffer,
                       uint16_t capacity)
{
    lg_widget_init(&field->base, LG_WIDGET_TEXTFIELD, x, y, width, height, 0);
    field->base.focusable = 1;
    field->base.draw = draw_textfield;
    field->base.event = textfield_event;
    field->text = buffer;
    field->capacity = capacity;
    field->length = 0;
    field->cursor = 0;

    if (buffer && capacity > 0) {
        while (field->length + 1 < capacity &&
               buffer[field->length] != '\0')
            field->length++;
        buffer[field->length] = '\0';
        field->cursor = field->length;
    }
}

void lg_widget_draw_tree(lg_widget_t* widget, lg_surface_t* surface,
                         const lg_theme_t* theme)
{
    if (!widget || !widget->visible)
        return;

    if (widget->draw)
        widget->draw(widget, surface, theme);

    for (lg_widget_t* child = widget->children; child; child = child->next)
        lg_widget_draw_tree(child, surface, theme);
}

static int count_focusable(const lg_widget_t* widget)
{
    if (!widget || !widget->visible || !widget->enabled)
        return 0;

    int count = widget->focusable ? 1 : 0;
    for (const lg_widget_t* child = widget->children; child;
         child = child->next)
        count += count_focusable(child);
    return count;
}

static lg_widget_t* nth_focusable(lg_widget_t* widget, int* index,
                                  int target)
{
    if (!widget || !widget->visible || !widget->enabled)
        return 0;

    if (widget->focusable) {
        if (*index == target)
            return widget;
        (*index)++;
    }

    for (lg_widget_t* child = widget->children; child; child = child->next) {
        lg_widget_t* found = nth_focusable(child, index, target);
        if (found)
            return found;
    }
    return 0;
}

static int focus_index_of(const lg_widget_t* widget, const lg_widget_t* target,
                          int* index)
{
    if (!widget || !widget->visible || !widget->enabled)
        return 0;

    if (widget == target)
        return 1;

    if (widget->focusable)
        (*index)++;

    for (const lg_widget_t* child = widget->children; child;
         child = child->next) {
        if (focus_index_of(child, target, index))
            return 1;
    }
    return 0;
}

void lg_ui_focus(lg_ui_t* ui, lg_widget_t* widget)
{
    if (!ui)
        return;

    if (ui->focus)
        ui->focus->focused = 0;
    ui->focus = widget;
    if (widget)
        widget->focused = 1;
}

void lg_ui_focus_next(lg_ui_t* ui, int direction)
{
    if (!ui || !ui->root)
        return;

    int total = count_focusable(ui->root);
    if (total == 0)
        return;

    int current = -1;
    if (ui->focus) {
        int index = 0;
        if (focus_index_of(ui->root, ui->focus, &index))
            current = index;
    }

    int target;
    if (direction == 0) {
        target = current < 0 ? 0 : current;
    } else {
        target = current + (direction > 0 ? 1 : -1);
        if (target >= total)
            target = 0;
        if (target < 0)
            target = total - 1;
    }

    int index = 0;
    lg_ui_focus(ui, nth_focusable(ui->root, &index, target));
}

static lg_widget_t* find_open_menu(lg_widget_t* widget)
{
    if (!widget || !widget->visible)
        return 0;

    if (widget->type == LG_WIDGET_MENU && ((lg_menu_t*)widget)->open)
        return widget;

    for (lg_widget_t* child = widget->children; child; child = child->next) {
        lg_widget_t* found = find_open_menu(child);
        if (found)
            return found;
    }
    return 0;
}

static void clear_hovered(lg_widget_t* widget)
{
    if (!widget)
        return;
    widget->hovered = 0;
    for (lg_widget_t* child = widget->children; child; child = child->next)
        clear_hovered(child);
}

void lg_ui_init(lg_ui_t* ui, lg_widget_t* root)
{
    lg_ui_t empty = { 0 };

    *ui = empty;
    ui->root = root;
    lg_theme_default(&ui->theme);
    lg_ui_focus_next(ui, 0);
}

void lg_ui_draw(lg_ui_t* ui, lg_surface_t* surface)
{
    if (!ui || !surface)
        return;
    lg_widget_draw_tree(ui->root, surface, &ui->theme);
}

void lg_ui_dispatch(lg_ui_t* ui, lg_surface_t* surface,
                    const lg_event_t* event)
{
    (void)surface;

    if (!ui || !event)
        return;

    if (event->type == LG_EVENT_KEY) {
        if (event->pressed && event->key == LG_KEY_TAB) {
            lg_ui_focus_next(ui, (event->modifiers & LG_MOD_SHIFT) ? -1 : 1);
            return;
        }
        if (ui->focus && ui->focus->event)
            (void)ui->focus->event(ui->focus, event);
        return;
    }

    if (event->type == LG_EVENT_POINTER_MOVE) {
        clear_hovered(ui->root);
        lg_widget_t* target = lg_widget_hit_test(ui->root, event->x, event->y);
        if (target)
            target->hovered = 1;
        return;
    }

    if (event->type == LG_EVENT_POINTER_DOWN &&
        event->button == LG_BUTTON_LEFT) {
        lg_widget_t* target = lg_widget_hit_test(ui->root, event->x, event->y);

        /* A click outside an open dropdown dismisses it, like a real menu. */
        lg_menu_t* open_menu = (lg_menu_t*)find_open_menu(ui->root);
        if (open_menu && target != &open_menu->base)
            open_menu->open = 0;

        ui->pointer_target = target;
        if (target && target->focusable)
            lg_ui_focus(ui, target);
        if (target && target->event)
            (void)target->event(target, event);
        return;
    }

    if (event->type == LG_EVENT_POINTER_UP) {
        lg_widget_t* target = ui->pointer_target;
        ui->pointer_target = 0;
        if (!target)
            target = lg_widget_hit_test(ui->root, event->x, event->y);
        if (target && target->event)
            (void)target->event(target, event);
    }
}
