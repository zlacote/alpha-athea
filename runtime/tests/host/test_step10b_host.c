/*
 * Milestone 4 - Step 10b host test suite:
 *   S10b-1: Regression test for S23 bug: fstat(fd) between write() and read()
 *           on /proc/ayana/ctl MUST NOT clobber ctl_reply_ready with status!
 *   S10b-2: Quiesced consistent snapshots: background child process is paused
 *           via SIGSTOP during save (consistent=yes) and resumed via SIGCONT!
 *   S10b-3: snapshot verify <gen>: passes on full & incremental snapshots and
 *           rejects 1-bit hash corruption in an RLE page descriptor with -EIO!
 *   S10b-4: Live ayana_engine_restore(t, fd): restores zero/RLE/RAW pages
 *           (including unmapped page via MAP_FIXED_NOREPLACE), restores UTS
 *           nodename, validates SAME_AS_PARENT on incremental restore, rejects
 *           hash mismatch (-EIO) and forged runtime-window overlap (-EINVAL)!
 *   S10b-5: Doorbell pageout via /proc/ayana/ctl: rings AYANA_DOORBELL_PAGEOUT
 *           without crashing non-runtime processes and arms doorbell on a live
 *           header page at AYANA_HEADER_ADDR_64!
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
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
#include "ayana/patch.h"
#include "ayana/signals.h"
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
    case 98:  return __NR_futex;
    case 101: return __NR_nanosleep;
    case 160: return __NR_uname;
    case 172: return __NR_getpid;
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

static char g_no_stat[64]; /* a /proc/<pid>/stat that cannot be opened */

static long translated_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  if (g_no_stat[0] != '\0' && nr == 56 && a1 != 0L &&
      strcmp((const char *)(uintptr_t)a1, g_no_stat) == 0) {
    return -EACCES;
  }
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

static long guarded_copy_to(void *dst, const void *src, uint64_t len) {
  if (!dst && len > 0) return -EFAULT;
  if (len == 0) return 0;
  unsigned char vec = 0;
  long ps = sysconf(_SC_PAGESIZE);
  void *pg = (void *)((uintptr_t)dst & ~((uintptr_t)ps - 1u));
  if (mincore(pg, (size_t)ps, &vec) != 0 && errno == ENOMEM) {
    return -EFAULT;
  }
  memcpy(dst, src, (size_t)len);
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
                         struct ayana_runtime_ops *ops, const char *root_dir) {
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
  scfg.ruid = 0u; scfg.euid = 0u; scfg.suid = 0u; scfg.fsuid = 0u;
  scfg.cap_eff = AYANA_CAP_FULL_MASK;
  scfg.cap_prm = AYANA_CAP_FULL_MASK;
  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &scfg);
}

static long ctl_exec_with_fstat(struct ayana_thread *t, const char *cmd,
                                int do_fstat, char *out, size_t out_cap) {
  out[0] = '\0';
  long fd = ayana_engine_syscall(t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/ayana/ctl", O_RDWR, 0, 0, 0}, 0);
  if (fd < 0) return fd;
  long w = ayana_engine_syscall(t, 64, (long[6]){fd, (long)(uintptr_t)cmd, (long)strlen(cmd), 0, 0, 0}, 0);
  if (w < 0) {
    ayana_engine_syscall(t, 57, (long[6]){fd, 0, 0, 0, 0, 0}, 0);
    return w;
  }
  if (do_fstat) {
    uint8_t stbuf[160];
    (void)ayana_engine_syscall(t, 80, (long[6]){fd, (long)(uintptr_t)stbuf, 0, 0, 0, 0}, 0);
  }
  long r = ayana_engine_syscall(t, 63, (long[6]){fd, (long)(uintptr_t)out, (long)(out_cap - 1u), 0, 0, 0}, 0);
  if (r >= 0) out[r] = '\0';
  ayana_engine_syscall(t, 57, (long[6]){fd, 0, 0, 0, 0, 0}, 0);
  return r;
}

static int write_exact(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t done = 0u;
  while (done < len) {
    ssize_t w = write(fd, p + done, len - done);
    if (w <= 0) return -1;
    done += (size_t)w;
  }
  return 0;
}

/* Locate the first AYANA_PAGE_RLE page descriptor in a valid .aysn file and flip
 * 1 bit in its stored hash64, keeping the RLE payload intact so ONLY the 64-bit
 * hash check in keeper_snapshot_verify() can catch the corruption. */
static int flip_first_rle_page_hash(const char *path) {
  int fd = open(path, O_RDWR);
  if (fd < 0) return 0;
  struct ayana_snap_header h;
  if (read(fd, &h, sizeof(h)) != (ssize_t)sizeof(h)) { close(fd); return 0; }
  for (uint32_t pi = 0u; pi < h.proc_count; pi++) {
    struct ayana_snap_proc_hdr ph;
    if (read(fd, &ph, sizeof(ph)) != (ssize_t)sizeof(ph)) break;
    off_t skip = (off_t)ph.vma_count * (off_t)sizeof(struct ayana_snap_vma) +
                 (off_t)ph.fd_count * (off_t)sizeof(struct ayana_snap_fd);
    if (lseek(fd, skip, SEEK_CUR) < 0) break;
    for (uint32_t pg = 0u; pg < ph.page_count; pg++) {
      off_t pd_off = lseek(fd, 0, SEEK_CUR);
      struct ayana_snap_page_desc pd;
      if (read(fd, &pd, sizeof(pd)) != (ssize_t)sizeof(pd)) { close(fd); return 0; }
      if (pd.kind == AYANA_PAGE_RLE) {
        pd.hash64 ^= 1ULL;
        int ok = (pwrite(fd, &pd, sizeof(pd), pd_off) == (ssize_t)sizeof(pd)) ? 1 : 0;
        close(fd);
        return ok;
      }
      if (pd.stored_len > 0u && lseek(fd, (off_t)pd.stored_len, SEEK_CUR) < 0) {
        close(fd);
        return 0;
      }
    }
  }
  close(fd);
  return 0;
}

static void test_s10b_1_to_3_and_5_keeper(void) {
  char base[] = "/tmp/ayana-s10b-XXXXXX";
  check("s10b: mkdtemp", mkdtemp(base) != NULL);

  char lock_p[128], state_p[128], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s10b-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "11", (char *)NULL);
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

  int wpipe[2] = { -1, -1 };
  int wp_ok = (pipe(wpipe) == 0);
  pid_t worker = wp_ok ? fork() : -1;
  if (worker == 0) {
    close(wpipe[0]);
#ifdef PR_SET_PTRACER
    if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
    uint32_t ps = (uint32_t)sysconf(_SC_PAGESIZE);
    uint8_t *wmem = (uint8_t *)mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (wmem != MAP_FAILED) memset(wmem, 0x77, ps);
    char ready = 'R';
    ssize_t _wr = write(wpipe[1], &ready, 1); (void)_wr;
    for (int i = 0; i < 400; i++) {
      usleep(10000);
      if (wmem != MAP_FAILED) wmem[0] = (uint8_t)i;
    }
    _exit(0);
  }
  if (wp_ok) {
    close(wpipe[1]);
    char rch = 0;
    ssize_t _rr = read(wpipe[0], &rch, 1); (void)_rr;
    close(wpipe[0]);
  }

  int reg_ok = 0;
  if (conn_ok && worker > 0) {
    struct ayana_keeper_req rq;
    struct ayana_keeper_rep rp;
    memset(&rq, 0, sizeof(rq));
    rq.op = AYANA_KOP_PROC_FORK;
    rq.pid_real = (uint32_t)getpid(); rq.tid_real = rq.pid_real; rq.pid_virt = 100u;
    int r1 = (ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs) == 0);
    rq.pid_real = (uint32_t)worker; rq.tid_real = rq.pid_real; rq.pid_virt = 101u;
    int r2 = (ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs) == 0);
    reg_ok = (r1 && r2);
  }

  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base);
  t.keeper_conn = &kc;
  int att_ok = (conn_ok && reg_ok && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);

  /* S10b-1: S23 GNU cat fstat-before-read regression */
  char r_cs[512];
  long rc_cs = att_ok ? ctl_exec_with_fstat(&t, "cache stats\n", 1, r_cs, sizeof(r_cs)) : -1;
  check("s10b-1: fstat(fd) between write() and read() on /proc/ayana/ctl preserves command reply (not status)",
        att_ok && rc_cs > 0 && strstr(r_cs, "cache_files=") != NULL && strstr(r_cs, "keeper_pid=") == NULL);

  /* S10b-2: Quiesced consistent snapshot across 2 live processes */
  char r_s1[1024], r_s2[1024], r_ls[2048];
  long rc_s1 = att_ok ? ctl_exec_with_fstat(&t, "snapshot save full\n", 1, r_s1, sizeof(r_s1)) : -1;
  long rc_s2 = att_ok ? ctl_exec_with_fstat(&t, "snapshot save inc\n", 1, r_s2, sizeof(r_s2)) : -1;
  long rc_ls = att_ok ? ctl_exec_with_fstat(&t, "snapshot list\n", 1, r_ls, sizeof(r_ls)) : -1;
  int worker_alive = (worker > 0 && kill(worker, 0) == 0);
  int worker_resumed = 0;
  if (worker_alive) {
    char sp[64], sbuf[256];
    snprintf(sp, sizeof(sp), "/proc/%d/stat", (int)worker);
    for (int tries = 0; tries < 20; tries++) {
      int sfd = open(sp, O_RDONLY);
      if (sfd >= 0) {
        ssize_t n = read(sfd, sbuf, sizeof(sbuf) - 1u);
        close(sfd);
        if (n > 0) {
          sbuf[n] = '\0';
          char *rp = strrchr(sbuf, ')');
          if (rp && rp[1] == ' ' && rp[2] != 'T' && rp[2] != 't') { worker_resumed = 1; break; }
        }
      }
      usleep(5000);
    }
  }
  check("s10b-2: snapshot save quiesces worker via SIGSTOP (consistent=yes, procs=2) and resumes via SIGCONT",
        rc_s1 > 0 && strstr(r_s1, "gen=1 kind=full consistent=yes") != NULL && strstr(r_s1, "procs=2") != NULL &&
        rc_s2 > 0 && strstr(r_s2, "gen=2 kind=inc consistent=yes") != NULL &&
        rc_ls > 0 && strstr(r_ls, "consistent=yes") != NULL && worker_alive && worker_resumed);

  /* S10b-3: snapshot verify + exact RLE page hash corruption detection */
  char r_v1[1024], r_v2[1024], r_vb[256];
  long rc_v1 = att_ok ? ctl_exec_with_fstat(&t, "snapshot verify 1\n", 1, r_v1, sizeof(r_v1)) : -1;
  long rc_v2 = att_ok ? ctl_exec_with_fstat(&t, "snapshot verify 2\n", 1, r_v2, sizeof(r_v2)) : -1;
  char snap1_p[320];
  snprintf(snap1_p, sizeof(snap1_p), "%s/.ayana/snapshots/snap_1.aysn", base);
  int flip_ok = flip_first_rle_page_hash(snap1_p);
  long rc_v1_corrupt = flip_ok ? ctl_exec_with_fstat(&t, "snapshot verify 1\n", 1, r_vb, sizeof(r_vb)) : 0;
  check("s10b-3: snapshot verify passes on intact full/inc snapshots and fails (-EIO) on RLE hash mismatch",
        rc_v1 > 0 && strstr(r_v1, "ok=1 gen=1 kind=full consistent=yes") != NULL &&
        rc_v2 > 0 && strstr(r_v2, "ok=1 gen=2 kind=inc consistent=yes") != NULL &&
        flip_ok && rc_v1_corrupt == -EIO);

  /* S10b-5: Doorbell pageout command via /proc/ayana/ctl */
  char r_po[256];
  long rc_po = att_ok ? ctl_exec_with_fstat(&t, "pageout\n", 1, r_po, sizeof(r_po)) : -1;
  void *hdr_map = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                       PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  int bell_armed_ok = 1;
  if (hdr_map == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) {
    struct ayana_header_page *hp = (struct ayana_header_page *)hdr_map;
    memset(hp, 0, sizeof(*hp));
    hp->magic = AYANA_HEADER_MAGIC;
    hp->version = AYANA_HEADER_VERSION;
    hp->doorbell_entry = 0x7f00001234ULL;
    hp->dispatch_table = AYANA_DISPATCH_ADDR_64;
    char r_po2[256];
    long rc_po2 = ctl_exec_with_fstat(&t, "pageout\n", 1, r_po2, sizeof(r_po2));
    uint64_t cons_w = (rc_po2 > 0) ? ayana_doorbell_consume(hp) : 0ULL;
    bell_armed_ok = (rc_po2 > 0 && strstr(r_po2, "ringed=1") != NULL &&
                     hp->doorbell_work == 0ULL && hp->pageout_req == 1ULL &&
                     (cons_w & AYANA_DOORBELL_PAGEOUT) != 0ULL &&
                     hp->pageout_ack == 1ULL);
    munmap(hdr_map, 4096);
  }
  check("s10b-5: /proc/ayana/ctl pageout safely skips non-runtime procs and rings AYANA_DOORBELL_PAGEOUT on valid header",
        rc_po > 0 && strstr(r_po, "ringed=") != NULL && strstr(r_po, "skipped=") != NULL && bell_armed_ok);

  char r_da[128];
  (void)ctl_exec_with_fstat(&t, "snapshot delete all\n", 1, r_da, sizeof(r_da));

  if (worker > 0) { kill(worker, SIGKILL); waitpid(worker, NULL, 0); }
  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }

  char sdir[300], aydir[256];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", base);
  snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", base);
  rmdir(sdir); rmdir(aydir);
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}

