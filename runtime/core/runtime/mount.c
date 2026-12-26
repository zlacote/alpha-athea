/*
 * Mount namespace table and path resolution (execution-model 3.1, 4.6).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#include "ayana/mount.h"
#include "ayana/util.h"
#include "ayana/errno.h"

#define AT_FDCWD_V     -100L
#define AT_FDCWD_I32   (-100)
#define O_WRONLY_V     1ULL
#define O_RDWR_V       2ULL
#define O_CREAT_V      0100ULL
#define O_EXCL_V       0200ULL
#define O_TRUNC_V      01000ULL
/* Open-flag values follow the ABI of the architecture being built: the flags
 * reaching this file come from that ABI (guest syscall args on device, host
 * constants in tests), and openat2 rejects any unknown bit with EINVAL. */
#if defined(__x86_64__)
#define O_DIRECTORY_V  0200000ULL
#define O_NOFOLLOW_V   0400000ULL
#define O_TMPFILE_V    020200000ULL   /* __O_TMPFILE | O_DIRECTORY */
#else /* aarch64 (asm-generic fcntl layout) */
#define O_DIRECTORY_V  040000ULL
#define O_NOFOLLOW_V   0100000ULL
#define O_TMPFILE_V    020040000ULL   /* __O_TMPFILE | O_DIRECTORY */
#endif
#define O_CLOEXEC_V    02000000ULL
#define O_PATH_V       010000000ULL

static inline void relax(void) {
#if defined(__aarch64__)
  __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
  __asm__ volatile("pause" ::: "memory");
#endif
}

/* Whoever changes rows holds the lock and has `gen` odd meanwhile. Readers take no lock: they read
 * once more when `gen` was odd or has changed. */
