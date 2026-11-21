#include <terminal.h>
#include <ports.h>
#include <config.h>
#include <string.h>
#include <stddef.h>
#ifdef JEXOS_GFX
#include <gfx.h>
#include <gfx_font.h>
#endif

/**
 * @file terminal.c
 * @brief VGA text mode driver.
 * Handles screen output, scrolling, and cursor management.
 */

// VGA colors
enum vga_color {
	VGA_COLOR_BLACK = 0,
	VGA_COLOR_BLUE = 1,
	VGA_COLOR_GREEN = 2,
	VGA_COLOR_CYAN = 3,
	VGA_COLOR_RED = 4,
	VGA_COLOR_MAGENTA = 5,
	VGA_COLOR_BROWN = 6,
	VGA_COLOR_LIGHT_GREY = 7,
	VGA_COLOR_DARK_GREY = 8,
	VGA_COLOR_LIGHT_BLUE = 9,
	VGA_COLOR_LIGHT_GREEN = 10,
	VGA_COLOR_LIGHT_CYAN = 11,
	VGA_COLOR_LIGHT_RED = 12,
	VGA_COLOR_LIGHT_MAGENTA = 13,
	VGA_COLOR_LIGHT_BROWN = 14,
	VGA_COLOR_WHITE = 15,
};

static inline uint8_t vga_entry_color(enum vga_color fg, enum vga_color bg) {
    return fg | bg << 4;
}

static inline uint16_t vga_entry(unsigned char uc, uint8_t color) {
    return (uint16_t) uc | (uint16_t) color << 8;
}

size_t terminal_row;
size_t terminal_column;
uint8_t terminal_color;
uint16_t* terminal_buffer;

#ifdef JEXOS_GFX
/*
 * Framebuffer backend.  A shadow grid of character+attribute pairs lets
 * scrolling and cursor updates repaint cells without reading pixels back.
 * Geometry stays at 80x25 so the shell and editor keep their layout; on a
 * 640x480 screen the bottom five character rows are unused.
 */
#define GFB_CELL_W      8u
#define GFB_CELL_H      16u
#define GFB_COLS        VGA_WIDTH
#define GFB_ROWS        VGA_HEIGHT

static uint16_t gfb_grid[GFB_ROWS][GFB_COLS];
static int gfb_active;
static int gfb_cursor_x = -1;
static int gfb_cursor_y = -1;

/* Standard VGA 16-colour palette, loaded through gfx_rgb() at init. */
static const uint8_t gfb_vga_rgb[16][3] = {
    {   0,   0,   0 }, {   0,   0, 170 }, {   0, 170,   0 }, {   0, 170, 170 },
    { 170,   0,   0 }, { 170,   0, 170 }, { 170,  85,   0 }, { 170, 170, 170 },
    {  85,  85,  85 }, {  85,  85, 255 }, {  85, 255,  85 }, {  85, 255, 255 },
    { 255,  85,  85 }, { 255,  85, 255 }, { 255, 255,  85 }, { 255, 255, 255 },
};
static uint32_t gfb_palette[16];

static uint32_t gfb_color(uint8_t attr, int background)
{
    uint8_t index = background ? (uint8_t)(attr >> 4) : (uint8_t)(attr & 0x0f);
    return gfb_palette[index & 0x0f];
}

static void gfb_paint_cell(size_t x, size_t y)
{
    uint16_t entry = gfb_grid[y][x];
    unsigned char ch = (unsigned char)(entry & 0xff);
    uint8_t attr = (uint8_t)(entry >> 8);
    uint32_t fg = gfb_color(attr, 0);
    uint32_t bg = gfb_color(attr, 1);
    uint32_t px = (uint32_t)x * GFB_CELL_W;
    uint32_t py = (uint32_t)y * GFB_CELL_H;

    gfx_fill_rect(px, py, GFB_CELL_W, GFB_CELL_H, bg);
    if (ch >= 0x20 && ch <= 0x7e) {
        const uint8_t* glyph = gfx_font_8x16[ch - 0x20];
        for (uint32_t row = 0; row < GFB_CELL_H; row++) {
            uint8_t bits = glyph[row];
            for (uint32_t col = 0; col < GFB_CELL_W; col++) {
                if (bits & (0x80u >> col))
                    gfx_putpixel(px + col, py + row, fg);
            }
        }
    }

    /* Software underline; the VGA hardware cursor is unavailable in LFB mode. */
    if ((int)x == gfb_cursor_x && (int)y == gfb_cursor_y)
        gfx_fill_rect(px, py + GFB_CELL_H - 2, GFB_CELL_W, 2, fg);
}