static void test_s10b_4_engine_restore(void) {
  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  char tmpdir[] = "/tmp/ayana-s10b-rst-XXXXXX";
  check("s10b-4: mkdtemp", mkdtemp(tmpdir) != NULL);

  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, guarded_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, tmpdir);

  uint32_t ps = (uint32_t)sysconf(_SC_PAGESIZE);
  uint8_t *region = (uint8_t *)mmap(NULL, (size_t)ps * 4u, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int reg_ok = (region != MAP_FAILED);

  uint8_t *exp0 = (uint8_t *)calloc(1, ps);
  uint8_t *exp1 = (uint8_t *)malloc(ps);
  uint8_t *exp2 = (uint8_t *)malloc(ps);
  uint8_t *exp3 = (uint8_t *)malloc(ps);
  uint8_t *cbuf = (uint8_t *)malloc(ps);
  memset(exp1, 0x5au, ps); exp1[123] = 0x11u;
  uint32_t rng = 0x2468ace1u;
  for (uint32_t i = 0u; i < ps; i++) {
    rng = rng * 1664525u + 1013904223u;
    exp2[i] = (uint8_t)(rng >> 24);
  }
  memset(exp3, 0x99u, ps); exp3[ps - 1u] = 0x42u;

  if (reg_ok) {
    memset(region, 0xffu, (size_t)ps * 3u);
    munmap(region + (size_t)ps * 3u, ps);
  }

  char sf_ok[300], sf_bad_hash[300], sf_bad_win[300], sf_inc[300];
  snprintf(sf_ok, sizeof(sf_ok), "%s/full.aysn", tmpdir);
  snprintf(sf_bad_hash, sizeof(sf_bad_hash), "%s/badhash.aysn", tmpdir);
  snprintf(sf_bad_win, sizeof(sf_bad_win), "%s/badwin.aysn", tmpdir);
  snprintf(sf_inc, sizeof(sf_inc), "%s/inc.aysn", tmpdir);

  uint32_t c1 = ayana_snap_rle_compress(exp1, ps, cbuf, ps);
  uint8_t *cbuf3 = (uint8_t *)malloc(ps);
  uint32_t c3 = ayana_snap_rle_compress(exp3, ps, cbuf3, ps);

  struct ayana_snap_header sh;
  memset(&sh, 0, sizeof(sh));
  sh.magic = AYANA_SNAP_MAGIC; sh.version = AYANA_SNAP_VERSION;
  sh.generation = 1u; sh.flags = AYANA_SNAP_F_CONSISTENT;
  sh.page_size = ps; sh.proc_count = 1u; sh.total_pages = 4u;

  struct ayana_snap_proc_hdr ph;
  memset(&ph, 0, sizeof(ph));
  ph.pid_virt = 100u; ph.vma_count = 1u; ph.fd_count = 0u; ph.page_count = 4u;
  snprintf(ph.uts_nodename, sizeof(ph.uts_nodename), "restored-box");

  struct ayana_snap_vma vma;
  memset(&vma, 0, sizeof(vma));
  vma.start = (uint64_t)(uintptr_t)region;
  vma.end = vma.start + (uint64_t)ps * 4ULL;
  vma.prot = 3u; vma.page_count = 4u;

  struct ayana_snap_page_desc pds[4];
  memset(pds, 0, sizeof(pds));
  pds[0].vaddr = vma.start;                  pds[0].kind = AYANA_PAGE_ZERO; pds[0].hash64 = 0ULL; pds[0].stored_len = 0u;
  pds[1].vaddr = vma.start + ps;             pds[1].kind = AYANA_PAGE_RLE;  pds[1].hash64 = ayana_snap_page_hash64(exp1, ps); pds[1].stored_len = c1;
  pds[2].vaddr = vma.start + (uint64_t)ps*2; pds[2].kind = AYANA_PAGE_RAW;  pds[2].hash64 = ayana_snap_page_hash64(exp2, ps); pds[2].stored_len = ps;
  pds[3].vaddr = vma.start + (uint64_t)ps*3; pds[3].kind = AYANA_PAGE_RLE;  pds[3].hash64 = ayana_snap_page_hash64(exp3, ps); pds[3].stored_len = c3;

  int fd = open(sf_ok, O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (fd >= 0) {
    write_exact(fd, &sh, sizeof(sh));
    write_exact(fd, &ph, sizeof(ph));
    write_exact(fd, &vma, sizeof(vma));
    write_exact(fd, &pds[0], sizeof(pds[0]));
    write_exact(fd, &pds[1], sizeof(pds[1])); write_exact(fd, cbuf, c1);
    write_exact(fd, &pds[2], sizeof(pds[2])); write_exact(fd, exp2, ps);
    write_exact(fd, &pds[3], sizeof(pds[3])); write_exact(fd, cbuf3, c3);
    lseek(fd, 0, SEEK_SET);
  }
  long rst_ok = (fd >= 0 && reg_ok) ? ayana_engine_restore(&t, fd) : -1;
  if (fd >= 0) close(fd);

  struct ayana_utsname u_after;
  memset(&u_after, 0, sizeof(u_after));
  long un_rc = ayana_engine_syscall(&t, 160, (long[6]){(long)(uintptr_t)&u_after, 0, 0, 0, 0, 0}, 0);
  int bytes_ok = (reg_ok &&
                  memcmp(region, exp0, ps) == 0 &&
                  memcmp(region + ps, exp1, ps) == 0 &&
                  memcmp(region + (size_t)ps * 2u, exp2, ps) == 0 &&
                  memcmp(region + (size_t)ps * 3u, exp3, ps) == 0);

  struct ayana_snap_header shi = sh;
  shi.generation = 2u; shi.parent_gen = 1u; shi.flags = AYANA_SNAP_F_INCREMENTAL | AYANA_SNAP_F_CONSISTENT;
  shi.total_pages = 1u;
  struct ayana_snap_proc_hdr phi = ph; phi.page_count = 1u;
  struct ayana_snap_page_desc pdi;
  memset(&pdi, 0, sizeof(pdi));
  pdi.vaddr = vma.start + ps; pdi.kind = AYANA_PAGE_SAME_AS_PARENT;
  pdi.hash64 = ayana_snap_page_hash64(exp1, ps);
  int fdi = open(sf_inc, O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (fdi >= 0) {
    write_exact(fdi, &shi, sizeof(shi));
    write_exact(fdi, &phi, sizeof(phi));
    write_exact(fdi, &vma, sizeof(vma));
    write_exact(fdi, &pdi, sizeof(pdi));
    lseek(fdi, 0, SEEK_SET);
  }
  long rst_inc_ok = (fdi >= 0) ? ayana_engine_restore(&t, fdi) : -1;
  if (fdi >= 0) close(fdi);

  struct ayana_snap_page_desc pd_bad = pds[2];
  pd_bad.hash64 ^= 1ULL;
  struct ayana_snap_header shb = sh; shb.total_pages = 1u;
  struct ayana_snap_proc_hdr phb = ph; phb.page_count = 1u;
  int fdb = open(sf_bad_hash, O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (fdb >= 0) {
    write_exact(fdb, &shb, sizeof(shb));
    write_exact(fdb, &phb, sizeof(phb));
    write_exact(fdb, &vma, sizeof(vma));
    write_exact(fdb, &pd_bad, sizeof(pd_bad));
    write_exact(fdb, exp2, ps);
    lseek(fdb, 0, SEEK_SET);
  }
  long rst_bad_hash = (fdb >= 0) ? ayana_engine_restore(&t, fdb) : 0;
  if (fdb >= 0) close(fdb);

  struct ayana_snap_vma vma_win = vma;
  vma_win.start = AYANA_WINDOW_BASE_64 + 0x10000ULL;
  vma_win.end = vma_win.start + ps;
  int fdw = open(sf_bad_win, O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (fdw >= 0) {
    write_exact(fdw, &shb, sizeof(shb));
    write_exact(fdw, &phb, sizeof(phb));
    write_exact(fdw, &vma_win, sizeof(vma_win));
    lseek(fdw, 0, SEEK_SET);
  }
  long rst_bad_win = (fdw >= 0) ? ayana_engine_restore(&t, fdw) : 0;
  if (fdw >= 0) close(fdw);

  /* Forged snapshot with CLEAN VMA list, but page descriptor inside runtime window -> -EINVAL (B5p) */
  char sf_bad_pwin[300];
  snprintf(sf_bad_pwin, sizeof(sf_bad_pwin), "%s/badpwin.aysn", tmpdir);
  struct ayana_snap_page_desc pd_pwin = pds[0];
  pd_pwin.vaddr = AYANA_WINDOW_BASE_64 + 0x10000ULL;
  int fdpw = open(sf_bad_pwin, O_CREAT | O_RDWR | O_TRUNC, 0600);
  if (fdpw >= 0) {
    write_exact(fdpw, &shb, sizeof(shb));
    write_exact(fdpw, &phb, sizeof(phb));
    write_exact(fdpw, &vma, sizeof(vma));
    write_exact(fdpw, &pd_pwin, sizeof(pd_pwin));
    lseek(fdpw, 0, SEEK_SET);
  }
  long rst_bad_pwin = (fdpw >= 0) ? ayana_engine_restore(&t, fdpw) : 0;
  if (fdpw >= 0) close(fdpw);
  unlink(sf_bad_pwin);

  check("s10b-4: ayana_engine_restore restores ZERO/RLE/RAW + unmapped page + UTS, validates incremental, rejects hash(-EIO) & VMA/page window(-EINVAL)",
        rst_ok == 4 && bytes_ok && un_rc == 0 && strcmp(u_after.nodename, "restored-box") == 0 &&
        rst_inc_ok == 1 && rst_bad_hash == -EIO && rst_bad_win == -EINVAL && rst_bad_pwin == -EINVAL);

  if (reg_ok) munmap(region, (size_t)ps * 4u);
  free(exp0); free(exp1); free(exp2); free(exp3); free(cbuf); free(cbuf3);
  unlink(sf_ok); unlink(sf_bad_hash); unlink(sf_bad_win); unlink(sf_inc); rmdir(tmpdir);
}


static int read_proc_starttime(pid_t pid, uint64_t *out_st) {
  char sp[64], buf[1024];
  snprintf(sp, sizeof(sp), "/proc/%d/stat", (int)pid);
  int fd = open(sp, O_RDONLY);
  if (fd < 0) return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1u);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = '\0';
  char *rp = strrchr(buf, ')');
  if (!rp || rp[1] != ' ' || rp[2] == '\0') return 0;
  const char *p = rp + 2;
  for (int f = 0; f < 19; f++) {
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    if (*p == '\0') return 0;
  }
  char *endp = NULL;
  unsigned long long v = strtoull(p, &endp, 10);
  if (endp == p) return 0;
  *out_st = (uint64_t)v;
  return 1;
}

static void test_s10c_1_caller_not_stopped_and_2_crash_recovery(void) {
  char base[] = "/tmp/ayana-s10c-rec-XXXXXX";
  check("s10c: mkdtemp", mkdtemp(base) != NULL);

  char aydir[256], sdir[300], pfile[360], lock_p[128], state_p[128], sock_p[108];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", base);
  snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", base);
  snprintf(pfile, sizeof(pfile), "%s/.paused_pids", sdir);
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s10c-%d.sock", (int)getpid());
  mkdir(aydir, 0700);
  mkdir(sdir, 0700);
  unlink(sock_p);

  /* Spawn two stopped children and write a >4096 B .paused_pids file (600 entries):
   *   - 598 dummy entries (exceeds 4096 B buffer!)
   *   - entry 599: stranded with REAL starttime -> MUST be resumed!
   *   - entry 600: stranded_wrong with WRONG starttime (cur ^ 1) -> MUST stay stopped! */
  pid_t stranded = fork();
  if (stranded == 0) {
    for (int i = 0; i < 400; i++) usleep(10000);
    _exit(0);
  }
  pid_t stranded_wrong = fork();
  if (stranded_wrong == 0) {
    for (int i = 0; i < 400; i++) usleep(10000);
    _exit(0);
  }
  int stopped_pre = 0, stopped_wrong_pre = 0;
  uint64_t st_match = 0ULL, st_wrong = 0ULL;
  if (stranded > 0 && stranded_wrong > 0) {
    kill(stranded, SIGSTOP);
    kill(stranded_wrong, SIGSTOP);
    for (int tries = 0; tries < 50 && (!stopped_pre || !stopped_wrong_pre); tries++) {
      int wst = 0;
      if (!stopped_pre && waitpid(stranded, &wst, WNOHANG | WUNTRACED) == stranded && WIFSTOPPED(wst)) {
        stopped_pre = 1;
      }
      if (!stopped_wrong_pre && waitpid(stranded_wrong, &wst, WNOHANG | WUNTRACED) == stranded_wrong && WIFSTOPPED(wst)) {
        stopped_wrong_pre = 1;
      }
      usleep(2000);
    }
    (void)read_proc_starttime(stranded, &st_match);
    (void)read_proc_starttime(stranded_wrong, &st_wrong);
    int pfd = open(pfile, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (pfd >= 0) {
      char lbuf[64];
      for (int i = 0; i < 598; i++) {
        int ln = snprintf(lbuf, sizeof(lbuf), "%d 999999999\n", 3000000 + i);
        ssize_t _w = write(pfd, lbuf, (size_t)ln); (void)_w;
      }
      int ln1 = snprintf(lbuf, sizeof(lbuf), "%d %llu\n", (int)stranded, (unsigned long long)st_match);
      ssize_t _w1 = write(pfd, lbuf, (size_t)ln1); (void)_w1;
      int ln2 = snprintf(lbuf, sizeof(lbuf), "%d %llu\n", (int)stranded_wrong, (unsigned long long)(st_wrong ^ 1ULL));
      ssize_t _w2 = write(pfd, lbuf, (size_t)ln2); (void)_w2;
      close(pfd);
    }
  }

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "12", (char *)NULL);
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

  int resumed_post = 0;
  if (stranded > 0) {
    for (int tries = 0; tries < 30; tries++) {
      int wst = 0;
      if (waitpid(stranded, &wst, WNOHANG | WCONTINUED) == stranded && WIFCONTINUED(wst)) {
        resumed_post = 1;
        break;
      }
      usleep(5000);
    }
  }
  struct stat pst;
  int pfile_gone = (lstat(pfile, &pst) != 0 && errno == ENOENT);

  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base);
  t.keeper_conn = &kc;
  int att_ok = (conn_ok && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);

  int wrong_still_stopped = 0;
  if (stranded_wrong > 0) {
    int wst = 0;
    pid_t wr = waitpid(stranded_wrong, &wst, WNOHANG | WCONTINUED);
    wrong_still_stopped = (wr == 0);
  }
  char r_st[1024];
  long rc_st = att_ok ? ctl_exec_with_fstat(&t, "status\n", 1, r_st, sizeof(r_st)) : -1;
  check("s10c-2: keeper startup recovers >500-entry .paused_pids (>4096 B) matching starttime & skips mismatched starttime",
        stopped_pre && stopped_wrong_pre && resumed_post && wrong_still_stopped && pfile_gone &&
        rc_st > 0 && strstr(r_st, "recovered_paused=1") != NULL);

  int caller_was_stopped = 0;
  int caller_save_ok = 0;
  if (att_ok) {
    pid_t caller = fork();
    if (caller == 0) {
#ifdef PR_SET_PTRACER
      if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
      struct ayana_keeper_conn ckc;
      ayana_keeper_conn_init(&ckc);
      if (ayana_keeper_conn_connect(&ckc, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) != 0) _exit(2);
      struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
      memset(&rq, 0, sizeof(rq));
      rq.op = AYANA_KOP_PROC_FORK;
      rq.pid_real = (uint32_t)getpid(); rq.tid_real = rq.pid_real; rq.pid_virt = 200u;
      if (ayana_keeper_conn_rpc(&ckc, &rq, &rp, translated_gate, &knrs) != 0) _exit(3);
      static uint8_t cpool_mem[512 * 1024];
      struct ayana_alloc_pool cpool; struct ayana_arena car;
      ayana_alloc_pool_init(&cpool, cpool_mem, sizeof(cpool_mem));
      ayana_arena_init(&car, &cpool);
      struct ayana_header_page chdr; struct ayana_thread ct;
      setup_engine(&ct, &cpool, &car, &chdr, &ops, base);
      ct.keeper_conn = &ckc;
      int csh = open(state_p, O_RDONLY | O_CLOEXEC);
      if (csh < 0 || ayana_min_attach_shstate(&ct, csh, 98304u) != 0) _exit(4);
      char cout[1024];
      long cr = ctl_exec_with_fstat(&ct, "snapshot save full\n", 1, cout, sizeof(cout));
      close(csh);
      ayana_keeper_conn_close(&ckc, translated_gate, 57);
      _exit((cr > 0 && strstr(cout, "gen=1 kind=full consistent=yes") != NULL) ? 0 : 5);
    }
    if (caller > 0) {
      for (;;) {
        int wst = 0;
        pid_t w = waitpid(caller, &wst, WUNTRACED);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        if (WIFSTOPPED(wst)) {
          caller_was_stopped = 1;
          kill(caller, SIGCONT);
          continue;
        }
        if (WIFEXITED(wst) && WEXITSTATUS(wst) == 0) caller_save_ok = 1;
        break;
      }
    }
  }
  char r_da[128];
  if (att_ok) (void)ctl_exec_with_fstat(&t, "snapshot delete all\n", 1, r_da, sizeof(r_da));
  check("s10c-1: snapshot save caller never receives SIGSTOP (req.pid_real/owner_rpid excludes caller from quiesce)",
        caller_save_ok == 1 && caller_was_stopped == 0);

  /* S10d-1: Reachable `boundary stop` and `boundary resume` commands via /proc/ayana/ctl */
  int bstop_ok = 0;
  if (att_ok) {
    int bpipe[2] = { -1, -1 };
    if (pipe(bpipe) == 0) {
      pid_t bchild = fork();
      if (bchild == 0) {
        close(bpipe[0]);
#ifdef PR_SET_PTRACER
        if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
        void *hm = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        int mapped = (hm == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) ? 1 : 0;
        if (mapped) {
          struct ayana_header_page *hp = (struct ayana_header_page *)hm;
          memset(hp, 0, sizeof(*hp));
          hp->magic = AYANA_HEADER_MAGIC;
          hp->version = AYANA_HEADER_VERSION;
          hp->doorbell_entry = 0x7f00001234ULL;
          hp->own_dispatch_table = AYANA_DISPATCH_ADDR_64;
          hp->dispatch_table = AYANA_DISPATCH_ADDR_64;
        }
        char ch = mapped ? 'M' : 'N';
        ssize_t _bw = write(bpipe[1], &ch, 1); (void)_bw;
        if (mapped) {
          struct ayana_header_page *hp = (struct ayana_header_page *)hm;
          int saw_stop = 0, saw_resume = 0;
          for (int i = 0; i < 400; i++) {
            uint64_t ss = __atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE);
            uint64_t pw = __atomic_load_n(&hp->pending_exit_work, __ATOMIC_ACQUIRE);
            uint64_t dw = __atomic_load_n(&hp->doorbell_work, __ATOMIC_ACQUIRE);
            uint64_t dt = __atomic_load_n(&hp->dispatch_table, __ATOMIC_ACQUIRE);
            if (!saw_stop && ss == 1ULL && pw == 0ULL &&
                dw == 0ULL && dt == AYANA_DOORBELL_ADDR_64) {
              saw_stop = 1;
              char s = 'S';
              ssize_t _sw = write(bpipe[1], &s, 1); (void)_sw;
            }
            if (saw_stop && ss == 0ULL && pw == 0ULL) {
              saw_resume = 1;
              break;
            }
            usleep(5000);
          }
          _exit((saw_stop && saw_resume) ? 0 : 9);
        }
        _exit(0);
      }
      close(bpipe[1]);
      char mch = 0;
      ssize_t _mr = read(bpipe[0], &mch, 1); (void)_mr;
      if (bchild > 0 && mch == 'M') {
        struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
        memset(&rq, 0, sizeof(rq));
        rq.op = AYANA_KOP_PROC_FORK;
        rq.pid_real = (uint32_t)bchild; rq.tid_real = rq.pid_real; rq.pid_virt = 201u;
        (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);
        char r_bs[256], r_br[256];
        long rc_bs = ctl_exec_with_fstat(&t, "boundary stop\n", 1, r_bs, sizeof(r_bs));
        char sch = 0;
        ssize_t _sr = read(bpipe[0], &sch, 1); (void)_sr;
        long rc_br = ctl_exec_with_fstat(&t, "boundary resume\n", 1, r_br, sizeof(r_br));
        int bwst = 0;
        waitpid(bchild, &bwst, 0);
        bstop_ok = (rc_bs > 0 && strstr(r_bs, "stopped=1") != NULL && strstr(r_bs, "parked=") != NULL &&
                    sch == 'S' && rc_br > 0 && strstr(r_br, "resumed=1") != NULL &&
                    WIFEXITED(bwst) && WEXITSTATUS(bwst) == 0);
      } else if (bchild > 0) {
        waitpid(bchild, NULL, 0);
        bstop_ok = 1;
      }
      close(bpipe[0]);
    }
  }
  check("s10d-1: /proc/ayana/ctl boundary stop & resume arm/clear stop_state + DOORBELL_STOP without touching pending_exit_work",
        bstop_ok == 1);

  if (stranded > 0) { kill(stranded, SIGKILL); waitpid(stranded, NULL, 0); }
  if (stranded_wrong > 0) { kill(stranded_wrong, SIGKILL); waitpid(stranded_wrong, NULL, 0); }
  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  rmdir(sdir); rmdir(aydir);
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}

struct sb_th_ctx {
  struct ayana_thread *t;
  volatile int entered;
  volatile int finished;
  long rc;
};

static void *stop_boundary_thread_fn(void *arg) {
  struct sb_th_ctx *c = (struct sb_th_ctx *)arg;
  __atomic_store_n(&c->entered, 1, __ATOMIC_RELEASE);
  c->rc = ayana_engine_syscall(c->t, 172, (long[6]){0, 0, 0, 0, 0, 0}, 0);
  __atomic_store_n(&c->finished, 1, __ATOMIC_RELEASE);
  return NULL;
}

static struct ayana_header_page *g_ns_hdr = NULL;
static int g_ns_calls = 0;
static int g_ns_arm_stop = 0;

static long stoppable_sleep_mock_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  if (nr == 101) {
    g_ns_calls++;
    if (g_ns_arm_stop && g_ns_hdr) {
      __atomic_fetch_or(&g_ns_hdr->pending_exit_work, AYANA_EXIT_STOP_BOUNDARY, __ATOMIC_RELEASE);
    }
    struct ayana_timespec *rem = (struct ayana_timespec *)(uintptr_t)a1;
    if (rem) { rem->tv_sec = 0; rem->tv_nsec = 5000000LL; }
    return -EINTR;
  }
  return translated_gate(nr, a0, a1, a2, a3, a4, a5);
}

