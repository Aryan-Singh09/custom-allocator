/*
 * test_allocator.c - TAP unit test suite for the custom allocator.
 *
 * Uses libtap when available (-DHAVE_LIBTAP), otherwise tests/tap_lite.h.
 * Every test leaves the heap fully freed so later tests start from a known
 * state: one cached small region holding a single free block.
 */
#include "allocator.h"

#ifdef HAVE_LIBTAP
#include <tap.h>
#else
#include "tap_lite.h"
#endif

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#define is_size(got, exp, name)                                              \
    do {                                                                     \
        size_t g_ = (size_t)(got), e_ = (size_t)(exp);                       \
        ok(g_ == e_, "%s (got %zu, expected %zu)", (name), g_, e_);          \
    } while (0)

static bool aligned16(const void *p) { return ((uintptr_t)p & 15u) == 0; }

static heap_stats_t stats(void)
{
    heap_stats_t s;
    heap_get_stats(&s);
    return s;
}

static bool all_bytes(const void *p, unsigned char v, size_t n)
{
    const unsigned char *c = p;
    for (size_t i = 0; i < n; i++)
        if (c[i] != v)
            return false;
    return true;
}

/* Heap is consistent and has no live allocations. */
static void ok_clean(const char *where)
{
    heap_stats_t s = stats();
    ok(heap_check() == 0 && s.used_blocks == 0 && s.large_regions == 0,
       "%s: heap consistent and empty (used=%zu, large=%zu)", where,
       s.used_blocks, s.large_regions);
}

/* Size of a block header, measured from two physically adjacent blocks. */
static size_t g_hdr;

/* ------------------------------------------------------------------------ */

static void test_basic(void)
{
    diag("basic alloc/free");
    ok(my_malloc(0) == NULL, "malloc(0) returns NULL");
    my_free(NULL);
    ok(1, "free(NULL) is a no-op");

    errno = 0;
    ok(my_malloc(SIZE_MAX) == NULL && errno == ENOMEM, "malloc(SIZE_MAX) fails with ENOMEM");

    char *p = my_malloc(100);
    ok(p != NULL, "malloc(100) succeeds");
    ok(my_malloc_usable_size(p) >= 100, "usable size >= requested");
    memset(p, 0x5A, 100);
    ok(all_bytes(p, 0x5A, 100), "full payload is writable/readable");
    my_free(p);

    /* Warm-up leaves exactly one cached region with one free block. */
    heap_stats_t s = stats();
    is_size(s.regions, 1, "one cached region after free");
    is_size(s.free_blocks, 1, "region coalesced back into one free block");

    /* Measure the header size from two adjacent allocations. */
    char *a = my_malloc(32), *b = my_malloc(32);
    g_hdr = (size_t)(b - a) - my_malloc_usable_size(a);
    ok(b > a && g_hdr > 0 && g_hdr % 16 == 0, "adjacent blocks: header is %zu bytes", g_hdr);
    my_free(a);
    my_free(b);
    ok_clean("basic");
}

static void test_alignment(void)
{
    diag("16-byte alignment");
    enum { N = 600 };
    void *ptrs[N];
    bool all_ok = true;
    size_t i = 0;
    for (size_t sz = 1; i < N; sz = sz * 7 % 4099 + 1, i++) {
        ptrs[i] = my_malloc(sz);
        if (!ptrs[i] || !aligned16(ptrs[i]) || my_malloc_usable_size(ptrs[i]) < sz)
            all_ok = false;
    }
    ok(all_ok, "%d mixed-size malloc pointers are 16-byte aligned", N);
    for (i = 0; i < N; i += 2)
        my_free(ptrs[i]);
    all_ok = true;
    for (i = 0; i < N; i += 2) {
        ptrs[i] = my_calloc(i + 1, 3);
        if (!ptrs[i] || !aligned16(ptrs[i]))
            all_ok = false;
    }
    ok(all_ok, "calloc pointers into a fragmented heap are 16-byte aligned");
    void *big = my_malloc(MY_MMAP_THRESHOLD * 3 + 5);
    ok(big && aligned16(big), "large (mmap) allocation is 16-byte aligned");
    my_free(big);
    for (i = 0; i < N; i++)
        my_free(ptrs[i]);
    ok_clean("alignment");
}

