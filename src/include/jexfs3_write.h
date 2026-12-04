/**
 * @file jexfs3_write.h
 * @brief JexFS v3 writable path -- shared by the kernel and host tools.
 *
 * Purpose: one implementation of the allocation and ordered-write rules,
 * so the kernel, the crash simulator and any host tooling cannot disagree
 * about what a durable file replacement means.
 *
 * Phase 2b replaces the contents of an existing regular file.  Phase 2c
 * adds file creation and unlinking.  Phase 2d adds offset writes and
 * append.  Phase 2e adds directory creation and removal; directory
 * growth, rename and hard links build on the same transaction.
 *
 * Thread-safety: the implementation has no static buffers, but the journal
 * helpers it calls keep one.  The kernel serialises calls with its
 * filesystem lock; host tools are single-threaded.
 */

#ifndef JEXFS3_WRITE_H
#define JEXFS3_WRITE_H

#include <stdint.h>
#include <stddef.h>
#include "jexfs3.h"

/**
 * struct jexfs3_write_io - block access and scratch allocation for writes.
 *
 * @read_block: read one 4 KB block
 * @write_block: write one 4 KB block
 * @flush: make prior writes durable; may be NULL
 * @alloc: allocate scratch memory; required
 * @free: release it; required
 * @ctx: caller data passed to every callback
 */
struct jexfs3_write_io {
    int (*read_block)(void *ctx, uint32_t block, void *buf);
    int (*write_block)(void *ctx, uint32_t block, const void *buf);
    int (*flush)(void *ctx);
    void *(*alloc)(size_t size);
    void (*free)(void *ptr);
    void *ctx;
};

/**
 * jexfs3_image_replace_file - replace a regular file's contents.
 *
 * The new data goes to freshly allocated blocks, which are written and
 * flushed before any metadata is logged.  The block bitmap and the inode
 * are then committed as one journal transaction, so a crash leaves either
 * the old file or the complete new one, never a mix.
 *
 * The image must have a journal; writing to one without a journal returns
 * -ENOSYS.  The caller must not let another writer touch the image at the
 * same time.
 *
 * @param sb Validated superblock of the mounted image
 * @param io Block access and scratch allocation
 * @param inode_index Inode of an existing regular file
 * @param data New contents; may be NULL when size is 0
 * @param size New size in bytes
 * @return 0 on success, -EINVAL on a bad inode or image, -EISDIR when the
 *         inode is a directory, -ENOSPC when no block run or journal space
 *         is available, -EFBIG when the size needs more inline extents than
 *         the format has, -ENOSYS without a journal, -EROFS on a read-only
 *         device, -EIO on a device failure
 */
int jexfs3_image_replace_file(const struct jexfs3_superblock *sb,
                        const struct jexfs3_write_io *io,
                        uint32_t inode_index,
                        const void *data, uint64_t size);

/**
 * jexfs3_image_write_file - write a range of a regular file.
 *
 * Implemented as a copy-on-write recomposition: the old bytes are read,
 * the new range is spliced in, any gap past EOF becomes zeroes, and the
 * result goes through the replacement path.  A crash therefore leaves
 * either the old file or the complete new one, and no data block is
 * overwritten before the transaction commits.  The cost is one full read
 * and one full rewrite of the file per call.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param inode_index Inode of an existing regular file
 * @param data Bytes to write; may be NULL only when size is 0
 * @param size Byte count
 * @param offset Start offset; writing past EOF zero-fills the gap
 * @return 0 on success, -EINVAL on a bad inode or image, -EISDIR when the
 *         inode is a directory, -ENOSPC when free space or journal space
 *         runs out, -EFBIG when the range or file is too large,
 *         -ENOMEM when the recomposition buffer cannot be allocated,
 *         -ENOSYS without a journal, -EROFS on a read-only device,
 *         -EIO on a device failure
 */
int jexfs3_image_write_file(const struct jexfs3_superblock *sb,
                            const struct jexfs3_write_io *io,
                            uint32_t inode_index,
                            const void *data, uint64_t size,
                            uint64_t offset);

