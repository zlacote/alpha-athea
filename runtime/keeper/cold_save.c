/*
 * Save side of a cold restore (execution-model section 9). See cold_save.h.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cold_save.h"
#include "hold.h"
#include "ayana/abi.h"
#include "ayana/brk.h"
#include "ayana/fd_policy.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/ns_user.h"
#include "ayana/ns_uts_time.h"
#include "ayana/patch.h"
#include "ayana/shared_state.h"
#include "ayana/signals.h"
#include "ayana/stacks.h"

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef __NR_pidfd_getfd
#define __NR_pidfd_getfd 438
#endif

#define COLD_MAX_PAGE_BYTES (512ULL * 1024ULL * 1024ULL) /* one process, stored */
#define COLD_MAX_SCAN_PAGES (16ULL * 1024ULL * 1024ULL)  /* page-map entries read */
#define COLD_MAX_FDS        65536u
#define COLD_SETTLE_ROUNDS  8           /* 1, 2, 4 ... 64, 64 ms: a slow machine needs them */
#define COLD_FREEZE_MIN_NS  12000000LL /* longer than one ctime tick */
#define COLD_WAITING        0xffffffffu /* may still reach a better point */

struct buf {
  uint8_t *p;
  size_t   len;
  size_t   cap;
  uint64_t recs;
  int      err;
};

struct ofd_rep {
  uint64_t dev, ino, pos;
  uint32_t flags, kind, id;
  uint32_t rpid;
  int      fd;
};

struct range { uint64_t lo, hi; };

struct cthread {
  uint32_t tid, vtid;
  uint32_t settled;      /* AYANA_COLD_T_* */
  int64_t  restarted;    /* the call restart_syscall stands for, or -1 */
  uint64_t slot_meta, slot_base;
  struct keeper_cold_regs regs;
};

struct cproc {
  struct keeper_cold_row row;
  uint64_t start;
  uint32_t krppid, kpgid, ksid, tty_nr;
  int32_t  ktpgid, nice, exit_code;
  char     state;
  char     comm[16];
  uint32_t held;         /* the stop was asked for and must be taken back */
  uint32_t was_stopped;  /* in a job control stop of its own */
  uint32_t nudged;
  uint32_t reason;
  uint32_t detail;       /* descriptor number of an FD reason */
  uint32_t settled;      /* all its threads stand where they can be saved */
  uint32_t parent;       /* index or AYANA_COLD_NOBODY */
  uint32_t tree;         /* index of the first process of its tree */
  uint32_t sigchld;
  uint32_t done;
  uint32_t tree_tty;     /* device of the terminal a tree root stands on */
  struct ayana_header_page hdr;
  struct ayana_cold_src src;
  struct cthread *th;    /* the process's own thread first, then by number */
  uint32_t th_n, th_cap;
};

struct sock_in {
  struct ayana_cold_sock s;
  uint8_t *data;
};

struct keeper_cold {
  char     root[512];
  size_t   root_len;
  int      state_fd;
  uint32_t gen;
  int      enabled;
  uint64_t room;           /* the file may grow so far */
  struct keeper_cold_ops ops;
  struct cproc *procs;
  uint32_t n, cap;
  struct ofd_rep *ofds;
  uint32_t ofds_n, ofds_cap, next_ofd;
  uint64_t *pipes;
  uint32_t pipes_n, pipes_cap;
  struct sock_in *socks;
  uint32_t socks_n, socks_cap;
  struct timespec frozen_at;
  const struct ayana_sh_ns *ns;
  const struct ayana_sh_mount *mounts;
  uint32_t ns_n, mounts_n;
};

/* ---- Small helpers ------------------------------------------------------- */

static int rd(uint32_t pid, uint64_t addr, void *dst, size_t len) {
  struct iovec l = { dst, len };
  struct iovec r = { (void *)(uintptr_t)addr, len };
  if (addr == 0ULL) return -EFAULT;
  return process_vm_readv((pid_t)pid, &l, 1, &r, 1, 0) == (ssize_t)len ? 0 : -EFAULT;
}

static int wr64(uint32_t pid, uint64_t addr, uint64_t v) {
  struct iovec l = { &v, sizeof(v) };
  struct iovec r = { (void *)(uintptr_t)addr, sizeof(v) };
  return process_vm_writev((pid_t)pid, &l, 1, &r, 1, 0) == (ssize_t)sizeof(v) ? 0 : -EFAULT;
}

static int write_all(int fd, const void *p, size_t len) {
  const uint8_t *b = (const uint8_t *)p;
  while (len > 0u) {
    ssize_t w = write(fd, b, len);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return (w < 0) ? -errno : -EIO;
    b += w;
    len -= (size_t)w;
  }
  return 0;
}

static ssize_t slurp(const char *path, char *dst, size_t cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  size_t got = 0u;
  while (got < cap - 1u) {
    ssize_t r = read(fd, dst + got, cap - 1u - got);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    got += (size_t)r;
  }
  close(fd);
  dst[got] = '\0';
  return (ssize_t)got;
}

static void *grow(void *p, uint32_t *cap, uint32_t need, size_t item) {
  if (need <= *cap) return p;
  uint32_t nc = *cap ? *cap * 2u : 16u;
  while (nc < need) nc *= 2u;
  void *np = realloc(p, (size_t)nc * item);
  if (np) *cap = nc;
  return np;
}

static void put(struct buf *b, uint32_t type, uint32_t sub,
                const void *a, size_t alen, const void *c, size_t clen) {
  size_t len = alen + clen;
  size_t all = sizeof(struct ayana_cold_rec) + ((len + 7u) & ~(size_t)7u);
  if (b->err) return;
  if (b->len + all > AYANA_COLD_MAX_META) { b->err = -E2BIG; return; }
  if (b->len + all > b->cap) {
    size_t nc = b->cap ? b->cap : 65536u;
    while (nc < b->len + all) nc *= 2u;
    uint8_t *np = (uint8_t *)realloc(b->p, nc);
    if (!np) { b->err = -ENOMEM; return; }
    b->p = np;
    b->cap = nc;
  }
  struct ayana_cold_rec r = { type, sub, (uint64_t)len };
  uint8_t *d = b->p + b->len;
  memset(d, 0, all);
  memcpy(d, &r, sizeof(r));
  if (alen) memcpy(d + sizeof(r), a, alen);
  if (clen) memcpy(d + sizeof(r) + alen, c, clen);
  b->len += all;
  b->recs++;
}

static void put_raw(struct buf *b, const struct buf *more) {
  if (more->err) b->err = more->err;
  if (b->err || more->len == 0u) return;
  if (b->len + more->len > AYANA_COLD_MAX_META) { b->err = -E2BIG; return; }
  if (b->len + more->len > b->cap) {
    size_t nc = (b->len + more->len) * 2u;
    uint8_t *np = (uint8_t *)realloc(b->p, nc);
    if (!np) { b->err = -ENOMEM; return; }
    b->p = np;
    b->cap = nc;
  }
  memcpy(b->p + b->len, more->p, more->len);
  b->len += more->len;
  b->recs += more->recs;
}

/* ---- /proc --------------------------------------------------------------- */

static int read_stat(struct cproc *p) {
  char path[64], b[1024];
  snprintf(path, sizeof(path), "/proc/%u/stat", p->row.rpid);
  if (slurp(path, b, sizeof(b)) <= 0) return -ESRCH;
  char *lp = strchr(b, '(');
  char *rp = strrchr(b, ')');
  if (!lp || !rp || rp <= lp) return -EIO;
  size_t n = (size_t)(rp - lp - 1);
  if (n >= sizeof(p->comm)) n = sizeof(p->comm) - 1u;
  memset(p->comm, 0, sizeof(p->comm));
  memcpy(p->comm, lp + 1, n);
  /* Fields from 3 (state) on. */
  char *save = NULL;
  int f = 3;
  int seen = 0;
  p->exit_code = -1;
  for (char *t = strtok_r(rp + 1, " \n", &save); t; t = strtok_r(NULL, " \n", &save), f++) {
    switch (f) {
      case 3:  p->state = t[0]; break;
      case 4:  p->krppid = (uint32_t)strtoul(t, NULL, 10); break;
      case 5:  p->kpgid = (uint32_t)strtoul(t, NULL, 10); break;
      case 6:  p->ksid = (uint32_t)strtoul(t, NULL, 10); break;
      case 7:  p->tty_nr = (uint32_t)strtol(t, NULL, 10); break;
      case 8:  p->ktpgid = (int32_t)strtol(t, NULL, 10); break;
      case 19: p->nice = (int32_t)strtol(t, NULL, 10); break;
      case 22: p->start = strtoull(t, NULL, 10); seen = 1; break;
      case 52: p->exit_code = (int32_t)strtol(t, NULL, 10); break;
      default: break;
    }
  }
  return seen ? 0 : -EIO;
}

/* A text of any length, to be freed. */
static char *slurp_all(const char *path) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  size_t n = 0u, cap = 0u;
  char *b = NULL;
  ssize_t r = 0;
  do {
    n += (size_t)r;
    if (n + 1u >= cap) {
      cap = cap ? cap * 2u : 4096u;
      char *nb = (char *)realloc(b, cap);
      if (!nb) { r = -1; break; }
      b = nb;
    }
    r = read(fd, b + n, cap - 1u - n);
  } while (r > 0);
  close(fd);
  if (r < 0 || !b) { free(b); return NULL; }
  b[n] = '\0';
  return b;
}

struct status_info {
  uint32_t umask;
  uint64_t pending; /* for this thread alone */
  uint64_t shared;  /* for whichever takes it */
  int ok;
};

/* Of a process, or of one of its threads. */
static void read_status(uint32_t pid, uint32_t tid, struct status_info *si) {
  char path[64], b[8192];
  memset(si, 0, sizeof(*si));
  si->umask = 0xffffffffu;
  if (tid == 0u) snprintf(path, sizeof(path), "/proc/%u/status", pid);
  else snprintf(path, sizeof(path), "/proc/%u/task/%u/status", pid, tid);
  if (slurp(path, b, sizeof(b)) <= 0) return;
  char *save = NULL;
  for (char *l = strtok_r(b, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
    if (strncmp(l, "Threads:", 8) == 0) si->ok = 1;
    else if (strncmp(l, "Umask:", 6) == 0) si->umask = (uint32_t)strtoul(l + 6, NULL, 8);
    else if (strncmp(l, "SigPnd:", 7) == 0) si->pending |= strtoull(l + 7, NULL, 16);
    else if (strncmp(l, "ShdPnd:", 7) == 0) si->shared |= strtoull(l + 7, NULL, 16);
  }
}

/* The limits of a process, from its table in /proc: a line each, in the order of their numbers,
 * after a line of headings. Android lets an app read them there, but refuses prlimit() on any
 * process other than the caller. */
static int read_limits(uint32_t pid, struct ayana_cold_proc *r) {
  char path[64], b[4096];
  snprintf(path, sizeof(path), "/proc/%u/limits", pid);
  if (slurp(path, b, sizeof(b)) <= 0) return -EIO;
  uint32_t n = 0u;
  char *save = NULL;
  (void)strtok_r(b, "\n", &save);
  for (char *l = strtok_r(NULL, "\n", &save); l && n < AYANA_COLD_NLIMITS; l = strtok_r(NULL, "\n", &save), n++) {
    /* The name has spaces in it and is filled up with them; two or more end it. */
    char cur[32], max[32], *v = strstr(l, "  ");
    if (!v && strlen(l) > 25u && l[25] == ' ') v = l + 25; /* a name as long as its column */
    if (!v || sscanf(v, "%31s %31s", cur, max) != 2) return -EIO;
    r->rlim_cur[n] = (strcmp(cur, "unlimited") == 0) ? ~0ULL : strtoull(cur, NULL, 10);
    r->rlim_max[n] = (strcmp(max, "unlimited") == 0) ? ~0ULL : strtoull(max, NULL, 10);
  }
  return (n == AYANA_COLD_NLIMITS) ? 0 : -EIO;
}

/* Wait until a held process stands still. */
static int wait_still(struct keeper_cold *cs, struct cproc *p) {
  for (int i = 0; i < 100; i++) {
    int st = cs->ops.held(cs->ops.ud, p->row.rpid);
    if (st < 0) return -ESRCH;
    if (st != 0) {
      uint64_t was = p->start;
      if (read_stat(p) != 0 || p->start != was) return -ESRCH;
      p->was_stopped = (st == (int)HOLD_S_JOBCTL) ? 1u : 0u;
      return 0;
    }
    usleep(500);
  }
  return -EBUSY;
}

static int is_gone(const struct cproc *p) { return kill((pid_t)p->row.rpid, 0) != 0 && errno == ESRCH; }

/* Hold all processes for which want() is true, then wait for them. */
static int hold_all(struct keeper_cold *cs, int (*want)(const struct cproc *p)) {
  int all = 1;
  for (uint32_t i = 0u; i < cs->n; i++) {
    struct cproc *p = &cs->procs[i];
    if (want(p)) p->held = (cs->ops.hold(cs->ops.ud, p->row.rpid, p->start) != -ESRCH) ? 1u : 0u;
  }
  for (uint32_t i = 0u; i < cs->n; i++) {
    struct cproc *p = &cs->procs[i];
    if (!want(p) || wait_still(cs, p) == 0) continue;
    if (p->reason == AYANA_COLD_OK) p->reason = AYANA_COLD_X_RUNNING;
    if (!is_gone(p)) all = 0;
  }
  clock_gettime(CLOCK_MONOTONIC, &cs->frozen_at);
  return all;
}

/* Host path to the path the program sees; 0 if it is not inside the root. */
static size_t to_virtual(const struct keeper_cold *cs, const char *real, char *out, size_t cap) {
  if (strncmp(real, cs->root, cs->root_len) != 0) return 0u;
  const char *t = real + cs->root_len;
  if (*t == '\0') t = "/";
  if (*t != '/') return 0u;
  size_t n = strlen(t);
  if (n >= cap || n >= AYANA_COLD_MAX_PATH) return 0u;
  memcpy(out, t, n + 1u);
  return n;
}

/* ---- Beginning, stopping, settling --------------------------------------- */

/* On unless switched off, as the runtime sees it (rt_snapshots_enabled). */
int keeper_cold_is_enabled(const char *root_real) {
  char p[1280];
  struct stat st;
  int n = snprintf(p, sizeof(p), "%s/.ayana/snapshots/" AYANA_COLD_OFF_NAME, root_real);
  return n > 0 && (size_t)n < sizeof(p) && lstat(p, &st) != 0 && errno == ENOENT;
}

/* Of every snapshot: only the newest can be resumed, and it has none yet. */
void keeper_cold_drop_records(const char *root_real) {
  char dir[1280];
  int n = snprintf(dir, sizeof(dir), "%s/.ayana/snapshots", root_real);
  if (n <= 0 || (size_t)n >= sizeof(dir)) return;
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strncmp(de->d_name, AYANA_COLD_CHANGED_PREFIX, sizeof(AYANA_COLD_CHANGED_PREFIX) - 1u) == 0) {
      (void)unlinkat(dirfd(d), de->d_name, 0);
    }
  }
  closedir(d);
}

/* tabs: which tree belongs to whom, one "<name> <number>" a line (or NULL). It
 * is in the same file, so that it always belongs to that snapshot. None of this
 * waits for the disk: a snapshot outlives the app, not the kernel. */
int keeper_cold_set_current(const char *root_real, uint32_t gen, const char *tabs) {
  char tmp[1280], fin[1280], num[16];
  int n = snprintf(fin, sizeof(fin), "%s/.ayana/snapshots/" AYANA_COLD_CURRENT_NAME, root_real);
  int m = snprintf(tmp, sizeof(tmp), "%s/.ayana/snapshots/." AYANA_COLD_CURRENT_NAME ".tmp", root_real);
  if (n <= 0 || (size_t)n >= sizeof(fin) || m <= 0 || (size_t)m >= sizeof(tmp)) return -ENAMETOOLONG;
  int l = snprintf(num, sizeof(num), "%u\n", gen);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return -errno;
  int rc = write_all(fd, num, (size_t)l);
  if (rc == 0 && tabs) rc = write_all(fd, tabs, strlen(tabs));
  close(fd);
  if (rc == 0 && rename(tmp, fin) != 0) rc = -errno;
  if (rc != 0) (void)unlink(tmp);
  return rc;
}

