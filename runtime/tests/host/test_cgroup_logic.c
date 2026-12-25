/*
 * Unit tests of the cgroup v2 logic (keeper/cgroup.c): hierarchy, names,
 * parsing, controller rules, accounting, CPU quota and storage; and of the
 * guards of the process hold (keeper/hold.c).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cgroup.h"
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

static const struct cg_fdef *file(const char *name) {
  for (const struct cg_fdef *f = cg_files; f->name; f++) {
    if (strcmp(f->name, name) == 0) return f;
  }
  return NULL;
}

static struct cg_act g_act;

static int put(struct cg_tree *t, uint32_t node, const char *name, const char *text) {
  return cg_write(t, node, file(name), text, strlen(text), &g_act);
}

static int shows(const struct cg_tree *t, uint32_t node, const char *name, const char *want) {
  struct cg_buf b;
  memset(&b, 0, sizeof(b));
  int rc = cg_read(t, node, file(name), &b);
  int ok = (rc == 0 && b.p != NULL && strcmp(b.p, want) == 0) ? 1 : 0;
  if (rc == 0 && b.p == NULL && want[0] == '\0') ok = 1;
  if (!ok) fprintf(stderr, "    %s: got '%s' want '%s'\n", name, b.p ? b.p : "", want);
  cg_buf_free(&b);
  return ok;
}

static void test_tree(void) {
  struct cg_tree t;
  check("tree: init", cg_tree_init(&t) == 0);
  uint32_t a = 0u, b = 0u, c = 0u, x = 0u;
  const struct cg_fdef *f = NULL;
  char p[CG_PATH_MAX];
  check("tree: mkdir a, a/b, c",
        cg_mkdir(&t, CG_ROOT, "a", &a) == 0 && cg_mkdir(&t, a, "b", &b) == 0 && cg_mkdir(&t, CG_ROOT, "c", &c) == 0);
  check("tree: duplicate name is EEXIST", cg_mkdir(&t, CG_ROOT, "a", &x) == -EEXIST);
  check("tree: name of a control file is EEXIST even when its controller is off",
        cg_mkdir(&t, a, "cgroup.procs", &x) == -EEXIST && cg_mkdir(&t, a, "memory.max", &x) == -EEXIST);
  check("tree: newline in a name is EINVAL", cg_mkdir(&t, a, "x\ny", &x) == -EINVAL);
  char longname[300];
  memset(longname, 'n', sizeof(longname));
  longname[256] = '\0';
  check("tree: 256 byte name is ENAMETOOLONG", cg_mkdir(&t, a, longname, &x) == -ENAMETOOLONG);
  longname[255] = '\0';
  check("tree: 255 byte name is allowed", cg_mkdir(&t, a, longname, &x) == 0 && cg_rmdir(&t, x) == 0);

  check("tree: resolve directory", cg_resolve(&t, "/a//b/", &x, &f) == 0 && x == b && f == NULL);
  check("tree: resolve file", cg_resolve(&t, "/a/b/cgroup.procs", &x, &f) == 1 && x == b && f == file("cgroup.procs"));
  check("tree: resolve missing", cg_resolve(&t, "/a/z", &x, &f) == -ENOENT);
  check("tree: file used as directory", cg_resolve(&t, "/a/cgroup.procs/x", &x, &f) == -ENOTDIR);
  check("tree: file of a disabled controller is missing", cg_resolve(&t, "/a/memory.max", &x, &f) == -ENOENT);
  check("tree: root has no cgroup.kill", cg_resolve(&t, "/cgroup.kill", &x, &f) == -ENOENT);

  check("tree: path", cg_path(&t, b, p, sizeof(p)) == 4 && strcmp(p, "/a/b") == 0);
  check("tree: path of root", cg_path(&t, CG_ROOT, p, sizeof(p)) == 1 && strcmp(p, "/") == 0);
  check("tree: namespace path below", cg_path_from(&t, b, a, p, sizeof(p)) == 2 && strcmp(p, "/b") == 0);
  check("tree: namespace path outside", cg_path_from(&t, c, b, p, sizeof(p)) > 0 && strcmp(p, "/../../c") == 0);
  check("tree: too small buffer", cg_path(&t, b, p, 4u) == -ENAMETOOLONG);

  check("tree: rmdir with a child is EBUSY", cg_rmdir(&t, a) == -EBUSY);
  check("tree: rmdir of the root is EBUSY", cg_rmdir(&t, CG_ROOT) == -EBUSY);
  struct cg_member *m = cg_member_add(&t, 1000u, 10u, b);
  check("tree: rmdir of a populated cgroup is EBUSY", m && cg_rmdir(&t, b) == -EBUSY);
  check("tree: populated counts up the tree", t.vol[a].sub == 1u && t.vol[a].direct == 0u && t.vol[b].direct == 1u);
  cg_member_move(&t, m, c);
  check("tree: move changes the counts", t.vol[a].sub == 0u && t.vol[c].sub == 1u && t.vol[CG_ROOT].sub == 1u);
  uint32_t old_id = t.nodes[b].id;
  check("tree: rmdir of an empty leaf", cg_rmdir(&t, b) == 0 && !cg_valid(&t, b, old_id));
  check("tree: a reused slot has a new id", cg_mkdir(&t, a, "b2", &x) == 0 && !cg_valid(&t, x, old_id));

  /* Limits on the shape. */
  check("tree: max.descendants stops mkdir with EAGAIN",
        put(&t, a, "cgroup.max.descendants", "1\n") == 0 && cg_mkdir(&t, a, "q", &x) == -EAGAIN &&
        put(&t, a, "cgroup.max.descendants", "max") == 0 && cg_mkdir(&t, a, "q", &x) == 0);
  uint32_t q2 = 0u;
  check("tree: max.depth stops mkdir with EAGAIN",
        put(&t, a, "cgroup.max.depth", "1") == 0 && cg_mkdir(&t, x, "deep", &q2) == -EAGAIN &&
        put(&t, a, "cgroup.max.depth", "0") == 0 && cg_mkdir(&t, a, "r", &q2) == -EAGAIN);
  check("tree: cgroup.stat", shows(&t, CG_ROOT, "cgroup.stat", "nr_descendants 4\nnr_dying_descendants 0\n"));

  /* Growth to the hard limit. */
  int ok = 1;
  uint32_t made = t.count;
  while (made < CG_MAX_NODES) {
    char nm[32];
    snprintf(nm, sizeof(nm), "g%u", made);
    if (cg_mkdir(&t, c, nm, &x) != 0) { ok = 0; break; }
    made++;
  }
  check("tree: grows to 1024 cgroups, then EAGAIN", ok && cg_mkdir(&t, c, "one-more", &x) == -EAGAIN);
  for (uint32_t i = 0u; i < 5000u; i++) ok &= cg_member_add(&t, 2000u + i, 2000u + i, c) != NULL;
  check("tree: 5000 members", ok && t.vol[c].sub == 5001u && cg_member_by_vpid(&t, 6999u) != NULL);

  /* A deep path must stay below the limit. */
  uint32_t cur = CG_ROOT, slot = 0u;
  cg_tree_free(&t);
  (void)cg_tree_init(&t);
  int rc = 0, depth = 0;
  while ((rc = cg_mkdir(&t, cur, "0123456789012345678901234567890123456789", &slot)) == 0) { cur = slot; depth++; }
  check("tree: path length is bounded", rc == -ENAMETOOLONG && depth == 18);
  cg_tree_free(&t);
}

