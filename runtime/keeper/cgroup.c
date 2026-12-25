/*
 * Emulated cgroup v2, pure logic. See cgroup.h.
 *
 * Error numbers and corner cases follow kernel/cgroup/cgroup.c, pids.c, the
 * memory and the cpu controller; the places that differ on purpose say so.
 */
#define _GNU_SOURCE
#include "cgroup.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CG_INIT_NODES    16u
#define CG_INIT_MEMBERS  64u
#define CG_INIT_RESV     16u
#define CG_VFORK_TTL_MS  1000u
#define CG_PAGE          4096ULL

const struct cg_fdef cg_files[] = {
  { "cgroup.type",            CG_F_TYPE,        0644, 0, CG_FF_NOT_ON_ROOT },
  { "cgroup.procs",           CG_F_PROCS,       0644, 0, CG_FF_DELEGATABLE },
  { "cgroup.threads",         CG_F_THREADS,     0644, 0, CG_FF_DELEGATABLE },
  { "cgroup.controllers",     CG_F_CONTROLLERS, 0444, 0, 0 },
  { "cgroup.subtree_control", CG_F_SUBTREE,     0644, 0, CG_FF_DELEGATABLE },
  { "cgroup.events",          CG_F_EVENTS,      0444, 0, CG_FF_NOT_ON_ROOT },
  { "cgroup.max.descendants", CG_F_MAX_DESC,    0644, 0, 0 },
  { "cgroup.max.depth",       CG_F_MAX_DEPTH,   0644, 0, 0 },
  { "cgroup.stat",            CG_F_STAT,        0444, 0, 0 },
  { "cgroup.freeze",          CG_F_FREEZE,      0644, 0, CG_FF_NOT_ON_ROOT },
  { "cgroup.kill",            CG_F_KILL,        0200, 0, CG_FF_NOT_ON_ROOT },
  { "cpu.stat",               CG_F_CPU_STAT,    0444, 0, 0 },
  { "pids.max",               CG_F_PIDS_MAX,     0644, CG_C_PIDS, CG_FF_NOT_ON_ROOT },
  { "pids.current",           CG_F_PIDS_CURRENT, 0444, CG_C_PIDS, CG_FF_NOT_ON_ROOT },
  { "pids.peak",              CG_F_PIDS_PEAK,    0444, CG_C_PIDS, CG_FF_NOT_ON_ROOT },
  { "pids.events",            CG_F_PIDS_EVENTS,  0444, CG_C_PIDS, CG_FF_NOT_ON_ROOT },
  { "memory.current",         CG_F_MEM_CURRENT,  0444, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.min",             CG_F_MEM_MIN,      0644, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.low",             CG_F_MEM_LOW,      0644, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.high",            CG_F_MEM_HIGH,     0644, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.max",             CG_F_MEM_MAX,      0644, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.peak",            CG_F_MEM_PEAK,     0444, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.events",          CG_F_MEM_EVENTS,   0444, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.events.local",    CG_F_MEM_EVENTS_LOCAL, 0444, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.stat",            CG_F_MEM_STAT,     0444, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.oom.group",       CG_F_MEM_OOM_GROUP, 0644, CG_C_MEMORY, CG_FF_NOT_ON_ROOT | CG_FF_DELEGATABLE },
  { "memory.swap.current",    CG_F_SWAP_CURRENT, 0444, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "memory.swap.max",        CG_F_SWAP_MAX,     0644, CG_C_MEMORY, CG_FF_NOT_ON_ROOT },
  { "cpu.weight",             CG_F_CPU_WEIGHT,   0644, CG_C_CPU, CG_FF_NOT_ON_ROOT },
  { "cpu.weight.nice",        CG_F_CPU_WEIGHT_NICE, 0644, CG_C_CPU, CG_FF_NOT_ON_ROOT },
  { "cpu.max",                CG_F_CPU_MAX,      0644, CG_C_CPU, CG_FF_NOT_ON_ROOT },
  { NULL, 0, 0, 0, 0 },
};

static const struct { const char *name; uint32_t bit; } cg_ctls[] = {
  { "cpu", CG_C_CPU }, { "memory", CG_C_MEMORY }, { "pids", CG_C_PIDS },
};

/* ---- text buffer -------------------------------------------------------- */

void cg_buf_free(struct cg_buf *b) {
  if (!b) return;
  free(b->p);
  memset(b, 0, sizeof(*b));
}

void cg_add(struct cg_buf *b, const void *p, size_t n) {
  if (!b || b->oom) return;
  if (b->len + n + 1u > b->cap) {
    size_t ncap = b->cap ? b->cap * 2u : 512u;
    while (ncap < b->len + n + 1u) ncap *= 2u;
    char *np = (char *)realloc(b->p, ncap);
    if (!np) { b->oom = 1; return; }
    b->p = np;
    b->cap = ncap;
  }
  memcpy(b->p + b->len, p, n);
  b->len += n;
  b->p[b->len] = '\0';
}

void cg_printf(struct cg_buf *b, const char *fmt, ...) {
  if (!b || b->oom) return;
  for (;;) {
    size_t room = b->cap - b->len;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? room : 0u, fmt, ap);
    va_end(ap);
    if (n < 0) { b->oom = 1; return; }
    if (b->p && (size_t)n < room) { b->len += (size_t)n; return; }
    size_t ncap = b->cap ? b->cap * 2u : 512u;
    while (ncap < b->len + (size_t)n + 1u) ncap *= 2u;
    char *np = (char *)realloc(b->p, ncap);
    if (!np) { b->oom = 1; return; }
    b->p = np;
    b->cap = ncap;
  }
}

/* ---- tree --------------------------------------------------------------- */

