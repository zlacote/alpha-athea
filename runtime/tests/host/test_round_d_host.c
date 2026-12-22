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
  check("d2: mount_table supports >64 runtime mounts (80 added)", mnt_ok && mt.count >= 80u);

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

  struct ayana_runtime_ops ops = { raw_host_gate, host_copy_from, host_copy_to, host_copy_str };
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

  /* D3: set_robust_list (99) & get_robust_list (100) */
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
  long m_null  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", 0, 0, 0, 0}, 0);
  long m_empty = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"", 0, 0, 0}, 0);
  long m_none  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"none", 0, 0, 0}, 0);
  long m_bogus = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"none", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"bogusfs", 0, 0, 0}, 0);
  long m_ext4  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"/dev/sda1", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"ext4", 0, 0, 0}, 0);
  long m_tmpfs = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"tmpfs", (long)(uintptr_t)"/mnt_tmp", (long)(uintptr_t)"tmpfs", 0, 0, 0}, 0);
  long m_proc  = ayana_engine_syscall(&t, 40, (long[6]){(long)(uintptr_t)"proc", (long)(uintptr_t)"/mnt_proc", (long)(uintptr_t)"proc", 0, 0, 0}, 0);
  check("d4: mount(2) validates fstype (tmpfs/proc ok, unknown->-ENODEV, NULL->-EFAULT, empty/none->-EINVAL)",
        m_null == -EFAULT && m_empty == -EINVAL && m_none == -EINVAL &&
        m_bogus == -ENODEV && m_ext4 == -ENODEV && m_tmpfs == 0 && m_proc == 0);

  long m_rem_bad = ayana_engine_syscall(&t, 40, (long[6]){0, (long)(uintptr_t)"/not_a_mount", 0, 0x21L, 0, 0}, 0);
  long m_rem_ok  = ayana_engine_syscall(&t, 40, (long[6]){0, (long)(uintptr_t)"/mnt_tmp", 0, 0x21L, 0, 0}, 0);
  long open_ro   = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/mnt_tmp/x", O_CREAT | O_WRONLY, 0644, 0, 0}, 0);
  check("d4: mount(MS_REMOUNT|MS_RDONLY) marks mountpoint read-only (-EROFS) and rejects non-mountpoint (-EINVAL)",
        m_rem_bad == -EINVAL && m_rem_ok == 0 && open_ro == -EROFS);

  /* D5: seccomp GET_ACTION_AVAIL(RET_USER_NOTIF) & NEW_LISTENER -> -EOPNOTSUPP */
  long nnp_ok = ayana_engine_syscall(&t, 167, (long[6]){38, 1, 0, 0, 0, 0}, 0);
  uint32_t act_unotif = AYANA_SECCOMP_RET_USER_NOTIF;
  uint32_t act_errno  = AYANA_SECCOMP_RET_ERRNO;
  long avail_unotif = ayana_engine_syscall(&t, 277, (long[6]){2, 0, (long)(uintptr_t)&act_unotif, 0, 0, 0}, 0);
  long avail_errno  = ayana_engine_syscall(&t, 277, (long[6]){2, 0, (long)(uintptr_t)&act_errno, 0, 0, 0}, 0);
  struct { uint16_t len; uint16_t p[3]; uint64_t filter; } fp = { 1, {0,0,0}, 0x1000ULL };
  long new_list = ayana_engine_syscall(&t, 277, (long[6]){1, (1u << 3), (long)(uintptr_t)&fp, 0, 0, 0}, 0);
  check("d5: seccomp GET_ACTION_AVAIL(RET_USER_NOTIF) & NEW_LISTENER return -EOPNOTSUPP while RET_ERRNO returns 0",
        nnp_ok == 0 && avail_unotif == -EOPNOTSUPP && avail_errno == 0 && new_list == -EOPNOTSUPP);

  rmdir(sub_b);
  rmdir(sub_a);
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

int main(void) {
  test_d1_rt_signal_queue_64();
  test_d2_raised_capacities();
  test_d3_d4_d5_engine_syscalls();
  test_d6_keeper_long_root_and_4096_cache();

  printf("  round_d_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_round_d_host: FAIL\n");
    return 1;
  }
  printf("test_round_d_host: OK\n");
  return 0;
}
