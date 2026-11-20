/**
 * @file jexfs2to3.c
 * @brief Convert a JexFS v2 image into a JexFS v3 image.
 *
 * Reads a v2 image (1 KB blocks, u16 block numbers), walks every directory
 * reachable from the root using the kernel's direct/single/double-indirect
 * mapping, and extracts the files into a host tree.  That tree is handed to
 * the shared v3 builder (jexfs3_image.c), so the result obeys exactly the
 * same layout and checksum rules as a mkjexfs3 image.
 *
 * The output keeps the source image's byte capacity: a 64 MiB v2 image at
 * 1 KB/block becomes a 64 MiB v3 image at 4 KB/block.  Extraction also
 * gives jexfsck3 a reference tree for a byte-for-byte comparison:
 *
 *   jexfsck3 <v3.img> <tree>
 *
 * Usage:
 *   jexfs2to3 <v2.img> <v3.img> [--tree DIR] [--journal=N] [--hash]
 *
 * --tree keeps the extracted tree at DIR (created if needed).  Without it
 * a temporary tree is used and removed after the build.  --journal=N sets
 * the v3 journal size (0 or at least 4, default 64); --hash builds optional
 * directory hash indexes.  Mode bits, uid/gid and timestamps come from the
 * builder defaults, not the v2 inodes: v3 stores them but the converter's
 * contract is the directory tree and file contents.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include "../src/include/jexfs.h"
#include "../src/include/jexfs3.h"
#include "jexfs3_image.h"

#define MAX_PATH 1024
#define DEFAULT_JOURNAL_BLOCKS 64u

static uint8_t *v2img;
static size_t v2img_size;
static struct jex_superblock sb2;
static uint8_t *inode_used;
static uint8_t *visited_dirs;
static uint32_t files_converted;
static uint32_t dirs_converted;
static uint64_t bytes_converted;

static void die(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    fputs("jexfs2to3: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static const uint8_t *v2_block(uint32_t block)
{
    if (block >= sb2.total_blocks)
        die("block %u outside image (%u blocks)", block, sb2.total_blocks);
    if (((uint64_t)block + 1u) * BLOCK_SIZE > v2img_size)
        die("block %u outside image file", block);
    return v2img + (size_t)block * BLOCK_SIZE;
}

static struct jex_inode v2_inode(uint32_t index)
{
    struct jex_inode in;

    if (index >= sb2.total_inodes)
        die("inode %u outside table (%u inodes)", index, sb2.total_inodes);
    if (!inode_used[index])
        die("inode %u is not allocated", index);
    memcpy(&in, v2img + (size_t)sb2.inode_table_start * BLOCK_SIZE
                     + (size_t)index * JEXFS_INODE_SIZE, sizeof(in));
    return in;
}

/*
 * v2_bmap - map a logical block on a v2 inode to its physical block.
 *
 * Mirrors jexfs_bmap() in src/fs/jexfs.c: eight direct pointers, one
 * 512-entry indirect table, then a 512-entry double-indirect root.  A zero
 * pointer denotes a hole, which the extractor materialises as zero bytes.
 */
static uint32_t v2_bmap(const struct jex_inode *in, uint32_t logical)
{
    uint32_t table;

    if (logical < JEXFS_DIRECT_COUNT)
        return in->direct_blocks[logical];
    logical -= JEXFS_DIRECT_COUNT;
    if (logical < JEXFS_INDIRECT_ENTRIES) {
        table = in->indirect_block;
        return table ? le16(v2_block(table) + logical * 2u) : 0;
    }
    logical -= JEXFS_INDIRECT_ENTRIES;
    if (logical >= JEXFS_INDIRECT_ENTRIES * JEXFS_INDIRECT_ENTRIES)
        die("v2 file logical block overflow");
    table = in->double_indirect;
    if (!table)
        return 0;
    uint32_t leaf = le16(v2_block(table) + (logical / JEXFS_INDIRECT_ENTRIES) * 2u);
    return leaf ? le16(v2_block(leaf) + (logical % JEXFS_INDIRECT_ENTRIES) * 2u) : 0;
}

static void make_path(char *out, size_t out_len, const char *parent,
                      const char *name)
{
    if (snprintf(out, out_len, "%s/%s", parent, name) >= (int)out_len)
        die("path too long at %s/%s", parent, name);
}

