# mmalloc: a thread-safe custom memory allocator in C17

A general-purpose `malloc` replacement built directly on `mmap(2)`. It targets
macOS on Apple Silicon (arm64) and works on any POSIX system with a C17 compiler.

```c
#include "allocator.h"

void  *my_malloc(size_t size);
void   my_free(void *ptr);
void  *my_calloc(size_t nmemb, size_t size);
void  *my_realloc(void *ptr, size_t size);
size_t my_malloc_usable_size(void *ptr);

void   heap_dump(void);                  /* print every region / block / bin */
void   heap_get_stats(heap_stats_t *);   /* counters used by the test suite  */
int    heap_check(void);                 /* verify all heap invariants       */
```

## Features

| | |
|---|---|
| OS memory | `mmap(MAP_PRIVATE \| MAP_ANONYMOUS)` in multiples of `sysconf(_SC_PAGESIZE)` (16 KiB on Apple Silicon). No `sbrk`. |
| Alignment | Every returned pointer is **16-byte aligned** (the arm64 ABI `max_align_t`), guaranteed by construction and checked by `heap_check`. |
| Free lists | Explicit **doubly-linked** free lists, segregated into 118 size-class bins with a bitmap of non-empty bins. |
| Placement | **Exact best fit**, with an early exit on an exact match. |
| Splitting | A chosen block is split when the remainder is at least `sizeof(block_header_t) + 16`. |
| Coalescing | Immediate **forward and backward** merging on every free, using a `prev_phys` back-pointer. |
| Unmapping | Empty small regions go back to the OS with `munmap`, with one region kept as a cache. Large blocks (≥ 128 KiB) get their own mapping, which is unmapped on free. |
| `realloc` | Shrinks in place. Grows in place by absorbing a free neighbour, otherwise allocates, copies and frees. |
| `calloc` | Detects multiplication overflow. Skips the `memset` for fresh `mmap` pages, which are already zero. |
| Thread safety | One global `pthread_mutex_t`. `pthread_atfork` handlers keep the heap usable in a forked child. |
| Hardening | A header magic number catches double frees and invalid or interior pointers, and aborts with a diagnostic. |

## Architecture

### Regions and blocks

Each `mmap` call creates a **region**. A region starts with a small
`region_t` header (all regions are linked into a list so `heap_dump` can walk
them), followed by a run of **blocks** that exactly tile the rest of the
mapping:

```
 region base (page aligned)                                              region end
 │                                                                              │
 ▼                                                                              ▼
 ┌──────────┬────────┬─────────────┬────────┬───────────┬────────┬─────────────┐
 │ region_t │ header │  payload    │ header │  payload  │ header │  payload    │
 │  32 B    │  48 B  │  USED 112 B │  48 B  │  FREE 64 B│  48 B  │  FREE ...   │
 └──────────┴────────┴─────────────┴────────┴───────────┴────────┴─────────────┘
            │        ▲                 ▲  │
            │        └ user pointer    │  └─ next/prev ──► bin[3] free list ◄──► …
            │          (16-B aligned)  │
            └──────── prev_phys ◄──────┘   (physical back-pointer used for
                                            backward coalescing)
```

```c
typedef struct block_header {        /* 48 bytes, multiple of 16 */
    size_t               size;       /* payload bytes, multiple of 16    */
    uint32_t             magic;      /* 0xA110C8ED while header is live  */
    bool                 free;
    struct block_header *next;       /* free-list links (free blocks)    */
    struct block_header *prev;
    struct block_header *prev_phys;  /* physical predecessor or NULL     */
    region_t            *region;     /* owning mapping                   */
} block_header_t;
```

The pointer arithmetic all comes from three facts:

* `payload = (char *)hdr + sizeof(block_header_t)`
* `next physical block = (char *)hdr + sizeof(block_header_t) + hdr->size`. The block is the last one if this address equals the region end.
* `previous physical block = hdr->prev_phys`

The region base is page aligned, and `sizeof(region_t)` (padded), `sizeof(block_header_t)` and every `size` are multiples of 16. That makes every payload 16-byte aligned with no per-allocation padding.

### Free-list bins

| Bins | Sizes |
|---|---|
| 0 – 63 | exact classes 16, 32, …, 1024 bytes |
| 64 – 117 | power-of-two ranges `[1025, 2047]`, `[2048, 4095]`, … |

A 128-bit bitmap marks the non-empty bins. To find a block for `n` bytes, the
allocator starts at `bin(n)` and jumps to each non-empty bin with
`__builtin_ctzll`. It returns the head of an exact-size small bin, or the
smallest fitting block of a range bin. Every block in a higher bin is larger
than every block in a lower one, so this is still the **global best fit**. It
just avoids scanning one long list.