/**
 * jexfs3_image_truncate_file - set a regular file's exact size.
 *
 * The prefix of the old file is read into scratch memory and handed to
 * the replacement path, so the same ordered-data transaction applies:
 * a crash leaves the old file or the complete new one.  Extending a file
 * zero-fills the new tail, as truncate normally does.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param inode_index Inode of an existing regular file
 * @param size New size in bytes
 * @return 0 on success, -EINVAL on a bad inode or image, -EISDIR when the
 *         inode is a directory, -EFBIG when the size exceeds the image,
 *         -ENOMEM when the recomposition buffer cannot be allocated,
 *         -ENOSYS without a journal, -EROFS on a read-only device,
 *         -EIO on a device failure
 */
int jexfs3_image_truncate_file(const struct jexfs3_superblock *sb,
                               const struct jexfs3_write_io *io,
                               uint32_t inode_index, uint64_t size);

/**
 * jexfs3_image_create_file - add an empty regular file to a directory.
 *
 * The inode bitmap, the new inode record, the parent directory block and
 * the parent inode are committed as one journal transaction, so a crash
 * leaves the file either absent or complete.  A parent without room for
 * the entry is grown by one data block.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param parent_inode Inode of the directory that receives the entry
 * @param name Entry name, 1..JEXFS3_NAME_MAX bytes, no slash
 * @param inode_out Optional newly allocated inode number
 * @return 0 on success, -EEXIST when the name is taken, -ENOENT when the
 *         parent inode is not in use, -ENOTDIR when it is not a directory,
 *         -ENOSPC when no inode or directory slot is free, -ENOSYS without
 *         a journal, -EROFS on a read-only device, -EIO on failure
 */
int jexfs3_image_create_file(const struct jexfs3_superblock *sb,
                             const struct jexfs3_write_io *io,
                             uint32_t parent_inode, const char *name,
                             uint32_t *inode_out);

/**
 * jexfs3_image_symlink - add a symbolic link to a directory.
 *
 * The target string is stored as the new inode's data, so a symlink uses
 * the same extent map, data crc and ordered-write rule as a regular file.
 * The data block is written and flushed before the inode record and the
 * directory entry commit, so a crash leaves either no link or a complete
 * one.  A parent without room for the entry is grown by one data block.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param parent_inode Inode of the directory that receives the entry
 * @param name Entry name, 1..JEXFS3_NAME_MAX bytes, no slash
 * @param target Link target text, not NUL-terminated in the image
 * @param target_len Target length in bytes
 * @param inode_out Optional newly allocated inode number
 * @return 0 on success, -EINVAL for an empty target, -ENAMETOOLONG for a
 *         target above JEXFS3_SYMLINK_MAX_BYTES, -EEXIST when the name is
 *         taken, -ENOENT when the parent inode is not in use, -ENOTDIR
 *         when it is not a directory, -ENOSPC when no inode, block or
 *         directory slot is free, -ENOSYS without a journal, -EROFS on a
 *         read-only device, -EIO on failure
 */
int jexfs3_image_symlink(const struct jexfs3_superblock *sb,
                         const struct jexfs3_write_io *io,
                         uint32_t parent_inode, const char *name,
                         const char *target, uint32_t target_len,
                         uint32_t *inode_out);

/**
 * jexfs3_image_unlink_file - remove a file or symlink from a directory.
 *
 * The directory entry becomes a free entry.  When other hard links still
 * name the inode, only the link count falls and the data stays; on the
 * last name the inode bitmap bit is cleared and the file's data and
 * extent blocks return to the block bitmap, all in one journal
 * transaction.  The inode record itself is left on disk, as allocated
 * records are only meaningful with their bitmap bit set.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param parent_inode Inode of the directory holding the entry
 * @param name Entry name to remove
 * @return 0 on success, -ENOENT when the name is absent, -ENOTDIR when
 *         the parent is not a directory, -EISDIR for a directory entry,
 *         -ENOSYS without a journal, -EROFS on a read-only device,
 *         -EIO on failure
 */
int jexfs3_image_unlink_file(const struct jexfs3_superblock *sb,
                             const struct jexfs3_write_io *io,
                             uint32_t parent_inode, const char *name);

