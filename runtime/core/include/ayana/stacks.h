/*
 * Lock-free runtime stack and alternate signal stack pool (4.3, 4.5, B6, B26).
 *
 * Each thread slot occupies one 256 KB-aligned slice of the stack pool:
 *   [+0x00000, +0x04000)  16 KB lower guard page (PROT_NONE)
 *   [+0x04000, +0x24000)  128 KB thread runtime & alternate signal stack
 *   [+0x24000, +0x28000)  16 KB upper guard page (PROT_NONE)
 *   [+0x28000, +0x2c000)  16 KB thread slot metadata (struct ayana_thread_slot)
 *   [+0x2c000, +0x40000)  reserved padding to 256 KB power-of-two boundary
 */
#ifndef AYANA_STACKS_H
#define AYANA_STACKS_H

/* Slot fields that start_aarch64.S reads and writes; checked against the
 * structure below, so the assembly cannot drift from the C layout. */
#define AYANA_SLOT_TID_REAL_OFF      8916
#define AYANA_SLOT_SAVED_RET_PC_OFF  9160
#define AYANA_POOL_LIVE_OFF          0x30
#define AYANA_POOL_ONLY_OFF          0x34
#define AYANA_POOL_HINT_OFF          0x38
#define AYANA_SLOT_HINT_BITS         10

#ifndef __ASSEMBLER__

#include <stddef.h>
#include <stdint.h>
#include "ayana/alloc.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/keeper_ipc.h"
#include "ayana/signals.h"

#define AYANA_SLOT_SHIFT       18u
#define AYANA_SLOT_STRIDE      (1ULL << AYANA_SLOT_SHIFT)  /* 256 KB */
#define AYANA_SLOT_GUARD_SIZE  0x04000ULL                  /* 16 KB */
#define AYANA_SLOT_ALT_OFF     0x04000ULL
#define AYANA_SLOT_ALT_SIZE    0x20000ULL                  /* 128 KB */
#define AYANA_SLOT_GUARD2_OFF  0x24000ULL
#define AYANA_SLOT_META_OFF    0x28000ULL

#define AYANA_SLOT_MAGIC       0x534c4f54u                 /* "SLOT" */
#define AYANA_SLOT_NONE        0xffffffffu

#define AYANA_BEGIN_NOW        0u
#define AYANA_BEGIN_NUMBERED   1u /* its creator finds a number for it */
#define AYANA_BEGIN_RESTORED   2u /* on its way to the point where it was saved */
#define AYANA_BEGIN_READY      3u /* there, and waiting for all the others */

typedef long (*ayana_mprotect_fn)(void *addr, uint64_t len, int prot);

