/**
 * @file kheap.c
 * @brief Kernel Heap — power-of-2 slab allocator with PMM fallback.
 *
 * 8 size classes (16B–2048B). Intra-slab free list plus a per-cache
 * partial-slab list for O(1) alloc/free; full slabs are never scanned.
 * Slab header at page start for O(1) kfree via page-mask + magic check.
 * Allocations > 2048 bytes go to PMM with LARGE_MAGIC header.
 * String utilities in the second half of the file are kept for linking.
 */

#include "kheap.h"
#include "spinlock.h"
#include "pmm.h"
#include "init.h"
#include <stddef.h>
#include <stdint.h>
#include "serial.h"
#include "kernel/printk.h"

static spinlock_t kheap_lock = SPINLOCK_INIT;

static const uint32_t slab_sizes[SLAB_CACHE_COUNT] = {
    16, 32, 64, 128, 256, 512, 1024, 2048
};

static slab_cache_t caches[SLAB_CACHE_COUNT];
static uint32_t total_committed = 0;   /* All slab pages + PMM large allocs */
static uint32_t free_bytes = 0;        /* Free object bytes inside slabs */
static kheap_stats_t heap_stats;

/* Smallest slab class whose object fits @size. */
static int class_to_index(size_t size) {
    int idx = 0;
    while (idx < SLAB_CACHE_COUNT - 1 && slab_sizes[idx] < size)
        idx++;
    return idx;
}

/* Pages needed for a large (PMM-backed) allocation including its header.
 * Returns 0 when the size cannot be represented in 32 bits; without this
 * check the header addition wraps and a near-4GB request can be satisfied
 * by a single page while hdr->size claims the whole range. */
static uint32_t large_pages_for(size_t size) {
    if (size > (size_t)UINT32_MAX - sizeof(large_hdr_t))
        return 0;
    uint32_t total = (uint32_t)size + (uint32_t)sizeof(large_hdr_t);
    return (total + SLAB_PAGE_SIZE - 1) / SLAB_PAGE_SIZE;
}

/* Stats helpers assume kheap_lock is held. */
static void stats_note_alloc(uint32_t bytes) {
    heap_stats.alloc_calls++;
    heap_stats.live_bytes += bytes;
    if (heap_stats.live_bytes > heap_stats.peak_bytes)
        heap_stats.peak_bytes = heap_stats.live_bytes;
}

static void stats_note_free(uint32_t bytes) {
    heap_stats.free_calls++;
    heap_stats.live_bytes = (heap_stats.live_bytes >= bytes)
        ? heap_stats.live_bytes - bytes : 0;
}

static void init_caches(void) {
    for (int i = 0; i < SLAB_CACHE_COUNT; i++) {
        caches[i].obj_size = slab_sizes[i];
        caches[i].slab_list = NULL;
        caches[i].partial = NULL;
        caches[i].objs_per_slab =
            (SLAB_PAGE_SIZE - sizeof(slab_t)) / slab_sizes[i];
    }
}

static slab_t* slab_create(int cache_idx) {
    slab_cache_t* cache = &caches[cache_idx];

    slab_t* slab = (slab_t*)pmm_alloc_blocks(1);
    if (!slab) return NULL;

    slab->magic = SLAB_MAGIC;
    slab->next = NULL;
    slab->partial_next = NULL;
    slab->obj_size = cache->obj_size;
    slab->obj_count = cache->objs_per_slab;
    slab->free_count = cache->objs_per_slab;
    slab->free_head = 0;
    memset(slab->inuse, 0, sizeof(slab->inuse));

    /* Build intra-slab free list via indices stored in free object memory */
    uint8_t* data = (uint8_t*)((uint32_t)slab + sizeof(slab_t));
    for (uint32_t i = 0; i < slab->obj_count; i++) {
        uint32_t* next_idx = (uint32_t*)(data + i * slab->obj_size);
        *next_idx = (i == slab->obj_count - 1) ? 0xFFFFFFFF : (i + 1);
    }

    total_committed += SLAB_PAGE_SIZE;
    free_bytes += slab->obj_count * slab->obj_size;
    heap_stats.slab_count++;
    return slab;
}

