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
extern long ayana_clone_thread_gate(uint64_t flags, void *child_boot_sp, void *ptid,
                                    void *tls, void *ctid, struct ayana_thread_slot *child_slot);
extern void __attribute__((noreturn)) ayana_thread_exit_on_user_stack(
    long code, uint64_t user_sp, struct ayana_stack_pool *pool, struct ayana_thread_slot *slot);



#define NR_DUP3           24
#define NR_FCNTL          25
#define NR_GETCWD         17
#define NR_CHDIR          49
#define NR_FTRUNCATE      46
#define NR_OPENAT         56
#define NR_CLOSE          57
#define NR_READ           63
#define NR_WRITE          64
#define NR_PREAD64        67
#define NR_READLINKAT     78
#define NR_EXIT           93
#define NR_EXIT_GROUP     94
#define NR_TGKILL         131
#define NR_SIGALTSTACK    132
#define NR_RT_SIGACTION   134
#define NR_RT_SIGPROCMASK 135
#define NR_PRCTL          167
#define NR_SOCKET         198
#define NR_CONNECT        203
#define NR_SENDTO         206
#define NR_RECVFROM       207
#define NR_GETPID         172
#define NR_GETUID         174
#define NR_GETGID         176
#define NR_GETTID         178
#define NR_MUNMAP         215
#define NR_CLONE          220
#define NR_MMAP           222
#define NR_MADVISE        233
#define MADV_DONTNEED_VAL 4L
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
#define NR_STATX               291
#define NR_MREMAP              216
#define NR_MPROTECT       226
#define NR_PRLIMIT64      261
#define NR_SECCOMP        277
#define NR_MEMFD_CREATE   279

#define CLONE_VM_BIT      0x00000100ULL
#define CLONE_VFORK_BIT   0x00004000ULL
#define E_AGAIN           11L
#define AYANA_FD_CEILING_CAP 65536ULL

#define AT_FDCWD_VAL       -100L
#define O_RDONLY_VAL       0L
#define O_DIRECTORY_VAL    040000L
#define O_NOFOLLOW_VAL        0100000L
#define O_CLOEXEC_VAL      02000000L
#define O_PATH_VAL         010000000L
#define NR_GETCWD          17
#define NR_OPENAT2         437
#define AT_PAGESZ_TAG      6ULL
#define AT_NULL_TAG        0ULL
#define PR_SET_NNP         38L
#define SECCOMP_SET_FILTER 1L
#define RLIMIT_NOFILE_ID   7L
#define E_INTR             4L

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
static struct ayana_patch_table g_patch_table;
static uint32_t g_patch_page_lock = 0u;
static uint32_t g_cache_io_lock = 0u;
static uint32_t g_patch_enabled = 1u;
static uint32_t g_patch_stats = 0u;
static uint32_t g_sig_drop_logged = 0u;
static uint64_t g_rt_page_size = 4096ULL;
static char     g_maps_buf[8192];
static char     g_vma_path[4096];
static uint8_t  g_vma_statx[256];
static uint64_t g_restore_pcs[64];
static uint64_t g_prepatch_offs[1024];
static uint64_t g_prepatched_vmas[128];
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

