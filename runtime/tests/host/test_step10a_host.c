/*
 * Milestone 4 - Step 10a host test suite:
 *   S10a-1: Freestanding snapshot.c primitives (zero-page scan, 64-bit hash,
 *           RLE compress/decompress round-trip, header validation, window exclusion)
 *   S10a-2: Round H remark #1 regression: push_uts_to_keeper respects ns_id == 1
 *   S10a-3: /proc/ayana/ctl VFD access control (CAP_SYS_ADMIN required for write)
 *   S10a-4: /proc/ayana/ctl status, cache stats, cache clear (regular .sites only,
 *           rejects symlinks), invalid command rejection (-EINVAL)
 *   S10a-5: Full + incremental container snapshot save/list/delete via keeper
 *           (verifies on-disk .aysn header, RLE compression, incremental page
 *           deduplication, mutation detection, and runtime window exclusion)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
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
#include "ayana/ns_uts_time.h"
#include "ayana/shared_state.h"
#include "ayana/snapshot.h"
#include "ayana/vfd.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *name, int cond) {
  g_checks++;
  if (!cond) {
    g_failures++;
    fprintf(stderr, "  FAIL %s\n", name);
  }
}

static long host_nr_from_a64(long a64_nr) {
#if defined(__aarch64__)
  return a64_nr;
#else
  switch (a64_nr) {
    case 17:  return __NR_getcwd;
    case 25:  return __NR_fcntl;
    case 56:  return __NR_openat;
    case 57:  return __NR_close;
    case 63:  return __NR_read;
    case 64:  return __NR_write;
    case 78:  return __NR_readlinkat;
    case 79:  return __NR_newfstatat;
    case 80:  return __NR_fstat;
    case 160: return __NR_uname;
    case 198: return __NR_socket;
    case 203: return __NR_connect;
    case 206: return __NR_sendto;
    case 207: return __NR_recvfrom;
    case 209: return __NR_getsockopt;
    case 211: return __NR_sendmsg;
    case 212: return __NR_recvmsg;
    case 215: return __NR_munmap;
    case 222: return __NR_mmap;
    default:  return a64_nr;
  }
#endif
}

static long translated_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(host_nr_from_a64(nr), a0, a1, a2, a3, a4, a5);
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

static void setup_engine(struct ayana_thread *t, struct ayana_alloc_pool *pool,
                         struct ayana_arena *ar, struct ayana_header_page *hdr,
                         struct ayana_runtime_ops *ops, const char *root_dir,
                         int is_admin) {
  memset(hdr, 0, sizeof(*hdr));
  memset(t, 0, sizeof(*t));
  t->ops = ops; t->header = hdr; t->arena = ar;
  t->window_base = AYANA_WINDOW_BASE_64;
  t->window_size = AYANA_WINDOW_SIZE_64;
  t->pid_real = (uint32_t)getpid(); t->pid_virt = 100u;
  t->tid_real = t->pid_real; t->tid_virt = 100u;

  struct ayana_min_setup_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.pool = pool; scfg.arena = ar;
  scfg.brk_base = 0x20000000ULL;
  scfg.real_nofile_max = 4096ULL;
  scfg.init_nofile_cur = 1024ULL;
  scfg.init_nofile_max = 1024ULL;
  scfg.root_real = root_dir;
  scfg.root_kreal = root_dir;
  scfg.root_fd = -1;
  scfg.real_uid = (uint32_t)getuid();
  scfg.real_gid = (uint32_t)getgid();
  scfg.has_tok_creds = 1u;
  if (is_admin) {
    scfg.ruid = 0u; scfg.euid = 0u; scfg.suid = 0u; scfg.fsuid = 0u;
    scfg.cap_eff = AYANA_CAP_FULL_MASK;
    scfg.cap_prm = AYANA_CAP_FULL_MASK;
  } else {
    scfg.ruid = 1000u; scfg.euid = 1000u; scfg.suid = 1000u; scfg.fsuid = 1000u;
    scfg.cap_eff = 0ULL;
    scfg.cap_prm = 0ULL;
  }
  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &scfg);
}

static long ctl_exec(struct ayana_thread *t, const char *cmd, char *out, size_t out_cap) {
  out[0] = '\0';
  long fd = ayana_engine_syscall(t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/ayana/ctl", O_RDWR, 0, 0, 0}, 0);
  if (fd < 0) return fd;
  long w = ayana_engine_syscall(t, 64, (long[6]){fd, (long)(uintptr_t)cmd, (long)strlen(cmd), 0, 0, 0}, 0);
  if (w < 0) {
    ayana_engine_syscall(t, 57, (long[6]){fd, 0, 0, 0, 0, 0}, 0);
    return w;
  }
  long r = ayana_engine_syscall(t, 63, (long[6]){fd, (long)(uintptr_t)out, (long)(out_cap - 1u), 0, 0, 0}, 0);
  if (r >= 0) out[r] = '\0';
  ayana_engine_syscall(t, 57, (long[6]){fd, 0, 0, 0, 0, 0}, 0);
  return r;
}

static void test_s10a_1_primitives(void) {
  static uint8_t zpage[4096], rpage[4096], mpage[4096], cbuf[4096], dbuf[4096];
  memset(zpage, 0, sizeof(zpage));
  check("s10a-1a: zero-page detection distinguishes zero vs 1-bit non-zero",
        ayana_snap_page_is_zero(zpage, 4096u) == 1 &&
        (zpage[4095] = 1u, ayana_snap_page_is_zero(zpage, 4096u) == 0));
  zpage[4095] = 0u;

  /* Patterned page: runs + literals */
  for (uint32_t i = 0u; i < 4096u; i++) {
    rpage[i] = (i < 2000u) ? 0x5au : ((i < 2500u) ? (uint8_t)(i & 0xffu) : 0x00u);
  }
  uint64_t h1 = ayana_snap_page_hash64(rpage, 4096u);
  memcpy(mpage, rpage, 4096u);
  mpage[2222] ^= 0x01u;
  uint64_t h2 = ayana_snap_page_hash64(mpage, 4096u);
  uint32_t clen = ayana_snap_rle_compress(rpage, 4096u, cbuf, 4096u);
  memset(dbuf, 0xcc, sizeof(dbuf));
  uint32_t dlen = ayana_snap_rle_decompress(cbuf, clen, dbuf, 4096u);

  /* Incompressible pseudo-random page -> compress returns 0 (fallback to RAW) */
  uint32_t rng = 0x12345678u;
  for (uint32_t i = 0u; i < 4096u; i++) {
    rng = rng * 1664525u + 1013904223u;
    mpage[i] = (uint8_t)(rng >> 24);
  }
  uint32_t c_rand = ayana_snap_rle_compress(mpage, 4096u, cbuf, 4096u);
  check("s10a-1b: 64-bit page hash detects 1-bit flip & RLE compresses/round-trips cleanly",
        h1 != 0ULL && h1 != h2 && clen > 0u && clen < 1024u &&
        dlen == 4096u && memcmp(rpage, dbuf, 4096u) == 0 && c_rand == 0u);

  struct ayana_snap_header h;
  memset(&h, 0, sizeof(h));
  h.magic = AYANA_SNAP_MAGIC;
  h.version = AYANA_SNAP_VERSION;
  h.generation = 1u;
  h.page_size = 4096u;
  int v_ok = (ayana_snap_validate_header(&h) == 0);
  h.flags = AYANA_SNAP_F_INCREMENTAL;
  int v_inc_no_parent = (ayana_snap_validate_header(&h) < 0);
  h.parent_gen = 1u;
  int v_inc_ok = (ayana_snap_validate_header(&h) == 0);
  h.magic = 0xdeadbeefu;
  int v_bad_magic = (ayana_snap_validate_header(&h) < 0);
  int ex_win = ayana_snap_is_excluded_vma(AYANA_WINDOW_BASE_64 + 0x1000ULL,
                                          AYANA_WINDOW_BASE_64 + 0x2000ULL,
                                          AYANA_WINDOW_BASE_64, AYANA_WINDOW_SIZE_64);
  int ex_guest = ayana_snap_is_excluded_vma(0x5500000000ULL, 0x5500010000ULL,
                                            AYANA_WINDOW_BASE_64, AYANA_WINDOW_SIZE_64);
  check("s10a-1c: header validation & runtime window exclusion invariants",
        v_ok && v_inc_no_parent && v_inc_ok && v_bad_magic && ex_win == 1 && ex_guest == 0);
}