static void test_controllers(void) {
  struct cg_tree t;
  uint32_t a = 0u, b = 0u, x = 0u;
  (void)cg_tree_init(&t);
  (void)cg_mkdir(&t, CG_ROOT, "a", &a);
  (void)cg_mkdir(&t, a, "b", &b);
  check("ctl: root offers cpu memory pids", shows(&t, CG_ROOT, "cgroup.controllers", "cpu memory pids\n"));
  check("ctl: nothing enabled at first", shows(&t, a, "cgroup.controllers", ""));
  check("ctl: child cannot enable what the parent does not give", put(&t, a, "cgroup.subtree_control", "+pids") == -ENOENT);
  check("ctl: unknown controllers are EINVAL",
        put(&t, CG_ROOT, "cgroup.subtree_control", "+io") == -EINVAL &&
        put(&t, CG_ROOT, "cgroup.subtree_control", "+cpuset") == -EINVAL &&
        put(&t, CG_ROOT, "cgroup.subtree_control", "pids") == -EINVAL);
  check("ctl: enable several", put(&t, CG_ROOT, "cgroup.subtree_control", "+pids +memory +cpu\n") == 0 &&
        g_act.kind == CG_ACT_CTL && g_act.enable == CG_C_ALL && shows(&t, a, "cgroup.controllers", "cpu memory pids\n"));
  check("ctl: enable again is a no-op", put(&t, CG_ROOT, "cgroup.subtree_control", "+pids") == 0 && g_act.kind == CG_ACT_NONE);
  check("ctl: enable one level down", put(&t, a, "cgroup.subtree_control", "+pids") == 0);
  check("ctl: disable while a child uses it is EBUSY", put(&t, CG_ROOT, "cgroup.subtree_control", "-pids") == -EBUSY);
  check("ctl: no processes beside enabled controllers", cg_can_host(&t, a) == -EBUSY && cg_can_host(&t, b) == 0 && cg_can_host(&t, CG_ROOT) == 0);
  (void)put(&t, a, "cgroup.subtree_control", "-pids");
  struct cg_member *m = cg_member_add(&t, 1000u, 10u, a);
  check("ctl: enabling in a populated cgroup is EBUSY", m && put(&t, a, "cgroup.subtree_control", "+pids") == -EBUSY);
  check("ctl: disabling resets the limits",
        put(&t, a, "pids.max", "7") == 0 && t.n_pids_limit == 1u &&
        put(&t, CG_ROOT, "cgroup.subtree_control", "-pids") == 0 && t.n_pids_limit == 0u && t.nodes[a].pids_max == CG_MAX);
  (void)x;
  cg_tree_free(&t);
}

