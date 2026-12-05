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
#include "jexfs3_fs.h"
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

static void test_jexfs_readdir(void)
{
    int root = jexfs_open("/");
    if (root < 0) {
        test_fail("open root failed");
        return;
    }

    static const char name_a[] = "selftest-rd-a.txt";
    static const char name_b[] = "selftest-rd-b.bin";
    static const char payload[] = "readdir";
    uint32_t payload_len = (uint32_t)sizeof(payload) - 1u;

    int file_a = jexfs_create(name_a);
    if (file_a < 0)
        file_a = jexfs_open(name_a);
    int file_b = jexfs_create(name_b);
    if (file_b < 0)
        file_b = jexfs_open(name_b);
    if (file_a < 0 || file_b < 0) {
        if (file_a >= 0)
            jexfs_remove(name_a);
        test_fail("create readdir files failed");
        return;
    }
    if (jexfs_write(file_a, payload, payload_len, 0) != (int)payload_len) {
        jexfs_remove(name_a);
        jexfs_remove(name_b);
        test_fail("write readdir file failed");
        return;
    }

    uint32_t offset = 0;
    jexfs_dirent_t entry;
    int saw_a = 0, saw_b = 0, saw_dot = 0, rc;
    uint32_t seen_size = 0;
    uint32_t seen_inode = 0;

    while ((rc = jexfs_readdir((uint32_t)root, &offset, &entry)) == 1) {
        if (strcmp(entry.name, name_a) == 0) {
            saw_a = 1;
            seen_size = entry.size;
            seen_inode = entry.inode;
        } else if (strcmp(entry.name, name_b) == 0) {
            saw_b = 1;
        } else if (strcmp(entry.name, ".") == 0 ||
                   strcmp(entry.name, "..") == 0) {
            saw_dot = 1;
        }
    }

    jexfs_remove(name_a);
    jexfs_remove(name_b);

    TEST_ASSERT(rc == 0, "readdir did not end cleanly");
    TEST_ASSERT(saw_a && saw_b, "readdir missed a created entry");
    TEST_ASSERT(!saw_dot, "readdir returned dot entries");
    TEST_ASSERT(seen_size == payload_len, "readdir size wrong");
    TEST_ASSERT(seen_inode == (uint32_t)file_a, "readdir inode wrong");
}

/*
 * v2 create() reports an existing name by returning its inode, but a
 * dangling symlink resolves to ENOENT while the dirent still exists.  The
 * shim must keep reporting EEXIST instead of pretending the name is free.
 */
static void test_jexfs_create_dangling_link(void)
{
    if (jexfs_version() != 3) {
        test_skip("v3 dangling-symlink create");
        return;
    }

    (void)jexfs3_unlink_file("/selftest-dangling");
    TEST_ASSERT(jexfs3_symlink("selftest-missing-target",
                               "/selftest-dangling", NULL) == 0,
                "creating the fixture symlink failed");

    int rc = jexfs_create("selftest-dangling");
    (void)jexfs3_unlink_file("/selftest-dangling");
    TEST_ASSERT(rc == -EEXIST,
                "create on a dangling symlink did not report EEXIST");
}

/*
 * v2's rename replaced an existing destination; v3 refuses it.  The shim
 * removes the destination first so mv keeps its old behaviour.
 */
static void test_jexfs_rename_over_file(void)
{
    if (jexfs_version() != 3) {
        test_skip("v3 rename over existing file");
        return;
    }

    static const char old_payload[] = "old";
    static const char new_payload[] = "new";
    char buf[sizeof(old_payload)] = {0};

    (void)jexfs_remove("selftest-mv-old");
    (void)jexfs_remove("selftest-mv-new");

    int old_fd = jexfs_create("selftest-mv-old");
    int new_fd = jexfs_create("selftest-mv-new");
    TEST_ASSERT(old_fd >= 0 && new_fd >= 0, "creating rename files failed");
    TEST_ASSERT(jexfs_write(old_fd, old_payload, sizeof(old_payload) - 1, 0)
                == (int)sizeof(old_payload) - 1, "writing old file failed");
    TEST_ASSERT(jexfs_write(new_fd, new_payload, sizeof(new_payload) - 1, 0)
                == (int)sizeof(new_payload) - 1, "writing new file failed");

    TEST_ASSERT(jexfs_rename("selftest-mv-old", "selftest-mv-new") == 0,
                "rename over an existing file failed");
    TEST_ASSERT(jexfs_open("selftest-mv-old") == -ENOENT,
                "source name survived the rename");

    int fd = jexfs_open("selftest-mv-new");
    TEST_ASSERT(fd >= 0, "renamed file does not open");
    TEST_ASSERT(jexfs_read(fd, buf, sizeof(old_payload) - 1, 0)
                == (int)sizeof(old_payload) - 1, "reading renamed file failed");
    TEST_ASSERT(memcmp(buf, old_payload, sizeof(old_payload) - 1) == 0,
                "renamed file kept the destination's contents");

    (void)jexfs_remove("selftest-mv-new");
}

void register_jexfs_tests(void)
{
    test_register("jexfs_roundtrip", "9KB create/write/read/remove", test_jexfs_roundtrip);
    test_register("jexfs_remove_missing", "remove nonexistent fails cleanly", test_jexfs_remove_missing);
    test_register("jexfs_path_semantics", "trailing slash and dir type checks", test_jexfs_path_semantics);
    test_register("jexfs_writers", "2 cpus write separate files", test_jexfs_concurrent_writers);
    test_register("jexfs_readdir", "enumerate entries, skip dots, report size", test_jexfs_readdir);
    test_register("jexfs_create_dangling_link",
                  "create on a dangling symlink reports EEXIST",
                  test_jexfs_create_dangling_link);
    test_register("jexfs_rename_over_file",
                  "rename replaces an existing file",
                  test_jexfs_rename_over_file);
}
