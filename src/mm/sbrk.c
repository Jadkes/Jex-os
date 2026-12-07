/**
 * @file sbrk.c
 * @brief System Break (heap extension) implementation.
 *
 * Implements the sbrk syscall used by user-mode allocators (like malloc)
 * to increase their memory space.  Growth maps fresh frames; shrink unmaps
 * whole pages that fall entirely above the new break and returns them to
 * the PMM.
 *
 * Thread-safety: the break and the mapped high-water mark are a single
 * invariant, so every entry point takes sbrk_lock.
 */

#include "pmm.h"
#include "paging.h"
#include "spinlock.h"
#include "task.h"
#include <stdint.h>
#include <stddef.h>

#define SBRK_BASE        0x1000000u   /* Heap starts at 16MB. */
#define SBRK_PAGE_SIZE   4096u
#define SBRK_MAX_PAGES   128          /* Per-call growth cap (512 KiB). */
#define SBRK_GROW_LIMIT  0x1F000000u  /* Reject wraps near the 4GB top. */

/*
 * The break belongs to the task: forked processes have separate address
 * spaces, and a shared high-water mark makes the second process believe
 * pages are mapped when they are not.  Each task's fields start at zero
 * and are lazily initialised on its first sbrk().
 */
static spinlock_t sbrk_lock = SPINLOCK_INIT;

/**
 * @brief Unmap pages in [from, to) and return their frames to the PMM.
 *
 * @param from First page address (inclusive, page-aligned).
 * @param to   End address (exclusive, page-aligned).
 */
static void release_pages(uint32_t from, uint32_t to) {
    while (to > from) {
        to -= SBRK_PAGE_SIZE;
        void* frame = paging_unmap_page_phys((void*)to);
        if (frame)
            pmm_free_block(frame);
    }
}

/**
 * @brief Change the data segment size (extend/shrink the heap).
 *
 * On allocation failure during growth, pages mapped by this call are
 * unmapped and freed before returning, so the heap stays consistent.
 *
 * @param increment Number of bytes to add/remove from the heap.
 * @return The old program break address on success, or (void*)-1 on failure.
 */
void* sbrk(intptr_t increment) {
    task_t* task = cur_task();
    if (!task)
        return (void*)-1;

    uint32_t flags;
    spin_lock_irqsave(&sbrk_lock, &flags);

    if (task->program_break == 0) {
        task->program_break = SBRK_BASE;
        task->heap_end = SBRK_BASE;
    }

    if (increment == 0) {
        uint32_t brk = task->program_break;
        spin_unlock_irqrestore(&sbrk_lock, flags);
        return (void*)brk;
    }

    /* Reject increments that wrap or escape the user heap window. */
    if (increment > 0) {
        uint32_t increase = (uint32_t)increment;
        if (increase > SBRK_GROW_LIMIT ||
            task->program_break + increase < task->program_break) {
            spin_unlock_irqrestore(&sbrk_lock, flags);
            return (void*)-1;
        }
    } else {
        /* Two's-complement magnitude, avoids -INT_MIN signed overflow. */
        uint32_t decrease = (uint32_t)0 - (uint32_t)increment;
        if (decrease > task->program_break - SBRK_BASE) {
            spin_unlock_irqrestore(&sbrk_lock, flags);
            return (void*)-1;
        }
    }

    uint32_t old_break = task->program_break;

    if (increment > 0) {
        uint32_t new_break = task->program_break + (uint32_t)increment;
        uint32_t start_heap_end = task->heap_end;
        uint32_t mapped = 0;
        int ok = 1;

        while (new_break > task->heap_end) {
            if (mapped >= SBRK_MAX_PAGES) {
                ok = 0;
                break;
            }

            void* frame = pmm_alloc_block();
            if (!frame) {
                ok = 0;
                break;
            }

            if (map_page(frame, (void*)task->heap_end, 7) < 0) {
                pmm_free_block(frame);
                ok = 0;
                break;
            }

            task->heap_end += SBRK_PAGE_SIZE;
            mapped++;
        }

        if (!ok) {
            /* Tear down only the pages this call mapped. */
            release_pages(start_heap_end, task->heap_end);
            task->heap_end = start_heap_end;
            spin_unlock_irqrestore(&sbrk_lock, flags);
            return (void*)-1;
        }

        task->program_break = new_break;
        spin_unlock_irqrestore(&sbrk_lock, flags);
        return (void*)old_break;
    }

    /* Shrink: drop whole pages that now sit entirely above the break.
     * The partial page containing the new break stays mapped. */
    uint32_t new_break = task->program_break - ((uint32_t)0 - (uint32_t)increment);
    uint32_t free_from = (new_break + SBRK_PAGE_SIZE - 1) & ~(SBRK_PAGE_SIZE - 1);
    if (free_from < SBRK_BASE)
        free_from = SBRK_BASE;
    if (free_from < task->heap_end) {
        release_pages(free_from, task->heap_end);
        task->heap_end = free_from;
    }
    task->program_break = new_break;

    spin_unlock_irqrestore(&sbrk_lock, flags);
    return (void*)old_break;
}