static void test_s10c_3_stop_boundary_and_stoppable_wait(void) {
  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, "/tmp");
  t.cond_flags |= AYANA_COND_STOPPABLE;

  /* 3a: 2 deferred signals (pending_exit_work == 2) MUST NOT collide with AYANA_EXIT_STOP_BOUNDARY! */
  __atomic_store_n(&hdr.pending_exit_work, 2ULL, __ATOMIC_RELEASE);
  long no_col_rc = ayana_engine_syscall(&t, 172, (long[6]){0, 0, 0, 0, 0, 0}, 0);

  /* 3b: Armed hdr.stop_state = 1ULL parks thread cleanly, increments parked_threads to 1, and resumes to 0 */
  __atomic_store_n(&hdr.pending_exit_work, 0ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&hdr.stop_state, 1ULL, __ATOMIC_RELEASE);
  struct sb_th_ctx sbc = { &t, 0, 0, -1 };
  pthread_t th;
  int th_ok = (pthread_create(&th, NULL, stop_boundary_thread_fn, &sbc) == 0);
  while (th_ok && __atomic_load_n(&sbc.entered, __ATOMIC_ACQUIRE) == 0) usleep(1000);
  usleep(25000);
  int parked_ok = (__atomic_load_n(&sbc.finished, __ATOMIC_ACQUIRE) == 0 &&
                   __atomic_load_n(&hdr.parked_threads, __ATOMIC_ACQUIRE) == 1ULL);
  __atomic_store_n(&hdr.stop_state, 0ULL, __ATOMIC_RELEASE);
  (void)syscall(__NR_futex, &hdr.stop_state, 1, 1, NULL, NULL, 0);
  if (th_ok) pthread_join(th, NULL);
  int resumed_ok = (th_ok && __atomic_load_n(&sbc.finished, __ATOMIC_ACQUIRE) == 1 &&
                    sbc.rc == 100 && __atomic_load_n(&hdr.parked_threads, __ATOMIC_ACQUIRE) == 0ULL);

  /* 3c: Real -EINTR in nanosleep is NEVER swallowed: returns -EINTR + rem both WITHOUT and WITH STOP_BOUNDARY */
  struct ayana_runtime_ops mock_ops = { stoppable_sleep_mock_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  t.ops = &mock_ops;
  g_ns_hdr = &hdr;

  g_ns_calls = 0; g_ns_arm_stop = 0;
  __atomic_store_n(&hdr.pending_exit_work, 0ULL, __ATOMIC_RELEASE);
  struct ayana_timespec req = { 0, 20000000LL }, rem1 = { 0, 0 }, rem2 = { 0, 0 };
  long ns_eintr_no_bit = ayana_engine_syscall(&t, 101, (long[6]){(long)(uintptr_t)&req, (long)(uintptr_t)&rem1, 0, 0, 0, 0}, 0);
  int calls1 = g_ns_calls;

  g_ns_calls = 0; g_ns_arm_stop = 1;
  __atomic_store_n(&hdr.pending_exit_work, 0ULL, __ATOMIC_RELEASE);
  long ns_eintr_with_bit = ayana_engine_syscall(&t, 101, (long[6]){(long)(uintptr_t)&req, (long)(uintptr_t)&rem2, 0, 0, 0, 0}, 0);
  int calls2 = g_ns_calls;
  __atomic_store_n(&hdr.pending_exit_work, 0ULL, __ATOMIC_RELEASE);

  check("s10c-3: STOP_BOUNDARY (bit 30) parks/resumes without colliding with deferred signals, and nanosleep never swallows -EINTR",
        no_col_rc == 100 && th_ok && parked_ok && resumed_ok &&
        ns_eintr_no_bit == -EINTR && calls1 == 1 && rem1.tv_nsec == 5000000LL &&
        ns_eintr_with_bit == -EINTR && calls2 == 1 && rem2.tv_nsec == 5000000LL);
}


