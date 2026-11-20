/**
 * @file jexfs3_image.h
 * @brief Shared host-side builder for JexFS v3 disk images.
 *
 * Both mkjexfs3 (pack a host directory tree) and jexfs2to3 (convert a v2
 * image by first extracting it into a host tree) call the same builder, so
 * the on-disk layout, checksums and spare-inode policy cannot drift between
 * the two tools.
 */

#ifndef JEXFS3_IMAGE_H
#define JEXFS3_IMAGE_H

#include <stdint.h>

/*
 * jexfs3_build_image - pack source directories into one v3 image.
 *
 * @output: image path to create (truncated).
 * @total_blocks: image size in 4 KB blocks.
 * @journal_blocks: 0 for no journal, otherwise >= JEXFS3_JOURNAL_MIN_BLOCKS.
 * @max_extent_blocks: 0 for unlimited runs, otherwise cap each extent (used
 *                     by the test fixtures to exercise leaf/depth-2 trees).
 * @build_dirhash: nonzero to build optional on-disk directory hash indexes.
 * @dirs: host directories whose contents are merged into the image root.
 *        May have one spare slot: an empty list defaults to "rootfs".
 * @dir_count: number of entries in @dirs.
 *
 * Returns 0 on success.  An invalid argument or an allocation failure is
 * fatal: the reason is printed to stderr and the process exits.
 */
int jexfs3_build_image(const char *output, uint32_t total_blocks,
                       uint32_t journal_blocks, uint32_t max_extent_blocks,
                       int build_dirhash,
                       const char **dirs, uint32_t dir_count);

#endif /* JEXFS3_IMAGE_H */