static void* slab_alloc(int cache_idx) {
    slab_cache_t* cache = &caches[cache_idx];
    slab_t* slab = cache->partial;

    /* The partial list only holds slabs with free objects, so allocation
     * never walks past full slabs. */
    if (!slab) {
        slab = slab_create(cache_idx);
        if (!slab) return NULL;
        slab->next = cache->slab_list;
        cache->slab_list = slab;
        slab->partial_next = cache->partial;   /* NULL */
        cache->partial = slab;
    }

    /* Pop from free list: object stores index of next free object */
    uint8_t* data = (uint8_t*)((uint32_t)slab + sizeof(slab_t));
    uint32_t idx = slab->free_head;
    if (idx >= slab->obj_count)
        return NULL;   /* freelist corrupt — refuse rather than alias */
    uint32_t* obj = (uint32_t*)(data + idx * slab->obj_size);
    slab->free_head = *obj;
    slab->free_count--;
    free_bytes -= slab->obj_size;
    slab->inuse[idx >> 3] |= (uint8_t)(1u << (idx & 7));

    /* Full slabs leave the partial list but stay on the master list. */
    if (slab->free_count == 0) {
        cache->partial = slab->partial_next;
        slab->partial_next = NULL;
    }

    return (void*)obj;
}

/* Map a slab's object size back to its cache.  Eight entries, so this is
 * still constant time and avoids storing an index in every header. */
static int cache_index_for_size(uint32_t obj_size) {
    for (int i = 0; i < SLAB_CACHE_COUNT; i++) {
        if (slab_sizes[i] == obj_size)
            return i;
    }
    return -1;
}

static int slab_free(slab_cache_t* cache, slab_t* slab, void* ptr) {
    uint8_t* data = (uint8_t*)((uint32_t)slab + sizeof(slab_t));
    uint32_t offset = (uint32_t)ptr - (uint32_t)data;
    uint32_t idx = offset / slab->obj_size;

    /* Reject pointers outside the object area, interior pointers,
     * over-frees and DOUBLE FREES — any of these would corrupt the
     * intra-slab free list or alias two live allocations */
    if ((int32_t)offset < 0 ||
        offset % slab->obj_size != 0 ||
        idx >= slab->obj_count ||
        !(slab->inuse[idx >> 3] & (1u << (idx & 7)))) {
        pr_warn("bad free %p (slab %p, size %u, caller %p)\n",
                ptr, slab, slab->obj_size, __builtin_return_address(0));
        return 0;
    }

    int was_full = (slab->free_count == 0);

    /* Push onto free list */
    slab->inuse[idx >> 3] &= (uint8_t)~(1u << (idx & 7));
    uint32_t* obj = (uint32_t*)(data + idx * slab->obj_size);
    *obj = slab->free_head;
    slab->free_head = idx;
    slab->free_count++;
    free_bytes += slab->obj_size;

    /* A full slab becomes allocatable again; put it at the partial head. */
    if (was_full) {
        slab->partial_next = cache->partial;
        cache->partial = slab;
    }
    return 1;
}

static slab_t* ptr_to_slab(void* ptr) {
    slab_t* slab = (slab_t*)((uint32_t)ptr & ~0xFFF);
    if (slab->magic == SLAB_MAGIC || slab->magic == LARGE_MAGIC)
        return slab;
    return NULL;
}

/**
 * @brief Allocate kernel memory.
 *
 * Routes to slab cache for sizes <= SLAB_MAX_SIZE (2048), PMM large alloc for larger.
 * Returns NULL for size == 0 or allocation failure.
 *
 * @param size Number of bytes to allocate.
 * @return Pointer to allocated memory, or NULL.
 */
