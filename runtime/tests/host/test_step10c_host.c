/*
 * Milestone 4 - cold restore host test suite (execution-model section 9):
 *   cold-1: save side on real child processes that publish runtime state:
 *           memory, descriptors, pipes, and one refusal per unsafe thing.
 *   cold-2: the decision to resume (ayana_cold_open) on such files: changed
 *           files, symlink escapes, records of later changes, wrong system.
 *   cold-3: truncated, corrupted and hostile metadata.
 *   cold-4: tree plan: sessions, groups, zombies, refused parents.
 *   cold-5: which registers and calls may be resumed.
 *   cold-6: keeper: old virtual pid or nothing, snapshot enable/disable/plan.
 *   cold-7: engine: the first disk change after a snapshot is on record before
 *           it happens; waiting out the end of the app.
 * What needs the runtime itself (forking the tree, replacing the address space,
 * loading registers) cannot run here: see test_aarch64_trampoline.c and the
 * device checks.
 *
 * The binary is static: a copy of it inside the scratch root is the child, so
 * that every file it maps lies inside that root.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/brk.h"
#include "ayana/cold.h"
#include "ayana/cold_restore.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/fd_policy.h"
#include "ayana/keeper_ipc.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/ns_user.h"
#include "ayana/ns_uts_time.h"
#include "ayana/patch.h"
#include "ayana/shared_state.h"
#include "ayana/signals.h"
#include "ayana/snapshot.h"
#include "ayana/stacks.h"
#include "cold_save.h"
#include "hold.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *name, int cond) {
  g_checks++;
  if (!cond) {
    g_failures++;
    fprintf(stderr, "  FAIL %s\n", name);
  }
}

static char g_root[256];

static const char *in_root(const char *p) {
  static char b[4][512];
  static int k = 0;
  k = (k + 1) & 3;
  snprintf(b[k], sizeof(b[k]), "%s%s", g_root, p);
  return b[k];
}

static void put_file(const char *path, const char *text) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return;
  ssize_t w = write(fd, text, strlen(text));
  (void)w;
  close(fd);
}

/* ---- The child: a program with the runtime's state around it -------------- */

static struct ayana_cold_src g_src;
static struct ayana_stack_pool g_pool;
static struct ayana_patch_table g_pt;
static struct ayana_creds g_creds;
static struct ayana_sig_table g_sigs;
static struct ayana_brk_state g_brk;
static struct ayana_uts_state g_uts;
static struct ayana_time_state g_time;
static struct ayana_pid_state g_pid;
static struct ayana_mount_table g_mnt;
static struct ayana_fd_policy g_fdp;
static char g_exe[1024];
static uint32_t g_nnp, g_dumpable = 1u, g_generation = 5u;
static uint64_t g_zero64;

__attribute__((noinline)) static int text_begin(int x) { return x + 1; }
extern char etext[];

static void set_src(struct ayana_cold_src *s) {
  s->magic = AYANA_COLD_SRC_MAGIC;
  s->size = sizeof(*s);
  s->enabled = 1u;
  s->keys_off = 1u;
#define PART(f, v) s->f = (uint64_t)(uintptr_t)&(v); s->f##_size = sizeof(v)
  PART(patch_table, g_pt); PART(creds, g_creds); PART(sig_table, g_sigs); PART(brk, g_brk);
  PART(uts, g_uts); PART(time_ns, g_time); PART(pid_ns, g_pid); PART(mount, g_mnt);
  PART(fd_policy, g_fdp);
#undef PART
  s->stack_pool = (uint64_t)(uintptr_t)&g_pool;
  s->vexec_path = (uint64_t)(uintptr_t)g_exe;
  s->slot_size = sizeof(struct ayana_thread_slot);
  s->nnp_addr = (uint64_t)(uintptr_t)&g_nnp;
  s->dumpable_addr = (uint64_t)(uintptr_t)&g_dumpable;
  s->generation_addr = (uint64_t)(uintptr_t)&g_generation;
  s->keyrings_addr = s->fanotify_addr = s->notes_addr = (uint64_t)(uintptr_t)&g_zero64;
  s->gate_svc = AYANA_WINDOW_BASE_64 + 0x6f00ULL;
  s->text_start = (uint64_t)(uintptr_t)text_begin;
  s->text_end = (uint64_t)(uintptr_t)etext;
  s->image_end = AYANA_WINDOW_END_64 + 0x4000ULL;
}

static void *map_at(uint64_t a, size_t n) {
  return mmap((void *)(uintptr_t)a, n, PROT_READ | PROT_WRITE,
              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}

#define HEAP_AT 0x200000000000ULL
#define THREADS_AT 0x210000000000ULL

static int idle_thread(void *a) {
  prctl(PR_SET_NAME, (const char *)a, 0, 0, 0);
  for (;;) syscall(SYS_pause);
  return 0;
}

/* Threads with a slot each; the later one has the lower number inside. */
static void more_threads(uint8_t *slots, uint32_t n, uint32_t with_slot) {
  static const char *const names[] = { "worker-a", "worker-b" };
  uint8_t *st = (uint8_t *)map_at(THREADS_AT, 0x10000u * n);
  for (uint32_t i = 0u; i < n; i++) {
    int tid = clone(idle_thread, st + 0x10000u * (i + 1u),
                    CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM,
                    (void *)(uintptr_t)names[i & 1u]);
    char path[64], name[32] = "";
    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    while (strncmp(name, "worker", 6) != 0) {
      int fd = open(path, O_RDONLY);
      ssize_t r = read(fd, name, sizeof(name) - 1u);
      (void)r;
      close(fd);
    }
    if (i >= with_slot) continue;
    struct ayana_thread_slot *sl =
        (struct ayana_thread_slot *)(void *)(slots + (i + 1u) * AYANA_SLOT_STRIDE + AYANA_SLOT_META_OFF);
    sl->magic = AYANA_SLOT_MAGIC;
    sl->in_use = 1u;
    sl->thread.tid_real = (uint32_t)tid;
    sl->thread.tid_virt = 50u - i;
    sl->thread.clear_tid = THREADS_AT + 16u * i;
    sl->sig.virt_mask = 0x100ULL << i;
    g_pool.carved = i + 2u;
  }
}

/* One of each: 8 epoll, 9 eventfd, 10 timerfd, 11 signalfd, 12 pidfd. */
static int open_special(void) {
  if (epoll_create1(EPOLL_CLOEXEC) != 8 || eventfd(5, EFD_NONBLOCK) != 9) return 20;
  if (timerfd_create(CLOCK_MONOTONIC, 0) != 10) return 21;
  struct itimerspec it = { { 2, 0 }, { 1000, 500 } };
  timerfd_settime(10, 0, &it, NULL);
  sigset_t s;
  sigemptyset(&s); sigaddset(&s, SIGUSR2);
  if (signalfd(-1, &s, 0) != 11 || syscall(SYS_pidfd_open, getpid(), 0) != 12) return 22;
  if (eventfd(3, EFD_SEMAPHORE) != 13) return 23;
  struct epoll_event ev = { EPOLLIN | EPOLLET, { .u64 = 0x1122334455667788ULL } };
  if (epoll_ctl(8, EPOLL_CTL_ADD, 9, &ev) != 0) return 24;
  ev.events = EPOLLIN; ev.data.u64 = 6u;
  if (epoll_ctl(8, EPOLL_CTL_ADD, 6, &ev) != 0) return 25;
  struct flock fl = { .l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 100, .l_len = 10 };
  if (fcntl(0, F_SETLK, &fl) != 0 || flock(3, LOCK_EX) != 0) return 26;
  return 0;
}

/* A pair of the program that has a descriptor in its queue: that cannot be made again. */
static int fd_on_its_way(void) {
  int sv[2];
  uint64_t label = AYANA_COLD_LABEL(1ULL);
  union { struct cmsghdr h; char room[CMSG_SPACE(sizeof(int))]; } u;
  memset(&u, 0, sizeof(u));
  struct iovec io = { (void *)(uintptr_t)"x", 1u };
  struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = u.room, .msg_controllen = sizeof(u.room) };
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 0;
  for (int i = 0; i < 2; i++) {
    if (setsockopt(sv[i], SOL_SOCKET, AYANA_COLD_LABEL_OPT, &label, sizeof(label)) != 0) return 0;
  }
  u.h.cmsg_level = SOL_SOCKET;
  u.h.cmsg_type = SCM_RIGHTS;
  u.h.cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(&u.h), &sv[0], sizeof(int));
  return sendmsg(sv[0], &mh, 0) == 1;
}

