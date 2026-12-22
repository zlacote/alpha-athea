/*
 * Patched syscall sites, stub blocks, retirement, and doorbell (section 4.8).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#include "ayana/patch.h"
#include "ayana/util.h"

#define E_INVAL  22
#define E_NOSPC  28
#define E_RANGE  34

static inline void pt_lock(struct ayana_patch_table *pt) {
  while (__atomic_exchange_n(&pt->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void pt_unlock(struct ayana_patch_table *pt) {
  __atomic_store_n(&pt->lock, 0u, __ATOMIC_RELEASE);
}

int ayana_patch_is_svc0(uint32_t insn) {
  return (insn == AYANA_AARCH64_SVC0_INSN) ? 1 : 0;
}

int ayana_patch_can_patch_nr(long nr) {
  if (nr < 0 || nr >= (long)AYANA_MAX_SYSCALL_NR) return 0;
  switch (nr) {
    case 93:  /* exit */
    case 94:  /* exit_group */
    case 132: /* sigaltstack */
    case 133: /* rt_sigsuspend */
    case 134: /* rt_sigaction */
    case 135: /* rt_sigprocmask */
    case 139: /* rt_sigreturn */
    case 220: /* clone */
    case 221: /* execve */
    case 281: /* execveat */
    case 435: /* clone3 */
      return 0;
    default:
      return 1;
  }
}

int ayana_patch_encode_b(uint64_t from_pc, uint64_t to_pc, uint32_t *out_insn) {
  if (!out_insn || (from_pc & 3ULL) != 0ULL || (to_pc & 3ULL) != 0ULL) return -E_INVAL;
  int64_t delta = (int64_t)(to_pc - from_pc);
  if (delta < AYANA_AARCH64_B_MIN_OFF || delta > AYANA_AARCH64_B_MAX_OFF) return -E_RANGE;
  uint32_t imm26 = (uint32_t)((delta >> 2) & 0x03ffffffLL);
  *out_insn = 0x14000000u | imm26;
  return 0;
}

int ayana_patch_emit_stub(uint64_t stub_pc, uint64_t site_pc,
                          uint32_t out_insns[AYANA_PATCH_STUB_INSNS]) {
  if (!out_insns || (stub_pc & 3ULL) != 0ULL || (site_pc & 3ULL) != 0ULL) return -E_INVAL;

  uint32_t b_back = 0u;
  int brc = ayana_patch_encode_b(stub_pc + 60ULL, site_pc + 4ULL, &b_back);
  if (brc < 0) return brc;

  /* 16-instruction (64-byte) AArch64 stub preserving all registers + NZCV:
   *  [0]  sub  sp, sp, #160           ; 128 B red-zone margin + 32 B save
   *  [1]  stp  x16, x17, [sp, #0]
   *  [2]  str  x30, [sp, #16]
   *  [3]  movz x16, #0x0080, lsl #16    ; x16 = 0x0000000000800000
   *  [4]  movk x16, #0x007f, lsl #32    ; x16 = 0x0000007f00800000 (AYANA_HEADER_ADDR_64)
   *  [5]  lsr  x30, x8, #9              ; non-zero iff (uint64_t)x8 >= 512 (no NZCV clobber)
   *  [6]  cbnz x30, +16                 ; jump to [10] if out of range
   *  [7]  ldr  x17, [x16, #8]           ; x17 = hdr->dispatch_table
   *  [8]  ldr  x17, [x17, x8, lsl #3]   ; x17 = dispatch_table[x8]
   *  [9]  b    +8                       ; jump to [11]
   *  [10] ldr  x17, [x16, #0x30]        ; x17 = hdr->gate_entry
   *  [11] blr  x17                      ; call BTI-marked target
   *  [12] ldp  x16, x17, [sp, #0]
   *  [13] ldr  x30, [sp, #16]
   *  [14] add  sp, sp, #160
   *  [15] b    <site_pc + 4>
   */
  uint32_t hdr_hw1 = (uint32_t)((AYANA_HEADER_ADDR_64 >> 16) & 0xffffULL);
  uint32_t hdr_hw2 = (uint32_t)((AYANA_HEADER_ADDR_64 >> 32) & 0xffffULL);

  out_insns[0]  = 0xd10283ffu;
  out_insns[1]  = 0xa90047f0u;
  out_insns[2]  = 0xf9000bfeu;
  out_insns[3]  = 0xd2a00010u | (hdr_hw1 << 5);
  out_insns[4]  = 0xf2c00010u | (hdr_hw2 << 5);
  out_insns[5]  = 0xd349fd1eu;
  out_insns[6]  = 0xb500009eu;
  out_insns[7]  = 0xf9400611u;
  out_insns[8]  = 0xf8687a31u;
  out_insns[9]  = 0x14000002u;
  out_insns[10] = 0xf9401a11u;
  out_insns[11] = 0xd63f0220u;
  out_insns[12] = 0xa94047f0u;
  out_insns[13] = 0xf9400bfeu;
  out_insns[14] = 0x910283ffu;
  out_insns[15] = b_back;
  return 0;
}

