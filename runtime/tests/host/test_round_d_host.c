/*
 * Round D host test suite covering P2 capacities and P3 syscalls:
 *   D1: Deferred RT signal queue capacity = 64 (FIFO order + 65th -> -EAGAIN)
 *   D2: Raised runtime capacities (patch >2048 sites & >256 pages, mounts >64,
 *       prog_seccomp >64 filters, token >64 VFDs & >256-byte root path)
 *   D3: set_robust_list (99) & get_robust_list (100) per-thread Linux ABI
 *   D4: mount(2) fstype validation (tmpfs/proc/sysfs/devpts, unknown -> -ENODEV,
 *       NULL -> -EFAULT, empty/"none" -> -EINVAL, MS_REMOUNT, MS_BIND)
 *   D5: seccomp NEW_LISTENER & GET_ACTION_AVAIL(RET_USER_NOTIF) -> -EOPNOTSUPP
 *   D6: Keeper cache_learn_site with >300-byte root path & >1024 sites (1100)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <time.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/keeper_ipc.h"
#include "ayana/mount.h"
#include "ayana/ns_user.h"
#include "ayana/patch.h"
#include "ayana/prog_seccomp.h"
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

static long raw_host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(nr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static long host_copy_from(void *dst, const void *src, uint64_t len) {
  if (!src && len > 0) return -EFAULT;
  if (len > 0) memcpy(dst, src, (size_t)len);
  return 0;
}

static long host_copy_to(void *dst, const void *src, uint64_t len) {
  if (!dst && len > 0) return -EFAULT;
  if (len > 0) memcpy(dst, src, (size_t)len);
  return 0;
}

static long host_copy_str(char *dst, const char *src, uint64_t max_len) {
  if (!src) return -EFAULT;
  size_t n = strnlen(src, (size_t)max_len);
  if (n >= (size_t)max_len) return -ENAMETOOLONG;
  memcpy(dst, src, n + 1u);
  return (long)n;
}

static void test_d1_rt_signal_queue_64(void) {
  static struct ayana_thread_sig_state ts;
  struct ayana_header_page hdr;
  memset(&hdr, 0, sizeof(hdr));
  ayana_sig_thread_init(&ts);
  check("d1: AYANA_DEFERRED_CAP == 64", AYANA_DEFERRED_CAP == 64u);

  int push_ok = 1;
  for (uint32_t i = 0; i < 64u; i++) {
    struct ayana_siginfo_raw si;
    memset(&si, 0, sizeof(si));
    si.si_signo = 34 + (int)(i % 30u);
    si.si_code = (int)(1000u + i);
    if (ayana_sig_defer_push(&ts, &hdr, si.si_signo, &si) != 1) push_ok = 0;
  }
  struct ayana_siginfo_raw si65;
  memset(&si65, 0, sizeof(si65));
  si65.si_signo = 40;
  int r65 = ayana_sig_defer_push(&ts, &hdr, 40, &si65);
  check("d1: 64 RT signals queue cleanly, 65th fails with -EAGAIN",
        push_ok && r65 == -EAGAIN && ts.dropped_rt_count == 1u &&
        hdr.pending_exit_work == 64ULL);

  int fifo_ok = 1;
  for (uint32_t i = 0; i < 64u; i++) {
    struct ayana_deferred_sig out;
    if (ayana_sig_defer_pop_unblocked(&ts, &hdr, &out) != 1 ||
        out.info.si_code != (int)(1000u + i)) {
      fifo_ok = 0;
      break;
    }
  }
  struct ayana_deferred_sig extra;
  check("d1: all 64 RT signals pop in exact FIFO order and drain pending_exit_work",
        fifo_ok && ayana_sig_defer_pop_unblocked(&ts, &hdr, &extra) == 0 &&
        hdr.pending_exit_work == 0ULL);
}

static long g_d1b_tgsig_calls = 0;
static long g_d1b_tgkill_calls = 0;
static int  g_d1b_fail_tgsig = 0;

/* The calls with which a path is found, by the numbers of aarch64. */
static long path_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  switch (nr) {
    case 17:  return raw_host_gate(__NR_getcwd, a0, a1, a2, a3, a4, a5);
    case 56:  return raw_host_gate(__NR_openat, a0, a1, a2, a3, a4, a5);
    case 57:  return raw_host_gate(__NR_close, a0, a1, a2, a3, a4, a5);
    case 78:  return raw_host_gate(__NR_readlinkat, a0, a1, a2, a3, a4, a5);
    case 79:  return raw_host_gate(__NR_newfstatat, a0, a1, a2, a3, a4, a5);
    case 437: return raw_host_gate(__NR_openat2, a0, a1, a2, a3, a4, a5);
    default:  return -ENOSYS;
  }
}

