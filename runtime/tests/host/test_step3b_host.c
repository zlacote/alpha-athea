/*
 * Host unit tests for Milestone 1, Step 3b:
 *   1. User namespace: virtual uid/gid/groups/capget/capset transitions,
 *      capability dropping on setuid(1000), unprivileged EPERM enforcement.
 *   2. Non-root DAC checks, real disk mode >= 0600/0700 rule, virtual setuid
 *      on execve (honouring no_new_privs and AT_SECURE).
 *   3. Stat/statx patching with user.ayana.meta (uid/gid/mode/rdev).
 *   4. PID namespace: identity vs pid 1 translated mode, v2r/r2v lookup,
 *      container-scoped kill(-1) and kill(-pgid) skipping init/self and never
 *      passing raw -1 to kernel.
 *   5. Step 3a anomaly fixes:
 *      - fchmodat/fchownat on /sdcard missing file -> -ENOENT (never silent 0!)
 *      - clock_settime without CAP_SYS_TIME -> -EPERM; with CAP_SYS_TIME -> 0.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include "ayana/alloc.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/ns_user.h"
#include "ayana/ns_uts_time.h"
#include "ayana/shared_state.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *label, int cond) {
  g_checks++;
  if (!cond) {
    if (g_failures < 25) fprintf(stderr, "  FAIL %s\n", label);
    g_failures++;
  }
}

static long g_kill_targets[16];
static int g_kill_count = 0;

static long mock_kill_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  if (nr == 129 /* NR_KILL */) {
    if (g_kill_count < 16) g_kill_targets[g_kill_count++] = a0;
    return 0;
  }
  return 0;
}