static void gfb_draw_cell(size_t x, size_t y, char c, uint8_t attr)
{
    if (!gfb_active || x >= GFB_COLS || y >= GFB_ROWS)
        return;
    gfb_grid[y][x] = vga_entry((unsigned char)c, attr);
    gfb_paint_cell(x, y);
}

static void gfb_scroll(void)
{
    const gfx_info_t* info = gfx_get_info();
    volatile uint32_t* lfb = info->lfb;
    uint32_t stride = info->pitch >> 2;

    for (size_t y = 0; y < GFB_ROWS - 1; y++)
        for (size_t x = 0; x < GFB_COLS; x++)
            gfb_grid[y][x] = gfb_grid[y + 1][x];

    /*
     * Copy every raster line of a character cell.  Copying only the first
     * line leaves the rest of each glyph behind, so scrolled text appears
     * to overwrite the line above it.
     */
    for (uint32_t y = 0; y < GFB_ROWS - 1; y++) {
        volatile uint32_t* dst = lfb + y * GFB_CELL_H * stride;
        volatile uint32_t* src = lfb + (y + 1) * GFB_CELL_H * stride;
        for (uint32_t word = 0; word < GFB_CELL_H * stride; word++)
            dst[word] = src[word];
    }

    uint16_t blank = vga_entry(' ', terminal_color);
    for (size_t x = 0; x < GFB_COLS; x++)
        gfb_grid[GFB_ROWS - 1][x] = blank;
    gfx_fill_rect(0, (GFB_ROWS - 1) * GFB_CELL_H,
                  GFB_COLS * GFB_CELL_W, GFB_CELL_H, gfb_color(terminal_color, 1));

    /* The cursor moved up with its row; the next update_cursor() fixes it. */
    if (gfb_cursor_y > 0)
        gfb_cursor_y--;
    terminal_row = GFB_ROWS - 1;
}

static void gfb_update_cursor(int x, int y)
{
    if (!gfb_active || x < 0 || y < 0 ||
        (size_t)x >= GFB_COLS || (size_t)y >= GFB_ROWS)
        return;
    if (x == gfb_cursor_x && y == gfb_cursor_y)
        return;

    int old_x = gfb_cursor_x;
    int old_y = gfb_cursor_y;
    gfb_cursor_x = x;
    gfb_cursor_y = y;
    if (old_x >= 0 && old_y >= 0)
        gfb_paint_cell((size_t)old_x, (size_t)old_y);
    gfb_paint_cell((size_t)x, (size_t)y);
}

/**
 * gfx_console_init - switch the terminal to the framebuffer backend
 *
 * Called after gfx_init(), so the palette and framebuffer geometry are
 * known.  Later terminal_initialize() calls clear the framebuffer console
 * just like the VGA one.
 */
void gfx_console_init(void)
{
    const gfx_info_t* info = gfx_get_info();
    if (!gfx_is_ready() || !info ||
        info->width < GFB_COLS * GFB_CELL_W ||
        info->height < GFB_ROWS * GFB_CELL_H)
        return;

    for (size_t i = 0; i < 16; i++)
        gfb_palette[i] = gfx_rgb(gfb_vga_rgb[i][0], gfb_vga_rgb[i][1],
                                 gfb_vga_rgb[i][2]);

    gfb_active = 1;
    gfb_cursor_x = -1;
    gfb_cursor_y = -1;
    terminal_row = 0;
    terminal_column = 0;
    terminal_color = vga_entry_color(VGA_COLOR_LIGHT_GREEN, VGA_COLOR_BLACK);

    for (size_t y = 0; y < GFB_ROWS; y++)
        for (size_t x = 0; x < GFB_COLS; x++)
            gfb_grid[y][x] = vga_entry(' ', terminal_color);

    gfx_clear(gfb_palette[VGA_COLOR_BLACK]);
    update_cursor(0, 0);
}
#endif /* JEXOS_GFX */

/**
 * @brief Enables the VGA hardware cursor.
 * @param cursor_start The starting scanline of the cursor.
 * @param cursor_end The ending scanline of the cursor.
 */
void enable_cursor(uint8_t cursor_start, uint8_t cursor_end) {
#ifdef JEXOS_GFX
    if (gfb_active) return;
#endif
	outb(VGA_CTRL_PORT, VGA_CRTC_CURSOR_START);
	outb(VGA_DATA_PORT, (inb(VGA_DATA_PORT) & 0xC0) | cursor_start);
	outb(VGA_CTRL_PORT, VGA_CRTC_CURSOR_END);
	outb(VGA_DATA_PORT, (inb(VGA_DATA_PORT) & 0xE0) | cursor_end);
}