static inline void mnt_lock(struct ayana_mount_table *mt) {
  while (__atomic_exchange_n(&mt->lock, 1u, __ATOMIC_ACQUIRE) != 0u) relax();
  __atomic_store_n(&mt->gen, mt->gen + 1u, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void mnt_unlock(struct ayana_mount_table *mt) {
  __atomic_store_n(&mt->gen, mt->gen + 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&mt->lock, 0u, __ATOMIC_RELEASE);
}

static inline uint32_t read_begin(const struct ayana_mount_table *mt) {
  uint32_t g;
  while (((g = __atomic_load_n(&mt->gen, __ATOMIC_ACQUIRE)) & 1u) != 0u) relax();
  return g;
}

static inline int read_again(const struct ayana_mount_table *mt, uint32_t g) {
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  return __atomic_load_n(&mt->gen, __ATOMIC_RELAXED) != g;
}

static size_t copy_trim_slash(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0u) return 0u;
  if (!src || src[0] == '\0') { dst[0] = '\0'; return 0u; }
  size_t n = ayana_strnlen(src, cap - 1u);
  while (n > 1u && src[n - 1u] == '/') n--;
  ayana_memcpy(dst, src, n);
  dst[n] = '\0';
  return n;
}

static int prefix_match(const char *path, const char *prefix, size_t plen) {
  if (plen == 1u && prefix[0] == '/') return path[0] == '/';
  if (ayana_strncmp(path, prefix, plen) != 0) return 0;
  return (path[plen] == '\0' || path[plen] == '/') ? 1 : 0;
}

static uint32_t rows_end(const struct ayana_mount_table *mt) {
  return __atomic_load_n(&mt->rows_end, __ATOMIC_ACQUIRE);
}

void ayana_mount_load_row(struct ayana_mount_table *mt, const char *vprefix, const char *path,
                          uint32_t kind, uint32_t flags, uint32_t ns_pid) {
  uint32_t i = mt->rows_end;
  if (i >= AYANA_MAX_MOUNTS) return;
  struct ayana_mount_row *r = &mt->rows[i];
  size_t n = 0u;
  if (path[0] == '@') {
    n = ayana_strlen(mt->root_real);
    ayana_memcpy(r->real_path, mt->root_real, n);
    path++;
  }
  copy_trim_slash(r->real_path + n, sizeof(r->real_path) - n, path);
  copy_trim_slash(r->vprefix, sizeof(r->vprefix), vprefix);
  r->kind = kind;
  r->flags = flags;
  r->ns_pid = ns_pid;
  r->dir_fd = ayana_strcmp(r->real_path, mt->root_real) == 0 ? mt->root_fd : -1;
  __atomic_store_n(&r->active, 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&mt->rows_end, i + 1u, __ATOMIC_RELEASE);
}

/* The default mounts of a container (execution-model 3.1, 4.6). */
static void load_defaults(struct ayana_mount_table *mt) {
  ayana_mount_load_row(mt, "/", "@", AYANA_MNT_DIR, 0u, 0u);
#define ADD_ANDROID(path, flags) ayana_mount_load_row(mt, path, path, AYANA_MNT_PASSTHROUGH, flags, 0u);
  AYANA_ANDROID_MOUNTS(ADD_ANDROID)
#undef ADD_ANDROID
#define ADD_OWN(path, dir, flags) ayana_mount_load_row(mt, path, "@" dir, AYANA_MNT_DIR, flags, 0u);
  AYANA_OWN_MOUNTS(ADD_OWN)
#undef ADD_OWN
}

void ayana_mount_load_begin(struct ayana_mount_table *mt) {
  mnt_lock(mt);
  for (uint32_t i = 0u; i < mt->rows_end; i++) mt->rows[i].active = 0u;
  mt->rows_end = 0u;
}

void ayana_mount_load_end(struct ayana_mount_table *mt, int any) {
  if (!any) load_defaults(mt);
  mt->has_runtime_mounts = any ? 1u : 0u;
  mnt_unlock(mt);
}

long ayana_mount_stored_path(const struct ayana_mount_table *mt, const char *real, char *out, uint32_t cap) {
  size_t n = 0u, l = ayana_strlen(real);
  const char *const roots[2] = { mt->root_real, mt->root_kreal };
  for (int i = 0; i < 2 && n == 0u; i++) {
    size_t rl = ayana_strlen(roots[i]);
    if (rl > 1u && ayana_strncmp(real, roots[i], rl) == 0 && (real[rl] == '\0' || real[rl] == '/')) n = rl;
  }
  while (l > n + (n ? 0u : 1u) && real[l - 1u] == '/') l--;
  if (l - n + 2u > cap) return -E_NAMETOOLONG;
  uint32_t at = 0u;
  if (n != 0u) out[at++] = '@';
  ayana_memcpy(out + at, real + n, l - n);
  out[at + (l - n)] = '\0';
  return (long)(at + (l - n));
}

void ayana_mount_init(struct ayana_mount_table *mt,
                      const char *root_real,
                      const char *root_kreal,
                      int32_t root_fd) {
  if (!mt) return;
  ayana_memset(mt, 0, offsetof(struct ayana_mount_table, rows));
  mt->root_fd = root_fd;
  mt->chroot_prefix[0] = '/';
  mt->chroot_prefix[1] = '\0';

  if (!root_real || root_real[0] == '\0') {
    mt->active_ns = 0u;
    return;
  }

  copy_trim_slash(mt->root_real, sizeof(mt->root_real), root_real);
  if (root_kreal && root_kreal[0] != '\0') {
    copy_trim_slash(mt->root_kreal, sizeof(mt->root_kreal), root_kreal);
  } else {
    copy_trim_slash(mt->root_kreal, sizeof(mt->root_kreal), mt->root_real);
  }
  mt->active_ns = 1u;

  load_defaults(mt);
}

void ayana_mount_post_fork(struct ayana_mount_table *mt) {
  if (!mt) return;
  /* Another thread was at the rows: they are loaded once more (mounts_sync). */
  if ((mt->gen & 1u) != 0u) __atomic_store_n(&mt->gen, mt->gen + 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&mt->lock, 0u, __ATOMIC_RELEASE);
}

static size_t trim_len(const char *s, size_t max_len) {
  size_t n = ayana_strnlen(s, max_len);
  while (n > 1u && s[n - 1u] == '/') n--;
  return n;
}

long ayana_mount_add(struct ayana_mount_table *mt,
                     const char *vprefix,
                     const char *real_path,
                     uint32_t kind,
                     uint32_t flags,
                     int32_t dir_fd) {
  if (!mt || !vprefix || vprefix[0] != '/' || !real_path) return -E_INVAL;
  size_t vlen = trim_len(vprefix, AYANA_MOUNT_VPREFIX_MAX - 1u);

  mnt_lock(mt);
  int slot = -1;
  for (uint32_t i = 0; i < rows_end(mt); i++) {
    if (mt->rows[i].active &&
        ayana_strlen(mt->rows[i].vprefix) == vlen &&
        ayana_memcmp(mt->rows[i].vprefix, vprefix, vlen) == 0) {
      slot = (int)i;
      break;
    }
    if (!mt->rows[i].active && slot < 0) slot = (int)i;
  }
  if (slot < 0) slot = (int)rows_end(mt);
  if (slot >= (int)AYANA_MAX_MOUNTS) {
    mnt_unlock(mt);
    return -E_NOMEM;
  }
  struct ayana_mount_row *r = &mt->rows[slot];
  r->kind = kind;
  r->flags = flags;
  r->dir_fd = dir_fd;
  r->ns_pid = 0u;
  copy_trim_slash(r->vprefix, sizeof(r->vprefix), vprefix);
  copy_trim_slash(r->real_path, sizeof(r->real_path), real_path);
  __atomic_store_n(&r->active, 1u, __ATOMIC_RELEASE);
  if ((uint32_t)slot >= rows_end(mt)) __atomic_store_n(&mt->rows_end, (uint32_t)slot + 1u, __ATOMIC_RELEASE);
  if ((flags & AYANA_MNT_F_RUNTIME) != 0u) mt->has_runtime_mounts = 1u;
  mnt_unlock(mt);
  return 0;
}

long ayana_mount_remount(struct ayana_mount_table *mt, const char *vprefix, uint32_t rdonly) {
  if (!mt || !vprefix || vprefix[0] != '/') return -E_INVAL;
  size_t vlen = trim_len(vprefix, AYANA_MOUNT_VPREFIX_MAX - 1u);
  mnt_lock(mt);
  for (uint32_t i = 0; i < rows_end(mt); i++) {
    if (mt->rows[i].active &&
        ayana_strlen(mt->rows[i].vprefix) == vlen &&
        ayana_memcmp(mt->rows[i].vprefix, vprefix, vlen) == 0) {
      if (rdonly) mt->rows[i].flags |= AYANA_MNT_F_RDONLY;
      else mt->rows[i].flags &= ~AYANA_MNT_F_RDONLY;
      mnt_unlock(mt);
      return 0;
    }
  }
  mnt_unlock(mt);
  return -E_INVAL;
}

long ayana_mount_remove_ex(struct ayana_mount_table *mt, const char *vprefix,
                           int32_t *out_dir_fd) {
  if (out_dir_fd) *out_dir_fd = -1;
  if (!mt || !vprefix || vprefix[0] != '/') return -E_INVAL;
  size_t vlen = trim_len(vprefix, AYANA_MOUNT_VPREFIX_MAX - 1u);
  if (vlen == 1u && vprefix[0] == '/') return -E_BUSY;

  mnt_lock(mt);
  for (uint32_t i = 0; i < rows_end(mt); i++) {
    if (mt->rows[i].active &&
        ayana_strlen(mt->rows[i].vprefix) == vlen &&
        ayana_memcmp(mt->rows[i].vprefix, vprefix, vlen) == 0) {
      int32_t old_fd = mt->rows[i].dir_fd;
      mt->rows[i].active = 0u;
      mt->rows[i].dir_fd = -1;
      uint32_t any_runtime = 0u;
      for (uint32_t j = 0; j < rows_end(mt); j++) {
        if (mt->rows[j].active && (mt->rows[j].flags & AYANA_MNT_F_RUNTIME) != 0u) {
          any_runtime = 1u;
          break;
        }
      }
      mt->has_runtime_mounts = any_runtime;
      mnt_unlock(mt);
      if (out_dir_fd) *out_dir_fd = old_fd;
      return 0;
    }
  }
  mnt_unlock(mt);
  return -E_INVAL;
}

long ayana_mount_remove(struct ayana_mount_table *mt, const char *vprefix) {
  return ayana_mount_remove_ex(mt, vprefix, NULL);
}

int ayana_mount_is_mountpoint(const struct ayana_mount_table *mt, const char *norm_vpath) {
  if (!mt || !mt->active_ns || !norm_vpath || norm_vpath[0] != '/') return 0;
  if (norm_vpath[1] == '\0') return 1;
  uint32_t g;
  int found;
  do {
    g = read_begin(mt);
    found = 0;
    for (uint32_t i = 0; i < rows_end(mt) && !found; i++) {
      found = mt->rows[i].active && ayana_strcmp(mt->rows[i].vprefix, norm_vpath) == 0;
    }
  } while (read_again(mt, g));
  return found;
}

static long append_norm_components(const char *src, char *out, uint32_t out_cap,
                                   uint32_t *pos, uint32_t min_pos) {
  const char *p = src;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *start = p;
    while (*p && *p != '/') p++;
    uint32_t clen = (uint32_t)(p - start);
    if (clen == 1u && start[0] == '.') {
      continue;
    }
    if (clen == 2u && start[0] == '.' && start[1] == '.') {
      if (*pos > min_pos) {
        while (*pos > min_pos && out[*pos - 1u] != '/') (*pos)--;
        if (*pos > min_pos) (*pos)--;
      }
      continue;
    }
    if (*pos + 1u + clen + 1u > out_cap) return -E_NAMETOOLONG;
    if (*pos == 0u || out[*pos - 1u] != '/') out[(*pos)++] = '/';
    ayana_memcpy(out + *pos, start, clen);
    *pos += clen;
  }
  if (*pos == 0u) {
    if (out_cap < 2u) return -E_NAMETOOLONG;
    out[(*pos)++] = '/';
  }
  out[*pos] = '\0';
  return (long)(*pos);
}

