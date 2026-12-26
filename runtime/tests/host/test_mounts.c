/* The mount lists of the keeper (keeper/mounts.c). */
#include "mounts.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks, g_failures;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_failures++; printf("  FAIL " __VA_ARGS__); printf("\n"); } } while (0)

#define DIRK AYANA_MNT_DIR
#define TMP  (AYANA_MNT_F_RUNTIME | AYANA_MNT_FS(AYANA_FS_TMPFS))

/* Where the container's path leads, as the runtime finds it. */
static const char *at(const struct mnt_set *s, uint32_t ns, const char *path) {
  static char out[1024];
  const struct ayana_sh_mount *best = NULL;
  size_t len = 0u;
  for (uint32_t i = 0u; i < s->n; i++) {
    const struct ayana_sh_mount *r = &s->rows[i];
    size_t n = strlen(r->vprefix);
    if (r->ns_mnt != ns || (r->flags & AYANA_MNT_F_HIDDEN)) continue;
    if (n > 1u && (strncmp(path, r->vprefix, n) != 0 || (path[n] && path[n] != '/'))) continue;
    if (!best || n > len) { best = r; len = n; }
  }
  if (!best) return "-";
  snprintf(out, sizeof(out), "%s%s", best->real_path, len > 1u ? path + len : (path[1] ? path : ""));
  return out;
}
#define AT(ns, path, want) CHECK(strcmp(at(&s, ns, path), want) == 0, "line %d: %s is %s, not %s", __LINE__, path, at(&s, ns, path), want)

static const char *text(const struct mnt_set *s, uint32_t ns, int info) {
  static struct cg_buf b;
  cg_buf_free(&b);
  mnt_text(s, ns, info, "/", &b);
  cg_add(&b, "", 1u);
  return b.p;
}

