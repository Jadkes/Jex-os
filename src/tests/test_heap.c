/**
 * @file test_heap.c
 * @brief Heap and slab allocator self-tests.
 *
 * Purpose: Exercise kmalloc/kfree patterns that production code relies
 *          on, including the corruption guards (double free, bad
 *          offset) so a regression in slab validation is caught at
 *          boot instead of as silent memory rot.
 */

#include "test_suite.h"
#include "kheap.h"
#include <string.h>

static void test_heap_alloc_free(void)
{
    void* a = kmalloc(64);
    TEST_ASSERT(a != NULL, "kmalloc(64) returned NULL");
    memset(a, 0xA5, 64);
    kfree(a);
}

static void test_heap_size_classes(void)
{
    /* One alloc per slab class; all must succeed and be writable */
    static const uint32_t sizes[] = {16, 32, 64, 128, 256, 512, 1024, 2048};
    void* ptrs[8];
    for (int i = 0; i < 8; i++) {
        ptrs[i] = kmalloc(sizes[i]);
        TEST_ASSERT(ptrs[i] != NULL, "slab class alloc failed");
        memset(ptrs[i], (uint8_t)(0x10 + i), sizes[i]);
    }
    for (int i = 0; i < 8; i++)
        kfree(ptrs[i]);
}

static void test_heap_double_free_rejected(void)
{
    void* a = kmalloc(32);
    TEST_ASSERT(a != NULL, "alloc for double-free test failed");
    kfree(a);
    /* The guard must reject this, not corrupt the bitmap */
    kfree(a);
    /* Allocator still alive afterwards */
    void* b = kmalloc(32);
    TEST_ASSERT(b != NULL, "allocator dead after double free");
    kfree(b);
}

static void test_heap_oom_null(void)
{
    /* Absurd size must fail cleanly with NULL, never "succeed" */
    void* p = kmalloc(0x0FFFFFFF);
    TEST_ASSERT(p == NULL, "huge kmalloc did not return NULL");

    /* Sizes near SIZE_MAX used to wrap when the large-block header was
     * added, turning a near-4GB request into a one-page allocation. */
    p = kmalloc(0xFFFFFFFFu);
    TEST_ASSERT(p == NULL, "kmalloc(SIZE_MAX) did not return NULL");
    p = kmalloc(0xFFFFFFF0u);
    TEST_ASSERT(p == NULL, "kmalloc(near SIZE_MAX) did not return NULL");

    /* A failed grow must leave the original block untouched. */
    uint8_t* big = kmalloc(4096);
    TEST_ASSERT(big != NULL, "large seed alloc failed");
    memset(big, 0x5A, 4096);
    void* bad = krealloc(big, 0xFFFFFFFFu);
    TEST_ASSERT(bad == NULL, "krealloc(SIZE_MAX) did not fail");
    TEST_ASSERT(big[0] == 0x5A && big[4095] == 0x5A,
                "failed krealloc damaged the original block");
    kfree(big);
}

static void test_heap_kzalloc(void)
{
    uint8_t* p = kzalloc(200);
    TEST_ASSERT(p != NULL, "kzalloc(200) returned NULL");

    int zeroed = 1;
    for (int i = 0; i < 200; i++) {
        if (p[i] != 0) { zeroed = 0; break; }
    }
    TEST_ASSERT(zeroed, "kzalloc memory was not zeroed");
    kfree(p);
}

static void test_heap_realloc(void)
{
    uint8_t* p = kmalloc(32);
    TEST_ASSERT(p != NULL, "realloc seed alloc failed");
    for (int i = 0; i < 32; i++)
        p[i] = (uint8_t)i;

    /* Grow across a slab class: data must survive the move. */
    uint8_t* grown = krealloc(p, 48);
    TEST_ASSERT(grown != NULL, "krealloc grow failed");
    for (int i = 0; i < 32; i++)
        TEST_ASSERT(grown[i] == (uint8_t)i, "krealloc lost data on grow");
    p = grown;

    /* Same class must keep the pointer (no needless copy). */
    uint8_t* same = krealloc(p, 60);
    TEST_ASSERT(same == p, "krealloc moved within the same class");
    p = same;

    /* Grow into a PMM-backed large block, then shrink back to a slab. */
    uint8_t* big = krealloc(p, 4096);
    TEST_ASSERT(big != NULL, "krealloc large failed");
    for (int i = 0; i < 32; i++)
        TEST_ASSERT(big[i] == (uint8_t)i, "krealloc lost data growing large");

    uint8_t* small = krealloc(big, 16);
    TEST_ASSERT(small != NULL, "krealloc shrink failed");
    for (int i = 0; i < 16; i++)
        TEST_ASSERT(small[i] == (uint8_t)i, "krealloc lost data on shrink");
    kfree(small);

    /* NULL/zero semantics match malloc/free. */
    void* fresh = krealloc(NULL, 64);
    TEST_ASSERT(fresh != NULL, "krealloc(NULL) did not allocate");
    TEST_ASSERT(krealloc(fresh, 0) == NULL, "krealloc(p, 0) should return NULL");
}

