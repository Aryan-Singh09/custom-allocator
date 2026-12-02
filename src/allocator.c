/*
 * allocator.c - Implementation of the mmap-backed, best-fit, explicit
 * free-list allocator declared in include/allocator.h.
 *
 * Memory layout of one region (one mmap() call):
 *
 *   region base (page aligned)
 *   |
 *   v
 *   +----------+--------+-----------+--------+-----------+-----+--------+-----------+
 *   | region_t | header | payload   | header | payload   | ... | header | payload   |
 *   | (32 B)   | (48 B) | (16n B)   | (48 B) | (16n B)   |     | (48 B) | (16n B)   |
 *   +----------+--------+-----------+--------+-----------+-----+--------+-----------+
 *                        ^                                                          ^
 *                        user pointer = header + sizeof(block_header_t)       region end
 *
 * Every header and payload size is a multiple of 16, and the region base is
 * page aligned, so every payload address is 16-byte aligned by construction.
 *
 * Physical neighbours:
 *   next block = (char *)hdr + HDR_SIZE + hdr->size   (if < region end)
 *   prev block = hdr->prev_phys                        (NULL for the first)
 *
 * Free blocks are additionally linked into explicit doubly-linked free lists
 * (segregated by size class) via hdr->next / hdr->prev. Invariant: no two
 * physically adjacent blocks are ever both free (they are coalesced
 * immediately on free).
 */

#if !defined(__APPLE__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE /* MAP_ANONYMOUS on glibc in strict C17 mode */
#endif

#include "allocator.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

/* ------------------------------------------------------------------------ */
/* Types and constants                                                       */
/* ------------------------------------------------------------------------ */

#define ALIGN_UP(x, a)  (((x) + ((a) - 1)) & ~((size_t)(a) - 1))
#define BLOCK_MAGIC     0xA110C8EDu  /* "ALLOCATED" - marks a live header  */

typedef struct region {
    size_t         map_size;   /* total bytes passed to mmap/munmap        */
    struct region *next;       /* doubly-linked list of all regions        */
    struct region *prev;
    bool           is_large;   /* dedicated to a single large allocation   */
} region_t;

typedef struct block_header {
    size_t               size;      /* payload bytes, always a multiple of 16 */
    uint32_t             magic;     /* BLOCK_MAGIC while this header is live  */
    bool                 free;      /* true if on the free list               */
    struct block_header *next;      /* free-list successor   (free only)      */
    struct block_header *prev;      /* free-list predecessor (free only)      */
    struct block_header *prev_phys; /* physical predecessor, NULL if first    */
    region_t            *region;    /* owning region                          */
} block_header_t;

#define HDR_SIZE     sizeof(block_header_t)
#define REGION_HDR   ALIGN_UP(sizeof(region_t), MY_ALIGNMENT)
#define MIN_PAYLOAD  MY_ALIGNMENT
/* Largest request we accept; keeps all the size arithmetic overflow-free. */
#define MAX_REQUEST  (SIZE_MAX / 2)

/* Free-list size classes (see "Segregated explicit free lists" below). */
#define SMALL_BIN_MAX 1024u
#define NSMALL_BINS   (SMALL_BIN_MAX / MY_ALIGNMENT)   /* 64 exact classes  */
#define NBINS         (NSMALL_BINS + 54)               /* + log2 ranges     */
#define BIN_WORDS     ((NBINS + 63) / 64)

_Static_assert(sizeof(block_header_t) % MY_ALIGNMENT == 0,
               "block header must preserve 16-byte payload alignment");
_Static_assert(MY_REGION_SIZE % MY_ALIGNMENT == 0, "region size alignment");

/* ------------------------------------------------------------------------ */
/* Global state (all guarded by heap_lock)                                   */
/* ------------------------------------------------------------------------ */

static pthread_mutex_t heap_lock   = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  init_once   = PTHREAD_ONCE_INIT;
static size_t          page_size;          /* written once under init_once  */