void* kmalloc(size_t size) {
    if (size == 0) return NULL;

    uint32_t flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    /* Large allocation via PMM (> SLAB_MAX_SIZE) */
    if (size > SLAB_MAX_SIZE) {
        uint32_t pages = large_pages_for(size);
        if (pages == 0) {
            spin_unlock_irqrestore(&kheap_lock, flags);
            return NULL;
        }
        large_hdr_t* hdr = (large_hdr_t*)pmm_alloc_blocks(pages);
        if (!hdr) {
            spin_unlock_irqrestore(&kheap_lock, flags);
            return NULL;
        }

        hdr->magic = LARGE_MAGIC;
        hdr->pages = pages;
        hdr->size = (uint32_t)size;
        total_committed += pages * SLAB_PAGE_SIZE;
        heap_stats.large_bytes += pages * SLAB_PAGE_SIZE;
        heap_stats.large_count++;
        stats_note_alloc((uint32_t)size);
        spin_unlock_irqrestore(&kheap_lock, flags);
        return (void*)((uint32_t)hdr + sizeof(large_hdr_t));
    }

    /* Find the smallest cache class that fits this size */
    int idx = class_to_index(size);
    void* obj = slab_alloc(idx);
    if (obj)
        stats_note_alloc(slab_sizes[idx]);
    spin_unlock_irqrestore(&kheap_lock, flags);
    return obj;
}

/**
 * @brief Allocate zeroed kernel memory.
 *
 * @param size Number of bytes to allocate.
 * @return Pointer to zeroed memory, or NULL.
 */
void* kzalloc(size_t size) {
    void* ptr = kmalloc(size);
    if (ptr)
        memset(ptr, 0, size);
    return ptr;
}

/**
 * @brief Resize a kernel allocation.
 *
 * Reuses the existing block when the request fits the same slab class or
 * the same large-block page budget; otherwise allocates, copies the smaller
 * of the old and new sizes, and frees the old block.
 *
 * @param p    Existing allocation (NULL acts like kmalloc).
 * @param size New size (0 acts like kfree and returns NULL).
 * @return Pointer to the resized block, or NULL on failure/OOM.
 */
void* krealloc(void* p, size_t size) {
    if (!p) return kmalloc(size);
    if (size == 0) {
        kfree(p);
        return NULL;
    }

    uint32_t flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    slab_t* slab = ptr_to_slab(p);
    if (!slab) {
        spin_unlock_irqrestore(&kheap_lock, flags);
        return NULL;
    }

    uint32_t old_usable;

    if (slab->magic == SLAB_MAGIC) {
        old_usable = slab->obj_size;
        if (size <= SLAB_MAX_SIZE &&
            slab_sizes[class_to_index(size)] == old_usable) {
            spin_unlock_irqrestore(&kheap_lock, flags);
            return p;   /* Same slab class: no move needed. */
        }
    } else if (slab->magic == LARGE_MAGIC) {
        large_hdr_t* hdr = (large_hdr_t*)slab;
        old_usable = hdr->size;
        if (size > SLAB_MAX_SIZE && large_pages_for(size) == hdr->pages) {
            /* Same page budget: resize in place. */
            uint32_t new_size = (uint32_t)size;
            if (new_size > hdr->size) {
                heap_stats.live_bytes += new_size - hdr->size;
                if (heap_stats.live_bytes > heap_stats.peak_bytes)
                    heap_stats.peak_bytes = heap_stats.live_bytes;
            } else {
                heap_stats.live_bytes -= hdr->size - new_size;
            }
            hdr->size = new_size;
            spin_unlock_irqrestore(&kheap_lock, flags);
            return p;
        }
    } else {
        spin_unlock_irqrestore(&kheap_lock, flags);
        return NULL;
    }

    spin_unlock_irqrestore(&kheap_lock, flags);

    void* replacement = kmalloc(size);
    if (!replacement)
        return NULL;   /* Original block is left untouched. */

    uint32_t copy = (old_usable < size) ? old_usable : (uint32_t)size;
    memcpy(replacement, p, copy);
    kfree(p);
    return replacement;
}

/**
 * @brief Free kernel memory previously allocated by kmalloc.
 *
 * Uses magic number at the page boundary to determine type:
 * - SLAB_MAGIC: standard slab free
 * - LARGE_MAGIC: PMM-backed large alloc
 * - Neither: silent no-op (defensive, corrupted or invalid pointer)
 *
 * @param ptr Pointer to free, or NULL (no-op).
 */
