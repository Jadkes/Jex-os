/**
 * @file test_jexfs.c
 * @brief JexFS round-trip and concurrency self-tests.
 *
 * Purpose: Create/write/read/remove through the public (locking) API
 *          and verify byte-exact contents, including a write that
 *          spans the block-size boundary.  Path resolution is checked
 *          for trailing-slash handling and directory type detection.
 *          A further test runs two forked writers against separate
 *          files concurrently to smoke-test the fs_lock discipline.
 */

#include "test_suite.h"
#include "jexfs.h"
#include "kernel/printk.h"
#include "kernel/completion.h"
#include "kernel/vsnprintf.h"
#include "task.h"
#include <string.h>
#include <stdint.h>
#include <jexos/errno.h>

#define TEST_FILE_BYTES 9000   /* crosses typical block boundaries */

static void test_jexfs_roundtrip(void)
{
    static uint8_t wbuf[TEST_FILE_BYTES];
    static uint8_t rbuf[TEST_FILE_BYTES];

    for (int i = 0; i < TEST_FILE_BYTES; i++)
        wbuf[i] = (uint8_t)(i * 7 + 3);

    int fd = jexfs_create("selftest.bin");
    if (fd < 0)
        fd = jexfs_open("selftest.bin");   /* leftover from earlier run? */
    TEST_ASSERT(fd >= 0, "jexfs_create failed");

    int w = jexfs_write(fd, wbuf, TEST_FILE_BYTES, 0);
    TEST_ASSERT(w == TEST_FILE_BYTES, "short write");

    memset(rbuf, 0, sizeof(rbuf));
    int r = jexfs_read(fd, rbuf, TEST_FILE_BYTES, 0);
    TEST_ASSERT(r == TEST_FILE_BYTES, "short read");
    TEST_ASSERT(memcmp(wbuf, rbuf, TEST_FILE_BYTES) == 0,
                "data corrupted across block boundary");

    /* Offset read must agree with the full-buffer view */
    uint8_t probe[16];
    r = jexfs_read(fd, probe, sizeof(probe), 4096);
    TEST_ASSERT(r == (int)sizeof(probe), "offset read short");
    TEST_ASSERT(memcmp(probe, wbuf + 4096, sizeof(probe)) == 0,
                "offset read wrong bytes");

    char why[64];
    int rc = jexfs_remove("selftest.bin");
    if (rc != 0) {
        snprintf(why, sizeof(why), "remove rc=%d (entry lost?)", rc);
        test_fail(why);
        return;
    }
}

static void test_jexfs_remove_missing(void)
{
    /* Removing what was never there must fail, not corrupt the dir */
    TEST_ASSERT(jexfs_remove("definitely-not-here.bin") != 0,
                "remove of missing file succeeded");
}

/* ── Concurrent writers ───────────────────────────────── */

static completion_t fs_done[2];

static uint8_t writer_pat[2][2048];   /* one pattern buffer PER worker --
                                         sharing one static was a race */

static void fs_writer(void* arg)
{
    uint32_t slot = (uint32_t)(uintptr_t)arg;
    char name[16] = "conc0.dat";
    name[4] = (char)('0' + slot);

    uint8_t* pat = writer_pat[slot];
    for (int i = 0; i < 2048; i++)
        pat[i] = (uint8_t)(slot * 64 + i);

    /* jexfs_create/jexfs_write take fs_lock themselves -- an outer
     * jexfs_lock here would self-deadlock the non-recursive mutex */
    int fd = jexfs_create(name);
    int ok = (fd >= 0) &&
             (jexfs_write(fd, pat, sizeof(pat), 0) == (int)sizeof(pat));

    if (!ok)
        test_fail("concurrent writer failed");

    completion_signal(&fs_done[slot]);
}

static void test_jexfs_concurrent_writers(void)
{
    completion_init(&fs_done[0]);
    completion_init(&fs_done[1]);

    kernel_fork_on(fs_writer, (void*)0, 0);
    kernel_fork_on(fs_writer, (void*)1, 1);
    completion_wait(&fs_done[0]);
    completion_wait(&fs_done[1]);

    /* Cleanup; remove takes fs_lock itself too */
    int c0 = jexfs_remove("conc0.dat");
    int c1 = jexfs_remove("conc1.dat");
    TEST_ASSERT(c0 == 0 && c1 == 0, "concurrent files not intact after write");
}

/*
 * Path semantics: a trailing slash is a directory marker, not part of the
 * name, and a directory's mode mixes its type with permission bits.
 * Both were wrong in the shell: it compared the raw mode against the bare
 * type constant, and the resolver counted the slash as a name byte.
 */
static void test_jexfs_path_semantics(void)
{
    struct jex_inode inode;
    int dir;
    int fd;

    /* A previous aborted run may have left these behind. */
    (void)jexfs_remove("selftest-dir");
    (void)jexfs_remove("selftest-plain.bin");

    TEST_ASSERT(jexfs_mkdir("selftest-dir") == 0, "mkdir failed");
    dir = jexfs_open("selftest-dir");
    TEST_ASSERT(dir >= 0, "created directory does not open");

    jexfs_stat(dir, &inode);
    TEST_ASSERT((inode.mode & JEXFS_TYPE_MASK) == JEXFS_TYPE_DIR,
                "created directory has no directory type");
    TEST_ASSERT(inode.mode != JEXFS_TYPE_DIR,
                "directory mode equals the bare type constant");

    TEST_ASSERT(jexfs_open("selftest-dir/") == dir,
                "trailing slash lost the directory");
    TEST_ASSERT(jexfs_open("selftest-dir//") == dir,
                "repeated trailing slash lost the directory");
    TEST_ASSERT(jexfs_open("/selftest-dir/") == dir,
                "absolute path with trailing slash lost the directory");

    fd = jexfs_create("selftest-plain.bin");
    TEST_ASSERT(fd >= 0, "create failed");
    TEST_ASSERT(jexfs_open("selftest-plain.bin/") == -ENOTDIR,
                "trailing slash accepted a regular file");
    TEST_ASSERT(jexfs_open("selftest-missing/") == -ENOENT,
                "trailing slash invented a name");

    TEST_ASSERT(jexfs_remove("selftest-plain.bin") == 0,
                "file cleanup failed");
    TEST_ASSERT(jexfs_remove("selftest-dir") == 0,
                "directory cleanup failed");
}

void register_jexfs_tests(void)
{
    test_register("jexfs_roundtrip", "9KB create/write/read/remove", test_jexfs_roundtrip);
    test_register("jexfs_remove_missing", "remove nonexistent fails cleanly", test_jexfs_remove_missing);
    test_register("jexfs_path_semantics", "trailing slash and dir type checks", test_jexfs_path_semantics);
    test_register("jexfs_writers", "2 cpus write separate files", test_jexfs_concurrent_writers);
}
