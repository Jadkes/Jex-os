/**
 * @file j3crash.c
 * @brief Crash simulator for the JexFS v3 journal and file writer.
 *
 * Purpose: prove that a transaction is all-or-nothing without booting
 * QEMU.  Eleven scenarios run:
 *
 *   1. A two-block superblock generation bump is logged, then copied back
 *      into a scratch image one byte-range at a time.  Replay must leave
 *      the pair on the old generation or the new one.
 *   2. jexfs3_image_replace_file() rewrites a real file through a write
 *      callback that fails after N writes.  Reboot replay must leave the
 *      old file or the complete new one.
 *   3. jexfs3_image_create_file() and jexfs3_image_unlink_file() change
 *      the directory and the inode bitmap.  Reboot replay must leave the
 *      file absent and complete, or present with its old contents.
 *   4. jexfs3_image_write_file() appends to a file and overwrites a range
 *      in the middle of another.  The recomposition must replay to the
 *      old file or the complete new one, never to a spliced-in-between
 *      state.
 *   5. jexfs3_image_create_dir() and jexfs3_image_unlink_dir() add and
 *      remove a directory and its "." and ".." block.  Reboot replay must
 *      leave it absent or complete, with the parent link count agreeing.
 *   6. jexfs3_image_create_file() into the full growth/ directory appends
 *      a data block.  Reboot replay must leave the one-block directory or
 *      the complete two-block one with the new file.
 *   7. jexfs3_image_rename() renames a file in place and moves a directory
 *      between parents.  Replay must leave the inode at exactly one name,
 *      with the directory's ".." naming the surviving parent.
 *   8. With --depth2, jexfs3_image_replace_file() rewrites a file whose
 *      260 extents need a root and two leaves.  Replay must leave the old
 *      tree or the complete new file, with every freed block back in the
 *      bitmap.
 *   9. With --hash, jexfs3_image_create_file() adds an entry to a hashed
 *      directory.  Replay must leave the old directory with its index
 *      intact or the complete new one with the index block freed.
 *  10. jexfs3_image_truncate_file() shortens a file through the same
 *      recomposition and replacement path.  Replay must leave the old
 *      file or the complete shortened one.
 *  11. jexfs3_image_link() adds a second name and jexfs3_image_unlink_file()
 *      removes one of two names.  Replay must leave the old name/count
 *      pair or the new one, with the data untouched.
 *  12. jexfs3_image_symlink() adds a link whose target is inode data, and
 *      unlinking it frees that block.  Replay must leave no link or the
 *      complete link with its exact target.
 *
 * All scenarios use the same journal and writer code the kernel uses,
 * so they test the real rules rather than a model of them.
 *
 * Usage:
 *   j3crash <image.img> [--out DIR] [--depth2] [--hash]
 *
 * With --out, every replayed image is written to DIR so jexfsck3 can
 * verify the whole filesystem, not just one inode.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include "../src/include/jexfs3.h"
#include "../src/include/jexfs3_journal.h"
#include "../src/include/jexfs3_write.h"

static uint8_t *base;
static uint8_t *logged;
static size_t image_size;
static uint32_t total_blocks;
static struct jexfs3_superblock sb;
static const char *out_dir;
static uint8_t *txn_sb;
static int depth2_only;
static int hash_only;
static int failures;
static int cases;

static void die(const char *msg)
{
    fprintf(stderr, "Error: %s\n", msg);
    exit(1);
}

static int image_read(void *ctx, uint32_t block, void *buf)
{
    uint8_t *img = (uint8_t *)ctx;

    if (block >= total_blocks)
        return -1;
    memcpy(buf, img + (size_t)block * JEXFS3_BLOCK_SIZE, JEXFS3_BLOCK_SIZE);
    return 0;
}

static int image_write(void *ctx, uint32_t block, const void *buf)
{
    uint8_t *img = (uint8_t *)ctx;

    if (block >= total_blocks)
        return -1;
    memcpy(img + (size_t)block * JEXFS3_BLOCK_SIZE, buf, JEXFS3_BLOCK_SIZE);
    return 0;
}

static int load_image(const char *path)
{
    FILE *f = fopen(path, "rb");
    long size;

    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size % JEXFS3_BLOCK_SIZE != 0) {
        fclose(f);
        return -1;
    }
    image_size = (size_t)size;
    total_blocks = (uint32_t)(image_size / JEXFS3_BLOCK_SIZE);

    base = (uint8_t *)malloc(image_size);
    logged = (uint8_t *)malloc(image_size);
    if (!base || !logged) {
        fclose(f);
        return -1;
    }
    if (fread(base, 1, image_size, f) != image_size) {
        fclose(f);
        return -1;
    }
    fclose(f);
    memcpy(logged, base, image_size);
    return 0;
}

static int check_superblock(void)
{
    uint32_t crc;

    memcpy(&sb, base, sizeof(sb));
    if (sb.magic != JEXFS3_MAGIC || sb.version != JEXFS3_VERSION ||
        sb.block_size != JEXFS3_BLOCK_SIZE ||
        sb.total_blocks != total_blocks ||
        sb.total_bytes != (uint64_t)total_blocks * JEXFS3_BLOCK_SIZE)
        return -1;
    crc = jexfs3_crc_zeroed(base, JEXFS3_BLOCK_SIZE,
                            JEXFS3_SB_CHECKSUM_OFF);
    if (crc != sb.checksum)
        return -1;
    if (sb.journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        return -1;
    if ((uint64_t)sb.journal_start + sb.journal_blocks >
        (uint64_t)sb.backup_block)
        return -1;
    if (sb.backup_block != total_blocks - 1)
        return -1;
    return 0;
}

/*
 * build_transaction - log a generation bump for the primary and backup
 * superblocks.
 *
 * A real metadata update would be an inode or bitmap block; the
 * superblock pair is used because both copies must stay byte-identical,
 * so applying only one of them is immediately visible as an
 * inconsistency.
 */
static uint32_t build_transaction(uint32_t *targets, const uint8_t **data)
{
    uint8_t *new_sb;
    uint32_t old_generation = sb.generation;

    new_sb = (uint8_t *)malloc(JEXFS3_BLOCK_SIZE);
    if (!new_sb)
        die("out of memory for the transaction");

    memcpy(new_sb, base, JEXFS3_BLOCK_SIZE);
    ((struct jexfs3_superblock *)new_sb)->generation = old_generation + 1u;
    ((struct jexfs3_superblock *)new_sb)->backup_generation =
        old_generation + 1u;
    ((struct jexfs3_superblock *)new_sb)->checksum =
        jexfs3_crc_zeroed(new_sb, JEXFS3_BLOCK_SIZE,
                          JEXFS3_SB_CHECKSUM_OFF);

    targets[0] = 0;
    targets[1] = sb.backup_block;
    data[0] = new_sb;
    data[1] = new_sb;
    txn_sb = new_sb;

    {
        struct jexfs3_journal_io io = {
            image_read, image_write, NULL, logged
        };
        if (jexfs3_journal_write(&sb, &io, targets, data, 2) != 0)
            die("journal write failed");
    }
    return old_generation + 1u;
}

static void write_image(const char *path, const uint8_t *img)
{
    FILE *f = fopen(path, "wb");

    if (!f)
        die("cannot write crash image");
    if (fwrite(img, 1, image_size, f) != image_size)
        die("short write on crash image");
    fclose(f);
}

