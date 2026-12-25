/*
 * Freestanding engine allocator (execution-model section 5, decision G15).
 *
 * Carves fixed 64 KB slabs from the runtime window's arena region:
 *   - Per-thread arenas (lock-free small bins, intrusive slab list returned to
 *     the process pool on reset/slot free).
 *   - Process-wide pool free-slab list and segregated power-of-two large-block
 *     bins (8 KB .. 1 MB) behind a fork-safe atomic spinlock.
 *   - One process-wide cache arena behind an atomic spinlock that records its
 *     owner tid, dropped cleanly after fork if a vanished thread held it.
 *
 * Tracks lock_depth on the current thread so blocking syscalls can assert
 * that no runtime lock is held across them (section 5).
 */
#ifndef AYANA_ALLOC_H
#define AYANA_ALLOC_H

#include <stddef.h>
#include <stdint.h>

#define AYANA_ALLOC_SLAB_SIZE     65536u  /* 64 KB slab */
#define AYANA_ALLOC_CLASSES       8u      /* 32, 64, 128, 256, 512, 1024, 2048, 4096 */
#define AYANA_ALLOC_MIN_SHIFT     5u      /* 32 B minimum block */
#define AYANA_ALLOC_MAX_CLASS     4096u
#define AYANA_ALLOC_LARGE_SHIFT   13u     /* 8192 B (8 KB) first large class */
#define AYANA_ALLOC_LARGE_CLASSES 12u     /* 8K, 16K, ... 16M */
#define AYANA_ALLOC_LARGE_MAX     (1u << (AYANA_ALLOC_LARGE_SHIFT + AYANA_ALLOC_LARGE_CLASSES - 1u))

struct ayana_alloc_free_node {
  struct ayana_alloc_free_node *next;
};

struct ayana_slab_hdr {
  struct ayana_slab_hdr *next;
  uint64_t pad;
};

/* Stands before every large block while it is in use. */
struct ayana_large_hdr {
  struct ayana_large_hdr *next;
  struct ayana_large_hdr **link; /* what points to this one */
  uint64_t size;
  uint64_t pad;
};

struct ayana_alloc_pool {
  uint8_t *base;
  uint64_t size;
  uint64_t bump; /* atomic byte offset into [base, base + size) */
  uint32_t lock; /* spinlock protecting free_slabs and large_bins */
  uint32_t owner_tid;
  struct ayana_slab_hdr *free_slabs;
  struct ayana_alloc_free_node *large_bins[AYANA_ALLOC_LARGE_CLASSES];
  uint64_t slabs_carved;
  uint64_t slabs_reused;
  uint64_t slabs_returned;
  uint64_t large_carved;
  uint64_t large_reused;
};

struct ayana_arena {
  struct ayana_alloc_pool *pool;
  uint8_t *cur_slab; /* head of intrusive ayana_slab_hdr chain owned by this arena */
  uint32_t cur_off;
  uint32_t cur_cap;
  struct ayana_alloc_free_node *bins[AYANA_ALLOC_CLASSES];
  struct ayana_large_hdr *large; /* the large blocks this arena has given out */
  uint64_t bytes_live;
};

struct ayana_cache_arena {
  uint32_t lock;      /* 0 = unlocked, 1 = locked */
  uint32_t owner_tid; /* tid of lock holder (0 if unlocked) */
  uint32_t dropped_count;
  struct ayana_arena arena;
};

void  ayana_alloc_pool_init(struct ayana_alloc_pool *pool, void *base, uint64_t size);
void  ayana_alloc_pool_post_fork(struct ayana_alloc_pool *pool);
void *ayana_alloc_pool_carve(struct ayana_alloc_pool *pool, uint64_t bytes);

uint8_t *ayana_alloc_pool_get_slab(struct ayana_alloc_pool *pool);
void     ayana_alloc_pool_put_slab(struct ayana_alloc_pool *pool, uint8_t *slab);

void  ayana_arena_init(struct ayana_arena *a, struct ayana_alloc_pool *pool);
void *ayana_arena_alloc(struct ayana_arena *a, size_t size);
/* Contract: `size` MUST match the size passed to ayana_arena_alloc() so
 * small and segregated large-block bins never recycle an undersized block. */
void  ayana_arena_free(struct ayana_arena *a, void *ptr, size_t size);
void  ayana_arena_reset(struct ayana_arena *a);

void  ayana_cache_arena_init(struct ayana_cache_arena *ca, struct ayana_alloc_pool *pool);
void *ayana_cache_alloc(struct ayana_cache_arena *ca, uint32_t tid,
                        uint32_t *lock_depth, size_t size);
void  ayana_cache_free(struct ayana_cache_arena *ca, uint32_t tid,
                       uint32_t *lock_depth, void *ptr, size_t size);
void  ayana_cache_post_fork(struct ayana_cache_arena *ca, uint32_t child_tid);

#endif /* AYANA_ALLOC_H */
