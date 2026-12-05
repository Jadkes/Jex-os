/**
 * @file jexfs3_root.c
 * @brief Adapt a live JexFS v3 root to the v2 kernel API.
 *
 * Purpose: the shell, the VFS and user apps were written against v2:
 * they hold small inode numbers, resolve names against cwd_inode, and
 * read struct jex_inode.  Booting v3 as the root would otherwise mean
 * rewriting all of them at once.
 *
 * Design: v3 addresses absolute paths, so the relative calls build an
 * absolute path by walking ".." up from the current directory and
 * prepending each component.  A directory has exactly one parent, so the
 * walk is unambiguous; `build_abspath` fails loudly rather than guessing
 * when a parent link is missing.  Reads, writes and metadata come straight
 * from the v3 driver.
 *
 * Thread-safety: no v3 lock is held across an entry point.  The path walk
 * and the operation that follows are separate calls; a concurrent rename
 * can move a component between them, exactly as it can on v2.
 */

#define pr_fmt(fmt) "[JEXFS3] " fmt
#include "jexfs3_root.h"
#include "jexfs3_fs.h"
#include "jexfs3.h"
#include "kheap.h"
#include "terminal.h"
#include "string.h"
#include <jexos/errno.h>

/* Parent chains in this tree are shallow; the cap only catches a corrupt
 * image whose ".." links form a loop. */
#define ROOT_MAX_DEPTH 128u

static uint16_t root_mode(const struct jexfs3_inode *in)
{
    uint16_t mode;

    switch (in->mode & JEXFS3_TYPE_MASK) {
    case JEXFS3_TYPE_DIR:
        mode = JEXFS_TYPE_DIR;
        break;
    case JEXFS3_TYPE_LINK:
        /* v2 has no link type; report a plain file so callers that only
         * test "is a directory" keep working. */
    default:
        mode = JEXFS_TYPE_FILE;
        break;
    }

    if (in->mode & JEXFS3_IRUSR) mode |= JEXFS_IRUSR;
    if (in->mode & JEXFS3_IWUSR) mode |= JEXFS_IWUSR;
    if (in->mode & JEXFS3_IXUSR) mode |= JEXFS_IXUSR;
    if (in->mode & JEXFS3_IRGRP) mode |= JEXFS_IRGRP;
    if (in->mode & JEXFS3_IWGRP) mode |= JEXFS_IWGRP;
    if (in->mode & JEXFS3_IXGRP) mode |= JEXFS_IXGRP;
    if (in->mode & JEXFS3_IROTH) mode |= JEXFS_IROTH;
    if (in->mode & JEXFS3_IWOTH) mode |= JEXFS_IWOTH;
    if (in->mode & JEXFS3_IXOTH) mode |= JEXFS_IXOTH;
    return mode;
}

void jexfs3root_stat(uint32_t inode, struct jex_inode *out)
{
    struct jexfs3_inode vin;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (jexfs3_get_inode(inode, &vin) != 0)
        return;

    out->mode = root_mode(&vin);
    out->uid = vin.uid;
    out->gid = vin.gid;
    out->size = (uint32_t)vin.size;
    out->atime = vin.atime;
    out->mtime = vin.mtime;
    out->ctime = vin.ctime;
}

int jexfs3root_open(uint32_t base, const char *name)
{
    struct jexfs3_inode vin;
    uint32_t inode;
    size_t len;
    int dir_form = 0;
    int rc;

    if (!name || name[0] == '\0')
        return (int)base;

    rc = jexfs3_lookup_at(base, name, &inode);
    if (rc != 0)
        return rc;

    /* POSIX: "file/" is ENOTDIR, not the file.  v2 enforces this in
     * open_nolock and callers rely on it for path checks. */
    len = strlen(name);
    while (len > 0 && name[len - 1] == '/') {
        len--;
        dir_form = 1;
    }
    if (dir_form) {
        rc = jexfs3_get_inode(inode, &vin);
        if (rc != 0)
            return rc;
        if ((vin.mode & JEXFS3_TYPE_MASK) != JEXFS3_TYPE_DIR)
            return -ENOTDIR;
    }
    return (int)inode;
}

int jexfs3root_read(uint32_t inode, void *buf, uint32_t size, uint32_t offset)
{
    return jexfs3_read_file(inode, buf, size, offset);
}

int jexfs3root_write(uint32_t inode, const void *buf, uint32_t size,
                     uint32_t offset)
{
    int rc = jexfs3_write_file(inode, buf, size, offset);

    /* v2 returns the byte count; v3 returns 0 on success.  Callers such as
     * the self-tests compare against the requested length. */
    return rc == 0 ? (int)size : rc;
}

/*
 * dir_parent - read a directory's ".." entry.
 *
 * Directory creation always writes "..", so a missing one means the image
 * is inconsistent; returning -EIO keeps the caller from inventing a path.
 */
