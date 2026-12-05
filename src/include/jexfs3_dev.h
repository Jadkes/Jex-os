/**
 * @file jexfs3_dev.h
 * @brief Real backing stores for a JexFS v3 mount.
 *
 * Purpose: jexfs3_mount() speaks block callbacks, not bytes.  This adapter
 * turns either a GRUB-loaded RAM image or the IDE primary master into the
 * 4 KB block device the driver expects, and remembers where the live rootfs
 * came from for the boot banner.
 *
 * Design: one mount at a time, because the driver itself has one global
 * mount.  The caller picks the backend before mounting; the callbacks stay
 * valid for the life of the mount.
 *
 * Thread-safety: mounting sleeps on the IDE mutex and must run in process
 * context.  The module probe only reads RAM and is safe earlier.
 */

#ifndef JEXFS3_DEV_H
#define JEXFS3_DEV_H

#include <stdint.h>

/* Root backing store, reported by the boot banner. */
#define JEXFS3_ROOT_NONE   0
#define JEXFS3_ROOT_DISK   1
#define JEXFS3_ROOT_MODULE 2

/**
 * jexfs3_dev_probe - test whether a RAM buffer starts with a v3 superblock.
 * @param base  First byte of the candidate image.
 * @param bytes Image size in bytes.
 * @return 1 when the header looks like JexFS v3, 0 otherwise.
 */
int jexfs3_dev_probe(const void *base, uint32_t bytes);

/**
 * jexfs3_dev_mount_module - mount a v3 image held in RAM.
 * @param base  First byte of the image (must stay valid while mounted).
 * @param bytes Image size in bytes.
 * @return 0 on success, negative errno on failure.
 */
int jexfs3_dev_mount_module(void *base, uint32_t bytes);

/**
 * jexfs3_dev_mount_disk - mount a v3 image at a sector on the primary master.
 * @param lba           First sector of v3 block 0.
 * @param total_sectors Drive capacity from IDENTIFY.
 * @return 0 on success, negative errno on failure.
 */
int jexfs3_dev_mount_disk(uint32_t lba, uint32_t total_sectors);

/**
 * jexfs3_dev_mount_probe - mount the first v3 image found on the disk.
 *
 * Tries a raw image at LBA 0 and then the copy a delivery image appends
 * after the ISO.  The IDE controller must already be initialised.
 *
 * @param module_bytes Size of the loaded module, or 0 when there is none.
 * @param total_sectors Drive capacity from IDENTIFY.
 * @return 0 on success, negative errno when no usable image was found.
 */
int jexfs3_dev_mount_probe(uint32_t module_bytes, uint32_t total_sectors);

/** jexfs3_dev_unmount - forget the active backing store. */
void jexfs3_dev_unmount(void);

/** jexfs3_dev_root_bytes - mounted image size in bytes, or 0. */
uint64_t jexfs3_dev_root_bytes(void);

/** jexfs3_dev_root_source - JEXFS3_ROOT_DISK, _MODULE or _NONE. */
int jexfs3_dev_root_source(void);

#endif /* JEXFS3_DEV_H */