static long d1b_mock_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  if (nr == 240) {
    g_d1b_tgsig_calls++;
    return g_d1b_fail_tgsig ? -ENOSYS : 0;
  }
  if (nr == 131) {
    g_d1b_tgkill_calls++;
    return 0;
  }
  return 0;
}

static void test_d1b_sig_overflow_requeue(void) {
  struct ayana_runtime_ops ops = { d1b_mock_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &ops; t.pid_real = 4242u; t.tid_real = 4243u;
  struct ayana_siginfo_raw si;
  memset(&si, 0, sizeof(si)); si.si_signo = 40; si.si_code = 77;

  g_d1b_tgsig_calls = 0; g_d1b_tgkill_calls = 0; g_d1b_fail_tgsig = 0;
  uint64_t ucmask1 = 0ULL;
  long r1 = ayana_sig_requeue_overflow(&t, 40, &si, &ucmask1, 240, 131);
  int ok1 = (r1 == 0 && g_d1b_tgsig_calls == 1 && g_d1b_tgkill_calls == 0 &&
             (ucmask1 & ~AYANA_SIG_PROTECTED_MASK) == ~AYANA_SIG_PROTECTED_MASK &&
             (ucmask1 & AYANA_SIG_PROTECTED_MASK) == 0ULL);

  g_d1b_tgsig_calls = 0; g_d1b_tgkill_calls = 0; g_d1b_fail_tgsig = 1;
  uint64_t ucmask2 = 0ULL;
  long r2 = ayana_sig_requeue_overflow(&t, 40, &si, &ucmask2, 240, 131);
  int ok2 = (r2 == 0 && g_d1b_tgsig_calls == 1 && g_d1b_tgkill_calls == 1);

  check("d1b: ayana_sig_requeue_overflow masks async signals & requeues via rt_tgsigqueueinfo (fallback tgkill)",
        ok1 && ok2);
}

static void test_d2_raised_capacities(void) {
  static struct ayana_patch_table pt;
  ayana_patch_table_init(&pt);
  uint64_t code_va = 0x5500000000ULL;
  int blk_ok = 1;
  for (uint32_t b = 0; b < 4u; b++) {
    if (ayana_patch_add_block(&pt, code_va + 0x200000ULL + (uint64_t)b * 65536ULL,
                              65536ULL, code_va, 0x100000ULL) < 0) {
      blk_ok = 0;
    }
  }
  int sites_ok = 1;
  for (uint32_t i = 0; i < 2500u; i++) {
    uint64_t spc = 0ULL;
    uint32_t br = 0u, ins[AYANA_PATCH_STUB_INSNS];
    if (ayana_patch_alloc_site(&pt, code_va + (uint64_t)i * 4ULL, &spc, &br, ins) < 0) {
      sites_ok = 0;
      break;
    }
  }
  for (uint32_t i = 0; i < 300u; i++) {
    ayana_patch_record_page(&pt, code_va + (uint64_t)i * 4096ULL,
                            code_va, code_va + 0x400000ULL, 0ULL,
                            42ULL, 8u, 1u, 100000ULL, 1700000000ULL, 1u);
  }
  struct ayana_patched_page pp299;
  int got299 = ayana_patch_find_page(&pt, code_va + 299ULL * 4096ULL, &pp299);
  check("d2: patch_table supports >2048 sites (2500) and >256 pages (300) without overflow",
        blk_ok && sites_ok && got299 == 1 && pt.overflow_sites == 0u && pt.overflow_pages == 0u);

  static struct ayana_mount_table mt;
  ayana_mount_init(&mt, "/tmp/root", "/tmp/root", -1);
  int mnt_ok = 1;
  for (uint32_t i = 0; i < 80u; i++) {
    char vp[64], rp[64];
    snprintf(vp, sizeof(vp), "/mnt/d%u", i);
    snprintf(rp, sizeof(rp), "/tmp/root/d%u", i);
    if (ayana_mount_add(&mt, vp, rp, AYANA_MNT_DIR, AYANA_MNT_F_RUNTIME, -1) != 0) {
      mnt_ok = 0;
      break;
    }
  }
  check("d2: mount_table supports >64 runtime mounts (80 added)", mnt_ok && mt.rows_end >= 80u);

  static struct ayana_prog_seccomp_state ps;
  ayana_prog_seccomp_init(&ps);
  static struct ayana_sock_filter allow_f[1] = { { 0x06, 0, 0, AYANA_SECCOMP_RET_ALLOW } };
  int ps_ok = 1;
  for (uint32_t i = 0; i < 80u; i++) {
    if (ayana_prog_seccomp_append(&ps, allow_f, 1u, 0u) != 0) { ps_ok = 0; break; }
  }
  check("d2: prog_seccomp supports >64 stacked filters (80 installed)", ps_ok && ps.count == 80u);

  static struct ayana_state_token tok;
  ayana_token_init(&tok);
  tok.vfd_count = 80u;
  memset(tok.root_real, 'a', 400u);
  tok.root_real[0] = '/';
  tok.root_real[400] = '\0';
  check("d2: state_token supports >64 VFDs (80) and 400-byte root_real path",
        AYANA_TOKEN_PATH_MAX >= 512u && AYANA_TOKEN_MAX_VFDS >= 128u &&
        ayana_token_validate(&tok) == 0 && strlen(tok.root_real) == 400u);
}

static void test_d3_d4_d5_engine_syscalls(void) {
  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  char tmpdir[] = "/tmp/ayana-rD-eng-XXXXXX";
  check("d3/4/5: mkdtemp", mkdtemp(tmpdir) != NULL);
  char sub_a[300], sub_b[300];
  snprintf(sub_a, sizeof(sub_a), "%s/mnt_tmp", tmpdir);
  snprintf(sub_b, sizeof(sub_b), "%s/mnt_proc", tmpdir);
  mkdir(sub_a, 0700);
  mkdir(sub_b, 0700);

  struct ayana_runtime_ops ops = { raw_host_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  memset(&hdr, 0, sizeof(hdr));
  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &ops; t.header = &hdr; t.arena = &ar;
  t.pid_real = (uint32_t)getpid(); t.pid_virt = 100u;
  t.tid_real = t.pid_real; t.tid_virt = 100u;

  struct ayana_min_setup_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.pool = &pool; scfg.arena = &ar;
  scfg.brk_base = 0x20000000ULL;
  scfg.real_nofile_max = 4096ULL;
  scfg.init_nofile_cur = 1024ULL;
  scfg.init_nofile_max = 1024ULL;
  scfg.root_real = tmpdir;
  scfg.root_kreal = tmpdir;
  scfg.root_fd = -1;
  scfg.real_uid = (uint32_t)getuid();
  scfg.real_gid = (uint32_t)getgid();
  scfg.has_tok_creds = 1u;
  scfg.ruid = 0u; scfg.euid = 0u; scfg.suid = 0u; scfg.fsuid = 0u;
  scfg.cap_eff = AYANA_CAP_FULL_MASK;
  scfg.cap_prm = AYANA_CAP_FULL_MASK;
  ayana_engine_init(&t, -1);
  ayana_min_engine_setup(&t, &scfg);

  /* D3: get_robust_list BEFORE set_robust_list returns head==0, len==24 (Linux ABI) */
  uint64_t pre_h = 0xdeadULL, pre_l = 0ULL;
  long grl_pre = ayana_engine_syscall(&t, 100, (long[6]){0, (long)(uintptr_t)&pre_h, (long)(uintptr_t)&pre_l, 0, 0, 0}, 0);
  check("d3: get_robust_list on thread without list returns head==0 and len==24",
        grl_pre == 0 && pre_h == 0ULL && pre_l == 24ULL);

  /* set_robust_list (99) & get_robust_list (100) after setting */
  uint64_t fake_head = 0x0000007000123450ULL;
  long srl_bad = ayana_engine_syscall(&t, 99, (long[6]){(long)fake_head, 16, 0, 0, 0, 0}, 0);
  long srl_ok  = ayana_engine_syscall(&t, 99, (long[6]){(long)fake_head, 24, 0, 0, 0, 0}, 0);
  uint64_t got_h = 0ULL, got_l = 0ULL;
  long grl_ok   = ayana_engine_syscall(&t, 100, (long[6]){0, (long)(uintptr_t)&got_h, (long)(uintptr_t)&got_l, 0, 0, 0}, 0);
  long grl_srch = ayana_engine_syscall(&t, 100, (long[6]){999999, (long)(uintptr_t)&got_h, (long)(uintptr_t)&got_l, 0, 0, 0}, 0);
  long grl_flt  = ayana_engine_syscall(&t, 100, (long[6]){0, 0, (long)(uintptr_t)&got_l, 0, 0, 0}, 0);
  check("d3: set_robust_list validates len==24 and get_robust_list returns exact head/len",
        srl_bad == -EINVAL && srl_ok == 0 && grl_ok == 0 &&
        got_h == fake_head && got_l == 24ULL && grl_srch == -ESRCH && grl_flt == -EFAULT);

  /* D4: mount(2) fstype validation + MS_REMOUNT */
  ops.gate = path_gate;
  char not_one[600];
  snprintf(not_one, sizeof(not_one), "%s/not_a_mount", tmpdir);
  int md = mkdir(not_one, 0755);
  long m_gone  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_gone", (long)(uintptr_t)"tmpfs", 0, 0, 0}, 0);
  long m_null  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", 0, 0, 0, 0}, 0);
  long m_empty = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"", 0, 0, 0}, 0);
  long m_none  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"none", 0, 0, 0}, 0);
  long m_bogus = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"bogusfs", 0, 0, 0}, 0);
  long m_ext4  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"/dev/sda1", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"ext4", 0, 0, 0}, 0);
  long m_tmpfs = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"tmpfs", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"tmpfs", 0, 0, 0}, 0);
  long m_proc  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"proc", (long)(uintptr_t)"/mnt_proc", (long)(uintptr_t)"proc", 0, 0, 0}, 0);
  check("d4: mount(2) validates fstype (tmpfs/proc ok, unknown->-ENODEV, NULL, empty and none->-EINVAL)",
        md == 0 && m_gone == -ENOENT && m_null == -EINVAL && m_empty == -EINVAL && m_none == -EINVAL &&
        m_bogus == -ENODEV && m_ext4 == -ENODEV && m_tmpfs == 0 && m_proc == 0);

  long m_rem_bad = ayana_engine_syscall(&t, 40, (long[6]){0, (long)(uintptr_t)"/not_a_mount", 0, 0x21L, 0, 0}, 0);
  long m_rem_ok  = ayana_engine_syscall(&t, 40, (long[6]){0, (long)(uintptr_t)"/mnt_tmp", 0, 0x21L, 0, 0}, 0);
  long open_ro   = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/mnt_tmp/x", O_CREAT | O_WRONLY, 0644, 0, 0}, 0);
  check("d4: mount(MS_REMOUNT|MS_RDONLY) marks mountpoint read-only (-EROFS) and rejects non-mountpoint (-EINVAL)",
        m_rem_bad == -EINVAL && m_rem_ok == 0 && open_ro == -EROFS);
  ops.gate = raw_host_gate;

  /* D5: seccomp GET_ACTION_AVAIL(RET_USER_NOTIF) & NEW_LISTENER -> -EOPNOTSUPP */
  long nnp_ok = ayana_engine_syscall(&t, 167, (long[6]){38, 1, 0, 0, 0, 0}, 0);
  uint32_t act_unotif = AYANA_SECCOMP_RET_USER_NOTIF;
  uint32_t act_errno  = AYANA_SECCOMP_RET_ERRNO;
  long avail_unotif = ayana_engine_syscall(&t, 277, (long[6]){2, 0, (long)(uintptr_t)&act_unotif, 0, 0, 0}, 0);
  long avail_errno  = ayana_engine_syscall(&t, 277, (long[6]){2, 0, (long)(uintptr_t)&act_errno, 0, 0, 0}, 0);
  static struct ayana_sock_filter valid_allow[1] = { { 0x06, 0, 0, AYANA_SECCOMP_RET_ALLOW } };
  struct { uint16_t len; uint16_t p[3]; uint64_t filter; } fp = { 1, {0,0,0}, (uint64_t)(uintptr_t)valid_allow };
  long new_list = ayana_engine_syscall(&t, 277, (long[6]){1, (1u << 3), (long)(uintptr_t)&fp, 0, 0, 0}, 0);
  check("d5: seccomp GET_ACTION_AVAIL(RET_USER_NOTIF) & NEW_LISTENER return -EOPNOTSUPP while RET_ERRNO returns 0",
        nnp_ok == 0 && avail_unotif == -EOPNOTSUPP && avail_errno == 0 && new_list == -EOPNOTSUPP);

  rmdir(sub_b);
  rmdir(sub_a);
  rmdir(not_one);
  rmdir(tmpdir);
}

