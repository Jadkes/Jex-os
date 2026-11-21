/**
 * @file ide.c
 * @brief IDE (PATA) disk driver using PIO mode.
 *
 * This driver provides simple sector-level access to the primary master hard disk
 * without using DMA or interrupts (Polling/PIO mode).
 */

#define pr_fmt(fmt) "[IDE] " fmt
#include "kernel/printk.h"
#include "kernel/mutex.h"
#include "spinlock.h"
#include "kernel/util.h"
#include "ide.h"
#include "ports.h"
#include "serial.h"
#include "string.h"
#include <jexos/errno.h>

/* ── Locking ───────────────────────────────────────────
 * Two layers:
 *   ide_mutex   -- one PIO transfer at a time on the drive.  Losers
 *                  SLEEP here instead of freezing both CPUs' timers,
 *                  which is what holding cli across a ~1s timeout loop
 *                  used to do.
 *   cache_lock  -- short spinlock over cache state only; never held
 *                  while talking to hardware.
 * A line being filled is marked `filling` so a concurrent lookup of the
 * same LBA misses instead of reading garbage, and claims cannot race
 * onto the same victim line. */
#define IDE_CACHE_SECTORS 64

typedef struct {
    uint32_t lba;
    uint32_t stamp;      /* higher = more recently used; 0 = free line */
    volatile uint8_t filling;
    uint8_t  data[512];
} ide_cache_line_t;

static ide_cache_line_t sector_cache[IDE_CACHE_SECTORS];
static uint32_t cache_clock;
static spinlock_t cache_lock = SPINLOCK_INIT;
static mutex_t ide_mutex;

/**
 * @brief Find the cached copy of a sector, refreshing its LRU stamp.
 *
 * @param lba Sector to look up
 * @return Cache line holding valid data for lba, or NULL on miss or if
 *         another task is mid-fill for this sector
 */
static ide_cache_line_t* cache_find(uint32_t lba) {
    for (int i = 0; i < IDE_CACHE_SECTORS; i++) {
        ide_cache_line_t* line = &sector_cache[i];
        if (line->filling)
            continue;
        if (line->stamp && line->lba == lba) {
            line->stamp = ++cache_clock;
            return line;
        }
    }
    return NULL;
}

/**
 * @brief Reserve a cache line for a fill in progress.
 *
 * The caller must hold cache_lock.  The reservation is visible to other
 * tasks via ->filling until the fill completes (or is abandoned).
 *
 * @param lba Sector that will be stored in the claimed line
 * @return Claimed line, marked filling but NOT yet valid
 */
static ide_cache_line_t* cache_claim(uint32_t lba) {
    /* Free lines first, then the oldest stamp */
    ide_cache_line_t* victim = NULL;
    for (int i = 0; i < IDE_CACHE_SECTORS && !victim; i++)
        if (!sector_cache[i].stamp && !sector_cache[i].filling)
            victim = &sector_cache[i];

    if (!victim) {
        victim = &sector_cache[0];
        for (int i = 1; i < IDE_CACHE_SECTORS; i++) {
            ide_cache_line_t* cand = &sector_cache[i];
            if (!cand->filling && cand->stamp < victim->stamp)
                victim = cand;
        }
    }

    victim->lba = lba;
    victim->filling = 1;
    victim->stamp = 0;   /* not valid until the fill lands */
    return victim;
}

/*
 * No drive on the channel: a bare PIIX channel reads 0x00 (QEMU's
 * emulation) or 0xFF (floating hardware) at the status port.  Neither
 * can be a ready ATA device -- DRDY is set whenever BSY is clear -- so
 * both mean "no drive".  Polling them burns the full multi-second
 * timeout, which is what a CD-only boot with no disk used to pay.
 */
#define IDE_STATUS_FLOATING 0xFF

static int ide_bus_dead(uint8_t status) {
    return status == 0x00 || status == IDE_STATUS_FLOATING;
}

/* Set by ide_init: 0 when the primary master answered no probe.  Reads
 * and writes then fail fast instead of timing out on every sector. */
static int ide_present;

/**
 * @brief Polling loop to wait for the BSY bit to clear.
 *
 * Returns 0 on success, -ENODEV if no drive is attached and -EIO on
 * timeout (~1 second).
 */