static int child_main(const char *mode, const char *root) {
  int pg = getpagesize();
  struct ayana_header_page *h = (struct ayana_header_page *)map_at(AYANA_HEADER_ADDR_64, 0x8000);
  uint8_t *slot = (uint8_t *)map_at(AYANA_STACK_POOL_ADDR_64, 3u * AYANA_SLOT_STRIDE);
  uint8_t *tail = (uint8_t *)map_at(AYANA_WINDOW_END_64, 0x4000);
  memset(tail, 0x77, 0x4000); /* the runtime's own variables */
  set_src(&g_src);
  h->magic = AYANA_HEADER_MAGIC;
  h->version = AYANA_HEADER_VERSION;
  h->cold_src = (uint64_t)(uintptr_t)&g_src;
  g_pool.base = AYANA_STACK_POOL_ADDR_64;
  g_pool.carved = 1u;
  struct ayana_thread_slot *sl = (struct ayana_thread_slot *)(void *)(slot + AYANA_SLOT_META_OFF);
  sl->magic = AYANA_SLOT_MAGIC;
  sl->in_use = 1u;
  sl->thread.tid_real = (uint32_t)getpid();
  sl->sig.virt_mask = 0x10000ULL;
  strcpy(g_exe, "/bin/prog");
  strcpy(g_uts.nodename, "box");
  g_creds.ruid = 1000u;
  g_brk.base = 0x30000000ULL; g_brk.cur = 0x30000010ULL; g_brk.mapped_end = 0x30001000ULL;
  g_fdp.virt_cur = 512ULL; g_fdp.virt_max = g_fdp.reserved_floor = 900ULL;
  g_sigs.actions[9].handler = 0x401000ULL;

  char p[512];
  for (int i = 0; i < 100; i++) if (i != 1) close(i);
  /* Whatever started the tests may have left descriptors open; 100 is outpipe's. */
  (void)syscall(SYS_close_range, strcmp(mode, "outpipe") ? 100u : 101u, ~0u, 0u);
  if (chdir(root) != 0) return 1;
  int f = open("data", O_RDONLY);                    /* 0 */
  if (f != 0 || lseek(f, 7, SEEK_SET) != 7) return 2;
  if (dup3(f, 5, O_CLOEXEC) != 5) return 3;
  int f2 = open("data", O_RDONLY);                   /* 2: same place, own position */
  if (f2 != 2 || lseek(f2, 7, SEEK_SET) != 7) return 4;
  if (open("log", O_WRONLY | O_APPEND) != 3) return 5;
  if (open("/dev/null", O_RDWR) != 4) return 6;
  int pi[2];
  if (pipe(pi) != 0 || write(pi[1], "unread", 6) != 6) return 7; /* 6, 7 */
  uint8_t *m = (uint8_t *)map_at(HEAP_AT, (size_t)(16 * pg));
  for (int i = 0; i < pg; i++) m[2 * pg + i] = (uint8_t)(i * 7 + (i >> 5));
  strcpy((char *)m + 5 * pg, "text");
  mprotect(m + 5 * pg, (size_t)pg, PROT_READ);

  if (!strcmp(mode, "socket") && !fd_on_its_way()) return 9;
  if (!strcmp(mode, "plain")) { /* a file it both reads and writes */
    int h = open("held", O_RDWR | O_CREAT, 0644);
    fcntl(h, F_DUPFD, 70);
    close(h);
  }
  if (!strcmp(mode, "odd-fd")) (void)!syscall(SYS_userfaultfd, 1 /* UFFD_USER_MODE_ONLY */);
  if (!strcmp(mode, "inotify")) {
    int w = inotify_init1(IN_NONBLOCK);
    inotify_rm_watch(w, inotify_add_watch(w, "/", IN_CREATE));
    inotify_add_watch(w, "/", IN_DELETE);
    fcntl(w, F_DUPFD, 60);
  }
  if (!strcmp(mode, "unwatched")) { /* it watches a file whose number is gone */
    struct epoll_event ev = { EPOLLIN, { .u64 = 0 } };
    epoll_ctl(epoll_create1(0), EPOLL_CTL_ADD, 7, &ev);
    dup2(7, 9);
    close(7);
  }
  if (!strcmp(mode, "threads")) more_threads(slot, 2u, 2u);
  if (!strcmp(mode, "noslot")) more_threads(slot, 2u, 1u);
  if (!strcmp(mode, "special")) { int r = open_special(); if (r) return r; }
  if (!strcmp(mode, "vanon")) mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (!strcmp(mode, "deleted")) { int d = open("gone", O_RDWR | O_CREAT, 0600); (void)d; unlink("gone"); }
  if (!strcmp(mode, "foreign")) (void)!open("/proc/version", O_RDONLY);
  if (!strcmp(mode, "vforeign")) {
    snprintf(p, sizeof(p), "%s.outside", root);
    int d = open(p, O_RDONLY);
    mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, d, 0);
    close(d);
  }
  if (!strcmp(mode, "vshared")) {
    int d = open("shared", O_RDWR);
    strcpy((char *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, d, 0), "through memory");
    close(d);
  }
  if (!strcmp(mode, "vlocked")) mlock(m, (size_t)pg);
  if (!strcmp(mode, "vcode")) { /* own change to a file's code page */
    int d = open("data", O_RDONLY);
    uint8_t *c = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, d, 0);
    c[0] = 1;
    mprotect(c, 4096, PROT_READ | PROT_EXEC);
    close(d);
  }
  if (!strcmp(mode, "outpipe")) { char c; close(pi[1]); dup2(100, 8); (void)c; }
  if (!strcmp(mode, "off")) g_src.enabled = 0u;
  if (!strcmp(mode, "keys")) g_src.keys_off = 0u;
  if (!strcmp(mode, "block")) h->cold_block = 1u;
  if (!strcmp(mode, "deferred")) sl->sig.deferred_count = 1u;
  if (!strcmp(mode, "inside")) sl->sig.in_runtime = 1u;
  if (!strcmp(mode, "image")) g_src.image_end = 0ULL;
  if (!strcmp(mode, "floor")) g_fdp.reserved_floor = 0ULL;
  if (!strcmp(mode, "pending")) {
    sigset_t s;
    sigemptyset(&s); sigaddset(&s, SIGUSR1);
    sigprocmask(SIG_BLOCK, &s, NULL);
    kill(getpid(), SIGUSR1);
  }
  if (!strcmp(mode, "many")) { /* more than the 256 mappings and 128 descriptors of format 1 */
    for (int i = 0; i < 300; i++) {
      mprotect((uint8_t *)map_at(HEAP_AT + 0x10000000ULL + (uint64_t)i * 0x10000ULL, 4096), 4096,
               (i & 1) ? PROT_READ : (PROT_READ | PROT_WRITE));
      if (dup2(4, 100 + i) < 0) return 8;
    }
  }
  close(100);
  if (!strcmp(mode, "many")) dup2(4, 100);
  if (!strcmp(mode, "slow")) sl->sig.in_runtime = 1u;
  close(1); /* the parent sees the end of this pipe: ready */
  if (!strcmp(mode, "slow")) { /* a long way to the end of a call: 45 ms of work once asked */
    struct timespec a, b;
    while (__atomic_load_n(&h->stop_state, __ATOMIC_ACQUIRE) == 0ULL) sched_yield();
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
    do clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
    while ((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec) < 45000000LL);
    sl->sig.in_runtime = 0u;
  }
#if defined(__x86_64__)
  if (!strcmp(mode, "odd")) { /* stands where no arm64 program can */
    for (;;) {
      long r = 34; /* pause */
      __asm__ volatile(".p2align 2\n\tnop\n\tsyscall" : "+a"(r) : : "rcx", "r11", "memory");
    }
  }
#endif
  for (;;) pause();
  return 0;
}

/* ---- Parent ---------------------------------------------------------------- */

static struct hold_set *g_hold;

static int no_entry(void *ud, uint32_t tid) { (void)ud; (void)tid; return HOLD_L_UNKNOWN; }
static void no_notify(void *ud, uint32_t pid, uint32_t state) { (void)ud; (void)pid; (void)state; }

static int op_hold(void *ud, uint32_t rpid, uint64_t start) {
  (void)ud;
  return hold_add(g_hold, rpid, start, HOLD_R_SNAPSHOT);
}

static int op_held(void *ud, uint32_t rpid) {
  int st = 0;
  (void)ud;
  pid_t w;
  while ((w = waitpid(-1, &st, __WALL | WNOHANG)) > 0) (void)hold_event(g_hold, w, st);
  return hold_state(g_hold, rpid);
}

static void op_unhold(void *ud, uint32_t rpid) {
  (void)ud;
  hold_drop(g_hold, rpid, HOLD_R_SNAPSHOT);
}

static int op_regs(void *ud, uint32_t rpid, uint32_t tid, struct keeper_cold_regs *out) {
  (void)ud; (void)rpid;
  memset(out, 0, sizeof(*out));
  uint64_t r[34];
  struct iovec io = { r, sizeof(r) };
  int rc = 0;
#if defined(__x86_64__)
  if (ptrace(PTRACE_GETREGSET, tid, (void *)1UL, &io) != 0) rc = -EIO;
  memcpy(out->gpr, r, 27u * 8u);
  out->gpr[31] = r[19];
  out->gpr[32] = r[16];
#else
  if (ptrace(PTRACE_GETREGSET, tid, (void *)1UL, &io) != 0) rc = -EIO;
  memcpy(out->gpr, r, sizeof(r));
#endif
  return rc;
}

struct saved {
  pid_t pid;
  uint32_t gen;
  uint32_t reason;
  uint8_t *meta;
  uint64_t meta_len;
  uint64_t recs;
  uint64_t meta_off;
  char path[512];
  int rc;
};

static uint32_t g_next_gen = 1u;
static int g_outside_pipe = -1;

static pid_t start_child(const char *mode) {
  int p[2];
  if (pipe(p) != 0) return -1;
  fflush(NULL);
  pid_t c = fork();
  if (c == 0) {
#ifdef PR_SET_PTRACER
    (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0); /* the keeper is no parent of ours */
#endif
    dup2(p[1], 1);
    if (g_outside_pipe >= 0) dup2(g_outside_pipe, 100);
    execl(in_root("/bin/prog"), "prog", "--child", mode, g_root, (char *)NULL);
    _exit(99);
  }
  close(p[1]);
  char b = 0;
  ssize_t r = read(p[0], &b, 1);
  close(p[0]);
  (void)r;
  for (int i = 0; !strcmp(mode, "odd") && i < 2000; i++) { /* ready is not yet asleep */
    char path[64], line[256] = "";
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)c);
    FILE *f = fopen(path, "r");
    if (f) { if (!fgets(line, sizeof(line), f)) line[0] = '\0'; fclose(f); }
    if (strstr(line, ") S ")) break;
    usleep(1000);
  }
  if (!strcmp(mode, "stopped")) {
    int st = 0;
    kill(c, SIGSTOP);
    waitpid(c, &st, WUNTRACED);
    if (!WIFSTOPPED(st)) return -1;
  }
  return c;
}

static uint64_t g_room = UINT64_MAX;

