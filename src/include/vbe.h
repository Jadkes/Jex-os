/**
 * @file vbe.h
 * @brief Runtime VBE BIOS call wrapper.
 *
 * The kernel cannot issue int 10h directly once protected mode and paging
 * are active.  These helpers use a low-memory thunk copied from the kernel
 * image; callers only see typed mode-info reads and mode sets.
 */

#ifndef VBE_H
#define VBE_H

#include <stdint.h>
#include "multiboot.h"

/* Fixed low-memory layout, mirrored in src/arch/i386/vbe_thunk.s. */
#define VBE_THUNK_PHYS       0x9000u
#define VBE_CTX_OFF          0x0400u
#define VBE_MODE_INFO_OFF    0x0500u
#define VBE_THUNK_PAGE_SIZE  0x1000u

/* VBE modes used by the graphics spike.  4F01h takes the mode number without
 * bit 14; 4F02h needs that flag set to select the linear framebuffer. */
#define VBE_MODE_TEXT        0x0003u
#define VBE_MODE_LFB_32_QUERY 0x0142u  /* 640x480x32 */
#define VBE_MODE_LFB_32       (VBE_MODE_LFB_32_QUERY | 0x4000u)

/**
 * vbe_get_mode_info - read a VBE mode block with int 10h/4F01h.
 * @mode: VBE mode number, including the linear flag bit when applicable.
 * @out: destination for the 256-byte VBE mode-info block.
 * Return: 0 on success, negative errno on failure.
 */
int vbe_get_mode_info(uint16_t mode, vbe_mode_info_t* out);

/**
 * vbe_set_mode - switch video modes with int 10h/4F02h.
 * @mode: VBE mode number.
 * Return: 0 on success, negative errno on failure.
 */
int vbe_set_mode(uint16_t mode);

#endif /* VBE_H */
