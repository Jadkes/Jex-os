/**
 * @file gfx.c
 * @brief 32-bpp linear framebuffer setup and primitive drawing.
 *
 * The bootloader leaves the VBE mode descriptor in multiboot_info.  The
 * linear framebuffer usually sits above the kernel's 512 MB identity
 * map, so each page has to be mapped explicitly before it is touched.
 */

#define pr_fmt(fmt) "[GFX] " fmt
#include "kernel/printk.h"
#include "gfx.h"
#include "multiboot.h"
#include "paging.h"
#include <jexos/errno.h>
#include <string.h>

extern multiboot_info_t* g_mboot_info;

/*
 * Pick a virtual range outside the identity map and off a 4 MB boundary
 * by one page.  The offset matters: get_table_in() self-maps PTE[0] of
 * every new page table for the scratch window, so mapping the LFB at
 * PTE[0] would overwrite that self-map and break non-current page-table
 * access later.
 */
#define GFX_VADDR_BASE 0xF0001000u

static gfx_info_t g_gfx;
static int g_ready;
static uint32_t g_mapped_pages;

int gfx_is_ready(void)
{
    return g_ready;
}

const gfx_info_t* gfx_get_info(void)
{
    return &g_gfx;
}

uint32_t gfx_rgb(uint8_t red, uint8_t green, uint8_t blue)
{
    if (!g_ready)
        return 0;
    return ((uint32_t)red << g_gfx.red_pos)
         | ((uint32_t)green << g_gfx.green_pos)
         | ((uint32_t)blue << g_gfx.blue_pos);
}

/**
 * @brief Validate a VBE mode block before any video or mapping change.
 *
 * @return 0 on success, negative errno otherwise.
 */
int gfx_validate_mode(const vbe_mode_info_t* mode)
{
    if (!mode) {
        pr_err("mode info is null\n");
        return -EINVAL;
    }
    if (mode->memory_model != VBE_MEMORY_MODEL_DIRECT || mode->bits_per_pixel != 32) {
        pr_err("unsupported mode: model=%u bpp=%u (need direct/32)\n",
               mode->memory_model, mode->bits_per_pixel);
        return -EINVAL;
    }
    if (!mode->phys_base_addr || !mode->x_resolution || !mode->y_resolution) {
        pr_err("incomplete mode: lfb=0x%08x %ux%u\n", mode->phys_base_addr,
               mode->x_resolution, mode->y_resolution);
        return -EINVAL;
    }
    if (mode->bytes_per_scan_line < mode->x_resolution * 4) {
        pr_err("pitch %u too small for %u pixels\n",
               mode->bytes_per_scan_line, mode->x_resolution);
        return -EINVAL;
    }
    if (mode->red_field_position >= 32 || mode->green_field_position >= 32 ||
        mode->blue_field_position >= 32) {
        pr_err("invalid RGB field positions\n");
        return -EINVAL;
    }
    return 0;
}

/**
 * Map the LFB described by a validated mode block.  Partial mappings are
 * rolled back so a failed enter can leave the text console untouched.
 */
static int gfx_map_mode(const vbe_mode_info_t* mode, uint32_t* pages_out)
{
    uint64_t fb_bytes = (uint64_t)mode->bytes_per_scan_line * mode->y_resolution;
    uint32_t phys_start = mode->phys_base_addr & 0xFFFFF000u;
    uint32_t offset = mode->phys_base_addr - phys_start;
    uint32_t pages = (uint32_t)((offset + fb_bytes + 0xFFFu) >> 12);
    uint32_t mapped = 0;

    for (uint32_t i = 0; i < pages; i++) {
        uint32_t phys = phys_start + (i << 12);
        uint32_t virt = GFX_VADDR_BASE + (i << 12);

        if (map_page((void*)phys, (void*)virt, PAGE_PRESENT | PAGE_RW) < 0) {
            pr_err("map failed at phys=0x%08x virt=0x%08x\n", phys, virt);
            while (mapped)
                paging_unmap_page((void*)(GFX_VADDR_BASE + (--mapped << 12)));
            return -ENOMEM;
        }
        __asm__ volatile("invlpg (%0)" :: "r"(virt));
        mapped++;
    }

    *pages_out = pages;
    return 0;
}

/**
 * @brief Validate a mode block and map its framebuffer.
 *
 * Used by both the boot-time multiboot path and the runtime VBE switch.
 */
int gfx_init_from_mode(const vbe_mode_info_t* mode)
{
    uint32_t pages = 0;
    uint32_t offset;
    int ret;

    if (g_ready)
        return 0;

    ret = gfx_validate_mode(mode);
    if (ret)
        return ret;

    ret = gfx_map_mode(mode, &pages);
    if (ret)
        return ret;

    offset = mode->phys_base_addr & 0xFFFu;
    g_gfx.lfb       = (volatile uint32_t*)(GFX_VADDR_BASE + offset);
    g_gfx.width     = mode->x_resolution;
    g_gfx.height    = mode->y_resolution;
    g_gfx.pitch     = mode->bytes_per_scan_line;
    g_gfx.bpp       = mode->bits_per_pixel;
    g_gfx.red_pos   = mode->red_field_position;
    g_gfx.green_pos = mode->green_field_position;
    g_gfx.blue_pos  = mode->blue_field_position;
    g_mapped_pages  = pages;
    g_ready = 1;

    pr_serial("ready: %ux%u %ubpp pitch=%u phys=0x%08x virt=0x%08x pages=%u\n",
              g_gfx.width, g_gfx.height, g_gfx.bpp, g_gfx.pitch,
              mode->phys_base_addr, (uint32_t)g_gfx.lfb, pages);
    return 0;
}