static int g_can_getfd;

/* The system call may be forbidden with a deadly signal, so a child tries. */
void keeper_cold_probe(void) {
  int p[2];
  char c = 0;
  if (pipe2(p, O_CLOEXEC) != 0) return;
  pid_t pid = fork();
  if (pid < 0) { close(p[0]); close(p[1]); return; }
  if (pid == 0) {
    int pf = (int)syscall(__NR_pidfd_open, getpid(), 0);
    if (pf >= 0 && syscall(__NR_pidfd_getfd, pf, p[1], 0) >= 0) {
      ssize_t w = write(p[1], "y", 1);
      (void)w;
    }
    _exit(0);
  }
  close(p[1]);
  ssize_t r = read(p[0], &c, 1);
  close(p[0]);
  while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
  g_can_getfd = r == 1 && c == 'y';
}

struct keeper_cold *keeper_cold_begin(const char *root_real, int state_fd, uint32_t gen,
                                      const struct keeper_cold_ops *ops) {
  if (!root_real || root_real[0] != '/' || !ops) return NULL;
  struct keeper_cold *cs = (struct keeper_cold *)calloc(1, sizeof(*cs));
  if (!cs) return NULL;
  /* The kernel reports resolved names, so compare with the resolved root. */
  char *rp = realpath(root_real, NULL);
  size_t n = rp ? strlen(rp) : 0u;
  if (n == 0u || n >= sizeof(cs->root)) { free(rp); free(cs); return NULL; }
  memcpy(cs->root, rp, n + 1u);
  free(rp);
  if (n == 1u) { cs->root[0] = '\0'; n = 0u; } /* "/" */
  cs->root_len = n;
  cs->state_fd = state_fd;
  cs->gen = gen;
  cs->ops = *ops;
  cs->next_ofd = 1u;
  cs->enabled = keeper_cold_is_enabled(root_real);
  return cs;
}

int keeper_cold_add(struct keeper_cold *cs, const struct keeper_cold_row *row) {
  if (!cs || !row || row->rpid <= 1u) return -EINVAL;
  struct cproc *np = (struct cproc *)grow(cs->procs, &cs->cap, cs->n + 1u, sizeof(*np));
  if (!np) return -ENOMEM;
  cs->procs = np;
  struct cproc *p = &np[cs->n];
  memset(p, 0, sizeof(*p));
  p->row = *row;
  if (read_stat(p) != 0) return -ESRCH;
  if (!cs->enabled) p->reason = AYANA_COLD_X_DISABLED;
  else if (row->caller) p->reason = AYANA_COLD_X_CALLER;
  cs->n++;
  return 0;
}

void keeper_cold_set_spaces(struct keeper_cold *cs, const struct ayana_sh_ns *ns, uint32_t ns_n,
                            const struct ayana_sh_mount *mounts, uint32_t mounts_n) {
  cs->ns = ns;
  cs->ns_n = ns_n;
  cs->mounts = mounts;
  cs->mounts_n = mounts_n;
}

static int in_stub_block(const struct ayana_patch_table *pt, uint64_t a) {
  for (uint32_t i = 0u; i < pt->block_count && i < AYANA_PATCH_MAX_BLOCKS; i++) {
    const struct ayana_patch_block *b = &pt->blocks[i];
    if (b->in_use && a >= b->block_base && a - b->block_base < b->block_size) return 1;
  }
  return 0;
}

static struct ayana_patch_table *read_patch_table(const struct cproc *p) {
  if (p->src.patch_table_size != sizeof(struct ayana_patch_table)) return NULL;
  struct ayana_patch_table *pt = (struct ayana_patch_table *)malloc(sizeof(*pt));
  if (pt && rd(p->row.rpid, p->src.patch_table, pt, sizeof(*pt)) != 0) { free(pt); pt = NULL; }
  return pt;
}

/* The runtime state this process publishes, if it is this build's. */
static uint32_t read_runtime(struct cproc *p) {
  uint32_t pid = p->row.rpid;
  struct ayana_cold_src *s = &p->src;
  if (rd(pid, AYANA_HEADER_ADDR_64, &p->hdr, sizeof(p->hdr)) != 0 ||
      p->hdr.magic != AYANA_HEADER_MAGIC || p->hdr.version != AYANA_HEADER_VERSION) {
    return AYANA_COLD_X_RUNTIME;
  }
  if (rd(pid, p->hdr.cold_src, s, sizeof(*s)) != 0 || s->magic != AYANA_COLD_SRC_MAGIC ||
      s->size != sizeof(*s) || s->slot_size != sizeof(struct ayana_thread_slot) ||
      s->creds_size != sizeof(struct ayana_creds) ||
      s->sig_table_size != sizeof(struct ayana_sig_table) ||
      s->brk_size != sizeof(struct ayana_brk_state) ||
      s->uts_size != sizeof(struct ayana_uts_state) ||
      s->time_ns_size != sizeof(struct ayana_time_state) ||
      s->pid_ns_size != sizeof(struct ayana_pid_state) ||
      s->mount_size != sizeof(struct ayana_mount_table) ||
      s->fd_policy_size != sizeof(struct ayana_fd_policy)) {
    return AYANA_COLD_X_RUNTIME;
  }
  return s->enabled ? AYANA_COLD_OK : AYANA_COLD_X_DISABLED;
}

/* Its threads as they stand now, each with the slot the runtime gave it. */
static uint32_t find_threads(struct cproc *p) {
  uint32_t pid = p->row.rpid, listed = 0u, found = 0u;
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/task", pid);
  DIR *d = opendir(path);
  if (!d) return AYANA_COLD_X_RUNNING;
  uint32_t r = AYANA_COLD_OK;
  for (struct dirent *e; r == AYANA_COLD_OK && (e = readdir(d));) {
    uint32_t tid = (uint32_t)strtoul(e->d_name, NULL, 10);
    if (tid == 0u) continue;
    struct cthread *nt = (listed < AYANA_COLD_MAX_THREADS)
                             ? (struct cthread *)grow(p->th, &p->th_cap, listed + 1u, sizeof(*nt)) : NULL;
    if (!nt) { r = AYANA_COLD_X_THREADS; break; }
    p->th = nt;
    memset(&nt[listed], 0, sizeof(*nt));
    nt[listed++].tid = tid;
  }
  closedir(d);
  p->th_n = listed;
  struct ayana_stack_pool *sp = (struct ayana_stack_pool *)malloc(sizeof(*sp));
  struct ayana_thread_slot *sl = (struct ayana_thread_slot *)malloc(sizeof(*sl));
  if (r == AYANA_COLD_OK && (!sp || !sl || listed == 0u || rd(pid, p->src.stack_pool, sp, sizeof(*sp)) != 0)) {
    r = AYANA_COLD_X_RUNTIME;
  }
  for (uint32_t i = 0u; r == AYANA_COLD_OK && i < sp->carved && i < 65536u && found < listed; i++) {
    uint64_t base = sp->base + (uint64_t)i * AYANA_SLOT_STRIDE;
    if (rd(pid, base + AYANA_SLOT_META_OFF, sl, sizeof(*sl)) != 0) continue;
    if (sl->magic != AYANA_SLOT_MAGIC || sl->in_use == 0u) continue;
    for (uint32_t k = 0u; k < listed; k++) {
      struct cthread *th = &p->th[k];
      if (th->tid != sl->thread.tid_real || th->slot_meta != 0ULL) continue;
      th->slot_base = base;
      th->slot_meta = base + AYANA_SLOT_META_OFF;
      th->vtid = (th->tid == pid) ? p->row.vpid : sl->thread.tid_virt;
      found++;
      break;
    }
  }
  free(sp);
  free(sl);
  if (r != AYANA_COLD_OK) return r;
  for (uint32_t i = 1u; i < listed; i++) {
    struct cthread key = p->th[i];
    uint32_t k = i;
    while (k > 0u && p->th[k - 1u].tid != pid && (key.tid == pid || p->th[k - 1u].vtid > key.vtid)) {
      p->th[k] = p->th[k - 1u];
      k--;
    }
    p->th[k] = key;
  }
  /* One that was born or ends just now has no slot: a moment later it is clear. */
  if (found != listed) return (listed == 1u) ? AYANA_COLD_X_RUNTIME : COLD_WAITING;
  return (p->th[0].tid == pid) ? AYANA_COLD_OK : AYANA_COLD_X_THREADS; /* the process's own has ended */
}

/* Where does this stopped thread stand? Final reasons are returned as such,
 * COLD_WAITING means that a short run can bring it to a better point. */
static uint32_t examine_thread(struct keeper_cold *cs, struct cproc *p, struct cthread *th,
                               const struct ayana_patch_table *pt, uint64_t shared_pending, uint32_t *late) {
  uint32_t pid = p->row.rpid;
  struct status_info si;
  read_status(pid, th->tid, &si);
  if (!si.ok) return AYANA_COLD_X_RUNNING;
  struct ayana_thread_slot *sl = (struct ayana_thread_slot *)malloc(sizeof(*sl));
  if (!sl || rd(pid, th->slot_meta, sl, sizeof(*sl)) != 0) { free(sl); return AYANA_COLD_X_RUNTIME; }
  uint32_t vfork = sl->thread.is_vfork_child, deferred = sl->sig.deferred_count, in_rt = sl->sig.in_runtime;
  free(sl);
  if (vfork != 0u) return AYANA_COLD_X_VFORK;
  int rr = cs->ops.regs(cs->ops.ud, pid, th->tid, &th->regs);
  if (rr != 0) return (rr == -EBUSY) ? AYANA_COLD_X_TRACED : AYANA_COLD_X_REGS;
  struct ayana_cold_live lv;
  memset(&lv, 0, sizeof(lv));
  lv.sp = th->regs.gpr[31];
  lv.pc = th->regs.gpr[32];
#if defined(__x86_64__)
  lv.x8 = th->regs.gpr[15]; /* orig_rax */
#else
  lv.x8 = th->regs.gpr[8];
#endif
  lv.in_runtime = in_rt;
  lv.gate_svc = p->src.gate_svc;
  lv.wait_svc = p->src.wait_svc;
  lv.win_base = AYANA_WINDOW_BASE_64;
  lv.win_size = AYANA_WINDOW_SIZE_64;
  if (rd(pid, th->slot_meta + AYANA_COLD_CAPTURE_OFF, &lv.cap, sizeof(lv.cap)) != 0) {
    return AYANA_COLD_X_RUNTIME;
  }
  uint32_t st = ayana_cold_classify(&lv, in_stub_block(pt, lv.pc));
  th->restarted = -1;
  if (st == AYANA_COLD_T_USER && lv.x8 == 128ULL) {
    uint32_t code[9];
    /* A direct call waiting for restart_syscall, which knows only this kernel. */
    if (rd(pid, lv.pc - 32ULL, code, sizeof(code)) != 0) return COLD_WAITING;
    if (code[8] == 0xd4000001u) {
      th->restarted = ayana_cold_restarted_nr(code, 8u, th->regs.gpr);
      if (th->restarted < 0) return COLD_WAITING;
    }
  }
  /* A child ended while its parent was held: saved, and sent again then. */
  if (((si.pending | shared_pending) & ~(1ULL << (SIGCHLD - 1))) != 0ULL || deferred != 0u) {
    *late = AYANA_COLD_X_SIGNAL;
    return COLD_WAITING;
  }
  if (st == 0u) return COLD_WAITING;
  th->settled = st;
  return AYANA_COLD_OK;
}

static uint32_t examine(struct keeper_cold *cs, struct cproc *p, uint32_t *late) {
  struct status_info si;
  p->settled = 0u;
  *late = AYANA_COLD_X_IN_RUNTIME;
  read_status(p->row.rpid, 0u, &si);
  if (!si.ok) return AYANA_COLD_X_RUNNING;
  uint32_t r = read_runtime(p);
  if (r != AYANA_COLD_OK) return r;
  r = find_threads(p);
  if (r != AYANA_COLD_OK) {
    if (r == COLD_WAITING) *late = AYANA_COLD_X_THREADS;
    return r;
  }
  struct ayana_patch_table *pt = read_patch_table(p);
  if (!pt) return AYANA_COLD_X_RUNTIME;
  int waiting = 0;
  for (uint32_t i = 0u; i < p->th_n; i++) {
    r = examine_thread(cs, p, &p->th[i], pt, si.shared, late);
    if (r == COLD_WAITING) waiting = 1;
    else if (r != AYANA_COLD_OK) break;
  }
  free(pt);
  if (r != AYANA_COLD_OK && r != COLD_WAITING) return r;
  if (waiting) return COLD_WAITING;
  p->sigchld = ((si.shared | si.pending) >> (SIGCHLD - 1)) & 1u;
  p->settled = 1u;
  return AYANA_COLD_OK;
}

static void park(struct cproc *p, int on) {
  uint64_t h = AYANA_HEADER_ADDR_64;
  if (on) {
    if (p->hdr.stop_state != 0ULL && !p->nudged) return; /* somebody else's */
    (void)wr64(p->row.rpid, h + offsetof(struct ayana_header_page, stop_state), 1ULL);
    (void)wr64(p->row.rpid, h + offsetof(struct ayana_header_page, dispatch_table), AYANA_DOORBELL_ADDR_64);
    p->nudged = 1u;
  } else if (p->nudged) {
    (void)wr64(p->row.rpid, h + offsetof(struct ayana_header_page, stop_state), 0ULL);
    p->nudged = 0u;
  }
}

/* Kernel parentage decides the tree. */
static void link_tree(struct keeper_cold *cs) {
  for (uint32_t i = 0u; i < cs->n; i++) {
    struct cproc *p = &cs->procs[i];
    p->parent = AYANA_COLD_NOBODY;
    for (uint32_t k = 0u; k < cs->n; k++) {
      if (k != i && cs->procs[k].row.rpid == p->krppid) { p->parent = k; break; }
    }
  }
  for (uint32_t i = 0u; i < cs->n; i++) {
    uint32_t t = i;
    for (uint32_t d = 0u; d < cs->n && cs->procs[t].parent != AYANA_COLD_NOBODY; d++) t = cs->procs[t].parent;
    cs->procs[i].tree = t;
  }
}

/* Has it still to get to a point worth saving? */
static int must_move(const struct cproc *p) {
  return p->reason == AYANA_COLD_OK && !p->settled && !p->was_stopped && p->state != 'Z' && p->state != 'X';
}

static int is_done(const struct cproc *p) { return p->done != 0u; }
static int not_caller(const struct cproc *p) { return !p->row.caller; }

static void judge(struct keeper_cold *cs, struct cproc *p, int last) {
  uint32_t late = 0u;
  if (p->state == 'Z' || p->state == 'X') return;
  uint32_t r = examine(cs, p, &late);
  if (r == COLD_WAITING) {
    if (last || p->was_stopped) p->reason = late;
  } else if (r != AYANA_COLD_OK) {
    p->reason = r;
  }
}

int keeper_cold_freeze(struct keeper_cold *cs) {
  return cs ? hold_all(cs, not_caller) : 0;
}

uint32_t keeper_cold_unsettled(struct keeper_cold *cs, pid_t *pids, uint64_t *starts, uint32_t cap) {
  uint32_t n = 0u;
  if (!cs) return 0u;
  for (uint32_t i = 0u; i < cs->n; i++) {
    struct cproc *p = &cs->procs[i];
    if (p->reason != AYANA_COLD_OK) continue;
    judge(cs, p, 0);
    if (!must_move(p) || n == cap) continue;
    pids[n] = (pid_t)p->row.rpid;
    starts[n++] = p->start;
  }
  return n;
}

