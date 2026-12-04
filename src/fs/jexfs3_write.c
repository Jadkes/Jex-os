/**
 * @file jexfs3_write.c
 * @brief JexFS v3 writable path -- allocate, order data, journal metadata.
 *
 * one implementation of the rules a durable file write must
 * follow.  The kernel, the crash simulator and host tooling all call this
 * file, so a change to allocation or write ordering cannot make them drift.
 *
 *   - New data always goes to freshly allocated blocks.  Blocks still
 *     referenced by the old inode are never overwritten, because a crash
 *     before the journal commit must leave the old file readable.
 *   - Data blocks are written and flushed before the metadata transaction
 *     is logged (the ordered-data rule).
 *   - Every metadata block an operation changes is staged in memory and
 *     committed together, so the allocation, the inode records and the
 *     directory entry become visible atomically.
 *   - The replacement is contiguous and uses inline extents only, split
 *     into 65535-block chunks.  A file large enough to need more than four
 *     inline extents is rejected rather than writing an extent leaf.
 *   - An offset write is a recomposition: read the old bytes, splice the
 *     new range, zero any gap, then run that image through the replacement
 *     path.  It costs one read of the file and one full rewrite, and buys
 *     the same "old file or complete new file" guarantee without a second
 *     crash surface.  The in-place append fast path belongs to phase 3,
 *     where the extent list can grow without rewriting the whole file.
 *   - Directories change in place inside one staged block.  A removed
 *     entry becomes a free dirent (inode 0) instead of moving bytes, so
 *     unlink is a single-block edit.
 *
 * no static buffers here, but jexfs3_journal.c keeps one.
 * The kernel serialises calls with its filesystem lock; host tools are
 * single-threaded.
 */

#include "jexfs3_write.h"
#include "jexfs3_journal.h"
#include <string.h>
#include <jexos/errno.h>

#define JEXFS3_BLOCK_SHIFT 12u
#define JEXFS3_BLOCK_MASK  (JEXFS3_BLOCK_SIZE - 1u)
#define BITMAP_BITS        (JEXFS3_BLOCK_SIZE * 8u)
#define MAX_EXTENT_BLOCKS  65535u

struct staged_block {
    uint32_t block;
    uint8_t *image;
};

/* Where a name lives, or where a new directory entry would fit. */
struct dir_slot {
    uint32_t entry_block;   /* physical block holding the matching entry */
    uint32_t entry_off;     /* byte offset of the matching entry */
    uint16_t entry_len;     /* rec_len of the matching entry */
    uint8_t entry_type;     /* file_type of the matching entry */
    uint32_t found_inode;   /* 0 when the name is absent */
    uint32_t split_block;   /* physical block with room for a new entry */
    uint32_t split_off;
    uint32_t split_entry_off; /* entry to shorten; used when split_used != 0 */
    uint32_t split_used;    /* bytes the shortened entry keeps; 0 = tombstone */
    uint16_t split_len;
    int has_slot;
};

struct write_state {
    const struct jexfs3_superblock *sb;
    const struct jexfs3_write_io *io;
    struct staged_block staged[JEXFS3_JOURNAL_MAX_TXN];
    uint32_t staged_count;
    uint8_t *scratch;       /* bitmap scans and data staging */
    uint8_t *leaf;          /* extent leaf of the inode being worked on */
    uint8_t *root;          /* depth-2 extent root, when present */
};

static uint64_t blocks_for_size(uint64_t size)
{
    return (size + JEXFS3_BLOCK_SIZE - 1u) >> JEXFS3_BLOCK_SHIFT;
}

static int read_block(struct write_state *st, uint32_t block, void *buf)
{
    if (!st->io->read_block)
        return -EINVAL;
    if (st->io->read_block(st->io->ctx, block, buf) != 0)
        return -EIO;
    return 0;
}

static int write_block(struct write_state *st, uint32_t block,
                       const void *buf)
{
    if (!st->io->write_block)
        return -EROFS;
    if (st->io->write_block(st->io->ctx, block, buf) != 0)
        return -EIO;
    return 0;
}

static int flush_device(struct write_state *st)
{
    if (st->io->flush && st->io->flush(st->io->ctx) != 0)
        return -EIO;
    return 0;
}

static uint32_t bitmap_block_of(const struct jexfs3_superblock *sb,
                                uint32_t block)
{
    return sb->block_bitmap_start + block / BITMAP_BITS;
}

/*
 * stage_block - load a metadata block into the transaction.
 *
 * Staging is cached by block number, so an inode-table block shared by
 * two inode records is written once.  Every staged block becomes one
 * journal data block.
 */
static int stage_block(struct write_state *st, uint32_t block,
                       uint8_t **out)
{
    uint8_t *image;
    uint32_t i;
    int rc;

    for (i = 0; i < st->staged_count; i++) {
        if (st->staged[i].block == block) {
            *out = st->staged[i].image;
            return 0;
        }
    }
    if (st->staged_count >= JEXFS3_JOURNAL_MAX_TXN)
        return -ENOSPC;

    image = (uint8_t *)st->io->alloc(JEXFS3_BLOCK_SIZE);
    if (!image)
        return -ENOMEM;
    rc = read_block(st, block, image);
    if (rc != 0) {
        st->io->free(image);
        return rc;
    }
    st->staged[st->staged_count].block = block;
    st->staged[st->staged_count].image = image;
    st->staged_count++;
    *out = image;
    return 0;
}

static int bitmap_read_bit(struct write_state *st, uint32_t block, int *used)
{
    uint32_t bit = block % BITMAP_BITS;
    int rc;

    rc = read_block(st, bitmap_block_of(st->sb, block), st->scratch);
    if (rc != 0)
        return rc;
    *used = (st->scratch[bit / 8u] >> (bit % 8u)) & 1u;
    return 0;
}

/*
 * bitmap_stage_change - change one bit in a staging copy of the bitmap.
 *
 * The caller states what the on-disk bit must already be by asking for the
 * opposite value.  A bit that is already in the requested state means the
 * bitmap disagrees with the inode or the allocator, so the write stops
 * before anything is logged.
 */
static int bitmap_stage_change(struct write_state *st, uint32_t block,
                               int new_used)
{
    uint8_t *image;
    uint32_t bit = block % BITMAP_BITS;
    uint32_t byte = bit / 8u;
    uint32_t mask = 1u << (bit % 8u);
    int current;
    int rc;

    rc = stage_block(st, bitmap_block_of(st->sb, block), &image);
    if (rc != 0)
        return rc;
    current = (image[byte] & mask) ? 1 : 0;
    if (current == new_used)
        return -EINVAL;
    if (new_used)
        image[byte] |= (uint8_t)mask;
    else
        image[byte] &= (uint8_t)~mask;
    return 0;
}

/*
 * inode_bitmap_stage - flip one inode bit in the staged bitmap.
 *
 * Mirrors bitmap_stage_change: the caller states the new state, and a
 * bitmap that already agrees is treated as corruption rather than
 * silently accepted.
 */
static int inode_bitmap_stage(struct write_state *st, uint32_t index,
                              int new_used)
{
    const struct jexfs3_superblock *sb = st->sb;
    uint32_t map_block = sb->inode_bitmap_start + index / BITMAP_BITS;
    uint32_t bit = index % BITMAP_BITS;
    uint8_t *image;
    uint32_t byte = bit / 8u;
    uint32_t mask = 1u << (bit % 8u);
    int current;
    int rc;

    rc = stage_block(st, map_block, &image);
    if (rc != 0)
        return rc;
    current = (image[byte] & mask) ? 1 : 0;
    if (current == new_used)
        return -EINVAL;
    if (new_used)
        image[byte] |= (uint8_t)mask;
    else
        image[byte] &= (uint8_t)~mask;
    return 0;
}

/* Find the lowest inode number that is free and outside the reserved range. */
static int inode_bitmap_first_free(struct write_state *st, uint32_t *index)
{
    const struct jexfs3_superblock *sb = st->sb;
    uint32_t map_block = UINT32_MAX;

    for (uint32_t i = JEXFS3_ROOT_INODE + 1u; i < sb->inode_count; i++) {
        uint32_t mb = sb->inode_bitmap_start + i / BITMAP_BITS;
        uint32_t bit = i % BITMAP_BITS;
        int used;
        int rc;

        if (mb != map_block) {
            rc = read_block(st, mb, st->scratch);
            if (rc != 0)
                return rc;
            map_block = mb;
        }
        used = (st->scratch[bit / 8u] >> (bit % 8u)) & 1u;
        if (!used) {
            *index = i;
            return 0;
        }
    }
    return -ENOSPC;
}

static int extent_range_ok(const struct jexfs3_superblock *sb,
                           const struct jexfs3_extent *ext)
{
    uint64_t end;

    if (ext->length == 0 || ext->flags != 0)
        return -EINVAL;
    if (ext->physical < sb->first_data_block)
        return -EINVAL;
    end = (uint64_t)ext->physical + ext->length;
    if (end > sb->backup_block)
        return -EINVAL;
    return 0;
}

/*
 * load_extent_block - read and validate one extent block into buf.
 *
 * Shared by every level of the tree so a leaf and the root are checked
 * with the same magic, depth, count and crc rules the kernel uses.
 */
static int load_extent_block(struct write_state *st, uint32_t block,
                             uint16_t depth, uint8_t *buf)
{
    const struct jexfs3_superblock *sb = st->sb;
    const struct jexfs3_extent_block *eb;
    uint32_t crc;
    int rc;

    if (block < sb->first_data_block || block >= sb->backup_block)
        return -EINVAL;
    rc = read_block(st, block, buf);
    if (rc != 0)
        return rc;
    eb = (const struct jexfs3_extent_block *)buf;
    if (eb->magic != JEXFS3_EXTENT_MAGIC || eb->depth != depth ||
        eb->count == 0 || eb->count > JEXFS3_EXTENT_ENTRIES)
        return -EINVAL;
    crc = jexfs3_crc_zeroed(buf, JEXFS3_BLOCK_SIZE,
                            JEXFS3_EXTENT_CHECKSUM_OFF);
    if (crc != eb->checksum)
        return -EINVAL;
    return 0;
}

/*
 * load_inode_extents - validate the old inode's extent list.
 *
 * For depth 1 the extent block is left in leaf; for depth 2 the root is
 * left in st->root and leaf holds the last leaf visited.  The free pass
 * reloads each leaf from the root, so a single leaf buffer is enough.
 * The caller must not touch these buffers until old blocks are released.
 */
