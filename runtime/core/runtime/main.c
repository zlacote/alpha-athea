/*
 * Ayana freestanding aarch64 runtime binary entry (Milestone 1, Step 2b).
 *
 * Linked at fixed address 0x7f00000000 carrying the 1 GB runtime window as
 * zero-initialised BSS. Zero libc; zero external symbols.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <sys/ucontext.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/brk.h"
#include "ayana/dispatch.h"
#include "ayana/elf_load.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/patch.h"
#include "ayana/cold.h"
#include "ayana/cold_restore.h"
#include "ayana/ns_user.h"
#include "ayana/ns_uts_time.h"
#include "ayana/fd_policy.h"
#include "ayana/filter.h"
#include "ayana/keeper_ipc.h"
#include "ayana/prog_seccomp.h"
#include "ayana/shared_state.h"
#include "ayana/signals.h"
#include "ayana/token.h"
#include "ayana/stacks.h"
#include "ayana/uaccess.h"
#include "ayana/util.h"
#include "ayana/errno.h"
#include "syscall_nr_gen.h"

#if defined(__aarch64__) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(siginfo_t) == 128, "aarch64 siginfo_t size");
_Static_assert(sizeof(ucontext_t) == AYANA_AARCH64_UC_SIZE, "aarch64 ucontext_t size");
_Static_assert(offsetof(ucontext_t, uc_stack) == AYANA_AARCH64_UC_STACK_OFF, "uc_stack offset");
_Static_assert(offsetof(ucontext_t, uc_sigmask) == AYANA_AARCH64_UC_SIGMASK_OFF, "uc_sigmask offset");
_Static_assert(offsetof(ucontext_t, uc_mcontext.regs) == AYANA_AARCH64_UC_REGS_OFF, "uc regs offset");
_Static_assert(offsetof(ucontext_t, uc_mcontext.sp) == AYANA_AARCH64_UC_SP_OFF, "uc sp offset");
_Static_assert(offsetof(ucontext_t, uc_mcontext.pc) == AYANA_AARCH64_UC_PC_OFF, "uc pc offset");
_Static_assert(offsetof(ucontext_t, uc_mcontext.pstate) == AYANA_AARCH64_UC_PSTATE_OFF, "uc pstate offset");
#endif

void *memcpy(void *d, const void *s, size_t n) { return ayana_memcpy(d, s, n); }
void *memmove(void *d, const void *s, size_t n) { return ayana_memmove(d, s, n); }
void *memset(void *d, int c, size_t n) { return ayana_memset(d, c, n); }

extern char ayana_gate_start[];
extern char ayana_gate_end[];
extern char ayana_gate_svc[];
extern char ayana_wait_gate_svc[];
extern char __executable_start[], _end[]; /* from the linker */
extern long ayana_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5);
extern void ayana_sigsys_entry(int sig, siginfo_t *si, void *uctx);
extern void ayana_sigfault_entry(int sig, siginfo_t *si, void *uctx);
extern void ayana_sig_trampoline_entry(int sig, siginfo_t *si, void *uctx);
extern void ayana_sig_return_stub(void);
extern void ayana_stub_gate_entry(void);
extern void ayana_stub_desc_limit_entry(void);
extern void ayana_stub_desc_mgmt_entry(void);
extern void ayana_stub_sock_fast_entry(void);
extern void ayana_stub_engine_entry(void);
extern void ayana_stub_prog_seccomp_entry(void);
extern void ayana_stub_doorbell_entry(void);
extern void ayana_dcache_clean_pou(const void *start, uint64_t len);
extern void ayana_icache_inv_pou(const void *start, uint64_t len);
extern void __attribute__((noreturn)) ayana_jump_to_program(void *sp, void *entry);
extern void __attribute__((noreturn)) ayana_cold_switch_stack(uint64_t sp, void (*fn)(void *), void *arg);
extern void __attribute__((noreturn)) ayana_cold_enter(uint64_t frame_sp, uint64_t tls);
extern long ayana_clone_thread_gate(uint64_t flags, void *child_boot_sp, void *ptid,
                                    void *tls, void *ctid, struct ayana_thread_slot *child_slot);
extern void __attribute__((noreturn)) ayana_thread_exit(long code, struct ayana_stack_pool *pool,
                                                          struct ayana_thread_slot *slot);



#define MADV_DONTNEED_VAL 4L
#define MADV_PAGEOUT_VAL  21L
#define PROT_READ_V       1L
#define PROT_WRITE_V      2L
#define MAP_SHARED_V      0x01L
#define MAP_FIXED_V       0x10L
#define MFD_CLOEXEC_V     1L
#define MREMAP_FIXED_V         2L
#define MREMAP_MAYMOVE_V       1L
#define MAP_FIXED_NOREPLACE_V  0x100000L
#define MAP_ANONYMOUS_V        0x20L
#define MAP_PRIVATE_V          0x02L
#define PROT_EXEC_V            4L

#define CLONE_VM_BIT      0x00000100ULL
#define CLONE_VFORK_BIT   0x00004000ULL
#define CLONE_PARENT_BIT  0x00008000ULL
#define CLONE_THREAD_BIT  0x00010000ULL
#define CLONE_PARENT_SETTID_BIT 0x00100000ULL
#define CLONE_CHILD_SETTID_BIT  0x01000000ULL
#define CLONE_CHILD_CLEARTID_BIT 0x00200000ULL
/* VM, FS, FILES, SIGHAND, THREAD, SYSVSEM, SETTLS: what every thread library asks for */
#define CLONE_THREAD_FLAGS      0x000d0f00ULL
#define AYANA_FD_CEILING_CAP 65536ULL

#define AT_FDCWD_VAL       -100L
#define O_RDONLY_VAL       0L
#define O_DIRECTORY_VAL    040000L
#define O_NOFOLLOW_VAL        0100000L
#define O_CLOEXEC_VAL      02000000L
#define O_PATH_VAL         010000000L
#define AT_PAGESZ_TAG      6ULL
#define AT_NULL_TAG        0ULL
#define PR_SET_NNP         38L
#define SECCOMP_SET_FILTER 1L
#define RLIMIT_NOFILE_ID   7L

struct k_rlimit64 { uint64_t rlim_cur, rlim_max; };

/* 1 GB window mapped as part of the runtime ELF image at 0x7f00000000. */
static uint8_t g_window[AYANA_WINDOW_SIZE_64] __attribute__((aligned(16384)));

static struct ayana_alloc_pool g_alloc_pool;
/* Global (not static): start_aarch64.S reads it from the stackless slot scan. */
struct ayana_stack_pool ayana_g_stack_pool;
static struct ayana_syscall_mask g_platform_blocked;
static struct ayana_sock_filter g_filter_buf[4096];
/* Process-wide reserved keeper-fd bitmap shared across all threads (Unit 3). */
static struct ayana_rfd_pool g_rfd_pool;

/* Single-threaded one-time startup scratch (keeps ayana_rt_main frame <= 512 B). */
static struct ayana_elf_info g_init_elf_info;
static struct ayana_elf_info g_init_interp_info;
static struct ayana_min_setup_cfg g_init_scfg;
static struct ayana_filter_config g_init_fcfg;
static struct ayana_state_token g_init_tok;
static struct ayana_patch_table g_patch_table; /* starts empty; clearing it would cost its 350 KB */
static struct ayana_cold_src g_cold_src;
static struct ayana_syscall_mask g_trap_mask;
static uint32_t g_patch_page_lock = 0u;
static uint32_t g_cache_io_lock = 0u;
static uint32_t g_patch_enabled = 1u;
static uint32_t g_patch_stats = 0u;
static uint32_t g_sig_drop_logged = 0u;
static uint64_t g_rt_page_size = 4096ULL;
static char     g_maps_buf[8192];
static char     g_vma_path[4096];
static uint8_t  g_vma_statx[256];
static uint64_t g_prepatch_offs[4096];
static uint64_t g_prepatched_vmas[512];
static uint32_t g_prepatched_vma_cnt = 0u;
static uint32_t g_prepatched_vma_next = 0u;
static char     g_cache_path[4096];

/* Guarantee static BSS growth stays far inside the 8 MB pre-header window. */
_Static_assert(sizeof(g_patch_table) + sizeof(g_filter_buf) + sizeof(g_rfd_pool) +
               sizeof(g_maps_buf) + sizeof(g_vma_path) + sizeof(g_cache_path) +
               sizeof(g_prepatch_offs) < (2u * 1024u * 1024u),
               "static runtime BSS fits well below 8 MB header offset");
static char g_init_self_path[AYANA_TOKEN_PATH_MAX];
static char g_init_root_real[AYANA_TOKEN_PATH_MAX];
static char g_init_root_kreal[AYANA_TOKEN_PATH_MAX];
static char g_init_hostname[AYANA_UTS_NAME_LEN];
static char g_init_keeper_sock[AYANA_TOKEN_SOCK_MAX];
static uint32_t g_init_keeper_sock_len;
static __attribute__((noinline))
int rt_keeper_reserve_proc(struct ayana_thread_slot *slot, uint64_t *out_tok) {
  if (!out_tok) return -22;
  *out_tok = 0ULL;
  if (!slot || slot->keeper.fd < 0) return 0;
  struct ayana_keeper_syscalls knrs = {
      NR_SOCKET, NR_CONNECT, NR_SENDTO, NR_RECVFROM, NR_CLOSE,
  };
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RESERVE;
  req.pid_real = slot->thread.pid_real;
  req.tid_real = slot->thread.tid_real;
  req.pid_virt = slot->thread.pid_virt;
  long rc = ayana_keeper_conn_rpc(&slot->keeper, &req, &rep, ayana_gate, &knrs);
  if (rc < 0) return (int)rc;
  *out_tok = rep.val0;
  return 0;
}

/* Threads and vfork children do not pass through PROC_RESERVE, so pids.max is
 * checked here. Costs one memory read while no cgroup has such a limit. */
static __attribute__((noinline))
int rt_cgroup_admit_clone(struct ayana_thread_slot *slot, int is_thread) {
  if (slot->keeper.fd < 0 ||
      (ayana_min_cgroup_flags(&slot->thread) & AYANA_SHCG_F_PIDS_LIMIT) == 0u) {
    return 0;
  }
  struct ayana_keeper_syscalls knrs = {
      NR_SOCKET, NR_CONNECT, NR_SENDTO, NR_RECVFROM, NR_CLOSE,
  };
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_CG_CLONE;
  req.pid_real = slot->thread.pid_real;
  req.tid_real = slot->thread.tid_real;
  req.pid_virt = slot->thread.pid_virt;
  req.arg0 = is_thread ? 1ULL : 0ULL;
  long rc = ayana_keeper_conn_rpc(&slot->keeper, &req, &rep, ayana_gate, &knrs);
  /* Only a refusal counts: without a keeper there is no limit to enforce. */
  return (rc == -E_AGAIN) ? -E_AGAIN : 0;
}

/* Snapshots: say where the program's registers lie before in_runtime is set,
 * so that the keeper, which looks at in_runtime first, never sees an old frame. */
static inline struct ayana_cold_capture *rt_capture_enter(struct ayana_thread_slot *slot,
                                                          uint32_t from, uint64_t frame, long nr) {
  struct ayana_cold_capture *cap = ayana_cold_capture_of(slot);
  cap->from = from;
  cap->frame = frame;
  cap->nr = nr;
  cap->in_signal = 0u;
  __atomic_store_n(&cap->phase, AYANA_COLD_PH_ENTERED, __ATOMIC_RELEASE);
  return cap;
}

static inline void rt_capture_performing(struct ayana_cold_capture *cap) {
  __atomic_store_n(&cap->phase, AYANA_COLD_PH_PERFORMING, __ATOMIC_RELEASE);
}

static inline void rt_capture_done(struct ayana_cold_capture *cap, long ret) {
  cap->ret = ret;
  __atomic_store_n(&cap->phase, AYANA_COLD_PH_DONE, __ATOMIC_RELEASE);
}

static __attribute__((noinline))
void rt_keeper_release_proc(struct ayana_thread_slot *slot, uint64_t tok) {
  if (!slot || slot->keeper.fd < 0 || tok == 0ULL) return;
  struct ayana_keeper_syscalls knrs = {
      NR_SOCKET, NR_CONNECT, NR_SENDTO, NR_RECVFROM, NR_CLOSE,
  };
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RELEASE;
  req.pid_real = slot->thread.pid_real;
  req.tid_real = slot->thread.tid_real;
  req.pid_virt = slot->thread.pid_virt;
  req.arg0 = tok;
  (void)ayana_keeper_conn_rpc(&slot->keeper, &req, &rep, ayana_gate, &knrs);
}

/* --restore-root when that tree cannot come back: this one starts in its place
 * and takes the number the keeper has kept for it. */
static uint32_t g_kept_vpid;

static __attribute__((noinline))
int rt_connect_and_register_keeper(struct ayana_thread_slot *slot, uint32_t op,
                                   uint64_t reserve_tok) {
  if (!slot || g_init_keeper_sock_len == 0u) return 0;
  struct ayana_keeper_syscalls knrs = {
      NR_SOCKET, NR_CONNECT, NR_SENDTO, NR_RECVFROM, NR_CLOSE,
  };
  long crc = ayana_keeper_conn_connect_wait(&slot->keeper, g_init_keeper_sock, g_init_keeper_sock_len,
                                            ayana_gate, &knrs, NR_NANOSLEEP);
  if (crc < 0) return (int)crc;

  if (slot->keeper_rfd < 0) {
    slot->keeper_rfd = ayana_rfd_pool_alloc(&g_rfd_pool);
  }
  if (slot->keeper_rfd >= 0) {
    long dst = (long)slot->keeper_rfd;
    if (slot->keeper.fd != dst) {
      long dr = ayana_gate(NR_DUP3, slot->keeper.fd, dst, O_CLOEXEC_VAL, 0, 0, 0);
      if (dr < 0) {
        ayana_keeper_conn_close(&slot->keeper, ayana_gate, NR_CLOSE);
        ayana_rfd_pool_free(&g_rfd_pool, slot->keeper_rfd);
        slot->keeper_rfd = -1;
        return (int)dr;
      }
      ayana_gate(NR_CLOSE, slot->keeper.fd, 0, 0, 0, 0, 0);
      slot->keeper.fd = (int32_t)dst;
    }
  } else {
    ayana_keeper_conn_close(&slot->keeper, ayana_gate, NR_CLOSE);
    return -E_AGAIN;
  }

  slot->thread.keeper_conn = &slot->keeper;
  if (op != 0u) {
    struct ayana_keeper_req req;
    struct ayana_keeper_rep rep;
    struct ayana_keeper_ident ident;
    ayana_memset(&rep, 0, sizeof(rep));
    ayana_min_build_proc_req(&slot->thread, op, reserve_tok, &req, &ident);
    if (g_kept_vpid != 0u) {
      req.pid_virt = g_kept_vpid;
      req.flags = AYANA_KPROC_F_PLACE;
      g_kept_vpid = 0u;
    }
    struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
    long rrc = ayana_keeper_conn_rpc_io(&slot->keeper, &req, &ident, (uint32_t)sizeof(ident), &rep,
                                        NULL, 0u, NULL, NULL, ayana_gate, &mnrs);
    if (rrc < 0) {
      ayana_keeper_conn_close(&slot->keeper, ayana_gate, NR_CLOSE);
      slot->thread.keeper_conn = NULL;
      ayana_rfd_pool_free(&g_rfd_pool, slot->keeper_rfd);
      slot->keeper_rfd = -1;
      return (int)rrc;
    }
    if ((op == AYANA_KOP_PROC_FORK || op == AYANA_KOP_PROC_EXEC) &&
        rep.val0 != 0ULL && rep.val0 != (uint64_t)slot->thread.pid_virt) {
      ayana_min_update_pid_virt(&slot->thread, (uint32_t)rep.val0);
    }
  }
  return 0;
}

static struct ayana_mount_table g_init_mt;
static struct ayana_mount_scratch g_init_msc;

static const struct ayana_runtime_ops g_runtime_ops = {
    .gate = ayana_gate,
    .copy_from_user = ayana_uaccess_copy_from_user,
    .copy_to_user = ayana_uaccess_copy_to_user,
    .copy_str_from_user = ayana_uaccess_copy_str_from_user,
    .wait_gate = ayana_wait_gate,
};

static const struct ayana_elf_syscalls g_elf_nrs = {
    .nr_pread64 = NR_PREAD64,
    .nr_mmap = NR_MMAP,
    .nr_munmap = NR_MUNMAP,
};

static void rt_write_err(const char *s) {
  ayana_gate(NR_WRITE, 2, (long)(uintptr_t)s, (long)ayana_strlen(s), 0, 0, 0);
}

static void __attribute__((noreturn)) rt_die(const char *msg) {
  rt_write_err("ayana-rt: ");
  rt_write_err(msg);
  rt_write_err("\n");
  ayana_gate(NR_EXIT_GROUP, 127, 0, 0, 0, 0, 0);
  for (;;) {}
}

/* Terminate the process with default signal death (exact WTERMSIG). */
static void __attribute__((noreturn)) rt_die_signal(int sig) {
  struct ayana_ksigaction dfl;
  ayana_memset(&dfl, 0, sizeof(dfl));
  ayana_gate(NR_RT_SIGACTION, sig, (long)(uintptr_t)&dfl, 0, 8, 0, 0);
  uint64_t bit = ayana_sig_bit(sig);
  ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_UNBLOCK, (long)(uintptr_t)&bit, 0, 8, 0, 0);
  long pid = ayana_gate(NR_GETPID, 0, 0, 0, 0, 0, 0);
  long tid = ayana_gate(NR_GETTID, 0, 0, 0, 0, 0, 0);
  ayana_gate(NR_TGKILL, pid, tid, sig, 0, 0, 0);
  ayana_gate(NR_EXIT_GROUP, 128 + sig, 0, 0, 0, 0, 0);
  for (;;) {}
}

static long rt_mprotect_cb(void *addr, uint64_t len, int prot) {
  return ayana_gate(NR_MPROTECT, (long)(uintptr_t)addr, (long)len, (long)prot, 0, 0, 0);
}

static int is_syscall_restartable(long nr) {
  /* Timed waits & sigsuspend never auto-restart on SA_RESTART on Linux. */
  if (nr == 22 || nr == 72 || nr == 73 || nr == 101 || nr == 115 ||
      nr == 133 || nr == 137 || nr == 441) {
    return 0;
  }
  return 1;
}

/* -------------------------------------------------------------------------
 * Step 8b: Live learned patching of trapped aarch64 `svc #0` sites (4.8).
 * ------------------------------------------------------------------------- */
static inline void rt_patch_lock(void) {
  ayana_patch_spin_lock(&g_patch_page_lock);
}