### Allocation path

1. Round the request up to a multiple of 16 (minimum 16).
2. If it is ≥ 128 KiB, `mmap` a dedicated region holding a single block.
3. Otherwise, take the best-fit block off its bin. If nothing fits, `mmap` a new
   256 KiB region (larger if the request needs it).
4. Split off the tail if it can hold a header plus 16 bytes, and put the tail in its bin.

### Free path

1. Validate the magic number and the free flag, and abort on a double or invalid free.
2. Large block: `munmap` its region right away.
3. Otherwise, merge with the next physical block if it is free, then with the
   previous one (`prev_phys`), fixing the `prev_phys` of the block after.
4. If the merged block now spans the whole region and another small region
   exists, `munmap` it. If not, insert it into its bin.

### Trade-offs

* **One global lock** is simple and obviously correct, but it serialises all
  threads. This is the main gap to the system allocator in the 4-thread
  benchmark. Per-thread arenas or caches would be the next step.
* **48-byte headers** keep the code simple (no boundary-tag footers, no packed
  flag bits) at the cost of more overhead on tiny allocations.
* **Keeping one empty region** trades 256 KiB of RSS for not thrashing
  `mmap`/`munmap` in alloc/free loops.

## Building and testing

Requires `clang` (or `gcc`) and `make`. libtap is optional: the Makefile picks it
up from `/usr/local` or `/opt/homebrew`, and otherwise uses the bundled
`tests/tap_lite.h`. Pass `NO_LIBTAP=1` to force the fallback.

```bash
make          # build/liballocator.a, build/test_allocator, build/bench
```

```bash
make test     # TAP unit tests (80 assertions)
```

```bash
make asan     # tests under -fsanitize=address,undefined
```

```bash
make tsan     # tests under -fsanitize=thread
```

```bash
make bench    # throughput vs system malloc
```

```bash
make clean
```

`STRESS_OPS=<n> make test` changes the number of operations per thread in the stress test (default 100 000).

### What the tests cover

* basic alloc/free, `malloc(0)`, `free(NULL)`, `malloc(SIZE_MAX)` → `ENOMEM`
* 16-byte alignment across 600 mixed sizes, a fragmented heap, and large mappings
* splitting (exact remainder accounting, and no split when the remainder is too small)
* backward, forward and three-way coalescing, plus merging into trailing free space
* `munmap` of empty regions and large mappings, and mapped bytes returning to baseline
* `realloc`: NULL/0 edge cases, in-place grow, moving grow, in-place shrink,
  small ↔ large transitions, and a failed realloc leaving the block intact
* `calloc`: zeroing recycled memory, large calloc, overflow detection
* double free and interior-pointer free abort (checked in a forked child)
* 8 threads × 100k random malloc/calloc/realloc/free operations, with
  per-byte pattern checks, followed by `heap_check()` and a check that the heap is empty

Every test ends by asserting `heap_check() == 0`, which validates magic numbers,
physical linkage, the no-adjacent-free-blocks invariant, bin membership, the
bitmap, and that the free lists agree with the regions.

## Benchmark results

`make bench`, Apple M5, macOS 26 (Darwin 25.6), Apple clang 21, `-O2`.
Best of 3 runs. One op is one allocation plus one free (or one `realloc`).

| Workload | ops | system (Mops/s) | my_* (Mops/s) | my_* / system |
|---|---:|---:|---:|---:|
| fixed-64 malloc/free | 5,000,000 | 38.71 | 38.12 | 0.98× |
| random 16–4096 B, 1024 live | 2,000,000 | 18.37 | 10.00 | 0.54× |
| realloc 16–8192 B, 256 live | 1,000,000 | 8.15 | 8.99 | 1.10× |
| random, 4 threads (shared heap) | 2,000,000 | 8.09 | 1.87 | 0.23× |

What the numbers show:

* Single-threaded, the allocator is roughly on par with the macOS system
  allocator for fixed sizes and `realloc`. It is about half the speed under heavy
  random-size fragmentation.
* The first version used a single best-fit list and managed only **0.10×**
  (random) and **0.02×** (4 threads), because each allocation scanned thousands
  of free blocks. Segregated bins kept exact best fit and gave a 5–10× speedup.
* The multithreaded gap comes from the global mutex. libmalloc uses per-CPU
  magazines.

## Repository layout

```
include/allocator.h      public API and documentation
src/allocator.c          implementation
tests/test_allocator.c   TAP test suite
tests/tap_lite.h         header-only TAP fallback when libtap is not installed
benchmarks/bench.c       throughput benchmark
Makefile                 all / test / bench / asan / tsan / clean
```