static int load_inode_extents(struct write_state *st,
                              const struct jexfs3_inode *inode,
                              uint8_t *leaf)
{
    const struct jexfs3_superblock *sb = st->sb;
    uint64_t expected64 = blocks_for_size(inode->size);
    uint32_t expected;
    uint32_t logical = 0;
    uint32_t total = 0;
    uint32_t metadata = inode->dir_hash_root != 0 ? 1u : 0u;
    uint32_t i;
    int rc;

    if (inode->size > (uint64_t)sb->total_blocks * JEXFS3_BLOCK_SIZE)
        return -EINVAL;
    if (expected64 > sb->total_blocks)
        return -EINVAL;
    expected = (uint32_t)expected64;
    if (inode->extent_depth > 2)
        return -EINVAL;

    if (inode->extent_depth == 2) {
        const struct jexfs3_extent_block *root;
        uint32_t leaves = 0;

        rc = load_extent_block(st, inode->extent_root, 2, st->root);
        if (rc != 0)
            return rc;
        root = (const struct jexfs3_extent_block *)st->root;
        for (i = 0; i < root->count; i++) {
            const struct jexfs3_extent *inner = &root->entries[i];
            const struct jexfs3_extent_block *eb;
            uint64_t leaf_end;
            uint32_t j;

            if (inner->length == 0 || inner->flags != 0 ||
                inner->physical < sb->first_data_block ||
                inner->physical >= sb->backup_block ||
                inner->logical != logical)
                return -EINVAL;
            leaf_end = (uint64_t)inner->logical + inner->length;
            rc = load_extent_block(st, inner->physical, 1, leaf);
            if (rc != 0)
                return rc;
            eb = (const struct jexfs3_extent_block *)leaf;
            for (j = 0; j < eb->count; j++) {
                const struct jexfs3_extent *ext = &eb->entries[j];

                if (extent_range_ok(sb, ext) != 0 || ext->logical != logical)
                    return -EINVAL;
                logical += ext->length;
                total += ext->length;
            }
            if (logical != leaf_end)
                return -EINVAL;
            leaves++;
        }
        metadata = 1u + leaves;
    } else if (inode->extent_depth == 1) {
        const struct jexfs3_extent_block *eb;

        rc = load_extent_block(st, inode->extent_root, 1, leaf);
        if (rc != 0)
            return rc;
        eb = (const struct jexfs3_extent_block *)leaf;
        for (i = 0; i < eb->count; i++) {
            const struct jexfs3_extent *ext = &eb->entries[i];

            if (extent_range_ok(sb, ext) != 0 || ext->logical != logical)
                return -EINVAL;
            logical += ext->length;
            total += ext->length;
        }
        metadata = 1;
    } else {
        if (inode->extent_count > JEXFS3_INLINE_EXTENTS)
            return -EINVAL;
        for (i = 0; i < inode->extent_count; i++) {
            const struct jexfs3_extent *ext = &inode->inline_extents[i];

            if (extent_range_ok(sb, ext) != 0 || ext->logical != logical)
                return -EINVAL;
            logical += ext->length;
            total += ext->length;
        }
    }

    if (total != expected)
        return -EINVAL;
    if (inode->blocks != (uint64_t)total + metadata)
        return -EINVAL;
    return 0;
}

/* check_data_extent_used - every data block of one extent is allocated. */
static int check_data_extent_used(struct write_state *st,
                                  const struct jexfs3_extent *ext)
{
    for (uint32_t b = 0; b < ext->length; b++) {
        int used;

        if (bitmap_read_bit(st, ext->physical + b, &used) != 0 || !used)
            return -EINVAL;
    }
    return 0;
}

/*
 * check_old_blocks_used - every block the old inode references must be
 * marked used.  Doing this before allocation keeps a corrupt bitmap from
 * letting a freshly allocated block be freed again by the old extent list.
 */
static int check_old_blocks_used(struct write_state *st,
                                 const struct jexfs3_inode *inode,
                                 const uint8_t *leaf)
{
    const struct jexfs3_extent_block *eb;
    int used;
    int rc;

    if (inode->extent_depth == 0) {
        for (uint32_t i = 0; i < inode->extent_count; i++) {
            rc = check_data_extent_used(st, &inode->inline_extents[i]);
            if (rc != 0)
                return rc;
        }
        return 0;
    }

    if (inode->extent_depth == 2) {
        const struct jexfs3_extent_block *root =
            (const struct jexfs3_extent_block *)st->root;

        for (uint32_t i = 0; i < root->count; i++) {
            const struct jexfs3_extent *inner = &root->entries[i];

            if (bitmap_read_bit(st, inner->physical, &used) != 0 || !used)
                return -EINVAL;
            rc = load_extent_block(st, inner->physical, 1, st->leaf);
            if (rc != 0)
                return rc;
            eb = (const struct jexfs3_extent_block *)st->leaf;
            for (uint32_t j = 0; j < eb->count; j++) {
                rc = check_data_extent_used(st, &eb->entries[j]);
                if (rc != 0)
                    return rc;
            }
        }
        if (bitmap_read_bit(st, inode->extent_root, &used) != 0 || !used)
            return -EINVAL;
        return 0;
    }

    eb = (const struct jexfs3_extent_block *)leaf;
    for (uint32_t i = 0; i < eb->count; i++) {
        rc = check_data_extent_used(st, &eb->entries[i]);
        if (rc != 0)
            return rc;
    }
    if (bitmap_read_bit(st, inode->extent_root, &used) != 0 || !used)
        return -EINVAL;
    return 0;
}

/*
 * bitmap_view - staged image of a bitmap block, or NULL.
 *
 * alloc_run must see bits that earlier staged changes have set: a caller
 * may allocate twice in one transaction, and the second allocation would
 * otherwise hand back the block the first one just claimed.
 */
static const uint8_t *bitmap_view(struct write_state *st, uint32_t block)
{
    uint32_t i;

    for (i = 0; i < st->staged_count; i++)
        if (st->staged[i].block == block)
            return st->staged[i].image;
    return NULL;
}

static int alloc_run(struct write_state *st, uint32_t count, uint32_t *start)
{
    const struct jexfs3_superblock *sb = st->sb;
    uint32_t map_block = UINT32_MAX;
    const uint8_t *map = NULL;
    uint32_t run = 0;
    uint32_t run_start = 0;
    uint32_t b;
    int rc;

    if (count == 0) {
        *start = 0;
        return 0;
    }

    for (b = sb->first_data_block; b < sb->backup_block; b++) {
        uint32_t mb = bitmap_block_of(sb, b);
        uint32_t bit;
        int used;

        if (mb != map_block) {
            map = bitmap_view(st, mb);
            if (!map) {
                rc = read_block(st, mb, st->scratch);
                if (rc != 0)
                    return rc;
                map = st->scratch;
            }
            map_block = mb;
        }
        bit = b % BITMAP_BITS;
        used = (map[bit / 8u] >> (bit % 8u)) & 1u;
        if (!used) {
            if (run == 0)
                run_start = b;
            run++;
            if (run == count) {
                *start = run_start;
                return 0;
            }
        } else {
            run = 0;
        }
    }
    return -ENOSPC;
}

/* release_data_extent - clear the allocation bits of one data extent. */
static int release_data_extent(struct write_state *st,
                               const struct jexfs3_extent *ext)
{
    for (uint32_t b = 0; b < ext->length; b++) {
        int rc = bitmap_stage_change(st, ext->physical + b, 0);

        if (rc != 0)
            return rc;
    }
    return 0;
}

static int release_old_blocks(struct write_state *st,
                              const struct jexfs3_inode *inode,
                              const uint8_t *leaf)
{
    const struct jexfs3_extent_block *eb;
    int rc;

    if (inode->extent_depth == 0) {
        for (uint32_t i = 0; i < inode->extent_count; i++) {
            rc = release_data_extent(st, &inode->inline_extents[i]);
            if (rc != 0)
                return rc;
        }
        return 0;
    }

    if (inode->extent_depth == 2) {
        const struct jexfs3_extent_block *root =
            (const struct jexfs3_extent_block *)st->root;

        for (uint32_t i = 0; i < root->count; i++) {
            const struct jexfs3_extent *inner = &root->entries[i];

            rc = load_extent_block(st, inner->physical, 1, st->leaf);
            if (rc != 0)
                return rc;
            eb = (const struct jexfs3_extent_block *)st->leaf;
            for (uint32_t j = 0; j < eb->count; j++) {
                rc = release_data_extent(st, &eb->entries[j]);
                if (rc != 0)
                    return rc;
            }
            rc = bitmap_stage_change(st, inner->physical, 0);
            if (rc != 0)
                return rc;
        }
        return bitmap_stage_change(st, inode->extent_root, 0);
    }

    eb = (const struct jexfs3_extent_block *)leaf;
    for (uint32_t i = 0; i < eb->count; i++) {
        rc = release_data_extent(st, &eb->entries[i]);
        if (rc != 0)
            return rc;
    }
    return bitmap_stage_change(st, inode->extent_root, 0);
}

static int claim_new_blocks(struct write_state *st, uint32_t start,
                            uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        int rc = bitmap_stage_change(st, start + i, 1);

        if (rc != 0)
            return rc;
    }
    return 0;
}

static uint32_t data_crc(const uint8_t *data, uint64_t size)
{
    uint32_t crc = 0;
    uint64_t pos = 0;

    while (pos < size) {
        uint32_t chunk = JEXFS3_BLOCK_SIZE;

        if (size - pos < chunk)
            chunk = (uint32_t)(size - pos);
        crc = jexfs3_crc32c(crc, data + pos, chunk);
        pos += chunk;
    }
    return crc;
}

static void build_inline_extents(struct jexfs3_inode *inode, uint32_t start,
                                 uint32_t count)
{
    uint32_t left = count;
    uint32_t physical = start;
    uint32_t logical = 0;
    uint32_t extents = 0;

    memset(inode->inline_extents, 0, sizeof(inode->inline_extents));
    while (left > 0) {
        uint16_t length = left > MAX_EXTENT_BLOCKS
                          ? (uint16_t)MAX_EXTENT_BLOCKS : (uint16_t)left;

        inode->inline_extents[extents].logical = logical;
        inode->inline_extents[extents].physical = physical;
        inode->inline_extents[extents].length = length;
        logical += length;
        physical += length;
        left -= length;
        extents++;
    }
    inode->extent_count = (uint16_t)extents;
}