long ayana_mount_normalize(const char *raw_path,
                           const char *cwd,
                           const char *chroot_prefix,
                           char *out,
                           uint32_t out_cap) {
  if (!raw_path || !out || out_cap < 2u) return -E_INVAL;
  if (raw_path[0] == '\0') return -E_NOENT;

  uint32_t min_pos = 1u;
  uint32_t pos = 0u;
  int has_chroot = (chroot_prefix && chroot_prefix[0] == '/' && chroot_prefix[1] != '\0');
  if (has_chroot) {
    long r = append_norm_components(chroot_prefix, out, out_cap, &pos, 1u);
    if (r < 0) return r;
    min_pos = pos;
  }

  if (raw_path[0] != '/') {
    if (cwd && cwd[0] == '/') {
      long r = append_norm_components(cwd, out, out_cap, &pos, min_pos);
      if (r < 0) return r;
    } else if (pos == 0u) {
      out[pos++] = '/';
      out[pos] = '\0';
    }
  }
  return append_norm_components(raw_path, out, out_cap, &pos, min_pos);
}

uint32_t ayana_mount_pid_name(const char *name, uint32_t len) {
  uint32_t v = 0u;
  if (len == 0u || len > 9u || name[0] == '0') return 0u;
  for (uint32_t i = 0u; i < len; i++) {
    if (name[i] < '0' || name[i] > '9') return 0u;
    v = v * 10u + (uint32_t)(name[i] - '0');
  }
  return v;
}

/* Puts the number the other side knows into <pid> and <pid>/task/<pid>; `path` is what follows /proc/. */
static __attribute__((noinline))
long map_pid_tail(const struct ayana_mount_table *mt, uint32_t ns, char *path, uint32_t cap, int to_real) {
  uint32_t len = (uint32_t)ayana_strlen(path), at = 0u, e = 0u, pid = 0u, other = 0u;
  for (int round = 0; round < 2; round++, at = e = e + 6u) {
    while (path[e] && path[e] != '/') e++;
    uint32_t v = ayana_mount_pid_name(path + at, e - at);
    if (round == 0) {
      if (v == 0u || (other = mt->pid_map(mt, ns, v, to_real)) == 0u || other == v) break;
      pid = v;
    } else if (v != pid) {
      break;
    }
    char d[12];
    uint32_t n = 0u;
    for (uint32_t u = other; u != 0u; u /= 10u) d[n++] = (char)('0' + u % 10u);
    if (len - (e - at) + n + 1u > cap) return -E_NAMETOOLONG;
    ayana_memmove(path + at + n, path + e, len - e + 1u);
    len = len - (e - at) + n;
    e = at + n;
    while (n > 0u) path[at++] = d[--n];
    if (ayana_strncmp(path + e, "/task/", 6u) != 0) break;
  }
  return (long)len;
}

static long map_proc_pid(const struct ayana_mount_table *mt, uint32_t ns, char *path, uint32_t cap, int to_real) {
  long n = map_pid_tail(mt, ns, path + 6, cap - 6u, to_real);
  return n < 0 ? n : n + 6;
}

/* A directory that a process is in or has open may be where no path leads any more: its mount was
 * taken away, or the root is another one. Its place then has this name, which no program can say:
 * the path as the rows have it, `@` for the root of the container, behind this. */
#define NOWHERE     "/.ayana/at"
#define NOWHERE_LEN (sizeof(NOWHERE) - 1u)

/* The length of the part of such a place that `..` does not leave; 0 for any other path. */
static uint32_t nowhere_top(const char *virt) {
  if (ayana_strncmp(virt, NOWHERE, NOWHERE_LEN) != 0) return 0u;
  uint32_t n = NOWHERE_LEN;
  if (virt[n] != '@' && virt[n] != '/') return 0u;
  n++;
  if (virt[n - 1u] == '/') while (virt[n] && virt[n] != '/') n++;
  return n;
}

static int resolve_row(const struct ayana_mount_table *mt, const char *norm_vpath, char *out_real, uint32_t out_cap,
                       struct ayana_mount_match *out_match);

int ayana_mount_resolve_abs(const struct ayana_mount_table *mt, const char *norm_vpath, char *out_real,
                            uint32_t out_cap, struct ayana_mount_match *out_match) {
  struct ayana_mount_match own = { 0u, 0u, -1, 0u, 0u };
  uint32_t g;
  int r;
  if (!out_match) out_match = &own;
  do {
    g = mt ? read_begin(mt) : 0u;
    r = resolve_row(mt, norm_vpath, out_real, out_cap, out_match);
  } while (mt && read_again(mt, g));
  if (r > 0 && mt->pid_map && ayana_strncmp(out_real, "/proc/", 6u) == 0) {
    long n = map_proc_pid(mt, out_match->ns_pid, out_real, out_cap, 1);
    if (n < 0) return (int)n;
  }
  return r;
}

static int resolve_row(const struct ayana_mount_table *mt, const char *norm_vpath, char *out_real, uint32_t out_cap,
                       struct ayana_mount_match *out_match) {
  if (!mt || !mt->active_ns) return 0;
  if (!norm_vpath || norm_vpath[0] != '/' || !out_real || out_cap < 2u) return -E_INVAL;
  if (mt->has_runtime_mounts && nowhere_top(norm_vpath) != 0u) {
    const char *p = norm_vpath + NOWHERE_LEN;
    size_t rl = (*p == '@') ? ayana_strlen(mt->root_real) : 0u, pl = ayana_strlen(p += (rl != 0u));
    if (rl + pl + 1u > out_cap) return -E_NAMETOOLONG;
    ayana_memcpy(out_real, mt->root_real, rl);
    ayana_memcpy(out_real + rl, p, pl + 1u);
    if (out_match) {
      ayana_memset(out_match, 0, sizeof(*out_match));
      out_match->kind = rl ? AYANA_MNT_DIR : AYANA_MNT_PASSTHROUGH;
      out_match->dir_fd = -1;
    }
    return 1;
  }

  int best = -1;
  size_t best_len = 0u;
  for (uint32_t i = 0; i < rows_end(mt); i++) {
    if (!mt->rows[i].active) continue;
    size_t plen = ayana_strlen(mt->rows[i].vprefix);
    if (prefix_match(norm_vpath, mt->rows[i].vprefix, plen) && plen >= best_len) {
      best = (int)i;
      best_len = plen;
    }
  }
  if (best < 0) return -E_NOENT;

  const struct ayana_mount_row *r = &mt->rows[best];
  if (out_match) {
    out_match->kind = r->kind;
    out_match->flags = r->flags;
    out_match->dir_fd = r->dir_fd;
    out_match->ns_pid = r->ns_pid;
    out_match->is_root = (best_len == 1u && r->vprefix[0] == '/') ? 1u : 0u;
  }

  const char *tail = (best_len == 1u) ? norm_vpath : (norm_vpath + best_len);
  size_t rlen = ayana_strlen(r->real_path);
  size_t tlen = ayana_strlen(tail);

  if (rlen == 1u && r->real_path[0] == '/') {
    if (tlen == 0u) {
      out_real[0] = '/';
      out_real[1] = '\0';
      return 1;
    }
    if (tlen + 1u > out_cap) return -E_NAMETOOLONG;
    ayana_memcpy(out_real, tail, tlen + 1u);
    return 1;
  }

  if (tlen == 0u || (tlen == 1u && tail[0] == '/')) {
    if (rlen + 1u > out_cap) return -E_NAMETOOLONG;
    ayana_memcpy(out_real, r->real_path, rlen + 1u);
    return 1;
  }

  if (rlen + tlen + 1u > out_cap) return -E_NAMETOOLONG;
  ayana_memcpy(out_real, r->real_path, rlen);
  ayana_memcpy(out_real + rlen, tail, tlen + 1u);
  return 1;
}

