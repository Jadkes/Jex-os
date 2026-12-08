/*
 * stdlib.h - Minimal libc declarations for the kernel-side Doom port
 *
 * Purpose: Doom's zone allocator and config code use malloc/free/realloc,
 *          atoi/atof, qsort and exit.  All memory comes from kmalloc so the
 *          game shares the kernel heap and its statistics.
 */

#ifndef JEXOS_DOOM_STDLIB_H
#define JEXOS_DOOM_STDLIB_H

#include <stddef.h>

#ifndef NULL
#define NULL ((void*)0)
#endif

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define RAND_MAX 0x7FFFFFFF

void* malloc(size_t size);
void free(void* ptr);
void* calloc(size_t count, size_t size);
void* realloc(void* ptr, size_t size);

int atoi(const char* str);
long atol(const char* str);
double atof(const char* str);
long strtol(const char* str, char** endptr, int base);
unsigned long strtoul(const char* str, char** endptr, int base);

int abs(int value);
long labs(long value);

void exit(int status) __attribute__((noreturn));
void abort(void) __attribute__((noreturn));
int system(const char* command);
char* getenv(const char* name);

int rand(void);
void srand(unsigned int seed);
void qsort(void* base, size_t count, size_t size,
           int (*compare)(const void*, const void*));

#endif /* JEXOS_DOOM_STDLIB_H */
