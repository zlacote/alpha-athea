#include "userns.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define CAP_SETGID_BIT    6u
#define CAP_SETUID_BIT    7u
#define CAP_SYS_ADMIN_BIT 21u
#define CAP_SETFCAP_BIT   31u

static struct ayana_sh_ns *row_of(const struct userns_table *t, uint32_t id) {
  for (uint32_t i = 0u; id > 1u && i < t->n; i++) if (t->rows[i].ns_id == id) return &t->rows[i];
  return NULL;
}

/* Has `who` this capability over what belongs to `ns`? */
static int capable(const struct userns_table *t, const struct userns_who *who, uint32_t ns, uint32_t cap) {
  for (;;) {
    if (ns == who->ns) return (int)((who->caps >> cap) & 1ULL);
    const struct ayana_sh_ns *r = row_of(t, ns);
    if (!r) return 0;
    if (r->parent_id == who->ns && r->owner_uid == who->euid) return 1;
    ns = r->parent_id;
  }
}

enum userns_file userns_file_of(const char *path) {
  static const char *const names[USERNS_NO_FILE] = { "/uid_map", "/gid_map", "/setgroups" };
  const char *last = strrchr(path, '/');
  uint32_t f = 0u;
  while (f < USERNS_NO_FILE && (!last || strcmp(last, names[f]) != 0)) f++;
  return strncmp(path, "/proc/", 6) == 0 ? (enum userns_file)f : USERNS_NO_FILE;
}

uint32_t userns_shown(const struct userns_table *t, uint32_t reader_ns, int gid, uint32_t id) {
  if (reader_ns <= 1u) return id;
  const struct ayana_sh_ns *r = row_of(t, reader_ns);
  uint32_t v = r ? ayana_id_inside(r, gid, id) : AYANA_NO_ID;
  return v == AYANA_NO_ID ? AYANA_OVERFLOW_ID : v;
}

void userns_read(const struct userns_table *t, uint32_t reader_ns, uint32_t ns, enum userns_file f, struct cg_buf *b) {
  const struct ayana_sh_ns *r = row_of(t, ns);
  if (f == USERNS_SETGROUPS) {
    cg_printf(b, "%s\n", (r && (r->flags & AYANA_USERNS_F_NO_SETGROUPS)) ? "deny" : "allow");
    return;
  }
  if (!r) {
    cg_printf(b, "%10u %10u %10u\n", 0u, 0u, AYANA_NO_ID);
    return;
  }
  /* The outer numbers are those of the reader's namespace, or of the one above when it is this one. */
  const uint32_t outer = (reader_ns == ns) ? r->parent_id : reader_ns;
  const struct ayana_sh_ns *o = row_of(t, outer);
  for (uint32_t i = 0u; i < r->ranges[f]; i++) {
    const struct ayana_id_range *g = &r->u.map[f][i];
    cg_printf(b, "%10u %10u %10u\n", g->inside, o ? ayana_id_inside(o, (int)f, g->outside) : g->outside, g->count);
  }
}

/* One number and the blanks after it. */
static int number(const char **p, uint32_t *out) {
  char *end = NULL;
  if (**p < '0' || **p > '9') return -EINVAL;
  *out = (uint32_t)strtoul(*p, &end, 10);
  while (*end == ' ' || *end == '\t') end++;
  *p = end;
  return 0;
}

static int parse(char *text, struct ayana_id_range *out, uint32_t *n) {
  *n = 0u;
  for (char *line = text; line;) {
    char *next = strchr(line, '\n');
    if (next) { *next++ = '\0'; if (*next == '\0') next = NULL; }
    if (*n == AYANA_ID_RANGES) return -EINVAL;
    struct ayana_id_range g;
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (number(&p, &g.inside) || number(&p, &g.outside) || number(&p, &g.count) || *p != '\0') return -EINVAL;
    if (g.inside == AYANA_NO_ID || g.outside == AYANA_NO_ID) return -EINVAL;
    if (g.inside + g.count <= g.inside || g.outside + g.count <= g.outside) return -EINVAL;
    for (uint32_t i = 0u; i < *n; i++) {
      if (g.inside < out[i].inside + out[i].count && out[i].inside < g.inside + g.count) return -EINVAL;
      if (g.outside < out[i].outside + out[i].count && out[i].outside < g.outside + g.count) return -EINVAL;
    }
    out[(*n)++] = g;
    line = next;
  }
  return 0;
}

