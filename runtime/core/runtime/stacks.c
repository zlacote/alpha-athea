/*
 * Lock-free runtime stack and alternate signal stack pool (4.3, 4.5, B6, B26).
 */
#include "ayana/stacks.h"
#include "ayana/util.h"
#include "ayana/errno.h"

static inline struct ayana_thread_slot *slot_at_index(const struct ayana_stack_pool *sp,
                                                      uint32_t idx) {
  uint64_t slot_base = sp->base + ((uint64_t)idx << AYANA_SLOT_SHIFT);
  return (struct ayana_thread_slot *)(uintptr_t)(slot_base + AYANA_SLOT_META_OFF);
}

static void count_in(struct ayana_stack_pool *sp, const struct ayana_thread_slot *slot) {
  uint32_t before = __atomic_fetch_add(&sp->live, 1u, __ATOMIC_ACQ_REL);
  __atomic_store_n(&sp->only, before == 0u ? slot->index + 1u : 0u, __ATOMIC_RELEASE);
}

void ayana_stacks_found(struct ayana_stack_pool *sp, const struct ayana_thread_slot *slot) {
  /* A thread that is alone cannot get company behind its back. */
  if (__atomic_load_n(&sp->live, __ATOMIC_ACQUIRE) == 1u) {
    __atomic_store_n(&sp->only, slot->index + 1u, __ATOMIC_RELEASE);
    return;
  }
  uint32_t *h = &sp->slot_hint[slot->thread.tid_real & ((1u << AYANA_SLOT_HINT_BITS) - 1u)];
  if (__atomic_load_n(h, __ATOMIC_RELAXED) != slot->index + 1u) __atomic_store_n(h, slot->index + 1u, __ATOMIC_RELAXED);
}

int ayana_stacks_init(struct ayana_stack_pool *sp,
                      uint64_t base, uint64_t size,
                      ayana_mprotect_fn mprotect_cb,
                      struct ayana_alloc_pool *alloc_pool) {
  if (!sp || (base & (AYANA_SLOT_STRIDE - 1ULL)) != 0u || size < AYANA_SLOT_STRIDE) {
    return -E_INVAL;
  }
  sp->base = base;
  sp->size = size;
  sp->capacity = (uint32_t)(size >> AYANA_SLOT_SHIFT);
  __atomic_store_n(&sp->carved, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->free_head, (uint64_t)AYANA_SLOT_NONE, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->live, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->only, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->renumbered, 0u, __ATOMIC_RELEASE);
  sp->mprotect_cb = mprotect_cb;
  sp->alloc_pool = alloc_pool;
  return 0;
}

struct ayana_thread_slot *ayana_stacks_alloc(struct ayana_stack_pool *sp) {
  if (!sp) return NULL;