static void test_splitting(void)
{
    diag("block splitting");
    heap_stats_t before = stats();
    char *p = my_malloc(100);                        /* -> 112-byte payload */
    heap_stats_t after = stats();
    is_size(my_malloc_usable_size(p), 112, "request rounded up to multiple of 16");
    is_size(after.free_blocks, before.free_blocks, "split left one free remainder");
    is_size(after.used_bytes, 112, "allocated block is exactly the request");
    is_size(after.free_bytes, before.free_bytes - 112 - g_hdr,
            "remainder = old free - payload - one header");
    my_free(p);

    /* No split when the remainder would be smaller than header + 16. */
    char *a = my_malloc(64), *b = my_malloc(64), *c = my_malloc(64);
    my_free(b);
    char *b2 = my_malloc(48);
    ok(b2 == b, "best fit reuses the 64-byte hole for a 48-byte request");
    is_size(my_malloc_usable_size(b2), 64, "remainder too small: block not split");
    my_free(b2);
    my_free(a);
    my_free(c);
    ok_clean("no-split");

    /* Split when there is room: a guarded 128-byte hole and a 16-byte request. */
    char *d = my_malloc(128), *guard = my_malloc(64);
    my_free(d);
    is_size(stats().free_blocks, 2, "128-byte hole stays separate from trailing space");
    char *d2 = my_malloc(16);
    ok(d2 == d, "best fit picks the 128-byte hole over the large tail");
    is_size(my_malloc_usable_size(d2), 16, "128-byte hole split into 16 + remainder");
    is_size(stats().free_blocks, 2, "remainder of the hole is a new free block");
    my_free(d2);
    my_free(guard);
    ok_clean("splitting");
}

static void test_coalescing(void)
{
    diag("forward / backward / three-way coalescing");
    heap_stats_t base = stats();
    size_t merged2 = 64 + g_hdr + 64;
    size_t merged3 = 64 + g_hdr + 64 + g_hdr + 64;

    /* Backward: free A then B -> B merges into A. */
    char *a = my_malloc(64), *b = my_malloc(64), *g = my_malloc(64);
    my_free(a);
    is_size(stats().free_blocks, base.free_blocks + 1, "free(A): new free block");
    my_free(b);
    is_size(stats().free_blocks, base.free_blocks + 1, "free(B): merged backward into A");
    ok(heap_check() == 0, "heap consistent after backward coalesce");
    char *m = my_malloc(merged2);
    ok(m == a, "merged A+B block reused for a %zu-byte request", merged2);
    my_free(m);
    my_free(g);
    ok_clean("backward");

    /* Forward: free B then A -> A absorbs B. */
    a = my_malloc(64); b = my_malloc(64); g = my_malloc(64);
    my_free(b);
    my_free(a);
    is_size(stats().free_blocks, base.free_blocks + 1, "free(B), free(A): merged forward");
    m = my_malloc(merged2);
    ok(m == a, "forward-merged block reused");
    my_free(m);
    my_free(g);
    ok_clean("forward");

    /* Three-way: free A, C, then B -> A+B+C. */
    a = my_malloc(64); b = my_malloc(64);
    char *c = my_malloc(64);
    g = my_malloc(64);
    my_free(a);
    my_free(c);
    is_size(stats().free_blocks, base.free_blocks + 2, "A and C are separate holes");
    my_free(b);
    is_size(stats().free_blocks, base.free_blocks + 1, "freeing B merges A+B+C");
    m = my_malloc(merged3);
    ok(m == a, "three-way merged block reused for %zu bytes", merged3);
    my_free(m);

    /* Freeing the guard merges with the region's trailing free space. */
    my_free(g);
    is_size(stats().free_blocks, base.free_blocks, "guard merged with trailing free block");
    ok_clean("three-way");
}

