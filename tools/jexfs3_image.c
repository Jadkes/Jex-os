/**
 * @file jexfs3_image.c
 * @brief Shared host-side builder for JexFS v3 disk images.
 *
 * Packs regular files and directories into the 4 KB-block, u32-block-number
 * format defined by src/include/jexfs3.h.  Files are stored as extents: up
 * to four inline in the inode, one leaf block above that, and a root plus
 * leaf blocks above 255 runs.  Every superblock, inode and extent block
 * carries a crc32c; file and directory data are covered by data_crc.
 *
 * This file holds the whole builder so mkjexfs3 and jexfs2to3 share one
 * implementation of the format.  See jexfs3_image.h for the entry point.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../src/include/jexfs3.h"
#include "jexfs3_image.h"

#define MAX_NODES 1024
#define PATH_MAX_LEN 1024
#define NAME_MAX_LEN 256
#define LINK_MAX_LEN JEXFS3_SYMLINK_MAX_BYTES

/* Spare inodes let a mounted image create files without rebuilding it. */
#define INODE_SPARE 16u

struct node {
    char     name[NAME_MAX_LEN];
    char     rel[PATH_MAX_LEN];   /* path from image root, for the UUID */
    char     src[PATH_MAX_LEN];   /* host path used to read the contents */
    char     link_target[LINK_MAX_LEN + 1]; /* symlink text, NUL-terminated */
    uint32_t parent;
    uint32_t inode;
    uint32_t links;
    uint8_t  type;                /* JEXFS3_DIRENT_FILE / _DIR */
    uint64_t size;
    uint32_t data_start;
    uint32_t data_blocks;
    uint32_t data_crc;
    uint32_t ext_count;
    uint32_t ext_root;
    uint32_t ext_blocks;          /* extent blocks charged to inode.blocks */
    uint32_t hash_root;
    uint16_t hash_count;
    uint16_t ext_depth;
    struct jexfs3_extent inline_ext[JEXFS3_INLINE_EXTENTS];
};

static uint8_t *img;
static uint32_t total_blocks;
static uint32_t next_block;
static uint32_t next_inode;
static uint32_t max_extent_blocks;
static uint32_t journal_blocks;
static int build_dirhash;
static struct node nodes[MAX_NODES];
static uint32_t node_count;

static void die(const char *msg)
{
    fprintf(stderr, "Error: %s\n", msg);
    exit(1);
}

static uint32_t align4(uint32_t v)
{
    return (v + 3u) & ~3u;
}

static struct jexfs3_superblock *sb_ptr(void)
{
    return (struct jexfs3_superblock *)img;
}

static uint8_t *block_ptr(uint32_t block)
{
    return img + (size_t)block * JEXFS3_BLOCK_SIZE;
}

static struct jexfs3_inode *inode_ptr(uint32_t inode)
{
    struct jexfs3_superblock *sb = sb_ptr();
    return (struct jexfs3_inode *)(
        img + (size_t)sb->inode_table_start * JEXFS3_BLOCK_SIZE
            + (size_t)inode * JEXFS3_INODE_SIZE);
}

static void bitmap_set(uint32_t block, uint32_t index)
{
    img[(size_t)block * JEXFS3_BLOCK_SIZE + index / 8] |= (uint8_t)(1u << (index % 8));
}

static void inode_bitmap_set(uint32_t index)
{
    bitmap_set(sb_ptr()->inode_bitmap_start, index);
}

static void block_bitmap_set(uint32_t index)
{
    bitmap_set(sb_ptr()->block_bitmap_start, index);
}

/*
 * write_journal_header - initialise the journal header once at build time.
 *
 * The header is immutable: transactions live in the blocks after it, so a
 * torn transaction can never damage the record of where the journal is.
 */
static void write_journal_header(void)
{
    struct jexfs3_journal_header *header;
    uint8_t *block;

    if (!journal_blocks)
        return;
    block = block_ptr(sb_ptr()->journal_start);
    memset(block, 0, JEXFS3_BLOCK_SIZE);
    header = (struct jexfs3_journal_header *)block;
    header->magic = JEXFS3_JOURNAL_MAGIC;
    header->version = JEXFS3_JOURNAL_VERSION;
    header->block_size = JEXFS3_BLOCK_SIZE;
    header->journal_blocks = journal_blocks;
    header->checksum = jexfs3_crc_zeroed(block, JEXFS3_BLOCK_SIZE,
                                          JEXFS3_JOURNAL_HEADER_CHECKSUM_OFF);
}