static inline void rt_patch_unlock(void) {
  ayana_patch_spin_unlock(&g_patch_page_lock);
}

static inline void rt_cache_io_lock(void) {
  ayana_patch_spin_lock(&g_cache_io_lock);
}

static inline void rt_cache_io_unlock(void) {
  ayana_patch_spin_unlock(&g_cache_io_lock);
}

static __attribute__((noinline))
int rt_lookup_vma_locked(uint64_t addr, struct ayana_vma_info *out) {
  if (!out) return 0;
  long fd = ayana_gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)"/proc/self/maps",
                       O_RDONLY_VAL | O_CLOEXEC_VAL, 0, 0, 0);
  if (fd < 0) return 0;

  size_t fill = 0u;
  int found = 0;
  g_vma_path[0] = '\0';
  for (;;) {
    long rn = ayana_gate(NR_READ, fd, (long)(uintptr_t)(g_maps_buf + fill),
                         (long)(sizeof(g_maps_buf) - 1u - fill), 0, 0, 0);
    if (rn < 0) break;
    fill += (size_t)rn;
    g_maps_buf[fill] = '\0';

    size_t pos = 0u;
    while (pos < fill) {
      size_t nl = pos;
      while (nl < fill && g_maps_buf[nl] != '\n') nl++;
      if (nl == fill && rn > 0) break;
      g_maps_buf[nl] = '\0';
      int trunc = 0;
      if (ayana_patch_parse_maps_line(g_maps_buf + pos, addr, out,
                                      g_vma_path, sizeof(g_vma_path), &trunc)) {
        if (trunc) {
          __atomic_fetch_add(&g_patch_table.overflow_paths, 1u, __ATOMIC_RELAXED);
          if ((__atomic_fetch_or(&g_patch_table.overflow_logged, 1u, __ATOMIC_ACQ_REL) & 1u) == 0u) {
            rt_write_err("ayana-rt: VMA path exceeds 4096 bytes\n");
          }
        }
        found = 1;
        break;
      }
      pos = nl + 1u;
    }
    if (found || rn == 0) break;
    if (pos < fill) {
      size_t rem = fill - pos;
      ayana_memmove(g_maps_buf, g_maps_buf + pos, rem);
      fill = rem;
    } else {
      fill = 0u;
    }
  }
  ayana_gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);

  if (found && out->is_file_backed && g_vma_path[0] == '/' &&
      !ayana_patch_is_deleted_path(g_vma_path)) {
    ayana_memset(g_vma_statx, 0, sizeof(g_vma_statx));
    if (ayana_gate(NR_STATX, AT_FDCWD_VAL, (long)(uintptr_t)g_vma_path,
                   0L, 0x7ffL, (long)(uintptr_t)g_vma_statx, 0) == 0) {
      (void)ayana_patch_apply_statx_buf(out, g_vma_statx);
    }
  }
  return found;
}

static __attribute__((noinline))
uint64_t rt_alloc_stub_block_near(uint64_t vma_lo, uint64_t vma_hi,
                                  uint64_t win_base, uint64_t win_size) {
  const uint64_t blk_sz = 65536ULL;
  uint64_t base_hi = ayana_align_up(vma_hi, blk_sz);
  uint64_t base_lo = ayana_align_down(vma_lo, blk_sz);

  for (uint64_t step = 0ULL; step < 1024ULL; step++) {
    uint64_t off = step * blk_sz;
    uint64_t cands[2];
    cands[0] = base_hi + off;
    cands[1] = (base_lo > off + blk_sz) ? (base_lo - off - blk_sz) : 0ULL;
    for (int ci = 0; ci < 2; ci++) {
      uint64_t cand = cands[ci];
      if (cand < 0x100000ULL) continue;
      if (ayana_overlaps_window(cand, blk_sz, win_base, win_size)) continue;
      long m = ayana_gate(NR_MMAP, (long)cand, (long)blk_sz,
                          PROT_READ_V | PROT_EXEC_V,
                          MAP_PRIVATE_V | MAP_ANONYMOUS_V | MAP_FIXED_NOREPLACE_V,
                          -1L, 0L);
      if ((uint64_t)m == cand) return cand;
      if (m >= 0 || m < -4095L) {
        ayana_gate(NR_MUNMAP, m, (long)blk_sz, 0, 0, 0, 0);
      }
    }
  }
  return 0ULL;
}

/* Code is changed in copies of its pages, which then take the places of the pages. Collecting
 * the changes of many sites first costs one copy per page instead of two per site.
 * Everything here runs under rt_patch_lock. */
#define RT_EDIT_PAGES 128u
static struct {
  uint64_t tmp; /* RT_EDIT_PAGES pages, or 0 */
  uint64_t ps;
  uint32_t n;
  uint64_t dst[RT_EDIT_PAGES];
  uint8_t  is_stub[RT_EDIT_PAGES];
} g_edit;

/* Gives back copies `from`..`to`: only those that have not been moved away, for what is there
 * now may be another thread's. */
static void rt_edit_drop(uint32_t from, uint32_t to) {
  if (from < to) ayana_gate(NR_MUNMAP, (long)(g_edit.tmp + from * g_edit.ps), (long)((to - from) * g_edit.ps), 0, 0, 0, 0);
}

static void rt_edit_forget(void) {
  if (g_edit.tmp != 0ULL) rt_edit_drop(0u, RT_EDIT_PAGES);
  g_edit.tmp = 0ULL;
}

/* Change `len` bytes at `addr`, within one page, when the edits are committed. */
static __attribute__((noinline))
int rt_edit(uint64_t addr, const void *bytes, uint32_t len, int is_stub, uint64_t ps) {
  uint64_t page = addr & ~(ps - 1ULL), off = addr - page;
  if (off + len > ps) return -22;
  if (g_edit.tmp == 0ULL) {
    long m = ayana_gate(NR_MMAP, 0L, (long)(RT_EDIT_PAGES * ps), PROT_READ_V | PROT_WRITE_V,
                        MAP_PRIVATE_V | MAP_ANONYMOUS_V, -1L, 0L);
    if (m < 0 && m >= -4095L) return (int)m;
    g_edit.tmp = (uint64_t)m;
    g_edit.ps = ps;
    g_edit.n = 0u;
  }
  uint32_t i = g_edit.n;
  while (i > 0u && g_edit.dst[i - 1u] != page) i--;
  if (i == 0u) {
    if (g_edit.n == RT_EDIT_PAGES) return -28;
    i = g_edit.n + 1u;
    if (ayana_uaccess_copy_from_user((void *)(uintptr_t)(g_edit.tmp + (uint64_t)(i - 1u) * ps),
                                     (const void *)(uintptr_t)page, ps) != 0) return -14;
    g_edit.dst[i - 1u] = page;
    g_edit.is_stub[i - 1u] = is_stub ? 1u : 0u;
    g_edit.n = i;
  }
  ayana_memcpy((void *)(uintptr_t)(g_edit.tmp + (uint64_t)(i - 1u) * ps + off), bytes, len);
  return 0;
}

/* Put the copies in place, stubs before the code that jumps to them. The list of pages stays
 * for the caller to read. */
static __attribute__((noinline))
int rt_edit_commit(void) {
  if (g_edit.tmp == 0ULL) return 0;
  const uint64_t ps = g_edit.ps;
  const uint32_t n = g_edit.n;
  int rc = 0;
  rt_edit_drop(n, RT_EDIT_PAGES);
  if (n != 0u) {
    ayana_dcache_clean_pou((const void *)(uintptr_t)g_edit.tmp, n * ps);
    if (ayana_gate(NR_MPROTECT, (long)g_edit.tmp, (long)(n * ps), PROT_READ_V | PROT_EXEC_V, 0, 0, 0) != 0) rc = -13;
  }
  for (int stubs = 1; stubs >= 0; stubs--) {
    for (uint32_t i = 0u, k; i < n; i = k) {
      k = i + 1u;
      if (g_edit.is_stub[i] != (uint8_t)stubs) continue;
      while (k < n && g_edit.is_stub[k] == (uint8_t)stubs && g_edit.dst[k] == g_edit.dst[k - 1u] + ps) k++;
      const uint64_t to = g_edit.dst[i], len = (uint64_t)(k - i) * ps;
      if (rc != 0) rt_edit_drop(i, k);
      else if ((uint64_t)ayana_gate(NR_MREMAP, (long)(g_edit.tmp + (uint64_t)i * ps), (long)len, (long)len,
                               MREMAP_MAYMOVE_V | MREMAP_FIXED_V, (long)to, 0L) != to) {
        rc = -12;
        rt_edit_drop(i, k);
      } else ayana_icache_inv_pou((const void *)(uintptr_t)to, len);
    }
  }
  g_edit.tmp = 0ULL;
  return rc;
}

static __attribute__((noinline))
int rt_atomic_patch_page(uint64_t page_addr, uint64_t page_size,
                         uint64_t page_off, const void *patch_bytes, uint32_t patch_len) {
  int rc = rt_edit(page_addr + page_off, patch_bytes, patch_len, 0, page_size);
  if (rc != 0) { rt_edit_forget(); return rc; }
  return rt_edit_commit();
}

static int rt_patch_write_cb(uint64_t page_addr, uint64_t page_size,
                             uint64_t page_off, const void *bytes,
                             uint32_t len, void *ctx) {
  (void)ctx;
  return rt_atomic_patch_page(page_addr, page_size, page_off, bytes, len);
}

static __attribute__((noinline))
int rt_patch_restore_range(uint64_t addr, uint64_t len) {
  if (len == 0ULL) return 0;
  uint64_t lo = ayana_strip_tag(addr);
  uint64_t hi = lo + len;
  if (hi < lo) hi = ~0ULL;
  uint64_t ps = g_rt_page_size ? g_rt_page_size : 4096ULL;

  rt_patch_lock();
  int rc = ayana_patch_restore_range(&g_patch_table, addr, len, ps, rt_patch_write_cb, NULL);
  if (rc == 0) {
    uint32_t vn = g_prepatched_vma_cnt;
    if (vn > 512u) vn = 512u;
    for (uint32_t i = 0u; i < vn; i++) {
      if (g_prepatched_vmas[i] >= lo && g_prepatched_vmas[i] < hi) {
        g_prepatched_vmas[i] = 0ULL;
      }
    }
  }
  rt_patch_unlock();
  return rc;
}

static char *append_hex_u64(char *dst, char *end, uint64_t v) {
  static const char hx[] = "0123456789abcdef";
  char tmp[16];
  int n = 0;
  do {
    tmp[n++] = hx[v & 0xfu];
    v >>= 4;
  } while (v != 0ULL);
  while (n > 0 && dst < end) *dst++ = tmp[--n];
  return dst;
}

static __attribute__((noinline))
void rt_prepatch_commit(const struct ayana_vma_info *vma, uint32_t edits) {
  if (rt_edit_commit() != 0) return;
  for (uint32_t i = 0u; i < g_edit.n; i++) {
    if (g_edit.is_stub[i]) continue;
    ayana_patch_record_page(&g_patch_table, g_edit.dst[i], vma->start, vma->end,
                            vma->file_off, vma->ino, vma->dev_maj, vma->dev_min,
                            vma->file_size, vma->ctime_sec, vma->cache_valid);
  }
  __atomic_fetch_add(&g_patch_table.patched_live, edits, __ATOMIC_RELEASE);
  __atomic_fetch_add(&g_patch_table.prepatched_live, edits, __ATOMIC_RELEASE);
}

static __attribute__((noinline))
void rt_prepatch_vma_from_cache(struct ayana_thread *t, const struct ayana_vma_info *vma, uint64_t ps) {
  if (!t || !vma || !vma->cache_valid || g_init_root_real[0] == '\0') return;
  uint64_t dev = ((uint64_t)vma->dev_maj << 8) | (uint64_t)vma->dev_min;
  uint64_t vlen = vma->end - vma->start;

  rt_patch_lock();
  uint32_t vn = (g_prepatched_vma_cnt > 512u) ? 512u : g_prepatched_vma_cnt;
  for (uint32_t i = 0u; i < vn; i++) {
    if (g_prepatched_vmas[i] == vma->start) {
      rt_patch_unlock();
      return;
    }
  }
  uint32_t vidx = g_prepatched_vma_next % 512u;
  g_prepatched_vmas[vidx] = vma->start;
  g_prepatched_vma_next = (vidx + 1u) % 512u;
  if (g_prepatched_vma_cnt < 512u) g_prepatched_vma_cnt++;
  rt_patch_unlock();

  rt_cache_io_lock();
  size_t rlen = ayana_strlen(g_init_root_real);
  if (rlen + 128u >= sizeof(g_cache_path)) {
    __atomic_fetch_add(&g_patch_table.overflow_paths, 1u, __ATOMIC_RELAXED);
    if ((__atomic_fetch_or(&g_patch_table.overflow_logged, 1u, __ATOMIC_ACQ_REL) & 1u) == 0u) {
      rt_write_err("ayana-rt: patch cache path exceeds 4096 bytes\n");
    }
    rt_cache_io_unlock();
    return;
  }
  ayana_memcpy(g_cache_path, g_init_root_real, rlen);
  char *p = g_cache_path + rlen;
  char *end = g_cache_path + sizeof(g_cache_path) - 1u;
  const char *mid = "/.ayana/cache/";
  while (*mid && p < end) *p++ = *mid++;
  p = append_hex_u64(p, end, dev);
  if (p < end) *p++ = '_';
  p = append_hex_u64(p, end, vma->ino);
  if (p < end) *p++ = '_';
  p = append_hex_u64(p, end, vma->file_size);
  if (p < end) *p++ = '_';
  p = append_hex_u64(p, end, vma->ctime_sec);
  const char *suf = ".sites";
  while (*suf && p < end) *p++ = *suf++;
  *p = '\0';

  long fd = ayana_gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)g_cache_path,
                       O_RDONLY_VAL | O_CLOEXEC_VAL | O_NOFOLLOW_VAL, 0, 0, 0);
  if (fd < 0) {
    rt_cache_io_unlock();
    return;
  }

  struct ayana_cache_file_hdr ch;
  long hr = ayana_gate(NR_READ, fd, (long)(uintptr_t)&ch, (long)sizeof(ch), 0, 0, 0);
  if (hr != (long)sizeof(ch) ||
      !ayana_patch_validate_cache_hdr(&ch, dev, vma->ino, vma->file_size, vma->ctime_sec)) {
    ayana_gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
    rt_cache_io_unlock();
    return;
  }
  uint32_t cnt = (ch.site_count > 4096u) ? 4096u : ch.site_count;
  long sr = ayana_gate(NR_READ, fd, (long)(uintptr_t)g_prepatch_offs,
                       (long)(cnt * sizeof(uint64_t)), 0, 0, 0);
  ayana_gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
  if (sr <= 0) {
    rt_cache_io_unlock();
    return;
  }

  uint32_t got = (uint32_t)((size_t)sr / sizeof(uint64_t));
  /* In order of address, so that neighbouring pages are changed together. */
  for (uint32_t gap = got / 2u; gap > 0u; gap /= 2u) {
    for (uint32_t i = gap; i < got; i++) {
      uint64_t v = g_prepatch_offs[i];
      uint32_t k = i;
      for (; k >= gap && g_prepatch_offs[k - gap] > v; k -= gap) g_prepatch_offs[k] = g_prepatch_offs[k - gap];
      g_prepatch_offs[k] = v;
    }
  }
  rt_patch_lock();
  uint32_t edits = 0u;
  for (uint32_t i = 0u; i < got; i++) {
    uint64_t spc = 0ULL;
    if (!ayana_patch_site_off_to_pc(vma, g_prepatch_offs[i], &spc)) continue;
    if (ayana_patch_has_site(&g_patch_table, spc) ||
        ayana_patch_is_unpatchable(&g_patch_table, spc)) continue;
    uint32_t w = 0u;
    if (ayana_uaccess_copy_from_user(&w, (const void *)(uintptr_t)spc, 4ULL) != 0 ||
        !ayana_patch_is_svc0(w)) continue;

    uint64_t stub_pc = 0ULL;
    uint32_t br_insn = 0u;
    uint32_t stub_insns[AYANA_PATCH_STUB_INSNS];
    int sidx = ayana_patch_alloc_site(&g_patch_table, spc, &stub_pc, &br_insn, stub_insns);
    if (sidx == -34) {
      uint64_t blk = rt_alloc_stub_block_near(vma->start, vma->end, t->window_base, t->window_size);
      if (blk != 0ULL &&
          ayana_patch_add_block(&g_patch_table, blk, 65536ULL, vma->start, vlen) >= 0) {
        sidx = ayana_patch_alloc_site(&g_patch_table, spc, &stub_pc, &br_insn, stub_insns);
      }
    }
    if (sidx < 0) continue;
    if (rt_edit(stub_pc, stub_insns, AYANA_PATCH_STUB_BYTES, 1, ps) != 0 ||
        rt_edit(spc, &br_insn, 4u, 0, ps) != 0) break;
    edits++;
    if (g_edit.n + 2u > RT_EDIT_PAGES) {
      rt_prepatch_commit(vma, edits);
      edits = 0u;
    }
  }
  if (edits != 0u) rt_prepatch_commit(vma, edits);
  else rt_edit_forget();
  rt_patch_unlock();
  rt_cache_io_unlock();
}

static __attribute__((noinline))
uint64_t rt_stub_unpatch_and_make_retry(struct ayana_thread *t, uint64_t stub_ret_pc,
                                        int mark_permanent) {
  uint64_t ps = t->page_size ? (uint64_t)t->page_size : 4096ULL;
  rt_patch_lock();
  uint64_t retry_pc = ayana_patch_unpatch_and_make_retry_ex(&g_patch_table, stub_ret_pc,
                                                            ps, mark_permanent,
                                                            rt_patch_write_cb, NULL);
  rt_patch_unlock();
  return retry_pc;
}

static __attribute__((noinline))
void rt_report_learned_site(struct ayana_thread_slot *slot, uint64_t dev,
                            uint64_t ino, uint64_t file_size, uint64_t ctime_sec,
                            uint64_t file_off) {
  if (!slot || slot->keeper.fd < 0) return;
  /* The program's call is over. The keeper may be busy with a snapshot, which
   * waits for this thread: it can be saved from here on. */
  struct ayana_cold_capture *cap = ayana_cold_capture_of(slot);
  if (cap->ret != -(long)AYANA_E_RESTART) rt_capture_done(cap, (long)cap->ret);
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PATCH_LEARN;
  req.pid_real = slot->thread.pid_real;
  req.pid_virt = slot->thread.pid_virt;
  req.arg0 = dev;
  req.arg1 = ino;
  req.arg2 = file_size;
  req.arg3 = file_off;
  struct ayana_keeper_msg_syscalls mnrs = { 211 /* sendmsg */, 212 /* recvmsg */ };
  (void)ayana_keeper_conn_rpc_io(&slot->keeper, &req, &ctime_sec, sizeof(ctime_sec), &rep,
                                 NULL, 0u, NULL, NULL, ayana_gate, &mnrs);
}

