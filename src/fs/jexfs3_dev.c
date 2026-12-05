/**
 * @file jexfs3_dev.c
 * @brief RAM-module and IDE-disk backing stores for the JexFS v3 driver.
 *
 * Purpose: the v3 driver is deliberately media-agnostic: it takes 4 KB
 * block callbacks.  Booting a v3 rootfs needs two concrete devices -- the
 * GRUB module in RAM, which can be written in place, and the primary IDE
 * master, whose sectors are half a v3 block each.
 *
 * Design: exactly one backing store is active at a time, matching the
 * driver's single global mount.  The module path is usable from an initcall
 * because it only touches RAM; the disk path sleeps on the IDE mutex and is
 * therefore deferred to process context.
 *
 * Thread-safety: jexfs3_dev_mount_disk() and jexfs3_dev_mount_probe() call
 * into the IDE driver and must run with interrupts on.  The read/write
 * callbacks are invoked under the driver's own fs3_lock.
 */

#define pr_fmt(fmt) "[JEXFS3] " fmt
#include "jexfs3_dev.h"
#include "jexfs3_fs.h"
#include "jexfs3.h"
#include "kheap.h"
#include "ide.h"
#include "kernel/printk.h"
#include "string.h"
#include <jexos/errno.h>

#define SECTORS_PER_BLOCK (JEXFS3_BLOCK_SIZE / 512u)

enum dev_kind {
    DEV_NONE = 0,
    DEV_MODULE,
    DEV_DISK
};

static struct {
    enum dev_kind kind;
    uint8_t *base;        /* module image */
    uint32_t blocks;      /* module image length in v3 blocks */
    uint32_t lba;         /* first sector of the disk image */
    uint32_t sectors;     /* drive capacity */
    uint64_t bytes;       /* mounted image size */
} backing;

static int module_read_block(void *ctx, uint32_t block, void *buf)
{
    (void)ctx;
    if (block >= backing.blocks)
        return -1;
    memcpy(buf, backing.base + (size_t)block * JEXFS3_BLOCK_SIZE,
           JEXFS3_BLOCK_SIZE);
    return 0;
}

static int module_write_block(void *ctx, uint32_t block, const void *buf)
{
    (void)ctx;
    if (block >= backing.blocks)
        return -1;
    memcpy(backing.base + (size_t)block * JEXFS3_BLOCK_SIZE, buf,
           JEXFS3_BLOCK_SIZE);
    return 0;
}

/* One v3 block spans eight 512-byte sectors, so each call is eight PIO
 * transfers.  Failing on the first bad sector keeps a torn block from
 * looking like a successful write. */
static int disk_read_block(void *ctx, uint32_t block, void *buf)
{
    uint8_t *out = (uint8_t *)buf;

    (void)ctx;
    for (uint32_t i = 0; i < SECTORS_PER_BLOCK; i++) {
        if (ide_read_sector(backing.lba + block * SECTORS_PER_BLOCK + i,
                            out + i * 512u) < 0)
            return -1;
    }
    return 0;
}

static int disk_write_block(void *ctx, uint32_t block, const void *buf)
{
    const uint8_t *in = (const uint8_t *)buf;

    (void)ctx;
    for (uint32_t i = 0; i < SECTORS_PER_BLOCK; i++) {
        if (ide_write_sector(backing.lba + block * SECTORS_PER_BLOCK + i,
                             in + i * 512u) < 0)
            return -1;
    }
    return 0;
}

static int no_flush(void *ctx)
{
    (void)ctx;
    return 0;
}

/* Read one candidate superblock without disturbing the mounted state.
 *
 * read_block() fills a whole 4 KB block, so the device read lands in a
 * block-sized buffer and only the superblock header is copied out.  Handing
 * a struct-sized stack object to the callback would overrun it by nearly
 * 4 KB. */
static int read_superblock(const struct jexfs3_device *dev,
                           struct jexfs3_superblock *out)
{
    uint8_t *block;
    int rc;

    block = (uint8_t *)kmalloc(JEXFS3_BLOCK_SIZE);
    if (!block)
        return -ENOMEM;

    rc = dev->read_block(dev->ctx, 0, block);
    if (rc == 0) {
        memcpy(out, block, sizeof(*out));
        if (out->magic != JEXFS3_MAGIC || out->version != JEXFS3_VERSION ||
            out->block_size != JEXFS3_BLOCK_SIZE || out->total_blocks == 0)
            rc = -EINVAL;
    }