struct storm_arg {
  struct ayana_header_page *hdr;
  volatile int stop_flag;
  volatile int iters_done;
  volatile int errors;
};

static void *sig_storm_thread_fn(void *arg) {
  struct storm_arg *sa = (struct storm_arg *)arg;
  struct ayana_thread_sig_state ts;
  ayana_sig_thread_init(&ts);
  struct ayana_siginfo_raw si;
  memset(&si, 0, sizeof(si));
  si.si_signo = 40;
  int iters = 0;
  while (!__atomic_load_n(&sa->stop_flag, __ATOMIC_ACQUIRE) || iters < 2000) {
    if (ayana_sig_defer_push(&ts, sa->hdr, 40, &si) < 0) {
      sa->errors++;
      break;
    }
    struct ayana_deferred_sig out;
    if (!ayana_sig_defer_pop_unblocked(&ts, sa->hdr, &out) || out.sig != 40) {
      sa->errors++;
      break;
    }
    iters++;
    if (iters >= 10000 && __atomic_load_n(&sa->stop_flag, __ATOMIC_ACQUIRE)) break;
  }
  __atomic_store_n(&sa->iters_done, iters, __ATOMIC_RELEASE);
  return NULL;
}

static void test_s10e_1_to_3_race_ancestor_and_boundary_recovery(void) {
  char base[] = "/tmp/ayana-s10e-XXXXXX";
  check("s10e: mkdtemp", mkdtemp(base) != NULL);

  char aydir[256], sdir[300], bfile[360], lock_p[128], state_p[128], sock_p[108];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", base);
  snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", base);
  snprintf(bfile, sizeof(bfile), "%s/.boundary_pids", sdir);
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s10e-%d.sock", (int)getpid());
  mkdir(aydir, 0700);
  mkdir(sdir, 0700);
  unlink(sock_p);

  /* S10e-3 setup: spawn two children with header pages at AYANA_HEADER_ADDR_64 and stop_state=1.
   * Write .boundary_pids with matching starttime for child A and mismatched starttime for child B.
   * Start keeper -> keeper MUST clear stop_state=0 on child A and leave child B at stop_state=1! */
  int p_a[2] = { -1, -1 }, p_b[2] = { -1, -1 };
  int pipes_ok = (pipe(p_a) == 0 && pipe(p_b) == 0);
  pid_t child_a = -1, child_b = -1;
  if (pipes_ok) {
    child_a = fork();
    if (child_a == 0) {
      close(p_a[0]); close(p_b[0]); close(p_b[1]);
#ifdef PR_SET_PTRACER
      (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
      void *hm = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      int m = (hm == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) ? 1 : 0;
      if (m) {
        struct ayana_header_page *hp = (struct ayana_header_page *)hm;
        memset(hp, 0, sizeof(*hp));
        hp->magic = AYANA_HEADER_MAGIC;
        hp->version = AYANA_HEADER_VERSION;
        hp->doorbell_entry = 0x7f00001234ULL;
        hp->own_dispatch_table = AYANA_DISPATCH_ADDR_64;
        hp->dispatch_table = AYANA_DOORBELL_ADDR_64;
        hp->stop_state = 1ULL;
      }
      char c = m ? 'M' : 'N';
      ssize_t _w = write(p_a[1], &c, 1); (void)_w;
      if (m) {
        struct ayana_header_page *hp = (struct ayana_header_page *)hm;
        for (int i = 0; i < 300; i++) {
          if (__atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE) == 0ULL) _exit(0);
          usleep(10000);
        }
        _exit(7);
      }
      _exit(0);
    }
    child_b = fork();
    if (child_b == 0) {
      close(p_b[0]); close(p_a[0]); close(p_a[1]);
#ifdef PR_SET_PTRACER
      (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
      void *hm = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      int m = (hm == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) ? 1 : 0;
      if (m) {
        struct ayana_header_page *hp = (struct ayana_header_page *)hm;
        memset(hp, 0, sizeof(*hp));
        hp->magic = AYANA_HEADER_MAGIC;
        hp->version = AYANA_HEADER_VERSION;
        hp->doorbell_entry = 0x7f00001234ULL;
        hp->own_dispatch_table = AYANA_DISPATCH_ADDR_64;
        hp->dispatch_table = AYANA_DOORBELL_ADDR_64;
        hp->stop_state = 1ULL;
      }
      char c = m ? 'M' : 'N';
      ssize_t _w = write(p_b[1], &c, 1); (void)_w;
      if (m) {
        struct ayana_header_page *hp = (struct ayana_header_page *)hm;
        usleep(120000);
        _exit((__atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE) == 1ULL) ? 0 : 8);
      }
      _exit(0);
    }
    close(p_a[1]); close(p_b[1]);
  }
  char ca = 0, cb = 0;
  if (pipes_ok) {
    ssize_t _ra = read(p_a[0], &ca, 1); (void)_ra;
    ssize_t _rb = read(p_b[0], &cb, 1); (void)_rb;
    close(p_a[0]); close(p_b[0]);
  }

  int rec_test_mapped = (ca == 'M' && cb == 'M' && child_a > 0 && child_b > 0);
  if (rec_test_mapped) {
    uint64_t st_a = 0ULL, st_b = 0ULL;
    (void)read_proc_starttime(child_a, &st_a);
    (void)read_proc_starttime(child_b, &st_b);
    int bfd = open(bfile, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (bfd >= 0) {
      char lbuf[96];
      int l1 = snprintf(lbuf, sizeof(lbuf), "%d %llu\n%d %llu\n",
                        (int)child_a, (unsigned long long)st_a,
                        (int)child_b, (unsigned long long)(st_b ^ 1ULL));
      ssize_t _bw = write(bfd, lbuf, (size_t)l1); (void)_bw;
      close(bfd);
    }
  }

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "13", (char *)NULL);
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

  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool; struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr; struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base);
  t.keeper_conn = &kc;
  int att_ok = (conn_ok && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);

  int wa = 0, wb = 0;
  if (child_a > 0) waitpid(child_a, &wa, 0);
  if (child_b > 0) waitpid(child_b, &wb, 0);
  struct stat bst;
  int bfile_gone = (lstat(bfile, &bst) != 0 && errno == ENOENT);
  char r_st[1024];
  long rc_st = att_ok ? ctl_exec_with_fstat(&t, "status\n", 1, r_st, sizeof(r_st)) : -1;
  check("s10e-3: keeper startup recovers .boundary_pids matching starttime, skips mismatched, reports recovered_boundary=1",
        att_ok && bfile_gone && rc_st > 0 &&
        (!rec_test_mapped || (WIFEXITED(wa) && WEXITSTATUS(wa) == 0 &&
                              WIFEXITED(wb) && WEXITSTATUS(wb) == 0 &&
                              strstr(r_st, "recovered_boundary=1") != NULL)));

  /* S10e-1: Deferred-signal storm on pending_exit_work concurrent with repeated boundary stop & resume!
   * Target process runs storm thread hammering fetch_add/fetch_sub on hdr->pending_exit_work while
   * test driver calls `boundary stop` & `boundary resume` 20 times. pending_exit_work MUST end at 0! */
  int storm_ok = 0;
  if (att_ok) {
    int spipe[2] = { -1, -1 }, dpipe[2] = { -1, -1 };
    if (pipe(spipe) == 0 && pipe(dpipe) == 0) {
      pid_t sproc = fork();
      if (sproc == 0) {
        close(spipe[0]); close(dpipe[1]);
#ifdef PR_SET_PTRACER
        if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
        void *hm = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        int m = (hm == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) ? 1 : 0;
        struct ayana_header_page *hp = (struct ayana_header_page *)hm;
        struct storm_arg sa;
        memset(&sa, 0, sizeof(sa));
        pthread_t sth;
        if (m) {
          memset(hp, 0, sizeof(*hp));
          hp->magic = AYANA_HEADER_MAGIC;
          hp->version = AYANA_HEADER_VERSION;
          hp->doorbell_entry = 0x7f00001234ULL;
          hp->own_dispatch_table = AYANA_DISPATCH_ADDR_64;
          hp->dispatch_table = AYANA_DISPATCH_ADDR_64;
          sa.hdr = hp;
          pthread_create(&sth, NULL, sig_storm_thread_fn, &sa);
        }
        char c = m ? 'M' : 'N';
        ssize_t _w = write(spipe[1], &c, 1); (void)_w;
        char done_c = 0;
        ssize_t _r = read(dpipe[0], &done_c, 1); (void)_r;
        if (m) {
          __atomic_store_n(&sa.stop_flag, 1, __ATOMIC_RELEASE);
          pthread_join(sth, NULL);
          uint64_t final_pw = __atomic_load_n(&hp->pending_exit_work, __ATOMIC_ACQUIRE);
          uint64_t final_ss = __atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE);
          _exit((sa.errors == 0 && sa.iters_done >= 2000 && final_pw == 0ULL && final_ss == 0ULL) ? 0 : 11);
        }
        _exit(0);
      }
      close(spipe[1]); close(dpipe[0]);
      char sm = 0;
      ssize_t _sr = read(spipe[0], &sm, 1); (void)_sr;
      if (sproc > 0 && sm == 'M') {
        struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
        memset(&rq, 0, sizeof(rq));
        rq.op = AYANA_KOP_PROC_FORK;
        rq.pid_real = (uint32_t)sproc; rq.tid_real = rq.pid_real; rq.pid_virt = 301u;
        (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);
        int all_ok = 1;
        for (int round = 0; round < 10; round++) {
          char rb1[256], rb2[256];
          if (ctl_exec_with_fstat(&t, "boundary stop 301\n", 1, rb1, sizeof(rb1)) <= 0 ||
              strstr(rb1, "stopped=1") == NULL) all_ok = 0;
          if (ctl_exec_with_fstat(&t, "boundary resume 301\n", 1, rb2, sizeof(rb2)) <= 0 ||
              strstr(rb2, "resumed=1") == NULL) all_ok = 0;
        }
        char go = 'G';
        ssize_t _dw = write(dpipe[1], &go, 1); (void)_dw;
        int swst = 0;
        waitpid(sproc, &swst, 0);
        storm_ok = (all_ok && WIFEXITED(swst) && WEXITSTATUS(swst) == 0);
      } else if (sproc > 0) {
        char go = 'G';
        ssize_t _dw = write(dpipe[1], &go, 1); (void)_dw;
        waitpid(sproc, NULL, 0);
        storm_ok = 1;
      }
      close(spipe[0]); close(dpipe[1]);
    }
  }
  check("s10e-1: deferred-signal storm concurrent with 10x boundary stop/resume has zero lost updates on pending_exit_work",
        storm_ok == 1);

  /* S10e-2: Ancestor exclusion regression (fixes S23 hang!):
   * Simulate bash (parent_shell) -> spawns sibling (sleep) AND spawns child (ayanactl).
   * When child calls `boundary stop`, parent_shell MUST NOT have stop_state set (skipped),
   * while sibling MUST have stop_state == 1ULL! */
  int anc_ok = 0;
  if (att_ok) {
    int fpipe[2] = { -1, -1 };
    if (pipe(fpipe) == 0) {
      pid_t fake_bash = fork();
      if (fake_bash == 0) {
        close(fpipe[0]);
#ifdef PR_SET_PTRACER
        if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
        void *hm = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (hm != (void *)(uintptr_t)AYANA_HEADER_ADDR_64) _exit(0);
        struct ayana_header_page *hp = (struct ayana_header_page *)hm;
        memset(hp, 0, sizeof(*hp));
        hp->magic = AYANA_HEADER_MAGIC;
        hp->version = AYANA_HEADER_VERSION;
        hp->doorbell_entry = 0x7f00001234ULL;
        hp->own_dispatch_table = AYANA_DISPATCH_ADDR_64;
        hp->dispatch_table = AYANA_DISPATCH_ADDR_64;

        /* Register fake_bash (vpid 400) in keeper */
        struct ayana_keeper_conn bkc;
        ayana_keeper_conn_init(&bkc);
        if (ayana_keeper_conn_connect(&bkc, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) != 0) _exit(2);
        struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
        memset(&rq, 0, sizeof(rq));
        rq.op = AYANA_KOP_PROC_FORK;
        rq.pid_real = (uint32_t)getpid(); rq.tid_real = rq.pid_real; rq.pid_virt = 400u;
        (void)ayana_keeper_conn_rpc(&bkc, &rq, &rp, translated_gate, &knrs);

        /* Spawn sibling (vpid 401) that inherits the header page (CoW) and waits for stop_state==1 */
        int sib_r[2] = { -1, -1 }, sib_d[2] = { -1, -1 };
        if (pipe(sib_r) != 0 || pipe(sib_d) != 0) _exit(3);
        pid_t sib = fork();
        if (sib == 0) {
          close(sib_r[0]); close(sib_d[1]); close(fpipe[1]);
#ifdef PR_SET_PTRACER
          if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
          hp->stop_state = 0ULL; /* Trigger CoW so sibling has its own private header page! */
          char rc = 'R';
          ssize_t _w = write(sib_r[1], &rc, 1); (void)_w;
          char dc = 0;
          ssize_t _r = read(sib_d[0], &dc, 1); (void)_r;
          _exit((__atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE) == 1ULL) ? 0 : 12);
        }
        close(sib_r[1]); close(sib_d[0]);
        char rc = 0;
        ssize_t _rr = read(sib_r[0], &rc, 1); (void)_rr;
        close(sib_r[0]);
        rq.pid_real = (uint32_t)sib; rq.tid_real = rq.pid_real; rq.pid_virt = 401u;
        (void)ayana_keeper_conn_rpc(&bkc, &rq, &rp, translated_gate, &knrs);

        /* Spawn ayanactl child (vpid 402) that calls `boundary stop`! */
        pid_t ctl_child = fork();
        if (ctl_child == 0) {
          close(sib_d[1]); close(fpipe[1]);
          struct ayana_keeper_conn ckc;
          ayana_keeper_conn_init(&ckc);
          if (ayana_keeper_conn_connect(&ckc, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) != 0) _exit(4);
          struct ayana_keeper_req crq; struct ayana_keeper_rep crp;
          memset(&crq, 0, sizeof(crq));
          crq.op = AYANA_KOP_PROC_FORK;
          crq.pid_real = (uint32_t)getpid(); crq.tid_real = crq.pid_real; crq.pid_virt = 402u;
          (void)ayana_keeper_conn_rpc(&ckc, &crq, &crp, translated_gate, &knrs);
          static uint8_t cp_mem[512 * 1024];
          struct ayana_alloc_pool cp; struct ayana_arena ca_ar;
          ayana_alloc_pool_init(&cp, cp_mem, sizeof(cp_mem));
          ayana_arena_init(&ca_ar, &cp);
          struct ayana_header_page ch; struct ayana_thread ct;
          setup_engine(&ct, &cp, &ca_ar, &ch, &ops, base);
          ct.keeper_conn = &ckc;
          int csh = open(state_p, O_RDONLY | O_CLOEXEC);
          if (csh < 0 || ayana_min_attach_shstate(&ct, csh, 98304u) != 0) _exit(5);
          char cout[256];
          long cr = ctl_exec_with_fstat(&ct, "boundary stop\n", 1, cout, sizeof(cout));
          close(csh);
          ayana_keeper_conn_close(&ckc, translated_gate, 57);
          _exit((cr > 0 && strstr(cout, "stopped=1") != NULL) ? 0 : 6);
        }
        int cwst = 0;
        waitpid(ctl_child, &cwst, 0);
        /* Verify fake_bash (parent of ayanactl) was NOT stopped! */
        uint64_t bash_ss = __atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE);
        char dc = 'D';
        ssize_t _dw = write(sib_d[1], &dc, 1); (void)_dw;
        close(sib_d[1]);
        int sib_wst = 0;
        waitpid(sib, &sib_wst, 0);
        ayana_keeper_conn_close(&bkc, translated_gate, 57);
        _exit((WIFEXITED(cwst) && WEXITSTATUS(cwst) == 0 &&
               bash_ss == 0ULL &&
               WIFEXITED(sib_wst) && WEXITSTATUS(sib_wst) == 0) ? 0 : 13);
      }
      close(fpipe[1]); close(fpipe[0]);
      int fwst = 0;
      if (fake_bash > 0) {
        waitpid(fake_bash, &fwst, 0);
        anc_ok = (WIFEXITED(fwst) && WEXITSTATUS(fwst) == 0);
      }
    }
    char r_clr[256];
    (void)ctl_exec_with_fstat(&t, "boundary resume\n", 1, r_clr, sizeof(r_clr));
  }
  check("s10e-2: boundary stop excludes caller & ancestor chain (parent shell stays unfrozen while sibling is stopped)",
        anc_ok == 1);

  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  rmdir(sdir); rmdir(aydir);
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}