void ayana_patch_table_init(struct ayana_patch_table *pt) {
  if (!pt) return;
  ayana_memset(pt, 0, sizeof(*pt));
}

void ayana_patch_table_post_fork(struct ayana_patch_table *pt) {
  if (!pt) return;
  __atomic_store_n(&pt->lock, 0u, __ATOMIC_RELEASE);
}

int ayana_patch_add_block(struct ayana_patch_table *pt,
                          uint64_t block_base, uint64_t block_size,
                          uint64_t map_base, uint64_t map_size) {
  if (!pt || (block_base & 3ULL) != 0ULL || block_size < AYANA_PATCH_STUB_BYTES) return -E_INVAL;
  pt_lock(pt);
  int slot = -1;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_BLOCKS; i++) {
    if (!pt->blocks[i].in_use) { slot = (int)i; break; }
  }
  if (slot < 0) { pt_unlock(pt); return -E_NOSPC; }
  struct ayana_patch_block *b = &pt->blocks[slot];
  ayana_memset(b, 0, sizeof(*b));
  b->in_use = 1u;
  b->retired = 0u;
  b->block_base = ayana_strip_tag(block_base);
  b->block_size = block_size;
  b->map_base = ayana_strip_tag(map_base);
  b->map_size = map_size;
  b->used_stubs = 0u;
  b->max_stubs = (uint32_t)(block_size / AYANA_PATCH_STUB_BYTES);
  pt->block_count++;
  pt_unlock(pt);
  return slot;
}

int ayana_patch_alloc_retry_tail(struct ayana_patch_table *pt, uint64_t site_pc,
                                 uint64_t *out_retry_pc,
                                 uint32_t out_insns[AYANA_PATCH_STUB_INSNS]) {
  if (!pt || !out_retry_pc || !out_insns) return -E_INVAL;
  site_pc = ayana_strip_tag(site_pc);
  if ((site_pc & 3ULL) != 0ULL) return -E_INVAL;

  pt_lock(pt);
  int best_bi = -1;
  uint64_t best_dist = ~0ULL;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_BLOCKS; i++) {
    struct ayana_patch_block *b = &pt->blocks[i];
    if (!b->in_use || b->retired || b->used_stubs >= b->max_stubs) continue;
    uint64_t cand = b->block_base + (uint64_t)b->used_stubs * AYANA_PATCH_STUB_BYTES;
    uint32_t tmp_b = 0u;
    if (ayana_patch_encode_b(cand + 16ULL, site_pc, &tmp_b) != 0) continue;
    uint64_t dist = (cand >= site_pc) ? (cand - site_pc) : (site_pc - cand);
    if (dist < best_dist) {
      best_dist = dist;
      best_bi = (int)i;
    }
  }
  if (best_bi < 0) {
    pt_unlock(pt);
    return -E_RANGE;
  }

  struct ayana_patch_block *b = &pt->blocks[best_bi];
  uint64_t retry_pc = b->block_base + (uint64_t)b->used_stubs * AYANA_PATCH_STUB_BYTES;
  uint32_t b_site = 0u;
  if (ayana_patch_encode_b(retry_pc + 16ULL, site_pc, &b_site) != 0) {
    pt_unlock(pt);
    return -E_RANGE;
  }
  b->used_stubs++;
  pt_unlock(pt);

  /* [0] hint #34 (bti c)
   * [1] ldp x16, x17, [sp, #0]
   * [2] ldr x30, [sp, #16]
   * [3] add sp, sp, #160
   * [4] b <site_pc> */
  out_insns[0] = 0xd503245fu;
  out_insns[1] = 0xa94047f0u;
  out_insns[2] = 0xf9400bfeu;
  out_insns[3] = 0x910283ffu;
  out_insns[4] = b_site;
  for (uint32_t i = 5u; i < AYANA_PATCH_STUB_INSNS; i++) {
    out_insns[i] = 0xd503201fu; /* nop */
  }
  *out_retry_pc = retry_pc;
  return 0;
}