static void node_ctl_defaults(struct cg_node *n, uint32_t ctl) {
  if (ctl & CG_C_CPU) {
    n->cpu_weight = 100u;
    n->cpu_quota_us = CG_MAX;
    n->cpu_period_us = 100000ULL;
  }
  if (ctl & CG_C_PIDS) n->pids_max = CG_MAX;
  if (ctl & CG_C_MEMORY) {
    n->mem_max = CG_MAX;
    n->swap_max = CG_MAX;
    n->flags &= ~CG_NF_OOM_GROUP;
  }
}

static void node_defaults(struct cg_node *n) {
  memset(n, 0, sizeof(*n));
  n->kind = CG_CELL_NODE;
  n->max_depth = CG_MAX;
  n->max_desc = CG_MAX;
  node_ctl_defaults(n, CG_C_ALL);
}

static void recount_limits(struct cg_tree *t) {
  t->n_pids_limit = t->n_mem_limit = t->n_cpu_limit = t->n_freeze = t->n_weight = 0u;
  for (uint32_t i = 1u; i < t->cap; i++) {
    const struct cg_node *n = &t->nodes[i];
    if (n->kind != CG_CELL_NODE) continue;
    if (n->pids_max != CG_MAX) t->n_pids_limit++;
    if (n->mem_max != CG_MAX || n->swap_max != CG_MAX) t->n_mem_limit++;
    if (n->cpu_quota_us != CG_MAX) t->n_cpu_limit++;
    if (n->flags & CG_NF_FREEZE) t->n_freeze++;
    if (n->cpu_weight != 100u) t->n_weight++;
  }
}

int cg_tree_init(struct cg_tree *t) {
  memset(t, 0, sizeof(*t));
  t->cap = CG_INIT_NODES;
  t->members_cap = CG_INIT_MEMBERS;
  t->resv_cap = CG_INIT_RESV;
  t->nodes = (struct cg_node *)calloc(t->cap, sizeof(*t->nodes));
  t->vol = (struct cg_vol *)calloc(t->cap, sizeof(*t->vol));
  t->members = (struct cg_member *)calloc(t->members_cap, sizeof(*t->members));
  t->resv = (struct cg_resv *)calloc(t->resv_cap, sizeof(*t->resv));
  if (!t->nodes || !t->vol || !t->members || !t->resv) { cg_tree_free(t); return -ENOMEM; }
  node_defaults(&t->nodes[CG_ROOT]);
  t->nodes[CG_ROOT].id = 1u;
  t->nodes[CG_ROOT].parent = CG_NONE;
  t->next_id = 2u;
  t->count = 1u;
  return 0;
}

void cg_tree_free(struct cg_tree *t) {
  free(t->nodes);
  free(t->vol);
  free(t->members);
  free(t->resv);
  memset(t, 0, sizeof(*t));
}

int cg_valid(const struct cg_tree *t, uint32_t slot, uint32_t id) {
  return (slot < t->cap && t->nodes[slot].kind == CG_CELL_NODE && t->nodes[slot].id == id) ? 1 : 0;
}

int cg_is_descendant(const struct cg_tree *t, uint32_t node, uint32_t ancestor) {
  while (node != CG_NONE) {
    if (node == ancestor) return 1;
    node = t->nodes[node].parent;
  }
  return 0;
}

uint32_t cg_controllers(const struct cg_tree *t, uint32_t node) {
  return (node == CG_ROOT) ? CG_C_ALL : t->nodes[t->nodes[node].parent].ctl;
}

int cg_file_present(const struct cg_tree *t, uint32_t node, const struct cg_fdef *f) {
  if (node == CG_ROOT && (f->flags & CG_FF_NOT_ON_ROOT) != 0u) return 0;
  return (f->ctl == 0u || (cg_controllers(t, node) & f->ctl) != 0u) ? 1 : 0;
}

static uint32_t find_child(const struct cg_tree *t, uint32_t parent, const char *name, size_t len) {
  for (uint32_t i = 1u; i < t->cap; i++) {
    const struct cg_node *n = &t->nodes[i];
    if (n->kind == CG_CELL_NODE && n->parent == parent &&
        strncmp(n->name, name, len) == 0 && n->name[len] == '\0') {
      return i;
    }
  }
  return CG_NONE;
}

static const struct cg_fdef *find_file(const char *name, size_t len) {
  for (const struct cg_fdef *f = cg_files; f->name; f++) {
    if (strlen(f->name) == len && memcmp(f->name, name, len) == 0) return f;
  }
  return NULL;
}

int cg_resolve(const struct cg_tree *t, const char *path, uint32_t *out_node,
               const struct cg_fdef **out_file) {
  uint32_t cur = CG_ROOT;
  const char *p = path;
  *out_file = NULL;
  for (;;) {
    while (*p == '/') p++;
    if (*p == '\0') break;
    size_t len = strcspn(p, "/");
    if (len > CG_NAME_MAX) return -ENAMETOOLONG;
    uint32_t c = find_child(t, cur, p, len);
    if (c == CG_NONE) {
      const struct cg_fdef *f = find_file(p, len);
      if (!f || !cg_file_present(t, cur, f)) return -ENOENT;
      if (p[len] != '\0') return -ENOTDIR;
      *out_node = cur;
      *out_file = f;
      return 1;
    }
    cur = c;
    p += len;
  }
  *out_node = cur;
  return 0;
}

int cg_path(const struct cg_tree *t, uint32_t node, char *out, size_t cap) {
  return cg_path_from(t, node, CG_ROOT, out, cap);
}

