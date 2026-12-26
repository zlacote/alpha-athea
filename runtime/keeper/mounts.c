#include "mounts.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define MNT_MAX_ROWS 4096u /* of all namespaces together */

static const struct ayana_sh_mount g_defaults[] = {
  { 0u, AYANA_MNT_DIR, AYANA_MNT_FS(AYANA_FS_ROOT), 1u, 0u, 0u, "/", "@" },
#define ANDROID(path, flags) { 0u, AYANA_MNT_PASSTHROUGH, flags, 0u, 0u, 0u, path, path },
  AYANA_ANDROID_MOUNTS(ANDROID)
#undef ANDROID
#define OWN(path, dir, flags) { 0u, AYANA_MNT_DIR, flags, 0u, 0u, 0u, path, "@" dir },
  AYANA_OWN_MOUNTS(OWN)
#undef OWN
};
#define DEFAULTS_N ((uint32_t)(sizeof(g_defaults) / sizeof(g_defaults[0])))
#define FIRST_ID 100u

void mnt_free(struct mnt_set *s) {
  free(s->rows);
  memset(s, 0, sizeof(*s));
}

int mnt_init(struct mnt_set *s, const struct ayana_sh_mount *rows, uint32_t n) {
  memset(s, 0, sizeof(*s));
  s->next_id = FIRST_ID;
  if (n == 0u) return 0;
  if (n > MNT_MAX_ROWS) return -EINVAL;
  uint32_t cap = 32u;
  while (cap < n) cap *= 2u;
  if (!(s->rows = (struct ayana_sh_mount *)malloc((size_t)cap * sizeof(*rows)))) return -ENOMEM;
  memcpy(s->rows, rows, (size_t)n * sizeof(*rows));
  s->n = n;
  s->cap = cap;
  for (uint32_t i = 0u; i < n; i++) {
    struct ayana_sh_mount *r = &s->rows[i];
    r->vprefix[sizeof(r->vprefix) - 1u] = r->real_path[sizeof(r->real_path) - 1u] = '\0';
    if (r->id >= s->next_id) s->next_id = r->id + 1u;
  }
  return 0;
}

uint32_t mnt_count(const struct mnt_set *s, uint32_t ns) {
  uint32_t c = 0u;
  for (uint32_t i = 0u; i < s->n; i++) if (s->rows[i].ns_mnt == ns) c++;
  return c;
}

/* Is `p` the path `top`, or below it? */
static int below(const char *p, const char *top) {
  size_t n = strlen(top);
  if (n == 1u) return 1; /* the root */
  return strncmp(p, top, n) == 0 && (p[n] == '\0' || p[n] == '/');
}

static int put(struct mnt_set *s, const struct ayana_sh_mount *r) {
  if (s->n == s->cap) {
    uint32_t cap = s->cap ? s->cap * 2u : 32u;
    if (cap > MNT_MAX_ROWS) return -ENOSPC;
    struct ayana_sh_mount *n = (struct ayana_sh_mount *)realloc(s->rows, (size_t)cap * sizeof(*n));
    if (!n) return -ENOMEM;
    s->rows = n;
    s->cap = cap;
  }
  s->rows[s->n++] = *r;
  return 0;
}

void mnt_drop_ns(struct mnt_set *s, uint32_t ns) {
  uint32_t w = 0u;
  for (uint32_t i = 0u; i < s->n; i++) if (s->rows[i].ns_mnt != ns) s->rows[w++] = s->rows[i];
  s->n = w;
}

static int put_defaults(struct mnt_set *s, uint32_t ns) {
  for (uint32_t i = 0u; i < DEFAULTS_N; i++) {
    struct ayana_sh_mount r = g_defaults[i];
    r.ns_mnt = ns;
    r.id = i + 1u;
    int rc = put(s, &r);
    if (rc < 0) { mnt_drop_ns(s, ns); return rc; }
  }
  return 0;
}

/* After every change: which mounts are covered, and back to no rows at all where nothing is left of
 * what was changed, so that paths are found the fast way again. */