static int ide_wait_busy() {
    int timeout = 10000000; /* ~1 second at typical port I/O speed */
    uint8_t status;

    for (;;) {
        status = inb(IDE_STATUS);
        if (ide_bus_dead(status))
            return -ENODEV;
        if (!(status & IDE_STATUS_BSY))
            return 0;
        if (--timeout <= 0) {
            pr_debug("ide_wait_busy: timeout\n");
            return -EIO;
        }
    }
}

/**
 * @brief Polling loop to wait for the DRQ (Data Request) bit to set.
 *
 * Returns 0 on success, -ENODEV if no drive is attached and -EIO on
 * timeout (~1 second).
 */
static int ide_wait_drq() {
    int timeout = 10000000;
    uint8_t status;

    for (;;) {
        status = inb(IDE_STATUS);
        if (ide_bus_dead(status))
            return -ENODEV;
        if (status & IDE_STATUS_DRQ)
            return 0;
        if (--timeout <= 0) {
            pr_debug("ide_wait_drq: timeout\n");
            return -EIO;
        }
    }
}

/**
 * @brief Initialize the primary master IDE drive.
 *
 * Probes once for a drive and caches the answer.  Selecting a drive
 * takes ~400ns to settle.  A channel with no drive reads 0x00 (QEMU) or
 * 0xFF (floating) and stays there, while a real drive asserts DRDY (or
 * BSY while spinning up); poll briefly so the empty channel still bails
 * in milliseconds instead of burning the multi-second transfer timeout.
 */
void ide_init() {
    int timeout = 100000;   /* ~14 ms: enough for a ready drive to answer */

    pr_info("Initializing Primary Master...\n");
    mutex_init(&ide_mutex, "ide");
    /* Select master drive on the primary bus */
    outb(IDE_DRIVE_SEL, 0xA0);
    for (int i = 0; i < 4; i++)
        inb(IDE_STATUS);   /* ~400ns drive selection delay */

    for (;;) {
        if (!ide_bus_dead(inb(IDE_STATUS))) {
            ide_present = 1;
            return;
        }
        if (--timeout <= 0) {
            ide_present = 0;
            return;
        }
    }
}

/**
 * @brief Issue a PIO read of one sector straight from the drive.
 *
 * @param lba 28-bit Logical Block Address.
 * @param buffer Destination buffer (at least 512 bytes).
 * @return 0 on success, -EIO on error or timeout.
 */
static int ide_read_sector_raw(uint32_t lba, uint8_t* buffer) {
    int ret;

    if (!ide_present)
        return -ENODEV;
    if ((ret = ide_wait_busy()) < 0)
        return ret;

    outb(IDE_DRIVE_SEL, 0xE0 | ((lba >> 24) & 0x0F));
    outb(IDE_SECTOR_CNT, 1);
    outb(IDE_LBA_LO, (uint8_t)lba);
    outb(IDE_LBA_MID, (uint8_t)(lba >> 8));
    outb(IDE_LBA_HI, (uint8_t)(lba >> 16));
    outb(IDE_COMMAND, IDE_CMD_READ);

    if ((ret = ide_wait_busy()) < 0)
        return ret;
    if (inb(IDE_STATUS) & (IDE_STATUS_ERR | IDE_STATUS_DF)) {
        pr_err("Read error!\n");
        return -EIO;
    }
    if ((ret = ide_wait_drq()) < 0)
        return ret;

    /* Read 256 words (512 bytes) from the data port */
    insw(IDE_DATA, buffer, 256);
    return 0;
}

/**
 * @brief Issue a PIO write of one sector straight to the drive.
 *
 * @param lba 28-bit Logical Block Address.
 * @param buffer Source buffer (at least 512 bytes).
 * @return 0 on success, -EIO on error or timeout.
 */
static int ide_write_sector_raw(uint32_t lba, const uint8_t* buffer) {
    int ret;

    if (!ide_present)
        return -ENODEV;
    if ((ret = ide_wait_busy()) < 0)
        return ret;

    outb(IDE_DRIVE_SEL, 0xE0 | ((lba >> 24) & 0x0F));
    outb(IDE_SECTOR_CNT, 1);
    outb(IDE_LBA_LO, (uint8_t)lba);
    outb(IDE_LBA_MID, (uint8_t)(lba >> 8));
    outb(IDE_LBA_HI, (uint8_t)(lba >> 16));
    outb(IDE_COMMAND, IDE_CMD_WRITE);

    if ((ret = ide_wait_busy()) < 0)
        return ret;
    if (inb(IDE_STATUS) & (IDE_STATUS_ERR | IDE_STATUS_DF)) {
        pr_err("Write error!\n");
        return -EIO;
    }
    if ((ret = ide_wait_drq()) < 0)
        return ret;

    /* Send 256 words (512 bytes) to the data port */
    outsw(IDE_DATA, buffer, 256);

    /* Send CACHE FLUSH command to ensure data is written to media */
    outb(IDE_COMMAND, 0xE7);
    if ((ret = ide_wait_busy()) < 0)
        return ret;

    return 0;
}

