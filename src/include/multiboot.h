/**
 * @file multiboot.h
 * @brief Multiboot 1 Specification structures.
 *
 * Defines the data passed from the bootloader (like GRUB) to the kernel.
 */

#ifndef MULTIBOOT_H
#define MULTIBOOT_H

#include <stdint.h>

/**
 * @struct multiboot_info
 * @brief The main Multiboot information structure.
 */
typedef struct multiboot_info {
	uint32_t flags;
	uint32_t mem_lower;
	uint32_t mem_upper;
	uint32_t boot_device;
	uint32_t cmdline;
	uint32_t mods_count;
	uint32_t mods_addr;
	uint32_t syms[4];
	uint32_t mmap_length;
	uint32_t mmap_addr;
	uint32_t drives_length;
	uint32_t drives_addr;
	uint32_t config_table;
	uint32_t boot_loader_name;
	uint32_t apm_table;
	uint32_t vbe_control_info;
	uint32_t vbe_mode_info;
	uint16_t vbe_mode;
	uint16_t vbe_interface_seg;
	uint16_t vbe_interface_off;
	uint16_t vbe_interface_len;
} __attribute__((packed)) multiboot_info_t;

/**
 * @struct multiboot_memory_map
 * @brief A single entry in the Multiboot memory map.
 */
typedef struct multiboot_memory_map {
	uint32_t size;
	uint64_t addr;
	uint64_t len;
	uint32_t type; /**< 1 = Available, others = Reserved. */
} __attribute__((packed)) multiboot_memory_map_t;

/**
 * @struct multiboot_module
 * @brief A single module loaded by the bootloader (e.g. a RAM disk).
 *
 * GRUB loads any `module` lines from its config into physical memory
 * page-aligned and reports them here (physical addresses).
 */
typedef struct multiboot_module {
	uint32_t start;
	uint32_t end;
	uint32_t cmdline;
	uint32_t reserved;
} __attribute__((packed)) multiboot_module_t;

/* multiboot_info.flags bits used by the kernel */
#define MULTIBOOT_INFO_VBE_INFO 0x00000800

/* VBE memory models */
#define VBE_MEMORY_MODEL_TEXT   0
#define VBE_MEMORY_MODEL_DIRECT 6

/**
 * @struct vbe_mode_info
 * @brief VBE mode information block (VESA BIOS Extension 3.0 layout).
 *
 * vbe_mode_info in multiboot_info is a physical pointer to this block.
 * The field order and offsets are fixed by the VBE specification, so
 * do not reorder or add padding: later fields (phys_base_addr at offset
 * 40) are read directly by the graphics driver.
 */
typedef struct vbe_mode_info {
	uint16_t mode_attributes;
	uint8_t  win_a_attributes;
	uint8_t  win_b_attributes;
	uint16_t win_granularity;
	uint16_t win_size;
	uint16_t win_a_segment;
	uint16_t win_b_segment;
	uint32_t win_func_ptr;
	uint16_t bytes_per_scan_line;
	uint16_t x_resolution;
	uint16_t y_resolution;
	uint8_t  x_char_size;
	uint8_t  y_char_size;
	uint8_t  number_of_planes;
	uint8_t  bits_per_pixel;
	uint8_t  number_of_banks;
	uint8_t  memory_model;
	uint8_t  bank_size;
	uint8_t  number_of_image_pages;
	uint8_t  reserved;
	uint8_t  red_mask_size;
	uint8_t  red_field_position;
	uint8_t  green_mask_size;
	uint8_t  green_field_position;
	uint8_t  blue_mask_size;
	uint8_t  blue_field_position;
	uint8_t  rsvd_mask_size;
	uint8_t  rsvd_field_position;
	uint8_t  direct_color_mode_info;
	uint32_t phys_base_addr;
	uint32_t reserved2;
	uint16_t reserved3;
	uint16_t lin_bytes_per_scan_line;
	uint8_t  bnk_number_of_image_pages;
	uint8_t  lin_number_of_image_pages;
	uint8_t  lin_red_mask_size;
	uint8_t  lin_red_field_position;
	uint8_t  lin_green_mask_size;
	uint8_t  lin_green_field_position;
	uint8_t  lin_blue_mask_size;
	uint8_t  lin_blue_field_position;
	uint8_t  lin_rsvd_mask_size;
	uint8_t  lin_rsvd_field_position;
	uint32_t max_pixel_clock;
	uint8_t  reserved4[190];
} __attribute__((packed)) vbe_mode_info_t;

#endif // MULTIBOOT_H