static void test_parsing(void) {
  struct cg_tree t;
  uint32_t a = 0u;
  (void)cg_tree_init(&t);
  (void)put(&t, CG_ROOT, "cgroup.subtree_control", "+cpu +memory +pids");
  (void)cg_mkdir(&t, CG_ROOT, "a", &a);

  static const struct { const char *f, *in; int rc; const char *out; } v[] = {
    { "pids.max", "100\n", 0, "100\n" },
    { "pids.max", "max", 0, "max\n" },
    { "pids.max", "0", 0, "0\n" },
    { "pids.max", "-1", -EINVAL, "0\n" },
    { "pids.max", "4194305", -EINVAL, "0\n" },
    { "pids.max", "12x", -EINVAL, "0\n" },
    { "pids.max", "", -EINVAL, "0\n" },
    { "memory.max", "1M", 0, "1048576\n" },
    { "memory.max", "5000", 0, "4096\n" },
    { "memory.max", "2g\n", 0, "2147483648\n" },
    { "memory.max", "99999999999999T", 0, "max\n" },
    { "memory.max", "K", -EINVAL, "max\n" },
    { "memory.max", "-5", -EINVAL, "max\n" },
    { "memory.max", "99999999999999999999999", -EINVAL, "max\n" },
    { "memory.swap.max", "0", 0, "0\n" },
    { "memory.min", "0", 0, "0\n" },
    { "memory.min", "1M", -EOPNOTSUPP, "0\n" },
    { "memory.low", "1M", -EOPNOTSUPP, "0\n" },
    { "memory.high", "max", 0, "max\n" },
    { "memory.high", "1M", -EOPNOTSUPP, "max\n" },
    { "memory.oom.group", "1", 0, "1\n" },
    { "memory.oom.group", "2", -EINVAL, "1\n" },
    { "cpu.max", "50000 100000\n", 0, "50000 100000\n" },
    { "cpu.max", "20000", 0, "20000 100000\n" },
    { "cpu.max", "max 50000", 0, "max 50000\n" },
    { "cpu.max", "999 100000", -EINVAL, "max 50000\n" },
    { "cpu.max", "5000 999", -EINVAL, "max 50000\n" },
    { "cpu.max", "5000 1000001", -EINVAL, "max 50000\n" },
    { "cpu.max", "1 2 3", -EINVAL, "max 50000\n" },
    { "cpu.max", "", -EINVAL, "max 50000\n" },
    { "cpu.weight", "50", 0, "50\n" },
    { "cpu.weight", "0", -ERANGE, "50\n" },
    { "cpu.weight", "10001", -ERANGE, "50\n" },
    { "cpu.weight", "200", -EOPNOTSUPP, "50\n" },
    { "cpu.weight", "100", 0, "100\n" },
    { "cpu.weight.nice", "19", 0, "19\n" },
    { "cpu.weight.nice", "-1", -EOPNOTSUPP, "19\n" },
    { "cpu.weight.nice", "20", -ERANGE, "19\n" },
    { "cgroup.freeze", "1", 0, "1\n" },
    { "cgroup.freeze", "2", -ERANGE, "1\n" },
    { "cgroup.freeze", "x", -EINVAL, "1\n" },
    { "cgroup.max.depth", "-1", -ERANGE, "max\n" },
    { "cgroup.max.depth", "3", 0, "3\n" },
    { "cgroup.type", "threaded", -EOPNOTSUPP, "domain\n" },
    { "cgroup.type", "domain", -EINVAL, "domain\n" },
  };
  for (size_t i = 0u; i < sizeof(v) / sizeof(v[0]); i++) {
    char nm[128];
    snprintf(nm, sizeof(nm), "parse: %s <- '%.40s'", v[i].f, v[i].in);
    int rc = put(&t, a, v[i].f, v[i].in);
    check(nm, rc == v[i].rc && shows(&t, a, v[i].f, v[i].out));
  }
  check("parse: cgroup.kill takes only 1",
        put(&t, a, "cgroup.kill", "0") == -ERANGE && put(&t, a, "cgroup.kill", "1") == 0 && g_act.kind == CG_ACT_KILL);
  check("parse: cgroup.procs", put(&t, a, "cgroup.procs", "42\n") == 0 && g_act.kind == CG_ACT_MOVE && g_act.vpid == 42u);
  check("parse: cgroup.procs rejects text and negative numbers",
        put(&t, a, "cgroup.procs", "4 2") == -EINVAL && put(&t, a, "cgroup.procs", "-4") == -EINVAL &&
        put(&t, a, "cgroup.procs", "") == -EINVAL);
  check("parse: cgroup.threads is refused", put(&t, a, "cgroup.threads", "42") == -EOPNOTSUPP);
  char big[5000];
  memset(big, '7', sizeof(big));
  check("parse: oversized write is E2BIG", cg_write(&t, a, file("pids.max"), big, sizeof(big), &g_act) == -E2BIG);
  check("parse: embedded NUL is EINVAL", cg_write(&t, a, file("pids.max"), "5\0006", 3u, &g_act) == -EINVAL);

  /* Random bytes must never crash or change anything outside the parser. */
  uint32_t seed = 12345u;
  for (int i = 0; i < 20000; i++) {
    char r[40];
    size_t n = 0u;
    static const char abc[] = "0123456789maxkKMG+- \t\ncpuids\0/";
    seed = seed * 1103515245u + 12345u;
    size_t len = (seed >> 16) % sizeof(r);
    for (n = 0u; n < len; n++) { seed = seed * 1103515245u + 12345u; r[n] = abc[(seed >> 16) % sizeof(abc)]; }
    const struct cg_fdef *f = &cg_files[i % 20];
    if (cg_file_present(&t, a, f)) (void)cg_write(&t, a, f, r, len, &g_act);
  }
  check("parse: 20000 random writes", cg_valid(&t, a, t.nodes[a].id));
  cg_tree_free(&t);
}