static __attribute__((noinline))
void rt_try_learn_and_patch_site(struct ayana_thread_slot *slot, long nr, uint64_t site_pc) {
  if (!g_patch_enabled || !slot) return;
  struct ayana_thread *t = &slot->thread;
  if (!ayana_patch_can_patch_nr(nr)) return;
  site_pc = ayana_strip_tag(site_pc);
  if ((site_pc & 3ULL) != 0ULL || site_pc < 0x10000ULL) return;
  if (ayana_overlaps_window(site_pc, 4ULL, t->window_base, t->window_size)) return;
  if (ayana_patch_is_unpatchable(&g_patch_table, site_pc)) return;
  if (ayana_patch_has_site(&g_patch_table, site_pc)) return;

  uint32_t orig_insn = 0u;
  if (ayana_uaccess_copy_from_user(&orig_insn, (const void *)(uintptr_t)site_pc, 4ULL) != 0) {
    return;
  }
  if (!ayana_patch_is_svc0(orig_insn)) return;

  uint64_t ps = t->page_size ? (uint64_t)t->page_size : 4096ULL;
  uint64_t code_page = site_pc & ~(ps - 1ULL);

  rt_patch_lock();
  if (ayana_patch_is_unpatchable(&g_patch_table, site_pc) ||
      ayana_patch_has_site(&g_patch_table, site_pc)) {
    rt_patch_unlock();
    return;
  }

  /* Reuse original file-backed VMA metadata if another site on this same page
   * was already swapped to an anonymous RX copy via mremap(MREMAP_FIXED). */
  struct ayana_vma_info vma;
  struct ayana_patched_page pp;
  int from_cache = 0;
  if (ayana_patch_find_page(&g_patch_table, code_page, &pp)) {
    vma.start = pp.vma_start;
    vma.end = pp.vma_end;
    vma.file_off = pp.file_off;
    vma.ino = pp.ino;
    vma.file_size = pp.file_size;
    vma.ctime_sec = pp.ctime_sec;
    vma.dev_maj = pp.dev_maj;
    vma.dev_min = pp.dev_min;
    vma.is_exec = 1;
    vma.is_write = 0;
    vma.is_file_backed = 1;
    vma.cache_valid = pp.cache_valid;
    from_cache = 1;
  } else if (!rt_lookup_vma_locked(site_pc, &vma) ||
             !vma.is_exec || vma.is_write || !vma.is_file_backed) {
    ayana_patch_mark_unpatchable(&g_patch_table, site_pc);
    rt_patch_unlock();
    return;
  }

  /* The sites known from earlier runs all at once; mostly this one is among them. */
  if (!from_cache && vma.cache_valid) {
    rt_patch_unlock();
    rt_prepatch_vma_from_cache(t, &vma, ps);
    rt_patch_lock();
    if (ayana_patch_has_site(&g_patch_table, site_pc)) {
      rt_patch_unlock();
      return;
    }
  }

  uint64_t stub_pc = 0ULL;
  uint32_t br_insn = 0u;
  uint32_t stub_insns[AYANA_PATCH_STUB_INSNS];
  int sidx = ayana_patch_alloc_site(&g_patch_table, site_pc, &stub_pc, &br_insn, stub_insns);
  if (sidx == -34 /* -ERANGE: need nearby stub block */) {
    uint64_t blk = rt_alloc_stub_block_near(vma.start, vma.end, t->window_base, t->window_size);
    if (blk != 0ULL &&
        ayana_patch_add_block(&g_patch_table, blk, 65536ULL, vma.start, vma.end - vma.start) >= 0) {
      sidx = ayana_patch_alloc_site(&g_patch_table, site_pc, &stub_pc, &br_insn, stub_insns);
    }
  }
  if (sidx < 0) {
    if (sidx == -28 /* -ENOSPC */ &&
        (__atomic_fetch_or(&g_patch_table.overflow_logged, 2u, __ATOMIC_ACQ_REL) & 2u) == 0u) {
      rt_write_err("ayana-rt: patch table capacity reached (sites/blocks full)\n");
    }
    ayana_patch_mark_unpatchable(&g_patch_table, site_pc);
    rt_patch_unlock();
    return;
  }

  /* The stub, and then `b <stub_pc>` for `svc #0`. */
  int patched_ok = 0;
  if (rt_edit(stub_pc, stub_insns, AYANA_PATCH_STUB_BYTES, 1, ps) == 0 &&
      rt_edit(site_pc, &br_insn, 4u, 0, ps) == 0 && rt_edit_commit() == 0) {
    if (!from_cache) {
      ayana_patch_record_page(&g_patch_table, code_page, vma.start, vma.end,
                              vma.file_off, vma.ino, vma.dev_maj, vma.dev_min,
                              vma.file_size, vma.ctime_sec, vma.cache_valid);
    }
    __atomic_fetch_add(&g_patch_table.patched_live, 1u, __ATOMIC_RELEASE);
    patched_ok = 1;
  } else {
    rt_edit_forget();
    ayana_patch_mark_unpatchable(&g_patch_table, site_pc);
  }
  rt_patch_unlock();

  if (patched_ok && vma.cache_valid && slot->keeper.fd >= 0) {
    rt_report_learned_site(slot, ((uint64_t)vma.dev_maj << 8) | (uint64_t)vma.dev_min,
                           vma.ino, vma.file_size, vma.ctime_sec,
                           vma.file_off + (site_pc - vma.start));
  }
}

static __attribute__((noinline))
void rt_log_patch_stats_if_enabled(void) {
  if (!g_patch_stats) return;
  char buf[224];
  size_t pos = 0u;
  const char *p0 = "ayana-patch: live=";
  while (*p0) buf[pos++] = *p0++;
  uint64_t vals[9];
  vals[0] = __atomic_load_n(&g_patch_table.patched_live, __ATOMIC_ACQUIRE);
  vals[1] = __atomic_load_n(&g_patch_table.prepatched_live, __ATOMIC_ACQUIRE);
  vals[2] = __atomic_load_n(&g_patch_table.stub_calls, __ATOMIC_ACQUIRE);
  vals[3] = __atomic_load_n(&g_patch_table.unpatch_count, __ATOMIC_ACQUIRE);
  vals[4] = __atomic_load_n(&g_patch_table.overflow_blocks, __ATOMIC_RELAXED);
  vals[5] = __atomic_load_n(&g_patch_table.overflow_sites, __ATOMIC_RELAXED);
  vals[6] = __atomic_load_n(&g_patch_table.overflow_pages, __ATOMIC_RELAXED);
  vals[7] = __atomic_load_n(&g_patch_table.overflow_unpatch, __ATOMIC_RELAXED);
  vals[8] = __atomic_load_n(&g_patch_table.overflow_paths, __ATOMIC_RELAXED);
  const char *seps[9] = {
      " prepatched=", " stub_calls=", " unpatchable=",
      " ovf_blk=", " ovf_site=", " ovf_pg=", " ovf_unp=", " ovf_path=", "\n"
  };
  for (int vi = 0; vi < 9; vi++) {
    uint64_t v = vals[vi];
    char dig[24];
    int dn = 0;
    do { dig[dn++] = (char)('0' + (v % 10ULL)); v /= 10ULL; } while (v > 0ULL);
    while (dn > 0) buf[pos++] = dig[--dn];
    const char *sp = seps[vi];
    while (*sp) buf[pos++] = *sp++;
  }
  ayana_gate(NR_WRITE, 2L, (long)(uintptr_t)buf, (long)pos, 0, 0, 0);
}

extern const char ayana_stub_exit_check[], ayana_stub_exit_check_end[], ayana_stub_exit_fault[];
static void rt_stub_exit(struct ayana_thread_slot *slot, ucontext_t *uc);

/* SIGSEGV / SIGBUS handler on the 128 KB signal/runtime stack. */
__attribute__((used))
void ayana_sigfault_c(int sig, siginfo_t *si, void *uctx_v, struct ayana_thread_slot *slot) {
  ucontext_t *uc = (ucontext_t *)uctx_v;
  uint64_t pc = (uint64_t)uc->uc_mcontext.pc;
  if (ayana_uaccess_recover(&pc)) {
    uc->uc_mcontext.pc = pc;
    return;
  }
  if (pc == (uint64_t)(uintptr_t)ayana_stub_exit_fault) {
    rt_stub_exit(slot, uc);
    return;
  }

  /* Broken guest sp faulting inside a 64-byte patched stub BEFORE blr (4.8):
   * only offsets 0x00, 0x04, 0x08 (`sub sp,#160`, `stp x16,x17`, `str x30`)
   * precede register modification and syscall execution. Restore `svc #0` and
   * resume at `site_pc`; never roll back post-blr faults (offsets >= 0x0c). */
  uint64_t fault_site = 0ULL;
  uint64_t next_sp = (uint64_t)uc->uc_mcontext.sp;
  if (sig == AYANA_SIGSEGV &&
      ayana_patch_fault_rollback(&g_patch_table, pc, next_sp, &fault_site, &next_sp)) {
    uint64_t ps = slot->thread.page_size ? (uint64_t)slot->thread.page_size : 4096ULL;
    uint32_t svc_word = AYANA_AARCH64_SVC0_INSN;
    uint64_t code_page = fault_site & ~(ps - 1ULL);
    uc->uc_mcontext.sp = next_sp;
    rt_patch_lock();
    (void)rt_atomic_patch_page(code_page, ps, fault_site - code_page, &svc_word, 4u);
    ayana_patch_mark_unpatchable(&g_patch_table, fault_site);
    rt_patch_unlock();
    uc->uc_mcontext.pc = fault_site;
    return;
  }

  /* Genuine program fault: honour virtual SIGSEGV/SIGBUS disposition (B24). */
  struct ayana_thread *t = &slot->thread;
  struct ayana_sig_table *tbl = ayana_min_get_sig_table(t);
  __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
  if (tbl) {
    int dr = ayana_sig_deliver_aarch64(t, tbl, &slot->sig, slot, sig,
                                       (const struct ayana_siginfo_raw *)si,
                                       uc, (uint64_t)(uintptr_t)ayana_sig_return_stub,
                                       NR_RT_SIGACTION);
    if (dr == 1 || (dr == 0 && si && si->si_code <= 0)) return; /* 0: ignored, which no real fault can be */
  }
  /* Default fatal fault: reset handler and return to faulting instruction. */
  struct ayana_ksigaction dfl;
  ayana_memset(&dfl, 0, sizeof(dfl));
  ayana_gate(NR_RT_SIGACTION, sig, (long)(uintptr_t)&dfl, 0, 8, 0, 0);
  uint64_t bit = ayana_sig_bit(sig);
  ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_UNBLOCK, (long)(uintptr_t)&bit, 0, 8, 0, 0);
}

/* Runtime trampoline for all program-installed signal handlers (4.4). */
__attribute__((used))
static void rt_sig_trampoline(int sig, siginfo_t *si, void *uctx_v, struct ayana_thread_slot *slot) {
  ucontext_t *uc = (ucontext_t *)uctx_v;
  struct ayana_thread *t = &slot->thread;
  if (sig == AYANA_SIGCHLD &&
      ayana_sig_trace_stop_info(ayana_min_get_sig_table(t), (struct ayana_siginfo_raw *)si) < 0) {
    return;
  }
  ayana_min_siginfo_to_virt(t, (struct ayana_siginfo_raw *)si);

  /* Defer asynchronous signals arriving while inside the runtime -- including
   * the SIGSYS/SIGFAULT entry prologues before in_runtime=1 and return stub. */
  if (ayana_sig_should_defer(t, &slot->sig,
                             (uint64_t)uc->uc_mcontext.pc,
                             (uint64_t)uc->uc_mcontext.sp)) {
    if (ayana_sig_defer_push(&slot->sig, t->header, sig, (const struct ayana_siginfo_raw *)si) < 0) {
      uint64_t ucmask = 0ULL;
      ayana_memcpy(&ucmask, &uc->uc_sigmask, sizeof(ucmask));
      long rq = ayana_sig_requeue_overflow(t, sig, (const struct ayana_siginfo_raw *)si,
                                           &ucmask, NR_RT_TGSIGQUEUEINFO, NR_TGKILL);
      ayana_memcpy(&uc->uc_sigmask, &ucmask, sizeof(ucmask));
      if (rq < 0) {
        if (__atomic_exchange_n(&g_sig_drop_logged, 1u, __ATOMIC_ACQ_REL) == 0u) {
          rt_write_err("ayana-rt: deferred RT signal queue full and requeue failed\n");
        }
      }
    }
    uint64_t wpc = (uint64_t)uc->uc_mcontext.pc;
    (void)ayana_wait_kick(&t->wait_word, &wpc);
    uc->uc_mcontext.pc = wpc;
    if ((uint64_t)uc->uc_mcontext.pc >= (uint64_t)(uintptr_t)ayana_stub_exit_check &&
        (uint64_t)uc->uc_mcontext.pc < (uint64_t)(uintptr_t)ayana_stub_exit_check_end) {
      uc->uc_mcontext.pc = (uint64_t)(uintptr_t)ayana_stub_exit_check;
    }
    return;
  }

  struct ayana_sig_table *tbl = ayana_min_get_sig_table(t);
  if (!tbl) return;
  int dr = ayana_sig_deliver_aarch64(t, tbl, &slot->sig, slot, sig,
                                     (const struct ayana_siginfo_raw *)si,
                                     uc, (uint64_t)(uintptr_t)ayana_sig_return_stub,
                                     NR_RT_SIGACTION);
  if (dr == -2) rt_die_signal(AYANA_SIGSEGV);
  if (dr < 0) rt_die_signal(sig);
}

/* While this runs a signal is in nobody's queue: no snapshot of the thread. */
void ayana_sig_trampoline_c(int sig, siginfo_t *si, void *uctx_v, struct ayana_thread_slot *slot) {
  struct ayana_cold_capture *cap = ayana_cold_capture_of(slot);
  __atomic_store_n(&cap->in_signal, 1u, __ATOMIC_RELEASE);
  rt_sig_trampoline(sig, si, uctx_v, slot);
  __atomic_store_n(&cap->in_signal, 0u, __ATOMIC_RELEASE);
}

static void rt_set_begin(struct ayana_thread_slot *slot, uint32_t v) {
  __atomic_store_n(&slot->begin, v, __ATOMIC_RELEASE);
  ayana_gate(NR_FUTEX, (long)(uintptr_t)&slot->begin, 129 /* WAKE|PRIVATE */, 0x7fffffff, 0, 0, 0);
}

static void rt_await_begin(struct ayana_thread_slot *slot, uint32_t not_this) {
  while (__atomic_load_n(&slot->begin, __ATOMIC_ACQUIRE) == not_this) {
    ayana_gate(NR_FUTEX, (long)(uintptr_t)&slot->begin, 128 /* WAIT|PRIVATE */, (long)not_this, 0, 0, 0);
  }
}

/*
 * First C code executed by a newly cloned thread or vfork child on its own
 * 128 KB runtime stack (4.3, 4.8, B6, B21). Returns child_entry_frame so
 * ayana_thread_child_trampoline enters ayana_sigreturn_gate directly.
 */
__attribute__((used))
uint64_t ayana_thread_child_start(struct ayana_thread_slot *slot) {
  struct ayana_thread *t = &slot->thread;
  t->tid_real = (uint32_t)ayana_gate(NR_GETTID, 0, 0, 0, 0, 0, 0);
  if (slot->begin == AYANA_BEGIN_NOW) t->tid_virt = t->tid_real;
  rt_await_begin(slot, AYANA_BEGIN_NUMBERED);
  t->keeper_conn = NULL;
  if (!t->is_vfork_child && g_init_keeper_sock_len > 0u) {
    (void)rt_connect_and_register_keeper(slot, 0u, 0ULL);
  }
  if (t->is_vfork_child) {
    t->pid_real = (uint32_t)ayana_gate(NR_GETPID, 0, 0, 0, 0, 0, 0);
    t->pid_virt = t->pid_real;
    ayana_min_vfork_child_ids(t);
  }

  /* Register this thread's real 128 KB sigaltstack (decision B6). */
  struct ayana_stack_t ss;
  ss.ss_sp = slot->alt_stack_base;
  ss.ss_flags = 0;
  ss.pad = 0;
  ss.ss_size = slot->alt_stack_size;
  ayana_gate(NR_SIGALTSTACK, (long)(uintptr_t)&ss, 0, 0, 0, 0, 0);

  /* Block non-protected async signals until ayana_sigreturn_gate atomically
   * switches sp/pc to program space and restores uc_sigmask (closes race window). */
  uint64_t block_async = ~AYANA_SIG_PROTECTED_MASK;
  ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, (long)(uintptr_t)&block_async, 0, 8, 0, 0);
  if (slot->begin == AYANA_BEGIN_RESTORED) {
    if (t->clear_tid != 0ULL) ayana_gate(NR_SET_TID_ADDRESS, (long)t->clear_tid, 0, 0, 0, 0, 0);
    rt_set_begin(slot, AYANA_BEGIN_READY);
    rt_await_begin(slot, AYANA_BEGIN_READY);
  }
  __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
  return slot->child_entry_frame;
}

/*
 * Engine-owned clone / fork / vfork handler (execution-model 4.5, 4.8, B21, D6).
 * Marked noinline to keep ayana_sigsys_c stack frame bounded <= 512 B.
 */
/* Create a private memfd backing page mapped permanently PROT_READ at `ro_addr`
 * (visible to patched stubs) and PROT_READ|PROT_WRITE at `rw_addr` (internal
 * runtime alias). Eliminates any mprotect RW TOCTOU window on updates. */
