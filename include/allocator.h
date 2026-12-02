/*
 * allocator.h - A thread-safe, mmap-backed general purpose memory allocator.
 *
 * Design summary (see README.md for the full write-up):
 *   - Memory comes from the kernel via mmap(MAP_PRIVATE | MAP_ANONYMOUS) in
 *     page-size multiples. Each mapping is a "region".
 *   - Small requests (< MY_MMAP_THRESHOLD) are carved out of shared regions
 *     using explicit doubly-linked free lists (segregated into size-class
 *     bins) with exact best-fit search, block splitting and immediate
 *     bidirectional coalescing.
 *   - Large requests (>= MY_MMAP_THRESHOLD) get a dedicated region that is
 *     returned to the OS as soon as the block is freed.
 *   - Completely empty small regions are munmap()ed, except one which is kept
 *     as a cache to avoid mmap/munmap thrashing.
 *   - Every returned pointer is 16-byte aligned (the arm64 / x86-64 ABI
 *     requirement for max_align_t).
 *   - All public functions are serialised by a single global pthread mutex.
 */
#ifndef ALLOCATOR_H
#define ALLOCATOR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Alignment guaranteed for every pointer returned by the allocator. */
#define MY_ALIGNMENT        16u

/* Requests of at least this many bytes are served by a dedicated mmap. */
#define MY_MMAP_THRESHOLD   (128u * 1024u)

/* Default size of a shared region used for small allocations. */
#define MY_REGION_SIZE      (256u * 1024u)

/*
 * Allocate at least `size` bytes. Returns a 16-byte aligned pointer, or NULL
 * if size == 0 or memory is exhausted (errno is set to ENOMEM in that case).
 */
void *my_malloc(size_t size);

/*
 * Release memory previously returned by my_malloc/my_calloc/my_realloc.
 * my_free(NULL) is a no-op. Freeing an invalid pointer or freeing a block
 * twice is detected (best-effort, via a header magic number) and aborts the
 * process with a diagnostic, mirroring the behaviour of hardened libc
 * allocators.
 */
void my_free(void *ptr);

/*
 * Allocate an array of `nmemb` elements of `size` bytes each, zero-filled.
 * Returns NULL (errno = ENOMEM) if nmemb * size overflows.
 */
void *my_calloc(size_t nmemb, size_t size);

/*
 * Resize the block at `ptr` to `size` bytes, preserving the contents up to
 * the smaller of the old and new sizes.
 *   - ptr == NULL           behaves like my_malloc(size)
 *   - size == 0 (ptr != 0)  frees ptr and returns NULL
 *   - shrinking happens in place (the tail is split off and freed)
 *   - growing first tries to absorb a free physically-adjacent block, and
 *     only falls back to allocate + copy + free if that is not possible.
 * On failure NULL is returned and the original block is left untouched.
 */
void *my_realloc(void *ptr, size_t size);

/* Number of bytes actually usable at `ptr` (>= the size requested). */
size_t my_malloc_usable_size(void *ptr);

/* ---------------------------------------------------------------------------
 * Debugging / introspection helpers
 * ------------------------------------------------------------------------- */

typedef struct heap_stats {
    size_t regions;        /* total live mmap regions (small + large)     */
    size_t large_regions;  /* regions dedicated to a single large block   */
    size_t mapped_bytes;   /* bytes currently mapped from the kernel      */
    size_t free_blocks;    /* number of blocks on the free list           */
    size_t free_bytes;     /* payload bytes available on the free list    */
    size_t used_blocks;    /* number of allocated blocks                  */
    size_t used_bytes;     /* payload bytes of allocated blocks           */
} heap_stats_t;

/* Fill `out` with a consistent snapshot of the heap. */
void heap_get_stats(heap_stats_t *out);

/*
 * Print every region and every block in it (header address, payload address,
 * payload size, FREE/USED), followed by the free list, to stdout.
 */
void heap_dump(void);

/*
 * Walk all regions and the free list and verify every structural invariant
 * (magic numbers, physical linkage, no two adjacent free blocks, free-list /
 * region agreement, alignment). Returns 0 if the heap is consistent, -1
 * otherwise (a description of the first violation is printed to stderr).
 */
int heap_check(void);

#ifdef __cplusplus
}
#endif

#endif /* ALLOCATOR_H */
