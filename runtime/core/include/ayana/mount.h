/*
 * Mount namespace table and path resolution (execution-model 3.1, 4.6).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#ifndef AYANA_MOUNT_H
#define AYANA_MOUNT_H

#include <stddef.h>
#include <stdint.h>
#include "ayana/brk.h"

#define AYANA_MAX_MOUNTS         128u
#define AYANA_MOUNT_VPREFIX_MAX  128u
#define AYANA_MOUNT_CWD_MAX      256u
#define AYANA_MOUNT_RPATH_MAX    512u
#define AYANA_PATH_MAX           1024u

enum ayana_mount_kind {
  AYANA_MNT_DIR         = 1, /* directory in app storage (RESOLVE_IN_ROOT / BENEATH) */
  AYANA_MNT_PASSTHROUGH = 2, /* real Android path (/proc, /sys, /dev, /storage, ...) */
  AYANA_MNT_GENERATED   = 3, /* keeper-served generated tree */
};

#define AYANA_MNT_F_RDONLY         (1u << 0)
#define AYANA_MNT_F_SHARED_STORAGE (1u << 2) /* /sdcard vfat-like semantics (3.1) */
#define AYANA_MNT_F_RUNTIME        (1u << 3) /* added at run time via mount() (4.6) */

#define AYANA_MNT_F_HIDDEN         (1u << 4) /* something mounted later covers it */
#define AYANA_MNT_F_NOSUID         (1u << 5)
#define AYANA_MNT_F_NODEV          (1u << 6)
#define AYANA_MNT_F_NOEXEC         (1u << 7)
#define AYANA_MNT_F_NO_ALL         (AYANA_MNT_F_NOSUID | AYANA_MNT_F_NODEV | AYANA_MNT_F_NOEXEC)
#define AYANA_MNT_F_SETTABLE       (AYANA_MNT_F_RDONLY | AYANA_MNT_F_NOSUID | AYANA_MNT_F_NODEV | AYANA_MNT_F_NOEXEC)
/* What file system programs see there. */
#define AYANA_MNT_FS(n)            ((uint32_t)(n) << 8)
#define AYANA_MNT_FS_MASK          AYANA_MNT_FS(0xffu)
enum ayana_mount_fs {
  AYANA_FS_ROOT = 0, AYANA_FS_ANDROID, AYANA_FS_PROC, AYANA_FS_SYSFS, AYANA_FS_DEV,
  AYANA_FS_DEVPTS, AYANA_FS_TMPFS, AYANA_FS_CGROUP2, AYANA_FS_KINDS
};

/* The directories of Android a container has under the same name: X(path, flags). In the root of
 * the container each is an empty directory without rights. The kernel, which resolves paths there,
 * gives EACCES where one leads into such a mount, and never a wrong file (4.6). The keeper makes
 * them so when it starts, and says in the shared state whether all of them are. */
#define AYANA_ANDROID_MOUNTS(X) \
  X("/proc", AYANA_MNT_FS(AYANA_FS_PROC) | AYANA_MNT_F_NO_ALL) \
  X("/sys", AYANA_MNT_FS(AYANA_FS_SYSFS) | AYANA_MNT_F_NO_ALL) \
  X("/dev", AYANA_MNT_FS(AYANA_FS_DEV)) \
  X("/system", AYANA_MNT_FS(AYANA_FS_ANDROID)) X("/apex", AYANA_MNT_FS(AYANA_FS_ANDROID)) \
  X("/vendor", AYANA_MNT_FS(AYANA_FS_ANDROID)) X("/linkerconfig", AYANA_MNT_FS(AYANA_FS_ANDROID)) \
  X("/system_ext", AYANA_MNT_FS(AYANA_FS_ANDROID)) X("/product", AYANA_MNT_FS(AYANA_FS_ANDROID)) \
  X("/odm", AYANA_MNT_FS(AYANA_FS_ANDROID)) \
  X("/storage", AYANA_MNT_FS(AYANA_FS_ANDROID) | AYANA_MNT_F_SHARED_STORAGE) \
  X("/sdcard", AYANA_MNT_FS(AYANA_FS_ANDROID) | AYANA_MNT_F_SHARED_STORAGE)