int main(void) {
  struct mnt_set s;
  (void)mnt_init(&s, NULL, 0u);

  CHECK(strncmp(text(&s, 1u, 0), "ayana-rootfs / ext4 rw,relatime 0 0\n", 36) == 0, "the root comes first");
  CHECK(strstr(text(&s, 1u, 0), "\ncgroup2 /sys/fs/cgroup cgroup2 "), "cgroup2 is listed");
  CHECK(!strstr(text(&s, 1u, 0), "/system"), "directories of Android are not");

  /* One on top of the other, and back. */
  CHECK(mnt_add(&s, 1u, DIRK, TMP, 0u, "/mnt", "@/.ayana/tmpfs/7", NULL) == 0, "mount");
  AT(1u, "/mnt/a", "@/.ayana/tmpfs/7/a");
  AT(1u, "/mntx", "@/mntx");
  AT(1u, "/proc/1", "/proc/1");
  AT(1u, "/dev/shm/x", "@/.ayana/shm/x");
  CHECK(mnt_add(&s, 1u, DIRK, TMP, 0u, "/mnt/sub", "@/srv", NULL) == 0, "mount below");
  AT(1u, "/mnt/sub/a", "@/srv/a");
  CHECK(mnt_remove(&s, 1u, "/mnt", 0) == -EBUSY, "busy with one below");
  CHECK(mnt_add(&s, 1u, DIRK, TMP, 0u, "/mnt", "@/.ayana/tmpfs/8", NULL) == 0, "mount over both");
  AT(1u, "/mnt/sub/a", "@/.ayana/tmpfs/8/sub/a");
  CHECK(mnt_has_tmpfs(&s, "7") && mnt_has_tmpfs(&s, "8") && !mnt_has_tmpfs(&s, "9"), "which tmpfs are in use");
  CHECK(mnt_remove(&s, 1u, "/mnt/sub", 0) == -EINVAL, "a covered one is not there");
  CHECK(mnt_remove(&s, 1u, "/mnt", 0) == 0, "take off the upper one");
  AT(1u, "/mnt/sub/a", "@/srv/a");
  CHECK(mnt_remove(&s, 1u, "/mnt", 1) == 0, "both at once");
  CHECK(s.n == 0u, "as in the beginning: no rows");
  CHECK(mnt_remove(&s, 1u, "/", 1) == -EBUSY && s.n == 0u, "the root stays");
  CHECK(mnt_remove(&s, 1u, "/usr", 0) == -EINVAL && s.n == 0u, "no mount point");

  /* With all below it. */
  CHECK(mnt_add(&s, 1u, DIRK, AYANA_MNT_F_RUNTIME, 0u, "/r", "@", "/") == 0, "rbind of the root");
  AT(1u, "/r/proc/2", "/proc/2");
  AT(1u, "/r/dev/shm", "@/.ayana/shm");
  AT(1u, "/r/etc", "@/etc");
  CHECK(mnt_add(&s, 1u, DIRK, AYANA_MNT_F_RUNTIME, 0u, "/q", "@/r", NULL) == 0, "bind without");
  AT(1u, "/q/proc/2", "@/r/proc/2");

  /* Another namespace is its own. */
  CHECK(mnt_copy_ns(&s, 1u, 2u) == 0, "copy");
  CHECK(mnt_remove(&s, 1u, "/r", 0) == -EBUSY && mnt_remove(&s, 1u, "/r", 1) == 0, "take the tree away");
  AT(1u, "/r/proc/2", "@/r/proc/2");
  AT(2u, "/r/proc/2", "/proc/2");
  CHECK(mnt_remove(&s, 1u, "/q", 0) == 0 && mnt_count(&s, 1u) == 0u && mnt_count(&s, 2u) != 0u, "only ours");

  /* pivot_root into a tree made of binds. */
  CHECK(mnt_pivot(&s, 2u, "/etc", "/etc/old") == -EBUSY, "the new root is not on the mount of the old one");
  CHECK(mnt_pivot(&s, 2u, "/r/none", "/r/none/old") == -EINVAL, "the new root must be a mount");
  CHECK(mnt_pivot(&s, 2u, "/r", "/usr") == -EBUSY, "nor is the place for the old one");
  CHECK(mnt_pivot(&s, 2u, "/r", "/dev/old") == -EINVAL, "the old one goes into the new one");
  CHECK(mnt_pivot(&s, 2u, "/r", "/r/mnt/old") == 0, "pivot");
  AT(2u, "/etc", "@/etc");
  AT(2u, "/proc/2", "/proc/2");
  AT(2u, "/mnt/old/proc/2", "/proc/2");
  AT(2u, "/mnt/old/q/x", "@/r/x");
  CHECK(mnt_remove(&s, 2u, "/mnt/old", 1) == 0, "let go of the old root");
  AT(2u, "/mnt/old/proc/2", "@/mnt/old/proc/2");
  AT(2u, "/dev/shm/x", "@/.ayana/shm/x");
  mnt_drop_ns(&s, 2u);
  CHECK(s.n == 0u, "nothing left");

  /* The way containers do it: the old root on top of the new one, then away. */
  CHECK(mnt_add(&s, 3u, DIRK, TMP, 0u, "/new", "@/.ayana/tmpfs/9", NULL) == 0 &&
        mnt_add(&s, 3u, AYANA_MNT_PASSTHROUGH, AYANA_MNT_FS(AYANA_FS_PROC), 0u, "/new/proc", "/proc", NULL) == 0 &&
        mnt_pivot(&s, 3u, "/new", "/new") == 0, "pivot onto itself");
  AT(3u, "/bin/sh", "@/.ayana/tmpfs/9/bin/sh");
  CHECK(mnt_remove(&s, 3u, "/", 1) == 0, "the old root goes");
  CHECK(mnt_remove(&s, 3u, "/", 1) == -EBUSY, "the new one stays");
  AT(3u, "/bin/sh", "@/.ayana/tmpfs/9/bin/sh");
  AT(3u, "/proc/self", "/proc/self");
  AT(3u, "/dev/null", "@/.ayana/tmpfs/9/dev/null");
  CHECK(mnt_count(&s, 3u) == 2u, "two mounts are left, not %u", mnt_count(&s, 3u));
  CHECK(strstr(text(&s, 3u, 1), " / / rw,relatime - tmpfs tmpfs rw\n"), "the root is a tmpfs: %s", text(&s, 3u, 1));

  /* Moving and flags. */
  CHECK(mnt_add(&s, 4u, DIRK, TMP, 0u, "/a", "@/x", NULL) == 0 && mnt_add(&s, 4u, DIRK, TMP, 0u, "/a/b", "@/y", NULL) == 0, "two");
  CHECK(mnt_move(&s, 4u, "/a", "/a/b/c") == -ELOOP && mnt_move(&s, 4u, "/usr", "/c") == -EINVAL, "moves that cannot be");
  CHECK(mnt_move(&s, 4u, "/a", "/c") == 0, "move");
  AT(4u, "/c/b/f", "@/y/f");
  AT(4u, "/a/b/f", "@/a/b/f");
  CHECK(mnt_remount(&s, 4u, AYANA_MNT_F_RDONLY, "/c") == 0, "read-only");
  CHECK(strstr(text(&s, 4u, 0), " /c tmpfs ro,relatime 0 0\n"), "and it says so: %s", text(&s, 4u, 0));
  CHECK(mnt_remount(&s, 4u, AYANA_MNT_F_RDONLY, "/c/none") == -EINVAL, "no mount there");
  mnt_drop_ns(&s, 4u);

  /* Limits. */
  char p[200];
  memset(p, 'l', sizeof(p));
  p[0] = '/'; p[199] = '\0';
  CHECK(mnt_add(&s, 5u, DIRK, TMP, 0u, p, "@/x", NULL) == -ENAMETOOLONG && mnt_count(&s, 5u) == 0u, "too long a name");
  int rc = 0, n = 0;
  for (; rc == 0 && n < 500; n++) { snprintf(p, sizeof(p), "/m%d", n); rc = mnt_add(&s, 5u, DIRK, TMP, 0u, p, "@/x", NULL); }
  CHECK(rc == -ENOSPC && mnt_count(&s, 5u) == AYANA_MAX_MOUNTS, "a full table: %d after %d", rc, n);
  CHECK(mnt_add(&s, 6u, DIRK, TMP, 0u, "/sp ace", "@/x", NULL) == 0 && strstr(text(&s, 6u, 0), "/sp\\040ace tmpfs"), "a space in a name");
  struct mnt_set again;
  CHECK(mnt_init(&again, s.rows, s.n) == 0 && again.next_id == s.next_id && again.n == s.n, "taken over from an earlier keeper");
  mnt_free(&again);
  mnt_free(&s);

  printf("  mounts: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