/* Does the mount point `p` lie on the way of the path made of `head` and `tail`? */
static int on_the_way(const char *p, const char *head, size_t hl, const char *tail, size_t tl) {
  size_t n = ayana_strlen(p);
  if (hl == 1u) hl = 0u; /* the root */
  if (n == 1u) return 1;
  if (n > hl + tl || ayana_memcmp(p, head, n < hl ? n : hl) != 0) return 0;
  if (n > hl && ayana_memcmp(p + hl, tail, n - hl) != 0) return 0;
  return n == hl + tl || (n < hl ? head[n] : tail[n - hl]) == '/';
}

/* As the row with the longest path has it under which one meets the file, one below the root of the
 * caller if there is any; -1 when no row does. */
static long unmap_row(const struct ayana_mount_table *mt, const char *real_path, uint32_t real_len,
                      char *out_virt, uint32_t out_cap, uint32_t *ns_pid) {
  /* The kernel may have another path for the root than the rows. */
  size_t rl = ayana_strlen(mt->root_real), kl = ayana_strlen(mt->root_kreal), skip = 0u;
  if (kl > 1u && ayana_strcmp(mt->root_real, mt->root_kreal) != 0 && real_len >= kl &&
      ayana_memcmp(real_path, mt->root_kreal, kl) == 0 && (real_len == kl || real_path[kl] == '/')) {
    skip = kl;
  }
  const uint32_t end = rows_end(mt);
  const struct ayana_mount_row *best = NULL;
  const char *best_tail = NULL;
  size_t best_len = 0u;
  const int chrooted = mt->chroot_prefix[0] == '/' && mt->chroot_prefix[1] != '\0';
  int best_near = 0;
  for (uint32_t i = 0; i < end; i++) {
    const struct ayana_mount_row *r = &mt->rows[i];
    size_t n = ayana_strlen(r->real_path);
    if (!r->active || (n <= best_len && (!chrooted || best_near))) continue;
    const char *want = r->real_path;
    size_t len = n, at = 0u;
    if (skip != 0u && n >= rl && ayana_memcmp(want, mt->root_real, rl) == 0 && (n == rl || want[rl] == '/')) {
      want += rl;
      len -= rl;
      at = skip;
    }
    if (real_len < at + len || ayana_memcmp(real_path + at, want, len) != 0 ||
        (real_len != at + len && real_path[at + len] != '/' && n != 1u)) {
      continue;
    }
    const char *tail = real_path + (n == 1u ? 0u : at + len);
    size_t tl = real_len - (size_t)(tail - real_path), vl = ayana_strlen(r->vprefix);
    int covered = 0;
    for (uint32_t j = 0u; j < end && !covered; j++) {
      const struct ayana_mount_row *o = &mt->rows[j];
      size_t ol = ayana_strlen(o->vprefix);
      covered = o->active && (ol > vl || (ol == vl && j > i)) && on_the_way(o->vprefix, r->vprefix, vl, tail, tl);
    }
    int near = !chrooted || on_the_way(mt->chroot_prefix, r->vprefix, vl, tail, tl);
    if (covered || near < best_near || (near == best_near && n <= best_len)) continue;
    best = r;
    best_near = near;
    best_tail = tail;
    best_len = n;
  }
  if (!best) return -1;
  *ns_pid = best->ns_pid;
  size_t vl = ayana_strlen(best->vprefix), tl = real_len - (size_t)(best_tail - real_path);
  if (vl == 1u && tl != 0u) vl = 0u;
  if (vl + tl + 1u > out_cap) return -E_NAMETOOLONG;
  ayana_memcpy(out_virt, best->vprefix, vl);
  ayana_memcpy(out_virt + vl, best_tail, tl);
  out_virt[vl + tl] = '\0';
  return (long)(vl + tl);
}

static long unmap_visible(const struct ayana_mount_table *mt, const char *real_path, uint32_t real_len,
                          char *out_virt, uint32_t out_cap, uint32_t *ns_pid) {
  long res;
  uint32_t g;
  do {
    g = read_begin(mt);
    res = unmap_row(mt, real_path, real_len, out_virt, out_cap, ns_pid);
  } while (read_again(mt, g));
  return res;
}

/* The path of `real` for a place that is not seen: below the root as if it was the root. */
static size_t below_root(const struct ayana_mount_table *mt, const char *real_path, uint32_t real_len) {
  const char *const roots[2] = { mt->root_real, mt->root_kreal };
  for (int i = 0; i < 2; i++) {
    size_t n = ayana_strlen(roots[i]);
    if (n > 1u && real_len >= n && ayana_memcmp(real_path, roots[i], n) == 0 && (real_len == n || real_path[n] == '/')) return n;
  }
  return 0u;
}

/* -1 when no path leads there. */
static long unmap_to_path(const struct ayana_mount_table *mt, const char *real_path, uint32_t real_len,
                          char *out_virt, uint32_t out_cap) {
  uint32_t ns = 0u;
  long res = unmap_visible(mt, real_path, real_len, out_virt, out_cap, &ns);
  if (res > 0 && mt->pid_map && real_len > 6u && ayana_memcmp(real_path, "/proc/", 6u) == 0) {
    long at = res - (long)(real_len - 6u);
    if (at > 0 && ayana_memcmp(out_virt + at, real_path + 6, real_len - 6u) == 0) {
      long n = map_pid_tail(mt, ns, out_virt + at, out_cap - (uint32_t)at, 0);
      return n < 0 ? n : at + n;
    }
  }
  return res;
}

/* `path` as a process with another root has it. */
static long from_chroot(const struct ayana_mount_table *mt, char *path, long len) {
  if (mt->chroot_prefix[0] != '/' || mt->chroot_prefix[1] == '\0' || len <= 0) return len;
  size_t clen = ayana_strlen(mt->chroot_prefix);
  if ((size_t)len < clen || ayana_memcmp(path, mt->chroot_prefix, clen) != 0) return len;
  if ((size_t)len == clen) {
    path[0] = '/';
    path[1] = '\0';
    return 1;
  }
  if (path[clen] != '/') return len;
  ayana_memmove(path, path + clen, (size_t)len - clen + 1u);
  return len - (long)clen;
}

long ayana_mount_unmap_real(const struct ayana_mount_table *mt,
                            const char *real_path,
                            uint32_t real_len,
                            char *out_virt,
                            uint32_t out_cap) {
  if (!real_path || !out_virt || out_cap < 2u) return -E_INVAL;
  const int active = mt && mt->active_ns;
  long res = active ? unmap_to_path(mt, real_path, real_len, out_virt, out_cap) : -1;
  if (res == -1) {
    size_t n = active ? below_root(mt, real_path, real_len) : 0u;
    real_path = (n != 0u && n == real_len) ? "/" : real_path + n;
    real_len = (n != 0u && n == real_len) ? 1u : real_len - (uint32_t)n;
    if (real_len + 1u > out_cap) return -E_NAMETOOLONG;
    ayana_memcpy(out_virt, real_path, real_len);
    out_virt[real_len] = '\0';
    res = (long)real_len;
    if (active && n == 0u && mt->pid_map && ayana_strncmp(out_virt, "/proc/", 6u) == 0) res = map_proc_pid(mt, 0u, out_virt, out_cap, 0);
  }
  return active ? from_chroot(mt, out_virt, res) : res;
}