/*
 * stage_inode_record - stage the inode-table block and return its record.
 *
 * The block is validated by the caller after this returns; the pointer
 * stays valid until the transaction is committed.
 */
static int stage_inode_record(struct write_state *st, uint32_t inode_index,
                              struct jexfs3_inode **record)
{
    uint64_t byte_off = (uint64_t)inode_index * JEXFS3_INODE_SIZE;
    uint32_t block = st->sb->inode_table_start +
                     (uint32_t)(byte_off >> JEXFS3_BLOCK_SHIFT);
    uint32_t within = (uint32_t)(byte_off & JEXFS3_BLOCK_MASK);
    uint8_t *image;
    int rc;

    rc = stage_block(st, block, &image);
    if (rc != 0)
        return rc;
    *record = (struct jexfs3_inode *)(image + within);
    return 0;
}

/*
 * rewrite_inode_record - swap in new file contents inside an inode record.
 *
 * The record is copied forward so mode, links and ownership survive.
 * The checksum is recomputed over the modified 256-byte record.
 */
static int rewrite_inode_record(struct jexfs3_inode *record,
                                const struct jexfs3_inode *old,
                                uint64_t size, uint32_t start, uint32_t count,
                                uint32_t crc)
{
    struct jexfs3_inode next;
    uint32_t valid_crc;

    memcpy(&next, record, JEXFS3_INODE_SIZE);
    valid_crc = jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                                  JEXFS3_INODE_CHECKSUM_OFF);
    if (valid_crc != next.checksum)
        return -EINVAL;

    next.size = size;
    next.blocks = count;
    next.data_crc = crc;
    next.extent_depth = 0;
    next.extent_root = 0;
    next.generation = old->generation + 1u;
    build_inline_extents(&next, start, count);
    next.checksum = jexfs3_crc_zeroed(&next, JEXFS3_INODE_SIZE,
                                      JEXFS3_INODE_CHECKSUM_OFF);
    memcpy(record, &next, JEXFS3_INODE_SIZE);
    return 0;
}

static int write_data(struct write_state *st, const uint8_t *data,
                      uint64_t size, uint32_t start, uint32_t count)
{
    uint32_t i;
    int rc;

    for (i = 0; i < count; i++) {
        uint64_t offset = (uint64_t)i * JEXFS3_BLOCK_SIZE;
        uint64_t left = size - offset;
        uint32_t chunk = left > JEXFS3_BLOCK_SIZE
                         ? JEXFS3_BLOCK_SIZE : (uint32_t)left;

        memset(st->scratch, 0, JEXFS3_BLOCK_SIZE);
        if (chunk != 0)
            memcpy(st->scratch, data + offset, chunk);
        rc = write_block(st, start + i, st->scratch);
        if (rc != 0)
            return rc;
    }
    return flush_device(st);
}

/*
 * Directory helpers.
 *
 * A directory is an extent-mapped block sequence whose bytes are a chain
 * of dirents.  A dirent with inode 0 is free space: the chain still walks
 * over it, but it names nothing.  Unlinking therefore leaves a tombstone
 * instead of shifting entries or shrinking the directory, which keeps the
 * removal to one block image and one journal transaction.
 */

static uint32_t dirent_used_len(const struct jexfs3_dirent *de)
{
    return (JEXFS3_DIRENT_MIN + (uint32_t)de->name_len + 3u) & ~3u;
}

static uint32_t inode_data_blocks(const struct jexfs3_inode *inode)
{
    return (uint32_t)((inode->size + JEXFS3_BLOCK_SIZE - 1u) >>
                      JEXFS3_BLOCK_SHIFT);
}

/*
 * inode_map - translate a file block to a physical block.
 *
 * A depth-1 inode is mapped through st->leaf, which the caller must have
 * filled with load_inode_extents() first.  Keeping one leaf buffer means
 * directory operations must finish with one inode before loading another.
 */
/*
 * map_extent_block - find a data extent covering logical in one block.
 *
 * Used for both inline extents and each depth-1 leaf so every level shares
 * the same bounds check.
 */
static int map_extent_block(const struct jexfs3_extent_block *eb,
                            uint32_t logical, uint32_t *physical)
{
    for (uint32_t i = 0; i < eb->count; i++) {
        const struct jexfs3_extent *ext = &eb->entries[i];

        if (logical >= ext->logical &&
            (uint64_t)logical < (uint64_t)ext->logical + ext->length) {
            *physical = ext->physical + (logical - ext->logical);
            return 0;
        }
    }
    return -EINVAL;
}

static int inode_map(struct write_state *st,
                     const struct jexfs3_inode *inode, uint32_t logical,
                     uint32_t *physical)
{
    if (inode->extent_depth == 0) {
        for (uint32_t i = 0; i < inode->extent_count; i++) {
            const struct jexfs3_extent *ext = &inode->inline_extents[i];

            if (logical >= ext->logical &&
                (uint64_t)logical < (uint64_t)ext->logical + ext->length) {
                *physical = ext->physical + (logical - ext->logical);
                return 0;
            }
        }
        return -EINVAL;
    }

    if (inode->extent_depth == 2) {
        const struct jexfs3_extent_block *root =
            (const struct jexfs3_extent_block *)st->root;
        uint32_t leaf_block = 0;
        int rc;

        for (uint32_t i = 0; i < root->count; i++) {
            const struct jexfs3_extent *inner = &root->entries[i];

            if (logical >= inner->logical &&
                (uint64_t)logical <
                    (uint64_t)inner->logical + inner->length) {
                leaf_block = inner->physical;
                break;
            }
        }
        if (leaf_block == 0)
            return -EINVAL;
        rc = load_extent_block(st, leaf_block, 1, st->leaf);
        if (rc != 0)
            return rc;
        return map_extent_block((const struct jexfs3_extent_block *)st->leaf,
                                logical, physical);
    }

    return map_extent_block((const struct jexfs3_extent_block *)st->leaf,
                            logical, physical);
}

/*
 * dir_scan - find a name and a place for a new entry.
 *
 * The whole directory is walked once, so a duplicate name and a free slot
 * are discovered from the same on-disk state.  split_used == 0 marks a
 * tombstone that can be overwritten whole; otherwise the existing entry
 * at split_entry_off is shortened and the remainder becomes the new entry.
 */
static int dir_scan(struct write_state *st,
                    const struct jexfs3_inode *dir, const char *name,
                    uint32_t need, struct dir_slot *slot)
{
    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t blocks = inode_data_blocks(dir);

    memset(slot, 0, sizeof(*slot));
    for (uint32_t logical = 0; logical < blocks; logical++) {
        uint64_t block_start = (uint64_t)logical << JEXFS3_BLOCK_SHIFT;
        uint32_t limit = JEXFS3_BLOCK_SIZE;
        uint32_t physical;
        uint32_t off = 0;
        int rc;

        rc = inode_map(st, dir, logical, &physical);
        if (rc != 0)
            return rc;
        rc = read_block(st, physical, st->scratch);
        if (rc != 0)
            return rc;
        if (dir->size - block_start < limit)
            limit = (uint32_t)(dir->size - block_start);

        while (off + JEXFS3_DIRENT_MIN <= limit) {
            const struct jexfs3_dirent *de =
                (const struct jexfs3_dirent *)(st->scratch + off);
            uint32_t used;

            if (de->rec_len < JEXFS3_DIRENT_MIN ||
                off + de->rec_len > limit)
                return -EINVAL;

            if (de->inode == 0) {
                if (de->name_len != 0 || de->file_type != 0)
                    return -EINVAL;
                if (!slot->has_slot && de->rec_len >= need) {
                    slot->split_block = physical;
                    slot->split_off = off;
                    slot->split_len = de->rec_len;
                    slot->split_used = 0;
                    slot->has_slot = 1;
                }
            } else {
                if (de->name_len == 0)
                    return -EINVAL;
                used = dirent_used_len(de);
                if (used > de->rec_len)
                    return -EINVAL;
                if (de->name_len == name_len &&
                    memcmp(de->name, name, name_len) == 0) {
                    slot->found_inode = de->inode;
                    slot->entry_block = physical;
                    slot->entry_off = off;
                    slot->entry_len = de->rec_len;
                    slot->entry_type = de->file_type;
                }
                if (!slot->has_slot && de->rec_len - used >= need) {
                    slot->split_block = physical;
                    slot->split_off = off + used;
                    slot->split_len = (uint16_t)(de->rec_len - used);
                    slot->split_entry_off = off;
                    slot->split_used = used;
                    slot->has_slot = 1;
                }
            }
            off += de->rec_len;
        }
        if (off != limit)
            return -EINVAL;
    }
    return 0;
}

static int dir_add_entry(struct write_state *st, const struct dir_slot *slot,
                         uint32_t inode, const char *name, uint8_t file_type)
{
    uint32_t name_len = (uint32_t)strlen(name);
    struct jexfs3_dirent *de;
    uint8_t *image;
    int rc;

    rc = stage_block(st, slot->split_block, &image);
    if (rc != 0)
        return rc;

    if (slot->split_used != 0) {
        struct jexfs3_dirent *prev =
            (struct jexfs3_dirent *)(image + slot->split_entry_off);

        if (prev->rec_len != slot->split_used + slot->split_len)
            return -EINVAL;
        prev->rec_len = (uint16_t)slot->split_used;
    }

    de = (struct jexfs3_dirent *)(image + slot->split_off);
    memset(de, 0, slot->split_len);
    de->inode = inode;
    de->rec_len = slot->split_len;
    de->name_len = (uint8_t)name_len;
    de->file_type = file_type;
    memcpy(de->name, name, name_len);
    return 0;
}

static int dir_remove_entry(struct write_state *st, const struct dir_slot *slot)
{
    struct jexfs3_dirent *de;
    uint8_t *image;
    int rc;

    rc = stage_block(st, slot->entry_block, &image);
    if (rc != 0)
        return rc;
    de = (struct jexfs3_dirent *)(image + slot->entry_off);
    if (de->inode == 0 || de->rec_len < JEXFS3_DIRENT_MIN)
        return -EINVAL;
    memset(de->name, 0, de->rec_len - JEXFS3_DIRENT_MIN);
    de->inode = 0;
    de->name_len = 0;
    de->file_type = 0;
    return 0;
}

/*
 * dir_is_empty - true when a directory holds nothing but "." and "..".
 *
 * Tombstones do not count: a removed name leaves inode 0 behind, and a
 * directory whose only remaining bytes are those holes is empty.  The
 * caller must have loaded the directory's extents into st->leaf.
 */