#define AYANA_SHM_DIR    "/.ayana/shm"    /* behind /dev/shm, which Android does not have */
#define AYANA_CGROUP_DIR "/.ayana/cgroup" /* hierarchy of the emulated cgroup v2, made by the keeper (4.9) */
#define AYANA_TMPFS_DIR  "/.ayana/tmpfs"  /* a directory for each tmpfs, named by the id of its mount */
/* More of them, in directories below the root: X(path, directory, flags). */
#define AYANA_OWN_MOUNTS(X) \
  X("/dev/shm", AYANA_SHM_DIR, AYANA_MNT_FS(AYANA_FS_TMPFS) | AYANA_MNT_F_NOSUID | AYANA_MNT_F_NODEV) \
  X("/sys/fs/cgroup", AYANA_CGROUP_DIR, AYANA_MNT_FS(AYANA_FS_CGROUP2) | AYANA_MNT_F_NO_ALL)

struct ayana_mount_row {
  uint32_t active;
  uint32_t kind;
  uint32_t flags;
  int32_t  dir_fd;
  uint32_t ns_pid; /* the process namespace a proc shows; 0: the container's own */
  char     vprefix[AYANA_MOUNT_VPREFIX_MAX];
  char     real_path[AYANA_MOUNT_RPATH_MAX];
};

/* Compact match descriptor returned by path resolution (20 bytes, stack-friendly). */
struct ayana_mount_match {
  uint32_t kind;
  uint32_t flags;
  int32_t  dir_fd;
  uint32_t is_root;
  uint32_t ns_pid; /* as in the row */
};

/* Caller-provided scratch buffer (allocated in per-thread arena) so full
 * 1024-byte paths never bloat runtime stack frames past 512 B. */
struct ayana_mount_scratch {
  char cwd[AYANA_PATH_MAX];
  char virt[AYANA_PATH_MAX];
  char real[AYANA_PATH_MAX];
  char tmp[AYANA_PATH_MAX];
};

struct ayana_mount_table {
  uint32_t lock;
  uint32_t gen;      /* odd while the rows are being changed; readers look twice */
  uint32_t rows_end; /* no row in use from here on, and nothing in them */
  uint32_t active_ns;
  uint32_t has_runtime_mounts;
  int32_t  root_fd;
  /* Processes have other numbers in the container than for the kernel, and others again in a process
   * namespace `ns`: the other one of `pid`, or 0 when it has none. NULL: all are the same. */
  uint32_t (*pid_map)(const struct ayana_mount_table *mt, uint32_t ns, uint32_t pid, int to_real);
  uint32_t points_closed; /* the mount points in the root are closed: only a missing file is ENOENT */
  char     root_real[AYANA_MOUNT_RPATH_MAX];
  char     root_kreal[AYANA_MOUNT_RPATH_MAX];
  char     chroot_prefix[AYANA_MOUNT_VPREFIX_MAX];
  char     cwd_virt[AYANA_MOUNT_CWD_MAX]; /* where chdir went to; "" when not known */
  struct ayana_mount_row rows[AYANA_MAX_MOUNTS];
};

struct ayana_mount_syscalls {
  long nr_openat;
  long nr_openat2;
  long nr_readlinkat;
  long nr_getcwd;
  long nr_close;
};

struct ayana_open_how {
  uint64_t flags;
  uint64_t mode;
  uint64_t resolve;
};

#define AYANA_RESOLVE_NO_XDEV     0x01ULL
#define AYANA_RESOLVE_NO_MAGICLNK 0x02ULL
#define AYANA_RESOLVE_NO_SYMLINKS 0x04ULL
#define AYANA_RESOLVE_BENEATH     0x08ULL
#define AYANA_RESOLVE_IN_ROOT     0x10ULL

void ayana_mount_init(struct ayana_mount_table *mt,
                      const char *root_real,
                      const char *root_kreal,
                      int32_t root_fd);

void ayana_mount_post_fork(struct ayana_mount_table *mt);

long ayana_mount_add(struct ayana_mount_table *mt,
                     const char *vprefix,
                     const char *real_path,
                     uint32_t kind,
                     uint32_t flags,
                     int32_t dir_fd);

long ayana_mount_remount(struct ayana_mount_table *mt, const char *vprefix, uint32_t rdonly);
long ayana_mount_remove(struct ayana_mount_table *mt, const char *vprefix);
long ayana_mount_remove_ex(struct ayana_mount_table *mt, const char *vprefix,
                           int32_t *out_dir_fd);

/* Puts other rows in place of all there are: begin, a row for each mount (a path that begins with
 * `@` is below the root), end. With no rows at all it is again what every container starts with.
 * Others wait meanwhile: only reading memory in between. */