int keeper_cold_settle(struct keeper_cold *cs) {
  int all = 1;
  if (!cs) return 0;
  for (int round = 0; round < COLD_SETTLE_ROUNDS; round++) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cs->n; i++) {
      struct cproc *p = &cs->procs[i];
      p->done = (uint32_t)must_move(p);
      if (p->done) { park(p, 1); n++; }
    }
    if (n == 0u) break;
    /* All at once: one of them may hold a lock of the runtime another needs. */
    for (uint32_t i = 0u; i < cs->n; i++) {
      if (cs->procs[i].done) cs->ops.unhold(cs->ops.ud, cs->procs[i].row.rpid);
    }
    usleep(1000u << (round < 6 ? round : 6));
    if (!hold_all(cs, is_done)) all = 0;
    /* All of them again: one that ran may have signalled one that stood. */
    for (uint32_t i = 0u; i < cs->n; i++) {
      if (cs->procs[i].reason == AYANA_COLD_OK) judge(cs, &cs->procs[i], round + 1 == COLD_SETTLE_ROUNDS);
    }
  }
  for (uint32_t i = 0u; i < cs->n; i++) cs->procs[i].done = 0u;
  return all;
}

int keeper_cold_release(struct keeper_cold *cs, int saved) {
  int parked = 0;
  if (!cs) return 0;
  for (uint32_t i = 0u; i < cs->n; i++) {
    struct cproc *p = &cs->procs[i];
    if (saved && p->settled && p->reason == AYANA_COLD_OK) {
      (void)wr64(p->row.rpid, AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, cold_word),
                 ((uint64_t)cs->gen << 32) | (uint64_t)p->row.vpid);
    }
    if (p->nudged) parked = 1;
    park(p, 0);
  }
  for (uint32_t i = 0u; i < cs->n; i++) {
    if (cs->procs[i].held) cs->ops.unhold(cs->ops.ud, cs->procs[i].row.rpid);
    cs->procs[i].held = 0u;
  }
  return parked;
}

static void drop_socks(struct keeper_cold *cs, uint32_t to) {
  while (cs->socks_n > to) free(cs->socks[--cs->socks_n].data);
}

void keeper_cold_end(struct keeper_cold *cs) {
  if (!cs) return;
  for (uint32_t i = 0u; i < cs->n; i++) free(cs->procs[i].th);
  free(cs->procs);
  free(cs->ofds);
  free(cs->pipes);
  drop_socks(cs, 0u);
  free(cs->socks);
  free(cs);
}

/* ---- Memory --------------------------------------------------------------- */

struct vma_in {
  uint64_t lo, hi, off, ino, dev, used_kb;
  uint32_t prot, vf, bad;
  int      shared;
  char     path[AYANA_COLD_MAX_PATH];
};

struct mem_ctx {
  struct cproc *p;
  struct ayana_patch_table *pt;
  struct vma_in *v;
  uint32_t n, cap;
  struct range *skip;
  uint32_t skip_n, skip_cap;
  uint32_t vmas;
  uint64_t pages, scanned, stored;
  struct ayana_cold_page *pg;
  uint64_t pg_cap;
  int pagemap;
  uint32_t ps;
  int out;
  uint64_t out_off, room;
  uint8_t *b1, *b2;
  /* Pages in a row, to pack each with the ones before it: win_n of them, the next one's address. */
  uint8_t *win;
  uint32_t win_n;
  uint64_t win_next;
  uint16_t table[AYANA_SNAP_TABLE];
};

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = ((const struct range *)a)->lo, y = ((const struct range *)b)->lo;
  return (x > y) - (x < y);
}

static int add_skip(struct mem_ctx *m, uint64_t lo, uint64_t hi) {
  struct range *nr = (struct range *)grow(m->skip, &m->skip_cap, m->skip_n + 1u, sizeof(*nr));
  if (!nr) return -ENOMEM;
  m->skip = nr;
  nr[m->skip_n].lo = lo;
  nr[m->skip_n++].hi = hi;
  return 0;
}

static void vm_flags(struct vma_in *v, char *s) {
  char *save = NULL;
  for (char *t = strtok_r(s, " \n", &save); t; t = strtok_r(NULL, " \n", &save)) {
    if (strcmp(t, "gd") == 0) v->vf |= AYANA_COLD_VF_GROWSDOWN;
    else if (strcmp(t, "nr") == 0) v->vf |= AYANA_COLD_VF_NORESERVE;
    else if (strcmp(t, "dc") == 0) v->vf |= AYANA_COLD_VF_DONTFORK;
    else if (strcmp(t, "wf") == 0) v->vf |= AYANA_COLD_VF_WIPEFORK;
    else if (strcmp(t, "dd") == 0) v->vf |= AYANA_COLD_VF_DONTDUMP;
    else if (strcmp(t, "hg") == 0) v->vf |= AYANA_COLD_VF_HUGEPAGE;
    else if (strcmp(t, "nh") == 0) v->vf |= AYANA_COLD_VF_NOHUGEPAGE;
    else if (strcmp(t, "bt") == 0) v->prot |= AYANA_COLD_PROT_BTI;
    else if (strcmp(t, "lo") == 0 || strcmp(t, "mt") == 0 || strcmp(t, "ht") == 0 ||
             strcmp(t, "io") == 0 || strcmp(t, "pf") == 0 || strcmp(t, "um") == 0 ||
             strcmp(t, "uw") == 0 || strcmp(t, "ss") == 0 || strcmp(t, "sl") == 0) {
      v->bad = 1u;
    }
  }
}

static uint32_t read_smaps(struct mem_ctx *m) {
  char path[64];
  char *line = NULL;
  size_t lcap = 0u;
  int flags_seen = 1;
  uint32_t rc = AYANA_COLD_OK;
  snprintf(path, sizeof(path), "/proc/%u/smaps", m->p->row.rpid);
  FILE *f = fopen(path, "re");
  if (!f) return AYANA_COLD_X_MAPS;
  struct vma_in *v = NULL;
  ssize_t ln;
  while ((ln = getline(&line, &lcap, f)) > 0) {
    unsigned long long lo, hi, off, ino;
    unsigned maj, min;
    char perms[8];
    int po = 0;
    if (line[ln - 1] == '\n') line[ln - 1] = '\0';
    if (sscanf(line, "%llx-%llx %7s %llx %x:%x %llu %n", &lo, &hi, perms, &off, &maj, &min, &ino, &po) >= 7) {
      if (!flags_seen) { rc = AYANA_COLD_X_MAPS; break; }
      flags_seen = 0;
      struct vma_in *nv = (struct vma_in *)grow(m->v, &m->cap, m->n + 1u, sizeof(*nv));
      if (!nv) { rc = AYANA_COLD_X_TOO_BIG; break; }
      m->v = nv;
      v = &nv[m->n++];
      memset(v, 0, offsetof(struct vma_in, path));
      v->path[0] = '\0';
      v->lo = lo; v->hi = hi; v->off = off; v->ino = ino;
      v->dev = (uint64_t)makedev(maj, min);
      v->prot = (perms[0] == 'r' ? 1u : 0u) | (perms[1] == 'w' ? 2u : 0u) | (perms[2] == 'x' ? 4u : 0u);
      v->shared = (perms[3] == 's');
      if (po > 0 && line[po]) {
        size_t pl = strlen(line + po);
        if (pl >= sizeof(v->path)) { rc = AYANA_COLD_X_MAPS; break; }
        memcpy(v->path, line + po, pl + 1u);
      }
    } else if (v && (strncmp(line, "Rss:", 4) == 0 || strncmp(line, "Swap:", 5) == 0)) {
      v->used_kb += strtoull(strchr(line, ':') + 1, NULL, 10);
    } else if (v && strncmp(line, "VmFlags:", 8) == 0) {
      vm_flags(v, line + 8);
      flags_seen = 1;
    }
  }
  if (ferror(f) || !flags_seen || m->n == 0u) rc = rc ? rc : AYANA_COLD_X_MAPS;
  free(line);
  fclose(f);
  return rc;
}

/* Is addr..+ps a page of a library that the runtime replaced by its patched
 * copy? Then the original file page is what the program should get back. */
static const struct ayana_patched_page *patched_page(const struct mem_ctx *m, uint64_t a) {
  uint32_t n = AYANA_PATCH_MAX_PAGES;
  for (uint32_t i = 0u; i < n; i++) {
    const struct ayana_patched_page *pp = &m->pt->pages[i];
    if (pp->in_use && pp->page_addr == a && pp->ino != 0ULL) return pp;
  }
  return NULL;
}

static const struct vma_in *vma_of_file(const struct mem_ctx *m, uint64_t dev, uint64_t ino) {
  for (uint32_t i = 0u; i < m->n; i++) {
    if (m->v[i].ino == ino && m->v[i].dev == dev && m->v[i].path[0] == '/') return &m->v[i];
  }
  return NULL;
}

static int hash_file(int fd, uint64_t off, uint64_t len, uint64_t *out) {
  static uint8_t b[AYANA_COLD_HASH_PIECE];
  uint64_t h = 0ULL;
  for (int more = 1; more && len > 0ULL;) {
    size_t got = 0u, room = len < sizeof(b) ? (size_t)len : sizeof(b);
    while (room > 0u && room <= sizeof(b) - got) {
      ssize_t n = pread(fd, b + got, room, (off_t)(off + got));
      if (n < 0) return -errno;
      if (n == 0) { more = 0; break; }
      got += (size_t)n;
      room -= (size_t)n;
    }
    h = ayana_cold_hash_more(h, b, (uint64_t)got);
    off += (uint64_t)got;
    len -= (uint64_t)got;
  }
  *out = h;
  return 0;
}