static int dir_is_empty(struct write_state *st,
                        const struct jexfs3_inode *dir)
{
    uint32_t blocks = inode_data_blocks(dir);

    if ((dir->size & JEXFS3_BLOCK_MASK) != 0)
        return -EINVAL;

    for (uint32_t logical = 0; logical < blocks; logical++) {
        uint32_t physical;
        uint32_t off = 0;
        int rc;

        rc = inode_map(st, dir, logical, &physical);
        if (rc != 0)
            return rc;
        rc = read_block(st, physical, st->scratch);
        if (rc != 0)
            return rc;

        while (off + JEXFS3_DIRENT_MIN <= JEXFS3_BLOCK_SIZE) {
            const struct jexfs3_dirent *de =
                (const struct jexfs3_dirent *)(st->scratch + off);

            if (de->rec_len < JEXFS3_DIRENT_MIN ||
                off + de->rec_len > JEXFS3_BLOCK_SIZE)
                return -EINVAL;
            if (de->inode != 0) {
                int is_dot;

                if (de->name_len == 0)
                    return -EINVAL;
                is_dot = de->name_len == 1 && de->name[0] == '.';
                if (!is_dot &&
                    !(de->name_len == 2 && de->name[0] == '.' &&
                      de->name[1] == '.'))
                    return -ENOTEMPTY;
            } else if (de->name_len != 0 || de->file_type != 0) {
                return -EINVAL;
            }
            off += de->rec_len;
        }
        if (off != JEXFS3_BLOCK_SIZE)
            return -EINVAL;
    }
    return 0;
}

/*
 * dir_grow - append one data block holding a single new entry.
 *
 * A directory never moves existing entries, so growth appends a block and
 * lets that block's first dirent cover it end to end.  The block is
 * written and flushed before the inode that maps it is logged, so a crash
 * before the commit leaves the old directory and an unreferenced free
 * block behind.
 *
 * Only inline extents are handled.  A tail that is physically contiguous
 * with the new block is extended in place; otherwise a new inline extent
 * is added while the four slots last.  `mkjexfs3` always writes a
 * directory as one inline extent, and extending a contiguous tail keeps
 * it that way.  A fifth non-contiguous run needs the phase-3 extent tree
 * and fails with -ENOSPC until then.
 */
static int dir_grow(struct write_state *st, struct jexfs3_inode *dir,
                    const char *name, uint32_t child, uint8_t file_type,
                    struct dir_slot *slot, uint8_t **image_out)
{
    struct jexfs3_extent *last;
    struct jexfs3_dirent *de;
    uint32_t name_len = (uint32_t)strlen(name);
    uint8_t *image;
    uint32_t block;
    uint32_t logical;
    int rc;

    if (dir->extent_depth != 0 || dir->extent_count == 0 ||
        dir->extent_count > JEXFS3_INLINE_EXTENTS)
        return -ENOSPC;

    logical = (uint32_t)blocks_for_size(dir->size);
    last = &dir->inline_extents[dir->extent_count - 1];
    if ((uint64_t)last->logical + last->length != logical)
        return -EINVAL;

    rc = alloc_run(st, 1, &block);
    if (rc != 0)
        return rc;

    if (!((uint64_t)last->physical + last->length == block &&
          last->length < MAX_EXTENT_BLOCKS) &&
        dir->extent_count >= JEXFS3_INLINE_EXTENTS)
        return -ENOSPC;

    image = (uint8_t *)st->io->alloc(JEXFS3_BLOCK_SIZE);
    if (!image)
        return -ENOMEM;
    memset(image, 0, JEXFS3_BLOCK_SIZE);
    de = (struct jexfs3_dirent *)image;
    de->inode = child;
    de->rec_len = JEXFS3_BLOCK_SIZE;
    de->name_len = (uint8_t)name_len;
    de->file_type = file_type;
    memcpy(de->name, name, name_len);

    rc = write_data(st, image, JEXFS3_BLOCK_SIZE, block, 1);
    if (rc != 0) {
        st->io->free(image);
        return rc;
    }
    rc = claim_new_blocks(st, block, 1);
    if (rc != 0) {
        st->io->free(image);
        return rc;
    }

    if ((uint64_t)last->physical + last->length == block &&
        last->length < MAX_EXTENT_BLOCKS) {
        last->length += 1;
    } else {
        struct jexfs3_extent *next =
            &dir->inline_extents[dir->extent_count];

        next->logical = logical;
        next->physical = block;
        next->length = 1;
        next->flags = 0;
        dir->extent_count += 1;
    }
    dir->size += JEXFS3_BLOCK_SIZE;
    dir->blocks += 1;

    memset(slot, 0, sizeof(*slot));
    slot->split_block = block;
    slot->split_len = JEXFS3_BLOCK_SIZE;
    slot->has_slot = 1;
    *image_out = image;
    return 0;
}

/*
 * dir_crc - crc over the directory's full data, with one staged block.
 *
 * The edited block is not on disk yet, so it is substituted while the
 * remaining blocks are read normally.  The inode's data_crc covers the
 * whole directory, padding included.
 */
static int dir_crc(struct write_state *st, const struct jexfs3_inode *dir,
                   uint32_t edited_block, const uint8_t *edited,
                   uint32_t *crc_out)
{
    uint32_t blocks = inode_data_blocks(dir);
    uint32_t crc = 0;

    for (uint32_t logical = 0; logical < blocks; logical++) {
        uint32_t physical;
        int rc;

        rc = inode_map(st, dir, logical, &physical);
        if (rc != 0)
            return rc;
        /* A rename can touch two blocks of one directory in a single
         * transaction.  Staged images hold the earlier edits; the explicit
         * override covers a newly appended block, which is written straight
         * to the device rather than staged. */
        if (physical == edited_block) {
            crc = jexfs3_crc32c(crc, edited, JEXFS3_BLOCK_SIZE);
        } else {
            const uint8_t *view = bitmap_view(st, physical);

            if (!view) {
                rc = read_block(st, physical, st->scratch);
                if (rc != 0)
                    return rc;
                view = st->scratch;
            }
            crc = jexfs3_crc32c(crc, view, JEXFS3_BLOCK_SIZE);
        }
    }
    *crc_out = crc;
    return 0;
}

/* Update a directory's data crc and generation in its staged record. */
static int update_dir_record(struct write_state *st, uint32_t dir_inode,
                             const struct jexfs3_inode *dir,
                             uint32_t edited_block, const uint8_t *edited)
{
    struct jexfs3_inode *record;
    uint32_t crc;
    int rc;

    rc = dir_crc(st, dir, edited_block, edited, &crc);
    if (rc != 0)
        return rc;
    rc = stage_inode_record(st, dir_inode, &record);
    if (rc != 0)
        return rc;
    if (jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                          JEXFS3_INODE_CHECKSUM_OFF) != record->checksum)
        return -EINVAL;
    /* The caller's copy is the authority for a grown directory; for an
     * entry-only change these fields are unchanged and this is a no-op. */
    record->size = dir->size;
    record->blocks = dir->blocks;
    record->extent_depth = dir->extent_depth;
    record->extent_root = dir->extent_root;
    record->extent_count = dir->extent_count;
    memcpy(record->inline_extents, dir->inline_extents,
           sizeof(record->inline_extents));

    /* A hash index describes a fixed dirent layout.  Any entry change
     * invalidates it, so drop the index and release its block rather than
     * trying to maintain it incrementally.  Lookups fall back to the
     * linear dirent chain, which is always correct. */
    if (record->dir_hash_root != 0) {
        if (record->dir_hash_root < st->sb->first_data_block ||
            record->dir_hash_root >= st->sb->backup_block)
            return -EINVAL;
        rc = bitmap_stage_change(st, record->dir_hash_root, 0);
        if (rc != 0)
            return rc;
        if (record->blocks > 0)
            record->blocks -= 1;
        record->dir_hash_root = 0;
        record->dir_hash_count = 0;
    }

    record->data_crc = crc;
    record->generation += 1u;
    record->checksum = jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                                         JEXFS3_INODE_CHECKSUM_OFF);
    return 0;
}

/*
 * adjust_dir_links - add delta to a staged directory's link count.
 *
 * A directory's links are 2 (itself and the "." entry) plus one per
 * subdirectory, so creating a child directory adds one and removing one
 * subtracts one.  The checksum is refreshed here; update_dir_record may
 * still stage the same record and only touch crc and generation.
 */
static int adjust_dir_links(struct write_state *st, uint32_t dir_inode,
                            int delta)
{
    struct jexfs3_inode *record;
    uint32_t links;
    int rc;

    rc = stage_inode_record(st, dir_inode, &record);
    if (rc != 0)
        return rc;
    if (jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                          JEXFS3_INODE_CHECKSUM_OFF) != record->checksum)
        return -EINVAL;

    links = record->links;
    if (delta > 0) {
        if (links + (uint32_t)delta > 0xFFFFu)
            return -EINVAL;
        links += (uint32_t)delta;
    } else {
        if (links < (uint32_t)(-delta))
            return -EINVAL;
        links -= (uint32_t)(-delta);
    }

    record->links = (uint16_t)links;
    record->checksum = jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                                         JEXFS3_INODE_CHECKSUM_OFF);
    return 0;
}

/*
 * adjust_nondir_links - add delta to a staged file or symlink link count.
 *
 * A hard link is just another dirent naming the inode; the record keeps
 * the count so unlink knows when the last name is gone.  The staged copy
 * is the authority, and its checksum is refreshed in place so a later
 * update to the same block does not have to know about this change.
 */
static int adjust_nondir_links(struct write_state *st, uint32_t inode_index,
                               int delta)
{
    struct jexfs3_inode *record;
    uint32_t links;
    int rc;

    rc = stage_inode_record(st, inode_index, &record);
    if (rc != 0)
        return rc;
    if (jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                          JEXFS3_INODE_CHECKSUM_OFF) != record->checksum)
        return -EINVAL;
    if ((record->mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_DIR)
        return -EISDIR;

    links = record->links;
    if (delta > 0) {
        if (links + (uint32_t)delta > 0xFFFFu)
            return -EMLINK;
        links += (uint32_t)delta;
    } else {
        if (links < (uint32_t)(-delta))
            return -EINVAL;
        links -= (uint32_t)(-delta);
    }

    record->links = (uint16_t)links;
    record->generation += 1u;
    record->checksum = jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                                         JEXFS3_INODE_CHECKSUM_OFF);
    return 0;
}