static long host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long hnr = nr;
  if (nr == 160) hnr = __NR_uname;
  else if (nr == 79) hnr = __NR_newfstatat;
  else if (nr == 113) hnr = __NR_clock_gettime;
  else if (nr == 17) hnr = __NR_getcwd;
  else if (nr == 78) hnr = __NR_readlinkat;
  else if (nr == 56) hnr = __NR_openat;
  else if (nr == 57) hnr = __NR_close;
  long r = syscall(hnr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static long host_copy_from(void *dst, const void *src, uint64_t len) {
  if (!src && len > 0) return -EFAULT;
  memcpy(dst, src, (size_t)len);
  return 0;
}
static long host_copy_to(void *dst, const void *src, uint64_t len) {
  if (!dst && len > 0) return -EFAULT;
  memcpy(dst, src, (size_t)len);
  return 0;
}
static long host_copy_str(char *dst, const char *src, uint64_t max_len) {
  if (!src || max_len == 0) return -EFAULT;
  size_t n = strnlen(src, (size_t)max_len);
  if (n >= max_len) return -ENAMETOOLONG;
  memcpy(dst, src, n + 1);
  return (long)n;
}

static const struct ayana_runtime_ops g_host_ops = {
    .gate = host_gate,
    .copy_from_user = host_copy_from,
    .copy_to_user = host_copy_to,
    .copy_str_from_user = host_copy_str,
};

static const struct ayana_runtime_ops g_kill_ops = {
    .gate = mock_kill_gate,
    .copy_from_user = host_copy_from,
    .copy_to_user = host_copy_to,
    .copy_str_from_user = host_copy_str,
};

static void test_user_creds_and_dac(void) {
  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &g_host_ops;

  struct ayana_creds c;
  ayana_creds_init(&c, 10515u, 10515u, 0u, 0u);
  check("user: root has CAP_SYS_ADMIN & CAP_SYS_TIME",
        ayana_creds_has_cap(&c, AYANA_CAP_SYS_ADMIN) == 1 &&
        ayana_creds_has_cap(&c, AYANA_CAP_SYS_TIME) == 1);

  uint32_t grps[2] = { 100u, 200u };
  check("user: root setgroups ok", ayana_creds_setgroups(&c, &t, 2, grps) == 0);
  uint32_t gout[4] = {0};
  check("user: getgroups == 2", ayana_creds_getgroups(&c, &t, 4, gout) == 2 && gout[0] == 100u && gout[1] == 200u);

  /* Drop to non-root uid 1000: caps must drop to 0. */
  check("user: setuid(1000) ok", ayana_creds_setuid(&c, 1000u) == 0);
  check("user: uid==1000 and caps dropped",
        c.ruid == 1000u && c.euid == 1000u && c.suid == 1000u &&
        c.cap_eff == 0ULL && c.cap_prm == 0ULL);
  check("user: unpriv setuid(0) -> EPERM", ayana_creds_setuid(&c, 0u) == -EPERM);
  check("user: unpriv setgroups -> EPERM", ayana_creds_setgroups(&c, &t, 1, grps) == -EPERM);

  /* DAC checks for uid 1000, groups {100, 200}. */
  check("dac: root-owned 0600 denied read to uid 1000",
        ayana_dac_check(&c, 0u, 0u, 0100600u, 4u) == -EACCES);
  check("dac: group-200 0640 allows read, denies write",
        ayana_dac_check(&c, 0u, 200u, 0100640u, 4u) == 0 &&
        ayana_dac_check(&c, 0u, 200u, 0100640u, 2u) == -EACCES);
  check("dac: owned by 1000 0600 allows rw",
        ayana_dac_check(&c, 1000u, 0u, 0100600u, 6u) == 0);

  /* Disk mode rule >= 0600 file, >= 0700 dir. */
  uint32_t dm = 0;
  check("disk_mode: 0440 file -> 0640 + xattr needed",
        ayana_disk_mode_for_virt(0440u, 0, &dm) == 1 && dm == 0640u);
  check("disk_mode: 0555 dir -> 0755 + xattr needed",
        ayana_disk_mode_for_virt(0555u, 1, &dm) == 1 && dm == 0755u);
  check("disk_mode: 0644 file -> 0644, no xattr needed",
        ayana_disk_mode_for_virt(0644u, 0, &dm) == 0 && dm == 0644u);

  /* Virtual setuid on execve: blocked when no_new_privs=1, honoured when 0. */
  int sec = 0;
  struct ayana_creds c_nnp = c;
  ayana_creds_apply_exec(&c_nnp, 0u, 0u, 0104755u, 1u /* nnp=1 */, &sec);
  check("exec setuid: blocked by no_new_privs", c_nnp.euid == 1000u && sec == 0);

  struct ayana_creds c_suid = c;
  ayana_creds_apply_exec(&c_suid, 0u, 0u, 0104755u, 0u /* nnp=0 */, &sec);
  check("exec setuid: elevates euid to 0 + AT_SECURE=1",
        c_suid.euid == 0u && c_suid.ruid == 1000u && sec == 1 &&
        ayana_creds_has_cap(&c_suid, AYANA_CAP_SYS_ADMIN) == 1);

  /* capget / capset v3. */
  struct ayana_cap_header ch = { AYANA_LINUX_CAP_VER_3, 0 };
  struct ayana_cap_data cd[2];
  memset(cd, 0, sizeof(cd));
  check("capget ok", ayana_creds_capget(&c_suid, &t, &ch, cd) == 0 && cd[0].effective != 0u);
  cd[0].effective &= ~(1u << AYANA_CAP_SYS_TIME);
  check("capset drop CAP_SYS_TIME ok",
        ayana_creds_capset(&c_suid, &t, &ch, cd) == 0 &&
        ayana_creds_has_cap(&c_suid, AYANA_CAP_SYS_TIME) == 0);
  cd[0].permitted = 0xffffffffu;
  cd[1].permitted = 0xffffffffu;
  /* Try raising a dropped permitted bit back -> EPERM. */
  cd[0].permitted &= ~(1u << AYANA_CAP_SYS_TIME);
  cd[0].effective &= ~(1u << AYANA_CAP_SYS_TIME);
  check("capset drop perm bit ok", ayana_creds_capset(&c_suid, &t, &ch, cd) == 0);
  cd[0].permitted |= (1u << AYANA_CAP_SYS_TIME);
  check("capset raise perm bit -> EPERM", ayana_creds_capset(&c_suid, &t, &ch, cd) == -EPERM);

  /* Stat patching: app uid 10515 -> 0, xattr overrides uid/gid/mode/rdev. */
  uint8_t st[AYANA_STAT_SIZE];
  memset(st, 0, sizeof(st));
  uint32_t au = 10515u, mo = 0100640u;
  memcpy(st + AYANA_STAT_UID_OFF, &au, 4); memcpy(st + AYANA_STAT_GID_OFF, &au, 4); memcpy(st + AYANA_STAT_MODE_OFF, &mo, 4);
  struct ayana_xattr_meta xm;
  memset(&xm, 0, sizeof(xm));
  xm.magic = AYANA_XATTR_META_MAGIC;
  xm.flags = AYANA_META_F_HAS_UID | AYANA_META_F_HAS_MODE;
  xm.uid = 1000u; xm.mode = 0440u;
  ayana_stat_patch_aarch64(st, 10515u, 10515u, &xm, 0);
  uint32_t out_u = 0, out_g = 0, out_m = 0;
  memcpy(&out_u, st + AYANA_STAT_UID_OFF, 4); memcpy(&out_g, st + AYANA_STAT_GID_OFF, 4); memcpy(&out_m, st + AYANA_STAT_MODE_OFF, 4);
  check("stat_patch: uid=1000 gid=0 mode=0100440",
        out_u == 1000u && out_g == 0u && out_m == 0100440u);
}

static long getpgid_5021_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return (nr == 155 && a0 == 5021) ? 6666 : -ESRCH;
}