static uint32_t put_vma(struct keeper_cold *cs, struct mem_ctx *m, struct buf *b,
                        const struct vma_in *v, uint32_t kind, uint64_t lo, uint64_t hi,
                        uint64_t off, const struct vma_in *src) {
  struct ayana_cold_vma r;
  char vp[AYANA_COLD_MAX_PATH];
  size_t vl = 0u;
  memset(&r, 0, sizeof(r));
  r.start = lo; r.end = hi; r.prot = v->prot; r.kind = kind; r.flags = v->vf;
  if (kind == AYANA_COLD_VK_FILE) {
    struct stat st;
    if (v->shared) r.flags |= AYANA_COLD_VF_SHARED;
    if (stat(src->path, &st) != 0 || (uint64_t)st.st_ino != src->ino ||
        (uint64_t)st.st_dev != src->dev || !S_ISREG(st.st_mode)) {
      return AYANA_COLD_X_VMA_DELETED;
    }
    vl = to_virtual(cs, src->path, vp, sizeof(vp));
    if (vl == 0u) return AYANA_COLD_X_VMA_FOREIGN;
    r.offset = off;
    r.path_len = (uint32_t)vl;
    r.dev = (uint64_t)st.st_dev;
    r.ino = (uint64_t)st.st_ino;
    r.size = (uint64_t)st.st_size;
    r.ctime_sec = (uint64_t)st.st_ctim.tv_sec;
    r.ctime_nsec = (uint32_t)st.st_ctim.tv_nsec;
    if (v->shared && (v->prot & 2u)) {
      /* What is written there is in the file, but not always in its times. */
      int fd = open(src->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      int bad = fd < 0 || hash_file(fd, off, hi - lo, &r.ctime_sec) != 0;
      if (fd >= 0) close(fd);
      if (bad) return AYANA_COLD_X_VMA_SHARED;
      r.ctime_nsec = 0u;
      r.flags |= AYANA_COLD_VF_CONTENT;
    }
  }
  put(b, AYANA_COLD_R_VMA, 0u, &r, sizeof(r), vp, vl);
  m->vmas++;
  return AYANA_COLD_OK;
}

/* Undo the runtime's own branches in a page that is saved by content. */
static void unpatch(const struct mem_ctx *m, uint64_t a, uint8_t *pg) {
  for (uint32_t i = 0u; i < m->pt->site_count && i < AYANA_PATCH_MAX_SITES; i++) {
    const struct ayana_patch_site *s = &m->pt->sites[i];
    if (s->in_use && s->site_pc >= a && s->site_pc < a + m->ps) {
      memcpy(pg + (s->site_pc - a), &s->orig_insn, 4u);
    }
  }
}

static int read_page(uint32_t pid, uint64_t a, uint8_t *dst, uint32_t ps) {
  if (rd(pid, a, dst, ps) == 0) return 0;
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/mem", pid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -errno;
  ssize_t r = pread(fd, dst, ps, (off_t)a);
  close(fd);
  return r == (ssize_t)ps ? 0 : -EIO;
}

static uint32_t save_page(struct mem_ctx *m, uint64_t a, int anon, int code, int *ioerr) {
  struct ayana_cold_page r;
  memset(&r, 0, sizeof(r));
  r.vaddr = a;
  /* Right after the page before it, if there is still room there. */
  uint32_t back = (m->win_n != 0u && a == m->win_next && (m->win_n + 1u) * m->ps <= AYANA_SNAP_WINDOW) ? m->win_n : 0u;
  uint8_t *pg = m->win + back * m->ps;
  if (read_page(m->p->row.rpid, a, pg, m->ps) != 0) return AYANA_COLD_X_PAGES;
  if (code) unpatch(m, a, pg);
  if (anon && ayana_snap_page_is_zero(pg, m->ps)) { m->win_n = 0u; return AYANA_COLD_OK; }
  if (back == 0u) memset(m->table, 0, sizeof(m->table));
  uint32_t cl = ayana_snap_pack(m->win, back * m->ps, m->ps, m->b2, m->ps, m->table);
  const uint8_t *d = m->b2;
  r.kind = AYANA_PAGE_PACKED;
  r.back = (uint16_t)back;
  if (cl == 0u) { cl = m->ps; d = pg; r.kind = AYANA_PAGE_RAW; }
  m->win_n = back + 1u;
  m->win_next = a + m->ps;
  r.stored_len = cl;
  r.hash64 = ayana_snap_page_hash64(pg, m->ps);
  r.file_off = m->out_off;
  int w = (m->out_off + cl > m->room) ? -ENOSPC : write_all(m->out, d, cl);
  if (w != 0) { *ioerr = w; return AYANA_COLD_X_PAGES; }
  m->out_off += cl;
  m->stored += cl;
  if (m->stored > COLD_MAX_PAGE_BYTES) return AYANA_COLD_X_TOO_BIG;
  if (m->pages == m->pg_cap) {
    uint64_t nc = m->pg_cap ? m->pg_cap * 2u : 256u;
    struct ayana_cold_page *np = (struct ayana_cold_page *)realloc(m->pg, (size_t)nc * sizeof(*np));
    if (!np) return AYANA_COLD_X_TOO_BIG;
    m->pg = np;
    m->pg_cap = nc;
  }
  m->pg[m->pages++] = r;
  return AYANA_COLD_OK;
}

/* Pages of a private mapping that are its own: copied, swapped, or anonymous. */
static uint32_t save_range(struct mem_ctx *m, uint64_t lo, uint64_t hi, int anon, int code,
                           int *ioerr) {
  uint64_t e[512];
  m->win_n = 0u;
  for (uint64_t a = lo; a < hi;) {
    uint64_t n = (hi - a) / m->ps;
    if (n > 512u) n = 512u;
    m->scanned += n;
    if (m->scanned > COLD_MAX_SCAN_PAGES) return AYANA_COLD_X_TOO_BIG;
    ssize_t want = (ssize_t)(n * 8u);
    if (pread(m->pagemap, e, (size_t)want, (off_t)(a / m->ps * 8u)) != want) return AYANA_COLD_X_MAPS;
    for (uint64_t i = 0u; i < n; i++) {
      int present = (int)(e[i] >> 63), swapped = (int)((e[i] >> 62) & 1u), file = (int)((e[i] >> 61) & 1u);
      if (!(present && !file) && !swapped) continue;
      uint32_t r = save_page(m, a + i * m->ps, anon, code, ioerr);
      if (r != AYANA_COLD_OK) return r;
    }
    a += n * m->ps;
  }
  return AYANA_COLD_OK;
}

static int has_own_pages(struct mem_ctx *m, uint64_t lo, uint64_t hi) {
  uint64_t e;
  for (uint64_t a = lo; a < hi; a += m->ps) {
    if (pread(m->pagemap, &e, 8u, (off_t)(a / m->ps * 8u)) != 8) return 1;
    if (((e >> 63) && !((e >> 61) & 1u)) || ((e >> 62) & 1u)) return 1;
  }
  return 0;
}

/* The file and offset a page of code came from; the table keeps the offset of
 * the whole mapping, not of the page. */
static const struct vma_in *page_source(const struct mem_ctx *m, uint64_t a, uint64_t *off) {
  const struct ayana_patched_page *pp = patched_page(m, a);
  if (!pp || a < pp->vma_start || a >= pp->vma_end) return NULL;
  *off = pp->file_off + (a - pp->vma_start);
  return vma_of_file(m, (uint64_t)makedev(pp->dev_maj, pp->dev_min), pp->ino);
}

/* Without the runtime's branches these pages must be the file's to the byte,
 * or the program would come back to other code. */
static uint32_t same_as_file(struct mem_ctx *m, const struct vma_in *src, uint64_t lo, uint64_t hi,
                             uint64_t off) {
  uint32_t r = AYANA_COLD_OK;
  int fd = open(src->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return AYANA_COLD_X_VMA_DELETED;
  for (uint64_t a = lo; a < hi && r == AYANA_COLD_OK; a += m->ps) {
    memset(m->b2, 0, m->ps); /* beyond the end of the file */
    if (read_page(m->p->row.rpid, a, m->b1, m->ps) != 0 ||
        pread(fd, m->b2, m->ps, (off_t)(off + (a - lo))) <= 0) {
      r = AYANA_COLD_X_PAGES;
      break;
    }
    unpatch(m, a, m->b1);
    if (memcmp(m->b1, m->b2, m->ps) != 0) r = AYANA_COLD_X_PAGES;
  }
  close(fd);
  return r;
}

/* One stretch of a mapping after the runtime's own parts were cut out. */
static uint32_t save_piece(struct keeper_cold *cs, struct mem_ctx *m, struct buf *b,
                           const struct vma_in *v, uint64_t lo, uint64_t hi, int *ioerr) {
  uint32_t r;
  if (v->ino != 0ULL) {
    uint64_t off = v->off + (lo - v->lo);
    if (v->path[0] != '/') return AYANA_COLD_X_VMA_DELETED;
    size_t pl = strlen(v->path);
    /* Memory shared between processes has no file, only the name of one. */
    if (v->shared && pl > 10u && strcmp(v->path + pl - 10u, " (deleted)") == 0) return AYANA_COLD_X_VMA_SHARED;
    r = put_vma(cs, m, b, v, AYANA_COLD_VK_FILE, lo, hi, off, v);
    if (r != AYANA_COLD_OK || v->shared || v->used_kb == 0u) return r;
    /* Changed code would have to be told apart from the runtime's patches. */
    if ((v->prot & 6u) == 4u) return has_own_pages(m, lo, hi) ? AYANA_COLD_X_PAGES : AYANA_COLD_OK;
    return save_range(m, lo, hi, 0, 0, ioerr);
  }
  if (v->shared) return AYANA_COLD_X_VMA_SHARED;
  if (v->path[0] == '[' && strcmp(v->path, "[stack]") != 0 && strcmp(v->path, "[heap]") != 0 &&
      strncmp(v->path, "[anon:", 6) != 0) {
    return AYANA_COLD_X_VMA_FOREIGN;
  }
  if (v->path[0] == '/') return AYANA_COLD_X_VMA_DELETED;
  if ((v->prot & 4u) == 0u) {
    r = put_vma(cs, m, b, v, AYANA_COLD_VK_ANON, lo, hi, 0ULL, NULL);
    if (r != AYANA_COLD_OK || v->used_kb == 0u) return r;
    return save_range(m, lo, hi, 1, 0, ioerr);
  }
  /* Executable and anonymous: patched library pages, or a program's own code. */
  for (uint64_t a = lo; a < hi;) {
    uint64_t off = 0ULL, next = 0ULL;
    const struct vma_in *src = page_source(m, a, &off);
    uint64_t end = a + m->ps;
    while (end < hi && page_source(m, end, &next) == src && (!src || next == off + (end - a))) end += m->ps;
    r = put_vma(cs, m, b, v, src ? AYANA_COLD_VK_FILE : AYANA_COLD_VK_ANON, a, end, off, src);
    if (r == AYANA_COLD_OK) {
      r = src ? same_as_file(m, src, a, end, off) : save_range(m, a, end, 1, 1, ioerr);
    }
    if (r != AYANA_COLD_OK) return r;
    a = end;
  }
  return AYANA_COLD_OK;
}

static uint32_t save_memory(struct keeper_cold *cs, struct mem_ctx *m, struct buf *b, int *ioerr) {
  struct stat ss;
  uint32_t r = read_smaps(m);
  if (r != AYANA_COLD_OK) return r;
  int have_ss = cs->state_fd >= 0 && fstat(cs->state_fd, &ss) == 0;
  uint64_t image_end = m->p->src.image_end;
  if (image_end < AYANA_WINDOW_END_64 || image_end - AYANA_WINDOW_END_64 > AYANA_COLD_IMAGE_TAIL_MAX ||
      (image_end & (m->ps - 1ULL)) != 0ULL) {
    return AYANA_COLD_X_MAPS;
  }
  int err = add_skip(m, AYANA_WINDOW_BASE_64, image_end);
  for (uint32_t i = 0u; i < m->pt->block_count && i < AYANA_PATCH_MAX_BLOCKS; i++) {
    const struct ayana_patch_block *bl = &m->pt->blocks[i];
    if (bl->in_use) err |= add_skip(m, bl->block_base, bl->block_base + bl->block_size);
  }
  for (uint32_t i = 0u; i < m->n && have_ss; i++) {
    if (m->v[i].shared && m->v[i].ino == (uint64_t)ss.st_ino && m->v[i].dev == (uint64_t)ss.st_dev &&
        m->v[i].off == 0ULL) {
      err |= add_skip(m, m->v[i].lo, m->v[i].lo + AYANA_SHSTATE_MAX_SIZE);
    }
  }
  if (err) return AYANA_COLD_X_TOO_BIG;
  qsort(m->skip, m->skip_n, sizeof(*m->skip), cmp_u64);
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/pagemap", m->p->row.rpid);
  m->pagemap = open(path, O_RDONLY | O_CLOEXEC);
  if (m->pagemap < 0) return AYANA_COLD_X_MAPS;
  for (uint32_t i = 0u; i < m->n; i++) {
    struct vma_in *v = &m->v[i];
    if (strcmp(v->path, "[vsyscall]") == 0) continue;
    if (strncmp(v->path, "[vvar", 5) == 0 || strcmp(v->path, "[vdso]") == 0) {
      v->prot &= 7u;
      v->vf = 0u;
      r = put_vma(cs, m, b, v, AYANA_COLD_VK_VDSO, v->lo, v->hi, 0ULL, NULL);
      if (r != AYANA_COLD_OK) return r;
      continue;
    }
    uint64_t lo = v->lo;
    for (uint32_t k = 0u; k <= m->skip_n && lo < v->hi; k++) {
      uint64_t a = (k < m->skip_n) ? m->skip[k].lo : v->hi;
      uint64_t z = (k < m->skip_n) ? m->skip[k].hi : v->hi;
      if (a > v->hi) a = v->hi;
      if (a > lo) {
        if (v->bad) return AYANA_COLD_X_VMA_FLAGS;
        r = save_piece(cs, m, b, v, lo, a, ioerr);
        if (r != AYANA_COLD_OK) return r;
      }
      if (z > lo) lo = z;
    }
  }
  return AYANA_COLD_OK;
}

/* ---- Descriptors ---------------------------------------------------------- */

struct fdinfo { uint64_t pos; uint32_t flags; int locked, ok; };

/* *text, if asked for, gets everything the kernel says, to be freed. */
static void read_fdinfo(uint32_t pid, int fd, struct fdinfo *fi, char **text) {
  char path[64];
  memset(fi, 0, sizeof(*fi));
  if (text) *text = NULL;
  snprintf(path, sizeof(path), "/proc/%u/fdinfo/%d", pid, fd);
  char *b = slurp_all(path);
  if (!b) return;
  int have = 0;
  for (const char *l = b; l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
    if (strncmp(l, "pos:", 4) == 0) { fi->pos = strtoull(l + 4, NULL, 10); have |= 1; }
    else if (strncmp(l, "flags:", 6) == 0) { fi->flags = (uint32_t)strtoul(l + 6, NULL, 8); have |= 2; }
    else if (strncmp(l, "lock:", 5) == 0) fi->locked = 1;
    else if (have == 3) break;
  }
  if (!fi->locked && strstr(b, "\nlock:")) fi->locked = 1;
  fi->ok = (have == 3);
  if (text) *text = b;
  else free(b);
}

/* The number after "name" at the start of a line. */
static int info_num(const char *text, const char *name, int base, uint64_t *out) {
  size_t n = strlen(name);
  for (const char *l = text; l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
    if (strncmp(l, name, n) != 0) continue;
    *out = strtoull(l + n, NULL, base);
    return 1;
  }
  return 0;
}

static int get_fd(uint32_t pid, int fd) {
  if (!g_can_getfd) return -1;
  int pf = (int)syscall(__NR_pidfd_open, (int)pid, 0);
  if (pf < 0) return -1;
  int d = (int)syscall(__NR_pidfd_getfd, pf, fd, 0);
  close(pf);
  return d;
}

/* Do two descriptors share one open file? 1, 0, or -1 when it cannot be told.
 * Both processes stand still, so a status flag flipped through one of them and
 * looked at through the other cannot be anybody else's doing. */
static int same_ofd(const struct ofd_rep *a, uint32_t pid, int fd) {
  if (a->rpid == pid && a->fd == fd) return 1;
  int d = get_fd(pid, fd);
  if (d < 0) return -1;
  int res = -1;
  int fl = fcntl(d, F_GETFL);
  if (fl >= 0 && fcntl(d, F_SETFL, fl ^ O_NONBLOCK) == 0) {
    struct fdinfo fi;
    read_fdinfo(a->rpid, a->fd, &fi, NULL);
    if (fi.ok) res = (((fi.flags ^ (uint32_t)fl) & O_NONBLOCK) != 0u) ? 1 : 0;
    if (fcntl(d, F_SETFL, fl) != 0) res = -1;
  }
  close(d);
  return res;
}

static uint32_t assign_ofd(struct keeper_cold *cs, struct ayana_cold_fd *f, uint32_t pid) {
  for (uint32_t i = 0u; i < cs->ofds_n; i++) {
    const struct ofd_rep *o = &cs->ofds[i];
    if (o->ino != f->ino || o->dev != f->dev || o->kind != f->kind ||
        o->flags != f->oflags || o->pos != f->pos) {
      continue;
    }
    int s = same_ofd(o, pid, f->fd);
    /* Files have positions that matter, and counters a count; the others are the same either way. */
    if (s < 0 && (f->kind == AYANA_COLD_FK_FILE || f->kind == AYANA_COLD_FK_EPOLL ||
                  f->kind == AYANA_COLD_FK_TIMERFD)) {
      return AYANA_COLD_X_FD_SHARING;
    }
    if (s != 0) { f->ofd = o->id; return AYANA_COLD_OK; }
  }
  struct ofd_rep *no = (struct ofd_rep *)grow(cs->ofds, &cs->ofds_cap, cs->ofds_n + 1u, sizeof(*no));
  if (!no) return AYANA_COLD_X_TOO_BIG;
  cs->ofds = no;
  struct ofd_rep *o = &no[cs->ofds_n++];
  o->dev = f->dev; o->ino = f->ino; o->pos = f->pos;
  o->flags = f->oflags; o->kind = f->kind; o->id = cs->next_ofd++;
  o->rpid = pid; o->fd = f->fd;
  f->ofd = o->id;
  return AYANA_COLD_OK;
}

static int is_tty_dev(uint64_t d) {
  unsigned mj = major((dev_t)d), mn = minor((dev_t)d);
  return (mj >= 136u && mj <= 143u) || (mj == 4u) || (mj == 5u && mn == 1u) || mj == 204u || mj == 229u;
}

static const char *plain_device(uint64_t d) {
  if (d == (uint64_t)makedev(1, 3)) return "/dev/null";
  if (d == (uint64_t)makedev(1, 5)) return "/dev/zero";
  if (d == (uint64_t)makedev(1, 7)) return "/dev/full";
  if (d == (uint64_t)makedev(1, 8)) return "/dev/random";
  if (d == (uint64_t)makedev(1, 9)) return "/dev/urandom";
  if (d == (uint64_t)makedev(5, 0)) return "/dev/tty";
  return NULL;
}

/* Is the other end of this pipe held by nobody, or by somebody of ours? */
static uint32_t check_pipe(struct keeper_cold *cs, uint32_t pid, const struct ayana_cold_fd *f) {
  char lp[64], other_link[64], targ[64];
  int want_w = (f->kind == AYANA_COLD_FK_PIPE_R);
  snprintf(lp, sizeof(lp), "/proc/%u/fd/%d", pid, f->fd);
  int d = open(lp, (want_w ? O_RDONLY : O_WRONLY) | O_NONBLOCK | O_CLOEXEC);
  if (d < 0) return AYANA_COLD_X_FD_PIPE;
  struct pollfd pf = { d, want_w ? POLLIN : POLLOUT, 0 };
  (void)poll(&pf, 1, 0);
  close(d);
  if (pf.revents & (want_w ? POLLHUP : POLLERR)) return AYANA_COLD_OK;
  snprintf(other_link, sizeof(other_link), "pipe:[%llu]", (unsigned long long)f->ino);
  for (uint32_t i = 0u; i < cs->n; i++) {
    char dir[64];
    snprintf(dir, sizeof(dir), "/proc/%u/fd", cs->procs[i].row.rpid);
    DIR *dd = opendir(dir);
    if (!dd) continue;
    struct dirent *de;
    int hit = 0;
    while (!hit && (de = readdir(dd)) != NULL) {
      if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
      ssize_t n = readlinkat(dirfd(dd), de->d_name, targ, sizeof(targ) - 1u);
      if (n <= 0) continue;
      targ[n] = '\0';
      if (strcmp(targ, other_link) != 0) continue;
      struct fdinfo fi;
      read_fdinfo(cs->procs[i].row.rpid, atoi(de->d_name), &fi, NULL);
      uint32_t acc = fi.flags & O_ACCMODE;
      hit = fi.ok && (acc == O_RDWR || acc == (uint32_t)(want_w ? O_WRONLY : O_RDONLY));
    }
    closedir(dd);
    if (hit) return AYANA_COLD_OK;
  }
  return AYANA_COLD_X_FD_PIPE;
}

static int cmp_int(const void *a, const void *b) {
  int x = *(const int *)a, y = *(const int *)b;
  return (x > y) - (x < y);
}

static int *list_fds(uint32_t pid, uint64_t floor_fd, uint32_t *out_n, int *err) {
  char dir[64];
  int *v = NULL;
  uint32_t n = 0u, cap = 0u;
  *err = 1;
  snprintf(dir, sizeof(dir), "/proc/%u/fd", pid);
  DIR *d = opendir(dir);
  if (!d) return NULL;
  struct dirent *de;
  *err = 0;
  while ((de = readdir(d)) != NULL) {
    if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
    int fd = atoi(de->d_name);
    if ((uint64_t)fd >= floor_fd) continue; /* the runtime's own */
    int *nv = (n < COLD_MAX_FDS) ? (int *)grow(v, &cap, n + 1u, sizeof(*nv)) : NULL;
    if (!nv) { *err = 1; break; }
    v = nv;
    v[n++] = fd;
  }
  closedir(d);
  if (n) qsort(v, n, sizeof(*v), cmp_int);
  *out_n = n;
  return v;
}

/* What an epoll set watches. The kernel names the descriptor each file had when
 * it was added; that number must still stand for the same file, because this is
 * how it is added again. */
static uint32_t read_watches(uint32_t pid, uint64_t floor_fd, const char *text, void **out, size_t *len) {
  struct ayana_cold_watch *v = NULL;
  uint32_t n = 0u, cap = 0u, r = AYANA_COLD_OK;
  for (const char *l = strstr(text, "tfd:"); l && r == AYANA_COLD_OK; l = strstr(l + 1, "\ntfd:")) {
    int tfd = -1;
    unsigned events = 0u;
    unsigned long long data = 0ULL, ino = 0ULL;
    char lp[64];
    struct stat st;
    if (*l == '\n') l++;
    if (sscanf(l, "tfd: %d events: %x data: %llx pos:%*d ino:%llx", &tfd, &events, &data, &ino) != 4 ||
        tfd < 0) {
      r = AYANA_COLD_X_FD_READ;
      break;
    }
    snprintf(lp, sizeof(lp), "/proc/%u/fd/%d", pid, tfd);
    if ((uint64_t)tfd >= floor_fd || stat(lp, &st) != 0 || (uint64_t)st.st_ino != ino) {
      r = AYANA_COLD_X_FD_WATCH;
      break;
    }
    struct ayana_cold_watch *nv = (struct ayana_cold_watch *)grow(v, &cap, n + 1u, sizeof(*nv));
    if (!nv) { r = AYANA_COLD_X_TOO_BIG; break; }
    v = nv;
    v[n].fd = tfd;
    v[n].events = events;
    v[n++].data = data;
  }
  if (r != AYANA_COLD_OK) { free(v); v = NULL; n = 0u; }
  *out = v;
  *len = (size_t)n * sizeof(*v);
  return r;
}

static uint64_t pair_ns(const char *text, const char *name) {
  unsigned long long s = 0ULL, ns = 0ULL;
  const char *l = strstr(text, name);
  if (!l || sscanf(l + strlen(name), " (%llu, %llu)", &s, &ns) != 2) return 0ULL;
  return s * 1000000000ULL + ns;
}

/* Does it count down by one? Older kernels do not say, but show it: a read gives
 * 1 however much there is. Everybody stands still, and the count is put back. */
static int is_semaphore(uint32_t pid, int fd, const char *text, uint64_t count) {
  uint64_t v = 0ULL;
  if (info_num(text, "eventfd-semaphore:", 10, &v)) return v != 0ULL;
  int d = get_fd(pid, fd), res = 0;
  if (d < 0) return 0; /* hardly anybody asks for one */
  int fl = fcntl(d, F_GETFL);
  uint64_t add = 2ULL, got = 0ULL, left = 0ULL;
  if (fl >= 0 && (fl & O_NONBLOCK) == 0) (void)fcntl(d, F_SETFL, fl | O_NONBLOCK);
  if (count >= 2ULL || write(d, &add, sizeof(add)) == (ssize_t)sizeof(add)) {
    uint64_t have = (count >= 2ULL) ? count : count + 2ULL;
    if (read(d, &got, sizeof(got)) == (ssize_t)sizeof(got)) {
      res = (got == 1ULL);
      left = have - got;
    }
    while (left < count && write(d, &(uint64_t){ count - left }, 8u) == 8) left = count;
    while (left > count && read(d, &got, sizeof(got)) == (ssize_t)sizeof(got)) left -= got;
  }
  if (fl >= 0 && (fl & O_NONBLOCK) == 0) (void)fcntl(d, F_SETFL, fl);
  close(d);
  return res;
}

static int cmp_note(const void *a, const void *b) {
  const struct ayana_cold_note *x = *(struct ayana_cold_note *const *)a, *y = *(struct ayana_cold_note *const *)b;
  return (x->wd > y->wd) - (x->wd < y->wd);
}

/* The watches of an inotify descriptor. The kernel tells the file of each; its path is what the
 * runtime noted, if that still leads there. One without a path is lost, not the program. */
static uint32_t read_notes(struct keeper_cold *cs, const struct cproc *p, int fd, const char *text,
                           void **out, size_t *len) {
  uint32_t pid = p->row.rpid, n = 0u, cap = 0u, r = AYANA_COLD_OK;
  uint64_t at = 0ULL;
  struct ayana_cold_note **v = NULL;
  struct ayana_note_slot *slots = NULL;
  if (p->src.notes_addr != 0ULL && rd(pid, p->src.notes_addr, &at, 8u) == 0 && at != 0ULL) {
    slots = (struct ayana_note_slot *)malloc(sizeof(*slots) * AYANA_NOTES_MAX);
    if (slots && rd(pid, at, slots, sizeof(*slots) * AYANA_NOTES_MAX) != 0) { free(slots); slots = NULL; }
  }
  *len = 0u;
  for (const char *l = strstr(text, "inotify wd:"); l && r == AYANA_COLD_OK; l = strstr(l + 1, "\ninotify wd:")) {
    unsigned wd = 0u, dev = 0u, mask = 0u;
    unsigned long long ino = 0ULL;
    if (*l == '\n') l++;
    if (sscanf(l, "inotify wd:%x ino:%llx sdev:%x mask:%x", &wd, &ino, &dev, &mask) != 4) { r = AYANA_COLD_X_FD_READ; break; }
    if (wd == 0u || wd > AYANA_COLD_NOTE_LAST_WD) continue;
    const char *path = NULL;
    /* Its own slot first; one noted under another number of the same descriptor after that. */
    for (uint32_t i = 0u; slots && !path && i <= AYANA_NOTES_MAX; i++) {
      struct ayana_note_slot *s = &slots[i == 0u ? ayana_note_index(fd, (int32_t)wd) : i - 1u];
      char real[AYANA_COLD_MAX_PATH];
      struct stat st;
      if (s->wd != (int32_t)wd || (i == 0u && s->fd != fd)) continue;
      s->path[sizeof(s->path) - 1u] = '\0';
      snprintf(real, sizeof(real), "%s%s", cs->root, s->path);
      if (stat(real, &st) == 0 && (uint64_t)st.st_ino == ino && st.st_dev == makedev(dev >> 20, dev & 0xfffffu)) path = s->path;
    }
    size_t pl = path ? strlen(path) : 0u;
    struct ayana_cold_note **nv = (struct ayana_cold_note **)grow(v, &cap, n + 1u, sizeof(*nv));
    if (nv) v = nv;
    struct ayana_cold_note *one = nv ? (struct ayana_cold_note *)malloc(sizeof(*one) + pl) : NULL;
    if (!one) { r = AYANA_COLD_X_TOO_BIG; break; }
    *one = (struct ayana_cold_note){ (int32_t)wd, mask, (uint32_t)pl };
    if (pl != 0u) memcpy(one + 1, path, pl);
    v[n++] = one;
    *len += sizeof(*one) + pl;
  }
  if (r == AYANA_COLD_OK && n != 0u) {
    qsort(v, n, sizeof(*v), cmp_note);
    char *o = (char *)malloc(*len);
    if (!o) r = AYANA_COLD_X_TOO_BIG;
    *out = o;
    for (uint32_t i = 0u; o && i < n; i++) {
      size_t one = sizeof(**v) + v[i]->path_len;
      memcpy(o, v[i], one);
      o += one;
    }
  }
  if (r != AYANA_COLD_OK) *len = 0u;
  for (uint32_t i = 0u; i < n; i++) free(v[i]);
  free(v);
  free(slots);
  return r;
}

/* Descriptors that are no file: what they are is in the text of the kernel. */
static uint32_t save_special(struct keeper_cold *cs, const struct cproc *p, uint64_t floor_fd, const char *targ,
                             const char *text, struct ayana_cold_fd *f, void **extra, size_t *len) {
  uint64_t v = 0ULL;
  uint32_t pid = p->row.rpid;
  if (strcmp(targ, "anon_inode:inotify") == 0) {
    f->kind = AYANA_COLD_FK_INOTIFY;
    return read_notes(cs, p, f->fd, text, extra, len);
  }
  if (strcmp(targ, "anon_inode:[eventpoll]") == 0) {
    f->kind = AYANA_COLD_FK_EPOLL;
    return read_watches(pid, floor_fd, text, extra, len);
  }
  if (strcmp(targ, "anon_inode:[eventfd]") == 0) {
    f->kind = AYANA_COLD_FK_EVENTFD;
    if (!info_num(text, "eventfd-count:", 16, &f->pos)) return AYANA_COLD_X_FD_READ;
    if (info_num(text, "eventfd-id:", 10, &v)) f->ino = v | (1ULL << 32);
    f->size = (uint64_t)is_semaphore(pid, f->fd, text, f->pos);
    return AYANA_COLD_OK;
  }
  if (strcmp(targ, "anon_inode:[timerfd]") == 0) {
    struct ayana_cold_timer *t = (struct ayana_cold_timer *)calloc(1, sizeof(*t));
    if (!t) return AYANA_COLD_X_TOO_BIG;
    f->kind = AYANA_COLD_FK_TIMERFD;
    *extra = t;
    *len = sizeof(*t);
    if (!info_num(text, "clockid:", 10, &v)) return AYANA_COLD_X_FD_READ;
    t->clockid = (uint32_t)v;
    if (info_num(text, "ticks:", 10, &v)) t->expired = (v != 0ULL);
    t->left_ns = pair_ns(text, "it_value:");
    t->interval_ns = pair_ns(text, "it_interval:");
    return AYANA_COLD_OK;
  }
  if (strcmp(targ, "anon_inode:[signalfd]") == 0) {
    f->kind = AYANA_COLD_FK_SIGNALFD;
    return info_num(text, "sigmask:", 16, &f->pos) ? AYANA_COLD_OK : AYANA_COLD_X_FD_READ;
  }
  if (strcmp(targ, "anon_inode:[pidfd]") == 0 || strncmp(targ, "pidfd:[", 7) == 0) {
    f->kind = AYANA_COLD_FK_PIDFD;
    if (!info_num(text, "Pid:", 10, &v)) return AYANA_COLD_X_FD_READ;
    for (uint32_t i = 0u; i < cs->n; i++) {
      if ((uint64_t)cs->procs[i].row.rpid == v) f->pos = cs->procs[i].row.vpid;
    }
    /* Not one of the container's, and not gone either. */
    if (f->pos == 0ULL && (int32_t)v > 0) return AYANA_COLD_X_FD_FOREIGN;
    return AYANA_COLD_OK;
  }
  return AYANA_COLD_X_FD_ANON;
}

/* What a socket got from the other end of its pair and nobody has read yet. 0, or
 * -1 when it is more than bytes: descriptors on their way. */
static int unread_data(int d, struct ayana_cold_sock *k, uint8_t **out) {
  size_t cap = 65536u, n = 0u, head = (k->type == SOCK_STREAM) ? 0u : 4u;
  uint8_t *b = NULL;
  int old_off = -1, off = 0, left = 0, rc = 0;
  socklen_t ol = sizeof(old_off);
  if (head == 0u && (ioctl(d, FIONREAD, &left) != 0 || left < 0)) return -1;
  if (head == 0u && left == 0) return 0;
  if (head == 0u) cap = (size_t)left;
  if (head != 0u && (getsockopt(d, SOL_SOCKET, SO_PEEK_OFF, &old_off, &ol) != 0 ||
                     setsockopt(d, SOL_SOCKET, SO_PEEK_OFF, &off, sizeof(off)) != 0)) {
    return -1;
  }
  for (;;) {
    char ctl[512];
    if (cap > AYANA_COLD_MAX_PIPE || !(b = (uint8_t *)realloc(b, cap))) { rc = -1; break; }
    struct iovec io = { b + n + head, cap - n - head };
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl) };
    ssize_t r = recvmsg(d, &mh, MSG_PEEK | MSG_DONTWAIT | MSG_TRUNC | MSG_CMSG_CLOEXEC);
    if (r < 0) { if (errno != EAGAIN) rc = -1; break; }
    if (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) rc = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
      for (size_t i = 0u; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
        int fd;
        memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
        close(fd);
      }
      rc = -1;
    }
    if (head == 0u) { if (r != (ssize_t)left) rc = -1; n = (size_t)r; break; }
    if (rc != 0 || (r == 0 && k->shut != 0u)) break; /* the end, not an empty message */
    memcpy(b + n, &(uint32_t){ (uint32_t)r }, 4u);
    n += 4u + (size_t)r;
    if (cap - n < 262144u + head) cap += 524288u;
  }
  if (head != 0u) (void)setsockopt(d, SOL_SOCKET, SO_PEEK_OFF, &old_off, sizeof(old_off));
  if (rc != 0) { free(b); return rc; }
  k->data_len = (uint32_t)n;
  *out = b;
  return 0;
}