uint32_t ayana_mount_proc_ns(const struct ayana_mount_table *mt) {
  char virt[AYANA_MOUNT_VPREFIX_MAX + 8u];
  uint32_t ns = 0u;
  if (mt->has_runtime_mounts) (void)unmap_visible(mt, "/proc", 5u, virt, sizeof(virt), &ns);
  return ns;
}

void ayana_mount_kernel_name(const struct ayana_mount_table *mt, struct ayana_mount_scratch *sc) {
  if (!mt->has_runtime_mounts || ayana_strncmp(sc->real, "/proc/", 6u) != 0) return;
  ayana_memcpy(sc->virt, sc->real, ayana_strlen(sc->real) + 1u);
  if (mt->pid_map) (void)map_proc_pid(mt, 0u, sc->virt, sizeof(sc->virt), 0);
}

void ayana_mount_entered(struct ayana_mount_table *mt, const char *virt) {
  size_t n = virt ? ayana_strlen(virt) : 0u;
  if (n >= sizeof(mt->cwd_virt)) n = 0u;
  if (n != 0u) ayana_memcpy(mt->cwd_virt, virt, n);
  mt->cwd_virt[n] = '\0';
}

/* The path in sc->cwd of the directory that the kernel calls sc->real. */
static long directory_path(const struct ayana_mount_table *mt, int is_cwd, uint32_t len, struct ayana_mount_scratch *sc) {
  if (!mt->has_runtime_mounts) return ayana_mount_unmap_real(mt, sc->real, len, sc->cwd, sizeof(sc->cwd));
  /* The same directory can be in several places. The one the process has gone to counts. */
  long n = -1;
  if (is_cwd && mt->cwd_virt[0] == '/' && ayana_mount_resolve_abs(mt, mt->cwd_virt, sc->virt, sizeof(sc->virt), NULL) > 0 &&
      ayana_strcmp(sc->virt, sc->real) == 0) {
    n = (long)ayana_strlen(mt->cwd_virt);
    ayana_memcpy(sc->cwd, mt->cwd_virt, (size_t)n + 1u);
  }
  if (n == -1) n = unmap_to_path(mt, sc->real, len, sc->cwd, sizeof(sc->cwd));
  /* What is mounted from Ayana's own folder is not reached through that folder. */
  size_t rl = below_root(mt, sc->real, len);
  if (n > 0 && rl != 0u && ayana_strncmp(sc->real + rl, "/.ayana/", 8u) == 0 && (size_t)n >= len - rl &&
      ayana_strcmp(sc->cwd + ((size_t)n - (len - rl)), sc->real + rl) == 0) {
    n = -1;
  }
  if (n != -1) return from_chroot(mt, sc->cwd, n);
  n = ayana_mount_stored_path(mt, sc->real, sc->cwd + NOWHERE_LEN, sizeof(sc->cwd) - NOWHERE_LEN);
  if (n < 0) return n;
  ayana_memcpy(sc->cwd, NOWHERE, NOWHERE_LEN);
  if (mt->pid_map && ayana_strncmp(sc->cwd + NOWHERE_LEN, "/proc/", 6u) == 0) {
    n = map_proc_pid(mt, 0u, sc->cwd + NOWHERE_LEN, sizeof(sc->cwd) - NOWHERE_LEN, 0);
  }
  return n < 0 ? n : (long)NOWHERE_LEN + n;
}

long ayana_mount_getcwd(const struct ayana_mount_table *mt, struct ayana_mount_scratch *sc, ayana_gate_fn gate,
                        const struct ayana_mount_syscalls *nrs) {
  long n = gate(nrs->nr_getcwd, (long)(uintptr_t)sc->real, (long)sizeof(sc->real), 0, 0, 0, 0);
  if (n <= 1) return n < 0 ? n : -E_NOENT;
  n = directory_path(mt, 1, (uint32_t)(n - 1), sc);
  if (n <= 0 || nowhere_top(sc->cwd) == 0u) return n;
  static const char none[] = "(unreachable)";
  const char *p = sc->cwd + NOWHERE_LEN + (sc->cwd[NOWHERE_LEN] == '@');
  if (!*p) p = "/";
  size_t l = ayana_strlen(p);
  if (l + sizeof(none) > sizeof(sc->cwd)) return -E_NAMETOOLONG;
  ayana_memmove(sc->cwd + sizeof(none) - 1u, p, l + 1u);
  ayana_memcpy(sc->cwd, none, sizeof(none) - 1u);
  return (long)(sizeof(none) - 1u + l);
}

static void fmt_proc_self_fd(long fd, char out[32]) {
  ayana_memcpy(out, "/proc/self/fd/", 14u);
  char d[16];
  int dt = 0;
  uint64_t uv = (uint64_t)fd;
  do { d[dt++] = (char)('0' + (uv % 10u)); uv /= 10u; } while (uv > 0u && dt < 15);
  int p = 14;
  while (dt > 0) out[p++] = d[--dt];
  out[p] = '\0';
}

/* Uses sc->real as scratch so raw_path (commonly aliasing sc->tmp) is never clobbered. */
static long query_dirfd_virtual(const struct ayana_mount_table *mt,
                                long dirfd,
                                struct ayana_mount_scratch *sc,
                                ayana_gate_fn gate,
                                const struct ayana_mount_syscalls *nrs) {
  /* Sign-extend 32-bit int dirfd: on aarch64, callers passing int AT_FDCWD via
   * ldr w0 leave bits 32..63 zero (0x00000000ffffff9c instead of -100L). */
  int32_t dfd = (int32_t)dirfd;
  long n = 0;
  if (dfd == AT_FDCWD_I32) {
    n = gate(nrs->nr_getcwd, (long)(uintptr_t)sc->real, (long)sizeof(sc->real), 0, 0, 0, 0);
    if (n <= 1) return -E_NOENT;
    n--;
  } else if (dfd < 0) {
    return -E_BADF;
  } else {
    char fdp[32];
    fmt_proc_self_fd((long)dfd, fdp);
    n = gate(nrs->nr_readlinkat, AT_FDCWD_V, (long)(uintptr_t)fdp,
             (long)(uintptr_t)sc->real, (long)(sizeof(sc->real) - 1u), 0, 0);
    if (n <= 0) return n < 0 ? n : -E_BADF;
    sc->real[n] = '\0';
  }
  return directory_path(mt, dfd == AT_FDCWD_I32, (uint32_t)n, sc);
}