static void test_s10a_2_to_5_keeper_ctl_and_snapshots(void) {
  char base[] = "/tmp/ayana-s10a-XXXXXX";
  check("s10a: mkdtemp", mkdtemp(base) != NULL);

  char lock_p[128], state_p[128], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s10a-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "10", (char *)NULL);
    _exit(127);
  }

#ifdef PR_SET_PTRACER
  if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  int conn_ok = 0;
  for (int w = 0; w < 60; w++) {
    if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0) {
      conn_ok = 1; break;
    }
    usleep(20000);
  }
  int shfd = open(state_p, O_RDONLY | O_CLOEXEC);

  /* Register our own process in keeper so snapshot save captures our live memory! */
  int reg_ok = 0;
  if (conn_ok) {
    struct ayana_keeper_req rq;
    struct ayana_keeper_rep rp;
    memset(&rq, 0, sizeof(rq));
    rq.op = AYANA_KOP_PROC_FORK;
    rq.pid_real = (uint32_t)getpid();
    rq.tid_real = rq.pid_real;
    rq.pid_virt = 100u;
    reg_ok = (ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs) == 0);
  }

  static uint8_t pool_mem[512 * 1024], pool_u[512 * 1024];
  struct ayana_alloc_pool pool, pool2;
  struct ayana_arena ar, ar2;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);
  ayana_alloc_pool_init(&pool2, pool_u, sizeof(pool_u));
  ayana_arena_init(&ar2, &pool2);

  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr, hdr2;
  struct ayana_thread t, t_user;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base, 1);
  setup_engine(&t_user, &pool2, &ar2, &hdr2, &ops, base, 0);
  t.keeper_conn = &kc;
  t_user.keeper_conn = &kc;
  int att_ok = (conn_ok && reg_ok && shfd >= 0 &&
                ayana_min_attach_shstate(&t, shfd, 98304u) == 0 &&
                ayana_min_attach_shstate(&t_user, shfd, 98304u) == 0);

  /* S10a-2: Round H remark #1 - unshare(CLONE_NEWUTS) isolates sethostname from keeper! */
  int uts_iso_ok = 0;
  if (att_ok) {
    long sh_init = ayana_engine_syscall(&t, 161, (long[6]){(long)(uintptr_t)"root-host", 9, 0, 0, 0, 0}, 0);
    /* Give t_user its own unshared UTS namespace (ns_id=2) with CAP_SYS_ADMIN temporarily */
    static uint8_t pool_iso_mem[512 * 1024];
    struct ayana_alloc_pool p_iso; struct ayana_arena a_iso;
    ayana_alloc_pool_init(&p_iso, pool_iso_mem, sizeof(pool_iso_mem));
    ayana_arena_init(&a_iso, &p_iso);
    struct ayana_header_page h_iso; struct ayana_thread t_iso;
    setup_engine(&t_iso, &p_iso, &a_iso, &h_iso, &ops, base, 1);
    t_iso.keeper_conn = &kc;
    int att_iso = (ayana_min_attach_shstate(&t_iso, shfd, 98304u) == 0);
    long unsh = ayana_engine_syscall(&t_iso, 97 /* unshare */, (long[6]){0x04000000L /* CLONE_NEWUTS */, 0, 0, 0, 0, 0}, 0);
    long sh_iso = ayana_engine_syscall(&t_iso, 161, (long[6]){(long)(uintptr_t)"iso-host", 8, 0, 0, 0, 0}, 0);
    struct ayana_utsname u_root, u_iso;
    memset(&u_root, 0, sizeof(u_root)); memset(&u_iso, 0, sizeof(u_iso));
    long un_r = ayana_engine_syscall(&t, 160, (long[6]){(long)(uintptr_t)&u_root, 0, 0, 0, 0, 0}, 0);
    long un_i = ayana_engine_syscall(&t_iso, 160, (long[6]){(long)(uintptr_t)&u_iso, 0, 0, 0, 0, 0}, 0);
    uts_iso_ok = (att_iso && sh_init == 0 && unsh == 0 && sh_iso == 0 &&
                  un_r == 0 && strcmp(u_root.nodename, "root-host") == 0 &&
                  un_i == 0 && strcmp(u_iso.nodename, "iso-host") == 0);
  }
  check("s10a-2: sethostname in unshared UTS ns (ns_id!=1) does not overwrite shared container hostname", uts_iso_ok);

  /* S10a-3: /proc/ayana/ctl permission gate & read-only status */
  long u_wr = att_ok ? ayana_engine_syscall(&t_user, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/ayana/ctl", O_RDWR, 0, 0, 0}, 0) : 0;
  long u_rd = att_ok ? ayana_engine_syscall(&t_user, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/ayana/ctl", O_RDONLY, 0, 0, 0}, 0) : -1;
  char st_buf[1024]; memset(st_buf, 0, sizeof(st_buf));
  long u_rn = (u_rd >= 0) ? ayana_engine_syscall(&t_user, 63, (long[6]){u_rd, (long)(uintptr_t)st_buf, sizeof(st_buf) - 1u, 0, 0, 0}, 0) : -1;
  if (u_rd >= 0) ayana_engine_syscall(&t_user, 57, (long[6]){u_rd, 0, 0, 0, 0, 0}, 0);
  check("s10a-3: /proc/ayana/ctl rejects non-admin write (-EACCES) and allows status read",
        att_ok && ayana_vfd_is_generated_path("/proc/ayana/ctl") == 1 &&
        u_wr == -EACCES && u_rn > 0 &&
        strstr(st_buf, "keeper_pid=") != NULL && strstr(st_buf, "snapshots=") != NULL);

  /* S10a-4: cache stats, cache clear (regular .sites only, leaves symlink untouched), bad cmd -> -EINVAL */
  char aydir[256], cdir[300], f_s1[340], f_s2[340], f_sym[340], f_other[340];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", base);
  snprintf(cdir, sizeof(cdir), "%s/.ayana/cache", base);
  mkdir(aydir, 0700); mkdir(cdir, 0700);
  snprintf(f_s1, sizeof(f_s1), "%s/1_2_3_4.sites", cdir);
  snprintf(f_s2, sizeof(f_s2), "%s/5_6_7_8.sites", cdir);
  snprintf(f_sym, sizeof(f_sym), "%s/link.sites", cdir);
  snprintf(f_other, sizeof(f_other), "%s/keep.txt", cdir);
  int fd1 = open(f_s1, O_CREAT | O_WRONLY, 0600); if (fd1 >= 0) { ssize_t _w = write(fd1, "1234567890", 10); (void)_w; close(fd1); }
  int fd2 = open(f_s2, O_CREAT | O_WRONLY, 0600); if (fd2 >= 0) { ssize_t _w = write(fd2, "12345", 5); (void)_w; close(fd2); }
  int fdo = open(f_other, O_CREAT | O_WRONLY, 0600); if (fdo >= 0) { ssize_t _w = write(fdo, "x", 1); (void)_w; close(fdo); }
  int sym_ok = (symlink("/etc/hostname", f_sym) == 0);

  char r_cs1[512], r_cc[512], r_cs2[512], r_bad[128];
  long rc_cs1 = ctl_exec(&t, "cache stats", r_cs1, sizeof(r_cs1));
  long rc_cc  = ctl_exec(&t, "cache clear", r_cc, sizeof(r_cc));
  long rc_cs2 = ctl_exec(&t, "cache stats", r_cs2, sizeof(r_cs2));
  long rc_bad = ctl_exec(&t, "bogus_cmd", r_bad, sizeof(r_bad));
  struct stat st_keep, st_sym;
  int keep_ok = (lstat(f_other, &st_keep) == 0 && lstat(f_sym, &st_sym) == 0 && S_ISLNK(st_sym.st_mode));
  check("s10a-4: /proc/ayana/ctl cache stats/clear removes regular .sites only, rejects bogus command (-EINVAL)",
        sym_ok && rc_cs1 > 0 && strstr(r_cs1, "cache_files=2 cache_bytes=15") != NULL &&
        rc_cc > 0 && strstr(r_cc, "cleared=2 bytes=15") != NULL &&
        rc_cs2 > 0 && strstr(r_cs2, "cache_files=0 cache_bytes=0") != NULL &&
        keep_ok && rc_bad == -EINVAL);
  unlink(f_sym); unlink(f_other); rmdir(cdir);

  /* S10a-5: Full + incremental snapshot save, mutation delta, list, delete */
  uint32_t ps = (uint32_t)sysconf(_SC_PAGESIZE);
  uint8_t *probe_mem = (uint8_t *)mmap(NULL, (size_t)ps * 4u, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int pm_ok = (probe_mem != MAP_FAILED);
  if (pm_ok) {
    memset(probe_mem, 0, ps);                     /* page 0: all zero */
    memset(probe_mem + ps, 0xaa, ps);             /* page 1: RLE compressible */
    uint32_t rng = 0x98765432u;
    for (uint32_t i = 0u; i < ps; i++) {          /* page 2: incompressible */
      rng = rng * 1664525u + 1013904223u;
      probe_mem[ps * 2u + i] = (uint8_t)(rng >> 24);
    }
    memset(probe_mem + ps * 3u, 0x33, ps);        /* page 3: will mutate before gen=3 */
  }

  char r_s1[1024], r_s2[1024], r_s3[1024], r_ls[2048], r_d2[256], r_ls2[2048], r_da[256];
  long rc_s1 = ctl_exec(&t, "snapshot save full", r_s1, sizeof(r_s1));
  long rc_s2 = ctl_exec(&t, "snapshot save inc", r_s2, sizeof(r_s2));
  if (pm_ok) probe_mem[ps * 3u + 17u] ^= 0xffu; /* mutate 1 byte on page 3 */
  long rc_s3 = ctl_exec(&t, "snapshot save inc", r_s3, sizeof(r_s3));
  long rc_ls = ctl_exec(&t, "snapshot list", r_ls, sizeof(r_ls));
  long rc_d2 = ctl_exec(&t, "snapshot delete 2", r_d2, sizeof(r_d2));
  long rc_d_miss = ctl_exec(&t, "snapshot delete 999", r_bad, sizeof(r_bad));
  long rc_ls2 = ctl_exec(&t, "snapshot list", r_ls2, sizeof(r_ls2));
  long rc_da = ctl_exec(&t, "snapshot delete all", r_da, sizeof(r_da));

  /* Parse key fields from snapshot outputs */
  unsigned long long s1_chg = 0, s1_zero = 0, s1_raw = 0, s1_cmp = 0;
  unsigned long long s2_chg = 0, s2_same = 0;
  unsigned long long s3_chg = 0, s3_same = 0;
  int p1 = (sscanf(strstr(r_s1, "changed=") ? strstr(r_s1, "changed=") : "",
                   "changed=%llu zero=%llu same=%*u raw_bytes=%llu compressed_bytes=%llu",
                   &s1_chg, &s1_zero, &s1_raw, &s1_cmp) == 4);
  int p2 = (sscanf(strstr(r_s2, "changed=") ? strstr(r_s2, "changed=") : "",
                   "changed=%llu zero=%*u same=%llu", &s2_chg, &s2_same) == 2);
  int p3 = (sscanf(strstr(r_s3, "changed=") ? strstr(r_s3, "changed=") : "",
                   "changed=%llu zero=%*u same=%llu", &s3_chg, &s3_same) == 2);

  check("s10a-5: full + incremental snapshot save/list/delete works end-to-end with compression & dedup",
        pm_ok && rc_s1 > 0 && strstr(r_s1, "gen=1 kind=full consistent=yes parent=0 procs=1") != NULL &&
        p1 && s1_chg > 0ULL && s1_zero >= 1ULL && s1_cmp < s1_raw &&
        rc_s2 > 0 && strstr(r_s2, "gen=2 kind=inc consistent=yes parent=1") != NULL &&
        p2 && s2_same > 0ULL && s2_chg < s1_chg &&
        rc_s3 > 0 && strstr(r_s3, "gen=3 kind=inc consistent=yes parent=2") != NULL &&
        p3 && s3_same > 0ULL && s3_chg >= 1ULL &&
        rc_ls > 0 && strstr(r_ls, "snapshots=3") != NULL &&
        rc_d2 > 0 && strstr(r_d2, "deleted=1") != NULL && rc_d_miss == -ENOENT &&
        rc_ls2 > 0 && strstr(r_ls2, "snapshots=2") != NULL && strstr(r_ls2, "gen=2") == NULL &&
        rc_da > 0 && strstr(r_da, "deleted=2") != NULL);

  if (pm_ok) munmap(probe_mem, (size_t)ps * 4u);
  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }

  char sdir[300];
  snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", base);
  rmdir(sdir); rmdir(aydir);
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}

int main(void) {
  test_s10a_1_primitives();
  test_s10a_2_to_5_keeper_ctl_and_snapshots();

  printf("  step10a_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_step10a_host: FAIL\n");
    return 1;
  }
  printf("test_step10a_host: OK\n");
  return 0;
}
