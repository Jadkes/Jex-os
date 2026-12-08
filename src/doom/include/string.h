/*
 * string.h - Standard string declarations for the kernel-side Doom port
 *
 * The implementations already live in src/mm/kheap.c and src/doom/platform/
 * doom_libc.c; this header only gives Doom's compilation units the standard
 * prototypes.  Keeping it separate from src/include/string.h avoids pulling
 * kernel headers into third-party source.
 */

#ifndef JEXOS_DOOM_STRING_H
#define JEXOS_DOOM_STRING_H

#include <stddef.h>

void* memcpy(void* dest, const void* src, size_t n);
void* memmove(void* dest, const void* src, size_t n);
void* memset(void* dest, int c, size_t n);
int memcmp(const void* a, const void* b, size_t n);

size_t strlen(const char* str);
int strcmp(const char* a, const char* b);
int strncmp(const char* a, const char* b, size_t n);
char* strcpy(char* dest, const char* src);
char* strncpy(char* dest, const char* src, size_t n);
char* strcat(char* dest, const char* src);
char* strncat(char* dest, const char* src, size_t n);
char* strchr(const char* str, int c);
char* strrchr(const char* str, int c);
char* strstr(const char* haystack, const char* needle);
char* strtok(char* str, const char* delim);
size_t strspn(const char* str, const char* accept);
size_t strcspn(const char* str, const char* reject);

char* strdup(const char* str);
char* strndup(const char* str, size_t n);

#endif /* JEXOS_DOOM_STRING_H */