static void check_case(uint32_t offset, uint32_t old_generation,
                       uint32_t new_generation, int index)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct jexfs3_journal_io io = { image_read, image_write, NULL, crash };
    struct jexfs3_journal_info info;
    struct jexfs3_superblock *primary;
    struct jexfs3_superblock *backup;
    size_t journal_off = (size_t)(sb.journal_start + 1u) * JEXFS3_BLOCK_SIZE;
    size_t txn_bytes = (size_t)(2u + 2u) * JEXFS3_BLOCK_SIZE; /* desc + 2 data + commit */
    uint32_t gen_primary;
    uint32_t gen_backup;
    char path[1024];
    int rc;

    if (!crash)
        die("out of memory for a crash image");
    memcpy(crash, base, image_size);
    if (offset > txn_bytes)
        offset = (uint32_t)txn_bytes;
    memcpy(crash + journal_off, logged + journal_off, offset);

    rc = jexfs3_journal_replay(&sb, &io, &info);
    primary = (struct jexfs3_superblock *)crash;
    backup = (struct jexfs3_superblock *)(crash + (size_t)sb.backup_block *
                                          JEXFS3_BLOCK_SIZE);
    gen_primary = primary->generation;
    gen_backup = backup->generation;

    cases++;
    if (rc != 0) {
        fprintf(stderr, "  FAIL offset=%u: replay returned %d\n", offset, rc);
        failures++;
    } else if (gen_primary != gen_backup) {
        fprintf(stderr, "  FAIL offset=%u: torn superblock (primary %u, backup %u)\n",
                offset, gen_primary, gen_backup);
        failures++;
    } else if (gen_primary != old_generation &&
               gen_primary != new_generation) {
        fprintf(stderr, "  FAIL offset=%u: unexpected generation %u\n",
                offset, gen_primary);
        failures++;
    } else if (info.replayed && gen_primary != new_generation) {
        fprintf(stderr, "  FAIL offset=%u: replay claimed apply but kept old state\n",
                offset);
        failures++;
    } else if (!info.replayed && gen_primary != old_generation) {
        fprintf(stderr, "  FAIL offset=%u: state moved without a committed transaction\n",
                offset);
        failures++;
    }

    /* Every crash point must leave a superblock with a valid checksum. */
    if (jexfs3_crc_zeroed(crash, JEXFS3_BLOCK_SIZE,
                          JEXFS3_SB_CHECKSUM_OFF) != primary->checksum) {
        fprintf(stderr, "  FAIL offset=%u: primary checksum invalid after replay\n",
                offset);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/crash-%03d-%05u.img",
                 out_dir, index, offset);
        write_image(path, crash);
    }
    printf("  offset %6u: %s\n", offset,
           gen_primary == new_generation ? "applied" : "rolled back");
    free(crash);
}

/*
 * check_partial_apply - simulate a crash after the commit block reached
 * the disk but in the middle of applying the targets.
 *
 * One superblock copy already carries the new generation and the other
 * still has the old one.  Replay must reapply the whole transaction from
 * the journal and clear the descriptor, leaving no torn pair behind.
 */
static void check_partial_apply(uint32_t new_generation, int index)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct jexfs3_journal_io io = { image_read, image_write, NULL, crash };
    struct jexfs3_journal_info info;
    struct jexfs3_superblock *primary;
    struct jexfs3_superblock *backup;
    struct jexfs3_journal_desc desc;
    size_t journal_off = (size_t)(sb.journal_start + 1u) * JEXFS3_BLOCK_SIZE;
    char path[1024];
    int rc;

    if (!crash)
        die("out of memory for a partial-apply image");
    memcpy(crash, base, image_size);
    /* The whole transaction reached the journal... */
    memcpy(crash + journal_off, logged + journal_off,
           (size_t)4u * JEXFS3_BLOCK_SIZE);
    /* ...and the first target was applied before the crash. */
    memcpy(crash, txn_sb, JEXFS3_BLOCK_SIZE);

    primary = (struct jexfs3_superblock *)crash;
    backup = (struct jexfs3_superblock *)(crash + (size_t)sb.backup_block *
                                          JEXFS3_BLOCK_SIZE);

    rc = jexfs3_journal_replay(&sb, &io, &info);
    cases++;
    if (primary->generation != new_generation) {
        fprintf(stderr, "  FAIL partial apply: setup left generation %u\n",
                primary->generation);
        failures++;
    }
    if (rc != 0 || !info.replayed) {
        fprintf(stderr, "  FAIL partial apply: replay rc=%d replayed=%d\n",
                rc, info.replayed);
        failures++;
    }
    if (primary->generation != new_generation ||
        backup->generation != new_generation) {
        fprintf(stderr, "  FAIL partial apply: torn pair (primary %u, backup %u)\n",
                primary->generation, backup->generation);
        failures++;
    }
    memcpy(&desc, crash + journal_off, sizeof(desc));
    if (desc.magic == JEXFS3_JOURNAL_DESC_MAGIC) {
        fprintf(stderr, "  FAIL partial apply: descriptor not cleared\n");
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/crash-%03d-partial.img",
                 out_dir, index);
        write_image(path, crash);
    }
    printf("  partial apply: repaired\n");
    free(crash);
}

static int inode_at(const uint8_t *img, uint32_t index,
                    struct jexfs3_inode *out)
{
    uint64_t byte_off;
    uint32_t block;
    uint32_t within;

    if (index >= sb.inode_count)
        return -1;
    byte_off = (uint64_t)index * JEXFS3_INODE_SIZE;
    block = sb.inode_table_start + (uint32_t)(byte_off >> 12);
    within = (uint32_t)(byte_off & (JEXFS3_BLOCK_SIZE - 1u));
    if ((uint64_t)block * JEXFS3_BLOCK_SIZE + within + JEXFS3_INODE_SIZE >
        image_size)
        return -1;
    memcpy(out, img + (size_t)block * JEXFS3_BLOCK_SIZE + within,
           sizeof(*out));
    if (jexfs3_crc_zeroed(out, JEXFS3_INODE_SIZE,
                          JEXFS3_INODE_CHECKSUM_OFF) != out->checksum)
        return -1;
    return 0;
}

/* map_leaf - find a data extent covering logical in one extent block. */
static int map_leaf(const struct jexfs3_extent_block *eb, uint32_t logical,
                    uint32_t *physical)
{
    for (uint32_t i = 0; i < eb->count; i++) {
        const struct jexfs3_extent *ext = &eb->entries[i];

        if (logical >= ext->logical &&
            (uint64_t)logical < (uint64_t)ext->logical + ext->length) {
            *physical = ext->physical + (logical - ext->logical);
            return 0;
        }
    }
    return -1;
}

static int inode_block_for(const uint8_t *img,
                           const struct jexfs3_inode *inode,
                           uint32_t logical, uint32_t *physical)
{
    uint8_t root[JEXFS3_BLOCK_SIZE];
    uint8_t leaf[JEXFS3_BLOCK_SIZE];
    const struct jexfs3_extent_block *eb;

    if (inode->extent_depth == 0) {
        for (uint32_t i = 0; i < inode->extent_count; i++) {
            const struct jexfs3_extent *ext = &inode->inline_extents[i];

            if (logical >= ext->logical &&
                (uint64_t)logical < (uint64_t)ext->logical + ext->length) {
                *physical = ext->physical + (logical - ext->logical);
                return 0;
            }
        }
        return -1;
    }
    if (inode->extent_depth > 2 || inode->extent_root >= total_blocks)
        return -1;

    if (inode->extent_depth == 1) {
        memcpy(leaf, img + (size_t)inode->extent_root * JEXFS3_BLOCK_SIZE,
               JEXFS3_BLOCK_SIZE);
        eb = (const struct jexfs3_extent_block *)leaf;
        if (eb->magic != JEXFS3_EXTENT_MAGIC || eb->depth != 1 ||
            eb->count == 0 || eb->count > JEXFS3_EXTENT_ENTRIES)
            return -1;
        return map_leaf(eb, logical, physical);
    }

    memcpy(root, img + (size_t)inode->extent_root * JEXFS3_BLOCK_SIZE,
           JEXFS3_BLOCK_SIZE);
    eb = (const struct jexfs3_extent_block *)root;
    if (eb->magic != JEXFS3_EXTENT_MAGIC || eb->depth != 2 ||
        eb->count == 0 || eb->count > JEXFS3_EXTENT_ENTRIES)
        return -1;
    {
        uint32_t leaf_block = 0;

        for (uint32_t i = 0; i < eb->count; i++) {
            const struct jexfs3_extent *inner = &eb->entries[i];

            if (inner->physical >= total_blocks)
                return -1;
            if (logical >= inner->logical &&
                (uint64_t)logical < (uint64_t)inner->logical + inner->length) {
                leaf_block = inner->physical;
                break;
            }
        }
        if (leaf_block == 0)
            return -1;
        memcpy(leaf, img + (size_t)leaf_block * JEXFS3_BLOCK_SIZE,
               JEXFS3_BLOCK_SIZE);
        eb = (const struct jexfs3_extent_block *)leaf;
        if (eb->magic != JEXFS3_EXTENT_MAGIC || eb->depth != 1 ||
            eb->count == 0 || eb->count > JEXFS3_EXTENT_ENTRIES)
            return -1;
    }
    return map_leaf(eb, logical, physical);
}