int ayana_patch_alloc_site(struct ayana_patch_table *pt, uint64_t site_pc,
                           uint64_t *out_stub_pc, uint32_t *out_branch_insn,
                           uint32_t out_stub_insns[AYANA_PATCH_STUB_INSNS]) {
  if (!pt || !out_stub_pc || !out_branch_insn || !out_stub_insns) return -E_INVAL;
  site_pc = ayana_strip_tag(site_pc);
  if ((site_pc & 3ULL) != 0ULL) return -E_INVAL;

  pt_lock(pt);
  int reuse_slot = -1;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_SITES; i++) {
    if (pt->sites[i].in_use && pt->sites[i].site_pc == site_pc) {
      uint32_t bi = pt->sites[i].block_idx;
      if (bi < AYANA_PATCH_MAX_BLOCKS && !pt->blocks[bi].retired) {
        uint64_t spc = pt->sites[i].stub_pc;
        int rc1 = ayana_patch_encode_b(site_pc, spc, out_branch_insn);
        int rc2 = ayana_patch_emit_stub(spc, site_pc, out_stub_insns);
        *out_stub_pc = spc;
        pt_unlock(pt);
        return (rc1 == 0 && rc2 == 0) ? (int)i : -E_RANGE;
      }
      if (reuse_slot < 0) reuse_slot = (int)i;
    }
  }

  int best_bi = -1;
  uint64_t best_dist = ~0ULL;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_BLOCKS; i++) {
    struct ayana_patch_block *b = &pt->blocks[i];
    if (!b->in_use || b->retired || b->used_stubs >= b->max_stubs) continue;
    uint64_t cand_stub = b->block_base + (uint64_t)b->used_stubs * AYANA_PATCH_STUB_BYTES;
    uint32_t tmp_b = 0u;
    if (ayana_patch_encode_b(site_pc, cand_stub, &tmp_b) != 0) continue;
    if (ayana_patch_encode_b(cand_stub + 60ULL, site_pc + 4ULL, &tmp_b) != 0) continue;
    uint64_t dist = (cand_stub >= site_pc) ? (cand_stub - site_pc) : (site_pc - cand_stub);
    if (dist < best_dist) { best_dist = dist; best_bi = (int)i; }
  }
  if (best_bi < 0) { pt_unlock(pt); return -E_RANGE; }

  int sslot = reuse_slot;
  int is_new = 0;
  if (sslot < 0) {
    for (uint32_t i = 0; i < AYANA_PATCH_MAX_SITES; i++) {
      if (!pt->sites[i].in_use) { sslot = (int)i; is_new = 1; break; }
    }
  }
  if (sslot < 0) { pt_unlock(pt); return -E_NOSPC; }

  struct ayana_patch_block *b = &pt->blocks[best_bi];
  uint64_t stub_pc = b->block_base + (uint64_t)b->used_stubs * AYANA_PATCH_STUB_BYTES;
  uint32_t br_insn = 0u;
  if (ayana_patch_encode_b(site_pc, stub_pc, &br_insn) != 0 ||
      ayana_patch_emit_stub(stub_pc, site_pc, out_stub_insns) != 0) {
    pt_unlock(pt);
    return -E_RANGE;
  }

  b->used_stubs++;
  struct ayana_patch_site *s = &pt->sites[sslot];
  s->in_use = 1u;
  s->block_idx = (uint32_t)best_bi;
  s->site_pc = site_pc;
  s->stub_pc = stub_pc;
  s->orig_insn = AYANA_AARCH64_SVC0_INSN;
  if (is_new) pt->site_count++;

  *out_stub_pc = stub_pc;
  *out_branch_insn = br_insn;
  pt_unlock(pt);
  return sslot;
}

