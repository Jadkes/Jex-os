/*
 * doom_libc.c - Minimal libc layer for the kernel-side Doom port
 *
 * Purpose: doomgeneric expects a hosted C library.  This file supplies the
 *          small slice it actually uses on top of the kernel's heap and VFS,
 *          so the game can run as a built-in ring-0 app without pulling in a
 *          full libc.
 *
 * Design: FILE handles are a fixed pool over fs_open()/fs_read()/fs_seek().
 *         stdout and stderr go to the serial console (the game owns the
 *         framebuffer, so text output would otherwise be invisible).  The
 *         kernel's vsnprintf has no floating-point support; every default
 *         Doom registers is an int, string or key, so its config writer
 *         never reaches the %f branch.  Saving is unavailable because the
 *         VFS has no mkdir/unlink yet (see the stub below).
 *
 * Thread-safety: Doom runs in one task and its stdio handles are used from
 *         that task only.  kmalloc/kfree are already serialized.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdint.h>

#include "fs.h"
#include "kheap.h"
#include "panic.h"
#include "serial.h"
#include "task.h"
#include "timer.h"

#define DOOM_FILE_POOL   8
#define DOOM_FMT_MAX     1024

struct __doom_file {
    int  fd;
    int  used;
    int  console;
    int  writable;
    int  eof;
    int  error;
};

static struct __doom_file file_pool[DOOM_FILE_POOL];

static struct __doom_file console_in  = { -1, 1, 1, 0, 0, 0 };
static struct __doom_file console_out = { -1, 1, 1, 1, 0, 0 };
static struct __doom_file console_err = { -1, 1, 1, 1, 0, 0 };

FILE* stdin  = (FILE*)&console_in;
FILE* stdout = (FILE*)&console_out;
FILE* stderr = (FILE*)&console_err;

int errno = 0;

static void console_write(const char* text)
{
    log_serial(text);
}

/* ---- formatted output ------------------------------------------------- */

static int format_to_buffer(char* buffer, size_t size, const char* fmt,
                            va_list args)
{
    int written = vsnprintf(buffer, size, fmt, args);
    if (written < 0)
        buffer[0] = '\0';
    else if ((size_t)written >= size)
        buffer[size - 1] = '\0';
    return written;
}

int vfprintf(FILE* stream, const char* fmt, va_list args)
{
    char buffer[DOOM_FMT_MAX];
    int written;

    written = format_to_buffer(buffer, sizeof(buffer), fmt, args);
    if (written < 0)
        return written;

    if (!stream || stream->console) {
        console_write(buffer);
        return written;
    }

    if (!stream->writable) {
        errno = EBADF;
        return -1;
    }

    size_t length = strlen(buffer);
    return fwrite(buffer, 1, length, stream) == length ? written : -1;
}

int fprintf(FILE* stream, const char* fmt, ...)
{
    va_list args;
    int result;

    va_start(args, fmt);
    result = vfprintf(stream, fmt, args);
    va_end(args);
    return result;
}

int printf(const char* fmt, ...)
{
    va_list args;
    int result;

    va_start(args, fmt);
    result = vfprintf(stdout, fmt, args);
    va_end(args);
    return result;
}

int sprintf(char* buf, const char* fmt, ...)
{
    va_list args;
    int result;

    va_start(args, fmt);
    result = vsnprintf(buf, (size_t)0x7FFFFFFF, fmt, args);
    va_end(args);
    return result;
}

int fputc(int c, FILE* stream)
{
    char ch = (char)c;
    if (fwrite(&ch, 1, 1, stream) != 1)
        return EOF;
    return (unsigned char)ch;
}

int putchar(int c)
{
    return fputc(c, stdout);
}

int fputs(const char* str, FILE* stream)
{
    size_t length = strlen(str);
    return fwrite(str, 1, length, stream) == length ? 0 : EOF;
}

int puts(const char* str)
{
    if (fputs(str, stdout) == EOF)
        return EOF;
    return fputc('\n', stdout) == EOF ? EOF : 0;
}

/* ---- minimal sscanf --------------------------------------------------- */

static int is_space_char(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
           c == '\v' || c == '\f';
}

static const char* skip_space(const char* input)
{
    while (*input && is_space_char((unsigned char)*input))
        input++;
    return input;
}

