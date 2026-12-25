/*
 * Emulated cgroup v2, service side. See cgroup_srv.h.
 */
#define _GNU_SOURCE
#include "cgroup_srv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "ayana/ns_user.h"
#include "hold.h"

#define TOMBS           256u
#define TOMB_MS         30000ULL
#define DYING_MS        2000ULL
#define VFORK_MS        1000ULL
#define LOST_MS         3000ULL
#define MEM_FRESH_MS    100ULL
#define CLK_VIRT        1
#define CLK_SCHED       2

/* A dead process: its last cgroup is still shown in /proc/<zombie>/cgroup, and
 * a vfork child that outlived it is placed by it. */
struct tomb {
  uint32_t vpid;
  uint32_t node;
  uint32_t node_id;
  uint32_t ns_slot;
  uint32_t ns_id;
  uint32_t killed;
  uint64_t ms;
  char    *gone_path;      /* set when the cgroup was removed afterwards */
};

struct cgs {
  struct cg_tree t;
  struct cgs_ops ops;
  char     base[600];
  int      dirty;
  int      stored;         /* a table exists in the shared state */
  struct tomb tomb[TOMBS];
  uint32_t tomb_next;
  uint32_t lost;           /* reservations with lost_ms set */
};

static uint64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static uint64_t now_ms(void) { return now_us() / 1000ULL; }

/* ---- /proc -------------------------------------------------------------- */

static int read_proc(uint32_t pid, const char *leaf, char *buf, size_t cap) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/%s", pid, leaf);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -errno;
  size_t len = 0u;
  for (;;) {
    ssize_t n = read(fd, buf + len, cap - 1u - len);
    if (n <= 0) break;
    len += (size_t)n;
  }
  close(fd);
  buf[len] = '\0';
  return len ? (int)len : -ESRCH;
}

/* Field of /proc/<pid>/stat, counted from 1 as in proc(5); at least 4. */
static uint64_t stat_field(uint32_t pid, int want) {
  char buf[768];
  if (read_proc(pid, "stat", buf, sizeof(buf)) < 0) return 0ULL;
  char *p = strrchr(buf, ')');
  if (!p) return 0ULL;
  int field = 2;
  for (p++; *p; p++) {
    if (*p == ' ' && ++field == want) return strtoull(p + 1, NULL, 10);
  }
  return 0ULL;
}

static uint64_t kb_line(const char *text, const char *key) {
  const char *p = strstr(text, key);
  return p ? strtoull(p + strlen(key), NULL, 10) * 1024ULL : 0ULL;
}

/* CPU time of a whole process, nanoseconds, one system call. */
static int proc_cpu(uint32_t pid, int which, uint64_t *out) {
  struct timespec ts;
  clockid_t clk = (clockid_t)(((~(unsigned)pid) << 3) | (unsigned)which);
  if (clock_gettime(clk, &ts) != 0) return -errno;
  *out = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
  return 0;
}

static void sample_cpu(struct cg_member *m) {
  uint64_t v = 0ULL;
  if (proc_cpu(m->rpid, CLK_SCHED, &v) == 0 && v >= m->cpu_ns) m->cpu_ns = v;
}

/* Anonymous and shared memory. The cheap form counts a page once per process
 * that maps it (an upper bound); the exact form divides shared pages. */
static void sample_mem(struct cg_member *m, int exact) {
  char buf[4096];
  if (exact && read_proc(m->rpid, "smaps_rollup", buf, sizeof(buf)) > 0 && strstr(buf, "\nPss_Anon:")) {
    m->mem = kb_line(buf, "\nPss_Anon:") + kb_line(buf, "\nPss_Shmem:");
    m->swap = kb_line(buf, "\nSwapPss:");
    return;
  }
  if (read_proc(m->rpid, "status", buf, sizeof(buf)) < 0) { m->mem = m->swap = 0ULL; return; }
  m->mem = kb_line(buf, "\nRssAnon:") + kb_line(buf, "\nRssShmem:");
  m->swap = kb_line(buf, "\nVmSwap:");
}

/* ---- shadow tree -------------------------------------------------------- */

static int shadow_path(struct cgs *c, uint32_t node, const char *leaf, char *out, size_t cap) {
  char rel[CG_PATH_MAX];
  int n = cg_path(&c->t, node, rel, sizeof(rel));
  if (n < 0) return n;
  n = snprintf(out, cap, "%s%s%s%s", c->base, (n == 1) ? "" : rel, leaf ? "/" : "", leaf ? leaf : "");
  return (n > 0 && (size_t)n < cap) ? 0 : -ENAMETOOLONG;
}

static void rm_tree(int dfd, const char *name) {
  int fd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd >= 0) {
    DIR *d = fdopendir(fd);
    if (!d) { close(fd); return; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
      if (unlinkat(fd, de->d_name, 0) != 0) rm_tree(fd, de->d_name);
    }
    closedir(d);
  }
  (void)unlinkat(dfd, name, AT_REMOVEDIR);
}

/* Files that report changes must stay writable for the keeper itself: a write
 * is what makes the kernel send IN_MODIFY. Their real mode is kept aside. */
static int is_notifying(const struct cg_fdef *f) {
  return (f->file == CG_F_EVENTS || f->file == CG_F_MEM_EVENTS ||
          f->file == CG_F_MEM_EVENTS_LOCAL || f->file == CG_F_PIDS_EVENTS) ? 1 : 0;
}