int ayana_patch_has_site(const struct ayana_patch_table *pt, uint64_t site_pc) {
  if (!pt) return 0;
  site_pc = ayana_strip_tag(site_pc);
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_SITES; i++) {
    if (pt->sites[i].in_use && pt->sites[i].site_pc == site_pc) {
      uint32_t bi = pt->sites[i].block_idx;
      if (bi < AYANA_PATCH_MAX_BLOCKS && !pt->blocks[bi].retired) return 1;
    }
  }
  return 0;
}

void ayana_patch_mark_unpatchable(struct ayana_patch_table *pt, uint64_t site_pc) {
  if (!pt) return;
  site_pc = ayana_strip_tag(site_pc);
  if (site_pc == 0ULL) return;
  pt_lock(pt);
  uint32_t n = pt->unpatch_count;
  if (n > AYANA_PATCH_MAX_UNPATCH) n = AYANA_PATCH_MAX_UNPATCH;
  for (uint32_t i = 0; i < n; i++) {
    if (pt->unpatchable[i] == site_pc) {
      pt_unlock(pt);
      return;
    }
  }
  uint32_t idx = pt->unpatch_next % AYANA_PATCH_MAX_UNPATCH;
  __atomic_store_n(&pt->unpatchable[idx], site_pc, __ATOMIC_RELEASE);
  pt->unpatch_next = (idx + 1u) % AYANA_PATCH_MAX_UNPATCH;
  if (pt->unpatch_count < AYANA_PATCH_MAX_UNPATCH) {
    __atomic_store_n(&pt->unpatch_count, pt->unpatch_count + 1u, __ATOMIC_RELEASE);
  } else {
    __atomic_fetch_add(&pt->overflow_unpatch, 1u, __ATOMIC_RELAXED);
  }
  pt_unlock(pt);
}

int ayana_patch_is_unpatchable(const struct ayana_patch_table *pt, uint64_t site_pc) {
  if (!pt) return 0;
  site_pc = ayana_strip_tag(site_pc);
  uint32_t n = __atomic_load_n(&pt->unpatch_count, __ATOMIC_ACQUIRE);
  if (n > AYANA_PATCH_MAX_UNPATCH) n = AYANA_PATCH_MAX_UNPATCH;
  for (uint32_t i = 0; i < n; i++) {
    if (__atomic_load_n(&pt->unpatchable[i], __ATOMIC_RELAXED) == site_pc) return 1;
  }
  return 0;
}

void ayana_patch_record_page(struct ayana_patch_table *pt, uint64_t page_addr,
                             uint64_t vma_start, uint64_t vma_end,
                             uint64_t file_off, uint64_t ino,
                             uint32_t dev_maj, uint32_t dev_min,
                             uint64_t file_size, uint64_t ctime_sec,
                             uint32_t cache_valid) {
  if (!pt || page_addr == 0ULL) return;
  page_addr = ayana_strip_tag(page_addr);
  pt_lock(pt);
  int free_i = -1;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_PAGES; i++) {
    if (pt->pages[i].in_use && pt->pages[i].page_addr == page_addr) {
      pt_unlock(pt);
      return;
    }
    if (!pt->pages[i].in_use && free_i < 0) free_i = (int)i;
  }
  if (free_i >= 0) {
    struct ayana_patched_page *p = &pt->pages[free_i];
    p->page_addr = page_addr;
    p->vma_start = vma_start;
    p->vma_end = vma_end;
    p->file_off = file_off;
    p->ino = ino;
    p->dev_maj = dev_maj;
    p->dev_min = dev_min;
    p->file_size = file_size;
    p->ctime_sec = ctime_sec;
    p->cache_valid = cache_valid;
    __atomic_store_n(&p->in_use, 1u, __ATOMIC_RELEASE);
  } else {
    __atomic_fetch_add(&pt->overflow_pages, 1u, __ATOMIC_RELAXED);
  }
  pt_unlock(pt);
}