static void test_accounting(void) {
  struct cg_tree t;
  uint32_t a = 0u, b = 0u;
  (void)cg_tree_init(&t);
  (void)put(&t, CG_ROOT, "cgroup.subtree_control", "+cpu +memory +pids");
  (void)cg_mkdir(&t, CG_ROOT, "a", &a);
  (void)put(&t, a, "cgroup.subtree_control", "+cpu +memory +pids");
  (void)cg_mkdir(&t, a, "b", &b);
  struct cg_member *m = cg_member_add(&t, 1000u, 10u, b);
  m->nthr = 3u;
  check("pids: threads are counted, also in the parent", cg_pids_count(&t, b) == 3u && cg_pids_count(&t, a) == 3u);
  (void)put(&t, a, "pids.max", "4");
  check("pids: limit of an ancestor applies", cg_pids_over(&t, b, 1u) == CG_NONE && cg_pids_over(&t, b, 2u) == a);
  check("pids: reservation counts and populates",
        cg_resv_add(&t, 77u, b, 1000u) == 0 && cg_pids_over(&t, b, 1u) == a && t.vol[b].sub == 2u);
  struct cg_resv rv;
  check("pids: reservation is released once",
        cg_resv_del(&t, 77u, &rv) == 1 && rv.node == b && cg_resv_del(&t, 77u, NULL) == 0 && t.vol[b].sub == 1u);
  cg_pids_event(&t, a);
  check("pids: event", shows(&t, a, "pids.events", "max 1\n"));

  check("nice: weights", cg_weight_to_nice(100u) == 0 && cg_weight_to_nice(1u) == 19 && cg_weight_to_nice(33u) == 5);
  int ok = 1;
  for (int n = 0; n < 20; n++) ok &= abs(cg_weight_to_nice(cg_nice_to_weight(n)) - n) <= 1;
  check("nice: 0..19 survive the conversion to whole weights within one step", ok);
  (void)put(&t, a, "cpu.weight", "33");
  (void)put(&t, b, "cpu.weight", "33");
  check("nice: weights multiply down the tree", cg_eff_nice(&t, a) == 5 && cg_eff_nice(&t, b) == 10);

  check("freeze: inherited", put(&t, a, "cgroup.freeze", "1") == 0 && cg_eff_freeze(&t, b) && !cg_eff_freeze(&t, CG_ROOT));

  struct cg_node n;
  memset(&n, 0, sizeof(n));
  n.swap_max = CG_MAX;
  check("mem: swap is free without a swap limit", cg_mem_charged(&n, 100u, 900u) == 100u);
  n.swap_max = 200u;
  check("mem: swap above its limit counts as memory", cg_mem_charged(&n, 100u, 900u) == 800u && cg_mem_charged(&n, 100u, 200u) == 100u);

  /* CPU quota: 20 ms per 100 ms against a consumer that runs whenever it may. */
  (void)put(&t, b, "cpu.max", "20000 100000");
  uint64_t us = 1000000u, used = 0u, start = us, next = 0u;
  int thr = cg_cpu_step(&t, b, us, used, &next);
  check("cpu: a new quota is watched closely from the start", thr == 0 && next - us <= 20000u);
  while (us < start + 10000000u) {
    uint64_t step = next - us;
    if (step == 0u || step > 100000u) step = 100000u;
    if (!thr) used += step * 1000u;
    us += step;
    thr = cg_cpu_step(&t, b, us, used, &next);
  }
  uint64_t pct = used / 10u / (us - start);
  check("cpu: 20 % quota holds over 10 s", pct >= 19u && pct <= 21u);
  check("cpu: periods are counted", t.nodes[b].nr_periods >= 90u && t.nodes[b].nr_throttled >= 80u && t.nodes[b].throttled_us > 7000000u);
  /* A jump far beyond the quota is paid back by the following periods. */
  used += 200000000u;
  thr = cg_cpu_step(&t, b, us, used, &next);
  check("cpu: debt of 200 ms stops for about ten periods", thr == 1 && next - us >= 800000u && next - us <= 1100000u);
  check("cpu: one period pays only its own share of the debt", cg_cpu_step(&t, b, us + 300000u, used, &next) == 1);
  /* Time that was not used does not add up to a burst. */
  us += 60000000u;
  thr = cg_cpu_step(&t, b, us, used, &next);
  used += 21000000u;
  check("cpu: unused time expires", thr == 0 && cg_cpu_step(&t, b, us + 21000u, used, &next) == 1);
  /* Two CPUs, quota above one CPU. */
  (void)put(&t, b, "cpu.max", "150000 100000");
  us = start = 100000000u; used = 0u;
  thr = cg_cpu_step(&t, b, us, used, &next);
  while (us < start + 10000000u) {
    uint64_t step = next - us;
    if (step == 0u || step > 100000u) step = 100000u;
    if (!thr) used += 2u * step * 1000u;
    us += step;
    thr = cg_cpu_step(&t, b, us, used, &next);
  }
  pct = used / 10u / (us - start);
  check("cpu: 150 % quota on two CPUs", pct >= 145u && pct <= 155u);
  cg_tree_free(&t);
}

