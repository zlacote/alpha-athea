/*
 * Invisible stop of whole processes through ptrace. See hold.h.
 */
#define _GNU_SOURCE
#include "hold.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EVENT_EXIT   6
#define EVENT_STOP   128
#define TICK_MS      10u     /* first look at threads that report no stop */
#define TICK_MAX_MS  320u    /* a thread may sleep in the kernel for long */
#define RETRY_MS     100u

struct hold_task {
  uint32_t tid;            /* 0 = free slot */
  uint32_t tgid;
  int      own;            /* attached only for the hold */
  int      stopped;
  int      dead;           /* zombie leader of a live group: never stops */
  int      debug;          /* the stop belongs to a debugger */
  int      have_resume;    /* the debugger resumed it while it was held */
  int      asked;          /* the hold interrupted it */
  int      wanted;         /* a debugger waits for this stop */
  int      set_opts;       /* options to set at the stop */
  int      status;
  long     resume_req;
  unsigned long sig;
  unsigned long opts;
};

struct hold_proc {
  uint32_t pid;            /* 0 = free slot */
  uint32_t reasons;        /* 0 = draining: threads leave as they stop */
  uint32_t reported;
  int      settled;        /* all threads stopped and none was added */
  uint64_t retry_ms;
};

/* own: the stop exists only because of the hold. */
struct hold_event_rec { pid_t tid; int status; int own; };

struct hold_set {
  struct hold_env env;
  struct hold_task *t;
  uint32_t t_cap, t_used;
  struct hold_proc *p;
  uint32_t p_cap, p_used;
  struct hold_event_rec *q;
  uint32_t q_cap, q_head, q_len;
  struct hold_event_rec cur;                             /* the last one replayed */
  uint32_t *echo;          /* threads that stop once more because of the hold */
  uint32_t e_cap, e_used;
  /* Detach at the next stop, or (keep) set the options and go on. */
  struct { uint32_t tid; int keep; unsigned long sig; } zap[64];
  uint32_t zap_used;
  uint64_t tick_ms;
  uint32_t wait_ms;
};

static long pt(long req, uint32_t tid, unsigned long data) {
  return syscall(__NR_ptrace, req, (long)tid, 0L, (long)data);
}

static uint64_t mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int read_file(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -errno;
  ssize_t n = read(fd, buf, cap - 1u);
  int e = errno;
  close(fd);
  if (n < 0) return -e;
  buf[n] = '\0';
  return (int)n;
}

/* State letter of a thread, 0 when it does not exist. */
static char task_state(uint32_t tgid, uint32_t tid, uint64_t *start) {
  char path[64], buf[512];
  snprintf(path, sizeof(path), "/proc/%u/task/%u/stat", tgid, tid);
  if (read_file(path, buf, sizeof(buf)) <= 0) return '\0';
  char *p = strrchr(buf, ')');
  if (!p || p[1] != ' ') return '\0';
  char st = p[2];
  if (start) {
    *start = 0ULL;
    int field = 2;
    for (p++; *p != '\0'; p++) {
      if (*p == ' ' && ++field == 22) { *start = strtoull(p + 1, NULL, 10); break; }
    }
  }
  return st;
}

static int traced_by_us(uint32_t tgid, uint32_t tid) {
  char path[64], buf[2048];
  snprintf(path, sizeof(path), "/proc/%u/task/%u/status", tgid, tid);
  if (read_file(path, buf, sizeof(buf)) <= 0) return 0;
  char *p = strstr(buf, "\nTracerPid:");
  /* TracerPid is the id of the tracing thread, not of its process. */
  return (p && strtol(p + 11, NULL, 10) == syscall(__NR_gettid)) ? 1 : 0;
}

static void *grow(void *old, uint32_t *cap, size_t size) {
  uint32_t ncap = *cap ? *cap * 2u : 32u;
  char *n = (char *)realloc(old, (size_t)ncap * size);
  if (!n) return NULL;
  memset(n + (size_t)*cap * size, 0, (size_t)(ncap - *cap) * size);
  *cap = ncap;
  return n;
}

static struct hold_task *find_task(struct hold_set *hs, uint32_t tid) {
  if (hs->t_used == 0u) return NULL;
  for (uint32_t i = 0u; i < hs->t_cap; i++) {
    if (hs->t[i].tid == tid) return &hs->t[i];
  }
  return NULL;
}