/* ------------------------------------------------------------------ */
/*  Path tree                                                          */
/* ------------------------------------------------------------------ */

static uint32_t add_node(const char *name, const char *rel, const char *src,
                         uint32_t parent, uint8_t type, uint64_t size)
{
    if (node_count >= MAX_NODES)
        die("too many files/directories (max 1024)");
    if (strlen(name) >= NAME_MAX_LEN)
        die("file name too long");
    if (strlen(rel) >= PATH_MAX_LEN)
        die("path too long");

    struct node *n = &nodes[node_count];
    memset(n, 0, sizeof(*n));
    strcpy(n->name, name);
    strcpy(n->rel, rel);
    strcpy(n->src, src);
    n->parent = parent;
    n->inode = next_inode++;
    n->type = type;
    n->size = size;
    return node_count++;
}

static int find_child(uint32_t parent, const char *name)
{
    for (uint32_t i = 0; i < node_count; i++)
        if (nodes[i].parent == parent && strcmp(nodes[i].name, name) == 0)
            return (int)i;
    return -1;
}

static int scan_dir(const char *srcpath, const char *rel, uint32_t parent)
{
    struct dirent **entries;
    int n = scandir(srcpath, &entries, NULL, alphasort);

    if (n < 0) {
        fprintf(stderr, "Warning: cannot read %s (%s)\n", srcpath, strerror(errno));
        return -1;
    }

    for (int i = 0; i < n; i++) {
        struct dirent *ent = entries[i];
        char src[PATH_MAX_LEN];
        char child_rel[PATH_MAX_LEN];

        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            free(ent);
            continue;
        }
        if (snprintf(src, sizeof(src), "%s/%s", srcpath, ent->d_name) >= (int)sizeof(src)) {
            fprintf(stderr, "Warning: path too long for %s\n", ent->d_name);
            free(ent);
            continue;
        }
        if (rel[0])
            snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, ent->d_name);
        else
            snprintf(child_rel, sizeof(child_rel), "%s", ent->d_name);

        if (find_child(parent, ent->d_name) >= 0)
            die("duplicate name in one directory (merged source roots?)");

        struct stat st;
        /* lstat, not stat: a symlink must become a symlink in the image,
         * not a second copy of whatever it points at. */
        if (lstat(src, &st) != 0) {
            fprintf(stderr, "Warning: lstat %s failed (%s)\n", src,
                    strerror(errno));
            free(ent);
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            uint32_t idx = add_node(ent->d_name, child_rel, src, parent,
                                    JEXFS3_DIRENT_DIR, 0);
            scan_dir(src, child_rel, idx);
        } else if (S_ISREG(st.st_mode)) {
            add_node(ent->d_name, child_rel, src, parent,
                     JEXFS3_DIRENT_FILE, (uint64_t)st.st_size);
        } else if (S_ISLNK(st.st_mode)) {
            char target[LINK_MAX_LEN + 1];
            ssize_t len = readlink(src, target, LINK_MAX_LEN + 1);

            if (len < 0 || len > LINK_MAX_LEN) {
                fprintf(stderr, "Warning: symlink %s has no usable target\n",
                        src);
                free(ent);
                continue;
            }
            target[len] = '\0';
            uint32_t idx = add_node(ent->d_name, child_rel, src, parent,
                                    JEXFS3_DIRENT_LINK, (uint64_t)len);
            memcpy(nodes[idx].link_target, target, (size_t)len + 1);
        } else {
            fprintf(stderr, "Warning: skipping unsupported file %s\n", src);
        }
        free(ent);
    }
    free(entries);
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Data and inodes                                                    */
/* ------------------------------------------------------------------ */

static uint32_t alloc_blocks(uint32_t count)
{
    uint32_t start = next_block;
    if ((uint64_t)next_block + count >= total_blocks)
        die("image full while allocating data blocks");
    next_block += count;
    return start;
}

static uint32_t dir_entry_len(const char *name)
{
    return align4((uint32_t)sizeof(struct jexfs3_dirent) + (uint32_t)strlen(name));
}

static uint32_t count_children(uint32_t parent)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < node_count; i++)
        if (nodes[i].parent == parent && i != parent)
            count++;
    return count;
}