int cg_path_from(const struct cg_tree *t, uint32_t node, uint32_t ns, char *out, size_t cap) {
  uint32_t common = ns;
  size_t up = 0u;
  while (!cg_is_descendant(t, node, common)) {
    common = t->nodes[common].parent;
    up++;
  }
  size_t len = up * 3u;
  for (uint32_t n = node; n != common; n = t->nodes[n].parent) len += strlen(t->nodes[n].name) + 1u;
  if (len == 0u) {
    if (cap < 2u) return -ENAMETOOLONG;
    memcpy(out, "/", 2u);
    return 1;
  }
  if (len + 1u > cap) return -ENAMETOOLONG;
  for (size_t i = 0u; i < up; i++) memcpy(out + i * 3u, "/..", 3u);
  size_t pos = len;
  out[pos] = '\0';
  for (uint32_t n = node; n != common; n = t->nodes[n].parent) {
    size_t l = strlen(t->nodes[n].name);
    pos -= l;
    memcpy(out + pos, t->nodes[n].name, l);
    out[--pos] = '/';
  }
  return (int)len;
}

static uint32_t subtree_nodes(const struct cg_tree *t, uint32_t node) {
  uint32_t c = 0u;
  for (uint32_t i = 1u; i < t->cap; i++) {
    if (i != node && t->nodes[i].kind == CG_CELL_NODE && cg_is_descendant(t, i, node)) c++;
  }
  return c;
}

