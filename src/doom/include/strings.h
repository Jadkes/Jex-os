/*
 * strings.h - Case-insensitive string helpers for the kernel-side Doom port
 */

#ifndef JEXOS_DOOM_STRINGS_H
#define JEXOS_DOOM_STRINGS_H

#include <stddef.h>

int strcasecmp(const char* a, const char* b);
int strncasecmp(const char* a, const char* b, size_t n);

#endif /* JEXOS_DOOM_STRINGS_H */