/**
 * fill_dir_data - Write one directory's entries into freshly allocated blocks.
 *
 * The entry list starts with "." and ".."; the final entry in each block is
 * stretched to the block boundary so the rec_len chain covers the whole
 * directory size, including padding.
 */
static void fill_dir_data(struct node *dir)
{
    struct {
        uint32_t hash;
        uint32_t inode;
        uint32_t logical;
        uint16_t offset;
        uint16_t next;
    } slots[JEXFS3_DIRHASH_ENTRIES];
    uint32_t slot_count = 0;
    uint32_t entry_count = 2 + count_children((uint32_t)(dir - nodes));
    uint32_t bytes = 0;

    bytes += dir_entry_len(".");
    bytes += dir_entry_len("..");
    for (uint32_t i = 0; i < node_count; i++)
        if (nodes[i].parent == (uint32_t)(dir - nodes) &&
            i != (uint32_t)(dir - nodes))
            bytes += dir_entry_len(nodes[i].name);

    uint32_t blocks = (bytes + JEXFS3_BLOCK_SIZE - 1) / JEXFS3_BLOCK_SIZE;
    if (blocks == 0)
        blocks = 1;

    dir->data_start  = alloc_blocks(blocks);
    dir->data_blocks = blocks;
    dir->size        = (uint64_t)blocks * JEXFS3_BLOCK_SIZE;

    /* Directories are contiguous by construction, so one inline extent
     * describes the whole thing. */
    dir->ext_count = 1;
    dir->inline_ext[0].logical  = 0;
    dir->inline_ext[0].physical = dir->data_start;
    dir->inline_ext[0].length   = (uint16_t)blocks;

    uint32_t written = 0;   /* entries written across all blocks */
    for (uint32_t b = 0; b < blocks; b++) {
        uint8_t *blk = block_ptr(dir->data_start + b);
        uint32_t off = 0;
        uint32_t last_off = 0;
        int have_last = 0;

        while (written < entry_count) {
            const char *name;
            uint32_t child = 0;
            uint8_t file_type;

            if (written == 0) {
                name = ".";
                child = dir->inode;
                file_type = JEXFS3_DIRENT_DIR;
            } else if (written == 1) {
                name = "..";
                child = nodes[dir->parent].inode;
                file_type = JEXFS3_DIRENT_DIR;
            } else {
                /* Children in node order, which scan_dir sorted per level. */
                uint32_t seen = 2;
                uint32_t i;
                for (i = 0; i < node_count; i++) {
                    if (nodes[i].parent != (uint32_t)(dir - nodes) ||
                        i == (uint32_t)(dir - nodes))
                        continue;
                    if (seen++ == written)
                        break;
                }
                name = nodes[i].name;
                child = nodes[i].inode;
                file_type = nodes[i].type;
            }

            uint32_t len = dir_entry_len(name);
            if (off + len > JEXFS3_BLOCK_SIZE)
                break;   /* stretch the previous entry and start a new block */

            struct jexfs3_dirent *de = (struct jexfs3_dirent *)(blk + off);
            de->inode = child;
            de->rec_len = (uint16_t)len;
            de->name_len = (uint8_t)strlen(name);
            de->file_type = file_type;
            memcpy(de->name, name, de->name_len);

            if (slot_count < JEXFS3_DIRHASH_ENTRIES) {
                slots[slot_count].hash = jexfs3_dirhash(name, strlen(name));
                slots[slot_count].inode = child;
                slots[slot_count].logical = b;
                slots[slot_count].offset = (uint16_t)off;
                slots[slot_count].next = 0;
                slot_count++;
            }

            last_off = off;
            have_last = 1;
            off += len;
            written++;
        }

        if (have_last) {
            struct jexfs3_dirent *last = (struct jexfs3_dirent *)(blk + last_off);
            last->rec_len = (uint16_t)(JEXFS3_BLOCK_SIZE - last_off);
        }
    }

    if (written != entry_count)
        die("directory entries did not fit (internal error)");

    if (build_dirhash && slot_count > 2 &&
        slot_count <= JEXFS3_DIRHASH_ENTRIES) {
        uint32_t index_block = alloc_blocks(1);
        struct jexfs3_dirhash_block *hb =
            (struct jexfs3_dirhash_block *)block_ptr(index_block);

        memset(hb, 0, JEXFS3_BLOCK_SIZE);
        hb->magic = JEXFS3_DIRHASH_MAGIC;
        hb->bucket_count = JEXFS3_DIRHASH_BUCKETS;
        hb->entry_count = (uint16_t)slot_count;
        for (uint32_t i = 0; i < slot_count; i++) {
            uint32_t bucket = slots[i].hash % JEXFS3_DIRHASH_BUCKETS;

            if (hb->buckets[bucket] == 0) {
                hb->buckets[bucket] = i + 1;
            } else {
                uint32_t last = hb->buckets[bucket] - 1;

                while (slots[last].next != 0)
                    last = slots[last].next - 1;
                slots[last].next = (uint16_t)(i + 1);
                hb->entries[last].next = slots[last].next;
            }
            hb->entries[i].hash = slots[i].hash;
            hb->entries[i].logical = slots[i].logical;
            hb->entries[i].offset = slots[i].offset;
            hb->entries[i].next = slots[i].next;
            hb->entries[i].inode = slots[i].inode;
        }
        hb->checksum = jexfs3_crc_zeroed(hb, JEXFS3_BLOCK_SIZE,
                                          JEXFS3_DIRHASH_CHECKSUM_OFF);
        dir->hash_root = index_block;
        dir->hash_count = (uint16_t)slot_count;
    }

    dir->data_crc = jexfs3_crc32c(0, block_ptr(dir->data_start),
                                   blocks * JEXFS3_BLOCK_SIZE);
}