static uint32_t g_loaded, g_load_bad;

static void on_member(void *ud, const struct cg_member_rec *r) {
  struct cg_tree *t = (struct cg_tree *)ud;
  g_loaded++;
  struct cg_member *m = cg_member_by_rpid(t, r->rpid);
  if (m) cg_member_move(t, m, r->node); else g_load_bad++;
}

static void test_storage(void) {
  struct cg_tree t, u;
  uint32_t n[64], x = 0u;
  (void)cg_tree_init(&t);
  (void)put(&t, CG_ROOT, "cgroup.subtree_control", "+cpu +memory +pids");
  int ok = 1;
  for (uint32_t i = 0u; i < 64u; i++) {
    char nm[16];
    snprintf(nm, sizeof(nm), "n%u", i);
    ok &= cg_mkdir(&t, i ? n[i / 2u] : CG_ROOT, nm, &n[i]) == 0;
  }
  ok &= cg_rmdir(&t, n[63]) == 0;                 /* leave a hole, then refill it */
  ok &= cg_mkdir(&t, n[5], "refilled", &n[63]) == 0;
  (void)put(&t, n[0], "pids.max", "500");
  (void)put(&t, n[1], "cgroup.freeze", "1");
  for (uint32_t i = 0u; i < 100u; i++) (void)cg_member_add(&t, 1000u + i, 100u + i, n[i % 63u]);
  (void)cg_member_add(&t, 5000u, 5000u, CG_ROOT);
  uint32_t cells = cg_store_cells(&t);
  check("store: header, 65 cgroups, 100 members in 9 cells", ok && cells == 1u + 65u + 9u);
  uint8_t *img = (uint8_t *)calloc(cells, CG_CELL_SIZE), *bad = (uint8_t *)calloc(cells, CG_CELL_SIZE);
  cg_store(&t, img);
  uint32_t flags = 0u;
  memcpy(&flags, img + 4u, 4u);
  check("store: clients see that a pids.max exists", flags == CG_HF_PIDS_LIMIT);

  (void)cg_tree_init(&u);
  for (uint32_t i = 0u; i < 100u; i++) (void)cg_member_add(&u, 1000u + i, 100u + i, CG_ROOT);
  g_loaded = g_load_bad = 0u;
  int rc = cg_load(&u, img, cells, on_member, &u);
  char p1[CG_PATH_MAX], p2[CG_PATH_MAX];
  int same = (rc == 0 && u.count == t.count) ? 1 : 0;
  for (uint32_t i = 0u; same && i < 64u; i++) {
    same &= cg_path(&t, n[i], p1, sizeof(p1)) > 0 && cg_path(&u, n[i], p2, sizeof(p2)) > 0 && strcmp(p1, p2) == 0;
    same &= t.vol[n[i]].sub == u.vol[n[i]].sub && t.vol[n[i]].children == u.vol[n[i]].children;
  }
  check("load: same tree, counts and members", same && g_loaded == 100u && g_load_bad == 0u && u.n_freeze == 1u && u.n_pids_limit == 1u);
  check("load: new ids do not repeat old ones", cg_mkdir(&u, CG_ROOT, "late", &x) == 0 && u.nodes[x].id >= t.next_id);
  cg_tree_free(&u);

  /* Damaged images are refused or loaded, never followed out of bounds. */
  (void)cg_tree_init(&u);
  check("load: empty image", cg_load(&u, img, 0u, on_member, &u) == -EINVAL);
  check("load: truncated image", cg_load(&u, img, cells - 1u, on_member, &u) == -EINVAL && u.count == 1u);
  memcpy(bad, img, (size_t)cells * CG_CELL_SIZE);
  ((struct cg_node *)(bad + 2u * CG_CELL_SIZE))->parent = ((struct cg_node *)(bad + 2u * CG_CELL_SIZE))->slot;
  check("load: a loop in the tree is refused", cg_load(&u, bad, cells, on_member, &u) == -EINVAL && u.count == 1u);
  uint32_t seed = 99u;
  g_loaded = 0u;
  for (int i = 0; i < 3000; i++) {
    memcpy(bad, img, (size_t)cells * CG_CELL_SIZE);
    for (int j = 0; j < 4; j++) {
      seed = seed * 1103515245u + 12345u;
      size_t off = (seed >> 8) % ((size_t)cells * CG_CELL_SIZE);
      seed = seed * 1103515245u + 12345u;
      if ((seed & 0x100u) != 0u) off = off / CG_CELL_SIZE * CG_CELL_SIZE + off % 40u;
      bad[off] = (uint8_t)(seed >> 16);
    }
    struct cg_tree w;
    (void)cg_tree_init(&w);
    if (cg_load(&w, bad, cells, on_member, &w) == 0) {
      struct cg_buf b;
      memset(&b, 0, sizeof(b));
      for (uint32_t s = 0u; s < w.cap; s++) {
        if (w.nodes[s].kind == CG_CELL_NODE) (void)cg_read(&w, s, file("cgroup.stat"), &b);
      }
      cg_buf_free(&b);
    }
    cg_tree_free(&w);
  }
  check("load: 3000 damaged images", 1);
  free(img);
  free(bad);
  cg_tree_free(&u);
  cg_tree_free(&t);
}

