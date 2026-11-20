/**
 * @file mkjexfs3.c
 * @brief CLI front end for the shared JexFS v3 image builder.
 *
 * Usage:
 *   mkjexfs3 <output.img> <block_count> [--split=N] [--journal=N] [--hash] <source_dir...>
 *
 * --split=N caps each extent at N blocks (a test hook for the leaf and
 * depth-2 extent paths); production images leave it unset.  --journal=N
 * reserves N blocks (0 or at least 4) and initialises an empty journal
 * header.  --hash builds an optional per-directory hash index.  Multiple
 * source directories are merged into the image root.
 *
 * The format implementation lives in jexfs3_image.c so jexfs2to3 emits
 * exactly the same metadata and checksums.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "../src/include/jexfs3.h"
#include "jexfs3_image.h"

#define MAX_SOURCE_DIRS 16

static void die(const char *msg)
{
    fprintf(stderr, "Error: %s\n", msg);
    exit(1);
}

int main(int argc, char **argv)
{
    const char *dirs[MAX_SOURCE_DIRS + 1];
    uint32_t dir_count = 0;
    uint32_t blocks, split = 0, log_blocks = 0;
    int hash = 0;

    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s <output.img> <block_count> [--split=N] [--journal=N] [--hash] <source_dir...>\n",
                argv[0]);
        return 1;
    }

    blocks = (uint32_t)strtoul(argv[2], NULL, 0);
    for (int i = 3; i < argc; i++) {
        if (strncmp(argv[i], "--split=", 8) == 0)
            split = (uint32_t)strtoul(argv[i] + 8, NULL, 0);
        else if (strncmp(argv[i], "--journal=", 10) == 0)
            log_blocks = (uint32_t)strtoul(argv[i] + 10, NULL, 0);
        else if (strcmp(argv[i], "--hash") == 0)
            hash = 1;
        else if (dir_count < MAX_SOURCE_DIRS)
            dirs[dir_count++] = argv[i];
        else
            die("too many source directories");
    }

    return jexfs3_build_image(argv[1], blocks, log_blocks, split, hash,
                              dirs, dir_count);
}