static struct hold_proc *find_proc(struct hold_set *hs, uint32_t pid) {
  if (hs->p_used == 0u) return NULL;
  for (uint32_t i = 0u; i < hs->p_cap; i++) {
    if (hs->p[i].pid == pid) return &hs->p[i];
  }
  return NULL;
}

static struct hold_task *new_task(struct hold_set *hs, uint32_t tgid, uint32_t tid) {
  uint32_t i = 0u;
  while (i < hs->t_cap && hs->t[i].tid != 0u) i++;
  if (i == hs->t_cap) {
    struct hold_task *n = (struct hold_task *)grow(hs->t, &hs->t_cap, sizeof(*n));
    if (!n) return NULL;
    hs->t = n;
  }
  memset(&hs->t[i], 0, sizeof(hs->t[i]));
  hs->t[i].tid = tid;
  hs->t[i].tgid = tgid;
  hs->t_used++;
  return &hs->t[i];
}

static void del_task(struct hold_set *hs, struct hold_task *t) {
  memset(t, 0, sizeof(*t));
  hs->t_used--;
}

static void echo_add(struct hold_set *hs, uint32_t tid) {
  if (hs->e_used == hs->e_cap) {
    uint32_t *n = (uint32_t *)grow(hs->echo, &hs->e_cap, sizeof(*n));
    if (!n) return;
    hs->echo = n;
  }
  hs->echo[hs->e_used++] = tid;
}

static int echo_take(struct hold_set *hs, uint32_t tid) {
  for (uint32_t i = 0u; i < hs->e_used; i++) {
    if (hs->echo[i] != tid) continue;
    hs->echo[i] = hs->echo[--hs->e_used];
    return 1;
  }
  return 0;
}

static int zap_take(struct hold_set *hs, uint32_t tid, unsigned long *sig) {
  for (uint32_t i = 0u; i < hs->zap_used; i++) {
    if (hs->zap[i].tid != tid) continue;
    if (sig) *sig = hs->zap[i].sig;
    hs->zap[i] = hs->zap[--hs->zap_used];
    return 1;
  }
  return 0;
}

static void zap_add(struct hold_set *hs, uint32_t tid, unsigned long sig) {
  (void)zap_take(hs, tid, NULL);
  if (hs->zap_used == sizeof(hs->zap) / sizeof(hs->zap[0])) return;
  hs->zap[hs->zap_used].tid = tid;
  hs->zap[hs->zap_used].keep = 0;
  hs->zap[hs->zap_used].sig = sig;
  hs->zap_used++;
}

/* Signal that a wait status is about to deliver. */
static unsigned long pending_sig(int status) {
  return (status != 0 && ((status >> 16) & 0xff) == 0) ? (unsigned long)WSTOPSIG(status) : 0UL;
}

static int is_jobctl(int status) {
  return (((status >> 16) & 0xff) == EVENT_STOP && WSTOPSIG(status) != SIGTRAP) ? 1 : 0;
}

/* The stop of PTRACE_INTERRUPT. */
static int is_interrupt(int status) {
  return (((status >> 16) & 0xff) == EVENT_STOP && WSTOPSIG(status) == SIGTRAP) ? 1 : 0;
}

struct hold_set *hold_new(const struct hold_env *env) {
  struct hold_set *hs = (struct hold_set *)calloc(1u, sizeof(*hs));
  if (hs) hs->env = *env;
  return hs;
}

void hold_free(struct hold_set *hs) {
  if (!hs) return;
  free(hs->t);
  free(hs->p);
  free(hs->q);
  free(hs->echo);
  free(hs);
}

static void report(struct hold_set *hs, struct hold_proc *p, uint32_t state) {
  if (p->reported == state) return;
  p->reported = state;
  hs->env.notify(hs->env.ud, p->pid, state);
}

static void queue_replay(struct hold_set *hs, uint32_t tid, int status, int own) {
  if (hs->q_len == hs->q_cap) {
    uint32_t old = hs->q_cap;
    struct hold_event_rec *n = (struct hold_event_rec *)grow(hs->q, &hs->q_cap, sizeof(*n));
    if (!n) {                         /* never leave a thread stopped */
      (void)pt(PTRACE_CONT, tid, pending_sig(status));
      return;
    }
    hs->q = n;
    for (uint32_t i = 0u; i < hs->q_head; i++) hs->q[old + i] = hs->q[i];
  }
  hs->q[(hs->q_head + hs->q_len++) % hs->q_cap] = (struct hold_event_rec){ (pid_t)tid, status, own };
}