static int dir_parent(uint32_t dir, uint32_t *parent)
{
    char name[JEXFS3_NAME_MAX + 1];
    uint64_t cookie = 0;
    uint32_t child;
    uint8_t type;
    int rc;

    for (;;) {
        rc = jexfs3_readdir(dir, &cookie, name, sizeof(name), &child, &type);
        if (rc < 0)
            return rc;
        if (rc == 0)
            break;
        if (strcmp(name, "..") == 0) {
            *parent = child;
            return 0;
        }
    }
    return -EIO;
}

/* dir_child_name - find the name @child is stored under inside @parent. */
static int dir_child_name(uint32_t parent, uint32_t child, char *out,
                          uint32_t cap)
{
    char name[JEXFS3_NAME_MAX + 1];
    uint64_t cookie = 0;
    uint32_t inode;
    uint8_t type;
    size_t len;
    int rc;

    for (;;) {
        rc = jexfs3_readdir(parent, &cookie, name, sizeof(name), &inode,
                            &type);
        if (rc < 0)
            return rc;
        if (rc == 0)
            break;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (inode != child)
            continue;
        len = strlen(name);
        if (len + 1 > cap)
            return -ENAMETOOLONG;
        memcpy(out, name, len + 1);
        return 0;
    }
    return -EIO;
}

/* prepend_component - turn "old" into "/name/old" in place. */
static int prepend_component(char *out, uint32_t cap, const char *name)
{
    size_t name_len = strlen(name);
    size_t old_len = strlen(out);

    if (old_len + name_len + 2 > cap)
        return -ENAMETOOLONG;
    memmove(out + name_len + 1, out, old_len + 1);
    out[0] = '/';
    memcpy(out + 1, name, name_len);
    return 0;
}

static int build_abspath(uint32_t inode, char *out, uint32_t cap)
{
    uint32_t current = inode;
    uint32_t depth = 0;

    if (cap < 2)
        return -ENAMETOOLONG;
    out[0] = '\0';

    while (current != JEXFS3_ROOT_INODE) {
        char name[JEXFS3_NAME_MAX + 1];
        uint32_t parent;
        int rc;

        if (++depth > ROOT_MAX_DEPTH)
            return -ELOOP;
        rc = dir_parent(current, &parent);
        if (rc != 0)
            return rc;
        rc = dir_child_name(parent, current, name, sizeof(name));
        if (rc != 0)
            return rc;
        rc = prepend_component(out, cap, name);
        if (rc != 0)
            return rc;
        current = parent;
    }

    if (out[0] == '\0') {
        out[0] = '/';
        out[1] = '\0';
    }
    return 0;
}

/* path_join - make @name absolute, resolving a relative name from @base.
 *
 * The driver stack is too small for a 4 KB path, so the ancestor walk
 * builds into a heap buffer that the caller frees via alloc_abspath. */
static int path_join(uint32_t base, const char *name, char *out, uint32_t cap)
{
    char *cwd;
    size_t name_len = strlen(name);
    size_t cwd_len;
    int rc;

    if (name[0] == '/') {
        if (name_len + 1 > cap)
            return -ENAMETOOLONG;
        memcpy(out, name, name_len + 1);
        return 0;
    }

    cwd = (char *)kmalloc(JEXFS3_PATH_MAX + 1);
    if (!cwd)
        return -ENOMEM;
    rc = build_abspath(base, cwd, JEXFS3_PATH_MAX + 1);
    if (rc != 0) {
        kfree(cwd);
        return rc;
    }
    cwd_len = strlen(cwd);

    if (cwd_len == 1 && cwd[0] == '/') {
        if (1 + name_len + 1 > cap)
            rc = -ENAMETOOLONG;
        else {
            out[0] = '/';
            memcpy(out + 1, name, name_len + 1);
        }
    } else if (cwd_len + 1 + name_len + 1 > cap) {
        rc = -ENAMETOOLONG;
    } else {
        memcpy(out, cwd, cwd_len);
        out[cwd_len] = '/';
        memcpy(out + cwd_len + 1, name, name_len + 1);
    }

    kfree(cwd);
    return rc;
}

/* alloc_abspath - allocate and fill an absolute path from @base + @name. */
static int alloc_abspath(uint32_t base, const char *name, char **out)
{
    char *path = (char *)kmalloc(JEXFS3_PATH_MAX + 1);
    int rc;

    if (!path)
        return -ENOMEM;
    rc = path_join(base, name, path, JEXFS3_PATH_MAX + 1);
    if (rc != 0) {
        kfree(path);
        return rc;
    }
    *out = path;
    return 0;
}

