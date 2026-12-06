/**
 * @file jexfs3.c
 * @brief JexFS v3 kernel driver -- reads, mount replay and file writes.
 *
 * The on-disk format is defined in jexfs3.h.  Block access goes through
 * a caller-supplied callback, so the same driver serves both a
 * file-backed test image and a real disk.  A single 4 KB block cache
 * keeps metadata parsing off the 8 KB kernel stack; a mutex makes that
 * cache safe for concurrent readers and serialises writes.
 *
 * Everything is validated on the way in: superblock and inode crc32c,
 * extent bounds and coverage, directory entry chains, and per-inode
 * data checksums.  The write path lives in jexfs3_write.c so host tools
 * exercise the same allocation and journal rules as the kernel.
 */

#define pr_fmt(fmt) "[JEXFS3] " fmt

#include "jexfs3_fs.h"
#include "jexfs3_journal.h"
#include "jexfs3_write.h"
#include "kheap.h"
#include "string.h"
#include "kernel/mutex.h"
#include "kernel/printk.h"
#include <jexos/errno.h>

#define JEXFS3_BLOCK_SHIFT 12u
#define JEXFS3_BLOCK_MASK  (JEXFS3_BLOCK_SIZE - 1u)

static struct jexfs3_superblock fs3_sb;
static struct jexfs3_device fs3_dev;
static int fs3_mounted;
static int fs3_sb_ready;
static int fs3_lock_ready;

/* The data cache is shared by every reader; fs3_lock serialises access. */
static uint8_t fs3_cache[JEXFS3_BLOCK_SIZE] __attribute__((aligned(16)));
static uint32_t fs3_cache_block;
static int fs3_cache_valid;

/* A depth-2 extent walk needs a root and one leaf at the same time, so it
 * cannot reuse the single data cache.  Two dedicated buffers cover every
 * depth the format supports. */
static uint8_t fs3_ext_cache[2][JEXFS3_BLOCK_SIZE] __attribute__((aligned(16)));
static uint32_t fs3_ext_cache_block[2];
static int fs3_ext_cache_valid[2];

static mutex_t fs3_lock;

/*
 * cache_fill - load one 4 KB block, reusing the cached copy when possible.
 *
 * Before the superblock is validated there is no block count to check,
 * so range enforcement starts at fs3_sb_ready.
 */
static int cache_fill(uint32_t block)
{
    if (fs3_cache_valid && fs3_cache_block == block)
        return 0;
    if (fs3_sb_ready && block >= fs3_sb.total_blocks)
        return -EINVAL;
    if (fs3_dev.read_block(fs3_dev.ctx, block, fs3_cache) != 0)
        return -EIO;
    fs3_cache_block = block;
    fs3_cache_valid = 1;
    return 0;
}

static void invalidate_ext_caches(void)
{
    fs3_ext_cache_valid[0] = 0;
    fs3_ext_cache_valid[1] = 0;
}

/*
 * ext_cache_fill - load an extent block into one of the two tree caches.
 *
 * Like cache_fill, range enforcement starts once the superblock is known.
 */
static int ext_cache_fill(uint32_t slot, uint32_t block)
{
    if (fs3_ext_cache_valid[slot] && fs3_ext_cache_block[slot] == block)
        return 0;
    if (fs3_sb_ready && block >= fs3_sb.total_blocks)
        return -EINVAL;
    if (fs3_dev.read_block(fs3_dev.ctx, block, fs3_ext_cache[slot]) != 0)
        return -EIO;
    fs3_ext_cache_block[slot] = block;
    fs3_ext_cache_valid[slot] = 1;
    return 0;
}

static uint64_t blocks_for_size(uint64_t size)
{
    return (size + JEXFS3_BLOCK_SIZE - 1u) >> JEXFS3_BLOCK_SHIFT;
}

static int extent_range_ok(const struct jexfs3_extent *ext)
{
    uint64_t end;

    if (ext->length == 0 || ext->flags != 0)
        return -EINVAL;
    if (ext->physical < fs3_sb.first_data_block)
        return -EINVAL;
    end = (uint64_t)ext->physical + ext->length;
    if (end > fs3_sb.total_blocks - 1u)
        return -EINVAL;
    return 0;
}

/*
 * extent_block_check - validate a loaded extent block at a given depth.
 *
 * The block sits in one of the tree caches; callers parse entries from it
 * without another fill, so the contents cannot change underneath them.
 */
static int extent_block_check(const struct jexfs3_extent_block *eb,
                              uint16_t expected_depth)
{
    uint32_t crc;

    if (eb->magic != JEXFS3_EXTENT_MAGIC || eb->depth != expected_depth ||
        eb->count == 0 || eb->count > JEXFS3_EXTENT_ENTRIES)
        return -EINVAL;
    crc = jexfs3_crc_zeroed(eb, JEXFS3_BLOCK_SIZE,
                            JEXFS3_EXTENT_CHECKSUM_OFF);
    if (crc != eb->checksum)
        return -EINVAL;
    return 0;
}

static int extent_block_load(uint32_t block, uint16_t expected_depth,
                             uint32_t slot,
                             const struct jexfs3_extent_block **out)
{
    int rc;

    if (slot >= 2)
        return -EINVAL;
    if (block < fs3_sb.first_data_block ||
        block >= fs3_sb.total_blocks - 1u)
        return -EINVAL;
    rc = ext_cache_fill(slot, block);
    if (rc != 0)
        return rc;
    if (extent_block_check((const struct jexfs3_extent_block *)
                           fs3_ext_cache[slot], expected_depth) != 0)
        return -EINVAL;
    *out = (const struct jexfs3_extent_block *)fs3_ext_cache[slot];
    return 0;
}

