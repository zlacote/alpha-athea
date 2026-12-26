/*
 * Step 12, part 1 host test suite: emulated cgroup v2 (execution-model 4.9, 9).
 * A real keeper process, the engine of the runtime as its client, and real
 * child processes that are limited, frozen and killed.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/keeper_ipc.h"
#include "ayana/ns_user.h"
#include "ayana/shared_state.h"

#define CG "/sys/fs/cgroup"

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
  static const short map[][2] = {
    { 5, __NR_setxattr }, { 6, __NR_lsetxattr }, { 7, __NR_fsetxattr }, { 8, __NR_getxattr },
    { 9, __NR_lgetxattr }, { 10, __NR_fgetxattr }, { 17, __NR_getcwd }, { 23, __NR_dup }, { 24, __NR_dup3 },
    { 25, __NR_fcntl }, { 27, __NR_inotify_add_watch }, { 33, __NR_mknodat }, { 34, __NR_mkdirat },
    { 35, __NR_unlinkat }, { 36, __NR_symlinkat }, { 37, __NR_linkat }, { 38, __NR_renameat },
    { 43, __NR_statfs }, { 44, __NR_fstatfs }, { 45, __NR_truncate }, { 46, __NR_ftruncate },
    { 48, __NR_faccessat }, { 49, __NR_chdir }, { 50, __NR_fchdir }, { 52, __NR_fchmod },
    { 53, __NR_fchmodat }, { 54, __NR_fchownat }, { 55, __NR_fchown }, { 56, __NR_openat }, { 57, __NR_close },
    { 61, __NR_getdents64 }, { 62, __NR_lseek }, { 63, __NR_read }, { 64, __NR_write }, { 65, __NR_readv },
    { 66, __NR_writev }, { 67, __NR_pread64 }, { 68, __NR_pwrite64 }, { 78, __NR_readlinkat },
    { 73, __NR_ppoll }, { 79, __NR_newfstatat }, { 80, __NR_fstat }, { 95, __NR_waitid }, { 101, __NR_nanosleep },
    { 198, __NR_socket }, { 203, __NR_connect }, { 206, __NR_sendto }, { 207, __NR_recvfrom },
    { 209, __NR_getsockopt }, { 211, __NR_sendmsg }, { 212, __NR_recvmsg }, { 215, __NR_munmap },
    { 222, __NR_mmap }, { 260, __NR_wait4 }, { 276, __NR_renameat2 }, { 291, __NR_statx },
  };
  for (size_t i = 0u; i < sizeof(map) / sizeof(map[0]); i++) {
    if (map[i][0] == a64_nr) return map[i][1];
  }
  return a64_nr;
#endif
}

#define WAIT_GATE_NR(nr) host_nr_from_a64(nr)
#include "wait_gate_host.h"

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

/* ---- container under test ------------------------------------------------ */

static const struct ayana_keeper_syscalls g_knrs = { 198, 203, 206, 207, 57 };
static struct ayana_runtime_ops g_ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, host_wait_gate };
static char  g_base[64], g_lock[128], g_state[128], g_sock[108];
static pid_t g_keeper;
static struct ayana_keeper_conn g_kc;
static int   g_shfd = -1;

struct client {
  uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  struct ayana_header_page hdr;
  struct ayana_thread t;
};
static struct client g_root_cl, g_user_cl;
static struct client *g_cl = &g_root_cl;

static void client_setup(struct client *c, uint32_t rpid, uint32_t vpid, uint32_t uid) {
  memset(c, 0, sizeof(*c));
  ayana_alloc_pool_init(&c->pool, c->pool_mem, sizeof(c->pool_mem));
  ayana_arena_init(&c->ar, &c->pool);
  struct ayana_thread *t = &c->t;
  t->ops = &g_ops; t->header = &c->hdr; t->arena = &c->ar;
  t->window_base = AYANA_WINDOW_BASE_64;
  t->window_size = AYANA_WINDOW_SIZE_64;
  t->pid_real = rpid; t->pid_virt = vpid;
  t->tid_real = rpid; t->tid_virt = vpid;
  struct ayana_min_setup_cfg s;
  memset(&s, 0, sizeof(s));
  s.pool = &c->pool; s.arena = &c->ar;
  s.brk_base = 0x20000000ULL;
  s.real_nofile_max = 4096ULL;
  s.init_nofile_cur = 1024ULL;
  s.init_nofile_max = 1024ULL;
  s.root_real = g_base;
  s.root_kreal = g_base;
  s.root_fd = open(g_base, O_PATH | O_DIRECTORY | O_CLOEXEC);
  s.real_uid = (uint32_t)getuid();
  s.real_gid = (uint32_t)getgid();
  s.has_tok_creds = 1u;
  s.ruid = s.euid = s.suid = s.fsuid = uid;
  s.rgid = s.egid = s.sgid = s.fsgid = uid;
  if (uid == 0u) { s.cap_eff = AYANA_CAP_FULL_MASK; s.cap_prm = AYANA_CAP_FULL_MASK; }
  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &s);
  t->keeper_conn = &g_kc;
}

static long E(long nr, long a, long b, long c, long d, long e) {
  long args[6] = { a, b, c, d, e, 0 };
  g_wait_word = &g_cl->t.wait_word;   /* a kick may come before the wait gate */
  return ayana_engine_syscall(&g_cl->t, nr, args, 0);
}

static long kop(uint32_t op, uint32_t rpid, uint32_t vpid, uint64_t a0, uint64_t a1, uint64_t *val0) {
  struct ayana_keeper_req rq;
  struct ayana_keeper_rep rp;
  memset(&rq, 0, sizeof(rq));
  memset(&rp, 0, sizeof(rp));
  rq.op = op; rq.pid_real = rpid; rq.tid_real = rpid; rq.pid_virt = vpid;
  rq.arg0 = a0; rq.arg1 = a1;
  long rc = ayana_keeper_conn_rpc(&g_kc, &rq, &rp, translated_gate, &g_knrs);
  if (val0) *val0 = rp.val0;
  return rc;
}

static int start_keeper(void) {
  unlink(g_sock);
  g_keeper = fork();
  if (g_keeper == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper", "--lock", g_lock, "--state", g_state,
          "--sock", g_sock, "--root", g_base, "--container-id", "121", "--test-hooks", (char *)NULL);
    _exit(127);
  }
  ayana_keeper_conn_init(&g_kc);
  for (int w = 0; w < 150; w++) {
    if (ayana_keeper_conn_connect(&g_kc, g_sock, (uint32_t)strlen(g_sock), translated_gate, &g_knrs) == 0) return 1;
    usleep(20000);
  }
  return 0;
}

static int attach_state(struct client *c) {
  if (g_shfd >= 0) close(g_shfd);
  g_shfd = open(g_state, O_RDONLY | O_CLOEXEC);
  return (g_shfd >= 0 && ayana_min_attach_shstate(&c->t, g_shfd, 98304u) == 0) ? 1 : 0;
}

/* ---- file helpers through the engine -------------------------------------- */

static char g_rb[65536];

static long rd(const char *path) {
  g_rb[0] = '\0';
  long fd = E(56, AT_FDCWD, (long)path, O_RDONLY | O_CLOEXEC, 0, 0);
  if (fd < 0) return fd;
  long n = 0, got = 0;
  while ((n = E(63, fd, (long)(g_rb + got), (long)(sizeof(g_rb) - 1u) - got, 0, 0)) > 0) got += n;
  close((int)fd);
  g_rb[got] = '\0';
  return (n < 0) ? n : got;
}

static long wr(const char *path, const char *text) {
  long fd = E(56, AT_FDCWD, (long)path, O_WRONLY | O_CLOEXEC, 0, 0);
  if (fd < 0) return fd;
  long n = E(64, fd, (long)text, (long)strlen(text), 0, 0);
  close((int)fd);
  return (n == (long)strlen(text)) ? 0 : ((n < 0) ? n : -EIO);
}

static long mk(const char *path) { return E(34, AT_FDCWD, (long)path, 0755, 0, 0); }
static long rm(const char *path) { return E(35, AT_FDCWD, (long)path, AT_REMOVEDIR, 0, 0); }
static int  is(const char *path, const char *want) { return (rd(path) >= 0 && strcmp(g_rb, want) == 0) ? 1 : 0; }
static int  has(const char *path, const char *part) { return (rd(path) >= 0 && strstr(g_rb, part) != NULL) ? 1 : 0; }

static int wr_pid(const char *path, uint32_t vpid) {
  char b[16];
  snprintf(b, sizeof(b), "%u\n", vpid);
  return (int)wr(path, b);
}

static long num(const char *path, const char *key) {
  if (rd(path) < 0) return -1;
  char *p = key ? strstr(g_rb, key) : g_rb;
  return p ? atol(p + (key ? strlen(key) : 0u)) : -1;
}

static int has_within(const char *path, const char *part, int ms) {
  for (int i = 0; i <= ms / 5; i++) {
    if (has(path, part)) return 1;
    usleep(5000);
  }
  return 0;
}

static uint64_t ms_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* Virtual owner and mode as recorded in the real tree. */
static int shadow_meta(const char *rel, struct ayana_xattr_meta *m) {
  char p[512];
  snprintf(p, sizeof(p), "%s/.ayana/cgroup%s", g_base, rel);
  return (getxattr(p, AYANA_XATTR_META_NAME, m, sizeof(*m)) == (ssize_t)sizeof(*m)) ? 1 : 0;
}

/* ---- children -------------------------------------------------------------- */

struct shared { volatile uint64_t n[8]; volatile int go; volatile uint32_t pids[64];
                volatile uint64_t tok[2048]; volatile uint32_t real[2048]; };
static struct shared *g_sh;

static void *spin_thread(void *arg) {
  volatile uint64_t *c = (volatile uint64_t *)arg;
  for (;;) (*c)++;
  return NULL;
}