int ayana_patch_find_page(const struct ayana_patch_table *pt, uint64_t page_addr,
                          struct ayana_patched_page *out) {
  if (!pt || page_addr == 0ULL) return 0;
  page_addr = ayana_strip_tag(page_addr);
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_PAGES; i++) {
    if (__atomic_load_n(&pt->pages[i].in_use, __ATOMIC_ACQUIRE) &&
        pt->pages[i].page_addr == page_addr) {
      if (out) *out = pt->pages[i];
      return 1;
    }
  }
  return 0;
}

void ayana_patch_untrack_range(struct ayana_patch_table *pt, uint64_t addr, uint64_t len) {
  if (!pt || len == 0ULL) return;
  uint64_t lo = ayana_strip_tag(addr);
  uint64_t hi = lo + len;
  if (hi < lo) hi = ~0ULL;
  pt_lock(pt);
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_PAGES; i++) {
    if (pt->pages[i].in_use &&
        pt->pages[i].page_addr >= lo && pt->pages[i].page_addr < hi) {
      __atomic_store_n(&pt->pages[i].in_use, 0u, __ATOMIC_RELEASE);
    }
  }
  uint32_t n = pt->unpatch_count;
  if (n > AYANA_PATCH_MAX_UNPATCH) n = AYANA_PATCH_MAX_UNPATCH;
  for (uint32_t i = 0; i < n; i++) {
    uint64_t pc_v = pt->unpatchable[i];
    if (pc_v >= lo && pc_v < hi) {
      __atomic_store_n(&pt->unpatchable[i], 0ULL, __ATOMIC_RELEASE);
    }
  }
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_SITES; i++) {
    if (pt->sites[i].in_use &&
        pt->sites[i].site_pc >= lo && pt->sites[i].site_pc < hi) {
      pt->sites[i].in_use = 0u;
    }
  }
  pt_unlock(pt);
}

int ayana_patch_has_site_in_range(const struct ayana_patch_table *pt, uint64_t addr, uint64_t len) {
  if (!pt || len == 0ULL) return 0;
  uint64_t lo = ayana_strip_tag(addr);
  uint64_t hi = lo + len;
  if (hi < lo) hi = ~0ULL;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_SITES; i++) {
    if (!pt->sites[i].in_use) continue;
    uint32_t bi = pt->sites[i].block_idx;
    if (bi < AYANA_PATCH_MAX_BLOCKS && pt->blocks[bi].retired) continue;
    uint64_t spc = pt->sites[i].site_pc;
    if (spc >= lo && spc < hi) return 1;
  }
  return 0;
}

uint32_t ayana_patch_collect_sites_in_range(const struct ayana_patch_table *pt,
                                            uint64_t addr, uint64_t len,
                                            uint64_t *out_pcs, uint32_t max_pcs) {
  if (!pt || len == 0ULL || !out_pcs || max_pcs == 0u) return 0u;
  uint64_t lo = ayana_strip_tag(addr);
  uint64_t hi = lo + len;
  if (hi < lo) hi = ~0ULL;
  uint32_t n = 0u;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_SITES && n < max_pcs; i++) {
    if (!pt->sites[i].in_use) continue;
    uint32_t bi = pt->sites[i].block_idx;
    if (bi < AYANA_PATCH_MAX_BLOCKS && pt->blocks[bi].retired) continue;
    uint64_t spc = pt->sites[i].site_pc;
    if (spc >= lo && spc < hi) out_pcs[n++] = spc;
  }
  return n;
}