static void test_pid_ns_and_kill_scoping(void) {
  int fd = (int)syscall(__NR_memfd_create, "ayana-pid-test", 0);
  check("pid: memfd", fd >= 0);
  uint64_t sz = 16384u;
  check("pid: ftruncate", ftruncate(fd, (off_t)sz) == 0);
  uint8_t *rw = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)rw;
  ayana_shstate_writer_init(hdr, 1u, sz);
  ayana_shstate_writer_config_table(hdr, AYANA_TBL_PROCS, sizeof(struct ayana_sh_proc), 16u, 4096u, 8192u);
  ayana_shstate_writer_config_table(hdr, AYANA_TBL_NAMESPACES, sizeof(struct ayana_sh_ns), 4u, 12288u, 14336u);

  uint32_t drf = 0;
  struct ayana_sh_ns *n = (struct ayana_sh_ns *)ayana_shstate_writer_begin_draft(rw, sz, AYANA_TBL_NAMESPACES, &drf);
  memset(n, 0, 2u * sizeof(*n));
  n[0].ns_id = 2u; n[0].kind = AYANA_NS_PID; n[0].u.pid.init = 5030u; n[0].u.pid.parent = 1u;
  n[1].ns_id = 3u; n[1].kind = AYANA_NS_PID; n[1].u.pid.init = 5040u; n[1].u.pid.parent = 2u;
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_NAMESPACES, drf, 2u);
  struct ayana_sh_proc *p = (struct ayana_sh_proc *)ayana_shstate_writer_begin_draft(rw, sz, AYANA_TBL_PROCS, &drf);
  memset(p, 0, 5u * sizeof(*p));
  /* 0: init (vpid 1, rpid 5000, ns 1) */
  p[0].pid_virt = 1u;   p[0].pid_real = 5000u; p[0].pgid_virt = 1u;   p[0].ns_pid = 1u; p[0].flags = AYANA_SHPROC_F_ALIVE;
  /* 1: caller (vpid 5010, rpid 5010, ns 1) */
  p[1].pid_virt = 5010u; p[1].pid_real = 5010u; p[1].pgid_virt = 5010u; p[1].ns_pid = 1u; p[1].flags = AYANA_SHPROC_F_ALIVE;
  /* 2: sibling in ns 1 (vpid 5020, rpid 5020, pgid 5010) */
  p[2].pid_virt = 5020u; p[2].pid_real = 5020u; p[2].pgid_virt = 5010u; p[2].ns_pid = 1u; p[2].flags = AYANA_SHPROC_F_ALIVE;
  /* 3: the first process of the process namespace 2 (vpid 5030, rpid 5030) */
  p[3].pid_virt = 5030u; p[3].pid_real = 5030u; p[3].pgid_virt = 5010u; p[3].ns_pid = 2u; p[3].flags = AYANA_SHPROC_F_ALIVE;
  /* 4: the first process of namespace 3, which is inside 2 */
  p[4].pid_virt = 5040u; p[4].pid_real = 5040u; p[4].pgid_virt = 5040u; p[4].ns_pid = 3u; p[4].flags = AYANA_SHPROC_F_ALIVE;
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_PROCS, drf, 5u);

  struct ayana_shstate_view view = { fd, 0, rw, sz, sz };
  struct ayana_pid_state ps;
  ayana_pid_init(&ps, 5010u, 5010u, 1u, 5010u, 5010u);

  check("pid: v2r(1) == 5000", ayana_pid_v2r(&ps, &view, 1u) == 5000u);
  check("pid: r2v(5000) == 1", ayana_pid_r2v(&ps, &view, 5000u) == 1u);

  struct ayana_thread tk;
  memset(&tk, 0, sizeof(tk));
  tk.ops = &g_kill_ops;
  struct ayana_creds root;
  ayana_creds_init(&root, 0u, 0u, 0u, 0u);

  g_kill_count = 0;
  check("pid: kill(-1) signals all but init=1 and self=5010, also those in namespaces below",
        ayana_pid_kill(&tk, &ps, &view, -1, 15, 0u, &root, 129) == 0 &&
        g_kill_count == 3 && g_kill_targets[0] == 5020L && g_kill_targets[1] == 5030L && g_kill_targets[2] == 5040L);

  g_kill_count = 0;
  check("pid: kill(-5010) signals the whole group, the caller last",
        ayana_pid_kill(&tk, &ps, &view, -5010, 15, 0u, &root, 129) == 0 &&
        g_kill_count == 3 && g_kill_targets[0] == 5020L && g_kill_targets[1] == 5030L && g_kill_targets[2] == 5010L);

  /* As the first process of namespace 2 has it. */
  struct ayana_pid_state in2;
  ayana_pid_init(&in2, 5030u, 5030u, 0u, 5010u, 5010u);
  in2.ns_id = 2u;
  in2.nr = 1u;
  check("pid: 1 is the first process of the namespace", ayana_pid_v2r(&in2, &view, 1u) == 5030u && ayana_pid_r2v(&in2, &view, 5030u) == 1u);
  check("pid: who is outside is not there", ayana_pid_v2r(&in2, &view, 5020u) == 0u && ayana_pid_r2v(&in2, &view, 5020u) == 0u &&
        ayana_pid_kill(&tk, &in2, &view, 5020, 15, 0u, &root, 129) == -ESRCH);
  check("pid: nor by the number the first one has outside", ayana_pid_v2r(&in2, &view, 5030u) == 0u);
  check("pid: who is further in is", ayana_pid_v2r(&in2, &view, 5040u) == 5040u && ayana_pid_in_ns(&view, 3u, 5040u) == 1u &&
        ayana_pid_in_ns(&view, 3u, 5030u) == 0u && ayana_pid_of_ns(&view, 3u, 1u) == 5040u);
  g_kill_count = 0;
  check("pid: kill(-1) stays inside",
        ayana_pid_kill(&tk, &in2, &view, -1, 15, 0u, &root, 129) == 0 && g_kill_count == 1 && g_kill_targets[0] == 5040L);
  g_kill_count = 0;
  check("pid: a spared process gets nothing",
        ayana_pid_kill(&tk, &ps, &view, 5020, 9, 5020u, &root, 129) == 0 && g_kill_count == 0);

  /* Group 5555: its leader is gone and has no row, member 5021 is left. */
  p = (struct ayana_sh_proc *)ayana_shstate_writer_begin_draft(rw, sz, AYANA_TBL_PROCS, &drf);
  memset(p, 0, sizeof(*p));
  p[0].pid_virt = 5021u; p[0].pid_real = 5021u; p[0].pgid_virt = 5555u; p[0].ns_pid = 1u;
  p[0].flags = AYANA_SHPROC_F_ALIVE;
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_PROCS, drf, 1u);
  check("pid: a group without its leader resolves through a member",
        ayana_pid_pgid_v2r(&ps, &view, 5555u, getpgid_5021_gate, 155) == 6666u &&
        ayana_pid_pgid_v2r(&ps, &view, 5556u, getpgid_5021_gate, 155) == 0u);

  munmap(rw, sz);
  close(fd);
}