static void save_child(const char *mode, struct saved *s) {
  memset(s, 0, sizeof(*s));
  s->reason = 9999u;
  s->rc = -1;
  s->gen = g_next_gen++;
  s->pid = start_child(mode);
  if (s->pid <= 0) { fprintf(stderr, "  child %s did not start\n", mode); return; }
  snprintf(s->path, sizeof(s->path), "%s/.ayana/snapshots/snap_%u.aysn", g_root, s->gen);
  int fd = open(s->path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  struct ayana_snap_header h;
  memset(&h, 0, sizeof(h));
  h.magic = AYANA_SNAP_MAGIC; h.version = AYANA_SNAP_VERSION; h.generation = s->gen;
  h.flags = AYANA_SNAP_F_CONSISTENT;
  h.page_size = (uint32_t)getpagesize();
  ssize_t w = write(fd, &h, sizeof(h));
  (void)w;
  struct hold_env henv = { NULL, no_entry, no_notify };
  if (!g_hold) g_hold = hold_new(&henv);
  struct keeper_cold_ops ops = { NULL, op_hold, op_unhold, op_held, op_regs, NULL };
  struct keeper_cold *cs = keeper_cold_begin(g_root, -1, s->gen, &ops);
  struct keeper_cold_row row = { (uint32_t)s->pid, 1u, 1u, 1u, 0u, 0u, 0u, { { 1u, 1u, 1u, 1u, 1u } } };
  pid_t pids[4];
  uint64_t starts[4];
  s->rc = keeper_cold_add(cs, &row);
  if (s->rc == 0 && !keeper_cold_freeze(cs)) s->rc = -EBUSY;
  if (s->rc == 0 && keeper_cold_unsettled(cs, pids, starts, 4u) > 0u) (void)keeper_cold_settle(cs);
  if (s->rc == 0) s->rc = keeper_cold_write(cs, fd, &h, g_room);
  w = pwrite(fd, &h, sizeof(h), 0);
  (void)keeper_cold_release(cs, s->rc == 0);
  keeper_cold_end(cs);
  if (s->rc == 0) s->rc = keeper_cold_load(fd, h.page_size, &s->meta, &s->meta_len);
  if (s->rc == 0) {
    struct ayana_cold_trailer t;
    struct stat st;
    fstat(fd, &st);
    if (pread(fd, &t, sizeof(t), st.st_size - (off_t)sizeof(t)) == (ssize_t)sizeof(t)) {
      s->recs = t.rec_count;
      s->meta_off = t.meta_off;
    }
    uint64_t off = 0;
    struct ayana_cold_rec r;
    const uint8_t *p;
    while (ayana_cold_next(s->meta, s->meta_len, &off, &r, &p) == 1) {
      if (r.type == AYANA_COLD_R_PROC) s->reason = ((const struct ayana_cold_proc *)(const void *)p)->reason;
    }
  }
  close(fd);
  (void)keeper_cold_set_current(g_root, s->gen, NULL);
}

static void end_child(struct saved *s) {
  if (s->pid > 0) { kill(s->pid, SIGKILL); waitpid(s->pid, NULL, 0); }
  s->pid = 0;
}

static uint8_t *rec_find(struct saved *s, uint32_t type, uint32_t sub, uint32_t nth, uint64_t *len) {
  uint64_t off = 0;
  struct ayana_cold_rec r;
  const uint8_t *p;
  while (ayana_cold_next(s->meta, s->meta_len, &off, &r, &p) == 1) {
    if (r.type == type && (!sub || r.sub == sub) && nth-- == 0u) {
      if (len) *len = r.len;
      return (uint8_t *)(uintptr_t)p;
    }
  }
  return NULL;
}

static struct ayana_cold_fd *fd_rec(struct saved *s, int fd) {
  struct ayana_cold_fd *f;
  for (uint32_t i = 0; (f = (struct ayana_cold_fd *)(void *)rec_find(s, AYANA_COLD_R_FD, 0, i, NULL)); i++) {
    if (f->fd == fd) return f;
  }
  return NULL;
}

static void test_save_plain(void) {
  struct saved s;
  save_child("plain", &s);
  check("cold-1: a plain process is saved as resumable", s.rc == 0 && s.reason == AYANA_COLD_OK);
  if (s.rc != 0 || s.reason != AYANA_COLD_OK) {
    fprintf(stderr, "  rc=%d reason=%u %s\n", s.rc, s.reason, ayana_cold_reason_str(s.reason));
    end_child(&s);
    return;
  }
  struct ayana_cold_fd *a = fd_rec(&s, 0), *b = fd_rec(&s, 5), *c = fd_rec(&s, 2), *d = fd_rec(&s, 3);
  struct ayana_cold_fd *n = fd_rec(&s, 4), *pr = fd_rec(&s, 6), *pw = fd_rec(&s, 7);
  check("cold-1: a file keeps its path inside the root and its position",
        a && a->kind == AYANA_COLD_FK_FILE && a->pos == 7u && a->path_len == 5u &&
        !memcmp(a + 1, "/data", 5));
  check("cold-1: dup shares the open file, a second open does not",
        a && b && c && a->ofd == b->ofd && a->ofd != c->ofd && b->cloexec == 1u && a->cloexec == 0u);
  check("cold-1: status flags are recorded", d && (d->oflags & O_APPEND) && (d->oflags & O_ACCMODE) == O_WRONLY);
  check("cold-1: a plain device is recorded by name", n && n->kind == AYANA_COLD_FK_DEVICE);
  struct ayana_cold_pipe *pp = (struct ayana_cold_pipe *)(void *)rec_find(&s, AYANA_COLD_R_PIPE, 0, 0, NULL);
  char buf[8] = "";
  int fd = open(s.path, O_RDONLY);
  if (pp && pread(fd, buf, 6, (off_t)pp->file_off) != 6) buf[0] = 0;
  check("cold-1: a pipe keeps both ends and the data nobody has read",
        pr && pw && pr->kind == AYANA_COLD_FK_PIPE_R && pw->kind == AYANA_COLD_FK_PIPE_W &&
        pp && pp->ino == pr->ino && pp->data_len == 6u && !strcmp(buf, "unread"));
  int left = 0;
  char lp[64];
  snprintf(lp, sizeof(lp), "/proc/%d/fd/6", s.pid);
  int rd = open(lp, O_RDONLY | O_NONBLOCK);
  if (rd >= 0) left = (int)read(rd, buf, 8);
  close(rd);
  check("cold-1: looking into the pipe left its data there", left == 6);

  uint64_t plen = 0;
  struct ayana_cold_page *pg = (struct ayana_cold_page *)(void *)rec_find(&s, AYANA_COLD_R_PAGES, 0, 0, &plen);
  int good = 0, ro = 0, zero = 0, window = 0;
  uint64_t ps = (uint64_t)getpagesize();
  uint8_t *win = malloc(AYANA_SNAP_WINDOW), *raw = win, *st = malloc(ps);
  for (uint64_t i = 0; pg && i < plen / sizeof(*pg); i++) {
    if (pread(fd, st, pg[i].stored_len, (off_t)pg[i].file_off) > 0) {
      raw = win + pg[i].back * ps;
      if (pg[i].kind == AYANA_PAGE_RAW) memcpy(raw, st, ps);
      else if (ayana_snap_unpack(st, pg[i].stored_len, raw, (uint32_t)ps, (uint32_t)(pg[i].back * ps)) != 0) memset(raw, 0, ps);
    }
    if (pg[i].vaddr == HEAP_AT + 2 * ps) {
      good = raw[100] == (uint8_t)(700 + 3) && raw[ps - 1] == (uint8_t)((ps - 1) * 7 + ((ps - 1) >> 5));
    }
    if (pg[i].vaddr == HEAP_AT + 5 * ps) ro = 1;
    if (pg[i].vaddr == HEAP_AT + 3 * ps) zero = 1;
  }
  struct ayana_cold_vma *v;
  for (uint32_t i = 0; (v = (struct ayana_cold_vma *)(void *)rec_find(&s, AYANA_COLD_R_VMA, 0, i, NULL)); i++) {
    if (v->start < AYANA_WINDOW_END_64 + 0x4000ULL && v->end > AYANA_WINDOW_BASE_64) window = 1;
  }
  check("cold-1: memory content is saved", good);
  check("cold-1: pages that are read-only by now are saved too", ro);
  check("cold-1: untouched pages take no room", !zero);
  check("cold-1: the runtime's own memory is not saved as the program's", !window);
  free(win); free(st);
  close(fd);
  struct ayana_cold_proc *p = (struct ayana_cold_proc *)(void *)rec_find(&s, AYANA_COLD_R_PROC, 0, 0, NULL);
  struct ayana_cold_sig *sg = (struct ayana_cold_sig *)(void *)rec_find(&s, AYANA_COLD_R_SIG, 0, 0, NULL);
  struct ayana_cold_thread *th = (struct ayana_cold_thread *)(void *)rec_find(&s, AYANA_COLD_R_THREAD, 0, 0, NULL);
  struct ayana_cold_cred *cr = (struct ayana_cold_cred *)(void *)rec_find(&s, AYANA_COLD_R_CRED, 0, 0, NULL);
  check("cold-1: identity, brk, names, signals and mask are the engine's",
        p && sg && th && cr && p->brk_cur == 0x30000010ULL && !strcmp(p->nodename, "box") &&
        p->nofile_cur == 512u && p->generation == 5u && sg->act[9].handler == 0x401000ULL &&
        th->sig_mask == 0x10000ULL && cr->ruid == 1000u);
  uint8_t t1[65536], t2[65536];
  uint64_t seen = 0ULL;
  struct ayana_snap_header sh;
  fd = open(s.path, O_RDWR);
  check("cold-1: verify accepts the file", keeper_cold_verify(fd, (uint32_t)ps, t1, t2, &seen) == 0);
  check("cold-1: the header counts the pages", pread(fd, &sh, sizeof(sh), 0) == (ssize_t)sizeof(sh) &&
        sh.proc_count == 1u && seen > 0u && sh.total_pages == seen && p && p->page_count == seen);
  uint8_t x;
  if (pg && pread(fd, &x, 1, (off_t)pg[0].file_off) == 1) {
    x ^= 1;
    ssize_t w = pwrite(fd, &x, 1, (off_t)pg[0].file_off);
    (void)w;
    check("cold-1: verify finds one changed bit in a page", keeper_cold_verify(fd, (uint32_t)ps, t1, t2, &seen) != 0);
  }
  close(fd);
  char plan[4096];
  keeper_cold_format_plan(s.meta, s.meta_len, plan, sizeof(plan));
  check("cold-1: the plan names the program and its verdict",
        strstr(plan, "pid=1 ppid=0 exe=/bin/prog verdict=resume") != NULL);
  end_child(&s);
  free(s.meta);
}

static char state_of(pid_t pid) {
  char path[64], b[512];
  snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
  int fd = open(path, O_RDONLY);
  ssize_t n = read(fd, b, sizeof(b) - 1u);
  close(fd);
  if (n <= 0) return 0;
  b[n] = '\0';
  char *p = strrchr(b, ')');
  return p ? p[2] : 0;
}

/* A program must not find out: no stop and no continuation for its parent. */
static void test_save_unseen(void) {
  struct saved s;
  save_child("plain", &s);
  struct ayana_cold_proc *p = s.meta ? (struct ayana_cold_proc *)(void *)rec_find(&s, AYANA_COLD_R_PROC, 0, 0, NULL) : NULL;
  int st = 0;
  usleep(20000);
  check("cold-1: the parent is told nothing about the stop",
        waitpid(s.pid, &st, WNOHANG | WUNTRACED | WCONTINUED) == 0 && state_of(s.pid) == 'S');
  check("cold-1: and no job control stop is saved", p && !(p->flags & AYANA_COLD_PF_STOPPED));
  end_child(&s);
  free(s.meta);
  save_child("stopped", &s);
  p = s.meta ? (struct ayana_cold_proc *)(void *)rec_find(&s, AYANA_COLD_R_PROC, 0, 0, NULL) : NULL;
  usleep(20000);
  check("cold-1: a stopped job is saved as stopped", p && s.reason == AYANA_COLD_OK && (p->flags & AYANA_COLD_PF_STOPPED));
  check("cold-1: and stays stopped, without a second report",
        waitpid(s.pid, &st, WNOHANG | WUNTRACED | WCONTINUED) == 0 && state_of(s.pid) == 'T');
  kill(s.pid, SIGCONT);
  usleep(20000);
  check("cold-1: until it is continued", state_of(s.pid) == 'S');
  end_child(&s);
  free(s.meta);
}

static void test_save_refusals(void) {
  static const struct { const char *mode; uint32_t reason; } t[] = {
    { "socket", AYANA_COLD_X_FD_SOCKET },   { "odd-fd", AYANA_COLD_X_FD_ANON },
    { "unwatched", AYANA_COLD_X_FD_WATCH }, { "noslot", AYANA_COLD_X_THREADS },
    { "deleted", AYANA_COLD_X_FD_DELETED },
    { "foreign", AYANA_COLD_X_FD_FOREIGN }, { "vforeign", AYANA_COLD_X_VMA_FOREIGN },
    { "vanon", AYANA_COLD_X_VMA_SHARED },   { "vlocked", AYANA_COLD_X_VMA_FLAGS },
    { "vcode", AYANA_COLD_X_PAGES },        { "outpipe", AYANA_COLD_X_FD_PIPE },
    { "off", AYANA_COLD_X_DISABLED },       { "keys", AYANA_COLD_X_PAC },
    { "block", AYANA_COLD_X_FEATURE },      { "inside", AYANA_COLD_X_IN_RUNTIME },
    { "deferred", AYANA_COLD_X_SIGNAL },    { "pending", AYANA_COLD_X_SIGNAL },
    { "image", AYANA_COLD_X_MAPS },
    { "floor", AYANA_COLD_X_RUNTIME },
  };
  int p[2];
  if (pipe(p) != 0) return;
  for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
    struct saved s;
    char name[96];
    g_outside_pipe = !strcmp(t[i].mode, "outpipe") ? p[0] : -1;
    save_child(t[i].mode, &s);
    g_outside_pipe = -1;
    snprintf(name, sizeof(name), "cold-1: refused with its own reason: %s", t[i].mode);
    check(name, s.rc == 0 && s.reason == t[i].reason);
    if (s.reason != t[i].reason) {
      fprintf(stderr, "  %s: rc=%d reason=%u %s\n", t[i].mode, s.rc, s.reason, ayana_cold_reason_str(s.reason));
    }
    end_child(&s);
    free(s.meta);
  }
  close(p[0]);
  close(p[1]);
  struct saved s;
  save_child("slow", &s);
  check("cold-1: one that needs a while to come out of a call is waited for", s.rc == 0 && s.reason == AYANA_COLD_OK);
  end_child(&s);
  free(s.meta);
#if defined(__x86_64__)
  save_child("odd", &s);
  check("cold-1: an odd program counter is fine where instructions have any length",
        s.rc == 0 && s.reason == AYANA_COLD_OK);
  if (s.rc == 0) {
    struct ayana_cold_container *ct = (struct ayana_cold_container *)(void *)rec_find(&s, AYANA_COLD_R_CONTAINER, 0, 0, NULL);
    ct->arch = AYANA_COLD_ARCH_AARCH64;
    check("cold-1: and refused for arm64",
          ayana_cold_validate(s.meta, s.meta_len, s.recs, (uint32_t)getpagesize(), s.meta_off) != 0);
  }
  end_child(&s);
  free(s.meta);
#endif
  save_child("many", &s);
  struct ayana_cold_proc *pr = s.meta ? (struct ayana_cold_proc *)(void *)rec_find(&s, AYANA_COLD_R_PROC, 0, 0, NULL) : NULL;
  check("cold-1: nothing is cut off at 256 mappings and 128 descriptors",
        pr && s.reason == AYANA_COLD_OK && pr->vma_count > 300u && pr->fd_count == 307u);
  end_child(&s);
  free(s.meta);
  save_child("inotify", &s);
  struct ayana_cold_fd *w = s.meta ? fd_rec(&s, 60) : NULL;
  struct ayana_cold_note *n = (w && w->path_len == sizeof(*n)) ? (struct ayana_cold_note *)(void *)(w + 1) : NULL;
  check("cold-1: a watch of files keeps its number, also when nobody noted its path",
        s.reason == AYANA_COLD_OK && n && w->kind == AYANA_COLD_FK_INOTIFY && n->wd == 2 && n->mask == IN_DELETE &&
        n->path_len == 0u);
  end_child(&s);
  free(s.meta);
  struct stat st;
  g_room = 4096u;
  save_child("many", &s);
  g_room = UINT64_MAX;
  check("cold-1: memory that would leave the phone without room is not written",
        s.rc == -ENOSPC && stat(s.path, &st) == 0 && st.st_size <= 4096);
  end_child(&s);
  free(s.meta);
}