/* Yama does not pass this on to a child, so the runtime says it after every fork. */
static void allow_tracer(void) {
  (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
}

enum { K_SLEEP, K_SPIN, K_SPIN3, K_MEM, K_FORKER, K_HALF, K_VFORK };

/* A program that forks as fast as it can, each copy with its own connection to
 * the keeper and registered by itself, as the runtime does it. */
static void forker(long limit) {
  struct ayana_keeper_conn kc;
  uint32_t vpid = 0u, idx = 0u;
  int first = 1;
  for (;;) {
    ayana_keeper_conn_init(&kc);
    if (ayana_keeper_conn_connect(&kc, g_sock, (uint32_t)strlen(g_sock), translated_gate, &g_knrs) != 0) {
      __atomic_fetch_add(&g_sh->n[3], 1u, __ATOMIC_RELAXED);
      _exit(1);
    }
    struct ayana_keeper_req rq;
    struct ayana_keeper_rep rp;
    if (!first) {
      memset(&rq, 0, sizeof(rq));
      rq.op = AYANA_KOP_PROC_FORK; rq.pid_real = rq.tid_real = (uint32_t)getpid();
      rq.pid_virt = 20000u + idx; rq.arg0 = vpid; rq.arg1 = g_sh->tok[idx];
      if (ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &g_knrs) != 0) {
        __atomic_fetch_add(&g_sh->n[4], 1u, __ATOMIC_RELAXED);
        _exit(1);
      }
      vpid = 20000u + idx;
      __atomic_fetch_add(&g_sh->n[1], 1u, __ATOMIC_RELAXED);
    } else {
      while (!g_sh->go) usleep(1000);
      vpid = (uint32_t)g_sh->pids[0];
    }
    first = 0;
    int child = 0;
    while (!child) {
      uint32_t i = __atomic_fetch_add(&g_sh->n[0], 1u, __ATOMIC_RELAXED);
      if (i >= (uint32_t)limit) { for (;;) pause(); }
      memset(&rq, 0, sizeof(rq));
      rq.op = AYANA_KOP_PROC_RESERVE; rq.pid_real = rq.tid_real = (uint32_t)getpid(); rq.pid_virt = vpid;
      if (ayana_keeper_conn_rpc(&kc, &rq, &rp, translated_gate, &g_knrs) != 0) {
        __atomic_fetch_add(&g_sh->n[2], 1u, __ATOMIC_RELAXED);
        usleep(2000);
        continue;
      }
      g_sh->tok[i] = rp.val0;
      pid_t p = (pid_t)syscall(__NR_clone, SIGCHLD, 0L, 0L, 0L, 0L);
      if (p == 0) { allow_tracer(); child = 1; idx = i; close(kc.fd); }
      else if (p > 0) g_sh->real[i] = (uint32_t)p;
    }
  }
}