static int shadow_file(struct cgs *c, uint32_t node, const struct cg_fdef *f, uint32_t uid, uint32_t gid) {
  char p[1600];
  int rc = shadow_path(c, node, f->name, p, sizeof(p));
  if (rc < 0) return rc;
  int fd = open(p, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return (errno == EEXIST) ? 0 : -errno;
  struct ayana_xattr_meta m;
  memset(&m, 0, sizeof(m));
  m.magic = AYANA_XATTR_META_MAGIC;
  if (uid != 0u) { m.uid = uid; m.flags |= AYANA_META_F_HAS_UID; }
  if (gid != 0u) { m.gid = gid; m.flags |= AYANA_META_F_HAS_GID; }
  if (is_notifying(f)) { m.mode = f->mode; m.flags |= AYANA_META_F_HAS_MODE; }
  if (m.flags != 0u && fsetxattr(fd, AYANA_XATTR_META_NAME, &m, sizeof(m), 0) != 0 && uid != 0u) rc = -errno;
  if (rc == 0 && fchmod(fd, is_notifying(f) ? 0644 : f->mode) != 0) rc = -errno;
  close(fd);
  return rc;
}

/* Create the missing files of a directory and remove those that went away. */
static int shadow_files(struct cgs *c, uint32_t node, uint32_t uid, uint32_t gid) {
  for (const struct cg_fdef *f = cg_files; f->name; f++) {
    if (cg_file_present(&c->t, node, f)) {
      int rc = shadow_file(c, node, f, uid, gid);
      if (rc < 0) return rc;
    } else {
      char p[1600];
      if (shadow_path(c, node, f->name, p, sizeof(p)) == 0) (void)unlink(p);
    }
  }
  return 0;
}

static uint32_t shadow_owner(struct cgs *c, uint32_t node, const char *leaf) {
  char p[1600];
  struct ayana_xattr_meta m;
  if (shadow_path(c, node, leaf, p, sizeof(p)) < 0) return 0u;
  if (lgetxattr(p, AYANA_XATTR_META_NAME, &m, sizeof(m)) != (ssize_t)sizeof(m)) return 0u;
  return (m.magic == AYANA_XATTR_META_MAGIC && (m.flags & AYANA_META_F_HAS_UID)) ? m.uid : 0u;
}

static void notify_file(struct cgs *c, uint32_t node, const char *leaf) {
  char p[1600];
  if (shadow_path(c, node, leaf, p, sizeof(p)) < 0) return;
  int fd = open(p, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return;
  if (ftruncate(fd, 0) != 0) { /* the watcher still sees the state on its next read */ }
  close(fd);
}

/* ---- storage ------------------------------------------------------------ */

static void flush(struct cgs *c) {
  if (!c->dirty) return;
  /* Nothing is stored until something differs from an empty hierarchy. */
  uint32_t cells = cg_store_cells(&c->t);
  if (!c->stored && cells <= 2u) { c->dirty = 0; return; }
  if (c->ops.publish(c->ops.ud, &c->t, cells) == 0) { c->dirty = 0; c->stored = 1; }
}

/* ---- derived state ------------------------------------------------------ */

static uint32_t want_hold(const struct cgs *c, const struct cg_member *m) {
  uint32_t w = 0u;
  if (c->t.n_freeze && cg_eff_freeze(&c->t, m->node)) w |= HOLD_R_FREEZE;
  if (c->t.n_cpu_limit && cg_eff_throttled(&c->t, m->node)) w |= HOLD_R_CPU;
  return w;
}

static void apply_hold(struct cgs *c, struct cg_member *m, int sync) {
  uint32_t w = want_hold(c, m), old = m->hold_want;
  if (w == old) return;
  m->hold_want = w;
  if (w & ~old) {
    if (m->starttime == 0ULL) m->starttime = stat_field(m->rpid, 22);
    c->ops.hold(c->ops.ud, m->rpid, m->starttime, w & ~old, sync);
  }
  if (old & ~w) {
    /* Reports of the finished hold may still be in the pipe: ignore everything
     * up to the confirmation of this release. */
    if (w == 0u) { m->hold_state = HOLD_S_NONE; m->hold_skip++; }
    c->ops.unhold(c->ops.ud, m->rpid, old & ~w, (w == 0u) ? 1 : 0);
  }
}

static void apply_holds(struct cgs *c) {
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    if (c->t.members[i].rpid != 0u) apply_hold(c, &c->t.members[i], 0);
  }
}

/* A child of a member that exists but is not registered yet. */
static int has_unregistered_child(struct cgs *c, uint32_t node) {
  int found = 0;
  DIR *d = opendir("/proc");
  if (!d) return 0;
  struct dirent *de;
  while (!found && (de = readdir(d)) != NULL) {
    uint32_t pid = (uint32_t)strtoul(de->d_name, NULL, 10);
    if (pid <= 1u || cg_member_by_rpid(&c->t, pid)) continue;
    const struct cg_member *pm = cg_member_by_rpid(&c->t, (uint32_t)stat_field(pid, 4));
    found = (pm && cg_is_descendant(&c->t, pm->node, node)) ? 1 : 0;
  }
  closedir(d);
  return found;
}

/* A cgroup is frozen when it has to be and every process in it is stopped. */
static int is_frozen(struct cgs *c, uint32_t node) {
  if (!cg_eff_freeze(&c->t, node)) return 0;
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    const struct cg_member *m = &c->t.members[i];
    if (m->rpid != 0u && m->hold_state == HOLD_S_NONE && cg_is_descendant(&c->t, m->node, node)) return 0;
  }
  int pending = 0;
  for (uint32_t i = 0u; c->t.resv_used != 0u && i < c->t.resv_cap; i++) {
    if (c->t.resv[i].tok == 0ULL || !cg_is_descendant(&c->t, c->t.resv[i].node, node)) continue;
    if (c->t.resv[i].lost_ms != 0ULL) return 0;    /* the child has lost its parent */
    pending = 1;
  }
  /* All parents stand still. Either a fork happened, then the child is about to
   * register and to be stopped, or it did not and cannot happen now. */
  return (pending && has_unregistered_child(c, node)) ? 0 : 1;
}

/* Compare cgroup.events of every cgroup with what was last reported. */
static void update_events(struct cgs *c) {
  for (uint32_t i = 1u; i < c->t.cap; i++) {
    if (c->t.nodes[i].kind != CG_CELL_NODE) continue;
    struct cg_vol *v = &c->t.vol[i];
    uint32_t pop = v->sub ? 1u : 0u;
    uint32_t fro = (c->t.n_freeze || v->frozen) ? (uint32_t)is_frozen(c, i) : 0u;
    if (pop == v->populated && fro == v->frozen) continue;
    v->populated = pop;
    v->frozen = fro;
    notify_file(c, i, "cgroup.events");
  }
}

/* Lower the priority of all threads by the weight of the cgroup. The nice value
 * chosen by the program is kept: only the difference is applied. */
static int apply_nice(struct cgs *c, struct cg_member *m) {
  int want = c->t.n_weight ? cg_eff_nice(&c->t, m->node) : 0;
  int d = want - m->nice_delta;
  if (d == 0) return 0;
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/task", m->rpid);
  DIR *dir = opendir(path);
  if (!dir) return 0;
  int rc = 0;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    id_t tid = (id_t)strtoul(de->d_name, NULL, 10);
    if (tid == 0u) continue;
    errno = 0;
    int cur = getpriority(PRIO_PROCESS, tid);
    if (errno != 0) continue;
    if (setpriority(PRIO_PROCESS, tid, cur + d) != 0 && errno != ESRCH) rc = -errno;
  }
  closedir(dir);
  if (rc == 0) m->nice_delta = want;
  return rc;
}