static void settle(struct mnt_set *s, uint32_t ns) {
  uint32_t same = 0u, all = 0u;
  for (uint32_t i = 0u; i < s->n; i++) {
    struct ayana_sh_mount *r = &s->rows[i];
    if (r->ns_mnt != ns) continue;
    r->flags &= ~AYANA_MNT_F_HIDDEN;
    for (uint32_t j = i + 1u; j < s->n; j++) {
      if (s->rows[j].ns_mnt == ns && below(r->vprefix, s->rows[j].vprefix)) { r->flags |= AYANA_MNT_F_HIDDEN; break; }
    }
    if (all < DEFAULTS_N && r->kind == g_defaults[all].kind && r->flags == g_defaults[all].flags && r->ns_pid <= 1u &&
        strcmp(r->vprefix, g_defaults[all].vprefix) == 0 && strcmp(r->real_path, g_defaults[all].real_path) == 0) {
      same++;
    }
    all++;
  }
  if (all == DEFAULTS_N && same == all) mnt_drop_ns(s, ns);
}

/* The mount one meets at `vp`, or -1. */
static int top_at(const struct mnt_set *s, uint32_t ns, const char *vp) {
  for (uint32_t i = s->n; i-- > 0u;) {
    const struct ayana_sh_mount *r = &s->rows[i];
    if (r->ns_mnt == ns && (r->flags & AYANA_MNT_F_HIDDEN) == 0u && strcmp(r->vprefix, vp) == 0) return (int)i;
  }
  return -1;
}

static int set_path(char *out, size_t cap, const char *a, const char *b) {
  if (a[0] == '/' && a[1] == '\0' && b[0] != '\0') a = "";
  int n = snprintf(out, cap, "%s%s", a, b);
  return (n < 0 || (size_t)n >= cap) ? -ENAMETOOLONG : 0;
}

/* What is left of `p`, which is `top` or below it. */
static const char *tail_of(const char *p, const char *top) {
  size_t n = strlen(top);
  if (n == 1u) return p[1] ? p : "";
  return p + n;
}

/* Every change begins with rows of the namespace and ends with settle(). */
static int begin(struct mnt_set *s, uint32_t ns) {
  return mnt_count(s, ns) != 0u ? 0 : put_defaults(s, ns);
}

int mnt_add(struct mnt_set *s, uint32_t ns, uint32_t kind, uint32_t flags, uint32_t ns_pid, const char *vp,
            const char *real, const char *src) {
  struct ayana_sh_mount r;
  memset(&r, 0, sizeof(r));
  r.ns_mnt = ns;
  r.kind = kind;
  r.flags = flags;
  r.ns_pid = ns_pid;
  if (vp[0] != '/') return -EINVAL;
  if (set_path(r.vprefix, sizeof(r.vprefix), vp, "") < 0 || set_path(r.real_path, sizeof(r.real_path), real, "") < 0) {
    return -ENAMETOOLONG;
  }
  int rc = begin(s, ns);
  if (rc < 0) return rc;
  const uint32_t first = s->n;
  uint32_t have = mnt_count(s, ns);
  r.id = s->next_id++;
  rc = put(s, &r);
  /* `first` rows were there before: what is mounted now is not looked at again. */
  for (uint32_t i = 0u; src && i < first && rc == 0; i++) {
    const struct ayana_sh_mount *q = &s->rows[i];
    if (q->ns_mnt != ns || (q->flags & AYANA_MNT_F_HIDDEN) != 0u || strcmp(q->vprefix, src) == 0 || !below(q->vprefix, src)) continue;
    r = *q;
    r.id = s->next_id++;
    rc = set_path(r.vprefix, sizeof(r.vprefix), vp, tail_of(s->rows[i].vprefix, src));
    if (rc == 0) rc = put(s, &r);
  }
  if (rc == 0 && have + (s->n - first) > AYANA_MAX_MOUNTS) rc = -ENOSPC;
  if (rc < 0) s->n = first;
  settle(s, ns);
  return rc;
}

int mnt_remount(struct mnt_set *s, uint32_t ns, uint32_t flags, const char *vp) {
  int rc = begin(s, ns), i = (rc < 0) ? -1 : top_at(s, ns, vp);
  if (i >= 0) s->rows[i].flags = (s->rows[i].flags & ~AYANA_MNT_F_SETTABLE) | (flags & AYANA_MNT_F_SETTABLE);
  settle(s, ns);
  return (rc < 0) ? rc : (i < 0) ? -EINVAL : 0;
}