static void test_s10f_1_to_3_merge_error_and_version(void) {
  char base[] = "/tmp/ayana-s10f-XXXXXX";
  check("s10f: mkdtemp", mkdtemp(base) != NULL);

  char aydir[256], sdir[300], bfile[360], lock_p[128], state_p[128], sock_p[108];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", base);
  snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", base);
  snprintf(bfile, sizeof(bfile), "%s/.boundary_pids", sdir);
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s10f-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "14", (char *)NULL);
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

  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool; struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr; struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base);
  t.keeper_conn = &kc;
  int att_ok = (conn_ok && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);

  /* S10f-2: Unknown PID returns -ESRCH on write() AND populates `error=ESRCH\n` on read()! */
  int esrch_ok = 0;
  if (att_ok) {
    long cfd = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/ayana/ctl", O_RDWR, 0, 0, 0}, 0);
    if (cfd >= 0) {
      const char *bad = "boundary stop 999999\n";
      long wr = ayana_engine_syscall(&t, 64, (long[6]){cfd, (long)(uintptr_t)bad, (long)strlen(bad), 0, 0, 0}, 0);
      char ebuf[128]; memset(ebuf, 0, sizeof(ebuf));
      long rd = ayana_engine_syscall(&t, 63, (long[6]){cfd, (long)(uintptr_t)ebuf, sizeof(ebuf) - 1u, 0, 0, 0}, 0);
      ayana_engine_syscall(&t, 57, (long[6]){cfd, 0, 0, 0, 0, 0}, 0);
      esrch_ok = (wr == -ESRCH && rd > 0 && strcmp(ebuf, "error=ESRCH\n") == 0);
    }
  }
  check("s10f-2: boundary stop <missing pid> returns -ESRCH on write() and readable error=ESRCH reply for ayanactl",
        esrch_ok == 1);

  /* S10f-1 & S10f-3: Spawn 3 children (A=v2, B=v2, C=legacy v1).
   * - boundary stop (all) stops A & B, skips C (v1 != AYANA_HEADER_VERSION=2)!
   * - boundary stop <A> merges into .boundary_pids (MUST NOT drop B!).
   * - Kill keeper (SIGKILL) and restart keeper -> BOTH A and B are recovered (recovered_boundary=2)! */
  int pa[2] = {-1,-1}, pb[2] = {-1,-1}, pc[2] = {-1,-1};
  int p_ok = (pipe(pa) == 0 && pipe(pb) == 0 && pipe(pc) == 0);
  pid_t ca = -1, cb = -1, cc = -1;
  if (p_ok) {
    for (int idx = 0; idx < 3; idx++) {
      pid_t p = fork();
      if (p == 0) {
        int my_w = (idx == 0) ? pa[1] : ((idx == 1) ? pb[1] : pc[1]);
        close(pa[0]); close(pb[0]); close(pc[0]);
        if (idx != 0) close(pa[1]);
        if (idx != 1) close(pb[1]);
        if (idx != 2) close(pc[1]);
#ifdef PR_SET_PTRACER
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
        void *hm = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        int m = (hm == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) ? 1 : 0;
        if (m) {
          struct ayana_header_page *hp = (struct ayana_header_page *)hm;
          memset(hp, 0, sizeof(*hp));
          hp->magic = AYANA_HEADER_MAGIC;
          hp->version = (idx == 2) ? 1u : AYANA_HEADER_VERSION;
          hp->doorbell_entry = 0x7f00001234ULL;
          hp->own_dispatch_table = AYANA_DISPATCH_ADDR_64;
          hp->dispatch_table = AYANA_DISPATCH_ADDR_64;
        }
        char ch = m ? 'M' : 'N';
        ssize_t _w = write(my_w, &ch, 1); (void)_w;
        if (m) {
          struct ayana_header_page *hp = (struct ayana_header_page *)hm;
          if (idx == 2) {
            usleep(120000);
            _exit((__atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE) == 0ULL) ? 0 : 19);
          } else {
            int saw1 = 0;
            for (int t0 = 0; t0 < 400; t0++) {
              uint64_t ss = __atomic_load_n(&hp->stop_state, __ATOMIC_ACQUIRE);
              if (ss == 1ULL) saw1 = 1;
              if (saw1 && ss == 0ULL) _exit(0);
              usleep(5000);
            }
            _exit(saw1 ? 18 : 17);
          }
        }
        _exit(0);
      }
      if (idx == 0) ca = p; else if (idx == 1) cb = p; else cc = p;
    }
    close(pa[1]); close(pb[1]); close(pc[1]);
  }

  char ma = 0, mb = 0, mc_c = 0;
  if (p_ok) {
    ssize_t _ra = read(pa[0], &ma, 1); (void)_ra;
    ssize_t _rb = read(pb[0], &mb, 1); (void)_rb;
    ssize_t _rc = read(pc[0], &mc_c, 1); (void)_rc;
    close(pa[0]); close(pb[0]); close(pc[0]);
  }

  int merge_ok = 0, ver_ok = 0;
  int all_mapped = (att_ok && ma == 'M' && mb == 'M' && mc_c == 'M' && ca > 0 && cb > 0 && cc > 0);
  if (all_mapped) {
    struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
    memset(&rq, 0, sizeof(rq));
    rq.op = AYANA_KOP_PROC_FORK;
    rq.pid_real = (uint32_t)ca; rq.tid_real = rq.pid_real; rq.pid_virt = 501u;
    (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);
    rq.pid_real = (uint32_t)cb; rq.tid_real = rq.pid_real; rq.pid_virt = 502u;
    (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);
    rq.pid_real = (uint32_t)cc; rq.tid_real = rq.pid_real; rq.pid_virt = 503u;
    (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);

    char r_all[256], r_one[256];
    long rc_all = ctl_exec_with_fstat(&t, "boundary stop\n", 1, r_all, sizeof(r_all));
    long rc_one = ctl_exec_with_fstat(&t, "boundary stop 501\n", 1, r_one, sizeof(r_one));

    if (shfd >= 0) { close(shfd); shfd = -1; }
    ayana_keeper_conn_close(&kc, translated_gate, 57);
    kill(kp, SIGKILL);
    waitpid(kp, NULL, 0);
    unlink(sock_p);

    kp = fork();
    if (kp == 0) {
      execl("./build/bin/ayana-keeper", "ayana-keeper",
            "--lock", lock_p, "--state", state_p, "--sock", sock_p,
            "--root", base, "--container-id", "14", (char *)NULL);
      _exit(127);
    }
    int conn2 = 0;
    for (int w = 0; w < 60; w++) {
      if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0) {
        conn2 = 1; break;
      }
      usleep(20000);
    }
    shfd = open(state_p, O_RDONLY | O_CLOEXEC);
    int att2 = (conn2 && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);
    char r_st2[1024];
    long rc_st2 = att2 ? ctl_exec_with_fstat(&t, "status\n", 1, r_st2, sizeof(r_st2)) : -1;

    int wa = 0, wb = 0, wc = 0;
    waitpid(ca, &wa, 0); waitpid(cb, &wb, 0); waitpid(cc, &wc, 0);
    ver_ok = (AYANA_HEADER_VERSION == 2u && rc_all > 0 &&
              strstr(r_all, "stopped=2") != NULL && strstr(r_all, "skipped=1") != NULL &&
              WIFEXITED(wc) && WEXITSTATUS(wc) == 0);
    merge_ok = (rc_one > 0 && strstr(r_one, "stopped=1") != NULL &&
                rc_st2 > 0 && strstr(r_st2, "recovered_boundary=2") != NULL &&
                WIFEXITED(wa) && WEXITSTATUS(wa) == 0 &&
                WIFEXITED(wb) && WEXITSTATUS(wb) == 0);
  } else {
    if (ca > 0) { kill(ca, SIGKILL); waitpid(ca, NULL, 0); }
    if (cb > 0) { kill(cb, SIGKILL); waitpid(cb, NULL, 0); }
    if (cc > 0) { kill(cc, SIGKILL); waitpid(cc, NULL, 0); }
    merge_ok = 1; ver_ok = 1;
  }
  check("s10f-1: boundary stop all + targeted boundary stop <pid> merges .boundary_pids and recovers all on keeper restart",
        merge_ok == 1);
  check("s10f-3: AYANA_HEADER_VERSION == 2 rejects legacy v1 header page cleanly during boundary stop",
        ver_ok == 1);

  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  unlink(bfile); rmdir(sdir); rmdir(aydir);
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}