static int apply_nice_all(struct cgs *c, uint32_t node) {
  int rc = 0;
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    struct cg_member *m = &c->t.members[i];
    if (m->rpid == 0u || !cg_is_descendant(&c->t, m->node, node)) continue;
    int r = apply_nice(c, m);
    if (r < 0) rc = r;
  }
  return rc;
}

/* ---- accounting --------------------------------------------------------- */

static uint64_t cpu_usage(struct cgs *c, uint32_t node, uint64_t *user) {
  uint64_t total = 0ULL, us = 0ULL;
  for (uint32_t i = 0u; i < c->t.cap; i++) {
    if (c->t.nodes[i].kind == CG_CELL_NODE && cg_is_descendant(&c->t, i, node)) {
      total += c->t.nodes[i].cpu_ns;
      us += c->t.nodes[i].cpu_user_ns;
    }
  }
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    struct cg_member *m = &c->t.members[i];
    if (m->rpid == 0u || !cg_is_descendant(&c->t, m->node, node)) continue;
    sample_cpu(m);
    total += (m->cpu_ns > m->cpu_join_ns) ? m->cpu_ns - m->cpu_join_ns : 0ULL;
    if (user) {
      uint64_t v = 0ULL;
      if (proc_cpu(m->rpid, CLK_VIRT, &v) == 0) m->cpu_user_ns = v;
      us += (m->cpu_user_ns > m->cpu_join_user_ns) ? m->cpu_user_ns - m->cpu_join_user_ns : 0ULL;
    }
  }
  if (user) *user = (us < total) ? us : total;
  return total;
}

/* Leave the CPU time used so far in the cgroup that the process leaves. */
static void settle_cpu(struct cgs *c, struct cg_member *m) {
  struct cg_node *n = &c->t.nodes[m->node];
  uint64_t v = 0ULL;
  sample_cpu(m);
  if (proc_cpu(m->rpid, CLK_VIRT, &v) == 0) m->cpu_user_ns = v;
  if (m->cpu_ns > m->cpu_join_ns) n->cpu_ns += m->cpu_ns - m->cpu_join_ns;
  if (m->cpu_user_ns > m->cpu_join_user_ns) n->cpu_user_ns += m->cpu_user_ns - m->cpu_join_user_ns;
  m->cpu_join_ns = m->cpu_ns;
  m->cpu_join_user_ns = m->cpu_user_ns;
}

static int is_dying(const struct cg_member *m, uint64_t ms) {
  return (m->dying_ms != 0ULL && ms - m->dying_ms < DYING_MS) ? 1 : 0;
}

static void mem_sample_node(struct cgs *c, uint32_t node, int exact) {
  uint64_t mem = 0ULL, swap = 0ULL;
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    struct cg_member *m = &c->t.members[i];
    if (m->rpid == 0u || !cg_is_descendant(&c->t, m->node, node)) continue;
    sample_mem(m, exact);
    mem += m->mem;
    swap += m->swap;
  }
  c->t.vol[node].mem = mem;
  c->t.vol[node].swap = swap;
  if (exact) {
    c->t.vol[node].mem_seen_ms = now_ms();
    if (mem > c->t.nodes[node].mem_peak) c->t.nodes[node].mem_peak = mem;
  }
}

static void refresh_threads(struct cgs *c, uint32_t node) {
  uint64_t ms = now_ms();
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    struct cg_member *m = &c->t.members[i];
    if (m->rpid == 0u || !cg_is_descendant(&c->t, m->node, node)) continue;
    uint64_t n = stat_field(m->rpid, 20);
    m->nthr = n ? (uint32_t)n : 1u;
    if (m->vfork_pend && ms - m->vfork_ms > VFORK_MS) m->vfork_pend = 0u;
  }
}

/* Room for one more task? The cached counts never fall behind, because every
 * clone asks here while a limit exists; they are refreshed before a refusal. */
static int pids_admit(struct cgs *c, uint32_t node) {
  if (c->t.n_pids_limit == 0u) return 0;
  uint32_t over = cg_pids_over(&c->t, node, 1u);
  if (over == CG_NONE) return 0;
  refresh_threads(c, over);
  over = cg_pids_over(&c->t, node, 1u);
  if (over == CG_NONE) return 0;
  cg_pids_event(&c->t, over);
  c->dirty = 1;
  for (uint32_t n = over; n != CG_ROOT; n = c->t.nodes[n].parent) {
    if (cg_controllers(&c->t, n) & CG_C_PIDS) notify_file(c, n, "pids.events");
  }
  return -EAGAIN;
}

/* ---- killing ------------------------------------------------------------ */

static void kill_member(struct cgs *c, struct cg_member *m) {
  m->dying_ms = now_ms();
  if (m->starttime != 0ULL && stat_field(m->rpid, 22) != m->starttime) return;   /* gone, pid reused */
  c->ops.kill(c->ops.ud, m->rpid);
}

/* A vfork child is not registered before it calls execve. Those that exist now
 * are found through their parent; one that is created later registers, meets
 * the tombstone of its parent and is killed then. */
static void kill_vfork_children(struct cgs *c, uint32_t node) {
  DIR *d = opendir("/proc");
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    uint32_t pid = (uint32_t)strtoul(de->d_name, NULL, 10);
    if (pid <= 1u || cg_member_by_rpid(&c->t, pid)) continue;
    if (!cg_member_by_rpid(&c->t, (uint32_t)stat_field(pid, 4))) continue;
    int pfd = (int)syscall(SYS_pidfd_open, (int)pid, 0);
    if (pfd < 0) continue;
    /* Read the parent again now that the descriptor pins the process. */
    const struct cg_member *pm = cg_member_by_rpid(&c->t, (uint32_t)stat_field(pid, 4));
    if (pm && cg_is_descendant(&c->t, pm->node, node)) (void)syscall(SYS_pidfd_send_signal, pfd, SIGKILL, NULL, 0);
    close(pfd);
  }
  closedir(d);
}

static uint32_t kill_subtree(struct cgs *c, uint32_t node) {
  uint32_t n = 0u;
  if (c->t.vol[node].sub == 0u) return 0u;
  kill_vfork_children(c, node);
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    struct cg_member *m = &c->t.members[i];
    if (m->rpid == 0u || !cg_is_descendant(&c->t, m->node, node)) continue;
    kill_member(c, m);
    n++;
  }
  for (uint32_t i = 0u; i < c->t.resv_cap; i++) {
    if (c->t.resv[i].tok != 0ULL && cg_is_descendant(&c->t, c->t.resv[i].node, node)) c->t.resv[i].killed = 1u;
  }
  return n;
}