static void test_step3a_anomaly_fixes(void) {
  static uint8_t pool_buf[262144] __attribute__((aligned(16)));
  struct ayana_alloc_pool pool;
  struct ayana_arena arena;
  ayana_alloc_pool_init(&pool, pool_buf, sizeof(pool_buf));
  ayana_arena_init(&arena, &pool);

  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &g_host_ops;
  t.arena = &arena;
  t.page_size = 4096u;

  struct ayana_min_setup_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.pool = &pool;
  scfg.arena = &arena;
  scfg.brk_base = 0x20000000ULL;
  scfg.real_nofile_max = 4096u;
  scfg.init_nofile_cur = 1024u;
  scfg.root_real = "/tmp";
  scfg.root_kreal = "/tmp";
  scfg.root_fd = -1;
  scfg.init_dumpable = 1u;
  ayana_min_engine_setup(&t, &scfg);

  /* Anomaly 1: fchmodat / fchownat on missing file under /sdcard -> -ENOENT! */
  const char *missing = "/sdcard/ayana-definitely-missing-99999";
  long a_chmod[6] = { -100, (long)(uintptr_t)missing, 0644, 0, 0, 0 };
  long a_chown[6] = { -100, (long)(uintptr_t)missing, 0, 0, 0, 0 };
  check("fix1: fchmodat /sdcard/missing -> ENOENT", ayana_engine_syscall(&t, 53, a_chmod, 0) == -ENOENT);
  check("fix1: fchownat /sdcard/missing -> ENOENT", ayana_engine_syscall(&t, 54, a_chown, 0) == -ENOENT);

  /* Anomaly 3: clock_settime allowed for virtual root (has CAP_SYS_TIME),
   * denied with -EPERM after dropping to uid 1000! */
  struct ayana_timespec want = { 1800000000LL, 0LL };
  long a_settime[6] = { 0, (long)(uintptr_t)&want, 0, 0, 0, 0 };
  check("fix3: clock_settime as root (CAP_SYS_TIME) -> 0",
        ayana_engine_syscall(&t, 112, a_settime, 0) == 0);

  long a_setuid[6] = { 1000, 0, 0, 0, 0, 0 };
  check("fix3: setuid(1000) drops CAP_SYS_TIME", ayana_engine_syscall(&t, 146, a_setuid, 0) == 0);
  check("fix3: clock_settime as uid 1000 -> EPERM",
        ayana_engine_syscall(&t, 112, a_settime, 0) == -EPERM);
}