void kfree(void* ptr) {
    if (!ptr) return;

    uint32_t flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    slab_t* slab = ptr_to_slab(ptr);
    if (!slab) {
        spin_unlock_irqrestore(&kheap_lock, flags);
        return;
    }

    if (slab->magic == SLAB_MAGIC) {
        int cache_idx = cache_index_for_size(slab->obj_size);
        if (cache_idx < 0) {
            pr_warn("bad free %p (slab %p, unknown object size %u, caller %p)\n",
                    ptr, slab, slab->obj_size, __builtin_return_address(0));
        } else if (slab_free(&caches[cache_idx], slab, ptr)) {
            stats_note_free(slab->obj_size);
        }
    } else if (slab->magic == LARGE_MAGIC) {
        large_hdr_t* hdr = (large_hdr_t*)slab;
        stats_note_free(hdr->size);
        total_committed -= hdr->pages * SLAB_PAGE_SIZE;
        if (heap_stats.large_bytes >= hdr->pages * SLAB_PAGE_SIZE)
            heap_stats.large_bytes -= hdr->pages * SLAB_PAGE_SIZE;
        else
            heap_stats.large_bytes = 0;
        if (heap_stats.large_count > 0)
            heap_stats.large_count--;
        pmm_free_blocks(hdr, hdr->pages);
    }
    spin_unlock_irqrestore(&kheap_lock, flags);
}

/**
 * @brief Initialize the kernel heap slab allocator.
 *
 * Pre-computes object counts for all 8 caches.
 * No pre-allocation — slabs are allocated on first kmalloc.
 */
void init_kheap(void) {
    init_caches();
}

/* Initcall: runs early in boot (before tasking, after PMM) */
static void init_kheap_wrapper(void) {
    init_kheap();
}
early_init(init_kheap_wrapper);

uint32_t kheap_get_used(void) {
    uint32_t flags;
    spin_lock_irqsave(&kheap_lock, &flags);
    uint32_t used = total_committed;
    spin_unlock_irqrestore(&kheap_lock, flags);
    return used;
}

uint32_t kheap_get_free(void) {
    uint32_t flags;
    spin_lock_irqsave(&kheap_lock, &flags);
    uint32_t free_now = free_bytes;
    spin_unlock_irqrestore(&kheap_lock, flags);
    return free_now;
}

/**
 * @brief Copy a consistent allocator statistics snapshot.
 *
 * @param out Destination (must not be NULL).
 */
void kheap_get_stats(kheap_stats_t* out) {
    if (!out) return;

    uint32_t flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    /* slab_count and committed_bytes are maintained incrementally, so the
     * snapshot does not walk the slab lists. */
    *out = heap_stats;
    out->committed_bytes = total_committed;

    spin_unlock_irqrestore(&kheap_lock, flags);
}

/**
 * @brief Return kheap_get_used() for backward compatibility.
 * The old "current pointer" concept no longer exists.
 */
uint32_t kheap_get_current(void) {
    return kheap_get_used();
}

uint32_t kheap_get_start(void) {
    return 0;  /* No longer applicable with slab allocator */
}

/**
 * @brief Free completely empty slabs back to PMM.
 *
 * Uses a prev pointer instead of &slab->next to avoid
 * -Waddress-of-packed-member on the packed slab_t struct.
 */