void ayana_patch_rollback_last_slot(struct ayana_patch_table *pt, uint64_t slot_pc) {
  if (!pt || slot_pc == 0ULL) return;
  slot_pc = ayana_strip_tag(slot_pc);
  pt_lock(pt);
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_BLOCKS; i++) {
    struct ayana_patch_block *b = &pt->blocks[i];
    if (!b->in_use || b->retired || b->used_stubs == 0u) continue;
    uint64_t last_pc = b->block_base + (uint64_t)(b->used_stubs - 1u) * AYANA_PATCH_STUB_BYTES;
    if (last_pc == slot_pc) {
      b->used_stubs--;
      break;
    }
  }
  pt_unlock(pt);
}

int ayana_patch_stub_to_site(const struct ayana_patch_table *pt, uint64_t pc,
                             uint64_t *out_site_pc, int *out_is_retired) {
  if (!pt) return 0;
  pc = ayana_strip_tag(pc);
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_SITES; i++) {
    if (!pt->sites[i].in_use) continue;
    uint64_t lo = pt->sites[i].stub_pc;
    if (pc >= lo && pc < lo + AYANA_PATCH_STUB_BYTES) {
      if (out_site_pc) *out_site_pc = pt->sites[i].site_pc;
      if (out_is_retired) {
        uint32_t bi = pt->sites[i].block_idx;
        *out_is_retired = (bi < AYANA_PATCH_MAX_BLOCKS && pt->blocks[bi].retired) ? 1 : 0;
      }
      return 1;
    }
  }
  return 0;
}

int ayana_patch_overlaps_block(const struct ayana_patch_table *pt, uint64_t addr, uint64_t len) {
  if (!pt || len == 0u) return 0;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_BLOCKS; i++) {
    if (!pt->blocks[i].in_use || pt->blocks[i].retired) continue;
    if (ayana_overlaps_window(addr, len, pt->blocks[i].block_base, pt->blocks[i].block_size)) {
      return 1;
    }
  }
  return 0;
}

int ayana_patch_retire_range(struct ayana_patch_table *pt, struct ayana_header_page *hdr,
                             uint64_t addr, uint64_t len) {
  if (!pt || len == 0u) return 0;
  pt_lock(pt);
  int retired_now = 0;
  for (uint32_t i = 0; i < AYANA_PATCH_MAX_BLOCKS; i++) {
    if (!pt->blocks[i].in_use || pt->blocks[i].retired) continue;
    if (ayana_overlaps_window(addr, len, pt->blocks[i].block_base, pt->blocks[i].block_size)) {
      pt->blocks[i].retired = 1u;
      pt->retired_count++;
      retired_now++;
    }
  }
  if (retired_now > 0 && hdr) {
    __atomic_fetch_add(&hdr->retired_blocks, (uint64_t)retired_now, __ATOMIC_RELEASE);
  }
  pt_unlock(pt);
  return retired_now;
}

void ayana_doorbell_arm(struct ayana_header_page *hdr, uint64_t work_bits,
                        uint64_t doorbell_tbl_addr) {
  if (!hdr || work_bits == 0ULL || doorbell_tbl_addr == 0ULL) return;
  __atomic_fetch_or(&hdr->doorbell_work, work_bits, __ATOMIC_RELEASE);
  __atomic_store_n(&hdr->dispatch_table, doorbell_tbl_addr, __ATOMIC_RELEASE);
}

uint64_t ayana_doorbell_consume(struct ayana_header_page *hdr) {
  if (!hdr) return 0ULL;
  uint64_t own = __atomic_load_n(&hdr->own_dispatch_table, __ATOMIC_ACQUIRE);
  if (own != 0ULL) {
    __atomic_store_n(&hdr->dispatch_table, own, __ATOMIC_RELEASE);
  }
  return __atomic_exchange_n(&hdr->doorbell_work, 0ULL, __ATOMIC_ACQ_REL);
}

uint64_t ayana_doorbell_handle(struct ayana_header_page *hdr,
                               ayana_doorbell_work_fn cb, void *ctx) {
  uint64_t work = ayana_doorbell_consume(hdr);
  if (work != 0ULL && cb) {
    cb(work, ctx);
  }
  return work;
}