/**
 * jexfs3_image_link - add a second name for a file or symlink.
 *
 * The target inode keeps its data and extent blocks; only its link count
 * rises.  The new directory entry and the incremented inode record commit
 * in one journal transaction, so a crash leaves either one name or two,
 * never a name whose count disagrees with the directory.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param parent_inode Directory that receives the new entry
 * @param name New entry name, 1..JEXFS3_NAME_MAX bytes, no slash
 * @param target_inode Existing file or symlink to link
 * @return 0 on success, -EEXIST when the name is taken, -ENOENT when the
 *         parent or target is not in use, -EISDIR when the target is a
 *         directory, -EMLINK when the count would overflow, -ENOSPC when
 *         no directory slot or journal space is free, -ENOSYS without a
 *         journal, -EROFS on a read-only device, -EIO on failure
 */
int jexfs3_image_link(const struct jexfs3_superblock *sb,
                      const struct jexfs3_write_io *io,
                      uint32_t parent_inode, const char *name,
                      uint32_t target_inode);

/**
 * jexfs3_image_create_dir - add an empty directory to a directory.
 *
 * The new directory gets one data block holding "." and "..", written and
 * flushed before the inode that names it is logged.  The parent's link
 * count rises by one, because its entry count of subdirectories is what
 * the count describes.  The inode bitmap, block bitmap, new inode record,
 * parent directory block and parent inode commit as one transaction.
 *
 * A parent without room for the entry is grown by one data block.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param parent_inode Inode of the directory that receives the entry
 * @param name Entry name, 1..JEXFS3_NAME_MAX bytes, no slash
 * @param inode_out Optional newly allocated inode number
 * @return 0 on success, -EEXIST when the name is taken, -ENOENT when the
 *         parent inode is not in use, -ENOTDIR when it is not a directory,
 *         -ENOSPC when no inode or block is free,
 *         -ENOSYS without a journal, -EROFS on a read-only device,
 *         -EIO on failure
 */
int jexfs3_image_create_dir(const struct jexfs3_superblock *sb,
                            const struct jexfs3_write_io *io,
                            uint32_t parent_inode, const char *name,
                            uint32_t *inode_out);

/**
 * jexfs3_image_unlink_dir - remove an empty directory from a directory.
 *
 * The directory must be empty apart from "." and "..", and its link count
 * must be exactly 2; anything else returns -ENOTEMPTY.  The entry becomes
 * a free entry, the parent's link count falls by one, and the child's data
 * block and inode bitmap bit are released in the same transaction.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param parent_inode Inode of the directory holding the entry
 * @param name Entry name to remove
 * @return 0 on success, -ENOENT when the name is absent, -ENOTDIR when the
 *         parent is not a directory or the entry is not one, -ENOTEMPTY
 *         when the child still has entries, -ENOSYS without a journal,
 *         -EROFS on a read-only device, -EIO on failure
 */
int jexfs3_image_unlink_dir(const struct jexfs3_superblock *sb,
                            const struct jexfs3_write_io *io,
                            uint32_t parent_inode, const char *name);

/**
 * jexfs3_image_rename - rename an entry or move it to another directory.
 *
 * The inode and its data blocks do not move.  One transaction holds both
 * dirent edits, the link counts when the entry is a directory and that
 * directory's ".." entry.  An existing target name is not replaced.
 * Renaming within one directory rewrites the existing dirent when the new
 * name fits; otherwise the directory grows by one block.
 *
 * @param sb Validated superblock
 * @param io Block access and scratch allocation
 * @param old_parent Inode of the directory holding the entry
 * @param old_name Current entry name
 * @param new_parent Inode of the destination directory
 * @param new_name New entry name
 * @return 0 on success, -ENOENT when the source is absent, -EEXIST when
 *         the target name is taken, -EINVAL for a directory moved into
 *         its own subtree, -ENOTDIR when a parent is not a directory,
 *         -ENOSPC when the journal or image is full, -ENOSYS without a
 *         journal, -EROFS on a read-only device, -EIO on failure
 */
int jexfs3_image_rename(const struct jexfs3_superblock *sb,
                        const struct jexfs3_write_io *io,
                        uint32_t old_parent, const char *old_name,
                        uint32_t new_parent, const char *new_name);

#endif /* JEXFS3_WRITE_H */
