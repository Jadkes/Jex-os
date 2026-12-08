/**
 * @file test_string.c
 * @brief String, memory and printf-format self-tests.
 *
 * Purpose: The whole kernel leans on memcmp/memcpy/snprintf; a subtle
 *          regression there corrupts everything downstream.  These
 *          tests pin down the edge cases: empty ranges, truncation,
 *          and format specifiers used by the panic path.
 */

#include "test_suite.h"
#include <string.h>
#include "kernel/vsnprintf.h"
#include <stdint.h>

static void test_string_mem_ops(void)
{
    char a[16], b[16];
    memset(a, 0, sizeof(a));
    memcpy(b, "hello", 6);
    TEST_ASSERT(memcmp(a, b, 16) != 0, "memcmp saw equal buffers");
    TEST_ASSERT(strlen("hello") == 5, "strlen wrong");
    /* Zero-length compares must always be equal */
    TEST_ASSERT(memcmp(a, b, 0) == 0, "memcmp(0) not equal");
}

static void test_string_snprintf_truncate(void)
{
    char buf[8];
    int n = snprintf(buf, sizeof(buf), "%s", "truncate-me-please");
    /* Kernel contract: return value counts chars WRITTEN (not the
     * POSIX would-be length); output stays NUL-terminated */
    TEST_ASSERT(n == 7, "snprintf return != written length");
    TEST_ASSERT(strlen(buf) == 7, "snprintf did not truncate at size-1");
    TEST_ASSERT(buf[7] == '\0', "snprintf missing terminator");
}

static void test_string_formats(void)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", -42);
    TEST_ASSERT(strcmp(buf, "-42") == 0, "%%d negative broken");
    snprintf(buf, sizeof(buf), "%x", 0xDEAD);
    /* No width means fixed 8-digit hex in this kernel */
    TEST_ASSERT(strcmp(buf, "0000dead") == 0, "%%x broken");
    snprintf(buf, sizeof(buf), "%u", 4000000000u);
    TEST_ASSERT(strcmp(buf, "4000000000") == 0, "%%u large value broken");
    snprintf(buf, sizeof(buf), "%c%c", 'o', 'k');
    TEST_ASSERT(strcmp(buf, "ok") == 0, "%%c broken");
}

static void test_string_strncpy_edges(void)
{
    char buf[16];

    /* Source exactly fills the count: no terminator is written, and the
     * padding loop must not run past the buffer.  This is the case that
     * used to zero-fill the whole address space. */
    memset(buf, 'X', sizeof(buf));
    strncpy(buf, "abcd", 4);
    TEST_ASSERT(memcmp(buf, "abcd", 4) == 0, "strncpy exact fill wrong");
    TEST_ASSERT(buf[4] == 'X', "strncpy wrote past its count");

    /* Short source: the remainder is zero-padded. */
    memset(buf, 'X', sizeof(buf));
    strncpy(buf, "ab", 5);
    TEST_ASSERT(memcmp(buf, "ab\0\0\0", 5) == 0, "strncpy padding wrong");
    TEST_ASSERT(buf[5] == 'X', "strncpy padded past its count");

    /* Zero count touches nothing. */
    memset(buf, 'X', sizeof(buf));
    strncpy(buf, "abc", 0);
    TEST_ASSERT(buf[0] == 'X', "strncpy(n=0) wrote a byte");
}

static void test_string_precision(void)
{
    char buf[32];

    /* Doom-style lump names: "STCFN%.3d" and "WIA%d%.2d%.2d". */
    snprintf(buf, sizeof(buf), "STCFN%.3d", 33);
    TEST_ASSERT(strcmp(buf, "STCFN033") == 0, "%.3d precision broken");
    snprintf(buf, sizeof(buf), "WIA%d%.2d%.2d", 1, 8, 9);
    TEST_ASSERT(strcmp(buf, "WIA10809") == 0, "%.2d precision broken");
    snprintf(buf, sizeof(buf), "%.8s", "abcdefghij");
    TEST_ASSERT(strcmp(buf, "abcdefgh") == 0, "%.8s precision broken");
}

void register_string_tests(void)
{
    test_register("string_memops", "memset/memcpy/memcmp edges", test_string_mem_ops);
    test_register("snprintf_trunc", "truncation + terminator", test_string_snprintf_truncate);
    test_register("snprintf_fmts", "d/x/u/c formats", test_string_formats);
    test_register("snprintf_prec", "integer and string precision", test_string_precision);
    test_register("strncpy_edges", "exact count, padding, n=0", test_string_strncpy_edges);
}