static uint64_t *rt_setup_dispatch_ro_alias(uint64_t *ro_addr, uint64_t *rw_addr,
                                            uint64_t page_size,
                                            const uint64_t *copy_from) {
  long mfd = ayana_gate(NR_MEMFD_CREATE, (long)(uintptr_t)"ayana-disp", MFD_CLOEXEC_V, 0, 0, 0, 0);
  if (mfd < 0) return NULL;
  if (ayana_gate(NR_FTRUNCATE, mfd, (long)page_size, 0, 0, 0, 0) < 0) {
    ayana_gate(NR_CLOSE, mfd, 0, 0, 0, 0, 0);
    return NULL;
  }
  long rw = ayana_gate(NR_MMAP, (long)(uintptr_t)rw_addr, (long)page_size,
                       PROT_READ_V | PROT_WRITE_V, MAP_SHARED_V | MAP_FIXED_V, mfd, 0);
  if ((uint64_t)rw != (uint64_t)(uintptr_t)rw_addr) {
    ayana_gate(NR_CLOSE, mfd, 0, 0, 0, 0, 0);
    return NULL;
  }
  if (copy_from) {
    ayana_memcpy((void *)(uintptr_t)rw, copy_from, AYANA_MAX_SYSCALL_NR * sizeof(uint64_t));
  }
  long ro = ayana_gate(NR_MMAP, (long)(uintptr_t)ro_addr, (long)page_size,
                       PROT_READ_V, MAP_SHARED_V | MAP_FIXED_V, mfd, 0);
  ayana_gate(NR_CLOSE, mfd, 0, 0, 0, 0, 0);
  if ((uint64_t)ro != (uint64_t)(uintptr_t)ro_addr) {
    return NULL;
  }
  return rw_addr;
}

/* A forked child makes the runtime state it inherited its own, before the keeper
 * knows it: the keeper may set debug_active for a followed child at once. */
static __attribute__((noinline))
void rt_fork_child_begin(struct ayana_thread_slot *slot) {
  struct ayana_thread *t = &slot->thread;
  /* Another thread may have held the pool's lock: free it before anything gives memory back. */
  ayana_alloc_pool_post_fork(&g_alloc_pool);
  ayana_stacks_post_fork(&ayana_g_stack_pool, slot);
  ayana_keeper_conn_close(&slot->keeper, t->ops->gate, NR_CLOSE);
  slot->keeper_rfd = -1;
  ayana_rfd_pool_post_fork(&g_rfd_pool, -1);
  t->keeper_conn = NULL;
  t->pid_real = (uint32_t)t->ops->gate(NR_GETPID, 0, 0, 0, 0, 0, 0);
  t->pid_virt = t->pid_real;
  t->tid_real = (uint32_t)t->ops->gate(NR_GETTID, 0, 0, 0, 0, 0, 0);
  t->tid_virt = t->tid_real;
  t->is_vfork_child = 0u;
  ayana_min_post_fork(t, t->tid_real);
  ayana_patch_table_post_fork(&g_patch_table);
  ayana_patch_spin_post_fork(&g_patch_page_lock);
  g_edit.tmp = 0ULL; /* another thread's half-made changes: its copies may be moved away already */
  ayana_patch_spin_post_fork(&g_cache_io_lock);
  if (t->dispatch_table) {
    uint64_t ps = t->page_size ? (uint64_t)t->page_size : 4096ULL;
    uint64_t *child_rw = rt_setup_dispatch_ro_alias(
        t->dispatch_table, (uint64_t *)(uintptr_t)AYANA_DISPATCH_RW_ADDR_64,
        ps, t->dispatch_table);
    ayana_min_set_disp_rw(t, child_rw);
  }
  slot->sig.deferred_head = 0u;
  slot->sig.deferred_tail = 0u;
  slot->sig.deferred_count = 0u;
  slot->sig.has_saved_mask = 0u;
  __atomic_store_n(&t->header->pending_exit_work, 0ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&t->header->stop_state, 0ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&t->header->parked_threads, 0ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&t->header->pageout_req, 0ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&t->header->pageout_ack, 0ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&t->header->debug_active, 0ULL, __ATOMIC_RELEASE);
  /* Whoever waits for this child to attach to it may be next. */
  (void)ayana_gate(NR_PRCTL, 0x59616d61L /* PR_SET_PTRACER */, -1L /* ANY */, 0, 0, 0, 0);
}

/* On Linux a child can be named (setpgid, kill of its group) as soon as fork
 * returns, so its row must exist by then, however late the child itself runs.
 * `who` describes the child as it began: a fork child is like its parent, a
 * vfork child may have changed itself before exec. Returns the child's pid as
 * the program knows it. */
static __attribute__((noinline))
long rt_keeper_child_born(struct ayana_thread_slot *slot, struct ayana_thread *who,
                          uint64_t flags, uint32_t child_rpid, uint64_t reserve_tok) {
  if (slot->keeper.fd < 0) return (long)child_rpid;
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  struct ayana_keeper_ident ident;
  ayana_memset(&rep, 0, sizeof(rep));
  ayana_min_build_proc_req(who, AYANA_KOP_PROC_FORKED, reserve_tok, &req, &ident);
  if (who == &slot->thread) ident.ns.id[AYANA_NS_PID] = ident.ns.id[AYANA_NS_PID_KIDS];
  if (who == &slot->thread && (flags & CLONE_PARENT_BIT) == 0ULL) req.arg0 = (uint64_t)who->pid_virt;
  req.pid_real = slot->thread.pid_real;
  req.tid_real = slot->thread.tid_real;
  req.pid_virt = slot->thread.pid_virt;
  req.arg2 = (uint64_t)child_rpid;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  long rc = ayana_keeper_conn_rpc_io(&slot->keeper, &req, &ident, (uint32_t)sizeof(ident), &rep,
                                     NULL, 0u, NULL, NULL, ayana_gate, &mnrs);
  return (rc < 0 || rep.val0 == 0ULL) ? (long)child_rpid : (long)rep.val0;
}

/* The kernel wrote the real number for CLONE_{PARENT,CHILD}_SETTID. */
static void rt_fix_settid(uint64_t flags, uint64_t bit, long where, uint32_t vpid, uint32_t rpid) {
  if ((flags & bit) == 0ULL || vpid == rpid || where == 0L) return;
  (void)ayana_uaccess_copy_to_user((void *)(uintptr_t)where, &vpid, sizeof(vpid));
}

static __attribute__((noinline))
long rt_handle_clone(struct ayana_thread_slot *slot, ucontext_t *uc, const long args[6]) {
  struct ayana_thread *t = &slot->thread;
  uint64_t flags = (uint64_t)args[0];
  const uint64_t new_ns = flags & AYANA_CLONE_NEW_BITS;
  long may = ayana_min_clone_ns(t, flags, 0);
  if (may < 0) return may;
  if (new_ns != 0ULL) {
    /* A process in other namespaces than its parent is one of its own; with CLONE_VFORK the parent
     * still waits for it. */
    flags &= ~(AYANA_CLONE_NEW_BITS | CLONE_VM_BIT);
  }

  /* Case A: Thread creation (CLONE_VM) or vfork (CLONE_VM | CLONE_VFORK). */
  if ((flags & CLONE_VM_BIT) != 0ULL) {
    struct ayana_thread_slot *cslot = ayana_stacks_alloc(&ayana_g_stack_pool);
    if (!cslot) return -E_AGAIN;

    int is_vfork = ((flags & CLONE_VFORK_BIT) != 0ULL) ? 1 : 0;
    cslot->keeper_rfd = -1;
    if (rt_cgroup_admit_clone(slot, (flags & CLONE_THREAD_BIT) != 0ULL) < 0) {
      ayana_stacks_free(&ayana_g_stack_pool, cslot);
      return -E_AGAIN;
    }
    if (!is_vfork && g_init_keeper_sock_len > 0u) {
      int32_t rfd = ayana_rfd_pool_alloc(&g_rfd_pool);
      if (rfd < 0) {
        ayana_stacks_free(&ayana_g_stack_pool, cslot);
        return -E_AGAIN;
      }
      cslot->keeper_rfd = rfd;
    }
    cslot->thread = *t;
    /* Nobody's until the new thread writes its own number: with the creator's, the creator's next
     * syscall could find this slot and run on the stack of the new thread. */
    cslot->thread.tid_real = 0u;
    cslot->thread.tid_virt = 0u;
    cslot->thread.clear_tid = ((flags & CLONE_CHILD_CLEARTID_BIT) != 0ULL) ? (uint64_t)args[4] : 0ULL;
    int renumber = !is_vfork && __atomic_load_n(&ayana_g_stack_pool.renumbered, __ATOMIC_ACQUIRE) != 0u;
    cslot->begin = renumber ? AYANA_BEGIN_NUMBERED : AYANA_BEGIN_NOW;
    cslot->thread.sig_state = &cslot->sig;
    cslot->thread.arena = &cslot->arena;
    cslot->thread.lock_depth = 0u;
    cslot->thread.trap_regs = 0ULL;
    cslot->thread.is_vfork_child = (uint32_t)is_vfork;
    if (is_vfork) ayana_min_init_vfork_shadow(t, &cslot->thread.vfork, &cslot->vfork_ident);
    cslot->sig.virt_mask = slot->sig.virt_mask;
    __atomic_store_n(&cslot->sig.in_runtime, 1u, __ATOMIC_RELEASE);

    /* Build kernel-authentic rt_sigframe at the top of cslot's 128 KB stack
     * so ayana_sigreturn_gate restores all 31 GPRs, FPSIMD, PSTATE, sp, pc,
     * sigmask, and 128 KB sigaltstack with zero BTI faults. */
    uint64_t frame_addr = (cslot->rt_stack_top - AYANA_AARCH64_PROG_FRAME_SIZE) & ~15ULL;
    uint8_t *frame = (uint8_t *)(uintptr_t)frame_addr;
    ayana_memset(frame, 0, 128u);
    ayana_memcpy(frame + 128u, uc, AYANA_AARCH64_UC_SIZE);

    uint64_t zero = 0ULL;
    uint64_t child_sp = (args[1] != 0L) ? (uint64_t)args[1] : (uint64_t)uc->uc_mcontext.sp;
    uint64_t real_mask = cslot->sig.virt_mask & ~AYANA_SIG_PROTECTED_MASK;
    struct ayana_stack_t child_ss;
    child_ss.ss_sp = cslot->alt_stack_base;
    child_ss.ss_flags = 0;
    child_ss.pad = 0;
    child_ss.ss_size = cslot->alt_stack_size;

    ayana_memcpy(frame + 128u + AYANA_AARCH64_UC_REGS_OFF, &zero, sizeof(zero));
    ayana_memcpy(frame + 128u + AYANA_AARCH64_UC_SP_OFF, &child_sp, sizeof(child_sp));
    ayana_memcpy(frame + 128u + AYANA_AARCH64_UC_STACK_OFF, &child_ss, sizeof(child_ss));
    ayana_memcpy(frame + 128u + AYANA_AARCH64_UC_SIGMASK_OFF, &real_mask, sizeof(real_mask));

    cslot->child_entry_frame = frame_addr;
    uint64_t child_boot_sp = (frame_addr - 64ULL) & ~15ULL;

    long r = ayana_clone_thread_gate(flags, (void *)(uintptr_t)child_boot_sp,
                                     (void *)(uintptr_t)args[2],
                                     (void *)(uintptr_t)args[3],
                                     (void *)(uintptr_t)args[4],
                                     cslot);
    if (r > 0 && renumber) {
      uint32_t rtid = (uint32_t)r;
      __atomic_store_n(&cslot->thread.tid_real, rtid, __ATOMIC_RELEASE);
      uint32_t vtid = ayana_stacks_new_tid(&ayana_g_stack_pool, rtid);
      __atomic_store_n(&cslot->thread.tid_virt, vtid, __ATOMIC_RELEASE);
      rt_fix_settid(flags, CLONE_PARENT_SETTID_BIT, args[2], vtid, rtid);
      rt_fix_settid(flags, CLONE_CHILD_SETTID_BIT, args[4], vtid, rtid);
      rt_set_begin(cslot, AYANA_BEGIN_NOW);
      r = (long)vtid;
    }
    if (r > 0 && is_vfork) {
      ayana_min_record_child(t, (uint32_t)r);
      if ((flags & CLONE_THREAD_BIT) == 0ULL) {
        uint32_t rpid = (uint32_t)r;
        r = rt_keeper_child_born(slot, &cslot->thread, flags, rpid, 0ULL);
        rt_fix_settid(flags, CLONE_PARENT_SETTID_BIT, args[2], (uint32_t)r, rpid);
      }
    }
    if (r < 0 || is_vfork) {
      /* On CLONE_VFORK the kernel wakes the parent only after the child has
       * exec'd or exited, so reclaiming cslot here is leak-free and race-free. */
      if (cslot->keeper_rfd >= 0) {
        ayana_rfd_pool_free(&g_rfd_pool, cslot->keeper_rfd);
        cslot->keeper_rfd = -1;
      }
      if (is_vfork && r >= 0) ayana_min_vfork_done(t, &cslot->vfork_ident);
      ayana_stacks_free(&ayana_g_stack_pool, cslot);
    }
    return r;
  }

  /* Case B: fork (no CLONE_VM) -- two-phase keeper proc reservation before clone. */
  uint64_t reserve_tok = 0ULL;
  if (g_init_keeper_sock_len > 0u && slot->keeper.fd >= 0) {
    int rrc = rt_keeper_reserve_proc(slot, &reserve_tok);
    if (rrc < 0) return -E_AGAIN;
  }
  long r = t->ops->gate(NR_CLONE, (long)flags, 0, args[2], args[3], args[4], 0);
  if (r < 0) {
    if (reserve_tok != 0ULL) rt_keeper_release_proc(slot, reserve_tok);
  } else if (r > 0) {
    uint32_t rpid = (uint32_t)r;
    ayana_min_record_child(t, rpid);
    r = rt_keeper_child_born(slot, t, flags, rpid, reserve_tok);
    rt_fix_settid(flags, CLONE_PARENT_SETTID_BIT, args[2], (uint32_t)r, rpid);
  } else if (r == 0) {
    rt_fork_child_begin(slot);
    if (g_init_keeper_sock_len > 0u) {
      int krc = rt_connect_and_register_keeper(slot, AYANA_KOP_PROC_FORK, reserve_tok);
      if (krc < 0) rt_die("keeper fork registration failed");
    }
    if (new_ns != 0ULL && ayana_min_clone_ns(t, new_ns, 1) < 0) rt_die("no new namespaces");
    ayana_min_pid_ns_enter(t);
    rt_fix_settid(flags, CLONE_CHILD_SETTID_BIT, args[4], t->tid_virt, t->pid_real);
    t->clear_tid = ((flags & CLONE_CHILD_CLEARTID_BIT) != 0ULL) ? (uint64_t)args[4] : 0ULL;
    if (args[1] != 0L) {
      uc->uc_mcontext.sp = (uint64_t)args[1];
    }
  }
  return r;
}

static __attribute__((noinline))
int rt_deliver_deferred_on_exit(struct ayana_thread_slot *slot,
                                struct ayana_sig_table *tbl,
                                ucontext_t *uc,
                                long nr, long ret, long arg0,
                                unsigned long site, uint64_t stub_addr) {
  struct ayana_thread *t = &slot->thread;
  int requeued = 0;
  slot->sig.deliver_all = (uint32_t)ayana_sig_waits_with_mask(nr);
  while (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) != 0ULL) {
    if ((__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) & AYANA_EXIT_STOP_BOUNDARY) != 0ULL) {
      ayana_min_wait_stop_boundary(t);
    }
    struct ayana_deferred_sig def;
    if (!tbl || !ayana_sig_defer_pop_unblocked(&slot->sig, t->header, &def)) break;
    if (ret == -E_INTR && is_syscall_restartable(nr) &&
        (tbl->actions[def.sig - 1].flags & AYANA_SA_RESTART) != 0ULL) {
      uc->uc_mcontext.regs[0] = (uint64_t)arg0;
      uc->uc_mcontext.pc = (uint64_t)site;
    }
    if (__atomic_load_n(&t->header->debug_active, __ATOMIC_ACQUIRE) != 0ULL) {
      /* A tracer must see the signal first: let the kernel deliver it again, now
       * at the program's own instruction. Signals stay blocked until the return. */
      uint64_t held = 0ULL;
      if (ayana_sig_requeue_overflow(t, def.sig, &def.info, &held, NR_RT_TGSIGQUEUEINFO, NR_TGKILL) >= 0) {
        requeued = 2;
        continue;
      }
    }
    int dr = ayana_sig_deliver_aarch64(t, tbl, &slot->sig, slot, def.sig,
                                       &def.info, uc, stub_addr, NR_RT_SIGACTION);
    if (dr != 0) slot->sig.deliver_all = 0u;
    if (dr == 1) return 1;
    if (dr == -2) rt_die_signal(AYANA_SIGSEGV);
    if (dr < 0) rt_die_signal(def.sig);
  }
  /* Blocked since it arrived: from here on it is the kernel's to keep. */
  struct ayana_deferred_sig rest;
  slot->sig.deliver_all = 1u;
  while (ayana_sig_defer_pop_unblocked(&slot->sig, t->header, &rest)) {
    uint64_t held = 0ULL;
    (void)ayana_sig_requeue_overflow(t, rest.sig, &rest.info, &held, NR_RT_TGSIGQUEUEINFO, NR_TGKILL);
  }
  slot->sig.deliver_all = 0u;
  return requeued;
}

/* C body of SIGSYS handler on the thread's 128 KB signal/runtime stack. */
__attribute__((used))
static void rt_doorbell_work_cb(uint64_t work, void *ctx) {
  struct ayana_thread *t = (struct ayana_thread *)ctx;
  if (!t || !t->header) return;
  if ((work & AYANA_DOORBELL_PAGEOUT) != 0ULL) {
    /* Release unused tail pages of the runtime arena pool back to the kernel. */
    uint64_t bump = __atomic_load_n(&g_alloc_pool.bump, __ATOMIC_ACQUIRE);
    uint64_t ps = t->page_size ? (uint64_t)t->page_size : 4096ULL;
    uint64_t tail_off = ayana_align_up(bump, ps);
    if (g_alloc_pool.base && tail_off < g_alloc_pool.size) {
      ayana_gate(NR_MADVISE, (long)(uintptr_t)(g_alloc_pool.base + tail_off),
                 (long)(g_alloc_pool.size - tail_off), MADV_DONTNEED_VAL, 0, 0, 0);
    }
    if (g_alloc_pool.base && tail_off > 0ULL && tail_off <= g_alloc_pool.size) {
      (void)ayana_gate(NR_MADVISE, (long)(uintptr_t)g_alloc_pool.base,
                       (long)tail_off, MADV_PAGEOUT_VAL, 0, 0, 0);
    }
  }
  if ((work & AYANA_DOORBELL_STOP) != 0ULL ||
      __atomic_load_n(&t->header->stop_state, __ATOMIC_ACQUIRE) != 0ULL) {
    ayana_min_wait_stop_boundary(t);
  }
  __atomic_fetch_and(&t->header->pending_exit_work, ~AYANA_EXIT_DOORBELL, __ATOMIC_RELEASE);
}

/* A patched site keeps the program's registers below its sp. A call that takes this very memory
 * away (a thread that unmaps its own stack before it exits) has to trap: a trap leaves nothing there. */