uint32_t kheap_reclaim(void) {
    uint32_t reclaimed = 0;
    uint32_t flags;
    spin_lock_irqsave(&kheap_lock, &flags);

    for (int i = 0; i < SLAB_CACHE_COUNT; i++) {
        slab_cache_t* cache = &caches[i];
        slab_t* prev = NULL;
        slab_t* slab = cache->slab_list;

        while (slab) {
            slab_t* next = slab->next;
            if (slab->free_count == slab->obj_count && slab->obj_count > 0) {
                if (prev)
                    prev->next = slab->next;
                else
                    cache->slab_list = slab->next;
                total_committed -= SLAB_PAGE_SIZE;
                free_bytes -= slab->obj_count * slab->obj_size;
                if (heap_stats.slab_count > 0)
                    heap_stats.slab_count--;
                pmm_free_blocks(slab, 1);
                reclaimed++;
            } else {
                prev = slab;
            }
            slab = next;
        }

        /* Removed slabs may have been on the partial list; rebuild it
         * from the surviving master list in one pass. */
        cache->partial = NULL;
        for (slab = cache->slab_list; slab; slab = slab->next) {
            if (slab->free_count > 0) {
                slab->partial_next = cache->partial;
                cache->partial = slab;
            } else {
                slab->partial_next = NULL;
            }
        }
    }

    spin_unlock_irqrestore(&kheap_lock, flags);
    return reclaimed;
}

void* memcpy(void* dest, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dest;
    const unsigned char* s = (const unsigned char*)src;
    while(n--) *d++ = *s++;
    return dest;
}

void* __memcpy_chk(void* dest, const void* src, size_t len, size_t destlen) {
    (void)destlen;
    return memcpy(dest, src, len);
}

void* memmove(void* dest, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dest;
    const unsigned char* s = (const unsigned char*)src;

    if (d == s || !n)
        return dest;

    /* The forward loop is correct whenever the regions do not overlap, or
     * when dest starts below src.  Only dest above src can overwrite bytes
     * it has not read yet, so that is the one case that runs backwards. */
    if (d < s || d >= s + n) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dest;
}

void* memset(void* s, int c, size_t n) {
    unsigned char* p = (unsigned char*)s;
    while(n--) *p++ = (unsigned char)c;
    return s;
}

size_t strlen(const char* s) {
    size_t len = 0;
    while(*s++) len++;
    return len;
}

int strcmp(const char* s1, const char* s2) {
    while(*s1 && (*s1 == *s2)) { s1++; s2++; }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

int memcmp(const void* a1, const void* a2, size_t n) {
    const unsigned char* p1 = a1;
    const unsigned char* p2 = a2;
    while(n--) {
        if(*p1 != *p2) return *p1 - *p2;
        p1++; p2++;
    }
    return 0;
}

int strncmp(const char* s1, const char* s2, size_t n) {
    while(n--) {
        if(*s1 != *s2) return *(const unsigned char*)s1 - *(const unsigned char*)s2;
        if(*s1 == 0) break;
        s1++; s2++;
    }
    return 0;
}

char* strcpy(char* dest, const char* src) {
    char* d = dest;
    while((*d++ = *src++));
    return dest;
}

char* __strcpy_chk(char* dest, const char* src, size_t destlen) {
    (void)destlen;
    return strcpy(dest, src);
}

char* strcat(char* dest, const char* src) {
    char* d = dest;
    while (*d) d++;
    while ((*d++ = *src++));
    return dest;
}

char* __strcat_chk(char* dest, const char* src, size_t destlen) {
    (void)destlen;
    return strcat(dest, src);
}

char* strstr(const char* haystack, const char* needle) {
    if (!*needle) return (char*)haystack;
    for (; *haystack; haystack++) {
        const char* h = haystack;
        const char* n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char*)haystack;
    }
    return NULL;
}

char* strchr(const char* s, int c) {
    for (; *s; s++) { if (*s == (char)c) return (char*)s; }
    return NULL;
}

char* strrchr(const char* s, int c) {
    char* last = NULL;
    for (; *s; s++) { if (*s == (char)c) last = (char*)s; }
    return last;
}

char* strncpy(char* dest, const char* src, size_t n) {
    char* d = dest;

    /* Copy at most n bytes, stopping at the source NUL.  The two loops use
     * n as a live countdown: folding the decrement into the condition (as an
     * earlier version did) leaves n at SIZE_MAX when the source fills the
     * buffer exactly, and the padding loop then writes ~4 GB of zeros. */
    while (n > 0 && *src) {
        *d++ = *src++;
        n--;
    }
    while (n > 0) {
        *d++ = '\0';
        n--;
    }
    return dest;
}