static void test_save_threads(void) {
  struct saved s;
  save_child("threads", &s);
  struct ayana_cold_proc *p = s.meta ? (struct ayana_cold_proc *)(void *)rec_find(&s, AYANA_COLD_R_PROC, 0, 0, NULL) : NULL;
  struct ayana_cold_thread *t[4] = { NULL, NULL, NULL, NULL };
  for (uint32_t i = 0u; p && i < 4u; i++) {
    t[i] = (struct ayana_cold_thread *)(void *)rec_find(&s, AYANA_COLD_R_THREAD, 0, i, NULL);
  }
  check("cold-1: a process with threads is saved as resumable", s.rc == 0 && s.reason == AYANA_COLD_OK);
  if (s.reason != AYANA_COLD_OK) fprintf(stderr, "  rc=%d %s\n", s.rc, ayana_cold_reason_str(s.reason));
  check("cold-1: all three of them, its own first and the others in order",
        p && p->thread_count == 3u && t[2] && !t[3] && t[0]->tid_virt == p->vpid &&
        t[1]->tid_virt == 49u && t[2]->tid_virt == 50u);
  if (t[2] && !t[3]) {
    check("cold-1: each with its name, mask and address to clear",
          !strcmp(t[2]->comm, "worker-a") && !strcmp(t[1]->comm, "worker-b") &&
          t[2]->clear_tid == THREADS_AT && t[1]->clear_tid == THREADS_AT + 16u &&
          t[2]->sig_mask == 0x100ULL && t[1]->sig_mask == 0x200ULL);
    uint64_t *g1 = (uint64_t *)(void *)rec_find(&s, AYANA_COLD_R_REGSET, 1, 1, NULL);
    uint64_t *g2 = (uint64_t *)(void *)rec_find(&s, AYANA_COLD_R_REGSET, 1, 2, NULL);
    check("cold-1: and its own registers", g1 && g2 && g2[31] > THREADS_AT && g2[31] <= THREADS_AT + 0x10000u &&
          g1[31] > THREADS_AT + 0x10000u && g1[31] <= THREADS_AT + 0x20000u);
    uint32_t ps = (uint32_t)getpagesize(), keep = t[1]->tid_virt;
#define THREADS_BAD() (ayana_cold_validate(s.meta, s.meta_len, s.recs, ps, s.meta_off) != 0)
    check("cold-3: (control) three threads", !THREADS_BAD());
    t[1]->tid_virt = 50u;
    check("cold-3: refused: one number for two threads", THREADS_BAD());
    t[1]->tid_virt = p->vpid;
    check("cold-3: refused: a thread with the number of the process", THREADS_BAD());
    t[1]->tid_virt = keep;
    t[1]->clear_tid = AYANA_WINDOW_BASE_64;
    check("cold-3: refused: a thread that clears a word of the runtime", THREADS_BAD());
    t[1]->clear_tid = 0u;
    memset(t[1]->comm, 'x', sizeof(t[1]->comm));
    check("cold-3: refused: a thread name without an end", THREADS_BAD());
    t[1]->comm[15] = '\0';
    p->thread_count = 2u;
    check("cold-3: refused: more threads than counted", THREADS_BAD());
    p->thread_count = 4u;
    check("cold-3: refused: fewer threads than counted", THREADS_BAD());
#undef THREADS_BAD
  }
  end_child(&s);
  free(s.meta);

  /* bionic: mov x8, #101; svc. Others keep the number where nobody sees it. */
  static const uint32_t near[4] = { 0xaa0203e2u, 0xd2800ca8u, 0xaa0303e3u, 0xd503201fu };
  static const uint32_t far[4] = { 0xaa0203e2u, 0xaa0a03e8u, 0xaa0303e3u, 0xd503201fu };
  static const uint32_t rd3[4] = { 0xd28007e8u, 0xd503201fu, 0xd503201fu, 0xd503201fu };
  uint64_t g[8] = { 0u, 0u, 0x7000000u, 0u, 0u, 0u, 0u, 0u };
  check("cold-5: the call before restart_syscall is read from the code", ayana_cold_restarted_nr(near, 4u, g) == 101);
  check("cold-5: or known by what it got: clock_nanosleep", ayana_cold_restarted_nr(far, 4u, g) == 115);
  g[0] = 0x7000100u; g[1] = 0x7000200u;
  check("cold-5: nanosleep", ayana_cold_restarted_nr(far, 4u, g) == 101);
  g[1] = 0x189u; g[3] = 0x7000200u;
  check("cold-5: futex", ayana_cold_restarted_nr(far, 4u, g) == 98);
  check("cold-5: a call that never goes on this way", ayana_cold_restarted_nr(rd3, 4u, g) == -1);
}

static uint32_t decide(void);
static int refused(uint32_t why);

static uint64_t lock_of(struct saved *s, uint32_t kind, struct ayana_cold_lock *out) {
  struct ayana_cold_lock *l;
  uint64_t n = 0u;
  for (uint32_t i = 0; (l = (struct ayana_cold_lock *)(void *)rec_find(s, AYANA_COLD_R_LOCK, 0, i, NULL)); i++) {
    if (l->kind == kind) { *out = *l; n++; }
  }
  return n;
}

static void test_save_special(void) {
  struct saved s;
  save_child("special", &s);
  check("cold-1: event descriptors and locks are saved", s.rc == 0 && s.reason == AYANA_COLD_OK);
  if (s.reason != AYANA_COLD_OK) fprintf(stderr, "  rc=%d %s\n", s.rc, ayana_cold_reason_str(s.reason));
  struct ayana_cold_fd *f[14];
  int all = s.meta != NULL;
  for (int i = 8; i < 14 && all; i++) all = (f[i] = fd_rec(&s, i)) != NULL;
  check("cold-1: every one of them", all);
  if (all) {
    struct ayana_cold_watch *w = (struct ayana_cold_watch *)(void *)(f[8] + 1);
    int e = (f[8]->kind == AYANA_COLD_FK_EPOLL && f[8]->cloexec && f[8]->path_len == 2u * sizeof(*w)) ? (w[0].fd == 9 ? 0 : 1) : -1;
    check("cold-1: an epoll set with all it watches",
          e >= 0 && w[e].fd == 9 && w[e].events == (EPOLLIN | EPOLLET | EPOLLERR | EPOLLHUP) &&
          w[e].data == 0x1122334455667788ULL && w[1 - e].fd == 6 && w[1 - e].data == 6u);
    check("cold-1: a counter with its count", f[9]->kind == AYANA_COLD_FK_EVENTFD && f[9]->pos == 5u &&
          f[9]->size == 0u && (f[9]->oflags & O_NONBLOCK));
    check("cold-1: one that counts down by one", f[13]->kind == AYANA_COLD_FK_EVENTFD && f[13]->pos == 3u && f[13]->size == 1u);
    struct ayana_cold_timer *t = (struct ayana_cold_timer *)(void *)(f[10] + 1);
    check("cold-1: a timer with what is left of its time", f[10]->kind == AYANA_COLD_FK_TIMERFD &&
          t->clockid == CLOCK_MONOTONIC && t->expired == 0u && t->interval_ns == 2000000000ULL &&
          t->left_ns > 900000000000ULL && t->left_ns <= 1000000000500ULL);
    check("cold-1: a signal descriptor", f[11]->kind == AYANA_COLD_FK_SIGNALFD && f[11]->pos == 1ULL << (SIGUSR2 - 1));
    check("cold-1: a process descriptor, by the number inside", f[12]->kind == AYANA_COLD_FK_PIDFD && f[12]->pos == 1u);
    struct ayana_cold_lock l;
    check("cold-1: a lock on a part of a file, in only one of its descriptors",
          lock_of(&s, AYANA_COLD_LK_POSIX, &l) >= 1u && l.write == 0u && l.start == 100u && l.len == 10u);
    check("cold-1: a lock on a whole file", lock_of(&s, AYANA_COLD_LK_FLOCK, &l) == 1u && l.fd == 3 && l.write == 1u);
    uint32_t ps = (uint32_t)getpagesize();
#define BAD(p, v) ({ __typeof__(p) o_ = (p); (p) = (v); int r_ = ayana_cold_validate(s.meta, s.meta_len, s.recs, ps, s.meta_off) != 0; (p) = o_; r_; })
    struct ayana_cold_lock *lr = (struct ayana_cold_lock *)(void *)rec_find(&s, AYANA_COLD_R_LOCK, 0, 0, NULL);
    check("cold-3: refused: half an entry of an epoll set", BAD(f[8]->path_len, 24u));
    check("cold-3: refused: a timer without its time", BAD(f[10]->path_len, 16u));
    check("cold-3: refused: a counter with a text", BAD(f[9]->path_len, 8u));
    check("cold-3: refused: a lock of a kind nobody knows", BAD(lr->kind, 4u));
    check("cold-3: refused: a lock on no descriptor", BAD(lr->fd, 900));
    check("cold-3: refused: a lock that wraps around", BAD(lr->len, 1ULL << 63));
#undef BAD
  }
  /* The program must find its counters as they were: they were tried out. */
  char path[64], text[256] = "";
  snprintf(path, sizeof(path), "/proc/%d/fdinfo/13", (int)s.pid);
  int fd = open(path, O_RDONLY);
  ssize_t r = read(fd, text, sizeof(text) - 1u);
  (void)r;
  close(fd);
  check("cold-1: looking changes no counter", strstr(text, "eventfd-count:                3") != NULL);
  end_child(&s);
  free(s.meta);

  save_child("vshared", &s);
  end_child(&s);
  check("cold-1: memory shared with a file is saved", s.rc == 0 && s.reason == AYANA_COLD_OK);
  check("cold-2: and resumed while the file is the same", decide() == AYANA_COLD_REF_NONE);
  int d = open(in_root("/shared"), O_WRONLY);
  ssize_t w = pwrite(d, "through memory", 14, 0);
  check("cold-2: even if it was written with the same bytes", decide() == AYANA_COLD_REF_NONE);
  w = pwrite(d, "T", 1, 0);
  (void)w;
  close(d);
  check("cold-2: but not when they differ", refused(AYANA_COLD_X_FILE));
  free(s.meta);
}

/* ---- The decision ----------------------------------------------------------- */

/* The runtime uses the call numbers of arm64. */
static long gate(long nr, long a, long b, long c, long d, long e, long f) {
  static const short map[][2] = {
    { 25, SYS_fcntl }, { 56, SYS_openat }, { 57, SYS_close }, { 63, SYS_read }, { 64, SYS_write },
    { 67, SYS_pread64 }, { 78, SYS_readlinkat }, { 17, SYS_getcwd }, { 80, SYS_fstat },
    { 29, SYS_ioctl }, { 437, SYS_openat2 }, { 34, SYS_mkdirat }, { 35, SYS_unlinkat },
    { 79, SYS_newfstatat }, { 48, SYS_faccessat }, { 98, SYS_futex }, { 101, SYS_nanosleep },
    { 113, SYS_clock_gettime }, { 172, SYS_getpid }, { 198, SYS_socket }, { 203, SYS_connect },
    { 206, SYS_sendto }, { 207, SYS_recvfrom }, { 211, SYS_sendmsg }, { 212, SYS_recvmsg },
    { 209, SYS_getsockopt }, { 215, SYS_munmap }, { 222, SYS_mmap }, { 160, SYS_uname },
  };
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
    if (map[i][0] != nr) continue;
    long r = syscall(map[i][1], a, b, c, d, e, f);
    return r < 0 ? -errno : r;
  }
  fprintf(stderr, "  gate: unexpected call %ld\n", nr);
  return -ENOSYS;
}