static uint32_t sock_name(struct keeper_cold *cs, int d, int peer, uint32_t proto, uint8_t *out) {
  uint8_t sa[AYANA_COLD_SOCK_NAME + 8u];
  socklen_t l = sizeof(sa);
  memset(sa, 0, sizeof(sa));
  if ((peer ? getpeername(d, (struct sockaddr *)(void *)sa, &l) : getsockname(d, (struct sockaddr *)(void *)sa, &l)) != 0 ||
      l <= 2u || l > AYANA_COLD_SOCK_NAME) {
    return 0u;
  }
  uint16_t fam;
  memcpy(&fam, sa, 2u);
  uint32_t n = (uint32_t)l;
  if (fam == AF_UNIX && sa[2] != 0u) {
    char vp[AYANA_COLD_MAX_PATH];
    size_t vl = to_virtual(cs, (const char *)sa + 2, vp, sizeof(vp));
    if (vl == 0u || vl + 3u > AYANA_COLD_SOCK_NAME) return ~0u;
    memset(sa + 2, 0, sizeof(sa) - 2u);
    memcpy(sa + 2, vp, vl);
    n = (uint32_t)vl + 3u;
  } else if (cs->ops.name) {
    n = cs->ops.name(cs->ops.ud, proto, sa, n, AYANA_COLD_SOCK_NAME);
  }
  memcpy(out, sa, AYANA_COLD_SOCK_NAME);
  return n;
}

static uint32_t look_at_sock(struct keeper_cold *cs, int d, struct ayana_cold_sock *k, uint8_t **data) {
  static const int opts[][2] = AYANA_COLD_SOCK_OPTS;
  int v[3] = { 0, 0, 0 };
  static const int names[3] = { SO_DOMAIN, SO_TYPE, SO_PROTOCOL };
  for (int i = 0; i < 3; i++) {
    socklen_t l = sizeof(int);
    if (getsockopt(d, SOL_SOCKET, names[i], &v[i], &l) != 0) return AYANA_COLD_X_FD_SOCKET;
  }
  k->family = (uint32_t)v[0]; k->type = (uint32_t)v[1]; k->proto = (uint32_t)v[2];
  if (v[0] != AF_UNIX && v[0] != AF_INET && v[0] != AF_INET6 && v[0] != AF_NETLINK) return AYANA_COLD_X_FD_SOCKET;
  for (uint32_t i = 0u; i < sizeof(opts) / sizeof(opts[0]); i++) {
    int o = 0;
    socklen_t l = sizeof(o);
    int inet = opts[i][0] != SOL_SOCKET;
    if (inet && v[0] != AF_INET && v[0] != AF_INET6) continue;
    if (getsockopt(d, opts[i][0], opts[i][1], &o, &l) == 0 && o != 0) k->opts |= 1u << i;
  }
  socklen_t l = sizeof(int);
  (void)getsockopt(d, SOL_SOCKET, SO_SNDBUF, &k->sndbuf, &l);
  l = sizeof(int);
  (void)getsockopt(d, SOL_SOCKET, SO_RCVBUF, &k->rcvbuf, &l);
  l = sizeof(k->rcvtimeo);
  (void)getsockopt(d, SOL_SOCKET, SO_RCVTIMEO, k->rcvtimeo, &l);
  l = sizeof(k->sndtimeo);
  (void)getsockopt(d, SOL_SOCKET, SO_SNDTIMEO, k->sndtimeo, &l);
  k->local_len = sock_name(cs, d, 0, k->proto, k->local);
  k->peer_len = sock_name(cs, d, 1, k->proto, k->peer);
  uint64_t label = 0ULL;
  l = sizeof(label);
  if (getsockopt(d, SOL_SOCKET, AYANA_COLD_LABEL_OPT, &label, &l) != 0 || l != sizeof(label)) label = 0ULL;
  if ((label >> 48) == AYANA_NET_LABEL_MAGIC) k->label = label;
  int listens = 0;
  l = sizeof(listens);
  (void)getsockopt(d, SOL_SOCKET, SO_ACCEPTCONN, &listens, &l);
  if (listens) {
    k->role = AYANA_COLD_SR_LISTEN;
    k->peer_len = 0u;
    k->backlog = 128u;
    uint32_t ti[26];
    l = sizeof(ti);
    /* Of a listening socket this field is the length of its queue. */
    if (v[0] != AF_UNIX && getsockopt(d, 6 /* TCP */, 11 /* TCP_INFO */, ti, &l) == 0 && l >= 32u) k->backlog = ti[7];
    return (k->local_len == 0u || k->local_len == ~0u) ? AYANA_COLD_X_FD_SOCKET : AYANA_COLD_OK;
  }
  struct pollfd pf = { d, POLLIN | POLLRDHUP, 0 };
  (void)poll(&pf, 1, 0);
  k->shut = (pf.revents & POLLHUP) ? 2u : (pf.revents & POLLRDHUP) ? 1u : 0u;
  if (v[0] == AF_UNIX) {
    if ((label >> 48) == AYANA_COLD_LABEL_MAGIC) {
      k->role = AYANA_COLD_SR_PAIR;
      k->label = label;
      k->local_len = k->peer_len = 0u;
      return (unread_data(d, k, data) == 0) ? AYANA_COLD_OK : AYANA_COLD_X_FD_SOCKET;
    }
    struct ucred uc;
    l = sizeof(uc);
    /* Connected ones have a peer even if that has no name. */
    int joined = k->peer_len != 0u || (v[1] != SOCK_DGRAM && getsockopt(d, SOL_SOCKET, SO_PEERCRED, &uc, &l) == 0 && uc.pid > 0);
    k->role = (v[1] != SOCK_DGRAM && joined) ? AYANA_COLD_SR_LOST : AYANA_COLD_SR_FREE;
  } else if (v[1] == SOCK_STREAM) {
    uint8_t ti[104];
    l = sizeof(ti);
    if (getsockopt(d, 6, 11, ti, &l) != 0) return AYANA_COLD_X_FD_SOCKET;
    k->role = (ti[0] == 7u /* CLOSE */) ? AYANA_COLD_SR_FREE : AYANA_COLD_SR_LOST;
  } else {
    k->role = AYANA_COLD_SR_FREE;
  }
  if (k->role == AYANA_COLD_SR_LOST) k->local_len = k->peer_len = 0u;
  return (k->local_len == ~0u || k->peer_len == ~0u) ? AYANA_COLD_X_FD_SOCKET : AYANA_COLD_OK;
}