static int scan_number(const char** input, int base, unsigned long* value)
{
    const char* start = skip_space(*input);
    char* end = NULL;
    unsigned long parsed;

    if (!*start)
        return 0;

    parsed = strtoul(start, &end, base);
    if (end == start)
        return 0;

    *value = parsed;
    *input = end;
    return 1;
}

int sscanf(const char* input, const char* fmt, ...)
{
    va_list args;
    int assigned = 0;

    va_start(args, fmt);

    while (*fmt) {
        if (is_space_char((unsigned char)*fmt)) {
            input = skip_space(input);
            fmt++;
            continue;
        }

        if (*fmt != '%') {
            if (*input != *fmt)
                break;
            input++;
            fmt++;
            continue;
        }

        fmt++;
        if (*fmt == '%') {
            if (*input != '%')
                break;
            input++;
            fmt++;
            continue;
        }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }

        int long_mod = 0;
        if (*fmt == 'l') {
            long_mod = 1;
            fmt++;
        }

        char spec = *fmt;
        if (spec)
            fmt++;

        unsigned long value;

        switch (spec) {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            int base = 10;
            if (spec == 'i')
                base = 0;
            else if (spec == 'x' || spec == 'X')
                base = 16;
            else if (spec == 'o')
                base = 8;

            if (!scan_number(&input, base, &value))
                goto done;

            if (long_mod)
                *va_arg(args, long*) = (long)value;
            else
                *va_arg(args, int*) = (int)value;
            assigned++;
            break;
        }
        case 's': {
            input = skip_space(input);
            if (!*input)
                goto done;
            char* out = va_arg(args, char*);
            int count = 0;
            while (*input && !is_space_char((unsigned char)*input) &&
                   (width == 0 || count < width)) {
                out[count++] = *input++;
            }
            out[count] = '\0';
            assigned++;
            break;
        }
        case 'c': {
            if (!*input)
                goto done;
            char* out = va_arg(args, char*);
            *out = *input++;
            assigned++;
            break;
        }
        case 'f':
        case 'g': {
            const char* start = skip_space(input);
            const char* scan = start;
            int digits = 0;

            if (*scan == '+' || *scan == '-')
                scan++;
            while (*scan >= '0' && *scan <= '9') {
                scan++;
                digits++;
            }
            if (*scan == '.') {
                scan++;
                while (*scan >= '0' && *scan <= '9') {
                    scan++;
                    digits++;
                }
            }
            if (digits == 0)
                goto done;
            if (*scan == 'e' || *scan == 'E') {
                scan++;
                if (*scan == '+' || *scan == '-')
                    scan++;
                while (*scan >= '0' && *scan <= '9')
                    scan++;
            }

            /* scanf's %f takes a float*, unlike printf's %f.  Doom reads its
             * float defaults with atof(), so this path only exists to keep
             * the conversion table complete. */
            *va_arg(args, float*) = (float)atof(start);
            input = scan;
            assigned++;
            break;
        }
        default:
            goto done;
        }
    }

done:
    va_end(args);
    return assigned;
}

/* ---- file handles ----------------------------------------------------- */

static struct __doom_file* alloc_file(void)
{
    for (int i = 0; i < DOOM_FILE_POOL; i++) {
        if (!file_pool[i].used) {
            file_pool[i].used = 1;
            file_pool[i].eof = 0;
            file_pool[i].error = 0;
            file_pool[i].console = 0;
            file_pool[i].writable = 0;
            file_pool[i].fd = -1;
            return &file_pool[i];
        }
    }
    return NULL;
}

FILE* fopen(const char* path, const char* mode)
{
    int writable = 0;
    int create = 0;
    int truncate = 0;
    int append = 0;

    if (!path || !mode) {
        errno = EINVAL;
        return NULL;
    }

    for (const char* m = mode; *m; m++) {
        if (*m == 'w') {
            writable = 1;
            create = 1;
            truncate = 1;
        } else if (*m == 'a') {
            writable = 1;
            create = 1;
            append = 1;
        } else if (*m == '+') {
            writable = 1;
        }
    }

    int fd = fs_open(path, writable ? O_RDWR : O_RDONLY);
    if (fd < 0 && create) {
        int created = fs_create(path);
        if (created >= 0)
            fd = fs_open(path, O_RDWR);
    }

    if (fd < 0) {
        errno = fd < 0 ? -fd : ENOENT;
        return NULL;
    }

    if (truncate)
        (void)fs_seek(fd, 0, SEEK_SET);
    if (append)
        (void)fs_seek(fd, 0, SEEK_END);

    struct __doom_file* file = alloc_file();
    if (!file) {
        fs_close(fd);
        errno = ENOMEM;
        return NULL;
    }

    file->fd = fd;
    file->writable = writable;
    return (FILE*)file;
}