/* The start of a relative path, and the place the letters of the path name: sc->cwd and sc->virt. */
static int place_by_name(const struct ayana_mount_table *mt, long dirfd, const char *raw_path,
                         struct ayana_mount_scratch *sc, ayana_gate_fn gate,
                         const struct ayana_mount_syscalls *nrs) {
  sc->cwd[0] = '/';
  sc->cwd[1] = '\0';
  if (raw_path[0] != '/') {
    long cr = query_dirfd_virtual(mt, dirfd, sc, gate, nrs);
    if (cr < 0) return (int)cr;
  }
  uint32_t top = nowhere_top(sc->cwd);
  ayana_memcpy(sc->real, sc->cwd, top);
  sc->real[top] = '\0';
  long nr = ayana_mount_normalize(raw_path, sc->cwd + top, top ? sc->real : mt->chroot_prefix, sc->virt, sizeof(sc->virt));
  return nr < 0 ? (int)nr : 1;
}

#define PATH_LETTERS_LIE 1u /* `..` after a name: where it leads depends on what the name is */
#define PATH_WANTS_DIR   2u /* ends in `/`, `/.` or `/..`: only a directory is there */
#define PATH_ENDS_IN_DOT 4u /* the last component is no name */
#define PATH_NAMES_STORE 8u /* has a component called .ayana */

static uint32_t path_shape(const char *p) {
  uint32_t shape = 0u;
  int named = 0;
  for (;;) {
    while (*p == '/') p++;
    const char *c = p;
    while (*p && *p != '/') p++;
    size_t n = (size_t)(p - c);
    if (n == 0u) return shape;
    int dots = (c[0] != '.' || n > 2u) ? 0 : (n == 1u ? 1 : (c[1] == '.' ? 2 : 0));
    if (dots == 2 && named) shape |= PATH_LETTERS_LIE;
    if (dots == 0) named = 1;
    if (n == 6u && ayana_strncmp(c, ".ayana", 6u) == 0) shape |= PATH_NAMES_STORE;
    shape &= ~(PATH_WANTS_DIR | PATH_ENDS_IN_DOT);
    if (dots != 0) shape |= PATH_WANTS_DIR | PATH_ENDS_IN_DOT;
    else if (*p == '/') shape |= PATH_WANTS_DIR;
  }
}

/* May the kernel resolve paths of the root by itself? */
static int kernel_can_walk(const struct ayana_mount_table *mt, const struct ayana_mount_syscalls *nrs) {
  return mt->root_fd >= 0 && nrs->nr_openat2 > 0 && !mt->has_runtime_mounts &&
         mt->chroot_prefix[1] == '\0';
}

/* The path as the kernel gets it, from the root of the container. After place_by_name. */
static const char *path_from_root(const char *raw_path, uint32_t shape, struct ayana_mount_scratch *sc) {
  const char *rel = sc->virt;
  if ((shape & (PATH_LETTERS_LIE | PATH_WANTS_DIR)) != 0u) {
    rel = raw_path;
    if (raw_path[0] != '/') {
      size_t cl = ayana_strlen(sc->cwd), rl = ayana_strlen(raw_path);
      if (cl + rl + 2u > sizeof(sc->cwd)) return NULL;
      sc->cwd[cl] = '/';
      ayana_memcpy(sc->cwd + cl + 1u, raw_path, rl + 1u);
      rel = sc->cwd;
    }
  }
  while (*rel == '/') rel++;
  return *rel ? rel : ".";
}

static long open_in_root(const struct ayana_mount_table *mt, const char *rel, uint64_t flags, uint64_t mode,
                         uint64_t resolve, ayana_gate_fn gate, const struct ayana_mount_syscalls *nrs) {
  struct ayana_open_how how;
  how.flags = flags;
  how.mode = ((flags & O_CREAT_V) != 0ULL || (flags & O_TMPFILE_V) == O_TMPFILE_V) ? (mode & 07777ULL) : 0ULL;
  how.resolve = AYANA_RESOLVE_IN_ROOT | resolve;
  return gate(nrs->nr_openat2, (long)mt->root_fd, (long)(uintptr_t)rel, (long)(uintptr_t)&how, (long)sizeof(how), 0, 0);
}

/* An answer of the kernel that says nothing about the path as the container has it: the way leads
 * into a mount (EACCES: its mount point is closed; ENOENT, where mount points are not closed), or
 * the kernel does not do it. */
static int not_for_kernel(const struct ayana_mount_table *mt, long r) {
  return r == -E_ACCES || (r == -E_NOENT && !mt->points_closed) || r == -E_XDEV || r == -E_AGAIN || r == -E_NOSYS;
}

long ayana_mount_open_in_root(const struct ayana_mount_table *mt, long dirfd, const char *raw_path,
                              uint64_t flags, uint64_t mode, struct ayana_mount_scratch *sc,
                              ayana_gate_fn gate, const struct ayana_mount_syscalls *nrs) {
  if (!kernel_can_walk(mt, nrs)) return -E_AGAIN;
  uint32_t shape = path_shape(raw_path);
  if ((shape & PATH_NAMES_STORE) != 0u) return -E_AGAIN;
  int rc = place_by_name(mt, dirfd, raw_path, sc, gate, nrs);
  if (rc < 0) return rc;
  struct ayana_mount_match m;
  rc = ayana_mount_resolve_abs(mt, sc->virt, sc->real, sizeof(sc->real), &m);
  if (rc < 0) return rc;
  if (!m.is_root) return -E_AGAIN;
  const uint64_t changes = O_WRONLY_V | O_RDWR_V | O_CREAT_V | O_TRUNC_V;
  if ((m.flags & AYANA_MNT_F_RDONLY) != 0u && (flags & changes) != 0ULL) return -E_AGAIN; /* judged once found */
  const char *rel = path_from_root(raw_path, shape, sc);
  if (!rel) return -E_NAMETOOLONG;
  long fd = open_in_root(mt, rel, flags, mode, 0ULL, gate, nrs);
  /* EINVAL: openat2 refuses flags that openat passes over. */
  return (not_for_kernel(mt, fd) || fd == -E_INVAL) ? -E_AGAIN : fd;
}

/* The path of what `rel` leads to, as the kernel has it, in sc->real. */
static long real_path_in_root(const struct ayana_mount_table *mt, const char *rel, uint64_t flags,
                              struct ayana_mount_scratch *sc, ayana_gate_fn gate,
                              const struct ayana_mount_syscalls *nrs) {
  long fd = open_in_root(mt, rel, O_PATH_V | O_CLOEXEC_V | flags, 0ULL, 0ULL, gate, nrs);
  if (fd < 0) return not_for_kernel(mt, fd) ? -E_AGAIN : fd;
  char fdp[32];
  fmt_proc_self_fd(fd, fdp);
  long n = gate(nrs->nr_readlinkat, AT_FDCWD_V, (long)(uintptr_t)fdp, (long)(uintptr_t)sc->real,
                (long)(sizeof(sc->real) - 1u), 0, 0);
  gate(nrs->nr_close, fd, 0, 0, 0, 0, 0);
  if (n <= 0) return -E_NOENT;
  sc->real[n] = '\0';
  return n;
}

/* sc->real = the path of a directory whose name has no link in it, below the root. */
static long real_path_by_letters(const struct ayana_mount_table *mt, const char *rel, struct ayana_mount_scratch *sc) {
  size_t n = ayana_strlen(mt->root_real), l = ayana_strlen(rel);
  if (n + l + 2u > sizeof(sc->real)) return -E_NAMETOOLONG;
  ayana_memcpy(sc->real, mt->root_real, n);
  sc->real[n++] = '/';
  ayana_memcpy(sc->real + n, rel, l + 1u);
  return (long)(n + l);
}

