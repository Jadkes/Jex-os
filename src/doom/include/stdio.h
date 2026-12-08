/*
 * stdio.h - Minimal stdio shim for the kernel-side Doom port
 *
 * Purpose: doomgeneric and its file code call fopen/fread/fseek/fprintf.
 *          The kernel has no stdio, so this header and doom_libc.c provide
 *          just enough of it over the VFS.
 *
 * Design: FILE is an opaque handle owned by doom_libc.c.  Only the streams
 *         Doom actually uses are implemented; everything is synchronous.
 */

#ifndef JEXOS_DOOM_STDIO_H
#define JEXOS_DOOM_STDIO_H

#include <stddef.h>
#include <stdarg.h>

typedef struct __doom_file FILE;

#ifndef EOF
#define EOF (-1)
#endif

#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

extern FILE* stdin;
extern FILE* stdout;
extern FILE* stderr;

FILE* fopen(const char* path, const char* mode);
int fclose(FILE* stream);
size_t fread(void* ptr, size_t size, size_t count, FILE* stream);
size_t fwrite(const void* ptr, size_t size, size_t count, FILE* stream);
int fseek(FILE* stream, long offset, int whence);
long ftell(FILE* stream);
int fflush(FILE* stream);
int feof(FILE* stream);
int ferror(FILE* stream);

int printf(const char* fmt, ...);
int fprintf(FILE* stream, const char* fmt, ...);
int vfprintf(FILE* stream, const char* fmt, va_list args);
int sprintf(char* buf, const char* fmt, ...);
int snprintf(char* buf, size_t size, const char* fmt, ...);
int vsnprintf(char* buf, size_t size, const char* fmt, va_list args);

int puts(const char* str);
int putchar(int c);
int fputs(const char* str, FILE* stream);
int fputc(int c, FILE* stream);

int sscanf(const char* str, const char* fmt, ...);

int remove(const char* path);
int rename(const char* oldpath, const char* newpath);
int fileno(FILE* stream);

#endif /* JEXOS_DOOM_STDIO_H */