static void mem_event(struct cgs *c, uint32_t node, size_t field) {
  uint32_t first = node;
  for (uint32_t n = node; n != CG_NONE; n = c->t.nodes[n].parent) {
    uint64_t *ev = (uint64_t *)((char *)&c->t.nodes[n] + field);
    ev[0]++;
    if (n == first) ev[1]++;
    if (n != CG_ROOT && (cg_controllers(&c->t, n) & CG_C_MEMORY)) {
      notify_file(c, n, "memory.events");
      if (n == first) notify_file(c, n, "memory.events.local");
    }
  }
  c->dirty = 1;
}

static void oom(struct cgs *c, uint32_t node) {
  mem_event(c, node, offsetof(struct cg_node, ev_max));
  mem_event(c, node, offsetof(struct cg_node, ev_oom));
  struct cg_member *v = NULL;
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    struct cg_member *m = &c->t.members[i];
    if (m->rpid == 0u || !cg_is_descendant(&c->t, m->node, node)) continue;
    if (!v || m->mem + m->swap > v->mem + v->swap) v = m;
  }
  if (!v) return;
  uint32_t grp = CG_NONE, vnode = v->node;
  for (uint32_t n = vnode;; n = c->t.nodes[n].parent) {
    if (c->t.nodes[n].flags & CG_NF_OOM_GROUP) grp = n;
    if (n == node) break;
  }
  if (grp == CG_NONE) {
    kill_member(c, v);
    mem_event(c, vnode, offsetof(struct cg_node, ev_oom_kill));
    return;
  }
  uint32_t n = kill_subtree(c, grp);
  for (uint32_t i = 0u; i < n; i++) mem_event(c, vnode, offsetof(struct cg_node, ev_oom_kill));
  mem_event(c, grp, offsetof(struct cg_node, ev_oom_group));
}

static void mem_check(struct cgs *c, uint32_t node, uint64_t ms) {
  struct cg_node *n = &c->t.nodes[node];
  struct cg_vol *v = &c->t.vol[node];
  v->mem_next_ms = ms + 200ULL;
  if (v->sub == 0u) return;
  mem_sample_node(c, node, 0);
  uint64_t used = cg_mem_charged(n, v->mem, v->swap);
  if (used > n->mem_max) {
    mem_sample_node(c, node, 1);
    used = cg_mem_charged(n, v->mem, v->swap);
  } else if (v->mem > n->mem_peak && ms - v->mem_seen_ms >= MEM_FRESH_MS) {
    mem_sample_node(c, node, 1);
  }
  if (used > n->mem_max) {
    v->mem_next_ms = ms + 20ULL;
    for (uint32_t i = 0u; i < c->t.members_cap; i++) {
      const struct cg_member *m = &c->t.members[i];
      /* The last victim is still giving its memory back. */
      if (m->rpid != 0u && is_dying(m, ms) && cg_is_descendant(&c->t, m->node, node)) return;
    }
    oom(c, node);
  } else if (used > n->mem_max / 10ULL * 9ULL) {
    v->mem_next_ms = ms + 20ULL;
  } else if (used > n->mem_max / 2ULL) {
    v->mem_next_ms = ms + 50ULL;
  }
}

/* ---- life cycle --------------------------------------------------------- */

struct cgs *cgs_new(const char *root_real, const struct cgs_ops *ops) {
  if (!root_real || root_real[0] == '\0') return NULL;
  struct cgs *c = (struct cgs *)calloc(1u, sizeof(*c));
  if (!c) return NULL;
  c->ops = *ops;
  int n = snprintf(c->base, sizeof(c->base), "%s/.ayana/cgroup", root_real);
  if (n <= 0 || (size_t)n >= sizeof(c->base) || cg_tree_init(&c->t) < 0) { free(c); return NULL; }
  return c;
}

void cgs_free(struct cgs *c) {
  if (!c) return;
  for (uint32_t i = 0u; i < TOMBS; i++) free(c->tomb[i].gone_path);
  cg_tree_free(&c->t);
  free(c);
}

static void restore_member(void *ud, const struct cg_member_rec *r) {
  struct cgs *c = (struct cgs *)ud;
  struct cg_member *m = cg_member_by_rpid(&c->t, r->rpid);
  if (!m || r->starttime == 0ULL || stat_field(r->rpid, 22) != r->starttime) return;
  cg_member_move(&c->t, m, r->node);
  m->starttime = r->starttime;
  m->cpu_join_ns = r->cpu_join_ns;
  m->nice_delta = r->nice_delta;
  if (cg_valid(&c->t, r->ns_slot, r->ns_id)) { m->ns_slot = r->ns_slot; m->ns_id = r->ns_id; }
}

void cgs_start(struct cgs *c, const uint8_t *cells, uint32_t count) {
  if (!c) return;
  char top[600];
  snprintf(top, sizeof(top), "%s", c->base);
  *strrchr(top, '/') = '\0';
  int restored = (cells && cg_load(&c->t, cells, count, restore_member, c) == 0) ? 1 : 0;
  if (cells) c->stored = 1;
  if (!restored) rm_tree(AT_FDCWD, c->base);
  (void)mkdir(top, 0700);
  if (mkdir(c->base, 0755) != 0 && errno != EEXIST) return;
  for (uint32_t i = 0u; i < c->t.cap; i++) {
    /* Parents may sit in a higher slot: create the whole chain. */
    if (c->t.nodes[i].kind != CG_CELL_NODE) continue;
    char p[1600];
    if (shadow_path(c, i, NULL, p, sizeof(p)) < 0) continue;
    for (char *s = p + strlen(c->base) + 1u; i != CG_ROOT && (s = strchr(s, '/')) != NULL; s++) {
      *s = '\0';
      (void)mkdir(p, 0755);
      *s = '/';
    }
    if (i != CG_ROOT) (void)mkdir(p, 0755);
    (void)shadow_files(c, i, 0u, 0u);
  }
  /* A link of the root file system into /sys/fs/cgroup is resolved by the
   * kernel inside the root directory, where this link leads to the tree. */
  char link_p[640];
  char *sys = link_p + snprintf(link_p, sizeof(link_p), "%.*s", (int)(strlen(top) - strlen("/.ayana")), top);
  static const char *const dirs[] = { "/sys", "/sys/fs" };
  for (size_t i = 0u; i < 2u; i++) {
    snprintf(sys, 32u, "%s", dirs[i]);
    (void)mkdir(link_p, 0755);
  }
  snprintf(sys, 32u, "/sys/fs/cgroup");
  (void)rmdir(link_p);
  if (symlink("/.ayana/cgroup", link_p) != 0) { /* already there, or not permitted */ }

  c->dirty = 1;
  if (restored) {
    refresh_threads(c, CG_ROOT);
    apply_holds(c);
    update_events(c);
  }
  flush(c);
}

