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

static inline void mnt_lock(struct ayana_mount_table *mt) {
  while (__atomic_exchange_n(&mt->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void mnt_unlock(struct ayana_mount_table *mt) {
  __atomic_store_n(&mt->lock, 0u, __ATOMIC_RELEASE);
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

/* Fixed mount of a directory below the container root. The path is completed
 * inside the row to avoid a 512 B stack buffer. */
static uint32_t rows_end(const struct ayana_mount_table *mt) {
  return __atomic_load_n(&mt->rows_end, __ATOMIC_ACQUIRE);
}

static void add_rootfs_dir(struct ayana_mount_table *mt, const char *vprefix, const char *dir) {
  size_t rl = ayana_strlen(mt->root_real), dl = ayana_strlen(dir) + 1u;
  if (rl + dl > AYANA_MOUNT_RPATH_MAX ||
      ayana_mount_add(mt, vprefix, mt->root_real, AYANA_MNT_DIR, 0u, -1) != 0) {
    return;
  }
  for (uint32_t i = 0; i < rows_end(mt); i++) {
    if (mt->rows[i].active && ayana_strcmp(mt->rows[i].vprefix, vprefix) == 0) {
      ayana_memcpy(mt->rows[i].real_path + rl, dir, dl);
      return;
    }
  }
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

  /* Default container mount layout (execution-model 3.1, 4.6). */
  ayana_mount_add(mt, "/", mt->root_real, AYANA_MNT_DIR, 0u, root_fd);
#define ADD_ANDROID(path, flags) ayana_mount_add(mt, path, path, AYANA_MNT_PASSTHROUGH, flags, -1);
  AYANA_ANDROID_MOUNTS(ADD_ANDROID)
#undef ADD_ANDROID
  /* For POSIX sem_open / shm_open (Python multiprocessing.Lock, glibc semaphores). */
  add_rootfs_dir(mt, "/dev/shm", AYANA_SHM_DIR);
  /* Hierarchy of the emulated cgroup v2, maintained by the keeper (4.9). */
  add_rootfs_dir(mt, "/sys/fs/cgroup", "/.ayana/cgroup");
  mt->has_runtime_mounts = 0u;
}

void ayana_mount_post_fork(struct ayana_mount_table *mt) {
  if (!mt) return;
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
  for (uint32_t i = 0; i < rows_end(mt); i++) {
    if (!mt->rows[i].active) continue;
    if (ayana_strcmp(mt->rows[i].vprefix, norm_vpath) == 0) return 1;
  }
  return 0;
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

/* Puts the number the other side knows into /proc/<pid> and /proc/<pid>/task/<pid>. */
static __attribute__((noinline))
long map_proc_pid(const struct ayana_mount_table *mt, char *path, uint32_t cap, int to_real) {
  uint32_t len = (uint32_t)ayana_strlen(path), at = 6u, e = 6u, pid = 0u, other = 0u;
  for (int round = 0; round < 2; round++, at = e = e + 6u) {
    while (path[e] && path[e] != '/') e++;
    uint32_t v = ayana_mount_pid_name(path + at, e - at);
    if (round == 0) {
      if (v == 0u || (other = mt->pid_map(mt, v, to_real)) == 0u || other == v) break;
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

static int resolve_row(const struct ayana_mount_table *mt, const char *norm_vpath, char *out_real, uint32_t out_cap,
                       struct ayana_mount_match *out_match);

int ayana_mount_resolve_abs(const struct ayana_mount_table *mt, const char *norm_vpath, char *out_real,
                            uint32_t out_cap, struct ayana_mount_match *out_match) {
  int r = resolve_row(mt, norm_vpath, out_real, out_cap, out_match);
  if (r > 0 && mt->pid_map && ayana_strncmp(out_real, "/proc/", 6u) == 0) {
    long n = map_proc_pid(mt, out_real, out_cap, 1);
    if (n < 0) return (int)n;
  }
  return r;
}

static int resolve_row(const struct ayana_mount_table *mt, const char *norm_vpath, char *out_real, uint32_t out_cap,
                       struct ayana_mount_match *out_match) {
  if (!mt || !mt->active_ns) return 0;
  if (!norm_vpath || norm_vpath[0] != '/' || !out_real || out_cap < 2u) return -E_INVAL;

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

static long try_strip_prefix(const char *real_path, uint32_t real_len,
                             const char *real_prefix, const char *virt_prefix,
                             char *out_virt, uint32_t out_cap) {
  size_t rplen = ayana_strlen(real_prefix);
  if (rplen == 0u || real_len < rplen) return -1;
  if (rplen == 1u && real_prefix[0] == '/') return -1;
  if (ayana_memcmp(real_path, real_prefix, rplen) != 0) return -1;
  if (real_len > rplen && real_path[rplen] != '/') return -1;

  size_t vplen = ayana_strlen(virt_prefix);
  uint32_t tail_len = real_len - (uint32_t)rplen;
  const char *tail = real_path + rplen;

  if (vplen == 1u && virt_prefix[0] == '/') {
    if (tail_len == 0u) {
      if (out_cap < 2u) return -E_NAMETOOLONG;
      out_virt[0] = '/';
      out_virt[1] = '\0';
      return 1;
    }
    if (tail_len + 1u > out_cap) return -E_NAMETOOLONG;
    ayana_memcpy(out_virt, tail, tail_len);
    out_virt[tail_len] = '\0';
    return (long)tail_len;
  }

  if (vplen + tail_len + 1u > out_cap) return -E_NAMETOOLONG;
  ayana_memcpy(out_virt, virt_prefix, vplen);
  if (tail_len > 0u) ayana_memcpy(out_virt + vplen, tail, tail_len);
  out_virt[vplen + tail_len] = '\0';
  return (long)(vplen + tail_len);
}

long ayana_mount_unmap_real(const struct ayana_mount_table *mt,
                            const char *real_path,
                            uint32_t real_len,
                            char *out_virt,
                            uint32_t out_cap) {
  if (!real_path || !out_virt || out_cap < 2u) return -E_INVAL;
  if (!mt || !mt->active_ns) {
    if (real_len + 1u > out_cap) return -E_NAMETOOLONG;
    ayana_memcpy(out_virt, real_path, real_len);
    out_virt[real_len] = '\0';
    return (long)real_len;
  }

  int best = -1;
  size_t best_rlen = 0u;
  for (uint32_t i = 0; i < rows_end(mt); i++) {
    if (!mt->rows[i].active || mt->rows[i].kind != AYANA_MNT_DIR) continue;
    size_t rplen = ayana_strlen(mt->rows[i].real_path);
    if (rplen > best_rlen && real_len >= rplen &&
        ayana_memcmp(real_path, mt->rows[i].real_path, rplen) == 0 &&
        (real_len == rplen || real_path[rplen] == '/')) {
      best = (int)i;
      best_rlen = rplen;
    }
  }

  long res = -1;
  if (best >= 0) {
    res = try_strip_prefix(real_path, real_len, mt->rows[best].real_path,
                           mt->rows[best].vprefix, out_virt, out_cap);
  }
  if (res < 0 && mt->root_kreal[0] != '\0') {
    res = try_strip_prefix(real_path, real_len, mt->root_kreal, "/", out_virt, out_cap);
  }
  if (res < 0) {
    if (real_len + 1u > out_cap) return -E_NAMETOOLONG;
    ayana_memcpy(out_virt, real_path, real_len);
    out_virt[real_len] = '\0';
    res = (long)real_len;
    if (mt->pid_map && ayana_strncmp(out_virt, "/proc/", 6u) == 0 && (res = map_proc_pid(mt, out_virt, out_cap, 0)) < 0) {
      return res;
    }
  }

  if (mt->chroot_prefix[0] == '/' && mt->chroot_prefix[1] != '\0' && res > 0) {
    size_t clen = ayana_strlen(mt->chroot_prefix);
    if ((size_t)res >= clen && ayana_memcmp(out_virt, mt->chroot_prefix, clen) == 0 &&
        ((size_t)res == clen || out_virt[clen] == '/')) {
      if ((size_t)res == clen) {
        out_virt[0] = '/';
        out_virt[1] = '\0';
        return 1;
      }
      uint32_t rem = (uint32_t)((size_t)res - clen);
      ayana_memmove(out_virt, out_virt + clen, rem + 1u);
      return (long)rem;
    }
  }
  return res;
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
  return ayana_mount_unmap_real(mt, sc->real, (uint32_t)n, sc->cwd, sizeof(sc->cwd));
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
  long nr = ayana_mount_normalize(raw_path, sc->cwd, mt->chroot_prefix, sc->virt, sizeof(sc->virt));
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
  for (uint32_t i = 0u; i < rows_end(mt); i++) {
    const char *p = mt->rows[i].vprefix;
    if (mt->rows[i].active && ayana_strncmp(p, virt, len) == 0 && (p[len] == '\0' || p[len] == '/')) return 1;
  }
  return 0;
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
  long n = append_norm_components(mt->chroot_prefix, virt, cap, &pos, 1u);
  if (n < 0) return n;
  const uint32_t top = pos;
  if (raw_path[0] != '/' && (n = append_norm_components(sc->cwd, virt, cap, &pos, top)) < 0) return n;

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
  if (ayana_strncmp(sc->virt, "/.ayana", 7u) == 0 && (sc->virt[7] == '\0' || sc->virt[7] == '/')) {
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