static void fill_file_data(struct node *file)
{
    uint32_t blocks = (uint32_t)((file->size + JEXFS3_BLOCK_SIZE - 1)
                                  / JEXFS3_BLOCK_SIZE);
    struct jexfs3_extent *exts = NULL;

    file->data_blocks = blocks;
    if (blocks == 0)
        return;

    file->data_start = alloc_blocks(blocks);

    FILE *f = NULL;
    if (file->type != JEXFS3_DIRENT_LINK) {
        f = fopen(file->src, "rb");
        if (!f)
            die("cannot reopen source file");
    }

    uint32_t crc = 0;
    uint64_t left = file->size;
    for (uint32_t b = 0; b < blocks; b++) {
        uint8_t *blk = block_ptr(file->data_start + b);
        size_t want = left < JEXFS3_BLOCK_SIZE ? (size_t)left : JEXFS3_BLOCK_SIZE;

        memset(blk, 0, JEXFS3_BLOCK_SIZE);
        if (file->type == JEXFS3_DIRENT_LINK) {
            memcpy(blk, file->link_target + (file->size - left), want);
        } else if (fread(blk, 1, want, f) != want) {
            fprintf(stderr, "Error: short read on %s\n", file->src);
            exit(1);
        }
        crc = jexfs3_crc32c(crc, blk, (uint32_t)want);
        left -= want;
    }
    if (f)
        fclose(f);
    file->data_crc = crc;

    uint32_t max_run = max_extent_blocks ? max_extent_blocks : 65535u;
    uint32_t extent_count = (blocks + max_run - 1) / max_run;
    exts = (struct jexfs3_extent *)calloc(extent_count, sizeof(*exts));
    if (!exts)
        die("out of memory for extents");

    uint32_t logical = 0;
    uint32_t n = 0;
    while (logical < blocks) {
        uint32_t run = blocks - logical;
        if (run > max_run)
            run = max_run;
        exts[n].logical  = logical;
        exts[n].physical = file->data_start + logical;
        exts[n].length   = (uint16_t)run;
        n++;
        logical += run;
    }
    file->ext_count = n;

    if (n <= JEXFS3_INLINE_EXTENTS) {
        memcpy(file->inline_ext, exts, n * sizeof(*exts));
    } else if (n <= JEXFS3_EXTENT_ENTRIES) {
        uint32_t leaf = alloc_blocks(1);
        struct jexfs3_extent_block *eb =
            (struct jexfs3_extent_block *)block_ptr(leaf);
        memset(eb, 0, JEXFS3_BLOCK_SIZE);
        eb->magic = JEXFS3_EXTENT_MAGIC;
        eb->depth = 1;
        eb->count = (uint16_t)n;
        memcpy(eb->entries, exts, n * sizeof(*exts));
        eb->checksum = jexfs3_crc_zeroed(eb, JEXFS3_BLOCK_SIZE,
                                          JEXFS3_EXTENT_CHECKSUM_OFF);
        file->ext_root   = leaf;
        file->ext_depth  = 1;
        file->ext_blocks = 1;
    } else {
        /* Above 255 runs a root names leaf extent blocks.  A leaf's
         * logical coverage must fit the u16 interior length field, so
         * cap how many runs each leaf holds. */
        uint32_t per_leaf = 65535u / max_run;
        uint32_t leaf_count;
        uint32_t root;
        struct jexfs3_extent_block *rb;
        uint32_t idx = 0;
        uint32_t li = 0;

        if (per_leaf > JEXFS3_EXTENT_ENTRIES)
            per_leaf = JEXFS3_EXTENT_ENTRIES;
        if (per_leaf == 0)
            per_leaf = 1;
        leaf_count = (n + per_leaf - 1) / per_leaf;

        root = alloc_blocks(1);
        rb = (struct jexfs3_extent_block *)block_ptr(root);
        memset(rb, 0, JEXFS3_BLOCK_SIZE);
        rb->magic = JEXFS3_EXTENT_MAGIC;
        rb->depth = 2;
        rb->count = (uint16_t)leaf_count;

        while (idx < n) {
            uint32_t take = n - idx < per_leaf ? n - idx : per_leaf;
            uint32_t leaf = alloc_blocks(1);
            struct jexfs3_extent_block *lb =
                (struct jexfs3_extent_block *)block_ptr(leaf);
            uint32_t coverage = 0;

            for (uint32_t j = 0; j < take; j++)
                coverage += exts[idx + j].length;

            memset(lb, 0, JEXFS3_BLOCK_SIZE);
            lb->magic = JEXFS3_EXTENT_MAGIC;
            lb->depth = 1;
            lb->count = (uint16_t)take;
            memcpy(lb->entries, exts + idx, take * sizeof(*exts));
            lb->checksum = jexfs3_crc_zeroed(lb, JEXFS3_BLOCK_SIZE,
                                              JEXFS3_EXTENT_CHECKSUM_OFF);

            rb->entries[li].logical  = exts[idx].logical;
            rb->entries[li].physical = leaf;
            rb->entries[li].length   = (uint16_t)coverage;
            li++;
            idx += take;
        }
        rb->checksum = jexfs3_crc_zeroed(rb, JEXFS3_BLOCK_SIZE,
                                          JEXFS3_EXTENT_CHECKSUM_OFF);

        file->ext_root   = root;
        file->ext_depth  = 2;
        file->ext_count  = leaf_count;
        file->ext_blocks = 1 + leaf_count;
    }

    free(exts);
}

