/*
 * Patched syscall sites, stub blocks, retirement, and doorbell (section 4.8).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 *
 * Stub ABI contract (64 bytes = 16 AArch64 instructions per patched site):
 *   - Preserves ALL registers (including NZCV) except x0 (syscall return).
 *   - Reads ONLY fixed offsets from AYANA_HEADER_ADDR_64:
 *       +0x08 dispatch_table (switches atomically for doorbell)
 *       +0x30 gate_entry     (direct fallback for nr >= 512)
 *   - Uses `blr x17` into BTI-marked runtime entries and `b <site+4>` back.
 */
#ifndef AYANA_PATCH_H
#define AYANA_PATCH_H

#include <stddef.h>
#include <stdint.h>
#include "ayana/abi.h"

#define AYANA_AARCH64_SVC0_INSN  0xd4000001u
#define AYANA_PATCH_STUB_INSNS   16u
#define AYANA_PATCH_STUB_BYTES   (AYANA_PATCH_STUB_INSNS * 4u) /* 64 B */
#define AYANA_PATCH_MAX_BLOCKS   128u
#define AYANA_PATCH_MAX_SITES    8192u
#define AYANA_PATCH_MAX_PAGES    1024u
#define AYANA_PATCH_MAX_UNPATCH  2048u
#define AYANA_PATCH_STUB_FRAME_SZ 160ULL /* 128 B red-zone margin + 32 B save */

/* AArch64 unconditional branch `b #imm26` reach: [-128 MB, +128 MB - 4]. */
#define AYANA_AARCH64_B_MIN_OFF  (-(128LL * 1024LL * 1024LL))
#define AYANA_AARCH64_B_MAX_OFF  ((128LL * 1024LL * 1024LL) - 4LL)

struct ayana_patch_block {
  uint32_t in_use;
  uint32_t retired;
  uint64_t block_base;     /* start of stub block mapping */
  uint64_t block_size;     /* size in bytes (page-aligned) */
  uint64_t map_base;       /* library span this block serves */
  uint64_t map_size;
  uint32_t used_stubs;     /* bump index into block */
  uint32_t max_stubs;      /* block_size / AYANA_PATCH_STUB_BYTES */
};

struct ayana_patch_site {
  uint32_t in_use;
  uint32_t block_idx;
  uint64_t site_pc;        /* virtual address of original `svc #0` */
  uint64_t stub_pc;        /* virtual address of 64-byte stub */
  uint32_t orig_insn;      /* original 32-bit instruction (0xd4000001) */
  uint32_t pad;
};

struct ayana_patched_page {
  uint32_t in_use;
  uint32_t dev_maj;
  uint32_t dev_min;
  uint32_t cache_valid;
  uint64_t page_addr;
  uint64_t vma_start;
  uint64_t vma_end;
  uint64_t file_off;
  uint64_t ino;
  uint64_t file_size;
  uint64_t ctime_sec;
};

struct ayana_patch_table {
  uint32_t lock;
  uint32_t block_count;
  uint32_t site_count;
  uint32_t retired_count;
  uint32_t patched_live;
  uint32_t prepatched_live;
  uint32_t unpatch_count;
  uint32_t unpatch_next;
  uint64_t stub_calls;
  uint32_t overflow_blocks;
  uint32_t overflow_sites;
  uint32_t overflow_pages;
  uint32_t overflow_unpatch;
  uint32_t overflow_paths;
  uint32_t overflow_logged;
  uint32_t sites_end; /* no entry in use from here on */
  uint32_t pages_end;
  struct ayana_patch_block  blocks[AYANA_PATCH_MAX_BLOCKS];
  struct ayana_patch_site   sites[AYANA_PATCH_MAX_SITES];
  struct ayana_patched_page pages[AYANA_PATCH_MAX_PAGES];
  uint64_t                  unpatchable[AYANA_PATCH_MAX_UNPATCH];
};

/* Instruction helpers. */
int ayana_patch_is_svc0(uint32_t insn);
/* True iff syscall `nr` is safe to execute via a patched 64-byte stub
 * (excludes process/thread creation, exec, exit, and signal-frame syscalls). */
