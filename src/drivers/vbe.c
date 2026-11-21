/**
 * @file vbe.c
 * @brief C wrapper around the low-memory real-mode VBE thunk.
 *
 * The thunk owns the BIOS call and the protected/real-mode transitions.
 * This file owns the register block layout, output validation, and the
 * invariant that interrupts are masked only for the duration of one call.
 */

#define pr_fmt(fmt) "[VBE] " fmt
#include "kernel/printk.h"
#include "vbe.h"
#include "smp.h"
#include <jexos/errno.h>
#include <string.h>

typedef struct vbe_thunk_ctx {
    uint32_t call_eax;
    uint32_t call_ebx;
    uint32_t call_ecx;
    uint32_t call_edx;
    uint32_t call_esi;
    uint32_t call_edi;
    uint32_t saved_ebx;
    uint32_t saved_esi;
    uint32_t saved_edi;
    uint32_t saved_ebp;
    uint32_t saved_ds;
    uint32_t saved_es;
    uint32_t saved_fs;
    uint32_t saved_gs;
    uint32_t saved_ss;
    uint32_t saved_cs;
    uint32_t entry_esp;
    uint32_t return_eip;
    uint32_t saved_cr0;
    uint32_t saved_cr3;
    uint32_t saved_cr4;
    uint32_t saved_gdtr[2];
    uint32_t saved_idtr[2];
} vbe_thunk_ctx_t;

extern unsigned char vbe_thunk_start[];
extern unsigned char vbe_thunk_end[];
extern void vbe_thunk_call(void);

#define VBE_SUCCESS_AX 0x004Fu

/**
 * Issue one BIOS call through the low-memory thunk.
 *
 * Interrupts stay masked across the mode switch and APs are parked, so no
 * timer, task switch or IPI can land while segments or CR0 are transiently
 * real mode.  The caller's IF state is restored on every exit path.
 */
static int vbe_bios_call(uint32_t eax, uint32_t ebx, uint32_t ecx,
                         uint16_t* out_ax)
{
    size_t thunk_size = (size_t)(vbe_thunk_end - vbe_thunk_start);
    volatile uint8_t* thunk = (volatile uint8_t*)VBE_THUNK_PHYS;
    volatile vbe_thunk_ctx_t* low_ctx =
        (volatile vbe_thunk_ctx_t*)(VBE_THUNK_PHYS + VBE_CTX_OFF);
    vbe_thunk_ctx_t ctx;
    uint32_t flags;
    uint16_t status;
    int ret;

    if (thunk_size > VBE_THUNK_PAGE_SIZE) {
        pr_err("thunk is %u bytes, exceeds one page\n",
               (unsigned int)thunk_size);
        return -EINVAL;
    }
    if (sizeof(vbe_mode_info_t) > 0x100u) {
        pr_err("mode-info block is %u bytes, expected 256\n",
               (unsigned int)sizeof(vbe_mode_info_t));
        return -EINVAL;
    }

    __asm__ volatile("pushfl; popl %0" : "=r"(flags));
    __asm__ volatile("cli" ::: "memory");

    ret = smp_quiesce();
    if (ret) {
        if (flags & (1u << 9))
            __asm__ volatile("sti" ::: "memory");
        return ret;
    }

    memcpy((void*)thunk, vbe_thunk_start, thunk_size);
    memset(&ctx, 0, sizeof(ctx));
    ctx.call_eax = eax;
    ctx.call_ebx = ebx;
    ctx.call_ecx = ecx;
    memcpy((void*)low_ctx, &ctx, sizeof(ctx));

    __asm__ volatile("" ::: "memory");
    vbe_thunk_call();
    __asm__ volatile("" ::: "memory");

    memcpy(&ctx, (const void*)low_ctx, sizeof(ctx));
    status = (uint16_t)ctx.call_eax;

    smp_resume();

    if (flags & (1u << 9))
        __asm__ volatile("sti" ::: "memory");

    if (status != VBE_SUCCESS_AX) {
        pr_err("AX=0x%08x failed, status=0x%04x\n", eax, status);
        return -EIO;
    }
    if (out_ax)
        *out_ax = status;
    return 0;
}

int vbe_get_mode_info(uint16_t mode, vbe_mode_info_t* out)
{
    uint16_t status;
    int ret;

    if (!out)
        return -EINVAL;

    ret = vbe_bios_call(0x4F01u, 0, mode, &status);
    if (ret)
        return ret;

    memcpy(out, (const void*)(VBE_THUNK_PHYS + VBE_MODE_INFO_OFF),
           sizeof(*out));
    pr_debug("mode 0x%04x info: %ux%u pitch=%u lfb=0x%08x\n",
             mode, out->x_resolution, out->y_resolution,
             out->bytes_per_scan_line, out->phys_base_addr);
    return 0;
}

int vbe_set_mode(uint16_t mode)
{
    uint16_t status;
    int ret = vbe_bios_call(0x4F02u, mode, 0, &status);

    if (!ret)
        pr_serial("set mode 0x%04x ok\n", mode);
    return ret;
}