static uint32_t save_sock(struct keeper_cold *cs, uint32_t pid, int fd, uint64_t ino) {
  for (uint32_t i = 0u; i < cs->socks_n; i++) if (cs->socks[i].s.ino == ino) return AYANA_COLD_OK;
  struct sock_in *ns = (struct sock_in *)grow(cs->socks, &cs->socks_cap, cs->socks_n + 1u, sizeof(*ns));
  if (!ns) return AYANA_COLD_X_TOO_BIG;
  cs->socks = ns;
  ns += cs->socks_n;
  memset(ns, 0, sizeof(*ns));
  ns->s.ino = ino;
  int d = get_fd(pid, fd);
  if (d < 0) return AYANA_COLD_X_FD_SOCKET;
  uint32_t r = look_at_sock(cs, d, &ns->s, &ns->data);
  close(d);
  if (r == AYANA_COLD_OK) cs->socks_n++;
  return r;
}

/* "lock:  1: POSIX  ADVISORY  READ 1234 08:02:77 100 109" (or EOF at the end). */
static uint32_t save_locks(uint32_t pid, int fd, const char *text, struct buf *b) {
  for (const char *l = strstr(text, "\nlock:"); l; l = strstr(l + 1, "\nlock:")) {
    struct ayana_cold_lock k;
    char kind[16], how[16], what[16], to[32];
    int owner = 0;
    unsigned long long from = 0ULL;
    memset(&k, 0, sizeof(k));
    if (sscanf(l, "\nlock: %*d: %15s %15s %15s %d %*s %llu %31s", kind, how, what, &owner, &from, to) != 6 ||
        strcmp(how, "ADVISORY") != 0) {
      return AYANA_COLD_X_FD_LOCK;
    }
    if (strcmp(kind, "POSIX") == 0) k.kind = AYANA_COLD_LK_POSIX;
    else if (strcmp(kind, "OFDLCK") == 0) k.kind = AYANA_COLD_LK_OFD;
    else if (strcmp(kind, "FLOCK") == 0) k.kind = AYANA_COLD_LK_FLOCK;
    else return AYANA_COLD_X_FD_LOCK;
    if (k.kind == AYANA_COLD_LK_POSIX && (uint32_t)owner != pid) continue; /* of the one it was forked from */
    k.fd = fd;
    k.write = (strcmp(what, "WRITE") == 0) ? 1u : 0u;
    k.start = from;
    k.len = (strcmp(to, "EOF") == 0) ? 0ULL : strtoull(to, NULL, 10) - from + 1ULL;
    put(b, AYANA_COLD_R_LOCK, 0u, &k, sizeof(k), NULL, 0u);
  }
  return AYANA_COLD_OK;
}

static uint32_t save_one_fd(struct keeper_cold *cs, struct cproc *p, int fd, uint64_t floor_fd, struct buf *b,
                            struct buf *locks) {
  char lp[64], targ[AYANA_COLD_MAX_PATH], vp[AYANA_COLD_MAX_PATH];
  struct stat st, st2;
  struct fdinfo fi;
  struct ayana_cold_fd f;
  size_t vl = 0u;
  memset(&f, 0, sizeof(f));
  snprintf(lp, sizeof(lp), "/proc/%u/fd/%d", p->row.rpid, fd);
  ssize_t n = readlink(lp, targ, sizeof(targ) - 1u);
  read_fdinfo(p->row.rpid, fd, &fi, NULL);
  if (n <= 0 || stat(lp, &st) != 0 || !fi.ok) return AYANA_COLD_X_FD_READ;
  targ[n] = '\0';
  if (fi.locked) {
    char *text = NULL;
    read_fdinfo(p->row.rpid, fd, &fi, &text);
    uint32_t lr = text ? save_locks(p->row.rpid, fd, text, locks) : AYANA_COLD_X_FD_READ;
    free(text);
    if (lr != AYANA_COLD_OK) return lr;
  }
  if (fi.flags & O_ASYNC) return AYANA_COLD_X_FD_ANON;
  f.fd = fd;
  f.cloexec = (fi.flags & O_CLOEXEC) ? 1u : 0u;
  f.oflags = fi.flags & ~(uint32_t)O_CLOEXEC;
  f.dev = (uint64_t)st.st_dev;
  f.ino = (uint64_t)st.st_ino;
  f.mode = st.st_mode;
  int special = strncmp(targ, "anon_inode:", 11) == 0 || strncmp(targ, "pidfd:[", 7) == 0;
  if (!special && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
    f.kind = AYANA_COLD_FK_FILE;
    f.pos = fi.pos;
    f.size = (uint64_t)st.st_size;
    f.ctime_sec = (uint64_t)st.st_ctim.tv_sec;
    f.ctime_nsec = (uint32_t)st.st_ctim.tv_nsec;
    if (targ[0] != '/' || st.st_nlink == 0 || stat(targ, &st2) != 0 ||
        st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
      return AYANA_COLD_X_FD_DELETED;
    }
    vl = to_virtual(cs, targ, vp, sizeof(vp));
    if (vl == 0u) return AYANA_COLD_X_FD_FOREIGN;
  } else if (S_ISCHR(st.st_mode)) {
    const char *pd = plain_device((uint64_t)st.st_rdev);
    if (pd) {
      f.kind = AYANA_COLD_FK_DEVICE;
      vl = strlen(pd);
      memcpy(vp, pd, vl + 1u);
    } else if (is_tty_dev((uint64_t)st.st_rdev)) {
      if ((uint32_t)st.st_rdev != cs->procs[p->tree].tree_tty) return AYANA_COLD_X_FD_TTY;
      f.kind = AYANA_COLD_FK_TTY;
    } else {
      return (st.st_rdev == makedev(5, 2)) ? AYANA_COLD_X_FD_TTY : AYANA_COLD_X_FD_DEVICE;
    }
  } else if (S_ISSOCK(st.st_mode)) {
    f.kind = AYANA_COLD_FK_SOCKET;
    uint32_t r = save_sock(cs, p->row.rpid, fd, f.ino);
    if (r != AYANA_COLD_OK) return r;
  } else if (S_ISFIFO(st.st_mode)) {
    if (strncmp(targ, "pipe:[", 6) != 0) return AYANA_COLD_X_FD_DEVICE;
    if (fi.flags & O_DIRECT) return AYANA_COLD_X_FD_PIPE;
    uint32_t acc = fi.flags & O_ACCMODE;
    f.kind = (acc == O_RDONLY) ? AYANA_COLD_FK_PIPE_R : (acc == O_WRONLY) ? AYANA_COLD_FK_PIPE_W
                                                                          : AYANA_COLD_FK_PIPE_RW;
    if (f.kind != AYANA_COLD_FK_PIPE_RW) {
      uint32_t r = check_pipe(cs, p->row.rpid, &f);
      if (r != AYANA_COLD_OK) return r;
    }
    uint32_t i = 0u;
    while (i < cs->pipes_n && cs->pipes[i] != f.ino) i++;
    if (i == cs->pipes_n) {
      uint64_t *np = (uint64_t *)grow(cs->pipes, &cs->pipes_cap, cs->pipes_n + 1u, sizeof(*np));
      if (!np) return AYANA_COLD_X_TOO_BIG;
      cs->pipes = np;
      np[cs->pipes_n++] = f.ino;
    }
  } else {
    char *text = NULL;
    void *extra = NULL;
    read_fdinfo(p->row.rpid, fd, &fi, &text);
    uint32_t r = text ? save_special(cs, p, floor_fd, targ, text, &f, &extra, &vl) : AYANA_COLD_X_FD_READ;
    if (r == AYANA_COLD_OK) r = assign_ofd(cs, &f, p->row.rpid);
    f.path_len = (uint32_t)vl;
    if (r == AYANA_COLD_OK) put(b, AYANA_COLD_R_FD, 0u, &f, sizeof(f), extra, vl);
    free(text);
    free(extra);
    return r;
  }
  uint32_t r = assign_ofd(cs, &f, p->row.rpid);
  if (r != AYANA_COLD_OK) return r;
  f.path_len = (uint32_t)vl;
  put(b, AYANA_COLD_R_FD, 0u, &f, sizeof(f), vp, vl);
  return AYANA_COLD_OK;
}

/* ---- One process ---------------------------------------------------------- */

/* The name and the nice value a thread has for itself. */
static void read_thread_stat(uint32_t pid, uint32_t tid, char comm[16], int32_t *nice) {
  char path[64], b[1024];
  snprintf(path, sizeof(path), "/proc/%u/task/%u/stat", pid, tid);
  if (slurp(path, b, sizeof(b)) <= 0) return;
  char *l = strchr(b, '('), *r = strrchr(b, ')');
  if (!l || !r || r < l) return;
  size_t n = (size_t)(r - l - 1);
  memcpy(comm, l + 1, n < 15u ? n : 15u);
  char *q = r + 1;
  for (int i = 0; q && i < 16; i++) q = strchr(q + 1, ' '); /* field 19 */
  if (q) *nice = (int32_t)strtol(q, NULL, 10);
}

static uint32_t save_thread(struct cproc *p, const struct cthread *t, const struct ayana_patch_table *pt,
                            const struct ayana_thread_slot *sl, struct buf *b) {
  struct ayana_cold_thread th;
  struct ayana_cold_capture cap;
  uint64_t g[AYANA_COLD_GPR_COUNT];
  memset(&th, 0, sizeof(th));
  memcpy(g, t->regs.gpr, sizeof(g));
  th.nr = -1;
  uint32_t pid = p->row.rpid;
  if (rd(pid, t->slot_meta + AYANA_COLD_CAPTURE_OFF, &cap, sizeof(cap)) != 0) return AYANA_COLD_X_RUNTIME;
  if (t->settled != AYANA_COLD_T_USER) {
    uint64_t lo = t->slot_base + AYANA_SLOT_ALT_OFF, hi = lo + AYANA_SLOT_ALT_SIZE;
    th.nr = (int32_t)cap.nr;
    if (cap.from == AYANA_COLD_FROM_TRAP) {
      /* The kernel's frame lies on the runtime stack and nowhere else. */
      if (cap.frame < lo || cap.frame > hi - AYANA_AARCH64_UC_SIZE ||
          rd(pid, cap.frame + AYANA_AARCH64_UC_REGS_OFF, g, sizeof(g)) != 0) {
        return AYANA_COLD_X_REGS;
      }
    } else {
      uint64_t fr[AYANA_COLD_STUB_REGS], sf[4], site = 0ULL;
      int retired = 0;
      if (rd(pid, cap.frame, fr, sizeof(fr)) != 0 ||
          rd(pid, cap.frame + AYANA_COLD_STUB_FRAME, sf, sizeof(sf)) != 0 ||
          !ayana_patch_stub_to_site(pt, fr[19], &site, &retired)) {
        return AYANA_COLD_X_REGS;
      }
      ayana_cold_regs_from_stub(fr, sf[0], sf[1], sf[2], cap.frame, site, g);
    }
    ayana_cold_regs_finish(g, t->settled, cap.ret);
  } else if (t->restarted >= 0) {
    g[8] = (uint64_t)t->restarted;
  }
  g[33] &= 0xf0000c00ULL; /* flags and BTYPE; everything else is the kernel's */
#if defined(__aarch64__)
  g[33] &= ~0xc00ULL;
#endif
  th.state = t->settled;
  th.tid_virt = t->vtid;
  th.tid_real = t->tid;
  th.sig_mask = sl->sig.virt_mask;
  if (sl->sig.has_saved_mask) {
    /* Inside rt_sigsuspend: calling it again needs the mask from before. */
    if (t->settled != AYANA_COLD_T_RESTART) return AYANA_COLD_X_IN_RUNTIME;
    th.sig_mask = sl->sig.saved_virt_mask;
  }
  th.alt_sp = sl->sig.virt_altstack.ss_sp;
  th.alt_size = sl->sig.virt_altstack.ss_size;
  th.alt_flags = (uint32_t)sl->sig.virt_altstack.ss_flags;
  th.robust_head = sl->thread.robust_list_head;
  th.robust_len = sl->thread.robust_list_len;
  th.clear_tid = sl->thread.clear_tid;
  read_thread_stat(pid, t->tid, th.comm, &th.nice);
  put(b, AYANA_COLD_R_THREAD, 0u, &th, sizeof(th), NULL, 0u);
  put(b, AYANA_COLD_R_REGSET, AYANA_COLD_NT_PRSTATUS, g, sizeof(g), NULL, 0u);
  put(b, AYANA_COLD_R_REGSET, AYANA_COLD_NT_PRFPREG, t->regs.fp, sizeof(t->regs.fp), NULL, 0u);
  put(b, AYANA_COLD_R_REGSET, AYANA_COLD_NT_ARM_TLS, &t->regs.tls, 8u, NULL, 0u);
  return AYANA_COLD_OK;
}

/* Engine state copied out of the process; big tables are read into *heap. */
struct engine_copy {
  struct ayana_creds cr;
  struct ayana_sig_table sig;
  struct ayana_brk_state brk;
  struct ayana_uts_state uts;
  struct ayana_time_state tm;
  struct ayana_pid_state pid;
  struct ayana_mount_table mt;
  struct ayana_fd_policy fdp;
  struct ayana_thread_slot slot; /* of each thread in turn */
};