/* Load a directory inode, checking that it is allocated and a directory. */
static int load_dir_inode(struct write_state *st, uint32_t index,
                          struct jexfs3_inode *out)
{
    uint64_t byte_off = (uint64_t)index * JEXFS3_INODE_SIZE;
    uint32_t block = st->sb->inode_table_start +
                     (uint32_t)(byte_off >> JEXFS3_BLOCK_SHIFT);
    uint32_t within = (uint32_t)(byte_off & JEXFS3_BLOCK_MASK);
    uint32_t map_block = st->sb->inode_bitmap_start +
                         index / BITMAP_BITS;
    uint32_t bit = index % BITMAP_BITS;
    int used;
    int rc;

    if (index >= st->sb->inode_count)
        return -EINVAL;
    rc = read_block(st, map_block, st->scratch);
    if (rc != 0)
        return rc;
    used = (st->scratch[bit / 8u] >> (bit % 8u)) & 1u;
    if (!used)
        return -ENOENT;

    rc = read_block(st, block, st->scratch);
    if (rc != 0)
        return rc;
    memcpy(out, st->scratch + within, JEXFS3_INODE_SIZE);
    if (jexfs3_crc_zeroed(out, JEXFS3_INODE_SIZE,
                          JEXFS3_INODE_CHECKSUM_OFF) != out->checksum)
        return -EINVAL;
    if ((out->mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR)
        return -ENOTDIR;
    return 0;
}

/*
 * Load a non-directory inode without staging its record.
 *
 * Both regular files and symlinks are addressed this way; callers that
 * only accept regular file data check the mode themselves.
 */
static int load_nondir_inode(struct write_state *st, uint32_t index,
                             struct jexfs3_inode *out)
{
    uint64_t byte_off = (uint64_t)index * JEXFS3_INODE_SIZE;
    uint32_t block = st->sb->inode_table_start +
                     (uint32_t)(byte_off >> JEXFS3_BLOCK_SHIFT);
    uint32_t within = (uint32_t)(byte_off & JEXFS3_BLOCK_MASK);
    uint32_t map_block = st->sb->inode_bitmap_start + index / BITMAP_BITS;
    uint32_t bit = index % BITMAP_BITS;
    int used;
    int rc;

    if (index >= st->sb->inode_count)
        return -EINVAL;
    rc = read_block(st, map_block, st->scratch);
    if (rc != 0)
        return rc;
    used = (st->scratch[bit / 8u] >> (bit % 8u)) & 1u;
    if (!used)
        return -EINVAL;

    rc = read_block(st, block, st->scratch);
    if (rc != 0)
        return rc;
    memcpy(out, st->scratch + within, JEXFS3_INODE_SIZE);
    if (jexfs3_crc_zeroed(out, JEXFS3_INODE_SIZE,
                          JEXFS3_INODE_CHECKSUM_OFF) != out->checksum)
        return -EINVAL;
    if ((out->mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_DIR)
        return -EISDIR;
    return 0;
}

static int check_name(const char *name)
{
    size_t len;

    if (!name)
        return -EINVAL;
    len = strlen(name);
    if (len == 0 || len > JEXFS3_NAME_MAX)
        return -ENAMETOOLONG;
    if (strchr(name, '/'))
        return -EINVAL;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;
    return 0;
}

static int commit_metadata(struct write_state *st)
{
    uint32_t targets[JEXFS3_JOURNAL_MAX_TXN];
    const uint8_t *data[JEXFS3_JOURNAL_MAX_TXN];
    struct jexfs3_journal_io jio;
    uint32_t i;
    int rc;

    jio.read_block = st->io->read_block;
    jio.write_block = st->io->write_block;
    jio.flush = st->io->flush;
    jio.ctx = st->io->ctx;

    for (i = 0; i < st->staged_count; i++) {
        targets[i] = st->staged[i].block;
        data[i] = st->staged[i].image;
    }

    rc = jexfs3_journal_write(st->sb, &jio, targets, data,
                              st->staged_count);
    if (rc != 0)
        return rc;
    return jexfs3_journal_replay(st->sb, &jio, NULL);
}

static void release_state(struct write_state *st)
{
    uint32_t i;

    for (i = 0; i < st->staged_count; i++)
        st->io->free(st->staged[i].image);
    if (st->scratch)
        st->io->free(st->scratch);
    if (st->leaf)
        st->io->free(st->leaf);
    if (st->root)
        st->io->free(st->root);
}

/* read_dirent - copy one dirent out of a device or staged data block. */
static int read_dirent(struct write_state *st, const struct dir_slot *slot,
                       struct jexfs3_dirent *out)
{
    const uint8_t *view = bitmap_view(st, slot->entry_block);
    uint8_t *image;
    int rc;