#define STUB_FRAME_BYTES 0x190ULL
static int rt_takes_stub_frame(long nr, const long *a, uint64_t user_sp) {
  if (nr != NR_MUNMAP && nr != NR_MREMAP && nr != NR_MMAP && nr != NR_MPROTECT && nr != NR_MADVISE) return 0;
  return (uint64_t)a[0] < user_sp && (uint64_t)a[1] > 0ULL &&
         (uint64_t)a[0] + (uint64_t)a[1] > user_sp - STUB_FRAME_BYTES;
}

/* C entry reached from ayana_stub_c_trampoline on the thread's 128 KB runtime
 * stack (execution-model 4.8). Signals stay open, so they interrupt a blocking
 * call; they are deferred and the exit check in start_aarch64.S delivers them.
 * Enforces guest seccomp on all entries when active, and re-verifies policy
 * before any raw gate call. */
long ayana_stub_dispatch_c(struct ayana_thread_slot *slot, long nr, long *args6,
                           uint64_t stub_ret_pc, uint64_t kind, uint64_t orig_user_sp) {
  if (!slot) return -38L;
  struct ayana_thread *t = &slot->thread;
  if (__atomic_load_n(&ayana_g_stack_pool.only, __ATOMIC_ACQUIRE) == 0u) ayana_stacks_found(&ayana_g_stack_pool, slot);

  struct ayana_cold_capture *cap =
      rt_capture_enter(slot, AYANA_COLD_FROM_STUB, (uint64_t)(uintptr_t)args6, nr);
  __atomic_store_n(&slot->sig.in_runtime, 1u, __ATOMIC_RELEASE);
  t->user_sp = orig_user_sp;
  slot->stub_arg0 = (uint64_t)args6[0];
  if (g_patch_stats) {
    __atomic_fetch_add(&g_patch_table.stub_calls, 1ULL, __ATOMIC_RELAXED);
  }

  /* Shared syscall() wrapper safety: if a patched site later issues a trap-only
   * syscall (clone/clone3/exit/rt_sigreturn/execve/sig*, or one that takes the stub's
   * frame away), restore `svc #0` at
   * site_pc, mark it permanently unpatchable, emit a 5-insn retry tail in the
   * stub block that restores guest x16/x17/x30 + sp (+160 B) and executes direct
   * `b <site_pc>`, and bounce to that tail via ret x17 -> ZERO registers lost. */
  int nr_unpatchable = !ayana_patch_can_patch_nr(nr) || rt_takes_stub_frame(nr, args6, orig_user_sp);
  int dbg_active = (t->header && __atomic_load_n(&t->header->debug_active, __ATOMIC_ACQUIRE) != 0ULL) ? 1 : 0;
  if (nr_unpatchable || dbg_active) {
    /* Only mark permanently unpatchable for trap-only syscalls; debug-mode
     * unpatching stays temporary so sites can be re-learned after DETACH. */
    uint64_t retry_pc = rt_stub_unpatch_and_make_retry(t, stub_ret_pc, nr_unpatchable ? 1 : 0);
    if (retry_pc != 0ULL) {
      slot->saved_ret_pc = retry_pc;
      __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
      return 0;
    }
    if (nr == NR_CLONE || nr == 435 /* clone3 */) {
      __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
      return -38L; /* never fall through to untracked clone */
    }
  }

  long args[6];
  for (int i = 0; i < 6; i++) args[i] = args6[i];

  uint64_t target = 0ULL;
  if (kind == 6ULL /* doorbell */) {
    (void)ayana_doorbell_handle(t->header, rt_doorbell_work_cb, t);
    uint64_t *own = (uint64_t *)(uintptr_t)__atomic_load_n(&t->header->own_dispatch_table, __ATOMIC_ACQUIRE);
    target = (own && nr >= 0 && nr < (long)AYANA_MAX_SYSCALL_NR) ? own[nr] : t->header->gate_entry;
  } else if (kind == 5ULL /* prog_seccomp */) {
    target = t->header->prog_seccomp_entry;
  } else if (kind == 0ULL /* gate: raw route is re-decided from nr below */) {
    target = t->header->gate_entry;
  } else {
    target = t->header->engine_entry;
  }

  /* Enforce guest seccomp across ALL stub entries when a program filter is active. */
  if ((t->cond_flags & AYANA_COND_PROG_FILTER) != 0u) {
    enum ayana_dispatch_kind rk = ayana_dispatch_route((uint32_t)nr, t->cond_flags, t->platform_blocked);
    if (rk == AYANA_DISP_PROG_SECCOMP) {
      target = t->header->prog_seccomp_entry;
    }
  }

  rt_capture_performing(cap);
  if (g_cold_src.enabled != 0u) ayana_min_cold_note(t, nr, args);
  long ret = 0;
  int ran = 1;
  if (target == t->header->prog_seccomp_entry) {
    const struct ayana_prog_seccomp_state *ps = ayana_min_get_prog_seccomp(t);
    struct ayana_seccomp_data sd;
    sd.nr = (int32_t)nr;
    sd.arch = AYANA_AUDIT_ARCH_AARCH64;
    sd.instruction_pointer = stub_ret_pc;
    for (int i = 0; i < 6; i++) sd.args[i] = (uint64_t)args[i];
    uint32_t verdict = ayana_prog_seccomp_eval(ps, &sd);
    uint32_t act = verdict & AYANA_SECCOMP_RET_ACTION_FULL;
    uint32_t data = verdict & AYANA_SECCOMP_RET_DATA;
    if (act == AYANA_SECCOMP_RET_KILL_PROCESS || act == AYANA_SECCOMP_RET_KILL_THREAD ||
        act == AYANA_SECCOMP_RET_TRAP) {
      __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
      rt_die_signal(AYANA_SIGSYS);
    } else if (act == AYANA_SECCOMP_RET_ERRNO) {
      ret = -(long)(data & 0xfffu);
      ran = 0;
    } else if (act == AYANA_SECCOMP_RET_USER_NOTIF) {
      ret = -38L; /* -ENOSYS when no listener is attached */
      ran = 0;
    } else if (act == AYANA_SECCOMP_RET_TRACE) {
      long tr = ayana_min_prog_seccomp_trace(t, data);
      if (tr < 0) {
        ret = tr;
        ran = 0;
      } else {
        enum ayana_dispatch_kind base_k = ayana_dispatch_base_route(
            (uint32_t)nr, t->cond_flags, t->platform_blocked);
        target = (base_k == AYANA_DISP_DIRECT) ? t->header->gate_entry : t->header->engine_entry;
      }
    } else {
      enum ayana_dispatch_kind base_k = ayana_dispatch_base_route(
          (uint32_t)nr, t->cond_flags, t->platform_blocked);
      target = (base_k == AYANA_DISP_DIRECT) ? t->header->gate_entry : t->header->engine_entry;
    }
  }

  if (ran) {
    int raw_ok = (target == t->header->gate_entry) &&
                 (ayana_dispatch_base_route((uint32_t)nr, t->cond_flags, t->platform_blocked) ==
                  AYANA_DISP_DIRECT);
    if (raw_ok) {
      ret = ayana_sig_program_gate(t, nr, args[0], args[1], args[2], args[3], args[4], args[5]);
    } else {
      ret = ayana_engine_syscall(t, nr, args, (unsigned long)stub_ret_pc);
    }
  }
  rt_capture_done(cap, ret);

  if (t->header &&
      (__atomic_load_n(&t->header->stop_state, __ATOMIC_ACQUIRE) != 0ULL ||
       (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) & AYANA_EXIT_STOP_BOUNDARY) != 0ULL)) {
    ayana_min_wait_stop_boundary(t);
  }
  __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
  return ret;
}

/* Way back to the program at the end of a trap: masks, stops, deferred signals. */
static __attribute__((noinline))
void rt_finish_trap(struct ayana_thread_slot *slot, ucontext_t *uc, long nr, long ret,
                    long arg0, unsigned long site) {
  struct ayana_thread *t = &slot->thread;
  if (ret == -(long)AYANA_E_RESTART) {
    uc->uc_mcontext.regs[0] = (uint64_t)arg0;
    uc->uc_mcontext.pc = (uint64_t)site;
    rt_capture_done(ayana_cold_capture_of(slot), arg0);
  }
  if (t->header &&
      (__atomic_load_n(&t->header->stop_state, __ATOMIC_ACQUIRE) != 0ULL ||
       (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) & AYANA_EXIT_STOP_BOUNDARY) != 0ULL)) {
    ayana_min_wait_stop_boundary(t);
  }

  /* Mask async signals before leaving in_runtime when the program catches any
   * signal (or has deferred work / saved sigsuspend mask) so no trampoline can
   * fire while sp is still on our 128 KB runtime stack. Kernel rt_sigreturn
   * atomically switches sp/pc back to program space and restores uc->uc_sigmask. */
  if ((t->pub_state && __atomic_load_n(&t->pub_state->sig_caught, __ATOMIC_ACQUIRE) != 0ULL) ||
      __atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) != 0ULL ||
      slot->sig.has_saved_mask != 0u) {
    uint64_t blk_async = ~AYANA_SIG_PROTECTED_MASK;
    ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, (long)(uintptr_t)&blk_async, 0, 8, 0, 0);
  }

  /* 3. Single-load exit work check for deferred asynchronous signals (4.4, B27).
   * Check before restoring any saved rt_sigsuspend mask so signals unblocked only
   * by the suspend mask are popped and delivered with the prior mask saved in
   * their signal frame (exact Linux TIF_RESTORE_SIGMASK semantics). */
  __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
  struct ayana_sig_table *tbl = ayana_min_get_sig_table(t);
  int entered_handler = 0;
  if (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) != 0ULL) {
    entered_handler = rt_deliver_deferred_on_exit(slot, tbl, uc, nr, ret, arg0, site,
                                                 (uint64_t)(uintptr_t)ayana_sig_return_stub);
  }
  if (entered_handler != 1) {
    /* A requeued signal ends rt_sigsuspend itself, with the mask it waited under. */
    if (slot->sig.has_saved_mask != 0u && entered_handler == 0) {
      ayana_sig_finish_saved_mask(t, &slot->sig);
    }
    uint64_t real_mask = slot->sig.virt_mask & ~AYANA_SIG_PROTECTED_MASK;
    ayana_memcpy(&uc->uc_sigmask, &real_mask, sizeof(real_mask));
  }
}

/* A patched site's syscall is over and a signal is waiting (ayana_stub_exit_check):
 * undo the stub, so that the program stands right behind its syscall. */
static __attribute__((noinline))
void rt_stub_exit(struct ayana_thread_slot *slot, ucontext_t *uc) {
  long nr = (long)uc->uc_mcontext.regs[8];
  uint64_t tail = (uint64_t)uc->uc_mcontext.regs[30]; /* ldp, ldr, add, b <site + 4> */
  uint32_t b = 0u;
  uint64_t saved[3]; /* x16, x17, x30 */
  rt_capture_done(rt_capture_enter(slot, AYANA_COLD_FROM_TRAP, (uint64_t)(uintptr_t)uc, nr),
                  (long)uc->uc_mcontext.regs[0]);
  __atomic_store_n(&slot->sig.in_runtime, 1u, __ATOMIC_RELEASE);
  if (ayana_uaccess_copy_from_user(&b, (const void *)(uintptr_t)(tail + 12ULL), sizeof(b)) != 0 ||
      (b >> 26) != 0x05u ||
      ayana_uaccess_copy_from_user(saved, (const void *)(uintptr_t)uc->uc_mcontext.sp, sizeof(saved)) != 0) {
    rt_die_signal(AYANA_SIGSEGV);
  }
  uint64_t next = tail + 12ULL + (uint64_t)((int64_t)((uint64_t)b << 38) >> 36);
  uc->uc_mcontext.regs[16] = saved[0];
  uc->uc_mcontext.regs[17] = saved[1];
  uc->uc_mcontext.regs[30] = saved[2];
  uc->uc_mcontext.sp += AYANA_PATCH_STUB_FRAME_SZ;
  uc->uc_mcontext.pc = next;
  rt_finish_trap(slot, uc, nr, (long)uc->uc_mcontext.regs[0], (long)slot->stub_arg0,
                 (unsigned long)(next - 4ULL));
}

void ayana_sigsys_c(int sig, siginfo_t *si, void *uctx_v, struct ayana_thread_slot *slot) {
  (void)sig;
  ucontext_t *uc = (ucontext_t *)uctx_v;
  if (ayana_sig_from_keeper((const struct ayana_siginfo_raw *)si, NULL)) {
    uint64_t wpc = (uint64_t)uc->uc_mcontext.pc;
    (void)ayana_wait_kick(&slot->thread.wait_word, &wpc);
    uc->uc_mcontext.pc = wpc;
    return;
  }
  long nr = (long)si->si_syscall;
  uint32_t tag = (uint32_t)si->si_errno;
  long args[6];
  for (int i = 0; i < 6; i++) args[i] = (long)uc->uc_mcontext.regs[i];
  unsigned long site = (unsigned long)uc->uc_mcontext.pc - 4UL;

  struct ayana_thread *t = &slot->thread;
  struct ayana_sig_table *tbl = ayana_min_get_sig_table(t);
  uint64_t stub_addr = (uint64_t)(uintptr_t)ayana_sig_return_stub;

  /* 1. Untagged SIGSYS (or program's own SECCOMP_RET_TRAP winning in kernel). */
  if (!ayana_is_runtime_tag(tag)) {
    __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
    if (tbl) {
      int dr = ayana_sig_deliver_aarch64(t, tbl, &slot->sig, slot, AYANA_SIGSYS,
                                         (const struct ayana_siginfo_raw *)si,
                                         uc, stub_addr, NR_RT_SIGACTION);
      if (dr == 1) return;
      if (dr == -2) rt_die_signal(AYANA_SIGSEGV);
    }
    rt_die_signal(AYANA_SIGSYS);
  }

  struct ayana_cold_capture *cap =
      rt_capture_enter(slot, AYANA_COLD_FROM_TRAP, (uint64_t)(uintptr_t)uc, nr);
  __atomic_store_n(&slot->sig.in_runtime, 1u, __ATOMIC_RELEASE);
  t->user_sp = (uint64_t)uc->uc_mcontext.sp;
  __atomic_store_n(&t->trap_regs, (uint64_t)(uintptr_t)&uc->uc_mcontext.regs[0], __ATOMIC_RELEASE);

  uint64_t *disp_tbl = (uint64_t *)(uintptr_t)__atomic_load_n(&t->header->dispatch_table, __ATOMIC_ACQUIRE);
  uint64_t target = (nr >= 0 && nr < (long)AYANA_MAX_SYSCALL_NR)
                        ? disp_tbl[nr]
                        : t->header->gate_entry;
  if (target == t->header->doorbell_entry) {
    (void)ayana_doorbell_handle(t->header, rt_doorbell_work_cb, t);
    disp_tbl = (uint64_t *)(uintptr_t)__atomic_load_n(&t->header->own_dispatch_table, __ATOMIC_ACQUIRE);
    target = (nr >= 0 && nr < (long)AYANA_MAX_SYSCALL_NR)
                 ? disp_tbl[nr]
                 : t->header->gate_entry;
  }
  rt_capture_performing(cap);
  if (g_cold_src.enabled != 0u) ayana_min_cold_note(t, nr, args);
  long ret = 0;
  int ran_syscall = 1;

  /* 2. Program seccomp filter evaluation (4.2, B9). */
  if (target == t->header->prog_seccomp_entry) {
    const struct ayana_prog_seccomp_state *ps = ayana_min_get_prog_seccomp(t);
    struct ayana_seccomp_data sd;
    sd.nr = (int32_t)nr;
    sd.arch = AYANA_AUDIT_ARCH_AARCH64;
    sd.instruction_pointer = (uint64_t)site;
    for (int i = 0; i < 6; i++) sd.args[i] = (uint64_t)args[i];

    uint32_t verdict = ayana_prog_seccomp_eval(ps, &sd);
    uint32_t act = verdict & AYANA_SECCOMP_RET_ACTION_FULL;
    uint32_t data = verdict & AYANA_SECCOMP_RET_DATA;

    if (act == AYANA_SECCOMP_RET_KILL_PROCESS || act == AYANA_SECCOMP_RET_KILL_THREAD) {
      __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
      rt_die_signal(AYANA_SIGSYS);
    } else if (act == AYANA_SECCOMP_RET_TRAP) {
      struct ayana_siginfo_raw ssi;
      ayana_sig_fill_seccomp_siginfo(&ssi, (int32_t)nr, AYANA_AUDIT_ARCH_AARCH64,
                                     (uint64_t)site + 4ULL, data);
      __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
      if (tbl) {
        int dr = ayana_sig_deliver_aarch64(t, tbl, &slot->sig, slot, AYANA_SIGSYS,
                                           &ssi, uc, stub_addr, NR_RT_SIGACTION);
        if (dr == 1) return;
        if (dr == -2) rt_die_signal(AYANA_SIGSEGV);
      }
      rt_die_signal(AYANA_SIGSYS);
    } else if (act == AYANA_SECCOMP_RET_ERRNO) {
      ret = -(long)(data & 0xfffu);
      ran_syscall = 0;
    } else if (act == AYANA_SECCOMP_RET_USER_NOTIF) {
      ret = -38L; /* -ENOSYS when no listener is attached */
      ran_syscall = 0;
    } else if (act == AYANA_SECCOMP_RET_TRACE) {
      long tr = ayana_min_prog_seccomp_trace(t, data);
      if (tr < 0) {
        ret = tr;
        ran_syscall = 0;
      } else {
        enum ayana_dispatch_kind base_k = ayana_dispatch_base_route(
            (uint32_t)nr, t->cond_flags, t->platform_blocked);
        target = (base_k == AYANA_DISP_DIRECT) ? t->header->gate_entry : t->header->engine_entry;
      }
    } else {
      /* ALLOW / LOG: continue to base dispatch route. */
      enum ayana_dispatch_kind base_k = ayana_dispatch_base_route(
          (uint32_t)nr, t->cond_flags, t->platform_blocked);
      target = (base_k == AYANA_DISP_DIRECT) ? t->header->gate_entry : t->header->engine_entry;
    }
  }

  if (ran_syscall) {
    if (nr == NR_EXIT_GROUP) {
      ayana_min_cold_note_root_end(t);
      ayana_min_exit_robust_list(t);
      rt_log_patch_stats_if_enabled();
    }
    if (nr == NR_CLONE) {
      ret = rt_handle_clone(slot, uc, args);
    } else if (nr == NR_EXIT && !t->is_vfork_child && t->tid_real != t->pid_real) {
      ayana_min_exit_robust_list(t);
      ayana_keeper_conn_close(&slot->keeper, t->ops->gate, NR_CLOSE);
      if (slot->keeper_rfd >= 0) {
        ayana_rfd_pool_free(&g_rfd_pool, slot->keeper_rfd);
        slot->keeper_rfd = -1;
      }
      ayana_arena_reset(&slot->arena);
      ayana_thread_exit(args[0], &ayana_g_stack_pool, slot);
    } else if (target == t->header->gate_entry &&
               ayana_dispatch_base_route((uint32_t)nr, t->cond_flags, t->platform_blocked) ==
                   AYANA_DISP_DIRECT) {
      ret = ayana_sig_program_gate(t, nr, args[0], args[1], args[2], args[3], args[4], args[5]);
    } else {
      ret = ayana_engine_syscall(t, nr, args, site);
    }
  }
  uc->uc_mcontext.regs[0] = (uint64_t)ret;
  cap->ret = ret;

  /* Step 11b: while a virtual debugger is attached (header->debug_active != 0),
   * restore patched code sites to original `svc #0` and pause site learning. */
  {
    static uint32_t g_debug_unpatched = 0u;
    uint64_t dbg = t->header ? __atomic_load_n(&t->header->debug_active, __ATOMIC_ACQUIRE) : 0ULL;
    uint64_t ps = g_rt_page_size ? g_rt_page_size : 4096ULL;
    int allow_learn = 1;
    if (dbg != 0ULL || __atomic_load_n(&g_debug_unpatched, __ATOMIC_ACQUIRE) != 0u) {
      rt_patch_lock();
      allow_learn = ayana_patch_sync_debug(&g_patch_table, dbg, &g_debug_unpatched,
                                           ps, rt_patch_write_cb, NULL);
      if (!allow_learn) {
        g_prepatched_vma_cnt = 0u;
      }
      rt_patch_unlock();
    }
    if (allow_learn && ran_syscall) {
      rt_try_learn_and_patch_site(slot, nr, (uint64_t)site);
    }
  }
  rt_capture_done(cap, ret);

  rt_finish_trap(slot, uc, nr, ret, args[0], site);
}