static void extract_file(uint32_t index, const char *path)
{
    struct jex_inode in = v2_inode(index);
    uint8_t zeros[BLOCK_SIZE];
    uint64_t left = in.size;
    uint32_t logical = 0;
    FILE *out;

    if ((in.mode & JEXFS_TYPE_MASK) != JEXFS_TYPE_FILE)
        die("inode %u is not a file", index);
    out = fopen(path, "wb");
    if (!out)
        die("cannot create %s (%s)", path, strerror(errno));

    memset(zeros, 0, sizeof(zeros));
    while (left) {
        size_t take = left < BLOCK_SIZE ? (size_t)left : BLOCK_SIZE;
        uint32_t phys = v2_bmap(&in, logical);
        const uint8_t *src = phys ? v2_block(phys) : zeros;

        if (fwrite(src, 1, take, out) != take)
            die("short write on %s", path);
        left -= take;
        logical++;
    }
    if (fclose(out) != 0)
        die("cannot close %s", path);

    files_converted++;
    bytes_converted += in.size;
}

static void extract_dir(uint32_t index, const char *host_path,
                        const char *rel, int depth)
{
    struct jex_inode in = v2_inode(index);
    uint32_t off = 0;

    if ((in.mode & JEXFS_TYPE_MASK) != JEXFS_TYPE_DIR)
        die("inode %u is not a directory", index);
    if (depth > 32)
        die("directory nesting too deep at %s", rel);
    if (visited_dirs[index])
        die("directory cycle at inode %u (%s)", index, rel);
    visited_dirs[index] = 1;
    dirs_converted++;

    /* v2 dirents are a dense 5-byte-header chain; di.size is the only end
     * marker, matching jexfs_find_entry() in the kernel. */
    while (off + 5 <= in.size) {
        uint32_t bo = off % BLOCK_SIZE;
        uint32_t phys = v2_bmap(&in, off / BLOCK_SIZE);
        const uint8_t *buf;
        uint16_t child_ino, name_len;
        uint8_t file_type;
        char name[256];
        char child_host[MAX_PATH];
        char child_rel[MAX_PATH];

        if (!phys)
            break;                       /* hole: no more entries */
        if (bo + 5 > BLOCK_SIZE) {
            off += BLOCK_SIZE - bo;
            continue;
        }
        buf = v2_block(phys);
        child_ino = le16(buf + bo);
        name_len = le16(buf + bo + 2);
        file_type = buf[bo + 4];

        if (child_ino == 0 && name_len == 0) {
            off += 5;                    /* padding or a tombstone */
            continue;
        }
        if (name_len == 0 || name_len >= sizeof(name) ||
            bo + 5u + name_len > BLOCK_SIZE)
            die("malformed dirent at %s offset %u", rel, off);
        memcpy(name, buf + bo + 5, name_len);
        name[name_len] = '\0';

        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            off += 5u + name_len;
            continue;
        }
        if (strchr(name, '/') != NULL || strchr(name, '\\') != NULL)
            die("unsafe name '%s' in %s", name, rel);

        make_path(child_host, sizeof(child_host), host_path, name);
        if (rel[0])
            snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, name);
        else
            snprintf(child_rel, sizeof(child_rel), "%s", name);

        if (file_type == JEXFS_DIRENT_DIR) {
            if (mkdir(child_host, 0755) != 0 && errno != EEXIST)
                die("cannot create directory %s (%s)", child_host, strerror(errno));
            extract_dir(child_ino, child_host, child_rel, depth + 1);
        } else if (file_type == JEXFS_DIRENT_FILE) {
            extract_file(child_ino, child_host);
        } else {
            die("unknown file type %u for %s", file_type, child_rel);
        }
        off += 5u + name_len;
    }
}