void ayana_mount_load_begin(struct ayana_mount_table *mt);
void ayana_mount_load_row(struct ayana_mount_table *mt, const char *vprefix, const char *path,
                          uint32_t kind, uint32_t flags, uint32_t ns_pid);
void ayana_mount_load_end(struct ayana_mount_table *mt, int any);

/* The path of `real` for such a row: `@` in place of the root. Negative when it is too long. */
long ayana_mount_stored_path(const struct ayana_mount_table *mt, const char *real, char *out, uint32_t cap);

/* For a file of a proc that was mounted in another place: its usual name, in sc->virt. */
void ayana_mount_kernel_name(const struct ayana_mount_table *mt, struct ayana_mount_scratch *sc);

/* chdir has gone to `virt`; NULL: to a place without a known path. */
void ayana_mount_entered(struct ayana_mount_table *mt, const char *virt);

/* The current directory as the process has it, in sc->cwd. Returns its length. */
long ayana_mount_getcwd(const struct ayana_mount_table *mt, struct ayana_mount_scratch *sc, ayana_gate_fn gate,
                        const struct ayana_mount_syscalls *nrs);

int  ayana_mount_is_mountpoint(const struct ayana_mount_table *mt, const char *norm_vpath);

long ayana_mount_normalize(const char *raw_path,
                           const char *cwd,
                           const char *chroot_prefix,
                           char *out,
                           uint32_t out_cap);

int  ayana_mount_resolve_abs(const struct ayana_mount_table *mt,
                             const char *norm_vpath,
                             char *out_real,
                             uint32_t out_cap,
                             struct ayana_mount_match *out_match);

/* The decimal number `name` consists of; 0 for any other name. */
uint32_t ayana_mount_pid_name(const char *name, uint32_t len);

long ayana_mount_unmap_real(const struct ayana_mount_table *mt,
                            const char *real_path,
                            uint32_t real_len,
                            char *out_virt,
                            uint32_t out_cap);

/* The process namespace that is seen in /proc by who has it open. */
uint32_t ayana_mount_proc_ns(const struct ayana_mount_table *mt);

/* What a call wants of the last component of a path. */
enum ayana_path_end {
  AYANA_PATH_FOLLOW   = 0, /* what a link there leads to */
  AYANA_PATH_NOFOLLOW = 1, /* the link itself, unless the path ends in `/` */
  AYANA_PATH_PARENT   = 2, /* the name in its directory: to make, remove or rename it */
};

/* Finds what (dirfd, raw_path) names in the container, with its links and mounts: sc->virt is the
 * path there without links, `.` and `..`, sc->real the same place for the kernel, *m its mount.
 * raw_path may be sc->tmp, which is left as it is. The last component may be missing. A path that
 * only a directory can have (`x/`) keeps that in sc->real. Ayana's own folder is -ENOENT.
 * Returns 1, 0 when the table is not in use, or a negative errno. */
int  ayana_mount_locate(const struct ayana_mount_table *mt,
                        long dirfd,
                        const char *raw_path,
                        enum ayana_path_end end,
                        struct ayana_mount_scratch *sc,
                        struct ayana_mount_match *m,
                        ayana_gate_fn gate,
                        const struct ayana_mount_syscalls *nrs);

/* Opens it with the one call of the kernel that resolves inside a root directory (4.6). -EAGAIN:
 * only ayana_mount_locate can tell. With O_PATH the result may be a closed mount point itself (a
 * directory of mode 0). Leaves the place the letters of the path name in sc->virt. */
long ayana_mount_open_in_root(const struct ayana_mount_table *mt,
                              long dirfd,
                              const char *raw_path,
                              uint64_t flags,
                              uint64_t mode,
                              struct ayana_mount_scratch *sc,
                              ayana_gate_fn gate,
                              const struct ayana_mount_syscalls *nrs);

/* What open(2) with these flags wants of the last component. */
enum ayana_path_end ayana_mount_open_end(uint64_t flags);

long ayana_mount_open(const struct ayana_mount_table *mt,
                      long dirfd,
                      const char *raw_path,
                      uint64_t flags,
                      uint64_t mode,
                      struct ayana_mount_scratch *sc,
                      ayana_gate_fn gate,
                      const struct ayana_mount_syscalls *nrs);

#endif /* AYANA_MOUNT_H */