static void parse_census_csv(const char *s, struct ayana_syscall_mask *m) {
  while (*s) {
    uint32_t v = 0;
    int any = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10u + (uint32_t)(*s - '0'); s++; any = 1; }
    if (any && v < AYANA_MAX_SYSCALL_NR) ayana_mask_set(m, v);
    if (*s == ',') s++;
    else if (*s) break;
  }
}

static __attribute__((noinline)) void rt_install_signals_and_seccomp(struct ayana_thread_slot *slot0, int from_token, int install_filter) {
  struct ayana_stack_t ss;
  ss.ss_sp = slot0->alt_stack_base;
  ss.ss_flags = 0;
  ss.pad = 0;
  ss.ss_size = slot0->alt_stack_size;
  if (ayana_gate(NR_SIGALTSTACK, (long)(uintptr_t)&ss, 0, 0, 0, 0, 0) != 0) {
    rt_die("sigaltstack failed");
  }

  struct ayana_ksigaction sa;
  ayana_memset(&sa, 0, sizeof(sa));
  sa.handler = (uint64_t)(uintptr_t)ayana_sigfault_entry;
  sa.flags = AYANA_SA_SIGINFO | AYANA_SA_ONSTACK | AYANA_SA_NODEFER | AYANA_SA_RESTART;
  if (ayana_gate(NR_RT_SIGACTION, AYANA_SIGSEGV, (long)(uintptr_t)&sa, 0, 8, 0, 0) != 0 ||
      ayana_gate(NR_RT_SIGACTION, AYANA_SIGBUS,  (long)(uintptr_t)&sa, 0, 8, 0, 0) != 0) {
    rt_die("fault handler install failed");
  }

  sa.handler = (uint64_t)(uintptr_t)ayana_sigsys_entry;
  if (ayana_gate(NR_RT_SIGACTION, AYANA_SIGSYS, (long)(uintptr_t)&sa, 0, 8, 0, 0) != 0) {
    rt_die("SIGSYS handler install failed");
  }
  uint64_t init_mask = 0ULL;
  ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, 0, (long)(uintptr_t)&init_mask, 8, 0, 0);
  slot0->sig.virt_mask = init_mask & ~AYANA_SIG_UNCATCHABLE_MASK;

  uint64_t unblock = AYANA_SIG_PROTECTED_MASK;
  ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_UNBLOCK, (long)(uintptr_t)&unblock, 0, 8, 0, 0);

  if (from_token) {
    ayana_sig_inherit_ignored(&slot0->thread, ayana_min_get_sig_table(&slot0->thread), g_init_tok.sig_ignored);
  } else {
    ayana_sig_sync_inherited_ign(&slot0->thread, ayana_min_get_sig_table(&slot0->thread), NR_RT_SIGACTION);
  }
  if (!install_filter) return;

  ayana_memset(&g_init_fcfg, 0, sizeof(g_init_fcfg));
  g_init_fcfg.gate64_lo = (uint64_t)(uintptr_t)ayana_gate_start;
  g_init_fcfg.gate64_hi = (uint64_t)(uintptr_t)ayana_gate_end;
  g_trap_mask = g_platform_blocked;
  if (g_cold_src.enabled != 0u) {
    static const uint32_t extra[] = AYANA_COLD_RAW_TRAPS;
    for (uint32_t i = 0u; i < sizeof(extra) / sizeof(extra[0]); i++) ayana_mask_set(&g_trap_mask, extra[i]);
  }
  g_init_fcfg.platform_blocked64 = &g_trap_mask;

  int flen = ayana_filter_build(&g_init_fcfg, g_filter_buf, 4096u);
  if (flen <= 0) rt_die("BPF filter build failed");

  if (ayana_gate(NR_PRCTL, PR_SET_NNP, 1, 0, 0, 0, 0) != 0) {
    rt_die("prctl NO_NEW_PRIVS failed");
  }
  struct ayana_sock_fprog fprog = {(uint16_t)flen, g_filter_buf};
  if (ayana_gate(NR_SECCOMP, SECCOMP_SET_FILTER, 0, (long)(uintptr_t)&fprog, 0, 0, 0) != 0) {
    rt_die("seccomp install failed");
  }
}


static __attribute__((noinline))
long rt_open_initial_elf(int from_token, uint64_t reserved_floor,
                         const char *target_arg, int32_t *out_interp_fd) {
  *out_interp_fd = -1;
  if (from_token) {
    if ((g_init_tok.flags & AYANA_TOK_F_HAS_INTERP) != 0u) {
      *out_interp_fd = (int32_t)(reserved_floor + AYANA_RFD_INTERP);
    }
    return (long)(reserved_floor + AYANA_RFD_TARGET);
  }
  struct ayana_mount_syscalls mnrs = { NR_OPENAT, NR_OPENAT2, NR_READLINKAT, NR_GETCWD, NR_CLOSE };
  long fd = ayana_mount_open(&g_init_mt, AT_FDCWD_VAL, target_arg,
                             (uint64_t)(O_RDONLY_VAL | O_CLOEXEC_VAL), 0ULL,
                             &g_init_msc, ayana_gate, &mnrs);
  if (fd < 0) return fd;

  /* Inspect PT_INTERP so `libayanart.so --root R /usr/bin/bash` works directly
   * without requiring ld.so on the command line (execution-model 4.1). */
  uint8_t eh[64];
  if (ayana_gate(NR_PREAD64, fd, (long)(uintptr_t)eh, 64, 0, 0, 0) == 64 &&
      eh[0] == 0x7fu && eh[1] == 'E' && eh[2] == 'L' && eh[3] == 'F' && eh[4] == 2u) {
    uint64_t phoff = 0;
    uint16_t phent = 0, phnum = 0;
    ayana_memcpy(&phoff, eh + 32, 8);
    ayana_memcpy(&phent, eh + 54, 2);
    ayana_memcpy(&phnum, eh + 56, 2);
    if (phent == 56u && phnum <= 64u) {
      for (uint16_t i = 0; i < phnum; i++) {
        uint8_t ph[56];
        if (ayana_gate(NR_PREAD64, fd, (long)(uintptr_t)ph, 56, (long)(phoff + (uint64_t)i * 56u), 0, 0) != 56) break;
        uint32_t ptype = 0;
        ayana_memcpy(&ptype, ph, 4);
        if (ptype == 3u /* PT_INTERP */) {
          uint64_t ioff = 0, isz = 0;
          ayana_memcpy(&ioff, ph + 8, 8);
          ayana_memcpy(&isz, ph + 32, 8);
          if (isz >= 2u && isz < sizeof(g_init_msc.tmp)) {
            if (ayana_gate(NR_PREAD64, fd, (long)(uintptr_t)g_init_msc.tmp, (long)isz, (long)ioff, 0, 0) == (long)isz) {
              g_init_msc.tmp[isz - 1u] = '\0';
              long ifd = ayana_mount_open(&g_init_mt, AT_FDCWD_VAL, g_init_msc.tmp,
                                          (uint64_t)(O_RDONLY_VAL | O_CLOEXEC_VAL), 0ULL,
                                          &g_init_msc, ayana_gate, &mnrs);
              if (ifd >= 0) *out_interp_fd = (int32_t)ifd;
            }
          }
          break;
        }
      }
    }
  }
  return fd;
}

/* Snapshots are on unless the container says otherwise, with a file only the
 * keeper writes. */
static uint32_t rt_snapshots_enabled(int32_t root_fd) {
  if (root_fd < 0) return 0u;
  long fd = ayana_gate(NR_OPENAT, root_fd,
                       (long)(uintptr_t)".ayana/snapshots/" AYANA_COLD_OFF_NAME,
                       O_PATH_VAL | O_NOFOLLOW_VAL | O_CLOEXEC_VAL, 0, 0, 0);
  if (fd < 0) return fd == -2L /* ENOENT */ ? 1u : 0u;
  ayana_gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
  return 0u;
}

/* The kernel names the process after the runtime; ps and killall look for the program. */
static void rt_set_comm(const char *path) {
  const char *name = path;
  for (const char *c = path; *c; c++) if (*c == '/') name = c + 1;
  if (*name) ayana_gate(NR_PRCTL, 15 /* PR_SET_NAME */, (long)(uintptr_t)name, 0, 0, 0, 0);
}

/* Return addresses signed with this exec's random keys would kill the process
 * after a restore, so in a container with snapshots the keys are switched off
 * before the program starts and the CPU shows none (section 9). Returns 1 only
 * when the kernel confirms it. */
static uint32_t rt_pointer_auth_off(uint64_t *auxv) {
  int has_pac = 0;
  for (uint64_t *a = auxv; a[0] != AT_NULL_TAG; a += 2) {
    if (a[0] != 16ULL /* AT_HWCAP */) continue;
    has_pac = (a[1] & (3ULL << 30)) != 0ULL; /* PACA, PACG */
    a[1] &= ~(3ULL << 30);
  }
  if (!has_pac) return 1u;
  if (ayana_gate(NR_PRCTL, 60L /* PR_PAC_SET_ENABLED_KEYS */, 0xfL, 0, 0, 0, 0) != 0L) return 0u;
  return ayana_gate(NR_PRCTL, 61L /* PR_PAC_GET_ENABLED_KEYS */, 0, 0, 0, 0, 0) == 0L ? 1u : 0u;
}

/* -------------------------------------------------------------------------
 * Cold restore (execution-model section 9): `--restore <gen|latest>`.
 * ------------------------------------------------------------------------- */
static struct ayana_cold_env g_cold_env;
static uint64_t g_cold_start_mask;
static char   **g_cold_argv;  /* the same command without --restore, */
static char   **g_cold_envp;  /* copied into the window */
static char    *g_cold_cwd;

static long rt_cold_fork(struct ayana_cold_env *e, uint64_t exit_signal) {
  struct ayana_thread_slot *slot = (struct ayana_thread_slot *)e->ctx;
  long r = ayana_gate(NR_CLONE, (long)exit_signal, 0, 0, 0, 0, 0);
  if (r > 0) {
    ayana_min_record_child(&slot->thread, (uint32_t)r);
  } else if (r == 0) {
    rt_fork_child_begin(slot);
  }
  return r;
}

static long rt_cold_enlist(struct ayana_cold_env *e, const struct ayana_cold_proc *p) {
  struct ayana_thread_slot *slot = (struct ayana_thread_slot *)e->ctx;
  struct ayana_keeper_syscalls knrs = { NR_SOCKET, NR_CONNECT, NR_SENDTO, NR_RECVFROM, NR_CLOSE };
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  if (slot->keeper.fd < 0) {
    long c = rt_connect_and_register_keeper(slot, 0u, 0ULL);
    if (c < 0) return c;
  }
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RESTORE;
  req.pid_real = slot->thread.pid_real;
  req.tid_real = slot->thread.tid_real;
  req.pid_virt = p->vpid;
  req.arg0 = p->ppid_virt;
  req.arg1 = (uint64_t)p->row_pgid | ((uint64_t)p->row_sid << 32);
  req.arg2 = (uint64_t)p->row_uid | ((uint64_t)p->row_gid << 32);
  long r = ayana_keeper_conn_rpc(&slot->keeper, &req, &rep, ayana_gate, &knrs);
  if (r >= 0) ayana_min_cold_enlisted(&slot->thread, p->vpid);
  return r;
}

static long rt_cold_apply(struct ayana_cold_env *e, const struct ayana_cold_proc *p,
                          const struct ayana_cold_cred *cr, const struct ayana_cold_sig *sg,
                          const struct ayana_cold_thread *th, const char *exe, uint32_t exe_len,
                          const char *chr, uint32_t chr_len) {
  struct ayana_thread_slot *slot = (struct ayana_thread_slot *)e->ctx;
  ayana_min_net_ns_enter(&slot->thread);
  return ayana_min_cold_apply(&slot->thread, p, cr, sg, th, exe, exe_len, chr, chr_len);
}

static long rt_cold_name(struct ayana_cold_env *e, int bind, long fd, const void *sa, uint32_t len) {
  return ayana_min_cold_name(&((struct ayana_thread_slot *)e->ctx)->thread, bind, fd, sa, len);
}

static void rt_cold_net(struct ayana_cold_env *e, long fd, uint32_t saved) {
  ayana_min_cold_net(&((struct ayana_thread_slot *)e->ctx)->thread, fd, saved);
}

static void rt_cold_note(struct ayana_cold_env *e, int32_t fd, int32_t wd, const char *path) {
  ayana_min_note_watch(&((struct ayana_thread_slot *)e->ctx)->thread, fd, wd, path);
}

static long rt_cold_attach_state(struct ayana_cold_env *e) {
  struct ayana_thread_slot *slot = (struct ayana_thread_slot *)e->ctx;
  int fd = (int)(e->reserved_floor + AYANA_RFD_STATE);
  if (ayana_gate(NR_FCNTL, fd, 1 /* F_GETFD */, 0, 0, 0, 0) < 0) return 0; /* started without one */
  return ayana_min_attach_shstate(&slot->thread, fd, e->page_size);
}

static void rt_cold_sync_code(uint64_t addr, uint64_t len) {
  ayana_dcache_clean_pou((const void *)(uintptr_t)addr, len);
  ayana_icache_inv_pou((const void *)(uintptr_t)addr, len);
}

/* One of the other threads, as at rt_handle_clone(). It keeps its number, so
 * from here on the numbers of threads are looked up. */
static __attribute__((noinline))
long rt_cold_thread(struct ayana_cold_env *e, const struct ayana_cold_thread *th,
                    const uint64_t *gpr, const uint8_t *fp, uint64_t tls) {
  struct ayana_thread_slot *slot = (struct ayana_thread_slot *)e->ctx;
  struct ayana_thread_slot *cslot = ayana_stacks_alloc(&ayana_g_stack_pool);
  if (!cslot) return -E_AGAIN;
  if (g_init_keeper_sock_len > 0u) {
    cslot->keeper_rfd = ayana_rfd_pool_alloc(&g_rfd_pool);
    if (cslot->keeper_rfd < 0) return -E_AGAIN;
  }
  cslot->thread = slot->thread;
  cslot->thread.tid_real = 0u;
  cslot->thread.tid_virt = th->tid_virt;
  cslot->thread.clear_tid = th->clear_tid;
  cslot->thread.robust_list_head = th->robust_head;
  cslot->thread.robust_list_len = th->robust_len;
  cslot->thread.sig_state = &cslot->sig;
  cslot->thread.arena = &cslot->arena;
  cslot->thread.lock_depth = 0u;
  cslot->thread.trap_regs = 0ULL;
  cslot->sig.virt_mask = th->sig_mask & ~AYANA_SIG_UNCATCHABLE_MASK;
  cslot->sig.virt_altstack.ss_sp = th->alt_sp;
  cslot->sig.virt_altstack.ss_size = th->alt_size;
  cslot->sig.virt_altstack.ss_flags = (int32_t)th->alt_flags;
  __atomic_store_n(&cslot->sig.in_runtime, 1u, __ATOMIC_RELEASE);
  uint64_t at = (cslot->rt_stack_top - AYANA_AARCH64_PROG_FRAME_SIZE) & ~15ULL;
  ayana_sig_frame_from_regs((void *)(uintptr_t)at, gpr, fp, cslot->alt_stack_base,
                            cslot->alt_stack_size, th->sig_mask);
  cslot->child_entry_frame = at;
  cslot->begin = AYANA_BEGIN_RESTORED;
  __atomic_store_n(&ayana_g_stack_pool.renumbered, 1u, __ATOMIC_RELEASE);
  long tid = ayana_clone_thread_gate(CLONE_THREAD_FLAGS, (void *)(uintptr_t)((at - 64ULL) & ~15ULL),
                                     NULL, (void *)(uintptr_t)tls, NULL, cslot);
  if (tid < 0) return tid;
  rt_await_begin(cslot, AYANA_BEGIN_RESTORED);
  char path[64];
  size_t n = 0u, k = 0u;
  char dig[12];
  ayana_memcpy(path, "/proc/self/task/", 16u);
  n = 16u;
  for (long v = tid; v > 0; v /= 10) dig[k++] = (char)('0' + v % 10);
  while (k > 0u) path[n++] = dig[--k];
  ayana_memcpy(path + n, "/comm", 6u);
  long fd = ayana_gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)path, 1L | O_CLOEXEC_VAL, 0, 0, 0);
  if (fd >= 0) {
    ayana_gate(NR_WRITE, fd, (long)(uintptr_t)th->comm, (long)ayana_strnlen(th->comm, sizeof(th->comm)), 0, 0, 0);
    ayana_gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
  }
  if (th->nice > 0) ayana_gate(140 /* setpriority */, 0, tid, th->nice, 0, 0, 0);
  return 0;
}