static struct ayana_cold_env g_env;
static uint8_t *g_scratch;

static uint32_t decide_as(uint32_t want_gen, uint32_t root_vpid) {
  static struct ayana_mount_table mt;
  static int root_fd = -1;
  if (root_fd < 0) root_fd = open(g_root, O_PATH | O_DIRECTORY | O_CLOEXEC);
  ayana_mount_init(&mt, g_root, g_root, root_fd);
  struct ayana_cold_src s;
  set_src(&s);
  memset(&g_env, 0, sizeof(g_env));
  g_env.gate = gate;
  g_env.mt = &mt;
  g_env.root_fd = root_fd;
  g_env.page_size = (uint32_t)getpagesize();
  g_env.reserved_floor = 900u;
  g_env.enabled = 1u;
  g_env.keys_off = 1u;
  g_env.text_start = s.text_start;
  g_env.text_end = s.text_end;
  g_env.image_end = s.image_end;
  g_env.want_gen = want_gen;
  g_env.root_vpid = root_vpid;
  g_env.scratch = g_scratch;
  g_env.scratch_len = AYANA_COLD_SCRATCH_SIZE;
  uint32_t r = ayana_cold_open(&g_env);
  if (g_env.snap_fd >= 0) close(g_env.snap_fd);
  return r;
}

static uint32_t decide(void) { return decide_as(0u, 1u); }

static uint32_t root_reason(void) {
  return g_env.plan.root < g_env.plan.count ? g_env.plan.procs[g_env.plan.root].reason : 9999u;
}

static int refused(uint32_t why) { return decide() == AYANA_COLD_REF_ROOT && root_reason() == why; }

/* Rewrite one field of the CONTAINER record, with hashes that fit again. */
static void patch_container(struct saved *s, size_t off, const void *v, size_t n) {
  int fd = open(s->path, O_RDWR);
  uint8_t *m = malloc(s->meta_len);
  memcpy(m, s->meta, s->meta_len);
  memcpy(m + sizeof(struct ayana_cold_rec) + off, v, n);
  struct ayana_cold_trailer t;
  ssize_t w = pread(fd, &t, sizeof(t), (off_t)(s->meta_off + s->meta_len));
  t.meta_hash = ayana_cold_hash(m, s->meta_len);
  w = pwrite(fd, m, s->meta_len, (off_t)s->meta_off);
  w = pwrite(fd, &t, sizeof(t), (off_t)(s->meta_off + s->meta_len));
  (void)w;
  free(m);
  close(fd);
}

static void test_decision(void) {
  struct saved s;
  save_child("plain", &s);
  if (s.rc != 0 || s.reason != AYANA_COLD_OK) { check("cold-2: child saved", 0); end_child(&s); return; }
  check("cold-2: not while the very same process still runs", refused(AYANA_COLD_X_ALIVE));
  end_child(&s);
  check("cold-2: resumed when nothing changed",
        decide() == AYANA_COLD_REF_NONE && g_env.plan.resumed == 1u && g_env.gen == s.gen);
  check("cold-2: a process that is not in the file", decide_as(0u, 77u) == AYANA_COLD_REF_NO_ROOT);

  /* Files read and logs may grow; written ones and mapped code may not change. */
  put_file(in_root("/data.new"), "0123456789 longer content");
  int a = open(in_root("/data"), O_WRONLY | O_APPEND);
  ssize_t w = write(a, "more", 4);
  (void)w;
  close(a);
  check("cold-2: a file open for reading may have grown", decide() == AYANA_COLD_REF_NONE);
  a = open(in_root("/log"), O_WRONLY | O_APPEND);
  w = write(a, "x", 1);
  close(a);
  check("cold-2: a log it only adds to may have grown", decide() == AYANA_COLD_REF_NONE);
  a = open(in_root("/held"), O_WRONLY | O_APPEND);
  w = write(a, "x", 1);
  close(a);
  check("cold-2: a file open for writing must be untouched", refused(AYANA_COLD_X_FILE));
  end_child(&s);
  free(s.meta);

  save_child("plain", &s);
  end_child(&s);
  check("cold-2: resumed from the newer one", decide() == AYANA_COLD_REF_NONE);
  check("cold-2: an older one is history", decide_as(s.gen - 1u, 1u) == AYANA_COLD_REF_OLD);
  check("cold-2: one that never was", decide_as(4000u, 1u) == AYANA_COLD_REF_MISSING);
  chmod(in_root("/bin/prog"), 0711);
  check("cold-2: the program file changed, even if only its ctime", refused(AYANA_COLD_X_FILE));
  chmod(in_root("/bin/prog"), 0755);
  free(s.meta);

  save_child("plain", &s);
  end_child(&s);
  rename(in_root("/data"), in_root("/data.old"));
  put_file(in_root("/data"), "0123456789");
  check("cold-2: another file under the same name", refused(AYANA_COLD_X_FILE));
  unlink(in_root("/data"));
  check("cold-2: a file that is gone", refused(AYANA_COLD_X_FILE));
  char out[512];
  snprintf(out, sizeof(out), "%s.outside", g_root);
  check("cold-2: (setup) symlink out of the root", symlink(out, in_root("/data")) == 0);
  check("cold-2: a symlink out of the root is not followed", refused(AYANA_COLD_X_FILE));
  unlink(in_root("/data"));
  /* Even to the right file: the recorded name was not a symlink. */
  check("cold-2: (setup) symlink inside", symlink("data.old", in_root("/data")) == 0);
  check("cold-2: a symlink in place of the file is refused", refused(AYANA_COLD_X_FILE));
  unlink(in_root("/data"));
  rename(in_root("/data.old"), in_root("/data"));
  free(s.meta);

  save_child("plain", &s);
  end_child(&s);
  char m[128];
  snprintf(m, sizeof(m), "/.ayana/snapshots/changed_%u_1", s.gen);
  put_file(in_root(m), "");
  check("cold-2: it changed the disk afterwards", refused(AYANA_COLD_X_DISK));
  unlink(in_root(m));
  snprintf(m, sizeof(m), "/.ayana/snapshots/changed_%u_2", s.gen);
  put_file(in_root(m), "");
  check("cold-2: another process's change does not count", decide() == AYANA_COLD_REF_NONE);
  keeper_cold_drop_records(g_root);
  check("cold-2: records are dropped with their snapshot", access(in_root(m), F_OK) != 0);

  uint64_t bad = 1ULL;
  patch_container(&s, offsetof(struct ayana_cold_container, vdso_hash), &bad, 8);
  check("cold-2: another vDSO", decide() == AYANA_COLD_REF_KERNEL);
  patch_container(&s, offsetof(struct ayana_cold_container, runtime_hash), &bad, 8);
  check("cold-2: another build of the runtime", decide() == AYANA_COLD_REF_RUNTIME);
  bad = 0ULL;
  patch_container(&s, offsetof(struct ayana_cold_container, runtime_hash), &bad, 8);
  check("cold-2: an unknown build of the runtime", decide() == AYANA_COLD_REF_RUNTIME);
  patch_container(&s, offsetof(struct ayana_cold_container, boot_id), "x", 1);
  check("cold-2: another boot", decide() == AYANA_COLD_REF_REBOOT);
  uint32_t arch = 1u;
  patch_container(&s, 0, &arch, 4);
  check("cold-2: another architecture", decide() == AYANA_COLD_REF_ARCH);
  patch_container(&s, 0, s.meta + 16, 4);
  check("cold-2: (control) the original again", decide() == AYANA_COLD_REF_NONE);

  int fd = open(s.path, O_RDWR);
  uint32_t ver = AYANA_SNAP_VERSION - 1u, fl = 0u;
  w = pwrite(fd, &ver, 4, offsetof(struct ayana_snap_header, version));
  check("cold-2: a file of another version", decide() == AYANA_COLD_REF_RUNTIME);
  ver = AYANA_SNAP_VERSION;
  w = pwrite(fd, &ver, 4, offsetof(struct ayana_snap_header, version));
  w = pwrite(fd, &fl, 4, offsetof(struct ayana_snap_header, flags));
  check("cold-2: an inconsistent snapshot", decide() == AYANA_COLD_REF_INCONSISTENT);
  fl = AYANA_SNAP_F_CONSISTENT;
  w = pwrite(fd, &fl, 4, offsetof(struct ayana_snap_header, flags));
  /* A saved register of another value is well formed; only the hash tells. */
  uint64_t reg = 0, was = 0;
  uint8_t *g0 = rec_find(&s, AYANA_COLD_R_REGSET, AYANA_COLD_NT_PRSTATUS, 0, NULL);
  off_t gat = (off_t)(s.meta_off + (uint64_t)(g0 - s.meta));
  w = pread(fd, &was, 8, gat);
  reg = was ^ 1u;
  w = pwrite(fd, &reg, 8, gat);
  check("cold-2: one changed bit in the process state", decide() == AYANA_COLD_REF_CORRUPT);
  w = pwrite(fd, &was, 8, gat);
  check("cold-2: (control) and back", decide() == AYANA_COLD_REF_NONE);
  char cur[16];
  snprintf(cur, sizeof(cur), "%u\n", s.gen);
  unlink(in_root("/.ayana/snapshots/current"));
  check("cold-2: nothing is resumed without a current one", decide() == AYANA_COLD_REF_MISSING &&
        decide_as(s.gen, 1u) == AYANA_COLD_REF_OLD);
  put_file(in_root("/.ayana/snapshots/current"), cur);
  struct stat st;
  fstat(fd, &st);
  int cut_ok = 1;
  for (off_t cut = st.st_size - 1; cut > 0; cut -= (cut > st.st_size - 200) ? 1 : 1 + cut / 40) {
    if (ftruncate(fd, cut) != 0) break;
    uint32_t r = decide();
    if (r != AYANA_COLD_REF_CORRUPT) { cut_ok = 0; fprintf(stderr, "  cut %ld: %u\n", (long)cut, r); break; }
  }
  check("cold-2: a file cut short anywhere is refused", cut_ok);
  close(fd);
  free(s.meta);
}

/* ---- Hostile metadata --------------------------------------------------------- */

static struct saved g_h;

static int still_valid(void) {
  return ayana_cold_validate(g_h.meta, g_h.meta_len, g_h.recs, (uint32_t)getpagesize(), g_h.meta_off) == 0;
}

/* Put v at p, see that the whole is refused, put the old value back. */
static void hostile(const char *what, void *p, const void *v, size_t n) {
  uint8_t old[64];
  char name[128];
  snprintf(name, sizeof(name), "cold-3: refused: %s", what);
  if (!p) { check(name, 0); return; }
  memcpy(old, p, n);
  memcpy(p, v, n);
  check(name, !still_valid());
  memcpy(p, old, n);
}

#define HOSTILE(what, obj, field, value) do { \
    __typeof__((obj)->field) v_ = (value); \
    hostile(what, (obj) ? (void *)&(obj)->field : NULL, &v_, sizeof(v_)); \
  } while (0)