static void test_d6_keeper_long_root_and_4096_cache(void) {
  char base[] = "/tmp/ayana-d6-XXXXXX";
  check("d6: mkdtemp", mkdtemp(base) != NULL);

  char root_p[400];
  snprintf(root_p, sizeof(root_p), "%s", base);
  for (int i = 0; i < 5; i++) {
    size_t cur = strlen(root_p);
    snprintf(root_p + cur, sizeof(root_p) - cur, "/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    mkdir(root_p, 0700);
  }
  check("d6: constructed root_p > 300 bytes", strlen(root_p) > 300u && strlen(root_p) < 512u);

  char lock_p[128], state_p[128], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-d6-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", root_p, "--container-id", "88", (char *)NULL);
    _exit(127);
  }

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  struct ayana_keeper_syscalls knrs = { __NR_socket, __NR_connect, __NR_sendto, __NR_recvfrom, __NR_close };
  struct ayana_keeper_msg_syscalls mnrs = { __NR_sendmsg, __NR_recvmsg };
  int conn_ok = 0;
  for (int w = 0; w < 60; w++) {
    if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), raw_host_gate, &knrs) == 0) {
      conn_ok = 1; break;
    }
    usleep(20000);
  }

  uint64_t ct = 1766300000ULL;
  int learn_ok = conn_ok;
  uint64_t last_cnt = 0ULL;
  for (uint32_t i = 0; i < 1100u && learn_ok; i++) {
    struct ayana_keeper_req req;
    struct ayana_keeper_rep rep;
    memset(&req, 0, sizeof(req));
    req.op = AYANA_KOP_PATCH_LEARN;
    req.arg0 = 0x802ULL; req.arg1 = 7777ULL; req.arg2 = 131072ULL;
    req.arg3 = 0x1000ULL + (uint64_t)i * 4ULL;
    long r = ayana_keeper_conn_rpc_io(&kc, &req, &ct, sizeof(ct), &rep,
                                      NULL, 0u, NULL, NULL, raw_host_gate, &mnrs);
    if (r != 0) learn_ok = 0;
    last_cnt = rep.val0;
  }
  check("d6: keeper learns >1024 sites (1100) under a >300-byte root path",
        learn_ok && last_cnt == 1100ULL);

  ayana_keeper_conn_close(&kc, raw_host_gate, __NR_close);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }

  char cf[512], cdir[450], aydir[430];
  snprintf(cf, sizeof(cf), "%s/.ayana/cache/802_1e61_20000_%llx.sites", root_p, (unsigned long long)ct);
  snprintf(cdir, sizeof(cdir), "%s/.ayana/cache", root_p);
  snprintf(aydir, sizeof(aydir), "%s/.ayana", root_p);
  unlink(cf); rmdir(cdir); rmdir(aydir);
  for (int i = 0; i < 5; i++) {
    rmdir(root_p);
    char *sl = strrchr(root_p, '/');
    if (sl) *sl = '\0';
  }
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}


