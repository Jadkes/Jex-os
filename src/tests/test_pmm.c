/**
 * @file test_pmm.c
 * @brief Test suite for Physical Memory Manager.
 */

#include "test_suite.h"
#include "pmm.h"
#include <string.h>

static void test_pmm_alloc_free(void)
{
    void* block = pmm_alloc_block();
    TEST_ASSERT(block != NULL, "pmm_alloc_block should return non-NULL");

    /* Write to the block to verify it's mapped */
    memset(block, 0xAA, 4096);

    /* Verify all bytes were written */
    uint8_t* b = (uint8_t*)block;
    int ok = 1;
    for (int i = 0; i < 4096; i++) {
        if (b[i] != 0xAA) { ok = 0; break; }
    }
    TEST_ASSERT(ok, "allocated block should be writable");

    pmm_free_block(block);
}

static void test_pmm_next_fit(void)
{
    void* a = pmm_alloc_block();
    void* b = pmm_alloc_block();
    TEST_ASSERT(a != NULL && b != NULL, "next-fit seed alloc failed");
    TEST_ASSERT(a != b, "PMM handed out the same frame twice");

    /* Free the first frame; the next single-frame alloc must reuse it. */
    pmm_free_block(a);
    void* c = pmm_alloc_block();
    TEST_ASSERT(c == a, "next-fit cursor did not reuse the freed frame");

    pmm_free_block(b);
    pmm_free_block(c);
}

static void test_pmm_contiguous(void)
{
    void* run = pmm_alloc_blocks(4);
    TEST_ASSERT(run != NULL, "contiguous 4-frame alloc failed");

    uint8_t* base = (uint8_t*)run;
    for (int i = 0; i < 4 * 4096; i += 4096)
        base[i] = 0x5A;

    pmm_free_blocks(run, 4);
}

void register_pmm_tests(void)
{
    test_register("pmm_alloc", "PMM allocate and validate block", test_pmm_alloc_free);
    test_register("pmm_next_fit", "freed frame is reused next", test_pmm_next_fit);
    test_register("pmm_contiguous", "contiguous frame run is writable", test_pmm_contiguous);
}