/* A thread that is held again before its record was replayed. */
static int queue_take(struct hold_set *hs, uint32_t tid, struct hold_event_rec *out) {
  for (uint32_t i = 0u; i < hs->q_len; i++) {
    if (hs->q[(hs->q_head + i) % hs->q_cap].tid != (pid_t)tid) continue;
    *out = hs->q[(hs->q_head + i) % hs->q_cap];
    for (hs->q_len--; i < hs->q_len; i++) {
      hs->q[(hs->q_head + i) % hs->q_cap] = hs->q[(hs->q_head + i + 1u) % hs->q_cap];
    }
    return 1;
  }
  return 0;
}

static void release_task(struct hold_set *hs, struct hold_task *t) {
  if (!t->stopped) {
    if (t->dead) del_task(hs, t);
    return;                           /* released by hold_event when it stops */
  }
  if (t->debug) {
    if (t->have_resume) (void)pt(t->resume_req, t->tid, t->sig);
  } else if (t->own) {
    /* A stop signal in effect keeps the thread in its job control stop. */
    (void)pt(PTRACE_DETACH, t->tid, t->sig ? t->sig : pending_sig(t->status));
  } else {
    int own = is_interrupt(t->status);
    queue_replay(hs, t->tid, t->status, t->asked && own);
    if (t->asked && !own && !is_jobctl(t->status)) echo_add(hs, t->tid);
  }
  del_task(hs, t);
}

static uint32_t count_tasks(struct hold_set *hs, uint32_t pid, uint32_t *unstopped, uint32_t *jobctl) {
  uint32_t n = 0u;
  *unstopped = 0u;
  *jobctl = 0u;
  for (uint32_t i = 0u; hs->t_used != 0u && i < hs->t_cap; i++) {
    const struct hold_task *t = &hs->t[i];
    if (t->tid == 0u || t->tgid != pid) continue;
    n++;
    if (!t->stopped && !t->dead) (*unstopped)++;
    if (t->stopped && is_jobctl(t->status)) (*jobctl)++;
  }
  return n;
}

static void drop_proc(struct hold_set *hs, struct hold_proc *p) {
  report(hs, p, HOLD_S_NONE);
  memset(p, 0, sizeof(*p));
  hs->p_used--;
}

/* Interrupt every thread that is not known yet. Returns the number of new
 * threads, or -errno when a thread could not be attached. */
static int scan(struct hold_set *hs, struct hold_proc *p) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/task", p->pid);
  DIR *d = opendir(path);
  if (!d) return (errno == ENOENT) ? -ESRCH : -errno;
  int added = 0, err = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    uint32_t tid = (uint32_t)strtoul(de->d_name, NULL, 10);
    if (tid == 0u || find_task(hs, tid)) continue;
    int known = hs->env.lookup(hs->env.ud, tid);
    int own = 0;
    if (known == HOLD_L_UNKNOWN) {
      if (pt(PTRACE_SEIZE, tid, 0UL) == 0) {
        own = 1;
      } else if (errno == ESRCH) {
        continue;
      } else {
        int e = errno;
        char st = task_state(p->pid, tid, NULL);
        if (st == '\0' || st == 'X') continue;
        if (st == 'Z') {
          struct hold_task *z = new_task(hs, p->pid, tid);
          if (z) z->dead = 1;
          continue;
        }
        if (!traced_by_us(p->pid, tid)) { err = -e; continue; }
      }
    }
    struct hold_task *t = new_task(hs, p->pid, tid);
    if (!t) { err = -ENOMEM; if (own) zap_add(hs, tid, 0UL); (void)pt(PTRACE_INTERRUPT, tid, 0UL); break; }
    t->own = own;
    added++;
    struct hold_event_rec rec;
    if (!own && queue_take(hs, tid, &rec)) {
      t->stopped = 1;
      t->status = rec.status;
      t->asked = rec.own || echo_take(hs, tid);
    } else if (known == HOLD_L_STOPPED) {
      t->stopped = 1;
      t->debug = 1;
    } else {
      t->asked = 1;
      (void)pt(PTRACE_INTERRUPT, tid, 0UL);
    }
  }
  closedir(d);
  return err ? err : added;
}

/* All known threads are stopped: nobody can create another one, so one more
 * look at the thread list without a new entry proves that the hold is total. */