int fclose(FILE* stream)
{
    if (!stream)
        return EOF;
    if (stream->console)
        return 0;
    if (!stream->used)
        return EOF;

    fs_close(stream->fd);
    stream->used = 0;
    stream->fd = -1;
    return 0;
}

size_t fread(void* ptr, size_t size, size_t count, FILE* stream)
{
    if (!stream || !ptr || size == 0 || count == 0)
        return 0;
    if (!stream->used || stream->console) {
        if (stream)
            stream->eof = 1;
        return 0;
    }

    size_t wanted = size * count;
    size_t total = 0;

    while (total < wanted) {
        int got = fs_read(stream->fd, (uint8_t*)ptr + total,
                          (uint32_t)(wanted - total));
        if (got < 0) {
            stream->error = 1;
            break;
        }
        if (got == 0) {
            stream->eof = 1;
            break;
        }
        total += (size_t)got;
    }

    return total / size;
}

size_t fwrite(const void* ptr, size_t size, size_t count, FILE* stream)
{
    if (!stream || !ptr || size == 0 || count == 0)
        return 0;

    size_t wanted = size * count;

    if (stream->console) {
        char chunk[128];
        const char* data = (const char*)ptr;
        size_t done = 0;
        while (done < wanted) {
            size_t take = wanted - done;
            if (take > sizeof(chunk) - 1)
                take = sizeof(chunk) - 1;
            for (size_t i = 0; i < take; i++)
                chunk[i] = data[done + i];
            chunk[take] = '\0';
            console_write(chunk);
            done += take;
        }
        return count;
    }

    if (!stream->used || !stream->writable) {
        errno = EBADF;
        return 0;
    }

    size_t total = 0;
    while (total < wanted) {
        int put = fs_write(stream->fd, (const uint8_t*)ptr + total,
                           (uint32_t)(wanted - total));
        if (put <= 0) {
            stream->error = 1;
            break;
        }
        total += (size_t)put;
    }

    return total / size;
}

int fseek(FILE* stream, long offset, int whence)
{
    if (!stream || stream->console || !stream->used) {
        errno = EBADF;
        return -1;
    }

    int result = fs_seek(stream->fd, (int)offset, whence);
    if (result < 0) {
        errno = -result;
        return -1;
    }

    stream->eof = 0;
    return 0;
}

long ftell(FILE* stream)
{
    if (!stream || stream->console || !stream->used) {
        errno = EBADF;
        return -1;
    }

    int result = fs_seek(stream->fd, 0, SEEK_CUR);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return result;
}

int fflush(FILE* stream)
{
    (void)stream;
    return 0;
}

int feof(FILE* stream)
{
    return stream ? stream->eof : 0;
}

int ferror(FILE* stream)
{
    return stream ? stream->error : 0;
}

int fileno(FILE* stream)
{
    if (!stream || stream->console || !stream->used)
        return -1;
    return stream->fd;
}

/*
 * doom_libc_reset - Close every Doom file handle left open at shutdown
 *
 * The engine exits from arbitrary depth (I_Error, menu quit) without
 * unwinding, so it can leave the WAD and config files open.  The shell
 * keeps running and its descriptor table is finite, so the platform layer
 * closes the game's handles after reaping the Doom task.
 */
void doom_libc_reset(void)
{
    for (int i = 0; i < DOOM_FILE_POOL; i++) {
        if (file_pool[i].used && file_pool[i].fd >= 0)
            fs_close(file_pool[i].fd);
        file_pool[i].used = 0;
        file_pool[i].fd = -1;
        file_pool[i].eof = 0;
        file_pool[i].error = 0;
    }
    errno = 0;
}

/* ---- memory ----------------------------------------------------------- */

void* malloc(size_t size)
{
    if (size == 0)
        size = 1;
    return kmalloc(size);
}

void free(void* ptr)
{
    if (ptr)
        kfree(ptr);
}