/**
 * @brief Identify the primary master drive (ATA IDENTIFY DEVICE).
 *
 * @param sector_count Set to the total LBA28 sector count on success.
 * @return 0 on success, -ENODEV if no drive answered, -EIO on error.
 */
int ide_identify(uint32_t* sector_count) {
    uint16_t id[256];
    int ret;

    if (!ide_present)
        return -ENODEV;

    /* Select master */
    outb(IDE_DRIVE_SEL, 0xA0);

    for (int i = 0; i < 4; i++)
        inb(IDE_STATUS);   /* ~400ns drive selection delay */
    if (ide_bus_dead(inb(IDE_STATUS)))
        return -ENODEV;

    if ((ret = ide_wait_busy()) < 0)
        return ret;

    /* IDENTIFY DEVICE with a zeroed block register set */
    outb(IDE_SECTOR_CNT, 0);
    outb(IDE_LBA_LO, 0);
    outb(IDE_LBA_MID, 0);
    outb(IDE_LBA_HI, 0);
    outb(IDE_COMMAND, IDE_CMD_IDENTIFY);

    if ((ret = ide_wait_busy()) < 0)
        return ret;
    if (inb(IDE_STATUS) & (IDE_STATUS_ERR | IDE_STATUS_DF))
        return -EIO;

    if ((ret = ide_wait_drq()) < 0)
        return ret;
    insw(IDE_DATA, id, 256);

    /* Words 60-61: total user-addressable sectors (LBA28) */
    *sector_count = ((uint32_t)id[61] << 16) | id[60];
    return 0;
}

/**
 * @brief Read a 512-byte sector using LBA addressing (cache-backed).
 *
 * @param lba Logical Block Address.
 * @param buffer Destination buffer (must be at least 512 bytes).
 * @return 0 on success, -1 on failure.
 */
int ide_read_sector(uint32_t lba, uint8_t* buffer) {
    uint32_t flags;
    spin_lock_irqsave(&cache_lock, &flags);
    ide_cache_line_t* line = cache_find(lba);
    int hit = (line != NULL);
    if (hit)
        memcpy(buffer, line->data, 512);
    else
        line = cache_claim(lba);   /* reserved: others will miss */
    spin_unlock_irqrestore(&cache_lock, flags);

    if (hit)
        return 0;

    /* Sleeps while another task's transfer runs; IRQs stay live so
     * timers and keyboards keep working during the wait. */
    mutex_lock(&ide_mutex);
    int rc = ide_read_sector_raw(lba, line->data);
    mutex_unlock(&ide_mutex);

    spin_lock_irqsave(&cache_lock, &flags);
    line->filling = 0;
    line->stamp = rc ? 0 : ++cache_clock;   /* poisoned lines stay free */
    spin_unlock_irqrestore(&cache_lock, flags);

    if (rc)
        return -1;
    memcpy(buffer, line->data, 512);
    return 0;
}

/**
 * @brief Write a 512-byte sector using LBA addressing (write-through).
 *
 * @param lba Logical Block Address.
 * @param buffer Source data buffer (must be 512 bytes).
 * @return 0 on success, -1 on failure.
 */
int ide_write_sector(uint32_t lba, const uint8_t* buffer) {
    mutex_lock(&ide_mutex);
    int rc = ide_write_sector_raw(lba, buffer);
    mutex_unlock(&ide_mutex);
    if (rc)
        return -1;

    uint32_t flags;
    spin_lock_irqsave(&cache_lock, &flags);
    ide_cache_line_t* line = cache_find(lba);
    if (!line) {
        line = cache_claim(lba);
        line->filling = 0;              /* filled inline below */
        line->stamp = ++cache_clock;
    }
    memcpy(line->data, buffer, 512);
    spin_unlock_irqrestore(&cache_lock, flags);
    return 0;
}