static void settle(struct hold_set *hs, struct hold_proc *p) {
  uint32_t unstopped, jobctl;
  if (count_tasks(hs, p->pid, &unstopped, &jobctl) == 0u) { drop_proc(hs, p); return; }
  if (p->reasons == 0u || unstopped != 0u) return;
  int rc = scan(hs, p);
  if (rc == -ESRCH) return;           /* its exit is on the way */
  if (rc < 0) { p->retry_ms = mono_ms() + RETRY_MS; return; }
  if (rc > 0) return;
  p->settled = 1;
  report(hs, p, jobctl ? HOLD_S_JOBCTL : HOLD_S_HELD);
}

int hold_add(struct hold_set *hs, uint32_t pid, uint64_t starttime, uint32_t reasons) {
  if (pid <= 1u || pid == (uint32_t)getpid() || pid == (uint32_t)getppid() || reasons == 0u) return -EPERM;
  struct hold_proc *p = find_proc(hs, pid);
  if (p && p->reasons != 0u) { p->reasons |= reasons; return 0; }
  uint64_t st = 0ULL;
  char state = task_state(pid, pid, &st);
  if (state == '\0' || state == 'X' || (starttime != 0ULL && st != starttime)) return -ESRCH;
  if (!p) {
    uint32_t i = 0u;
    while (i < hs->p_cap && hs->p[i].pid != 0u) i++;
    if (i == hs->p_cap) {
      struct hold_proc *n = (struct hold_proc *)grow(hs->p, &hs->p_cap, sizeof(*n));
      if (!n) return -ENOMEM;
      hs->p = n;
    }
    p = &hs->p[i];
    memset(p, 0, sizeof(*p));
    p->pid = pid;
    hs->p_used++;
  }
  p->reasons = reasons;
  p->settled = 0;
  hs->wait_ms = TICK_MS;
  int rc = scan(hs, p);
  if (starttime != 0ULL) {
    /* The pid may have been reused between the check above and the attach. */
    (void)task_state(pid, pid, &st);
    if (st != starttime) { hold_drop(hs, pid, ~0u); return -ESRCH; }
  }
  if (rc < 0 && rc != -ESRCH) p->retry_ms = mono_ms() + RETRY_MS;
  settle(hs, p);
  return (rc < 0) ? rc : 0;
}

void hold_drop(struct hold_set *hs, uint32_t pid, uint32_t reasons) {
  struct hold_proc *p = find_proc(hs, pid);
  if (!p || p->reasons == 0u) return;
  p->reasons &= ~reasons;
  if (p->reasons != 0u) return;
  p->settled = 0;
  report(hs, p, HOLD_S_NONE);
  for (uint32_t i = 0u; i < hs->t_cap; i++) {
    if (hs->t[i].tid != 0u && hs->t[i].tgid == pid) release_task(hs, &hs->t[i]);
  }
  settle(hs, p);
}

int hold_state(struct hold_set *hs, uint32_t pid) {
  const struct hold_proc *p = find_proc(hs, pid);
  if (!p || p->reasons == 0u) return -ESRCH;
  return p->settled ? (int)p->reported : 0;
}

pid_t hold_replay(struct hold_set *hs, int *status) {
  if (hs->q_len == 0u) return 0;
  struct hold_event_rec r = hs->q[hs->q_head];
  hs->q_head = (hs->q_head + 1u) % hs->q_cap;
  hs->q_len--;
  hs->cur = r;
  *status = r.status;
  return r.tid;
}

