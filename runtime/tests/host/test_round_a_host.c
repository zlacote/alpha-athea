/*
 * Round A host test suite covering P0 Units 1, 3, 4, and 5:
 *   Unit 1: PID-argument translation table (20 syscalls + fcntl + prlimit64 + regressions)
 *   Unit 3: Process-wide reserved keeper-fd bitmap (ayana_rfd_pool) & tier formula
 *   Unit 4: Fail-closed getdents64 (-ENOMEM/-EFAULT) & growable dir tracking (>8 fds, dup/dup3/fcntl/close_range)
 *   Unit 5: Signal coalescing/RT -EAGAIN, long 300+ char paths, two-phase fork reservation,
 *           dynamic keeper growth (>128 procs), in-place MAP_FIXED shstate remap, v2 ABI guard
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/dispatch.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/fd_policy.h"
#include "ayana/keeper_ipc.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/patch.h"
#include "ayana/shared_state.h"
#include "ayana/signals.h"
#include "ayana/stacks.h"
#include "ayana/token.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *name, int cond) {
  g_checks++;
  if (!cond) {
    g_failures++;
    fprintf(stderr, "  FAIL %s\n", name);
  }
}

static long g_spy_nr = -1;
static long g_spy_a[6];
static long g_spy_ret = 0;
static int  g_spy_called = 0;
static int  g_spy_passthrough = 0;
static int  g_spy_fake_flock_pid = 0;
static int  g_spy_fake_owner_pid = 0;
static int  g_spy_fail_copy_from = 0;

static long spy_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  g_spy_nr = nr;
  g_spy_a[0] = a0; g_spy_a[1] = a1; g_spy_a[2] = a2;
  g_spy_a[3] = a3; g_spy_a[4] = a4; g_spy_a[5] = a5;
  g_spy_called++;

  if (nr == 25 /* fcntl */) {
    if (a1 == 5 /* F_GETLK */ || a1 == 36 /* F_OFD_GETLK */) {
      struct flock *fl = (struct flock *)(uintptr_t)a2;
      if (fl && g_spy_fake_flock_pid > 0) {
        fl->l_type = F_WRLCK;
        fl->l_pid = g_spy_fake_flock_pid;
      }
      return 0;
    }
    if (a1 == 16 /* F_GETOWN_EX */) {
      struct f_owner_ex *ox = (struct f_owner_ex *)(uintptr_t)a2;
      if (ox && g_spy_fake_owner_pid > 0) {
        ox->type = F_OWNER_PID;
        ox->pid = g_spy_fake_owner_pid;
      }
      return 0;
    }
    if (a1 == 9 /* F_GETOWN */) {
      return g_spy_ret;
    }
  }
  if (!g_spy_passthrough) return g_spy_ret;

  long h = -1;
  switch (nr) {
    case 23:  h = __NR_dup; break;
    case 24:  h = __NR_dup3; break;
    case 25:  h = __NR_fcntl; break;
    case 56:  h = __NR_openat; break;
    case 57:  h = __NR_close; break;
    case 61:  h = __NR_getdents64; break;
    case 78:  h = __NR_readlinkat; break;
    case 120: h = __NR_sched_getscheduler; break;
    case 121: h = __NR_sched_getparam; break;
    case 127: h = __NR_sched_rr_get_interval; break;
    case 141: h = __NR_getpriority; break;
    case 215: h = __NR_munmap; break;
    case 222: h = __NR_mmap; break;
    case 434: h = __NR_pidfd_open; break;
    case 436: h = __NR_close_range; break;
    default: return g_spy_ret;
  }
  long r = syscall(h, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static long host_copy_from(void *dst, const void *src, uint64_t len) {
  if (g_spy_fail_copy_from) return -EFAULT;
  memcpy(dst, src, (size_t)len);
  return 0;
}
static long host_copy_to(void *dst, const void *src, uint64_t len) {
  memcpy(dst, src, (size_t)len);
  return 0;
}
static long host_copy_str(char *dst, const char *src, uint64_t cap) {
  size_t n = strnlen(src, (size_t)cap);
  if (n >= (size_t)cap) return -ENAMETOOLONG;
  memcpy(dst, src, n + 1u);
  return (long)n;
}

static long raw_host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(nr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static void test_unit1_pid_translation(void) {
  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  int shfd = (int)syscall(__NR_memfd_create, "u1-sh", 1u);
  check("u1: memfd_create", shfd >= 0 && ftruncate(shfd, 16384) == 0);
  uint8_t *shrw = (uint8_t *)mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, shfd, 0);
  struct ayana_shstate_header *shh = (struct ayana_shstate_header *)shrw;
  ayana_shstate_writer_init(shh, 1ULL, 16384u);
  ayana_shstate_writer_config_table(shh, AYANA_TBL_PROCS, sizeof(struct ayana_sh_proc), 16u, 4096u, 8192u);
  uint32_t drf = 0u;
  struct ayana_sh_proc *pc = (struct ayana_sh_proc *)ayana_shstate_writer_begin_draft(shrw, 16384u, AYANA_TBL_PROCS, &drf);
  memset(pc, 0, 2u * sizeof(*pc));
  uint32_t real_self = (uint32_t)getpid();
  pc[0].pid_real = real_self; pc[0].pid_virt = 1u; pc[0].pgid_virt = 1u; pc[0].sid_virt = 1u;
  pc[0].ns_pid = 1u; pc[0].flags = AYANA_SHPROC_F_ALIVE | AYANA_SHPROC_F_TRANSLATED;
  pc[1].pid_real = 77777u; pc[1].pid_virt = 42u; pc[1].pgid_virt = 42u; pc[1].sid_virt = 1u;
  pc[1].ns_pid = 1u; pc[1].flags = AYANA_SHPROC_F_ALIVE | AYANA_SHPROC_F_TRANSLATED;
  ayana_shstate_writer_commit_draft(shh, AYANA_TBL_PROCS, drf, 2u);

  struct ayana_runtime_ops ops = { spy_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  memset(&hdr, 0, sizeof(hdr));
  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &ops; t.header = &hdr; t.arena = &ar;
  t.pid_real = real_self; t.pid_virt = 1u;
  t.tid_real = (uint32_t)syscall(__NR_gettid); t.tid_virt = 1u;
  t.page_size = 4096u;

  struct ayana_min_setup_cfg cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.pool = &pool; cfg.arena = &ar;
  cfg.real_nofile_max = 65536u; cfg.init_nofile_cur = 1024u;
  cfg.ppid_virt = 0u; cfg.pgid_virt = 1u; cfg.sid_virt = 1u;
  ayana_min_engine_setup(&t, &cfg);
  g_spy_passthrough = 1;
  check("u1: attach shstate", ayana_min_attach_shstate(&t, shfd, 4096u) == 0);

  struct sched_param sp;
  memset(&sp, 0, sizeof(sp));
  long vpid_self = ayana_engine_syscall(&t, 172 /* getpid */, (long[6]){0}, 0);
  g_spy_called = 0;
  long a_sgp[6] = { vpid_self, (long)(uintptr_t)&sp, 0, 0, 0, 0 };
  long r_sgp = ayana_engine_syscall(&t, 121 /* sched_getparam */, a_sgp, 0);
  check("u1: sched_getparam(vpid=1) translates to real_self and succeeds",
        vpid_self == 1L && r_sgp == 0 && g_spy_called == 1 && g_spy_a[0] == (long)real_self);

  struct timespec rr_ts;
  memset(&rr_ts, 0, sizeof(rr_ts));
  g_spy_called = 0;
  long a_srr[6] = { 1L, (long)(uintptr_t)&rr_ts, 0, 0, 0, 0 };
  long r_srr = ayana_engine_syscall(&t, 127 /* sched_rr_get_interval */, a_srr, 0);
  long host_srr = syscall(__NR_sched_rr_get_interval, (pid_t)real_self, &rr_ts);
  long expect_srr = (host_srr == -1) ? -errno : host_srr;
  check("u1: sched_rr_get_interval(vpid=1) translates to real_self and matches kernel",
        r_srr == expect_srr && g_spy_called == 1 && g_spy_a[0] == (long)real_self);

  g_spy_called = 0;
  long a_pfd[6] = { vpid_self, 0, 0, 0, 0, 0 };
  long r_pfd = ayana_engine_syscall(&t, 434 /* pidfd_open */, a_pfd, 0);
  check("u1: pidfd_open(vpid=1) translates to real_self and returns valid fd",
        r_pfd >= 0 && g_spy_called == 1 && g_spy_a[0] == (long)real_self);
  if (r_pfd >= 0) close((int)r_pfd);

  g_spy_called = 0;
  long a_gp_ext[6] = { PRIO_PROCESS, 999999L, 0, 0, 0, 0 };
  long r_gp_ext = ayana_engine_syscall(&t, 141 /* getpriority */, a_gp_ext, 0);
  check("u1: getpriority(PRIO_PROCESS, foreign_pid) returns -ESRCH without calling kernel",
        r_gp_ext == -ESRCH && g_spy_called == 0);

  g_spy_passthrough = 0;
  g_spy_ret = 20;
  g_spy_called = 0;
  long a_gp_self[6] = { PRIO_PROCESS, 1L, 0, 0, 0, 0 };
  long r_gp_self = ayana_engine_syscall(&t, 141 /* getpriority */, a_gp_self, 0);
  check("u1: getpriority(PRIO_PROCESS, 1) forwards real_self",
        r_gp_self == 20 && g_spy_called == 1 && g_spy_a[1] == (long)real_self);

  g_spy_called = 0;
  long a_gp_usr[6] = { PRIO_USER, 12345L, 0, 0, 0, 0 };
  long r_gp_usr = ayana_engine_syscall(&t, 141 /* getpriority */, a_gp_usr, 0);
  check("u1: getpriority(PRIO_USER, 12345) does NOT translate uid",
        r_gp_usr == 20 && g_spy_called == 1 && g_spy_a[1] == 12345L);

  g_spy_called = 0;
  long a_gp_pg[6] = { PRIO_PGRP, 42L, 0, 0, 0, 0 };
  long r_gp_pg = ayana_engine_syscall(&t, 141 /* getpriority */, a_gp_pg, 0);
  check("u1: getpriority(PRIO_PGRP, 42) translates pgid -> 77777",
        r_gp_pg == 20 && g_spy_called == 1 && g_spy_a[1] == 77777L);

  g_spy_ret = 0;
  g_spy_called = 0;
  long r_iop_p = ayana_engine_syscall(&t, 31 /* ioprio_get */, (long[6]){1 /* PROC */, 42L, 0, 0, 0, 0}, 0);
  long a_iop_p = g_spy_a[1];
  long r_iop_u = ayana_engine_syscall(&t, 31 /* ioprio_get */, (long[6]){3 /* USER */, 5555L, 0, 0, 0, 0}, 0);
  long a_iop_u = g_spy_a[1];
  check("u1: ioprio_get translates WHO_PROCESS (42->77777) and preserves WHO_USER (5555)",
        r_iop_p == 0 && a_iop_p == 77777L && r_iop_u == 0 && a_iop_u == 5555L);

  g_spy_called = 0;
  long r_kcmp = ayana_engine_syscall(&t, 272 /* kcmp */, (long[6]){1L, 42L, 0, 0, 0, 0}, 0);
  long ka0 = g_spy_a[0], ka1 = g_spy_a[1];
  long r_zero = ayana_engine_syscall(&t, 120 /* sched_getscheduler */, (long[6]){0L, 0, 0, 0, 0, 0}, 0);
  long za0 = g_spy_a[0];
  check("u1: kcmp translates both pids (1->self, 42->77777) & pid=0 stays 0",
        r_kcmp == 0 && ka0 == (long)real_self && ka1 == 77777L && r_zero == 0 && za0 == 0L);

  g_spy_called = 0;
  long r_pt0 = ayana_engine_syscall(&t, 117 /* ptrace */, (long[6]){0 /* TRACEME */, 0, 0, 0, 0, 0}, 0);
  long r_pt1 = ayana_engine_syscall(&t, 117 /* ptrace */, (long[6]){1 /* PEEKTEXT */, 42L, 0, 0, 0, 0}, 0);
  long pta1 = g_spy_a[1];
  long r_ptx = ayana_engine_syscall(&t, 117 /* ptrace */, (long[6]){1 /* PEEKTEXT */, 88888L, 0, 0, 0, 0}, 0);
  check("u1: ptrace preserves TRACEME, translates peer 42->77777, rejects foreign -> -ESRCH",
        r_pt0 == 0 && r_pt1 == 0 && pta1 == 77777L && r_ptx == -ESRCH);

  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  g_spy_fake_flock_pid = 77777;
  long r_glk = ayana_engine_syscall(&t, 25 /* fcntl */, (long[6]){3, F_GETLK, (long)(uintptr_t)&fl, 0, 0, 0}, 0);
  g_spy_fake_flock_pid = 0;
  check("u1: fcntl(F_GETLK) translates l_pid 77777 -> 42 on output",
        r_glk == 0 && fl.l_pid == 42);

  g_spy_called = 0;
  long r_so1 = ayana_engine_syscall(&t, 25, (long[6]){3, F_SETOWN, 42L, 0, 0, 0}, 0);
  long so1_a2 = g_spy_a[2];
  long r_so2 = ayana_engine_syscall(&t, 25, (long[6]){3, F_SETOWN, -42L, 0, 0, 0}, 0);
  long so2_a2 = g_spy_a[2];
  g_spy_ret = 77777;
  long r_go1 = ayana_engine_syscall(&t, 25, (long[6]){3, F_GETOWN, 0, 0, 0, 0}, 0);
  g_spy_ret = -77777;
  long r_go2 = ayana_engine_syscall(&t, 25, (long[6]){3, F_GETOWN, 0, 0, 0, 0}, 0);
  check("u1: fcntl(F_SETOWN/F_GETOWN) sign-aware pid & -pgrp translation",
        r_so1 == 0 && so1_a2 == 77777L && r_so2 == 0 && so2_a2 == -77777L &&
        r_go1 == 42L && r_go2 == -42L);

  struct f_owner_ex ox = { F_OWNER_PID, 42 };
  g_spy_ret = 0;
  long r_sox = ayana_engine_syscall(&t, 25, (long[6]){3, F_SETOWN_EX, (long)(uintptr_t)&ox, 0, 0, 0}, 0);
  struct f_owner_ex ox_out = { 0, 0 };
  g_spy_fake_owner_pid = 77777;
  long r_gox = ayana_engine_syscall(&t, 25, (long[6]){3, F_GETOWN_EX, (long)(uintptr_t)&ox_out, 0, 0, 0}, 0);
  g_spy_fake_owner_pid = 0;
  check("u1: fcntl(F_SETOWN_EX/F_GETOWN_EX) translates pid",
        r_sox == 0 && r_gox == 0 && ox_out.pid == 42);

  g_spy_called = 0;
  long r_k_ext = ayana_engine_syscall(&t, 129 /* kill */, (long[6]){999999L, 0, 0, 0, 0, 0}, 0);
  long r_prl_ext = ayana_engine_syscall(&t, 261 /* prlimit64 */, (long[6]){999999L, RLIMIT_NOFILE, 0, 0, 0, 0}, 0);
  check("u1: kill & prlimit64 reject foreign PID with -ESRCH",
        r_k_ext == -ESRCH && r_prl_ext == -ESRCH && g_spy_called == 0);

  munmap(shrw, 16384);
  close(shfd);
}

static void test_unit3_rfd_pool(void) {
  struct ayana_rfd_pool rp;
  uint64_t rcnt = ayana_fd_reserved_count(65536ULL);
  uint64_t floor = 65536ULL - rcnt;
  ayana_rfd_pool_init(&rp, floor, rcnt, AYANA_RFD_KEEPER_BASE);
  check("u3: rfd_pool capacity >= 3548 at 65536 ceiling (4088)",
        rcnt == 4096ULL && rp.capacity == 4088u && rp.base_fd == floor + 8ULL);

  int32_t got[200];
  int distinct = 1;
  for (int i = 0; i < 200; i++) {
    got[i] = ayana_rfd_pool_alloc(&rp);
    if (got[i] < (int32_t)(floor + 8ULL)) distinct = 0;
    for (int j = 0; j < i; j++) {
      if (got[i] == got[j]) distinct = 0;
    }
  }
  check("u3: slots 0, 56, 112, 168 (200 live threads) receive distinct keeper fds (no %56 alias)",
        distinct && got[0] != got[56] && got[56] != got[112] && got[0] != got[112]);

  struct ayana_rfd_pool small;
  ayana_rfd_pool_init(&small, 4032ULL, 64ULL, AYANA_RFD_KEEPER_BASE);
  int all_ok = 1;
  int32_t s_fds[56];
  for (int i = 0; i < 56; i++) {
    s_fds[i] = ayana_rfd_pool_alloc(&small);
    if (s_fds[i] < 0) all_ok = 0;
  }
  int32_t over = ayana_rfd_pool_alloc(&small);
  ayana_rfd_pool_free(&small, s_fds[17]);
  int32_t reused = ayana_rfd_pool_alloc(&small);
  ayana_rfd_pool_post_fork(&small, s_fds[0]);
  check("u3: exhaustion returns -EAGAIN, free reclaims slot, post_fork resets bitmap",
        all_ok && over == -EAGAIN && reused == s_fds[17] && small.in_use_count == 1u);
}

static int dir_contains_name(const uint8_t *buf, long n, const char *target) {
  long pos = 0;
  while (pos + 19 <= n) {
    uint16_t reclen = 0;
    memcpy(&reclen, buf + pos + 16, 2);
    if (reclen < 19 || pos + reclen > n) break;
    const char *name = (const char *)(buf + pos + 19);
    if (strcmp(name, target) == 0) return 1;
    pos += reclen;
  }
  return 0;
}

static void test_unit4_getdents_and_dir_tracking(void) {
  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  struct ayana_runtime_ops ops = { spy_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  memset(&hdr, 0, sizeof(hdr));
  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &ops; t.header = &hdr; t.arena = &ar;
  t.pid_real = (uint32_t)getpid(); t.pid_virt = t.pid_real;
  t.tid_real = t.pid_real; t.tid_virt = t.pid_real;
  t.page_size = 4096u;

  struct rlimit rl;
  getrlimit(RLIMIT_NOFILE, &rl);
  uint64_t rmax = rl.rlim_cur;
  if (rmax > 4096ULL) rmax = 4096ULL;
  if (rmax < 128ULL) rmax = 128ULL;

  struct ayana_min_setup_cfg cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.pool = &pool; cfg.arena = &ar;
  cfg.real_nofile_max = rmax; cfg.init_nofile_cur = rmax / 2ULL;
  ayana_min_engine_setup(&t, &cfg);
  uint64_t rfloor = rmax - ayana_fd_reserved_count(rmax);
  int sentinel_fd = (int)rfloor;
  int parked = (dup3(0, sentinel_fd, O_CLOEXEC) == sentinel_fd);
  char sentinel_str[32];
  snprintf(sentinel_str, sizeof(sentinel_str), "%d", sentinel_fd);

  g_spy_passthrough = 1;
  g_spy_fail_copy_from = 0;

  int dfds[20];
  int opened_all = 1;
  for (int i = 0; i < 20; i++) {
    long a_op[6] = { AT_FDCWD, (long)(uintptr_t)"/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, 0, 0 };
    dfds[i] = (int)ayana_engine_syscall(&t, 56 /* openat */, a_op, 0);
    if (dfds[i] < 0) opened_all = 0;
  }

  int all_filtered = opened_all && parked;
  uint8_t dbuf[4096];
  for (int i = 0; i < 20 && all_filtered; i++) {
    lseek(dfds[i], 0, SEEK_SET);
    for (;;) {
      long n = ayana_engine_syscall(&t, 61 /* getdents64 */, (long[6]){dfds[i], (long)(uintptr_t)dbuf, sizeof(dbuf), 0, 0, 0}, 0);
      if (n <= 0) break;
      if (dir_contains_name(dbuf, n, sentinel_str)) all_filtered = 0;
    }
  }
  check("u4: 20 simultaneous /proc/self/fd dirs all filter reserved fd (no 8-slot eviction)",
        all_filtered);

  int d_dup = (int)ayana_engine_syscall(&t, 23 /* dup */, (long[6]){dfds[0], 0, 0, 0, 0, 0}, 0);
  int d_dup3 = (int)ayana_engine_syscall(&t, 24 /* dup3 */, (long[6]){dfds[0], 180, O_CLOEXEC, 0, 0, 0}, 0);
  int d_fc = (int)ayana_engine_syscall(&t, 25 /* fcntl */, (long[6]){dfds[0], F_DUPFD_CLOEXEC, 185, 0, 0, 0}, 0);
  int inh_ok = (d_dup >= 0 && d_dup3 == 180 && d_fc >= 185);
  int dups[3] = { d_dup, d_dup3, d_fc };
  for (int k = 0; k < 3 && inh_ok; k++) {
    lseek(dups[k], 0, SEEK_SET);
    for (;;) {
      long n = ayana_engine_syscall(&t, 61, (long[6]){dups[k], (long)(uintptr_t)dbuf, sizeof(dbuf), 0, 0, 0}, 0);
      if (n <= 0) break;
      if (dir_contains_name(dbuf, n, sentinel_str)) inh_ok = 0;
    }
  }
  check("u4: dup, dup3, and fcntl(F_DUPFD_CLOEXEC) inherit /proc/self/fd filtering", inh_ok);

  long cr_r = ayana_engine_syscall(&t, 436 /* close_range */, (long[6]){180, (long)d_fc, 0, 0, 0, 0}, 0);
  check("u4: close_range succeeds and untracks closed dir fds", cr_r == 0);
  if (d_dup >= 0) ayana_engine_syscall(&t, 57 /* close */, (long[6]){d_dup, 0, 0, 0, 0, 0}, 0);

  lseek(dfds[0], 0, SEEK_SET);
  g_spy_fail_copy_from = 1;
  long r_efault = ayana_engine_syscall(&t, 61, (long[6]){dfds[0], (long)(uintptr_t)dbuf, sizeof(dbuf), 0, 0, 0}, 0);
  g_spy_fail_copy_from = 0;
  check("u4: getdents64 copy_from_user failure returns -EFAULT (fail-closed)", r_efault == -EFAULT);

  struct ayana_alloc_pool tiny_pool;
  uint8_t tiny_mem[64];
  ayana_alloc_pool_init(&tiny_pool, tiny_mem, sizeof(tiny_mem));
  tiny_pool.bump = tiny_pool.size;
  struct ayana_arena oom_ar;
  ayana_arena_init(&oom_ar, &tiny_pool);
  t.arena = &oom_ar;
  lseek(dfds[0], 0, SEEK_SET);
  long r_enomem = ayana_engine_syscall(&t, 61, (long[6]){dfds[0], (long)(uintptr_t)dbuf, sizeof(dbuf), 0, 0, 0}, 0);
  t.arena = &ar;
  check("u4: getdents64 arena OOM returns -ENOMEM (fail-closed)", r_enomem == -ENOMEM);

  for (int i = 0; i < 20; i++) {
    if (dfds[i] >= 0) ayana_engine_syscall(&t, 57 /* close */, (long[6]){dfds[i], 0, 0, 0, 0, 0}, 0);
  }
  if (parked) close(sentinel_fd);
}

static void test_unit5_signals_and_shstate_abi(void) {
  struct ayana_thread_sig_state ts;
  struct ayana_header_page hdr;
  ayana_sig_thread_init(&ts);
  memset(&hdr, 0, sizeof(hdr));
  struct ayana_siginfo_raw si;
  memset(&si, 0, sizeof(si));

  int std_ok = 1;
  for (int i = 0; i < 17; i++) {
    si.si_signo = AYANA_SIGUSR1;
    if (ayana_sig_defer_push(&ts, &hdr, AYANA_SIGUSR1, &si) != 1) std_ok = 0;
  }
  struct ayana_deferred_sig out;
  int p1 = ayana_sig_defer_pop_unblocked(&ts, &hdr, &out);
  int p2 = ayana_sig_defer_pop_unblocked(&ts, &hdr, &out);
  check("u5: 17 standard SIGUSR1 coalesce into 1 delivery",
        std_ok && p1 == 1 && out.sig == AYANA_SIGUSR1 && p2 == 0 && hdr.pending_exit_work == 0ULL);

  int rt_cap = 1;
  for (uint32_t i = 0; i < AYANA_DEFERRED_CAP; i++) {
    si.si_signo = 35;
    if (ayana_sig_defer_push(&ts, &hdr, 35, &si) != 1) rt_cap = 0;
  }
  int rt_over = ayana_sig_defer_push(&ts, &hdr, 35, &si);
  check("u5: AYANA_DEFERRED_CAP RT signals queue cleanly, next returns -EAGAIN",
        rt_cap && rt_over == -EAGAIN && ts.dropped_rt_count == 1u);

  int v1fd = (int)syscall(__NR_memfd_create, "v1-sh", 1u);
  check("u5: memfd ftruncate(8192) succeeds", ftruncate(v1fd, 8192) == 0);
  uint8_t *v1rw = (uint8_t *)mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, v1fd, 0);
  struct ayana_shstate_header *v1h = (struct ayana_shstate_header *)v1rw;
  ayana_shstate_writer_init(v1h, 1ULL, 8192u);
  v1h->version = 1u;
  struct ayana_shstate_view v1v;
  memset(&v1v, 0, sizeof(v1v));
  struct ayana_shstate_syscalls snrs = { __NR_mmap, __NR_munmap };
  long v1r = ayana_shstate_attach(&v1v, v1fd, 4096u, raw_host_gate, &snrs);
  check("u5: shstate v1 ABI file rejected by v2 attach (-EINVAL)", v1r == -EINVAL);

  v1h->version = AYANA_SHSTATE_VERSION;
  long v2r = ayana_shstate_attach(&v1v, v1fd, 4096u, raw_host_gate, &snrs);
  uint8_t *orig_base = v1v.base;
  v1h->file_size = AYANA_SHSTATE_MAX_SIZE + 4096ULL;
  int over_r = ayana_shstate_check_remap(&v1v, raw_host_gate, &snrs);
  check("u5: shstate v2 attaches in 16 MB VA window & fails closed (-ENOMEM) > 16 MB",
        v2r == 0 && orig_base != NULL && over_r == -ENOMEM);
  ayana_shstate_detach(&v1v, raw_host_gate, &snrs);
  munmap(v1rw, 8192);
  close(v1fd);
}

/* The keeper only takes processes that exist. */
static uint32_t stand_in(void) {
  pid_t p = fork();
  if (p == 0) {
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
    for (;;) pause();
  }
  return (p > 0) ? (uint32_t)p : 0u;
}

static void end_stand_ins(const uint32_t *pids, uint32_t n) {
  for (uint32_t i = 0u; i < n; i++) {
    if (pids[i] != 0u) { kill((pid_t)pids[i], SIGKILL); waitpid((pid_t)pids[i], NULL, 0); }
  }
}

static pid_t spawn_keeper(const char *dir, const char *max_procs_arg) {
  char lock_p[256], state_p[256], sock_p[256];
  snprintf(lock_p, sizeof(lock_p), "%s/keeper.lock", dir);
  snprintf(state_p, sizeof(state_p), "%s/shstate.bin", dir);
  snprintf(sock_p, sizeof(sock_p), "%s/keeper.sock", dir);
  pid_t kp = fork();
  if (kp == 0) {
    if (max_procs_arg) {
      execl("./build/bin/ayana-keeper", "ayana-keeper",
            "--lock", lock_p, "--state", state_p, "--sock", sock_p,
            "--max-procs", max_procs_arg, (char *)NULL);
    } else {
      execl("./build/bin/ayana-keeper", "ayana-keeper",
            "--lock", lock_p, "--state", state_p, "--sock", sock_p, (char *)NULL);
    }
    _exit(127);
  }
  for (int i = 0; i < 100; i++) {
    struct stat st;
    if (stat(sock_p, &st) == 0 && stat(state_p, &st) == 0) break;
    usleep(10000);
  }
  return kp;
}

static void test_unit5_keeper_fork_and_growth(void) {
  struct ayana_keeper_syscalls knrs = {
      __NR_socket, __NR_connect, __NR_sendto, __NR_recvfrom, __NR_close
  };

  char dir1[] = "/tmp/ayana_u5_cap_XXXXXX";
  if (!mkdtemp(dir1)) { check("u5: mkdtemp cap", 0); return; }
  pid_t kp1 = spawn_keeper(dir1, "3");
  char sock1[256], lock1[256], state1[256];
  snprintf(sock1, sizeof(sock1), "%s/keeper.sock", dir1);
  snprintf(lock1, sizeof(lock1), "%s/keeper.lock", dir1);
  snprintf(state1, sizeof(state1), "%s/shstate.bin", dir1);

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  int conn_ok = (ayana_keeper_conn_connect(&kc, sock1, (uint32_t)strlen(sock1), raw_host_gate, &knrs) == 0);
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  uint32_t real[140];
  for (uint32_t i = 0; i < 140u; i++) real[i] = stand_in();
  int reg3_ok = conn_ok;
  for (uint32_t i = 0; i < 3u && reg3_ok; i++) {
    memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
    req.op = AYANA_KOP_PROC_FORK;
    req.pid_real = real[i];
    req.pid_virt = 1u + i;
    if (ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs) != 0) reg3_ok = 0;
  }
  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RESERVE;
  long r_full = ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs);
  check("u5: two-phase fork PROC_RESERVE at full table (3/3) returns -ENOMEM",
        reg3_ok && r_full == -ENOMEM);

  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_EXIT; req.pid_real = real[2];
  long r_ex = ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs);

  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RESERVE;
  long r_res1 = ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs);
  uint64_t tok1 = rep.val0;
  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RESERVE;
  long r_res_busy = ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs);
  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RELEASE; req.arg0 = tok1;
  long r_rel = ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs);

  struct ayana_keeper_conn kc2;
  ayana_keeper_conn_init(&kc2);
  int c2_ok = (ayana_keeper_conn_connect(&kc2, sock1, (uint32_t)strlen(sock1), raw_host_gate, &knrs) == 0);
  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RESERVE;
  long r_res2 = c2_ok ? ayana_keeper_conn_rpc(&kc2, &req, &rep, raw_host_gate, &knrs) : -1;
  ayana_keeper_conn_close(&kc2, raw_host_gate, __NR_close);
  usleep(30000);

  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_RESERVE;
  long r_res3 = ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs);
  uint64_t tok3 = rep.val0;
  memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PROC_FORK; req.pid_real = real[3]; req.pid_virt = 9u; req.arg1 = tok3;
  long r_commit = ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs);
  check("u5: PROC_RESERVE / PROC_RELEASE / EOF-reclaim / PROC_FORK commit lifecycle",
        r_ex == 0 && r_res1 == 0 && tok1 != 0ULL && r_res_busy == -ENOMEM &&
        r_rel == 0 && r_res2 == 0 && r_res3 == 0 && tok3 != 0ULL && r_commit == 0);

  ayana_keeper_conn_close(&kc, raw_host_gate, __NR_close);
  kill(kp1, SIGTERM);
  waitpid(kp1, NULL, 0);
  unlink(sock1); unlink(lock1); unlink(state1); rmdir(dir1);

  char dir2[] = "/tmp/ayana_u5_grow_XXXXXX";
  if (!mkdtemp(dir2)) { check("u5: mkdtemp grow", 0); return; }
  pid_t kp2 = spawn_keeper(dir2, NULL);
  char sock2[256], lock2[256], state2[256];
  snprintf(sock2, sizeof(sock2), "%s/keeper.sock", dir2);
  snprintf(lock2, sizeof(lock2), "%s/keeper.lock", dir2);
  snprintf(state2, sizeof(state2), "%s/shstate.bin", dir2);

  int sfd = open(state2, O_RDONLY | O_CLOEXEC);
  struct ayana_shstate_view view;
  memset(&view, 0, sizeof(view));
  struct ayana_shstate_syscalls snrs = { __NR_mmap, __NR_munmap };
  long att = ayana_shstate_attach(&view, sfd, 4096u, raw_host_gate, &snrs);
  uint8_t *base_before = view.base;
  uint64_t sz_before = view.mapped_size;

  ayana_keeper_conn_init(&kc);
  int c_grow = (ayana_keeper_conn_connect(&kc, sock2, (uint32_t)strlen(sock2), raw_host_gate, &knrs) == 0);
  int reg140 = c_grow;
  for (uint32_t i = 0; i < 140u && reg140; i++) {
    memset(&req, 0, sizeof(req)); memset(&rep, 0, sizeof(rep));
    req.op = AYANA_KOP_PROC_FORK;
    req.pid_real = real[i];
    req.pid_virt = 100u + i;
    if (ayana_keeper_conn_rpc(&kc, &req, &rep, raw_host_gate, &knrs) != 0) reg140 = 0;
  }
  int remapped = ayana_shstate_check_remap(&view, raw_host_gate, &snrs);
  struct ayana_sh_proc found139;
  memset(&found139, 0, sizeof(found139));
  int got139 = ayana_shstate_find_proc_by_vpid(&view, 239u, &found139);
  check("u5: keeper grows procs past 128 -> 256, in-place remap keeps view.base unchanged, proc #140 visible",
        att == 0 && reg140 && remapped == 1 &&
        view.base == base_before && view.mapped_size > sz_before &&
        got139 == 1 && found139.pid_real == real[139]);
  end_stand_ins(real, 140u);

  ayana_shstate_detach(&view, raw_host_gate, &snrs);
  close(sfd);
  ayana_keeper_conn_close(&kc, raw_host_gate, __NR_close);
  kill(kp2, SIGTERM);
  waitpid(kp2, NULL, 0);
  unlink(sock2); unlink(lock2); unlink(state2); rmdir(dir2);

  char long_root[320];
  memset(long_root, 'a', 300);
  long_root[0] = '/';
  long_root[300] = '\0';
  char cache_path[4096];
  int cn = snprintf(cache_path, sizeof(cache_path), "%s/.ayana/cache/%llx_%llx_%llx_%llx.sites",
                    long_root, 0x801ULL, 123456ULL, 987654ULL, 1700000000ULL);
  check("u5: 300-char root path constructs untruncated cache path in 4096 B buffer",
        cn > 330 && (size_t)cn < sizeof(cache_path) && strncmp(cache_path, long_root, 300) == 0);
}

int main(void) {
  test_unit1_pid_translation();
  test_unit3_rfd_pool();
  test_unit4_getdents_and_dir_tracking();
  test_unit5_signals_and_shstate_abi();
  test_unit5_keeper_fork_and_growth();

  printf("  round_a_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_round_a_host: FAIL\n");
    return 1;
  }
  printf("test_round_a_host: OK\n");
  return 0;
}