static void child_main(int kind, long arg) {
  allow_tracer();
  (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
  if (kind == K_SPIN) spin_thread((void *)&g_sh->n[arg]);
  if (kind == K_SPIN3) {
    pthread_t th;
    (void)pthread_create(&th, NULL, spin_thread, (void *)&g_sh->n[1]);
    (void)pthread_create(&th, NULL, spin_thread, (void *)&g_sh->n[2]);
    spin_thread((void *)&g_sh->n[0]);
  }
  if (kind == K_MEM) {
    while (!g_sh->go) usleep(1000);
    char *p = (char *)mmap(NULL, (size_t)arg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
      for (long o = 0; o < arg; o += 1 << 20) { memset(p + o, 1, 1 << 20); usleep(1000); }
    }
  }
  if (kind == K_FORKER) forker(arg);
  if (kind == K_HALF) {
    while (!g_sh->go) (*(volatile uint64_t *)&g_sh->n[0])++;
    pid_t p = fork();
    if (p == 0) { allow_tracer(); g_sh->pids[1] = (uint32_t)getpid(); spin_thread((void *)&g_sh->n[1]); }
    spin_thread((void *)&g_sh->n[0]);
  }
  if (kind == K_VFORK) {
    pid_t p = vfork();
    if (p == 0) { g_sh->pids[0] = (uint32_t)getpid(); for (;;) syscall(__NR_pause); }
  }
  for (;;) pause();
}

/* Forks a child and registers it like the runtime does: reserve, fork, FORK. */
static pid_t spawn(int kind, long arg, uint32_t vpid, uint32_t parent_vpid, uint32_t parent_rpid) {
  uint64_t tok = 0ULL;
  if (kop(AYANA_KOP_PROC_RESERVE, parent_rpid, parent_vpid, 0u, 0u, &tok) != 0) return -1;
  pid_t c = fork();
  if (c == 0) child_main(kind, arg);
  if (c > 0) (void)kop(AYANA_KOP_PROC_FORK, (uint32_t)c, vpid, parent_vpid, tok, NULL);
  return c;
}

static pid_t spawn_in(int kind, long arg, uint32_t vpid, const char *cg) {
  pid_t c = spawn(kind, arg, vpid, 100u, (uint32_t)getpid());
  char p[256];
  snprintf(p, sizeof(p), "%s/cgroup.procs", cg);
  if (c > 0 && wr_pid(p, vpid) != 0) fprintf(stderr, "    cannot move %u into %s\n", vpid, cg);
  return c;
}

static int died_by(pid_t c, int sig, int ms) {
  for (int i = 0; i <= ms / 5; i++) {
    int st = 0;
    pid_t w = waitpid(c, &st, WNOHANG);
    if (w == c) return (WIFSIGNALED(st) && WTERMSIG(st) == sig) ? 1 : 0;
    if (w < 0) return 0;
    usleep(5000);
  }
  return 0;
}

/* No longer running: reaped or a zombie of someone else. */
static int gone(uint32_t pid) {
  char p[64], b[512];
  snprintf(p, sizeof(p), "/proc/%u/stat", pid);
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 1;
  ssize_t n = read(fd, b, sizeof(b) - 1u);
  close(fd);
  b[n > 0 ? n : 0] = '\0';
  char *q = strrchr(b, ')');
  return (!q || q[2] == 'Z' || q[2] == 'X') ? 1 : 0;
}

static void finish(pid_t c) {
  if (c <= 0) return;
  kill(c, SIGKILL);
  (void)waitpid(c, NULL, __WALL);
}

static int counters_move(int n, int ms) {
  uint64_t a[8];
  for (int i = 0; i < n; i++) a[i] = g_sh->n[i];
  usleep((useconds_t)ms * 1000u);
  int moved = 0;
  for (int i = 0; i < n; i++) moved += (g_sh->n[i] != a[i]) ? 1 : 0;
  return moved;
}

static long tracer_of(pid_t pid) {
  char p[64], b[4096];
  snprintf(p, sizeof(p), "/proc/%d/status", (int)pid);
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t n = read(fd, b, sizeof(b) - 1u);
  close(fd);
  if (n <= 0) return -1;
  b[n] = '\0';
  char *s = strstr(b, "TracerPid:");
  return s ? atol(s + 10) : -1;
}

/* ---- suites --------------------------------------------------------------- */

static void suite_files(void) {
  struct stat st;
  struct statfs sf;
  char buf[4096];

  check("files: /sys/fs/cgroup is a directory", E(79, AT_FDCWD, (long)CG, (long)&st, 0, 0) == 0 && S_ISDIR(st.st_mode));
  check("files: root controllers", is(CG "/cgroup.controllers", "cpu memory pids\n"));
  check("files: root has no cgroup.freeze", rd(CG "/cgroup.freeze") == -ENOENT);
  check("files: mkdir", mk(CG "/a") == 0);
  check("files: mkdir twice is EEXIST", mk(CG "/a") == -EEXIST);
  check("files: mkdir below nothing is ENOENT", mk(CG "/none/x") == -ENOENT);
  check("files: mkdir with a newline is EINVAL", mk(CG "/a/x\ny") == -EINVAL);
  check("files: new cgroup is empty", is(CG "/a/cgroup.procs", "") && is(CG "/a/cgroup.events", "populated 0\nfrozen 0\n") &&
        is(CG "/a/cgroup.type", "domain\n"));
  check("files: controller files appear with subtree_control",
        rd(CG "/a/pids.max") == -ENOENT && wr(CG "/cgroup.subtree_control", "+pids +memory +cpu") == 0 &&
        is(CG "/a/pids.max", "max\n") && is(CG "/cgroup.subtree_control", "cpu memory pids\n"));
  check("files: unknown controller is EINVAL", wr(CG "/cgroup.subtree_control", "+io") == -EINVAL);

  int names = 0;
  long dfd = E(56, AT_FDCWD, (long)CG "/a", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0, 0);
  long n;
  while (dfd >= 0 && (n = E(61, dfd, (long)buf, sizeof(buf), 0, 0)) > 0) {
    for (long o = 0; o < n;) {
      struct dirent64 *de = (struct dirent64 *)(void *)(buf + o);
      if (strcmp(de->d_name, "cgroup.procs") == 0 || strcmp(de->d_name, "pids.max") == 0 ||
          strcmp(de->d_name, "memory.events") == 0) names++;
      o += de->d_reclen;
    }
  }
  check("files: readdir lists the control files", names == 3);

  long fd = E(56, dfd, (long)"cgroup.procs", O_RDWR, 0, 0);
  check("files: openat relative to a cgroup directory", fd >= 0);
  check("files: fstat of a control file", E(80, fd, (long)&st, 0, 0, 0) == 0 && (st.st_mode & 07777) == 0644 && st.st_size == 0);
  memset(&sf, 0, sizeof(sf));
  check("files: fstatfs of a control file", E(44, fd, (long)&sf, 0, 0, 0) == 0 && sf.f_type == 0x63677270);
  close((int)fd);
  memset(&sf, 0, sizeof(sf));
  check("files: fstatfs of a cgroup directory", E(44, dfd, (long)&sf, 0, 0, 0) == 0 && sf.f_type == 0x63677270);
  memset(&sf, 0, sizeof(sf));
  check("files: statfs", E(43, (long)CG, (long)&sf, 0, 0, 0) == 0 && sf.f_type == 0x63677270 && sf.f_namelen == 255);
  /* Shown by stat on the device; the stat patch of the engine is aarch64 only. */
  struct ayana_xattr_meta xm;
  check("files: a read-only file has the virtual mode 0444", shadow_meta("/a/cgroup.events", &xm) &&
        (xm.flags & AYANA_META_F_HAS_MODE) && xm.mode == 0444u);
  check("files: writing a read-only file is refused", E(56, AT_FDCWD, (long)CG "/a/cgroup.events", O_WRONLY, 0, 0) == -EACCES);

  int home = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  memset(buf, 0, sizeof(buf));
  check("files: fchdir, getcwd and relative paths",
        E(50, dfd, 0, 0, 0, 0) == 0 && E(17, (long)buf, sizeof(buf), 0, 0, 0) > 0 && strcmp(buf, CG "/a") == 0 &&
        mk("rel") == 0 && is("../cgroup.controllers", "cpu memory pids\n") && is("rel/cgroup.procs", "") && rm("rel") == 0);
  check("files: back to the start directory", fchdir(home) == 0);
  close(home);
  close((int)dfd);

  /* A link of the root file system into the hierarchy. */
  char p[256];
  snprintf(p, sizeof(p), "%s/etc", g_base);
  (void)mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/etc/cg", g_base);
  check("files: symlink into the hierarchy", symlink("/sys/fs/cgroup/a", p) == 0 && is("/etc/cg/pids.max", "max\n") && wr("/etc/cg/pids.max", "9") == 0 &&
        is(CG "/a/pids.max", "9\n") && wr(CG "/a/pids.max", "max") == 0);
  check("files: mkdir and rmdir through the symlink", mk("/etc/cg/sym") == 0 && is(CG "/a/sym/cgroup.procs", "") && rm("/etc/cg/sym") == 0 &&
        rd(CG "/a/sym/cgroup.procs") == -ENOENT);
  check("files: a slash at the end asks for a directory", mk(CG "/a/s/") == 0 && mk("/etc/cg/s/t/") == 0 &&
        is(CG "/a/s/t/cgroup.procs", "") && rd(CG "/a/pids.max/") == -ENOTDIR &&
        E(56, AT_FDCWD, (long)CG "/a/s/x/", O_WRONLY | O_CREAT, 0644, 0) == -EISDIR &&
        rm("/etc/cg/s/t/") == 0 && rm(CG "/a/s/") == 0 && rd(CG "/a/s/cgroup.procs") == -ENOENT);
  check("files: /.ayana stays hidden", rd("/.ayana/cgroup/cgroup.procs") == -ENOENT &&
        E(56, AT_FDCWD, (long)"/.ayana", O_RDONLY | O_DIRECTORY, 0, 0) == -ENOENT &&
        E(56, AT_FDCWD, (long)CG "/../../../.ayana", O_RDONLY | O_DIRECTORY, 0, 0) == -ENOENT);

  snprintf(p, sizeof(p), "%s/etc/h", g_base);
  check("files: also through a symlink to the root", symlink("/", p) == 0 &&
        E(56, AT_FDCWD, (long)"/etc/h/.ayana", O_RDONLY | O_DIRECTORY, 0, 0) == -ENOENT && mk("/etc/h/.ayana/cgroup2") == -ENOENT);

  check("files: creating a file is EACCES", E(56, AT_FDCWD, (long)CG "/a/new", O_RDWR | O_CREAT, 0644, 0) == -EACCES);
  check("files: O_TMPFILE is refused", E(56, AT_FDCWD, (long)CG "/a", O_RDWR | O_TMPFILE, 0600, 0) == -EOPNOTSUPP);
  check("files: O_CREAT with O_DIRECTORY is refused", E(56, AT_FDCWD, (long)CG "/a/new", O_CREAT | O_DIRECTORY, 0600, 0) == -EINVAL);
  check("files: unlink of a control file is EPERM", E(35, AT_FDCWD, (long)CG "/a/cgroup.procs", 0, 0, 0) == -EPERM);
  check("files: unlink of a cgroup is EISDIR", E(35, AT_FDCWD, (long)CG "/a", 0, 0, 0) == -EISDIR);
  check("files: rename is refused", E(38, AT_FDCWD, (long)CG "/a", AT_FDCWD, (long)CG "/b", 0) == -EPERM &&
        E(276, AT_FDCWD, (long)CG "/a", AT_FDCWD, (long)CG "/b", 0) == -EPERM);
  check("files: rename across the mount is EXDEV", E(38, AT_FDCWD, (long)CG "/a", AT_FDCWD, (long)"/etc/b", 0) == -EXDEV &&
        E(38, AT_FDCWD, (long)"/etc/cg", AT_FDCWD, (long)CG "/b", 0) == -EXDEV);
  check("files: symlink, link and mknod are refused", E(36, (long)"x", AT_FDCWD, (long)CG "/a/l", 0, 0) == -EPERM &&
        E(37, AT_FDCWD, (long)CG "/a/cgroup.procs", AT_FDCWD, (long)CG "/a/l", 0) == -EPERM &&
        E(33, AT_FDCWD, (long)CG "/a/l", S_IFIFO | 0600, 0, 0) == -EPERM);
  check("files: a directory opened for writing is EISDIR", E(56, AT_FDCWD, (long)CG "/a", O_RDWR, 0, 0) == -EISDIR);

  /* Reads, offsets and vectors. */
  fd = E(56, AT_FDCWD, (long)CG "/cgroup.controllers", O_RDONLY, 0, 0);
  char x[4] = { 0 }, y[32] = { 0 };
  struct iovec iv[2] = { { x, 3u }, { y, sizeof(y) } };
  check("files: readv", E(65, fd, (long)iv, 2, 0, 0) == 16 && strcmp(x, "cpu") == 0 && strcmp(y, " memory pids\n") == 0);
  memset(y, 0, sizeof(y));
  check("files: lseek and pread", E(62, fd, 4, SEEK_SET, 0, 0) == 4 && E(63, fd, (long)y, 6, 0, 0) == 6 && strcmp(y, "memory") == 0 &&
        E(67, fd, (long)y, 3, 0, 0) == 3 && strncmp(y, "cpu", 3) == 0);
  close((int)fd);
  fd = E(56, AT_FDCWD, (long)CG "/a/pids.max", O_RDWR | O_TRUNC, 0, 0);
  struct iovec wv[2] = { { (void *)"4", 1u }, { (void *)"2\n", 2u } };
  check("files: writev is one value", E(66, fd, (long)wv, 2, 0, 0) == 3 && is(CG "/a/pids.max", "42\n"));
  check("files: ftruncate has no effect", E(46, fd, 0, 0, 0, 0) == 0 && is(CG "/a/pids.max", "42\n"));
  close((int)fd);
  check("files: bad value is EINVAL and changes nothing", wr(CG "/a/pids.max", "abc") == -EINVAL && is(CG "/a/pids.max", "42\n"));
  (void)wr(CG "/a/pids.max", "max");

  fd = E(56, AT_FDCWD, (long)CG "/a/pids.max", O_PATH | O_CLOEXEC, 0, 0);
  snprintf(p, sizeof(p), "/proc/self/fd/%ld", fd);
  check("files: an O_PATH descriptor can be opened again", fd >= 0 && is(p, "max\n"));
  close((int)fd);

  /* A file whose cgroup is gone. */
  (void)mk(CG "/gone");
  fd = E(56, AT_FDCWD, (long)CG "/gone/cgroup.procs", O_RDWR, 0, 0);
  check("files: rmdir", rm(CG "/gone") == 0 && rm(CG "/gone") == -ENOENT);
  check("files: descriptors of a removed cgroup give ENODEV",
        E(63, fd, (long)x, 1, 0, 0) == -ENODEV && E(64, fd, (long)"0", 1, 0, 0) == -ENODEV);
  (void)mk(CG "/gone");
  check("files: also after the name was used again", E(63, fd, (long)x, 1, 0, 0) == -ENODEV);
  close((int)fd);
  (void)rm(CG "/gone");
  check("files: rmdir of the root is EBUSY", rm(CG) == -EBUSY);

  check("proc: /proc/filesystems", has("/proc/filesystems", "nodev\tcgroup2\n"));
  check("proc: /proc/mounts", has("/proc/mounts", "cgroup2 /sys/fs/cgroup cgroup2 rw"));
  check("proc: /proc/self/mountinfo", has("/proc/self/mountinfo", " / /sys/fs/cgroup rw") && has("/proc/self/mountinfo", " - cgroup2 cgroup2 rw"));
  check("proc: /proc/cgroups", has("/proc/cgroups", "pids\t0\t2\t1\n") && !has("/proc/cgroups", "cpuset"));
  check("proc: /proc/self/cgroup in the root", is("/proc/self/cgroup", "0::/\n"));

  char mp[256];
  snprintf(mp, sizeof(mp), "%s/mnt", g_base);
  (void)mkdir(mp, 0755);
  check("mount: cgroup2", E(40, (long)"cgroup2", (long)"/mnt", (long)"cgroup2", 0, 0) == 0 && is("/mnt/a/pids.max", "max\n"));
  check("mount: umount", E(39, (long)"/mnt", 0, 0, 0, 0) == 0 && rd("/mnt/a/pids.max") == -ENOENT);
  check("mount: version 1 is refused", E(40, (long)"cgroup", (long)"/mnt", (long)"cgroup", 0, (long)"pids") == -ENODEV);

  /* Growth beyond every initial table size. */
  int ok = 1;
  for (int i = 0; i < 100; i++) {
    snprintf(p, sizeof(p), CG "/a/n%d", i);
    ok &= mk(p) == 0;
  }
  check("files: 100 cgroups", ok && has(CG "/a/cgroup.stat", "nr_descendants 100\n") && is(CG "/a/n99/cgroup.procs", ""));
  for (int i = 0; i < 100; i++) {
    snprintf(p, sizeof(p), CG "/a/n%d", i);
    ok &= rm(p) == 0;
  }
  check("files: and gone again", ok && has(CG "/a/cgroup.stat", "nr_descendants 0\n") && rm(CG "/a") == 0);
}

static void suite_members(void) {
  (void)mk(CG "/m");
  (void)mk(CG "/m/x");
  pid_t c = spawn(K_SLEEP, 0, 201u, 100u, (uint32_t)getpid());
  check("member: a child starts in the cgroup of its parent", is("/proc/201/cgroup", "0::/\n"));
  check("member: move by virtual pid", wr(CG "/m/x/cgroup.procs", "201\n") == 0 && is(CG "/m/x/cgroup.procs", "201\n") &&
        is("/proc/201/cgroup", "0::/m/x\n"));
  check("member: populated in all ancestors", has(CG "/m/cgroup.events", "populated 1\n") && is(CG "/m/cgroup.procs", ""));
  check("member: unknown pid is ESRCH", wr(CG "/m/x/cgroup.procs", "9999") == -ESRCH);
  check("member: a real pid of the host is ESRCH", wr_pid(CG "/m/x/cgroup.procs", (uint32_t)c) == -ESRCH);
  check("member: rmdir of a populated cgroup is EBUSY", rm(CG "/m/x") == -EBUSY && rm(CG "/m") == -EBUSY);
  check("member: exec keeps the cgroup", kop(AYANA_KOP_PROC_EXEC, (uint32_t)c, 201u, 100u, 0u, NULL) == 0 && is("/proc/201/cgroup", "0::/m/x\n"));
  check("member: a cgroup cannot pass on what it does not have", wr(CG "/m/x/cgroup.subtree_control", "+pids") == -ENOENT);
  check("member: enabling controllers in a populated cgroup is EBUSY", wr(CG "/m/cgroup.subtree_control", "+pids") == 0 &&
        wr(CG "/m/x/cgroup.subtree_control", "+pids") == -EBUSY);
  check("member: a cgroup with enabled controllers takes no process", wr(CG "/m/cgroup.procs", "201") == -EBUSY &&
        wr(CG "/m/cgroup.subtree_control", "-pids") == 0);

  /* Fork: the reservation already belongs to the cgroup of the parent. */
  uint64_t tok = 0ULL;
  check("member: reserve", kop(AYANA_KOP_PROC_RESERVE, (uint32_t)c, 201u, 0u, 0u, &tok) == 0 && tok != 0ULL);
  check("member: parent dies between fork and registration, cgroup stays populated",
        (finish(c), usleep(50000), 1) && has(CG "/m/x/cgroup.events", "populated 1\n") && is(CG "/m/x/cgroup.procs", ""));
  pid_t g = fork();
  if (g == 0) child_main(K_SLEEP, 0);
  check("member: the child still lands in the cgroup", kop(AYANA_KOP_PROC_FORK, (uint32_t)g, 202u, 201u, tok, NULL) == 0 &&
        is(CG "/m/x/cgroup.procs", "202\n"));
  finish(g);
  check("member: death empties the cgroup", has_within(CG "/m/x/cgroup.events", "populated 0\n", 1000));
  check("member: an unused reservation is returned",
        (kop(AYANA_KOP_PROC_RESERVE, (uint32_t)getpid(), 100u, 0u, 0u, &tok) == 0) && kop(AYANA_KOP_PROC_RELEASE, (uint32_t)getpid(), 100u, tok, 0u, NULL) == 0);

  /* (deleted) for a zombie. */
  c = spawn_in(K_SLEEP, 0, 203u, CG "/m/x");
  kill(c, SIGKILL);
  check("member: rmdir while a zombie remains", has_within(CG "/m/x/cgroup.events", "populated 0\n", 1000) && rm(CG "/m/x") == 0);
  check("member: zombie shows (deleted)", is("/proc/203/cgroup", "0::/m/x (deleted)\n"));
  finish(c);

  /* The test process itself, with 0 as pid. */
  check("member: 0 moves the writer", wr(CG "/m/cgroup.procs", "0") == 0 && is("/proc/self/cgroup", "0::/m\n") &&
        wr(CG "/cgroup.procs", "0\n") == 0 && is("/proc/self/cgroup", "0::/\n"));
  check("member: cleanup", rm(CG "/m") == 0);
}

static void suite_pids(void) {
  (void)mk(CG "/p");
  pid_t c = spawn_in(K_SPIN3, 0, 210u, CG "/p");
  usleep(50000);
  check("pids: threads are counted", num(CG "/p/pids.current", NULL) == 3);
  check("pids: clients see no limit yet", ayana_min_cgroup_flags(&g_root_cl.t) == 0u);
  check("pids: set a limit", wr(CG "/p/pids.max", "4") == 0 && ayana_min_cgroup_flags(&g_root_cl.t) == AYANA_SHCG_F_PIDS_LIMIT);
  uint64_t t1 = 0ULL, t2 = 0ULL;
  check("pids: fork up to the limit, then EAGAIN",
        kop(AYANA_KOP_PROC_RESERVE, (uint32_t)c, 210u, 0u, 0u, &t1) == 0 &&
        kop(AYANA_KOP_PROC_RESERVE, (uint32_t)c, 210u, 0u, 0u, &t2) == -EAGAIN);
  check("pids: threads and vfork are refused as well",
        kop(AYANA_KOP_CG_CLONE, (uint32_t)c, 210u, 1u, 0u, NULL) == -EAGAIN &&
        kop(AYANA_KOP_CG_CLONE, (uint32_t)c, 210u, 0u, 0u, NULL) == -EAGAIN);
  check("pids: events count refusals", is(CG "/p/pids.events", "max 3\n"));
  check("pids: a released slot can be used", kop(AYANA_KOP_PROC_RELEASE, (uint32_t)c, 210u, t1, 0u, NULL) == 0 &&
        kop(AYANA_KOP_CG_CLONE, (uint32_t)c, 210u, 1u, 0u, NULL) == 0);
  check("pids: a process outside is not limited", kop(AYANA_KOP_PROC_RESERVE, (uint32_t)getpid(), 100u, 0u, 0u, &t1) == 0 &&
        kop(AYANA_KOP_PROC_RELEASE, (uint32_t)getpid(), 100u, t1, 0u, NULL) == 0);
  check("pids: peak", num(CG "/p/pids.peak", NULL) == 4);
  check("pids: a limit below the count refuses only new tasks", wr(CG "/p/pids.max", "0") == 0 && num(CG "/p/pids.current", NULL) == 3);
  finish(c);
  check("pids: cleanup", has_within(CG "/p/cgroup.events", "populated 0\n", 1000) && rm(CG "/p") == 0 &&
        ayana_min_cgroup_flags(&g_root_cl.t) == 0u);
}

static void suite_freeze(void) {
  (void)mk(CG "/f");
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t c = spawn_in(K_SPIN3, 0, 220u, CG "/f");
  usleep(50000);
  check("freeze: unlimited process is not traced", tracer_of(c) == 0 && counters_move(3, 30) == 3);
  check("freeze: write 1", wr(CG "/f/cgroup.freeze", "1") == 0 && has_within(CG "/f/cgroup.events", "frozen 1\n", 1000));
  check("freeze: all three threads stand still", counters_move(3, 60) == 0);
  int st = 0;
  check("freeze: the parent sees nothing", waitpid(c, &st, WNOHANG | WUNTRACED | WCONTINUED) == 0);
  check("freeze: state is shown as on Linux", has("/proc/220/status", "State:\tS") && has("/proc/220/stat", ") S "));

  /* A fork that was on its way when the freeze came. */
  uint64_t tok = 0ULL;
  (void)kop(AYANA_KOP_PROC_RESERVE, (uint32_t)c, 220u, 0u, 0u, &tok);
  pid_t g = fork();
  if (g == 0) child_main(K_SPIN, 3);
  usleep(20000);
  (void)kop(AYANA_KOP_PROC_FORK, (uint32_t)g, 221u, 220u, tok, NULL);
  check("freeze: the new child is frozen when its registration returns",
        g_sh->n[3] != 0u && (g_sh->n[4] = g_sh->n[3], usleep(30000), g_sh->n[4] == g_sh->n[3]) &&
        has_within(CG "/f/cgroup.events", "frozen 1\n", 1000));

  /* Signals wait, SIGKILL does not. */
  kill(g, SIGKILL);
  check("freeze: SIGKILL ends a frozen process", died_by(g, SIGKILL, 1000));

  check("freeze: moving out thaws", wr(CG "/cgroup.procs", "220") == 0 && (usleep(50000), counters_move(3, 50) == 3) && tracer_of(c) == 0);
  check("freeze: moving in freezes", wr(CG "/f/cgroup.procs", "220") == 0 && has_within(CG "/f/cgroup.events", "frozen 1\n", 1000) &&
        counters_move(3, 50) == 0);
  check("freeze: write 0", wr(CG "/f/cgroup.freeze", "0") == 0 && (usleep(50000), counters_move(3, 50) == 3) &&
        has(CG "/f/cgroup.events", "frozen 0\n") && tracer_of(c) == 0);

  /* Fast toggling must end in the last state. */
  int ok = 1;
  for (int i = 0; i < 200; i++) ok &= wr(CG "/f/cgroup.freeze", (i & 1) ? "0" : "1") == 0;
  check("freeze: 200 changes, then running", ok && has_within(CG "/f/cgroup.events", "frozen 0\n", 1000) &&
        (usleep(100000), counters_move(3, 50) == 3) && tracer_of(c) == 0);
  (void)wr(CG "/f/cgroup.freeze", "1");
  check("freeze: and frozen again", has_within(CG "/f/cgroup.events", "frozen 1\n", 1000) && counters_move(3, 50) == 0);
  check("freeze: a snapshot does not thaw", wr("/proc/ayana/ctl", "snapshot save") == 0 && (usleep(30000), counters_move(3, 50) == 0) &&
        has("/proc/220/status", "State:\tS") && has(CG "/f/cgroup.events", "frozen 1\n"));

  /* Job control: Ctrl-Z before, during and after a freeze. */
  (void)wr(CG "/f/cgroup.freeze", "0");
  usleep(30000);
  kill(c, SIGSTOP);
  check("jobctl: stop is reported to the parent", waitpid(c, &st, WUNTRACED) == c && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
  (void)wr(CG "/f/cgroup.freeze", "1");
  check("jobctl: a stopped process counts as frozen", has_within(CG "/f/cgroup.events", "frozen 1\n", 1000) && has("/proc/220/status", "State:\tT"));
  (void)wr(CG "/f/cgroup.freeze", "0");
  usleep(50000);
  check("jobctl: still stopped after the thaw", counters_move(3, 50) == 0 && has("/proc/220/status", "State:\tT") && tracer_of(c) == 0);
  check("jobctl: no second report to the parent", waitpid(c, &st, WNOHANG | WUNTRACED) == 0);
  kill(c, SIGCONT);
  usleep(30000);
  check("jobctl: SIGCONT works", counters_move(3, 50) == 3);
  (void)waitpid(c, &st, WNOHANG | WCONTINUED);
  (void)wr(CG "/f/cgroup.freeze", "1");
  (void)has_within(CG "/f/cgroup.events", "frozen 1\n", 1000);
  kill(c, SIGSTOP);
  usleep(30000);
  (void)wr(CG "/f/cgroup.freeze", "0");
  usleep(50000);
  check("jobctl: a stop signal sent during the freeze acts after it",
        waitpid(c, &st, WNOHANG | WUNTRACED) == c && WIFSTOPPED(st) && counters_move(3, 50) == 0);
  kill(c, SIGCONT);
  usleep(30000);
  check("jobctl: running at the end", counters_move(3, 50) == 3);
  finish(c);
  check("freeze: cleanup", has_within(CG "/f/cgroup.events", "populated 0\n", 1000) && rm(CG "/f") == 0);
}

static void suite_debugger(void) {
  (void)mk(CG "/d");
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t c = spawn_in(K_SPIN, 0, 230u, CG "/d");
  int st = 0;
  check("debug: attach and stop", E(117, 16, 230, 0, 0, 0) == 0 && E(260, 230, (long)&st, 0, 0, 0) == 230 && WIFSTOPPED(st));
  (void)wr(CG "/d/cgroup.freeze", "1");
  check("debug: a process stopped by a debugger can be frozen", has_within(CG "/d/cgroup.events", "frozen 1\n", 1000));
  check("debug: PTRACE_CONT during the freeze does not run it", E(117, 7, 230, 0, 0, 0) == 0 && (usleep(30000), counters_move(1, 50) == 0));
  (void)wr(CG "/d/cgroup.freeze", "0");
  usleep(50000);
  check("debug: it runs after the thaw", counters_move(1, 50) == 1);
  check("debug: the debugger is still attached", kill(c, SIGUSR1) == 0 &&
        E(260, 230, (long)&st, 0, 0, 0) == 230 && WIFSTOPPED(st) && WSTOPSIG(st) == SIGUSR1 && counters_move(1, 30) == 0);
  (void)wr(CG "/d/cgroup.freeze", "1");
  usleep(30000);
  (void)wr(CG "/d/cgroup.freeze", "0");
  usleep(50000);
  check("debug: a thaw does not undo the stop of the debugger", counters_move(1, 50) == 0);
  check("debug: detach runs it", E(117, 17, 230, 0, 0, 0) == 0 && (usleep(30000), counters_move(1, 50) == 1));
  (void)wr(CG "/d/cgroup.freeze", "1");
  (void)has_within(CG "/d/cgroup.events", "frozen 1\n", 1000);
  long ra = E(117, 0x4206, 230, 0, 0, 0);
  check("debug: attach to a frozen process", ra == 0 && counters_move(1, 50) == 0);
  (void)wr(CG "/d/cgroup.freeze", "0");
  usleep(50000);
  check("debug: thaw with the new debugger", counters_move(1, 50) == 1);

  /* The seizing debugger sees stops of its own only. */
  for (int i = 0; i < 40; i++) {
    (void)wr(CG "/d/cgroup.freeze", "1");
    if (i % 2) (void)has_within(CG "/d/cgroup.events", "frozen 1\n", 1000);
    (void)wr(CG "/d/cgroup.freeze", "0");
  }
  usleep(50000);
  check("debug: 40 freezes show no stop to the debugger",
        E(260, 230, (long)&st, 1 /* WNOHANG */, 0, 0) == 0 && counters_move(1, 50) == 1);
  check("debug: nor does a snapshot", wr("/proc/ayana/ctl", "snapshot save") == 0 && (usleep(30000),
        E(260, 230, (long)&st, 1 /* WNOHANG */, 0, 0) == 0) && counters_move(1, 50) == 1);
  (void)wr(CG "/d/cgroup.freeze", "1");
  (void)has_within(CG "/d/cgroup.events", "frozen 1\n", 1000);
  st = 0;
  check("debug: PTRACE_INTERRUPT works on a frozen process", E(117, 0x4207, 230, 0, 0, 0) == 0 &&
        E(260, 230, (long)&st, 0, 0, 0) == 230 && WIFSTOPPED(st) && has(CG "/d/cgroup.events", "frozen 1\n"));
  check("debug: and PTRACE_CONT leaves it frozen", E(117, 7, 230, 0, 0, 0) == 0 && counters_move(1, 50) == 0);
  (void)wr(CG "/d/cgroup.freeze", "0");
  usleep(50000);
  check("debug: until the thaw, without another stop", counters_move(1, 50) == 1 &&
        E(260, 230, (long)&st, 1, 0, 0) == 0);
  finish(c);
  (void)has_within(CG "/d/cgroup.events", "populated 0\n", 1000);
  check("debug: cleanup", rm(CG "/d") == 0);
}

/* Milliseconds the threads of a process stood ready with no CPU to run on. */
static long ready_ms(pid_t pid) {
  char dir[64], path[384];
  unsigned long long sum = 0ULL;
  snprintf(dir, sizeof(dir), "/proc/%d/task", (int)pid);
  DIR *d = opendir(dir);
  struct dirent *e;
  while (d && (e = readdir(d)) != NULL) {
    unsigned long long ran = 0ULL, waited = 0ULL;
    snprintf(path, sizeof(path), "%s/%s/schedstat", dir, e->d_name);
    FILE *f = (e->d_name[0] != '.') ? fopen(path, "r") : NULL;
    if (!f) continue;
    if (fscanf(f, "%llu %llu", &ran, &waited) == 2) sum += waited;
    fclose(f);
  }
  if (d) closedir(d);
  return (long)(sum / 1000000ULL);
}

static void suite_cpu(void) {
  (void)mk(CG "/c");
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t c = spawn_in(K_SPIN3, 0, 240u, CG "/c");
  check("cpu: 30 % for three threads", wr(CG "/c/cpu.max", "30000 100000") == 0);
  usleep(200000);
  long u0 = num(CG "/c/cpu.stat", "usage_usec ");
  long p0 = num(CG "/c/cpu.stat", "nr_periods "), h0 = num(CG "/c/cpu.stat", "nr_throttled ");
  long q0 = num(CG "/c/cpu.stat", "throttled_usec ");
  long w0 = ready_ms(c), ms = 0, used = 0, wait = 0;
  uint64_t t0 = ms_now();
  int saw_run = 1, sig = 0, most = 0, least = 0;
  /* What a late keeper lets the group use too much it gets back later, so a
   * longer look must come closer; a wrong average stays wrong. */
  for (int part = 1; part <= 4 && !(most && least); part++) {
    while (ms_now() - t0 < 3000u * (unsigned)part) {
      int st = 0;
      if (waitpid(c, &st, WNOHANG | WUNTRACED | WCONTINUED) != 0) sig = 1;
      if (!has("/proc/240/status", "State:\tR")) saw_run = 0;
      usleep(20000);
    }
    used = (num(CG "/c/cpu.stat", "usage_usec ") - u0) / 1000;
    ms = (long)(ms_now() - t0);
    /* With one of the three always in want of a CPU the group may be starved,
     * which is not the keeper's doing. */
    wait = ready_ms(c) - w0;
    most = used <= ms * 35 / 100;
    least = used >= ms * 25 / 100 || wait >= ms;
  }
  long np = num(CG "/c/cpu.stat", "nr_periods ") - p0, nt = num(CG "/c/cpu.stat", "nr_throttled ") - h0;
  long tu = (num(CG "/c/cpu.stat", "throttled_usec ") - q0) / 1000;
  check("cpu: average is 30 %, not more (+5)", most);
  check("cpu: and not less (-5)", least);
  check("cpu: throttling is invisible", saw_run && !sig);
  int st_ok = np >= ms / 100 - 3 && np <= ms / 100 + 1 && nt <= np + 1 && nt + wait / 100 >= np / 2 &&
              tu <= ms && tu + wait >= ms / 3;
  check("cpu: statistics", st_ok);
  if (!most || !least || !st_ok) {
    fprintf(stderr, "    %ld ms: used %ld waited %ld, periods %ld throttled %ld for %ld ms\n", ms, used, wait, np, nt, tu);
  }

  /* Freeze and quota at once. */
  (void)wr(CG "/c/cgroup.freeze", "1");
  (void)has_within(CG "/c/cgroup.events", "frozen 1\n", 1000);
  check("cpu: the end of a throttled period does not thaw", counters_move(3, 400) == 0);
  (void)wr(CG "/c/cgroup.freeze", "0");
  check("cpu: max ends the throttling at once", wr(CG "/c/cpu.max", "max") == 0 && (usleep(30000), counters_move(3, 50) == 3) && tracer_of(c) == 0);

  check("weight: nice of every thread", wr(CG "/c/cpu.weight", "33") == 0 && getpriority(PRIO_PROCESS, (id_t)c) == 5);
  check("weight: a program keeps its own nice value on top", setpriority(PRIO_PROCESS, (id_t)c, 7) == 0 &&
        wr(CG "/c/cpu.weight", "10") == 0 && getpriority(PRIO_PROCESS, (id_t)c) == 12);
  check("weight: raising above 100 is EOPNOTSUPP", wr(CG "/c/cpu.weight", "200") == -EOPNOTSUPP && is(CG "/c/cpu.weight", "10\n"));
  /* Raising a priority again needs the right to do so; an Android app has it. */
  struct rlimit rl = { 0, 0 };
  (void)getrlimit(RLIMIT_NICE, &rl);
  int may_raise = geteuid() == 0 || rl.rlim_cur >= 18u;
  check("weight: leaving the cgroup removes the effect", wr(CG "/cgroup.procs", "240") == 0 &&
        getpriority(PRIO_PROCESS, (id_t)c) == (may_raise ? 2 : 12));
  finish(c);
  check("cpu: cleanup", has_within(CG "/c/cgroup.events", "populated 0\n", 1000) && rm(CG "/c") == 0);
}

static void suite_memory(void) {
  (void)mk(CG "/mem");
  g_sh->go = 0;
  pid_t small = spawn_in(K_SLEEP, 0, 250u, CG "/mem");
  pid_t hog = spawn_in(K_MEM, 200L << 20, 251u, CG "/mem");
  check("mem: limit", wr(CG "/mem/memory.max", "64M") == 0 && wr(CG "/mem/memory.swap.max", "0") == 0);
  g_sh->go = 1;
  check("mem: the largest process is killed", died_by(hog, SIGKILL, 5000));
  check("mem: events", has_within(CG "/mem/memory.events", "oom_kill 1\n", 1000) && has(CG "/mem/memory.events", "oom 1\n"));
  usleep(300000);
  check("mem: the other process lives", waitpid(small, NULL, WNOHANG) == 0 && has(CG "/mem/memory.events", "oom_kill 1\n"));
  check("mem: peak saw the limit", num(CG "/mem/memory.peak", NULL) >= (60L << 20) && num(CG "/mem/memory.current", NULL) < (60L << 20));

  g_sh->go = 0;
  hog = spawn_in(K_MEM, 200L << 20, 252u, CG "/mem");
  check("mem: oom.group", wr(CG "/mem/memory.oom.group", "1") == 0);
  g_sh->go = 1;
  check("mem: the whole group is killed", died_by(hog, SIGKILL, 5000) && died_by(small, SIGKILL, 1000));
  check("mem: group event", has_within(CG "/mem/memory.events", "oom_group_kill 1\n", 1000) && has(CG "/mem/memory.events", "oom_kill 3\n"));
  finish(hog);
  finish(small);
  check("mem: cleanup", has_within(CG "/mem/cgroup.events", "populated 0\n", 1000) && rm(CG "/mem") == 0);
}

static void suite_kill(void) {
  (void)mk(CG "/k");
  (void)mk(CG "/k/sub");
  pid_t a = spawn_in(K_SLEEP, 0, 260u, CG "/k");
  pid_t b = spawn_in(K_SLEEP, 0, 261u, CG "/k/sub");
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t v = spawn_in(K_VFORK, 0, 262u, CG "/k/sub");
  for (int i = 0; i < 200 && g_sh->pids[0] == 0u; i++) usleep(5000);
  uint32_t vchild = g_sh->pids[0];
  uint64_t tok = 0ULL;
  (void)kop(AYANA_KOP_PROC_RESERVE, (uint32_t)a, 260u, 0u, 0u, &tok);
  (void)wr(CG "/k/sub/cgroup.freeze", "1");
  check("kill: write 1", wr(CG "/k/cgroup.kill", "1") == 0);
  check("kill: every process of the subtree, frozen ones too", died_by(a, SIGKILL, 1000) && died_by(b, SIGKILL, 1000) && died_by(v, SIGKILL, 1000));
  usleep(50000);
  check("kill: a vfork child without a row dies too", vchild != 0u && gone(vchild));
  pid_t g = fork();
  if (g == 0) child_main(K_SLEEP, 0);
  (void)kop(AYANA_KOP_PROC_FORK, (uint32_t)g, 263u, 260u, tok, NULL);
  check("kill: a child whose fork was under way dies too", died_by(g, SIGKILL, 1000));
  finish(g);

  /* The same when the parent, and with it its connection, is gone before the
   * child has registered. */
  a = spawn_in(K_SLEEP, 0, 264u, CG "/k");
  struct ayana_keeper_conn own;
  struct ayana_keeper_req rq;
  struct ayana_keeper_rep rp;
  memset(&rq, 0, sizeof(rq));
  memset(&rp, 0, sizeof(rp));
  ayana_keeper_conn_init(&own);
  (void)ayana_keeper_conn_connect(&own, g_sock, (uint32_t)strlen(g_sock), translated_gate, &g_knrs);
  rq.op = AYANA_KOP_PROC_RESERVE; rq.pid_real = rq.tid_real = (uint32_t)a; rq.pid_virt = 264u;
  long rr = ayana_keeper_conn_rpc(&own, &rq, &rp, translated_gate, &g_knrs);
  close(own.fd);
  finish(a);
  usleep(50000);
  check("kill: an orphan that is not registered yet keeps its cgroup populated", rr == 0 && is(CG "/k/cgroup.procs", "") &&
        has(CG "/k/cgroup.events", "populated 1\n"));
  (void)wr(CG "/k/cgroup.kill", "1");
  g = fork();
  if (g == 0) child_main(K_SLEEP, 0);
  (void)kop(AYANA_KOP_PROC_FORK, (uint32_t)g, 265u, 264u, rp.val0, NULL);
  check("kill: and it dies when it registers", died_by(g, SIGKILL, 1000));
  finish(g);
  check("kill: cleanup", has_within(CG "/k/cgroup.events", "populated 0\n", 1000) && rm(CG "/k/sub") == 0 && rm(CG "/k") == 0);
}

/* Number of processes made by forker() that still run. */
static int forkers_left(void) {
  int n = 0;
  for (uint32_t i = 0u; i < 2048u; i++) {
    uint32_t r = g_sh->real[i];
    if (r != 0u && !gone(r)) n++;
  }
  return n;
}

/* Nothing may outlive a failed check. */
static void end_forkers(void) {
  for (uint32_t i = 0u; i < 2048u; i++) {
    if (g_sh->real[i] != 0u && !gone(g_sh->real[i])) kill((pid_t)g_sh->real[i], SIGKILL);
  }
}

/* The numbers behind a failed check. */
static void storm_detail(const char *when) {
  char ev[128] = "", *nl;
  int fd = open(CG "/r/cgroup.events", O_RDONLY | O_CLOEXEC);
  ssize_t n = (fd >= 0) ? read(fd, ev, sizeof(ev) - 1u) : 0;
  if (fd >= 0) close(fd);
  ev[n > 0 ? n : 0] = '\0';
  while ((nl = strchr(ev, '\n')) != NULL) *nl = ' ';
  fprintf(stderr, "    %s: forks %llu registered %llu refused %llu no-connection %llu no-row %llu left %d current %ld %s\n",
          when, (unsigned long long)g_sh->n[0], (unsigned long long)g_sh->n[1], (unsigned long long)g_sh->n[2],
          (unsigned long long)g_sh->n[3], (unsigned long long)g_sh->n[4], forkers_left(),
          num(CG "/r/pids.current", NULL), ev);
}

static pid_t start_forker(const char *cg, long limit, uint32_t vpid) {
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t c = spawn_in(K_FORKER, limit, vpid, cg);
  g_sh->pids[0] = vpid;
  g_sh->go = 1;
  return c;
}

static void suite_races(void) {
  (void)mk(CG "/r");
  int ok = 1, made = 0;
  for (int round = 0; round < 6; round++) {
    pid_t c = start_forker(CG "/r", 500, 310u + (uint32_t)round);
    usleep(20000u + (useconds_t)round * 15000u);
    ok &= wr(CG "/r/cgroup.kill", "1") == 0;
    ok &= died_by(c, SIGKILL, 2000);
    ok &= has_within(CG "/r/cgroup.events", "populated 0\n", 3000);
    for (int i = 0; i < 100 && forkers_left() != 0; i++) usleep(5000);
    made += (int)g_sh->n[1];
    if (forkers_left() != 0) ok = 0;
    if (!ok || made < 10 * (round + 1)) storm_detail("round");
    end_forkers();
  }
  check("race: one cgroup.kill ends a fork storm, 6 rounds", ok && made > 60);

  pid_t c = start_forker(CG "/r", 500, 330u);
  usleep(50000);
  (void)wr(CG "/r/cgroup.freeze", "1");
  int fz = has_within(CG "/r/cgroup.events", "frozen 1\n", 5000);
  uint64_t n0 = g_sh->n[0], n1 = g_sh->n[1];
  usleep(100000);
  if (!fz) storm_detail("freeze");
  check("race: a fork storm can be frozen", fz && n1 > 5u && g_sh->n[0] == n0 && g_sh->n[1] == n1);
  (void)wr(CG "/r/cgroup.freeze", "0");
  usleep(50000);
  check("race: and goes on after the thaw", g_sh->n[1] > n1 || g_sh->n[0] >= 500u);
  (void)wr(CG "/r/cgroup.freeze", "1");
  check("race: kill during the second freeze", wr(CG "/r/cgroup.kill", "1") == 0 && died_by(c, SIGKILL, 2000) &&
        has_within(CG "/r/cgroup.events", "populated 0\n", 5000) && forkers_left() == 0);
  end_forkers();
  (void)wr(CG "/r/cgroup.freeze", "0");

  (void)wr(CG "/r/pids.max", "10");
  c = start_forker(CG "/r", 2048, 331u);
  long top = 0;
  for (int i = 0; i < 60; i++) {
    long n = forkers_left() + 1;
    if (n > top) top = n;
    usleep(3000);
  }
  if (top != 10) storm_detail("limit");
  check("race: pids.max holds against a fork storm", top == 10 && g_sh->n[2] > 0u && num(CG "/r/pids.current", NULL) == 10);
  (void)wr(CG "/r/cgroup.kill", "1");
  (void)died_by(c, SIGKILL, 2000);
  end_forkers();
  check("race: cleanup", has_within(CG "/r/cgroup.events", "populated 0\n", 3000) && rm(CG "/r") == 0);
}

/* A child sends its registration and is killed; the keeper reads the message
 * when the process is gone. No row may remain that nothing would ever remove. */
static void suite_dead_on_arrival(void) {
  (void)mk(CG "/d");
  uint64_t tok = 0ULL;
  pid_t c = spawn_in(K_SLEEP, 0, 360u, CG "/d");
  (void)kop(AYANA_KOP_PROC_RESERVE, (uint32_t)c, 360u, 0u, 0u, &tok);
  long during = num(CG "/d/pids.current", NULL);
  pid_t dead = fork();
  if (dead == 0) _exit(0);
  (void)waitpid(dead, NULL, 0);
  long r = kop(AYANA_KOP_PROC_FORK, (uint32_t)dead, 361u, 360u, tok, NULL);
  check("dead on arrival: a process that is gone gets no row",
        r == -ESRCH && during == 2 && num(CG "/d/pids.current", NULL) == 1);
  finish(c);
  check("dead on arrival: the cgroup empties",
        has_within(CG "/d/cgroup.events", "populated 0\n", 1000) && rm(CG "/d") == 0);
}

static long wakeups(pid_t pid) {
  long sum = 0;
  char p[64], b[4096];
  snprintf(p, sizeof(p), "/proc/%d/task", (int)pid);
  DIR *d = opendir(p);
  struct dirent *de;
  while (d && (de = readdir(d)) != NULL) {
    if (de->d_name[0] == '.') continue;
    snprintf(p, sizeof(p), "/proc/%d/task/%.20s/status", (int)pid, de->d_name);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    ssize_t n = (fd >= 0) ? read(fd, b, sizeof(b) - 1u) : 0;
    if (fd >= 0) close(fd);
    b[n > 0 ? n : 0] = '\0';
    char *s = strstr(b, "\nvoluntary_ctxt_switches:");
    if (s) sum += atol(s + 25);
  }
  if (d) closedir(d);
  return sum;
}

static void suite_cost(void) {
  (void)mk(CG "/idle");
  pid_t c = spawn_in(K_SLEEP, 0, 340u, CG "/idle");
  usleep(300000);
  long w0 = wakeups(g_keeper);
  usleep(1000000);
  long w1 = wakeups(g_keeper);
  check("cost: no timer and no tracing without a limit", w1 - w0 <= 15 && tracer_of(c) == 0);
  if (w1 - w0 > 15) fprintf(stderr, "    %ld wakeups per second\n", w1 - w0);
  (void)wr(CG "/idle/cgroup.freeze", "1");
  usleep(100000);
  w0 = wakeups(g_keeper);
  usleep(1000000);
  w1 = wakeups(g_keeper);
  check("cost: a frozen cgroup needs little", w1 - w0 <= 80);
  if (w1 - w0 > 80) fprintf(stderr, "    %ld wakeups per second\n", w1 - w0);
  (void)wr(CG "/idle/cgroup.freeze", "0");
  finish(c);
  (void)has_within(CG "/idle/cgroup.events", "populated 0\n", 1000);
  check("cost: cleanup", rm(CG "/idle") == 0);
}

static void suite_cleanup_trace(void) {
  (void)mk(CG "/ct");
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t c = spawn_in(K_SPIN, 0, 345u, CG "/ct");
  (void)wr(CG "/ct/cgroup.freeze", "1");
  (void)has_within(CG "/ct/cgroup.events", "frozen 1\n", 1000);
  check("cleanup: tracing starts on a frozen process", kop(AYANA_KOP_ATTACH_TRACE, (uint32_t)c, 345u, 0u, 0u, NULL) == 0 && counters_move(1, 50) == 0);
  (void)wr(CG "/ct/cgroup.freeze", "0");
  usleep(50000);
  check("cleanup: the thaw leaves the cleanup tracing in place", counters_move(1, 50) == 1 && tracer_of(c) > 0 && kill((pid_t)tracer_of(c), 0) == 0);
  (void)wr(CG "/ct/cgroup.freeze", "1");
  (void)has_within(CG "/ct/cgroup.events", "frozen 1\n", 1000);
  check("cleanup: execve ends the tracing, not the freeze", kop(AYANA_KOP_PROC_EXEC, (uint32_t)c, 345u, 100u, 0u, NULL) == 0 &&
        (usleep(50000), counters_move(1, 50) == 0));
  (void)wr(CG "/ct/cgroup.freeze", "0");
  usleep(50000);
  check("cleanup: running and free at the end", counters_move(1, 50) == 1 && tracer_of(c) == 0);
  /* Death with the exit event, while frozen. */
  (void)kop(AYANA_KOP_ATTACH_TRACE, (uint32_t)c, 345u, 0u, 0u, NULL);
  (void)wr(CG "/ct/cgroup.freeze", "1");
  (void)has_within(CG "/ct/cgroup.events", "frozen 1\n", 1000);
  kill(c, SIGKILL);
  check("cleanup: death of a frozen process with cleanup tracing", died_by(c, SIGKILL, 1000) &&
        has_within(CG "/ct/cgroup.events", "populated 0\n", 1000) && rm(CG "/ct") == 0);
}

/* The freeze comes after the reservation of a fork, before or after the fork. */
static void suite_half_fork(void) {
  (void)mk(CG "/h");
  for (uint32_t forked = 0u; forked < 2u; forked++) {
    memset(g_sh, 0, sizeof(*g_sh));
    uint64_t tok = 0ULL;
    pid_t c = spawn_in(K_HALF, 0, 355u + forked, CG "/h");
    (void)kop(AYANA_KOP_PROC_RESERVE, (uint32_t)c, 355u + forked, 0u, 0u, &tok);
    if (forked) {
      g_sh->go = 1;
      for (int i = 0; i < 400 && g_sh->pids[1] == 0u; i++) usleep(2000);
    }
    (void)wr(CG "/h/cgroup.freeze", "1");
    if (!forked) {
      check("half: frozen when the parent stopped before its fork", has_within(CG "/h/cgroup.events", "frozen 1\n", 1000));
    } else {
      usleep(100000);
      check("half: not frozen while an unregistered child runs", g_sh->pids[1] != 0u && has(CG "/h/cgroup.events", "frozen 0\n"));
      (void)kop(AYANA_KOP_PROC_FORK, g_sh->pids[1], 357u, 356u, tok, NULL);
      check("half: frozen when it has registered", has_within(CG "/h/cgroup.events", "frozen 1\n", 1000) && counters_move(2, 50) == 0);
      kill((pid_t)g_sh->pids[1], SIGKILL);
    }
    (void)wr(CG "/h/cgroup.freeze", "0");
    finish(c);
    if (!forked) (void)kop(AYANA_KOP_PROC_RELEASE, (uint32_t)getpid(), 100u, tok, 0u, NULL);
    (void)has_within(CG "/h/cgroup.events", "populated 0\n", 1000);
  }
  check("half: cleanup", rm(CG "/h") == 0);
}

static void suite_vfork(void) {
  (void)mk(CG "/v");
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t v = spawn_in(K_VFORK, 0, 350u, CG "/v");
  for (int i = 0; i < 200 && g_sh->pids[0] == 0u; i++) usleep(5000);
  (void)wr(CG "/v/cgroup.freeze", "1");
  usleep(100000);
  check("vfork: not reported as frozen while the child has not called execve", has(CG "/v/cgroup.events", "frozen 0\n"));
  kill((pid_t)g_sh->pids[0], SIGKILL);
  check("vfork: frozen as soon as the parent continues", has_within(CG "/v/cgroup.events", "frozen 1\n", 2000));
  finish(v);
  check("vfork: cleanup", has_within(CG "/v/cgroup.events", "populated 0\n", 1000) && rm(CG "/v") == 0);
}

static void suite_notify(void) {
  (void)mk(CG "/n");
  int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
  char ev[4096];
  check("notify: inotify on cgroup.events", E(27, in, (long)CG "/n/cgroup.events", IN_MODIFY, 0, 0) >= 0);
  pid_t c = spawn_in(K_SLEEP, 0, 270u, CG "/n");
  struct pollfd pf = { in, POLLIN, 0 };
  check("notify: populated 1 sends IN_MODIFY", poll(&pf, 1, 1000) == 1 && read(in, ev, sizeof(ev)) > 0);
  check("notify: silence without a change", poll(&pf, 1, 50) == 0);
  (void)wr(CG "/n/cgroup.freeze", "1");
  check("notify: frozen 1", poll(&pf, 1, 1000) == 1 && read(in, ev, sizeof(ev)) > 0 && has(CG "/n/cgroup.events", "frozen 1\n"));
  finish(c);
  check("notify: the last process is gone", poll(&pf, 1, 1000) == 1 && read(in, ev, sizeof(ev)) > 0 &&
        has_within(CG "/n/cgroup.events", "populated 0\n", 1000));
  close(in);
  check("notify: cleanup", rm(CG "/n") == 0);
}

static void suite_namespace(void) {
  (void)mk(CG "/ns");
  (void)mk(CG "/ns/in");
  pid_t c = spawn_in(K_SLEEP, 0, 280u, CG "/ns/in");
  check("ns: enter the cgroup and unshare", wr(CG "/ns/cgroup.procs", "0") == 0 && E(97, 0x02000000L, 0, 0, 0, 0) == 0);
  check("ns: own path is the root", is("/proc/self/cgroup", "0::/\n"));
  check("ns: paths are relative to the namespace", is("/proc/280/cgroup", "0::/in\n"));
  check("ns: mountinfo shows the root above", has("/proc/self/mountinfo", " /.. /sys/fs/cgroup "));
  check("ns: a new mount shows only the namespace", E(40, (long)"cgroup2", (long)"/mnt", (long)"cgroup2", 0, 0) == 0 &&
        is("/mnt/in/cgroup.procs", "280\n") && rd("/mnt/ns/cgroup.procs") == -ENOENT);
  check("ns: own limits are EPERM, delegated files work", wr("/mnt/pids.max", "5") == -EPERM && wr("/mnt/in/pids.max", "5") != -EPERM);
  check("ns: a process cannot be moved out", wr(CG "/cgroup.procs", "280") == -ENOENT);
  check("ns: umount", E(39, (long)"/mnt", 0, 0, 0, 0) == 0);
  finish(c);
}

static void suite_delegation(void) {
  /* A program with uid 1000, same registered process. */
  check("dac: mkdir in the root is refused", (g_cl = &g_user_cl, mk(CG "/u1") == -EACCES));
  g_cl = &g_root_cl;
  (void)mk(CG "/u");
  check("dac: chown of the directory", E(54, AT_FDCWD, (long)CG "/u", 1000, 1000, 0) == 0 && E(54, AT_FDCWD, (long)CG "/u/cgroup.procs", 1000, 1000, 0) == 0 &&
        E(54, AT_FDCWD, (long)CG "/u/cgroup.subtree_control", 1000, 1000, 0) == 0);
  g_cl = &g_user_cl;
  struct ayana_xattr_meta xm;
  check("dac: the owner may create cgroups below it", mk(CG "/u/mine") == 0 &&
        shadow_meta("/u/mine/cgroup.procs", &xm) && xm.uid == 1000u);
  check("dac: but not change its limits", wr(CG "/u/pids.max", "5") == -EACCES);
  check("dac: a move needs the common ancestor", wr(CG "/u/mine/cgroup.procs", "290") == -EACCES);
  g_cl = &g_root_cl;
  check("dac: root moves it in", wr(CG "/u/cgroup.procs", "290") == 0);
  g_cl = &g_user_cl;
  check("dac: the owner moves inside the subtree", wr(CG "/u/mine/cgroup.procs", "290") == 0 && is(CG "/u/mine/cgroup.procs", "290\n"));
  check("dac: not back out", wr(CG "/cgroup.procs", "290") == -EACCES);
  g_cl = &g_root_cl;
}

static void suite_hostile(void) {
  int ok = 1;
  static const uint32_t ops[] = { AYANA_KOP_CG_OPEN, AYANA_KOP_CG_DIR, AYANA_KOP_CG_NS, AYANA_KOP_CG_CLONE };
  uint32_t seed = 7u;
  for (int i = 0; i < 4000; i++) {
    struct ayana_keeper_req rq;
    struct ayana_keeper_rep rp;
    char pay[600];
    memset(&rq, 0, sizeof(rq));
    memset(&rp, 0, sizeof(rp));
    static const char abc[] = "/a.z/\n\xff..";
    uint32_t len = 0u;
    seed = seed * 1103515245u + 12345u;
    for (len = 0u; len < (seed >> 16) % sizeof(pay); len++) pay[len] = abc[(seed >> (len % 24u)) % (sizeof(abc) - 1u)];
    rq.op = ops[i % 4];
    rq.pid_real = (i & 4) ? (uint32_t)getpid() : seed;
    rq.arg0 = (rq.op == AYANA_KOP_CG_DIR) ? AYANA_CG_DIR_REMOVE : ((rq.op == AYANA_KOP_CG_NS) ? AYANA_CG_NS_PATH : seed);
    struct ayana_keeper_msg_syscalls mn = { 211, 212 };
    uint32_t got = 0u;
    int32_t vfd = -1;
    char out[4096];
    long r = ayana_keeper_conn_rpc_io(&g_kc, &rq, pay, len, &rp, out, sizeof(out), &got, &vfd, translated_gate, &mn);
    if (vfd >= 0) close(vfd);
    if (r == -EPIPE || r == -ECONNRESET || r == -ENOTCONN) { ok = 0; break; }
  }
  check("hostile: 4000 malformed requests", ok && is(CG "/cgroup.controllers", "cpu memory pids\n") && kill(g_keeper, 0) == 0);
}

static int alive_and_running(pid_t c, int n) { return (kill(c, 0) == 0 && counters_move(n, 60) == n) ? 1 : 0; }

/* Change the start time in every stored member record of a process. */
static int spoil_starttime(uint32_t rpid) {
  char b[768];
  snprintf(b, sizeof(b), "/proc/%u/stat", rpid);
  int fd = open(b, O_RDONLY | O_CLOEXEC);
  ssize_t n = (fd >= 0) ? read(fd, b, sizeof(b) - 1u) : 0;
  if (fd >= 0) close(fd);
  b[n > 0 ? n : 0] = '\0';
  char *q = strrchr(b, ')');
  for (int i = 0; q && i < 20; i++) q = strchr(q + 1, ' ');
  uint64_t start = q ? strtoull(q + 1, NULL, 10) : 0u;
  fd = open(g_state, O_RDWR | O_CLOEXEC);
  struct stat st;
  int hits = 0;
  if (fd < 0 || start == 0u || fstat(fd, &st) != 0) return 0;
  uint8_t *m = (uint8_t *)mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (m == MAP_FAILED) return 0;
  for (off_t o = 0; o + 24 <= st.st_size; o += 8) {
    if (*(uint32_t *)(void *)(m + o) == rpid && *(uint64_t *)(void *)(m + o + 16) == start) {
      *(uint64_t *)(void *)(m + o + 16) = start - 1u;
      hits++;
    }
  }
  munmap(m, (size_t)st.st_size);
  return hits > 0;
}

static void suite_takeover(void) {
  (void)mk(CG "/t");
  (void)mk(CG "/t/z");
  (void)wr(CG "/t/pids.max", "77");
  memset(g_sh, 0, sizeof(*g_sh));
  pid_t c = spawn_in(K_SPIN3, 0, 300u, CG "/t/z");
  (void)wr(CG "/t/cgroup.freeze", "1");
  check("takeover: frozen before", has_within(CG "/t/z/cgroup.events", "frozen 1\n", 1000) && counters_move(3, 50) == 0);

  kill(g_keeper, SIGKILL);
  (void)waitpid(g_keeper, NULL, 0);
  usleep(50000);
  check("takeover: a killed keeper leaves nothing frozen", alive_and_running(c, 3) && tracer_of(c) == 0);

  close(g_kc.fd);
  check("takeover: new keeper", start_keeper() && attach_state(&g_root_cl) && attach_state(&g_user_cl));
  check("takeover: hierarchy and limits", is(CG "/t/pids.max", "77\n") && is(CG "/t/cgroup.freeze", "1\n"));
  check("takeover: membership", is(CG "/t/z/cgroup.procs", "300\n") && is("/proc/300/cgroup", "0::/t/z\n"));
  check("takeover: frozen again", has_within(CG "/t/z/cgroup.events", "frozen 1\n", 1000) && counters_move(3, 50) == 0);

  kill(g_keeper, SIGTERM);
  (void)waitpid(g_keeper, NULL, 0);
  usleep(50000);
  check("takeover: a keeper that ends normally leaves nothing frozen", alive_and_running(c, 3) && tracer_of(c) == 0);
  close(g_kc.fd);

  /* A row whose start time does not fit belongs to an earlier process. */
  check("takeover: change the stored start time", spoil_starttime((uint32_t)c));
  check("takeover: a reused pid does not enter the cgroup", start_keeper() && attach_state(&g_root_cl) &&
        is(CG "/t/z/cgroup.procs", "") && is("/proc/300/cgroup", "0::/\n") && counters_move(3, 50) == 3);
  check("takeover: move it in again", wr(CG "/t/z/cgroup.procs", "300") == 0);
  kill(g_keeper, SIGTERM);
  (void)waitpid(g_keeper, NULL, 0);
  close(g_kc.fd);

  /* The process dies while there is no keeper. */
  finish(c);
  check("takeover: third keeper", start_keeper() && attach_state(&g_root_cl));
  check("takeover: a process that died meanwhile is gone", is(CG "/t/z/cgroup.procs", "") && has(CG "/t/cgroup.events", "populated 0\n"));
  check("takeover: cleanup", rm(CG "/t/z") == 0 && rm(CG "/t") == 0);
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  wait_gate_install();
  snprintf(g_base, sizeof(g_base), "/tmp/ayana-s12a-XXXXXX");
  check("setup: mkdtemp", mkdtemp(g_base) != NULL);
  snprintf(g_lock, sizeof(g_lock), "%s.lock", g_base);
  snprintf(g_state, sizeof(g_state), "%s.state", g_base);
  snprintf(g_sock, sizeof(g_sock), "%s.sock", g_base);
  g_sh = (struct shared *)mmap(NULL, sizeof(*g_sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  int up = start_keeper();
  client_setup(&g_root_cl, (uint32_t)getpid(), 100u, 0u);
  client_setup(&g_user_cl, (uint32_t)getpid(), 100u, 1000u);
  up = up && kop(AYANA_KOP_PROC_FORK, (uint32_t)getpid(), 100u, 1u, 0u, NULL) == 0;
  up = up && attach_state(&g_root_cl) && attach_state(&g_user_cl);
  check("setup: keeper and engine", up);
  if (up) {
    const char *only = getenv("AYANA_TEST_SUITE");
#define RUN(name) do { if (!only || strcmp(only, #name) == 0) suite_##name(); } while (0)
    RUN(files);
    (void)wr(CG "/cgroup.subtree_control", "+pids +memory +cpu");
    RUN(members);
    RUN(pids);
    RUN(freeze);
    RUN(debugger);
    RUN(cpu);
    RUN(memory);
    RUN(kill);
    RUN(races);
    RUN(dead_on_arrival);
    RUN(cost);
    RUN(cleanup_trace);
    RUN(half_fork);
    RUN(vfork);
    RUN(notify);
    RUN(hostile);
    pid_t d = spawn(K_SLEEP, 0, 290u, 100u, (uint32_t)getpid());
    RUN(delegation);
    finish(d);
    RUN(takeover);
    RUN(namespace);
  }
  if (g_keeper > 0) { kill(g_keeper, SIGTERM); (void)waitpid(g_keeper, NULL, 0); }
  char cmd[384];
  snprintf(cmd, sizeof(cmd), "rm -rf %s %s.lock %s.state %s.sock", g_base, g_base, g_base, g_base);
  if (system(cmd) != 0) fprintf(stderr, "  cleanup of %s failed\n", g_base);

  printf("  step12a_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_step12a_host: FAIL\n");
    return 1;
  }
  printf("test_step12a_host: OK\n");
  return 0;
}