int hold_event(struct hold_set *hs, pid_t tid, int status) {
  struct hold_task *t = find_task(hs, (uint32_t)tid);
  hs->cur.tid = 0;
  if (!t) {
    if (!WIFSTOPPED(status)) (void)echo_take(hs, (uint32_t)tid);
    for (uint32_t i = 0u; i < hs->zap_used; i++) {
      if (hs->zap[i].tid != (uint32_t)tid) continue;
      int keep = hs->zap[i].keep;
      unsigned long sig = hs->zap[i].sig;
      (void)zap_take(hs, (uint32_t)tid, NULL);
      if (!WIFSTOPPED(status)) return 0;
      if (keep) {
        (void)pt(PTRACE_SETOPTIONS, (uint32_t)tid, sig);
        echo_add(hs, (uint32_t)tid);
        return 0;
      }
      (void)pt(PTRACE_DETACH, (uint32_t)tid, sig ? sig : pending_sig(status));
      return 1;
    }
    return 0;
  }
  uint32_t pid = t->tgid;
  (void)echo_take(hs, (uint32_t)tid);
  if (!WIFSTOPPED(status) || ((status >> 16) & 0xff) == EVENT_EXIT) {
    /* Death is never delayed: the normal handler cleans up after it. */
    int gone = WIFSTOPPED(status) ? 0 : 1;
    if (gone || !t->own) del_task(hs, t);
    struct hold_proc *p = find_proc(hs, pid);
    if (p) settle(hs, p);
    return 0;
  }
  (void)zap_take(hs, (uint32_t)tid, NULL);
  if (t->set_opts) (void)pt(PTRACE_SETOPTIONS, t->tid, t->opts);
  t->set_opts = 0;
  t->stopped = 1;
  t->status = status;
  t->debug = t->wanted;               /* a listening thread may stop anew */
  t->have_resume = 0;
  t->wanted = 0;
  int mine = !t->debug;
  /* Any stop may have used up the interrupt, or not if it was there before.
   * Make the interrupt pending for certain, so that its stop is recognised. */
  if (t->asked && !is_interrupt(status) && !is_jobctl(status)) (void)pt(PTRACE_INTERRUPT, t->tid, 0UL);
  hs->wait_ms = TICK_MS;
  struct hold_proc *p = find_proc(hs, pid);
  if (!p || p->reasons == 0u) release_task(hs, t);
  if (p) settle(hs, p);
  return mine;
}

int hold_own_stop(struct hold_set *hs, pid_t tid, int status) {
  if (hs->cur.tid == tid) {
    hs->cur.tid = 0;
    return hs->cur.own;
  }
  return (hs->e_used != 0u && echo_take(hs, (uint32_t)tid) && is_interrupt(status)) ? 1 : 0;
}

int hold_tick(struct hold_set *hs) {
  if (hs->q_len != 0u) return 0;
  if (hs->p_used == 0u) return -1;
  uint64_t now = mono_ms();
  uint64_t next = 0ULL;
  int look = (now - hs->tick_ms >= hs->wait_ms) ? 1 : 0;
  int pending = 0;
  for (uint32_t i = 0u; look && i < hs->t_cap; i++) {
    struct hold_task *t = &hs->t[i];
    if (t->tid == 0u || t->stopped || t->dead) continue;
    /* A thread that called execve took over the pid of the leader, and a leader
     * that called exit waits for its threads: neither reports a stop. */
    char st = task_state(t->tgid, t->tid, NULL);
    if (st == '\0' || st == 'X') del_task(hs, t);
    else if (st == 'Z') t->dead = 1;
  }
  for (uint32_t i = 0u; i < hs->p_cap; i++) {
    struct hold_proc *p = &hs->p[i];
    if (p->pid == 0u || p->settled) continue;
    if (p->retry_ms > now) {
      if (next == 0ULL || p->retry_ms < next) next = p->retry_ms;
      continue;
    }
    p->retry_ms = 0ULL;
    if (look) settle(hs, p);
    if (p->pid != 0u && !p->settled) pending = 1;
  }
  if (look) {
    hs->tick_ms = now;
    if (pending && hs->wait_ms < TICK_MAX_MS) hs->wait_ms *= 2u;
  }
  if (hs->q_len != 0u) return 0;
  if (pending && (next == 0ULL || hs->tick_ms + hs->wait_ms < next)) next = hs->tick_ms + hs->wait_ms;
  if (next == 0ULL) return -1;
  return (next > now) ? (int)(next - now) : 0;
}

void hold_note_debug_stop(struct hold_set *hs, pid_t tid) {
  struct hold_task *t = find_task(hs, (uint32_t)tid);
  if (!t) return;
  t->stopped = 1;
  t->debug = 1;
  t->wanted = 0;
  if (t->set_opts) (void)pt(PTRACE_SETOPTIONS, t->tid, t->opts);
  t->set_opts = 0;
  struct hold_proc *p = find_proc(hs, t->tgid);
  if (p) settle(hs, p);
}

/* Wait for the interrupt that is already on its way (hold_drain only). */
static int wait_stop(uint32_t tid, int *status) {
  for (int i = 0; i < 50; i++) {
    pid_t w = waitpid((pid_t)tid, status, __WALL | WNOHANG);
    if (w == (pid_t)tid) return WIFSTOPPED(*status) ? 1 : -1;
    if (w < 0) return -1;
    usleep(1000);
  }
  return 0;
}