static void test_unmap(void)
{
    diag("returning memory to the OS");
    heap_stats_t base = stats();

    enum { N = 200 };
    void *p[N];
    for (int i = 0; i < N; i++)
        p[i] = my_malloc(4000);                 /* ~800 KB -> several regions */
    heap_stats_t grown = stats();
    ok(grown.regions > base.regions, "small allocations grew the heap to %zu regions",
       grown.regions);
    for (int i = 0; i < N; i++)
        my_free(p[i]);
    heap_stats_t shrunk = stats();
    is_size(shrunk.regions, 1, "empty regions unmapped, one cached region kept");
    is_size(shrunk.mapped_bytes, base.mapped_bytes, "mapped bytes back to baseline");

    void *big = my_malloc(4u << 20);
    heap_stats_t s = stats();
    is_size(s.large_regions, 1, "4 MiB request uses a dedicated mapping");
    ok(s.mapped_bytes >= base.mapped_bytes + (4u << 20), "mapped bytes grew by >= 4 MiB");
    memset(big, 0xCD, 4u << 20);
    my_free(big);
    s = stats();
    is_size(s.large_regions, 0, "large mapping unmapped on free");
    is_size(s.mapped_bytes, base.mapped_bytes, "mapped bytes back to baseline");
    ok_clean("unmap");
}

static void test_realloc(void)
{
    diag("realloc");
    char *p = my_realloc(NULL, 40);
    ok(p != NULL, "realloc(NULL, n) behaves like malloc");
    ok(my_realloc(p, 0) == NULL, "realloc(p, 0) frees and returns NULL");
    ok_clean("realloc(p,0)");

    /* Grow in place into a free successor. */
    char *a = my_malloc(64), *b = my_malloc(64), *g = my_malloc(16);
    memset(a, 'A', 64);
    my_free(b);
    char *a2 = my_realloc(a, 128);
    ok(a2 == a, "grow in place by absorbing free neighbour");
    ok(all_bytes(a2, 'A', 64), "contents preserved after in-place grow");
    ok(heap_check() == 0, "heap consistent after in-place grow");

    /* Grow with a move: neighbour g is in use. */
    char *a3 = my_realloc(a2, 4096);
    ok(a3 != NULL && a3 != a2, "grow beyond neighbour moves the block");
    ok(all_bytes(a3, 'A', 64), "contents preserved after move");
    memset(a3, 'B', 4096);

    /* Shrink in place. */
    heap_stats_t before = stats();
    char *a4 = my_realloc(a3, 100);
    heap_stats_t after = stats();
    ok(a4 == a3, "shrink happens in place");
    is_size(my_malloc_usable_size(a4), 112, "shrunk block has 112-byte payload");
    ok(after.free_bytes > before.free_bytes, "shrink released the tail to the free list");
    ok(all_bytes(a4, 'B', 100), "contents preserved after shrink");

    /* Small -> large -> larger -> small. */
    char *l = my_realloc(a4, MY_MMAP_THRESHOLD * 2);
    ok(l && stats().large_regions == 1, "growing past threshold moves to a dedicated mapping");
    ok(all_bytes(l, 'B', 100), "contents preserved into large block");
    memset(l, 'C', MY_MMAP_THRESHOLD * 2);
    char *l2 = my_realloc(l, MY_MMAP_THRESHOLD * 8);
    ok(l2 && all_bytes(l2, 'C', MY_MMAP_THRESHOLD * 2), "large -> larger preserves contents");
    char *s = my_realloc(l2, 200);
    ok(s && stats().large_regions == 0, "large -> small moves back to a small region");
    ok(all_bytes(s, 'C', 200), "contents preserved in large -> small");

    errno = 0;
    ok(my_realloc(s, SIZE_MAX) == NULL && errno == ENOMEM, "impossible realloc fails with ENOMEM");
    ok(all_bytes(s, 'C', 200), "original block untouched after failed realloc");

    my_free(s);
    my_free(g);
    ok_clean("realloc");
}

static void test_calloc(void)
{
    diag("calloc");
    char *d = my_malloc(256);
    memset(d, 0xAB, 256);
    my_free(d);
    char *z = my_calloc(16, 16);
    ok(z == d, "calloc reused the dirty block");
    ok(all_bytes(z, 0, 256), "calloc zero-fills a recycled block");
    my_free(z);

    char *big = my_calloc(1, MY_MMAP_THRESHOLD * 4);
    ok(big && all_bytes(big, 0, MY_MMAP_THRESHOLD * 4), "large calloc is zeroed");
    my_free(big);

    errno = 0;
    ok(my_calloc(SIZE_MAX / 2, 4) == NULL && errno == ENOMEM, "calloc overflow -> NULL, ENOMEM");
    ok(my_calloc(0, 10) == NULL, "calloc(0, n) returns NULL");
    ok_clean("calloc");
}

