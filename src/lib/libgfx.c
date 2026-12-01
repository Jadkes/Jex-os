/*
 * libgfx.c - Surface, primitive, blit and text drawing
 *
 * Purpose: Provide the pixel-level half of libgfx.  Everything works on a
 *          caller-supplied surface, so the framebuffer, an offscreen canvas
 *          and the host unit test all share the same code.
 *
 * Design: Pixels are stored in the surface's native format and converted to
 *          and from canonical 0x00RRGGBB at the boundary.  Clipping is done
 *          before any row is touched.  No floating point and no libc calls.
 *
 * Thread-safety: Callers own their surface; nothing here takes a lock.
 */

#include "libgfx.h"
#include "gfx_font.h"

static int32_t abs_i32(int32_t value)
{
    return value < 0 ? -value : value;
}

/*
 * Shrink a span to [0, limit).  Returns 0 when nothing is left.  The early
 * compare avoids len + pos wrapping when both are extreme.
 */
static int clip_span(int32_t* pos, int32_t* len, int32_t limit)
{
    if (*len <= 0 || *pos >= limit)
        return 0;
    if (*pos < 0) {
        if (*pos <= -*len)
            return 0;
        *len += *pos;
        *pos = 0;
    }
    if (*len > limit - *pos)
        *len = limit - *pos;
    return 1;
}

static uint32_t surface_pack(const lg_surface_t* surface, lg_color_t color)
{
    uint32_t red = (color >> 16) & 0xFFu;
    uint32_t green = (color >> 8) & 0xFFu;
    uint32_t blue = color & 0xFFu;

    return (red << surface->red_pos) | (green << surface->green_pos) |
           (blue << surface->blue_pos);
}

static lg_color_t surface_unpack(const lg_surface_t* surface, uint32_t pixel)
{
    uint32_t red = (pixel >> surface->red_pos) & 0xFFu;
    uint32_t green = (pixel >> surface->green_pos) & 0xFFu;
    uint32_t blue = (pixel >> surface->blue_pos) & 0xFFu;

    return (red << 16) | (green << 8) | blue;
}

void lg_surface_init(lg_surface_t* surface, void* pixels, int32_t width,
                     int32_t height, int32_t stride, uint8_t red_pos,
                     uint8_t green_pos, uint8_t blue_pos)
{
    surface->pixels = (volatile uint32_t*)pixels;
    surface->width = width;
    surface->height = height;
    surface->stride = stride > 0 ? stride : width;
    surface->red_pos = red_pos;
    surface->green_pos = green_pos;
    surface->blue_pos = blue_pos;
}

void lg_surface_pixel(lg_surface_t* surface, int32_t x, int32_t y,
                      lg_color_t color)
{
    if (!surface->pixels || x < 0 || y < 0 || x >= surface->width ||
        y >= surface->height)
        return;

    surface->pixels[y * surface->stride + x] =
        surface_pack(surface, color);
}

lg_color_t lg_surface_get(const lg_surface_t* surface, int32_t x, int32_t y)
{
    if (!surface->pixels || x < 0 || y < 0 || x >= surface->width ||
        y >= surface->height)
        return 0;

    return surface_unpack(surface,
                          surface->pixels[y * surface->stride + x]);
}

void lg_surface_fill_rect(lg_surface_t* surface, int32_t x, int32_t y,
                          int32_t width, int32_t height, lg_color_t color)
{
    if (!surface->pixels || !clip_span(&x, &width, surface->width) ||
        !clip_span(&y, &height, surface->height))
        return;

    uint32_t packed = surface_pack(surface, color);

    for (int32_t row = y; row < y + height; row++) {
        volatile uint32_t* line = surface->pixels + row * surface->stride;
        for (int32_t col = x; col < x + width; col++)
            line[col] = packed;
    }
}

void lg_surface_clear(lg_surface_t* surface, lg_color_t color)
{
    lg_surface_fill_rect(surface, 0, 0, surface->width, surface->height,
                         color);
}

void lg_surface_rect(lg_surface_t* surface, int32_t x, int32_t y,
                     int32_t width, int32_t height, lg_color_t color)
{
    if (width <= 0 || height <= 0)
        return;

    lg_surface_fill_rect(surface, x, y, width, 1, color);
    lg_surface_fill_rect(surface, x, y + height - 1, width, 1, color);
    lg_surface_fill_rect(surface, x, y, 1, height, color);
    lg_surface_fill_rect(surface, x + width - 1, y, 1, height, color);
}