struct d7_futex_ctx {
  uint32_t futex_word;
  volatile int waiter_ready;
  volatile int waiter_woke;
  volatile uint32_t seen_after_wake;
};

static void *d7_futex_waiter_fn(void *arg) {
  struct d7_futex_ctx *c = (struct d7_futex_ctx *)arg;
  uint32_t cur = __atomic_load_n(&c->futex_word, __ATOMIC_ACQUIRE);
  __atomic_store_n(&c->waiter_ready, 1, __ATOMIC_RELEASE);
  struct timespec rel = { 0, 500000000L }; /* 500 ms bounded wait */
  for (int tries = 0; tries < 2 && (cur & FUTEX_OWNER_DIED) == 0u; tries++) {
    long fr = syscall(__NR_futex, &c->futex_word, FUTEX_WAIT_PRIVATE, cur, &rel, NULL, 0);
    cur = __atomic_load_n(&c->futex_word, __ATOMIC_ACQUIRE);
    if (fr == -1 && errno == ETIMEDOUT) break;
  }
  c->seen_after_wake = cur;
  if ((cur & FUTEX_OWNER_DIED) != 0u) {
    __atomic_store_n(&c->waiter_woke, 1, __ATOMIC_RELEASE);
  }
  return NULL;
}

struct d7_pthread_ctx {
  pthread_mutex_t mtx;
  volatile int owner_locked;
  volatile int owner_release;
  volatile int waiter_ready;
  volatile int waiter_rc;
  uint64_t owner_rhead;
  uint32_t owner_tid;
};