/* Orders the namespace anew. The mount at row `i` goes with what was mounted below it later: from
 * its place to `to` (NULL: they are taken away). All others are then below `rest_to` (NULL: they
 * stay where they are). The later one in the list lies on top. */
static int regroup(struct mnt_set *s, uint32_t ns, uint32_t i, const char *to, const char *rest_to, int tree_first) {
  char from[sizeof(s->rows[0].vprefix)];
  memcpy(from, s->rows[i].vprefix, sizeof(from));
  struct ayana_sh_mount *all = (struct ayana_sh_mount *)malloc((size_t)s->n * sizeof(*all));
  if (!all) return -ENOMEM;
  uint32_t n = 0u;
  int rc = 0;
  for (int pass = 0; pass < 2 && rc == 0; pass++) {
    const int tree = (pass == 0) ? tree_first : !tree_first;
    if (tree && !to) continue;
    for (uint32_t j = 0u; j < s->n && rc == 0; j++) {
      const struct ayana_sh_mount *r = &s->rows[j];
      if (r->ns_mnt != ns || (j >= i && below(r->vprefix, from)) != tree) continue;
      all[n] = *r;
      const char *at = tree ? to : rest_to;
      if (at) rc = set_path(all[n].vprefix, sizeof(all[n].vprefix), at, tail_of(r->vprefix, tree ? from : "/"));
      n++;
    }
  }
  if (rc == 0) {
    mnt_drop_ns(s, ns);
    memcpy(&s->rows[s->n], all, (size_t)n * sizeof(*all));
    s->n += n;
  }
  free(all);
  return rc;
}

int mnt_move(struct mnt_set *s, uint32_t ns, const char *from, const char *to) {
  int rc = begin(s, ns), i = (rc < 0) ? -1 : top_at(s, ns, from);
  if (rc == 0) rc = (i < 0 || from[1] == '\0') ? -EINVAL : below(to, from) ? -ELOOP : regroup(s, ns, (uint32_t)i, to, NULL, 0);
  settle(s, ns);
  return rc;
}

/* An old root that lies below the present one goes, with all in it. */
static int drop_old_root(struct mnt_set *s, uint32_t ns, uint32_t root) {
  uint32_t n = 0u;
  int found = 0;
  for (uint32_t j = 0u; j < root; j++) if (s->rows[j].ns_mnt == ns && s->rows[j].vprefix[1] == '\0') found = 1;
  if (!found) return -EBUSY; /* the only root there is */
  for (uint32_t j = 0u; j < s->n; j++) if (j >= root || s->rows[j].ns_mnt != ns) s->rows[n++] = s->rows[j];
  s->n = n;
  return 0;
}

int mnt_remove(struct mnt_set *s, uint32_t ns, const char *vp, int detach) {
  int rc = begin(s, ns), i = (rc < 0) ? -1 : top_at(s, ns, vp);
  if (rc == 0 && i < 0) rc = -EINVAL;
  if (rc == 0 && vp[1] == '\0') {
    rc = drop_old_root(s, ns, (uint32_t)i);
  } else if (rc == 0) {
    for (uint32_t j = (uint32_t)i + 1u; rc == 0 && !detach && j < s->n; j++) {
      if (s->rows[j].ns_mnt == ns && below(s->rows[j].vprefix, vp)) rc = -EBUSY;
    }
    if (rc == 0) rc = regroup(s, ns, (uint32_t)i, NULL, NULL, 0);
  }
  settle(s, ns);
  return rc;
}

/* The mount that a path is on. */
static int mount_of(const struct mnt_set *s, uint32_t ns, const char *path) {
  int best = -1;
  for (uint32_t i = 0u; i < s->n; i++) {
    const struct ayana_sh_mount *r = &s->rows[i];
    if (r->ns_mnt == ns && (r->flags & AYANA_MNT_F_HIDDEN) == 0u && below(path, r->vprefix) &&
        (best < 0 || strlen(r->vprefix) >= strlen(s->rows[best].vprefix))) {
      best = (int)i;
    }
  }
  return best;
}