static void test_hostile(void) {
  save_child("plain", &g_h);
  end_child(&g_h);
  if (g_h.rc != 0 || g_h.reason != AYANA_COLD_OK || !still_valid()) { check("cold-3: child saved", 0); return; }
  uint64_t ps = (uint64_t)getpagesize(), plen = 0;
  struct ayana_cold_proc *p = (struct ayana_cold_proc *)(void *)rec_find(&g_h, AYANA_COLD_R_PROC, 0, 0, NULL);
  struct ayana_cold_vma *v0 = (struct ayana_cold_vma *)(void *)rec_find(&g_h, AYANA_COLD_R_VMA, 0, 0, NULL);
  struct ayana_cold_vma *v1 = (struct ayana_cold_vma *)(void *)rec_find(&g_h, AYANA_COLD_R_VMA, 0, 1, NULL);
  struct ayana_cold_page *pg = (struct ayana_cold_page *)(void *)rec_find(&g_h, AYANA_COLD_R_PAGES, 0, 0, &plen);
  struct ayana_cold_fd *f = fd_rec(&g_h, 0), *f2 = fd_rec(&g_h, 2);
  struct ayana_cold_thread *th = (struct ayana_cold_thread *)(void *)rec_find(&g_h, AYANA_COLD_R_THREAD, 0, 0, NULL);
  uint64_t *gpr = (uint64_t *)(void *)rec_find(&g_h, AYANA_COLD_R_REGSET, 1, 0, NULL);
  struct ayana_cold_pipe *pi = (struct ayana_cold_pipe *)(void *)rec_find(&g_h, AYANA_COLD_R_PIPE, 0, 0, NULL);
  struct ayana_cold_end *en = (struct ayana_cold_end *)(void *)rec_find(&g_h, AYANA_COLD_R_END, 0, 0, NULL);
  struct ayana_cold_cred *cr = (struct ayana_cold_cred *)(void *)rec_find(&g_h, AYANA_COLD_R_CRED, 0, 0, NULL);
  uint8_t *exe = rec_find(&g_h, AYANA_COLD_R_STR, AYANA_COLD_S_EXE, 0, NULL);

  struct { uint64_t a, b; } win = { AYANA_WINDOW_BASE_64, AYANA_WINDOW_BASE_64 + ps };
  /* The last mapping can move up without breaking the order of the others. */
  struct ayana_cold_vma *vl = NULL, *vi;
  for (uint32_t i = 0; (vi = (struct ayana_cold_vma *)(void *)rec_find(&g_h, AYANA_COLD_R_VMA, 0, i, NULL)); i++) {
    if (vi->start < AYANA_WINDOW_BASE_64) vl = vi;
  }
  struct { uint64_t a, b; } hull = { vl->start, AYANA_WINDOW_BASE_64 + 1ULL * ps };
  hostile("a mapping that reaches into the runtime window", &vl->start, &hull, 16);
  hostile("a mapping inside the runtime window", &vl->start, &win, 16);
  check("cold-3: the variables of the runtime above its window are found",
        !ayana_cold_maps_into(g_h.meta, g_h.meta_len, AYANA_WINDOW_BASE_64, AYANA_WINDOW_END_64 + 0x4000ULL));
  struct ayana_cold_vma keep = *vl;
  vl->start = AYANA_WINDOW_END_64; vl->end = AYANA_WINDOW_END_64 + ps;
  check("cold-3: and a mapping over them too",
        ayana_cold_maps_into(g_h.meta, g_h.meta_len, AYANA_WINDOW_BASE_64, AYANA_WINDOW_END_64 + 0x4000ULL));
  *vl = keep;
  HOSTILE("mappings that overlap", v1, start, v0->start);
  HOSTILE("a mapping that ends before it starts", v0, end, v0->start - ps);
  HOSTILE("a mapping of no length", v0, end, v0->start);
  HOSTILE("an address beyond the program's", vl, end, 1ULL << 63);
  HOSTILE("an unaligned mapping", v0, start, v0->start + 1u);
  HOSTILE("an unaligned file offset", v0, offset, 3u);
  HOSTILE("an unknown kind of mapping", v0, kind, 9u);
  HOSTILE("unknown protection bits", v0, prot, 0x100u);
  HOSTILE("a path longer than its record", v0, path_len, v0->path_len + 8u);
  HOSTILE("a path length near the end of the number range", v0, path_len, 0xfffffff0u);
  hostile("a path with ..", (uint8_t *)(v0 + 1), "/../e", 5);
  hostile("a path that is not absolute", (uint8_t *)(v0 + 1), "x", 1);
  hostile("a path with a zero byte", (uint8_t *)(v0 + 1) + 2, "\0", 1);
  hostile("a path with an empty part", (uint8_t *)(v0 + 1) + 1, "/", 1);
  hostile("a program name out of the runtime's directory", exe, "/.ayana/x", 9);
  HOSTILE("page data beyond the end", pg, file_off, g_h.meta_off);
  HOSTILE("page data at an offset that wraps around", pg, file_off, ~0ULL - 8u);
  HOSTILE("page data inside the header", pg, file_off, 0u);
  HOSTILE("a page outside every mapping", pg, vaddr, 0u);
  HOSTILE("an unaligned page", pg, vaddr, pg->vaddr + 1u);
  HOSTILE("pages out of order", pg, vaddr, (pg + 1)->vaddr);
  HOSTILE("a raw page of another size", pg, stored_len, (uint32_t)ps + 1u);
  HOSTILE("an unknown kind of page", pg, kind, 7u);
  HOSTILE("a descriptor twice", f2, fd, 0);
  HOSTILE("a negative descriptor", f, fd, -1);
  HOSTILE("an unknown kind of descriptor", f, kind, 40u);
  HOSTILE("a descriptor without an open file", f, ofd, 0u);
  HOSTILE("a pipe with more data than it holds", pi, data_len, pi->capacity + 1u);
  HOSTILE("pipe data beyond the end", pi, file_off, g_h.meta_off);
  HOSTILE("a stack pointer in the window", (struct { uint64_t v; } *)(void *)(gpr + 31), v, AYANA_WINDOW_BASE_64 + 64u);
  HOSTILE("a program counter in the window", (struct { uint64_t v; } *)(void *)(gpr + 32), v, AYANA_WINDOW_BASE_64);
  HOSTILE("an alternate stack over the window", th, alt_size, 0x7fffffffffffffffULL);
  HOSTILE("an unknown thread state", th, state, 0u);
  HOSTILE("too many groups", cr, ngroups, 33u);
  HOSTILE("a break inside the window", p, brk_base, AYANA_WINDOW_BASE_64);
  HOSTILE("a name without an end", p, vpid, 0u);
  HOSTILE("fewer mappings than counted", p, vma_count, p->vma_count + 1u);
  HOSTILE("fewer descriptors than counted", p, fd_count, p->fd_count + 1u);
  HOSTILE("fewer pages than counted", p, page_count, p->page_count + 1u);
  HOSTILE("a process as its own parent", p, ppid_virt, p->vpid);
  HOSTILE("a file that was not finished", en, complete, 0u);
  HOSTILE("another number of processes", en, proc_count, 2u);
  check("cold-3: another number of records",
        ayana_cold_validate(g_h.meta, g_h.meta_len, g_h.recs + 1u, (uint32_t)ps, g_h.meta_off) != 0);
  check("cold-3: (control) valid again after all of it", still_valid());

  int ok = 1;
  for (uint64_t n = 0; n < g_h.meta_len; n += 8) {
    if (ayana_cold_validate(g_h.meta, n, g_h.recs, (uint32_t)ps, g_h.meta_off) == 0) ok = 0;
  }
  check("cold-3: metadata cut at any place is refused", ok);
  /* Nothing may be read out of bounds, whatever the bytes are. */
  uint8_t *m = (uint8_t *)mmap(NULL, (g_h.meta_len + 2 * ps) & ~(ps - 1), PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint64_t room = (g_h.meta_len + 2 * ps) & ~(ps - 1);
  munmap(m + room - ps, ps); /* the end of the data touches unmapped memory */
  uint8_t *d = m + room - ps - g_h.meta_len;
  struct ayana_cold_plan_proc arr[4];
  struct ayana_cold_plan pl;
  uint32_t seed = 12345u, survived = 0u;
  for (int round = 0; round < 20000; round++) {
    memcpy(d, g_h.meta, g_h.meta_len);
    for (int k = 0; k < 1 + (round & 3); k++) {
      seed = seed * 1664525u + 1013904223u;
      uint64_t at = (seed >> 4) % g_h.meta_len;
      seed = seed * 1664525u + 1013904223u;
      d[at] = (uint8_t)(seed >> 16);
    }
    if (ayana_cold_validate(d, g_h.meta_len, g_h.recs, (uint32_t)ps, g_h.meta_off) != 0) continue;
    survived++;
    if (ayana_cold_plan_init(&pl, arr, 4u, d, g_h.meta_len, 1u) == 0) (void)ayana_cold_plan_finish(&pl, d);
  }
  check("cold-3: 20000 random changes, none reads out of bounds", survived > 0u && survived < 20000u);
  munmap(m, room - ps);

  struct ayana_cold_trailer t = { AYANA_COLD_TRAILER_MAGIC, 0u, 1000u, 800u, 5u, 0u };
  uint64_t fs = 1840u;
  check("cold-3: (control) a trailer that fits", ayana_cold_check_trailer(&t, fs) == 0);
  t.meta_off = ~0ULL - 7u;
  check("cold-3: a trailer with an offset that wraps", ayana_cold_check_trailer(&t, fs) != 0);
  t.meta_off = 1000u; t.meta_len = 808u;
  check("cold-3: a trailer longer than the file", ayana_cold_check_trailer(&t, fs) != 0);
  t.meta_len = 0u;
  check("cold-3: a trailer without metadata", ayana_cold_check_trailer(&t, fs) != 0);
  check("cold-3: a file shorter than a trailer", ayana_cold_check_trailer(&t, 10u) != 0);
  free(g_h.meta);
}

/* ---- Plan ----------------------------------------------------------------------- */

struct pl_in { uint32_t vpid, ppid, pg, sid, flags, reason; };

static _Alignas(8) uint8_t g_pm[16384];

static uint32_t plan_of(const struct pl_in *in, uint32_t n, struct ayana_cold_plan *pl,
                        struct ayana_cold_plan_proc *arr) {
  uint8_t *w = g_pm;
  for (uint32_t i = 0; i < n; i++) {
    struct ayana_cold_rec r = { AYANA_COLD_R_PROC, 0u, sizeof(struct ayana_cold_proc) };
    struct ayana_cold_proc p;
    memset(&p, 0, sizeof(p));
    p.vpid = in[i].vpid; p.rpid = 1000u + in[i].vpid; p.ppid_virt = in[i].ppid;
    p.kpgid = 1000u + in[i].pg; p.ksid = 1000u + in[i].sid;
    p.flags = in[i].flags; p.reason = in[i].reason;
    memcpy(w, &r, sizeof(r)); w += sizeof(r);
    memcpy(w, &p, sizeof(p)); w += sizeof(p);
  }
  uint64_t len = (uint64_t)(w - g_pm);
  if (ayana_cold_plan_init(pl, arr, 16u, g_pm, len, 1u) != 0) return 9999u;
  return ayana_cold_plan_finish(pl, g_pm);
}

static void test_plan(void) {
  struct ayana_cold_plan pl;
  struct ayana_cold_plan_proc a[16];
  const uint32_t Z = AYANA_COLD_PF_ZOMBIE;
  struct pl_in shell[] = {
    { 1, 0, 1, 1, 0, 0 },    /* shell, leads the session */
    { 2, 1, 2, 1, 0, 0 },    /* job leader */
    { 3, 1, 2, 1, 0, 0 },    /* in job 2 */
    { 4, 1, 9, 1, 0, 0 },    /* leader 9 is gone */
    { 5, 4, 9, 1, 0, 0 },
    { 6, 1, 6, 1, Z, 0 },
    { 7, 1, 7, 7, 0, 0 },    /* setsid */
    { 8, 1, 8, 1, 0, AYANA_COLD_X_FD_SOCKET },
    { 10, 8, 8, 1, 0, 0 },   /* child of a refused one */
  };
  check("cold-4: a session is planned", plan_of(shell, 9u, &pl, a) == AYANA_COLD_REF_NONE && pl.resumed == 6u);
  check("cold-4: a member joins the group of its leader", a[2].group == 1u && !a[2].make_group);
  check("cold-4: a group without leader gets one stand-in",
        a[3].make_group == 1u && a[4].make_group == 0u && a[4].group_maker == 3u);
  check("cold-4: an exited process keeps its place", a[5].action == AYANA_COLD_A_ZOMBIE);
  check("cold-4: a session leader makes its session", a[6].new_session == 1u && a[2].new_session == 0u);
  check("cold-4: a refused process ends, its parent goes on",
        a[7].action == AYANA_COLD_A_END && a[0].action == AYANA_COLD_A_RESUME);
  check("cold-4: a child of a refused process does not come back alone",
        a[8].action == AYANA_COLD_A_SKIP && a[8].reason == AYANA_COLD_X_PARENT);
  struct pl_in early[] = { { 1, 0, 1, 1, 0, 0 }, { 2, 1, 2, 2, 0, 0 }, { 3, 2, 1, 1, 0, 0 }, { 4, 2, 2, 2, 0, 0 } };
  check("cold-4: a child from before its parent's setsid is forked before it",
        plan_of(early, 4u, &pl, a) == AYANA_COLD_REF_NONE && a[2].early == 1u && a[3].early == 0u);
  struct pl_in odd[] = { { 1, 0, 1, 1, 0, 0 }, { 2, 1, 2, 5, 0, 0 } };
  check("cold-4: a session that nobody can make again",
        plan_of(odd, 2u, &pl, a) == AYANA_COLD_REF_NONE && a[1].reason == AYANA_COLD_X_SESSION &&
        a[1].action == AYANA_COLD_A_END);
  struct pl_in bad[] = { { 1, 0, 1, 1, 0, AYANA_COLD_X_THREADS }, { 2, 1, 2, 1, 0, 0 } };
  check("cold-4: nothing without the first process", plan_of(bad, 2u, &pl, a) == AYANA_COLD_REF_ROOT);
  struct pl_in two[] = { { 1, 0, 1, 1, 0, 0 }, { 2, 0, 2, 2, 0, 0 }, { 3, 2, 2, 2, 0, 0 } };
  check("cold-4: another session's tree is left alone",
        plan_of(two, 3u, &pl, a) == AYANA_COLD_REF_NONE && pl.resumed == 1u &&
        a[1].action == AYANA_COLD_A_SKIP && a[2].action == AYANA_COLD_A_SKIP);
}

/* ---- Registers -------------------------------------------------------------------- */

static void test_registers(void) {
  struct ayana_cold_live l;
  memset(&l, 0, sizeof(l));
  l.win_base = AYANA_WINDOW_BASE_64; l.win_size = AYANA_WINDOW_SIZE_64;
  l.gate_svc = AYANA_WINDOW_BASE_64 + 0x6f20ULL;
  l.pc = 0x400000ULL; l.sp = 0x7fff0000ULL;
  check("cold-5: program code is resumed as it is", ayana_cold_classify(&l, 0) == AYANA_COLD_T_USER);
  check("cold-5: not inside an entry stub", ayana_cold_classify(&l, 1) == 0u);
  l.sp = AYANA_STACK_POOL_ADDR_64 + 64u;
  check("cold-5: not on a runtime stack", ayana_cold_classify(&l, 0) == 0u);
  l.pc = l.gate_svc; l.in_runtime = 1u;
  l.cap.from = AYANA_COLD_FROM_TRAP; l.cap.phase = AYANA_COLD_PH_PERFORMING; l.cap.nr = 63; l.x8 = 63u;
  check("cold-5: a read that has not happened is made again", ayana_cold_classify(&l, 0) == AYANA_COLD_T_RESTART);
  l.wait_svc = l.gate_svc + 0x80u; l.pc = l.wait_svc;
  check("cold-5: also one that a signal can cancel", ayana_cold_classify(&l, 0) == AYANA_COLD_T_RESTART);
  l.pc = l.gate_svc;
  l.x8 = 57u;
  check("cold-5: not when the runtime is at another call", ayana_cold_classify(&l, 0) == 0u);
  l.cap.nr = 56; l.x8 = 56u;
  check("cold-5: not a call with an effect", ayana_cold_classify(&l, 0) == 0u);
  l.cap.nr = 63; l.x8 = 63u; l.pc += 4u;
  check("cold-5: not when the call may have happened", ayana_cold_classify(&l, 0) == 0u);
  l.pc -= 4u; l.cap.in_signal = 1u;
  check("cold-5: not in the runtime's signal code", ayana_cold_classify(&l, 0) == 0u);
  l.cap.in_signal = 0u; l.cap.nr = 101; l.x8 = 128u;
  check("cold-5: a timed wait that was stopped before", ayana_cold_classify(&l, 0) == AYANA_COLD_T_RESTART);
  l.cap.phase = AYANA_COLD_PH_ENTERED;
  check("cold-5: a call that has only been entered", ayana_cold_classify(&l, 0) == AYANA_COLD_T_RESTART);
  l.cap.phase = AYANA_COLD_PH_DONE;
  check("cold-5: a call that is finished", ayana_cold_classify(&l, 0) == AYANA_COLD_T_DONE);

  uint64_t fr[AYANA_COLD_STUB_REGS], g[AYANA_COLD_GPR_COUNT];
  for (uint32_t i = 0; i < AYANA_COLD_STUB_REGS; i++) fr[i] = 100u + i;
  fr[17] = 0x60000000ULL | 5u;
  ayana_cold_regs_from_stub(fr, 216u, 217u, 230u, 0x5000u, 0x8000u, g);
  check("cold-5: every register finds its place",
        g[0] == 100u && g[15] == 115u && g[16] == 216u && g[17] == 217u && g[18] == 116u &&
        g[19] == 120u && g[28] == 129u && g[29] == 118u && g[30] == 230u &&
        g[31] == 0x5000u + 240u + 160u && g[33] == 0x60000000ULL);
  ayana_cold_regs_finish(g, AYANA_COLD_T_RESTART, 0);
  check("cold-5: a call made again starts at its own instruction", g[32] == 0x8000u && g[0] == 100u);
  g[32] = 0x8004u;
  ayana_cold_regs_finish(g, AYANA_COLD_T_DONE, -11);
  check("cold-5: a finished call has its result", g[32] == 0x8004u && (int64_t)g[0] == -11);

  struct ayana_cold_proc p;
  memset(&p, 0, sizeof(p));
  memcpy(p.comm, "a\033[2Jb", 7);
  char out[32];
  ayana_cold_proc_name(g_pm, 0u, 0u, &p, out, sizeof(out));
  check("cold-5: a name cannot drive the terminal", !strcmp(out, "a?[2Jb"));
}

/* ---- Keeper and engine ----------------------------------------------------------- */

static int g_full_disk, g_hung_up;     /* what the engine's gate pretends */
static uint64_t g_fake_ms;
static uint32_t g_naps, g_marked_at_naps;

static long engine_gate(long nr, long a, long b, long c, long d, long e, long f) {
  if (nr == 56 && strstr((const char *)(uintptr_t)b, "changed_")) {
    g_marked_at_naps = g_naps;
    if (g_full_disk) return -ENOSPC;
  }
  if (g_hung_up && nr == 29) return (a == 0) ? -EIO : -ENOTTY;
  if (g_hung_up && nr == 113) {
    int64_t ts[2] = { (int64_t)(g_fake_ms / 1000u), (int64_t)(g_fake_ms % 1000u) * 1000000 };
    memcpy((void *)(uintptr_t)b, ts, sizeof(ts));
    return 0;
  }
  if (g_hung_up && nr == 101) { g_naps++; g_fake_ms += 50u; return 0; }
  return gate(nr, a, b, c, d, e, f);
}

/* No signals here, so nothing cancels a wait. */
static long engine_wait(uint32_t *word, long nr, long a, long b, long c, long d, long e, long f) {
  (void)word;
  return engine_gate(nr, a, b, c, d, e, f);
}

static long copy_bytes(void *dst, const void *src, uint64_t len) {
  if (len > 0 && (!dst || !src)) return -EFAULT;
  if (len > 0) memcpy(dst, src, (size_t)len);
  return 0;
}

static long copy_text(char *dst, const char *src, uint64_t max_len) {
  size_t n = strnlen(src, (size_t)max_len);
  if (n >= (size_t)max_len) return -ENAMETOOLONG;
  memcpy(dst, src, n + 1u);
  return (long)n;
}

static struct ayana_thread g_t;
static struct ayana_header_page g_hdr;
static struct ayana_keeper_conn g_kc;

static long call(long nr, long a, const void *b, long c, long d) {
  return ayana_engine_syscall(&g_t, nr, (long[6]){ a, (long)(uintptr_t)b, c, d, 0, 0 }, 0);
}

static void start_engine(void) {
  static uint8_t mem[1024 * 1024];
  static struct ayana_alloc_pool pool;
  static struct ayana_arena ar;
  static struct ayana_runtime_ops ops = { engine_gate, copy_bytes, copy_bytes, copy_text, engine_wait };
  ayana_alloc_pool_init(&pool, mem, sizeof(mem));
  ayana_arena_init(&ar, &pool);
  g_t.ops = &ops; g_t.header = &g_hdr; g_t.arena = &ar;
  g_t.window_base = AYANA_WINDOW_BASE_64; g_t.window_size = AYANA_WINDOW_SIZE_64;
  g_t.pid_real = g_t.tid_real = (uint32_t)getpid();
  g_t.pid_virt = g_t.tid_virt = 100u;
  struct ayana_min_setup_cfg c;
  memset(&c, 0, sizeof(c));
  c.pool = &pool; c.arena = &ar; c.brk_base = 0x20000000ULL;
  c.real_nofile_max = 4096ULL; c.init_nofile_cur = c.init_nofile_max = 1024ULL;
  c.root_real = c.root_kreal = g_root;
  c.root_fd = open(g_root, O_PATH | O_DIRECTORY | O_CLOEXEC);
  c.real_uid = (uint32_t)getuid(); c.real_gid = (uint32_t)getgid();
  c.has_tok_creds = 1u;
  c.ppid_virt = 1u;
  c.cap_eff = c.cap_prm = AYANA_CAP_FULL_MASK;
  ayana_engine_init(&g_t, -1);
  ayana_min_engine_setup(&g_t, &c);
}

static int marked(uint32_t gen, uint32_t vpid) {
  char m[96];
  snprintf(m, sizeof(m), "/.ayana/snapshots/changed_%u_%u", gen, vpid);
  return access(in_root(m), F_OK) == 0;
}

static void arm(uint32_t gen) {
  put_file(in_root("/.ayana/snapshots/current"), "1\n");
  g_hdr.cold_word = ((uint64_t)gen << 32) | 100u;
}

static void test_engine(void) {
  start_engine();
  arm(50u);
  long fd = call(56, -100, "/data", O_RDONLY, 0);
  if (fd >= 0) close((int)fd);
  check("cold-7: reading is no change", fd >= 0 && !marked(50u, 100u) && g_hdr.cold_word != 0u);
  fd = call(56, -100, "/dev/null", O_RDWR, 0);
  if (fd >= 0) close((int)fd);
  check("cold-7: nor is a device", !marked(50u, 100u) && g_hdr.cold_word != 0u);
  check("cold-7: a new directory is one",
        call(34, -100, "/dir1", 0755, 0) == 0 && marked(50u, 100u) && g_hdr.cold_word == 0u);
  arm(51u);
  fd = call(56, -100, "/log", O_WRONLY, 0);
  if (fd >= 0) close((int)fd);
  check("cold-7: so is opening a file to write", marked(51u, 100u));
  arm(52u);
  fd = call(56, -100, "/dev/pts/../../log", O_WRONLY, 0);
  if (fd >= 0) close((int)fd);
  check("cold-7: also by a name that only looks like a device", marked(52u, 100u));
  arm(53u);
  g_full_disk = 1;
  (void)call(34, -100, "/dir2", 0755, 0);
  g_full_disk = 0;
  check("cold-7: without room for the record nothing can be resumed at all",
        !marked(53u, 100u) && access(in_root("/.ayana/snapshots/current"), F_OK) != 0);

  arm(54u);
  (void)call(34, -100, "/dir3", 0755, 0);
  check("cold-7: no waiting while the terminal is there", marked(54u, 100u) && g_naps == 0u);
  arm(55u);
  g_hung_up = 1;
  g_fake_ms = 5000u;
  long r = call(34, -100, "/dir4", 0755, 0);
  g_hung_up = 0;
  check("cold-7: after a hangup the change waits, then happens",
        r == 0 && marked(55u, 100u) && g_marked_at_naps >= 58u && g_naps <= 70u);
  arm(56u);
  ayana_min_cold_note_root_end(&g_t);
  check("cold-7: a child's end is no end of the session", !marked(56u, 100u));
  g_t.pid_virt = 1u;
  ayana_min_update_pid_virt(&g_t, 1u);
  g_hdr.cold_word = (57ULL << 32) | 1u;
  ayana_min_cold_note_root_end(&g_t);
  check("cold-7: the end of the first process is", marked(57u, 1u));
  keeper_cold_drop_records(g_root);
}

static long keeper_restore(uint32_t rpid, uint32_t vpid) {
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  struct ayana_keeper_req q;
  struct ayana_keeper_rep a;
  memset(&q, 0, sizeof(q));
  memset(&a, 0, sizeof(a));
  q.op = AYANA_KOP_PROC_RESTORE;
  q.pid_real = q.tid_real = rpid;
  q.pid_virt = vpid;
  q.arg0 = 1u;
  q.arg1 = 70ULL | (71ULL << 32);
  q.arg2 = 72ULL | (73ULL << 32);
  return ayana_keeper_conn_rpc(&g_kc, &q, &a, gate, &knrs);
}

static long ctl(const char *cmd, char *out, size_t cap) {
  out[0] = '\0';
  long fd = call(56, -100, "/proc/ayana/ctl", O_RDWR, 0);
  if (fd < 0) return fd;
  long r = call(64, fd, cmd, (long)strlen(cmd), 0);
  if (r >= 0) {
    r = call(63, fd, out, (long)cap - 1, 0);
    if (r >= 0) out[r] = '\0';
  }
  (void)call(57, fd, NULL, 0, 0);
  return r;
}

/* A snapshot by the keeper itself; forked tells whether that made a process. */
static int keeper_saves(pid_t kp, char *out, size_t cap, int *forked) {
  char *sh = (char *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  int st = 0, traced = ptrace(PTRACE_SEIZE, kp, NULL, (void *)(PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK)) == 0;
  *forked = traced ? 0 : -1;
  pid_t c = fork();
  if (c == 0) {
    long r = ctl("snapshot save", sh, 4096);
    _exit(r > 0 ? 0 : 1);
  }
  for (;;) {
    pid_t w = waitpid(-1, &st, __WALL);
    if (w == c) break;
    if (w <= 0) return 0;
    if (!WIFSTOPPED(st)) continue;
    if (w == kp && ((st >> 16) == PTRACE_EVENT_FORK || (st >> 16) == PTRACE_EVENT_VFORK)) *forked = 1;
    ptrace(w == kp ? PTRACE_CONT : PTRACE_DETACH, w, NULL, NULL);
  }
  int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
  if (traced && ptrace(PTRACE_INTERRUPT, kp, NULL, NULL) == 0 && waitpid(kp, &st, __WALL) == kp) {
    ptrace(PTRACE_DETACH, kp, NULL, NULL);
  }
  snprintf(out, cap, "%s", sh);
  munmap(sh, 4096);
  return ok;
}

static void test_keeper(void) {
  char lock[300], state[300], sock[300], out[2048];
  snprintf(lock, sizeof(lock), "%s.lock", g_root);
  snprintf(state, sizeof(state), "%s.state", g_root);
  snprintf(sock, sizeof(sock), "%s.sock", g_root);
  fflush(NULL);
  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper", "--lock", lock, "--state", state, "--sock", sock,
          "--root", g_root, "--container-id", "10", (char *)NULL);
    _exit(127);
  }
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  ayana_keeper_conn_init(&g_kc);
  int up = 0;
  for (int i = 0; i < 100 && !up; i++) {
    up = ayana_keeper_conn_connect(&g_kc, sock, (uint32_t)strlen(sock), gate, &knrs) == 0;
    if (!up) usleep(20000);
  }
  check("cold-6: (setup) keeper", up);
  if (up) {
    pid_t kid[2];
    for (int i = 0; i < 2; i++) {
      kid[i] = fork();
      if (kid[i] == 0) for (;;) pause();
    }
    check("cold-6: a process gets its old number", keeper_restore((uint32_t)kid[0], 4242u) == 0);
    int sf = open(state, O_RDONLY);
    struct stat st;
    fstat(sf, &st);
    uint8_t *m = (uint8_t *)mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, sf, 0);
    int row = 0;
    for (off_t o = 0; o + (off_t)sizeof(struct ayana_sh_proc) <= st.st_size; o += 4) {
      const struct ayana_sh_proc *p = (const struct ayana_sh_proc *)(const void *)(m + o);
      if (p->pid_virt == 4242u && p->pid_real == (uint32_t)kid[0] && p->ppid_virt == 1u &&
          p->pgid_virt == 70u && p->sid_virt == 71u && p->uid == 72u && p->gid == 73u) row = 1;
    }
    check("cold-6: and its parent, group, session and owner", row);
    munmap(m, (size_t)st.st_size);
    close(sf);
    check("cold-6: a number in use is never replaced by another",
          keeper_restore((uint32_t)kid[1], 4242u) == -EEXIST);
    check("cold-6: one process has one number", keeper_restore((uint32_t)kid[0], 4243u) == -EEXIST);
    check("cold-6: zero is no number", keeper_restore((uint32_t)kid[1], 0u) == -EINVAL);
    for (int i = 0; i < 2; i++) { kill(kid[i], SIGKILL); waitpid(kid[i], NULL, 0); }

    g_t.keeper_conn = &g_kc;
    sf = open(state, O_RDONLY | O_CLOEXEC);
    check("cold-6: (setup) state", ayana_min_attach_shstate(&g_t, sf, 98304u) == 0);
    check("cold-6: snapshots are on from the start", keeper_cold_is_enabled(g_root) == 1);
    check("cold-6: snapshot disable", ctl("snapshot disable", out, sizeof(out)) > 0 && keeper_cold_is_enabled(g_root) == 0);
    check("cold-6: snapshot enable", ctl("snapshot enable", out, sizeof(out)) > 0 && keeper_cold_is_enabled(g_root) == 1);
    struct ayana_snap_header h;
    memset(&h, 0, sizeof(h));
    h.magic = AYANA_SNAP_MAGIC; h.version = AYANA_SNAP_VERSION - 1u; h.generation = 90u; h.page_size = 4096u;
    h.flags = AYANA_SNAP_F_CONSISTENT;
    int fd = open(in_root("/.ayana/snapshots/snap_90.aysn"), O_WRONLY | O_CREAT, 0600);
    ssize_t w = write(fd, &h, sizeof(h));
    (void)w;
    close(fd);
    check("cold-6: a file of another version is not read",
          ctl("snapshot verify 90", out, sizeof(out)) == -EIO && ctl("snapshot plan 90", out, sizeof(out)) > 0 &&
          strstr(out, "restorable=no reason=the app was updated") != NULL);
    struct saved s;
    char cmd[64];
    save_child("plain", &s);
    snprintf(cmd, sizeof(cmd), "snapshot verify %u", s.gen);
    check("cold-6: verify reads every page", s.rc == 0 && ctl(cmd, out, sizeof(out)) > 0 &&
          strstr(out, "consistent=yes procs=1 pages=") != NULL && strstr(out, "pages=0") == NULL);
    struct ayana_cold_page *pg = s.meta ? (struct ayana_cold_page *)(void *)rec_find(&s, AYANA_COLD_R_PAGES, 0, 0, NULL) : NULL;
    uint8_t x = 0u;
    fd = open(s.path, O_RDWR);
    if (pg && pread(fd, &x, 1, (off_t)pg[0].file_off) == 1) {
      x ^= 1u;
      w = pwrite(fd, &x, 1, (off_t)pg[0].file_off);
    }
    close(fd);
    check("cold-6: and finds one changed bit in a page", pg && ctl(cmd, out, sizeof(out)) == -EIO);
    snprintf(cmd, sizeof(cmd), "snapshot plan %u", s.gen);
    check("cold-6: plan", ctl(cmd, out, sizeof(out)) > 0 && strstr(out, "restorable=yes") != NULL &&
          strstr(out, "exe=/bin/prog verdict=resume") != NULL);
    end_child(&s);
    free(s.meta);
    check("cold-6: a plan that does not exist", ctl("snapshot plan 91", out, sizeof(out)) == -ENOENT);
    /* Shared and separate opens of one file make the keeper try pidfd_getfd. */
    pid_t c = start_child("plain");
    int forked = 0;
    check("cold-6: (setup) the keeper knows a process", keeper_restore((uint32_t)c, 1u) == 0);
    check("cold-6: the keeper saves it", keeper_saves(kp, out, sizeof(out), &forked) &&
          strstr(out, "gen=91 consistent=yes procs=1 pages=") != NULL && strstr(out, "pages=0") == NULL);
    check("cold-6: without making a process beside its threads", forked == 0);
    check("cold-6: and it can be resumed", ctl("snapshot plan 91", out, sizeof(out)) > 0 &&
          strstr(out, "verdict=resume") != NULL);
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
  }
  ayana_keeper_conn_close(&g_kc, gate, 57);
  kill(kp, SIGTERM);
  waitpid(kp, NULL, 0);
  unlink(lock); unlink(state); unlink(sock);
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "--child")) return child_main(argv[2], argv[3]);
  snprintf(g_root, sizeof(g_root), "/tmp/ayana_cold_%d", (int)getpid());
  char out[300], cmd[1024];
  mkdir(g_root, 0755);
  char *rp = realpath(g_root, NULL);
  if (rp) { snprintf(g_root, sizeof(g_root), "%s", rp); free(rp); }
  mkdir(in_root("/bin"), 0755);
  mkdir(in_root("/.ayana"), 0755);
  mkdir(in_root("/.ayana/snapshots"), 0755);
  put_file(in_root("/data"), "0123456789");
  put_file(in_root("/log"), "line\n");
  put_file(in_root("/shared"), "0123456789012345678901234567890");
  snprintf(out, sizeof(out), "%s.outside", g_root);
  put_file(out, "0123456789");
  snprintf(cmd, sizeof(cmd), "cp /proc/%d/exe %s/bin/prog", (int)getpid(), g_root);
  if (system(cmd) != 0) { printf("test_step10c_host: no child binary\n"); return 1; }
  g_scratch = (uint8_t *)mmap(NULL, AYANA_COLD_SCRATCH_SIZE, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

  keeper_cold_probe();
  test_save_plain();
  test_save_unseen();
  test_save_refusals();
  test_save_threads();
  test_save_special();
  test_decision();
  test_hostile();
  test_plan();
  test_registers();
  test_engine();
  test_keeper();

  unlink(out);
  snprintf(cmd, sizeof(cmd), "rm -rf %s", g_root);
  if (system(cmd) != 0) check("cleanup", 0);
  printf("  step10c_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_step10c_host: FAIL\n");
    return 1;
  }
  printf("test_step10c_host: OK\n");
  return text_begin(-1);
}
