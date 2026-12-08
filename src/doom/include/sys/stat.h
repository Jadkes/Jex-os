/*
 * sys/stat.h - stat/mkdir shim for the kernel-side Doom port
 *
 * Doom only uses mkdir() to create its config directory and M_FileExists()
 * to probe paths; the FS has no stat() through the v2 API, so a missing file
 * is reported as such and directory creation is a harmless no-op.
 */

#ifndef JEXOS_DOOM_SYS_STAT_H
#define JEXOS_DOOM_SYS_STAT_H

#include <sys/types.h>

struct stat {
    mode_t st_mode;
    off_t  st_size;
};

#define S_IFMT  0170000
#define S_IFDIR 0040000
#define S_IFREG 0100000
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)

int mkdir(const char* path, mode_t mode);
int stat(const char* path, struct stat* buf);

#endif /* JEXOS_DOOM_SYS_STAT_H */