static int extents_check_nolock(const struct jexfs3_inode *inode,
                                uint32_t *data_blocks)
{
    uint64_t expected64;
    uint64_t extra = inode->dir_hash_root != 0 ? 1u : 0u;
    uint32_t expected;
    uint32_t logical = 0;
    uint32_t total = 0;
    uint32_t i;

    if (inode->size > (uint64_t)fs3_sb.total_blocks * JEXFS3_BLOCK_SIZE)
        return -EINVAL;
    expected64 = blocks_for_size(inode->size);

    if (expected64 > fs3_sb.total_blocks)
        return -EINVAL;
    expected = (uint32_t)expected64;

    if (inode->extent_depth > 2)
        return -EINVAL;

    if (inode->extent_depth == 2) {
        const struct jexfs3_extent_block *root;
        uint32_t leaves = 0;

        if (extent_block_load(inode->extent_root, 2, 0, &root) != 0)
            return -EINVAL;
        for (i = 0; i < root->count; i++) {
            const struct jexfs3_extent *inner = &root->entries[i];
            const struct jexfs3_extent_block *leaf;
            uint64_t leaf_end;
            uint32_t j;

            /* An interior entry names a child extent block, so the data
             * range checks do not apply to it.  Its logical coverage must
             * fit the u16 length field and match the leaf exactly. */
            if (inner->length == 0 || inner->flags != 0 ||
                inner->physical < fs3_sb.first_data_block ||
                inner->physical >= fs3_sb.total_blocks - 1u ||
                inner->logical != logical)
                return -EINVAL;
            leaf_end = (uint64_t)inner->logical + inner->length;
            if (extent_block_load(inner->physical, 1, 1, &leaf) != 0)
                return -EINVAL;
            for (j = 0; j < leaf->count; j++) {
                const struct jexfs3_extent *ext = &leaf->entries[j];

                if (extent_range_ok(ext) != 0 || ext->logical != logical)
                    return -EINVAL;
                logical += ext->length;
                total += ext->length;
            }
            if (logical != leaf_end)
                return -EINVAL;
            leaves++;
        }
        if (inode->blocks != (uint64_t)total + 1u + leaves + extra)
            return -EINVAL;
    } else if (inode->extent_depth == 1) {
        const struct jexfs3_extent_block *eb;

        if (extent_block_load(inode->extent_root, 1, 0, &eb) != 0)
            return -EINVAL;
        for (i = 0; i < eb->count; i++) {
            const struct jexfs3_extent *ext = &eb->entries[i];

            if (extent_range_ok(ext) != 0 || ext->logical != logical)
                return -EINVAL;
            logical += ext->length;
            total += ext->length;
        }
        if (inode->blocks != (uint64_t)total + 1u + extra)
            return -EINVAL;
    } else {
        if (inode->extent_count > JEXFS3_INLINE_EXTENTS)
            return -EINVAL;
        for (i = 0; i < inode->extent_count; i++) {
            const struct jexfs3_extent *ext = &inode->inline_extents[i];

            if (extent_range_ok(ext) != 0 || ext->logical != logical)
                return -EINVAL;
            logical += ext->length;
            total += ext->length;
        }
        if (inode->blocks != (uint64_t)total + extra)
            return -EINVAL;
    }

    if (total != expected)
        return -EINVAL;

    *data_blocks = total;
    return 0;
}

static int bmap_nolock(const struct jexfs3_inode *inode, uint32_t logical,
                       uint32_t *physical)
{
    uint32_t i;

    if (inode->extent_depth == 2) {
        const struct jexfs3_extent_block *root;
        const struct jexfs3_extent_block *leaf;
        const struct jexfs3_extent *inner = NULL;

        if (extent_block_load(inode->extent_root, 2, 0, &root) != 0)
            return -EIO;
        for (i = 0; i < root->count; i++) {
            const struct jexfs3_extent *e = &root->entries[i];

            if (logical >= e->logical &&
                (uint64_t)logical < (uint64_t)e->logical + e->length) {
                inner = e;
                break;
            }
        }
        if (!inner)
            return -EIO;
        if (extent_block_load(inner->physical, 1, 1, &leaf) != 0)
            return -EIO;
        for (i = 0; i < leaf->count; i++) {
            const struct jexfs3_extent *ext = &leaf->entries[i];

            if (logical >= ext->logical &&
                (uint64_t)logical < (uint64_t)ext->logical + ext->length) {
                *physical = ext->physical + (logical - ext->logical);
                return 0;
            }
        }
        return -EIO;
    }

    if (inode->extent_depth == 1) {
        const struct jexfs3_extent_block *eb;

        if (extent_block_load(inode->extent_root, 1, 0, &eb) != 0)
            return -EIO;
        for (i = 0; i < eb->count; i++) {
            const struct jexfs3_extent *ext = &eb->entries[i];

            if (logical >= ext->logical &&
                (uint64_t)logical < (uint64_t)ext->logical + ext->length) {
                *physical = ext->physical + (logical - ext->logical);
                return 0;
            }
        }
        return -EIO;
    }

    for (i = 0; i < inode->extent_count; i++) {
        const struct jexfs3_extent *ext = &inode->inline_extents[i];

        if (logical >= ext->logical &&
            (uint64_t)logical < (uint64_t)ext->logical + ext->length) {
            *physical = ext->physical + (logical - ext->logical);
            return 0;
        }
    }
    return -EIO;
}

static int inode_read_nolock(uint32_t index, struct jexfs3_inode *out)
{
    uint64_t byte_off;
    uint32_t block;
    uint32_t within;
    uint32_t crc;
    int rc;

    if (index >= fs3_sb.inode_count)
        return -EINVAL;

    byte_off = (uint64_t)index * JEXFS3_INODE_SIZE;
    block = fs3_sb.inode_table_start + (uint32_t)(byte_off >> JEXFS3_BLOCK_SHIFT);
    within = (uint32_t)(byte_off & JEXFS3_BLOCK_MASK);

    rc = cache_fill(block);
    if (rc != 0)
        return rc;
    memcpy(out, fs3_cache + within, JEXFS3_INODE_SIZE);

    crc = jexfs3_crc_zeroed(out, JEXFS3_INODE_SIZE,
                            JEXFS3_INODE_CHECKSUM_OFF);
    if (crc != out->checksum)
        return -EINVAL;
    return 0;
}

static int inode_used_nolock(uint32_t index)
{
    uint32_t byte = index / 8u;
    uint32_t block = fs3_sb.inode_bitmap_start + (byte >> JEXFS3_BLOCK_SHIFT);
    uint32_t within = byte & JEXFS3_BLOCK_MASK;
    int rc;

    if (index >= fs3_sb.inode_count)
        return -EINVAL;
    rc = cache_fill(block);
    if (rc != 0)
        return rc;
    return (fs3_cache[within] >> (index % 8u)) & 1u;
}

/*
 * read_nolock - copy file data out of the extent tree.
 *
 * Callers must hold fs3_lock.  The inode is passed in so a multi-block
 * read does not re-read and re-checksum it for every chunk.
 */
static int read_nolock(const struct jexfs3_inode *inode, void *buffer,
                       uint32_t size, uint64_t offset)
{
    uint8_t *out = (uint8_t *)buffer;
    uint64_t pos = offset;
    uint32_t left;
    int rc;

    if (offset >= inode->size)
        return 0;
    if ((uint64_t)size > inode->size - offset)
        size = (uint32_t)(inode->size - offset);

    left = size;
    while (left > 0) {
        uint32_t logical = (uint32_t)(pos >> JEXFS3_BLOCK_SHIFT);
        uint32_t within = (uint32_t)(pos & JEXFS3_BLOCK_MASK);
        uint32_t chunk = JEXFS3_BLOCK_SIZE - within;
        uint32_t physical;

        if (chunk > left)
            chunk = left;
        rc = bmap_nolock(inode, logical, &physical);
        if (rc != 0)
            return rc;
        rc = cache_fill(physical);
        if (rc != 0)
            return rc;

        memcpy(out, fs3_cache + within, chunk);
        out += chunk;
        pos += chunk;
        left -= chunk;
    }
    return (int)size;
}