static uint32_t fnv1a(uint32_t hash, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len--) {
        hash ^= *p++;
        hash *= 16777619u;
    }
    return hash;
}

static void compute_uuid(uint8_t uuid[16])
{
    uint32_t h1 = 2166136261u;
    uint32_t h2 = 2166136261u;

    for (uint32_t i = 0; i < node_count; i++) {
        h1 = fnv1a(h1, nodes[i].rel, strlen(nodes[i].rel));
        h1 = fnv1a(h1, &nodes[i].type, 1);
        h1 = fnv1a(h1, &nodes[i].size, sizeof(nodes[i].size));
        h1 = fnv1a(h1, &nodes[i].data_crc, sizeof(nodes[i].data_crc));

        h2 = fnv1a(h2, nodes[i].name, strlen(nodes[i].name));
        h2 = fnv1a(h2, &nodes[i].inode, sizeof(nodes[i].inode));
    }

    memcpy(uuid, &h1, 4);
    memcpy(uuid + 4, &h2, 4);
    memcpy(uuid + 8, &h1, 4);
    memcpy(uuid + 12, &h2, 4);

    /* Mark it as a name-based UUID and set the RFC 4122 variant bits. */
    uuid[6] = (uint8_t)((uuid[6] & 0x0F) | 0x50);
    uuid[8] = (uint8_t)((uuid[8] & 0x3F) | 0x80);
}