/**
 * @brief Updates the cursor position on the screen.
 * @param x The column coordinate.
 * @param y The row coordinate.
 */
void update_cursor(int x, int y) {
#ifdef JEXOS_GFX
    if (gfb_active) {
        gfb_update_cursor(x, y);
        return;
    }
#endif
	uint16_t pos = y * VGA_WIDTH + x;
	outb(VGA_CTRL_PORT, VGA_CRTC_CURSOR_LOC_LO);
	outb(VGA_DATA_PORT, (uint8_t) (pos & 0xFF));
	outb(VGA_CTRL_PORT, VGA_CRTC_CURSOR_LOC_HI);
	outb(VGA_DATA_PORT, (uint8_t) ((pos >> 8) & 0xFF));
}

/**
 * @brief Initializes the terminal, clearing the screen and setting the initial color.
 */
void terminal_initialize(void) {
	terminal_row = 0;
	terminal_column = 0;
	terminal_color = vga_entry_color(VGA_COLOR_LIGHT_GREEN, VGA_COLOR_BLACK);
#ifdef JEXOS_GFX
    if (gfx_is_ready()) {
        gfx_console_init();
        return;
    }
    /* Runtime mode-leave unmaps the LFB before reinitialising the terminal. */
    gfb_active = 0;
    gfb_cursor_x = -1;
    gfb_cursor_y = -1;
#endif
	terminal_buffer = (uint16_t*) VGA_MEMORY_ADDR;
	for (size_t y = 0; y < VGA_HEIGHT; y++) {
		for (size_t x = 0; x < VGA_WIDTH; x++) {
			terminal_buffer[y * VGA_WIDTH + x] = vga_entry(' ', terminal_color);
		}
	}
    enable_cursor(14, 15);
    update_cursor(0, 0);
}

/**
 * @brief Sets the current terminal color for future output.
 * @param color The VGA color attribute.
 */
void terminal_setcolor(uint8_t color) {
    terminal_color = color;
}

/**
 * @brief Places a character at a specific location on the screen.
 * @param c The character to display.
 * @param color The color attribute.
 * @param x The column coordinate.
 * @param y The row coordinate.
 */
void terminal_putentryat(char c, uint8_t color, size_t x, size_t y) {
#ifdef JEXOS_GFX
    if (gfb_active) {
        gfb_draw_cell(x, y, c, color);
        return;
    }
#endif
	terminal_buffer[y * VGA_WIDTH + x] = vga_entry(c, color);
}

/**
 * @brief Scrolls the terminal screen up by one line.
 */
void terminal_scroll(void) {
#ifdef JEXOS_GFX
    if (gfb_active) {
        gfb_scroll();
        return;
    }
#endif
    for (size_t y = 0; y < VGA_HEIGHT - 1; y++) {
        for (size_t x = 0; x < VGA_WIDTH; x++) {
            terminal_buffer[y * VGA_WIDTH + x] = terminal_buffer[(y + 1) * VGA_WIDTH + x];
        }
    }
    for (size_t x = 0; x < VGA_WIDTH; x++) {
        terminal_putentryat(' ', terminal_color, x, VGA_HEIGHT - 1);
    }
    terminal_row = VGA_HEIGHT - 1;
}

/**
 * @brief Outputs a single character to the terminal, handling special characters like newline.
 * @param c The character to output.
 */
void terminal_putchar(char c) {
    if (c == '\n') {
        terminal_column = 0;
        terminal_row++;
        if (terminal_row == VGA_HEIGHT) terminal_scroll();
        update_cursor(terminal_column, terminal_row);
        return;
    } else if (c == '\b') {
        if (terminal_column > 0) {
            terminal_column--;
            terminal_putentryat(' ', terminal_color, terminal_column, terminal_row);
        }
        update_cursor(terminal_column, terminal_row);
        return;
    }
	terminal_putentryat(c, terminal_color, terminal_column, terminal_row);
	if (++terminal_column == VGA_WIDTH) {
		terminal_column = 0;
		if (++terminal_row == VGA_HEIGHT) terminal_scroll();
	}
    update_cursor(terminal_column, terminal_row);
}

/**
 * @brief Writes a buffer of characters to the terminal.
 * @param data Pointer to the character buffer.
 * @param size The number of characters to write.
 */
void terminal_write(const char* data, size_t size) {
	for (size_t i = 0; i < size; i++) terminal_putchar(data[i]);
}

/**
 * @brief Writes a null-terminated string to the terminal.
 * @param data Pointer to the null-terminated string.
 */
void terminal_writestring(const char* data) {
    if (!data) return;
    terminal_write(data, strlen(data));
}