/* ---- hold.c: the guards, driven from one thread --------------------------- */

static uint32_t g_hold_state;
static int no_entry(void *ud, uint32_t tid) { (void)ud; (void)tid; return HOLD_L_UNKNOWN; }
static void on_hold(void *ud, uint32_t pid, uint32_t state) { (void)ud; (void)pid; g_hold_state = state; }

static uint64_t start_of(pid_t pid) {
  char b[768];
  snprintf(b, sizeof(b), "/proc/%d/stat", (int)pid);
  FILE *f = fopen(b, "r");
  if (!f) return 0u;
  size_t n = fread(b, 1u, sizeof(b) - 1u, f);
  fclose(f);
  b[n] = '\0';
  char *q = strrchr(b, ')');
  for (int i = 0; q && i < 20; i++) q = strchr(q + 1, ' ');
  return q ? strtoull(q + 1, NULL, 10) : 0u;
}

static void pump(struct hold_set *hs) {
  for (int i = 0; i < 40; i++) {
    int st = 0;
    pid_t w;
    while ((w = waitpid(-1, &st, __WALL | WNOHANG)) > 0) (void)hold_event(hs, w, st);
    (void)hold_tick(hs);
    usleep(2000);
  }
}

static volatile uint64_t *g_sigs;
static void count_sig(int sig) { (void)sig; (*g_sigs)++; }

/* A signal that is just being delivered when the hold comes must not get lost. */
static void test_hold_signals(void) {
  struct hold_env env = { NULL, no_entry, on_hold };
  struct hold_set *hs = hold_new(&env);
  g_sigs = (volatile uint64_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  pid_t c = fork();
  if (c == 0) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = count_sig;
    (void)sigaction(SIGRTMIN, &sa, NULL);
    g_sigs[1] = 1u;
    for (;;) g_sigs[2]++;
  }
  while (!g_sigs[1]) usleep(100);
  pid_t s = fork();
  if (s == 0) {
    for (int i = 0; i < 20000; i++) {
      while (kill(c, SIGRTMIN) != 0) usleep(100);
      for (volatile int j = 0; j < 500; j++) { }
    }
    _exit(0);
  }
  int rounds = 0, st = 0;
  for (; waitpid(s, &st, WNOHANG) == 0 && rounds < 100000; rounds++) {
    (void)hold_add(hs, (uint32_t)c, 0u, HOLD_R_CPU);
    for (int i = 0; i < 50 && g_hold_state != HOLD_S_HELD; i++) {
      pid_t w = waitpid(c, &st, __WALL | WNOHANG);
      if (w == c) (void)hold_event(hs, w, st);
    }
    hold_drop(hs, (uint32_t)c, HOLD_R_CPU);
  }
  pump(hs);
  usleep(50000);
  check("hold: no signal is lost over thousands of holds", rounds > 100 && *g_sigs == 20000u);
  if (*g_sigs != 20000u) fprintf(stderr, "    %d rounds, %llu signals\n", rounds, (unsigned long long)*g_sigs);
  hold_free(hs);
  kill(c, SIGKILL);
  (void)waitpid(c, NULL, 0);
}