/* Lets the kernel find the place: 1 with sc->real, -E_AGAIN when it cannot, or the error of the path. */
static long locate_by_kernel(const struct ayana_mount_table *mt, const char *raw_path, uint32_t shape,
                             enum ayana_path_end end, struct ayana_mount_scratch *sc, ayana_gate_fn gate,
                             const struct ayana_mount_syscalls *nrs) {
  const char *rel = path_from_root(raw_path, shape, sc);
  if (!rel) return -E_NAMETOOLONG;
  if (end == AYANA_PATH_FOLLOW) {
    long r = real_path_in_root(mt, rel, 0ULL, sc, gate, nrs);
    if (r > 0) return 1;
    if (r != -E_NOENT || (shape & PATH_ENDS_IN_DOT) != 0u) return r;
  }

  /* The directory it is in, and its name there. */
  size_t len = ayana_strlen(rel);
  while (len > 0u && rel[len - 1u] == '/') len--;
  ayana_memmove(sc->cwd, rel, len); /* rel is part of a buffer of the same size */
  sc->cwd[len] = '\0';
  size_t at = len;
  while (at > 0u && sc->cwd[at - 1u] != '/') at--;
  const char *name = sc->cwd + at;
  len -= at;
  while (at > 0u && sc->cwd[at - 1u] == '/') sc->cwd[--at] = '\0';

  int by_letters = (at == 0u);
  if (!by_letters && (shape & (PATH_LETTERS_LIE | PATH_WANTS_DIR)) == 0u) {
    const char *c = raw_path;
    while (*c && *c != '/') c++;
    by_letters = (*c == '\0'); /* a name in the current directory, whose path is known */
    if (!by_letters) {
      long fd = open_in_root(mt, sc->cwd, O_PATH_V | O_CLOEXEC_V | O_DIRECTORY_V, 0ULL,
                             AYANA_RESOLVE_NO_SYMLINKS, gate, nrs);
      if (fd >= 0) {
        gate(nrs->nr_close, fd, 0, 0, 0, 0, 0);
        by_letters = 1;
      } else if (fd == -E_NOENT || fd == -E_NOTDIR) {
        return fd; /* no link on the way, so no mount either */
      }
    }
  }
  long n;
  if (at == 0u) {
    n = (long)ayana_strlen(mt->root_real);
    ayana_memcpy(sc->real, mt->root_real, (size_t)n + 1u);
  } else {
    n = by_letters ? real_path_by_letters(mt, sc->cwd, sc)
                   : real_path_in_root(mt, sc->cwd, O_DIRECTORY_V, sc, gate, nrs);
  }
  if (n < 0) return n;
  if ((size_t)n + len + 2u > sizeof(sc->real)) return -E_NAMETOOLONG;
  sc->real[n++] = '/';
  ayana_memcpy(sc->real + n, name, len + 1u);
  /* A link that leads nowhere yet: what is made through it is made at its target. */
  if (end == AYANA_PATH_FOLLOW &&
      gate(nrs->nr_readlinkat, AT_FDCWD_V, (long)(uintptr_t)sc->real, (long)(uintptr_t)sc->cwd, 1, 0, 0) > 0) {
    return -E_AGAIN;
  }
  return 1;
}

/* A mount point, or a directory on the way to one, is no link. */
static int holds_mount(const struct ayana_mount_table *mt, const char *virt, uint32_t len) {
  uint32_t g;
  int found;
  do {
    g = read_begin(mt);
    found = 0;
    for (uint32_t i = 0u; i < rows_end(mt) && !found; i++) {
      const char *p = mt->rows[i].vprefix;
      found = mt->rows[i].active && ayana_strncmp(p, virt, len) == 0 && (p[len] == '\0' || p[len] == '/');
    }
  } while (read_again(mt, g));
  return found;
}

/* Is the next component of what is left `..`? */
static int goes_up_next(const char *rest) {
  while (*rest == '/' || (rest[0] == '.' && (rest[1] == '/' || rest[1] == '\0'))) rest++;
  return rest[0] == '.' && rest[1] == '.' && (rest[2] == '/' || rest[2] == '\0');
}

/* Finds the place component by component, with the mounts and the links as the container has them.
 * After place_by_name. Below what is not a directory of the container (/proc, /sys) the links are
 * those of the kernel, which follows them itself. */
static long locate_by_steps(const struct ayana_mount_table *mt, const char *raw_path, enum ayana_path_end end,
                            struct ayana_mount_scratch *sc, ayana_gate_fn gate,
                            const struct ayana_mount_syscalls *nrs) {
  char *virt = sc->virt;
  const uint32_t cap = sizeof(sc->virt), rcap = sizeof(sc->cwd);
  uint32_t pos = 0u, hops = 0u;
  uint32_t apart = nowhere_top(sc->cwd);
  char cut = sc->cwd[apart];
  sc->cwd[apart] = '\0';
  long n = append_norm_components(apart ? sc->cwd : mt->chroot_prefix, virt, cap, &pos, 1u);
  sc->cwd[apart] = cut;
  if (n < 0) return n;
  uint32_t top = pos;
  if (raw_path[0] != '/' && (n = append_norm_components(sc->cwd + apart, virt, cap, &pos, top)) < 0) return n;

  /* What is left to go is kept at the end of sc->cwd; the target of a link goes before it. */
  size_t rl = ayana_strlen(raw_path) + 1u;
  if (rl > rcap) return -E_NAMETOOLONG;
  char *rest = sc->cwd + rcap - rl;
  ayana_memcpy(rest, raw_path, rl);
  for (;;) {
    while (*rest == '/') rest++;
    if (!*rest) return 1;
    const char *c = rest;
    while (*rest && *rest != '/') rest++;
    uint32_t len = (uint32_t)(rest - c);
    const char *more = rest;
    while (*more == '/') more++;
    int name_only = (!*more && end == AYANA_PATH_PARENT);
    if (!name_only && len == 1u && c[0] == '.') continue;
    if (!name_only && len == 2u && c[0] == '.' && c[1] == '.') {
      while (pos > top && virt[pos - 1u] != '/') pos--;
      if (pos > top) pos--;
      virt[pos] = '\0';
      continue;
    }
    const uint32_t before = pos;
    if (pos + len + 2u > cap) return -E_NAMETOOLONG;
    if (virt[pos - 1u] != '/') virt[pos++] = '/';
    ayana_memcpy(virt + pos, c, len);
    pos += len;
    virt[pos] = '\0';
    if (name_only || (end == AYANA_PATH_NOFOLLOW && !*rest)) return 1;

    struct ayana_mount_match m;
    int rc = ayana_mount_resolve_abs(mt, virt, sc->real, sizeof(sc->real), &m);
    if (rc < 0) return rc;
    int up = goes_up_next(rest);
    if ((m.kind != AYANA_MNT_DIR && !up) || holds_mount(mt, virt, pos)) continue;
    n = gate(nrs->nr_readlinkat, AT_FDCWD_V, (long)(uintptr_t)sc->real, (long)(uintptr_t)sc->real,
             (long)(sizeof(sc->real) - 1u), 0, 0);
    if (n == -E_INVAL && up) { /* no link; `..` of what is no directory leads nowhere */
      size_t e = ayana_strlen(sc->real);
      if (e + 3u > sizeof(sc->real)) return -E_NAMETOOLONG;
      ayana_memcpy(sc->real + e, "/.", 3u);
      n = gate(nrs->nr_readlinkat, AT_FDCWD_V, (long)(uintptr_t)sc->real, (long)(uintptr_t)sc->real,
               (long)(sizeof(sc->real) - 1u), 0, 0);
    }
    if (n == -E_INVAL) continue;
    if (n <= 0) {
      if (*more && n < 0) return n;
      continue; /* the last one may be missing: the call itself says so, or makes it */
    }
    if (++hops > 40u) return -E_LOOP;
    if (n >= (long)(sizeof(sc->real) - 1u)) return -E_NAMETOOLONG;
    if (m.kind != AYANA_MNT_DIR && sc->real[0] == '/') {
      sc->real[n] = '\0';
      size_t room = (size_t)(rest - sc->cwd);
      n = ayana_mount_unmap_real(mt, sc->real, (uint32_t)n, sc->cwd, (uint32_t)room);
      if (n < 0) return n;
      ayana_memmove(rest - n, sc->cwd, (size_t)n);
    } else {
      if ((size_t)n > (size_t)(rest - sc->cwd)) return -E_NAMETOOLONG;
      ayana_memcpy(rest - n, sc->real, (size_t)n);
    }
    rest -= n;
    if (*rest == '/' && apart != 0u) {
      pos = apart = 0u;
      if ((n = append_norm_components(mt->chroot_prefix, virt, cap, &pos, 1u)) < 0) return n;
      top = pos;
    }
    pos = (*rest == '/') ? top : before;
    virt[pos] = '\0';
  }
}