static uint32_t save_state(struct keeper_cold *cs, struct cproc *p, struct ayana_cold_proc *r,
                           struct engine_copy *e, const struct ayana_patch_table *pt, struct buf *b) {
  const struct ayana_cold_src *s = &p->src;
  uint32_t pid = p->row.rpid;
  uint64_t fan = 0ULL, keyr = 0ULL;
  char exe[1024], lp[64], targ[AYANA_COLD_MAX_PATH], vp[AYANA_COLD_MAX_PATH];
  struct stat st;
  if (rd(pid, s->creds, &e->cr, sizeof(e->cr)) || rd(pid, s->sig_table, &e->sig, sizeof(e->sig)) ||
      rd(pid, s->brk, &e->brk, sizeof(e->brk)) || rd(pid, s->uts, &e->uts, sizeof(e->uts)) ||
      rd(pid, s->time_ns, &e->tm, sizeof(e->tm)) || rd(pid, s->pid_ns, &e->pid, sizeof(e->pid)) ||
      rd(pid, s->mount, &e->mt, sizeof(e->mt)) || rd(pid, s->fd_policy, &e->fdp, sizeof(e->fdp)) ||
      rd(pid, s->vexec_path, exe, sizeof(exe)) || rd(pid, s->nnp_addr, &r->no_new_privs, 4u) ||
      rd(pid, s->dumpable_addr, &r->dumpable, 4u) || rd(pid, s->generation_addr, &r->generation, 4u) ||
      rd(pid, s->keyrings_addr, &keyr, 8u) || rd(pid, s->fanotify_addr, &fan, 8u)) {
    return AYANA_COLD_X_RUNTIME;
  }
  if (p->hdr.debug_active != 0ULL) return AYANA_COLD_X_TRACED;
  if (p->hdr.prog_seccomp_entry != 0ULL) {
    struct ayana_proc_public pub;
    if (rd(pid, AYANA_PUBLIC_STATE_ADDR_64, &pub, sizeof(pub)) != 0) return AYANA_COLD_X_RUNTIME;
    r->arg_start = pub.arg_start;
    r->arg_end = pub.arg_end;
    if (pub.seccomp_mode != 0u || pub.seccomp_filters != 0u) return AYANA_COLD_X_SECCOMP;
  }
  for (uint32_t i = 0u; i < p->th_n; i++) {
    if (!s->keys_off || p->th[i].regs.keys_on) return AYANA_COLD_X_PAC;
    if (p->th[i].regs.sve_active) return AYANA_COLD_X_SVE;
  }
  r->notes = p->hdr.cold_block & AYANA_COLD_NOTES;
  if ((p->hdr.cold_block & ~AYANA_COLD_NOTES) != 0ULL || fan != 0ULL || keyr != 0ULL) return AYANA_COLD_X_FEATURE;

  struct ayana_cold_cred cr;
  memset(&cr, 0, sizeof(cr));
  cr.ruid = e->cr.ruid; cr.euid = e->cr.euid; cr.suid = e->cr.suid; cr.fsuid = e->cr.fsuid;
  cr.rgid = e->cr.rgid; cr.egid = e->cr.egid; cr.sgid = e->cr.sgid; cr.fsgid = e->cr.fsgid;
  if (e->cr.ngroups > 32u || e->cr.ngroups > AYANA_MAX_GROUPS) return AYANA_COLD_X_RUNTIME;
  cr.ngroups = e->cr.ngroups;
  cr.keep_caps = e->cr.keep_caps;
  for (uint32_t i = 0u; i < cr.ngroups; i++) cr.groups[i] = e->cr.groups[i];
  cr.cap_eff = e->cr.cap_eff; cr.cap_prm = e->cr.cap_prm; cr.cap_inh = e->cr.cap_inh;
  cr.cap_bnd = e->cr.cap_bnd; cr.cap_amb = e->cr.cap_amb;
  put(b, AYANA_COLD_R_CRED, 0u, &cr, sizeof(cr), NULL, 0u);
  put(b, AYANA_COLD_R_SIG, 0u, e->sig.actions, sizeof(struct ayana_cold_sig), NULL, 0u);

  r->seen_ppid = e->pid.ppid_virt;
  r->pgid_virt = e->pid.pgid_virt;
  r->sid_virt = e->pid.sid_virt;
  r->brk_base = e->brk.base; r->brk_cur = e->brk.cur; r->brk_mapped_end = e->brk.mapped_end;
  r->nofile_cur = e->fdp.virt_cur; r->nofile_max = e->fdp.virt_max;
  r->time_mono_off_ns = e->tm.monotonic_off_ns;
  r->time_boot_off_ns = e->tm.boottime_off_ns;
  r->time_real_off_ns = e->tm.realtime_off_ns;
  _Static_assert(sizeof(r->nodename) > AYANA_UTS_NAME_LEN, "uts name fits");
  memcpy(r->nodename, e->uts.nodename, AYANA_UTS_NAME_LEN);
  memcpy(r->domainname, e->uts.domainname, AYANA_UTS_NAME_LEN);

  size_t xl = strnlen(exe, sizeof(exe));
  if (xl == 0u || xl == sizeof(exe) || exe[0] != '/') return AYANA_COLD_X_RUNTIME;
  put(b, AYANA_COLD_R_STR, AYANA_COLD_S_EXE, exe, xl, NULL, 0u);
  size_t cl = strnlen(e->mt.chroot_prefix, sizeof(e->mt.chroot_prefix));
  if (cl == sizeof(e->mt.chroot_prefix)) return AYANA_COLD_X_RUNTIME;
  put(b, AYANA_COLD_R_STR, AYANA_COLD_S_CHROOT, cl ? e->mt.chroot_prefix : "/", cl ? cl : 1u, NULL, 0u);
  snprintf(lp, sizeof(lp), "/proc/%u/cwd", pid);
  ssize_t n = readlink(lp, targ, sizeof(targ) - 1u);
  if (n <= 0) return AYANA_COLD_X_CWD;
  targ[n] = '\0';
  size_t vl = to_virtual(cs, targ, vp, sizeof(vp));
  if (vl == 0u || stat(targ, &st) != 0 || !S_ISDIR(st.st_mode)) return AYANA_COLD_X_CWD;
  put(b, AYANA_COLD_R_STR, AYANA_COLD_S_CWD, vp, vl, NULL, 0u);

  struct status_info si;
  read_status(pid, 0u, &si);
  if (!si.ok || si.umask > 0777u) return AYANA_COLD_X_FS;
  r->umask = si.umask;
  if (read_limits(pid, r) != 0) return AYANA_COLD_X_FS;
  r->thread_count = p->th_n;
  for (uint32_t i = 0u; i < p->th_n; i++) {
    if (rd(pid, p->th[i].slot_meta, &e->slot, sizeof(e->slot)) != 0) return AYANA_COLD_X_RUNTIME;
    uint32_t rc = save_thread(p, &p->th[i], pt, &e->slot, b);
    if (rc != AYANA_COLD_OK) return rc;
  }
  return AYANA_COLD_OK;
}

static uint32_t save_live(struct keeper_cold *cs, struct cproc *p, struct ayana_cold_proc *r,
                          struct buf *b, int fd, struct ayana_snap_header *h, int *ioerr) {
  uint32_t ps = h->page_size;
  struct mem_ctx m;
  memset(&m, 0, sizeof(m));
  m.p = p;
  m.ps = ps;
  m.pagemap = -1;
  m.out = fd;
  const off_t start = lseek(fd, 0, SEEK_CUR);
  m.out_off = (uint64_t)start;
  m.room = cs->room;
  m.b1 = (uint8_t *)malloc(ps);
  m.b2 = (uint8_t *)malloc(ps);
  m.win = (uint8_t *)malloc(AYANA_SNAP_WINDOW);
  m.pt = read_patch_table(p);
  struct engine_copy *e = (struct engine_copy *)calloc(1, sizeof(*e));
  uint32_t rc = AYANA_COLD_X_RUNTIME;
  if (m.b1 && m.b2 && m.win && m.pt && e) rc = save_state(cs, p, r, e, m.pt, b);
  if (rc == AYANA_COLD_OK) {
    uint32_t n = 0u;
    int err = 0;
    struct buf locks;
    memset(&locks, 0, sizeof(locks));
    /* Everything from the floor on is left out, so the floor must make sense. */
    uint64_t floor_fd = e->fdp.reserved_floor;
    if (floor_fd == 0ULL || e->fdp.virt_max > floor_fd) { rc = AYANA_COLD_X_RUNTIME; floor_fd = 0ULL; }
    int *fds = list_fds(p->row.rpid, floor_fd, &n, &err);
    if (err) rc = AYANA_COLD_X_FD_READ;
    for (uint32_t i = 0u; i < n && rc == AYANA_COLD_OK; i++) {
      p->detail = (uint32_t)fds[i];
      rc = save_one_fd(cs, p, fds[i], floor_fd, b, &locks);
    }
    free(fds);
    if (rc == AYANA_COLD_OK) put_raw(b, &locks);
    free(locks.p);
    r->fd_count = n;
  }
  /* The memory last: it is the most by far, and in vain if anything else cannot be saved. */
  if (rc == AYANA_COLD_OK) rc = save_memory(cs, &m, b, ioerr);
  r->vma_count = m.vmas;
  r->page_count = m.pages;
  if (rc != AYANA_COLD_OK && (ftruncate(fd, start) != 0 || lseek(fd, start, SEEK_SET) != start)) *ioerr = -errno;
  if (rc == AYANA_COLD_OK) {
    put(b, AYANA_COLD_R_PAGES, 0u, m.pg, (size_t)m.pages * sizeof(*m.pg), NULL, 0u);
    h->total_pages += m.pages;
    h->compressed_bytes += m.stored;
  }
  if (m.pagemap >= 0) close(m.pagemap);
  free(m.b1); free(m.b2); free(m.win); free(m.pt); free(m.v); free(m.skip); free(m.pg); free(e);
  return rc;
}

static void save_proc(struct keeper_cold *cs, struct cproc *p, struct buf *b, int fd,
                      struct ayana_snap_header *h, int *ioerr) {
  struct ayana_cold_proc r;
  memset(&r, 0, sizeof(r));
  r.vpid = p->row.vpid; r.rpid = p->row.rpid;
  r.ppid_virt = (p->parent == AYANA_COLD_NOBODY) ? 0u : cs->procs[p->parent].row.vpid;
  r.row_uid = p->row.uid; r.row_gid = p->row.gid;
  r.row_pgid = p->row.pgid; r.row_sid = p->row.sid;
  _Static_assert(sizeof(r.ns) == sizeof(p->row.ns), "every kind of namespace");
  memcpy(r.ns, &p->row.ns, sizeof(r.ns));
  r.kpgid = p->kpgid; r.ksid = p->ksid;
  r.ktpgid = (p->ktpgid > 0) ? (uint32_t)p->ktpgid : 0u;
  r.start_time = p->start;
  r.nice = p->nice;
  r.exit_status = p->exit_code;
  memcpy(r.comm, p->comm, sizeof(r.comm));
  if (p->state == 'Z' || p->state == 'X') r.flags |= AYANA_COLD_PF_ZOMBIE;
  if (p->row.caller) r.flags |= AYANA_COLD_PF_CALLER;
  if (p->was_stopped) r.flags |= AYANA_COLD_PF_STOPPED;
  if (p->sigchld) r.flags |= AYANA_COLD_PF_SIGCHLD;
  if (p->tty_nr != 0u && p->tty_nr == cs->procs[p->tree].tree_tty) r.flags |= AYANA_COLD_PF_CTTY;
  uint32_t ofd_mark = cs->ofds_n, pipe_mark = cs->pipes_n, sock_mark = cs->socks_n;
  size_t at = b->len;
  uint64_t recs = b->recs;
  put(b, AYANA_COLD_R_PROC, 0u, &r, sizeof(r), NULL, 0u);
  if ((r.flags & AYANA_COLD_PF_ZOMBIE) == 0u && p->reason == AYANA_COLD_OK) {
    p->reason = p->settled ? save_live(cs, p, &r, b, fd, h, ioerr) : AYANA_COLD_X_IN_RUNTIME;
    if (p->reason != AYANA_COLD_OK) {
      /* Nothing half-saved stays behind: only the verdict. */
      b->len = at;
      b->recs = recs;
      cs->ofds_n = ofd_mark;
      cs->pipes_n = pipe_mark;
      drop_socks(cs, sock_mark);
      put(b, AYANA_COLD_R_PROC, 0u, &r, sizeof(r), NULL, 0u);
    }
  }
  r.reason = p->reason;
  r.reason_detail = p->detail;
  if (!b->err) memcpy(b->p + at + sizeof(struct ayana_cold_rec), &r, sizeof(r));
}

/* ---- The whole file ------------------------------------------------------- */

static uint32_t tty_of(const struct cproc *p) {
  for (int fd = 0; fd < 3; fd++) {
    char lp[64];
    struct stat st;
    snprintf(lp, sizeof(lp), "/proc/%u/fd/%d", p->row.rpid, fd);
    if (stat(lp, &st) == 0 && S_ISCHR(st.st_mode) && is_tty_dev((uint64_t)st.st_rdev)) {
      return (uint32_t)st.st_rdev;
    }
  }
  return 0u;
}

