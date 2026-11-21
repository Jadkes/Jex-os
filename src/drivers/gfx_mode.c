/**
 * @file gfx_mode.c
 * @brief Runtime text ↔ linear-framebuffer video-mode switching.
 *
 * The switch uses the low-memory VBE thunk, maps the reported LFB, and
 * hands the screen to the framebuffer console.  Leaving unmaps the LFB,
 * restores VGA text mode, and returns terminal ownership to the VGA backend.
 *
 * Thread-safety: BSP-only; the single-CPU spike refuses to run with APs.
 */

#define pr_fmt(fmt) "[GFXMODE] " fmt
#include "kernel/printk.h"

#ifdef JEXOS_GFX

#include "gfx.h"
#include "gfx_mode.h"
#include "vbe.h"
#include "terminal.h"
#include "smp.h"
#include <jexos/errno.h>

#ifdef JEXOS_GFX_RUNTIME
#include "timer.h"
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

    if (cpu_count != 1 || cpu_id() != 0) {
        pr_err("refusing switch with %d CPUs; AP quiescing is not implemented\n",
               cpu_count);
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

    gfx_unmap();
    if (vbe_set_mode(VBE_MODE_TEXT) < 0) {
        pr_err("failed to restore text mode\n");
        ret = -EIO;
    }
    terminal_initialize();
    return ret;
}

#ifdef JEXOS_GFX_RUNTIME

#define GFXRT_DWELL_MS 2000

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

    if (cpu_count != 1) {
        pr_serial("GFXRT FAIL single CPU required, got %d\n", cpu_count);
        return -EINVAL;
    }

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

    pixel_failures = gfx_selftest();
    pr_serial("GFXRT gfx-active\n");
    sleep(GFXRT_DWELL_MS);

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