int ayana_patch_can_patch_nr(long nr);
int ayana_patch_encode_b(uint64_t from_pc, uint64_t to_pc, uint32_t *out_insn);

/* Emit the 16-instruction (64-byte) AArch64 dispatch stub at `stub_pc`
 * returning to `site_pc + 4`. Returns 0 on success or -ERANGE/-EINVAL. */
int ayana_patch_emit_stub(uint64_t stub_pc, uint64_t site_pc, uint32_t out_insns[AYANA_PATCH_STUB_INSNS]);

/* Stub block & site registry. */
void ayana_patch_table_init(struct ayana_patch_table *pt);
void ayana_patch_table_post_fork(struct ayana_patch_table *pt);

int ayana_patch_add_block(struct ayana_patch_table *pt,
                          uint64_t block_base, uint64_t block_size,
                          uint64_t map_base, uint64_t map_size);

/* Reserve one 64-byte stub in the nearest non-retired block within +/-128 MB of
 * `site_pc`, encode the stub into `out_stub_insns` and the site branch into
 * `out_branch_insn`. Returns >= 0 site index, or negative errno (-ERANGE/-ENOSPC). */
/* Reserve one 64-byte slot in a stub block within +/-128 MB of `site_pc` and
 * emit a BTI-safe retry tail that restores guest x16/x17/x30 + sp (+160 B)
 * and branches directly to `site_pc` without clobbering any register. */
int ayana_patch_alloc_retry_tail(struct ayana_patch_table *pt, uint64_t site_pc,
                                 uint64_t *out_retry_pc,
                                 uint32_t out_insns[AYANA_PATCH_STUB_INSNS]);

int ayana_patch_alloc_site(struct ayana_patch_table *pt, uint64_t site_pc,
                           uint64_t *out_stub_pc, uint32_t *out_branch_insn,
                           uint32_t out_stub_insns[AYANA_PATCH_STUB_INSNS]);

/* Reverse-lookup any PC lying inside a stub (for signal frames, stack-fault
 * fallback, and retired-block exit redirection). Returns 1 and writes
 * *out_site_pc if found, 0 otherwise. */
/* Return 1 if `site_pc` already has an active (non-retired) patch entry. */
int ayana_patch_has_site(const struct ayana_patch_table *pt, uint64_t site_pc);
void ayana_patch_mark_unpatchable(struct ayana_patch_table *pt, uint64_t site_pc);
int ayana_patch_is_unpatchable(const struct ayana_patch_table *pt, uint64_t site_pc);
void ayana_patch_record_page(struct ayana_patch_table *pt, uint64_t page_addr,
                             uint64_t vma_start, uint64_t vma_end,
                             uint64_t file_off, uint64_t ino,
                             uint32_t dev_maj, uint32_t dev_min,
                             uint64_t file_size, uint64_t ctime_sec,
                             uint32_t cache_valid);
int ayana_patch_find_page(const struct ayana_patch_table *pt, uint64_t page_addr,
                          struct ayana_patched_page *out);
void ayana_patch_untrack_range(struct ayana_patch_table *pt, uint64_t addr, uint64_t len);
int  ayana_patch_has_site_in_range(const struct ayana_patch_table *pt, uint64_t addr, uint64_t len);
uint32_t ayana_patch_collect_sites_in_range(const struct ayana_patch_table *pt,
                                            uint64_t addr, uint64_t len,
                                            uint64_t *out_pcs, uint32_t max_pcs);
void ayana_patch_rollback_last_slot(struct ayana_patch_table *pt, uint64_t slot_pc);

int ayana_patch_stub_to_site(const struct ayana_patch_table *pt, uint64_t pc,
                             uint64_t *out_site_pc, int *out_is_retired);

/* True if [addr, addr+len) overlaps any active (non-retired) stub block. */
int ayana_patch_overlaps_block(const struct ayana_patch_table *pt, uint64_t addr, uint64_t len);

/* Mark every block overlapping [addr, addr+len) as retired, bump
 * hdr->retired_blocks, and return the count of newly retired blocks. */
int ayana_patch_retire_range(struct ayana_patch_table *pt, struct ayana_header_page *hdr,
                             uint64_t addr, uint64_t len);