struct ayana_thread_slot {
  uint32_t magic;            /* offset 0x00 */
  uint32_t index;            /* offset 0x04 */
  uint32_t next_free;        /* offset 0x08 */
  uint32_t in_use;           /* offset 0x0c */
  uint64_t slot_base;        /* offset 0x10 */
  uint64_t alt_stack_base;   /* offset 0x18 (read by ayana_sig_return_stub) */
  uint64_t alt_stack_size;   /* offset 0x20 (read by ayana_sig_return_stub) */
  uint64_t rt_stack_top;     /* offset 0x28 */
  struct ayana_thread_sig_state sig; /* offset 0x30: virt_mask at 0x30 */
  struct ayana_thread thread;
  struct ayana_arena arena;
  struct ayana_keeper_conn keeper;
  uint64_t child_entry_frame;
  uint64_t saved_ret_pc;
  uint64_t stub_arg0;        /* x0 of the syscall a patched site makes, for a restart */
  int32_t  keeper_rfd;
  uint32_t begin;            /* AYANA_BEGIN_*: what a new thread waits for */
  struct ayana_vfork_ident vfork_ident;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(offsetof(struct ayana_thread_slot, alt_stack_base) == 0x18, "slot alt_stack_base offset");
_Static_assert(offsetof(struct ayana_thread_slot, alt_stack_size) == 0x20, "slot alt_stack_size offset");
_Static_assert(offsetof(struct ayana_thread_slot, index)          == 0x04, "slot index offset");
_Static_assert(offsetof(struct ayana_thread_slot, next_free)      == 0x08, "slot next_free offset");
_Static_assert(offsetof(struct ayana_thread_slot, in_use)         == 0x0c, "slot in_use offset");
_Static_assert(offsetof(struct ayana_thread_slot, rt_stack_top)   == 0x28, "slot rt_stack_top offset");
_Static_assert(offsetof(struct ayana_thread_slot, thread) + offsetof(struct ayana_thread, tid_real) == AYANA_SLOT_TID_REAL_OFF, "slot tid_real offset");
_Static_assert(offsetof(struct ayana_thread_slot, saved_ret_pc) == AYANA_SLOT_SAVED_RET_PC_OFF, "slot saved_ret_pc offset");
_Static_assert(offsetof(struct ayana_thread_slot, sig) == 0x30, "slot sig offset");
_Static_assert(offsetof(struct ayana_thread_sig_state, virt_mask) == 0x00, "sig virt_mask offset");
_Static_assert(offsetof(struct ayana_thread_slot, keeper_rfd) == 9176u, "slot keeper_rfd offset");
_Static_assert(sizeof(struct ayana_thread_slot) == 9184u + sizeof(struct ayana_vfork_ident), "slot exact size");
_Static_assert(sizeof(struct ayana_thread_slot) <= 0x3000u, "slot leaves room for the capture record (cold.h)");
#endif

struct ayana_stack_pool {
  uint64_t base;
  uint64_t size;
  uint32_t capacity;
  uint32_t carved;
  uint64_t free_head;
  ayana_mprotect_fn mprotect_cb;
  struct ayana_alloc_pool *alloc_pool;
  uint32_t live;  /* slots in use */
  uint32_t only;  /* the one slot in use, + 1; 0: ask the kernel which thread this is */
  uint32_t slot_hint[1u << AYANA_SLOT_HINT_BITS]; /* by thread number: where its slot, + 1, was last */
  uint32_t renumbered; /* some thread goes by another number than the kernel's */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(offsetof(struct ayana_stack_pool, base)   == 0x00, "pool base offset");
_Static_assert(offsetof(struct ayana_stack_pool, carved) == 0x14, "pool carved offset");
_Static_assert(offsetof(struct ayana_stack_pool, free_head) == 0x18, "pool free_head offset");
_Static_assert(offsetof(struct ayana_stack_pool, live) == AYANA_POOL_LIVE_OFF, "pool live offset");
_Static_assert(offsetof(struct ayana_stack_pool, only) == AYANA_POOL_ONLY_OFF, "pool only offset");
_Static_assert(offsetof(struct ayana_stack_pool, slot_hint) == AYANA_POOL_HINT_OFF, "pool slot_hint offset");
#endif

int ayana_stacks_init(struct ayana_stack_pool *sp,
                      uint64_t base, uint64_t size,
                      ayana_mprotect_fn mprotect_cb,
                      struct ayana_alloc_pool *alloc_pool);

struct ayana_thread_slot *ayana_stacks_alloc(struct ayana_stack_pool *sp);

void ayana_stacks_free(struct ayana_stack_pool *sp, struct ayana_thread_slot *slot);

/* Called by a thread that had to be looked for: the next time is quicker. */
void ayana_stacks_found(struct ayana_stack_pool *sp, const struct ayana_thread_slot *slot);

struct ayana_thread_slot *ayana_stacks_from_sp(const struct ayana_stack_pool *sp,
                                               uint64_t ptr);

struct ayana_thread_slot *ayana_stacks_find_by_tid(const struct ayana_stack_pool *sp, uint32_t tid_real);

/* Threads that came back from a snapshot keep their numbers, which the kernel
 * may give to others now. The real number behind one, or 0; and a number for a
 * new thread that nobody in the process goes by. */
uint32_t ayana_stacks_tid_v2r(const struct ayana_stack_pool *sp, uint32_t tid_virt);
uint32_t ayana_stacks_new_tid(const struct ayana_stack_pool *sp, uint32_t tid_real);

void ayana_stacks_post_fork(struct ayana_stack_pool *sp,
                            struct ayana_thread_slot *keep_slot);

#endif /* __ASSEMBLER__ */
#endif /* AYANA_STACKS_H */