static void test_heap_stats(void)
{
    kheap_stats_t before;
    kheap_stats_t after;
    kheap_get_stats(&before);

    void* p = kmalloc(100);
    TEST_ASSERT(p != NULL, "stats alloc failed");
    kheap_get_stats(&after);
    TEST_ASSERT(after.alloc_calls == before.alloc_calls + 1,
                "alloc call counter did not advance");
    TEST_ASSERT(after.live_bytes >= before.live_bytes + 100,
                "live byte counter did not advance");

    kfree(p);
    kheap_get_stats(&after);
    TEST_ASSERT(after.free_calls >= before.free_calls + 1,
                "free call counter did not advance");
}

/*
 * Force several slabs per class, free every other object, then reallocate.
 * The partial-list path must return each object at most once; a stale or
 * duplicated partial entry would alias two live allocations.
 */
static void test_heap_slab_fragmentation(void)
{
    enum { COUNT = 512 };
    void* ptrs[COUNT];

    for (int i = 0; i < COUNT; i++) {
        ptrs[i] = kmalloc(32);
        TEST_ASSERT(ptrs[i] != NULL, "fragmentation seed alloc failed");
    }

    for (int i = 0; i < COUNT; i += 2)
        kfree(ptrs[i]);

    for (int i = 0; i < COUNT; i += 2) {
        ptrs[i] = kmalloc(32);
        TEST_ASSERT(ptrs[i] != NULL, "fragmentation realloc failed");
    }

    for (int i = 0; i < COUNT; i++) {
        for (int j = i + 1; j < COUNT; j++)
            TEST_ASSERT(ptrs[i] != ptrs[j],
                        "slab handed out a live object twice");
    }

    for (int i = 0; i < COUNT; i++)
        kfree(ptrs[i]);
}

/*
 * Every 2048-byte allocation gets its own slab (one object per page).
 * Freeing them leaves empty slabs cached on the master list; reclaim must
 * return each one to the PMM and keep the stats counters consistent.
 */
static void test_heap_reclaim(void)
{
    enum { COUNT = 8 };
    void* ptrs[COUNT];
    kheap_stats_t before;
    kheap_stats_t after;

    /* Drop empty slabs left by earlier tests so the counts below are exact. */
    kheap_reclaim();
    kheap_get_stats(&before);

    for (int i = 0; i < COUNT; i++) {
        ptrs[i] = kmalloc(2048);
        TEST_ASSERT(ptrs[i] != NULL, "reclaim seed alloc failed");
    }

    kheap_get_stats(&after);
    TEST_ASSERT(after.slab_count == before.slab_count + COUNT,
                "slab counter did not track new slabs");

    for (int i = 0; i < COUNT; i++)
        kfree(ptrs[i]);

    kheap_get_stats(&after);
    TEST_ASSERT(after.slab_count == before.slab_count + COUNT,
                "empty slabs should stay cached until reclaim");

    uint32_t freed = kheap_reclaim();
    TEST_ASSERT(freed == COUNT, "reclaim returned the wrong slab count");

    kheap_get_stats(&after);
    TEST_ASSERT(after.slab_count == before.slab_count,
                "reclaim did not drop the slab counter");

    void* again = kmalloc(2048);
    TEST_ASSERT(again != NULL, "allocator dead after reclaim");
    kfree(again);
}

void register_heap_tests(void)
{
    test_register("heap_alloc_free", "basic kmalloc/kfree", test_heap_alloc_free);
    test_register("heap_classes", "all 8 slab size classes", test_heap_size_classes);
    test_register("heap_double_free", "guard rejects double free", test_heap_double_free_rejected);
    test_register("heap_oom", "oversized alloc returns NULL", test_heap_oom_null);
    test_register("heap_kzalloc", "kzalloc returns zeroed memory", test_heap_kzalloc);
    test_register("heap_realloc", "krealloc preserves data across classes", test_heap_realloc);
    test_register("heap_stats", "allocator counters advance", test_heap_stats);
    test_register("heap_fragmentation", "partial slabs never alias objects", test_heap_slab_fragmentation);
    test_register("heap_reclaim", "empty slabs return to PMM", test_heap_reclaim);
}