int cg_mkdir(struct cg_tree *t, uint32_t parent, const char *name, uint32_t *out_node) {
  size_t len = strlen(name);
  if (len == 0u) return -ENOENT;
  if (len > CG_NAME_MAX) return -ENAMETOOLONG;
  /* A newline would make /proc/<pid>/cgroup impossible to parse. */
  if (strchr(name, '\n')) return -EINVAL;
  if (strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EINVAL;
  /* Also refused while the controller is off, so that switching it on later
   * can never collide with a directory. */
  if (find_child(t, parent, name, len) != CG_NONE || find_file(name, len)) return -EEXIST;

  char pbuf[CG_PATH_MAX];
  int pl = cg_path(t, parent, pbuf, sizeof(pbuf));
  if (pl < 0 || (size_t)pl + 1u + len >= sizeof(pbuf)) return -ENAMETOOLONG;

  uint64_t level = 1u;
  for (uint32_t n = parent; n != CG_NONE; n = t->nodes[n].parent) {
    if (t->nodes[n].max_desc != CG_MAX && subtree_nodes(t, n) >= t->nodes[n].max_desc) return -EAGAIN;
    if (level > t->nodes[n].max_depth) return -EAGAIN;
    level++;
  }
  if (t->count >= CG_MAX_NODES) return -EAGAIN;

  uint32_t slot = CG_NONE;
  for (uint32_t i = 1u; i < t->cap; i++) {
    if (t->nodes[i].kind == CG_CELL_FREE) { slot = i; break; }
  }
  if (slot == CG_NONE) {
    uint32_t ncap = t->cap * 2u;
    struct cg_node *nn = (struct cg_node *)realloc(t->nodes, (size_t)ncap * sizeof(*nn));
    if (!nn) return -ENOMEM;
    t->nodes = nn;
    struct cg_vol *nv = (struct cg_vol *)realloc(t->vol, (size_t)ncap * sizeof(*nv));
    if (!nv) return -ENOMEM;
    t->vol = nv;
    memset(nn + t->cap, 0, (size_t)(ncap - t->cap) * sizeof(*nn));
    memset(nv + t->cap, 0, (size_t)(ncap - t->cap) * sizeof(*nv));
    slot = t->cap;
    t->cap = ncap;
  }
  struct cg_node *n = &t->nodes[slot];
  node_defaults(n);
  memset(&t->vol[slot], 0, sizeof(t->vol[slot]));
  n->slot = slot;
  n->id = t->next_id++;
  if (t->next_id == 0u) t->next_id = 2u;
  n->parent = parent;
  memcpy(n->name, name, len + 1u);
  t->count++;
  t->vol[parent].children++;
  t->vol[slot].frozen = (uint32_t)cg_eff_freeze(t, slot);
  *out_node = slot;
  return 0;
}

int cg_rmdir_check(const struct cg_tree *t, uint32_t node) {
  if (node == CG_ROOT) return -EBUSY;
  if (t->vol[node].sub != 0u || t->vol[node].children != 0u) return -EBUSY;
  return 0;
}

int cg_rmdir(struct cg_tree *t, uint32_t node) {
  int rc = cg_rmdir_check(t, node);
  if (rc < 0) return rc;
  struct cg_node *n = &t->nodes[node];
  struct cg_node *pn = &t->nodes[n->parent];
  pn->cpu_ns += n->cpu_ns;           /* the parent keeps the time of its dead children */
  pn->cpu_user_ns += n->cpu_user_ns;
  t->vol[n->parent].children--;
  memset(n, 0, sizeof(*n));
  memset(&t->vol[node], 0, sizeof(t->vol[node]));
  t->count--;
  recount_limits(t);
  return 0;
}

/* ---- membership --------------------------------------------------------- */

static void count_add(struct cg_tree *t, uint32_t node, int d) {
  t->vol[node].direct = (uint32_t)((int)t->vol[node].direct + d);
  for (uint32_t n = node; n != CG_NONE; n = t->nodes[n].parent) {
    t->vol[n].sub = (uint32_t)((int)t->vol[n].sub + d);
  }
}

struct cg_member *cg_member_by_rpid(struct cg_tree *t, uint32_t rpid) {
  if (rpid == 0u) return NULL;
  for (uint32_t i = 0u; i < t->members_cap; i++) {
    if (t->members[i].rpid == rpid) return &t->members[i];
  }
  return NULL;
}

struct cg_member *cg_member_by_vpid(struct cg_tree *t, uint32_t vpid) {
  if (vpid == 0u) return NULL;
  for (uint32_t i = 0u; i < t->members_cap; i++) {
    if (t->members[i].rpid != 0u && t->members[i].vpid == vpid) return &t->members[i];
  }
  return NULL;
}

struct cg_member *cg_member_add(struct cg_tree *t, uint32_t rpid, uint32_t vpid, uint32_t node) {
  struct cg_member *m = NULL;
  for (uint32_t i = 0u; i < t->members_cap; i++) {
    if (t->members[i].rpid == 0u) { m = &t->members[i]; break; }
  }
  if (!m) {
    uint32_t ncap = t->members_cap * 2u;
    struct cg_member *nm = (struct cg_member *)realloc(t->members, (size_t)ncap * sizeof(*nm));
    if (!nm) return NULL;
    memset(nm + t->members_cap, 0, (size_t)t->members_cap * sizeof(*nm));
    t->members = nm;
    m = &nm[t->members_cap];
    t->members_cap = ncap;
  }
  memset(m, 0, sizeof(*m));
  m->rpid = rpid;
  m->vpid = vpid;
  m->node = node;
  m->ns_slot = CG_ROOT;
  m->ns_id = t->nodes[CG_ROOT].id;
  m->nthr = 1u;
  t->members_used++;
  count_add(t, node, 1);
  return m;
}

void cg_member_del(struct cg_tree *t, struct cg_member *m) {
  count_add(t, m->node, -1);
  memset(m, 0, sizeof(*m));
  t->members_used--;
}

void cg_member_move(struct cg_tree *t, struct cg_member *m, uint32_t node) {
  count_add(t, node, 1);             /* add first: a common ancestor never looks empty */
  count_add(t, m->node, -1);
  m->node = node;
}

/* The no-internal-process rule: a cgroup other than the root cannot hold
 * processes while it hands controllers to its children. */
int cg_can_host(const struct cg_tree *t, uint32_t node) {
  return (node == CG_ROOT || t->nodes[node].ctl == 0u) ? 0 : -EBUSY;
}

int cg_resv_add(struct cg_tree *t, uint64_t tok, uint32_t node, uint32_t parent_rpid) {
  struct cg_resv *r = NULL;
  for (uint32_t i = 0u; i < t->resv_cap; i++) {
    if (t->resv[i].tok == 0ULL) { r = &t->resv[i]; break; }
  }
  if (!r) {
    uint32_t ncap = t->resv_cap * 2u;
    struct cg_resv *nr = (struct cg_resv *)realloc(t->resv, (size_t)ncap * sizeof(*nr));
    if (!nr) return -ENOMEM;
    memset(nr + t->resv_cap, 0, (size_t)t->resv_cap * sizeof(*nr));
    t->resv = nr;
    r = &nr[t->resv_cap];
    t->resv_cap = ncap;
  }
  r->tok = tok;
  r->node = node;
  r->parent_rpid = parent_rpid;
  r->killed = 0u;
  r->lost_ms = 0ULL;
  t->resv_used++;
  count_add(t, node, 1);
  return 0;
}

int cg_resv_del(struct cg_tree *t, uint64_t tok, struct cg_resv *out) {
  if (tok == 0ULL || t->resv_used == 0u) return 0;
  for (uint32_t i = 0u; i < t->resv_cap; i++) {
    if (t->resv[i].tok != tok) continue;
    if (out) *out = t->resv[i];
    count_add(t, t->resv[i].node, -1);
    memset(&t->resv[i], 0, sizeof(t->resv[i]));
    t->resv_used--;
    return 1;
  }
  return 0;
}

/* ---- pids --------------------------------------------------------------- */

uint64_t cg_pids_count(const struct cg_tree *t, uint32_t node) {
  uint64_t c = 0ULL;
  for (uint32_t i = 0u; i < t->members_cap; i++) {
    const struct cg_member *m = &t->members[i];
    if (m->rpid != 0u && cg_is_descendant(t, m->node, node)) c += (uint64_t)m->nthr + m->vfork_pend;
  }
  for (uint32_t i = 0u; t->resv_used != 0u && i < t->resv_cap; i++) {
    if (t->resv[i].tok != 0ULL && cg_is_descendant(t, t->resv[i].node, node)) c++;
  }
  return c;
}

uint32_t cg_pids_over(const struct cg_tree *t, uint32_t node, uint32_t n) {
  for (; node != CG_NONE; node = t->nodes[node].parent) {
    if (t->nodes[node].pids_max != CG_MAX && cg_pids_count(t, node) + n > t->nodes[node].pids_max) {
      return node;
    }
  }
  return CG_NONE;
}

void cg_pids_event(struct cg_tree *t, uint32_t node) {
  for (; node != CG_NONE; node = t->nodes[node].parent) t->nodes[node].pids_ev_max++;
}

void cg_pids_note_peak(struct cg_tree *t, uint32_t node) {
  for (; node != CG_NONE; node = t->nodes[node].parent) {
    uint64_t c = cg_pids_count(t, node);
    if (c > t->nodes[node].pids_peak) t->nodes[node].pids_peak = c;
  }
}

/* ---- freezer and cpu ---------------------------------------------------- */

int cg_eff_freeze(const struct cg_tree *t, uint32_t node) {
  for (; node != CG_NONE; node = t->nodes[node].parent) {
    if (t->nodes[node].flags & CG_NF_FREEZE) return 1;
  }
  return 0;
}

int cg_eff_throttled(const struct cg_tree *t, uint32_t node) {
  for (; node != CG_NONE; node = t->nodes[node].parent) {
    if (t->vol[node].throttled) return 1;
  }
  return 0;
}

/* Scheduler weights of nice 0..19 (nice 0 = 1024 = cgroup weight 100). */
static const uint32_t nice_weight[20] = {
  1024, 820, 655, 526, 423, 335, 272, 215, 172, 137, 110, 87, 70, 56, 45, 36, 29, 23, 18, 15,
};

static int nearest_nice(uint64_t w) {
  int best = 0;
  uint64_t bd = ~0ULL;
  for (int i = 0; i < 20; i++) {
    uint64_t d = (w > nice_weight[i]) ? w - nice_weight[i] : nice_weight[i] - w;
    if (d < bd) { bd = d; best = i; }
  }
  return best;
}

int cg_weight_to_nice(uint32_t weight) {
  return nearest_nice((uint64_t)weight * 1024ULL / 100ULL);
}

uint32_t cg_nice_to_weight(int nice) {
  if (nice < 0) nice = 0;
  if (nice > 19) nice = 19;
  return (nice_weight[nice] * 100u + 512u) / 1024u;
}

int cg_eff_nice(const struct cg_tree *t, uint32_t node) {
  uint64_t w = 1024ULL * 1024ULL;
  for (; node != CG_NONE; node = t->nodes[node].parent) w = w * t->nodes[node].cpu_weight / 100ULL;
  return nearest_nice(w / 1024ULL);
}

int cg_cpu_step(struct cg_tree *t, uint32_t node, uint64_t now_us, uint64_t usage_ns,
                uint64_t *next_us) {
  struct cg_node *n = &t->nodes[node];
  struct cg_vol *v = &t->vol[node];
  uint64_t period = n->cpu_period_us;
  uint64_t quota_ns = n->cpu_quota_us * 1000ULL;
  int fresh = (v->period_start_us == 0ULL) ? 1 : 0;
  if (fresh || usage_ns < v->period_base_ns) {
    v->period_start_us = now_us;
    v->period_base_ns = usage_ns;
  }
  uint64_t used = usage_ns - v->period_base_ns;
  uint64_t passed = (now_us - v->period_start_us) / period;
  int idle = (used == 0ULL && !fresh) ? 1 : 0;
  if (passed > 0ULL) {
    /* Unused time expires; time used beyond the quota is a debt that later
     * periods pay, so the average is exact although we only sample. */
    uint64_t grant = passed * quota_ns;
    uint64_t pay = (used < grant) ? used : grant;
    v->period_base_ns += pay;
    v->period_start_us += passed * period;
    used -= pay;
    if (!idle) {
      n->nr_periods += passed;
      if (v->throttled) n->nr_throttled += passed - 1ULL;
    }
  }
  if (used >= quota_ns) {
    if (!v->throttled) {
      v->throttled = 1u;
      v->throttle_since_us = now_us;
      n->nr_throttled++;
    } else if (passed > 0ULL) {
      n->nr_throttled++;
    }
    *next_us = v->period_start_us + (used / quota_ns) * period;
    return 1;
  }
  if (v->throttled) {
    v->throttled = 0u;
    n->throttled_us += now_us - v->throttle_since_us;
  }
  uint64_t step = (quota_ns - used) / 4000ULL;
  if (step < 2000ULL) step = 2000ULL;
  if (step > 20000ULL) step = 20000ULL;
  if (idle) step = (period < 100000ULL) ? period : 100000ULL;
  *next_us = now_us + step;
  return 0;
}

uint64_t cg_mem_charged(const struct cg_node *n, uint64_t mem, uint64_t swap) {
  if (n->swap_max == CG_MAX || swap <= n->swap_max) return mem;
  return mem + (swap - n->swap_max);
}

/* ---- control files ------------------------------------------------------ */

static int parse_u64(const char *s, uint64_t *out) {
  if (*s == '+') s++;
  if (*s < '0' || *s > '9') return -EINVAL;
  uint64_t v = 0ULL;
  for (; *s >= '0' && *s <= '9'; s++) {
    uint64_t d = (uint64_t)(*s - '0');
    if (v > (CG_MAX - 1ULL - d) / 10ULL) return -ERANGE;
    v = v * 10ULL + d;
  }
  if (*s != '\0') return -EINVAL;
  *out = v;
  return 0;
}

static int parse_int(const char *s, int64_t *out) {
  int neg = (*s == '-') ? 1 : 0;
  uint64_t v = 0ULL;
  int rc = parse_u64(neg ? s + 1 : s, &v);
  if (neg && s[1] == '+') return -EINVAL;
  if (rc < 0) return rc;
  if (v > 0x7fffffffULL + (uint64_t)neg) return -ERANGE;
  *out = neg ? -(int64_t)v : (int64_t)v;
  return 0;
}

/* "max" or a byte count with an optional K/M/G/T suffix, rounded down to pages. */
static int parse_mem(const char *s, uint64_t *out) {
  if (strcmp(s, "max") == 0) { *out = CG_MAX; return 0; }
  char tmp[32];
  size_t l = strlen(s);
  if (l == 0u || l >= sizeof(tmp)) return -EINVAL;
  memcpy(tmp, s, l + 1u);
  unsigned sh = 0u;
  switch (tmp[l - 1u]) {
    case 'k': case 'K': sh = 10u; break;
    case 'm': case 'M': sh = 20u; break;
    case 'g': case 'G': sh = 30u; break;
    case 't': case 'T': sh = 40u; break;
    default: break;
  }
  if (sh) tmp[l - 1u] = '\0';
  uint64_t v = 0ULL;
  if (parse_u64(tmp, &v) < 0) return -EINVAL;
  if (v > ((CG_MAX - CG_PAGE) >> sh)) { *out = CG_MAX; return 0; }
  *out = (v << sh) & ~(CG_PAGE - 1ULL);
  return 0;
}

static int write_subtree(struct cg_tree *t, uint32_t node, char *s, struct cg_act *act) {
  uint32_t en = 0u, dis = 0u;
  char *save = NULL;
  for (char *w = strtok_r(s, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
    uint32_t bit = 0u;
    for (size_t i = 0u; i < sizeof(cg_ctls) / sizeof(cg_ctls[0]); i++) {
      if (strcmp(w + 1, cg_ctls[i].name) == 0) bit = cg_ctls[i].bit;
    }
    if (bit == 0u) return -EINVAL;
    if (*w == '+') { en |= bit; dis &= ~bit; }
    else if (*w == '-') { dis |= bit; en &= ~bit; }
    else return -EINVAL;
  }
  struct cg_node *n = &t->nodes[node];
  en &= ~n->ctl;
  dis &= n->ctl;
  if ((en & ~cg_controllers(t, node)) != 0u) return -ENOENT;
  for (uint32_t i = 1u; i < t->cap; i++) {
    if (t->nodes[i].kind == CG_CELL_NODE && t->nodes[i].parent == node && (t->nodes[i].ctl & dis) != 0u) {
      return -EBUSY;
    }
  }
  /* Linux would turn a populated cgroup into a thread root for the cpu and pids
   * controllers. Threaded cgroups are not emulated, so this is refused too. */
  if (en != 0u && node != CG_ROOT && t->vol[node].direct != 0u) return -EBUSY;
  n->ctl = (n->ctl | en) & ~dis;
  if (dis != 0u) {
    for (uint32_t i = 1u; i < t->cap; i++) {
      if (t->nodes[i].kind == CG_CELL_NODE && t->nodes[i].parent == node) {
        node_ctl_defaults(&t->nodes[i], dis);
        if (dis & CG_C_CPU) t->vol[i].throttled = 0u;
      }
    }
    recount_limits(t);
  }
  act->kind = (en | dis) ? CG_ACT_CTL : CG_ACT_NONE;
  act->enable = en;
  act->disable = dis;
  return 0;
}

static int write_cpu_max(struct cg_node *n, char *s) {
  char *save = NULL;
  char *q = strtok_r(s, " \t", &save);
  char *p = q ? strtok_r(NULL, " \t", &save) : NULL;
  if (!q || strtok_r(NULL, " \t", &save)) return -EINVAL;
  uint64_t quota = CG_MAX, period = n->cpu_period_us;
  if (strcmp(q, "max") != 0 && parse_u64(q, &quota) < 0) return -EINVAL;
  if (p && parse_u64(p, &period) < 0) return -EINVAL;
  if (period < 1000ULL || period > 1000000ULL) return -EINVAL;
  if (quota != CG_MAX && (quota < 1000ULL || quota > (1ULL << 44) / 1000ULL)) return -EINVAL;
  n->cpu_quota_us = quota;
  n->cpu_period_us = period;
  return 0;
}

int cg_write(struct cg_tree *t, uint32_t node, const struct cg_fdef *f,
             const char *text, size_t len, struct cg_act *act) {
  char buf[256];
  memset(act, 0, sizeof(*act));
  while (len > 0u && strchr(" \t\r\n", text[len - 1u]) && text[len - 1u] != '\0') len--;
  while (len > 0u && strchr(" \t\r\n", *text) && *text != '\0') { text++; len--; }
  if (len >= sizeof(buf)) return -E2BIG;
  if (memchr(text, '\0', len)) return -EINVAL;
  memcpy(buf, text, len);
  buf[len] = '\0';

  struct cg_node *n = &t->nodes[node];
  uint64_t u = 0ULL;
  int64_t v = 0;
  int rc = 0;

  switch (f->file) {
    case CG_F_PROCS:
      rc = parse_int(buf, &v);
      if (rc < 0 || v < 0) return -EINVAL;
      act->kind = CG_ACT_MOVE;
      act->vpid = (uint32_t)v;
      return 0;
    case CG_F_THREADS:
      /* Moving single threads needs a threaded subtree. */
      rc = parse_int(buf, &v);
      return (rc < 0 || v < 0) ? -EINVAL : -EOPNOTSUPP;
    case CG_F_TYPE:
      return (strcmp(buf, "threaded") == 0) ? -EOPNOTSUPP : -EINVAL;
    case CG_F_SUBTREE:
      return write_subtree(t, node, buf, act);
    case CG_F_MAX_DEPTH:
    case CG_F_MAX_DESC:
      if (strcmp(buf, "max") == 0) {
        u = CG_MAX;
      } else {
        rc = parse_int(buf, &v);
        if (rc < 0) return rc;
        if (v < 0) return -ERANGE;
        u = (uint64_t)v;
      }
      if (f->file == CG_F_MAX_DEPTH) n->max_depth = u;
      else n->max_desc = u;
      return 0;
    case CG_F_FREEZE:
      rc = parse_int(buf, &v);
      if (rc < 0) return rc;
      if (v < 0 || v > 1) return -ERANGE;
      if (v) n->flags |= CG_NF_FREEZE;
      else n->flags &= ~CG_NF_FREEZE;
      act->kind = CG_ACT_FREEZE;
      break;
    case CG_F_KILL:
      rc = parse_int(buf, &v);
      if (rc < 0) return rc;
      if (v != 1) return -ERANGE;
      act->kind = CG_ACT_KILL;
      return 0;
    case CG_F_PIDS_MAX:
      if (strcmp(buf, "max") == 0) {
        u = CG_MAX;
      } else if (parse_u64(buf, &u) < 0 || u > 4194304ULL) {
        return -EINVAL;
      }
      n->pids_max = u;
      act->kind = CG_ACT_PIDS;
      break;
    case CG_F_MEM_MAX:
    case CG_F_SWAP_MAX:
      rc = parse_mem(buf, &u);
      if (rc < 0) return rc;
      if (f->file == CG_F_MEM_MAX) n->mem_max = u;
      else n->swap_max = u;
      act->kind = CG_ACT_MEM;
      break;
    case CG_F_MEM_MIN:
    case CG_F_MEM_LOW:
    case CG_F_MEM_HIGH:
      /* No reclaim protection and no throttling exist here: only the value
       * that means "off" is accepted. */
      rc = parse_mem(buf, &u);
      if (rc < 0) return rc;
      return (u == ((f->file == CG_F_MEM_HIGH) ? CG_MAX : 0ULL)) ? 0 : -EOPNOTSUPP;
    case CG_F_MEM_OOM_GROUP:
      rc = parse_int(buf, &v);
      if (rc < 0) return rc;
      if (v != 0 && v != 1) return -EINVAL;
      if (v) n->flags |= CG_NF_OOM_GROUP;
      else n->flags &= ~CG_NF_OOM_GROUP;
      return 0;
    case CG_F_CPU_WEIGHT:
      rc = parse_u64(buf, &u);
      if (rc < 0) return rc;
      if (u < 1ULL || u > 10000ULL) return -ERANGE;
      if (u > 100ULL) return -EOPNOTSUPP;     /* an app cannot raise priority */
      n->cpu_weight = (uint32_t)u;
      act->kind = CG_ACT_WEIGHT;
      break;
    case CG_F_CPU_WEIGHT_NICE:
      rc = parse_int(buf, &v);
      if (rc < 0) return rc;
      if (v < -20 || v > 19) return -ERANGE;
      if (v < 0) return -EOPNOTSUPP;
      n->cpu_weight = cg_nice_to_weight((int)v);
      act->kind = CG_ACT_WEIGHT;
      break;
    case CG_F_CPU_MAX:
      rc = write_cpu_max(n, buf);
      if (rc < 0) return rc;
      t->vol[node].period_start_us = 0ULL;
      act->kind = CG_ACT_CPU_MAX;
      break;
    default:
      return -EACCES;
  }
  recount_limits(t);
  return 0;
}

static void put_max(struct cg_buf *b, uint64_t v) {
  if (v == CG_MAX) cg_printf(b, "max\n");
  else cg_printf(b, "%llu\n", (unsigned long long)v);
}

static void put_ctls(struct cg_buf *b, uint32_t mask) {
  const char *sep = "";
  for (size_t i = 0u; i < sizeof(cg_ctls) / sizeof(cg_ctls[0]); i++) {
    if ((mask & cg_ctls[i].bit) == 0u) continue;
    cg_printf(b, "%s%s", sep, cg_ctls[i].name);
    sep = " ";
  }
  if (mask) cg_printf(b, "\n");
}

int cg_read(const struct cg_tree *t, uint32_t node, const struct cg_fdef *f, struct cg_buf *b) {
  const struct cg_node *n = &t->nodes[node];
  const struct cg_vol *v = &t->vol[node];
  int loc = 0;
  switch (f->file) {
    case CG_F_TYPE:        cg_printf(b, "domain\n"); break;
    case CG_F_CONTROLLERS: put_ctls(b, cg_controllers(t, node)); break;
    case CG_F_SUBTREE:     put_ctls(b, n->ctl); break;
    case CG_F_EVENTS:
      cg_printf(b, "populated %u\nfrozen %u\n", v->sub ? 1u : 0u, v->frozen);
      break;
    case CG_F_MAX_DEPTH:   put_max(b, n->max_depth); break;
    case CG_F_MAX_DESC:    put_max(b, n->max_desc); break;
    case CG_F_STAT:
      cg_printf(b, "nr_descendants %u\nnr_dying_descendants 0\n", subtree_nodes(t, node));
      break;
    case CG_F_FREEZE:      cg_printf(b, "%u\n", (n->flags & CG_NF_FREEZE) ? 1u : 0u); break;
    case CG_F_PIDS_MAX:    put_max(b, n->pids_max); break;
    case CG_F_PIDS_CURRENT:
      cg_printf(b, "%llu\n", (unsigned long long)cg_pids_count(t, node));
      break;
    case CG_F_PIDS_PEAK:   cg_printf(b, "%llu\n", (unsigned long long)n->pids_peak); break;
    case CG_F_PIDS_EVENTS: cg_printf(b, "max %llu\n", (unsigned long long)n->pids_ev_max); break;
    case CG_F_MEM_MIN:
    case CG_F_MEM_LOW:     cg_printf(b, "0\n"); break;
    case CG_F_MEM_HIGH:    cg_printf(b, "max\n"); break;
    case CG_F_MEM_MAX:     put_max(b, n->mem_max); break;
    case CG_F_SWAP_MAX:    put_max(b, n->swap_max); break;
    case CG_F_MEM_CURRENT: cg_printf(b, "%llu\n", (unsigned long long)v->mem); break;
    case CG_F_SWAP_CURRENT: cg_printf(b, "%llu\n", (unsigned long long)v->swap); break;
    case CG_F_MEM_PEAK:    cg_printf(b, "%llu\n", (unsigned long long)n->mem_peak); break;
    case CG_F_MEM_EVENTS_LOCAL: loc = 1; /* fall through */
    case CG_F_MEM_EVENTS:
      cg_printf(b, "low 0\nhigh 0\nmax %llu\noom %llu\noom_kill %llu\noom_group_kill %llu\n",
                (unsigned long long)n->ev_max[loc], (unsigned long long)n->ev_oom[loc],
                (unsigned long long)n->ev_oom_kill[loc], (unsigned long long)n->ev_oom_group[loc]);
      break;
    case CG_F_MEM_OOM_GROUP: cg_printf(b, "%u\n", (n->flags & CG_NF_OOM_GROUP) ? 1u : 0u); break;
    case CG_F_CPU_WEIGHT:  cg_printf(b, "%u\n", n->cpu_weight); break;
    case CG_F_CPU_WEIGHT_NICE: cg_printf(b, "%d\n", cg_weight_to_nice(n->cpu_weight)); break;
    case CG_F_CPU_MAX:
      if (n->cpu_quota_us == CG_MAX) cg_printf(b, "max %llu\n", (unsigned long long)n->cpu_period_us);
      else cg_printf(b, "%llu %llu\n", (unsigned long long)n->cpu_quota_us,
                     (unsigned long long)n->cpu_period_us);
      break;
    default: return -EINVAL;
  }
  return 0;
}

/* ---- storage ------------------------------------------------------------ */

static uint32_t stored_members(const struct cg_tree *t) {
  uint32_t c = 0u;
  for (uint32_t i = 0u; i < t->members_cap; i++) {
    const struct cg_member *m = &t->members[i];
    if (m->rpid != 0u && (m->node != CG_ROOT || m->ns_slot != CG_ROOT)) c++;
  }
  return c;
}

uint32_t cg_store_cells(const struct cg_tree *t) {
  return 1u + t->count + (stored_members(t) + CG_MEMBERS_PER_CELL - 1u) / CG_MEMBERS_PER_CELL;
}

void cg_store(const struct cg_tree *t, uint8_t *cells) {
  uint32_t total = cg_store_cells(t);
  memset(cells, 0, (size_t)total * CG_CELL_SIZE);
  struct cg_header_cell *h = (struct cg_header_cell *)cells;
  h->kind = CG_CELL_HEADER;
  h->flags = t->n_pids_limit ? CG_HF_PIDS_LIMIT : 0u;
  h->magic = CG_CELL_MAGIC;
  h->node_cells = t->count;
  h->member_cells = total - 1u - t->count;
  h->next_id = t->next_id;
  uint8_t *p = cells + CG_CELL_SIZE;
  for (uint32_t i = 0u; i < t->cap; i++) {
    if (t->nodes[i].kind != CG_CELL_NODE) continue;
    memcpy(p, &t->nodes[i], sizeof(t->nodes[i]));
    p += CG_CELL_SIZE;
  }
  struct cg_members_cell *mc = NULL;
  for (uint32_t i = 0u; i < t->members_cap; i++) {
    const struct cg_member *m = &t->members[i];
    if (m->rpid == 0u || (m->node == CG_ROOT && m->ns_slot == CG_ROOT)) continue;
    if (!mc || mc->count == CG_MEMBERS_PER_CELL) {
      mc = (struct cg_members_cell *)p;
      mc->kind = CG_CELL_MEMBERS;
      p += CG_CELL_SIZE;
    }
    struct cg_member_rec *r = &mc->rec[mc->count++];
    r->rpid = m->rpid;
    r->node = m->node;
    r->ns_slot = m->ns_slot;
    r->ns_id = m->ns_id;
    r->starttime = m->starttime;
    r->cpu_join_ns = m->cpu_join_ns;
    r->nice_delta = m->nice_delta;
  }
}

/* Every stored node must have a stored parent and there must be no loop. */
static int tree_is_sound(const struct cg_tree *t) {
  for (uint32_t i = 1u; i < t->cap; i++) {
    if (t->nodes[i].kind != CG_CELL_NODE) continue;
    uint32_t n = i, hops = 0u;
    while (n != CG_ROOT) {
      if (n >= t->cap || t->nodes[n].kind != CG_CELL_NODE || ++hops > t->cap) return 0;
      n = t->nodes[n].parent;
    }
  }
  return 1;
}

int cg_load(struct cg_tree *t, const uint8_t *cells, uint32_t count,
            void (*cb)(void *ud, const struct cg_member_rec *rec), void *ud) {
  const struct cg_header_cell *h = (const struct cg_header_cell *)cells;
  if (count == 0u || h->kind != CG_CELL_HEADER || h->magic != CG_CELL_MAGIC) return -EINVAL;
  if (h->node_cells == 0u || h->node_cells > CG_MAX_NODES || h->member_cells > count ||
      1u + h->node_cells + h->member_cells > count) {
    return -EINVAL;
  }
  uint32_t top = 0u;
  for (uint32_t i = 0u; i < h->node_cells; i++) {
    const struct cg_node *n = (const struct cg_node *)(cells + (size_t)(1u + i) * CG_CELL_SIZE);
    if (n->kind != CG_CELL_NODE || n->slot >= 2u * CG_MAX_NODES || n->cpu_period_us == 0ULL ||
        n->name[CG_NAME_MAX] != '\0' || (n->slot != CG_ROOT && n->name[0] == '\0')) {
      return -EINVAL;
    }
    if (n->slot > top) top = n->slot;
  }
  uint32_t cap = t->cap;
  while (cap <= top) cap *= 2u;
  struct cg_node *nn = (struct cg_node *)calloc(cap, sizeof(*nn));
  struct cg_vol *nv = (struct cg_vol *)calloc(cap, sizeof(*nv));
  if (!nn || !nv) { free(nn); free(nv); return -ENOMEM; }
  struct cg_tree probe = *t;
  probe.nodes = nn;
  probe.cap = cap;
  for (uint32_t i = 0u; i < h->node_cells; i++) {
    const struct cg_node *n = (const struct cg_node *)(cells + (size_t)(1u + i) * CG_CELL_SIZE);
    nn[n->slot] = *n;
  }
  if (nn[CG_ROOT].kind != CG_CELL_NODE || !tree_is_sound(&probe)) { free(nn); free(nv); return -EINVAL; }
  nn[CG_ROOT].parent = CG_NONE;

  /* Processes already known live in the root cgroup at this point. */
  nv[CG_ROOT] = t->vol[CG_ROOT];
  free(t->nodes);
  free(t->vol);
  t->nodes = nn;
  t->vol = nv;
  t->cap = cap;
  t->next_id = h->next_id;
  t->count = 0u;
  for (uint32_t i = 0u; i < cap; i++) {
    if (nn[i].kind != CG_CELL_NODE) continue;
    t->count++;
    if (i != CG_ROOT) nv[nn[i].parent].children++;
    if (nn[i].id >= t->next_id) t->next_id = nn[i].id + 1u;
  }
  recount_limits(t);
  for (uint32_t i = 0u; i < h->member_cells; i++) {
    const struct cg_members_cell *mc =
        (const struct cg_members_cell *)(cells + (size_t)(1u + h->node_cells + i) * CG_CELL_SIZE);
    if (mc->kind != CG_CELL_MEMBERS || mc->count > CG_MEMBERS_PER_CELL) continue;
    for (uint32_t j = 0u; j < mc->count; j++) {
      const struct cg_member_rec *r = &mc->rec[j];
      if (r->node < cap && nn[r->node].kind == CG_CELL_NODE) cb(ud, r);
    }
  }
  return 0;
}