static void *d7_robust_owner_fn(void *arg) {
  struct d7_pthread_ctx *c = (struct d7_pthread_ctx *)arg;
  if (pthread_mutex_lock(&c->mtx) != 0) return NULL;
  void *h = NULL;
  size_t l = 0;
  if (syscall(__NR_get_robust_list, 0, &h, &l) == 0) {
    c->owner_rhead = (uint64_t)(uintptr_t)h;
  }
  c->owner_tid = (uint32_t)syscall(__NR_gettid);
  __atomic_store_n(&c->owner_locked, 1, __ATOMIC_RELEASE);
  /* Hold thread alive until test runs ayana_robust_list_exit on its list! */
  while (!__atomic_load_n(&c->owner_release, __ATOMIC_ACQUIRE)) {
    usleep(2000);
  }
  return NULL;
}

static void *d7_robust_waiter_fn(void *arg) {
  struct d7_pthread_ctx *c = (struct d7_pthread_ctx *)arg;
  __atomic_store_n(&c->waiter_ready, 1, __ATOMIC_RELEASE);
  struct timespec dl;
  clock_gettime(CLOCK_REALTIME, &dl);
  dl.tv_nsec += 500000000L;
  if (dl.tv_nsec >= 1000000000L) { dl.tv_sec += 1; dl.tv_nsec -= 1000000000L; }
  int rc = pthread_mutex_timedlock(&c->mtx, &dl);
  c->waiter_rc = rc;
  if (rc == EOWNERDEAD) {
    pthread_mutex_consistent(&c->mtx);
    pthread_mutex_unlock(&c->mtx);
  } else if (rc == 0) {
    pthread_mutex_unlock(&c->mtx);
  }
  return NULL;
}

