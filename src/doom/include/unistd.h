/*
 * unistd.h - Minimal POSIX declarations for the kernel-side Doom port
 */

#ifndef JEXOS_DOOM_UNISTD_H
#define JEXOS_DOOM_UNISTD_H

#include <stddef.h>
#include <sys/types.h>

int close(int fd);
ssize_t read(int fd, void* buf, size_t count);
ssize_t write(int fd, const void* buf, size_t count);
off_t lseek(int fd, off_t offset, int whence);
int isatty(int fd);
int usleep(unsigned int usec);

#endif /* JEXOS_DOOM_UNISTD_H */