void* calloc(size_t count, size_t size)
{
    if (count && size > (size_t)-1 / count) {
        errno = ENOMEM;
        return NULL;
    }
    return kzalloc(count * size);
}

void* realloc(void* ptr, size_t size)
{
    if (!ptr)
        return malloc(size);
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    return krealloc(ptr, size);
}

/* ---- string helpers --------------------------------------------------- */

char* strdup(const char* str)
{
    if (!str)
        return NULL;
    size_t length = strlen(str) + 1;
    char* copy = (char*)kmalloc(length);
    if (!copy)
        return NULL;
    memcpy(copy, str, length);
    return copy;
}

char* strndup(const char* str, size_t n)
{
    if (!str)
        return NULL;
    size_t length = 0;
    while (length < n && str[length])
        length++;
    char* copy = (char*)kmalloc(length + 1);
    if (!copy)
        return NULL;
    memcpy(copy, str, length);
    copy[length] = '\0';
    return copy;
}

int strcasecmp(const char* a, const char* b)
{
    while (*a && *b) {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a + ('a' - 'A') : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b + ('a' - 'A') : *b;
        if (ca != cb)
            return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncasecmp(const char* a, const char* b, size_t n)
{
    while (n && *a && *b) {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a + ('a' - 'A') : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b + ('a' - 'A') : *b;
        if (ca != cb)
            return ca - cb;
        a++;
        b++;
        n--;
    }
    if (n == 0)
        return 0;
    return (unsigned char)*a - (unsigned char)*b;
}

char* strncat(char* dest, const char* src, size_t n)
{
    char* d = dest;
    while (*d)
        d++;
    while (n-- && *src)
        *d++ = *src++;
    *d = '\0';
    return dest;
}

size_t strspn(const char* str, const char* accept)
{
    size_t count = 0;
    while (str[count]) {
        const char* a = accept;
        while (*a && *a != str[count])
            a++;
        if (!*a)
            break;
        count++;
    }
    return count;
}

size_t strcspn(const char* str, const char* reject)
{
    size_t count = 0;
    while (str[count]) {
        const char* r = reject;
        while (*r && *r != str[count])
            r++;
        if (*r)
            break;
        count++;
    }
    return count;
}

char* strtok(char* str, const char* delim)
{
    static char* next;

    if (str)
        next = str;
    if (!next)
        return NULL;

    next += strspn(next, delim);
    if (!*next) {
        next = NULL;
        return NULL;
    }

    char* token = next;
    next += strcspn(next, delim);
    if (*next)
        *next++ = '\0';

    return token;
}

/* ---- numeric helpers -------------------------------------------------- */

unsigned long strtoul(const char* str, char** endptr, int base)
{
    const char* p = str;
    unsigned long value = 0;
    int negative = 0;

    while (is_space_char((unsigned char)*p))
        p++;

    if (*p == '+' || *p == '-') {
        negative = (*p == '-');
        p++;
    }

    if ((base == 0 || base == 16) && p[0] == '0' &&
        (p[1] == 'x' || p[1] == 'X') &&
        ((p[2] >= '0' && p[2] <= '9') ||
         (p[2] >= 'a' && p[2] <= 'f') ||
         (p[2] >= 'A' && p[2] <= 'F'))) {
        p += 2;
        base = 16;
    } else if (base == 0) {
        base = (*p == '0') ? 8 : 10;
    }

    for (;;) {
        int digit;
        char c = *p;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'z')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z')
            digit = c - 'A' + 10;
        else
            break;

        if (digit >= base)
            break;

        value = value * (unsigned long)base + (unsigned long)digit;
        p++;
    }

    if (endptr)
        *endptr = (char*)p;
    return negative ? (unsigned long)(-(long)value) : value;
}

long strtol(const char* str, char** endptr, int base)
{
    const char* p = str;
    int negative = 0;

    while (is_space_char((unsigned char)*p))
        p++;
    if (*p == '+' || *p == '-') {
        negative = (*p == '-');
        p++;
    }

    char* end = NULL;
    unsigned long value = strtoul(p, &end, base ? base : 0);
    if (endptr)
        *endptr = end;
    return negative ? -(long)value : (long)value;
}

double atof(const char* str)
{
    const char* p = str;
    int negative = 0;
    double value = 0.0;
    double scale = 1.0;

    while (is_space_char((unsigned char)*p))
        p++;
    if (*p == '+' || *p == '-') {
        negative = (*p == '-');
        p++;
    }

    while (*p >= '0' && *p <= '9')
        value = value * 10.0 + (*p++ - '0');

    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            scale *= 0.1;
            value += (*p++ - '0') * scale;
        }
    }

    if (*p == 'e' || *p == 'E') {
        int exponent = 0;
        int exponent_negative = 0;
        p++;
        if (*p == '+' || *p == '-') {
            exponent_negative = (*p == '-');
            p++;
        }
        while (*p >= '0' && *p <= '9')
            exponent = exponent * 10 + (*p++ - '0');
        while (exponent-- > 0)
            value = exponent_negative ? value / 10.0 : value * 10.0;
    }

    return negative ? -value : value;
}