static void test_hold(void) {
  struct hold_env env = { NULL, no_entry, on_hold };
  struct hold_set *hs = hold_new(&env);
  volatile uint64_t *n = (volatile uint64_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  pid_t c = fork();
  if (c == 0) for (;;) (*n)++;
  uint64_t st = start_of(c);
  check("hold: init, the caller and its parent are never held",
        hold_add(hs, 1u, 0u, HOLD_R_FREEZE) == -EPERM && hold_add(hs, (uint32_t)getpid(), 0u, HOLD_R_FREEZE) == -EPERM &&
        hold_add(hs, (uint32_t)getppid(), 0u, HOLD_R_FREEZE) == -EPERM);
  check("hold: a wrong start time is ESRCH", st != 0u && hold_add(hs, (uint32_t)c, st + 1u, HOLD_R_FREEZE) == -ESRCH);
  uint64_t a = *n;
  usleep(20000);
  check("hold: and leaves the process alone", *n != a);
  check("hold: two reasons", hold_add(hs, (uint32_t)c, st, HOLD_R_FREEZE) == 0 && hold_add(hs, (uint32_t)c, st, HOLD_R_SNAPSHOT) == 0);
  pump(hs);
  a = *n;
  usleep(20000);
  check("hold: held", g_hold_state == HOLD_S_HELD && *n == a);
  hold_drop(hs, (uint32_t)c, HOLD_R_FREEZE);
  pump(hs);
  check("hold: one reason is left", *n == a && g_hold_state == HOLD_S_HELD);
  hold_drop(hs, (uint32_t)c, HOLD_R_SNAPSHOT);
  pump(hs);
  check("hold: released", *n != a && g_hold_state == HOLD_S_NONE);
  (void)hold_add(hs, (uint32_t)c, st, HOLD_R_CPU);
  hold_drain(hs);
  a = *n;
  usleep(20000);
  check("hold: drain releases a thread whose stop is still on its way", *n != a);
  hold_free(hs);
  kill(c, SIGKILL);
  (void)waitpid(c, NULL, 0);
}

/* An owner that sleeps until SIGCHLD or the time hold_tick asks for. */
struct owner {
  struct hold_set *hs;
  int known;      /* HOLD_L_* */
  int wakeups;
  int own, seen;  /* stops caused by the hold alone / all others */
  int last;
};

static int owner_lookup(void *ud, uint32_t tid) { (void)tid; return ((struct owner *)ud)->known; }

static void owner_run(struct owner *o, int ms) {
  sigset_t chld;
  sigemptyset(&chld);
  sigaddset(&chld, SIGCHLD);
  struct timespec now, end;
  clock_gettime(CLOCK_MONOTONIC, &end);
  int64_t stop = end.tv_sec * 1000LL + end.tv_nsec / 1000000 + ms;
  for (;;) {
    int st = 0;
    pid_t w;
    for (;;) {
      w = hold_replay(o->hs, &st);
      if (w <= 0) {
        w = waitpid(-1, &st, __WALL | WNOHANG);
        if (w <= 0) break;
        if (hold_event(o->hs, w, st)) continue;
      }
      if (hold_own_stop(o->hs, w, st)) {
        o->own++;
        (void)hold_resume(o->hs, PTRACE_CONT, w, 0UL);
      } else if (WIFSTOPPED(st)) {
        o->seen++;
        o->last = st;
        o->known = HOLD_L_STOPPED;
      }
    }
    int t = hold_tick(o->hs);
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t left = stop - (now.tv_sec * 1000LL + now.tv_nsec / 1000000);
    if (left <= 0) return;
    if (t < 0 || t > left) t = (int)left;
    struct timespec ts = { t / 1000, (t % 1000) * 1000000L };
    (void)sigtimedwait(&chld, NULL, &ts);
    o->wakeups++;
  }
}

static int is_event_stop(int st) { return WIFSTOPPED(st) && (st >> 16) == 128 && WSTOPSIG(st) == SIGTRAP; }

/* The hold must live with an owner that does not poll, and tell its own stops
 * from those a debugger has to see. */
static void test_hold_debugger(void) {
  sigset_t chld, old;
  sigemptyset(&chld);
  sigaddset(&chld, SIGCHLD);
  sigprocmask(SIG_BLOCK, &chld, &old);
  struct owner o;
  memset(&o, 0, sizeof(o));
  struct hold_env env = { &o, owner_lookup, on_hold };
  struct hold_set *hs = hold_new(&env);
  o.hs = hs;
  volatile uint64_t *n = (volatile uint64_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  pid_t c = fork();
  if (c == 0) {
    for (;;) {
      if (n[1]) syscall(SYS_futex, &n[2], 0 /* FUTEX_WAIT */, 0, NULL, NULL, 0);
      (*n)++;
    }
  }
  uint32_t pid = (uint32_t)c;
  o.known = HOLD_L_TRACED;
  check("hold: seize", hold_seize(hs, c, 0UL) == 0);

  for (int i = 0; i < 50; i++) {
    (void)hold_add(hs, pid, 0u, HOLD_R_FREEZE);
    if (i % 2) owner_run(&o, 2);
    hold_drop(hs, pid, HOLD_R_FREEZE);
    if (i % 3) owner_run(&o, 2);
  }
  owner_run(&o, 20);
  uint64_t a = *n;
  usleep(10000);
  check("hold: 50 holds, none is shown to the debugger", o.own > 0 && o.seen == 0 && *n != a);

  (void)hold_add(hs, pid, 0u, HOLD_R_FREEZE);
  owner_run(&o, 30);
  o.wakeups = 0;
  owner_run(&o, 200);
  check("hold: a held process needs no polling", g_hold_state == HOLD_S_HELD && hold_tick(hs) == -1 && o.wakeups <= 1);

  /* A debugger interrupts the held process: it gets the stop at once. */
  a = *n;
  check("hold: interrupt of a held thread", hold_interrupt(hs, c) == 1);
  owner_run(&o, 10);
  check("hold: is reported during the hold", o.seen == 1 && is_event_stop(o.last) && *n == a);
  o.known = HOLD_L_TRACED;
  check("hold: the debugger's resume waits", hold_resume(hs, PTRACE_CONT, c, 0UL) == 0);
  owner_run(&o, 20);
  check("hold: until the release", *n == a);
  hold_drop(hs, pid, HOLD_R_FREEZE);
  owner_run(&o, 20);
  check("hold: and is carried out then", *n != a && o.seen == 1);

  /* The debugger asks before the stop was seen here: one stop, the debugger's. */
  (void)hold_add(hs, pid, 0u, HOLD_R_FREEZE);
  usleep(5000);
  check("hold: both interrupt at once", hold_interrupt(hs, c) == 0);
  owner_run(&o, 20);
  check("hold: one stop is seen", o.seen == 2 && is_event_stop(o.last) && g_hold_state == HOLD_S_HELD);
  hold_drop(hs, pid, HOLD_R_FREEZE);
  a = *n;
  owner_run(&o, 20);
  check("hold: the release leaves the debugger's stop alone", *n == a);
  o.known = HOLD_L_TRACED;
  (void)hold_resume(hs, PTRACE_CONT, c, 0UL);
  owner_run(&o, 20);
  check("hold: it runs again", *n != a && o.seen == 2);

  /* A signal stop is already waiting when the hold comes: the interrupt stays
   * pending behind it and causes a stop of its own after the release. */
  int own = o.own;
  (void)kill(c, SIGUSR1);
  usleep(10000);
  (void)hold_add(hs, pid, 0u, HOLD_R_FREEZE);
  owner_run(&o, 20);
  check("hold: a signal stop is kept", o.seen == 2 && g_hold_state == HOLD_S_HELD);
  hold_drop(hs, pid, HOLD_R_FREEZE);
  owner_run(&o, 20);
  check("hold: and shown after the release", o.seen == 3 && WSTOPSIG(o.last) == SIGUSR1 && (o.last >> 16) == 0);
  o.known = HOLD_L_TRACED;
  a = *n;
  (void)hold_resume(hs, PTRACE_CONT, c, 0UL);
  owner_run(&o, 20);
  check("hold: the stop behind it belongs to the hold", o.seen == 3 && o.own == own + 1 && *n != a);

  /* Held again before the recorded signal stop was replayed. */
  (void)kill(c, SIGUSR1);
  usleep(10000);
  (void)hold_add(hs, pid, 0u, HOLD_R_FREEZE);
  owner_run(&o, 20);
  hold_drop(hs, pid, HOLD_R_FREEZE);
  (void)hold_add(hs, pid, 0u, HOLD_R_FREEZE);
  owner_run(&o, 20);
  check("hold: a second hold takes the record over", o.seen == 3 && g_hold_state == HOLD_S_HELD);
  hold_drop(hs, pid, HOLD_R_FREEZE);
  owner_run(&o, 20);
  check("hold: which is shown once", o.seen == 4 && WSTOPSIG(o.last) == SIGUSR1);
  o.known = HOLD_L_TRACED;
  (void)hold_resume(hs, PTRACE_CONT, c, 0UL);
  owner_run(&o, 20);

  /* A blocked call under PTRACE_SYSCALL: its exit stop comes first and uses up
   * the interrupt. The debugger sees that one stop and no other. */
  n[1] = 1u;
  usleep(5000);
  (void)hold_interrupt(hs, c);
  owner_run(&o, 20);
  o.known = HOLD_L_TRACED;
  (void)hold_resume(hs, PTRACE_SYSCALL, c, 0UL);     /* entry of the restarted call */
  owner_run(&o, 20);
  o.known = HOLD_L_TRACED;
  (void)hold_resume(hs, PTRACE_SYSCALL, c, 0UL);
  owner_run(&o, 20);
  int seen = o.seen;
  own = o.own;
  (void)hold_add(hs, pid, 0u, HOLD_R_FREEZE);
  owner_run(&o, 20);
  hold_drop(hs, pid, HOLD_R_FREEZE);
  owner_run(&o, 20);
  check("hold: the exit stop of a blocked call is shown", o.seen == seen + 1 && o.own == own && o.last >> 16 == 0);
  o.known = HOLD_L_TRACED;
  (void)hold_resume(hs, PTRACE_CONT, c, 0UL);
  owner_run(&o, 20);
  check("hold: the interrupt behind it is not", o.seen == seen + 1 && o.own == own + 1);
  n[1] = 0u;

  seen = o.seen;
  (void)kill(c, SIGCONT);
  owner_run(&o, 20);
  check("hold: a stop of the kernel's own is not swallowed", o.seen > seen);
  o.known = HOLD_L_TRACED;

  hold_drain(hs);
  kill(c, SIGKILL);
  (void)waitpid(c, NULL, 0);
  hold_free(hs);

  /* A parent inside vfork cannot stop: look for it less and less often. */
  memset(&o, 0, sizeof(o));
  hs = o.hs = hold_new(&env);
  c = fork();
  if (c == 0) {
    if (vfork() == 0) { usleep(900000); _exit(0); }
    *n = 77u;
    for (;;) pause();
  }
  usleep(50000);
  (void)hold_add(hs, (uint32_t)c, 0u, HOLD_R_FREEZE);
  owner_run(&o, 700);
  check("hold: a thread that cannot stop is polled rarely", g_hold_state != HOLD_S_HELD && o.wakeups > 2 && o.wakeups < 12);
  owner_run(&o, 500);
  check("hold: and stops as soon as it can", g_hold_state == HOLD_S_HELD && *n != 77u);
  hold_drain(hs);
  kill(c, SIGKILL);
  (void)waitpid(c, NULL, 0);
  hold_free(hs);
  sigprocmask(SIG_SETMASK, &old, NULL);
}

int main(void) {
  test_tree();
  test_controllers();
  test_parsing();
  test_accounting();
  test_storage();
  test_hold();
  test_hold_signals();
  test_hold_debugger();
  printf("  cgroup_logic: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_cgroup_logic: FAIL\n");
    return 1;
  }
  printf("test_cgroup_logic: OK\n");
  return 0;
}
