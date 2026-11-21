/**
 * @file gfx.h
 * @brief Linear framebuffer graphics primitives.
 *
 * Only 32-bpp direct-color modes are supported.  The framebuffer is
 * mapped into kernel virtual space by gfx_init(); callers must use the
 * returned pointer rather than the physical address.
 */

#ifndef GFX_H
#define GFX_H

#include <stdint.h>
#include "multiboot.h"

typedef struct gfx_info {
    volatile uint32_t* lfb;   /**< Mapped linear framebuffer. */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;           /**< Bytes per scanline, including padding. */
    uint32_t bpp;
    uint8_t  red_pos;
    uint8_t  green_pos;
    uint8_t  blue_pos;
} gfx_info_t;

/* Validate the bootloader mode, map the LFB, and prepare the primitives. */
int gfx_init(void);

/* Runtime-switch helpers: validate a fresh VBE block, map it, or unmap it. */
int gfx_validate_mode(const vbe_mode_info_t* mode);
int gfx_init_from_mode(const vbe_mode_info_t* mode);
int gfx_unmap(void);

/* Draw a test pattern and read it back; returns the number of failures. */
int gfx_selftest(void);

void gfx_clear(uint32_t color);
void gfx_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   uint32_t color);
void gfx_putpixel(uint32_t x, uint32_t y, uint32_t color);

/* Pack 8-bit components using the mode's RGB field positions. */
uint32_t gfx_rgb(uint8_t red, uint8_t green, uint8_t blue);

int gfx_is_ready(void);
const gfx_info_t* gfx_get_info(void);

#endif /* GFX_H */