int ayana_mount_locate(const struct ayana_mount_table *mt, long dirfd, const char *raw_path, enum ayana_path_end end,
                       struct ayana_mount_scratch *sc, struct ayana_mount_match *m,
                       ayana_gate_fn gate, const struct ayana_mount_syscalls *nrs) {
  if (!mt || !mt->active_ns) return 0;
  if (!raw_path || !sc || !m || !gate || !nrs) return -E_INVAL;
  const uint32_t shape = path_shape(raw_path);
  if (end == AYANA_PATH_NOFOLLOW && (shape & PATH_WANTS_DIR) != 0u) end = AYANA_PATH_FOLLOW;
  int rc = place_by_name(mt, dirfd, raw_path, sc, gate, nrs);
  if (rc < 0) return rc;
  const int apart = nowhere_top(sc->cwd) != 0u;
  rc = ayana_mount_resolve_abs(mt, sc->virt, sc->real, sizeof(sc->real), m);
  if (rc < 0) return rc;

  if ((shape & PATH_LETTERS_LIE) != 0u || mt->has_runtime_mounts || m->kind == AYANA_MNT_DIR) {
    long r = -E_AGAIN;
    if (m->is_root && (shape & PATH_NAMES_STORE) == 0u && kernel_can_walk(mt, nrs)) {
      r = locate_by_kernel(mt, raw_path, shape, end, sc, gate, nrs);
      if (r > 0) r = ayana_mount_unmap_real(mt, sc->real, (uint32_t)ayana_strlen(sc->real), sc->virt, sizeof(sc->virt));
      else if (r == -E_AGAIN && (rc = place_by_name(mt, dirfd, raw_path, sc, gate, nrs)) < 0) return rc;
    }
    if (r == -E_AGAIN) r = locate_by_steps(mt, raw_path, end, sc, gate, nrs);
    if (r < 0) return (int)r;
    /* From the table, not from the kernel: a path that ends at a mount point is what is mounted there. */
    rc = ayana_mount_resolve_abs(mt, sc->virt, sc->real, sizeof(sc->real), m);
    if (rc < 0) return rc;
  }

  /* Ayana's own folder is not there for programs. The one way into it: the link that stands for a
   * hard link leads to the file itself. */
  if (ayana_strncmp(sc->virt, "/.ayana", 7u) == 0 && (sc->virt[7] == '\0' || sc->virt[7] == '/') &&
      !(apart && (shape & PATH_NAMES_STORE) == 0u && nowhere_top(sc->virt) != 0u)) {
    if ((shape & PATH_NAMES_STORE) != 0u || ayana_strncmp(sc->virt + 7, "/hl/", 4u) != 0) return -E_NOENT;
    const char *id = sc->virt + 11;
    while (*id && *id != '/') id++;
    if (*id || id == sc->virt + 11) return -E_NOENT;
  }
  /* /proc has other names for the directories of the container. */
  if ((shape & PATH_NAMES_STORE) != 0u && ayana_strncmp(sc->virt, "/proc/", 6u) == 0) return -E_NOENT;

  size_t n = ayana_strlen(sc->real);
  if ((shape & PATH_WANTS_DIR) != 0u && sc->real[n - 1u] != '/' &&
      !(end == AYANA_PATH_PARENT && (shape & PATH_ENDS_IN_DOT) != 0u)) {
    if (n + 2u > sizeof(sc->real)) return -E_NAMETOOLONG;
    sc->real[n] = '/';
    sc->real[n + 1u] = '\0';
  }
  return 1;
}

enum ayana_path_end ayana_mount_open_end(uint64_t flags) {
  return ((flags & O_NOFOLLOW_V) != 0ULL || (flags & (O_CREAT_V | O_EXCL_V)) == (O_CREAT_V | O_EXCL_V))
             ? AYANA_PATH_NOFOLLOW
             : AYANA_PATH_FOLLOW;
}

long ayana_mount_open(const struct ayana_mount_table *mt,
                      long dirfd,
                      const char *raw_path,
                      uint64_t flags,
                      uint64_t mode,
                      struct ayana_mount_scratch *sc,
                      ayana_gate_fn gate,
                      const struct ayana_mount_syscalls *nrs) {
  long dfd = (long)(int32_t)dirfd;
  if (!mt || !mt->active_ns) {
    return gate(nrs->nr_openat, dfd, (long)(uintptr_t)raw_path, (long)flags, (long)mode, 0, 0);
  }
  if (!sc) return -E_NOMEM;
  if ((flags & O_PATH_V) == 0ULL) {
    long fd = ayana_mount_open_in_root(mt, dfd, raw_path, flags, mode, sc, gate, nrs);
    if (fd != -E_AGAIN) return fd;
  }
  struct ayana_mount_match m;
  int rc = ayana_mount_locate(mt, dfd, raw_path, ayana_mount_open_end(flags), sc, &m, gate, nrs);
  if (rc < 0) return rc;
  if ((m.flags & AYANA_MNT_F_RDONLY) != 0u &&
      (flags & (O_WRONLY_V | O_RDWR_V | O_CREAT_V | O_TRUNC_V)) != 0ULL) {
    return -E_ROFS;
  }
  return gate(nrs->nr_openat, AT_FDCWD_V, (long)(uintptr_t)sc->real, (long)flags, (long)mode, 0, 0);
}