int abs(int value)
{
    return value < 0 ? -value : value;
}

long labs(long value)
{
    return value < 0 ? -value : value;
}

static unsigned int random_state = 1;

int rand(void)
{
    random_state = random_state * 1103515245u + 12345u;
    return (int)((random_state >> 1) & 0x7FFFFFFF);
}

void srand(unsigned int seed)
{
    random_state = seed;
}

void qsort(void* base, size_t count, size_t size,
           int (*compare)(const void*, const void*))
{
    uint8_t* bytes = (uint8_t*)base;

    for (size_t i = 1; i < count; i++) {
        size_t j = i;
        while (j > 0 &&
               compare(bytes + (j - 1) * size, bytes + j * size) > 0) {
            uint8_t* left = bytes + (j - 1) * size;
            uint8_t* right = bytes + j * size;
            for (size_t k = 0; k < size; k++) {
                uint8_t tmp = left[k];
                left[k] = right[k];
                right[k] = tmp;
            }
            j--;
        }
    }
}

/* ---- process and environment ----------------------------------------- */

void exit(int status)
{
    _task_exit(status);
    for (;;)
        __asm__ volatile("hlt");
}

void abort(void)
{
    exit(-1);
}

int system(const char* command)
{
    (void)command;
    return -1;
}

char* getenv(const char* name)
{
    (void)name;
    return NULL;
}

void doom_assert_fail(const char* expr, const char* file, int line)
{
    panic_assert(expr, file, line);
}

/* ---- POSIX wrappers Doom may reference ------------------------------- */

int open(const char* path, int flags, ...)
{
    int writable = (flags & (O_WRONLY | O_RDWR)) != 0;
    int fd = fs_open(path, flags);
    if (fd < 0 && (flags & O_CREAT)) {
        fs_create(path);
        fd = fs_open(path, writable ? O_RDWR : O_RDONLY);
    }
    if (fd < 0) {
        /* The VFS returns negative errno; POSIX callers expect -1 + errno. */
        errno = -fd;
        return -1;
    }
    return fd;
}

int close(int fd)
{
    fs_close(fd);
    return 0;
}

ssize_t read(int fd, void* buf, size_t count)
{
    int result = fs_read(fd, buf, (uint32_t)count);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return result;
}

ssize_t write(int fd, const void* buf, size_t count)
{
    int result = fs_write(fd, buf, (uint32_t)count);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return result;
}

off_t lseek(int fd, off_t offset, int whence)
{
    int result = fs_seek(fd, (int)offset, whence);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return result;
}

int isatty(int fd)
{
    (void)fd;
    return 0;
}

int usleep(unsigned int usec)
{
    sleep(usec / 1000);
    return 0;
}

int mkdir(const char* path, mode_t mode)
{
    (void)path;
    (void)mode;
    /* Doom only creates the savegame directory through this call.  The VFS
     * exposes no mkdir yet, and claiming success would hide the later fopen
     * failure, so report it honestly.
     * TODO(jadkes): Dispatch fs_mkdir/fs_unlink through the VFS and drop this
     * stub once savegames have somewhere to live. */
    errno = ENOSYS;
    return -1;
}

int stat(const char* path, struct stat* buf)
{
    (void)path;
    if (buf)
        memset(buf, 0, sizeof(*buf));
    errno = ENOENT;
    return -1;
}

int remove(const char* path)
{
    (void)path;
    errno = ENOSYS;
    return -1;
}

int rename(const char* oldpath, const char* newpath)
{
    (void)oldpath;
    (void)newpath;
    errno = ENOSYS;
    return -1;
}