int cgs_reserve(struct cgs *c, uint32_t parent_rpid, uint64_t tok) {
  if (!c) return 0;
  struct cg_member *pm = cg_member_by_rpid(&c->t, parent_rpid);
  if (!pm) return 0;
  if (is_dying(pm, now_ms())) return -EAGAIN;
  if (pm->node == CG_ROOT) return 0;
  int rc = pids_admit(c, pm->node);
  if (rc == 0) rc = cg_resv_add(&c->t, tok, pm->node, parent_rpid);
  if (rc == 0) update_events(c);
  flush(c);
  return rc;
}

void cgs_unreserve(struct cgs *c, uint64_t tok) {
  if (c && cg_resv_del(&c->t, tok, NULL)) {
    update_events(c);
    flush(c);
  }
}

void cgs_reserve_lost(struct cgs *c, uint64_t tok) {
  if (!c || tok == 0ULL || c->t.resv_used == 0u) return;
  for (uint32_t i = 0u; i < c->t.resv_cap; i++) {
    if (c->t.resv[i].tok != tok || c->t.resv[i].lost_ms != 0ULL) continue;
    c->t.resv[i].lost_ms = now_ms();
    c->lost++;
  }
}

/* Drop lost reservations whose child never came. Returns the time in ms until
 * the next one expires, or -1. */
static int expire_lost(struct cgs *c, uint64_t ms) {
  int next = -1;
  c->lost = 0u;
  for (uint32_t i = 0u; c->t.resv_used != 0u && i < c->t.resv_cap; i++) {
    const struct cg_resv *r = &c->t.resv[i];
    if (r->tok == 0ULL || r->lost_ms == 0ULL) continue;
    if (ms - r->lost_ms >= LOST_MS) { cgs_unreserve(c, r->tok); continue; }
    int left = (int)(LOST_MS - (ms - r->lost_ms));
    if (next < 0 || left < next) next = left;
    c->lost++;
  }
  return next;
}

static struct tomb *find_tomb(struct cgs *c, uint32_t vpid) {
  struct tomb *best = NULL;
  if (vpid == 0u) return NULL;
  for (uint32_t i = 0u; i < TOMBS; i++) {
    if (c->tomb[i].vpid == vpid && (!best || c->tomb[i].ms > best->ms)) best = &c->tomb[i];
  }
  return best;
}

void cgs_proc_add(struct cgs *c, uint32_t rpid, uint32_t vpid, uint32_t ppid_virt, uint64_t tok) {
  if (!c || rpid == 0u) return;
  struct cg_resv rv;
  memset(&rv, 0, sizeof(rv));
  struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  if (m) {
    m->vpid = vpid;
    cgs_unreserve(c, tok);
    return;
  }
  /* The reservation is released after the member exists, so the cgroup never
   * looks empty in between. */
  uint32_t node = CG_ROOT, ns = CG_ROOT, ns_id = c->t.nodes[CG_ROOT].id, killed = 0u;
  int reserved = 0;
  for (uint32_t i = 0u; tok != 0ULL && c->t.resv_used != 0u && i < c->t.resv_cap; i++) {
    if (c->t.resv[i].tok == tok) { rv = c->t.resv[i]; reserved = 1; break; }
  }
  struct cg_member *pm = cg_member_by_vpid(&c->t, ppid_virt);
  struct tomb *tb = pm ? NULL : find_tomb(c, ppid_virt);
  if (tb && (now_ms() - tb->ms > TOMB_MS || !cg_valid(&c->t, tb->node, tb->node_id))) tb = NULL;
  int32_t nice_delta = 0;
  if (pm) {
    node = pm->node; ns = pm->ns_slot; ns_id = pm->ns_id;
    nice_delta = pm->nice_delta;
    killed = is_dying(pm, now_ms()) ? 1u : 0u;
    if (!reserved && pm->vfork_pend) pm->vfork_pend--;
  } else if (tb) {
    node = tb->node; ns = tb->ns_slot; ns_id = tb->ns_id;
    killed = tb->killed;
  }
  if (reserved) {
    node = rv.node;
    killed |= rv.killed;
  }
  m = cg_member_add(&c->t, rpid, vpid, node);
  (void)cg_resv_del(&c->t, tok, NULL);
  if (!m) return;                      /* out of memory: counted as root */
  m->ns_slot = ns;
  m->ns_id = ns_id;
  m->nice_delta = nice_delta;
  if (node == CG_ROOT && ns == CG_ROOT) return;
  m->starttime = stat_field(rpid, 22);
  cg_pids_note_peak(&c->t, node);
  if (killed) kill_member(c, m);
  else apply_hold(c, m, 1);
  update_events(c);
  c->dirty = 1;
  flush(c);
}

void cgs_proc_del(struct cgs *c, uint32_t rpid) {
  if (!c) return;
  struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  if (!m) return;
  if (m->node == CG_ROOT && m->ns_slot == CG_ROOT) { cg_member_del(&c->t, m); return; }
  settle_cpu(c, m);
  struct tomb *tb = &c->tomb[c->tomb_next++ % TOMBS];
  free(tb->gone_path);
  *tb = (struct tomb){ m->vpid, m->node, c->t.nodes[m->node].id, m->ns_slot, m->ns_id,
                       m->dying_ms != 0ULL, now_ms(), NULL };
  cg_member_del(&c->t, m);
  update_events(c);
  c->dirty = 1;
  flush(c);
}

int cgs_clone_check(struct cgs *c, uint32_t rpid, int is_thread) {
  if (!c) return 0;
  struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  if (!m || m->node == CG_ROOT) return 0;
  int rc = is_dying(m, now_ms()) ? -EAGAIN : pids_admit(c, m->node);
  if (rc == 0) {
    if (is_thread) m->nthr++;
    else { m->vfork_pend++; m->vfork_ms = now_ms(); }
    cg_pids_note_peak(&c->t, m->node);
  }
  flush(c);
  return rc;
}