static __attribute__((noinline)) void rt_cold_release_threads(void) {
  uint32_t carved = __atomic_load_n(&ayana_g_stack_pool.carved, __ATOMIC_ACQUIRE);
  for (uint32_t i = 0u; i < carved; i++) {
    struct ayana_thread_slot *s = (struct ayana_thread_slot *)(uintptr_t)(
        ayana_g_stack_pool.base + ((uint64_t)i << AYANA_SLOT_SHIFT) + AYANA_SLOT_META_OFF);
    if (s->in_use != 0u && s->begin == AYANA_BEGIN_READY) rt_set_begin(s, AYANA_BEGIN_NOW);
  }
}

/* The last step: the frame lies above the stack we run on, then everything
 * that served the restore is given back. */
static void rt_cold_go(struct ayana_cold_env *e, const uint64_t *gpr, const uint8_t *fp,
                       uint64_t tls, uint64_t sig_mask) {
  struct ayana_thread_slot *slot = (struct ayana_thread_slot *)e->ctx;
  uint64_t at = (slot->rt_stack_top - AYANA_AARCH64_PROG_FRAME_SIZE) & ~15ULL;
  ayana_sig_frame_from_regs((void *)(uintptr_t)at, gpr, fp, slot->alt_stack_base,
                            slot->alt_stack_size, sig_mask);
  /* It is still the state of that snapshot until it changes something. */
  slot->thread.header->cold_word =
      ((uint64_t)e->gen << 32) | (uint64_t)e->plan.procs[e->self].p->vpid;
  uint64_t base = (uint64_t)(uintptr_t)e->scratch, len = e->scratch_len;
  long r = ayana_gate(NR_MMAP, (long)base, (long)len, PROT_READ_V | PROT_WRITE_V,
                      MAP_PRIVATE_V | MAP_ANONYMOUS_V | MAP_FIXED_V | 0x4000L /* NORESERVE */, -1, 0);
  if (r != (long)base) rt_die("cold restore: window not restored");
  rt_cold_release_threads();
  __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
  ayana_cold_enter(at, tls);
}

static const struct ayana_cold_hooks g_cold_hooks = {
    rt_cold_fork, rt_cold_enlist, rt_cold_apply, rt_cold_attach_state, rt_cold_sync_code, rt_cold_name, rt_cold_net, rt_cold_note, rt_cold_thread,
    rt_cold_go,
};

/* Copy what a plain start needs, because its original goes with the old stack. */
static __attribute__((noinline))
int rt_cold_keep_command(struct ayana_cold_env *e, int argc, char **argv, char **envp) {
  uint64_t bytes = 0ULL, n = 0ULL;
  for (int i = 0; i < argc; i++, n++) bytes += ayana_strlen(argv[i]) + 1u;
  uint64_t envn = 0ULL;
  for (; envp[envn]; envn++) bytes += ayana_strlen(envp[envn]) + 1u;
  uint64_t need = bytes + (n + envn + 2ULL) * sizeof(char *) + 4096ULL + 64ULL;
  uint64_t at = (e->scratch_used + 63ULL) & ~63ULL;
  if (at > e->scratch_len || need > e->scratch_len - at) return -1;
  e->scratch_used = at + need;
  g_cold_argv = (char **)(void *)(e->scratch + at);
  g_cold_envp = g_cold_argv + n + 1ULL;
  char *p = (char *)(g_cold_envp + envn + 1ULL);
  uint64_t k = 0ULL;
  int options = 1;
  for (int i = 0; i < argc; i++) {
    if (options && i > 0 && ayana_strcmp(argv[i], "--") == 0) options = 0;
    if (options && i > 0 && ayana_strcmp(argv[i], "--restore") == 0) {
      i++;
      continue;
    }
    size_t l = ayana_strlen(argv[i]) + 1u;
    ayana_memcpy(p, argv[i], l);
    g_cold_argv[k++] = p;
    p += l;
  }
  g_cold_argv[k] = NULL;
  for (k = 0ULL; k < envn; k++) {
    size_t l = ayana_strlen(envp[k]) + 1u;
    ayana_memcpy(p, envp[k], l);
    g_cold_envp[k] = p;
    p += l;
  }
  g_cold_envp[k] = NULL;
  g_cold_cwd = p;
  if (ayana_gate(NR_GETCWD, (long)(uintptr_t)p, 4096, 0, 0, 0, 0) <= 0) p[0] = '\0';
  return 0;
}

/* Runs on the runtime stack of the first process. When the tree cannot be
 * rebuilt after all, the ordinary command is started in its place. */
static __attribute__((noreturn)) void rt_cold_main(void *arg) {
  struct ayana_cold_env *e = (struct ayana_cold_env *)arg;
  uint32_t pg = (uint32_t)ayana_gate(155 /* getpgid */, 0, 0, 0, 0, 0, 0);
  (void)ayana_cold_run(e);
  if (e->tty_fd >= 0) ayana_gate(29 /* ioctl */, e->tty_fd, 0x5410, (long)(uintptr_t)&pg, 0, 0, 0);
  ayana_cold_report(e, e->sys_err == -17L /* EEXIST, only from the keeper */ ? AYANA_COLD_REF_BUSY
                                                                              : AYANA_COLD_REF_SYSTEM);
  struct ayana_ksigaction dfl;
  ayana_memset(&dfl, 0, sizeof(dfl));
  for (int s = 1; s <= 64; s++) ayana_gate(NR_RT_SIGACTION, s, (long)(uintptr_t)&dfl, 0, 8, 0, 0);
  if (e->old_umask != ~0u) ayana_gate(166 /* umask */, (long)e->old_umask, 0, 0, 0, 0, 0);
  if (g_cold_cwd[0] == '/') ayana_gate(NR_CHDIR, (long)(uintptr_t)g_cold_cwd, 0, 0, 0, 0, 0);
  ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, (long)(uintptr_t)&g_cold_start_mask, 0, 8, 0, 0);
  ayana_gate(221 /* execve */, (long)(uintptr_t)g_init_self_path, (long)(uintptr_t)g_cold_argv,
             (long)(uintptr_t)g_cold_envp, 0, 0, 0);
  rt_die("cold restore failed and the command could not be started");
  for (;;) ayana_gate(NR_EXIT_GROUP, 127, 0, 0, 0, 0, 0);
}

/* The runtime's own code, from its program headers: the segments around it may
 * be separated by pages that are not mapped. */
static __attribute__((noinline)) void rt_code_range(uint64_t *lo, uint64_t *hi) {
  const uint8_t *img = (const uint8_t *)__executable_start;
  uint64_t phoff;
  uint16_t phnum;
  ayana_memcpy(&phoff, img + 32, sizeof(phoff));
  ayana_memcpy(&phnum, img + 56, sizeof(phnum));
  *lo = 0ULL;
  *hi = 0ULL;
  for (uint32_t i = 0u; i < phnum; i++) {
    const uint8_t *ph = img + phoff + (uint64_t)i * 56ULL;
    uint32_t type, flags;
    uint64_t va, sz;
    ayana_memcpy(&type, ph, 4u);
    ayana_memcpy(&flags, ph + 4, 4u);
    ayana_memcpy(&va, ph + 16, 8u);
    ayana_memcpy(&sz, ph + 32, 8u);
    if (type != 1u /* PT_LOAD */ || (flags & 1u /* PF_X */) == 0u) continue;
    *lo = va;
    *hi = va + sz;
    return;
  }
}

/* Returns 1 if this start becomes a restore, 0 for an ordinary start. */
static __attribute__((noinline))
int rt_cold_prepare(const char *sel, uint32_t root_vpid, int32_t root_fd, uint64_t reserved_floor,
                    uint64_t page_size, int argc, char **argv, char **envp) {
  struct ayana_cold_env *e = &g_cold_env;
  ayana_memset(e, 0, sizeof(*e));
  e->gate = ayana_gate;
  e->hooks = &g_cold_hooks;
  e->mt = &g_init_mt;
  e->root_fd = root_fd;
  e->page_size = (uint32_t)page_size;
  e->reserved_floor = reserved_floor;
  e->enabled = g_cold_src.enabled;
  e->keys_off = g_cold_src.keys_off;
  rt_code_range(&e->text_start, &e->text_end);
  e->image_end = ayana_align_up((uint64_t)(uintptr_t)_end, page_size);
  e->root_vpid = root_vpid;
  e->scratch = (uint8_t *)(uintptr_t)(AYANA_WINDOW_END_64 - AYANA_COLD_SCRATCH_SIZE);
  e->scratch_len = AYANA_COLD_SCRATCH_SIZE;
  e->snap_fd = -1;
  e->old_umask = ~0u;
  uint32_t ref = AYANA_COLD_REF_NONE;
  if (ayana_strcmp(sel, "latest") != 0) {
    uint64_t v = 0ULL;
    const char *c = sel;
    while (*c >= '0' && *c <= '9' && v <= 0xffffffffULL) v = v * 10ULL + (uint64_t)(*c++ - '0');
    if (c == sel || *c != '\0' || v == 0ULL || v > 0xffffffffULL) rt_die("--restore: latest or a generation");
    e->want_gen = (uint32_t)v;
  }
  ref = ayana_cold_open(e);
  if (ref == AYANA_COLD_REF_NONE && rt_cold_keep_command(e, argc, argv, envp) != 0) ref = AYANA_COLD_REF_LIMITS;
  ayana_cold_report(e, ref);
  if (ref == AYANA_COLD_REF_NONE) return 1;
  if (e->snap_fd >= 0) ayana_gate(NR_CLOSE, e->snap_fd, 0, 0, 0, 0, 0);
  ayana_gate(NR_MADVISE, (long)(uintptr_t)e->scratch, (long)e->scratch_len, MADV_DONTNEED_VAL, 0, 0, 0);
  return 0;
}