int jexfs3_build_image(const char *output, uint32_t blocks,
                       uint32_t log_blocks, uint32_t split,
                       int hash, const char **dirs, uint32_t dir_count)
{
    total_blocks = blocks;
    journal_blocks = log_blocks;
    max_extent_blocks = split;
    build_dirhash = hash;

    if (total_blocks < 32)
        die("block_count must be at least 32");
    if (max_extent_blocks > 65535u)
        die("--split must be 1..65535");
    if (journal_blocks != 0 && journal_blocks < JEXFS3_JOURNAL_MIN_BLOCKS)
        die("--journal must be 0 or at least 4 blocks");

    if ((uint64_t)total_blocks * JEXFS3_BLOCK_SIZE > (uint64_t)SIZE_MAX)
        die("image too large for this host");

    size_t image_size = (size_t)total_blocks * JEXFS3_BLOCK_SIZE;
    img = (uint8_t *)calloc(1, image_size);
    if (!img)
        die("out of memory for the image");

    /* Root is inode 2; 0 and 1 are reserved. */
    next_inode = JEXFS3_ROOT_INODE;
    node_count = 0;
    (void)add_node("", "", "", 0, JEXFS3_DIRENT_DIR, 0);

    if (dir_count == 0)
        dirs[dir_count++] = "rootfs";
    for (uint32_t i = 0; i < dir_count; i++)
        scan_dir(dirs[i], "", 0);

    printf("JexFS v3: %s  blocks=%u  size=%zu bytes\n",
           output, total_blocks, image_size);

    /* Metadata layout.  Keep spare inodes so the image stays writable
     * after it is built; their bitmap bits stay clear. */
    uint32_t inode_count = next_inode + INODE_SPARE;
    uint32_t ib_blocks = (inode_count + 32767u) / 32768u;
    uint32_t bb_blocks = (total_blocks + 32767u) / 32768u;
    uint32_t it_blocks = (inode_count * JEXFS3_INODE_SIZE + JEXFS3_BLOCK_SIZE - 1)
                         / JEXFS3_BLOCK_SIZE;

    if (ib_blocks == 0) ib_blocks = 1;
    if (bb_blocks == 0) bb_blocks = 1;
    if (it_blocks == 0) it_blocks = 1;

    struct jexfs3_superblock *sb = sb_ptr();
    sb->inode_bitmap_start = 1;
    sb->inode_bitmap_blocks = ib_blocks;
    sb->block_bitmap_start = sb->inode_bitmap_start + ib_blocks;
    sb->block_bitmap_blocks = bb_blocks;
    sb->inode_table_start = sb->block_bitmap_start + bb_blocks;
    sb->inode_table_blocks = it_blocks;
    sb->journal_start = journal_blocks ? sb->inode_table_start + it_blocks : 0;
    sb->journal_blocks = journal_blocks;
    sb->first_data_block = sb->inode_table_start + it_blocks + journal_blocks;

    if (sb->first_data_block >= total_blocks - 1)
        die("block_count too small for the metadata region");

    write_journal_header();

    next_block = sb->first_data_block;

    /* Directory data first so children already have inode numbers. */
    for (uint32_t i = 0; i < node_count; i++)
        if (nodes[i].type == JEXFS3_DIRENT_DIR)
            fill_dir_data(&nodes[i]);

    for (uint32_t i = 0; i < node_count; i++) {
        struct node *n = &nodes[i];

        if (n->type == JEXFS3_DIRENT_DIR) {
            uint32_t subdirs = 0;
            for (uint32_t j = 0; j < node_count; j++)
                if (j != i && nodes[j].parent == i &&
                    nodes[j].type == JEXFS3_DIRENT_DIR)
                    subdirs++;
            n->links = 2 + subdirs;
            printf("  %-24s <dir>   %u block(s)%s\n",
                   n->rel[0] ? n->rel : "/", n->data_blocks,
                   n->hash_root ? " +hash" : "");
        } else {
            n->links = 1;
            fill_file_data(n);
            printf("  %-24s %6llu bytes  %u block(s), %u extent(s)%s\n",
                   n->rel, (unsigned long long)n->size, n->data_blocks,
                   n->ext_count,
                   n->ext_depth == 2 ? " (root+leaves)" :
                   n->ext_depth == 1 ? " (leaf)" :
                   n->type == JEXFS3_DIRENT_LINK ? " (link)" : "");
        }
    }

    /* Inode table. */
    for (uint32_t i = 0; i < node_count; i++) {
        struct node *n = &nodes[i];
        struct jexfs3_inode *inode = inode_ptr(n->inode);

        memset(inode, 0, JEXFS3_INODE_SIZE);
        if (n->type == JEXFS3_DIRENT_DIR)
            inode->mode = (uint16_t)(JEXFS3_TYPE_DIR | JEXFS3_IRUSR |
                                     JEXFS3_IWUSR | JEXFS3_IXUSR |
                                     JEXFS3_IRGRP | JEXFS3_IXGRP |
                                     JEXFS3_IROTH | JEXFS3_IXOTH);
        else if (n->type == JEXFS3_DIRENT_LINK)
            inode->mode = (uint16_t)(JEXFS3_TYPE_LINK | JEXFS3_IRUSR |
                                     JEXFS3_IWUSR | JEXFS3_IXUSR |
                                     JEXFS3_IRGRP | JEXFS3_IXGRP |
                                     JEXFS3_IROTH | JEXFS3_IXOTH);
        else
            inode->mode = (uint16_t)(JEXFS3_TYPE_FILE | JEXFS3_IRUSR |
                                     JEXFS3_IWUSR | JEXFS3_IRGRP |
                                     JEXFS3_IROTH);
        inode->links = (uint16_t)n->links;
        inode->generation = 1;
        inode->size = n->size;
        inode->blocks = n->data_blocks + n->ext_blocks + (n->hash_root ? 1u : 0u);
        inode->data_crc = n->data_crc;
        inode->extent_count = (uint16_t)n->ext_count;
        inode->extent_depth = n->ext_depth;
        inode->extent_root = n->ext_root;
        if (n->ext_count <= JEXFS3_INLINE_EXTENTS)
            memcpy(inode->inline_extents, n->inline_ext,
                   n->ext_count * sizeof(struct jexfs3_extent));
        inode->dir_hash_root = n->hash_root;
        inode->dir_hash_count = n->hash_count;

        inode->checksum = jexfs3_crc_zeroed(inode, JEXFS3_INODE_SIZE,
                                            JEXFS3_INODE_CHECKSUM_OFF);
        inode_bitmap_set(n->inode);
    }

    /* Inode numbers 0 and 1 are reserved; root is 2 and the bitmap keeps
     * the reserved bits clear so a scanner never expects inode records
     * that were never written. */

    /* Blocks 0..next_block-1 are metadata and data; the backup block is
     * reserved separately at the end. */
    for (uint32_t b = 0; b < next_block; b++)
        block_bitmap_set(b);
    block_bitmap_set(total_blocks - 1);

    /* Superblock. */
    compute_uuid(sb->uuid);
    sb->magic = JEXFS3_MAGIC;
    sb->version = JEXFS3_VERSION;
    sb->block_size = JEXFS3_BLOCK_SIZE;
    sb->total_blocks = total_blocks;
    sb->total_bytes = (uint64_t)total_blocks * JEXFS3_BLOCK_SIZE;
    sb->generation = 1;
    sb->feature_incompat = JEXFS3_FEATURE_INCOMPAT_EXTENTS
                           | JEXFS3_FEATURE_INCOMPAT_CRC32C
                           | (journal_blocks ?
                              JEXFS3_FEATURE_INCOMPAT_JOURNAL : 0u);
    for (uint32_t i = 0; i < node_count; i++)
        if (nodes[i].hash_root)
            sb->feature_compat |= JEXFS3_FEATURE_COMPAT_DIRHASH;
    sb->inode_count = inode_count;
    sb->inode_size = JEXFS3_INODE_SIZE;
    sb->root_inode = JEXFS3_ROOT_INODE;
    sb->checksum_type = 1;
    sb->backup_block = total_blocks - 1;
    sb->backup_generation = sb->generation;
    memcpy(sb->label, "JexOS rootfs", 12);

    sb->checksum = jexfs3_crc_zeroed(sb, JEXFS3_BLOCK_SIZE,
                                     JEXFS3_SB_CHECKSUM_OFF);
    memcpy(block_ptr(total_blocks - 1), sb, JEXFS3_BLOCK_SIZE);

    FILE *out = fopen(output, "wb");
    if (!out)
        die("cannot open output image");
    if (fwrite(img, 1, image_size, out) != image_size) {
        fclose(out);
        die("short write on output image");
    }
    fclose(out);

    printf("Done: %u entries, %u inodes, %u data/extent blocks used, "
           "%u journal block(s)\n",
           node_count, inode_count, next_block - sb->first_data_block,
           journal_blocks);
    free(img);
    img = NULL;
    return 0;
}