/* Run `fn` in a child process and report whether it died with SIGABRT. */
static bool dies_with_abort(void (*fn)(void))
{
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0)
            dup2(devnull, STDERR_FILENO);
        fn();
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

static void do_double_free(void)
{
    void *p = my_malloc(64);
    void *guard = my_malloc(64);   /* keeps p's header from being merged away */
    (void)guard;
    my_free(p);
    my_free(p);
}

static void do_bad_free(void)
{
    char *p = my_malloc(64);
    my_free(p + 16);
}

static void test_misuse(void)
{
    diag("misuse detection");
    ok(dies_with_abort(do_double_free), "double free aborts");
    ok(dies_with_abort(do_bad_free), "freeing an interior pointer aborts");
}

static void test_heap_dump(void)
{
    diag("heap_dump output follows");
    void *a = my_malloc(24), *b = my_malloc(200), *c = my_malloc(MY_MMAP_THRESHOLD);
    my_free(a);
    heap_dump();
    my_free(b);
    my_free(c);
    ok_clean("heap_dump");
}

/* ------------------------------------------------------------------------ */
/* Multithreaded stress                                                      */
/* ------------------------------------------------------------------------ */

enum { THREADS = 8, SLOTS = 256 };

typedef struct {
    int      id;
    long     ops;
    long     corruptions;
    long     misaligned;
} worker_t;

static inline uint64_t xorshift(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}

static void *stress_worker(void *arg)
{
    worker_t *w = arg;
    uint64_t rng = 0x9E3779B97F4A7C15ull * (uint64_t)(w->id + 1);
    unsigned char *ptr[SLOTS] = {0};
    size_t len[SLOTS] = {0};

    for (long i = 0; i < w->ops; i++) {
        uint64_t r = xorshift(&rng);
        int s = (int)(r % SLOTS);
        unsigned char tag = (unsigned char)(w->id * 31 + s);

        if (!ptr[s]) {
            size_t n = (r >> 20) % 500 == 0 ? MY_MMAP_THRESHOLD + (r >> 32) % 65536
                                            : 1 + (r >> 32) % 2048;
            ptr[s] = (r >> 12) & 1 ? my_malloc(n) : my_calloc(1, n);
            if (!ptr[s]) { w->corruptions++; continue; }
            if (!aligned16(ptr[s])) w->misaligned++;
            memset(ptr[s], tag, n);
            len[s] = n;
        } else {
            if (!all_bytes(ptr[s], tag, len[s]))
                w->corruptions++;
            if ((r >> 8) % 3 == 0) {
                size_t n = 1 + (r >> 32) % 4096;
                unsigned char *np = my_realloc(ptr[s], n);
                if (!np) { w->corruptions++; continue; }
                if (!aligned16(np)) w->misaligned++;
                size_t keep = n < len[s] ? n : len[s];
                if (!all_bytes(np, tag, keep))
                    w->corruptions++;
                memset(np, tag, n);
                ptr[s] = np;
                len[s] = n;
            } else {
                my_free(ptr[s]);
                ptr[s] = NULL;
            }
        }
    }
    for (int s = 0; s < SLOTS; s++)
        my_free(ptr[s]);
    return NULL;
}

static void test_threads(void)
{
    long ops = 100000;
    const char *env = getenv("STRESS_OPS");
    if (env && atol(env) > 0)
        ops = atol(env);
    diag("multithreaded stress: %d threads x %ld ops", THREADS, ops);

    pthread_t th[THREADS];
    worker_t w[THREADS];
    for (int i = 0; i < THREADS; i++) {
        w[i] = (worker_t){ .id = i, .ops = ops };
        pthread_create(&th[i], NULL, stress_worker, &w[i]);
    }
    long corrupt = 0, misaligned = 0;
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
        corrupt += w[i].corruptions;
        misaligned += w[i].misaligned;
    }
    ok(corrupt == 0, "no payload corruption or failed allocation across threads (%ld)", corrupt);
    ok(misaligned == 0, "all pointers 16-byte aligned under contention (%ld)", misaligned);
    ok_clean("threads");
    is_size(stats().regions, 1, "all extra regions returned to the OS after stress");
}

int main(void)
{
    plan(NO_PLAN);
    test_basic();
    test_alignment();
    test_splitting();
    test_coalescing();
    test_unmap();
    test_realloc();
    test_calloc();
    test_misuse();
    test_heap_dump();
    test_threads();
    done_testing();
}