static void put_tty(struct cproc *p, struct buf *b) {
  struct ayana_cold_tty t;
  memset(&t, 0, sizeof(t));
  t.root_vpid = p->row.vpid;
  for (int fd = 0; fd < 3 && t.termios_len == 0u; fd++) {
    char lp[64];
    struct stat st;
    snprintf(lp, sizeof(lp), "/proc/%u/fd/%d", p->row.rpid, fd);
    int d = open(lp, O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (d < 0) continue;
    if (fstat(d, &st) == 0 && S_ISCHR(st.st_mode) && (uint32_t)st.st_rdev == p->tree_tty &&
        ioctl(d, 0x5401 /* TCGETS */, t.termios) == 0) {
      t.termios_len = 36u; /* struct termios of the kernel */
    }
    close(d);
  }
  put(b, AYANA_COLD_R_TTY, 0u, &t, sizeof(t), NULL, 0u);
}

/* Copy what is unread in a pipe without taking it out. */
static int put_pipe(struct keeper_cold *cs, uint64_t ino, struct buf *b, int out, uint64_t *off) {
  struct ayana_cold_pipe r;
  memset(&r, 0, sizeof(r));
  r.ino = ino;
  const struct ofd_rep *o = NULL;
  for (uint32_t i = 0u; i < cs->ofds_n && !o; i++) {
    if (cs->ofds[i].ino == ino && cs->ofds[i].kind >= AYANA_COLD_FK_PIPE_R) o = &cs->ofds[i];
  }
  if (!o) return -EIO;
  char lp[64];
  snprintf(lp, sizeof(lp), "/proc/%u/fd/%d", o->rpid, o->fd);
  int d = open(lp, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (d < 0) return -errno;
  int rc = 0, left = 0, t[2] = { -1, -1 };
  uint8_t *data = NULL;
  int cap = fcntl(d, F_GETPIPE_SZ);
  if (cap <= 0 || ioctl(d, FIONREAD, &left) != 0 || left < 0 || left > cap ||
      (uint32_t)cap > AYANA_COLD_MAX_PIPE) {
    rc = -EIO;
  }
  r.capacity = (uint32_t)(cap > 0 ? cap : 0);
  r.file_off = *off;
  if (rc == 0 && left > 0) {
    data = (uint8_t *)malloc((size_t)left);
    /* As many buffers as the original has, or its data may not fit. */
    if (!data || pipe2(t, O_CLOEXEC | O_NONBLOCK) != 0 || fcntl(t[1], F_SETPIPE_SZ, cap) < cap ||
        tee(d, t[1], (size_t)left, SPLICE_F_NONBLOCK) != (ssize_t)left) {
      rc = -EIO;
    }
    for (int got = 0; rc == 0 && got < left;) {
      ssize_t n = read(t[0], data + got, (size_t)(left - got));
      if (n <= 0) rc = -EIO;
      else got += (int)n;
    }
    if (rc == 0) rc = write_all(out, data, (size_t)left);
    if (rc == 0) {
      r.data_len = (uint32_t)left;
      r.hash64 = ayana_cold_hash(data, (uint64_t)left);
      *off += (uint64_t)left;
    }
  }
  free(data);
  if (t[0] >= 0) { close(t[0]); close(t[1]); }
  close(d);
  if (rc == 0) put(b, AYANA_COLD_R_PIPE, 0u, &r, sizeof(r), NULL, 0u);
  return rc;
}

static void hash_vdso(uint32_t pid, struct ayana_cold_container *c) {
  char path[64], line[512];
  snprintf(path, sizeof(path), "/proc/%u/maps", pid);
  FILE *f = fopen(path, "re");
  if (!f) return;
  while (fgets(line, sizeof(line), f)) {
    unsigned long long lo, hi;
    if (!strstr(line, "[vdso]") || sscanf(line, "%llx-%llx", &lo, &hi) != 2 || hi - lo > 1048576ULL) continue;
    uint8_t *b = (uint8_t *)malloc((size_t)(hi - lo));
    if (b && rd(pid, lo, b, (size_t)(hi - lo)) == 0) c->vdso_hash = ayana_cold_hash(b, hi - lo);
    free(b);
    break;
  }
  fclose(f);
}

static void hash_runtime(const struct cproc *p, struct ayana_cold_container *c) {
  uint64_t len = p->src.text_end - p->src.text_start;
  if (p->src.text_start == 0ULL || p->src.text_end <= p->src.text_start || len > 16777216ULL) return;
  uint8_t *b = (uint8_t *)malloc((size_t)len);
  if (b && rd(p->row.rpid, p->src.text_start, b, (size_t)len) == 0) c->runtime_hash = ayana_cold_hash(b, len);
  free(b);
}

int keeper_cold_write(struct keeper_cold *cs, int fd, struct ayana_snap_header *h, uint64_t room) {
  if (!cs || !h) return -EINVAL;
  cs->room = room;
  uint32_t page_size = h->page_size;
  h->proc_count = cs->n;
  h->total_pages = 0ULL;
  h->compressed_bytes = 0ULL;
  /* A file changed right before the freeze and right after it can carry the
   * same ctime: outlast one tick of the kernel's file clock. */
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  long long ran = (now.tv_sec - cs->frozen_at.tv_sec) * 1000000000LL + (now.tv_nsec - cs->frozen_at.tv_nsec);
  if (ran >= 0 && ran < COLD_FREEZE_MIN_NS) usleep((useconds_t)((COLD_FREEZE_MIN_NS - ran) / 1000));

  struct buf b;
  memset(&b, 0, sizeof(b));
  struct ayana_cold_container c;
  memset(&c, 0, sizeof(c));
#if defined(__aarch64__)
  c.arch = AYANA_COLD_ARCH_AARCH64;
#else
  c.arch = AYANA_COLD_ARCH_X86_64;
#endif
  c.page_size = page_size;
  c.proc_count = cs->n;
  struct timespec bt;
  clock_gettime(CLOCK_BOOTTIME, &bt);
  c.boottime_ns = (uint64_t)bt.tv_sec * 1000000000ULL + (uint64_t)bt.tv_nsec;
  if (slurp("/proc/sys/kernel/random/boot_id", c.boot_id, sizeof(c.boot_id)) > 0) {
    c.boot_id[strcspn(c.boot_id, "\n")] = '\0';
  }
  for (uint32_t i = 0u; i < cs->n; i++) {
    if (cs->procs[i].settled == 0u) continue;
    hash_vdso(cs->procs[i].row.rpid, &c);
    hash_runtime(&cs->procs[i], &c);
    break;
  }
  put(&b, AYANA_COLD_R_CONTAINER, 0u, &c, sizeof(c), NULL, 0u);
  link_tree(cs); /* a parent may have ended while others were settling */
  for (uint32_t i = 0u; i < cs->n; i++) {
    if (cs->procs[i].tree == i) cs->procs[i].tree_tty = tty_of(&cs->procs[i]);
  }
  if (lseek(fd, 0, SEEK_END) < 0) { free(b.p); return -errno; }

  int ioerr = 0;
  uint32_t written = 0u;
  for (int more = 1; more && !b.err && !ioerr;) {
    more = 0;
    for (uint32_t i = 0u; i < cs->n && !b.err && !ioerr; i++) {
      struct cproc *p = &cs->procs[i];
      if (p->done || (p->parent != AYANA_COLD_NOBODY && !cs->procs[p->parent].done)) continue;
      save_proc(cs, p, &b, fd, h, &ioerr);
      p->done = 1u;
      written++;
      more = 1;
    }
  }
  int rc = ioerr ? ioerr : b.err;
  if (rc == 0 && written != cs->n) rc = -EIO;
  uint64_t off = (uint64_t)lseek(fd, 0, SEEK_CUR);
  for (uint32_t i = 0u; i < cs->pipes_n && rc == 0; i++) rc = put_pipe(cs, cs->pipes[i], &b, fd, &off);
  for (uint32_t i = 0u; i < cs->socks_n && rc == 0; i++) {
    struct sock_in *k = &cs->socks[i];
    k->s.file_off = off;
    if (k->s.data_len != 0u) {
      k->s.hash64 = ayana_cold_hash(k->data, k->s.data_len);
      rc = write_all(fd, k->data, k->s.data_len);
      off += k->s.data_len;
    }
    put(&b, AYANA_COLD_R_SOCK, 0u, &k->s, sizeof(k->s), NULL, 0u);
  }
  for (uint32_t i = 0u; i < cs->n && rc == 0; i++) {
    if (cs->procs[i].tree == i && cs->procs[i].tree_tty != 0u) put_tty(&cs->procs[i], &b);
  }
  for (uint32_t i = 0u; i < cs->ns_n; i++) put(&b, AYANA_COLD_R_NS, 0u, &cs->ns[i], sizeof(cs->ns[i]), NULL, 0u);
  for (uint32_t i = 0u; i < cs->mounts_n; i++) put(&b, AYANA_COLD_R_MOUNT, 0u, &cs->mounts[i], sizeof(cs->mounts[i]), NULL, 0u);
  struct ayana_cold_end e = { cs->n, 1u };
  put(&b, AYANA_COLD_R_END, 0u, &e, sizeof(e), NULL, 0u);
  if (rc == 0) rc = b.err;
  if (rc == 0) {
    uint8_t zero[8] = { 0 };
    size_t padn = (size_t)((8u - (off & 7u)) & 7u);
    struct ayana_cold_trailer t;
    memset(&t, 0, sizeof(t));
    t.magic = AYANA_COLD_TRAILER_MAGIC;
    t.meta_off = off + padn;
    t.meta_len = b.len;
    t.rec_count = b.recs;
    t.meta_hash = ayana_cold_hash(b.p, b.len);
    /* What cannot be read back must not be written. */
    rc = ayana_cold_validate(b.p, b.len, b.recs, page_size, off);
    if (rc == 0) rc = write_all(fd, zero, padn);
    if (rc == 0) rc = write_all(fd, b.p, b.len);
    if (rc == 0) rc = write_all(fd, &t, sizeof(t));
  }
  free(b.p);
  return rc;
}

/* ---- Reading back --------------------------------------------------------- */

int keeper_cold_load(int fd, uint32_t page_size, uint8_t **meta, uint64_t *meta_len) {
  struct stat st;
  struct ayana_cold_trailer t;
  *meta = NULL;
  *meta_len = 0ULL;
  if (fstat(fd, &st) != 0) return -errno;
  if (st.st_size < (off_t)sizeof(t) ||
      pread(fd, &t, sizeof(t), st.st_size - (off_t)sizeof(t)) != (ssize_t)sizeof(t)) {
    return -EIO;
  }
  int rc = ayana_cold_check_trailer(&t, (uint64_t)st.st_size);
  if (rc != 0) return rc;
  uint8_t *m = (uint8_t *)malloc((size_t)t.meta_len);
  if (!m) return -ENOMEM;
  if (pread(fd, m, (size_t)t.meta_len, (off_t)t.meta_off) != (ssize_t)t.meta_len ||
      ayana_cold_hash(m, t.meta_len) != t.meta_hash ||
      ayana_cold_validate(m, t.meta_len, t.rec_count, page_size, t.meta_off) != 0) {
    free(m);
    return -EIO;
  }
  *meta = m;
  *meta_len = t.meta_len;
  return 0;
}

static uint64_t start_of(uint32_t rpid) {
  struct cproc p;
  memset(&p, 0, sizeof(p));
  p.row.rpid = rpid;
  return read_stat(&p) == 0 ? p.start : 0ULL;
}

/* Metadata of the snapshot that may be resumed, NULL when there is none. */
static uint8_t *load_current(const char *root_real, uint64_t *len) {
  char path[1280], num[64], boot[40] = "";
  int n = snprintf(path, sizeof(path), "%s/.ayana/snapshots/" AYANA_COLD_CURRENT_NAME, root_real);
  if (n <= 0 || (size_t)n >= sizeof(path) || slurp(path, num, sizeof(num)) <= 0) return NULL;
  uint32_t gen = (uint32_t)strtoul(num, NULL, 10);
  n = snprintf(path, sizeof(path), "%s/.ayana/snapshots/snap_%u.aysn", root_real, gen);
  if (gen == 0u || n <= 0 || (size_t)n >= sizeof(path)) return NULL;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return NULL;
  uint8_t *meta = NULL;
  int rc = keeper_cold_load(fd, (uint32_t)sysconf(_SC_PAGESIZE), &meta, len);
  close(fd);
  if (rc != 0) return NULL;
  (void)slurp("/proc/sys/kernel/random/boot_id", boot, sizeof(boot));
  boot[strcspn(boot, "\n")] = '\0';
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *p;
  if (ayana_cold_next(meta, *len, &off, &r, &p) == 1 && r.type == AYANA_COLD_R_CONTAINER &&
      strncmp(((const struct ayana_cold_container *)(const void *)p)->boot_id, boot, sizeof(boot)) == 0) return meta;
  free(meta); /* gone with the last start of the phone */
  return NULL;
}

uint32_t keeper_cold_places(const char *root_real, uint32_t (**out)[2]) {
  uint64_t len = 0ULL, off = 0ULL;
  *out = NULL;
  uint8_t *meta = load_current(root_real, &len);
  if (!meta) return 0u;
  uint32_t cnt = 0u, cap = 0u;
  uint32_t (*v)[2] = NULL;
  struct ayana_cold_rec r;
  const uint8_t *p;
  while (ayana_cold_next(meta, len, &off, &r, &p) == 1) {
    if (r.type != AYANA_COLD_R_PROC) continue;
    const struct ayana_cold_proc *c = (const struct ayana_cold_proc *)(const void *)p;
    if (start_of(c->rpid) == c->start_time) { cnt = 0u; break; } /* it still runs, only the keeper is new */
    uint32_t (*nv)[2] = (uint32_t (*)[2])grow(v, &cap, cnt + 1u, sizeof(*v));
    if (!nv) { cnt = 0u; break; }
    v = nv;
    v[cnt][0] = c->vpid;
    v[cnt][1] = c->vpid;
    for (uint32_t i = 0u; i < cnt; i++) if (v[i][0] == c->ppid_virt) v[cnt][1] = v[i][1];
    cnt++;
  }
  free(meta);
  if (cnt == 0u) { free(v); v = NULL; }
  *out = v;
  return cnt;
}

void keeper_cold_spaces_free(struct keeper_cold_spaces *s) {
  free(s->ns);
  free(s->mounts);
  free(s->procs);
  memset(s, 0, sizeof(*s));
}

void keeper_cold_spaces(const char *root_real, struct keeper_cold_spaces *out) {
  uint64_t len = 0ULL, off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *p;
  uint32_t ncap = 0u, mcap = 0u, pcap = 0u;
  memset(out, 0, sizeof(*out));
  uint8_t *meta = load_current(root_real, &len);
  if (!meta) return;
  while (ayana_cold_next(meta, len, &off, &r, &p) == 1) {
    void *more = NULL;
    if (r.type == AYANA_COLD_R_NS) {
      if (!(more = grow(out->ns, &ncap, out->ns_n + 1u, sizeof(*out->ns)))) break;
      out->ns = (struct ayana_sh_ns *)more;
      memcpy(&out->ns[out->ns_n++], p, sizeof(*out->ns));
    } else if (r.type == AYANA_COLD_R_MOUNT) {
      if (!(more = grow(out->mounts, &mcap, out->mounts_n + 1u, sizeof(*out->mounts)))) break;
      out->mounts = (struct ayana_sh_mount *)more;
      memcpy(&out->mounts[out->mounts_n++], p, sizeof(*out->mounts));
    } else if (r.type == AYANA_COLD_R_PROC) {
      const struct ayana_cold_proc *c = (const struct ayana_cold_proc *)(const void *)p;
      if (!(more = grow(out->procs, &pcap, out->procs_n + 1u, sizeof(*out->procs)))) break;
      out->procs = more;
      out->procs[out->procs_n].vpid = c->vpid;
      memcpy(&out->procs[out->procs_n++].ns, c->ns, sizeof(c->ns));
    }
  }
  free(meta);
}

int keeper_cold_verify(int fd, uint32_t page_size, uint8_t *win, uint8_t *tmp, uint64_t *pages) {
  uint8_t *meta = NULL;
  uint64_t len = 0ULL, off = 0ULL;
  *pages = 0ULL;
  int rc = keeper_cold_load(fd, page_size, &meta, &len);
  if (rc != 0) return rc;
  struct ayana_cold_rec r;
  const uint8_t *p;
  while (rc == 0 && ayana_cold_next(meta, len, &off, &r, &p) == 1) {
    if (r.type == AYANA_COLD_R_PAGES) {
      for (uint64_t at = 0ULL; at < r.len && rc == 0; at += sizeof(struct ayana_cold_page)) {
        struct ayana_cold_page pg;
        memcpy(&pg, p + at, sizeof(pg));
        /* Checked by now: [back] pages before it stand right before its place. */
        uint8_t *raw = win + (size_t)pg.back * page_size;
        uint8_t *dst = (pg.kind == AYANA_PAGE_RAW) ? raw : tmp;
        if (pread(fd, dst, pg.stored_len, (off_t)pg.file_off) != (ssize_t)pg.stored_len ||
            (dst == tmp && ayana_snap_unpack(tmp, pg.stored_len, raw, page_size, pg.back * page_size) != 0) ||
            ayana_snap_page_hash64(raw, page_size) != pg.hash64) {
          rc = -EIO;
        }
        (*pages)++;
      }
    } else if (r.type == AYANA_COLD_R_PIPE || r.type == AYANA_COLD_R_SOCK) {
      struct ayana_cold_pipe pp;
      memcpy(&pp, p, sizeof(pp));
      if (r.type == AYANA_COLD_R_SOCK) {
        const struct ayana_cold_sock *k = (const struct ayana_cold_sock *)(const void *)p;
        pp.file_off = k->file_off;
        pp.data_len = k->data_len;
        pp.hash64 = k->hash64;
      }
      uint8_t *d = (uint8_t *)malloc((size_t)pp.data_len + 1u);
      if (!d) rc = -ENOMEM;
      else if (pread(fd, d, pp.data_len, (off_t)pp.file_off) != (ssize_t)pp.data_len ||
               (pp.data_len != 0u && ayana_cold_hash(d, pp.data_len) != pp.hash64)) rc = -EIO;
      free(d);
    }
  }
  free(meta);
  return rc;
}

int keeper_cold_format_plan(const uint8_t *meta, uint64_t meta_len, char *out, size_t cap) {
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *p;
  size_t n = 0u;
  out[0] = '\0';
  while (ayana_cold_next(meta, meta_len, &off, &r, &p) == 1) {
    if (r.type != AYANA_COLD_R_PROC) continue;
    const struct ayana_cold_proc *c = (const struct ayana_cold_proc *)(const void *)p;
    const char *v = (c->flags & AYANA_COLD_PF_ZOMBIE) ? "exited" : c->reason ? "restart" : "resume";
    char fdno[24] = "";
    if ((c->reason >= AYANA_COLD_X_FD_SOCKET && c->reason <= AYANA_COLD_X_FD_TTY) || c->reason == AYANA_COLD_X_FD_WATCH) {
      snprintf(fdno, sizeof(fdno), " (fd %u)", c->reason_detail);
    }
    char name[256];
    ayana_cold_proc_name(meta, meta_len, off, c, name, sizeof(name));
    int w = snprintf(out + n, cap - n, "pid=%u ppid=%u exe=%s verdict=%s%s%s%s\n", c->vpid, c->ppid_virt,
                     name, v, c->reason ? " reason=" : "",
                     c->reason ? ayana_cold_reason_str(c->reason) : "", fdno);
    if (w < 0) return -EIO;
    if ((size_t)w >= cap - n) {
      /* Say that lines are missing rather than end in the middle of one. */
      static const char cut[] = "truncated=1\n";
      if (n + sizeof(cut) > cap) n = cap - sizeof(cut);
      memcpy(out + n, cut, sizeof(cut));
      return (int)(n + sizeof(cut) - 1u);
    }
    n += (size_t)w;
  }
  return (int)n;
}
