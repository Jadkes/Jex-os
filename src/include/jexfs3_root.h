/**
 * @file jexfs3_root.h
 * @brief v2-shaped compatibility surface over a live JexFS v3 root.
 *
 * Purpose: shell, VFS and apps speak the v2 API -- uint16-ish inode
 * numbers, a cwd-relative namespace, and struct jex_inode.  When the root
 * is a v3 image the dispatcher in jexfs.c forwards here instead, so none
 * of those callers has to learn the v3 path rules.
 *
 * Design: every entry point takes the current directory inode explicitly
 * instead of reading cwd_inode.  Paths are made absolute by walking ".."
 * to the root, because v3 create/remove/rename address absolute paths.
 *
 * Thread-safety: the helpers call into the v3 driver, which takes its own
 * lock; callers must not hold that lock across an entry point.
 */

#ifndef JEXFS3_ROOT_H
#define JEXFS3_ROOT_H

#include <stdint.h>
#include "jexfs.h"

/** Resolve a name against @base; empty names return @base itself. */
int jexfs3root_open(uint32_t base, const char *name);

/** Read bytes from a v3 file inode. */
int jexfs3root_read(uint32_t inode, void *buf, uint32_t size, uint32_t offset);

/** Write bytes to a v3 file inode. */
int jexfs3root_write(uint32_t inode, const void *buf, uint32_t size,
                     uint32_t offset);

/** Create a file under @base, returning its inode or an existing one. */
int jexfs3root_create(uint32_t base, const char *name);

/** Create a directory under @base. */
int jexfs3root_mkdir(uint32_t base, const char *name);

/** Remove a file or empty directory under @base. */
int jexfs3root_remove(uint32_t base, const char *name);

/** Rename an entry, resolving both names against @base.  An existing
 *  destination is removed first, matching v2's replace-in-place. */
int jexfs3root_rename(uint32_t base, const char *old_name,
                      const char *new_name);

/** File size in bytes, or 0 when the inode cannot be read. */
int jexfs3root_get_size(uint32_t inode);

/** Print a directory in the v2 list format (names, trailing '/' on dirs). */
void jexfs3root_list_dir(uint32_t inode);

/** v2 readdir contract: one non-dot entry per call, size included. */
int jexfs3root_readdir(uint32_t dir_inode, uint32_t *offset,
                       jexfs_dirent_t *out);

/** Fill a v2 inode record from a v3 inode (mode/size/uid/times). */
void jexfs3root_stat(uint32_t inode, struct jex_inode *out);

#endif /* JEXFS3_ROOT_H */