/**
 * @brief Validate the bootloader mode, map the LFB, and prepare primitives.
 */
int gfx_init(void)
{
    if (!g_mboot_info || !(g_mboot_info->flags & MULTIBOOT_INFO_VBE_INFO)) {
        pr_err("no VBE mode information\n");
        return -ENODEV;
    }
    if (!g_mboot_info->vbe_mode_info) {
        pr_err("VBE mode pointer is null\n");
        return -ENODEV;
    }

    return gfx_init_from_mode(
        (const vbe_mode_info_t*)g_mboot_info->vbe_mode_info);
}

/**
 * @brief Unmap the LFB without freeing its MMIO frames.
 *
 * The terminal must be switched back to the VGA backend before calling
 * this, otherwise later writes would fault on the unmapped address.
 */
int gfx_unmap(void)
{
    if (!g_ready)
        return 0;

    for (uint32_t i = 0; i < g_mapped_pages; i++)
        paging_unmap_page((void*)(GFX_VADDR_BASE + (i << 12)));

    g_mapped_pages = 0;
    g_ready = 0;
    memset(&g_gfx, 0, sizeof(g_gfx));
    pr_serial("LFB unmapped\n");
    return 0;
}

void gfx_putpixel(uint32_t x, uint32_t y, uint32_t color)
{
    if (!g_ready || x >= g_gfx.width || y >= g_gfx.height)
        return;

    volatile uint32_t* row = g_gfx.lfb + y * (g_gfx.pitch >> 2);
    row[x] = color;
}

void gfx_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   uint32_t color)
{
    if (!g_ready || x >= g_gfx.width || y >= g_gfx.height || !w || !h)
        return;

    /* Clip without letting x + w or y + h wrap around. */
    if (w > g_gfx.width - x)
        w = g_gfx.width - x;
    if (h > g_gfx.height - y)
        h = g_gfx.height - y;

    for (uint32_t row_index = y; row_index < y + h; row_index++) {
        volatile uint32_t* row = g_gfx.lfb + row_index * (g_gfx.pitch >> 2);
        for (uint32_t col = x; col < x + w; col++)
            row[col] = color;
    }
}

void gfx_clear(uint32_t color)
{
    gfx_fill_rect(0, 0, g_gfx.width, g_gfx.height, color);
}

/**
 * @brief Draw three color bars plus a white square, then read the
 *        framebuffer back at four known points.
 *
 * The readback is the actual proof that the LFB mapping is writable;
 * the bars are also what a human sees in the QEMU window.
 *
 * @return Number of failed pixel checks (0 = pass).
 */
int gfx_selftest(void)
{
    if (!g_ready || g_gfx.width < 32 || g_gfx.height < 32)
        return 1;

    uint32_t red   = gfx_rgb(255, 0, 0);
    uint32_t green = gfx_rgb(0, 255, 0);
    uint32_t blue  = gfx_rgb(0, 0, 255);
    uint32_t white = gfx_rgb(255, 255, 255);
    uint32_t black = gfx_rgb(0, 0, 0);

    uint32_t third = g_gfx.width / 3;

    gfx_clear(black);
    gfx_fill_rect(0, 0, third, g_gfx.height, red);
    gfx_fill_rect(third, 0, third, g_gfx.height, green);
    gfx_fill_rect(2 * third, 0, g_gfx.width - 2 * third, g_gfx.height, blue);

    uint32_t box_x = g_gfx.width / 2;
    uint32_t box_y = g_gfx.height / 2;
    gfx_fill_rect(box_x - 8, box_y - 8, 16, 16, white);

    uint32_t check_x[4]   = { 10, third + 10, 2 * third + 10, box_x };
    uint32_t check_y[4]   = { 10, 10, 10, box_y };
    uint32_t check_rgb[4] = { red, green, blue, white };
    const char* names[4]  = { "red", "green", "blue", "white" };

    uint32_t stride = g_gfx.pitch >> 2;
    int failures = 0;

    for (int i = 0; i < 4; i++) {
        uint32_t got = g_gfx.lfb[check_y[i] * stride + check_x[i]];
        if (got != check_rgb[i]) {
            pr_serial("selftest FAIL %s: expected=0x%06x got=0x%06x\n",
                      names[i], check_rgb[i], got);
            failures++;
        }
    }

    pr_serial("selftest %s (%d/4 pixels)\n",
              failures ? "FAIL" : "PASS", 4 - failures);
    return failures;
}