int mnt_pivot(struct mnt_set *s, uint32_t ns, const char *new_root, const char *put_old) {
  int rc = begin(s, ns), i = (rc < 0) ? -1 : top_at(s, ns, new_root);
  if (rc == 0) {
    int root = top_at(s, ns, "/");
    if (mount_of(s, ns, new_root) == root || mount_of(s, ns, put_old) == root) rc = -EBUSY;
    else if (i < 0 || !below(put_old, new_root)) rc = -EINVAL;
  }
  /* The old one lies on top of the new one, where it was put. pivot_root(".", ".") puts it on the
   * new root itself, and there no path leads to it: it is as if it lay below, until it is let go. */
  if (rc == 0) {
    const char *old_at = tail_of(put_old, new_root);
    rc = regroup(s, ns, (uint32_t)i, "/", old_at[0] ? old_at : "/", old_at[0] != '\0');
  }
  settle(s, ns);
  return rc;
}

int mnt_take_ns(struct mnt_set *s, const struct ayana_sh_mount *rows, uint32_t n, uint32_t from, uint32_t to) {
  const uint32_t had = s->n;
  const int own = (rows == s->rows);
  for (uint32_t i = 0u; i < n; i++) {
    struct ayana_sh_mount r = own ? s->rows[i] : rows[i]; /* its own may move */
    if (r.ns_mnt != from) continue;
    r.ns_mnt = to;
    r.vprefix[sizeof(r.vprefix) - 1u] = r.real_path[sizeof(r.real_path) - 1u] = '\0';
    if (r.id >= s->next_id) s->next_id = r.id + 1u;
    int rc = put(s, &r);
    if (rc < 0) { s->n = had; return rc; }
  }
  return 0;
}

int mnt_copy_ns(struct mnt_set *s, uint32_t from, uint32_t to) {
  return mnt_take_ns(s, s->rows, s->n, from, to);
}

int mnt_has_tmpfs(const struct mnt_set *s, const char *id) {
  char dir[64];
  if (snprintf(dir, sizeof(dir), "@" AYANA_TMPFS_DIR "/%s", id) >= (int)sizeof(dir)) return 0;
  for (uint32_t i = 0u; i < s->n; i++) if (below(s->rows[i].real_path, dir)) return 1;
  return 0;
}

const char *mnt_last_of_tmpfs(const struct mnt_set *s, uint32_t ns, const char *vp) {
  static const char dir[] = "@" AYANA_TMPFS_DIR "/";
  const int i = top_at(s, ns, vp);
  uint32_t n = 0u;
  if (i < 0 || strncmp(s->rows[i].real_path, dir, sizeof(dir) - 1u) != 0) return NULL;
  const char *id = s->rows[i].real_path + sizeof(dir) - 1u;
  if (strchr(id, '/')) return NULL;
  for (uint32_t j = 0u; j < s->n; j++) if (below(s->rows[j].real_path, s->rows[i].real_path)) n++;
  return n == 1u ? id : NULL;
}

/* ---- /proc/<pid>/mounts and mountinfo ------------------------------------ */

static const struct { const char *type, *source; } g_fs[AYANA_FS_KINDS] = {
  [AYANA_FS_ROOT] = { "ext4", "ayana-rootfs" }, [AYANA_FS_ANDROID] = { "ext4", "android" },
  [AYANA_FS_PROC] = { "proc", "proc" },         [AYANA_FS_SYSFS] = { "sysfs", "sysfs" },
  [AYANA_FS_DEV] = { "devtmpfs", "udev" },      [AYANA_FS_DEVPTS] = { "devpts", "devpts" },
  [AYANA_FS_TMPFS] = { "tmpfs", "tmpfs" },      [AYANA_FS_CGROUP2] = { "cgroup2", "cgroup2" },
};

static uint32_t fs_of(const struct ayana_sh_mount *r) {
  uint32_t f = (r->flags & AYANA_MNT_FS_MASK) >> 8;
  return (f < AYANA_FS_KINDS) ? f : 0u;
}