long hold_seize(struct hold_set *hs, pid_t tid, unsigned long options) {
  struct hold_task *t = find_task(hs, (uint32_t)tid);
  if (!t) {
    for (uint32_t i = 0u; i < hs->zap_used; i++) {
      if (hs->zap[i].tid != (uint32_t)tid) continue;
      hs->zap[i].keep = 1;            /* still attached, its stop is on the way */
      hs->zap[i].sig = options;
      return 0;
    }
    return pt(PTRACE_SEIZE, (uint32_t)tid, options);
  }
  /* Options can be set only while the thread is stopped. */
  if (!t->stopped) {
    t->set_opts = 1;
    t->opts = options;
  } else if (pt(PTRACE_SETOPTIONS, (uint32_t)tid, options) != 0) {
    return -1;
  }
  t->own = 0;
  return 0;
}

long hold_setoptions(struct hold_set *hs, pid_t tid, unsigned long options) {
  struct hold_task *t = find_task(hs, (uint32_t)tid);
  if (!t || t->stopped) return pt(PTRACE_SETOPTIONS, (uint32_t)tid, options);
  t->set_opts = 1;
  t->opts = options;
  return 0;
}

long hold_interrupt(struct hold_set *hs, pid_t tid) {
  struct hold_task *t = find_task(hs, (uint32_t)tid);
  if (t && t->stopped && !t->debug) {
    /* Already stopped: the debugger gets this stop now, the hold goes on. */
    t->debug = 1;
    queue_replay(hs, t->tid, t->status, 0);
    if (!is_interrupt(t->status)) (void)pt(PTRACE_INTERRUPT, t->tid, 0UL);
    return 1;
  }
  if (t && !t->stopped) {
    t->wanted = 1;
    if (t->asked) return 0;           /* its interrupt is already on the way */
  }
  for (uint32_t i = 0u; i < hs->q_len; i++) {
    struct hold_event_rec *r = &hs->q[(hs->q_head + i) % hs->q_cap];
    if (r->tid != tid) continue;
    r->own = 0;
    return 1;
  }
  (void)echo_take(hs, (uint32_t)tid);
  return pt(PTRACE_INTERRUPT, (uint32_t)tid, 0UL);
}

long hold_resume(struct hold_set *hs, long req, pid_t tid, unsigned long sig) {
  struct hold_task *t = find_task(hs, (uint32_t)tid);
  if (!t || !t->stopped) return pt(req, (uint32_t)tid, sig);
  if (t->debug) {
    t->have_resume = 1;
    t->resume_req = req;
    t->sig = sig;
  }
  return 0;
}

long hold_detach(struct hold_set *hs, pid_t tid, unsigned long sig) {
  struct hold_task *t = find_task(hs, (uint32_t)tid);
  struct hold_event_rec rec;
  (void)echo_take(hs, (uint32_t)tid);
  if (queue_take(hs, (uint32_t)tid, &rec) && sig == 0UL) sig = pending_sig(rec.status);
  if (t) {
    t->own = 1;
    t->wanted = 0;
    if (t->debug) { t->debug = 0; t->status = 0; }
    t->sig = sig;
    return 0;
  }
  if (pt(PTRACE_DETACH, (uint32_t)tid, sig) == 0) return 0;
  /* Only a stopped thread can be detached: stop it first, detach in hold_event. */
  if (errno != ESRCH || pt(PTRACE_INTERRUPT, (uint32_t)tid, 0UL) != 0) return -1;
  zap_add(hs, (uint32_t)tid, sig);
  return 0;
}

void hold_drain(struct hold_set *hs) {
  for (uint32_t i = 0u; i < hs->t_cap; i++) {
    struct hold_task *t = &hs->t[i];
    if (t->tid == 0u) continue;
    int st = t->status;
    if (!t->stopped && !t->dead && wait_stop(t->tid, &st) <= 0) continue;   /* the kernel detaches it */
    if (!t->dead) (void)pt(PTRACE_DETACH, t->tid, t->sig ? t->sig : pending_sig(st));
    memset(t, 0, sizeof(*t));
  }
  int st = 0;
  pid_t tid;
  while ((tid = hold_replay(hs, &st)) > 0) (void)pt(PTRACE_DETACH, (uint32_t)tid, pending_sig(st));
  hs->t_used = 0u;
  hs->p_used = 0u;
}