static block_header_t *bins[NBINS];        /* segregated explicit free lists */
static uint64_t        bin_map[BIN_WORDS]; /* bit i set <=> bins[i] != NULL  */
static region_t       *region_head;        /* every live mapping            */
static size_t          small_region_count; /* regions with is_large = false */

/* Keep the allocator usable in a child after fork() in a threaded parent. */
static void atfork_prepare(void) { pthread_mutex_lock(&heap_lock); }
static void atfork_release(void) { pthread_mutex_unlock(&heap_lock); }

static void allocator_init(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    page_size = (ps > 0) ? (size_t)ps : 4096u;
    pthread_atfork(atfork_prepare, atfork_release, atfork_release);
}

static inline void heap_lock_acquire(void)
{
    pthread_once(&init_once, allocator_init);
    pthread_mutex_lock(&heap_lock);
}

static inline void heap_lock_release(void)
{
    pthread_mutex_unlock(&heap_lock);
}

/* ------------------------------------------------------------------------ */
/* Pointer arithmetic helpers                                                */
/* ------------------------------------------------------------------------ */

/* User pointer <-> header: the payload starts right after the header. */
static inline void *hdr_to_payload(block_header_t *b)
{
    return (char *)b + HDR_SIZE;
}

static inline block_header_t *payload_to_hdr(void *p)
{
    return (block_header_t *)((char *)p - HDR_SIZE);
}

/* First byte past the end of a region's mapping. */
static inline char *region_end(const region_t *r)
{
    return (char *)r + r->map_size;
}

/* The first block lives immediately after the (16-byte padded) region header. */
static inline block_header_t *region_first_block(region_t *r)
{
    return (block_header_t *)((char *)r + REGION_HDR);
}

/* Physical successor: skip this header and its payload. NULL if last. */
static inline block_header_t *next_phys(block_header_t *b)
{
    char *n = (char *)b + HDR_SIZE + b->size;
    return (n < region_end(b->region)) ? (block_header_t *)n : NULL;
}

/* Round a user request up to a valid payload size. */
static inline size_t request_to_payload(size_t n)
{
    size_t s = ALIGN_UP(n, MY_ALIGNMENT);
    return s < MIN_PAYLOAD ? MIN_PAYLOAD : s;
}

static _Noreturn void heap_panic(const char *fn, const void *ptr, const char *msg)
{
    fprintf(stderr, "%s(%p): %s\n", fn, ptr, msg);
    abort();
}

/* Validate a user pointer and return its header; abort on corruption. */
static block_header_t *checked_header(const char *fn, void *ptr)
{
    if (((uintptr_t)ptr & (MY_ALIGNMENT - 1)) != 0)
        heap_panic(fn, ptr, "invalid pointer (misaligned)");
    block_header_t *b = payload_to_hdr(ptr);
    if (b->magic != BLOCK_MAGIC)
        heap_panic(fn, ptr, "invalid pointer (bad magic)");
    if (b->free)
        heap_panic(fn, ptr, "double free or use of freed pointer");
    return b;
}

/* ------------------------------------------------------------------------ */
/* Segregated explicit free lists                                            */
/*                                                                           */
/* Free blocks live in one of NBINS doubly-linked lists keyed by size:       */
/*   bins 0..63   exact classes 16, 32, ..., 1024 bytes                      */
/*   bins 64..    power-of-two ranges [1025, 2047], [2048, 4095], ...        */
/* A bitmap records which bins are non-empty so the search can skip empty    */
/* bins with a count-trailing-zeros. Every block in bin j is larger than     */
/* every block in bin i < j, so "smallest block in the lowest non-empty bin  */
/* that has a fit" is exactly the global best fit.                           */
/* ------------------------------------------------------------------------ */

static size_t bin_index(size_t size)
{
    if (size <= SMALL_BIN_MAX)
        return size / MY_ALIGNMENT - 1;                     /* 0 .. 63 */
    size_t lg = 63u - (size_t)__builtin_clzll((unsigned long long)size);
    size_t i = NSMALL_BINS + (lg - 10);                     /* 1025 has lg = 10 */
    return i < NBINS ? i : NBINS - 1;
}