__attribute__((used))
void ayana_rt_main(uint64_t *orig_sp) {
  int argc = (int)orig_sp[0];
  char **argv = (char **)(orig_sp + 1);
  char **envp = argv + argc + 1;
  char **ep = envp;
  while (*ep) ep++;
  uint64_t *auxv = (uint64_t *)(ep + 1);

  uint64_t page_size = 4096u;
  for (uint64_t *a = auxv; a[0] != AT_NULL_TAG; a += 2) {
    if (a[0] == AT_PAGESZ_TAG && a[1] != 0u) page_size = a[1];
  }

  uint64_t win_lo = (uint64_t)(uintptr_t)g_window;
  uint64_t win_hi = win_lo + sizeof(g_window);
  if (win_lo > AYANA_HEADER_ADDR_64 || AYANA_WINDOW_END_64 > win_hi) {
    rt_die("runtime window layout mismatch");
  }

  /* Deterministic reserved-descriptor ceiling: min(rlim_max, 65536) so
   * dup3 into reserved_floor works identically across Android and Linux hosts
   * without allocating multi-MB kernel fdtables. */
  struct k_rlimit64 rl = {1024u, 4096u};
  ayana_gate(NR_PRLIMIT64, 0, RLIMIT_NOFILE_ID, 0, (long)(uintptr_t)&rl, 0, 0);
  uint64_t init_cur = rl.rlim_cur;
  uint64_t fd_ceiling = rl.rlim_max;
  if (fd_ceiling > AYANA_FD_CEILING_CAP) fd_ceiling = AYANA_FD_CEILING_CAP;
  if (rl.rlim_cur < fd_ceiling) {
    struct k_rlimit64 raise_rl = {fd_ceiling, rl.rlim_max};
    ayana_gate(NR_PRLIMIT64, 0, RLIMIT_NOFILE_ID, (long)(uintptr_t)&raise_rl, 0, 0, 0);
  }
  uint64_t reserved_cnt = ayana_fd_reserved_count(fd_ceiling);
  if (reserved_cnt == 0ULL) rt_die("RLIMIT_NOFILE too small (< 32)");
  uint64_t reserved_floor = fd_ceiling - reserved_cnt;
  ayana_rfd_pool_init(&g_rfd_pool, reserved_floor, reserved_cnt, AYANA_RFD_KEEPER_BASE);

  /* Probe for a continuity state token on reserved_floor + AYANA_RFD_TOKEN
   * (execution-model 4.5, B10). Absent (-EBADF) means fresh CLI launch. */
  struct ayana_token_syscalls tok_nrs = {
      NR_MEMFD_CREATE, NR_WRITE, NR_PREAD64, NR_DUP3, NR_CLOSE,
  };
  int tok_rc = ayana_token_consume_fd(&g_init_tok, reserved_floor, ayana_gate, &tok_nrs);
  if (tok_rc < 0) rt_die("corrupt state token");
  int from_token = (tok_rc == 1);

  ayana_mask_zero(&g_platform_blocked);
  g_init_root_real[0] = '\0';
  g_init_root_kreal[0] = '\0';
  g_init_hostname[0] = '\0';
  const char *state_path = NULL;
  uint32_t keeper_len = 0u;
  int32_t root_fd = -1;
  int as_pid1 = 0;
  uint32_t init_virt_uid = 0u;
  const char *restore_sel = NULL;
  uint32_t restore_root = 0u;
  int restoring = 0;
  int argi = 0;

  if (from_token) {
    g_platform_blocked = g_init_tok.platform_blocked;
    ayana_memcpy(g_init_self_path, g_init_tok.self_rt_path, AYANA_TOKEN_PATH_MAX);
    if ((g_init_tok.flags & AYANA_TOK_F_HAS_ROOT) != 0u) {
      ayana_memcpy(g_init_root_real, g_init_tok.root_real, AYANA_TOKEN_PATH_MAX);
      ayana_memcpy(g_init_root_kreal, g_init_tok.root_kreal, AYANA_TOKEN_PATH_MAX);
      root_fd = (int32_t)(reserved_floor + AYANA_RFD_ROOT);
      ayana_gate(NR_FCNTL, root_fd, 2 /* F_SETFD */, 1 /* FD_CLOEXEC */, 0, 0, 0);
    }
    if ((g_init_tok.flags & AYANA_TOK_F_HAS_KEEPER) != 0u &&
        g_init_tok.keeper_sock_len <= AYANA_TOKEN_SOCK_MAX) {
      ayana_memcpy(g_init_keeper_sock, g_init_tok.keeper_sock_path, g_init_tok.keeper_sock_len);
      keeper_len = g_init_tok.keeper_sock_len;
    }
    argi = 0;
  } else {
    argi = 1;
    while (argi < argc) {
      if (ayana_strcmp(argv[argi], "--census") == 0 && argi + 1 < argc) {
        parse_census_csv(argv[argi + 1], &g_platform_blocked);
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--root") == 0 && argi + 1 < argc) {
        size_t rn = ayana_strnlen(argv[argi + 1], sizeof(g_init_root_real));
        if (rn >= sizeof(g_init_root_real)) rt_die("--root path exceeds maximum length");
        ayana_memcpy(g_init_root_real, argv[argi + 1], rn);
        g_init_root_real[rn] = '\0';
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--hostname") == 0 && argi + 1 < argc) {
        size_t hn = ayana_strnlen(argv[argi + 1], sizeof(g_init_hostname) - 1u);
        ayana_memcpy(g_init_hostname, argv[argi + 1], hn);
        g_init_hostname[hn] = '\0';
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--pid1") == 0) {
        as_pid1 = 1;
        argi++;
      } else if (ayana_strcmp(argv[argi], "--uid") == 0 && argi + 1 < argc) {
        const char *us = argv[argi + 1];
        uint32_t uv = 0u;
        while (*us >= '0' && *us <= '9') { uv = uv * 10u + (uint32_t)(*us - '0'); us++; }
        init_virt_uid = uv;
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--state") == 0 && argi + 1 < argc) {
        state_path = argv[argi + 1];
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--keeper") == 0 && argi + 1 < argc) {
        const char *ks = argv[argi + 1];
        size_t kl = ayana_strnlen(ks, AYANA_TOKEN_SOCK_MAX);
        if (kl > 0u) {
          ayana_memcpy(g_init_keeper_sock, ks, kl);
          if (ks[0] == '@') g_init_keeper_sock[0] = '\0';
          keeper_len = (uint32_t)kl;
        }
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--restore") == 0 && argi + 1 < argc) {
        restore_sel = argv[argi + 1];
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--restore-root") == 0 && argi + 1 < argc) {
        const char *rs = argv[argi + 1];
        while (*rs >= '0' && *rs <= '9' && restore_root < 100000000u) restore_root = restore_root * 10u + (uint32_t)(*rs++ - '0');
        argi += 2;
      } else if (ayana_strcmp(argv[argi], "--") == 0) {
        argi++;
        break;
      } else {
        break;
      }
    }
    if (argi >= argc) rt_die("usage: ayana-rt [--root DIR] [--census nr,...] ELF [ARGS...]");

    long sl = ayana_gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)"/proc/self/exe",
                         (long)(uintptr_t)g_init_self_path, (long)(sizeof(g_init_self_path) - 1u), 0, 0);
    g_init_self_path[(sl > 0) ? sl : 0] = '\0';

    if (g_init_root_real[0] != '\0') {
      long rfd = ayana_gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)g_init_root_real,
                            O_PATH_VAL | O_DIRECTORY_VAL | O_CLOEXEC_VAL, 0, 0, 0);
      if (rfd < 0) rt_die("cannot open --root directory");
      long dst_rfd = (long)(reserved_floor + AYANA_RFD_ROOT);
      if (ayana_gate(NR_DUP3, rfd, dst_rfd, O_CLOEXEC_VAL, 0, 0, 0) < 0) {
        rt_die("cannot park root_fd");
      }
      ayana_gate(NR_CLOSE, rfd, 0, 0, 0, 0, 0);
      root_fd = (int32_t)dst_rfd;

      /* Query kernel canonical path of root_fd for reverse translation. */
      char fdp[32];
      ayana_memcpy(fdp, "/proc/self/fd/", 14u);
      char dig[16];
      int dt = 0;
      uint64_t uv = (uint64_t)root_fd;
      do { dig[dt++] = (char)('0' + (uv % 10u)); uv /= 10u; } while (uv > 0u && dt < 15);
      int pos = 14;
      while (dt > 0) fdp[pos++] = dig[--dt];
      fdp[pos] = '\0';
      long kl = ayana_gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)fdp,
                           (long)(uintptr_t)g_init_root_kreal, (long)(sizeof(g_init_root_kreal) - 1u), 0, 0);
      g_init_root_kreal[(kl > 0) ? kl : 0] = '\0';
      /* Preserve initial cwd when the caller already entered a directory inside
       * the container rootfs (e.g. /root for interactive sessions); otherwise
       * enter container root so relative paths never escape to host cwd. */
      long cwn = ayana_gate(NR_GETCWD, (long)(uintptr_t)g_init_msc.cwd,
                            (long)sizeof(g_init_msc.cwd), 0, 0, 0, 0);
      int inside_root = 0;
      if (cwn > 1) {
        size_t rlen = ayana_strlen(g_init_root_real);
        size_t klen = ayana_strlen(g_init_root_kreal);
        if ((rlen > 0u && ayana_strncmp(g_init_msc.cwd, g_init_root_real, rlen) == 0 &&
             (g_init_msc.cwd[rlen] == '\0' || g_init_msc.cwd[rlen] == '/')) ||
            (klen > 0u && ayana_strncmp(g_init_msc.cwd, g_init_root_kreal, klen) == 0 &&
             (g_init_msc.cwd[klen] == '\0' || g_init_msc.cwd[klen] == '/'))) {
          inside_root = 1;
        }
      }
      if (!inside_root) {
        ayana_gate(NR_CHDIR, (long)(uintptr_t)g_init_root_real, 0, 0, 0, 0, 0);
      }
    }
  }
  ayana_mount_init(&g_init_mt, g_init_root_real, g_init_root_kreal, root_fd);

  g_cold_src.enabled = from_token ? ((g_init_tok.flags & AYANA_TOK_F_SNAPSHOTS) != 0u ? 1u : 0u)
                                  : rt_snapshots_enabled(root_fd);
  if (g_cold_src.enabled != 0u) {
    g_cold_src.keys_off = rt_pointer_auth_off(auxv);
  }
  if (restore_sel && root_fd >= 0 && keeper_len > 0u) {
    if (restore_root == 0u && as_pid1) restore_root = 1u;
    restoring = rt_cold_prepare(restore_sel, restore_root, root_fd, reserved_floor, page_size, argc, argv, envp);
  }
  if (!restoring) g_kept_vpid = restore_root;

  struct ayana_header_page *hdr = (struct ayana_header_page *)(uintptr_t)AYANA_HEADER_ADDR_64;
  struct ayana_proc_public *pub = (struct ayana_proc_public *)(uintptr_t)AYANA_PUBLIC_STATE_ADDR_64;
  uint64_t *own_tbl = (uint64_t *)(uintptr_t)AYANA_DISPATCH_ADDR_64;
  uint64_t *bell_tbl = (uint64_t *)(uintptr_t)AYANA_DOORBELL_ADDR_64;

  ayana_memset(hdr, 0, sizeof(*hdr));
  ayana_memset(pub, 0, sizeof(*pub));
  if (argi < argc) {
    pub->arg_start = (uint64_t)(uintptr_t)argv[argi];
    pub->arg_end = (uint64_t)(uintptr_t)argv[argc - 1] + ayana_strlen(argv[argc - 1]) + 1u;
  }
  rt_set_comm(from_token ? g_init_tok.comm : argv[argi]);
  hdr->magic = AYANA_HEADER_MAGIC;
  hdr->version = AYANA_HEADER_VERSION;
  hdr->own_dispatch_table = (uint64_t)(uintptr_t)own_tbl;
  hdr->dispatch_table = hdr->own_dispatch_table;
  hdr->gate_entry = (uint64_t)(uintptr_t)ayana_stub_gate_entry;
  hdr->desc_limit_entry = (uint64_t)(uintptr_t)ayana_stub_desc_limit_entry;
  hdr->desc_mgmt_entry = (uint64_t)(uintptr_t)ayana_stub_desc_mgmt_entry;
  hdr->sock_fast_entry = (uint64_t)(uintptr_t)ayana_stub_sock_fast_entry;
  hdr->engine_entry = (uint64_t)(uintptr_t)ayana_stub_engine_entry;
  hdr->prog_seccomp_entry = (uint64_t)(uintptr_t)ayana_stub_prog_seccomp_entry;
  hdr->doorbell_entry = (uint64_t)(uintptr_t)ayana_stub_doorbell_entry;

  ayana_alloc_pool_init(&g_alloc_pool, (void *)(uintptr_t)AYANA_ARENA_ADDR_64, AYANA_ARENA_SIZE_64);
  if (ayana_stacks_init(&ayana_g_stack_pool, AYANA_STACK_POOL_ADDR_64, AYANA_STACK_POOL_SIZE_64,
                        rt_mprotect_cb, &g_alloc_pool) != 0) {
    rt_die("stack pool init failed");
  }
  g_patch_enabled = 1u;
  g_patch_stats = 0u;
  if (envp) {
    for (int ei = 0; envp[ei] != NULL; ei++) {
      if (ayana_strcmp(envp[ei], "AYANA_NO_PATCH=1") == 0) {
        g_patch_enabled = 0u;
      } else if (ayana_strcmp(envp[ei], "AYANA_PATCH_STATS=1") == 0) {
        g_patch_stats = 1u;
      }
    }
  }
  struct ayana_thread_slot *slot0 = ayana_stacks_alloc(&ayana_g_stack_pool);
  if (!slot0) rt_die("slot0 alloc failed");
  {
    uint64_t cur_mask = 0ULL;
    if (ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, 0,
                   (long)(uintptr_t)&cur_mask, 8, 0, 0) == 0) {
      slot0->sig.virt_mask = cur_mask & ~AYANA_SIG_PROTECTED_MASK;
    }
  }

  int32_t interp_fd = -1;
  uint64_t full_win_size = ayana_align_up(win_hi - AYANA_WINDOW_BASE_64, page_size);
  long lr = 0;
  ayana_memset(&g_init_elf_info, 0, sizeof(g_init_elf_info));
  if (!restoring) {
    long elf_fd = rt_open_initial_elf(from_token, reserved_floor, argv[argi], &interp_fd);
    if (elf_fd < 0) rt_die("cannot open target ELF");
    lr = ayana_elf_load_fd((int)elf_fd, page_size,
                           AYANA_WINDOW_BASE_64, full_win_size,
                           ayana_gate, &g_elf_nrs, &g_init_elf_info);
    ayana_gate(NR_CLOSE, elf_fd, 0, 0, 0, 0, 0);
    if (lr != 0) rt_die("ELF load failed");
  }

  uint64_t at_base = 0u;
  uint64_t jump_entry = g_init_elf_info.entry;
  if (interp_fd >= 0) {
    ayana_memset(&g_init_interp_info, 0, sizeof(g_init_interp_info));
    lr = ayana_elf_load_fd((int)interp_fd, page_size,
                           AYANA_WINDOW_BASE_64, full_win_size,
                           ayana_gate, &g_elf_nrs, &g_init_interp_info);
    ayana_gate(NR_CLOSE, interp_fd, 0, 0, 0, 0, 0);
    if (lr != 0) rt_die("ELF interpreter load failed");
    at_base = g_init_interp_info.load_bias;
    jump_entry = g_init_interp_info.entry;
  }

  int32_t shstate_fd = -1;
  if (from_token && (g_init_tok.flags & AYANA_TOK_F_HAS_STATE) != 0u) {
    shstate_fd = (int32_t)(reserved_floor + AYANA_RFD_STATE);
    ayana_gate(NR_FCNTL, shstate_fd, 2 /* F_SETFD */, 1 /* FD_CLOEXEC */, 0, 0, 0);
  } else if (state_path) {
    long sfd = ayana_gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)state_path,
                          O_RDONLY_VAL | O_CLOEXEC_VAL, 0, 0, 0);
    if (sfd >= 0) {
      long rfd_s = (long)(reserved_floor + AYANA_RFD_STATE);
      if (ayana_gate(NR_DUP3, sfd, rfd_s, O_CLOEXEC_VAL, 0, 0, 0) >= 0) {
        shstate_fd = (int32_t)rfd_s;
      }
      ayana_gate(NR_CLOSE, sfd, 0, 0, 0, 0, 0);
    }
  }

  struct ayana_thread *t = &slot0->thread;
  t->ops = &g_runtime_ops;
  t->header = hdr;
  t->pub_state = pub;
  t->platform_blocked = &g_platform_blocked;
  t->dispatch_table = own_tbl;
  t->window_base = AYANA_WINDOW_BASE_64;
  t->window_size = full_win_size;
  t->sig_state = &slot0->sig;
  t->arena = &slot0->arena;
  t->page_size = (uint32_t)page_size;
  t->pid_real = (uint32_t)ayana_gate(NR_GETPID, 0, 0, 0, 0, 0, 0);
  t->pid_virt = (from_token && g_init_tok.pid_virt != 0u)
                    ? g_init_tok.pid_virt
                    : (restoring ? restore_root : (as_pid1 ? 1u : t->pid_real));
  t->tid_real = (uint32_t)ayana_gate(NR_GETTID, 0, 0, 0, 0, 0, 0);
  t->tid_virt = (t->pid_virt == 1u) ? 1u : t->tid_real;
  (void)ayana_gate(NR_PRCTL, 0x59616d61L /* PR_SET_PTRACER */, -1L /* ANY */, 0, 0, 0, 0);
  if (t->pid_virt == 1u) {
    ayana_pid_enable_subreaper(ayana_gate, NR_PRCTL);
  }

  ayana_memset(&g_init_scfg, 0, sizeof(g_init_scfg));
  g_init_scfg.pool = &g_alloc_pool;
  g_init_scfg.arena = &slot0->arena;
  g_init_scfg.brk_base = g_init_elf_info.brk_base;
  g_init_scfg.real_nofile_max = fd_ceiling;
  g_init_scfg.init_nofile_cur = from_token ? g_init_tok.rlimit_nofile_cur : init_cur;
  g_init_scfg.init_nofile_max = from_token ? g_init_tok.rlimit_nofile_max : 0u;
  g_init_scfg.gate64_lo = (uint64_t)(uintptr_t)ayana_gate_start;
  g_init_scfg.gate64_hi = (uint64_t)(uintptr_t)ayana_gate_end;
  g_init_scfg.sig_trampoline_addr = (uint64_t)(uintptr_t)ayana_sig_trampoline_entry;
  g_init_scfg.sig_return_stub_addr = (uint64_t)(uintptr_t)ayana_sig_return_stub;
  g_init_scfg.disp_targets.direct = hdr->gate_entry;
  g_init_scfg.disp_targets.desc_limit = hdr->desc_limit_entry;
  g_init_scfg.disp_targets.desc_mgmt = hdr->desc_mgmt_entry;
  g_init_scfg.disp_targets.sock_fast = hdr->sock_fast_entry;
  g_init_scfg.disp_targets.engine = hdr->engine_entry;
  g_init_scfg.disp_targets.prog_seccomp = hdr->prog_seccomp_entry;
  g_init_scfg.self_rt_path = g_init_self_path;
  g_init_scfg.vexec_path = from_token ? g_init_tok.vexec_path : argv[argi];
  g_init_scfg.root_real = g_init_root_real;
  g_init_scfg.root_kreal = g_init_root_kreal;
  g_init_scfg.chroot_prefix = from_token ? g_init_tok.chroot_prefix : "/";
  g_init_scfg.cwd_virt = from_token ? g_init_tok.cwd_virt : NULL;
  g_init_scfg.root_fd = root_fd;
  /* Android starts apps with 077: what root makes would be closed to all others. */
  if (!from_token) (void)ayana_gate(166 /* umask */, 022L, 0, 0, 0, 0, 0);
  g_init_scfg.uts_nodename = from_token ? g_init_tok.uts_nodename : g_init_hostname;
  g_init_scfg.uts_domainname = from_token ? g_init_tok.uts_domainname : "(none)";
  g_init_scfg.time_mono_off_ns = from_token ? g_init_tok.time_mono_off_ns : 0;
  g_init_scfg.time_boot_off_ns = from_token ? g_init_tok.time_boot_off_ns : 0;
  g_init_scfg.time_real_off_ns = from_token ? g_init_tok.time_real_off_ns : 0;
  g_init_scfg.real_uid = (uint32_t)ayana_gate(NR_GETUID, 0, 0, 0, 0, 0, 0);
  g_init_scfg.real_gid = (uint32_t)ayana_gate(NR_GETGID, 0, 0, 0, 0, 0, 0);
  g_init_scfg.has_tok_creds = (uint32_t)from_token;
  g_init_scfg.ruid = from_token ? g_init_tok.ruid : init_virt_uid;
  g_init_scfg.euid = from_token ? g_init_tok.euid : init_virt_uid;
  g_init_scfg.suid = from_token ? g_init_tok.suid : init_virt_uid;
  g_init_scfg.fsuid = from_token ? g_init_tok.fsuid : init_virt_uid;
  g_init_scfg.rgid = from_token ? g_init_tok.rgid : init_virt_uid;
  g_init_scfg.egid = from_token ? g_init_tok.egid : init_virt_uid;
  g_init_scfg.sgid = from_token ? g_init_tok.sgid : init_virt_uid;
  g_init_scfg.fsgid = from_token ? g_init_tok.fsgid : init_virt_uid;
  g_init_scfg.cap_eff = from_token ? g_init_tok.cap_eff : 0ULL;
  g_init_scfg.cap_prm = from_token ? g_init_tok.cap_prm : 0ULL;
  g_init_scfg.cap_inh = from_token ? g_init_tok.cap_inh : 0ULL;
  g_init_scfg.cap_bnd = from_token ? g_init_tok.cap_bnd : 0ULL;
  g_init_scfg.cap_amb = from_token ? g_init_tok.cap_amb : 0ULL;
  g_init_scfg.groups = from_token ? g_init_tok.groups : NULL;
  g_init_scfg.ngroups = from_token ? g_init_tok.ngroups : 0u;
  g_init_scfg.ppid_virt = from_token ? g_init_tok.ppid_virt : 0u;
  g_init_scfg.pgid_virt = from_token ? g_init_tok.pgid_virt : t->pid_virt;
  g_init_scfg.sid_virt = from_token ? g_init_tok.sid_virt : t->pid_virt;
  g_init_scfg.ns = from_token ? &g_init_tok.ns : NULL;
  g_init_scfg.keeper_sock_path = g_init_keeper_sock;
  g_init_scfg.keeper_sock_len = keeper_len;
  g_init_scfg.shstate_fd = shstate_fd;
  g_init_scfg.init_no_new_privs = from_token ? g_init_tok.virt_no_new_privs : 0u;
  g_init_scfg.init_dumpable = from_token ? g_init_tok.virt_dumpable : 1u;
  g_init_scfg.generation = from_token ? g_init_tok.generation : 0u;
  g_init_scfg.protect_dispatch = 1u;
  g_rt_page_size = page_size;
  g_init_scfg.patch_table = &g_patch_table;
  g_init_scfg.patch_restore_range = rt_patch_restore_range;
  g_init_scfg.stacks = &ayana_g_stack_pool;

  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &g_init_scfg);
  rt_code_range(&g_cold_src.text_start, &g_cold_src.text_end);
  g_cold_src.image_end = ayana_align_up((uint64_t)(uintptr_t)_end, page_size);
  g_cold_src.gate_svc = (uint64_t)(uintptr_t)ayana_gate_svc;
  g_cold_src.wait_svc = (uint64_t)(uintptr_t)ayana_wait_gate_svc;
  g_cold_src.stack_pool = (uint64_t)(uintptr_t)&ayana_g_stack_pool;
  g_cold_src.slot_size = sizeof(struct ayana_thread_slot);
  if (from_token) {
    hdr->cold_word = g_init_tok.cold_word;
    hdr->cold_block = g_init_tok.cold_block;
  }
  ayana_min_cold_publish(t, &g_cold_src);
  g_init_keeper_sock_len = keeper_len;
  if (shstate_fd >= 0) {
    ayana_min_attach_shstate(t, shstate_fd, page_size);
  }
  if (keeper_len > 0u && !restoring) { /* a restored process enlists as itself */
    int krc = rt_connect_and_register_keeper(slot0, from_token ? AYANA_KOP_PROC_EXEC : AYANA_KOP_PROC_FORK, 0ULL);
    if (krc < 0) rt_die("keeper initial registration failed");
    if (from_token) ayana_min_sync_vfd_cond(t);
  }
  if (!restoring) {
    ayana_min_pid_ns_enter(t);
    ayana_min_net_ns_enter(t);
  }
  uint64_t *own_tbl_rw = rt_setup_dispatch_ro_alias(
      own_tbl, (uint64_t *)(uintptr_t)AYANA_DISPATCH_RW_ADDR_64, page_size, NULL);
  ayana_min_set_disp_rw(t, own_tbl_rw);
  ayana_dispatch_fill(own_tbl_rw ? own_tbl_rw : own_tbl, t->cond_flags,
                      &g_platform_blocked, &g_init_scfg.disp_targets);
  ayana_dispatch_fill_doorbell(bell_tbl, hdr->doorbell_entry);
  if (!own_tbl_rw) {
    ayana_gate(NR_MPROTECT, (long)(uintptr_t)own_tbl, (long)page_size, PROT_READ_V, 0, 0, 0);
  }
  ayana_gate(NR_MPROTECT, (long)(uintptr_t)bell_tbl, (long)page_size, PROT_READ_V, 0, 0, 0);

  int need_filter = !(from_token && (g_init_tok.flags & AYANA_TOK_F_FILTER_INSTALLED) != 0u);
  if (restoring) {
    ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, 0, (long)(uintptr_t)&g_cold_start_mask, 8, 0, 0);
  }
  rt_install_signals_and_seccomp(slot0, from_token, need_filter);
  if (restoring) {
    g_cold_env.ctx = slot0;
    ayana_cold_switch_stack((slot0->rt_stack_top - 0x2000ULL) & ~15ULL, rt_cold_main, &g_cold_env);
  }

  uint64_t vec_bytes = 65536u;
  void *stack_slot = (void *)(uintptr_t)(((uint64_t)(uintptr_t)orig_sp - 16384u - vec_bytes) & ~15ULL);
  int set_sec = (from_token && (g_init_tok.flags & AYANA_TOK_F_SET_SECURE) != 0u) ? 1 : 0;
  uint64_t ids[4];
  ayana_min_program_ids(&slot0->thread, ids);
  for (uint64_t *a = auxv; a[0] != AT_NULL_TAG; a += 2) {
    if (a[0] >= 11u && a[0] <= 14u) a[1] = ids[a[0] - 11u]; /* AT_UID, AT_EUID, AT_GID, AT_EGID */
  }
  void *new_sp = ayana_elf_build_stack(stack_slot, vec_bytes,
                                       argc - argi, argv + argi, envp, auxv,
                                       &g_init_elf_info, at_base, set_sec, 1);
  if (!new_sp) rt_die("initial stack build failed");

  if (__atomic_load_n(&hdr->debug_active, __ATOMIC_ACQUIRE) != 0ULL) {
    (void)ayana_gate(NR_GETPID, (long)AYANA_KEEPER_SIG_MAGIC, 0, 0, 0, 0, 0);
  }
  ayana_jump_to_program(new_sp, (void *)(uintptr_t)jump_entry);
}
