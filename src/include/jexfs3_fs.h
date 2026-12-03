/**
 * @file jexfs3_fs.h
 * @brief JexFS v3 kernel-side driver interface.
 *
 * The on-disk format lives in jexfs3.h; this header is the driver
 * interface.  A device supplies block read/write callbacks and the driver
 * validates the superblock, inodes, extents and data checksums before
 * serving lookups, directory iteration and file reads.  Phase 2b replaces
 * existing regular files through a journaled bitmap+inode transaction,
 * phase 2c creates and unlinks them, phase 2d writes ranges and appends
 * through a copy-on-write recomposition, and phase 2e creates and removes
 * empty directories.  Rename, directory growth and in-place growth are
 * later slices.
 */

#ifndef JEXFS3_FS_H
#define JEXFS3_FS_H

#include <stdint.h>
#include "jexfs3.h"

/**
 * struct jexfs3_device - backing store for a v3 mount.
 *
 * @read_block: read one 4 KB block; return 0 on success, negative on error
 * @write_block: write one 4 KB block; NULL on a read-only device
 * @flush: make prior writes durable; may be NULL
 * @ctx: caller data passed to every callback
 * @media_bytes: device size in bytes, or 0 when unknown
 *
 * A read-only device is enough when the journal is clean and no writes
 * are requested.  A dirty journal needs write_block for recovery; file
 * replacement needs write_block as well.
 */
struct jexfs3_device {
    int (*read_block)(void *ctx, uint32_t block, void *buf);
    int (*write_block)(void *ctx, uint32_t block, const void *buf);
    int (*flush)(void *ctx);
    void *ctx;
    uint64_t media_bytes;
};

/**
 * jexfs3_mount - validate a v3 image, replay the journal, and mount it.
 *
 * Reads the primary and backup superblocks, checks their checksums and
 * layout, replays a committed journal transaction when one is pending,
 * and validates the root inode.  A pending transaction on a read-only
 * device fails the mount with -EROFS rather than serving stale metadata.
 * On success the driver serves reads until jexfs3_unmount().
 *
 * @param dev Device description; must stay valid while mounted.
 * @return 0 on success, -EBUSY if already mounted, -EINVAL on a bad
 *         image, -EROFS when replay needs a write, -EIO when the device
 *         fails.
 */
int jexfs3_mount(const struct jexfs3_device *dev);

/** jexfs3_unmount - drop the current mount (no-op when not mounted). */
void jexfs3_unmount(void);

/** jexfs3_mounted - return 1 when an image is mounted, else 0. */
int jexfs3_mounted(void);

/**
 * jexfs3_superblock - copy the mounted superblock out.
 * @param out Destination (256 bytes)
 * @return 0 on success, -ENODEV when not mounted
 */
int jexfs3_superblock(struct jexfs3_superblock *out);

/**
 * jexfs3_lookup - resolve an absolute path to an inode number.
 *
 * @param path Absolute path using '/'
 * @param inode_out Receives the inode number
 * @return 0 on success, -ENOENT, -ENOTDIR, -ENAMETOOLONG, -ENODEV
 */
int jexfs3_lookup(const char *path, uint32_t *inode_out);

/**
 * jexfs3_read_file - read bytes from a regular file.
 *
 * @param inode Inode returned by jexfs3_lookup()
 * @param buf Destination
 * @param size Bytes requested
 * @param offset Byte offset into the file
 * @return Bytes read (may be short at EOF), or a negative errno
 */
int jexfs3_read_file(uint32_t inode, void *buf, uint32_t size,
                     uint64_t offset);

/**
 * jexfs3_replace_file - replace a regular file's contents.
 *
 * The new data is written before a journaled bitmap+inode transaction, so
 * a crash leaves the old file or the complete new one.  The image must
 * have a journal and a writable device.
 *
 * @param inode Inode returned by jexfs3_lookup()
 * @param buf New contents; may be NULL when size is 0
 * @param size New size in bytes
 * @return 0 on success, negative errno on failure
 */
int jexfs3_replace_file(uint32_t inode, const void *buf, uint64_t size);

/**
 * jexfs3_write_file - write a range of a regular file.
 *
 * Implemented as a copy-on-write recomposition: the old contents are read,
 * the new range is spliced in, a gap past EOF is zero-filled, and the
 * result replaces the file.  A crash leaves the old file or the complete
 * new one.  The cost is one full read and rewrite, so it is the correct
 * primitive, not yet the fast one.
 *
 * @param inode Inode returned by jexfs3_lookup()
 * @param buf Bytes to write; may be NULL only when size is 0
 * @param size Byte count
 * @param offset Start offset; writing past EOF zero-fills the gap
 * @return 0 on success, negative errno on failure
 */
int jexfs3_write_file(uint32_t inode, const void *buf, uint64_t size,
                      uint64_t offset);