    if (view) {
        memcpy(out, view + slot->entry_off, sizeof(*out));
        return 0;
    }
    image = (uint8_t *)st->io->alloc(JEXFS3_BLOCK_SIZE);
    if (!image)
        return -ENOMEM;
    rc = read_block(st, slot->entry_block, image);
    if (rc == 0)
        memcpy(out, image + slot->entry_off, sizeof(*out));
    st->io->free(image);
    return rc;
}

/* dir_parent_of - follow a directory's ".." entry one level up. */
static int dir_parent_of(struct write_state *st, uint32_t dir_inode,
                         uint32_t *parent_out)
{
    struct jexfs3_inode dir;
    struct dir_slot slot;
    struct jexfs3_dirent de;
    uint32_t need = (JEXFS3_DIRENT_MIN + 2u + 3u) & ~3u;
    int rc;

    rc = load_dir_inode(st, dir_inode, &dir);
    if (rc != 0)
        return rc;
    rc = load_inode_extents(st, &dir, st->leaf);
    if (rc != 0)
        return rc;
    rc = dir_scan(st, &dir, "..", need, &slot);
    if (rc != 0)
        return rc;
    if (slot.found_inode == 0)
        return -EINVAL;
    rc = read_dirent(st, &slot, &de);
    if (rc != 0)
        return rc;
    *parent_out = de.inode;
    return 0;
}

/* rename_would_cycle - reject moving a directory below itself. */
static int rename_would_cycle(struct write_state *st, uint32_t child,
                              uint32_t new_parent)
{
    uint32_t current = new_parent;
    int rc;

    for (unsigned i = 0; i < 64; i++) {
        if (current == child)
            return 1;
        if (current == st->sb->root_inode)
            return 0;
        rc = dir_parent_of(st, current, &current);
        if (rc != 0)
            return 1;
    }
    return 1;
}

/* dirent_len - aligned dirent size needed for a name. */
static uint32_t dirent_len(const char *name)
{
    return (JEXFS3_DIRENT_MIN + (uint32_t)strlen(name) + 3u) & ~3u;
}

int jexfs3_image_replace_file(const struct jexfs3_superblock *sb,
                        const struct jexfs3_write_io *io,
                        uint32_t inode_index,
                        const void *data, uint64_t size)
{
    struct write_state st;
    struct jexfs3_inode old;
    struct jexfs3_inode *record;
    uint32_t new_blocks;
    uint32_t new_start = 0;
    uint32_t crc;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    if (!data && size != 0)
        return -EINVAL;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (inode_index >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_table_blocks == 0 || sb->block_bitmap_blocks == 0)
        return -EINVAL;
    if (size > (uint64_t)sb->total_blocks * JEXFS3_BLOCK_SIZE)
        return -EFBIG;

    new_blocks = (uint32_t)blocks_for_size(size);
    if (new_blocks > JEXFS3_INLINE_EXTENTS * MAX_EXTENT_BLOCKS)
        return -EFBIG;

    memset(&st, 0, sizeof(st));
    st.sb = sb;
    st.io = io;

    st.scratch = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    st.leaf = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    st.root = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    if (!st.scratch || !st.leaf || !st.root) {
        rc = -ENOMEM;
        goto out;
    }

    rc = stage_inode_record(&st, inode_index, &record);
    if (rc != 0)
        goto out;
    memcpy(&old, record, sizeof(old));
    if (jexfs3_crc_zeroed(&old, JEXFS3_INODE_SIZE,
                          JEXFS3_INODE_CHECKSUM_OFF) != old.checksum) {
        rc = -EINVAL;
        goto out;
    }
    if ((old.mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_DIR) {
        rc = -EISDIR;
        goto out;
    }
    if ((old.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_FILE) {
        rc = -EINVAL;
        goto out;
    }

    rc = load_inode_extents(&st, &old, st.leaf);
    if (rc != 0)
        goto out;
    rc = check_old_blocks_used(&st, &old, st.leaf);
    if (rc != 0)
        goto out;

    rc = alloc_run(&st, new_blocks, &new_start);
    if (rc != 0)
        goto out;
    rc = claim_new_blocks(&st, new_start, new_blocks);
    if (rc != 0)
        goto out;
    rc = release_old_blocks(&st, &old, st.leaf);
    if (rc != 0)
        goto out;

    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }

    crc = data_crc((const uint8_t *)data, size);
    rc = rewrite_inode_record(record, &old, size, new_start, new_blocks, crc);
    if (rc != 0)
        goto out;

    rc = write_data(&st, (const uint8_t *)data, size, new_start, new_blocks);
    if (rc != 0)
        goto out;
    rc = commit_metadata(&st);

out:
    release_state(&st);
    return rc;
}

/*
 * read_file_data - copy a file's bytes through its extent list.
 *
 * st->leaf must already hold the inode's extent leaf (when it has one);
 * load_inode_extents() fills it and inode_map() reads it.
 */
static int read_file_data(struct write_state *st,
                          const struct jexfs3_inode *inode,
                          uint8_t *buf, uint64_t size)
{
    uint32_t blocks = (uint32_t)blocks_for_size(size);
    uint32_t i;

    for (i = 0; i < blocks; i++) {
        uint64_t offset = (uint64_t)i * JEXFS3_BLOCK_SIZE;
        uint64_t left = size - offset;
        uint32_t chunk = left > JEXFS3_BLOCK_SIZE
                         ? JEXFS3_BLOCK_SIZE : (uint32_t)left;
        uint32_t physical;
        int rc;

        rc = inode_map(st, inode, i, &physical);
        if (rc != 0)
            return rc;
        rc = read_block(st, physical, st->scratch);
        if (rc != 0)
            return rc;
        memcpy(buf + offset, st->scratch, chunk);
    }
    return 0;
}

int jexfs3_image_write_file(const struct jexfs3_superblock *sb,
                            const struct jexfs3_write_io *io,
                            uint32_t inode_index,
                            const void *data, uint64_t size, uint64_t offset)
{
    struct write_state st;
    struct jexfs3_inode old;
    uint8_t *image = NULL;
    uint64_t new_size;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    if (!data && size != 0)
        return -EINVAL;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (inode_index >= sb->inode_count)
        return -EINVAL;
    if (offset > UINT64_MAX - size)
        return -EFBIG;
    if (offset + size > (uint64_t)sb->total_blocks * JEXFS3_BLOCK_SIZE)
        return -EFBIG;

    memset(&st, 0, sizeof(st));
    st.sb = sb;
    st.io = io;
    st.scratch = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    st.leaf = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    st.root = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    if (!st.scratch || !st.leaf || !st.root) {
        rc = -ENOMEM;
        goto out;
    }

    rc = load_nondir_inode(&st, inode_index, &old);
    if (rc != 0)
        goto out;
    if (size == 0) {
        rc = 0;
        goto out;
    }

    rc = load_inode_extents(&st, &old, st.leaf);
    if (rc != 0)
        goto out;

    /* A write never shrinks a file: bytes past the new range stay.  An
     * offset beyond EOF is a hole, which the format cannot represent, so
     * the gap is materialised as zeroes. */
    new_size = offset + size;
    if (new_size < old.size)
        new_size = old.size;

    image = (uint8_t *)io->alloc((size_t)new_size);
    if (!image) {
        rc = -ENOMEM;
        goto out;
    }
    memset(image, 0, (size_t)new_size);
    rc = read_file_data(&st, &old, image, old.size);
    if (rc != 0)
        goto out;
    memcpy(image + offset, data, (size_t)size);

    rc = jexfs3_image_replace_file(sb, io, inode_index, image, new_size);

out:
    release_state(&st);
    if (image)
        io->free(image);
    return rc;
}

/* Allocate the shared scratch buffers and zero the write state. */
static int init_write_state(struct write_state *st,
                            const struct jexfs3_superblock *sb,
                            const struct jexfs3_write_io *io)
{
    memset(st, 0, sizeof(*st));
    st->sb = sb;
    st->io = io;
    st->scratch = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    st->leaf = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    st->root = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    if (!st->scratch || !st->leaf || !st->root)
        return -ENOMEM;
    return 0;
}

int jexfs3_image_truncate_file(const struct jexfs3_superblock *sb,
                               const struct jexfs3_write_io *io,
                               uint32_t inode_index, uint64_t size)
{
    struct write_state st;
    struct jexfs3_inode old;
    uint8_t *image = NULL;
    uint64_t keep;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (inode_index >= sb->inode_count)
        return -EINVAL;
    if (size > (uint64_t)sb->total_blocks * JEXFS3_BLOCK_SIZE)
        return -EFBIG;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        return rc;

    rc = load_nondir_inode(&st, inode_index, &old);
    if (rc != 0)
        goto out;

    if (size == 0) {
        rc = jexfs3_image_replace_file(sb, io, inode_index, NULL, 0);
        goto out;
    }

    image = (uint8_t *)io->alloc((size_t)size);
    if (!image) {
        rc = -ENOMEM;
        goto out;
    }
    memset(image, 0, (size_t)size);

    keep = old.size < size ? old.size : size;
    if (keep) {
        rc = load_inode_extents(&st, &old, st.leaf);
        if (rc != 0)
            goto out;
        rc = read_file_data(&st, &old, image, keep);
        if (rc != 0)
            goto out;
    }

    rc = jexfs3_image_replace_file(sb, io, inode_index, image, size);

out:
    release_state(&st);
    if (image)
        io->free(image);
    return rc;
}

int jexfs3_image_create_file(const struct jexfs3_superblock *sb,
                             const struct jexfs3_write_io *io,
                             uint32_t parent_inode, const char *name,
                             uint32_t *inode_out)
{
    struct write_state st;
    struct jexfs3_inode dir;
    struct jexfs3_inode *record;
    struct dir_slot slot;
    uint8_t *dir_image = NULL;
    uint32_t need;
    uint32_t new_inode;
    int grown = 0;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    rc = check_name(name);
    if (rc != 0)
        return rc;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (parent_inode >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_bitmap_blocks == 0 || sb->inode_table_blocks == 0 ||
        sb->block_bitmap_blocks == 0)
        return -EINVAL;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        goto out;

    rc = load_dir_inode(&st, parent_inode, &dir);
    if (rc != 0)
        goto out;
    rc = load_inode_extents(&st, &dir, st.leaf);
    if (rc != 0)
        goto out;

    need = (JEXFS3_DIRENT_MIN + (uint32_t)strlen(name) + 3u) & ~3u;
    rc = dir_scan(&st, &dir, name, need, &slot);
    if (rc != 0)
        goto out;
    if (slot.found_inode != 0) {
        rc = -EEXIST;
        goto out;
    }
    rc = inode_bitmap_first_free(&st, &new_inode);
    if (rc != 0)
        goto out;
    if (!slot.has_slot) {
        rc = dir_grow(&st, &dir, name, new_inode, JEXFS3_DIRENT_FILE,
                      &slot, &dir_image);
        if (rc != 0)
            goto out;
        grown = 1;
    }
    rc = inode_bitmap_stage(&st, new_inode, 1);
    if (rc != 0)
        goto out;

    rc = stage_inode_record(&st, new_inode, &record);
    if (rc != 0)
        goto out;
    memset(record, 0, JEXFS3_INODE_SIZE);
    record->mode = (uint16_t)(JEXFS3_TYPE_FILE | JEXFS3_IRUSR |
                              JEXFS3_IWUSR | JEXFS3_IRGRP | JEXFS3_IROTH);
    record->links = 1;
    record->generation = 1;
    record->data_crc = jexfs3_crc32c(0, NULL, 0);
    record->checksum = jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                                         JEXFS3_INODE_CHECKSUM_OFF);

    if (!grown) {
        rc = dir_add_entry(&st, &slot, new_inode, name, JEXFS3_DIRENT_FILE);
        if (rc != 0)
            goto out;
        rc = stage_block(&st, slot.split_block, &dir_image);
        if (rc != 0)
            goto out;
    }
    rc = update_dir_record(&st, parent_inode, &dir, slot.split_block,
                           dir_image);
    if (rc != 0)
        goto out;

    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }
    rc = commit_metadata(&st);
    if (rc == 0 && inode_out)
        *inode_out = new_inode;

out:
    release_state(&st);
    if (grown)
        io->free(dir_image);
    return rc;
}

/*
 * jexfs3_image_symlink - create a symbolic link holding a target string.
 *
 * The target is stored as ordinary inode data.  That reuses the extent
 * map, data crc and ordered-write rule, so a symlink needs no special
 * reader; only the mode and the dirent type tell it apart from a file.
 * Targets are capped at JEXFS3_SYMLINK_MAX_BYTES because path resolution
 * keeps an expanded path in one buffer of that size.
 */
int jexfs3_image_symlink(const struct jexfs3_superblock *sb,
                         const struct jexfs3_write_io *io,
                         uint32_t parent_inode, const char *name,
                         const char *target, uint32_t target_len,
                         uint32_t *inode_out)
{
    struct write_state st;
    struct jexfs3_inode dir;
    struct jexfs3_inode *record;
    struct dir_slot slot;
    uint8_t *dir_image = NULL;
    uint32_t need;
    uint32_t new_inode;
    uint32_t data_start = 0;
    uint32_t data_blocks;
    uint32_t crc;
    int grown = 0;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    rc = check_name(name);
    if (rc != 0)
        return rc;
    if (!target || target_len == 0)
        return -EINVAL;
    if (target_len > JEXFS3_SYMLINK_MAX_BYTES)
        return -ENAMETOOLONG;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (parent_inode >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_bitmap_blocks == 0 || sb->inode_table_blocks == 0 ||
        sb->block_bitmap_blocks == 0)
        return -EINVAL;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        goto out;

    rc = load_dir_inode(&st, parent_inode, &dir);
    if (rc != 0)
        goto out;
    rc = load_inode_extents(&st, &dir, st.leaf);
    if (rc != 0)
        goto out;

    need = dirent_len(name);
    rc = dir_scan(&st, &dir, name, need, &slot);
    if (rc != 0)
        goto out;
    if (slot.found_inode != 0) {
        rc = -EEXIST;
        goto out;
    }

    rc = inode_bitmap_first_free(&st, &new_inode);
    if (rc != 0)
        goto out;
    if (!slot.has_slot) {
        rc = dir_grow(&st, &dir, name, new_inode, JEXFS3_DIRENT_LINK,
                      &slot, &dir_image);
        if (rc != 0)
            goto out;
        grown = 1;
    }

    data_blocks = (uint32_t)blocks_for_size(target_len);
    rc = alloc_run(&st, data_blocks, &data_start);
    if (rc != 0)
        goto out;

    /* Ordered data: the target is durable before the inode names it. */
    rc = write_data(&st, (const uint8_t *)target, target_len, data_start,
                    data_blocks);
    if (rc != 0)
        goto out;

    rc = inode_bitmap_stage(&st, new_inode, 1);
    if (rc != 0)
        goto out;
    rc = claim_new_blocks(&st, data_start, data_blocks);
    if (rc != 0)
        goto out;

    crc = data_crc((const uint8_t *)target, target_len);
    rc = stage_inode_record(&st, new_inode, &record);
    if (rc != 0)
        goto out;
    memset(record, 0, JEXFS3_INODE_SIZE);
    record->mode = (uint16_t)(JEXFS3_TYPE_LINK | JEXFS3_IRUSR |
                              JEXFS3_IWUSR | JEXFS3_IXUSR |
                              JEXFS3_IRGRP | JEXFS3_IXGRP |
                              JEXFS3_IROTH | JEXFS3_IXOTH);
    record->links = 1;
    record->generation = 1;
    record->size = target_len;
    record->blocks = data_blocks;
    record->data_crc = crc;
    build_inline_extents(record, data_start, data_blocks);
    record->checksum = jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                                         JEXFS3_INODE_CHECKSUM_OFF);