static int g_xattr_unlink_called = 0;
static long g_last_wait4_pid = 0;
static long g_last_waitid_id = 0;
static int32_t g_last_ioctl_spgrp = 0;

static long mock_noxattr_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  if (nr == 6 /* NR_LSETXATTR */ || nr == 7 /* NR_FSETXATTR */) return -EOPNOTSUPP;
  if (nr == 9 /* NR_LGETXATTR */ || nr == 10 /* NR_FGETXATTR */) return -ENODATA;
  if (nr == 79 /* NR_NEWFSTATAT */) {
    const char *p = (const char *)(uintptr_t)a1;
    if (p && strstr(p, "new_creat") != NULL) return -ENOENT;
    uint8_t *st = (uint8_t *)(uintptr_t)a2;
    memset(st, 0, 128);
    uint32_t m = 0100644u;
    memcpy(st + 16, &m, 4);
    memcpy(st + 24, &m, 4);
    return 0;
  }
  if (nr == 29 /* NR_IOCTL */) {
    unsigned long cmd = (unsigned long)(uint32_t)a1;
    if (cmd == 0x540fUL || cmd == 0x5429UL) { *(int32_t *)(uintptr_t)a2 = 4200; return 0; }
    if (cmd == 0x5410UL) { g_last_ioctl_spgrp = *(const int32_t *)(uintptr_t)a2; return 0; }
    return -ENOTTY;
  }
  if (nr == 260 /* NR_WAIT4 */) {
    g_last_wait4_pid = a0;
    return 0;
  }
  if (nr == 95 /* NR_WAITID */) {
    g_last_waitid_id = a1;
    uint8_t *infop = (uint8_t *)(uintptr_t)a2;
    if (infop) {
      int32_t reaped = (int32_t)a1;
      memcpy(infop + 16, &reaped, sizeof(reaped));
    }
    return 0;
  }
  if (nr == 53 /* NR_FCHMODAT */) return 0;
  if (nr == 56 /* NR_OPENAT */) return 42;
  if (nr == 57 /* NR_CLOSE */) return 0;
  if (nr == 35 /* NR_UNLINKAT */) { g_xattr_unlink_called++; return 0; }
  return 0;
}

static const struct ayana_runtime_ops g_noxattr_ops = {
    .gate = mock_noxattr_gate,
    .copy_from_user = host_copy_from,
    .copy_to_user = host_copy_to,
    .copy_str_from_user = host_copy_str,
};