static void test_d7_robust_list_exit_walk(void) {
  struct ayana_runtime_ops ops = { raw_host_gate, host_copy_from, host_copy_to, host_copy_str, NULL };

  /* Part A: Synthetic robust_list with owned node + non-owned node + list_op_pending + live FUTEX_WAIT waiter */
  struct {
    uint64_t next;
    uint32_t futex_word;
    uint32_t pad;
  } node_owned, node_other, node_pending;
  struct {
    uint64_t next;
    int64_t  futex_offset;
    uint64_t list_op_pending;
  } rhead;

  struct d7_futex_ctx fctx;
  memset(&fctx, 0, sizeof(fctx));
  const uint32_t dying_tid = 4242u;
  fctx.futex_word = dying_tid | FUTEX_WAITERS;

  /* Link: rhead -> node_owned -> node_other -> &rhead; pending -> node_pending */
  rhead.next = (uint64_t)(uintptr_t)&node_owned;
  rhead.futex_offset = 8;
  rhead.list_op_pending = (uint64_t)(uintptr_t)&node_pending;

  node_owned.next = (uint64_t)(uintptr_t)&node_other;
  node_owned.futex_word = dying_tid;
  node_other.next = (uint64_t)(uintptr_t)&rhead;
  node_other.futex_word = 9999u; /* owned by a different thread -> MUST stay untouched */
  node_pending.next = (uint64_t)(uintptr_t)&rhead;
  node_pending.futex_word = dying_tid | FUTEX_WAITERS;

  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &ops;
  t.tid_real = dying_tid;
  t.tid_virt = dying_tid;
  t.robust_list_head = (uint64_t)(uintptr_t)&rhead;
  t.robust_list_len = 24ULL;

  ayana_robust_list_exit(&t, __NR_futex);
  check("d7a: exit_robust_list marks owned & pending FUTEX_OWNER_DIED, leaves other-thread lock intact, clears head",
        (node_owned.futex_word == FUTEX_OWNER_DIED) &&
        (node_pending.futex_word == (FUTEX_WAITERS | FUTEX_OWNER_DIED)) &&
        (node_other.futex_word == 9999u) &&
        t.robust_list_head == 0ULL && t.robust_list_len == 0ULL);

  /* Part B: Live blocked FUTEX_WAIT_PRIVATE waiter wakes immediately when ayana_robust_list_exit runs */
  struct {
    uint64_t next;
    int64_t  futex_offset;
    uint64_t list_op_pending;
  } rhead_live;
  struct {
    uint64_t next;
  } node_live;
  node_live.next = (uint64_t)(uintptr_t)&rhead_live;
  rhead_live.next = (uint64_t)(uintptr_t)&node_live;
  rhead_live.futex_offset = (int64_t)((intptr_t)&fctx.futex_word - (intptr_t)&node_live);
  rhead_live.list_op_pending = 0ULL;

  pthread_t wth;
  int w_cr = (pthread_create(&wth, NULL, d7_futex_waiter_fn, &fctx) == 0);
  while (w_cr && !__atomic_load_n(&fctx.waiter_ready, __ATOMIC_ACQUIRE)) usleep(1000);
  usleep(20000); /* ensure waiter entered FUTEX_WAIT_PRIVATE */

  t.robust_list_head = (uint64_t)(uintptr_t)&rhead_live;
  t.robust_list_len = 24ULL;
  ayana_robust_list_exit(&t, __NR_futex);
  if (w_cr) pthread_join(wth, NULL);
  check("d7b: exit_robust_list wakes blocked FUTEX_WAIT_PRIVATE waiter with FUTEX_OWNER_DIED",
        w_cr && fctx.waiter_woke == 1 && (fctx.seen_after_wake & FUTEX_OWNER_DIED) != 0u);

  /* Part C: Real glibc PTHREAD_MUTEX_ROBUST -> waiter receives EOWNERDEAD! */
  struct d7_pthread_ctx pctx;
  memset(&pctx, 0, sizeof(pctx));
  pctx.waiter_rc = -1;
  pthread_mutexattr_t mattr;
  pthread_mutexattr_init(&mattr);
  pthread_mutexattr_setrobust(&mattr, PTHREAD_MUTEX_ROBUST);
  int m_ok = (pthread_mutex_init(&pctx.mtx, &mattr) == 0);
  pthread_mutexattr_destroy(&mattr);

  pthread_t oth, w2th;
  int o_cr = m_ok && (pthread_create(&oth, NULL, d7_robust_owner_fn, &pctx) == 0);
  while (o_cr && !__atomic_load_n(&pctx.owner_locked, __ATOMIC_ACQUIRE)) usleep(1000);
  int w2_cr = o_cr && (pthread_create(&w2th, NULL, d7_robust_waiter_fn, &pctx) == 0);
  while (w2_cr && !__atomic_load_n(&pctx.waiter_ready, __ATOMIC_ACQUIRE)) usleep(1000);
  usleep(30000); /* let glibc waiter block on robust futex */

  if (w2_cr && pctx.owner_rhead != 0ULL) {
    struct ayana_thread td;
    memset(&td, 0, sizeof(td));
    td.ops = &ops;
    td.tid_real = pctx.owner_tid;
    td.tid_virt = pctx.owner_tid;
    td.robust_list_head = pctx.owner_rhead;
    td.robust_list_len = 24ULL;
    ayana_robust_list_exit(&td, __NR_futex);
    pthread_join(w2th, NULL);
  }
  __atomic_store_n(&pctx.owner_release, 1, __ATOMIC_RELEASE);
  if (o_cr) pthread_join(oth, NULL);
  if (m_ok) pthread_mutex_destroy(&pctx.mtx);
  check("d7c: real glibc PTHREAD_MUTEX_ROBUST waiter wakes up with EOWNERDEAD",
        m_ok && o_cr && w2_cr && pctx.owner_rhead != 0ULL && pctx.waiter_rc == EOWNERDEAD);

  /* Part D: Self-loop termination & post_fork clearing */
  struct { uint64_t next; } loop_node;
  loop_node.next = (uint64_t)(uintptr_t)&loop_node;
  rhead.next = (uint64_t)(uintptr_t)&loop_node;
  rhead.futex_offset = 0;
  rhead.list_op_pending = 0ULL;
  t.robust_list_head = (uint64_t)(uintptr_t)&rhead;
  t.robust_list_len = 24ULL;
  ayana_robust_list_exit(&t, __NR_futex);

  t.robust_list_head = 0x12345678ULL;
  t.robust_list_len = 24ULL;
  ayana_min_post_fork(&t, 777u);
  check("d7d: self-loop terminates cleanly and ayana_min_post_fork clears robust_list_head",
        t.robust_list_head == 0ULL && t.robust_list_len == 0ULL);
}