    if (!grown) {
        rc = dir_add_entry(&st, &slot, new_inode, name,
                           JEXFS3_DIRENT_LINK);
        if (rc != 0)
            goto out;
        rc = stage_block(&st, slot.split_block, &dir_image);
        if (rc != 0)
            goto out;
    }
    rc = update_dir_record(&st, parent_inode, &dir, slot.split_block,
                           dir_image);
    if (rc != 0)
        goto out;

    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }
    rc = commit_metadata(&st);
    if (rc == 0 && inode_out)
        *inode_out = new_inode;

out:
    release_state(&st);
    if (grown)
        io->free(dir_image);
    return rc;
}

int jexfs3_image_unlink_file(const struct jexfs3_superblock *sb,
                             const struct jexfs3_write_io *io,
                             uint32_t parent_inode, const char *name)
{
    struct write_state st;
    struct jexfs3_inode dir;
    struct jexfs3_inode victim;
    struct dir_slot slot;
    uint8_t *dir_image;
    uint32_t need;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    rc = check_name(name);
    if (rc != 0)
        return rc;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (parent_inode >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_bitmap_blocks == 0 || sb->inode_table_blocks == 0 ||
        sb->block_bitmap_blocks == 0)
        return -EINVAL;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        goto out;

    rc = load_dir_inode(&st, parent_inode, &dir);
    if (rc != 0)
        goto out;
    rc = load_inode_extents(&st, &dir, st.leaf);
    if (rc != 0)
        goto out;

    need = (JEXFS3_DIRENT_MIN + (uint32_t)strlen(name) + 3u) & ~3u;
    rc = dir_scan(&st, &dir, name, need, &slot);
    if (rc != 0)
        goto out;
    if (slot.found_inode == 0) {
        rc = -ENOENT;
        goto out;
    }

    rc = load_nondir_inode(&st, slot.found_inode, &victim);
    if (rc != 0)
        goto out;

    rc = dir_remove_entry(&st, &slot);
    if (rc != 0)
        goto out;
    rc = stage_block(&st, slot.entry_block, &dir_image);
    if (rc != 0)
        goto out;
    rc = update_dir_record(&st, parent_inode, &dir, slot.entry_block,
                           dir_image);
    if (rc != 0)
        goto out;

    /* A name is only one reference.  Until the count reaches zero the
     * data, extents and inode bit all belong to the surviving names, so
     * the transaction is just the removed dirent and the lower count. */
    if (victim.links > 1) {
        rc = adjust_nondir_links(&st, slot.found_inode, -1);
        if (rc != 0)
            goto out;
    } else {
        if (victim.links == 0) {
            rc = -EINVAL;
            goto out;
        }

        /* The parent map is no longer needed, so the leaf buffer is free. */
        rc = load_inode_extents(&st, &victim, st.leaf);
        if (rc != 0)
            goto out;
        rc = check_old_blocks_used(&st, &victim, st.leaf);
        if (rc != 0)
            goto out;
        rc = release_old_blocks(&st, &victim, st.leaf);
        if (rc != 0)
            goto out;
        rc = inode_bitmap_stage(&st, slot.found_inode, 0);
        if (rc != 0)
            goto out;
    }

    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }
    rc = commit_metadata(&st);

out:
    release_state(&st);
    return rc;
}

int jexfs3_image_link(const struct jexfs3_superblock *sb,
                      const struct jexfs3_write_io *io,
                      uint32_t parent_inode, const char *name,
                      uint32_t target_inode)
{
    struct write_state st;
    struct jexfs3_inode dir;
    struct jexfs3_inode target;
    struct dir_slot slot;
    uint8_t *dir_image = NULL;
    uint8_t dirent_type;
    uint32_t need;
    int grown = 0;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    rc = check_name(name);
    if (rc != 0)
        return rc;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (parent_inode >= sb->inode_count || target_inode >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_bitmap_blocks == 0 || sb->inode_table_blocks == 0 ||
        sb->block_bitmap_blocks == 0)
        return -EINVAL;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        goto out;

    rc = load_dir_inode(&st, parent_inode, &dir);
    if (rc != 0)
        goto out;
    rc = load_inode_extents(&st, &dir, st.leaf);
    if (rc != 0)
        goto out;

    need = (JEXFS3_DIRENT_MIN + (uint32_t)strlen(name) + 3u) & ~3u;
    rc = dir_scan(&st, &dir, name, need, &slot);
    if (rc != 0)
        goto out;
    if (slot.found_inode != 0) {
        rc = -EEXIST;
        goto out;
    }

    rc = load_nondir_inode(&st, target_inode, &target);
    if (rc != 0)
        goto out;
    if (target.links == 0 || target.links == 0xFFFFu) {
        rc = target.links == 0 ? -EINVAL : -EMLINK;
        goto out;
    }
    dirent_type = (target.mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_LINK
                  ? JEXFS3_DIRENT_LINK : JEXFS3_DIRENT_FILE;

    if (!slot.has_slot) {
        rc = dir_grow(&st, &dir, name, target_inode, dirent_type,
                      &slot, &dir_image);
        if (rc != 0)
            goto out;
        grown = 1;
    }

    /* Count the new name before the dirent that relies on it becomes
     * visible; both edits commit together, so neither can be seen alone. */
    rc = adjust_nondir_links(&st, target_inode, 1);
    if (rc != 0)
        goto out;

    if (!grown) {
        rc = dir_add_entry(&st, &slot, target_inode, name, dirent_type);
        if (rc != 0)
            goto out;
        rc = stage_block(&st, slot.split_block, &dir_image);
        if (rc != 0)
            goto out;
    }
    rc = update_dir_record(&st, parent_inode, &dir, slot.split_block,
                           dir_image);
    if (rc != 0)
        goto out;

    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }
    rc = commit_metadata(&st);

out:
    release_state(&st);
    if (grown)
        io->free(dir_image);
    return rc;
}

int jexfs3_image_create_dir(const struct jexfs3_superblock *sb,
                            const struct jexfs3_write_io *io,
                            uint32_t parent_inode, const char *name,
                            uint32_t *inode_out)
{
    struct write_state st;
    struct jexfs3_inode dir;
    struct jexfs3_inode *record;
    struct dir_slot slot;
    struct jexfs3_dirent *dot;
    struct jexfs3_dirent *dotdot;
    uint8_t *dir_block = NULL;
    uint8_t *dir_image = NULL;
    uint32_t need;
    uint32_t new_inode;
    uint32_t data_block;
    uint32_t data_crc;
    uint32_t dot_len;
    int grown = 0;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    rc = check_name(name);
    if (rc != 0)
        return rc;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (parent_inode >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_bitmap_blocks == 0 || sb->inode_table_blocks == 0 ||
        sb->block_bitmap_blocks == 0)
        return -EINVAL;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        goto out;

    rc = load_dir_inode(&st, parent_inode, &dir);
    if (rc != 0)
        goto out;
    rc = load_inode_extents(&st, &dir, st.leaf);
    if (rc != 0)
        goto out;

    need = (JEXFS3_DIRENT_MIN + (uint32_t)strlen(name) + 3u) & ~3u;
    rc = dir_scan(&st, &dir, name, need, &slot);
    if (rc != 0)
        goto out;
    if (slot.found_inode != 0) {
        rc = -EEXIST;
        goto out;
    }

    rc = inode_bitmap_first_free(&st, &new_inode);
    if (rc != 0)
        goto out;
    if (!slot.has_slot) {
        rc = dir_grow(&st, &dir, name, new_inode, JEXFS3_DIRENT_DIR,
                      &slot, &dir_image);
        if (rc != 0)
            goto out;
        grown = 1;
    }
    rc = alloc_run(&st, 1, &data_block);
    if (rc != 0)
        goto out;

    /* The new directory starts with "." and ".."; the ".." entry is
     * stretched to the block end, exactly as mkjexfs3 lays it out. */
    dir_block = (uint8_t *)io->alloc(JEXFS3_BLOCK_SIZE);
    if (!dir_block) {
        rc = -ENOMEM;
        goto out;
    }
    memset(dir_block, 0, JEXFS3_BLOCK_SIZE);
    dot_len = (JEXFS3_DIRENT_MIN + 1u + 3u) & ~3u;
    dot = (struct jexfs3_dirent *)dir_block;
    dot->inode = new_inode;
    dot->rec_len = (uint16_t)dot_len;
    dot->name_len = 1;
    dot->file_type = JEXFS3_DIRENT_DIR;
    dot->name[0] = '.';
    dotdot = (struct jexfs3_dirent *)(dir_block + dot_len);
    dotdot->inode = parent_inode;
    dotdot->rec_len = (uint16_t)(JEXFS3_BLOCK_SIZE - dot_len);
    dotdot->name_len = 2;
    dotdot->file_type = JEXFS3_DIRENT_DIR;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';
    data_crc = jexfs3_crc32c(0, dir_block, JEXFS3_BLOCK_SIZE);

    /* Ordered data: the block is durable before any inode names it. */
    rc = write_data(&st, dir_block, JEXFS3_BLOCK_SIZE, data_block, 1);
    if (rc != 0)
        goto out;

    rc = inode_bitmap_stage(&st, new_inode, 1);
    if (rc != 0)
        goto out;
    rc = claim_new_blocks(&st, data_block, 1);
    if (rc != 0)
        goto out;

    rc = stage_inode_record(&st, new_inode, &record);
    if (rc != 0)
        goto out;
    memset(record, 0, JEXFS3_INODE_SIZE);
    record->mode = (uint16_t)(JEXFS3_TYPE_DIR | JEXFS3_IRUSR |
                              JEXFS3_IWUSR | JEXFS3_IXUSR |
                              JEXFS3_IRGRP | JEXFS3_IXGRP |
                              JEXFS3_IROTH | JEXFS3_IXOTH);
    record->links = 2;
    record->generation = 1;
    record->size = JEXFS3_BLOCK_SIZE;
    record->blocks = 1;
    record->data_crc = data_crc;
    record->extent_count = 1;
    record->inline_extents[0].logical = 0;
    record->inline_extents[0].physical = data_block;
    record->inline_extents[0].length = 1;
    record->checksum = jexfs3_crc_zeroed(record, JEXFS3_INODE_SIZE,
                                         JEXFS3_INODE_CHECKSUM_OFF);

    if (!grown) {
        rc = dir_add_entry(&st, &slot, new_inode, name, JEXFS3_DIRENT_DIR);
        if (rc != 0)
            goto out;
        rc = stage_block(&st, slot.split_block, &dir_image);
        if (rc != 0)
            goto out;
    }
    rc = adjust_dir_links(&st, parent_inode, 1);
    if (rc != 0)
        goto out;
    rc = update_dir_record(&st, parent_inode, &dir, slot.split_block,
                           dir_image);
    if (rc != 0)
        goto out;

    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }
    rc = commit_metadata(&st);
    if (rc == 0 && inode_out)
        *inode_out = new_inode;