static __attribute__((noinline))
int rt_connect_and_register_keeper(struct ayana_thread_slot *slot, uint32_t op,
                                   uint64_t reserve_tok) {
  if (!slot || g_init_keeper_sock_len == 0u) return 0;
  struct ayana_keeper_syscalls knrs = {
      NR_SOCKET, NR_CONNECT, NR_SENDTO, NR_RECVFROM, NR_CLOSE,
  };
  long crc = ayana_keeper_conn_connect(&slot->keeper, g_init_keeper_sock, g_init_keeper_sock_len,
                                       ayana_gate, &knrs);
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
    ayana_memset(&req, 0, sizeof(req));
    ayana_memset(&rep, 0, sizeof(rep));
    req.op = op;
    req.pid_real = slot->thread.pid_real;
    req.tid_real = slot->thread.tid_real;
    req.pid_virt = slot->thread.pid_virt;
    req.arg1 = reserve_tok;
    long rrc = ayana_keeper_conn_rpc(&slot->keeper, &req, &rep, ayana_gate, &knrs);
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
struct rt_vma_info {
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

static inline void rt_patch_lock(void) {
  while (__atomic_exchange_n(&g_patch_page_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
    __asm__ volatile("yield" ::: "memory");
  }
}

static inline void rt_patch_unlock(void) {
  __atomic_store_n(&g_patch_page_lock, 0u, __ATOMIC_RELEASE);
}

static inline void rt_cache_io_lock(void) {
  while (__atomic_exchange_n(&g_cache_io_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
    __asm__ volatile("yield" ::: "memory");
  }
}

static inline void rt_cache_io_unlock(void) {
  __atomic_store_n(&g_cache_io_lock, 0u, __ATOMIC_RELEASE);
}

static const char *parse_hex_u64(const char *p, uint64_t *out) {
  uint64_t v = 0ULL;
  int any = 0;
  while (*p) {
    uint64_t d;
    if (*p >= '0' && *p <= '9') d = (uint64_t)(*p - '0');
    else if (*p >= 'a' && *p <= 'f') d = (uint64_t)(*p - 'a' + 10);
    else if (*p >= 'A' && *p <= 'F') d = (uint64_t)(*p - 'A' + 10);
    else break;
    v = (v << 4) | d;
    p++;
    any = 1;
  }
  if (!any) return NULL;
  *out = v;
  return p;
}

static const char *parse_dec_u64(const char *p, uint64_t *out) {
  uint64_t v = 0ULL;
  int any = 0;
  while (*p >= '0' && *p <= '9') {
    v = v * 10ULL + (uint64_t)(*p - '0');
    p++;
    any = 1;
  }
  if (!any) return NULL;
  *out = v;
  return p;
}

/* Parse /proc/self/maps line-by-line into static g_maps_buf (caller holds rt_patch_lock)
 * and statx the backing library file to obtain real (stx_size, stx_ctime.tv_sec). */
static __attribute__((noinline))
int rt_lookup_vma_locked(uint64_t addr, struct rt_vma_info *out) {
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
      if (nl == fill && rn > 0) break; /* incomplete line, read more */
      g_maps_buf[nl] = '\0';
      const char *ln = g_maps_buf + pos;
      uint64_t lo = 0, hi = 0, foff = 0, dmaj = 0, dmin = 0, ino = 0;
      const char *q = parse_hex_u64(ln, &lo);
      if (q && *q == '-') q = parse_hex_u64(q + 1, &hi);
      if (q && *q == ' ' && addr >= lo && addr < hi) {
        q++;
        int is_w = (q[0] && q[1] == 'w') ? 1 : 0;
        int is_x = (q[0] && q[1] && q[2] == 'x') ? 1 : 0;
        while (*q && *q != ' ') q++;
        if (*q == ' ') q = parse_hex_u64(q + 1, &foff);
        if (q && *q == ' ') q = parse_hex_u64(q + 1, &dmaj);
        if (q && *q == ':') q = parse_hex_u64(q + 1, &dmin);
        if (q && *q == ' ') q = parse_dec_u64(q + 1, &ino);
        while (q && *q == ' ') q++;
        int is_file = (ino != 0ULL && q && q[0] == '/') ? 1 : 0;
        out->start = lo;
        out->end = hi;
        out->file_off = foff;
        out->ino = ino;
        out->file_size = 0ULL;
        out->ctime_sec = 0ULL;
        out->dev_maj = (uint32_t)dmaj;
        out->dev_min = (uint32_t)dmin;
        out->is_exec = is_x;
        out->is_write = is_w;
        out->is_file_backed = is_file;
        out->cache_valid = 0u;
        if (is_file) {
          size_t plen = ayana_strnlen(q, sizeof(g_vma_path));
          if (plen >= sizeof(g_vma_path)) {
            __atomic_fetch_add(&g_patch_table.overflow_paths, 1u, __ATOMIC_RELAXED);
            if ((__atomic_fetch_or(&g_patch_table.overflow_logged, 1u, __ATOMIC_ACQ_REL) & 1u) == 0u) {
              rt_write_err("ayana-rt: VMA path exceeds 4096 bytes\n");
            }
            g_vma_path[0] = '\0';
          } else {
            ayana_memcpy(g_vma_path, q, plen);
            g_vma_path[plen] = '\0';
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

  /* Validate live backing library file via statx(STATX_BASIC_STATS=0x7ff) to
   * detect deleted/replaced binaries and bind cache files to real (size, ctime). */
  if (found && out->is_file_backed && g_vma_path[0] == '/') {
    size_t plen = ayana_strlen(g_vma_path);
    int deleted = (plen >= 10u && ayana_strcmp(g_vma_path + plen - 10u, " (deleted)") == 0);
    if (!deleted) {
      ayana_memset(g_vma_statx, 0, sizeof(g_vma_statx));
      if (ayana_gate(NR_STATX, AT_FDCWD_VAL, (long)(uintptr_t)g_vma_path,
                     0L, 0x7ffL, (long)(uintptr_t)g_vma_statx, 0) == 0) {
        uint64_t stx_ino = 0ULL, stx_sz = 0ULL;
        int64_t stx_ct = 0LL;
        ayana_memcpy(&stx_ino, g_vma_statx + 32u, 8u);  /* stx_ino */
        ayana_memcpy(&stx_sz,  g_vma_statx + 40u, 8u);  /* stx_size */
        ayana_memcpy(&stx_ct,  g_vma_statx + 96u, 8u);  /* stx_ctime.tv_sec */
        if (stx_ino == out->ino && stx_sz > 0ULL) {
          out->file_size = stx_sz;
          out->ctime_sec = (uint64_t)stx_ct;
          out->cache_valid = 1u;
        }
      }
    }
  }
  return found;
}

/* Allocate a 64 KB anonymous stub block within +/-64 MB of [vma_lo, vma_hi)
 * using MAP_FIXED_NOREPLACE so no existing mapping is ever disturbed. */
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

/* Atomically replace one executable page at `page_addr` with a patched copy
 * (strict W^X: mmap RW -> copy & patch -> mprotect RX -> D-cache clean ->
 * mremap MREMAP_FIXED -> I-cache invalidate). Returns 0 on success. */
static __attribute__((noinline))
int rt_atomic_patch_page(uint64_t page_addr, uint64_t page_size,
                         uint64_t page_off, const void *patch_bytes, uint32_t patch_len) {
  if (page_off + patch_len > page_size) return -22;
  long tmp = ayana_gate(NR_MMAP, 0L, (long)page_size,
                        PROT_READ_V | PROT_WRITE_V,
                        MAP_PRIVATE_V | MAP_ANONYMOUS_V, -1L, 0L);
  if (tmp < 0 && tmp >= -4095L) return (int)tmp;

  if (ayana_uaccess_copy_from_user((void *)(uintptr_t)tmp,
                                   (const void *)(uintptr_t)page_addr,
                                   page_size) != 0) {
    ayana_gate(NR_MUNMAP, tmp, (long)page_size, 0, 0, 0, 0);
    return -14;
  }
  ayana_memcpy((uint8_t *)(uintptr_t)tmp + page_off, patch_bytes, patch_len);
  ayana_dcache_clean_pou((const void *)(uintptr_t)tmp, page_size);

  if (ayana_gate(NR_MPROTECT, tmp, (long)page_size, PROT_READ_V | PROT_EXEC_V, 0, 0, 0) != 0) {
    ayana_gate(NR_MUNMAP, tmp, (long)page_size, 0, 0, 0, 0);
    return -13;
  }
  long mr = ayana_gate(NR_MREMAP, tmp, (long)page_size, (long)page_size,
                       MREMAP_MAYMOVE_V | MREMAP_FIXED_V, (long)page_addr, 0L);
  if ((uint64_t)mr != page_addr) {
    ayana_gate(NR_MUNMAP, tmp, (long)page_size, 0, 0, 0, 0);
    return -12;
  }
  ayana_icache_inv_pou((const void *)(uintptr_t)page_addr, page_size);
  return 0;
}

/* Restore original `svc #0` instructions at every active patched site in
 * [addr, addr + len) before guest mremap/mprotect modifies or moves those pages.
 * Returns 0 on success or -12 (-ENOMEM) if any site could not be restored. */
static __attribute__((noinline))
int rt_patch_restore_range(uint64_t addr, uint64_t len) {
  if (len == 0ULL) return 0;
  uint64_t lo = ayana_strip_tag(addr);
  uint64_t hi = lo + len;
  if (hi < lo) hi = ~0ULL;
  uint64_t ps = g_rt_page_size ? g_rt_page_size : 4096ULL;
  uint32_t svc_word = AYANA_AARCH64_SVC0_INSN;

  rt_patch_lock();
  for (;;) {
    uint32_t n = ayana_patch_collect_sites_in_range(&g_patch_table, lo, hi - lo,
                                                    g_restore_pcs, 64u);
    if (n == 0u) break;
    for (uint32_t i = 0u; i < n; i++) {
      uint64_t spc = g_restore_pcs[i];
      uint64_t cpage = spc & ~(ps - 1ULL);
      if (rt_atomic_patch_page(cpage, ps, spc - cpage, &svc_word, 4u) != 0) {
        rt_patch_unlock();
        return -12;
      }
    }
    ayana_patch_untrack_range(&g_patch_table, lo, hi - lo);
    if (n < 64u) break;
  }
  uint32_t vn = g_prepatched_vma_cnt;
  if (vn > 128u) vn = 128u;
  for (uint32_t i = 0u; i < vn; i++) {
    if (g_prepatched_vmas[i] >= lo && g_prepatched_vmas[i] < hi) {
      g_prepatched_vmas[i] = 0ULL;
    }
  }
  rt_patch_unlock();
  return 0;
}

struct rt_cache_file_hdr {
  uint32_t magic;      /* "AYCC" 0x41594343 */
  uint32_t version;    /* 1 */
  uint64_t dev;
  uint64_t ino;
  uint64_t size;
  uint64_t ctime_sec;
  uint32_t site_count;
  uint32_t pad;
};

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

/* Step 8c: Batch pre-patch cached `svc #0` sites for a newly encountered VMA
 * from `<root_real>/.ayana/cache/<dev>_<ino>_<file_size>_<ctime_sec>.sites`.
 * Performs all cache file I/O under g_cache_io_lock (OUTSIDE rt_patch_lock) so
 * sibling threads patching live sites never wait on disk I/O. */
static __attribute__((noinline))
void rt_prepatch_vma_from_cache(struct ayana_thread *t, const struct rt_vma_info *vma, uint64_t ps) {
  if (!t || !vma || !vma->cache_valid || g_init_root_real[0] == '\0') return;
  uint64_t dev = ((uint64_t)vma->dev_maj << 8) | (uint64_t)vma->dev_min;
  uint64_t vlen = vma->end - vma->start;

  rt_patch_lock();
  uint32_t vn = (g_prepatched_vma_cnt > 128u) ? 128u : g_prepatched_vma_cnt;
  for (uint32_t i = 0u; i < vn; i++) {
    if (g_prepatched_vmas[i] == vma->start) {
      rt_patch_unlock();
      return;
    }
  }
  uint32_t vidx = g_prepatched_vma_next % 128u;
  g_prepatched_vmas[vidx] = vma->start;
  g_prepatched_vma_next = (vidx + 1u) % 128u;
  if (g_prepatched_vma_cnt < 128u) g_prepatched_vma_cnt++;
  rt_patch_unlock();

  /* Lock order: ALWAYS g_cache_io_lock before rt_patch_lock (never reversed). */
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

  struct rt_cache_file_hdr ch;
  long hr = ayana_gate(NR_READ, fd, (long)(uintptr_t)&ch, (long)sizeof(ch), 0, 0, 0);
  if (hr != (long)sizeof(ch) || ch.magic != 0x41594343u || ch.version != 1u ||
      ch.dev != dev || ch.ino != vma->ino ||
      ch.size != vma->file_size || ch.ctime_sec != vma->ctime_sec ||
      ch.site_count == 0u) {
    ayana_gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
    rt_cache_io_unlock();
    return;
  }
  uint32_t cnt = (ch.site_count > 1024u) ? 1024u : ch.site_count;
  long sr = ayana_gate(NR_READ, fd, (long)(uintptr_t)g_prepatch_offs,
                       (long)(cnt * sizeof(uint64_t)), 0, 0, 0);
  ayana_gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
  if (sr <= 0) {
    rt_cache_io_unlock();
    return;
  }

  uint32_t got = (uint32_t)((size_t)sr / sizeof(uint64_t));
  rt_patch_lock();
  for (uint32_t i = 0u; i < got; i++) {
    uint64_t soff = g_prepatch_offs[i];
    if (soff < vma->file_off || (soff & 3ULL) != 0ULL) continue;
    uint64_t delta = soff - vma->file_off;
    if (delta + 4ULL > vlen) continue;
    uint64_t spc = vma->start + delta;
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
    uint64_t stub_page = stub_pc & ~(ps - 1ULL);
    if (rt_atomic_patch_page(stub_page, ps, stub_pc - stub_page,
                             stub_insns, AYANA_PATCH_STUB_BYTES) != 0) continue;
    uint64_t cpage = spc & ~(ps - 1ULL);
    if (rt_atomic_patch_page(cpage, ps, spc - cpage, &br_insn, 4u) == 0) {
      ayana_patch_record_page(&g_patch_table, cpage, vma->start, vma->end,
                              vma->file_off, vma->ino, vma->dev_maj, vma->dev_min,
                              vma->file_size, vma->ctime_sec, vma->cache_valid);
      __atomic_fetch_add(&g_patch_table.patched_live, 1u, __ATOMIC_RELEASE);
      __atomic_fetch_add(&g_patch_table.prepatched_live, 1u, __ATOMIC_RELEASE);
    }
  }
  rt_patch_unlock();
  rt_cache_io_unlock();
}

static __attribute__((noinline))
uint64_t rt_stub_unpatch_and_make_retry(struct ayana_thread *t, uint64_t stub_ret_pc) {
  uint64_t retry_site = 0ULL;
  if (!ayana_patch_stub_to_site(&g_patch_table, stub_ret_pc - 4ULL, &retry_site, NULL)) {
    return 0ULL;
  }
  uint64_t ps = t->page_size ? (uint64_t)t->page_size : 4096ULL;
  uint32_t svc_word = AYANA_AARCH64_SVC0_INSN;
  uint64_t code_page = retry_site & ~(ps - 1ULL);
  uint64_t retry_pc = 0ULL;
  uint32_t retry_insns[AYANA_PATCH_STUB_INSNS];
  rt_patch_lock();
  int urc = rt_atomic_patch_page(code_page, ps, retry_site - code_page, &svc_word, 4u);
  ayana_patch_mark_unpatchable(&g_patch_table, retry_site);
  int rrc = -1;
  if (urc == 0 &&
      ayana_patch_alloc_retry_tail(&g_patch_table, retry_site, &retry_pc, retry_insns) == 0) {
    uint64_t rpage = retry_pc & ~(ps - 1ULL);
    rrc = rt_atomic_patch_page(rpage, ps, retry_pc - rpage, retry_insns, AYANA_PATCH_STUB_BYTES);
    if (rrc != 0) {
      ayana_patch_rollback_last_slot(&g_patch_table, retry_pc);
    }
  }
  rt_patch_unlock();
  return (urc == 0 && rrc == 0) ? retry_pc : 0ULL;
}

static __attribute__((noinline))
void rt_report_learned_site(struct ayana_thread_slot *slot, uint64_t dev,
                            uint64_t ino, uint64_t file_size, uint64_t ctime_sec,
                            uint64_t file_off) {
  if (!slot || slot->keeper.fd < 0) return;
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
  struct rt_vma_info vma;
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

  /* 1. Atomically install the 64-byte stub into its stub block page. */
  uint64_t stub_page = stub_pc & ~(ps - 1ULL);
  if (rt_atomic_patch_page(stub_page, ps, stub_pc - stub_page,
                           stub_insns, AYANA_PATCH_STUB_BYTES) != 0) {
    ayana_patch_mark_unpatchable(&g_patch_table, site_pc);
    rt_patch_unlock();
    return;
  }

  /* 2. Atomically replace `svc #0` at `site_pc` with `b <stub_pc>`. */
  int patched_ok = 0;
  if (rt_atomic_patch_page(code_page, ps, site_pc - code_page, &br_insn, 4u) == 0) {
    if (!from_cache) {
      ayana_patch_record_page(&g_patch_table, code_page, vma.start, vma.end,
                              vma.file_off, vma.ino, vma.dev_maj, vma.dev_min,
                              vma.file_size, vma.ctime_sec, vma.cache_valid);
    }
    __atomic_fetch_add(&g_patch_table.patched_live, 1u, __ATOMIC_RELEASE);
    patched_ok = 1;
  } else {
    ayana_patch_mark_unpatchable(&g_patch_table, site_pc);
  }
  rt_patch_unlock();

  /* Report learned offset to keeper and pre-patch cached sites outside rt_patch_lock. */
  if (patched_ok && !from_cache && vma.cache_valid) {
    rt_prepatch_vma_from_cache(t, &vma, ps);
  }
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

/* SIGSEGV / SIGBUS handler on the 128 KB signal/runtime stack. */
__attribute__((used))
void ayana_sigfault_c(int sig, siginfo_t *si, void *uctx_v, struct ayana_thread_slot *slot) {
  ucontext_t *uc = (ucontext_t *)uctx_v;
  uint64_t pc = (uint64_t)uc->uc_mcontext.pc;
  if (ayana_uaccess_recover(&pc)) {
    uc->uc_mcontext.pc = pc;
    return;
  }

  /* Broken guest sp faulting inside a 64-byte patched stub BEFORE blr (4.8):
   * only offsets 0x00, 0x04, 0x08 (`sub sp,#160`, `stp x16,x17`, `str x30`)
   * precede register modification and syscall execution. Restore `svc #0` and
   * resume at `site_pc`; never roll back post-blr faults (offsets >= 0x0c). */
  uint64_t fault_site = 0ULL;
  int fault_retired = 0;
  if (sig == AYANA_SIGSEGV &&
      ayana_patch_stub_to_site(&g_patch_table, pc, &fault_site, &fault_retired)) {
    uint64_t stub_off = pc & (AYANA_PATCH_STUB_BYTES - 1ULL);
    if (stub_off < 0x0cULL) {
      uint64_t ps = slot->thread.page_size ? (uint64_t)slot->thread.page_size : 4096ULL;
      uint32_t svc_word = AYANA_AARCH64_SVC0_INSN;
      uint64_t code_page = fault_site & ~(ps - 1ULL);
      if (stub_off >= 4ULL) {
        uc->uc_mcontext.sp += AYANA_PATCH_STUB_FRAME_SZ;
      }
      rt_patch_lock();
      (void)rt_atomic_patch_page(code_page, ps, fault_site - code_page, &svc_word, 4u);
      ayana_patch_mark_unpatchable(&g_patch_table, fault_site);
      rt_patch_unlock();
      uc->uc_mcontext.pc = fault_site;
      return;
    }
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
    if (dr == 1) return;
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
void ayana_sig_trampoline_c(int sig, siginfo_t *si, void *uctx_v, struct ayana_thread_slot *slot) {
  ucontext_t *uc = (ucontext_t *)uctx_v;
  struct ayana_thread *t = &slot->thread;

  /* Defer asynchronous signals arriving while inside the runtime -- including
   * the SIGSYS/SIGFAULT entry prologues before in_runtime=1 and return stub. */
  if (ayana_sig_should_defer(t, &slot->sig,
                             (uint64_t)uc->uc_mcontext.pc,
                             (uint64_t)uc->uc_mcontext.sp)) {
    if (ayana_sig_defer_push(&slot->sig, t->header, sig, (const struct ayana_siginfo_raw *)si) < 0) {
      if (__atomic_exchange_n(&g_sig_drop_logged, 1u, __ATOMIC_ACQ_REL) == 0u) {
        rt_write_err("ayana-rt: deferred RT signal queue full (-EAGAIN)\n");
      }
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


/*
 * First C code executed by a newly cloned thread or vfork child on its own
 * 128 KB runtime stack (4.3, 4.8, B6, B21). Returns child_entry_frame so
 * ayana_thread_child_trampoline enters ayana_sigreturn_gate directly.
 */
__attribute__((used))
uint64_t ayana_thread_child_start(struct ayana_thread_slot *slot) {
  struct ayana_thread *t = &slot->thread;
  t->tid_real = (uint32_t)ayana_gate(NR_GETTID, 0, 0, 0, 0, 0, 0);
  t->tid_virt = t->tid_real;
  t->keeper_conn = NULL;
  if (!t->is_vfork_child && g_init_keeper_sock_len > 0u) {
    (void)rt_connect_and_register_keeper(slot, 0u, 0ULL);
  }
  if (t->is_vfork_child) {
    t->pid_real = (uint32_t)ayana_gate(NR_GETPID, 0, 0, 0, 0, 0, 0);
    t->pid_virt = t->pid_real;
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

static __attribute__((noinline))
long rt_handle_clone(struct ayana_thread_slot *slot, ucontext_t *uc, const long args[6]) {
  struct ayana_thread *t = &slot->thread;
  uint64_t flags = (uint64_t)args[0];

  /* Case A: Thread creation (CLONE_VM) or vfork (CLONE_VM | CLONE_VFORK). */
  if ((flags & CLONE_VM_BIT) != 0ULL) {
    struct ayana_thread_slot *cslot = ayana_stacks_alloc(&ayana_g_stack_pool);
    if (!cslot) return -E_AGAIN;

    int is_vfork = ((flags & CLONE_VFORK_BIT) != 0ULL) ? 1 : 0;
    cslot->keeper_rfd = -1;
    if (!is_vfork && g_init_keeper_sock_len > 0u) {
      int32_t rfd = ayana_rfd_pool_alloc(&g_rfd_pool);
      if (rfd < 0) {
        ayana_stacks_free(&ayana_g_stack_pool, cslot);
        return -E_AGAIN;
      }
      cslot->keeper_rfd = rfd;
    }
    cslot->thread = *t;
    cslot->thread.sig_state = &cslot->sig;
    cslot->thread.arena = &cslot->arena;
    cslot->thread.lock_depth = 0u;
    cslot->thread.is_vfork_child = (uint32_t)is_vfork;
    if (is_vfork) ayana_min_init_vfork_shadow(t, &cslot->thread.vfork);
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
    if (r > 0 && is_vfork) {
      ayana_min_record_child(t, (uint32_t)r);
    }
    if (r < 0 || is_vfork) {
      /* On CLONE_VFORK the kernel wakes the parent only after the child has
       * exec'd or exited, so reclaiming cslot here is leak-free and race-free. */
      if (cslot->keeper_rfd >= 0) {
        ayana_rfd_pool_free(&g_rfd_pool, cslot->keeper_rfd);
        cslot->keeper_rfd = -1;
      }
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
  long r = t->ops->gate(NR_CLONE, args[0], 0, args[2], args[3], args[4], 0);
  if (r < 0) {
    if (reserve_tok != 0ULL) rt_keeper_release_proc(slot, reserve_tok);
  } else if (r > 0) {
    ayana_min_record_child(t, (uint32_t)r);
  } else if (r == 0) {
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
    __atomic_store_n(&g_patch_page_lock, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cache_io_lock, 0u, __ATOMIC_RELEASE);
    if (t->dispatch_table) {
      uint64_t ps = t->page_size ? (uint64_t)t->page_size : 4096ULL;
      uint64_t *child_rw = rt_setup_dispatch_ro_alias(
          t->dispatch_table, (uint64_t *)(uintptr_t)AYANA_DISPATCH_RW_ADDR_64,
          ps, t->dispatch_table);
      ayana_min_set_disp_rw(t, child_rw);
    }
    if (g_init_keeper_sock_len > 0u) {
      int krc = rt_connect_and_register_keeper(slot, AYANA_KOP_PROC_FORK, reserve_tok);
      if (krc < 0) rt_die("keeper fork registration failed");
    }
    slot->sig.deferred_head = 0u;
    slot->sig.deferred_tail = 0u;
    slot->sig.deferred_count = 0u;
    slot->sig.has_saved_mask = 0u;
    __atomic_store_n(&t->header->pending_exit_work, 0ULL, __ATOMIC_RELEASE);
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
  while (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) != 0ULL) {
    struct ayana_deferred_sig def;
    if (!tbl || !ayana_sig_defer_pop_unblocked(&slot->sig, t->header, &def)) break;
    if (ret == -E_INTR && is_syscall_restartable(nr) &&
        (tbl->actions[def.sig - 1].flags & AYANA_SA_RESTART) != 0ULL) {
      uc->uc_mcontext.regs[0] = (uint64_t)arg0;
      uc->uc_mcontext.pc = (uint64_t)site;
    }
    int dr = ayana_sig_deliver_aarch64(t, tbl, &slot->sig, slot, def.sig,
                                       &def.info, uc, stub_addr, NR_RT_SIGACTION);
    if (dr == 1) return 1;
    if (dr == -2) rt_die_signal(AYANA_SIGSEGV);
    if (dr < 0) rt_die_signal(def.sig);
  }
  return 0;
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
  }
  __atomic_fetch_and(&t->header->pending_exit_work, ~AYANA_EXIT_DOORBELL, __ATOMIC_RELEASE);
}

/* C entry reached from ayana_stub_c_trampoline on the thread's 128 KB runtime
 * stack (execution-model 4.8). Masks async signals across runtime execution,
 * enforces guest seccomp on all entries when active, and re-verifies policy
 * before any raw gate call. */
long ayana_stub_dispatch_c(struct ayana_thread_slot *slot, long nr, long *args6,
                           uint64_t stub_ret_pc, uint64_t kind, uint64_t orig_user_sp) {
  if (!slot) return -38L;
  struct ayana_thread *t = &slot->thread;

  int mask_async = (t->pub_state &&
                    __atomic_load_n(&t->pub_state->sig_caught, __ATOMIC_ACQUIRE) != 0ULL) ? 1 : 0;
  if (mask_async) {
    uint64_t blk_async = ~AYANA_SIG_PROTECTED_MASK;
    ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, (long)(uintptr_t)&blk_async, 0, 8, 0, 0);
  }
  __atomic_store_n(&slot->sig.in_runtime, 1u, __ATOMIC_RELEASE);
  t->user_sp = orig_user_sp;
  if (g_patch_stats) {
    __atomic_fetch_add(&g_patch_table.stub_calls, 1ULL, __ATOMIC_RELAXED);
  }

  /* Shared syscall() wrapper safety: if a patched site later issues a trap-only
   * syscall (clone/clone3/exit/rt_sigreturn/execve/sig*), restore `svc #0` at
   * site_pc, mark it permanently unpatchable, emit a 5-insn retry tail in the
   * stub block that restores guest x16/x17/x30 + sp (+160 B) and executes direct
   * `b <site_pc>`, and bounce to that tail via ret x17 -> ZERO registers lost. */
  if (!ayana_patch_can_patch_nr(nr)) {
    uint64_t retry_pc = rt_stub_unpatch_and_make_retry(t, stub_ret_pc);
    if (retry_pc != 0ULL) {
      slot->saved_ret_pc = retry_pc;
      __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
      if (mask_async) {
        uint64_t restore_mask = slot->sig.virt_mask & ~AYANA_SIG_PROTECTED_MASK;
        ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, (long)(uintptr_t)&restore_mask, 0, 8, 0, 0);
      }
      return 0;
    }
    if (nr == NR_CLONE || nr == 435 /* clone3 */) {
      __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
      if (mask_async) {
        uint64_t restore_mask = slot->sig.virt_mask & ~AYANA_SIG_PROTECTED_MASK;
        ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, (long)(uintptr_t)&restore_mask, 0, 8, 0, 0);
      }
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
      ret = t->ops->gate(nr, args[0], args[1], args[2], args[3], args[4], args[5]);
    } else {
      ret = ayana_engine_syscall(t, nr, args, (unsigned long)stub_ret_pc);
    }
  }

  __atomic_store_n(&slot->sig.in_runtime, 0u, __ATOMIC_RELEASE);
  if (mask_async) {
    uint64_t restore_mask = slot->sig.virt_mask & ~AYANA_SIG_PROTECTED_MASK;
    ayana_gate(NR_RT_SIGPROCMASK, AYANA_SIG_SETMASK, (long)(uintptr_t)&restore_mask, 0, 8, 0, 0);
  }
  return ret;
}

void ayana_sigsys_c(int sig, siginfo_t *si, void *uctx_v, struct ayana_thread_slot *slot) {
  (void)sig;
  ucontext_t *uc = (ucontext_t *)uctx_v;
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

  __atomic_store_n(&slot->sig.in_runtime, 1u, __ATOMIC_RELEASE);
  t->user_sp = (uint64_t)uc->uc_mcontext.sp;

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
    } else {
      /* ALLOW / LOG: continue to base dispatch route. */
      enum ayana_dispatch_kind base_k = ayana_dispatch_base_route(
          (uint32_t)nr, t->cond_flags, t->platform_blocked);
      target = (base_k == AYANA_DISP_DIRECT) ? t->header->gate_entry : t->header->engine_entry;
    }
  }

  if (ran_syscall) {
    if (nr == NR_EXIT_GROUP) {
      rt_log_patch_stats_if_enabled();
    }
    if (nr == NR_CLONE) {
      ret = rt_handle_clone(slot, uc, args);
    } else if (nr == NR_EXIT && !t->is_vfork_child && t->tid_real != t->pid_real) {
      ayana_keeper_conn_close(&slot->keeper, t->ops->gate, NR_CLOSE);
      if (slot->keeper_rfd >= 0) {
        ayana_rfd_pool_free(&g_rfd_pool, slot->keeper_rfd);
        slot->keeper_rfd = -1;
      }
      ayana_thread_exit_on_user_stack(args[0], (uint64_t)uc->uc_mcontext.sp, &ayana_g_stack_pool, slot);
    } else if (target == t->header->gate_entry &&
               ayana_dispatch_base_route((uint32_t)nr, t->cond_flags, t->platform_blocked) ==
                   AYANA_DISP_DIRECT) {
      ret = t->ops->gate(nr, args[0], args[1], args[2], args[3], args[4], args[5]);
    } else {
      ret = ayana_engine_syscall(t, nr, args, site);
    }
  }
  uc->uc_mcontext.regs[0] = (uint64_t)ret;

  /* Step 8b: live learned patching of eligible `svc #0` sites (4.8). */
  if (ran_syscall) {
    rt_try_learn_and_patch_site(slot, nr, (uint64_t)site);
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
  int entered_handler = 0;
  if (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) != 0ULL) {
    entered_handler = rt_deliver_deferred_on_exit(slot, tbl, uc, nr, ret, args[0], site, stub_addr);
  }
  if (!entered_handler) {
    if (slot->sig.has_saved_mask != 0u) {
      ayana_sig_finish_saved_mask(t, &slot->sig);
    }
    uint64_t real_mask = slot->sig.virt_mask & ~AYANA_SIG_PROTECTED_MASK;
    ayana_memcpy(&uc->uc_sigmask, &real_mask, sizeof(real_mask));
  }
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

static __attribute__((noinline)) void rt_install_signals_and_seccomp(struct ayana_thread_slot *slot0, int install_filter) {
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
  sa.flags = AYANA_SA_SIGINFO | AYANA_SA_ONSTACK | AYANA_SA_NODEFER;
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

  ayana_sig_sync_inherited_ign(&slot0->thread, ayana_min_get_sig_table(&slot0->thread), NR_RT_SIGACTION);

  if (!install_filter) return;

  ayana_memset(&g_init_fcfg, 0, sizeof(g_init_fcfg));
  g_init_fcfg.gate64_lo = (uint64_t)(uintptr_t)ayana_gate_start;
  g_init_fcfg.gate64_hi = (uint64_t)(uintptr_t)ayana_gate_end;
  g_init_fcfg.platform_blocked64 = &g_platform_blocked;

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
        size_t rn = ayana_strnlen(argv[argi + 1], sizeof(g_init_root_real) - 1u);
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

  struct ayana_header_page *hdr = (struct ayana_header_page *)(uintptr_t)AYANA_HEADER_ADDR_64;
  struct ayana_proc_public *pub = (struct ayana_proc_public *)(uintptr_t)AYANA_PUBLIC_STATE_ADDR_64;
  uint64_t *own_tbl = (uint64_t *)(uintptr_t)AYANA_DISPATCH_ADDR_64;
  uint64_t *bell_tbl = (uint64_t *)(uintptr_t)AYANA_DOORBELL_ADDR_64;

  ayana_memset(hdr, 0, sizeof(*hdr));
  ayana_memset(pub, 0, sizeof(*pub));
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
  ayana_patch_table_init(&g_patch_table);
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
  long elf_fd = rt_open_initial_elf(from_token, reserved_floor, argv[argi], &interp_fd);
  if (elf_fd < 0) rt_die("cannot open target ELF");

  ayana_memset(&g_init_elf_info, 0, sizeof(g_init_elf_info));
  uint64_t full_win_size = ayana_align_up(win_hi - AYANA_WINDOW_BASE_64, page_size);
  long lr = ayana_elf_load_fd((int)elf_fd, page_size,
                              AYANA_WINDOW_BASE_64, full_win_size,
                              ayana_gate, &g_elf_nrs, &g_init_elf_info);
  ayana_gate(NR_CLOSE, elf_fd, 0, 0, 0, 0, 0);
  if (lr != 0) rt_die("ELF load failed");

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
                    : (as_pid1 ? 1u : t->pid_real);
  t->tid_real = (uint32_t)ayana_gate(NR_GETTID, 0, 0, 0, 0, 0, 0);
  t->tid_virt = (t->pid_virt == 1u) ? 1u : t->tid_real;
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
  g_init_scfg.root_fd = root_fd;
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
  g_init_scfg.ppid_virt = from_token ? g_init_tok.ppid_virt : 0u;
  g_init_scfg.pgid_virt = from_token ? g_init_tok.pgid_virt : t->pid_virt;
  g_init_scfg.sid_virt = from_token ? g_init_tok.sid_virt : t->pid_virt;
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

  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &g_init_scfg);
  g_init_keeper_sock_len = keeper_len;
  if (shstate_fd >= 0) {
    ayana_min_attach_shstate(t, shstate_fd, page_size);
  }
  if (keeper_len > 0u) {
    int krc = rt_connect_and_register_keeper(slot0, from_token ? AYANA_KOP_PROC_EXEC : AYANA_KOP_PROC_FORK, 0ULL);
    if (krc < 0) rt_die("keeper initial registration failed");
    if (from_token) ayana_min_sync_vfd_cond(t);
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
  rt_install_signals_and_seccomp(slot0, need_filter);

  uint64_t vec_bytes = 65536u;
  void *stack_slot = (void *)(uintptr_t)(((uint64_t)(uintptr_t)orig_sp - 16384u - vec_bytes) & ~15ULL);
  int set_sec = (from_token && (g_init_tok.flags & AYANA_TOK_F_SET_SECURE) != 0u) ? 1 : 0;
  void *new_sp = ayana_elf_build_stack(stack_slot, vec_bytes,
                                       argc - argi, argv + argi, envp, auxv,
                                       &g_init_elf_info, at_base, set_sec, 1);
  if (!new_sp) rt_die("initial stack build failed");

  ayana_jump_to_program(new_sp, (void *)(uintptr_t)jump_entry);
}