static int readdir_nolock(uint32_t index, uint64_t *offset, char *name,
                          uint32_t name_cap, uint32_t *child_out,
                          uint8_t *type_out)
{
    struct jexfs3_inode inode;
    const struct jexfs3_dirent *de;
    uint64_t pos = *offset;
    uint64_t block_start;
    uint32_t data_blocks;
    uint32_t logical;
    uint32_t within;
    uint32_t limit;
    uint32_t physical;
    int rc;

    rc = inode_read_nolock(index, &inode);
    if (rc != 0)
        return rc;
    if ((inode.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR)
        return -ENOTDIR;
    rc = extents_check_nolock(&inode, &data_blocks);
    if (rc != 0)
        return rc;
    (void)data_blocks;
    if (name_cap < 2)
        return -EINVAL;

    while (pos < inode.size) {
        logical = (uint32_t)(pos >> JEXFS3_BLOCK_SHIFT);
        within = (uint32_t)(pos & JEXFS3_BLOCK_MASK);
        block_start = (uint64_t)logical << JEXFS3_BLOCK_SHIFT;

        rc = bmap_nolock(&inode, logical, &physical);
        if (rc != 0)
            return rc;
        rc = cache_fill(physical);
        if (rc != 0)
            return rc;

        limit = JEXFS3_BLOCK_SIZE;
        if (inode.size - block_start < JEXFS3_BLOCK_SIZE)
            limit = (uint32_t)(inode.size - block_start);
        if (within + JEXFS3_DIRENT_MIN > limit)
            return -EINVAL;

        de = (const struct jexfs3_dirent *)(fs3_cache + within);
        if (de->rec_len < JEXFS3_DIRENT_MIN ||
            within + de->rec_len > limit)
            return -EINVAL;
        if (de->inode == 0) {
            /* A tombstone: the chain still covers its bytes, but it
             * names nothing and readdir skips it. */
            if (de->name_len != 0 || de->file_type != 0)
                return -EINVAL;
            pos += de->rec_len;
            continue;
        }
        if (de->name_len == 0 ||
            de->name_len > de->rec_len - JEXFS3_DIRENT_MIN)
            return -EINVAL;
        if (de->name_len >= name_cap)
            return -ERANGE;
        if (de->inode >= fs3_sb.inode_count ||
            de->inode < JEXFS3_ROOT_INODE)
            return -EINVAL;

        memcpy(name, de->name, de->name_len);
        name[de->name_len] = '\0';
        *child_out = de->inode;
        *type_out = de->file_type;
        *offset = pos + de->rec_len;
        return 1;
    }
    return 0;
}

static int superblock_check(const struct jexfs3_superblock *sb)
{
    uint64_t inode_bitmap_blocks;
    uint64_t block_bitmap_blocks;
    uint64_t inode_table_blocks;
    uint64_t block_bitmap_start;
    uint64_t inode_table_start;
    uint64_t journal_start;
    uint64_t first_data_block;

    if (sb->magic != JEXFS3_MAGIC || sb->version != JEXFS3_VERSION)
        return -EINVAL;
    if (sb->block_size != JEXFS3_BLOCK_SIZE ||
        sb->inode_size != JEXFS3_INODE_SIZE)
        return -EINVAL;
    if (sb->total_blocks < 32)
        return -EINVAL;
    if (sb->total_bytes !=
        (uint64_t)sb->total_blocks * JEXFS3_BLOCK_SIZE)
        return -EINVAL;
    if (fs3_dev.media_bytes != 0 && sb->total_bytes != fs3_dev.media_bytes)
        return -EINVAL;
    if (sb->checksum_type != 1)
        return -EINVAL;
    if ((sb->feature_incompat & ~JEXFS3_FEATURE_INCOMPAT_KNOWN) != 0)
        return -EINVAL;
    if ((sb->feature_incompat & JEXFS3_FEATURE_INCOMPAT_EXTENTS) == 0 ||
        (sb->feature_incompat & JEXFS3_FEATURE_INCOMPAT_CRC32C) == 0)
        return -EINVAL;
    if (sb->journal_blocks == 0) {
        /* A journal bit with no region, or a region with no bit, means
         * the superblock and the layout disagree. */
        if (sb->journal_start != 0 ||
            (sb->feature_incompat & JEXFS3_FEATURE_INCOMPAT_JOURNAL))
            return -EINVAL;
    } else {
        if ((sb->feature_incompat & JEXFS3_FEATURE_INCOMPAT_JOURNAL) == 0)
            return -EINVAL;
        if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
            return -EINVAL;
    }

    /* Compute the layout in 64 bits: a field that does not fit a 32-bit
     * block number must be rejected, not truncated. */
    inode_bitmap_blocks = ((uint64_t)sb->inode_count + 32767u) / 32768u;
    block_bitmap_blocks = ((uint64_t)sb->total_blocks + 32767u) / 32768u;
    inode_table_blocks = ((uint64_t)sb->inode_count * JEXFS3_INODE_SIZE +
                          JEXFS3_BLOCK_SIZE - 1u) / JEXFS3_BLOCK_SIZE;
    if (inode_bitmap_blocks == 0) inode_bitmap_blocks = 1;
    if (block_bitmap_blocks == 0) block_bitmap_blocks = 1;
    if (inode_table_blocks == 0) inode_table_blocks = 1;

    block_bitmap_start = 1 + inode_bitmap_blocks;
    inode_table_start = block_bitmap_start + block_bitmap_blocks;
    journal_start = inode_table_start + inode_table_blocks;
    first_data_block = journal_start + sb->journal_blocks;
    if (inode_bitmap_blocks > UINT32_MAX ||
        block_bitmap_blocks > UINT32_MAX ||
        inode_table_blocks > UINT32_MAX ||
        block_bitmap_start > UINT32_MAX ||
        inode_table_start > UINT32_MAX ||
        journal_start > UINT32_MAX ||
        first_data_block > UINT32_MAX)
        return -EINVAL;

    if (sb->inode_bitmap_start != 1 ||
        sb->inode_bitmap_blocks != inode_bitmap_blocks ||
        sb->block_bitmap_start != block_bitmap_start ||
        sb->block_bitmap_blocks != block_bitmap_blocks ||
        sb->inode_table_start != inode_table_start ||
        sb->inode_table_blocks != inode_table_blocks ||
        sb->journal_start != (sb->journal_blocks ? journal_start : 0) ||
        sb->first_data_block != first_data_block)
        return -EINVAL;
    if (sb->backup_block != sb->total_blocks - 1)
        return -EINVAL;
    if (first_data_block >= sb->backup_block)
        return -EINVAL;
    if (journal_start >= sb->backup_block)
        return -EINVAL;
    if (sb->root_inode != JEXFS3_ROOT_INODE ||
        sb->root_inode >= sb->inode_count)
        return -EINVAL;
    return 0;
}

int jexfs3_mount(const struct jexfs3_device *dev)
{
    struct jexfs3_superblock backup;
    struct jexfs3_inode root;
    const char *stage = "device";
    uint32_t data_blocks;
    int rc;

    if (!dev || !dev->read_block)
        return -EINVAL;
    if (fs3_mounted)
        return -EBUSY;
    if (!fs3_lock_ready) {
        mutex_init(&fs3_lock, "jexfs3");
        fs3_lock_ready = 1;
    }

    fs3_dev = *dev;
    fs3_cache_valid = 0;
    invalidate_ext_caches();
    fs3_sb_ready = 0;

    rc = cache_fill(0);
    if (rc != 0)
        goto fail;
    memcpy(&fs3_sb, fs3_cache, sizeof(fs3_sb));

    stage = "superblock checksum";
    if (jexfs3_crc_zeroed(fs3_cache, JEXFS3_BLOCK_SIZE,
                          JEXFS3_SB_CHECKSUM_OFF) != fs3_sb.checksum) {
        rc = -EINVAL;
        goto fail;
    }

    stage = "superblock";
    rc = superblock_check(&fs3_sb);
    if (rc != 0)
        goto fail;
    fs3_sb_ready = 1;

    if (fs3_sb.journal_blocks != 0) {
        struct jexfs3_journal_io jio;
        struct jexfs3_journal_info jinfo;

        jio.read_block = fs3_dev.read_block;
        jio.write_block = fs3_dev.write_block;
        jio.flush = fs3_dev.flush;
        jio.ctx = fs3_dev.ctx;

        stage = "journal";
        rc = jexfs3_journal_check(&fs3_sb, &jio, &jinfo);
        if (rc != 0)
            goto fail;

        stage = "journal replay";
        rc = jexfs3_journal_replay(&fs3_sb, &jio, &jinfo);
        if (rc != 0)
            goto fail;
        if (jinfo.replayed)
            pr_info("journal: replayed %u metadata block(s)\n",
                    jinfo.txn_count);

        /* A transaction may have rewritten the superblock itself, so the
         * in-memory copy has to be reloaded before anything else uses it. */
        if (jinfo.replayed) {
            stage = "superblock after replay";
            fs3_cache_valid = 0;
            invalidate_ext_caches();
            rc = cache_fill(0);
            if (rc != 0)
                goto fail;
            memcpy(&fs3_sb, fs3_cache, sizeof(fs3_sb));
            if (jexfs3_crc_zeroed(fs3_cache, JEXFS3_BLOCK_SIZE,
                                  JEXFS3_SB_CHECKSUM_OFF) != fs3_sb.checksum) {
                rc = -EINVAL;
                goto fail;
            }
            rc = superblock_check(&fs3_sb);
            if (rc != 0)
                goto fail;
        }
    }

    stage = "backup superblock";
    rc = cache_fill(fs3_sb.backup_block);
    if (rc != 0)
        goto fail;
    memcpy(&backup, fs3_cache, sizeof(backup));
    if (jexfs3_crc_zeroed(fs3_cache, JEXFS3_BLOCK_SIZE,
                          JEXFS3_SB_CHECKSUM_OFF) != backup.checksum) {
        rc = -EINVAL;
        goto fail;
    }
    if (memcmp(&backup, &fs3_sb, sizeof(backup)) != 0) {
        rc = -EINVAL;
        goto fail;
    }

    stage = "root inode";
    rc = inode_read_nolock(fs3_sb.root_inode, &root);
    if (rc != 0)
        goto fail;
    if ((root.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR) {
        rc = -EINVAL;
        goto fail;
    }
    stage = "root extents";
    rc = extents_check_nolock(&root, &data_blocks);
    if (rc != 0)
        goto fail;

    fs3_mounted = 1;
    return 0;

fail:
    pr_err("mount failed at %s: %d\n", stage, rc);
    fs3_cache_valid = 0;
    invalidate_ext_caches();
    fs3_sb_ready = 0;
    memset(&fs3_dev, 0, sizeof(fs3_dev));
    return rc;
}

void jexfs3_unmount(void)
{
    if (!fs3_mounted)
        return;
    mutex_lock(&fs3_lock);
    fs3_mounted = 0;
    fs3_cache_valid = 0;
    invalidate_ext_caches();
    fs3_sb_ready = 0;
    memset(&fs3_dev, 0, sizeof(fs3_dev));
    mutex_unlock(&fs3_lock);
}

int jexfs3_mounted(void)
{
    return fs3_mounted;
}

int jexfs3_superblock(struct jexfs3_superblock *out)
{
    int rc;

    if (!out)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    mutex_lock(&fs3_lock);
    memcpy(out, &fs3_sb, sizeof(*out));
    rc = 0;
    mutex_unlock(&fs3_lock);
    return rc;
}

/*
 * dirhash_lookup_nolock - look up a name in a directory's hash index.
 *
 * Returns 1 and sets *child when found, 0 when the index has no such name,
 * or a negative error if the index is unreadable (the caller then falls
 * back to a linear scan of the dirent chain).
 */
static int dirhash_lookup_nolock(const struct jexfs3_inode *dir,
                                 const char *name, uint32_t len,
                                 uint32_t *child)
{
    const struct jexfs3_dirhash_block *hb;
    const struct jexfs3_dirhash_entry *he;
    uint32_t hash = jexfs3_dirhash(name, len);
    uint32_t cur;
    uint32_t physical;
    int rc;

    if (dir->dir_hash_root < fs3_sb.first_data_block ||
        dir->dir_hash_root >= fs3_sb.total_blocks - 1u)
        return -EINVAL;
    rc = cache_fill(dir->dir_hash_root);
    if (rc != 0)
        return rc;
    hb = (const struct jexfs3_dirhash_block *)fs3_cache;

    if (hb->magic != JEXFS3_DIRHASH_MAGIC ||
        hb->bucket_count != JEXFS3_DIRHASH_BUCKETS ||
        hb->entry_count == 0 || hb->entry_count > JEXFS3_DIRHASH_ENTRIES ||
        hb->entry_count != dir->dir_hash_count)
        return -EINVAL;
    if (jexfs3_crc_zeroed(hb, JEXFS3_BLOCK_SIZE,
                          JEXFS3_DIRHASH_CHECKSUM_OFF) != hb->checksum)
        return -EINVAL;

    cur = hb->buckets[hash % JEXFS3_DIRHASH_BUCKETS];
    while (cur != 0) {
        uint32_t idx = cur - 1;
        uint32_t logical;
        uint16_t offset;
        uint32_t indexed_inode;
        const struct jexfs3_dirent *de;

        if (idx >= hb->entry_count)
            return -EINVAL;
        he = &hb->entries[idx];
        if (he->hash != hash) {
            cur = he->next;
            continue;
        }

        /* Snapshot the entry before bmap/cache_fill reuse fs3_cache. */
        logical = he->logical;
        offset = he->offset;
        indexed_inode = he->inode;
        if (logical >= blocks_for_size(dir->size) ||
            (offset & 3u) != 0 ||
            offset > JEXFS3_BLOCK_SIZE - JEXFS3_DIRENT_MIN)
            return -EINVAL;
        rc = bmap_nolock(dir, logical, &physical);
        if (rc != 0)
            return rc;
        rc = cache_fill(physical);
        if (rc != 0)
            return rc;
        de = (const struct jexfs3_dirent *)(fs3_cache + offset);
        if (de->rec_len < JEXFS3_DIRENT_MIN ||
            de->name_len != len || de->inode == 0 ||
            memcmp(de->name, name, len) != 0 ||
            de->inode != indexed_inode)
            return -EINVAL;
        *child = de->inode;
        return 1;
    }
    return 0;
}

/*
 * resolve_nolock - resolve a path, following symlinks.
 *
 * The caller holds fs3_lock.  A path that starts with '/' is resolved from
 * the root; anything else starts at base, which lets the compatibility
 * layer resolve a bare name against the current directory.  Components are
 * resolved one at a time; a symlink replaces the pending path with its
 * target, relative targets resolving against the directory that holds the
 * link.  follow_final selects between stat() and lstat() behaviour for the
 * last component.
 *
 * Two path buffers are swapped on expansion: the kernel stack cannot hold
 * a 4 KB path, and building the new path in place would overwrite the
 * remainder still to be consumed.  A combined path above JEXFS3_PATH_MAX
 * is an error, and a chain deeper than JEXFS3_SYMLINK_MAX is a loop.
 */
static int resolve_nolock(uint32_t base, const char *path, int follow_final,
                          uint32_t *inode_out)
{
    char *work;
    char *spare;
    char *scratch;
    char name[JEXFS3_NAME_MAX + 1];
    char *current_path;
    size_t path_len;
    size_t pos = 0;
    uint32_t current;
    unsigned followed = 0;
    int rc = 0;

    if (!path)
        return -EINVAL;
    path_len = strlen(path);
    if (path_len > JEXFS3_PATH_MAX)
        return -ENAMETOOLONG;

    work = (char *)kmalloc(JEXFS3_PATH_MAX + 1);
    spare = (char *)kmalloc(JEXFS3_PATH_MAX + 1);
    if (!work || !spare) {
        kfree(work);
        kfree(spare);
        return -ENOMEM;
    }
    memcpy(work, path, path_len + 1);
    current_path = work;
    scratch = spare;
    current = path[0] == '/' ? fs3_sb.root_inode : base;

    while (current_path[pos] == '/')
        pos++;
    if (current_path[pos] == '\0') {
        *inode_out = current;
        goto out;
    }

    for (;;) {
        struct jexfs3_inode dir_inode;
        struct jexfs3_inode child_inode;
        size_t name_len = 0;
        uint64_t cookie = 0;
        uint32_t child = 0;
        uint8_t type = 0;
        int found = 0;
        int is_last;

        while (current_path[pos] && current_path[pos] != '/') {
            if (name_len >= JEXFS3_NAME_MAX) {
                rc = -ENAMETOOLONG;
                goto out;
            }
            name[name_len++] = current_path[pos++];
        }
        name[name_len] = '\0';
        while (current_path[pos] == '/')
            pos++;
        is_last = current_path[pos] == '\0';

        rc = inode_read_nolock(current, &dir_inode);
        if (rc != 0)
            goto out;

        /* A valid hash index answers with one block read; a broken one
         * falls back to the linear chain, which is always authoritative. */
        if (dir_inode.dir_hash_root != 0) {
            rc = dirhash_lookup_nolock(&dir_inode, name, name_len, &child);
            if (rc > 0) {
                found = 1;
            } else if (rc == 0) {
                rc = -ENOENT;
                goto out;
            }
        }

        if (!found) {
            for (;;) {
                char entry[JEXFS3_NAME_MAX + 1];

                rc = readdir_nolock(current, &cookie, entry, sizeof(entry),
                                    &child, &type);
                if (rc < 0)
                    goto out;
                if (rc == 0)
                    break;
                if (strcmp(entry, name) == 0) {
                    found = 1;
                    break;
                }
            }
        }
        if (!found) {
            rc = -ENOENT;
            goto out;
        }

        if (is_last && !follow_final) {
            *inode_out = child;
            goto out;
        }

        rc = inode_read_nolock(child, &child_inode);
        if (rc != 0)
            goto out;

        if ((child_inode.mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_LINK) {
            size_t target_len = (size_t)child_inode.size;
            size_t rest_len;
            size_t new_len;

            if (++followed > JEXFS3_SYMLINK_MAX) {
                rc = -ELOOP;
                goto out;
            }
            if (target_len == 0 || target_len > JEXFS3_SYMLINK_MAX_BYTES) {
                rc = -ENAMETOOLONG;
                goto out;
            }
            rc = read_nolock(&child_inode, scratch, (uint32_t)target_len, 0);
            if (rc != (int)target_len) {
                rc = rc < 0 ? rc : -EIO;
                goto out;
            }
            if (scratch[0] == '/')
                current = fs3_sb.root_inode;

            rest_len = is_last ? 0 : strlen(current_path + pos);
            new_len = target_len + (rest_len != 0 ? rest_len + 1 : 0);
            if (new_len > JEXFS3_PATH_MAX) {
                rc = -ENAMETOOLONG;
                goto out;
            }
            if (rest_len != 0) {
                scratch[target_len] = '/';
                memcpy(scratch + target_len + 1, current_path + pos,
                       rest_len + 1);
            } else {
                scratch[target_len] = '\0';
            }

            /* Swap the buffers; the old path is now the scratch. */
            {
                char *tmp = current_path;

                current_path = scratch;
                scratch = tmp;
            }
            pos = 0;
            while (current_path[pos] == '/')
                pos++;
            if (current_path[pos] == '\0') {
                *inode_out = current;
                goto out;
            }
            continue;
        }

        if (!is_last &&
            (child_inode.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR) {
            rc = -ENOTDIR;
            goto out;
        }
        current = child;
        if (is_last) {
            *inode_out = current;
            goto out;
        }
    }

out:
    /* The directory lookup helpers report "found" as 1, and the symlink
     * expansion leaves read_nolock's byte count in rc.  Success paths that
     * return without re-reading an inode would otherwise hand that positive
     * value back to the caller, which treats non-zero as an error. */
    if (rc > 0)
        rc = 0;
    kfree(work);
    kfree(spare);
    return rc;
}

static int lookup_nolock(const char *path, uint32_t *inode_out)
{
    return resolve_nolock(fs3_sb.root_inode, path, 1, inode_out);
}

int jexfs3_lookup(const char *path, uint32_t *inode_out)
{
    int rc;

    if (!path || !inode_out)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (strlen(path) > 4096)
        return -ENAMETOOLONG;

    mutex_lock(&fs3_lock);
    rc = lookup_nolock(path, inode_out);
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_lookup_at(uint32_t base, const char *path, uint32_t *inode_out)
{
    int rc;

    if (!path || !inode_out)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (strlen(path) > JEXFS3_PATH_MAX)
        return -ENAMETOOLONG;

    mutex_lock(&fs3_lock);
    rc = resolve_nolock(base, path, 1, inode_out);
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_get_inode(uint32_t index, struct jexfs3_inode *out)
{
    int rc;

    if (!out)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;

    mutex_lock(&fs3_lock);
    rc = inode_read_nolock(index, out);
    mutex_unlock(&fs3_lock);
    return rc;
}

/*
 * lookup_parent_nolock - split a path into its parent inode and last name.
 *
 * A trailing slash is rejected: create and unlink address an entry, not a
 * directory.  The path prefix is copied because lookup_nolock expects a
 * terminated string; the copy is short enough for the kernel heap.
 */
static int lookup_parent_nolock(const char *path, uint32_t *parent_out,
                                char *name_out)
{
    const char *slash;
    size_t name_len;
    uint32_t parent;
    int rc;

    if (strlen(path) > 4096)
        return -ENAMETOOLONG;
    slash = strrchr(path, '/');
    if (!slash) {
        parent = fs3_sb.root_inode;
        name_len = strlen(path);
        if (name_len == 0 || name_len > JEXFS3_NAME_MAX)
            return name_len == 0 ? -EINVAL : -ENAMETOOLONG;
        memcpy(name_out, path, name_len);
    } else {
        size_t dir_len = (size_t)(slash - path);
        char *dir_path;

        if (slash[1] == '\0')
            return -EINVAL;
        name_len = strlen(slash + 1);
        if (name_len == 0 || name_len > JEXFS3_NAME_MAX)
            return -ENAMETOOLONG;
        memcpy(name_out, slash + 1, name_len);

        if (dir_len == 0) {
            parent = fs3_sb.root_inode;
        } else {
            dir_path = (char *)kmalloc(dir_len + 1);
            if (!dir_path)
                return -ENOMEM;
            memcpy(dir_path, path, dir_len);
            dir_path[dir_len] = '\0';
            rc = lookup_nolock(dir_path, &parent);
            kfree(dir_path);
            if (rc != 0)
                return rc;
        }
    }
    name_out[name_len] = '\0';

    if (strcmp(name_out, ".") == 0 || strcmp(name_out, "..") == 0)
        return -EINVAL;

    *parent_out = parent;
    return 0;
}

int jexfs3_read_file(uint32_t index, void *buf, uint32_t size, uint64_t offset)
{
    struct jexfs3_inode inode;
    uint32_t data_blocks;
    int rc;

    if (!buf && size != 0)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;

    mutex_lock(&fs3_lock);
    rc = inode_read_nolock(index, &inode);
    if (rc == 0 &&
        (inode.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_FILE)
        rc = -EISDIR;
    if (rc == 0)
        rc = extents_check_nolock(&inode, &data_blocks);
    if (rc == 0)
        rc = read_nolock(&inode, buf, size, offset);
    (void)data_blocks;
    mutex_unlock(&fs3_lock);
    return rc;
}

/*
 * fs3_alloc/fs3_free - scratch allocation for the shared write path.
 *
 * The writer needs a few 4 KB staging blocks; the kernel supplies its
 * heap and host tools supply malloc, so the rules themselves stay shared.
 */
static void *fs3_alloc(size_t size)
{
    return kmalloc(size);
}

static void fs3_free(void *ptr)
{
    kfree(ptr);
}

static void fs3_write_io(struct jexfs3_write_io *io)
{
    io->read_block = fs3_dev.read_block;
    io->write_block = fs3_dev.write_block;
    io->flush = fs3_dev.flush;
    io->alloc = fs3_alloc;
    io->free = fs3_free;
    io->ctx = fs3_dev.ctx;
}

int jexfs3_replace_file(uint32_t index, const void *buf, uint64_t size)
{
    struct jexfs3_write_io io;
    int rc;

    if (!buf && size != 0)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    fs3_write_io(&io);
    rc = jexfs3_image_replace_file(&fs3_sb, &io, index, buf, size);
    /* The transaction rewrote metadata behind the cache's back. */
    fs3_cache_valid = 0;
    invalidate_ext_caches();
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_write_file(uint32_t index, const void *buf, uint64_t size,
                      uint64_t offset)
{
    struct jexfs3_write_io io;
    int rc;

    if (!buf && size != 0)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    fs3_write_io(&io);
    rc = jexfs3_image_write_file(&fs3_sb, &io, index, buf, size, offset);
    fs3_cache_valid = 0;
    invalidate_ext_caches();
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_truncate(uint32_t index, uint64_t size)
{
    struct jexfs3_write_io io;
    int rc;

    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    fs3_write_io(&io);
    rc = jexfs3_image_truncate_file(&fs3_sb, &io, index, size);
    fs3_cache_valid = 0;
    invalidate_ext_caches();
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_create_file(const char *path, uint32_t *inode_out)
{
    char name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_write_io io;
    uint32_t parent;
    uint32_t inode = 0;
    int rc;

    if (!path)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    rc = lookup_parent_nolock(path, &parent, name);
    if (rc == 0) {
        fs3_write_io(&io);
        rc = jexfs3_image_create_file(&fs3_sb, &io, parent, name, &inode);
        fs3_cache_valid = 0;
        invalidate_ext_caches();
    }
    mutex_unlock(&fs3_lock);

    if (rc == 0 && inode_out)
        *inode_out = inode;
    return rc;
}

int jexfs3_unlink_file(const char *path)
{
    char name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_write_io io;
    uint32_t parent;
    int rc;

    if (!path)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    rc = lookup_parent_nolock(path, &parent, name);
    if (rc == 0) {
        fs3_write_io(&io);
        rc = jexfs3_image_unlink_file(&fs3_sb, &io, parent, name);
        fs3_cache_valid = 0;
        invalidate_ext_caches();
    }
    mutex_unlock(&fs3_lock);
    return rc;
}

/*
 * jexfs3_link - give an existing regular file a second name.
 *
 * The target is resolved before the new parent, both under fs3_lock, so
 * a concurrent rename cannot move either end between the two lookups.
 */
int jexfs3_link(const char *target_path, const char *new_path)
{
    char name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_write_io io;
    uint32_t parent;
    uint32_t target;
    int rc;

    if (!target_path || !new_path)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    /* link() names the target itself, so a final symlink is not followed. */
    rc = resolve_nolock(fs3_sb.root_inode, target_path, 0, &target);
    if (rc == 0)
        rc = lookup_parent_nolock(new_path, &parent, name);
    if (rc == 0) {
        fs3_write_io(&io);
        rc = jexfs3_image_link(&fs3_sb, &io, parent, name, target);
        fs3_cache_valid = 0;
        invalidate_ext_caches();
    }
    mutex_unlock(&fs3_lock);
    return rc;
}

/*
 * jexfs3_symlink - create a symbolic link at path pointing at target.
 *
 * The target is stored verbatim; resolution happens on later lookups, so
 * the target does not have to exist now.
 */
int jexfs3_symlink(const char *target, const char *path, uint32_t *inode_out)
{
    char name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_write_io io;
    uint32_t parent;
    uint32_t inode = 0;
    size_t target_len;
    int rc;

    if (!target || !path)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;
    target_len = strlen(target);
    if (target_len == 0)
        return -EINVAL;
    if (target_len > JEXFS3_SYMLINK_MAX_BYTES)
        return -ENAMETOOLONG;

    mutex_lock(&fs3_lock);
    rc = lookup_parent_nolock(path, &parent, name);
    if (rc == 0) {
        fs3_write_io(&io);
        rc = jexfs3_image_symlink(&fs3_sb, &io, parent, name, target,
                                  (uint32_t)target_len, &inode);
        fs3_cache_valid = 0;
        invalidate_ext_caches();
    }
    mutex_unlock(&fs3_lock);

    if (rc == 0 && inode_out)
        *inode_out = inode;
    return rc;
}

/*
 * jexfs3_readlink - copy a symbolic link's target into caller memory.
 *
 * Intermediate symlinks are followed, but the final component is not: the
 * caller asked about the link, not what it points at.  A short buffer gets
 * a truncated target and the length copied, as POSIX readlink() does.
 */
int jexfs3_readlink(const char *path, char *buf, uint32_t size)
{
    struct jexfs3_inode inode;
    uint32_t inode_index;
    uint32_t data_blocks;
    uint32_t copied;
    int rc;

    if (!path || (!buf && size != 0))
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;

    mutex_lock(&fs3_lock);
    rc = resolve_nolock(fs3_sb.root_inode, path, 0, &inode_index);
    if (rc == 0)
        rc = inode_read_nolock(inode_index, &inode);
    if (rc == 0 && (inode.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_LINK)
        rc = -EINVAL;
    if (rc == 0)
        rc = extents_check_nolock(&inode, &data_blocks);
    if (rc == 0) {
        copied = inode.size < size ? (uint32_t)inode.size : size;
        rc = read_nolock(&inode, buf, copied, 0);
        if (rc >= 0)
            rc = (int)copied;
    }
    (void)data_blocks;
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_create_dir(const char *path, uint32_t *inode_out)
{
    char name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_write_io io;
    uint32_t parent;
    uint32_t inode = 0;
    int rc;

    if (!path)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    rc = lookup_parent_nolock(path, &parent, name);
    if (rc == 0) {
        fs3_write_io(&io);
        rc = jexfs3_image_create_dir(&fs3_sb, &io, parent, name, &inode);
        fs3_cache_valid = 0;
        invalidate_ext_caches();
    }
    mutex_unlock(&fs3_lock);

    if (rc == 0 && inode_out)
        *inode_out = inode;
    return rc;
}

int jexfs3_unlink_dir(const char *path)
{
    char name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_write_io io;
    uint32_t parent;
    int rc;

    if (!path)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    rc = lookup_parent_nolock(path, &parent, name);
    if (rc == 0) {
        fs3_write_io(&io);
        rc = jexfs3_image_unlink_dir(&fs3_sb, &io, parent, name);
        fs3_cache_valid = 0;
        invalidate_ext_caches();
    }
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_rename(const char *old_path, const char *new_path)
{
    char old_name[JEXFS3_NAME_MAX + 1];
    char new_name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_write_io io;
    uint32_t old_parent;
    uint32_t new_parent;
    int rc;

    if (!old_path || !new_path)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;
    if (!fs3_dev.write_block)
        return -EROFS;

    mutex_lock(&fs3_lock);
    rc = lookup_parent_nolock(old_path, &old_parent, old_name);
    if (rc == 0)
        rc = lookup_parent_nolock(new_path, &new_parent, new_name);
    if (rc == 0) {
        fs3_write_io(&io);
        rc = jexfs3_image_rename(&fs3_sb, &io, old_parent, old_name,
                                 new_parent, new_name);
        fs3_cache_valid = 0;
        invalidate_ext_caches();
    }
    mutex_unlock(&fs3_lock);
    return rc;
}

int jexfs3_readdir(uint32_t index, uint64_t *offset, char *name,
                   uint32_t name_cap, uint32_t *child_out, uint8_t *type_out)
{
    int rc;

    if (!offset || !name || !child_out || !type_out)
        return -EINVAL;
    if (!fs3_mounted)
        return -ENODEV;

    mutex_lock(&fs3_lock);
    rc = readdir_nolock(index, offset, name, name_cap, child_out, type_out);
    mutex_unlock(&fs3_lock);
    return rc;
}

/*
 * verify_dir_nolock - walk a directory's entries and mark reachable inodes.
 *
 * Entry names, child inode numbers and dirent types are checked against
 * the child inode itself.  "." and ".." must be present and point where
 * the format says they do.  refs[] counts the non-dot names that reach
 * each inode, which is what a file or symlink link count must equal.
 */
static int verify_dir_nolock(uint32_t index, const struct jexfs3_inode *inode,
                             uint8_t *reachable, uint32_t *refs)
{
    uint64_t cookie = 0;
    uint32_t subdirs = 0;
    int has_dot = 0;
    int has_dotdot = 0;
    int rc;

    for (;;) {
        char name[JEXFS3_NAME_MAX + 1];
        struct jexfs3_inode child_inode;
        uint32_t child = 0;
        uint8_t type = 0;
        uint16_t child_type;

        rc = readdir_nolock(index, &cookie, name, sizeof(name), &child,
                            &type);
        if (rc < 0)
            return rc;
        if (rc == 0)
            break;

        rc = inode_read_nolock(child, &child_inode);
        if (rc != 0)
            return rc;
        child_type = child_inode.mode & JEXFS3_TYPE_MASK;
        if (type == JEXFS3_DIRENT_DIR && child_type != JEXFS3_TYPE_DIR)
            return -EINVAL;
        if (type == JEXFS3_DIRENT_FILE && child_type != JEXFS3_TYPE_FILE)
            return -EINVAL;
        if (type == JEXFS3_DIRENT_LINK && child_type != JEXFS3_TYPE_LINK)
            return -EINVAL;

        if (strcmp(name, ".") == 0) {
            if (child != index)
                return -EINVAL;
            has_dot = 1;
        } else if (strcmp(name, "..") == 0) {
            if (child_type != JEXFS3_TYPE_DIR)
                return -EINVAL;
            has_dotdot = 1;
        } else {
            /* Every non-dot name is one reference to the child.  A file
             * needs as many as its link count; a directory needs exactly
             * one, its parent's entry. */
            if (refs[child] == 0xFFFFFFFFu)
                return -EINVAL;
            refs[child]++;
            if (type == JEXFS3_DIRENT_DIR)
                subdirs++;
        }

        if (inode_used_nolock(child) != 1)
            return -EINVAL;
        reachable[child / 8u] |= (uint8_t)(1u << (child % 8u));
    }

    if (!has_dot || !has_dotdot)
        return -EINVAL;
    if (inode->links != (uint16_t)(2 + subdirs))
        return -EINVAL;
    return 0;
}

static int verify_nolock(void)
{
    uint8_t *reachable;
    uint32_t *refs;
    uint32_t bitmap_bytes;
    uint32_t index;
    int rc = 0;

    bitmap_bytes = (fs3_sb.inode_count + 7u) / 8u;
    reachable = (uint8_t *)kmalloc(bitmap_bytes);
    refs = (uint32_t *)kmalloc((size_t)fs3_sb.inode_count * sizeof(*refs));
    if (!reachable || !refs) {
        kfree(reachable);
        kfree(refs);
        return -ENOMEM;
    }
    memset(reachable, 0, bitmap_bytes);
    memset(refs, 0, (size_t)fs3_sb.inode_count * sizeof(*refs));

    if (inode_used_nolock(fs3_sb.root_inode) != 1) {
        rc = -EINVAL;
        goto out;
    }
    reachable[fs3_sb.root_inode / 8u] |=
        (uint8_t)(1u << (fs3_sb.root_inode % 8u));

    for (index = 0; index < fs3_sb.inode_count; index++) {
        struct jexfs3_inode inode;
        uint16_t type;
        uint32_t data_blocks;
        uint32_t crc = 0;
        uint64_t pos = 0;

        rc = inode_used_nolock(index);
        if (rc < 0)
            goto out;
        if (rc == 0)
            continue;

        rc = inode_read_nolock(index, &inode);
        if (rc != 0)
            goto out;
        type = inode.mode & JEXFS3_TYPE_MASK;
        if (type != JEXFS3_TYPE_FILE && type != JEXFS3_TYPE_DIR &&
            type != JEXFS3_TYPE_LINK) {
            rc = -EINVAL;
            goto out;
        }
        if (inode.links == 0) {
            rc = -EINVAL;
            goto out;
        }

        rc = extents_check_nolock(&inode, &data_blocks);
        if (rc != 0)
            goto out;
        (void)data_blocks;

        while (pos < inode.size) {
            uint8_t chunk_buf[256];
            uint32_t chunk = sizeof(chunk_buf);
            int got;

            if (inode.size - pos < chunk)
                chunk = (uint32_t)(inode.size - pos);
            got = read_nolock(&inode, chunk_buf, chunk, pos);
            if (got != (int)chunk) {
                rc = -EIO;
                goto out;
            }
            crc = jexfs3_crc32c(crc, chunk_buf, chunk);
            pos += chunk;
        }
        if (crc != inode.data_crc) {
            rc = -EINVAL;
            goto out;
        }

        if (type == JEXFS3_TYPE_DIR) {
            if (inode.dir_hash_root != 0) {
                const struct jexfs3_dirhash_block *hb;

                if (inode.dir_hash_root < fs3_sb.first_data_block ||
                    inode.dir_hash_root >= fs3_sb.total_blocks - 1u) {
                    rc = -EINVAL;
                    goto out;
                }
                rc = cache_fill(inode.dir_hash_root);
                if (rc != 0)
                    goto out;
                hb = (const struct jexfs3_dirhash_block *)fs3_cache;
                if (hb->magic != JEXFS3_DIRHASH_MAGIC ||
                    hb->bucket_count != JEXFS3_DIRHASH_BUCKETS ||
                    hb->entry_count == 0 ||
                    hb->entry_count > JEXFS3_DIRHASH_ENTRIES ||
                    hb->entry_count != inode.dir_hash_count ||
                    jexfs3_crc_zeroed(hb, JEXFS3_BLOCK_SIZE,
                                      JEXFS3_DIRHASH_CHECKSUM_OFF) !=
                        hb->checksum) {
                    rc = -EINVAL;
                    goto out;
                }
            }
            rc = verify_dir_nolock(index, &inode, reachable, refs);
            if (rc != 0)
                goto out;
        }
    }

    /* Link counts can only be compared after the whole tree is walked,
     * because a name may live in a directory indexed later than the file
     * it names.  A file or symlink needs one reference per link; a
     * directory needs exactly one parent entry (none for the root). */
    for (index = 0; index < fs3_sb.inode_count; index++) {
        struct jexfs3_inode inode;
        int used = inode_used_nolock(index);

        if (used < 0) {
            rc = used;
            goto out;
        }
        if (!used)
            continue;
        if (!(reachable[index / 8u] & (1u << (index % 8u)))) {
            rc = -EINVAL;
            goto out;
        }

        rc = inode_read_nolock(index, &inode);
        if (rc != 0)
            goto out;
        if ((inode.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR) {
            if (refs[index] != inode.links) {
                rc = -EINVAL;
                goto out;
            }
        } else {
            uint32_t want = index == fs3_sb.root_inode ? 0u : 1u;

            if (refs[index] != want) {
                rc = -EINVAL;
                goto out;
            }
        }
    }

out:
    kfree(reachable);
    kfree(refs);
    return rc;
}

int jexfs3_verify(void)
{
    int rc;

    if (!fs3_mounted)
        return -ENODEV;
    mutex_lock(&fs3_lock);
    rc = verify_nolock();
    mutex_unlock(&fs3_lock);
    return rc;
}