/**
 * jexfs3_truncate - set a regular file's exact size.
 *
 * Shrinking keeps the leading bytes; growing zero-fills the new tail.
 * Like every write, it is a copy-on-write replacement, so a crash leaves
 * the old file or the complete new one.  The image must be writable and
 * carry a journal.
 *
 * @param inode Inode returned by jexfs3_lookup()
 * @param size New size in bytes
 * @return 0 on success, negative errno on failure
 */
int jexfs3_truncate(uint32_t inode, uint64_t size);

/**
 * jexfs3_create_file - create an empty regular file.
 *
 * The parent directory must already have room for the entry; directory
 * growth is a later phase.  The inode bitmap, inode record and directory
 * entry are one journal transaction.
 *
 * @param path Absolute path of the new file
 * @param inode_out Optional newly allocated inode number
 * @return 0 on success, -EEXIST when the name is taken, -ENOENT when the
 *         parent is missing, -ENOSPC when no inode or slot is free,
 *         negative errno on other failures
 */
int jexfs3_create_file(const char *path, uint32_t *inode_out);

/**
 * jexfs3_unlink_file - remove a regular file.
 *
 * On the last name this frees the file's data and extent blocks and turns
 * the directory entry into a free entry, all in one journal transaction.
 * While other hard links remain, only the link count falls and the data
 * stays.  Directories are rejected.
 *
 * @param path Absolute path of the file to remove
 * @return 0 on success, -ENOENT when absent, -EISDIR for a directory,
 *         negative errno on other failures
 */
int jexfs3_unlink_file(const char *path);

/**
 * jexfs3_link - add a second name for an existing regular file.
 *
 * The inode keeps its data and blocks; only the link count and the parent
 * directory change, in one journal transaction.  Directories cannot be
 * linked.  Both paths are resolved under the filesystem lock.
 *
 * @param target_path Absolute path of an existing regular file
 * @param new_path Absolute path of the new name
 * @return 0 on success, -EEXIST when the new name is taken, -ENOENT when
 *         the target or a parent is missing, -EISDIR when the target is a
 *         directory, -EMLINK when the count would overflow, -EROFS on a
 *         read-only device, negative errno on other failures
 */
int jexfs3_link(const char *target_path, const char *new_path);

/**
 * jexfs3_create_dir - create an empty directory.
 *
 * A full parent directory is grown by one data block.  The new directory
 * holds "." and ".." in one block, written before the inode; the parent's
 * link count rises by one.
 *
 * @param path Absolute path of the new directory
 * @param inode_out Optional newly allocated inode number
 * @return 0 on success, -EEXIST when the name is taken, -ENOENT when the
 *         parent is missing, -ENOTDIR when the parent is not a directory,
 *         -ENOSPC when no inode, block or slot is free, negative errno on
 *         other failures
 */
int jexfs3_create_dir(const char *path, uint32_t *inode_out);

/**
 * jexfs3_unlink_dir - remove an empty directory.
 *
 * Fails with -ENOTEMPTY when the directory still names anything other
 * than "." and "..".  The child's data block, inode bit and directory
 * entry go away together, and the parent's link count falls by one.
 *
 * @param path Absolute path of the directory to remove
 * @return 0 on success, -ENOENT when absent, -ENOTDIR when the parent is
 *         not a directory or the entry is not one, -ENOTEMPTY when the
 *         directory is not empty, negative errno on other failures
 */
int jexfs3_unlink_dir(const char *path);

/**
 * jexfs3_rename - rename a file or directory, optionally moving it.
 *
 * The target name must not exist.  Moving a directory updates its ".."
 * entry and both parents' link counts in the same transaction.  A
 * directory cannot be moved into its own subtree.
 *
 * @param old_path Absolute path of the entry to rename
 * @param new_path Absolute path of the new name
 * @return 0 on success, -ENOENT when the source or a parent is absent,
 *         -EEXIST when the target name is taken, -EINVAL for a cycle,
 *         negative errno on other failures
 */
int jexfs3_rename(const char *old_path, const char *new_path);

/**
 * jexfs3_readdir - iterate one directory entry at a time.
 *
 * @param inode Directory inode
 * @param offset Cookie: start at 0 and pass back unchanged each call
 * @param name Destination for the NUL-terminated name
 * @param name_cap Capacity of name (must be at least 2)
 * @param child_out Receives the entry's inode number
 * @param type_out Receives JEXFS3_DIRENT_FILE or JEXFS3_DIRENT_DIR
 * @return 1 on an entry, 0 at end of directory, negative errno on error
 */
int jexfs3_readdir(uint32_t inode, uint64_t *offset, char *name,
                   uint32_t name_cap, uint32_t *child_out, uint8_t *type_out);

/**
 * jexfs3_verify - full read-only consistency check.
 *
 * Walks every allocated inode, validates its checksum and extent list,
 * recomputes its data crc, checks directory entry chains and child
 * types, and confirms that every allocated inode is reachable from the
 * root.  Intended for tests and mkfs validation, not the hot path.
 *
 * @return 0 when clean, negative errno on the first inconsistency.
 */
int jexfs3_verify(void);

#endif /* JEXFS3_FS_H */