void lg_surface_line(lg_surface_t* surface, int32_t x0, int32_t y0,
                     int32_t x1, int32_t y1, lg_color_t color)
{
    int32_t dx = abs_i32(x1 - x0);
    int32_t dy = -abs_i32(y1 - y0);
    int32_t step_x = x0 < x1 ? 1 : -1;
    int32_t step_y = y0 < y1 ? 1 : -1;
    int32_t error = dx + dy;

    for (;;) {
        lg_surface_pixel(surface, x0, y0, color);
        if (x0 == x1 && y0 == y1)
            break;
        int32_t doubled = error * 2;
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

static void circle_points(lg_surface_t* surface, int32_t cx, int32_t cy,
                          int32_t x, int32_t y, lg_color_t color)
{
    lg_surface_pixel(surface, cx + x, cy + y, color);
    lg_surface_pixel(surface, cx - x, cy + y, color);
    lg_surface_pixel(surface, cx + x, cy - y, color);
    lg_surface_pixel(surface, cx - x, cy - y, color);
    lg_surface_pixel(surface, cx + y, cy + x, color);
    lg_surface_pixel(surface, cx - y, cy + x, color);
    lg_surface_pixel(surface, cx + y, cy - x, color);
    lg_surface_pixel(surface, cx - y, cy - x, color);
}

void lg_surface_circle(lg_surface_t* surface, int32_t cx, int32_t cy,
                       int32_t radius, lg_color_t color)
{
    if (radius < 0)
        return;

    int32_t x = radius;
    int32_t y = 0;
    int32_t error = 1 - radius;

    while (x >= y) {
        circle_points(surface, cx, cy, x, y, color);
        y++;
        if (error < 0) {
            error += (y << 1) + 1;
        } else {
            x--;
            error += (y - x) * 2 + 1;
        }
    }
}

void lg_surface_fill_circle(lg_surface_t* surface, int32_t cx, int32_t cy,
                            int32_t radius, lg_color_t color)
{
    if (radius < 0)
        return;

    int32_t x = radius;
    int32_t y = 0;
    int32_t error = 1 - radius;

    while (x >= y) {
        lg_surface_fill_rect(surface, cx - x, cy + y, (x << 1) + 1, 1, color);
        lg_surface_fill_rect(surface, cx - x, cy - y, (x << 1) + 1, 1, color);
        lg_surface_fill_rect(surface, cx - y, cy + x, (y << 1) + 1, 1, color);
        lg_surface_fill_rect(surface, cx - y, cy - x, (y << 1) + 1, 1, color);
        y++;
        if (error < 0) {
            error += (y << 1) + 1;
        } else {
            x--;
            error += (y - x) * 2 + 1;
        }
    }
}

void lg_surface_triangle(lg_surface_t* surface, int32_t x0, int32_t y0,
                         int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                         lg_color_t color)
{
    lg_surface_line(surface, x0, y0, x1, y1, color);
    lg_surface_line(surface, x1, y1, x2, y2, color);
    lg_surface_line(surface, x2, y2, x0, y0, color);
}

/*
 * Half-space edge function.  The result is positive on one side of the edge
 * and negative on the other; a point is inside when all three agree.
 */
static int64_t edge_function(int32_t ax, int32_t ay, int32_t bx, int32_t by,
                             int32_t px, int32_t py)
{
    /* 64-bit products keep extreme caller coordinates from overflowing;
     * the compiler inlines them on i386, so no libgcc helper is pulled in. */
    return (int64_t)(bx - ax) * (py - ay) -
           (int64_t)(by - ay) * (px - ax);
}

void lg_surface_fill_triangle(lg_surface_t* surface, int32_t x0, int32_t y0,
                              int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                              lg_color_t color)
{
    int64_t area = edge_function(x0, y0, x1, y1, x2, y2);
    if (area == 0)
        return;

    int32_t min_x = x0 < x1 ? x0 : x1;
    int32_t max_x = x0 > x1 ? x0 : x1;
    int32_t min_y = y0 < y1 ? y0 : y1;
    int32_t max_y = y0 > y1 ? y0 : y1;

    if (x2 < min_x)
        min_x = x2;
    if (x2 > max_x)
        max_x = x2;
    if (y2 < min_y)
        min_y = y2;
    if (y2 > max_y)
        max_y = y2;

    /* Clip the bounding box before evaluating edges, so extreme input
     * coordinates cannot make the edge products overflow. */
    if (min_x < 0)
        min_x = 0;
    if (min_y < 0)
        min_y = 0;
    if (max_x >= surface->width)
        max_x = surface->width - 1;
    if (max_y >= surface->height)
        max_y = surface->height - 1;
    if (min_x > max_x || min_y > max_y)
        return;

    uint32_t packed = surface_pack(surface, color);

    for (int32_t py = min_y; py <= max_y; py++) {
        volatile uint32_t* line =
            surface->pixels + py * surface->stride;
        for (int32_t px = min_x; px <= max_x; px++) {
            int64_t w0 = edge_function(x0, y0, x1, y1, px, py);
            int64_t w1 = edge_function(x1, y1, x2, y2, px, py);
            int64_t w2 = edge_function(x2, y2, x0, y0, px, py);

            if (area > 0) {
                if (w0 >= 0 && w1 >= 0 && w2 >= 0)
                    line[px] = packed;
            } else {
                if (w0 <= 0 && w1 <= 0 && w2 <= 0)
                    line[px] = packed;
            }
        }
    }
}

void lg_surface_blit(lg_surface_t* dst, int32_t dst_x, int32_t dst_y,
                     const lg_surface_t* src, int32_t src_x, int32_t src_y,
                     int32_t width, int32_t height)
{
    if (!dst->pixels || !src->pixels || width <= 0 || height <= 0)
        return;

    /* Clip in source space, then move the destination by the same amount. */
    int32_t clip_x = src_x;
    int32_t clip_y = src_y;
    int32_t clip_w = width;
    int32_t clip_h = height;
    if (!clip_span(&clip_x, &clip_w, src->width) ||
        !clip_span(&clip_y, &clip_h, src->height))
        return;

    int32_t dst_start_x = dst_x + (clip_x - src_x);
    int32_t dst_start_y = dst_y + (clip_y - src_y);
    int32_t dst_w = clip_w;
    int32_t dst_h = clip_h;
    int32_t unclipped_x = dst_start_x;
    int32_t unclipped_y = dst_start_y;

    if (!clip_span(&dst_start_x, &dst_w, dst->width) ||
        !clip_span(&dst_start_y, &dst_h, dst->height))
        return;

    clip_x += dst_start_x - unclipped_x;
    clip_y += dst_start_y - unclipped_y;

    for (int32_t row = 0; row < dst_h; row++) {
        volatile uint32_t* dst_line =
            dst->pixels + (dst_start_y + row) * dst->stride;
        const volatile uint32_t* src_line =
            src->pixels + (clip_y + row) * src->stride;

        for (int32_t col = 0; col < dst_w; col++) {
            dst_line[dst_start_x + col] = surface_pack(
                dst, surface_unpack(src, src_line[clip_x + col]));
        }
    }
}

int32_t lg_text_height(void)
{
    return LG_GLYPH_H;
}

int32_t lg_text_width(const char* text)
{
    int32_t count = 0;

    if (!text)
        return 0;
    while (text[count] != '\0')
        count++;
    return count * LG_GLYPH_W;
}

static void draw_glyph(lg_surface_t* surface, int32_t x, int32_t y,
                       unsigned char character, lg_color_t color)
{
    if (character < 0x20 || character > 0x7E)
        return;

    const uint8_t* glyph = gfx_font_8x16[character - 0x20];
    for (int32_t row = 0; row < LG_GLYPH_H; row++) {
        uint8_t bits = glyph[row];
        for (int32_t col = 0; col < LG_GLYPH_W; col++) {
            if (bits & (0x80u >> col))
                lg_surface_pixel(surface, x + col, y + row, color);
        }
    }
}

void lg_surface_text(lg_surface_t* surface, int32_t x, int32_t y,
                     const char* text, lg_color_t color)
{
    if (!text)
        return;
    for (int32_t index = 0; text[index] != '\0'; index++, x += LG_GLYPH_W)
        draw_glyph(surface, x, y, (unsigned char)text[index], color);
}

void lg_surface_text_bg(lg_surface_t* surface, int32_t x, int32_t y,
                        const char* text, lg_color_t color,
                        lg_color_t background)
{
    if (!text)
        return;
    for (int32_t index = 0; text[index] != '\0'; index++, x += LG_GLYPH_W) {
        lg_surface_fill_rect(surface, x, y, LG_GLYPH_W, LG_GLYPH_H,
                             background);
        draw_glyph(surface, x, y, (unsigned char)text[index], color);
    }
}