/*
 * find_dir_entry - resolve a name anywhere in a directory's data blocks.
 *
 * A grown directory keeps its original entries in block 0 and puts the new
 * one in the appended block, so a root-only, one-block scan is not enough.
 */
static uint32_t find_dir_entry(const uint8_t *img, uint32_t dir_inode,
                               const char *name)
{
    struct jexfs3_inode dir;
    uint8_t block[JEXFS3_BLOCK_SIZE];
    uint64_t blocks;
    uint32_t logical;

    if (inode_at(img, dir_inode, &dir) != 0)
        return 0;
    if ((dir.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR)
        return 0;
    blocks = (dir.size + JEXFS3_BLOCK_SIZE - 1u) / JEXFS3_BLOCK_SIZE;
    for (logical = 0; logical < blocks; logical++) {
        uint64_t pos = 0;
        uint64_t limit = JEXFS3_BLOCK_SIZE;
        uint32_t physical;

        if (inode_block_for(img, &dir, logical, &physical) != 0)
            return 0;
        memcpy(block, img + (size_t)physical * JEXFS3_BLOCK_SIZE,
               JEXFS3_BLOCK_SIZE);
        if (logical + 1u == blocks && dir.size % JEXFS3_BLOCK_SIZE != 0)
            limit = dir.size % JEXFS3_BLOCK_SIZE;
        while (pos + JEXFS3_DIRENT_MIN <= limit) {
            const struct jexfs3_dirent *de =
                (const struct jexfs3_dirent *)(block + pos);

            if (de->rec_len < JEXFS3_DIRENT_MIN ||
                pos + de->rec_len > limit)
                return 0;
            if (de->name_len != 0 &&
                de->name_len <= de->rec_len - JEXFS3_DIRENT_MIN &&
                de->name_len == strlen(name) &&
                memcmp(de->name, name, de->name_len) == 0)
                return de->inode;
            pos += de->rec_len;
        }
    }
    return 0;
}

static uint32_t find_file_inode(const uint8_t *img, const char *name)
{
    return find_dir_entry(img, sb.root_inode, name);
}

static int read_file_meta(const uint8_t *img, uint32_t index,
                          uint64_t *size, uint32_t *crc)
{
    struct jexfs3_inode inode;

    if (inode_at(img, index, &inode) != 0)
        return -1;
    if ((inode.mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_DIR)
        return -1;
    *size = inode.size;
    *crc = inode.data_crc;
    return 0;
}

static int read_file_links(const uint8_t *img, uint32_t index,
                           uint16_t *links)
{
    struct jexfs3_inode inode;

    if (inode_at(img, index, &inode) != 0)
        return -1;
    if ((inode.mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_DIR)
        return -1;
    *links = inode.links;
    return 0;
}

/* A symlink's target is inode data, so size and crc describe it too. */
static int read_link_meta(const uint8_t *img, uint32_t index,
                          uint64_t *size, uint32_t *crc)
{
    struct jexfs3_inode inode;

    if (inode_at(img, index, &inode) != 0)
        return -1;
    if ((inode.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_LINK)
        return -1;
    *size = inode.size;
    *crc = inode.data_crc;
    return 0;
}

static int read_dir_meta(const uint8_t *img, uint32_t index,
                         uint64_t *size, uint32_t *crc)
{
    struct jexfs3_inode inode;

    if (inode_at(img, index, &inode) != 0)
        return -1;
    if ((inode.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR)
        return -1;
    *size = inode.size;
    *crc = inode.data_crc;
    return 0;
}

static int read_file_bytes(const uint8_t *img, uint32_t index,
                           uint8_t *buf, uint64_t size)
{
    struct jexfs3_inode inode;
    uint32_t blocks;
    uint32_t i;

    if (inode_at(img, index, &inode) != 0)
        return -1;
    if ((inode.mode & JEXFS3_TYPE_MASK) == JEXFS3_TYPE_DIR)
        return -1;
    if (size > inode.size)
        return -1;

    blocks = (uint32_t)((size + JEXFS3_BLOCK_SIZE - 1u) / JEXFS3_BLOCK_SIZE);
    for (i = 0; i < blocks; i++) {
        uint64_t off = (uint64_t)i * JEXFS3_BLOCK_SIZE;
        uint64_t left = size - off;
        uint32_t chunk = left > JEXFS3_BLOCK_SIZE
                         ? JEXFS3_BLOCK_SIZE : (uint32_t)left;
        uint32_t physical;

        if (inode_block_for(img, &inode, i, &physical) != 0)
            return -1;
        memcpy(buf + off, img + (size_t)physical * JEXFS3_BLOCK_SIZE, chunk);
    }
    return 0;
}

/*
 * Write-crash scenario: fail the real writer after N block writes, then
 * replay the surviving journal exactly as a mount would.
 */
struct crash_call {
    uint8_t *img;
    uint32_t budget;
    uint32_t done;
};

static int crash_read_block(void *ctx, uint32_t block, void *buf)
{
    struct crash_call *call = (struct crash_call *)ctx;

    if (block >= total_blocks)
        return -1;
    memcpy(buf, call->img + (size_t)block * JEXFS3_BLOCK_SIZE,
           JEXFS3_BLOCK_SIZE);
    return 0;
}

static int crash_write_limited(void *ctx, uint32_t block, const void *buf)
{
    struct crash_call *call = (struct crash_call *)ctx;

    if (block >= total_blocks)
        return -1;
    if (call->budget == 0)
        return -1;
    call->budget--;
    call->done++;
    memcpy(call->img + (size_t)block * JEXFS3_BLOCK_SIZE, buf,
           JEXFS3_BLOCK_SIZE);
    return 0;
}

static int crash_image_write(void *ctx, uint32_t block, const void *buf)
{
    struct crash_call *call = (struct crash_call *)ctx;

    if (block >= total_blocks)
        return -1;
    memcpy(call->img + (size_t)block * JEXFS3_BLOCK_SIZE, buf,
           JEXFS3_BLOCK_SIZE);
    return 0;
}

static int crash_flush(void *ctx)
{
    (void)ctx;
    return 0;
}

static void *crash_alloc(size_t size)
{
    return malloc(size);
}

static void crash_free(void *ptr)
{
    free(ptr);
}

static uint8_t write_payload[3u * JEXFS3_BLOCK_SIZE + 123u];

/*
 * finish_write_case - replay what survived, require old-or-new, report.
 *
 * Shared by the replacement and offset-write scenarios: both end with a
 * journal that either committed or did not, so the inode must carry
 * exactly the old metadata or exactly the new metadata.
 */
static void finish_write_case(const char *label, uint32_t budget,
                              uint32_t inode, uint64_t old_size,
                              uint32_t old_crc, uint64_t new_size,
                              uint32_t new_crc, uint8_t *crash,
                              int write_rc)
{
    struct crash_call call;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int replay_rc;
    int meta_rc;
    int is_old;
    int is_new;

    call.img = crash;
    call.budget = 0;
    call.done = 0;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;

    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);
    meta_rc = read_file_meta(crash, inode, &size, &crc);
    is_old = meta_rc == 0 && size == old_size && crc == old_crc;
    is_new = meta_rc == 0 && size == new_size && crc == new_crc;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL %s budget=%u: replay returned %d\n",
                label, budget, replay_rc);
        failures++;
    } else if (meta_rc != 0) {
        fprintf(stderr, "  FAIL %s budget=%u: inode unreadable after replay\n",
                label, budget);
        failures++;
    } else if (!is_old && !is_new) {
        fprintf(stderr, "  FAIL %s budget=%u: inode is neither old nor new\n",
                label, budget);
        failures++;
    } else if (write_rc == 0 && !is_new) {
        fprintf(stderr, "  FAIL %s budget=%u: success kept the old file\n",
                label, budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/%s-%03d-%05u.img",
                 out_dir, label, cases, budget);
        write_image(path, crash);
    }
    printf("  %s budget %6u: %s%s\n", label, budget,
           is_new ? "new file" : "old file",
           write_rc == 0 ? " (complete)" : "");
}

static void check_write_case_payload(uint32_t budget, uint32_t inode,
                                     const uint8_t *payload, uint64_t length,
                                     uint64_t old_size, uint32_t old_crc,
                                     uint64_t new_size, uint32_t new_crc,
                                     uint32_t *done_out, const char *label)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    int write_rc;

    if (!crash)
        die("out of memory for a write crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;

    write_rc = jexfs3_image_replace_file(&sb, &wio, inode, payload, length);
    if (done_out)
        *done_out = call.done;

    finish_write_case(label, budget, inode, old_size, old_crc, new_size,
                      new_crc, crash, write_rc);
    free(crash);
}

static void check_write_case(uint32_t budget, uint32_t inode,
                             uint64_t old_size, uint32_t old_crc,
                             uint64_t new_size, uint32_t new_crc,
                             uint32_t *done_out)
{
    check_write_case_payload(budget, inode, write_payload,
                             sizeof(write_payload), old_size, old_crc,
                             new_size, new_crc, done_out, "write");
}

/*
 * Truncate recomposes the kept prefix and then replaces the file, so the
 * same old-or-new check applies at every write boundary.
 */
static void check_truncate_case(uint32_t budget, uint32_t inode,
                                uint64_t old_size, uint32_t old_crc,
                                uint64_t new_size, uint32_t new_crc,
                                uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    int write_rc;

    if (!crash)
        die("out of memory for a truncate crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;

    write_rc = jexfs3_image_truncate_file(&sb, &wio, inode, new_size);
    if (done_out)
        *done_out = call.done;

    finish_write_case("truncate", budget, inode, old_size, old_crc,
                      new_size, new_crc, crash, write_rc);
    free(crash);
}

/*
 * check_hash_create - create a file in a hashed directory at each write
 * boundary.  Replay must leave the old directory (hash index intact) or
 * the complete new one (index dropped, its block freed).  The saved images
 * are handed to jexfsck3 --replay by the Makefile.
 */
static uint32_t check_hash_create_case(uint32_t budget, uint32_t parent)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    struct jexfs3_inode dir;
    uint32_t created = 0;
    int dir_ok;
    uint32_t found;
    char path[1024];
    int write_rc;
    int replay_rc;

    if (!crash)
        die("out of memory for a hash crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_create_file(&sb, &wio, parent, "hashnew.txt",
                                        &created);

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    found = find_dir_entry(crash, parent, "hashnew.txt");
    cases++;
    memset(&dir, 0, sizeof(dir));
    dir_ok = inode_at(crash, parent, &dir) == 0;

    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL hashcreate budget=%u: replay %d\n",
                budget, replay_rc);
        failures++;
    } else if (!dir_ok) {
        fprintf(stderr, "  FAIL hashcreate budget=%u: parent unreadable\n",
                budget);
        failures++;
    } else if (write_rc == 0 && found == 0) {
        fprintf(stderr, "  FAIL hashcreate budget=%u: success left no file\n",
                budget);
        failures++;
    } else if (found && dir.dir_hash_root != 0) {
        fprintf(stderr, "  FAIL hashcreate budget=%u: stale hash index\n",
                budget);
        failures++;
    } else if (!found && write_rc != 0 && dir.dir_hash_root == 0) {
        fprintf(stderr, "  FAIL hashcreate budget=%u: index lost with no file\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/hashcreate-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  hashcreate budget %6u: %s%s%s\n", budget,
           found ? "file present" : "no file",
           dir.dir_hash_root ? " (index intact)" : " (index dropped)",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
    return call.done;
}

static void check_hash_create(void)
{
    uint32_t parent = find_dir_entry(base, sb.root_inode, "hash");
    uint32_t total;
    struct jexfs3_inode dir;

    if (parent == 0)
        die("hash test directory not found");
    if (inode_at(base, parent, &dir) != 0 || dir.dir_hash_root == 0)
        die("hash test directory has no index");

    printf("j3crash: hash path, parent inode %u\n", parent);
    total = check_hash_create_case(UINT32_MAX, parent);
    printf("j3crash: hash create uses %u block writes\n", total);
    for (uint32_t n = 0; n < total; n++)
        check_hash_create_case(n, parent);
}

/*
 * check_depth2_replace - crash a rewrite of a depth-2 file.
 *
 * The old file needs a root and two leaves.  Replacement must read them,
 * free them and rebuild the contents as inline extents; every replay must
 * leave either the old tree or the complete small file.
 */
static void check_depth2_replace(void)
{
    static uint8_t payload[2u * JEXFS3_BLOCK_SIZE + 77u];
    uint32_t inode = find_file_inode(base, "deep.bin");
    uint64_t old_size;
    uint32_t old_crc;
    uint32_t new_crc;
    uint32_t total = 0;

    if (inode == 0)
        die("depth-2 test file not found in the image");
    if (read_file_meta(base, inode, &old_size, &old_crc) != 0)
        die("depth-2 test inode is unreadable");
    for (uint32_t i = 0; i < sizeof(payload); i++)
        payload[i] = (uint8_t)(0x31u + i * 5u);
    new_crc = jexfs3_crc32c(0, payload, sizeof(payload));

    printf("j3crash: depth-2 path, inode %u, %llu -> %zu bytes\n",
           inode, (unsigned long long)old_size, sizeof(payload));
    check_write_case_payload(UINT32_MAX, inode, payload, sizeof(payload),
                             old_size, old_crc, sizeof(payload), new_crc,
                             &total, "d2write");
    printf("j3crash: depth-2 write path uses %u block writes\n", total);
    for (uint32_t n = 0; n < total; n++)
        check_write_case_payload(n, inode, payload, sizeof(payload),
                                 old_size, old_crc, sizeof(payload), new_crc,
                                 NULL, "d2write");
}

/*
 * check_offset_case - crash an append or a middle overwrite.
 *
 * The expected new contents are recomposed by the caller from the bytes
 * the image holds, so the check does not trust the writer's own splice.
 */
static void check_offset_case(uint32_t budget, uint32_t inode,
                              const uint8_t *payload, uint64_t payload_len,
                              uint64_t offset, uint64_t old_size,
                              uint32_t old_crc, uint64_t new_size,
                              uint32_t new_crc, uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    int write_rc;

    if (!crash)
        die("out of memory for an offset crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;

    write_rc = jexfs3_image_write_file(&sb, &wio, inode, payload,
                                       payload_len, offset);
    if (done_out)
        *done_out = call.done;

    finish_write_case("owrite", budget, inode, old_size, old_crc, new_size,
                      new_crc, crash, write_rc);
    free(crash);
}

/*
 * Lifecycle crash scenarios: run the real create and unlink writer with
 * a write budget, replay whatever survived, and require the directory to
 * hold either the old state or the complete new one.
 */
static void check_create_case(uint32_t budget, uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t created = 0;
    uint32_t found;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int meta_rc;

    if (!crash)
        die("out of memory for a create crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_create_file(&sb, &wio, sb.root_inode, "new.txt",
                                        &created);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    found = find_file_inode(crash, "new.txt");
    meta_rc = found ? read_file_meta(crash, found, &size, &crc) : -1;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL create budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (found == 0 && write_rc == 0) {
        fprintf(stderr, "  FAIL create budget=%u: success left no entry\n",
                budget);
        failures++;
    } else if (found != 0 &&
               (meta_rc != 0 || size != 0 || crc != 0)) {
        fprintf(stderr, "  FAIL create budget=%u: new file is not empty\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/create-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  create budget %6u: %s%s\n", budget,
           found ? "file present" : "no file",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
}

static void check_unlink_case(uint32_t budget, uint32_t inode,
                              uint64_t old_size, uint32_t old_crc,
                              uint32_t *done_out, const char *name)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t found;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int meta_rc;
    int is_old;

    if (!crash)
        die("out of memory for an unlink crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_unlink_file(&sb, &wio, sb.root_inode, name);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    found = find_file_inode(crash, name);
    meta_rc = found ? read_file_meta(crash, found, &size, &crc) : -1;
    is_old = found != 0 && meta_rc == 0 && found == inode &&
             size == old_size && crc == old_crc;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL unlink budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (found != 0 && (!is_old || write_rc == 0)) {
        fprintf(stderr, "  FAIL unlink budget=%u: file survived unexpectedly\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/unlink-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  unlink budget %6u: %s%s\n", budget,
           found ? "file present" : "no file",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
}

/*
 * check_link_case - crash a link transaction at one write boundary.
 *
 * The old state has one name and a link count of one; the new state has
 * two names and a count of two.  The data never changes, so a replay may
 * leave either state but never a name whose count disagrees.
 */
static void check_link_case(uint32_t budget, uint32_t inode,
                            const char *target, const char *link_name,
                            uint64_t old_size, uint32_t old_crc,
                            uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t src;
    uint32_t dst;
    uint16_t links = 0;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int data_ok;
    int old_ok;
    int new_ok;

    if (!crash)
        die("out of memory for a link crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_link(&sb, &wio, sb.root_inode, link_name, inode);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    src = find_dir_entry(crash, sb.root_inode, target);
    dst = find_dir_entry(crash, sb.root_inode, link_name);
    data_ok = src == inode && read_file_meta(crash, inode, &size, &crc) == 0 &&
              size == old_size && crc == old_crc &&
              read_file_links(crash, inode, &links) == 0;
    old_ok = data_ok && dst == 0 && links == 1;
    new_ok = data_ok && dst == inode && links == 2;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL link budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (!old_ok && !new_ok) {
        fprintf(stderr, "  FAIL link budget=%u: name/count mismatch "
                "(dst=%u links=%u)\n", budget, dst, links);
        failures++;
    } else if (write_rc == 0 && !new_ok) {
        fprintf(stderr, "  FAIL link budget=%u: success left no new name\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/link-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  link budget %6u: %s%s\n", budget,
           dst ? "second name present" : "one name",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
}

/*
 * check_drop_link_case - crash an unlink that removes one of two names.
 *
 * The old state has both names and a count of two; the new state keeps
 * the surviving name and drops the count to one.  The file's data and
 * inode must survive either outcome.
 */
static void check_drop_link_case(uint32_t budget, uint32_t inode,
                                 const char *drop_name, const char *keep_name,
                                 uint64_t file_size, uint32_t file_crc,
                                 uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t keep;
    uint32_t drop;
    uint16_t links = 0;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int data_ok;
    int old_ok;
    int new_ok;

    if (!crash)
        die("out of memory for an unlink crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_unlink_file(&sb, &wio, sb.root_inode, drop_name);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    keep = find_dir_entry(crash, sb.root_inode, keep_name);
    drop = find_dir_entry(crash, sb.root_inode, drop_name);
    data_ok = keep == inode && read_file_meta(crash, inode, &size, &crc) == 0 &&
              size == file_size && crc == file_crc &&
              read_file_links(crash, inode, &links) == 0;
    old_ok = data_ok && drop == inode && links == 2;
    new_ok = data_ok && drop == 0 && links == 1;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL drop-link budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (!old_ok && !new_ok) {
        fprintf(stderr, "  FAIL drop-link budget=%u: name/count mismatch "
                "(drop=%u links=%u)\n", budget, drop, links);
        failures++;
    } else if (write_rc == 0 && !new_ok) {
        fprintf(stderr, "  FAIL drop-link budget=%u: success kept the name\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/drop-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  drop-link budget %6u: %s%s\n", budget,
           drop ? "two names" : "one name",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
}

/*
 * check_symlink_case - crash a symlink creation at one write boundary.
 *
 * The old state has no name; the new state has a link whose inode data is
 * exactly the target bytes.  A replay may leave either, but never a link
 * with a partial or mismatched target.
 */
static void check_symlink_case(uint32_t budget, const char *name,
                               const char *target, uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t target_len = (uint32_t)strlen(target);
    uint32_t target_crc = jexfs3_crc32c(0, target, target_len);
    uint32_t created = 0;
    uint32_t found;
    uint64_t size = 0;
    uint32_t crc = 0;
    uint8_t readback[4096];
    char path[1024];
    int write_rc;
    int replay_rc;
    int data_ok;

    if (!crash)
        die("out of memory for a symlink crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_symlink(&sb, &wio, sb.root_inode, name, target,
                                    target_len, &created);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    found = find_file_inode(crash, name);
    data_ok = found != 0 &&
              read_link_meta(crash, found, &size, &crc) == 0 &&
              size == target_len && crc == target_crc &&
              read_file_bytes(crash, found, readback, target_len) == 0 &&
              memcmp(readback, target, target_len) == 0;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL symlink budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (found != 0 && !data_ok) {
        fprintf(stderr, "  FAIL symlink budget=%u: target is incomplete\n",
                budget);
        failures++;
    } else if (found == 0 && write_rc == 0) {
        fprintf(stderr, "  FAIL symlink budget=%u: success left no entry\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/symlink-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  symlink budget %6u: %s%s\n", budget,
           found ? "link present" : "no link",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
}

/*
 * Directory crash scenarios: mkdir allocates one data block holding "."
 * and ".." plus an inode and an entry; rmdir releases them.  Replay must
 * leave the entry absent or the complete directory, and the host verifier
 * checks the parent's link count on every resulting image.
 */
static void check_mkdir_case(uint32_t budget, uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t created = 0;
    uint32_t found;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int meta_rc;

    if (!crash)
        die("out of memory for a mkdir crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_create_dir(&sb, &wio, sb.root_inode, "newdir",
                                       &created);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    found = find_file_inode(crash, "newdir");
    meta_rc = found ? read_dir_meta(crash, found, &size, &crc) : -1;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL mkdir budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (found == 0 && write_rc == 0) {
        fprintf(stderr, "  FAIL mkdir budget=%u: success left no entry\n",
                budget);
        failures++;
    } else if (found != 0 &&
               (meta_rc != 0 || size != JEXFS3_BLOCK_SIZE ||
                (created != 0 && found != created))) {
        fprintf(stderr, "  FAIL mkdir budget=%u: incomplete directory\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/mkdir-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  mkdir budget %6u: %s%s\n", budget,
           found ? "directory present" : "no directory",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
}

static void check_rmdir_case(uint32_t budget, uint32_t inode,
                             uint64_t old_size, uint32_t old_crc,
                             uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t found;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int meta_rc;
    int is_old;

    if (!crash)
        die("out of memory for a rmdir crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_unlink_dir(&sb, &wio, sb.root_inode, "newdir");
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    found = find_file_inode(crash, "newdir");
    meta_rc = found ? read_dir_meta(crash, found, &size, &crc) : -1;
    is_old = found != 0 && meta_rc == 0 && found == inode &&
             size == old_size && crc == old_crc;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL rmdir budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (found != 0 && (!is_old || write_rc == 0)) {
        fprintf(stderr, "  FAIL rmdir budget=%u: directory survived\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/rmdir-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  rmdir budget %6u: %s%s\n", budget,
           found ? "directory present" : "no directory",
           write_rc == 0 ? " (complete)" : "");
    free(crash);
}

/*
 * Directory-growth crash scenario: create a file in the empty growth/
 * directory.  The only way that create can succeed is by appending a data
 * block, so replay must leave either the old one-block directory with no
 * entry or the complete two-block directory with the new file.  The
 * appended data block is written before the metadata commit, so it is
 * unreferenced if the transaction never commits.
 */
static void check_growth_case(uint32_t budget, uint32_t growth_inode,
                              uint64_t old_size, uint32_t old_crc,
                              uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    char name[JEXFS3_NAME_MAX + 1];
    uint32_t created = 0;
    uint32_t found;
    uint64_t size = 0;
    uint64_t file_size = 0;
    uint32_t crc = 0;
    uint32_t file_crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int meta_rc;
    int is_old;
    int is_new;

    if (!crash)
        die("out of memory for a growth crash image");
    memcpy(crash, base, image_size);
    memset(name, 'z', JEXFS3_NAME_MAX);
    name[JEXFS3_NAME_MAX] = '\0';

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_create_file(&sb, &wio, growth_inode,
                                        name, &created);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    found = find_dir_entry(crash, growth_inode, name);
    meta_rc = read_dir_meta(crash, growth_inode, &size, &crc);
    is_old = meta_rc == 0 && size == old_size && crc == old_crc &&
             found == 0;
    is_new = meta_rc == 0 && size == old_size + JEXFS3_BLOCK_SIZE &&
             found != 0 && (created == 0 || found == created) &&
             read_file_meta(crash, found, &file_size, &file_crc) == 0 &&
             file_size == 0;

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL growth budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (!is_old && !is_new) {
        fprintf(stderr,
                "  FAIL growth budget=%u: torn directory (size=%llu crc=%u "
                "entry=%u write_rc=%d)\n",
                budget, (unsigned long long)size, crc, found, write_rc);
        failures++;
    } else if (write_rc == 0 && !is_new) {
        fprintf(stderr, "  FAIL growth budget=%u: success left no file\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/growth-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  growth budget %6u: %s\n", budget,
           is_new ? "complete grown directory" : "old directory");
    free(crash);
}

/*
 * Rename crash scenario: a rename never moves data blocks, so replay must
 * leave the source entry with its old inode or the target entry with that
 * same inode, never both and never neither.  For a directory the ".."
 * entry must agree with whichever parent survived.
 */
static void check_rename_case(uint32_t budget, uint32_t old_parent,
                              const char *old_name, uint32_t new_parent,
                              const char *new_name, uint32_t subject,
                              int is_dir, uint64_t old_size,
                              uint32_t old_crc, uint32_t *done_out)
{
    uint8_t *crash = (uint8_t *)malloc(image_size);
    struct crash_call call;
    struct jexfs3_write_io wio;
    struct jexfs3_journal_io jio;
    struct jexfs3_journal_info info;
    uint32_t old_found;
    uint32_t new_found;
    uint32_t parent = 0;
    uint64_t size = 0;
    uint32_t crc = 0;
    char path[1024];
    int write_rc;
    int replay_rc;
    int meta_rc;
    int old_state;
    int new_state;

    if (!crash)
        die("out of memory for a rename crash image");
    memcpy(crash, base, image_size);

    call.img = crash;
    call.budget = budget;
    call.done = 0;

    wio.read_block = crash_read_block;
    wio.write_block = crash_write_limited;
    wio.flush = crash_flush;
    wio.alloc = crash_alloc;
    wio.free = crash_free;
    wio.ctx = &call;
    write_rc = jexfs3_image_rename(&sb, &wio, old_parent, old_name,
                                   new_parent, new_name);
    if (done_out)
        *done_out = call.done;

    jio.read_block = crash_read_block;
    jio.write_block = crash_image_write;
    jio.flush = crash_flush;
    jio.ctx = &call;
    replay_rc = jexfs3_journal_replay(&sb, &jio, &info);

    old_found = find_dir_entry(crash, old_parent, old_name);
    new_found = find_dir_entry(crash, new_parent, new_name);
    meta_rc = is_dir ? read_dir_meta(crash, subject, &size, &crc)
                     : read_file_meta(crash, subject, &size, &crc);
    if (is_dir)
        parent = find_dir_entry(crash, subject, "..");

    old_state = old_found == subject && new_found == 0 && meta_rc == 0 &&
                size == old_size && crc == old_crc &&
                (!is_dir || parent == old_parent);
    /* Moving a directory edits its ".." dirent, so its data crc changes
     * with the parent; the old state must still carry the original crc. */
    new_state = new_found == subject && old_found == 0 && meta_rc == 0 &&
                size == old_size && (!is_dir || crc != old_crc) &&
                (is_dir || crc == old_crc) &&
                (is_dir ? parent == new_parent : 1);

    cases++;
    if (replay_rc != 0) {
        fprintf(stderr, "  FAIL rename budget=%u: replay returned %d\n",
                budget, replay_rc);
        failures++;
    } else if (!old_state && !new_state) {
        fprintf(stderr,
                "  FAIL rename budget=%u: torn entry (old=%u new=%u rc=%d)\n",
                budget, old_found, new_found, write_rc);
        failures++;
    } else if (write_rc == 0 && !new_state) {
        fprintf(stderr, "  FAIL rename budget=%u: success lost the new name\n",
                budget);
        failures++;
    }

    if (out_dir) {
        snprintf(path, sizeof(path), "%s/rename-%03d-%05u.img",
                 out_dir, cases, budget);
        write_image(path, crash);
    }
    printf("  rename budget %6u: %s\n", budget,
           new_state ? "new name" : "old name");
    free(crash);
}

int main(int argc, char **argv)
{
    uint32_t targets[2];
    const uint8_t *data[2];
    uint32_t old_generation;
    uint32_t new_generation;
    int index = 0;

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <image.img> [--out DIR] [--depth2] [--hash]\n",
                argv[0]);
        return 1;
    }
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc)
            out_dir = argv[++i];
        else if (strcmp(argv[i], "--depth2") == 0)
            depth2_only = 1;
        else if (strcmp(argv[i], "--hash") == 0)
            hash_only = 1;
        else {
            fprintf(stderr, "Usage: %s <image.img> [--out DIR] [--depth2] [--hash]\n",
                    argv[0]);
            return 1;
        }
    }
    if (out_dir) {
        struct stat st;
        if (stat(out_dir, &st) != 0 || !S_ISDIR(st.st_mode))
            die("--out needs an existing directory");
    }
    if (load_image(argv[1]) != 0)
        die("cannot read image");
    if (check_superblock() != 0)
        die("not a v3 image or no journal");

    if (depth2_only) {
        check_depth2_replace();
        printf("j3crash: %u case(s), %d failure(s)\n", cases, failures);
        return failures != 0;
    }
    if (hash_only) {
        check_hash_create();
        printf("j3crash: %u case(s), %d failure(s)\n", cases, failures);
        return failures != 0;
    }

    old_generation = sb.generation;
    new_generation = build_transaction(targets, data);

    printf("j3crash: journal %u blocks at %u, txn 2 blocks, generation %u -> %u\n",
           sb.journal_blocks, sb.journal_start, old_generation, new_generation);

    /* Every block boundary, plus the bytes where the descriptor, the
     * data and the commit turn meaningful. */
    check_case(0, old_generation, new_generation, index++);
    for (uint32_t b = 1; b <= 4u; b++) {
        uint32_t block_off = b * JEXFS3_BLOCK_SIZE;

        check_case(block_off, old_generation, new_generation, index++);
        if (b < 4u) {
            static const uint32_t within[] = { 1, 2, 4, 8, 12, 16, 64, 512, 2048 };
            for (unsigned i = 0; i < sizeof(within) / sizeof(within[0]); i++)
                check_case(block_off + within[i], old_generation,
                           new_generation, index++);
        }
    }
    check_partial_apply(new_generation, index++);

    /*
     * Second scenario: crash the real file writer at every write
     * boundary.  The writer allocates blocks, writes data, logs the
     * bitmap+inode transaction and applies it.  A reboot replay must
     * leave each file exactly old or exactly new.
     *
     * data.bin also frees a depth-1 extent leaf in the transaction, so
     * the verifier can confirm both the data blocks and the leaf return
     * to the block bitmap.
     */
    {
        static const char *const names[] = { "hello.txt", "data.bin" };

        for (unsigned f = 0; f < sizeof(names) / sizeof(names[0]); f++) {
            uint32_t inode = find_file_inode(base, names[f]);
            uint64_t old_size;
            uint32_t old_crc;
            uint32_t new_crc;
            uint32_t total = 0;

            if (inode == 0)
                die("write test file not found in the image");
            if (read_file_meta(base, inode, &old_size, &old_crc) != 0)
                die("write test inode is unreadable");
            for (uint32_t i = 0; i < sizeof(write_payload); i++)
                write_payload[i] = (uint8_t)(0x5Au + i * 7u + f * 11u);
            new_crc = jexfs3_crc32c(0, write_payload, sizeof(write_payload));

            printf("j3crash: write path, %s inode %u, %llu -> %zu bytes\n",
                   names[f], inode, (unsigned long long)old_size,
                   sizeof(write_payload));
            check_write_case(UINT32_MAX, inode, old_size, old_crc,
                             sizeof(write_payload), new_crc, &total);
            printf("j3crash: write path uses %u block writes\n", total);
            for (uint32_t n = 0; n < total; n++)
                check_write_case(n, inode, old_size, old_crc,
                                 sizeof(write_payload), new_crc, NULL);
        }
    }

    /*
     * Third scenario: file lifecycle.  Create allocates an inode and a
     * directory entry; unlink frees the file's blocks, clears the inode
     * bit and turns the dirent into a free entry.  Every crash budget
     * must replay to exactly the old or the new directory state.
     */
    {
        uint32_t total = 0;

        printf("j3crash: create path, new.txt in root\n");
        check_create_case(UINT32_MAX, &total);
        printf("j3crash: create path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_create_case(n, NULL);
    }

    {
        static const char *const names[] = { "hello.txt", "data.bin" };

        for (unsigned f = 0; f < sizeof(names) / sizeof(names[0]); f++) {
            uint32_t total = 0;
            uint32_t inode = find_file_inode(base, names[f]);
            uint64_t size;
            uint32_t crc;

            if (inode == 0 || read_file_meta(base, inode, &size, &crc) != 0)
                die("lifecycle test file not found in the image");

            printf("j3crash: unlink path, %s inode %u, %llu bytes\n",
                   names[f], inode, (unsigned long long)size);
            check_unlink_case(UINT32_MAX, inode, size, crc, &total, names[f]);
            printf("j3crash: unlink path uses %u block writes\n", total);
            for (uint32_t n = 0; n < total; n++)
                check_unlink_case(n, inode, size, crc, NULL, names[f]);
        }
    }

    /*
     * Hard-link scenario: a link adds a second dirent and raises the
     * target's count; removing one of two names drops the count without
     * touching the data.  Every crash budget must replay to the old or
     * the new name/count pair.
     */
    {
        uint32_t inode = find_file_inode(base, "hello.txt");
        uint64_t size;
        uint32_t crc;
        uint32_t total = 0;
        uint16_t links = 0;

        if (inode == 0 || read_file_meta(base, inode, &size, &crc) != 0)
            die("link test file not found in the image");

        printf("j3crash: link path, hello.txt inode %u -> hello.link\n",
               inode);
        check_link_case(UINT32_MAX, inode, "hello.txt", "hello.link", size,
                        crc, &total);
        printf("j3crash: link path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_link_case(n, inode, "hello.txt", "hello.link", size, crc,
                            NULL);

        /* Build the two-name image once, then crash the unlink that drops
         * one name.  The read helpers use the global base, so swap it for
         * the duration of the loop. */
        uint8_t *two_link = (uint8_t *)malloc(image_size);
        uint8_t *saved_base = base;
        struct crash_call call;
        struct jexfs3_write_io wio;

        if (!two_link)
            die("out of memory for the two-link image");
        memcpy(two_link, base, image_size);
        call.img = two_link;
        call.budget = UINT32_MAX;
        call.done = 0;
        wio.read_block = crash_read_block;
        wio.write_block = crash_write_limited;
        wio.flush = crash_flush;
        wio.alloc = crash_alloc;
        wio.free = crash_free;
        wio.ctx = &call;
        if (jexfs3_image_link(&sb, &wio, sb.root_inode, "hello.link",
                              inode) != 0 || call.done == 0)
            die("cannot build the two-link image");
        if (read_file_links(two_link, inode, &links) != 0 || links != 2)
            die("two-link image has the wrong link count");

        base = two_link;
        total = 0;
        printf("j3crash: drop-link path, unlink hello.link of two names\n");
        check_drop_link_case(UINT32_MAX, inode, "hello.link", "hello.txt",
                             size, crc, &total);
        printf("j3crash: drop-link path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_drop_link_case(n, inode, "hello.link", "hello.txt", size,
                                 crc, NULL);
        base = saved_base;
        free(two_link);
    }

    /*
     * Symlink scenario: creation stores the target as inode data; unlink
     * frees that data block.  Every budget must replay to no link or the
     * complete link with its exact target.
     */
    {
        static const char target[] = "../hello.txt";
        uint32_t target_len = (uint32_t)(sizeof(target) - 1);
        uint32_t target_crc = jexfs3_crc32c(0, target, target_len);
        uint32_t total = 0;

        printf("j3crash: symlink path, hello.sym -> %s\n", target);
        check_symlink_case(UINT32_MAX, "hello.sym", target, &total);
        printf("j3crash: symlink path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_symlink_case(n, "hello.sym", target, NULL);

        /* Build the one-link image once, then crash the unlink. */
        uint8_t *link_img = (uint8_t *)malloc(image_size);
        uint8_t *saved_base = base;
        struct crash_call call;
        struct jexfs3_write_io wio;
        uint32_t inode = 0;

        if (!link_img)
            die("out of memory for the symlink image");
        memcpy(link_img, base, image_size);
        call.img = link_img;
        call.budget = UINT32_MAX;
        call.done = 0;
        wio.read_block = crash_read_block;
        wio.write_block = crash_write_limited;
        wio.flush = crash_flush;
        wio.alloc = crash_alloc;
        wio.free = crash_free;
        wio.ctx = &call;
        if (jexfs3_image_symlink(&sb, &wio, sb.root_inode, "hello.sym",
                                 target, target_len, &inode) != 0 ||
            call.done == 0)
            die("cannot build the symlink image");

        base = link_img;
        total = 0;
        printf("j3crash: unlink path, remove hello.sym\n");
        check_unlink_case(UINT32_MAX, inode, target_len, target_crc, &total,
                          "hello.sym");
        printf("j3crash: symlink unlink uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_unlink_case(n, inode, target_len, target_crc, NULL,
                              "hello.sym");
        base = saved_base;
        free(link_img);
    }

    /*
     * Fourth scenario: offset writes.  Append to hello.txt, then replace     * a range in the middle of data.bin.  The writer recomposes the file
     * and runs the replacement path, so every crash budget must still
     * replay to the old file or the complete new one.
     */
    {
        static const char append_text[] = " appended by j3crash";
        uint32_t inode = find_file_inode(base, "hello.txt");
        uint64_t old_size;
        uint32_t old_crc;
        uint8_t old[4096];
        uint8_t expected[8192];
        uint64_t append_len = sizeof(append_text) - 1;
        uint64_t new_size;
        uint32_t new_crc;
        uint32_t total = 0;

        if (inode == 0 ||
            read_file_meta(base, inode, &old_size, &old_crc) != 0)
            die("offset test file not found in the image");
        if (old_size + append_len > sizeof(expected))
            die("offset test file is larger than expected");
        if (read_file_bytes(base, inode, old, old_size) != 0)
            die("cannot read the offset test file");
        memcpy(expected, old, (size_t)old_size);
        memcpy(expected + old_size, append_text, (size_t)append_len);
        new_size = old_size + append_len;
        new_crc = jexfs3_crc32c(0, expected, (uint32_t)new_size);

        printf("j3crash: offset path, append to hello.txt inode %u, "
               "%llu -> %llu bytes\n", inode,
               (unsigned long long)old_size,
               (unsigned long long)new_size);
        check_offset_case(UINT32_MAX, inode, (const uint8_t *)append_text,
                          append_len, old_size, old_size, old_crc,
                          new_size, new_crc, &total);
        printf("j3crash: offset append uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_offset_case(n, inode, (const uint8_t *)append_text,
                              append_len, old_size, old_size, old_crc,
                              new_size, new_crc, NULL);
    }

    {
        uint32_t inode = find_file_inode(base, "inline.bin");
        uint64_t old_size;
        uint32_t old_crc;
        uint64_t offset;
        uint64_t payload_len = 5000;
        uint8_t *old;
        uint8_t *expected;
        uint32_t new_crc;
        uint32_t total = 0;

        if (inode == 0 ||
            read_file_meta(base, inode, &old_size, &old_crc) != 0)
            die("overwrite test file not found in the image");
        if (old_size < payload_len * 3)
            die("overwrite test file is too small");
        old = (uint8_t *)malloc((size_t)old_size);
        expected = (uint8_t *)malloc((size_t)old_size);
        if (!old || !expected)
            die("out of memory for the overwrite scenario");
        if (read_file_bytes(base, inode, old, old_size) != 0)
            die("cannot read the overwrite test file");

        offset = old_size / 3;
        for (uint32_t i = 0; i < payload_len; i++)
            write_payload[i] = (uint8_t)(0x30u + (i * 5u) % 0x50u);
        memcpy(expected, old, (size_t)old_size);
        memcpy(expected + offset, write_payload, (uint32_t)payload_len);
        new_crc = jexfs3_crc32c(0, expected, (uint32_t)old_size);

        printf("j3crash: offset path, overwrite inline.bin inode %u at %llu\n",
               inode, (unsigned long long)offset);
        check_offset_case(UINT32_MAX, inode, write_payload, payload_len,
                          offset, old_size, old_crc, old_size, new_crc,
                          &total);
        printf("j3crash: offset overwrite uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_offset_case(n, inode, write_payload, payload_len, offset,
                              old_size, old_crc, old_size, new_crc, NULL);
        free(old);
        free(expected);
    }

    /*
     * Truncate uses the same replacement path: shorten hello.txt and
     * require the old file or the complete shortened one at every crash
     * boundary.
     */
    {
        uint32_t inode = find_file_inode(base, "hello.txt");
        uint64_t old_size;
        uint32_t old_crc;
        uint8_t old[4096];
        uint64_t new_size;
        uint32_t new_crc;
        uint32_t total = 0;

        if (inode == 0 ||
            read_file_meta(base, inode, &old_size, &old_crc) != 0)
            die("truncate test file not found in the image");
        if (old_size < 2 || old_size > sizeof(old))
            die("truncate test file has an unexpected size");
        if (read_file_bytes(base, inode, old, old_size) != 0)
            die("cannot read the truncate test file");
        new_size = old_size / 2;
        new_crc = jexfs3_crc32c(0, old, (uint32_t)new_size);

        printf("j3crash: truncate path, hello.txt inode %u, "
               "%llu -> %llu bytes\n", inode,
               (unsigned long long)old_size,
               (unsigned long long)new_size);
        check_truncate_case(UINT32_MAX, inode, old_size, old_crc,
                            new_size, new_crc, &total);
        printf("j3crash: truncate path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_truncate_case(n, inode, old_size, old_crc,
                                new_size, new_crc, NULL);
    }

    /*
     * Fifth scenario: directories.  mkdir writes one data block with "."
     * and ".." and commits the inode, bitmaps, entry and the parent's
     * raised link count.  rmdir releases the same state.  Every budget
     * must replay to the old or the complete new directory state; the
     * verifier then checks the link counts on each image.
     */
    {
        uint32_t total = 0;

        printf("j3crash: mkdir path, newdir in root\n");
        check_mkdir_case(UINT32_MAX, &total);
        printf("j3crash: mkdir path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_mkdir_case(n, NULL);
    }

    {
        struct jexfs3_write_io wio = {
            image_read, image_write, NULL, crash_alloc, crash_free, base
        };
        uint32_t total = 0;
        uint32_t inode;
        uint32_t made = 0;
        uint64_t size;
        uint32_t crc;

        if (jexfs3_image_create_dir(&sb, &wio, sb.root_inode, "newdir",
                                    &made) != 0)
            die("cannot create the rmdir test directory");
        inode = find_file_inode(base, "newdir");
        if (inode == 0 || inode != made ||
            read_dir_meta(base, inode, &size, &crc) != 0)
            die("rmdir test directory is unreadable");

        printf("j3crash: rmdir path, newdir inode %u\n", inode);
        check_rmdir_case(UINT32_MAX, inode, size, crc, &total);
        printf("j3crash: rmdir path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_rmdir_case(n, inode, size, crc, NULL);
    }

    /*
     * Sixth scenario: directory growth.  growth/ is built with 15
     * maximum-length names, leaving too little tail for a 255-character
     * dirent, so the create path appends one block before logging the
     * inode, bitmap and parent metadata.  Every budget must replay to the
     * old directory or to a complete grown one.
     */
    {
        uint32_t total = 0;
        uint32_t growth_inode = find_file_inode(base, "growth");
        uint64_t size;
        uint32_t crc;

        if (growth_inode == 0 ||
            read_dir_meta(base, growth_inode, &size, &crc) != 0)
            die("growth test directory not found in the image");

        printf("j3crash: growth path, newfile.txt in growth/ inode %u\n",
               growth_inode);
        check_growth_case(UINT32_MAX, growth_inode, size, crc, &total);
        printf("j3crash: growth path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_growth_case(n, growth_inode, size, crc, NULL);
    }

    /*
     * Seventh scenario: rename.  A file is renamed in place in the root,
     * then a directory is created and moved into another directory.  The
     * inode and its data must survive at exactly one name at every crash
     * boundary; the directory's ".." must name the surviving parent.
     */
    {
        uint32_t total = 0;
        uint32_t inode = find_file_inode(base, "hello.txt");
        uint64_t size;
        uint32_t crc;

        if (inode == 0 || read_file_meta(base, inode, &size, &crc) != 0)
            die("rename test file not found in the image");

        printf("j3crash: rename path, hello.txt -> renamed.txt inode %u\n",
               inode);
        check_rename_case(UINT32_MAX, sb.root_inode, "hello.txt",
                          sb.root_inode, "renamed.txt", inode, 0,
                          size, crc, &total);
        printf("j3crash: rename path uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_rename_case(n, sb.root_inode, "hello.txt",
                              sb.root_inode, "renamed.txt", inode, 0,
                              size, crc, NULL);
    }

    {
        struct jexfs3_write_io wio = {
            image_read, image_write, NULL, crash_alloc, crash_free, base
        };
        uint32_t total = 0;
        uint32_t made = 0;
        uint32_t inode;
        uint32_t dest;
        uint64_t size;
        uint32_t crc;

        if (jexfs3_image_create_dir(&sb, &wio, sb.root_inode, "moveme",
                                    &made) != 0)
            die("cannot create the rename test directory");
        inode = find_file_inode(base, "moveme");
        dest = find_file_inode(base, "dir");
        if (inode == 0 || inode != made || dest == 0 ||
            read_dir_meta(base, inode, &size, &crc) != 0)
            die("rename test directory is unreadable");

        printf("j3crash: rename path, moveme inode %u -> dir inode %u\n",
               inode, dest);
        check_rename_case(UINT32_MAX, sb.root_inode, "moveme", dest,
                          "moved", inode, 1, size, crc, &total);
        printf("j3crash: directory rename uses %u block writes\n", total);
        for (uint32_t n = 0; n < total; n++)
            check_rename_case(n, sb.root_inode, "moveme", dest,
                              "moved", inode, 1, size, crc, NULL);
    }

    printf("j3crash: %d case(s), %d failure(s)\n", cases, failures);
    free(txn_sb);
    free(base);
    free(logged);
    return failures ? 1 : 0;
}