/* May `who` map these numbers of the namespace above into `r`? */
static int may_map(const struct userns_table *t, const struct userns_who *who, const struct ayana_sh_ns *r, int gid,
                   const struct ayana_id_range *g, uint32_t n) {
  int root = 0;
  for (uint32_t i = 0u; i < n; i++) root |= g[i].outside == 0u;
  if (root && !(who->ns == r->ns_id ? (r->flags & AYANA_USERNS_F_SETFCAP) != 0u
                                    : capable(t, who, r->parent_id, CAP_SETFCAP_BIT))) return 0;
  if (n == 1u && g[0].count == 1u && r->owner_uid == who->euid) {
    const struct ayana_sh_ns *above = row_of(t, r->parent_id);
    uint32_t id = above ? ayana_id_outside(above, gid, g[0].outside) : g[0].outside;
    if (!gid && id == who->euid) return 1;
    if (gid && (r->flags & AYANA_USERNS_F_NO_SETGROUPS) && id == who->egid) return 1;
  }
  return capable(t, who, r->parent_id, gid ? CAP_SETGID_BIT : CAP_SETUID_BIT);
}

int userns_write(struct userns_table *t, const struct userns_who *who, uint32_t ns, enum userns_file f,
                 const char *text, uint32_t len, uint64_t offset) {
  struct ayana_sh_ns *r = row_of(t, ns);
  char line[4096];
  if (f == USERNS_SETGROUPS) {
    if (offset != 0ULL || len >= 8u) return -EINVAL;
  } else {
    if (!r || (who->ns != ns && who->ns != r->parent_id)) return -EPERM;
    if (offset != 0ULL || len >= sizeof(line)) return -EINVAL;
    if (r->ranges[f] != 0u) return -EPERM;
  }
  memcpy(line, text, len);
  line[len] = '\0';

  if (f == USERNS_SETGROUPS) {
    if (!capable(t, who, ns, CAP_SYS_ADMIN_BIT)) return -EACCES;
    int allow = strncmp(line, "allow", 5) == 0;
    const char *p = line + (allow ? 5 : 4);
    if (!allow && strncmp(line, "deny", 4) != 0) return -EINVAL;
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (*p != '\0') return -EINVAL;
    if (allow) return (r && (r->flags & AYANA_USERNS_F_NO_SETGROUPS)) ? -EPERM : 0;
    if (!r || r->ranges[1] != 0u) return -EPERM;
    r->flags |= AYANA_USERNS_F_NO_SETGROUPS;
    return 0;
  }

  if (!capable(t, who, ns, CAP_SYS_ADMIN_BIT)) return -EPERM;
  struct ayana_id_range g[AYANA_ID_RANGES];
  uint32_t n = 0u;
  int rc = parse(line, g, &n);
  if (rc < 0) return rc;
  if (!may_map(t, who, r, (int)f, g, n)) return -EPERM;
  const struct ayana_sh_ns *above = row_of(t, r->parent_id);
  for (uint32_t i = 0u; above && i < n; i++) {
    /* A range stays in one piece: all of it is in one range of the namespace above. */
    uint32_t j = 0u;
    const struct ayana_id_range *a = above->u.map[f];
    while (j < above->ranges[f] && !(g[i].outside >= a[j].inside && g[i].outside - a[j].inside < a[j].count &&
                                     g[i].count <= a[j].count - (g[i].outside - a[j].inside))) j++;
    if (j == above->ranges[f]) return -EPERM;
    g[i].outside = a[j].outside + (g[i].outside - a[j].inside);
  }
  memcpy(r->u.map[f], g, sizeof(g));
  r->ranges[f] = n;
  return 0;
}