int jexfs3root_create(uint32_t base, const char *name)
{
    char *path;
    uint32_t inode = 0;
    int existing;
    int rc;

    if (!name || name[0] == '\0')
        return -EINVAL;

    /* v2 create() returns the inode when the name already exists, which
     * shell startup relies on when it reopens its history file. */
    existing = jexfs3root_open(base, name);
    if (existing >= 0)
        return existing;
    if (existing != -ENOENT)
        return existing;

    rc = alloc_abspath(base, name, &path);
    if (rc != 0)
        return rc;
    rc = jexfs3_create_file(path, &inode);
    kfree(path);
    if (rc == -EEXIST) {
        /* Either a create race between the lookup and the commit, or a
         * name that exists but does not resolve (a dangling symlink).
         * Return the winner when it resolves; a dangling link must keep
         * reporting EEXIST rather than pretending the name is free. */
        existing = jexfs3root_open(base, name);
        return existing >= 0 ? existing : -EEXIST;
    }
    if (rc != 0)
        return rc;
    return (int)inode;
}

int jexfs3root_mkdir(uint32_t base, const char *name)
{
    char *path;
    uint32_t inode = 0;
    int rc;

    if (!name || name[0] == '\0')
        return -EINVAL;
    rc = alloc_abspath(base, name, &path);
    if (rc != 0)
        return rc;
    rc = jexfs3_create_dir(path, &inode);
    kfree(path);
    if (rc != 0)
        return rc;
    /* v2 mkdir reports only success/failure; the inode is not the result. */
    return 0;
}

int jexfs3root_remove(uint32_t base, const char *name)
{
    char *path;
    int rc;

    if (!name || name[0] == '\0')
        return -EINVAL;
    rc = alloc_abspath(base, name, &path);
    if (rc != 0)
        return rc;

    /* The entry is addressed by name, so a final symlink is removed rather
     * than followed.  unlink_file rejects directories with -EISDIR, which
     * is the only case that needs the directory path. */
    rc = jexfs3_unlink_file(path);
    if (rc == -EISDIR)
        rc = jexfs3_unlink_dir(path);
    kfree(path);
    return rc;
}

int jexfs3root_rename(uint32_t base, const char *old_name,
                      const char *new_name)
{
    char *old_path;
    char *new_path;
    int rc;

    if (!old_name || !new_name || old_name[0] == '\0' || new_name[0] == '\0')
        return -EINVAL;
    rc = alloc_abspath(base, old_name, &old_path);
    if (rc != 0)
        return rc;
    rc = alloc_abspath(base, new_name, &new_path);
    if (rc != 0) {
        kfree(old_path);
        return rc;
    }
    rc = jexfs3_rename(old_path, new_path);
    if (rc == -EEXIST) {
        /* v2's rename rewrote the source entry in place and left any
         * existing destination alone; v3 refuses to replace instead.
         * Remove the destination and retry so mv keeps working.  This is
         * not atomic: a crash between the two steps leaves the target
         * gone, and two names for one inode collapse to one. */
        if (jexfs3root_remove(base, new_name) == 0)
            rc = jexfs3_rename(old_path, new_path);
    }
    kfree(old_path);
    kfree(new_path);
    return rc;
}

int jexfs3root_get_size(uint32_t inode)
{
    struct jexfs3_inode vin;

    if (jexfs3_get_inode(inode, &vin) != 0)
        return 0;
    return (int)vin.size;
}

void jexfs3root_list_dir(uint32_t inode)
{
    jexfs_dirent_t entry;
    uint32_t offset = 0;
    int rc;

    rc = jexfs3root_readdir(inode, &offset, &entry);
    if (rc < 0) {
        terminal_writestring("(not a directory)\n");
        return;
    }

    while (rc == 1) {
        terminal_writestring(entry.name);
        if (entry.type == JEXFS_DIRENT_DIR)
            terminal_putchar('/');
        terminal_writestring("  ");
        rc = jexfs3root_readdir(inode, &offset, &entry);
    }
    terminal_writestring("\n");
}

int jexfs3root_readdir(uint32_t dir_inode, uint32_t *offset,
                       jexfs_dirent_t *out)
{
    char name[JEXFS3_NAME_MAX + 1];
    struct jexfs3_inode child;
    uint64_t cookie;
    uint32_t inode;
    uint8_t type;
    size_t copy;
    int rc;

    if (!offset || !out)
        return -EINVAL;

    cookie = *offset;
    for (;;) {
        rc = jexfs3_readdir(dir_inode, &cookie, name, sizeof(name), &inode,
                            &type);
        if (rc <= 0) {
            *offset = (uint32_t)cookie;
            return rc;
        }
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;

        copy = strlen(name);
        if (copy >= JEXFS_NAME_MAX)
            copy = JEXFS_NAME_MAX - 1;
        memcpy(out->name, name, copy);
        out->name[copy] = '\0';
        out->inode = inode;
        out->type = (type == JEXFS3_DIRENT_DIR) ? JEXFS_DIRENT_DIR
                                                : JEXFS_DIRENT_FILE;
        out->size = 0;
        if (jexfs3_get_inode(inode, &child) == 0)
            out->size = (uint32_t)child.size;

        *offset = (uint32_t)cookie;
        return 1;
    }
}