static void free_list_insert(block_header_t *b)
{
    size_t i = bin_index(b->size);
    b->prev = NULL;
    b->next = bins[i];
    if (bins[i])
        bins[i]->prev = b;
    bins[i] = b;
    bin_map[i / 64] |= 1ull << (i % 64);
}

/* b->size must not change while b is on a list (bin is derived from it). */
static void free_list_remove(block_header_t *b)
{
    size_t i = bin_index(b->size);
    if (b->prev)
        b->prev->next = b->next;
    else
        bins[i] = b->next;
    if (b->next)
        b->next->prev = b->prev;
    if (!bins[i])
        bin_map[i / 64] &= ~(1ull << (i % 64));
    b->next = b->prev = NULL;
}

/* Smallest block in bin i with size >= want; stops early on an exact fit. */
static block_header_t *best_in_bin(size_t i, size_t want)
{
    block_header_t *best = NULL;
    for (block_header_t *b = bins[i]; b; b = b->next) {
        if (b->size >= want && (!best || b->size < best->size)) {
            best = b;
            if (b->size == want)
                break;
        }
    }
    return best;
}

/* Global best fit across all bins, or NULL if nothing is large enough. */
static block_header_t *find_best_fit(size_t want)
{
    size_t start = bin_index(want);
    for (size_t w = start / 64; w < BIN_WORDS; w++) {
        uint64_t m = bin_map[w];
        if (w == start / 64)
            m &= ~0ull << (start % 64);          /* ignore bins below start */
        while (m) {
            size_t i = w * 64 + (size_t)__builtin_ctzll(m);
            /* Small bins hold one exact size, so their head always fits. */
            block_header_t *b = (i < NSMALL_BINS) ? bins[i] : best_in_bin(i, want);
            if (b)
                return b;
            m &= m - 1;                          /* next non-empty bin */
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Region management                                                         */
/* ------------------------------------------------------------------------ */

static void region_link(region_t *r)
{
    r->prev = NULL;
    r->next = region_head;
    if (region_head)
        region_head->prev = r;
    region_head = r;
    if (!r->is_large)
        small_region_count++;
}

static void region_unlink_and_unmap(region_t *r)
{
    if (r->prev)
        r->prev->next = r->next;
    else
        region_head = r->next;
    if (r->next)
        r->next->prev = r->prev;
    if (!r->is_large)
        small_region_count--;
    munmap(r, r->map_size);
}

/*
 * Map a new region able to hold at least `payload` bytes in one block and
 * return that block (not on the free list, marked used). Small regions are at
 * least MY_REGION_SIZE so that subsequent requests can be carved from them.
 */
static block_header_t *region_create(size_t payload, bool large)
{
    size_t need = REGION_HDR + HDR_SIZE + payload;   /* cannot overflow: payload <= MAX_REQUEST */
    size_t map_size = ALIGN_UP(need, page_size);
    if (!large && map_size < MY_REGION_SIZE)
        map_size = ALIGN_UP((size_t)MY_REGION_SIZE, page_size);

    void *mem = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED)
        return NULL;

    region_t *r = (region_t *)mem;
    r->map_size = map_size;
    r->is_large = large;
    region_link(r);

    /* One block spanning everything after the region header. */
    block_header_t *b = region_first_block(r);
    b->size      = map_size - REGION_HDR - HDR_SIZE;
    b->magic     = BLOCK_MAGIC;
    b->free      = false;
    b->next      = b->prev = NULL;
    b->prev_phys = NULL;
    b->region    = r;
    return b;
}

/* ------------------------------------------------------------------------ */
/* Splitting and coalescing                                                  */
/* ------------------------------------------------------------------------ */

/*
 * If `b` has room for `want` bytes plus another header and a minimum payload,
 * shrink it to `want` and carve the remainder into a new block placed right
 * after it. Returns the new tail block (not on the free list, free = false),
 * or NULL if the block was too small to split.
 *
 *   before: [hdr b | <------------------- b->size ------------------->]
 *   after : [hdr b | <- want -> ][hdr tail | <- b->size - want - HDR ->]
 */
static block_header_t *split_block(block_header_t *b, size_t want)
{
    if (b->size < want + HDR_SIZE + MIN_PAYLOAD)
        return NULL;

    block_header_t *tail = (block_header_t *)((char *)b + HDR_SIZE + want);
    tail->size      = b->size - want - HDR_SIZE;
    tail->magic     = BLOCK_MAGIC;
    tail->free      = false;
    tail->next      = tail->prev = NULL;
    tail->prev_phys = b;
    tail->region    = b->region;

    b->size = want;

    /* The block after the tail must now point back at the tail. */
    block_header_t *after = next_phys(tail);
    if (after)
        after->prev_phys = tail;
    return tail;
}

/* Absorb the physical successor `nx` of `b` into `b` (nx must be off-list). */
static void absorb_next(block_header_t *b, block_header_t *nx)
{
    b->size += HDR_SIZE + nx->size;
    nx->magic = 0;                       /* header no longer exists */
    block_header_t *after = next_phys(b);
    if (after)
        after->prev_phys = b;
}

/*
 * Mark `b` free, merge it with free physical neighbours, then either put the
 * result on the free list or - if it now spans an entire small region and
 * another small region exists - give the whole region back to the kernel.
 */
static void release_block(block_header_t *b)
{
    b->free = true;

    /* Forward coalesce: [b][nx free] -> [b.........] */
    block_header_t *nx = next_phys(b);
    if (nx && nx->free) {
        free_list_remove(nx);
        absorb_next(b, nx);
    }

    /* Backward coalesce: [pv free][b] -> [pv.........] */
    block_header_t *pv = b->prev_phys;
    if (pv && pv->free) {
        free_list_remove(pv);
        absorb_next(pv, b);
        b = pv;
    }

    /* Whole region empty? Return it to the OS, keeping one region cached. */
    if (b->prev_phys == NULL && next_phys(b) == NULL && small_region_count > 1) {
        b->magic = 0;
        region_unlink_and_unmap(b->region);
        return;
    }

    free_list_insert(b);
}

/* ------------------------------------------------------------------------ */
/* Core allocation (heap_lock must be held)                                  */
/* ------------------------------------------------------------------------ */

static void *malloc_locked(size_t n)
{
    size_t want = request_to_payload(n);
    block_header_t *b;

    if (want >= MY_MMAP_THRESHOLD) {
        b = region_create(want, true);
        return b ? hdr_to_payload(b) : NULL;
    }

    b = find_best_fit(want);
    if (b) {
        free_list_remove(b);
    } else {
        b = region_create(want, false);
        if (!b)
            return NULL;
    }

    /*
     * The tail cannot have a free physical successor: `b` was either a fully
     * coalesced free block or a fresh region, so we can list it directly.
     */
    block_header_t *tail = split_block(b, want);
    if (tail) {
        tail->free = true;
        free_list_insert(tail);
    }

    b->free = false;
    assert(((uintptr_t)hdr_to_payload(b) & (MY_ALIGNMENT - 1)) == 0);
    return hdr_to_payload(b);
}

static void free_locked(block_header_t *b)
{
    if (b->region->is_large) {
        b->magic = 0;
        region_unlink_and_unmap(b->region);
        return;
    }
    release_block(b);
}

/* ------------------------------------------------------------------------ */
/* Public API                                                                */
/* ------------------------------------------------------------------------ */

void *my_malloc(size_t size)
{
    if (size == 0)
        return NULL;
    if (size > MAX_REQUEST) {
        errno = ENOMEM;
        return NULL;
    }

    heap_lock_acquire();
    void *p = malloc_locked(size);
    heap_lock_release();

    if (!p)
        errno = ENOMEM;
    return p;
}

void my_free(void *ptr)
{
    if (!ptr)
        return;

    heap_lock_acquire();
    block_header_t *b = checked_header("my_free", ptr);
    free_locked(b);
    heap_lock_release();
}

void *my_calloc(size_t nmemb, size_t size)
{
    size_t total;
    if (__builtin_mul_overflow(nmemb, size, &total) || total > MAX_REQUEST) {
        errno = ENOMEM;
        return NULL;
    }
    if (total == 0)
        return NULL;

    heap_lock_acquire();
    void *p = malloc_locked(total);
    /* Large blocks are always a fresh mmap and therefore already zeroed. */
    bool fresh = p && payload_to_hdr(p)->region->is_large;
    heap_lock_release();

    if (!p) {
        errno = ENOMEM;
        return NULL;
    }
    if (!fresh)
        memset(p, 0, total);
    return p;
}

void *my_realloc(void *ptr, size_t size)
{
    if (!ptr)
        return my_malloc(size);
    if (size == 0) {
        my_free(ptr);
        return NULL;
    }
    if (size > MAX_REQUEST) {
        errno = ENOMEM;
        return NULL;
    }

    size_t want = request_to_payload(size);

    heap_lock_acquire();
    block_header_t *b = checked_header("my_realloc", ptr);
    size_t old_size = b->size;

    if (b->region->is_large) {
        /* Dedicated mapping: keep it if it still fits and is not wasteful. */
        if (want <= old_size && want >= MY_MMAP_THRESHOLD) {
            heap_lock_release();
            return ptr;
        }
    } else if (want <= old_size) {
        /* Shrink in place; the freed tail may merge with a free successor. */
        block_header_t *tail = split_block(b, want);
        if (tail)
            release_block(tail);
        heap_lock_release();
        return ptr;
    } else {
        /* Grow in place by absorbing a free physical successor. */
        block_header_t *nx = next_phys(b);
        if (nx && nx->free && old_size + HDR_SIZE + nx->size >= want) {
            free_list_remove(nx);
            absorb_next(b, nx);
            block_header_t *tail = split_block(b, want);
            if (tail) {
                /* Its successor was nx's successor, which is not free. */
                tail->free = true;
                free_list_insert(tail);
            }
            heap_lock_release();
            return ptr;
        }
    }

    /* Fall back to allocate + copy + free, all under one lock hold. */
    void *np = malloc_locked(size);
    if (!np) {
        heap_lock_release();
        errno = ENOMEM;
        return NULL;            /* original block is untouched */
    }
    memcpy(np, ptr, old_size < size ? old_size : size);
    free_locked(b);
    heap_lock_release();
    return np;
}

size_t my_malloc_usable_size(void *ptr)
{
    if (!ptr)
        return 0;
    heap_lock_acquire();
    size_t s = checked_header("my_malloc_usable_size", ptr)->size;
    heap_lock_release();
    return s;
}

/* ------------------------------------------------------------------------ */
/* Introspection                                                             */
/* ------------------------------------------------------------------------ */

void heap_get_stats(heap_stats_t *out)
{
    memset(out, 0, sizeof *out);
    heap_lock_acquire();
    for (region_t *r = region_head; r; r = r->next) {
        out->regions++;
        out->mapped_bytes += r->map_size;
        if (r->is_large)
            out->large_regions++;
        for (block_header_t *b = region_first_block(r); b; b = next_phys(b)) {
            if (b->free) {
                out->free_blocks++;
                out->free_bytes += b->size;
            } else {
                out->used_blocks++;
                out->used_bytes += b->size;
            }
        }
    }
    heap_lock_release();
}

void heap_dump(void)
{
    heap_lock_acquire();
    size_t nregions = 0, mapped = 0;
    for (region_t *r = region_head; r; r = r->next) {
        nregions++;
        mapped += r->map_size;
    }
    printf("==== heap_dump: %zu region(s), %zu bytes mapped ====\n", nregions, mapped);

    size_t idx = 0;
    for (region_t *r = region_head; r; r = r->next, idx++) {
        printf("region #%zu @ %p  [%p .. %p)  %zu bytes  %s\n", idx, (void *)r,
               (void *)r, (void *)region_end(r), r->map_size,
               r->is_large ? "LARGE" : "small");
        for (block_header_t *b = region_first_block(r); b; b = next_phys(b)) {
            printf("    hdr %p  payload %p  size %10zu  %s\n", (void *)b,
                   hdr_to_payload(b), b->size, b->free ? "FREE" : "USED");
        }
    }

    size_t nfree = 0;
    printf("free lists (by size-class bin):\n");
    for (size_t i = 0; i < NBINS; i++) {
        if (!bins[i])
            continue;
        printf("    bin %3zu:", i);
        for (block_header_t *b = bins[i]; b; b = b->next, nfree++)
            printf(" %p(%zu)%s", hdr_to_payload(b), b->size, b->next ? " ->" : "");
        putchar('\n');
    }
    printf("==== %zu free block(s) ====\n", nfree);
    fflush(stdout);
    heap_lock_release();
}

#define CHECK(cond, ...)                                       \
    do {                                                       \
        if (!(cond)) {                                         \
            fprintf(stderr, "heap_check: " __VA_ARGS__);       \
            fputc('\n', stderr);                               \
            rc = -1;                                           \
            goto out;                                          \
        }                                                      \
    } while (0)

int heap_check(void)
{
    int rc = 0;
    size_t free_in_regions = 0, small = 0;

    heap_lock_acquire();
    for (region_t *r = region_head; r; r = r->next) {
        CHECK(((uintptr_t)r & (page_size - 1)) == 0, "region %p not page aligned", (void *)r);
        CHECK(r->map_size % page_size == 0, "region %p size not page multiple", (void *)r);
        if (!r->is_large)
            small++;

        block_header_t *prev = NULL;
        char *expect = (char *)region_first_block(r);
        for (block_header_t *b = region_first_block(r); b; b = next_phys(b)) {
            CHECK((char *)b == expect, "block %p not contiguous", (void *)b);
            CHECK(b->magic == BLOCK_MAGIC, "block %p bad magic", (void *)b);
            CHECK(b->region == r, "block %p wrong region", (void *)b);
            CHECK(b->prev_phys == prev, "block %p bad prev_phys", (void *)b);
            CHECK(b->size % MY_ALIGNMENT == 0 && b->size >= MIN_PAYLOAD,
                  "block %p bad size %zu", (void *)b, b->size);
            CHECK(((uintptr_t)hdr_to_payload(b) & (MY_ALIGNMENT - 1)) == 0,
                  "block %p payload misaligned", (void *)b);
            CHECK(!(b->free && prev && prev->free),
                  "adjacent free blocks %p and %p not coalesced", (void *)prev, (void *)b);
            CHECK(!(b->free && r->is_large), "free block %p in large region", (void *)b);
            if (b->free)
                free_in_regions++;
            expect = (char *)b + HDR_SIZE + b->size;
            prev = b;
        }
        CHECK(expect == region_end(r), "region %p blocks do not span region", (void *)r);
    }
    CHECK(small == small_region_count, "small region count mismatch");

    size_t on_list = 0;
    for (size_t i = 0; i < NBINS; i++) {
        bool bit = (bin_map[i / 64] >> (i % 64)) & 1u;
        CHECK(bit == (bins[i] != NULL), "bin %zu bitmap bit out of sync", i);
        for (block_header_t *b = bins[i], *p = NULL; b; p = b, b = b->next) {
            CHECK(b->free && b->magic == BLOCK_MAGIC, "free list entry %p not a free block", (void *)b);
            CHECK(bin_index(b->size) == i, "block %p (size %zu) in wrong bin %zu",
                  (void *)b, b->size, i);
            CHECK(b->prev == p, "free list entry %p bad prev link", (void *)b);
            CHECK(++on_list <= free_in_regions, "free lists longer than free blocks (cycle?)");
        }
    }
    CHECK(on_list == free_in_regions, "free list has %zu entries, regions have %zu free blocks",
          on_list, free_in_regions);
out:
    heap_lock_release();
    return rc;
}