  uint64_t head = __atomic_load_n(&sp->free_head, __ATOMIC_ACQUIRE);
  while ((uint32_t)head != AYANA_SLOT_NONE) {
    uint32_t idx = (uint32_t)head;
    uint64_t gen = head >> 32;
    struct ayana_thread_slot *slot = slot_at_index(sp, idx);
    uint32_t next = __atomic_load_n(&slot->next_free, __ATOMIC_RELAXED);
    uint64_t desired = ((gen + 1ULL) << 32) | (uint64_t)next;
    if (__atomic_compare_exchange_n(&sp->free_head, &head, desired, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      /* A thread finds its slot by its number: the last owner's must not be there any more. */
      __atomic_store_n(&slot->thread.tid_real, 0u, __ATOMIC_RELAXED);
      __atomic_store_n(&slot->in_use, 1u, __ATOMIC_RELEASE);
      ayana_arena_reset(&slot->arena);
      ayana_sig_thread_init(&slot->sig);
      ayana_keeper_conn_init(&slot->keeper);
      slot->keeper_rfd = -1;
      slot->begin = AYANA_BEGIN_NOW;
      slot->thread.tid_virt = 0u;
      slot->thread.clear_tid = 0ULL;
      slot->thread.lock_depth = 0u;
      slot->thread.is_vfork_child = 0u;
      slot->thread.robust_list_head = 0ULL;
      slot->thread.robust_list_len = 0ULL;
      count_in(sp, slot);
      return slot;
    }
  }

  uint32_t idx = __atomic_load_n(&sp->carved, __ATOMIC_RELAXED);
  for (;;) {
    if (idx >= sp->capacity) return NULL;
    if (__atomic_compare_exchange_n(&sp->carved, &idx, idx + 1u, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      break;
    }
  }

  uint64_t sbase = sp->base + ((uint64_t)idx << AYANA_SLOT_SHIFT);
  if (sp->mprotect_cb) {
    if (sp->mprotect_cb((void *)(uintptr_t)sbase, AYANA_SLOT_GUARD_SIZE, 0) != 0 ||
        sp->mprotect_cb((void *)(uintptr_t)(sbase + AYANA_SLOT_GUARD2_OFF), AYANA_SLOT_GUARD_SIZE, 0) != 0) {
      return NULL;
    }
  }

  struct ayana_thread_slot *slot = slot_at_index(sp, idx);
  ayana_memset(slot, 0, sizeof(*slot));
  slot->magic = AYANA_SLOT_MAGIC;
  slot->index = idx;
  slot->next_free = AYANA_SLOT_NONE;
  slot->slot_base = sbase;
  slot->alt_stack_base = sbase + AYANA_SLOT_ALT_OFF;
  slot->alt_stack_size = AYANA_SLOT_ALT_SIZE;
  slot->rt_stack_top = (sbase + AYANA_SLOT_ALT_OFF + AYANA_SLOT_ALT_SIZE) & ~15ULL;
  ayana_sig_thread_init(&slot->sig);
  ayana_keeper_conn_init(&slot->keeper);
  slot->keeper_rfd = -1;
  ayana_arena_init(&slot->arena, sp->alloc_pool);
  __atomic_store_n(&slot->in_use, 1u, __ATOMIC_RELEASE);
  count_in(sp, slot);
  return slot;
}

void ayana_stacks_free(struct ayana_stack_pool *sp, struct ayana_thread_slot *slot) {
  if (!sp || !slot || slot->magic != AYANA_SLOT_MAGIC) return;
  ayana_arena_reset(&slot->arena);
  __atomic_store_n(&slot->in_use, 0u, __ATOMIC_RELEASE);
  __atomic_fetch_sub(&sp->live, 1u, __ATOMIC_ACQ_REL);

  uint64_t head = __atomic_load_n(&sp->free_head, __ATOMIC_ACQUIRE);
  for (;;) {
    uint32_t old_idx = (uint32_t)head;
    uint64_t gen = head >> 32;
    __atomic_store_n(&slot->next_free, old_idx, __ATOMIC_RELAXED);
    uint64_t desired = ((gen + 1ULL) << 32) | (uint64_t)slot->index;
    if (__atomic_compare_exchange_n(&sp->free_head, &head, desired, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      return;
    }
  }
}

struct ayana_thread_slot *ayana_stacks_from_sp(const struct ayana_stack_pool *sp,
                                               uint64_t ptr) {
  if (!sp || ptr < sp->base || ptr >= sp->base + sp->size) return NULL;
  uint32_t idx = (uint32_t)((ptr - sp->base) >> AYANA_SLOT_SHIFT);
  uint32_t carved = __atomic_load_n(&sp->carved, __ATOMIC_ACQUIRE);
  if (idx >= carved) return NULL;
  struct ayana_thread_slot *slot = slot_at_index(sp, idx);
  return (slot->magic == AYANA_SLOT_MAGIC) ? slot : NULL;
}


struct ayana_thread_slot *ayana_stacks_find_by_tid(const struct ayana_stack_pool *sp, uint32_t tid_real) {
  if (!sp || tid_real == 0u) return NULL;
  uint32_t carved = __atomic_load_n(&sp->carved, __ATOMIC_ACQUIRE);
  for (uint32_t i = 0; i < carved; i++) {
    struct ayana_thread_slot *s = slot_at_index(sp, i);
    if (__atomic_load_n(&s->in_use, __ATOMIC_ACQUIRE) == 0u) continue;
    if (s->thread.tid_real == tid_real) return s;
  }
  return NULL;
}

static const struct ayana_thread_slot *find_virt(const struct ayana_stack_pool *sp, uint32_t tid) {
  uint32_t carved = __atomic_load_n(&sp->carved, __ATOMIC_ACQUIRE);
  for (uint32_t i = 0u; i < carved; i++) {
    const struct ayana_thread_slot *s = slot_at_index(sp, i);
    if (__atomic_load_n(&s->in_use, __ATOMIC_ACQUIRE) == 0u) continue;
    if (__atomic_load_n(&s->thread.tid_virt, __ATOMIC_ACQUIRE) == tid) return s;
  }
  return NULL;
}

uint32_t ayana_stacks_tid_v2r(const struct ayana_stack_pool *sp, uint32_t tid_virt) {
  if (!sp || tid_virt == 0u) return 0u;
  if (__atomic_load_n(&sp->renumbered, __ATOMIC_ACQUIRE) == 0u) return tid_virt;
  const struct ayana_thread_slot *s = find_virt(sp, tid_virt);
  return s ? __atomic_load_n(&s->thread.tid_real, __ATOMIC_ACQUIRE) : 0u;
}

/* Whoever goes by this number has a real one of its own that nobody goes by, or
 * the next in the row has. Two threads never end up at the same one: no two rows
 * have a member in common. */
uint32_t ayana_stacks_new_tid(const struct ayana_stack_pool *sp, uint32_t tid_real) {
  uint32_t tid = tid_real;
  for (uint32_t n = 0u; sp && n < sp->capacity; n++) {
    const struct ayana_thread_slot *s = find_virt(sp, tid);
    if (!s) break;
    tid = __atomic_load_n(&s->thread.tid_real, __ATOMIC_ACQUIRE);
  }
  return tid;
}

void ayana_stacks_post_fork(struct ayana_stack_pool *sp,
                            struct ayana_thread_slot *keep_slot) {
  if (!sp) return;
  uint32_t carved = __atomic_load_n(&sp->carved, __ATOMIC_RELAXED);
  uint32_t head_idx = AYANA_SLOT_NONE;
  for (uint32_t i = 0; i < carved; i++) {
    struct ayana_thread_slot *s = slot_at_index(sp, i);
    if (s == keep_slot) continue;
    s->in_use = 0u;
    ayana_arena_reset(&s->arena);
    ayana_sig_thread_init(&s->sig);
    ayana_keeper_conn_init(&s->keeper);
    s->keeper_rfd = -1;
    s->next_free = head_idx;
    head_idx = i;
  }
  __atomic_store_n(&sp->free_head, (uint64_t)head_idx, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->live, keep_slot ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->only, keep_slot ? keep_slot->index + 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->renumbered, 0u, __ATOMIC_RELEASE); /* one thread, and it knows its number */
}