out:
    release_state(&st);
    if (dir_block)
        io->free(dir_block);
    if (grown)
        io->free(dir_image);
    return rc;
}

int jexfs3_image_unlink_dir(const struct jexfs3_superblock *sb,
                            const struct jexfs3_write_io *io,
                            uint32_t parent_inode, const char *name)
{
    struct write_state st;
    struct jexfs3_inode dir;
    struct jexfs3_inode victim;
    struct dir_slot slot;
    uint8_t *dir_image;
    uint32_t need;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    rc = check_name(name);
    if (rc != 0)
        return rc;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (parent_inode >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_bitmap_blocks == 0 || sb->inode_table_blocks == 0 ||
        sb->block_bitmap_blocks == 0)
        return -EINVAL;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        goto out;

    rc = load_dir_inode(&st, parent_inode, &dir);
    if (rc != 0)
        goto out;
    rc = load_inode_extents(&st, &dir, st.leaf);
    if (rc != 0)
        goto out;

    need = (JEXFS3_DIRENT_MIN + (uint32_t)strlen(name) + 3u) & ~3u;
    rc = dir_scan(&st, &dir, name, need, &slot);
    if (rc != 0)
        goto out;
    if (slot.found_inode == 0) {
        rc = -ENOENT;
        goto out;
    }

    rc = load_dir_inode(&st, slot.found_inode, &victim);
    if (rc != 0)
        goto out;
    if (victim.links < 2) {
        rc = -EINVAL;
        goto out;
    }
    if (victim.links != 2) {
        rc = -ENOTEMPTY;
        goto out;
    }
    rc = load_inode_extents(&st, &victim, st.leaf);
    if (rc != 0)
        goto out;
    rc = dir_is_empty(&st, &victim);
    if (rc != 0)
        goto out;

    /* The emptiness check used the victim's mapping, so restore the
     * parent's before any parent block or record is touched. */
    rc = load_inode_extents(&st, &dir, st.leaf);
    if (rc != 0)
        goto out;

    rc = dir_remove_entry(&st, &slot);
    if (rc != 0)
        goto out;
    rc = stage_block(&st, slot.entry_block, &dir_image);
    if (rc != 0)
        goto out;
    rc = adjust_dir_links(&st, parent_inode, -1);
    if (rc != 0)
        goto out;
    rc = update_dir_record(&st, parent_inode, &dir, slot.entry_block,
                           dir_image);
    if (rc != 0)
        goto out;

    /* Reload the victim's mapping: releasing its blocks walks the leaf. */
    rc = load_inode_extents(&st, &victim, st.leaf);
    if (rc != 0)
        goto out;
    rc = check_old_blocks_used(&st, &victim, st.leaf);
    if (rc != 0)
        goto out;
    rc = release_old_blocks(&st, &victim, st.leaf);
    if (rc != 0)
        goto out;
    rc = inode_bitmap_stage(&st, slot.found_inode, 0);
    if (rc != 0)
        goto out;

    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }
    rc = commit_metadata(&st);

out:
    release_state(&st);
    return rc;
}

/*
 * jexfs3_image_rename - move an entry between directories or rename it.
 *
 * The inode is unchanged, so no data blocks move: one transaction holds
 * the two dirent edits, the parent link counts and, for a directory, its
 * ".." entry.  An existing target name is refused with -EEXIST rather
 * than silently replacing it.  A rename that fits the current dirent in
 * the same directory is rewritten in place, so it cannot exhaust the
 * directory or consume a block.
 */
int jexfs3_image_rename(const struct jexfs3_superblock *sb,
                        const struct jexfs3_write_io *io,
                        uint32_t old_parent, const char *old_name,
                        uint32_t new_parent, const char *new_name)
{
    struct write_state st;
    struct jexfs3_inode old_dir;
    struct jexfs3_inode new_dir;
    struct jexfs3_inode child;
    struct jexfs3_inode child_dir;
    struct dir_slot old_slot;
    struct dir_slot new_slot;
    struct jexfs3_dirent *de;
    uint8_t *new_image = NULL;
    uint8_t *old_image = NULL;
    uint8_t *grown_image = NULL;
    uint32_t child_inode;
    uint8_t type;
    int is_dir;
    int same_dir;
    int grew = 0;
    int rc;

    if (!sb || !io || !io->read_block || !io->write_block ||
        !io->alloc || !io->free)
        return -EINVAL;
    rc = check_name(old_name);
    if (rc != 0)
        return rc;
    rc = check_name(new_name);
    if (rc != 0)
        return rc;
    if (sb->journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -ENOSYS;
    if (old_parent >= sb->inode_count || new_parent >= sb->inode_count)
        return -EINVAL;
    if (sb->inode_bitmap_blocks == 0 || sb->inode_table_blocks == 0 ||
        sb->block_bitmap_blocks == 0)
        return -EINVAL;

    same_dir = old_parent == new_parent;
    if (same_dir && strcmp(old_name, new_name) == 0)
        return 0;

    rc = init_write_state(&st, sb, io);
    if (rc != 0)
        return rc;

    rc = load_dir_inode(&st, old_parent, &old_dir);
    if (rc != 0)
        goto out;
    rc = load_inode_extents(&st, &old_dir, st.leaf);
    if (rc != 0)
        goto out;
    rc = dir_scan(&st, &old_dir, old_name, dirent_len(old_name), &old_slot);
    if (rc != 0)
        goto out;
    if (old_slot.found_inode == 0) {
        rc = -ENOENT;
        goto out;
    }
    child_inode = old_slot.found_inode;

    rc = load_dir_inode(&st, child_inode, &child);
    if (rc == 0) {
        is_dir = 1;
        type = JEXFS3_DIRENT_DIR;
    } else if (rc == -ENOTDIR) {
        rc = load_nondir_inode(&st, child_inode, &child);
        if (rc != 0)
            goto out;
        is_dir = 0;
        type = (child.mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_LINK
               ? JEXFS3_DIRENT_LINK : JEXFS3_DIRENT_FILE;
    } else {
        goto out;
    }

    if (is_dir && rename_would_cycle(&st, child_inode, new_parent)) {
        rc = -EINVAL;
        goto out;
    }

    if (same_dir) {
        rc = dir_scan(&st, &old_dir, new_name, dirent_len(new_name),
                      &new_slot);
        if (rc != 0)
            goto out;
        if (new_slot.found_inode != 0) {
            rc = -EEXIST;
            goto out;
        }
        if (new_slot.has_slot && dirent_len(new_name) <= old_slot.entry_len) {
            rc = stage_block(&st, old_slot.entry_block, &new_image);
            if (rc != 0)
                goto out;
            de = (struct jexfs3_dirent *)(new_image + old_slot.entry_off);
            memset(de->name, 0, de->rec_len - JEXFS3_DIRENT_MIN);
            de->name_len = (uint8_t)strlen(new_name);
            memcpy(de->name, new_name, de->name_len);
            rc = update_dir_record(&st, old_parent, &old_dir,
                                   old_slot.entry_block, new_image);
            if (rc != 0)
                goto out;
            goto commit;
        }
    } else {
        rc = load_dir_inode(&st, new_parent, &new_dir);
        if (rc != 0)
            goto out;
        rc = load_inode_extents(&st, &new_dir, st.leaf);
        if (rc != 0)
            goto out;
        rc = dir_scan(&st, &new_dir, new_name, dirent_len(new_name),
                      &new_slot);
        if (rc != 0)
            goto out;
        if (new_slot.found_inode != 0) {
            rc = -EEXIST;
            goto out;
        }
    }

    /* Add the new name first; the old entry stays until the transaction
     * commits, so a failed grow leaves the source untouched. */
    if (!new_slot.has_slot) {
        struct jexfs3_inode *target = same_dir ? &old_dir : &new_dir;

        rc = dir_grow(&st, target, new_name, child_inode, type, &new_slot,
                      &grown_image);
        if (rc != 0)
            goto out;
        grew = 1;
    } else {
        rc = dir_add_entry(&st, &new_slot, child_inode, new_name, type);
        if (rc != 0)
            goto out;
    }
    rc = dir_remove_entry(&st, &old_slot);
    if (rc != 0)
        goto out;

    if (same_dir) {
        rc = stage_block(&st, new_slot.split_block, &new_image);
        if (rc != 0)
            goto out;
        rc = update_dir_record(&st, old_parent, &old_dir,
                               new_slot.split_block, new_image);
    } else {
        rc = stage_block(&st, new_slot.split_block, &new_image);
        if (rc == 0)
            rc = update_dir_record(&st, new_parent, &new_dir,
                                   new_slot.split_block, new_image);
        if (rc != 0)
            goto out;
        rc = stage_block(&st, old_slot.entry_block, &old_image);
        if (rc == 0)
            rc = update_dir_record(&st, old_parent, &old_dir,
                                   old_slot.entry_block, old_image);
        if (rc != 0)
            goto out;

        if (is_dir) {
            struct dir_slot dotdot;

            rc = adjust_dir_links(&st, old_parent, -1);
            if (rc != 0)
                goto out;
            rc = adjust_dir_links(&st, new_parent, 1);
            if (rc != 0)
                goto out;

            rc = load_dir_inode(&st, child_inode, &child_dir);
            if (rc != 0)
                goto out;
            rc = load_inode_extents(&st, &child_dir, st.leaf);
            if (rc != 0)
                goto out;
            rc = dir_scan(&st, &child_dir, "..", dirent_len(".."), &dotdot);
            if (rc != 0)
                goto out;
            if (dotdot.found_inode == 0) {
                rc = -EINVAL;
                goto out;
            }
            rc = stage_block(&st, dotdot.entry_block, &new_image);
            if (rc != 0)
                goto out;
            de = (struct jexfs3_dirent *)(new_image + dotdot.entry_off);
            de->inode = new_parent;
            rc = update_dir_record(&st, child_inode, &child_dir,
                                   dotdot.entry_block, new_image);
        }
    }
    if (rc != 0)
        goto out;

commit:
    if (st.staged_count > sb->journal_blocks - 3u) {
        rc = -ENOSPC;
        goto out;
    }
    rc = commit_metadata(&st);

out:
    release_state(&st);
    if (grew)
        io->free(grown_image);
    return rc;
}