static void put_name(struct cg_buf *b, const char *p) {
  for (; *p; p++) {
    if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\\') cg_printf(b, "\\%03o", (unsigned)(unsigned char)*p);
    else cg_add(b, p, 1u);
  }
}

/* The directory of its file system that is mounted. */
static const char *root_in_fs(const struct ayana_sh_mount *r) {
  const char *p = r->real_path;
  size_t cut = 0u;
  switch (fs_of(r)) {
    case AYANA_FS_ROOT:   cut = 1u; break;
    case AYANA_FS_PROC:   cut = 5u; break;
    case AYANA_FS_SYSFS:
    case AYANA_FS_DEV:    cut = 4u; break;
    case AYANA_FS_DEVPTS: cut = 8u; break;
    case AYANA_FS_TMPFS:
      if (strncmp(p, "@" AYANA_TMPFS_DIR "/", sizeof(AYANA_TMPFS_DIR) + 1u) == 0) {
        p += sizeof(AYANA_TMPFS_DIR) + 1u;
        while (*p && *p != '/') p++;
      } else if (strncmp(p, "@" AYANA_SHM_DIR, sizeof(AYANA_SHM_DIR)) == 0) {
        cut = sizeof(AYANA_SHM_DIR);
      }
      break;
    default: break;
  }
  p += (cut <= strlen(p)) ? cut : 0u;
  return *p ? p : "/";
}

static void put_options(struct cg_buf *b, uint32_t flags) {
  cg_printf(b, "%s%s%s%s,relatime", (flags & AYANA_MNT_F_RDONLY) ? "ro" : "rw",
            (flags & AYANA_MNT_F_NOSUID) ? ",nosuid" : "", (flags & AYANA_MNT_F_NODEV) ? ",nodev" : "",
            (flags & AYANA_MNT_F_NOEXEC) ? ",noexec" : "");
}

void mnt_text(const struct mnt_set *s, uint32_t ns, int info, const char *cg_root, struct cg_buf *b) {
  const struct ayana_sh_mount *rows = s->rows;
  uint32_t n = s->n;
  int defaults = (mnt_count(s, ns) == 0u);
  if (defaults) { rows = g_defaults; n = DEFAULTS_N; }
  for (uint32_t i = 0u; i < n; i++) {
    const struct ayana_sh_mount *r = &rows[i];
    uint32_t fs = fs_of(r);
    /* The directories of Android are no business of the programs. */
    if ((!defaults && r->ns_mnt != ns) || fs == AYANA_FS_ANDROID || (fs == AYANA_FS_CGROUP2 && !cg_root)) continue;
    if (info) {
      uint32_t id = defaults ? i + 1u : r->id, parent = id;
      for (uint32_t j = i; j-- > 0u;) {
        if ((defaults || rows[j].ns_mnt == ns) && below(r->vprefix, rows[j].vprefix)) {
          parent = defaults ? j + 1u : rows[j].id;
          break;
        }
      }
      int own = (strncmp(r->real_path, "@" AYANA_TMPFS_DIR "/", sizeof(AYANA_TMPFS_DIR) + 1u) == 0);
      cg_printf(b, "%u %u 0:%u ", id, parent,
                own ? 100u + (uint32_t)strtoul(r->real_path + sizeof(AYANA_TMPFS_DIR) + 1u, NULL, 10) : fs + 20u);
      put_name(b, fs == AYANA_FS_CGROUP2 ? cg_root : root_in_fs(r));
      cg_add(b, " ", 1u);
      put_name(b, r->vprefix);
      cg_add(b, " ", 1u);
      put_options(b, r->flags);
      cg_printf(b, " - %s %s rw%s\n", g_fs[fs].type, g_fs[fs].source, fs == AYANA_FS_CGROUP2 ? ",nsdelegate" : "");
    } else {
      cg_printf(b, "%s ", g_fs[fs].source);
      put_name(b, r->vprefix);
      cg_printf(b, " %s ", g_fs[fs].type);
      put_options(b, r->flags);
      cg_printf(b, "%s 0 0\n", fs == AYANA_FS_CGROUP2 ? ",nsdelegate" : "");
    }
  }
}