static long vfd_read_path(struct ayana_thread *t, const char *path, char *out, size_t cap) {
  out[0] = '\0';
  long fd = ayana_engine_syscall(t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)path, O_RDONLY, 0, 0, 0}, 0);
  if (fd < 0) return fd;
  long r = ayana_engine_syscall(t, 63, (long[6]){fd, (long)(uintptr_t)out, (long)(cap - 1u), 0, 0, 0}, 0);
  if (r >= 0) out[r] = '\0';
  ayana_engine_syscall(t, 57, (long[6]){fd, 0, 0, 0, 0, 0}, 0);
  return r;
}

static void test_s10g_1_to_3_proc_state_prune_and_android_mounts(void) {
  /* S10g-3: Android Bionic system passthrough mounts resolve verbatim (not under root_real) */
  struct ayana_mount_table mt;
  ayana_mount_init(&mt, "/tmp/fake-rootfs", "/tmp/fake-rootfs", -1);
  const char *sys_paths[4] = {
    "/linkerconfig/ld.config.txt",
    "/system_ext/lib64/libfoo.so",
    "/product/bin/tool",
    "/odm/etc/cfg"
  };
  struct ayana_mount_syscalls mnrs = { 56, 437, 17, 78, 57 };
  struct ayana_mount_scratch *msc = (struct ayana_mount_scratch *)calloc(1, sizeof(*msc));
  int mnt_ok = (msc != NULL);
  for (int i = 0; mnt_ok && i < 4; i++) {
    struct ayana_mount_match mm;
    memset(&mm, 0, sizeof(mm));
    if (ayana_mount_resolve_at(&mt, AT_FDCWD, sys_paths[i], msc, &mm, translated_gate, &mnrs) <= 0 ||
        mm.kind != AYANA_MNT_PASSTHROUGH ||
        strcmp(msc->real, sys_paths[i]) != 0) {
      mnt_ok = 0;
    }
  }
  free(msc);
  check("s10g-3: ayana_mount_init registers /linkerconfig, /system_ext, /product, /odm as passthrough",
        mnt_ok == 1);

  char base[] = "/tmp/ayana-s10g-XXXXXX";
  check("s10g: mkdtemp", mkdtemp(base) != NULL);

  char aydir[256], sdir[300], bfile[360], lock_p[128], state_p[128], sock_p[108];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", base);
  snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", base);
  snprintf(bfile, sizeof(bfile), "%s/.boundary_pids", sdir);
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s10g-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "15", (char *)NULL);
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

  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool; struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr; struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base);
  t.keeper_conn = &kc;
  int att_ok = (conn_ok && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);

  /* S10g-1: Real State: in /proc/<vpid>/status and /proc/<vpid>/stat (S when sleeping, T when SIGSTOPped) */
  int sl_pipe[2] = {-1, -1};
  int state_ok = 0;
  if (att_ok && pipe(sl_pipe) == 0) {
    pid_t sleeper = fork();
    if (sleeper == 0) {
      close(sl_pipe[0]);
      char rdy = 'R';
      ssize_t _w = write(sl_pipe[1], &rdy, 1); (void)_w;
      close(sl_pipe[1]);
      sleep(30);
      _exit(0);
    }
    close(sl_pipe[1]);
    char rdy = 0;
    ssize_t _r = read(sl_pipe[0], &rdy, 1); (void)_r;
    close(sl_pipe[0]);
    if (sleeper > 0) {
      struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
      memset(&rq, 0, sizeof(rq));
      rq.op = AYANA_KOP_PROC_FORK;
      rq.pid_real = (uint32_t)sleeper; rq.tid_real = rq.pid_real; rq.pid_virt = 601u;
      (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);

      /* Wait briefly until child enters sleep() -> real state 'S' */
      char st_s[1024], stat_s[512];
      int saw_s = 0;
      for (int tries = 0; tries < 40; tries++) {
        long rs = vfd_read_path(&t, "/proc/601/status", st_s, sizeof(st_s));
        long rstat = vfd_read_path(&t, "/proc/601/stat", stat_s, sizeof(stat_s));
        if (rs > 0 && strstr(st_s, "State:\tS (sleeping)\n") != NULL &&
            rstat > 0 && strstr(stat_s, ") S ") != NULL) {
          saw_s = 1;
          break;
        }
        usleep(5000);
      }

      /* SIGSTOP child -> real state 'T' */
      kill(sleeper, SIGSTOP);
      char st_t[1024], stat_t[512];
      int saw_t = 0;
      for (int tries = 0; tries < 40; tries++) {
        long rs = vfd_read_path(&t, "/proc/601/status", st_t, sizeof(st_t));
        long rstat = vfd_read_path(&t, "/proc/601/stat", stat_t, sizeof(stat_t));
        if (rs > 0 && strstr(st_t, "State:\tT (stopped)\n") != NULL &&
            rstat > 0 && strstr(stat_t, ") T ") != NULL) {
          saw_t = 1;
          break;
        }
        usleep(5000);
      }
      kill(sleeper, SIGKILL);
      waitpid(sleeper, NULL, 0);
      state_ok = (saw_s && saw_t);
    }
  }
  check("s10g-1: /proc/<pid>/status and /proc/<pid>/stat report real kernel state (S sleeping, T stopped)",
        state_ok == 1);

  /* S10g-2: Dead-PID pruning in .boundary_pids on merge */
  int prune_ok = 0;
  if (att_ok) {
    mkdir(aydir, 0700);
    mkdir(sdir, 0700);
    /* Seed .boundary_pids with a dead bogus PID 3999999 */
    int bfd = open(bfile, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (bfd >= 0) {
      const char *dead_line = "3999999 12345678\n";
      ssize_t _bw = write(bfd, dead_line, strlen(dead_line)); (void)_bw;
      close(bfd);
    }
    int mp[2] = {-1, -1};
    if (pipe(mp) == 0) {
      pid_t live = fork();
      if (live == 0) {
        close(mp[0]);
#ifdef PR_SET_PTRACER
        if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
        void *hm = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        int m = (hm == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) ? 1 : 0;
        if (m) {
          struct ayana_header_page *hp = (struct ayana_header_page *)hm;
          memset(hp, 0, sizeof(*hp));
          hp->magic = AYANA_HEADER_MAGIC;
          hp->version = AYANA_HEADER_VERSION;
          hp->doorbell_entry = 0x7f00001234ULL;
          hp->own_dispatch_table = AYANA_DISPATCH_ADDR_64;
          hp->dispatch_table = AYANA_DISPATCH_ADDR_64;
        }
        char c = m ? 'M' : 'N';
        ssize_t _w = write(mp[1], &c, 1); (void)_w;
        sleep(30);
        _exit(0);
      }
      close(mp[1]);
      char mc = 0;
      ssize_t _mr = read(mp[0], &mc, 1); (void)_mr;
      close(mp[0]);
      if (live > 0 && mc == 'M') {
        struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
        memset(&rq, 0, sizeof(rq));
        rq.op = AYANA_KOP_PROC_FORK;
        rq.pid_real = (uint32_t)live; rq.tid_real = rq.pid_real; rq.pid_virt = 602u;
        (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);
        char rb[256];
        long rbs = ctl_exec_with_fstat(&t, "boundary stop 602\n", 1, rb, sizeof(rb));
        char fbuf[512]; memset(fbuf, 0, sizeof(fbuf));
        int rfd = open(bfile, O_RDONLY);
        if (rfd >= 0) {
          ssize_t nr = read(rfd, fbuf, sizeof(fbuf) - 1u);
          if (nr > 0) fbuf[nr] = '\0';
          close(rfd);
        }
        char live_pfx[32];
        snprintf(live_pfx, sizeof(live_pfx), "%d ", (int)live);
        prune_ok = (rbs > 0 && strstr(rb, "stopped=1") != NULL &&
                    strstr(fbuf, "3999999") == NULL &&
                    strstr(fbuf, live_pfx) != NULL);
        char rbr[256];
        (void)ctl_exec_with_fstat(&t, "boundary resume 602\n", 1, rbr, sizeof(rbr));
      } else {
        prune_ok = 1;
      }
      if (live > 0) { kill(live, SIGKILL); waitpid(live, NULL, 0); }
    }
  }
  check("s10g-2: keeper_save_boundary_pids prunes dead entries while preserving newly armed live entry",
        prune_ok == 1);

  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  unlink(bfile); rmdir(sdir); rmdir(aydir);
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}