/* Doorbell protocol (execution-model 4.8):
 * - arm() publishes work bits and points hdr->dispatch_table at the doorbell table.
 * - consume() atomically restores own_dispatch_table and claims work bits for
 *   exactly one thread (0 if another thread already claimed them). */
void     ayana_doorbell_arm(struct ayana_header_page *hdr, uint64_t work_bits, uint64_t doorbell_tbl_addr);
typedef void (*ayana_doorbell_work_fn)(uint64_t work_bits, void *ctx);

uint64_t ayana_doorbell_consume(struct ayana_header_page *hdr);
uint64_t ayana_doorbell_handle(struct ayana_header_page *hdr,
                               ayana_doorbell_work_fn cb, void *ctx);


typedef int (*ayana_patch_write_fn)(uint64_t page_addr, uint64_t page_size,
                                    uint64_t page_off, const void *bytes,
                                    uint32_t len, void *ctx);

int ayana_patch_restore_range(struct ayana_patch_table *pt,
                              uint64_t addr, uint64_t len, uint64_t page_size,
                              ayana_patch_write_fn write_cb, void *ctx);

uint64_t ayana_patch_unpatch_and_make_retry(struct ayana_patch_table *pt,
                                            uint64_t stub_ret_pc,
                                            uint64_t page_size,
                                            ayana_patch_write_fn write_cb,
                                            void *ctx);
uint64_t ayana_patch_unpatch_and_make_retry_ex(struct ayana_patch_table *pt,
                                               uint64_t stub_ret_pc,
                                               uint64_t page_size,
                                               int mark_permanent,
                                               ayana_patch_write_fn write_cb,
                                               void *ctx);

/* Synchronize code-patch state with header->debug_active (4.7, Step 11b).
 * On 0 -> 1 transition restores all patched sites to original `svc #0`
 * without marking them permanently unpatchable. Returns 1 if learning/patching
 * should proceed (not debugged), 0 if debug_active != 0. */
int ayana_patch_sync_debug(struct ayana_patch_table *pt,
                           uint64_t debug_active,
                           uint32_t *unpatched_flag,
                           uint64_t page_size,
                           ayana_patch_write_fn write_cb,
                           void *ctx);

int ayana_patch_fault_rollback(const struct ayana_patch_table *pt,
                               uint64_t fault_pc, uint64_t sp_in,
                               uint64_t *out_site_pc, uint64_t *out_sp);

struct ayana_vma_info {
  uint64_t start;
  uint64_t end;
  uint64_t file_off;
  uint64_t ino;
  uint64_t file_size;
  uint64_t ctime_sec;
  uint32_t dev_maj;
  uint32_t dev_min;
  int      is_exec;
  int      is_write;
  int      is_file_backed;
  uint32_t cache_valid;
};

int ayana_patch_parse_maps_line(const char *line, uint64_t addr,
                                struct ayana_vma_info *out,
                                char *out_path, size_t out_path_cap,
                                int *out_path_truncated);
int ayana_patch_is_deleted_path(const char *path);
int ayana_patch_apply_statx_buf(struct ayana_vma_info *vma,
                                const uint8_t statx_buf[256]);

#define AYANA_CACHE_FILE_MAGIC   0x41594343u /* "AYCC" */
#define AYANA_CACHE_FILE_VERSION 1u

struct ayana_cache_file_hdr {
  uint32_t magic;
  uint32_t version;
  uint64_t dev;
  uint64_t ino;
  uint64_t size;
  uint64_t ctime_sec;
  uint32_t site_count;
  uint32_t pad;
};

int ayana_patch_validate_cache_hdr(const struct ayana_cache_file_hdr *ch,
                                   uint64_t dev, uint64_t ino,
                                   uint64_t file_size, uint64_t ctime_sec);
int ayana_patch_site_off_to_pc(const struct ayana_vma_info *vma,
                               uint64_t site_off, uint64_t *out_site_pc);

void ayana_patch_spin_lock(uint32_t *lk);
void ayana_patch_spin_unlock(uint32_t *lk);
void ayana_patch_spin_post_fork(uint32_t *lk);

#endif /* AYANA_PATCH_H */