    kfree(block);
    return rc;
}

int jexfs3_dev_probe(const void *base, uint32_t bytes)
{
    struct jexfs3_superblock sb;

    if (!base || bytes < JEXFS3_BLOCK_SIZE)
        return 0;
    memcpy(&sb, base, sizeof(sb));
    if (sb.magic != JEXFS3_MAGIC || sb.version != JEXFS3_VERSION ||
        sb.block_size != JEXFS3_BLOCK_SIZE || sb.total_blocks == 0)
        return 0;
    return (uint64_t)sb.total_blocks * JEXFS3_BLOCK_SIZE <= bytes;
}

void jexfs3_dev_unmount(void)
{
    memset(&backing, 0, sizeof(backing));
}

int jexfs3_dev_mount_module(void *base, uint32_t bytes)
{
    struct jexfs3_device dev;
    struct jexfs3_superblock sb;
    uint32_t blocks;
    int rc;

    if (!base || bytes < JEXFS3_BLOCK_SIZE)
        return -EINVAL;
    blocks = bytes / JEXFS3_BLOCK_SIZE;
    backing.kind = DEV_MODULE;
    backing.base = (uint8_t *)base;
    backing.blocks = blocks;
    backing.bytes = (uint64_t)blocks * JEXFS3_BLOCK_SIZE;

    dev.read_block = module_read_block;
    dev.write_block = module_write_block;
    dev.flush = no_flush;
    dev.ctx = NULL;
    dev.media_bytes = backing.bytes;

    rc = read_superblock(&dev, &sb);
    if (rc == 0 && (uint64_t)sb.total_blocks > blocks)
        rc = -EINVAL;
    if (rc == 0)
        rc = jexfs3_mount(&dev);
    if (rc != 0)
        jexfs3_dev_unmount();
    return rc;
}

int jexfs3_dev_mount_disk(uint32_t lba, uint32_t total_sectors)
{
    struct jexfs3_device dev;
    struct jexfs3_superblock sb;
    uint64_t needed;
    int rc;

    if (total_sectors == 0)
        return -ENODEV;

    backing.kind = DEV_DISK;
    backing.lba = lba;
    backing.sectors = total_sectors;
    backing.bytes = 0;

    dev.read_block = disk_read_block;
    dev.write_block = disk_write_block;
    dev.flush = no_flush;
    dev.ctx = NULL;
    dev.media_bytes = 0;      /* filled in after the probe */

    rc = read_superblock(&dev, &sb);
    if (rc != 0) {
        jexfs3_dev_unmount();
        return rc;
    }
    needed = (uint64_t)lba + (uint64_t)sb.total_blocks * SECTORS_PER_BLOCK;
    if (needed > total_sectors) {
        jexfs3_dev_unmount();
        return -EINVAL;
    }

    /* total_bytes describes the image, and the driver compares it against
     * media_bytes exactly, so report the image rather than the drive. */
    backing.bytes = (uint64_t)sb.total_blocks * JEXFS3_BLOCK_SIZE;
    dev.media_bytes = backing.bytes;
    rc = jexfs3_mount(&dev);
    if (rc != 0) {
        jexfs3_dev_unmount();
        return rc;
    }

    pr_info("Mounted from disk @ LBA %u: %u blocks\n", lba, sb.total_blocks);
    return 0;
}

int jexfs3_dev_mount_probe(uint32_t module_bytes, uint32_t total_sectors)
{
    uint32_t sectors_per_image;

    if (total_sectors == 0)
        return -ENODEV;

    /* Raw image at the start of the drive (`make run` with -hda). */
    if (jexfs3_dev_mount_disk(0, total_sectors) == 0)
        return 0;

    /* A delivery image appends the rootfs after the ISO. */
    if (module_bytes) {
        sectors_per_image = module_bytes / 512u;
        if (total_sectors > sectors_per_image &&
            jexfs3_dev_mount_disk(total_sectors - sectors_per_image,
                                  total_sectors) == 0)
            return 0;
    }
    return -ENODEV;
}

uint64_t jexfs3_dev_root_bytes(void)
{
    if (backing.kind == DEV_NONE)
        return 0;
    return backing.bytes;
}

int jexfs3_dev_root_source(void)
{
    if (backing.kind == DEV_MODULE)
        return JEXFS3_ROOT_MODULE;
    if (backing.kind == DEV_DISK)
        return JEXFS3_ROOT_DISK;
    return JEXFS3_ROOT_NONE;
}