/* ---- files -------------------------------------------------------------- */

int cgs_open(struct cgs *c, const char *path, uint32_t oflags, uint32_t rpid,
             uint32_t euid, int privileged, struct cgs_file *out) {
  if (!c) return -ENOENT;
  uint32_t node = CG_ROOT;
  const struct cg_fdef *f = NULL;
  int rc = cg_resolve(&c->t, path, &node, &f);
  if (rc == -ENOENT && (oflags & O_CREAT)) return -EACCES;
  if (rc < 0) return rc;
  if ((oflags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return -EEXIST;
  if (rc == 0) return -EISDIR;
  uint32_t acc = oflags & O_ACCMODE;
  if (acc != O_RDONLY && (f->mode & 0222u) == 0u) return -EACCES;
  if (acc != O_WRONLY && (f->mode & 0444u) == 0u) return -EACCES;
  const struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  memset(out, 0, sizeof(*out));
  out->used = 1u;
  out->node = node;
  out->node_id = c->t.nodes[node].id;
  out->ns_slot = m ? m->ns_slot : CG_ROOT;
  out->ns_id = m ? m->ns_id : c->t.nodes[CG_ROOT].id;
  out->euid = euid;
  out->privileged = privileged ? 1u : 0u;
  out->f = f;
  return 0;
}

static void read_pids(struct cgs *c, uint32_t node, int threads, struct cg_buf *b) {
  for (uint32_t i = 0u; i < c->t.members_cap; i++) {
    const struct cg_member *m = &c->t.members[i];
    if (m->rpid == 0u || m->node != node) continue;
    cg_printf(b, "%u\n", m->vpid);
    if (!threads) continue;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%u/task", m->rpid);
    DIR *d = opendir(path);
    if (!d) continue;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      uint32_t tid = (uint32_t)strtoul(de->d_name, NULL, 10);
      if (tid != 0u && tid != m->rpid) cg_printf(b, "%u\n", tid);
    }
    closedir(d);
  }
}

static void read_cpu_stat(struct cgs *c, uint32_t node, struct cg_buf *b) {
  const struct cg_node *n = &c->t.nodes[node];
  uint64_t user = 0ULL, total = cpu_usage(c, node, &user);
  cg_printf(b, "usage_usec %llu\nuser_usec %llu\nsystem_usec %llu\n",
            (unsigned long long)(total / 1000ULL), (unsigned long long)(user / 1000ULL),
            (unsigned long long)((total - user) / 1000ULL));
  if (node != CG_ROOT && (cg_controllers(&c->t, node) & CG_C_CPU)) {
    cg_printf(b, "nr_periods %llu\nnr_throttled %llu\nthrottled_usec %llu\n",
              (unsigned long long)n->nr_periods, (unsigned long long)n->nr_throttled,
              (unsigned long long)n->throttled_us);
  }
}

int cgs_read(struct cgs *c, const struct cgs_file *h, struct cg_buf *b) {
  b->len = 0u;
  if (!c || !cg_valid(&c->t, h->node, h->node_id) || !cg_file_present(&c->t, h->node, h->f)) return -ENODEV;
  uint32_t node = h->node;
  int rc = 0;
  switch (h->f->file) {
    case CG_F_PROCS:    read_pids(c, node, 0, b); break;
    case CG_F_THREADS:  read_pids(c, node, 1, b); break;
    case CG_F_CPU_STAT: read_cpu_stat(c, node, b); break;
    case CG_F_PIDS_CURRENT:
    case CG_F_PIDS_PEAK:
      refresh_threads(c, node);
      cg_pids_note_peak(&c->t, node);
      rc = cg_read(&c->t, node, h->f, b);
      break;
    case CG_F_MEM_CURRENT:
    case CG_F_MEM_PEAK:
    case CG_F_SWAP_CURRENT:
      if (now_ms() - c->t.vol[node].mem_seen_ms >= MEM_FRESH_MS) mem_sample_node(c, node, 1);
      rc = cg_read(&c->t, node, h->f, b);
      break;
    case CG_F_MEM_STAT: {
      uint64_t anon = 0ULL, shmem = 0ULL;
      for (uint32_t i = 0u; i < c->t.members_cap; i++) {
        const struct cg_member *m = &c->t.members[i];
        char buf[4096];
        if (m->rpid == 0u || !cg_is_descendant(&c->t, m->node, node)) continue;
        if (read_proc(m->rpid, "smaps_rollup", buf, sizeof(buf)) > 0 && strstr(buf, "\nPss_Anon:")) {
          anon += kb_line(buf, "\nPss_Anon:");
          shmem += kb_line(buf, "\nPss_Shmem:");
        } else if (read_proc(m->rpid, "status", buf, sizeof(buf)) > 0) {
          anon += kb_line(buf, "\nRssAnon:");
          shmem += kb_line(buf, "\nRssShmem:");
        }
      }
      cg_printf(b, "anon %llu\nshmem %llu\n", (unsigned long long)anon, (unsigned long long)shmem);
      break;
    }
    default: rc = cg_read(&c->t, node, h->f, b); break;
  }
  return (rc == 0 && b->oom) ? -ENOMEM : rc;
}

static uint32_t common_ancestor(const struct cg_tree *t, uint32_t a, uint32_t b) {
  while (!cg_is_descendant(t, b, a)) a = t->nodes[a].parent;
  return a;
}

static int move_proc(struct cgs *c, const struct cgs_file *h, uint32_t rpid, uint32_t vpid) {
  uint32_t dst = h->node;
  struct cg_member *m = (vpid == 0u) ? cg_member_by_rpid(&c->t, rpid) : cg_member_by_vpid(&c->t, vpid);
  if (!m) return -ESRCH;
  int rc = cg_can_host(&c->t, dst);
  if (rc < 0) return rc;
  if (!h->privileged) {
    /* Write access to the common ancestor is needed too, not only to dst. */
    if (shadow_owner(c, common_ancestor(&c->t, m->node, dst), "cgroup.procs") != h->euid) return -EACCES;
  }
  if (h->ns_slot != CG_ROOT) {
    if (!cg_valid(&c->t, h->ns_slot, h->ns_id) || !cg_is_descendant(&c->t, m->node, h->ns_slot) ||
        !cg_is_descendant(&c->t, dst, h->ns_slot)) {
      return -ENOENT;
    }
  }
  if (m->node == dst) return 0;
  settle_cpu(c, m);
  if (m->starttime == 0ULL) m->starttime = stat_field(m->rpid, 22);
  cg_member_move(&c->t, m, dst);
  refresh_threads(c, dst);
  cg_pids_note_peak(&c->t, dst);
  (void)apply_nice(c, m);
  apply_hold(c, m, 0);
  update_events(c);
  c->dirty = 1;
  return 0;
}

static int switch_controllers(struct cgs *c, uint32_t node, const struct cg_act *a) {
  int rc = 0;
  for (uint32_t i = 1u; i < c->t.cap; i++) {
    if (c->t.nodes[i].kind != CG_CELL_NODE || c->t.nodes[i].parent != node) continue;
    int r = shadow_files(c, i, shadow_owner(c, i, "cgroup.procs"), 0u);
    if (r < 0) rc = r;
  }
  if (a->disable) {
    if (a->disable & CG_C_CPU) (void)apply_nice_all(c, node);
    apply_holds(c);
  }
  if (rc < 0) {
    c->t.nodes[node].ctl &= ~a->enable;
    for (uint32_t i = 1u; i < c->t.cap; i++) {
      if (c->t.nodes[i].kind == CG_CELL_NODE && c->t.nodes[i].parent == node) (void)shadow_files(c, i, 0u, 0u);
    }
  }
  return rc;
}

int cgs_write(struct cgs *c, const struct cgs_file *h, uint32_t rpid, const char *text, size_t len) {
  if (!c || !cg_valid(&c->t, h->node, h->node_id) || !cg_file_present(&c->t, h->node, h->f)) return -ENODEV;
  /* The owner of a cgroup namespace must not change its own limits. */
  if (h->ns_slot != CG_ROOT && h->ns_slot == h->node && h->ns_id == h->node_id &&
      (h->f->flags & CG_FF_DELEGATABLE) == 0u) {
    return -EPERM;
  }
  struct cg_node before = c->t.nodes[h->node];
  struct cg_act a;
  int rc = cg_write(&c->t, h->node, h->f, text, len, &a);
  if (rc < 0) return rc;
  c->dirty = 1;
  switch (a.kind) {
    case CG_ACT_MOVE:   rc = move_proc(c, h, rpid, a.vpid); break;
    case CG_ACT_KILL:   (void)kill_subtree(c, h->node); break;
    case CG_ACT_FREEZE: apply_holds(c); update_events(c); break;
    case CG_ACT_CTL:    rc = switch_controllers(c, h->node, &a); break;
    case CG_ACT_PIDS:   refresh_threads(c, h->node); break;
    case CG_ACT_MEM:    c->t.vol[h->node].mem_next_ms = 0ULL; (void)cgs_tick(c); break;
    case CG_ACT_CPU_MAX:
      c->t.vol[h->node].cpu_next_us = 0ULL;
      if (c->t.nodes[h->node].cpu_quota_us == CG_MAX && c->t.vol[h->node].throttled) {
        c->t.nodes[h->node].throttled_us += now_us() - c->t.vol[h->node].throttle_since_us;
        c->t.vol[h->node].throttled = 0u;
      }
      for (uint32_t i = 0u; i < c->t.members_cap; i++) {
        if (c->t.members[i].rpid != 0u && c->t.members[i].hold_want != want_hold(c, &c->t.members[i])) {
          apply_hold(c, &c->t.members[i], 0);
        }
      }
      break;
    case CG_ACT_WEIGHT:
      rc = apply_nice_all(c, h->node);
      if (rc < 0) {                    /* a priority once given up may not come back */
        c->t.nodes[h->node].cpu_weight = before.cpu_weight;
        c->t.n_weight += (before.cpu_weight != 100u) ? 1u : 0u;
        (void)apply_nice_all(c, h->node);
      }
      break;
    default: break;
  }
  flush(c);
  return rc;
}

static int split_path(const char *path, char *dir, size_t cap, const char **leaf) {
  size_t l = strlen(path);
  while (l > 0u && path[l - 1u] == '/') l--;
  if (l >= cap) return -ENAMETOOLONG;
  memcpy(dir, path, l);
  dir[l] = '\0';
  char *s = strrchr(dir, '/');
  if (!s || s[1] == '\0') { *leaf = ""; return 0; }
  *s = '\0';
  *leaf = s + 1;
  return 0;
}

int cgs_mkdir(struct cgs *c, const char *path, uint32_t mode, uint32_t uid, uint32_t gid) {
  if (!c) return -EPERM;
  char dir[1100], p[1600];
  const char *leaf = NULL;
  int rc = split_path(path, dir, sizeof(dir), &leaf);
  if (rc < 0) return rc;
  if (*leaf == '\0') return -EEXIST;
  uint32_t parent = CG_ROOT, node = CG_NONE;
  const struct cg_fdef *f = NULL;
  rc = cg_resolve(&c->t, dir, &parent, &f);
  if (rc < 0) return rc;
  if (rc == 1) return -ENOTDIR;
  rc = cg_mkdir(&c->t, parent, leaf, &node);
  if (rc < 0) return rc;
  rc = shadow_path(c, node, NULL, p, sizeof(p));
  if (rc == 0 && mkdir(p, 0755) != 0 && errno != EEXIST) rc = -errno;
  if (rc == 0) rc = shadow_files(c, node, uid, gid);
  if (rc == 0 && (uid != 0u || gid != 0u || (mode & 07777u) != 0755u)) {
    struct ayana_xattr_meta m;
    memset(&m, 0, sizeof(m));
    m.magic = AYANA_XATTR_META_MAGIC;
    m.flags = AYANA_META_F_HAS_MODE;
    m.mode = mode & 07777u;
    if (uid != 0u) { m.uid = uid; m.flags |= AYANA_META_F_HAS_UID; }
    if (gid != 0u) { m.gid = gid; m.flags |= AYANA_META_F_HAS_GID; }
    if (lsetxattr(p, AYANA_XATTR_META_NAME, &m, sizeof(m), 0) != 0 && uid != 0u) rc = -errno;
  }
  if (rc < 0) {
    rm_tree(AT_FDCWD, p);
    (void)cg_rmdir(&c->t, node);
    return rc;
  }
  c->dirty = 1;
  flush(c);
  return 0;
}

int cgs_rmdir(struct cgs *c, const char *path) {
  if (!c) return -EPERM;
  uint32_t node = CG_ROOT;
  const struct cg_fdef *f = NULL;
  int rc = cg_resolve(&c->t, path, &node, &f);
  if (rc < 0) return rc;
  if (rc == 1) return -ENOTDIR;
  rc = cg_rmdir_check(&c->t, node);
  if (rc < 0) return rc;
  char p[1600], rel[CG_PATH_MAX];
  rc = shadow_path(c, node, NULL, p, sizeof(p));
  if (rc < 0) return rc;
  (void)cg_path(&c->t, node, rel, sizeof(rel));
  for (uint32_t i = 0u; i < TOMBS; i++) {
    struct tomb *tb = &c->tomb[i];
    if (tb->vpid != 0u && !tb->gone_path && tb->node == node && tb->node_id == c->t.nodes[node].id) {
      tb->gone_path = strdup(rel);
    }
  }
  rc = cg_rmdir(&c->t, node);
  rm_tree(AT_FDCWD, p);
  c->dirty = 1;
  flush(c);
  return rc;
}

/* ---- namespaces and /proc ----------------------------------------------- */

int cgs_unshare(struct cgs *c, uint32_t rpid) {
  if (!c) return -EINVAL;
  struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  if (!m) return -ESRCH;
  m->ns_slot = m->node;
  m->ns_id = c->t.nodes[m->node].id;
  if (m->starttime == 0ULL) m->starttime = stat_field(rpid, 22);
  c->dirty = 1;
  flush(c);
  return 0;
}

int cgs_ns_path(struct cgs *c, uint32_t rpid, char *out, size_t cap) {
  if (!c) return -ENODEV;
  const struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  if (!m) return cg_path(&c->t, CG_ROOT, out, cap);
  if (!cg_valid(&c->t, m->ns_slot, m->ns_id)) return -ENODEV;
  return cg_path(&c->t, m->ns_slot, out, cap);
}

int cgs_root_from_ns(struct cgs *c, uint32_t rpid, char *out, size_t cap) {
  if (!c) return -ENODEV;
  const struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  uint32_t ns = (m && cg_valid(&c->t, m->ns_slot, m->ns_id)) ? m->ns_slot : CG_ROOT;
  return cg_path_from(&c->t, CG_ROOT, ns, out, cap);
}

int cgs_proc_cgroup(struct cgs *c, uint32_t reader_rpid, uint32_t vpid, char *out, size_t cap) {
  if (!c) return snprintf(out, cap, "0::/\n");
  const struct cg_member *r = cg_member_by_rpid(&c->t, reader_rpid);
  uint32_t ns = (r && cg_valid(&c->t, r->ns_slot, r->ns_id)) ? r->ns_slot : CG_ROOT;
  const struct cg_member *m = cg_member_by_vpid(&c->t, vpid);
  uint32_t node = CG_ROOT;
  char path[CG_PATH_MAX + 200u];
  if (m) {
    node = m->node;
  } else {
    const struct tomb *tb = find_tomb(c, vpid);
    if (tb && tb->gone_path) return snprintf(out, cap, "0::%s (deleted)\n", tb->gone_path);
    if (tb && cg_valid(&c->t, tb->node, tb->node_id)) node = tb->node;
  }
  if (cg_path_from(&c->t, node, ns, path, sizeof(path)) < 0) return 0;
  return snprintf(out, cap, "0::%s\n", path);
}

int cgs_proc_cgroups(struct cgs *c, char *out, size_t cap) {
  uint32_t n = c ? c->t.count : 1u, on = c ? 1u : 0u;
  return snprintf(out, cap,
                  "#subsys_name\thierarchy\tnum_cgroups\tenabled\n"
                  "cpu\t0\t%u\t%u\nmemory\t0\t%u\t%u\npids\t0\t%u\t%u\n", n, on, n, on, n, on);
}

char cgs_visible_state(struct cgs *c, uint32_t rpid, char st) {
  if (!c || st != 't') return st;
  const struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  if (!m) return st;
  if (m->hold_want == 0u) return m->hold_skip ? 'R' : st;    /* released a moment ago */
  if (m->hold_state == HOLD_S_JOBCTL) return 'T';
  /* Linux sleeps interruptibly in the freezer; a throttled task is runnable. */
  return (m->hold_want & HOLD_R_FREEZE) ? 'S' : 'R';
}

/* ---- time --------------------------------------------------------------- */

void cgs_hold_state(struct cgs *c, uint32_t rpid, uint32_t state) {
  if (!c) return;
  struct cg_member *m = cg_member_by_rpid(&c->t, rpid);
  if (!m) return;
  if (m->hold_skip != 0u) {
    if (state == HOLD_S_RELEASED) m->hold_skip--;
    return;
  }
  if (state == HOLD_S_RELEASED || m->hold_state == state) return;
  m->hold_state = state;
  update_events(c);
}

int cgs_tick(struct cgs *c) {
  if (!c) return -1;
  int lost = c->lost ? expire_lost(c, now_ms()) : -1;
  if (c->t.n_cpu_limit == 0u && c->t.n_mem_limit == 0u) return lost;
  uint64_t us = now_us(), next = us + 1000000ULL;
  int changed = 0, any = 0;
  for (uint32_t i = 1u; i < c->t.cap; i++) {
    const struct cg_node *n = &c->t.nodes[i];
    struct cg_vol *v = &c->t.vol[i];
    if (n->kind != CG_CELL_NODE) continue;
    /* An empty cgroup needs no timer; a debt of throttling expires with it. */
    if (n->cpu_quota_us != CG_MAX && (v->sub != 0u || v->throttled)) {
      any = 1;
      if (us >= v->cpu_next_us) {
        uint32_t was = v->throttled;
        (void)cg_cpu_step(&c->t, i, us, cpu_usage(c, i, NULL), &v->cpu_next_us);
        if (was != v->throttled) changed = 1;
      }
      if (v->cpu_next_us < next) next = v->cpu_next_us;
    }
    if ((n->mem_max != CG_MAX || n->swap_max != CG_MAX) && v->sub != 0u) {
      any = 1;
      if (us / 1000ULL >= v->mem_next_ms) mem_check(c, i, us / 1000ULL);
      if (v->mem_next_ms * 1000ULL < next) next = v->mem_next_ms * 1000ULL;
    }
  }
  if (changed) { apply_holds(c); c->dirty = 1; }
  flush(c);
  if (!any) return lost;
  us = now_us();
  int wait = (next <= us) ? 0 : (int)((next - us + 999ULL) / 1000ULL);
  return (lost >= 0 && lost < wait) ? lost : wait;
}