static void load_image(const char *path)
{
    FILE *in = fopen(path, "rb");
    uint64_t image_bytes;
    uint32_t bitmap_bytes;

    if (!in)
        die("cannot open %s (%s)", path, strerror(errno));
    if (fseek(in, 0, SEEK_END) != 0)
        die("cannot seek %s", path);
    long size = ftell(in);
    if (size < 0 || fseek(in, 0, SEEK_SET) != 0)
        die("cannot size %s", path);
    v2img_size = (size_t)size;
    v2img = malloc(v2img_size);
    if (!v2img)
        die("out of memory for the v2 image");
    if (fread(v2img, 1, v2img_size, in) != v2img_size)
        die("short read on %s", path);
    fclose(in);

    if (v2img_size < 2u * BLOCK_SIZE)
        die("image too small for a v2 superblock");
    memcpy(&sb2, v2img + BLOCK_SIZE, sizeof(sb2));
    if (sb2.magic != JEXFS_MAGIC)
        die("not a JexFS v2 image (magic %08x)", sb2.magic);
    if (sb2.inode_size != JEXFS_INODE_SIZE || sb2.total_blocks == 0 ||
        sb2.total_inodes == 0 || sb2.data_start == 0)
        die("invalid v2 superblock");
    image_bytes = (uint64_t)sb2.total_blocks * BLOCK_SIZE;
    if (image_bytes > v2img_size)
        die("superblock wants %llu bytes, image has %zu",
            (unsigned long long)image_bytes, v2img_size);

    bitmap_bytes = sb2.bitmap_blocks * BLOCK_SIZE;
    if ((uint64_t)sb2.inode_bitmap_start * BLOCK_SIZE + BLOCK_SIZE > v2img_size ||
        (uint64_t)sb2.block_bitmap_start * BLOCK_SIZE + bitmap_bytes > v2img_size ||
        (uint64_t)sb2.inode_table_start * BLOCK_SIZE
            + (uint64_t)sb2.total_inodes * JEXFS_INODE_SIZE > v2img_size)
        die("v2 metadata layout outside image");

    inode_used = calloc(1, sb2.total_inodes);
    visited_dirs = calloc(1, sb2.total_inodes);
    if (!inode_used || !visited_dirs)
        die("out of memory for inode bitmaps");
    const uint8_t *ib = v2img + (size_t)sb2.inode_bitmap_start * BLOCK_SIZE;
    for (uint32_t i = 1; i < sb2.total_inodes; i++)
        inode_used[i] = (uint8_t)((ib[i / 8u] >> (i % 8u)) & 1u);
    if (!inode_used[1])
        die("v2 root inode is not allocated");
}

static void remove_tree(const char *path)
{
    DIR *dir = opendir(path);
    struct dirent *ent;

    if (!dir)
        return;
    while ((ent = readdir(dir)) != NULL) {
        char child[MAX_PATH];

        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        make_path(child, sizeof(child), path, ent->d_name);
        struct stat st;
        if (lstat(child, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
            remove_tree(child);
        else
            unlink(child);
    }
    closedir(dir);
    rmdir(path);
}

int main(int argc, char **argv)
{
    const char *tree = NULL;
    char temp_tree[] = "/tmp/jexfs2to3.XXXXXX";
    uint32_t journal = DEFAULT_JOURNAL_BLOCKS;
    int hash = 0;
    uint32_t v3_blocks;
    const char *dirs[2];

    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s <v2.img> <v3.img> [--tree DIR] [--journal=N] [--hash]\n",
                argv[0]);
        return 1;
    }
    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--tree") == 0 && i + 1 < argc) {
            tree = argv[++i];
        } else if (strncmp(argv[i], "--journal=", 10) == 0) {
            journal = (uint32_t)strtoul(argv[i] + 10, NULL, 0);
        } else if (strcmp(argv[i], "--hash") == 0) {
            hash = 1;
        } else {
            fprintf(stderr,
                    "Usage: %s <v2.img> <v3.img> [--tree DIR] [--journal=N] [--hash]\n",
                    argv[0]);
            return 1;
        }
    }
    if ((journal != 0 && journal < JEXFS3_JOURNAL_MIN_BLOCKS))
        die("--journal must be 0 or at least %u", JEXFS3_JOURNAL_MIN_BLOCKS);

    load_image(argv[1]);
    if (sb2.total_blocks % (JEXFS3_BLOCK_SIZE / BLOCK_SIZE) != 0)
        die("v2 block count is not a multiple of the v3 block ratio");
    v3_blocks = sb2.total_blocks / (JEXFS3_BLOCK_SIZE / BLOCK_SIZE);

    if (tree) {
        if (mkdir(tree, 0755) != 0 && errno != EEXIST)
            die("cannot create tree %s (%s)", tree, strerror(errno));
    } else {
        tree = mkdtemp(temp_tree);
        if (!tree)
            die("cannot create a temporary tree (%s)", strerror(errno));
    }

    printf("jexfs2to3: %s -> %s (%u v2 blocks -> %u v3 blocks)\n",
           argv[1], argv[2], sb2.total_blocks, v3_blocks);
    extract_dir(1, tree, "", 0);

    dirs[0] = tree;
    jexfs3_build_image(argv[2], v3_blocks, journal, 0, hash, dirs, 1);

    printf("jexfs2to3: converted %u file(s), %u dir(s), %llu byte(s); tree %s\n",
           files_converted, dirs_converted, (unsigned long long)bytes_converted,
           tree);
    if (tree == temp_tree)
        remove_tree(tree);

    free(inode_used);
    free(visited_dirs);
    free(v2img);
    return 0;
}