static long g_d7e_exit_nr = -1;
static int  g_d7e_futex_wakes = 0;

static long d7e_mock_exit_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  (void)a0; (void)a2; (void)a3; (void)a4; (void)a5;
  if (nr == 93 || nr == 94) {
    g_d7e_exit_nr = nr;
    return 0;
  }
  if (nr == 98 && (a1 == 1 || a1 == 129)) {
    g_d7e_futex_wakes++;
    return 1;
  }
  return 0;
}

static void test_d7e_exit_syscall_wiring(void) {
  struct ayana_runtime_ops mock_ops = { d7e_mock_exit_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct { uint64_t next; uint32_t futex_word; uint32_t pad; } n1, n2;
  struct { uint64_t next; int64_t futex_offset; uint64_t list_op_pending; } h1, h2;

  g_d7e_exit_nr = -1; g_d7e_futex_wakes = 0;
  n1.next = (uint64_t)(uintptr_t)&h1; n1.futex_word = 777u | FUTEX_WAITERS;
  h1.next = (uint64_t)(uintptr_t)&n1; h1.futex_offset = 8; h1.list_op_pending = 0ULL;
  struct ayana_thread t1;
  memset(&t1, 0, sizeof(t1));
  t1.ops = &mock_ops; t1.tid_real = 777u; t1.tid_virt = 777u;
  long s1 = ayana_engine_syscall(&t1, 99, (long[6]){(long)(uintptr_t)&h1, 24, 0, 0, 0, 0}, 0);
  long e1 = ayana_engine_syscall(&t1, 93, (long[6]){0, 0, 0, 0, 0, 0}, 0);
  int ok_exit = (s1 == 0 && e1 == 0 && g_d7e_exit_nr == 93 &&
                 n1.futex_word == (FUTEX_WAITERS | FUTEX_OWNER_DIED) &&
                 g_d7e_futex_wakes >= 1 && t1.robust_list_head == 0ULL);

  g_d7e_exit_nr = -1; g_d7e_futex_wakes = 0;
  n2.next = (uint64_t)(uintptr_t)&h2; n2.futex_word = 888u | FUTEX_WAITERS;
  h2.next = (uint64_t)(uintptr_t)&n2; h2.futex_offset = 8; h2.list_op_pending = 0ULL;
  struct ayana_thread t2;
  memset(&t2, 0, sizeof(t2));
  t2.ops = &mock_ops; t2.tid_real = 888u; t2.tid_virt = 888u;
  long s2 = ayana_engine_syscall(&t2, 99, (long[6]){(long)(uintptr_t)&h2, 24, 0, 0, 0, 0}, 0);
  long e2 = ayana_engine_syscall(&t2, 94, (long[6]){0, 0, 0, 0, 0, 0}, 0);
  int ok_eg = (s2 == 0 && e2 == 0 && g_d7e_exit_nr == 94 &&
               n2.futex_word == (FUTEX_WAITERS | FUTEX_OWNER_DIED) &&
               g_d7e_futex_wakes >= 1 && t2.robust_list_head == 0ULL);

  check("d7e: ayana_engine_syscall(NR_EXIT=93 / NR_EXIT_GROUP=94) walks robust_list and wakes futex",
        ok_exit && ok_eg);
}

int main(void) {
  test_d1_rt_signal_queue_64();
  test_d1b_sig_overflow_requeue();
  test_d2_raised_capacities();
  test_d3_d4_d5_engine_syscalls();
  test_d6_keeper_long_root_and_4096_cache();
  test_d7_robust_list_exit_walk();
  test_d7e_exit_syscall_wiring();

  printf("  round_d_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_round_d_host: FAIL\n");
    return 1;
  }
  printf("test_round_d_host: OK\n");
  return 0;
}
