/*
 * bench.c - Throughput comparison of my_malloc/my_free vs system malloc/free.
 *
 * Workloads (each op = one allocation + one free):
 *   fixed-64     tight loop of 64-byte malloc/free pairs
 *   random-live  1024 live slots; each op frees a random slot and refills it
 *                with a random 16..4096-byte block (exercises best-fit,
 *                splitting and coalescing under fragmentation)
 *   realloc      random growth/shrink of 256 live blocks via realloc
 *   threads-4    random-live run concurrently in 4 threads (shared heap)
 *
 * Output is a Markdown table that can be pasted into README.md.
 */
#include "allocator.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    const char *name;
    void *(*alloc)(size_t);
    void  (*release)(void *);
    void *(*resize)(void *, size_t);
} allocator_t;

static const allocator_t SYSTEM = { "system", malloc, free, realloc };
static const allocator_t CUSTOM = { "my_*",   my_malloc, my_free, my_realloc };

static volatile unsigned char sink;

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static inline uint64_t xorshift(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}

static void run_fixed(const allocator_t *a, long ops)
{
    for (long i = 0; i < ops; i++) {
        unsigned char *p = a->alloc(64);
        p[0] = (unsigned char)i;
        sink = p[0];
        a->release(p);
    }
}

enum { LIVE = 1024 };

static void run_random(const allocator_t *a, long ops, uint64_t seed)
{
    unsigned char *slot[LIVE] = {0};
    uint64_t rng = seed;
    for (long i = 0; i < ops; i++) {
        uint64_t r = xorshift(&rng);
        int s = (int)(r % LIVE);
        a->release(slot[s]);
        size_t n = 16 + (r >> 32) % 4081;
        slot[s] = a->alloc(n);
        slot[s][0] = (unsigned char)r;
        slot[s][n - 1] = (unsigned char)r;
    }
    for (int s = 0; s < LIVE; s++)
        a->release(slot[s]);
}

static void run_realloc(const allocator_t *a, long ops)
{
    enum { N = 256 };
    unsigned char *slot[N];
    for (int i = 0; i < N; i++)
        slot[i] = a->alloc(32);
    uint64_t rng = 42;
    for (long i = 0; i < ops; i++) {
        uint64_t r = xorshift(&rng);
        int s = (int)(r % N);
        size_t n = 16 + (r >> 32) % 8192;
        slot[s] = a->resize(slot[s], n);
        slot[s][n - 1] = (unsigned char)r;
    }
    for (int i = 0; i < N; i++)
        a->release(slot[i]);
}

typedef struct { const allocator_t *a; long ops; uint64_t seed; } thread_arg_t;

static void *thread_main(void *p)
{
    thread_arg_t *t = p;
    run_random(t->a, t->ops, t->seed);
    return NULL;
}

enum { NTHREADS = 4 };

static void run_threads(const allocator_t *a, long ops_per_thread)
{
    pthread_t th[NTHREADS];
    thread_arg_t args[NTHREADS];
    for (int i = 0; i < NTHREADS; i++) {
        args[i] = (thread_arg_t){ a, ops_per_thread, 0x1234567ull * (uint64_t)(i + 1) };
        pthread_create(&th[i], NULL, thread_main, &args[i]);
    }
    for (int i = 0; i < NTHREADS; i++)
        pthread_join(th[i], NULL);
}

typedef enum { W_FIXED, W_RANDOM, W_REALLOC, W_THREADS } workload_t;

/* Best of `reps` runs, in million ops per second. */
static double measure(const allocator_t *a, workload_t w, long ops, int reps)
{
    double best = 0;
    for (int r = 0; r < reps; r++) {
        double t0 = now_sec();
        switch (w) {
        case W_FIXED:   run_fixed(a, ops); break;
        case W_RANDOM:  run_random(a, ops, 0xC0FFEE); break;
        case W_REALLOC: run_realloc(a, ops); break;
        case W_THREADS: run_threads(a, ops / NTHREADS); break;
        }
        double mops = (double)ops / (now_sec() - t0) / 1e6;
        if (mops > best)
            best = mops;
    }
    return best;
}

int main(int argc, char **argv)
{
    long scale = argc > 1 ? atol(argv[1]) : 1;
    if (scale < 1)
        scale = 1;
    const struct { const char *name; workload_t w; long ops; } cases[] = {
        { "fixed-64 malloc/free",          W_FIXED,   5000000 * scale },
        { "random 16-4096 B, 1024 live",   W_RANDOM,  2000000 * scale },
        { "realloc 16-8192 B, 256 live",   W_REALLOC, 1000000 * scale },
        { "random, 4 threads (shared)",    W_THREADS, 2000000 * scale },
    };

    printf("| Workload | ops | system (Mops/s) | my_* (Mops/s) | my_* / system |\n");
    printf("|---|---:|---:|---:|---:|\n");
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        double sys = measure(&SYSTEM, cases[i].w, cases[i].ops, 3);
        double my  = measure(&CUSTOM, cases[i].w, cases[i].ops, 3);
        printf("| %s | %ld | %.2f | %.2f | %.2fx |\n", cases[i].name, cases[i].ops,
               sys, my, my / sys);
        fflush(stdout);
    }
    return 0;
}