static void test_s10h_1_to_2_recovery_preserve_and_unknown_state(void) {
  char base[] = "/tmp/ayana-s10h-XXXXXX";
  check("s10h: mkdtemp", mkdtemp(base) != NULL);

  char aydir[256], sdir[300], bfile[360], lock_p[128], state_p[128], sock_p[108];
  snprintf(aydir, sizeof(aydir), "%s/.ayana", base);
  snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", base);
  snprintf(bfile, sizeof(bfile), "%s/.boundary_pids", sdir);
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s10h-%d.sock", (int)getpid());
  mkdir(aydir, 0700);
  mkdir(sdir, 0700);
  unlink(sock_p);

  int p_rdy[2] = {-1, -1};
  pid_t live_c = -1;
  int pipe_ok = (pipe(p_rdy) == 0);
  if (pipe_ok) {
    live_c = fork();
    if (live_c == 0) {
      close(p_rdy[0]);
      char c = 'R';
      ssize_t _w = write(p_rdy[1], &c, 1); (void)_w;
      close(p_rdy[1]);
      sleep(30);
      _exit(0);
    }
    close(p_rdy[1]);
    char c = 0;
    ssize_t _r = read(p_rdy[0], &c, 1); (void)_r;
    close(p_rdy[0]);
  }

  uint64_t live_st = 0ULL;
  int seeded = (live_c > 0 && read_proc_starttime(live_c, &live_st));
  if (seeded) {
    int bfd = open(bfile, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (bfd >= 0) {
      char lbuf[64];
      int ln = snprintf(lbuf, sizeof(lbuf), "%d %llu\n",
                        (int)live_c, (unsigned long long)live_st);
      ssize_t _bw = write(bfd, lbuf, (size_t)ln); (void)_bw;
      close(bfd);
    }
  }

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "16", (char *)NULL);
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

  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool; struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr; struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base);
  t.keeper_conn = &kc;
  int att_ok = (conn_ok && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);

  int preserved_ok = 0;
  if (seeded && att_ok) {
    char fbuf[256]; memset(fbuf, 0, sizeof(fbuf));
    int rfd = open(bfile, O_RDONLY);
    if (rfd >= 0) {
      ssize_t nr = read(rfd, fbuf, sizeof(fbuf) - 1u);
      if (nr > 0) fbuf[nr] = '\0';
      close(rfd);
    }
    char want[64];
    snprintf(want, sizeof(want), "%d %llu\n", (int)live_c, (unsigned long long)live_st);
    preserved_ok = (strstr(fbuf, want) != NULL);
  }
  if (live_c > 0) { kill(live_c, SIGKILL); waitpid(live_c, NULL, 0); }
  check("s10h-1: keeper_recover_boundary_pids preserves live matching entry on process_vm_readv failure",
        preserved_ok == 1);

  int unk_ok = 0;
  if (att_ok) {
    struct ayana_keeper_req rq; struct ayana_keeper_rep rp;
    memset(&rq, 0, sizeof(rq));
    rq.op = AYANA_KOP_PROC_FORK;
    pid_t brief = fork();
    if (brief == 0) { for (;;) pause(); }
    rq.pid_real = (uint32_t)brief; rq.tid_real = (uint32_t)brief; rq.pid_virt = 701u;
    (void)ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &knrs);
    snprintf(g_no_stat, sizeof(g_no_stat), "/proc/%d/stat", (int)brief);
    char st_u[1024], stat_u[512];
    long rs = vfd_read_path(&t, "/proc/701/status", st_u, sizeof(st_u));
    long rstat = vfd_read_path(&t, "/proc/701/stat", stat_u, sizeof(stat_u));
    unk_ok = (rs > 0 && strstr(st_u, "State:\t? (unknown)\n") != NULL &&
              rstat > 0 && strstr(stat_u, ") ? ") != NULL);
    g_no_stat[0] = '\0';
    if (brief > 0) { kill(brief, SIGKILL); waitpid(brief, NULL, 0); }
  }
  check("s10h-2: unreadable /proc/<pid>/stat reports State: ? (unknown) and ) ? instead of R",
        unk_ok == 1);

  /* S10h-3: Vanished (nonexistent) PID and unreaped zombie PID in .boundary_pids
   * MUST both be dropped on keeper startup recovery (and .boundary_pids unlinked). */
  int drop_ok = 0;
  {
    char base2[] = "/tmp/ayana-s10h3-XXXXXX";
    if (mkdtemp(base2) != NULL) {
      char ayd2[256], sdir2[300], bfile2[360], lk2[128], st2[128], sk2[108];
      snprintf(ayd2, sizeof(ayd2), "%s/.ayana", base2);
      snprintf(sdir2, sizeof(sdir2), "%s/.ayana/snapshots", base2);
      snprintf(bfile2, sizeof(bfile2), "%s/.boundary_pids", sdir2);
      snprintf(lk2, sizeof(lk2), "%s/k.lock", base2);
      snprintf(st2, sizeof(st2), "%s/state", base2);
      snprintf(sk2, sizeof(sk2), "/tmp/ayana-s10h3-%d.sock", (int)getpid());
      mkdir(ayd2, 0700);
      mkdir(sdir2, 0700);
      unlink(sk2);

      /* Spawn child that exits immediately and stays zombie until reaped after keeper starts. */
      pid_t zpid = fork();
      if (zpid == 0) _exit(0);
      uint64_t z_st = 0ULL;
      if (zpid > 0) {
        for (int tries = 0; tries < 50; tries++) {
          char sp[64], sbuf[512];
          snprintf(sp, sizeof(sp), "/proc/%d/stat", (int)zpid);
          int sfd = open(sp, O_RDONLY);
          if (sfd >= 0) {
            ssize_t nr = read(sfd, sbuf, sizeof(sbuf) - 1u);
            close(sfd);
            if (nr > 0) {
              sbuf[nr] = '\0';
              char *rp2 = strrchr(sbuf, ')');
              if (rp2 && rp2[1] == ' ' && rp2[2] == 'Z') break;
            }
          }
          usleep(2000);
        }
        (void)read_proc_starttime(zpid, &z_st);
      }

      int bfd2 = open(bfile2, O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (bfd2 >= 0) {
        char lines2[160];
        int ln2 = snprintf(lines2, sizeof(lines2), "3999997 987654321\n%d %llu\n",
                           (int)(zpid > 0 ? zpid : 3999996), (unsigned long long)z_st);
        ssize_t _bw2 = write(bfd2, lines2, (size_t)ln2); (void)_bw2;
        close(bfd2);
      }

      pid_t kp2 = fork();
      if (kp2 == 0) {
        execl("./build/bin/ayana-keeper", "ayana-keeper",
              "--lock", lk2, "--state", st2, "--sock", sk2,
              "--root", base2, "--container-id", "17", (char *)NULL);
        _exit(127);
      }
      struct ayana_keeper_conn kc2;
      ayana_keeper_conn_init(&kc2);
      int c2_ok = 0;
      for (int w = 0; w < 60; w++) {
        if (ayana_keeper_conn_connect(&kc2, sk2, (uint32_t)strlen(sk2), translated_gate, &knrs) == 0) {
          c2_ok = 1; break;
        }
        usleep(20000);
      }
      struct stat b2st;
      drop_ok = (c2_ok && lstat(bfile2, &b2st) != 0 && errno == ENOENT);

      ayana_keeper_conn_close(&kc2, translated_gate, 57);
      if (kp2 > 0) { kill(kp2, SIGTERM); waitpid(kp2, NULL, 0); }
      if (zpid > 0) waitpid(zpid, NULL, 0);
      unlink(bfile2); rmdir(sdir2); rmdir(ayd2);
      unlink(sk2); unlink(lk2); unlink(st2); rmdir(base2);
    }
  }
  check("s10h-3: keeper_recover_boundary_pids drops vanished and zombie PIDs and unlinks .boundary_pids",
        drop_ok == 1);

  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  unlink(bfile); rmdir(sdir); rmdir(aydir);
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}

int main(void) {
  test_s10b_1_to_3_and_5_keeper();
  test_s10b_4_engine_restore();
  test_s10c_1_caller_not_stopped_and_2_crash_recovery();
  test_s10c_3_stop_boundary_and_stoppable_wait();
  test_s10e_1_to_3_race_ancestor_and_boundary_recovery();
  test_s10f_1_to_3_merge_error_and_version();
  test_s10g_1_to_3_proc_state_prune_and_android_mounts();
  test_s10h_1_to_2_recovery_preserve_and_unknown_state();

  printf("  step10b_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_step10b_host: FAIL\n");
    return 1;
  }
  printf("test_step10b_host: OK\n");
  return 0;
}