static void test_step3b_anomalies_ab(void) {
  /* Anomaly A: standalone mode kill/v2r must NEVER forward unknown foreign PIDs! */
  struct ayana_pid_state ps;
  ayana_pid_init(&ps, 1000u, 1000u, 1u, 1000u, 1000u);
  check("fixA: v2r unknown pid without shstate -> 0", ayana_pid_v2r(&ps, NULL, 99999u) == 0u);
  ayana_pid_record_local_child(&ps, 1001u);
  check("fixA: v2r recorded local child -> 1001", ayana_pid_v2r(&ps, NULL, 1001u) == 1001u);

  struct ayana_thread tk;
  memset(&tk, 0, sizeof(tk));
  tk.ops = &g_kill_ops;
  struct ayana_creds root;
  ayana_creds_init(&root, 0u, 0u, 0u, 0u);
  g_kill_count = 0;
  check("fixA: standalone kill(foreign pid 99999) -> ESRCH (0 gate calls)",
        ayana_pid_kill(&tk, &ps, NULL, 99999, 15, 0u, &root, 129) == -ESRCH && g_kill_count == 0);
  check("fixA: standalone kill(local child 1001) -> 0",
        ayana_pid_kill(&tk, &ps, NULL, 1001, 15, 0u, &root, 129) == 0 &&
        g_kill_count == 1 && g_kill_targets[0] == 1001L);
  ayana_pid_forget_local_child(&ps, 1001u);
  check("fixA: forgotten child kill -> ESRCH",
        ayana_pid_kill(&tk, &ps, NULL, 1001, 15, 0u, &root, 129) == -ESRCH);

  /* Anomaly B: xattr write failures must NOT return silent 0, and mknodat must unlink. */
  static uint8_t pbuf[262144] __attribute__((aligned(16)));
  struct ayana_alloc_pool pool;
  struct ayana_arena arena;
  ayana_alloc_pool_init(&pool, pbuf, sizeof(pbuf));
  ayana_arena_init(&arena, &pool);

  struct ayana_thread tx;
  memset(&tx, 0, sizeof(tx));
  tx.ops = &g_noxattr_ops;
  tx.arena = &arena;
  tx.page_size = 4096u;
  struct ayana_min_setup_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.pool = &pool;
  scfg.arena = &arena;
  scfg.brk_base = 0x20000000ULL;
  scfg.real_nofile_max = 4096u;
  scfg.init_nofile_cur = 1024u;
  scfg.init_dumpable = 1u;
  ayana_min_engine_setup(&tx, &scfg);

  const char *f = "/tmp/fake_noxattr";
  long a_mod[6] = { -100, (long)(uintptr_t)f, 0440, 0, 0, 0 };
  long a_own[6] = { -100, (long)(uintptr_t)f, 1000, 1000, 0, 0 };
  long a_mkn[6] = { -100, (long)(uintptr_t)f, 0020666, (1L << 8) | 3L, 0, 0 };
  check("fixB: fchmodat(0440) without xattr -> -EOPNOTSUPP",
        ayana_engine_syscall(&tx, 53, a_mod, 0) == -EOPNOTSUPP);
  check("fixB: fchownat without xattr -> -EOPNOTSUPP",
        ayana_engine_syscall(&tx, 54, a_own, 0) == -EOPNOTSUPP);
  g_xattr_unlink_called = 0;
  check("fixB: mknodat without xattr -> -EOPNOTSUPP + unlinks placeholder",
        ayana_engine_syscall(&tx, 33, a_mkn, 0) == -EOPNOTSUPP && g_xattr_unlink_called == 1);

  const char *fnew = "/tmp/new_creat_noxattr";
  long a_ocr[6] = { -100, (long)(uintptr_t)fnew, O_WRONLY | O_CREAT, 0440, 0, 0 };
  g_xattr_unlink_called = 0;
  check("fixB2: openat(O_CREAT,0440) without xattr -> -EOPNOTSUPP + unlinks",
        ayana_engine_syscall(&tx, 56, a_ocr, 0) == -EOPNOTSUPP && g_xattr_unlink_called == 1);

  /* Tail 2 + WNOWAIT: waitid(WNOWAIT) keeps local child; real waitid forgets it. */
  ayana_min_record_child(&tx, 7777u);
  uint8_t fake_si[128];
  memset(fake_si, 0, sizeof(fake_si));
  long a_wid_nw[6] = { 1 /* P_PID */, 7777, (long)(uintptr_t)fake_si, 4 | 0x01000000 /* WEXITED|WNOWAIT */, 0, 0 };
  long a_wid[6] = { 1 /* P_PID */, 7777, (long)(uintptr_t)fake_si, 4 /* WEXITED */, 0, 0 };
  long a_kil[6] = { 7777, 0, 0, 0, 0, 0 };
  check("fixA2a: waitid(WNOWAIT) does NOT forget local child 7777",
        ayana_engine_syscall(&tx, 95, a_wid_nw, 0) == 0 &&
        ayana_engine_syscall(&tx, 129, a_kil, 0) == 0);
  check("fixA2b: waitid(WEXITED) forgets local child 7777",
        ayana_engine_syscall(&tx, 95, a_wid, 0) == 0 &&
        ayana_engine_syscall(&tx, 129, a_kil, 0) == -ESRCH);

  /* Remark 3: wait4(-vpgid) and waitid(P_PGID, vpgid) translate virtual pgid -> real pgid. */
  struct ayana_thread tp;
  memset(&tp, 0, sizeof(tp));
  tp.ops = &g_noxattr_ops;
  tp.arena = &arena;
  tp.page_size = 4096u;
  tp.pid_real = 4200u;
  tp.pid_virt = 1u;
  struct ayana_min_setup_cfg pcfg = scfg;
  pcfg.pgid_virt = 1u;
  pcfg.sid_virt = 1u;
  ayana_min_engine_setup(&tp, &pcfg);
  long a_w4pg[6] = { -1, 0, 0, 0, 0, 0 }; /* -1 is ANY, stays -1; test 0 and -pgid! */
  a_w4pg[0] = 0; /* wait4(0): the kernel resolves the caller's own group */
  g_last_wait4_pid = 99;
  ayana_engine_syscall(&tp, 260, a_w4pg, 0);
  check("fix3: wait4(0) waits for the caller's own real group", g_last_wait4_pid == 0L);
  a_w4pg[0] = -1;
  ayana_engine_syscall(&tp, 260, a_w4pg, 0);
  check("fix3: wait4(-1) stays -1", g_last_wait4_pid == -1L);
  long a_widpg[6] = { 2 /* P_PGID */, 1, (long)(uintptr_t)fake_si, 4, 0, 0 };
  g_last_waitid_id = 0;
  ayana_engine_syscall(&tp, 95, a_widpg, 0);
  check("fix3: waitid(P_PGID, 1) translates virtual pgid 1 -> 4200", g_last_waitid_id == 4200L);
  long a_w4unk[6] = { -8888, 0, 0, 0, 0, 0 };
  long a_widunk[6] = { 2 /* P_PGID */, 8888, (long)(uintptr_t)fake_si, 4, 0, 0 };
  check("fix3b: wait4(-unknown_pgid) & waitid(P_PGID, unknown) -> -ECHILD",
        ayana_engine_syscall(&tp, 260, a_w4unk, 0) == -ECHILD &&
        ayana_engine_syscall(&tp, 95, a_widunk, 0) == -ECHILD);

  /* Terminal job-control ioctl PID translation (TIOCGPGRP, TIOCSPGRP, TIOCGSID). */
  int32_t got_pg = 0, got_sid = 0, set_pg = 1, bad_pg = 9999;
  long a_gp[6] = { 0, 0x540fL, (long)(uintptr_t)&got_pg, 0, 0, 0 };
  long a_gs[6] = { 0, 0x5429L, (long)(uintptr_t)&got_sid, 0, 0, 0 };
  long a_sp[6] = { 0, 0x5410L, (long)(uintptr_t)&set_pg, 0, 0, 0 };
  long a_bp[6] = { 0, 0x5410L, (long)(uintptr_t)&bad_pg, 0, 0, 0 };
  g_last_ioctl_spgrp = 0;
  check("ioctl: TIOCGPGRP/TIOCGSID translate real 4200 -> virt 1",
        ayana_engine_syscall(&tp, 29, a_gp, 0) == 0 && got_pg == 1 &&
        ayana_engine_syscall(&tp, 29, a_gs, 0) == 0 && got_sid == 1);
  check("ioctl: TIOCSPGRP translates virt 1 -> real 4200, rejects unknown with -EPERM",
        ayana_engine_syscall(&tp, 29, a_sp, 0) == 0 && g_last_ioctl_spgrp == 4200 &&
        ayana_engine_syscall(&tp, 29, a_bp, 0) == -EPERM);

  /* Regression: Android census marks setgroups(159)/setresgid(149)/setuid(146)/sethostname(161)
   * as platform-killed, yet our userspace emulators MUST still run instead of returning -ENOSYS,
   * while unemulated platform-blocked syscalls (pkey_alloc=289, cachestat=451) still return -ENOSYS! */
  struct ayana_syscall_mask pb;
  ayana_mask_zero(&pb);
  ayana_mask_set(&pb, 159u);
  ayana_mask_set(&pb, 149u);
  ayana_mask_set(&pb, 146u);
  ayana_mask_set(&pb, 161u);
  ayana_mask_set(&pb, 289u);
  ayana_mask_set(&pb, 451u);
  tp.platform_blocked = &pb;
  uint32_t g_list[1] = { 65534u };
  long a_sg[6]  = { 1, (long)(uintptr_t)g_list, 0, 0, 0, 0 };
  long a_rg[6]  = { -1, 65534, -1, 0, 0, 0 };
  long a_rg0[6] = { -1, 0, -1, 0, 0, 0 };
  long a_sh[6]  = { (long)(uintptr_t)"apt-ok", 6, 0, 0, 0, 0 };
  long a_z[6]   = { 0, 0, 0, 0, 0, 0 };
  check("census+emu: setgroups/setresgid/sethostname succeed even when in platform_blocked",
        ayana_engine_syscall(&tp, 159, a_sg, 0) == 0 &&
        ayana_engine_syscall(&tp, 149, a_rg, 0) == 0 &&
        ayana_engine_syscall(&tp, 149, a_rg0, 0) == 0 &&
        ayana_engine_syscall(&tp, 161, a_sh, 0) == 0);
  check("census+emu: unemulated platform_blocked 289 & 451 still return -ENOSYS",
        ayana_engine_syscall(&tp, 289, a_z, 0) == -ENOSYS &&
        ayana_engine_syscall(&tp, 451, a_z, 0) == -ENOSYS);
  tp.platform_blocked = NULL;

  /* Regression: when keeper reassigns vpid 1 -> 2 for a second session,
   * pgid_virt and sid_virt MUST follow so bash's getpgrp() == tcgetpgrp()! */
  ayana_min_update_pid_virt(&tp, 2u);
  int32_t pg_after = 0;
  long a_gp2[6] = { 0, 0x540fL, (long)(uintptr_t)&pg_after, 0, 0, 0 };
  long a_gpg0[6] = { 0, 0, 0, 0, 0, 0 };
  uint8_t a64_st[AYANA_STAT_SIZE];
  memset(a64_st, 0, sizeof(a64_st));
  struct ayana_xattr_meta nlm;
  memset(&nlm, 0, sizeof(nlm));
  nlm.magic = AYANA_XATTR_META_MAGIC;
  nlm.flags = AYANA_META_F_HAS_NLINK;
  nlm.nlink = 3u;
  ayana_stat_patch_aarch64(a64_st, 10515u, 10515u, &nlm, 0);
  uint32_t patched_nl = 0u;
  memcpy(&patched_nl, a64_st + AYANA_STAT_NLINK_OFF, 4u);
  check("stat_patch: nlink patched to 3", patched_nl == 3u);
  check("pid_reassign: vpid 1->2 updates pgid/sid and matches TIOCGPGRP",
        ayana_engine_syscall(&tp, 172 /* getpid */, a_gpg0, 0) == 2 &&
        ayana_engine_syscall(&tp, 155 /* getpgid(0) */, a_gpg0, 0) == 2 &&
        ayana_engine_syscall(&tp, 156 /* getsid(0) */, a_gpg0, 0) == 2 &&
        ayana_engine_syscall(&tp, 29, a_gp2, 0) == 0 && pg_after == 2);
}

int main(void) {
  test_user_creds_and_dac();
  test_pid_ns_and_kill_scoping();
  test_step3a_anomaly_fixes();
  test_step3b_anomalies_ab();
  printf("  step3b_host: %d checks, %d failures\n", g_checks, g_failures);
  printf("test_step3b_host: %s\n", g_failures == 0 ? "OK" : "FAIL");
  return g_failures == 0 ? 0 : 1;
}
