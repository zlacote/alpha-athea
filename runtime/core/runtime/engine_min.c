/*
 * Milestone 1, Step 3b engine implementation behind core/include/ayana/engine.h.
 *
 * Implements:
 *   - Platform-blocked syscall handling (census mask + ENOSYS fallbacks)
 *   - Virtual brk emulation (decision B25)
 *   - Virtual RLIMIT_NOFILE & reserved descriptor protection (B13, B23)
 *   - Runtime window protection on fixed/explicit memory operations (B22)
 *   - Guarded copy_from_user / copy_to_user EFAULT enforcement (C22)
 *   - Full signal virtualization (4.4, B4, B6, B24, F3, F5, F6)
 *   - Virtual no_new_privs, dumpable, and per-vfork shadow state (4.5, C21, C31)
 *   - Program seccomp-BPF filter installation & runtime evaluation (4.2, B9)
 *   - Continuity across execve / execveat with token fd & PT_INTERP (4.5, B10)
 *   - Mount namespace & path resolution (3.1, 4.6), reverse getcwd/readlinkat,
 *     Milestone 1 linkat copy fallback (replaced by hardlink store in Step 7),
 *     chroot, dynamic mount/umount2
 *   - User namespace (3.2): virtual uid/gid/groups/capabilities, user.ayana.meta
 *     xattr metadata, real disk mode >= 0600/0700, non-root DAC checks, virtual
 *     setuid/setgid + AT_SECURE on execve, mknodat device nodes
 *   - PID namespace (3.3): identity & translated PIDs, pid 1 subreaper,
 *     setpgid/getpgid/getsid/setsid, container-scoped kill(-1/0/-pgid)
 *   - Virtual UTS and Time namespaces (3.4) and virtual unshare()
 *   - Lock-depth invariant check before blocking syscalls (section 5)
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/brk.h"
#include "ayana/dispatch.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/uaccess.h"
#include "ayana/snapshot.h"
#include "ayana/cold.h"
#include "ayana/fd_policy.h"
#include "ayana/keeper_ipc.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/ns_user.h"
#include "ayana/ns_uts_time.h"
#include "ayana/prog_seccomp.h"
#include "ayana/shared_state.h"
#include "ayana/signals.h"
#include "ayana/token.h"
#include "ayana/vfd.h"
#include "ayana/util.h"

#define NR_SETXATTR       5
#define NR_LSETXATTR      6
#define NR_FSETXATTR      7
#define NR_GETXATTR       8
#define NR_LGETXATTR      9
#define NR_FGETXATTR      10
#define NR_GETCWD         17
#define NR_DUP            23
#define NR_DUP3           24
#define NR_FCNTL          25
#define NR_IOCTL          29
#define TIOCGPGRP_CMD     0x540fUL
#define TIOCSPGRP_CMD     0x5410UL
#define TIOCGSID_CMD      0x5429UL
#define NR_MKNODAT        33
#define NR_MKDIRAT        34
#define NR_UNLINKAT       35
#define NR_SYMLINKAT      36
#define NR_LINKAT         37
#define NR_RENAMEAT       38
#define NR_UMOUNT2        39
#define NR_MOUNT          40
#define NR_STATFS           43
#define NR_FSTATFS          44
#define NR_TRUNCATE         45
#define NR_FTRUNCATE        46
#define NR_READV            65
#define NR_WRITEV           66
#define NR_PWRITE64         68
#define NR_FACCESSAT      48
#define NR_CHDIR          49
#define NR_CHROOT         51
#define NR_FCHMOD         52
#define NR_FCHMODAT       53
#define NR_FCHOWNAT       54
#define NR_FCHOWN         55
#define NR_OPENAT         56
#define NR_CLOSE          57
#define NR_PIPE2          59
#define NR_GETDENTS64     61
#define NR_LSEEK          62
#define NR_READ           63
#define NR_WRITE          64
#define NR_PREAD64        67
#define NR_READLINKAT     78
#define NR_NEWFSTATAT     79
#define NR_FSTAT          80
#define NR_UTIMENSAT      88
#define NR_CAPGET         90
#define NR_CAPSET         91
#define NR_WAITID         95
#define NR_PPOLL          73
#define NR_UNSHARE        97
#define NR_EXIT           93
#define NR_EXIT_GROUP     94
#define NR_FUTEX          98
#define NR_SET_ROBUST     99
#define NR_GET_ROBUST     100
#define NR_CLOCK_SETTIME  112
#define NR_CLOCK_GETTIME  113
#define NR_NANOSLEEP      101
#define NR_CLOCK_NSLEEP   115
#define NR_KILL           129
#define NR_TKILL          130
#define NR_TGKILL         131
#define NR_SIGALTSTACK    132
#define NR_RT_SIGSUSPEND  133
#define NR_RT_SIGTIMEDWAIT 137
#define NR_RT_SIGACTION   134
#define NR_RT_SIGPROCMASK 135
#define NR_RT_SIGPENDING  136
#define NR_SETREGID       143
#define NR_SETGID         144
#define NR_SETREUID       145
#define NR_SETUID         146
#define NR_SETRESUID      147
#define NR_GETRESUID      148
#define NR_SETRESGID      149
#define NR_GETRESGID      150
#define NR_SETFSUID       151
#define NR_SETFSGID       152
#define NR_SETPGID        154
#define NR_GETPGID        155
#define NR_GETSID         156
#define NR_SETSID         157
#define NR_GETGROUPS      158
#define NR_SETGROUPS      159
#define NR_UNAME          160
#define NR_IOPRIO_SET            30
#define NR_IOPRIO_GET            31
#define NR_PTRACE                117
#define NR_SCHED_SETPARAM        118
#define NR_SCHED_SETSCHEDULER    119
#define NR_SCHED_GETSCHEDULER    120
#define NR_SCHED_GETPARAM        121
#define NR_SCHED_SETAFFINITY     122
#define NR_SCHED_GETAFFINITY     123
#define NR_SCHED_RR_GET_INTERVAL 127
#define NR_RT_SIGQUEUEINFO       138
#define NR_SETPRIORITY           140
#define NR_GETPRIORITY           141
#define NR_RT_TGSIGQUEUEINFO     240
#define NR_PROCESS_VM_READV      270
#define NR_PROCESS_VM_WRITEV     271
#define NR_INOTIFY_INIT1         26
#define NR_INOTIFY_ADD_WATCH     27
#define NR_INOTIFY_RM_WATCH      28
#define NR_SYSLOG                116
#define NR_ADD_KEY               217
#define NR_REQUEST_KEY           218
#define NR_KEYCTL                219
#define NR_MBIND                 235
#define NR_GET_MEMPOLICY         236
#define NR_SET_MEMPOLICY         237
#define NR_MIGRATE_PAGES         238
#define NR_MOVE_PAGES            239
#define NR_FANOTIFY_INIT         262
#define NR_FANOTIFY_MARK         263
#define NR_KCMP                  272
#define NR_SET_MEMPOLICY_HOME    450
#define NR_SCHED_SETATTR         274
#define NR_SCHED_GETATTR         275
#define NR_PIDFD_OPEN            434
#define NR_SETHOSTNAME    161
#define NR_SETDOMAINNAME  162
#define NR_GETRLIMIT      163
#define NR_SETRLIMIT      164
#define NR_PRCTL          167
#define NR_GETTIMEOFDAY   169
#define NR_GETPID         172
#define NR_GETPPID        173
#define NR_GETUID         174
#define NR_GETEUID        175
#define NR_GETGID         176
#define NR_GETEGID        177
#define NR_GETTID         178
#define NR_BRK            214
#define NR_MUNMAP         215
#define NR_MREMAP         216
#define NR_EXECVE         221
#define NR_MMAP           222
#define NR_SOCKET         198
#define NR_BIND           200
#define NR_ACCEPT         202
#define NR_CONNECT        203
#define NR_GETSOCKNAME    204
#define NR_GETPEERNAME    205
#define NR_SENDTO         206
#define NR_RECVFROM       207
#define NR_GETSOCKOPT     209
#define NR_ACCEPT4        242
#define NR_RECVMMSG       243
#define NR_SENDMMSG       269
#define NR_SENDMSG        211
#define NR_RECVMSG        212
#define NR_MPROTECT       226
#define NR_MADVISE        233
#define NR_WAIT4          260
#define NR_PRLIMIT64      261
#define NR_RENAMEAT2      276
#define NR_SECCOMP        277
#define NR_MEMFD_CREATE   279
#define NR_EXECVEAT       281
#define NR_PKEY_MPROTECT  288
#define NR_STATX          291
#define NR_CLOSE_RANGE    436
#define NR_OPENAT2        437
#define NR_FACCESSAT2     439
#define NR_FCHMODAT2      452

#define E_PERM      1
#define E_NOENT     2
#define E_SRCH      3
#define E_NOEXEC    8
#define E_INTR      4
#define E_IO        5
#define E_BADF      9
#define E_AGAIN     11
#define E_CHILD     10
#define E_NOMEM     12
#define E_ACCES     13
#define E_FAULT     14
#define E_BUSY      16
#define E_NOTDIR    20
#define E_ISDIR     21
#define E_EXIST     17
#define E_XDEV      18
#define E_NODEV     19
#define E_INVAL     22
#define E_CONNREFUSED 111
#define E_MFILE     24
#define E_ROFS      30
#define E_RANGE     34
#define E_NAMETOOLONG 36
#define E_NOSYS     38
#define E_LOOP      40
#define E_MSGSIZE   90
#define E_OPNOTSUPP 95
#define E_NOKEY     126
#define E_KEYREVOKED 128

#define AT_FDCWD_VAL        -100L
#define AT_SYMLINK_NOFOLLOW 0x100L
#define AT_REMOVEDIR_VAL    0x200L
#define WNOWAIT_VAL         0x01000000L
#define AT_SYMLINK_FOLLOW   0x400L
#define AT_EMPTY_PATH_BIT   0x1000L
#define O_RDONLY_VAL        0L
#define O_WRONLY_VAL        1L
#define O_CREAT_VAL         0100L
#define O_TMPFILE_VAL       020000000L   /* without its O_DIRECTORY part */
#define O_EXCL_VAL          0200L
#if defined(__x86_64__)
#define O_DIRECTORY_VAL     0200000L
#define O_NOFOLLOW_VAL      0400000L
#else
#define O_DIRECTORY_VAL     040000L
#define O_NOFOLLOW_VAL      0100000L
#endif
#define O_CLOEXEC_VAL       02000000L
#define O_PATH_VAL          010000000L
#define F_SETFD_CMD         2
#define FD_CLOEXEC_VAL      1

#define RLIMIT_NOFILE_NUM   7
#define F_DUPFD_CMD         0
#define F_GETLK_CMD         5
#define F_SETOWN_CMD        8
#define F_GETOWN_CMD        9
#define F_SETOWN_EX_CMD     15
#define F_GETOWN_EX_CMD     16
#define F_OFD_GETLK_CMD     36
#define F_DUPFD_CLOEXEC_CMD 1030
#define F_UNLCK_VAL         2
#define F_OWNER_TID_VAL     0
#define F_OWNER_PID_VAL     1
#define F_OWNER_PGRP_VAL    2
#define PRIO_PROCESS_VAL    0
#define PRIO_PGRP_VAL       1
#define PRIO_USER_VAL       2
#define IOPRIO_WHO_PROC_VAL 1
#define IOPRIO_WHO_PGRP_VAL 2
#define IOPRIO_WHO_USER_VAL 3
#define PTRACE_TRACEME_VAL  0
#define CLOSE_RANGE_CLOEXEC_BIT 4U
#define MAP_FIXED_BIT       0x10UL
#define MAP_FIXED_NOREPLACE_BIT 0x100000UL
#define MREMAP_FIXED_BIT    0x02UL

#define MS_RDONLY_BIT       0x0001UL
#define MS_REMOUNT_BIT      0x0020UL
#define MS_BIND_BIT         0x1000UL

#define CLONE_NEWTIME_BIT   0x00000080UL
#define CLONE_NEWNS_BIT     0x00020000UL
#define CLONE_NEWUTS_BIT    0x04000000UL
#define CLONE_NEWIPC_BIT    0x08000000UL
#define CLONE_NEWUSER_BIT   0x10000000UL
#define CLONE_NEWPID_BIT    0x20000000UL
#define CLONE_NEWNET_BIT    0x40000000UL
#define CLONE_NEWCGROUP_BIT 0x02000000UL

#define PR_GET_DUMPABLE_OP     3
#define PR_SET_DUMPABLE_OP     4
#define PR_GET_KEEPCAPS_OP     7
#define PR_SET_KEEPCAPS_OP     8
#define PR_GET_SECCOMP_OP      21
#define PR_SET_SECCOMP_OP      22
#define PR_SET_NO_NEW_PRIVS_OP 38
#define PR_GET_NO_NEW_PRIVS_OP 39
#define SECCOMP_SET_MODE_FILTER_OP  1
#define SECCOMP_GET_ACTION_AVAIL_OP 2
#define SECCOMP_FILTER_FLAG_NEW_LISTENER_BIT (1u << 3)

#if defined(__aarch64__)
#define STAT_MODE_OFF 16u
#define STAT_UID_OFF  24u
#define STAT_GID_OFF  28u
#define STAT_SIZE_BYTES 128u
#else
#define STAT_MODE_OFF 24u
#define STAT_UID_OFF  28u
#define STAT_GID_OFF  32u
#define STAT_SIZE_BYTES 144u
#endif
#define STATX_SIZE_BYTES 256u

struct ayana_rlimit64 {
  uint64_t rlim_cur;
  uint64_t rlim_max;
};

struct ayana_user_fprog {
  uint16_t len;
  uint16_t pad[3];
  uint64_t filter;
};

#define AYANA_KEYRING_MAX_KEYS   128u
#define AYANA_KEY_TYPE_MAX       32u
#define AYANA_KEY_DESC_MAX       128u
#define AYANA_KEY_PAY_MAX        1024u

struct ayana_key_entry {
  uint8_t  in_use;
  uint8_t  revoked;
  uint16_t pad0;
  int32_t  serial;
  int32_t  keyring;
  uint32_t perm;
  uint32_t uid;
  uint32_t gid;
  uint32_t payload_len;
  char     type[AYANA_KEY_TYPE_MAX];
  char     desc[AYANA_KEY_DESC_MAX];
  uint8_t  payload[AYANA_KEY_PAY_MAX];
};

struct ayana_keyring_state {
  uint32_t lock;
  int32_t  next_serial;
  struct ayana_key_entry entries[AYANA_KEYRING_MAX_KEYS];
};

#define AYANA_OFD_TABLE_CAP      1024u
#define AYANA_FAN_MAX_FDS        16u
#define AYANA_FAN_MAX_WATCHES    64u

struct ayana_ofd_table {
  uint32_t lock;
  uint32_t pad;
  uint64_t next_id;
  uint64_t ids[AYANA_OFD_TABLE_CAP];
};

struct ayana_fan_fd_entry {
  uint8_t  in_use;
  uint8_t  pad[3];
  int32_t  ffd;
  uint32_t init_flags;
  uint32_t event_f_flags;
};

struct ayana_fan_watch {
  uint8_t  in_use;
  uint8_t  pad[3];
  int32_t  ffd;
  int32_t  wd;
  uint32_t pad2;
  uint64_t fmask;
  char     real_path[AYANA_MOUNT_RPATH_MAX];
};

struct ayana_fanotify_state {
  uint32_t lock;
  uint32_t pad;
  struct ayana_fan_fd_entry fds[AYANA_FAN_MAX_FDS];
  struct ayana_fan_watch    watches[AYANA_FAN_MAX_WATCHES];
};

struct ayana_fanotify_event_metadata {
  uint32_t event_len;
  uint8_t  vers;
  uint8_t  reserved;
  uint16_t metadata_len;
  uint64_t mask;
  int32_t  fd;
  int32_t  pid;
};

struct ayana_inotify_event_hdr {
  int32_t  wd;
  uint32_t mask;
  uint32_t cookie;
  uint32_t len;
};

struct ayana_min_ctx {
  struct ayana_brk_state brk;
  struct ayana_fd_policy fd_policy;
  struct ayana_sig_table sig_table;
  struct ayana_prog_seccomp_state prog_seccomp;
  struct ayana_mount_table mount;
  struct ayana_uts_state uts;
  struct ayana_time_state time_ns;
  struct ayana_creds creds;
  struct ayana_pid_state pid_ns;
  struct ayana_alloc_pool *pool;
  struct ayana_cache_arena cache;
  struct ayana_arena *main_arena;
  struct ayana_sock_filter *wrap_scratch;
  struct ayana_dispatch_targets disp_targets;
  uint64_t gate64_lo;
  uint64_t gate64_hi;
  uint64_t sig_trampoline_addr;
  uint64_t sig_return_stub_addr;
  uint32_t virt_no_new_privs;
  uint32_t virt_dumpable;
  uint32_t generation;
  int32_t  shstate_fd;
  struct ayana_shstate_view shstate;
  char     self_rt_path[AYANA_TOKEN_PATH_MAX];
  char     vexec_path[AYANA_TOKEN_PATH_MAX];
  char     keeper_sock_path[AYANA_TOKEN_SOCK_MAX];
  uint32_t keeper_sock_len;
  uint32_t lock_violation_count;
  struct ayana_fd_set {
    uint32_t lock;
    uint32_t cap;
    int32_t *fds;
    int32_t  inline_fds[16];
  } proc_fd_dirs, root_fd_dirs;
  uint32_t  protect_dispatch;
  uint32_t  disp_lock;
  uint64_t *disp_table_rw;
  struct ayana_patch_table *patch_table;
  int (*patch_restore_range)(uint64_t addr, uint64_t len);
  struct ayana_keyring_state  *keyrings;
  struct ayana_ofd_table      *ofds;
  struct ayana_fanotify_state *fanotify;
  uint64_t                     syslog_read_off;
  uint32_t                     syslog_cleared;
};

static void fmt_fd_proc_path(long fd, char out[32]);
static void ofd_record_new(struct ayana_min_ctx *ctx, long fd);
static void ofd_record_scm_rights(struct ayana_thread *t, struct ayana_min_ctx *ctx, long umsg_ptr);

static __attribute__((noinline))
void update_dispatch_protected(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                               uint32_t old_cond, uint32_t new_cond) {
  if (!t || !ctx || !t->dispatch_table || old_cond == new_cond) return;
  if (ctx->disp_table_rw) {
    /* Double-mapped memfd alias: RO mapping stays permanently PROT_READ (zero TOCTOU). */
    while (__atomic_exchange_n(&ctx->disp_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
      __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
      __asm__ volatile("pause" ::: "memory");
#endif
    }
    ayana_dispatch_update(ctx->disp_table_rw, old_cond, new_cond,
                          t->platform_blocked, &ctx->disp_targets);
    __atomic_store_n(&ctx->disp_lock, 0u, __ATOMIC_RELEASE);
    return;
  }
  if (!ctx->protect_dispatch) {
    ayana_dispatch_update(t->dispatch_table, old_cond, new_cond,
                          t->platform_blocked, &ctx->disp_targets);
    return;
  }
  while (__atomic_exchange_n(&ctx->disp_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
  uint64_t ps = t->page_size ? (uint64_t)t->page_size : 4096ULL;
  t->ops->gate(NR_MPROTECT, (long)(uintptr_t)t->dispatch_table, (long)ps, 3L /* PROT_READ|PROT_WRITE */, 0, 0, 0);
  ayana_dispatch_update(t->dispatch_table, old_cond, new_cond,
                        t->platform_blocked, &ctx->disp_targets);
  t->ops->gate(NR_MPROTECT, (long)(uintptr_t)t->dispatch_table, (long)ps, 1L /* PROT_READ */, 0, 0, 0);
  __atomic_store_n(&ctx->disp_lock, 0u, __ATOMIC_RELEASE);
}

static const struct ayana_vfd_syscalls g_vfd_nrs = {
    .nr_getsockopt = NR_GETSOCKOPT,
    .nr_fstat = NR_FSTAT,
    .nr_sendmsg = NR_SENDMSG,
    .nr_recvmsg = NR_RECVMSG,
};

static const struct ayana_mount_syscalls g_mnt_nrs = {
    .nr_openat = NR_OPENAT,
    .nr_openat2 = NR_OPENAT2,
    .nr_readlinkat = NR_READLINKAT,
    .nr_getcwd = NR_GETCWD,
    .nr_close = NR_CLOSE,
};

static inline void pub_begin(struct ayana_proc_public *p) {
  if (!p) return;
  __atomic_fetch_add(&p->seq, 1ULL, __ATOMIC_ACQ_REL);
}

static inline void pub_end(struct ayana_proc_public *p) {
  if (!p) return;
  __atomic_fetch_add(&p->seq, 1ULL, __ATOMIC_RELEASE);
}

static void sync_public_state(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  if (t->header) {
    __atomic_store_n(&t->header->nofile_soft_limit, ctx->fd_policy.virt_cur, __ATOMIC_RELEASE);
    __atomic_store_n(&t->header->reserved_fd_floor, ctx->fd_policy.reserved_floor, __ATOMIC_RELEASE);
  }
  if (t->pub_state) {
    pub_begin(t->pub_state);
    t->pub_state->rlimit_nofile_cur = ctx->fd_policy.virt_cur;
    t->pub_state->rlimit_nofile_max = ctx->fd_policy.virt_max;
    t->pub_state->brk_base = ctx->brk.base;
    t->pub_state->brk_cur = ctx->brk.cur;
    t->pub_state->dumpable = ctx->virt_dumpable;
    t->pub_state->no_new_privs = ctx->virt_no_new_privs;
    t->pub_state->seccomp_mode = ctx->prog_seccomp.mode;
    t->pub_state->seccomp_filters = ctx->prog_seccomp.count;
    pub_end(t->pub_state);
  }
}

static void sync_time_cond_flag(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  if (!t || !ctx) return;
  uint32_t old_c = t->cond_flags;
  uint32_t new_c = ayana_time_is_nonzero(&ctx->time_ns)
                       ? (old_c | AYANA_COND_TIME_OFFSET)
                       : (old_c & ~AYANA_COND_TIME_OFFSET);
  if (new_c != old_c) {
    t->cond_flags = new_c;
    if (t->dispatch_table) {
      update_dispatch_protected(t, ctx, old_c, new_c);
    }
  }
}

/* Identity of the calling task: a vfork child has its own until it execs. */
static inline struct ayana_creds *cur_creds(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  return (t->is_vfork_child && t->vfork.ident) ? &t->vfork.ident->creds : &ctx->creds;
}

static inline struct ayana_pid_state *cur_pid(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  return (t->is_vfork_child && t->vfork.ident) ? &t->vfork.ident->pid_ns : &ctx->pid_ns;
}

void ayana_min_engine_setup(struct ayana_thread *t, const struct ayana_min_setup_cfg *scfg) {
  if (!t || !scfg || !scfg->pool) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)ayana_alloc_pool_carve(scfg->pool, sizeof(*ctx));
  if (!ctx) return;
  ayana_memset(ctx, 0, sizeof(*ctx));

  ctx->pool = scfg->pool;
  ctx->main_arena = scfg->arena;
  ctx->gate64_lo = scfg->gate64_lo;
  ctx->gate64_hi = scfg->gate64_hi;
  ctx->sig_trampoline_addr = scfg->sig_trampoline_addr;
  ctx->sig_return_stub_addr = scfg->sig_return_stub_addr;
  ctx->disp_targets = scfg->disp_targets;
  ctx->virt_dumpable = scfg->init_dumpable ? 1u : 0u;
  ctx->virt_no_new_privs = scfg->init_no_new_privs ? 1u : 0u;
  ctx->generation = scfg->generation;
  ctx->shstate_fd = scfg->shstate_fd;
  ctx->protect_dispatch = scfg->protect_dispatch;
  ctx->disp_lock = 0u;
  ctx->disp_table_rw = scfg->disp_table_rw;
  ctx->patch_table = scfg->patch_table;
  ctx->patch_restore_range = scfg->patch_restore_range;
  ctx->proc_fd_dirs.lock = 0u;
  ctx->proc_fd_dirs.cap = 16u;
  ctx->proc_fd_dirs.fds = ctx->proc_fd_dirs.inline_fds;
  ctx->root_fd_dirs.lock = 0u;
  ctx->root_fd_dirs.cap = 16u;
  ctx->root_fd_dirs.fds = ctx->root_fd_dirs.inline_fds;
  for (int i = 0; i < 16; i++) { ctx->proc_fd_dirs.inline_fds[i] = -1; ctx->root_fd_dirs.inline_fds[i] = -1; }
  if (scfg->self_rt_path && scfg->self_rt_path[0]) {
    size_t n = ayana_strnlen(scfg->self_rt_path, AYANA_TOKEN_PATH_MAX - 1u);
    ayana_memcpy(ctx->self_rt_path, scfg->self_rt_path, n);
    ctx->self_rt_path[n] = '\0';
  }
  if (scfg->vexec_path && scfg->vexec_path[0]) {
    size_t n = ayana_strnlen(scfg->vexec_path, AYANA_TOKEN_PATH_MAX - 1u);
    ayana_memcpy(ctx->vexec_path, scfg->vexec_path, n);
    ctx->vexec_path[n] = '\0';
  }
  if (scfg->keeper_sock_path && scfg->keeper_sock_len > 0u &&
      scfg->keeper_sock_len <= AYANA_TOKEN_SOCK_MAX) {
    ayana_memcpy(ctx->keeper_sock_path, scfg->keeper_sock_path, scfg->keeper_sock_len);
    ctx->keeper_sock_len = scfg->keeper_sock_len;
  }

  ayana_cache_arena_init(&ctx->cache, scfg->pool);
  ayana_brk_init(&ctx->brk, scfg->brk_base, t->page_size ? t->page_size : 4096u,
                 t->window_base, t->window_size);
  ayana_fd_policy_init(&ctx->fd_policy, scfg->real_nofile_max, scfg->init_nofile_cur);
  if (scfg->init_nofile_max > 0u && scfg->init_nofile_max < ctx->fd_policy.virt_max) {
    ctx->fd_policy.virt_max = scfg->init_nofile_max;
    if (ctx->fd_policy.virt_cur > ctx->fd_policy.virt_max) {
      ctx->fd_policy.virt_cur = ctx->fd_policy.virt_max;
    }
  }
  ayana_sig_table_init(&ctx->sig_table);
  ayana_prog_seccomp_init(&ctx->prog_seccomp);
  ayana_mount_init(&ctx->mount, scfg->root_real, scfg->root_kreal, scfg->root_fd);
  if (scfg->chroot_prefix && scfg->chroot_prefix[0] == '/') {
    size_t cn = ayana_strnlen(scfg->chroot_prefix, sizeof(ctx->mount.chroot_prefix) - 1u);
    ayana_memcpy(ctx->mount.chroot_prefix, scfg->chroot_prefix, cn);
    ctx->mount.chroot_prefix[cn] = '\0';
  }
  ayana_uts_init(&ctx->uts, scfg->uts_nodename, scfg->uts_domainname);
  ayana_time_init(&ctx->time_ns, scfg->time_mono_off_ns,
                  scfg->time_boot_off_ns, scfg->time_real_off_ns);

  /* User namespace credentials (3.2): virtual root (0:0) by default, or restored from token. */
  ayana_creds_init(&ctx->creds, scfg->real_uid, scfg->real_gid, scfg->ruid, scfg->rgid);
  if (scfg->has_tok_creds) {
    ctx->creds.ruid = scfg->ruid;
    ctx->creds.euid = scfg->euid;
    ctx->creds.suid = scfg->suid;
    ctx->creds.fsuid = scfg->fsuid;
    ctx->creds.rgid = scfg->rgid;
    ctx->creds.egid = scfg->egid;
    ctx->creds.sgid = scfg->sgid;
    ctx->creds.fsgid = scfg->fsgid;
    ctx->creds.cap_eff = scfg->cap_eff;
    ctx->creds.cap_prm = scfg->cap_prm;
    ctx->creds.cap_inh = scfg->cap_inh;
    ctx->creds.cap_bnd = scfg->cap_bnd;
    ctx->creds.cap_amb = scfg->cap_amb;
    if (scfg->groups) {
      uint32_t ng = (scfg->ngroups < AYANA_MAX_GROUPS) ? scfg->ngroups : AYANA_MAX_GROUPS;
      ctx->creds.ngroups = ng;
      ayana_memcpy(ctx->creds.groups, scfg->groups, (size_t)ng * sizeof(uint32_t));
    }
  }

  /* PID namespace state (3.3). */
  ayana_pid_init(&ctx->pid_ns, t->pid_real, t->pid_virt,
                 scfg->ppid_virt, scfg->pgid_virt, scfg->sid_virt);
  if (ctx->pid_ns.is_translated || ctx->pid_ns.ppid_virt == 1u ||
      ctx->pid_ns.pgid_virt == 1u || ctx->pid_ns.sid_virt == 1u) {
    t->cond_flags |= AYANA_COND_PID_TRANS;
  }

  t->engine_ctx = ctx;
  if (ayana_time_is_nonzero(&ctx->time_ns)) {
    t->cond_flags |= AYANA_COND_TIME_OFFSET;
  }
  sync_public_state(t, ctx);
}

void ayana_min_set_disp_rw(struct ayana_thread *t, uint64_t *disp_table_rw) {
  if (!t || !t->engine_ctx) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  ctx->disp_table_rw = disp_table_rw;
}

void ayana_min_post_fork(struct ayana_thread *t, uint32_t child_tid) {
  if (t) {
    t->robust_list_head = 0ULL;
    t->robust_list_len = 0ULL;
    /* cold_word stays: what a child changes on the disk, its parent caused. */
    if (t->header) t->header->cold_block &= AYANA_COLD_BLK_OVER_FORK;
  }
  if (!t || !t->engine_ctx) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  ayana_alloc_pool_post_fork(ctx->pool);
  ayana_cache_post_fork(&ctx->cache, child_tid);
  __atomic_store_n(&ctx->brk.lock, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&ctx->sig_table.lock, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&ctx->prog_seccomp.lock, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&ctx->disp_lock, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&ctx->proc_fd_dirs.lock, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&ctx->root_fd_dirs.lock, 0u, __ATOMIC_RELEASE);
  ayana_shstate_post_fork(&ctx->shstate);
  ayana_mount_post_fork(&ctx->mount);
  ayana_uts_post_fork(&ctx->uts);
  ayana_time_post_fork(&ctx->time_ns);
  if (t->is_vfork_child && t->vfork.ident) {
    /* fork() from a vfork child: the new process continues with that identity. */
    ctx->creds = t->vfork.ident->creds;
    ctx->pid_ns = t->vfork.ident->pid_ns;
    ctx->virt_no_new_privs = t->vfork.virt_no_new_privs;
    ctx->virt_dumpable = t->vfork.virt_dumpable;
    ctx->fd_policy.virt_cur = t->vfork.rlimit_nofile_cur;
    ctx->fd_policy.virt_max = t->vfork.rlimit_nofile_max;
  }
  t->is_vfork_child = 0u;
  t->vfork.ident = NULL;
  ayana_creds_post_fork(&ctx->creds);
  if (ctx->keyrings) __atomic_store_n(&ctx->keyrings->lock, 0u, __ATOMIC_RELEASE);
  if (ctx->ofds) __atomic_store_n(&ctx->ofds->lock, 0u, __ATOMIC_RELEASE);
  if (ctx->fanotify) __atomic_store_n(&ctx->fanotify->lock, 0u, __ATOMIC_RELEASE);
  ctx->pid_ns.pgid_virt = ayana_pid_own_pgid(&ctx->pid_ns, &ctx->shstate);
  ayana_pid_post_fork(&ctx->pid_ns, t->pid_real, t->pid_virt);
}

void ayana_min_record_child(struct ayana_thread *t, uint32_t child_pid) {
  if (!t || !t->engine_ctx || child_pid == 0u) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  ayana_pid_record_local_child(&ctx->pid_ns, child_pid);
}

static void fill_ident(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                       struct ayana_keeper_ident *id) {
  const struct ayana_creds *c = cur_creds(t, ctx);
  const struct ayana_pid_state *ps = cur_pid(t, ctx);
  id->uid = c->ruid;
  id->euid = c->euid;
  id->suid = c->suid;
  id->fsuid = c->fsuid;
  id->gid = c->rgid;
  id->egid = c->egid;
  id->sgid = c->sgid;
  id->fsgid = c->fsgid;
  id->pgid_virt = ps->pgid_virt;
  id->sid_virt = ps->sid_virt;
}

void ayana_min_build_proc_req(struct ayana_thread *t, uint32_t op, uint64_t reserve_tok,
                              struct ayana_keeper_req *req,
                              struct ayana_keeper_ident *ident) {
  ayana_memset(req, 0, sizeof(*req));
  ayana_memset(ident, 0, sizeof(*ident));
  req->op = op;
  req->pid_real = t->pid_real;
  req->tid_real = t->tid_real;
  req->pid_virt = t->pid_virt;
  req->arg1 = reserve_tok;
  if (!t->engine_ctx) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  req->arg0 = (uint64_t)cur_pid(t, ctx)->ppid_virt;
  fill_ident(t, ctx, ident);
}

/* Publish an identity change to the shared process table through the keeper.
 * Without a keeper (or in a vfork child, which has no row before exec) there is
 * no table to update. */
static __attribute__((noinline))
void keeper_sync_proc(struct ayana_thread *t, uint32_t op, uint64_t arg0, uint64_t arg1,
                      const struct ayana_keeper_ident *ident) {
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (!kc || kc->fd < 0) return;
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = op;
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = t->pid_virt;
  req.arg0 = arg0;
  req.arg1 = arg1;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  (void)ayana_keeper_conn_rpc_io(kc, &req, ident, ident ? (uint32_t)sizeof(*ident) : 0u, &rep,
                                 NULL, 0u, NULL, NULL, t->ops->gate, &mnrs);
}

void ayana_min_update_pid_virt(struct ayana_thread *t, uint32_t new_pid_virt) {
  if (!t || !t->engine_ctx || new_pid_virt == 0u) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  uint32_t old_pid = ctx->pid_ns.pid_virt;
  if (t->tid_real == t->pid_real) t->tid_virt = new_pid_virt;
  t->pid_virt = new_pid_virt;
  ctx->pid_ns.pid_virt = new_pid_virt;
  if (ctx->pid_ns.pgid_virt == old_pid) ctx->pid_ns.pgid_virt = new_pid_virt;
  if (ctx->pid_ns.sid_virt == old_pid) ctx->pid_ns.sid_virt = new_pid_virt;
  ctx->pid_ns.is_init = (new_pid_virt == 1u) ? 1u : 0u;
  ctx->pid_ns.is_translated = (new_pid_virt != ctx->pid_ns.pid_real) ? 1u : 0u;
  if (ctx->pid_ns.is_translated && (t->cond_flags & AYANA_COND_PID_TRANS) == 0u) {
    uint32_t old_c = t->cond_flags;
    t->cond_flags = old_c | AYANA_COND_PID_TRANS;
    if (t->dispatch_table) {
      update_dispatch_protected(t, ctx, old_c, t->cond_flags);
    }
  }
}

void ayana_min_set_vfd_active(struct ayana_thread *t) {
  if (!t || !t->engine_ctx) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  uint32_t old_c = t->cond_flags;
  if ((old_c & AYANA_COND_VFD) == 0u) {
    t->cond_flags = old_c | AYANA_COND_VFD;
    if (t->dispatch_table) {
      update_dispatch_protected(t, ctx, old_c, t->cond_flags);
    }
  }
}

void ayana_min_sync_vfd_cond(struct ayana_thread *t) {
  if (!t || !t->engine_ctx) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  if (!ctx->shstate.base) return;
  struct ayana_sh_vfd cell;
  if (ayana_shstate_read_cell(&ctx->shstate, AYANA_TBL_VFDS, 0u, &cell, sizeof(cell)) == 1) {
    ayana_min_set_vfd_active(t);
  }
}

void ayana_min_init_vfork_shadow(struct ayana_thread *t, struct ayana_vfork_shadow *out,
                                 struct ayana_vfork_ident *ident) {
  if (!out) return;
  ayana_memset(out, 0, sizeof(*out));
  if (!t || !t->engine_ctx) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  if (t->is_vfork_child) {
    *out = t->vfork;
  } else {
    out->virt_no_new_privs = ctx->virt_no_new_privs;
    out->virt_dumpable = ctx->virt_dumpable;
    out->rlimit_nofile_cur = ctx->fd_policy.virt_cur;
    out->rlimit_nofile_max = ctx->fd_policy.virt_max;
  }
  if (ident) {
    ident->creds = *cur_creds(t, ctx);
    ident->pid_ns = *cur_pid(t, ctx);
    ident->creds.lock = 0u;
    ident->pid_ns.pgid_virt = ayana_pid_own_pgid(cur_pid(t, ctx), &ctx->shstate);
  }
  out->ident = ident;
}

/* First step of a vfork child, once its real pid is known. */
void ayana_min_vfork_child_ids(struct ayana_thread *t) {
  if (!t || !t->is_vfork_child || !t->vfork.ident) return;
  ayana_pid_post_fork(&t->vfork.ident->pid_ns, t->pid_real, t->pid_virt);
}

int ayana_min_attach_shstate(struct ayana_thread *t, int fd, uint64_t initial_size) {
  if (!t || !t->engine_ctx || !t->ops || !t->ops->gate || fd < 0) return -E_INVAL;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  struct ayana_shstate_syscalls snrs = { NR_MMAP, NR_MUNMAP };
  long r = ayana_shstate_attach(&ctx->shstate, fd, initial_size, t->ops->gate, &snrs);
  if (r == 0) ctx->shstate_fd = fd;
  return (int)r;
}

struct ayana_sig_table *ayana_min_get_sig_table(struct ayana_thread *t) {
  if (!t || !t->engine_ctx) return NULL;
  return &((struct ayana_min_ctx *)t->engine_ctx)->sig_table;
}

const struct ayana_prog_seccomp_state *ayana_min_get_prog_seccomp(struct ayana_thread *t) {
  if (!t || !t->engine_ctx) return NULL;
  return &((struct ayana_min_ctx *)t->engine_ctx)->prog_seccomp;
}

void ayana_engine_init(struct ayana_thread *t, int token_fd) {
  (void)token_fd;
  if (!t) return;
  t->cond_flags |= AYANA_COND_NOFILE_LIMIT;
}

void ayana_engine_signal(struct ayana_thread *t, int sig, siginfo_t *si, void *uctx) {
  (void)t; (void)sig; (void)si; (void)uctx;
}

static __attribute__((noinline))
long snap_read_exact_gate(struct ayana_thread *t, int fd, void *dst, uint64_t len) {
  uint8_t *p = (uint8_t *)dst;
  uint64_t done = 0ULL;
  while (done < len) {
    long r = t->ops->gate(NR_READ, (long)fd, (long)(uintptr_t)(p + done),
                          (long)(len - done), 0, 0, 0);
    if (r == -E_INTR) continue;
    if (r < 0) return r;
    if (r == 0) return -E_IO;
    done += (uint64_t)r;
  }
  return 0;
}

static __attribute__((noinline))
long snap_write_page_user(struct ayana_thread *t, uint64_t vaddr,
                          const void *src, uint32_t page_size) {
  long cr = t->ops->copy_to_user((void *)(uintptr_t)vaddr, src, (uint64_t)page_size);
  if (cr == 0) return 0;
  if (cr != -E_FAULT) return cr;
  /* Unmapped target page: map anonymous RW page at exact vaddr (never MAP_FIXED over existing). */
  long mr = t->ops->gate(NR_MMAP, (long)vaddr, (long)page_size,
                         3L /* PROT_READ | PROT_WRITE */,
                         0x100022L /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE */,
                         -1L, 0L);
  if (mr < 0 && mr >= -4095L) return mr;
  if ((uint64_t)mr != vaddr) return -E_IO;
  return t->ops->copy_to_user((void *)(uintptr_t)vaddr, src, (uint64_t)page_size);
}

static __attribute__((noinline))
long snap_restore_pages(struct ayana_thread *t, int reader_fd, uint32_t page_size,
                        uint32_t page_count, uint8_t *pbuf, uint8_t *cbuf,
                        uint64_t *out_restored) {
  uint64_t restored = 0ULL;
  for (uint32_t i = 0u; i < page_count; i++) {
    struct ayana_snap_page_desc pd;
    long rr = snap_read_exact_gate(t, reader_fd, &pd, sizeof(pd));
    if (rr < 0) return rr;
    if ((pd.vaddr & ((uint64_t)page_size - 1ULL)) != 0ULL) return -E_INVAL;
    if (ayana_snap_is_excluded_vma(pd.vaddr, pd.vaddr + (uint64_t)page_size,
                                   t->window_base, t->window_size)) {
      return -E_INVAL;
    }
    if (pd.kind == AYANA_PAGE_ZERO) {
      if (pd.stored_len != 0u) return -E_INVAL;
      ayana_memset(pbuf, 0, page_size);
      long wr = snap_write_page_user(t, pd.vaddr, pbuf, page_size);
      if (wr < 0) return wr;
      restored++;
    } else if (pd.kind == AYANA_PAGE_RAW) {
      if (pd.stored_len != page_size) return -E_INVAL;
      rr = snap_read_exact_gate(t, reader_fd, pbuf, page_size);
      if (rr < 0) return rr;
      if (ayana_snap_page_hash64(pbuf, page_size) != pd.hash64) return -E_IO;
      long wr = snap_write_page_user(t, pd.vaddr, pbuf, page_size);
      if (wr < 0) return wr;
      restored++;
    } else if (pd.kind == AYANA_PAGE_RLE) {
      if (pd.stored_len == 0u || pd.stored_len > page_size) return -E_INVAL;
      rr = snap_read_exact_gate(t, reader_fd, cbuf, pd.stored_len);
      if (rr < 0) return rr;
      uint32_t dlen = ayana_snap_rle_decompress(cbuf, pd.stored_len, pbuf, page_size);
      if (dlen != page_size) return -E_IO;
      if (ayana_snap_page_hash64(pbuf, page_size) != pd.hash64) return -E_IO;
      long wr = snap_write_page_user(t, pd.vaddr, pbuf, page_size);
      if (wr < 0) return wr;
      restored++;
    } else if (pd.kind == AYANA_PAGE_SAME_AS_PARENT) {
      if (pd.stored_len != 0u) return -E_INVAL;
      long cf = t->ops->copy_from_user(pbuf, (const void *)(uintptr_t)pd.vaddr, page_size);
      if (cf < 0) return cf;
      if (ayana_snap_page_hash64(pbuf, page_size) != pd.hash64) return -E_IO;
      restored++;
    } else {
      return -E_INVAL;
    }
  }
  if (out_restored) *out_restored = restored;
  return 0;
}

long ayana_engine_restore(struct ayana_thread *t, int reader_fd) {
  if (!t || !t->ops || !t->ops->gate || !t->ops->copy_to_user || !t->ops->copy_from_user) {
    return -E_INVAL;
  }
  if (reader_fd < 0) return -E_BADF;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  struct ayana_arena *ar = t->arena ? (struct ayana_arena *)t->arena : (ctx ? ctx->main_arena : NULL);
  if (!ar) return -E_NOMEM;

  struct ayana_snap_header hdr;
  long rr = snap_read_exact_gate(t, reader_fd, &hdr, sizeof(hdr));
  if (rr < 0) return rr;
  if (ayana_snap_validate_header(&hdr) != 0 || hdr.proc_count == 0u) return -E_INVAL;

  struct ayana_snap_proc_hdr *ph =
      (struct ayana_snap_proc_hdr *)ayana_arena_alloc(ar, sizeof(*ph));
  if (!ph) return -E_NOMEM;
  rr = snap_read_exact_gate(t, reader_fd, ph, sizeof(*ph));
  if (rr < 0) { ayana_arena_free(ar, ph, sizeof(*ph)); return rr; }

  /* Validate all VMA headers (never allow runtime window overlap). */
  struct ayana_snap_vma *vma = (struct ayana_snap_vma *)ayana_arena_alloc(ar, sizeof(*vma));
  if (!vma) { ayana_arena_free(ar, ph, sizeof(*ph)); return -E_NOMEM; }
  for (uint32_t vi = 0u; vi < ph->vma_count; vi++) {
    rr = snap_read_exact_gate(t, reader_fd, vma, sizeof(*vma));
    if (rr < 0) break;
    if (ayana_snap_is_excluded_vma(vma->start, vma->end, t->window_base, t->window_size)) {
      rr = -E_INVAL;
      break;
    }
  }
  ayana_arena_free(ar, vma, sizeof(*vma));
  if (rr < 0) { ayana_arena_free(ar, ph, sizeof(*ph)); return rr; }

  /* Skip serialized FD descriptors for now (validated structurally). */
  struct ayana_snap_fd *sfd = (struct ayana_snap_fd *)ayana_arena_alloc(ar, sizeof(*sfd));
  if (!sfd) { ayana_arena_free(ar, ph, sizeof(*ph)); return -E_NOMEM; }
  for (uint32_t fi = 0u; fi < ph->fd_count; fi++) {
    rr = snap_read_exact_gate(t, reader_fd, sfd, sizeof(*sfd));
    if (rr < 0) break;
  }
  ayana_arena_free(ar, sfd, sizeof(*sfd));
  if (rr < 0) { ayana_arena_free(ar, ph, sizeof(*ph)); return rr; }

  uint32_t ps = hdr.page_size;
  uint8_t *pbuf = (uint8_t *)ayana_arena_alloc(ar, ps);
  uint8_t *cbuf = (uint8_t *)ayana_arena_alloc(ar, ps);
  if (!pbuf || !cbuf) {
    if (pbuf) ayana_arena_free(ar, pbuf, ps);
    if (cbuf) ayana_arena_free(ar, cbuf, ps);
    ayana_arena_free(ar, ph, sizeof(*ph));
    return -E_NOMEM;
  }

  uint64_t restored = 0ULL;
  rr = snap_restore_pages(t, reader_fd, ps, ph->page_count, pbuf, cbuf, &restored);
  ayana_arena_free(ar, pbuf, ps);
  ayana_arena_free(ar, cbuf, ps);

  if (rr == 0 && ctx && ph->uts_nodename[0] != '\0') {
    size_t nl = ayana_strnlen(ph->uts_nodename, AYANA_UTS_NAME_LEN - 1u);
    ayana_memcpy(ctx->uts.nodename, ph->uts_nodename, nl);
    ctx->uts.nodename[nl] = '\0';
  }
  ayana_arena_free(ar, ph, sizeof(*ph));
  return (rr < 0) ? rr : (long)restored;
}

static inline int is_platform_blocked(const struct ayana_thread *t, long nr) {
  return (nr >= 0 && nr < (long)AYANA_MAX_SYSCALL_NR &&
          t->platform_blocked && ayana_mask_test(t->platform_blocked, (uint32_t)nr))
             ? 1
             : 0;
}

static inline struct ayana_arena *thread_arena(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  return t->arena ? (struct ayana_arena *)t->arena : (ctx ? ctx->main_arena : NULL);
}

static long install_prog_filter(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                uint32_t flags, const void *user_fprog) {
  uint32_t nnp = t->is_vfork_child ? t->vfork.virt_no_new_privs : ctx->virt_no_new_privs;
  if (!nnp) return -E_ACCES;
  if (!user_fprog) return -E_FAULT;
  if (flags & SECCOMP_FILTER_FLAG_NEW_LISTENER_BIT) return -E_OPNOTSUPP;

  struct ayana_user_fprog fp;
  long cr = t->ops->copy_from_user(&fp, user_fprog, sizeof(fp));
  if (cr < 0) return cr;
  if (fp.len == 0u || fp.len > AYANA_PROG_SECCOMP_MAX_INSNS || fp.filter == 0u) {
    return -E_INVAL;
  }

  uint64_t bytes = (uint64_t)fp.len * sizeof(struct ayana_sock_filter);
  struct ayana_sock_filter *copy = (struct ayana_sock_filter *)ayana_alloc_pool_carve(ctx->pool, bytes);
  if (!copy) return -E_NOMEM;
  cr = t->ops->copy_from_user(copy, (const void *)(uintptr_t)fp.filter, bytes);
  if (cr < 0) return cr;
  if (ayana_prog_seccomp_validate(copy, fp.len) != 0) return -E_INVAL;

  if (!ctx->wrap_scratch) {
    ctx->wrap_scratch = (struct ayana_sock_filter *)ayana_alloc_pool_carve(
        ctx->pool, (uint64_t)AYANA_BPF_MAXINSNS * sizeof(struct ayana_sock_filter));
    if (!ctx->wrap_scratch) return -E_NOMEM;
  }
  int wlen = ayana_prog_seccomp_wrap_kernel(ctx->gate64_lo, ctx->gate64_hi,
                                            copy, fp.len,
                                            ctx->wrap_scratch, AYANA_BPF_MAXINSNS);
  if (wlen <= 0) return wlen;

  struct ayana_sock_fprog kfprog;
  kfprog.len = (uint16_t)wlen;
  kfprog.filter = ctx->wrap_scratch;
  long kr = t->ops->gate(NR_SECCOMP, SECCOMP_SET_MODE_FILTER_OP, (long)flags,
                         (long)(uintptr_t)&kfprog, 0, 0, 0);
  if (kr < 0) return kr;

  int ar = ayana_prog_seccomp_append(&ctx->prog_seccomp, copy, fp.len, (uint16_t)flags);
  if (ar < 0) return ar;

  uint32_t old_cond = t->cond_flags;
  if ((old_cond & AYANA_COND_PROG_FILTER) == 0u) {
    t->cond_flags = old_cond | AYANA_COND_PROG_FILTER;
    update_dispatch_protected(t, ctx, old_cond, t->cond_flags);
  }
  sync_public_state(t, ctx);
  return 0;
}

static long handle_seccomp_syscall(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  uint32_t op = (uint32_t)args[0];
  uint32_t flags = (uint32_t)args[1];
  if (op == SECCOMP_SET_MODE_FILTER_OP) {
    return install_prog_filter(t, ctx, flags, (const void *)(uintptr_t)args[2]);
  }
  if (op == SECCOMP_GET_ACTION_AVAIL_OP) {
    if (flags != 0u) return -E_INVAL;
    uint32_t act = 0u;
    long cr = t->ops->copy_from_user(&act, (const void *)(uintptr_t)args[2], sizeof(act));
    if (cr < 0) return cr;
    if (act == AYANA_SECCOMP_RET_KILL_PROCESS || act == AYANA_SECCOMP_RET_KILL_THREAD ||
        act == AYANA_SECCOMP_RET_TRAP || act == AYANA_SECCOMP_RET_ERRNO ||
        act == AYANA_SECCOMP_RET_TRACE || act == AYANA_SECCOMP_RET_LOG ||
        act == AYANA_SECCOMP_RET_ALLOW) {
      return 0;
    }
    return -E_OPNOTSUPP;
  }
  return -E_INVAL;
}

/* -------------------------------------------------------------------------
 * Cold snapshots (execution-model section 9): what the runtime publishes for
 * the keeper, and the record of disk changes made after a snapshot.
 * ------------------------------------------------------------------------- */
static int cold_is_on(const struct ayana_thread *t) {
  if (!t || !t->header || t->header->cold_src == 0ULL) return 0;
  return ((const struct ayana_cold_src *)(uintptr_t)t->header->cold_src)->enabled != 0u;
}

void ayana_min_cold_publish(struct ayana_thread *t, struct ayana_cold_src *src) {
  if (!t || !t->engine_ctx || !t->header || !src) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  src->creds = (uint64_t)(uintptr_t)&ctx->creds;          src->creds_size = sizeof(ctx->creds);
  src->sig_table = (uint64_t)(uintptr_t)&ctx->sig_table;  src->sig_table_size = sizeof(ctx->sig_table);
  src->brk = (uint64_t)(uintptr_t)&ctx->brk;              src->brk_size = sizeof(ctx->brk);
  src->uts = (uint64_t)(uintptr_t)&ctx->uts;              src->uts_size = sizeof(ctx->uts);
  src->time_ns = (uint64_t)(uintptr_t)&ctx->time_ns;      src->time_ns_size = sizeof(ctx->time_ns);
  src->pid_ns = (uint64_t)(uintptr_t)&ctx->pid_ns;        src->pid_ns_size = sizeof(ctx->pid_ns);
  src->mount = (uint64_t)(uintptr_t)&ctx->mount;          src->mount_size = sizeof(ctx->mount);
  src->fd_policy = (uint64_t)(uintptr_t)&ctx->fd_policy;  src->fd_policy_size = sizeof(ctx->fd_policy);
  src->patch_table = (uint64_t)(uintptr_t)ctx->patch_table;
  src->patch_table_size = sizeof(struct ayana_patch_table);
  src->vexec_path = (uint64_t)(uintptr_t)ctx->vexec_path;
  src->nnp_addr = (uint64_t)(uintptr_t)&ctx->virt_no_new_privs;
  src->dumpable_addr = (uint64_t)(uintptr_t)&ctx->virt_dumpable;
  src->generation_addr = (uint64_t)(uintptr_t)&ctx->generation;
  src->keyrings_addr = (uint64_t)(uintptr_t)&ctx->keyrings;
  src->fanotify_addr = (uint64_t)(uintptr_t)&ctx->fanotify;
  src->size = sizeof(*src);
  src->magic = AYANA_COLD_SRC_MAGIC;
  __atomic_store_n(&t->header->cold_src, (uint64_t)(uintptr_t)src, __ATOMIC_RELEASE);
}

/* prctl in a container with snapshots: the CPU shows no pointer authentication
 * there, and attributes the keeper cannot read back from outside are noted.
 * Returns non-zero if the request must fail with -EINVAL. */
static int cold_prctl(struct ayana_thread *t, int opt, long arg) {
  if (!cold_is_on(t)) return 0;
  switch (opt) {
    case 54: case 60: case 61: /* PR_PAC_RESET_KEYS, PR_PAC_{SET,GET}_ENABLED_KEYS */
      return 1;
    case 1:                     /* PR_SET_PDEATHSIG */
    case 36:                    /* PR_SET_CHILD_SUBREAPER */
      if (arg == 0L) return 0;
      break;
    case 2: case 3: case 4: case 5: case 7: case 8: case 9: case 11: case 13:
    case 15: case 16: case 19: case 21: case 23: case 25: case 27: case 30:
    case 34: case 37: case 38: case 39: case 40: case 42: case 46: case 51:
    case 52: case 56:           /* getters, and state the snapshot carries */
    case 0x53564d41:            /* PR_SET_VMA: only names mappings */
    case 0x59616d61:            /* PR_SET_PTRACER */
      return 0;
    default: break;
  }
  __atomic_fetch_or(&t->header->cold_block, AYANA_COLD_BLK_PRCTL, __ATOMIC_RELEASE);
  return 0;
}

/* The few calls the kernel normally gets directly (AYANA_COLD_RAW_TRAPS). */
void ayana_min_cold_note(struct ayana_thread *t, long nr, const long args[6]) {
  uint64_t set = 0ULL, clear = 0ULL;
  if (!cold_is_on(t)) return;
  if (nr == 0L) {
    set = AYANA_COLD_BLK_AIO;
  } else if (nr == 283L) {
    if (args[0] != 0L) set = AYANA_COLD_BLK_MEMBAR; /* anything but QUERY */
  } else if (nr == 92L) {
    if ((uint32_t)args[0] != 0xffffffffu) set = AYANA_COLD_BLK_PERSONA;
  } else if (nr == 107L) {
    set = AYANA_COLD_BLK_TIMER;
  } else if (nr == 103L && args[0] >= 0L && args[0] <= 2L && args[1] != 0L) {
    int64_t it[4];
    if (t->ops->copy_from_user(it, (const void *)(uintptr_t)args[1], sizeof(it)) != 0) return;
    uint64_t bit = AYANA_COLD_BLK_ITIMER << (uint32_t)args[0];
    if (it[2] != 0 || it[3] != 0) set = bit;
    else clear = bit;
  }
  if (set != 0ULL) __atomic_fetch_or(&t->header->cold_block, set, __ATOMIC_RELEASE);
  if (clear != 0ULL) __atomic_fetch_and(&t->header->cold_block, ~clear, __ATOMIC_RELEASE);
}

static char *cold_put_dec(char *p, uint32_t v) {
  char d[12];
  int n = 0;
  do { d[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v != 0u);
  while (n > 0) *p++ = d[--n];
  return p;
}

static char *cold_put_str(char *p, const char *s) {
  while (*s) *p++ = *s++;
  return p;
}

/* When the app is killed its process, which holds the terminal, goes first and
 * the container a moment later. In between a shell hears of the hangup and would
 * write its history, and with that spoil its own snapshot. So the first change
 * after a snapshot waits a little if the terminal is gone: either the kill comes
 * and nothing was changed, or only the terminal was closed and life goes on. */
#define COLD_HANGUP_WAIT_MS 3000ULL
static __attribute__((noinline)) void cold_wait_if_hung_up(struct ayana_thread *t) {
  uint8_t tio[64];
  int hung = 0;
  for (long fd = 0; fd < 3 && !hung; fd++) {
    /* Only a terminal that was hung up answers EIO; no terminal is ENOTTY. */
    hung = t->ops->gate(NR_IOCTL, fd, 0x5401L /* TCGETS */, (long)(uintptr_t)tio, 0, 0, 0) == -5L;
  }
  if (!hung) return;
  int64_t ts[2] = { 0, 0 };
  (void)t->ops->gate(NR_CLOCK_GETTIME, 1L, (long)(uintptr_t)ts, 0, 0, 0, 0);
  uint64_t end = (uint64_t)ts[0] * 1000ULL + (uint64_t)ts[1] / 1000000ULL + COLD_HANGUP_WAIT_MS;
  for (uint32_t i = 0u; i < 1000u; i++) { /* signals cut the sleep short */
    (void)t->ops->gate(NR_CLOCK_GETTIME, 1L, (long)(uintptr_t)ts, 0, 0, 0, 0);
    if ((uint64_t)ts[0] * 1000ULL + (uint64_t)ts[1] / 1000000ULL >= end) return;
    int64_t nap[2] = { 0, 50000000 };
    (void)t->ops->gate(NR_NANOSLEEP, (long)(uintptr_t)nap, 0, 0, 0, 0, 0);
  }
}

/* Record on the disk that the process named by header->cold_word changed files
 * after that snapshot, so that it is never resumed from it. The record is made
 * before the change; if it cannot be made, the name of the snapshot to resume
 * from is removed: that needs no room, and it is on the disk before a process
 * runs on. The process's own memory would not do: it is gone when the app is
 * killed. */
static __attribute__((noinline))
void cold_mark_changed(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  if (__atomic_load_n(&t->header->cold_word, __ATOMIC_ACQUIRE) != 0ULL) cold_wait_if_hung_up(t);
  for (int round = 0; round < 4; round++) {
    uint64_t w = __atomic_load_n(&t->header->cold_word, __ATOMIC_ACQUIRE);
    if (w == 0ULL) return;
    char name[80];
    char *p = cold_put_str(name, ".ayana/snapshots/" AYANA_COLD_CHANGED_PREFIX);
    p = cold_put_dec(p, (uint32_t)(w >> 32));
    *p++ = '_';
    p = cold_put_dec(p, (uint32_t)w);
    *p = '\0';
    long fd = t->ops->gate(NR_OPENAT, (long)ctx->mount.root_fd, (long)(uintptr_t)name,
                           1L | O_CREAT_VAL | 0200L /* O_EXCL */ | O_NOFOLLOW_VAL | O_CLOEXEC_VAL,
                           0600L, 0, 0);
    if (fd >= 0) {
      t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
    } else if (fd != -17L /* EEXIST */) {
      p = cold_put_str(name, ".ayana/snapshots/" AYANA_COLD_CURRENT_NAME);
      *p = '\0';
      (void)t->ops->gate(NR_UNLINKAT, (long)ctx->mount.root_fd, (long)(uintptr_t)name, 0, 0, 0, 0);
    }
    uint64_t was = w;
    if (__atomic_compare_exchange_n(&t->header->cold_word, &was, 0ULL, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      return;
    }
    /* A newer snapshot was taken meanwhile: record it for that one too. */
  }
}

/* Opening for reading, and the devices and control files below, leave the disk
 * as it is. Not /proc/self/fd or /dev/fd: they reopen files. */
static __attribute__((noinline))
int cold_open_is_harmless(struct ayana_thread *t, long nr, const long args[6]) {
  static const char *const ok[] = {
    "/dev/null", "/dev/tty", "/dev/zero", "/dev/full", "/dev/random", "/dev/urandom",
    "/dev/ptmx", "/dev/pts/", "/proc/ayana/", "/proc/sys/",
  };
  uint64_t fl = (uint64_t)args[2];
  if (nr == NR_OPENAT2 &&
      t->ops->copy_from_user(&fl, (const void *)(uintptr_t)args[2], sizeof(fl)) != 0) {
    return 0;
  }
  if ((fl & (3ULL | (uint64_t)O_CREAT_VAL | 01000ULL /* O_TRUNC */ | 020000000ULL)) == 0ULL) return 1;
  char pfx[64];
  long n = t->ops->copy_str_from_user(pfx, (const char *)(uintptr_t)args[1], sizeof(pfx));
  if (n < 0) return n == -E_FAULT; /* the open fails the same way */
  for (long i = 0; i + 1 < n; i++) {
    if (pfx[i] == '.' && pfx[i + 1] == '.') return 0;
  }
  for (uint32_t i = 0u; i < sizeof(ok) / sizeof(ok[0]); i++) {
    size_t k = ayana_strlen(ok[i]);
    if (ayana_strncmp(pfx, ok[i], k) == 0 && (ok[i][k - 1u] == '/' || pfx[k] == '\0')) return 1;
  }
  return 0;
}

static __attribute__((noinline))
void cold_note_disk(struct ayana_thread *t, struct ayana_min_ctx *ctx, long nr, const long args[6]) {
  if (!ctx) return;
  if ((nr == NR_OPENAT || nr == NR_OPENAT2) && cold_open_is_harmless(t, nr, args)) return;
  cold_mark_changed(t, ctx);
}

/* The first process of a session ends by itself: its snapshot is history. */
void ayana_min_cold_note_root_end(struct ayana_thread *t) {
  if (!t || !t->engine_ctx || !t->header || t->is_vfork_child) return;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  if (t->pid_virt != 1u && ctx->pid_ns.ppid_virt != 0u) return;
  if ((uint32_t)__atomic_load_n(&t->header->cold_word, __ATOMIC_ACQUIRE) != t->pid_virt) return;
  cold_mark_changed(t, ctx);
}

/* Restore: put the saved per-process runtime state in place of the state this
 * process got at its start. Runs before the program's memory is laid out. */
long ayana_min_cold_apply(struct ayana_thread *t, const struct ayana_cold_proc *p,
                          const struct ayana_cold_cred *cr, const struct ayana_cold_sig *sg,
                          const struct ayana_cold_thread *th, const char *exe, uint32_t exe_len,
                          const char *chroot_prefix, uint32_t chroot_len) {
  if (!t || !t->engine_ctx || !t->sig_state) return -E_INVAL;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  if (exe_len >= sizeof(ctx->vexec_path) || chroot_len >= sizeof(ctx->mount.chroot_prefix)) {
    return -E_INVAL;
  }
  ayana_memcpy(ctx->vexec_path, exe, exe_len);
  ctx->vexec_path[exe_len] = '\0';
  ayana_memcpy(ctx->mount.chroot_prefix, chroot_prefix, chroot_len);
  ctx->mount.chroot_prefix[chroot_len] = '\0';

  ctx->creds.ruid = cr->ruid; ctx->creds.euid = cr->euid;
  ctx->creds.suid = cr->suid; ctx->creds.fsuid = cr->fsuid;
  ctx->creds.rgid = cr->rgid; ctx->creds.egid = cr->egid;
  ctx->creds.sgid = cr->sgid; ctx->creds.fsgid = cr->fsgid;
  ctx->creds.ngroups = (cr->ngroups <= AYANA_MAX_GROUPS) ? cr->ngroups : AYANA_MAX_GROUPS;
  for (uint32_t i = 0u; i < ctx->creds.ngroups; i++) ctx->creds.groups[i] = cr->groups[i];
  ctx->creds.keep_caps = cr->keep_caps;
  ctx->creds.cap_eff = cr->cap_eff; ctx->creds.cap_prm = cr->cap_prm;
  ctx->creds.cap_inh = cr->cap_inh; ctx->creds.cap_bnd = cr->cap_bnd;
  ctx->creds.cap_amb = cr->cap_amb;

  ctx->brk.base = p->brk_base;
  ctx->brk.cur = p->brk_cur;
  ctx->brk.mapped_end = p->brk_mapped_end;
  ayana_memcpy(ctx->uts.nodename, p->nodename, sizeof(ctx->uts.nodename));
  ayana_memcpy(ctx->uts.domainname, p->domainname, sizeof(ctx->uts.domainname));
  ctx->uts.nodename[sizeof(ctx->uts.nodename) - 1u] = '\0';
  ctx->uts.domainname[sizeof(ctx->uts.domainname) - 1u] = '\0';
  ctx->time_ns.monotonic_off_ns = p->time_mono_off_ns;
  ctx->time_ns.boottime_off_ns = p->time_boot_off_ns;
  ctx->time_ns.realtime_off_ns = p->time_real_off_ns;
  sync_time_cond_flag(t, ctx);
  ctx->virt_no_new_privs = p->no_new_privs ? 1u : 0u;
  ctx->virt_dumpable = p->dumpable ? 1u : 0u;
  ctx->generation = p->generation;
  if (p->nofile_max < ctx->fd_policy.virt_max) ctx->fd_policy.virt_max = p->nofile_max;
  ctx->fd_policy.virt_cur = (p->nofile_cur < ctx->fd_policy.virt_max) ? p->nofile_cur
                                                                      : ctx->fd_policy.virt_max;

  ayana_min_update_pid_virt(t, p->vpid);
  ctx->pid_ns.ppid_virt = p->seen_ppid;
  ctx->pid_ns.pgid_virt = p->pgid_virt;
  ctx->pid_ns.sid_virt = p->sid_virt;
  if ((t->cond_flags & AYANA_COND_PID_TRANS) == 0u) {
    uint32_t old_c = t->cond_flags;
    t->cond_flags = old_c | AYANA_COND_PID_TRANS;
    update_dispatch_protected(t, ctx, old_c, t->cond_flags);
  }

  /* Dispositions: through the same path a program's own call takes. */
  for (int s = 1; s <= (int)AYANA_NSIG; s++) {
    if (s == AYANA_SIGKILL || s == AYANA_SIGSTOP) continue;
    long r = ayana_sig_rt_sigaction(t, &ctx->sig_table, s, &sg->act[s - 1], NULL, 8ULL,
                                    ctx->sig_trampoline_addr, NR_RT_SIGACTION);
    if (r < 0) return r;
  }
  struct ayana_thread_sig_state *ts = (struct ayana_thread_sig_state *)t->sig_state;
  ts->virt_mask = th->sig_mask & ~AYANA_SIG_UNCATCHABLE_MASK;
  ts->virt_altstack.ss_sp = th->alt_sp;
  ts->virt_altstack.ss_size = th->alt_size;
  ts->virt_altstack.ss_flags = (int32_t)th->alt_flags;
  ts->has_saved_mask = 0u;
  t->robust_list_head = th->robust_head;
  t->robust_list_len = th->robust_len;
  sync_public_state(t, ctx);
  struct ayana_keeper_ident id;
  fill_ident(t, ctx, &id);
  keeper_sync_proc(t, AYANA_KOP_PROC_SETCRED, 0ULL, 0ULL, &id);
  return 0;
}

static long handle_prctl(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  int opt = (int)args[0];
  if (cold_prctl(t, opt, args[1]) != 0) return -E_INVAL;
  if (opt == PR_SET_NO_NEW_PRIVS_OP) {
    if (args[1] != 1L || args[2] != 0L || args[3] != 0L || args[4] != 0L) return -E_INVAL;
    if (t->is_vfork_child) {
      t->vfork.virt_no_new_privs = 1u;
    } else {
      ctx->virt_no_new_privs = 1u;
      sync_public_state(t, ctx);
    }
    return 0;
  }
  if (opt == PR_GET_NO_NEW_PRIVS_OP) {
    return (long)(t->is_vfork_child ? t->vfork.virt_no_new_privs : ctx->virt_no_new_privs);
  }
  if (opt == PR_SET_DUMPABLE_OP) {
    if (args[1] != 0L && args[1] != 1L) return -E_INVAL;
    if (t->is_vfork_child) {
      t->vfork.virt_dumpable = (uint32_t)args[1];
    } else {
      ctx->virt_dumpable = (uint32_t)args[1];
      sync_public_state(t, ctx);
    }
    return 0;
  }
  if (opt == PR_GET_DUMPABLE_OP) {
    return (long)(t->is_vfork_child ? t->vfork.virt_dumpable : ctx->virt_dumpable);
  }
  if (opt == PR_GET_KEEPCAPS_OP) {
    return (long)cur_creds(t, ctx)->keep_caps;
  }
  if (opt == PR_SET_KEEPCAPS_OP) {
    if (args[1] != 0L && args[1] != 1L) return -E_INVAL;
    cur_creds(t, ctx)->keep_caps = (uint32_t)args[1];
    return 0;
  }
  if (opt == PR_GET_SECCOMP_OP) {
    return (long)ctx->prog_seccomp.mode;
  }
  if (opt == PR_SET_SECCOMP_OP) {
    if (args[1] == 2L) {
      return install_prog_filter(t, ctx, 0u, (const void *)(uintptr_t)args[2]);
    }
    return -E_INVAL;
  }
  return t->ops->gate(NR_PRCTL, args[0], args[1], args[2], args[3], args[4], args[5]);
}

static __attribute__((noinline))
void sync_uts_from_shstate(struct ayana_min_ctx *ctx) {
  if (!ctx || !ctx->shstate.base) return;
  struct ayana_sh_ns ns;
  if (ayana_shstate_read_cell(&ctx->shstate, AYANA_TBL_NAMESPACES, 0u, &ns, sizeof(ns)) > 0 &&
      ns.ns_id == ctx->uts.ns_id) {
    if (ns.uts_nodename[0] != '\0') {
      size_t n = ayana_strnlen(ns.uts_nodename, AYANA_UTS_NAME_LEN - 1u);
      ayana_memcpy(ctx->uts.nodename, ns.uts_nodename, n);
      ctx->uts.nodename[n] = '\0';
    }
    if (ns.uts_domainname[0] != '\0') {
      size_t n = ayana_strnlen(ns.uts_domainname, AYANA_UTS_NAME_LEN - 1u);
      ayana_memcpy(ctx->uts.domainname, ns.uts_domainname, n);
      ctx->uts.domainname[n] = '\0';
    }
  }
}

static __attribute__((noinline))
void push_uts_to_keeper(struct ayana_thread *t, const struct ayana_min_ctx *ctx,
                        uint32_t is_domain, const char *val) {
  if (!t || !ctx || ctx->uts.ns_id != 1u || !val || !t->keeper_conn) return;
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (kc->fd < 0) return;
  size_t len = ayana_strnlen(val, AYANA_UTS_NAME_LEN - 1u);
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_UTS_SET;
  req.flags = is_domain ? 1u : 0u;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  (void)ayana_keeper_conn_rpc_io(kc, &req, val, (uint32_t)len, &rep,
                                 NULL, 0u, NULL, NULL, t->ops->gate, &mnrs);
}

static __attribute__((noinline))
long handle_uname_fallback(struct ayana_thread *t, struct ayana_min_ctx *ctx, void *user_buf) {
  long r = t->ops->gate(NR_UNAME, (long)(uintptr_t)user_buf, 0, 0, 0, 0, 0);
  if (r == 0 && ctx) {
    sync_uts_from_shstate(ctx);
    uint8_t *ub = (uint8_t *)user_buf;
    if (ctx->uts.nodename[0] != '\0') {
      t->ops->copy_to_user(ub + offsetof(struct ayana_utsname, nodename),
                           ctx->uts.nodename, AYANA_UTS_NAME_LEN);
    }
    if (ctx->uts.domainname[0] != '\0') {
      t->ops->copy_to_user(ub + offsetof(struct ayana_utsname, domainname),
                           ctx->uts.domainname, AYANA_UTS_NAME_LEN);
    }
  }
  return r;
}

static __attribute__((noinline))
long handle_uname(struct ayana_thread *t, struct ayana_min_ctx *ctx, void *user_buf) {
  if (!user_buf) return -E_FAULT;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return handle_uname_fallback(t, ctx, user_buf);
  struct ayana_utsname *u = (struct ayana_utsname *)ayana_arena_alloc(ar, sizeof(*u));
  if (!u) return handle_uname_fallback(t, ctx, user_buf);
  long r = t->ops->gate(NR_UNAME, (long)(uintptr_t)u, 0, 0, 0, 0, 0);
  if (r == 0) {
    if (ctx) { sync_uts_from_shstate(ctx); ayana_uts_apply(&ctx->uts, u); }
    long cr = t->ops->copy_to_user(user_buf, u, sizeof(*u));
    if (cr < 0) r = cr;
  }
  ayana_arena_free(ar, u, sizeof(*u));
  return r;
}

static long handle_rlimit(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          long nr, const long args[6]) {
  uint64_t cur_v = t->is_vfork_child ? t->vfork.rlimit_nofile_cur : ctx->fd_policy.virt_cur;
  uint64_t max_v = t->is_vfork_child ? t->vfork.rlimit_nofile_max : ctx->fd_policy.virt_max;
  int can_raise = ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_RESOURCE);

  if (nr == NR_GETRLIMIT) {
    if (args[0] == RLIMIT_NOFILE_NUM) {
      struct ayana_rlimit64 rl = {cur_v, max_v};
      long cr = t->ops->copy_to_user((void *)(uintptr_t)args[1], &rl, sizeof(rl));
      return cr < 0 ? cr : 0;
    }
    if (is_platform_blocked(t, nr)) return -E_NOSYS;
    return t->ops->gate(nr, args[0], args[1], args[2], args[3], args[4], args[5]);
  }
  if (nr == NR_SETRLIMIT) {
    if (args[0] == RLIMIT_NOFILE_NUM) {
      struct ayana_rlimit64 rl;
      long cr = t->ops->copy_from_user(&rl, (const void *)(uintptr_t)args[1], sizeof(rl));
      if (cr < 0) return cr;
      if (t->is_vfork_child) {
        if (rl.rlim_cur > rl.rlim_max) return -E_INVAL;
        if (rl.rlim_max > t->vfork.rlimit_nofile_max && !can_raise) return -E_PERM;
        t->vfork.rlimit_nofile_cur = rl.rlim_cur;
        t->vfork.rlimit_nofile_max = rl.rlim_max;
        return 0;
      }
      long sr = ayana_fd_policy_setrlimit(&ctx->fd_policy, rl.rlim_cur, rl.rlim_max, can_raise);
      if (sr == 0) sync_public_state(t, ctx);
      return sr;
    }
    return t->ops->gate(nr, args[0], args[1], args[2], args[3], args[4], args[5]);
  }
  if ((args[0] == 0 || (uint32_t)args[0] == t->pid_virt) && args[1] == RLIMIT_NOFILE_NUM) {
    struct ayana_rlimit64 old_rl = {cur_v, max_v};
    struct ayana_rlimit64 new_rl;
    int has_new = (args[2] != 0);
    if (has_new) {
      long cr = t->ops->copy_from_user(&new_rl, (const void *)(uintptr_t)args[2], sizeof(new_rl));
      if (cr < 0) return cr;
    }
    if (args[3] != 0) {
      long cr = t->ops->copy_to_user((void *)(uintptr_t)args[3], &old_rl, sizeof(old_rl));
      if (cr < 0) return cr;
    }
    if (has_new) {
      if (t->is_vfork_child) {
        if (new_rl.rlim_cur > new_rl.rlim_max) return -E_INVAL;
        if (new_rl.rlim_max > t->vfork.rlimit_nofile_max && !can_raise) return -E_PERM;
        t->vfork.rlimit_nofile_cur = new_rl.rlim_cur;
        t->vfork.rlimit_nofile_max = new_rl.rlim_max;
        return 0;
      }
      long sr = ayana_fd_policy_setrlimit(&ctx->fd_policy, new_rl.rlim_cur, new_rl.rlim_max, can_raise);
      if (sr < 0) return sr;
      sync_public_state(t, ctx);
    }
    return 0;
  }
  if (nr == NR_PRLIMIT64) {
    int32_t vpid = (int32_t)args[0];
    long rpid = (long)vpid;
    if (vpid > 0) {
      if ((uint32_t)vpid == cur_pid(t, ctx)->pid_virt || (uint32_t)vpid == t->pid_virt) {
        rpid = 0L;
      } else {
        uint32_t tr = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)vpid);
        if (tr == 0u) return -E_SRCH;
        rpid = (long)tr;
      }
    }
    return t->ops->gate(nr, rpid, args[1], args[2], args[3], args[4], args[5]);
  }
  return t->ops->gate(nr, args[0], args[1], args[2], args[3], args[4], args[5]);
}

static __attribute__((noinline))
long handle_cred_change(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                        long nr, const long args[6]) {
  struct ayana_creds *c = cur_creds(t, ctx);
  struct ayana_keeper_ident before, after;
  fill_ident(t, ctx, &before);
  uint32_t a = (uint32_t)args[0], b = (uint32_t)args[1], d = (uint32_t)args[2];
  long r;
  switch (nr) {
    case NR_SETUID:    r = ayana_creds_setuid(c, a); break;
    case NR_SETGID:    r = ayana_creds_setgid(c, a); break;
    case NR_SETREUID:  r = ayana_creds_setreuid(c, a, b); break;
    case NR_SETREGID:  r = ayana_creds_setregid(c, a, b); break;
    case NR_SETRESUID: r = ayana_creds_setresuid(c, a, b, d); break;
    case NR_SETRESGID: r = ayana_creds_setresgid(c, a, b, d); break;
    case NR_SETFSUID:  r = ayana_creds_setfsuid(c, a); break;
    default:           r = ayana_creds_setfsgid(c, a); break;
  }
  fill_ident(t, ctx, &after);
  if (ayana_memcmp(&before, &after, sizeof(before)) != 0) {
    keeper_sync_proc(t, AYANA_KOP_PROC_SETCRED, 0ULL, 0ULL, &after);
  }
  return r;
}

static long handle_user_ns_syscalls(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                    long nr, const long args[6], int *handled) {
  *handled = 1;
  switch (nr) {
    case NR_GETUID:  return (long)cur_creds(t, ctx)->ruid;
    case NR_GETEUID: return (long)cur_creds(t, ctx)->euid;
    case NR_GETGID:  return (long)cur_creds(t, ctx)->rgid;
    case NR_GETEGID: return (long)cur_creds(t, ctx)->egid;
    case NR_GETRESUID:
      return ayana_creds_getresuid(cur_creds(t, ctx), t, (void *)(uintptr_t)args[0],
                                   (void *)(uintptr_t)args[1], (void *)(uintptr_t)args[2]);
    case NR_GETRESGID:
      return ayana_creds_getresgid(cur_creds(t, ctx), t, (void *)(uintptr_t)args[0],
                                   (void *)(uintptr_t)args[1], (void *)(uintptr_t)args[2]);
    case NR_SETUID: case NR_SETGID: case NR_SETREUID: case NR_SETREGID:
    case NR_SETRESUID: case NR_SETRESGID: case NR_SETFSUID: case NR_SETFSGID:
      return handle_cred_change(t, ctx, nr, args);
    case NR_GETGROUPS: return ayana_creds_getgroups(cur_creds(t, ctx), t, args[0], (void *)(uintptr_t)args[1]);
    case NR_SETGROUPS: return ayana_creds_setgroups(cur_creds(t, ctx), t, args[0], (const void *)(uintptr_t)args[1]);
    case NR_CAPGET:    return ayana_creds_capget(cur_creds(t, ctx), t, (void *)(uintptr_t)args[0], (void *)(uintptr_t)args[1]);
    case NR_CAPSET:    return ayana_creds_capset(cur_creds(t, ctx), t, (void *)(uintptr_t)args[0], (const void *)(uintptr_t)args[1]);
    default:
      *handled = 0;
      return 0;
  }
}

static __attribute__((noinline))
long handle_setpgid(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  uint32_t rpid = 0u, vpgid = 0u;
  long r = ayana_pid_setpgid(cur_pid(t, ctx), &ctx->shstate, (uint32_t)args[0], (uint32_t)args[1],
                             t->ops->gate, NR_SETPGID, NR_GETPGID, &rpid, &vpgid);
  if (r == 0) keeper_sync_proc(t, AYANA_KOP_PROC_SETPGID, (uint64_t)vpgid, (uint64_t)rpid, NULL);
  return r;
}

static __attribute__((noinline))
long handle_setsid(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  long r = ayana_pid_setsid(cur_pid(t, ctx), t->ops->gate, NR_SETSID);
  if (r > 0) keeper_sync_proc(t, AYANA_KOP_PROC_SETSID, 0ULL, 0ULL, NULL);
  return r;
}

static long handle_pid_ns_syscalls(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                   long nr, const long args[6], int *handled) {
  *handled = 1;
  switch (nr) {
    case NR_GETPID:
      return (long)cur_pid(t, ctx)->pid_virt;
    case NR_GETPPID:
      if (cur_pid(t, ctx)->ppid_virt != 0u) return (long)cur_pid(t, ctx)->ppid_virt;
      if (cur_pid(t, ctx)->is_init) return 0;
      return t->ops->gate(NR_GETPPID, 0, 0, 0, 0, 0, 0);
    case NR_GETTID:
      return (long)t->tid_virt;
    case NR_GETPGID:
      return ayana_pid_getpgid(cur_pid(t, ctx), &ctx->shstate, (uint32_t)args[0],
                               t->ops->gate, NR_GETPGID);
    case NR_SETPGID:
      return handle_setpgid(t, ctx, args);
    case NR_GETSID:
      return ayana_pid_getsid(cur_pid(t, ctx), &ctx->shstate, (uint32_t)args[0],
                              t->ops->gate, NR_GETSID);
    case NR_SETSID:
      return handle_setsid(t, ctx);
    case NR_KILL:
      return ayana_pid_kill(t, cur_pid(t, ctx), &ctx->shstate, (int32_t)args[0], (int)args[1],
                            cur_creds(t, ctx)->ruid, cur_creds(t, ctx)->euid,
                            ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_KILL),
                            NR_KILL);
    case NR_TKILL: {
      int32_t tid32 = (int32_t)args[0];
      if (tid32 <= 0) return -E_INVAL;
      uint32_t vtid = (uint32_t)tid32;
      if (vtid == t->tid_virt) {
        return t->ops->gate(NR_TGKILL, (long)cur_pid(t, ctx)->pid_real, (long)t->tid_real, args[1], 0, 0, 0);
      }
      /* Try own process thread group first (kernel rejects non-member tids safely). */
      long r = t->ops->gate(NR_TGKILL, (long)cur_pid(t, ctx)->pid_real, (long)vtid, args[1], 0, 0, 0);
      if (r != -3 /* -ESRCH */) return r;
      uint32_t rtid = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, vtid);
      if (rtid == 0u) return -3;
      return t->ops->gate(NR_TGKILL, (long)rtid, (long)rtid, args[1], 0, 0, 0);
    }
    case NR_TGKILL: {
      int32_t tgid32 = (int32_t)args[0];
      int32_t tid32 = (int32_t)args[1];
      if (tgid32 <= 0 || tid32 <= 0) return -E_INVAL;
      uint32_t rtgid = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)tgid32);
      if (rtgid == 0u) return -3 /* -ESRCH */;
      uint32_t rtid;
      if (rtgid == cur_pid(t, ctx)->pid_real) {
        rtid = ((uint32_t)args[1] == t->tid_virt) ? t->tid_real : (uint32_t)args[1];
      } else {
        rtid = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)args[1]);
        if (rtid == 0u) return -3 /* -ESRCH */;
      }
      return t->ops->gate(NR_TGKILL, (long)rtgid, (long)rtid, args[2], 0, 0, 0);
    }
    default:
      *handled = 0;
      return 0;
  }
}


static inline void sync_shstate_if_grown(struct ayana_thread *t, struct ayana_min_ctx *ctx) {
  if (!ctx || !ctx->shstate.base || !t || !t->ops || !t->ops->gate) return;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)ctx->shstate.base;
  uint64_t want = __atomic_load_n(&hdr->file_size, __ATOMIC_ACQUIRE);
  uint64_t cur = __atomic_load_n(&ctx->shstate.mapped_size, __ATOMIC_ACQUIRE);
  if (want > cur) {
    struct ayana_shstate_syscalls snrs = { NR_MMAP, NR_MUNMAP };
    (void)ayana_shstate_check_remap(&ctx->shstate, t->ops->gate, &snrs);
  }
}

uint32_t ayana_min_cgroup_flags(struct ayana_thread *t) {
  if (!t || !t->engine_ctx) return 0u;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  sync_shstate_if_grown(t, ctx);
  return ayana_shstate_cgroup_flags(&ctx->shstate);
}

static int translate_vpid_arg(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                              int32_t vpid, long *out_rpid) {
  if (vpid <= 0) {
    *out_rpid = (long)vpid;
    return 0;
  }
  uint32_t u = (uint32_t)vpid;
  if (u == t->tid_virt) {
    *out_rpid = (long)t->tid_real;
    return 0;
  }
  if (u == cur_pid(t, ctx)->pid_virt || u == t->pid_virt) {
    *out_rpid = (long)cur_pid(t, ctx)->pid_real;
    return 0;
  }
  sync_shstate_if_grown(t, ctx);
  uint32_t r = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, u);
  if (r == 0u) return -E_SRCH;
  *out_rpid = (long)r;
  return 0;
}

static uint32_t vpgid_to_real(struct ayana_thread *t, struct ayana_min_ctx *ctx, uint32_t vpgid) {
  sync_shstate_if_grown(t, ctx);
  return ayana_pid_pgid_v2r(cur_pid(t, ctx), &ctx->shstate, vpgid, t->ops->gate, NR_GETPGID);
}

static int translate_vpgid_arg(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                               int32_t vpgid, long *out_rpgid) {
  if (vpgid <= 0) {
    *out_rpgid = (long)vpgid;
    return 0;
  }
  uint32_t r = vpgid_to_real(t, ctx, (uint32_t)vpgid);
  if (r == 0u) return -E_SRCH;
  *out_rpgid = (long)r;
  return 0;
}

enum ayana_pid_rule_kind {
  PID_RULE_A0_PID = 1,
  PID_RULE_A0_A1_PID = 2,
  PID_RULE_A0_TGID_A1_TID = 3,
  PID_RULE_PRIO = 4,
  PID_RULE_IOPRIO = 5,
  PID_RULE_PTRACE = 6,
};

struct ayana_pid_arg_rule {
  uint16_t nr;
  uint8_t  kind;
  uint8_t  returns_fd;
};

static const struct ayana_pid_arg_rule g_pid_arg_rules[] = {
  { NR_IOPRIO_SET,            PID_RULE_IOPRIO,         0u },
  { NR_IOPRIO_GET,            PID_RULE_IOPRIO,         0u },
  { NR_PTRACE,                PID_RULE_PTRACE,         0u },
  { NR_SCHED_SETPARAM,        PID_RULE_A0_PID,         0u },
  { NR_SCHED_SETSCHEDULER,    PID_RULE_A0_PID,         0u },
  { NR_SCHED_GETSCHEDULER,    PID_RULE_A0_PID,         0u },
  { NR_SCHED_GETPARAM,        PID_RULE_A0_PID,         0u },
  { NR_SCHED_SETAFFINITY,     PID_RULE_A0_PID,         0u },
  { NR_SCHED_GETAFFINITY,     PID_RULE_A0_PID,         0u },
  { NR_SCHED_RR_GET_INTERVAL, PID_RULE_A0_PID,         0u },
  { NR_RT_SIGQUEUEINFO,       PID_RULE_A0_PID,         0u },
  { NR_SETPRIORITY,           PID_RULE_PRIO,           0u },
  { NR_GETPRIORITY,           PID_RULE_PRIO,           0u },
  { NR_RT_TGSIGQUEUEINFO,     PID_RULE_A0_TGID_A1_TID, 0u },
  { NR_PROCESS_VM_READV,      PID_RULE_A0_PID,         0u },
  { NR_PROCESS_VM_WRITEV,     PID_RULE_A0_PID,         0u },
  { NR_KCMP,                  PID_RULE_A0_A1_PID,      0u },
  { NR_SCHED_SETATTR,         PID_RULE_A0_PID,         0u },
  { NR_SCHED_GETATTR,         PID_RULE_A0_PID,         0u },
  { NR_PIDFD_OPEN,            PID_RULE_A0_PID,         1u },
};

static __attribute__((noinline))
long handle_pid_arg_syscalls(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                             long nr, const long args[6], int *handled) {
  *handled = 0;
  const struct ayana_pid_arg_rule *rule = NULL;
  uint32_t nrules = (uint32_t)(sizeof(g_pid_arg_rules) / sizeof(g_pid_arg_rules[0]));
  for (uint32_t i = 0; i < nrules; i++) {
    if ((long)g_pid_arg_rules[i].nr == nr) {
      rule = &g_pid_arg_rules[i];
      break;
    }
  }
  if (!rule) return 0;
  *handled = 1;

  long x[6];
  for (int i = 0; i < 6; i++) x[i] = args[i];

  if (rule->kind == PID_RULE_A0_PID) {
    int tr = translate_vpid_arg(t, ctx, (int32_t)x[0], &x[0]);
    if (tr < 0) return tr;
  } else if (rule->kind == PID_RULE_A0_A1_PID) {
    int tr0 = translate_vpid_arg(t, ctx, (int32_t)x[0], &x[0]);
    if (tr0 < 0) return tr0;
    int tr1 = translate_vpid_arg(t, ctx, (int32_t)x[1], &x[1]);
    if (tr1 < 0) return tr1;
  } else if (rule->kind == PID_RULE_A0_TGID_A1_TID) {
    int32_t tgid32 = (int32_t)x[0];
    int32_t tid32 = (int32_t)x[1];
    if (tgid32 > 0) {
      int tr0 = translate_vpid_arg(t, ctx, tgid32, &x[0]);
      if (tr0 < 0) return tr0;
    }
    if (tid32 > 0) {
      if (x[0] == (long)cur_pid(t, ctx)->pid_real) {
        x[1] = ((uint32_t)tid32 == t->tid_virt) ? (long)t->tid_real : (long)(uint32_t)tid32;
      } else {
        int tr1 = translate_vpid_arg(t, ctx, tid32, &x[1]);
        if (tr1 < 0) return tr1;
      }
    }
  } else if (rule->kind == PID_RULE_PRIO) {
    int32_t which = (int32_t)x[0];
    if (which == PRIO_PROCESS_VAL) {
      int tr = translate_vpid_arg(t, ctx, (int32_t)x[1], &x[1]);
      if (tr < 0) return tr;
    } else if (which == PRIO_PGRP_VAL) {
      int tr = translate_vpgid_arg(t, ctx, (int32_t)x[1], &x[1]);
      if (tr < 0) return tr;
    }
  } else if (rule->kind == PID_RULE_IOPRIO) {
    int32_t which = (int32_t)x[0];
    if (which == IOPRIO_WHO_PROC_VAL) {
      int tr = translate_vpid_arg(t, ctx, (int32_t)x[1], &x[1]);
      if (tr < 0) return tr;
    } else if (which == IOPRIO_WHO_PGRP_VAL) {
      int tr = translate_vpgid_arg(t, ctx, (int32_t)x[1], &x[1]);
      if (tr < 0) return tr;
    }
  } else if (rule->kind == PID_RULE_PTRACE) {
    if (x[0] != PTRACE_TRACEME_VAL) {
      int tr = translate_vpid_arg(t, ctx, (int32_t)x[1], &x[1]);
      if (tr < 0) return tr;
    }
  }

  if (is_platform_blocked(t, nr)) return -E_NOSYS;
  long r = t->ops->gate(nr, x[0], x[1], x[2], x[3], x[4], x[5]);
  if (rule->returns_fd && r >= 0 && ayana_fd_check_new(&ctx->fd_policy, r) < 0) {
    t->ops->gate(NR_CLOSE, r, 0, 0, 0, 0, 0);
    return -E_MFILE;
  }
  return r;
}

struct ayana_flock64_abi {
  int16_t l_type;
  int16_t l_whence;
  int32_t pad0;
  int64_t l_start;
  int64_t l_len;
  int32_t l_pid;
  int32_t pad1;
};

struct ayana_f_owner_ex_abi {
  int32_t type;
  int32_t pid;
};

static __attribute__((noinline))
long handle_fcntl_pid_ops(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          long fd0, long cmd, long arg2, int *handled) {
  *handled = 0;
  if (cmd == F_GETLK_CMD || cmd == F_OFD_GETLK_CMD) {
    *handled = 1;
    long r = t->ops->gate(NR_FCNTL, fd0, cmd, arg2, 0, 0, 0);
    if (r == 0 && arg2 != 0 && t->ops->copy_from_user && t->ops->copy_to_user) {
      struct ayana_flock64_abi fl;
      if (t->ops->copy_from_user(&fl, (const void *)(uintptr_t)arg2, sizeof(fl)) == 0) {
        if (fl.l_type != F_UNLCK_VAL && fl.l_pid > 0) {
          sync_shstate_if_grown(t, ctx);
          fl.l_pid = (int32_t)ayana_pid_r2v(cur_pid(t, ctx), &ctx->shstate, (uint32_t)fl.l_pid);
          long cr = t->ops->copy_to_user((void *)(uintptr_t)arg2, &fl, sizeof(fl));
          if (cr < 0) return cr;
        }
      }
    }
    return r;
  }
  if (cmd == F_SETOWN_CMD) {
    *handled = 1;
    int32_t v = (int32_t)arg2;
    long targ = 0;
    if (v > 0) {
      int tr = translate_vpid_arg(t, ctx, v, &targ);
      if (tr < 0) return tr;
    } else if (v < 0) {
      if (v == (-2147483647 - 1)) return -E_SRCH;
      long rpg = 0;
      int tr = translate_vpgid_arg(t, ctx, -v, &rpg);
      if (tr < 0) return tr;
      targ = -rpg;
    }
    return t->ops->gate(NR_FCNTL, fd0, cmd, targ, 0, 0, 0);
  }
  if (cmd == F_GETOWN_CMD) {
    *handled = 1;
    long r = t->ops->gate(NR_FCNTL, fd0, cmd, arg2, 0, 0, 0);
    if (r > 0) {
      sync_shstate_if_grown(t, ctx);
      return (long)ayana_pid_r2v(cur_pid(t, ctx), &ctx->shstate, (uint32_t)r);
    }
    if (r < -4095L) {
      sync_shstate_if_grown(t, ctx);
      uint32_t vp = ayana_pid_r2v(cur_pid(t, ctx), &ctx->shstate, (uint32_t)(-r));
      return -(long)vp;
    }
    return r;
  }
  if (cmd == F_SETOWN_EX_CMD) {
    *handled = 1;
    if (!t->ops->copy_from_user) return -E_FAULT;
    struct ayana_f_owner_ex_abi own;
    long cr = t->ops->copy_from_user(&own, (const void *)(uintptr_t)arg2, sizeof(own));
    if (cr < 0) return cr;
    if (own.pid > 0) {
      long tr_val = 0;
      int tr = (own.type == F_OWNER_PGRP_VAL)
                   ? translate_vpgid_arg(t, ctx, own.pid, &tr_val)
                   : translate_vpid_arg(t, ctx, own.pid, &tr_val);
      if (tr < 0) return tr;
      own.pid = (int32_t)tr_val;
    }
    return t->ops->gate(NR_FCNTL, fd0, cmd, (long)(uintptr_t)&own, 0, 0, 0);
  }
  if (cmd == F_GETOWN_EX_CMD) {
    *handled = 1;
    if (!t->ops->copy_to_user) return -E_FAULT;
    struct ayana_f_owner_ex_abi own;
    ayana_memset(&own, 0, sizeof(own));
    long r = t->ops->gate(NR_FCNTL, fd0, cmd, (long)(uintptr_t)&own, 0, 0, 0);
    if (r < 0) return r;
    if (own.pid > 0) {
      sync_shstate_if_grown(t, ctx);
      own.pid = (int32_t)ayana_pid_r2v(cur_pid(t, ctx), &ctx->shstate, (uint32_t)own.pid);
    }
    long cr = t->ops->copy_to_user((void *)(uintptr_t)arg2, &own, sizeof(own));
    return (cr < 0) ? cr : r;
  }
  return 0;
}

struct ayana_exec_scratch {
  char path[512];
  char interp[256];
  char arg[256];
  char hdr[256];
  char *argv_vec[512];
  struct ayana_mount_scratch msc;
  struct ayana_creds next_creds;
  struct ayana_state_token tok;
};

struct ayana_elf64_ehdr_min {
  uint8_t  e_ident[16];
  uint16_t e_type;
  uint16_t e_machine;
  uint32_t e_version;
  uint64_t e_entry;
  uint64_t e_phoff;
  uint64_t e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize;
  uint16_t e_phentsize;
  uint16_t e_phnum;
  uint16_t e_shentsize;
  uint16_t e_shnum;
  uint16_t e_shstrndx;
};

struct ayana_elf64_phdr_min {
  uint32_t p_type;
  uint32_t p_flags;
  uint64_t p_offset;
  uint64_t p_vaddr;
  uint64_t p_paddr;
  uint64_t p_filesz;
  uint64_t p_memsz;
  uint64_t p_align;
};

static long exec_find_pt_interp(ayana_gate_fn gate, int fd, const uint8_t *hdr,
                                long hdr_len, char *out_interp, uint32_t cap) {
  if (hdr_len < (long)sizeof(struct ayana_elf64_ehdr_min)) return 0;
  struct ayana_elf64_ehdr_min eh;
  ayana_memcpy(&eh, hdr, sizeof(eh));
  if (eh.e_ident[4] != 2u || eh.e_ident[5] != 1u ||
      eh.e_phentsize != sizeof(struct ayana_elf64_phdr_min) || eh.e_phnum > 64u) {
    return -E_NOEXEC;
  }
  for (uint16_t i = 0; i < eh.e_phnum; i++) {
    struct ayana_elf64_phdr_min ph;
    long off = (long)(eh.e_phoff + (uint64_t)i * sizeof(ph));
    if (gate(NR_PREAD64, fd, (long)(uintptr_t)&ph, (long)sizeof(ph), off, 0, 0) != (long)sizeof(ph)) {
      return -E_NOEXEC;
    }
    if (ph.p_type == 3u) {
      if (ph.p_filesz < 2u || ph.p_filesz >= cap) return -E_NOEXEC;
      long rn = gate(NR_PREAD64, fd, (long)(uintptr_t)out_interp,
                     (long)ph.p_filesz, (long)ph.p_offset, 0, 0);
      if (rn != (long)ph.p_filesz) return -E_NOEXEC;
      out_interp[ph.p_filesz - 1u] = '\0';
      return 1;
    }
  }
  return 0;
}

#define HL_VPREFIX_E     "/.ayana/hl/"
#define HL_VPREFIX_E_LEN 11u

static int is_hidden_ayana_vpath(const char *vp) {
  if (!vp) return 0;
  if (ayana_strcmp(vp, "/.ayana") == 0) return 1;
  if (ayana_strncmp(vp, "/.ayana/", 8u) == 0) return 1;
  return 0;
}

/* /proc/self/exe of the next program: the opened file itself, with symlinks
 * and a relative or #! path resolved, as the kernel shows it. */
static __attribute__((noinline))
void exec_record_exe(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                     struct ayana_exec_scratch *sc, long fd, long dirfd) {
  const char *exe = sc->path;
  char link[32];
  fmt_fd_proc_path(fd, link);
  long n = t->ops->gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)link, (long)(uintptr_t)sc->msc.tmp,
                        (long)(sizeof(sc->msc.tmp) - 1u), 0, 0);
  if (n > 0) {
    sc->msc.tmp[n] = '\0';
    int is_store = ayana_strncmp(sc->msc.tmp, HL_VPREFIX_E, HL_VPREFIX_E_LEN) == 0;
    if (!ctx->mount.active_ns) {
      exe = sc->msc.tmp;
    } else if (ayana_mount_unmap_real(&ctx->mount, sc->msc.tmp, (uint32_t)n,
                                      sc->msc.virt, sizeof(sc->msc.virt)) > 0) {
      is_store |= is_hidden_ayana_vpath(sc->msc.virt);
      exe = sc->msc.virt;
    } else if (sc->path[0] != '/') {
      exe = sc->msc.tmp;
    }
    if (is_store) exe = sc->path;
  }
  if (exe[0] != '/' && ctx->mount.active_ns) {
    struct ayana_mount_match m;
    if (ayana_mount_resolve_at(&ctx->mount, dirfd, sc->path, &sc->msc, &m, t->ops->gate, &g_mnt_nrs) >= 0) {
      exe = sc->msc.virt;
    }
  }
  size_t vn = ayana_strnlen(exe, AYANA_TOKEN_PATH_MAX - 1u);
  ayana_memcpy(sc->tok.vexec_path, exe, vn);
  sc->tok.vexec_path[vn] = '\0';
}

static long handle_execve(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          long nr, const long args[6]) {
  if (!ctx || ctx->self_rt_path[0] == '\0') return -E_NOEXEC;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;

  long dirfd = (nr == NR_EXECVEAT) ? (long)(int32_t)args[0] : AT_FDCWD_VAL;
  const char *user_path = (const char *)(uintptr_t)((nr == NR_EXECVEAT) ? args[1] : args[0]);
  long user_argv = (nr == NR_EXECVEAT) ? args[2] : args[1];
  long user_envp = (nr == NR_EXECVEAT) ? args[3] : args[2];
  long flags = (nr == NR_EXECVEAT) ? args[4] : 0L;

  struct ayana_exec_scratch *sc = (struct ayana_exec_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;
  ayana_memset(sc, 0, sizeof(*sc));

  long pr = t->ops->copy_str_from_user(sc->path, user_path, sizeof(sc->path));
  if (pr < 0) {
    ayana_arena_free(ar, sc, sizeof(*sc));
    return pr;
  }

  long target_fd = -1;
  if (nr == NR_EXECVEAT && (flags & AT_EMPTY_PATH_BIT) != 0L && sc->path[0] == '\0') {
    if (ayana_fd_is_reserved(&ctx->fd_policy, dirfd)) {
      ayana_arena_free(ar, sc, sizeof(*sc));
      return -E_BADF;
    }
    target_fd = t->ops->gate(NR_FCNTL, dirfd, F_DUPFD_CLOEXEC_CMD, 0, 0, 0, 0);
    if (target_fd < 0) {
      ayana_arena_free(ar, sc, sizeof(*sc));
      return target_fd;
    }
    ayana_memcpy(sc->path, "/proc/self/fd/exec", 19u);
  } else {
    if (ayana_strcmp(sc->path, "/proc/self/exe") == 0 && ctx->vexec_path[0] != '\0') {
      size_t vn = ayana_strnlen(ctx->vexec_path, sizeof(sc->path) - 1u);
      ayana_memcpy(sc->path, ctx->vexec_path, vn + 1u);
    }
    target_fd = ayana_mount_open(&ctx->mount, dirfd, sc->path,
                                 (uint64_t)(O_RDONLY_VAL | O_CLOEXEC_VAL), 0ULL,
                                 &sc->msc, t->ops->gate, &g_mnt_nrs);
    if (target_fd < 0) {
      ayana_arena_free(ar, sc, sizeof(*sc));
      return target_fd;
    }
  }

  long final_argv = user_argv;
  long interp_fd = -1;
  long err = -E_NOEXEC;

  for (int depth = 0; ; depth++) {
    if (depth > 4) { err = -E_LOOP; goto fail_close; }
    long hn = t->ops->gate(NR_PREAD64, target_fd, (long)(uintptr_t)sc->hdr,
                           (long)(sizeof(sc->hdr) - 1u), 0, 0, 0);
    if (hn == -E_ISDIR) { err = -E_ACCES; goto fail_close; }
    if (hn < 2) { err = -E_NOEXEC; goto fail_close; }
    sc->hdr[hn] = '\0';

    if (sc->hdr[0] == '#' && sc->hdr[1] == '!') {
      long i = 2, j = 0;
      while (sc->hdr[i] == ' ' || sc->hdr[i] == '\t') i++;
      while (sc->hdr[i] && sc->hdr[i] != ' ' && sc->hdr[i] != '\t' &&
             sc->hdr[i] != '\n' && sc->hdr[i] != '\r' && j < (long)sizeof(sc->interp) - 1) {
        sc->interp[j++] = sc->hdr[i++];
      }
      sc->interp[j] = '\0';
      if (j == 0) { err = -E_NOEXEC; goto fail_close; }
      while (sc->hdr[i] == ' ' || sc->hdr[i] == '\t') i++;
      j = 0;
      while (sc->hdr[i] && sc->hdr[i] != '\n' && sc->hdr[i] != '\r' &&
             j < (long)sizeof(sc->arg) - 1) {
        sc->arg[j++] = sc->hdr[i++];
      }
      while (j > 0 && (sc->arg[j - 1] == ' ' || sc->arg[j - 1] == '\t')) j--;
      sc->arg[j] = '\0';

      uint32_t out_i = 0;
      sc->argv_vec[out_i++] = sc->interp;
      if (sc->arg[0] != '\0') sc->argv_vec[out_i++] = sc->arg;
      sc->argv_vec[out_i++] = sc->path;
      if (user_argv != 0) {
        for (uint32_t k = 1u; out_i < 510u; k++) {
          char *ap = NULL;
          long cr = t->ops->copy_from_user(&ap, (const char *const *)(uintptr_t)user_argv + k, sizeof(ap));
          if (cr < 0) { err = cr; goto fail_close; }
          if (!ap) break;
          sc->argv_vec[out_i++] = ap;
        }
      }
      sc->argv_vec[out_i] = NULL;
      final_argv = (long)(uintptr_t)sc->argv_vec;

      t->ops->gate(NR_CLOSE, target_fd, 0, 0, 0, 0, 0);
      target_fd = ayana_mount_open(&ctx->mount, AT_FDCWD_VAL, sc->interp,
                                   (uint64_t)(O_RDONLY_VAL | O_CLOEXEC_VAL), 0ULL,
                                   &sc->msc, t->ops->gate, &g_mnt_nrs);
      if (target_fd < 0) { err = target_fd; goto fail_close; }
      continue;
    }

    if (hn >= 4 && (uint8_t)sc->hdr[0] == 0x7fu && sc->hdr[1] == 'E' &&
        sc->hdr[2] == 'L' && sc->hdr[3] == 'F') {
      long has_i = exec_find_pt_interp(t->ops->gate, (int)target_fd,
                                       (const uint8_t *)sc->hdr, hn,
                                       sc->interp, (uint32_t)sizeof(sc->interp));
      if (has_i < 0) { err = has_i; goto fail_close; }
      if (has_i > 0) {
        interp_fd = ayana_mount_open(&ctx->mount, AT_FDCWD_VAL, sc->interp,
                                     (uint64_t)(O_RDONLY_VAL | O_CLOEXEC_VAL), 0ULL,
                                     &sc->msc, t->ops->gate, &g_mnt_nrs);
        if (interp_fd < 0) { err = interp_fd; goto fail_close; }
      }
      break;
    }

    err = -E_NOEXEC;
    goto fail_close;
  }

  /* Apply virtual setuid / setgid bits from target_fd xattr metadata (3.2). */
  sc->next_creds = *cur_creds(t, ctx);
  uint32_t nnp_eff = t->is_vfork_child ? t->vfork.virt_no_new_privs : ctx->virt_no_new_privs;
  int set_secure = 0;
  struct ayana_xattr_meta tmeta;
  if (ayana_meta_get_fd(t->ops->gate, NR_FGETXATTR, (int)target_fd, &tmeta)) {
    uint32_t fuid = (tmeta.flags & AYANA_META_F_HAS_UID) ? tmeta.uid : 0u;
    uint32_t fgid = (tmeta.flags & AYANA_META_F_HAS_GID) ? tmeta.gid : 0u;
    uint32_t fmod = (tmeta.flags & AYANA_META_F_HAS_MODE) ? tmeta.mode : 0755u;
    ayana_creds_apply_exec(&sc->next_creds, fuid, fgid, fmod, nnp_eff, &set_secure);
  }

  ayana_token_init(&sc->tok);
  sc->tok.flags = AYANA_TOK_F_FILTER_INSTALLED;
  if (interp_fd >= 0) sc->tok.flags |= AYANA_TOK_F_HAS_INTERP;
  if (ctx->shstate_fd >= 0) sc->tok.flags |= AYANA_TOK_F_HAS_STATE;
  if (set_secure) sc->tok.flags |= AYANA_TOK_F_SET_SECURE;
  if (cold_is_on(t)) {
    sc->tok.flags |= AYANA_TOK_F_SNAPSHOTS;
    sc->tok.cold_word = __atomic_load_n(&t->header->cold_word, __ATOMIC_ACQUIRE);
    sc->tok.cold_block = t->header->cold_block &
                         (t->is_vfork_child ? AYANA_COLD_BLK_OVER_FORK : AYANA_COLD_BLK_OVER_EXEC);
  }
  if (ctx->mount.active_ns) {
    sc->tok.flags |= AYANA_TOK_F_HAS_ROOT;
    ayana_memcpy(sc->tok.root_real, ctx->mount.root_real, AYANA_TOKEN_PATH_MAX);
    ayana_memcpy(sc->tok.root_kreal, ctx->mount.root_kreal, AYANA_TOKEN_PATH_MAX);
    ayana_memcpy(sc->tok.chroot_prefix, ctx->mount.chroot_prefix, sizeof(sc->tok.chroot_prefix));
  }
  ayana_memcpy(sc->tok.uts_nodename, ctx->uts.nodename, AYANA_UTS_NAME_LEN);
  ayana_memcpy(sc->tok.uts_domainname, ctx->uts.domainname, AYANA_UTS_NAME_LEN);
  sc->tok.time_mono_off_ns = ctx->time_ns.monotonic_off_ns;
  sc->tok.time_boot_off_ns = ctx->time_ns.boottime_off_ns;
  sc->tok.time_real_off_ns = ctx->time_ns.realtime_off_ns;

  sc->tok.ruid = sc->next_creds.ruid;
  sc->tok.euid = sc->next_creds.euid;
  sc->tok.suid = sc->next_creds.suid;
  sc->tok.fsuid = sc->next_creds.fsuid;
  sc->tok.rgid = sc->next_creds.rgid;
  sc->tok.egid = sc->next_creds.egid;
  sc->tok.sgid = sc->next_creds.sgid;
  sc->tok.fsgid = sc->next_creds.fsgid;
  sc->tok.cap_eff = sc->next_creds.cap_eff;
  sc->tok.cap_prm = sc->next_creds.cap_prm;
  sc->tok.cap_inh = sc->next_creds.cap_inh;
  sc->tok.cap_bnd = sc->next_creds.cap_bnd;
  sc->tok.cap_amb = sc->next_creds.cap_amb;
  sc->tok.ngroups = sc->next_creds.ngroups;
  ayana_memcpy(sc->tok.groups, sc->next_creds.groups, sizeof(sc->tok.groups));

  sc->tok.pid_virt = cur_pid(t, ctx)->pid_virt;
  sc->tok.ppid_virt = cur_pid(t, ctx)->ppid_virt;
  sc->tok.pgid_virt = ayana_pid_own_pgid(cur_pid(t, ctx), &ctx->shstate);
  sc->tok.sid_virt = cur_pid(t, ctx)->sid_virt;

  if (ctx->keeper_sock_len > 0u) {
    sc->tok.flags |= AYANA_TOK_F_HAS_KEEPER;
    ayana_memcpy(sc->tok.keeper_sock_path, ctx->keeper_sock_path, ctx->keeper_sock_len);
    sc->tok.keeper_sock_len = ctx->keeper_sock_len;
  }
  sc->tok.generation = ctx->generation + 1u;
  sc->tok.virt_no_new_privs = nnp_eff;
  sc->tok.virt_dumpable = t->is_vfork_child ? t->vfork.virt_dumpable : ctx->virt_dumpable;
  sc->tok.rlimit_nofile_cur = t->is_vfork_child ? t->vfork.rlimit_nofile_cur : ctx->fd_policy.virt_cur;
  sc->tok.rlimit_nofile_max = t->is_vfork_child ? t->vfork.rlimit_nofile_max : ctx->fd_policy.virt_max;
  if (t->platform_blocked) sc->tok.platform_blocked = *t->platform_blocked;
  ayana_memcpy(sc->tok.self_rt_path, ctx->self_rt_path, AYANA_TOKEN_PATH_MAX);
  exec_record_exe(t, ctx, sc, target_fd, dirfd);

  uint64_t floor = ctx->fd_policy.reserved_floor;
  struct ayana_token_syscalls tnrs = {
      NR_MEMFD_CREATE, NR_WRITE, NR_PREAD64, NR_DUP3, NR_CLOSE,
  };
  err = ayana_token_stage_fd(&sc->tok, floor, t->ops->gate, &tnrs);
  if (err < 0) goto fail_close;

  long rfd_target = (long)(floor + AYANA_RFD_TARGET);
  long dr = t->ops->gate(NR_DUP3, target_fd, rfd_target, 0, 0, 0, 0);
  t->ops->gate(NR_CLOSE, target_fd, 0, 0, 0, 0, 0);
  target_fd = -1;
  if (dr < 0) { err = dr; goto fail_staged; }

  long rfd_interp = (long)(floor + AYANA_RFD_INTERP);
  if (interp_fd >= 0) {
    dr = t->ops->gate(NR_DUP3, interp_fd, rfd_interp, 0, 0, 0, 0);
    t->ops->gate(NR_CLOSE, interp_fd, 0, 0, 0, 0, 0);
    interp_fd = -1;
    if (dr < 0) { err = dr; goto fail_staged; }
  }

  if (ctx->shstate_fd >= 0) {
    t->ops->gate(NR_FCNTL, ctx->shstate_fd, F_SETFD_CMD, 0, 0, 0, 0);
  }
  if (ctx->mount.root_fd >= 0) {
    t->ops->gate(NR_FCNTL, ctx->mount.root_fd, F_SETFD_CMD, 0, 0, 0, 0);
  }

  err = t->ops->gate(NR_EXECVE, (long)(uintptr_t)ctx->self_rt_path,
                     final_argv, user_envp, 0, 0, 0);

  if (ctx->shstate_fd >= 0) {
    t->ops->gate(NR_FCNTL, ctx->shstate_fd, F_SETFD_CMD, FD_CLOEXEC_VAL, 0, 0, 0);
  }
  if (ctx->mount.root_fd >= 0) {
    t->ops->gate(NR_FCNTL, ctx->mount.root_fd, F_SETFD_CMD, FD_CLOEXEC_VAL, 0, 0, 0);
  }
fail_staged:
  t->ops->gate(NR_CLOSE, (long)(floor + AYANA_RFD_TOKEN), 0, 0, 0, 0, 0);
  t->ops->gate(NR_CLOSE, rfd_target, 0, 0, 0, 0, 0);
  if (sc->tok.flags & AYANA_TOK_F_HAS_INTERP) {
    t->ops->gate(NR_CLOSE, (long)(floor + AYANA_RFD_INTERP), 0, 0, 0, 0, 0);
  }
fail_close:
  if (target_fd >= 0) t->ops->gate(NR_CLOSE, target_fd, 0, 0, 0, 0, 0);
  if (interp_fd >= 0) t->ops->gate(NR_CLOSE, interp_fd, 0, 0, 0, 0, 0);
  ayana_arena_free(ar, sc, sizeof(*sc));
  return err;
}

static long handle_getcwd(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  void *ubuf = (void *)(uintptr_t)args[0];
  uint64_t ucap = (uint64_t)args[1];
  if (!ubuf || ucap == 0u) return -E_FAULT;
  if (!ctx->mount.active_ns) {
    return t->ops->gate(NR_GETCWD, args[0], args[1], 0, 0, 0, 0);
  }
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  struct ayana_mount_scratch *sc = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;

  long r = t->ops->gate(NR_GETCWD, (long)(uintptr_t)sc->real, (long)sizeof(sc->real), 0, 0, 0, 0);
  if (r > 1) {
    long vl = ayana_mount_unmap_real(&ctx->mount, sc->real, (uint32_t)(r - 1),
                                     sc->virt, sizeof(sc->virt));
    if (vl < 0) {
      r = vl;
    } else if ((uint64_t)vl + 1u > ucap) {
      r = -E_RANGE;
    } else {
      long cr = t->ops->copy_to_user(ubuf, sc->virt, (uint64_t)vl + 1u);
      r = (cr < 0) ? cr : (vl + 1);
    }
  }
  ayana_arena_free(ar, sc, sizeof(*sc));
  return r;
}

/* The cgroup hierarchy (mounted at /sys/fs/cgroup) is the visible part of
 * /.ayana. Returns the path below its root ("" for the root itself) or NULL. */
static const char *cgroup_tail(const struct ayana_min_ctx *ctx, const char *real_p) {
  static const char dir[] = "/.ayana/cgroup";
  if (!ctx || !ctx->mount.active_ns || !real_p) return NULL;
  size_t rl = ayana_strlen(ctx->mount.root_real);
  if (ayana_strncmp(real_p, ctx->mount.root_real, rl) != 0 ||
      ayana_strncmp(real_p + rl, dir, sizeof(dir) - 1u) != 0) {
    return NULL;
  }
  const char *tail = real_p + rl + sizeof(dir) - 1u;
  return (*tail == '\0' || *tail == '/') ? tail : NULL;
}

static int is_hidden_ayana_real(const struct ayana_min_ctx *ctx, const char *real_p, int allow_hl_leaf) {
  if (!ctx || !ctx->mount.active_ns || ctx->mount.root_real[0] == '\0' || !real_p) return 0;
  size_t rl = ayana_strlen(ctx->mount.root_real);
  while (rl > 1u && ctx->mount.root_real[rl - 1u] == '/') rl--;
  if (ayana_strncmp(real_p, ctx->mount.root_real, rl) != 0) return 0;
  const char *tail = real_p + rl;
  if (cgroup_tail(ctx, real_p)) return 0;
  if (ayana_strcmp(tail, "/.ayana") == 0) return 1;
  if (ayana_strncmp(tail, "/.ayana/", 8u) != 0) return 0;
  if (allow_hl_leaf && ayana_strncmp(tail, "/.ayana/hl/", 11u) == 0 && tail[11] != '\0') {
    const char *id = tail + 11;
    for (size_t i = 0; id[i] != '\0'; i++) {
      if (id[i] == '/') return 1;
    }
    return 0;
  }
  return 1;
}

static __attribute__((noinline))
int symlink_target_mentions_ayana(struct ayana_thread *t, const char *user_tgt) {
  char sym_tgt[256];
  long tr = t->ops->copy_str_from_user(sym_tgt, user_tgt, sizeof(sym_tgt));
  /* Deny by default: a target that does not fit the 256-byte copy (-ENAMETOOLONG)
   * or cannot be read (-EFAULT) could still name /.ayana, so it is refused. */
  if (tr < 0) return 1;
  for (size_t i = 0; sym_tgt[i] != '\0'; i++) {
    if ((i == 0u || sym_tgt[i - 1u] == '/') &&
        ayana_strncmp(sym_tgt + i, ".ayana", 6u) == 0 &&
        (sym_tgt[i + 6u] == '\0' || sym_tgt[i + 6u] == '/')) {
      return 1;
    }
  }
  return 0;
}

static __attribute__((noinline))
int fd_points_into_hidden_ayana(struct ayana_thread *t, const struct ayana_min_ctx *ctx,
                                long fd, int allow_hl_leaf) {
  if (!ctx || !ctx->mount.active_ns || fd < 0) return 0;
  struct ayana_arena *ar = thread_arena(t, (struct ayana_min_ctx *)ctx);
  if (!ar) return 0;
  char *buf = (char *)ayana_arena_alloc(ar, AYANA_PATH_MAX);
  if (!buf) return 0;
  char fdp[32];
  fmt_fd_proc_path(fd, fdp);
  long rn = t->ops->gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)fdp,
                         (long)(uintptr_t)buf, (long)(AYANA_PATH_MAX - 1u), 0, 0);
  int hidden = 0;
  if (rn > 0) {
    buf[rn] = '\0';
    hidden = is_hidden_ayana_real(ctx, buf, allow_hl_leaf);
  }
  ayana_arena_free(ar, buf, AYANA_PATH_MAX);
  return hidden;
}

static inline void fd_set_lock(uint32_t *lk) {
  while (__atomic_exchange_n(lk, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void fd_set_unlock(uint32_t *lk) {
  __atomic_store_n(lk, 0u, __ATOMIC_RELEASE);
}

static int fd_set_add(struct ayana_min_ctx *ctx, struct ayana_fd_set *s, int fd) {
  if (!ctx || !s || fd < 0) return 0;
  fd_set_lock(&s->lock);
  for (uint32_t i = 0; i < s->cap; i++) {
    if (s->fds[i] == fd) { fd_set_unlock(&s->lock); return 0; }
  }
  for (uint32_t i = 0; i < s->cap; i++) {
    if (s->fds[i] < 0) { s->fds[i] = fd; fd_set_unlock(&s->lock); return 0; }
  }
  uint32_t new_cap = (s->cap < 16u) ? 16u : (s->cap * 2u);
  if (new_cap < s->cap || new_cap > 65536u || !ctx->pool) {
    fd_set_unlock(&s->lock);
    return -E_MFILE;
  }
  int32_t *nb = (int32_t *)ayana_alloc_pool_carve(ctx->pool, (uint64_t)new_cap * sizeof(int32_t));
  if (!nb) {
    fd_set_unlock(&s->lock);
    return -E_MFILE;
  }
  for (uint32_t i = 0; i < s->cap; i++) nb[i] = s->fds[i];
  for (uint32_t i = s->cap; i < new_cap; i++) nb[i] = -1;
  nb[s->cap] = fd;
  s->fds = nb;
  s->cap = new_cap;
  fd_set_unlock(&s->lock);
  return 0;
}

static void fd_set_remove(struct ayana_fd_set *s, int fd) {
  if (!s || fd < 0) return;
  fd_set_lock(&s->lock);
  for (uint32_t i = 0; i < s->cap; i++) {
    if (s->fds[i] == fd) s->fds[i] = -1;
  }
  fd_set_unlock(&s->lock);
}

static void fd_set_remove_range(struct ayana_fd_set *s, uint32_t first, uint32_t last) {
  if (!s || first > last) return;
  fd_set_lock(&s->lock);
  for (uint32_t i = 0; i < s->cap; i++) {
    int32_t f = s->fds[i];
    if (f >= 0 && (uint32_t)f >= first && (uint32_t)f <= last) s->fds[i] = -1;
  }
  fd_set_unlock(&s->lock);
}

static int fd_set_has(struct ayana_fd_set *s, int fd) {
  if (!s || fd < 0) return 0;
  fd_set_lock(&s->lock);
  int found = 0;
  for (uint32_t i = 0; i < s->cap; i++) {
    if (s->fds[i] == fd) { found = 1; break; }
  }
  fd_set_unlock(&s->lock);
  return found;
}

static int track_root_dir(struct ayana_min_ctx *ctx, int fd) {
  return fd_set_add(ctx, ctx ? &ctx->root_fd_dirs : NULL, fd);
}

static void untrack_root_dir(struct ayana_min_ctx *ctx, int fd) {
  fd_set_remove(ctx ? &ctx->root_fd_dirs : NULL, fd);
}

static int is_tracked_root_dir(struct ayana_min_ctx *ctx, int fd) {
  return fd_set_has(ctx ? &ctx->root_fd_dirs : NULL, fd);
}

static __attribute__((noinline))
int hl_probe_store_link(struct ayana_thread *t, const struct ayana_min_ctx *ctx,
                        long dirfd, const char *real_p,
                        char *out_vtarget, size_t vcap,
                        char *out_store_real, size_t scap) {
  if (!ctx || !ctx->mount.active_ns || ctx->mount.root_real[0] == '\0' || !real_p) return 0;
  char tgt[96];
  long rn = t->ops->gate(NR_READLINKAT, dirfd, (long)(uintptr_t)real_p,
                         (long)(uintptr_t)tgt, (long)(sizeof(tgt) - 1u), 0, 0);
  if (rn <= (long)HL_VPREFIX_E_LEN) return 0;
  tgt[rn] = '\0';
  if (ayana_strncmp(tgt, HL_VPREFIX_E, HL_VPREFIX_E_LEN) != 0) return 0;
  if (out_vtarget && vcap > (size_t)rn) {
    ayana_memcpy(out_vtarget, tgt, (size_t)rn + 1u);
  }
  if (out_store_real) {
    size_t rlen = ayana_strlen(ctx->mount.root_real);
    while (rlen > 1u && ctx->mount.root_real[rlen - 1u] == '/') rlen--;
    if (rlen + (size_t)rn + 1u > scap) return 0;
    ayana_memcpy(out_store_real, ctx->mount.root_real, rlen);
    ayana_memcpy(out_store_real + rlen, tgt, (size_t)rn + 1u);
  }
  return 1;
}

static __attribute__((noinline))
long hl_rpc_link(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                 const char *old_real, const char *new_real, long flags) {
  if (!t->keeper_conn) return -E_NOSYS;
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (kc->fd < 0) return -E_NOSYS;
  size_t l0 = ayana_strlen(old_real);
  size_t l1 = ayana_strlen(new_real);
  if (l0 == 0u || l1 == 0u || l0 + l1 + 2u > 2000u) return -E_NAMETOOLONG;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  char *pay = (char *)ayana_arena_alloc(ar, l0 + l1 + 2u);
  if (!pay) return -E_NOMEM;
  ayana_memcpy(pay, old_real, l0 + 1u);
  ayana_memcpy(pay + l0 + 1u, new_real, l1 + 1u);
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_HL_LINK;
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = t->pid_virt;
  req.arg0 = l0;
  req.arg1 = l1;
  req.arg2 = (uint64_t)flags;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  long r = ayana_keeper_conn_rpc_io(kc, &req, pay, (uint32_t)(l0 + l1 + 2u), &rep,
                                    NULL, 0u, NULL, NULL, t->ops->gate, &mnrs);
  ayana_arena_free(ar, pay, l0 + l1 + 2u);
  return r;
}

static __attribute__((noinline))
void hl_rpc_unlink(struct ayana_thread *t, const char *vtarget) {
  if (!t->keeper_conn || !vtarget) return;
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (kc->fd < 0) return;
  size_t vl = ayana_strlen(vtarget);
  if (vl <= HL_VPREFIX_E_LEN || vl >= 120u) return;
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_HL_UNLINK;
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = t->pid_virt;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  (void)ayana_keeper_conn_rpc_io(kc, &req, vtarget, (uint32_t)(vl + 1u), &rep,
                                 NULL, 0u, NULL, NULL, t->ops->gate, &mnrs);
}

static __attribute__((noinline))
long handle_hl_unlink_or_rename(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                long nr, const char *p0, const long x[6]) {
  char hl_tgt[96];
  int was_hl = 0;
  const char *chk_p = (nr == NR_UNLINKAT) ? p0 : (const char *)(uintptr_t)x[3];
  int is_exch = (nr == NR_RENAMEAT2 && (x[4] & 2L /* RENAME_EXCHANGE */) != 0L) ? 1 : 0;
  if (!is_exch && chk_p &&
      hl_probe_store_link(t, ctx, AT_FDCWD_VAL, chk_p, hl_tgt, sizeof(hl_tgt), NULL, 0u)) {
    was_hl = 1;
  }
  long r = t->ops->gate(nr, x[0], x[1], x[2], x[3], x[4], x[5]);
  if (r == 0 && was_hl) {
    hl_rpc_unlink(t, hl_tgt);
  }
  return r;
}

static int track_proc_fd_dir(struct ayana_min_ctx *ctx, int fd) {
  return fd_set_add(ctx, ctx ? &ctx->proc_fd_dirs : NULL, fd);
}

static void untrack_proc_fd_dir(struct ayana_min_ctx *ctx, int fd) {
  fd_set_remove(ctx ? &ctx->proc_fd_dirs : NULL, fd);
}

static int is_tracked_proc_fd_dir(struct ayana_min_ctx *ctx, int fd) {
  return fd_set_has(ctx ? &ctx->proc_fd_dirs : NULL, fd);
}

static int is_proc_fd_dir_path(const char *p) {
  if (!p) return 0;
  if (ayana_strcmp(p, "/proc/self/fd") == 0 || ayana_strcmp(p, "/proc/self/fdinfo") == 0) return 1;
  if (ayana_strncmp(p, "/proc/", 6u) == 0) {
    const char *q = p + 6;
    if (*q < '0' || *q > '9') return 0;
    while (*q >= '0' && *q <= '9') q++;
    if (ayana_strcmp(q, "/fd") == 0 || ayana_strcmp(q, "/fdinfo") == 0) return 1;
  }
  return 0;
}

static int parse_nonneg_fd_name(const char *s, uint64_t *out) {
  if (!s || s[0] < '0' || s[0] > '9') return 0;
  uint64_t v = 0u;
  for (size_t i = 0; s[i] != '\0'; i++) {
    if (s[i] < '0' || s[i] > '9') return 0;
    v = v * 10u + (uint64_t)(s[i] - '0');
    if (v > 10000000ULL) return 0;
  }
  *out = v;
  return 1;
}

/* Filter reserved runtime fds (/proc/self/fd), hide "/.ayana" at "/", and
 * present hard-link store entries with d_type == DT_REG (sections 8 & 11). */
static __attribute__((noinline))
long handle_getdents64_procfd(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                              const long args[6]) {
  long fd = (long)(int32_t)args[0];
  if (ayana_fd_is_reserved(&ctx->fd_policy, fd)) return -E_BADF;
  int is_pfd = (is_tracked_proc_fd_dir(ctx, (int)fd) && ctx->fd_policy.reserved_floor > 0u) ? 1 : 0;
  int is_root = is_tracked_root_dir(ctx, (int)fd);
  int check_hl = (ctx->mount.active_ns && !is_pfd) ? 1 : 0;
  if (!is_pfd && !is_root && !check_hl) {
    return t->ops->gate(NR_GETDENTS64, fd, args[1], args[2], 0, 0, 0);
  }
  uint64_t floor = ctx->fd_policy.reserved_floor;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;

  for (int iter = 0; iter < 64; iter++) {
    long r = t->ops->gate(NR_GETDENTS64, fd, args[1], args[2], 0, 0, 0);
    if (r <= 0) return r;
    uint8_t *buf = (uint8_t *)ayana_arena_alloc(ar, (size_t)r);
    if (!buf) return -E_NOMEM;
    if (t->ops->copy_from_user(buf, (const void *)(uintptr_t)args[1], (uint64_t)r) < 0) {
      ayana_arena_free(ar, buf, (size_t)r);
      return -E_FAULT;
    }
    size_t in_pos = 0u, out_pos = 0u;
    int modified = 0;
    while (in_pos + 19u <= (size_t)r) {
      uint16_t reclen = 0u;
      ayana_memcpy(&reclen, buf + in_pos + 16u, 2u);
      if (reclen < 19u || in_pos + reclen > (size_t)r) break;
      uint8_t d_type = buf[in_pos + 18u];
      const char *d_name = (const char *)(buf + in_pos + 19u);
      int hide = 0;
      if (is_pfd) {
        uint64_t fdnum = 0u;
        if (parse_nonneg_fd_name(d_name, &fdnum) && fdnum >= floor) hide = 1;
      } else if (is_root && ayana_strcmp(d_name, ".ayana") == 0) {
        hide = 1;
      }
      if (!hide) {
        if (check_hl && (d_type == 10u /* DT_LNK */ || d_type == 0u /* DT_UNKNOWN */) &&
            hl_probe_store_link(t, ctx, fd, d_name, NULL, 0u, NULL, 0u)) {
          buf[in_pos + 18u] = 8u; /* DT_REG */
          modified = 1;
        }
        if (out_pos != in_pos) {
          ayana_memmove(buf + out_pos, buf + in_pos, reclen);
          modified = 1;
        }
        out_pos += reclen;
      } else {
        modified = 1;
      }
      in_pos += reclen;
    }
    if (out_pos > 0u) {
      if (modified) {
        long cr = t->ops->copy_to_user((void *)(uintptr_t)args[1], buf, (uint64_t)out_pos);
        if (cr < 0) {
          ayana_arena_free(ar, buf, (size_t)r);
          return -E_FAULT;
        }
      }
      ayana_arena_free(ar, buf, (size_t)r);
      return (long)out_pos;
    }
    ayana_arena_free(ar, buf, (size_t)r);
  }
  return 0;
}

static long handle_readlinkat(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  struct ayana_mount_scratch *sc = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;

  long n = t->ops->copy_str_from_user(sc->tmp, (const char *)(uintptr_t)args[1], sizeof(sc->tmp));
  if (n < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return n; }

  uint64_t ucap = (uint64_t)args[3];
  if ((long)ucap <= 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return -E_INVAL; }

  int is_self_exe = (ayana_strcmp(sc->tmp, "/proc/self/exe") == 0) ? 1 : 0;
  if (!is_self_exe && ayana_strncmp(sc->tmp, "/proc/", 6u) == 0) {
    const char *q = sc->tmp + 6;
    uint32_t v = 0u;
    int any = 0;
    while (*q >= '0' && *q <= '9') { v = v * 10u + (uint32_t)(*q - '0'); q++; any = 1; }
    if (any && v == cur_pid(t, ctx)->pid_virt && ayana_strcmp(q, "/exe") == 0) is_self_exe = 1;
  }
  if (is_self_exe && ctx->vexec_path[0] != '\0') {
    size_t vlen = ayana_strlen(ctx->vexec_path);
    if (vlen > ucap) vlen = (size_t)ucap;
    long cr = t->ops->copy_to_user((void *)(uintptr_t)args[2], ctx->vexec_path, vlen);
    ayana_arena_free(ar, sc, sizeof(*sc));
    return cr < 0 ? cr : (long)vlen;
  }

  long dirfd = (long)(int32_t)args[0];
  const char *rpath = sc->tmp;
  if (ctx->mount.active_ns) {
    struct ayana_mount_match m;
    int rc = ayana_mount_resolve_at(&ctx->mount, dirfd, sc->tmp, sc, &m, t->ops->gate, &g_mnt_nrs);
    if (rc < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return rc; }
    if (is_hidden_ayana_vpath(sc->virt)) { ayana_arena_free(ar, sc, sizeof(*sc)); return -E_NOENT; }
    /* A refine error (-ELOOP, -ENAMETOOLONG, ...) leaves sc->real half-built:
     * never hand that path to the kernel, return the error instead. */
    int rrc = ayana_mount_refine_real(&ctx->mount, &m, 1, sc, t->ops->gate, &g_mnt_nrs);
    if (rrc < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return rrc; }
    dirfd = AT_FDCWD_VAL;
    rpath = sc->real;
  }

  long rn = t->ops->gate(NR_READLINKAT, dirfd, (long)(uintptr_t)rpath,
                         (long)(uintptr_t)sc->tmp, (long)(sizeof(sc->tmp) - 1u), 0, 0);
  if (rn <= 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return rn; }
  sc->tmp[rn] = '\0';
  if ((size_t)rn > HL_VPREFIX_E_LEN && ayana_strncmp(sc->tmp, HL_VPREFIX_E, HL_VPREFIX_E_LEN) == 0) {
    ayana_arena_free(ar, sc, sizeof(*sc));
    return -E_INVAL;
  }

  const char *out_s = sc->tmp;
  long out_len = rn;
  if (ctx->mount.active_ns) {
    long ul = ayana_mount_unmap_real(&ctx->mount, sc->tmp, (uint32_t)rn,
                                     sc->virt, sizeof(sc->virt));
    if (ul > 0) { out_s = sc->virt; out_len = ul; }
  }
  if ((uint64_t)out_len > ucap) out_len = (long)ucap;
  long cr = t->ops->copy_to_user((void *)(uintptr_t)args[2], out_s, (uint64_t)out_len);
  ayana_arena_free(ar, sc, sizeof(*sc));
  return cr < 0 ? cr : out_len;
}

/* Milestone 1 linkat fallback copy when Android app storage refuses hard links
 * with EACCES/EPERM (full hard-link inode store arrives in Milestone 2, Step 7). */
static __attribute__((noinline))
long emu_hardlink_copy(struct ayana_thread *t, struct ayana_mount_scratch *sc,
                       const char *old_real, const char *new_real, long flags) {
  uint8_t st[160];
  long sf = (flags & AT_SYMLINK_FOLLOW) ? 0L : AT_SYMLINK_NOFOLLOW;
  long r = t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)old_real,
                        (long)(uintptr_t)st, sf, 0, 0);
  if (r < 0) return r;
  uint32_t mode = 0;
  ayana_memcpy(&mode, st + STAT_MODE_OFF, sizeof(mode));

  if ((mode & 0170000u) == 0120000u) {
    long rn = t->ops->gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)old_real,
                           (long)(uintptr_t)sc->tmp, (long)(sizeof(sc->tmp) - 1u), 0, 0);
    if (rn < 0) return rn;
    sc->tmp[rn] = '\0';
    return t->ops->gate(NR_SYMLINKAT, (long)(uintptr_t)sc->tmp, AT_FDCWD_VAL,
                        (long)(uintptr_t)new_real, 0, 0, 0);
  }
  if ((mode & 0170000u) != 0100000u) return -E_PERM;

  long in_fd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)old_real,
                            O_RDONLY_VAL | O_CLOEXEC_VAL, 0, 0, 0);
  if (in_fd < 0) return in_fd;
  long out_fd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)new_real,
                             O_WRONLY_VAL | O_CREAT_VAL | O_EXCL_VAL | O_CLOEXEC_VAL,
                             (long)((mode & 07777u) | 0600u), 0, 0);
  if (out_fd < 0) {
    t->ops->gate(NR_CLOSE, in_fd, 0, 0, 0, 0, 0);
    return out_fd;
  }
  r = 0;
  for (;;) {
    long k = t->ops->gate(NR_READ, in_fd, (long)(uintptr_t)sc->tmp, (long)sizeof(sc->tmp), 0, 0, 0);
    if (k == 0) break;
    if (k < 0) { r = k; break; }
    long off = 0;
    while (off < k) {
      long w = t->ops->gate(NR_WRITE, out_fd, (long)(uintptr_t)(sc->tmp + off), k - off, 0, 0, 0);
      if (w <= 0) { r = (w < 0) ? w : -E_INVAL; break; }
      off += w;
    }
    if (r < 0) break;
  }
  t->ops->gate(NR_CLOSE, in_fd, 0, 0, 0, 0, 0);
  t->ops->gate(NR_CLOSE, out_fd, 0, 0, 0, 0, 0);
  if (r < 0) t->ops->gate(NR_UNLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)new_real, 0, 0, 0, 0);
  return r;
}

/* =========================================================================
 * Emulated cgroup v2: control files are served by the keeper, directories are
 * real ones that the keeper maintains (section 4.9).
 * ========================================================================= */

#define STATFS_SIZE_BYTES   120u
#define CGROUP2_MAGIC_VAL   0x63677270ULL

static long cgroup_rpc(struct ayana_thread *t, struct ayana_min_ctx *ctx, uint32_t op,
                       const uint64_t a[3], const char *path, char *out, uint32_t out_cap,
                       int32_t *out_fd) {
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (!kc || kc->fd < 0) return -E_NODEV;
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = op;
  req.pid_real = ctx->pid_ns.pid_real;
  req.pid_virt = ctx->pid_ns.pid_virt;
  req.arg0 = a[0];
  req.arg1 = a[1];
  req.arg2 = a[2];
  uint32_t got = 0u;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  long r = ayana_keeper_conn_rpc_io(kc, &req, path, path ? (uint32_t)ayana_strlen(path) + 1u : 0u,
                                    &rep, out, out ? out_cap - 1u : 0u, &got, out_fd,
                                    t->ops->gate, &mnrs);
  if (r < 0) return r;
  if (out) out[got] = '\0';
  return 0;
}

/* Permission check for a program that is not the virtual root. */
static __attribute__((noinline))
long cgroup_dac(struct ayana_thread *t, struct ayana_min_ctx *ctx, const char *real_p, uint32_t want) {
  if (ctx->creds.euid == 0u || ayana_creds_has_cap(&ctx->creds, AYANA_CAP_DAC_OVERRIDE)) return 0;
  uint8_t st[160];
  long r = t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p, (long)(uintptr_t)st, 0, 0, 0);
  if (r < 0) return r;
  struct ayana_xattr_meta meta;
  int hm = ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, real_p, &meta);
  uint32_t fuid = 0u, fgid = 0u, fmode = 0u;
  ayana_memcpy(&fuid, st + STAT_UID_OFF, 4u);
  ayana_memcpy(&fgid, st + STAT_GID_OFF, 4u);
  ayana_memcpy(&fmode, st + STAT_MODE_OFF, 4u);
  /* The keeper creates everything here as the app user: that is uid 0 inside,
   * unless the owner recorded next to the file says otherwise. */
  fuid = (hm && (meta.flags & AYANA_META_F_HAS_UID)) ? meta.uid : ((fuid == ctx->creds.real_uid) ? 0u : fuid);
  fgid = (hm && (meta.flags & AYANA_META_F_HAS_GID)) ? meta.gid : ((fgid == ctx->creds.real_gid) ? 0u : fgid);
  if (hm && (meta.flags & AYANA_META_F_HAS_MODE)) fmode = (fmode & 0170000u) | (meta.mode & 07777u);
  return ayana_dac_check(&ctx->creds, fuid, fgid, fmode, want);
}

/* Opening /proc/self/fd/<n> again (a common way to turn an O_PATH descriptor
 * into a readable one) must reach the control file, not its empty placeholder. */
static __attribute__((noinline))
void cgroup_follow_fd_link(struct ayana_thread *t, const struct ayana_min_ctx *ctx,
                           struct ayana_mount_scratch *sc) {
  if (ayana_strncmp(sc->real, "/proc/self/fd/", 14u) != 0) return;
  long n = t->ops->gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->real, (long)(uintptr_t)sc->cwd,
                        (long)(sizeof(sc->cwd) - 1u), 0, 0);
  if (n <= 0) return;
  sc->cwd[n] = '\0';
  if (cgroup_tail(ctx, sc->cwd) && (size_t)n < sizeof(sc->real)) ayana_memcpy(sc->real, sc->cwd, (size_t)n + 1u);
}

/* openat below the cgroup mount; sc->real is the resolved location. */
static __attribute__((noinline))
long cgroup_open(struct ayana_thread *t, struct ayana_min_ctx *ctx, const struct ayana_mount_scratch *sc,
                 uint32_t mnt_flags, uint64_t oflags) {
  uint32_t acc = (uint32_t)(oflags & 3ULL);
  if ((mnt_flags & AYANA_MNT_F_RDONLY) != 0u && acc != 0u) return -E_ROFS;
  if ((oflags & (uint64_t)O_PATH_VAL) == 0ULL) {
    long dr = cgroup_dac(t, ctx, sc->real, (acc == 0u) ? 4u : ((acc == 1u) ? 2u : 6u));
    if (dr < 0 && dr != -E_NOENT) return dr;
  }
  /* Neither a temporary file nor a file created through O_DIRECTORY may land in
   * the real directory behind the mount. */
  if ((oflags & (uint64_t)O_PATH_VAL) == 0ULL && (oflags & (uint64_t)O_DIRECTORY_VAL) != 0ULL) {
    if ((oflags & (uint64_t)O_TMPFILE_VAL) != 0ULL) return -E_OPNOTSUPP;
    if ((oflags & (uint64_t)O_CREAT_VAL) != 0ULL) return -E_INVAL;
  }
  long fd = -E_ISDIR;
  if ((oflags & (uint64_t)(O_PATH_VAL | O_DIRECTORY_VAL)) == 0ULL) {
    int priv = (ctx->creds.euid == 0u || ayana_creds_has_cap(&ctx->creds, AYANA_CAP_DAC_OVERRIDE)) ? 1 : 0;
    uint64_t a[3] = { oflags, (uint64_t)ctx->creds.euid | ((uint64_t)priv << 32), 0ULL };
    int32_t vfd = -1;
    long r = cgroup_rpc(t, ctx, AYANA_KOP_CG_OPEN, a, cgroup_tail(ctx, sc->real), NULL, 0u, &vfd);
    if (r == 0) {
      if (vfd < 0) return -E_BADF;
      if ((oflags & (uint64_t)O_CLOEXEC_VAL) == 0ULL) {
        t->ops->gate(NR_FCNTL, vfd, F_SETFD_CMD, 0, 0, 0, 0);
      }
      ayana_min_set_vfd_active(t);
      fd = vfd;
    } else if (r != -E_ISDIR || acc != 0u) {
      return r;
    }
  }
  if (fd < 0) {
    fd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->real, (long)oflags, 0, 0, 0);
    if (fd < 0) return fd;
  }
  if (ayana_fd_check_new(&ctx->fd_policy, fd) < 0) {
    t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
    return -E_MFILE;
  }
  ofd_record_new(ctx, fd);
  return fd;
}

static long cgroup_statfs(struct ayana_thread *t, uint64_t user_buf) {
  uint64_t sf[STATFS_SIZE_BYTES / 8u];
  ayana_memset(sf, 0, sizeof(sf));
  sf[0] = CGROUP2_MAGIC_VAL;
  sf[1] = 4096ULL;             /* f_bsize; all counts are 0 as on Linux */
  sf[8] = 255ULL;              /* f_namelen */
  sf[9] = 4096ULL;             /* f_frsize */
  sf[10] = 0x102eULL;          /* valid, nosuid, nodev, noexec, relatime */
  long cr = t->ops->copy_to_user((void *)(uintptr_t)user_buf, sf, sizeof(sf));
  return (cr < 0) ? cr : 0;
}

/* fstatfs of a directory or control file of the hierarchy. */
static __attribute__((noinline))
long handle_cgroup_fstatfs(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                           const long args[6], int *handled) {
  *handled = 0;
  struct ayana_arena *ar = thread_arena(t, ctx);
  char *buf = (ar && ctx->mount.active_ns && args[0] >= 0) ? (char *)ayana_arena_alloc(ar, AYANA_PATH_MAX) : NULL;
  if (!buf) return 0;
  char fdp[32];
  fmt_fd_proc_path((long)(int32_t)args[0], fdp);
  long rn = t->ops->gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)fdp, (long)(uintptr_t)buf,
                         (long)(AYANA_PATH_MAX - 1u), 0, 0);
  if (rn > 0) {
    buf[rn] = '\0';
    if (cgroup_tail(ctx, buf)) *handled = 1;
  }
  ayana_arena_free(ar, buf, AYANA_PATH_MAX);
  struct ayana_sh_vfd vfd;
  if (!*handled && (t->cond_flags & AYANA_COND_VFD) != 0u &&
      ayana_vfd_lookup(&ctx->shstate, (int)args[0], &vfd, t->ops->gate, NR_GETSOCKOPT, NR_FSTAT) &&
      ayana_strncmp(vfd.path, "/sys/fs/cgroup:", 15u) == 0) {
    *handled = 1;
  }
  return *handled ? cgroup_statfs(t, (uint64_t)args[1]) : 0;
}

/* Path system calls with at least one path below the cgroup mount. Those that
 * only read or that work on the real directories stay with the common code
 * (*handled = 0). tail[i] is NULL for a path outside the hierarchy. */
static __attribute__((noinline))
long handle_cgroup_path(struct ayana_thread *t, struct ayana_min_ctx *ctx, long nr, const long args[6],
                        struct ayana_mount_scratch *sc, const char *const tail[2], int *handled) {
  *handled = 1;
  if (nr == NR_STATFS) return cgroup_statfs(t, (uint64_t)args[1]);

  uint8_t st[160];
  uint32_t mode = 0u;
  int have = 0;
  if (tail[0]) {
    have = (t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->real,
                         (long)(uintptr_t)st, AT_SYMLINK_NOFOLLOW, 0, 0) == 0) ? 1 : 0;
    if (have) ayana_memcpy(&mode, st + STAT_MODE_OFF, 4u);
  }
  int is_dir = ((mode & 0170000u) == 0040000u) ? 1 : 0;

  if (nr == NR_MKDIRAT || (nr == NR_UNLINKAT && (args[2] & AT_REMOVEDIR_VAL) != 0)) {
    size_t n = ayana_strlen(sc->real);
    while (n > 0u && sc->real[n - 1u] != '/') n--;
    if (n > 1u && n < sizeof(sc->cwd)) {
      ayana_memcpy(sc->cwd, sc->real, n - 1u);
      sc->cwd[n - 1u] = '\0';
      long dr = cgroup_dac(t, ctx, sc->cwd, 3u);
      if (dr < 0) return dr;
    }
    uint64_t a[3] = { AYANA_CG_DIR_REMOVE, 0ULL, 0ULL };
    if (nr == NR_MKDIRAT) {
      a[0] = AYANA_CG_DIR_MAKE;
      a[1] = (uint64_t)args[2] & 07777ULL;
      a[2] = (uint64_t)ctx->creds.fsuid | ((uint64_t)ctx->creds.fsgid << 32);
    }
    return cgroup_rpc(t, ctx, AYANA_KOP_CG_DIR, a, tail[0], NULL, 0u, NULL);
  }
  if (nr == NR_UNLINKAT) return !have ? -E_NOENT : (is_dir ? -E_ISDIR : -E_PERM);
  if (nr == NR_RENAMEAT || nr == NR_RENAMEAT2 || nr == NR_LINKAT) {
    if (!tail[0] || !tail[1]) return -E_XDEV;
    return have ? -E_PERM : -E_NOENT;
  }
  if (nr == NR_SYMLINKAT) return -E_PERM;
  if (nr == NR_MKNODAT) return have ? -E_EXIST : -E_PERM;
  if (nr == NR_TRUNCATE) {
    if (!have) return -E_NOENT;
    if (is_dir) return -E_ISDIR;
    return cgroup_dac(t, ctx, sc->real, 2u);
  }
  *handled = 0;
  return 0;
}

/* mount -t cgroup2: another view of the hierarchy, rooted at the root of the
 * cgroup namespace of the caller. */
static __attribute__((noinline))
long mount_cgroup2(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                   struct ayana_mount_scratch *sc, uint32_t rflags) {
  uint64_t a[3] = { AYANA_CG_NS_PATH, 0ULL, 0ULL };
  long r = cgroup_rpc(t, ctx, AYANA_KOP_CG_NS, a, NULL, sc->cwd, sizeof(sc->cwd), NULL);
  if (r < 0) return r;
  static const char dir[] = "/.ayana/cgroup";
  size_t rl = ayana_strlen(ctx->mount.root_real), pl = ayana_strlen(sc->cwd);
  if (pl == 1u) pl = 0u;       /* "/" */
  if (rl + sizeof(dir) + pl > sizeof(ctx->mount.rows[0].real_path)) return -E_NAMETOOLONG;
  ayana_memcpy(sc->tmp, ctx->mount.root_real, rl);
  ayana_memcpy(sc->tmp + rl, dir, sizeof(dir) - 1u);
  ayana_memcpy(sc->tmp + rl + sizeof(dir) - 1u, sc->cwd, pl);
  sc->tmp[rl + sizeof(dir) - 1u + pl] = '\0';
  /* Linux refuses the same file system on the same mount point. */
  if (ayana_mount_is_mountpoint(&ctx->mount, sc->virt) && ayana_strcmp(sc->real, sc->tmp) == 0) return -E_BUSY;
  return ayana_mount_add(&ctx->mount, sc->virt, sc->tmp, AYANA_MNT_DIR, rflags, -1);
}

static long handle_mount_umount(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                long nr, const long args[6]) {
  if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN)) return -E_PERM;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  struct ayana_mount_scratch *sc = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;

  long r = -E_INVAL;
  if (nr == NR_UMOUNT2) {
    long n = t->ops->copy_str_from_user(sc->tmp, (const char *)(uintptr_t)args[0], sizeof(sc->tmp));
    if (n < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return n; }
    struct ayana_mount_match m;
    int rc = ayana_mount_resolve_at(&ctx->mount, AT_FDCWD_VAL, sc->tmp, sc, &m,
                                    t->ops->gate, &g_mnt_nrs);
    if (rc < 0) {
      r = rc;
    } else {
      int32_t old_fd = -1;
      r = ayana_mount_remove_ex(&ctx->mount, sc->virt, &old_fd);
      if (r == 0 && old_fd >= 0 && old_fd != ctx->mount.root_fd) {
        t->ops->gate(NR_CLOSE, (long)old_fd, 0, 0, 0, 0, 0);
      }
    }
  } else {
    uint64_t mflags = (uint64_t)args[3];
    uint32_t rflags = AYANA_MNT_F_RUNTIME | ((mflags & MS_RDONLY_BIT) ? AYANA_MNT_F_RDONLY : 0u);
    long tn = t->ops->copy_str_from_user(sc->tmp, (const char *)(uintptr_t)args[1], sizeof(sc->tmp));
    if (tn < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return tn; }
    struct ayana_mount_match tm;
    int trc = ayana_mount_resolve_at(&ctx->mount, AT_FDCWD_VAL, sc->tmp, sc, &tm,
                                     t->ops->gate, &g_mnt_nrs);
    if (trc < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return trc; }

    if ((mflags & MS_BIND_BIT) != 0ULL) {
      if (args[0] == 0) {
        r = -E_FAULT;
      } else {
        struct ayana_mount_scratch *sc2 =
            (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc2));
        if (!sc2) { ayana_arena_free(ar, sc, sizeof(*sc)); return -E_NOMEM; }
        long sn = t->ops->copy_str_from_user(sc2->tmp, (const char *)(uintptr_t)args[0], sizeof(sc2->tmp));
        if (sn < 0) {
          ayana_arena_free(ar, sc2, sizeof(*sc2));
          ayana_arena_free(ar, sc, sizeof(*sc));
          return sn;
        }
        struct ayana_mount_match sm;
        int src_rc = ayana_mount_resolve_at(&ctx->mount, AT_FDCWD_VAL, sc2->tmp, sc2, &sm,
                                            t->ops->gate, &g_mnt_nrs);
        r = (src_rc < 0) ? src_rc : ayana_mount_add(&ctx->mount, sc->virt, sc2->real, AYANA_MNT_DIR, rflags, -1);
        ayana_arena_free(ar, sc2, sizeof(*sc2));
      }
    } else if ((mflags & MS_REMOUNT_BIT) != 0ULL) {
      r = ayana_mount_remount(&ctx->mount, sc->virt, (mflags & MS_RDONLY_BIT) ? 1u : 0u);
    } else {
      if (args[2] == 0) {
        r = -E_FAULT;
      } else {
        char fstype[64];
        long fn = t->ops->copy_str_from_user(fstype, (const char *)(uintptr_t)args[2], sizeof(fstype));
        if (fn < 0) {
          r = fn;
        } else if (fstype[0] == '\0' || ayana_strcmp(fstype, "none") == 0) {
          r = -E_INVAL;
        } else if (ayana_strcmp(fstype, "tmpfs") == 0 || ayana_strcmp(fstype, "ramfs") == 0) {
          r = ayana_mount_add(&ctx->mount, sc->virt, sc->real, AYANA_MNT_DIR, rflags, -1);
        } else if (ayana_strcmp(fstype, "proc") == 0) {
          r = ayana_mount_add(&ctx->mount, sc->virt, "/proc", AYANA_MNT_PASSTHROUGH, rflags, -1);
        } else if (ayana_strcmp(fstype, "sysfs") == 0) {
          r = ayana_mount_add(&ctx->mount, sc->virt, "/sys", AYANA_MNT_PASSTHROUGH, rflags, -1);
        } else if (ayana_strcmp(fstype, "devtmpfs") == 0) {
          r = ayana_mount_add(&ctx->mount, sc->virt, "/dev", AYANA_MNT_PASSTHROUGH, rflags, -1);
        } else if (ayana_strcmp(fstype, "devpts") == 0) {
          r = ayana_mount_add(&ctx->mount, sc->virt, "/dev/pts", AYANA_MNT_PASSTHROUGH, rflags, -1);
        } else if (ayana_strcmp(fstype, "cgroup2") == 0) {
          r = mount_cgroup2(t, ctx, sc, rflags);
        } else {
          r = -E_NODEV;
        }
      }
    }
  }
  ayana_arena_free(ar, sc, sizeof(*sc));
  return r;
}

static long handle_chroot(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  if (!ctx->mount.active_ns || !ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_CHROOT)) {
    return -E_PERM;
  }
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  struct ayana_mount_scratch *sc = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;

  long n = t->ops->copy_str_from_user(sc->tmp, (const char *)(uintptr_t)args[0], sizeof(sc->tmp));
  if (n < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return n; }

  struct ayana_mount_match m;
  int rc = ayana_mount_resolve_at(&ctx->mount, AT_FDCWD_VAL, sc->tmp, sc, &m,
                                  t->ops->gate, &g_mnt_nrs);
  if (rc < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return rc; }

  long dfd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->real,
                          O_PATH_VAL | O_DIRECTORY_VAL | O_CLOEXEC_VAL, 0, 0, 0);
  if (dfd < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return dfd; }
  t->ops->gate(NR_CLOSE, dfd, 0, 0, 0, 0, 0);

  size_t vn = ayana_strnlen(sc->virt, sizeof(ctx->mount.chroot_prefix) - 1u);
  ayana_memcpy(ctx->mount.chroot_prefix, sc->virt, vn);
  ctx->mount.chroot_prefix[vn] = '\0';
  ayana_arena_free(ar, sc, sizeof(*sc));
  return 0;
}

static long handle_unshare(struct ayana_thread *t, struct ayana_min_ctx *ctx, uint64_t flags) {
  uint64_t supported = CLONE_NEWCGROUP_BIT | CLONE_NEWNS_BIT | CLONE_NEWUTS_BIT | CLONE_NEWTIME_BIT |
                       CLONE_NEWUSER_BIT | CLONE_NEWIPC_BIT | CLONE_NEWPID_BIT | CLONE_NEWNET_BIT;
  if ((flags & ~supported) != 0ULL) return -E_INVAL;
  if ((flags & CLONE_NEWUSER_BIT) != 0ULL) {
    cur_creds(t, ctx)->ns_id++;
    cur_creds(t, ctx)->cap_eff = AYANA_CAP_FULL_MASK;
    cur_creds(t, ctx)->cap_prm = AYANA_CAP_FULL_MASK;
    cur_creds(t, ctx)->cap_bnd = AYANA_CAP_FULL_MASK;
  } else if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN)) {
    return -E_PERM;
  }
  if (flags & CLONE_NEWCGROUP_BIT) {
    uint64_t a[3] = { AYANA_CG_NS_UNSHARE, 0ULL, 0ULL };
    long r = cgroup_rpc(t, ctx, AYANA_KOP_CG_NS, a, NULL, NULL, 0u, NULL);
    if (r < 0) return r;
  }
  if (flags & CLONE_NEWUTS_BIT) ctx->uts.ns_id++;
  if (flags & CLONE_NEWTIME_BIT) ctx->time_ns.ns_id++;
  if (flags & CLONE_NEWPID_BIT) cur_pid(t, ctx)->ns_id++;
  return 0;
}

/* Virtual fchmod / fchown / fstat on an already-open descriptor. */

static __attribute__((noinline))
int patch_vfd_fstat(struct ayana_thread *t, struct ayana_min_ctx *ctx, int fd, uint8_t *st) {
  struct ayana_sh_vfd vfd;
  if (!ayana_vfd_lookup(&ctx->shstate, fd, &vfd, t->ops->gate, NR_GETSOCKOPT, NR_FSTAT)) {
    return 0;
  }
  uint64_t vsz = 0;
  uint32_t vmod = 0100444u;
  ayana_vfd_stat_meta((struct ayana_keeper_conn *)t->keeper_conn, vfd.cookie,
                      &vsz, &vmod, t->ops->gate, &g_vfd_nrs);
  uint32_t z = 0u;
  ayana_memcpy(st + STAT_MODE_OFF, &vmod, 4u);
  ayana_memcpy(st + STAT_UID_OFF, &z, 4u);
  ayana_memcpy(st + STAT_GID_OFF, &z, 4u);
  ayana_memcpy(st + 48u, &vsz, 8u);
  return 1;
}

static __attribute__((noinline))
long handle_fd_meta(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                    long nr, const long args[6]) {
  int fd = (int)args[0];
  if (ayana_fd_is_reserved(&ctx->fd_policy, fd)) return -E_BADF;

  if (nr == NR_FSTAT) {
    uint8_t st[160];
    long r = t->ops->gate(NR_FSTAT, fd, (long)(uintptr_t)st, 0, 0, 0, 0);
    if (r < 0) return r;
    if ((t->cond_flags & AYANA_COND_VFD) != 0u && t->keeper_conn && ctx->shstate.base) {
      if (patch_vfd_fstat(t, ctx, fd, st)) {
        long cr = t->ops->copy_to_user((void *)(uintptr_t)args[1], st, STAT_SIZE_BYTES);
        return cr < 0 ? cr : 0;
      }
    }
    struct ayana_xattr_meta meta;
    int has_m = ayana_meta_get_fd(t->ops->gate, NR_FGETXATTR, fd, &meta);
    if (!has_m) {
      char fdp[32];
      fmt_fd_proc_path(fd, fdp);
      has_m = ayana_meta_get_path(t->ops->gate, NR_GETXATTR, fdp, &meta);
    }
    ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                             has_m ? &meta : NULL, 0);
    long cr = t->ops->copy_to_user((void *)(uintptr_t)args[1], st, STAT_SIZE_BYTES);
    return cr < 0 ? cr : 0;
  }

  if (nr == NR_FCHMOD) {
    uint8_t st[160];
    long sr = t->ops->gate(NR_FSTAT, fd, (long)(uintptr_t)st, 0, 0, 0, 0);
    if (sr < 0) return sr;
    uint32_t cur_mode = 0u;
    ayana_memcpy(&cur_mode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = cur_mode & 0170000u;
    int is_dir = (ftype == 0040000u) ? 1 : 0;
    int can_xattr = (ftype == 0100000u || ftype == 0040000u) ? 1 : 0;

    struct ayana_xattr_meta meta;
    int has_m = ayana_meta_get_fd(t->ops->gate, NR_FGETXATTR, fd, &meta);
    uint32_t fuid = (has_m && (meta.flags & AYANA_META_F_HAS_UID)) ? meta.uid : 0u;
    if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_FOWNER) && cur_creds(t, ctx)->euid != fuid) {
      return -E_PERM;
    }

    uint32_t virt_mode = (uint32_t)args[1] & 07777u;
    uint32_t disk_mode = 0u;
    int need_x = ayana_disk_mode_for_virt(virt_mode, is_dir, &disk_mode);
    long r = t->ops->gate(NR_FCHMOD, fd, (long)disk_mode, 0, 0, 0, 0);
    if (r < 0) return r;
    if (can_xattr && (need_x || has_m)) {
      if (!has_m) ayana_memset(&meta, 0, sizeof(meta));
      meta.flags |= AYANA_META_F_HAS_MODE;
      meta.mode = virt_mode;
      long mr = ayana_meta_set_fd(t->ops->gate, NR_FSETXATTR, fd, &meta);
      if (mr < 0) return mr;
    }
    return 0;
  }

  if (nr == NR_FCHOWN) {
    uint8_t st[160];
    long sr = t->ops->gate(NR_FSTAT, fd, (long)(uintptr_t)st, 0, 0, 0, 0);
    if (sr < 0) return sr;
    uint32_t cur_mode = 0u;
    ayana_memcpy(&cur_mode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = cur_mode & 0170000u;
    uint32_t new_uid = (uint32_t)args[1];
    uint32_t new_gid = (uint32_t)args[2];
    if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_CHOWN)) {
      if (new_uid != 0xffffffffu && new_uid != cur_creds(t, ctx)->euid) return -E_PERM;
      if (new_gid != 0xffffffffu && !ayana_creds_in_group(cur_creds(t, ctx), new_gid)) return -E_PERM;
    }
    if (ftype != 0100000u && ftype != 0040000u) return 0; /* Linux forbids user.* xattr on pipes/devs/socks */
    struct ayana_xattr_meta meta;
    char fdp[32];
    int got_m = ayana_meta_get_fd(t->ops->gate, NR_FGETXATTR, fd, &meta);
    if (!got_m) {
      fmt_fd_proc_path(fd, fdp);
      got_m = ayana_meta_get_path(t->ops->gate, NR_GETXATTR, fdp, &meta);
    }
    if (!got_m) ayana_memset(&meta, 0, sizeof(meta));
    if (new_uid != 0xffffffffu) { meta.uid = new_uid; meta.flags |= AYANA_META_F_HAS_UID; }
    if (new_gid != 0xffffffffu) { meta.gid = new_gid; meta.flags |= AYANA_META_F_HAS_GID; }
    long mr = ayana_meta_set_fd(t->ops->gate, NR_FSETXATTR, fd, &meta);
    if (mr == -E_BADF) {
      fmt_fd_proc_path(fd, fdp);
      mr = ayana_meta_set_path(t->ops->gate, NR_SETXATTR, fdp, &meta);
    }
    if (mr < 0) return mr;
    return 0;
  }

  return -E_NOSYS;
}

static __attribute__((noinline))
long handle_path_meta_ops(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          long nr, const char *real_p, int is_shared_storage,
                          const long args[6]) {
  if (nr == NR_FCHMODAT || nr == NR_FCHMODAT2) {
    long flags = (nr == NR_FCHMODAT2) ? args[3] : 0L;
    uint8_t st[160];
    long sr = t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                           (long)(uintptr_t)st,
                           (flags & AT_SYMLINK_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0L, 0, 0);
    if (sr < 0) return sr; /* returns -ENOENT even on /sdcard when file does not exist! */
    if (is_shared_storage) return 0;

    uint32_t cur_mode = 0u;
    ayana_memcpy(&cur_mode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = cur_mode & 0170000u;
    int is_dir = (ftype == 0040000u) ? 1 : 0;
    int can_xattr = (ftype == 0100000u || ftype == 0040000u) ? 1 : 0;

    int is_pfd_p = (ayana_strncmp(real_p, "/proc/self/fd/", 14u) == 0) ? 1 : 0;
    long gx_nr = (is_pfd_p && !(flags & AT_SYMLINK_NOFOLLOW)) ? NR_GETXATTR : NR_LGETXATTR;
    long sx_nr = (is_pfd_p && !(flags & AT_SYMLINK_NOFOLLOW)) ? NR_SETXATTR : NR_LSETXATTR;
    struct ayana_xattr_meta meta;
    int has_m = ayana_meta_get_path(t->ops->gate, gx_nr, real_p, &meta);
    uint32_t fuid = (has_m && (meta.flags & AYANA_META_F_HAS_UID)) ? meta.uid : 0u;
    if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_FOWNER) && cur_creds(t, ctx)->euid != fuid) {
      return -E_PERM;
    }

    uint32_t virt_mode = (uint32_t)args[2] & 07777u;
    uint32_t disk_mode = 0u;
    int need_x = ayana_disk_mode_for_virt(virt_mode, is_dir, &disk_mode);
    long r = t->ops->gate(NR_FCHMODAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                          (long)disk_mode, 0, 0, 0);
    if (r < 0) return r;
    if (can_xattr && (need_x || has_m)) {
      if (!has_m) ayana_memset(&meta, 0, sizeof(meta));
      meta.flags |= AYANA_META_F_HAS_MODE;
      meta.mode = virt_mode;
      long mr = ayana_meta_set_path(t->ops->gate, sx_nr, real_p, &meta);
      if (mr < 0) return mr;
    }
    return 0;
  }

  if (nr == NR_FCHOWNAT) {
    uint8_t st[160];
    long sr = t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                           (long)(uintptr_t)st,
                           (args[4] & AT_SYMLINK_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0L, 0, 0);
    if (sr < 0) return sr; /* returns -ENOENT even on /sdcard when file does not exist! */
    if (is_shared_storage) return 0;

    uint32_t cur_mode = 0u;
    ayana_memcpy(&cur_mode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = cur_mode & 0170000u;

    uint32_t new_uid = (uint32_t)args[2];
    uint32_t new_gid = (uint32_t)args[3];
    if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_CHOWN)) {
      if (new_uid != 0xffffffffu && new_uid != cur_creds(t, ctx)->euid) return -E_PERM;
      if (new_gid != 0xffffffffu && !ayana_creds_in_group(cur_creds(t, ctx), new_gid)) return -E_PERM;
    }
    /* Linux VFS forbids user.* xattrs on symlinks, FIFOs, sockets, and real devices. */
    if (ftype != 0100000u && ftype != 0040000u) return 0;

    int is_pfd_p = (ayana_strncmp(real_p, "/proc/self/fd/", 14u) == 0) ? 1 : 0;
    long gx_nr = (is_pfd_p && !(args[4] & AT_SYMLINK_NOFOLLOW)) ? NR_GETXATTR : NR_LGETXATTR;
    long sx_nr = (is_pfd_p && !(args[4] & AT_SYMLINK_NOFOLLOW)) ? NR_SETXATTR : NR_LSETXATTR;
    struct ayana_xattr_meta meta;
    if (!ayana_meta_get_path(t->ops->gate, gx_nr, real_p, &meta)) {
      ayana_memset(&meta, 0, sizeof(meta));
    }
    if (new_uid != 0xffffffffu) { meta.uid = new_uid; meta.flags |= AYANA_META_F_HAS_UID; }
    if (new_gid != 0xffffffffu) { meta.gid = new_gid; meta.flags |= AYANA_META_F_HAS_GID; }
    long mr = ayana_meta_set_path(t->ops->gate, sx_nr, real_p, &meta);
    if (mr < 0) return mr;
    return 0;
  }

  if (nr == NR_MKDIRAT) {
    uint32_t virt_mode = (uint32_t)args[2] & 07777u;
    uint32_t disk_mode = 0u;
    int need_x = ayana_disk_mode_for_virt(virt_mode, 1, &disk_mode);
    long r = t->ops->gate(NR_MKDIRAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                          (long)disk_mode, 0, 0, 0);
    if (r < 0) return r;
    if (!is_shared_storage && (need_x || cur_creds(t, ctx)->fsuid != 0u || cur_creds(t, ctx)->fsgid != 0u)) {
      struct ayana_xattr_meta meta;
      ayana_memset(&meta, 0, sizeof(meta));
      if (cur_creds(t, ctx)->fsuid != 0u) { meta.uid = cur_creds(t, ctx)->fsuid; meta.flags |= AYANA_META_F_HAS_UID; }
      if (cur_creds(t, ctx)->fsgid != 0u) { meta.gid = cur_creds(t, ctx)->fsgid; meta.flags |= AYANA_META_F_HAS_GID; }
      if (need_x) { meta.mode = virt_mode; meta.flags |= AYANA_META_F_HAS_MODE; }
      if (meta.flags != 0u) {
        long mr = ayana_meta_set_path(t->ops->gate, NR_LSETXATTR, real_p, &meta);
        if (mr < 0) {
          t->ops->gate(NR_UNLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p, AT_REMOVEDIR_VAL, 0, 0, 0);
          return mr;
        }
      }
    }
    return 0;
  }

  if (nr == NR_MKNODAT) {
    uint32_t mode = (uint32_t)args[2];
    uint32_t ftype = mode & 0170000u;
    if (ftype == 0020000u || ftype == 0060000u) {
      if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_MKNOD)) return -E_PERM;
      long fd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                             O_WRONLY_VAL | O_CREAT_VAL | O_EXCL_VAL | O_CLOEXEC_VAL,
                             0600, 0, 0);
      if (fd < 0) return fd;
      uint64_t dev = (uint64_t)args[3];
      struct ayana_xattr_meta meta;
      ayana_memset(&meta, 0, sizeof(meta));
      meta.flags = AYANA_META_F_HAS_UID | AYANA_META_F_HAS_GID |
                   AYANA_META_F_HAS_MODE | AYANA_META_F_HAS_RDEV;
      meta.uid = cur_creds(t, ctx)->fsuid;
      meta.gid = cur_creds(t, ctx)->fsgid;
      meta.mode = mode;
      meta.rdev_major = (uint32_t)(((dev >> 8) & 0xfffu) | ((dev >> 32) & 0xfffff000u));
      meta.rdev_minor = (uint32_t)((dev & 0xffu) | ((dev >> 12) & 0xffffff00u));
      long mr = ayana_meta_set_fd(t->ops->gate, NR_FSETXATTR, (int)fd, &meta);
      t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
      if (mr < 0) {
        t->ops->gate(NR_UNLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p, 0, 0, 0, 0);
        return mr;
      }
      return 0;
    }
    return t->ops->gate(NR_MKNODAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                        args[2], args[3], 0, 0);
  }

  if (nr == NR_FACCESSAT || nr == NR_FACCESSAT2) {
    uint8_t st[160];
    long sr = t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                           (long)(uintptr_t)st, 0, 0, 0);
    if (sr < 0) return sr;
    uint32_t want = (uint32_t)args[2] & 7u;
    if (want == 0u) return 0; /* F_OK */
    uint32_t pre_mode = 0u;
    ayana_memcpy(&pre_mode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = pre_mode & 0170000u;
    if (ftype == 0120000u /* S_IFLNK */) {
      struct ayana_arena *ar = thread_arena(t, ctx);
      char *sp = ar ? (char *)ayana_arena_alloc(ar, AYANA_PATH_MAX) : NULL;
      if (sp) {
        if (hl_probe_store_link(t, ctx, AT_FDCWD_VAL, real_p, NULL, 0u, sp, AYANA_PATH_MAX)) {
          if (t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)sp,
                           (long)(uintptr_t)st, 0, 0, 0) == 0) {
            struct ayana_xattr_meta hmeta;
            int hm = (!is_shared_storage) ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, sp, &hmeta) : 0;
            ayana_arena_free(ar, sp, AYANA_PATH_MAX);
            ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                                     hm ? &hmeta : NULL, is_shared_storage);
            long cr2 = t->ops->copy_to_user((void *)(uintptr_t)args[2], st, STAT_SIZE_BYTES);
            return cr2 < 0 ? cr2 : 0;
          }
        }
        ayana_arena_free(ar, sp, AYANA_PATH_MAX);
      }
    }
    struct ayana_xattr_meta meta;
    int has_m = (!is_shared_storage && (ftype == 0100000u || ftype == 0040000u))
                    ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, real_p, &meta)
                    : 0;
    ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                             has_m ? &meta : NULL, is_shared_storage);
    uint32_t fuid = 0u, fgid = 0u, fmode = 0u;
    ayana_memcpy(&fuid, st + STAT_UID_OFF, 4u);
    ayana_memcpy(&fgid, st + STAT_GID_OFF, 4u);
    ayana_memcpy(&fmode, st + STAT_MODE_OFF, 4u);
    return ayana_dac_check(cur_creds(t, ctx), fuid, fgid, fmode, want);
  }

  return -E_NOSYS;
}

static void fmt_fd_proc_path(long fd, char out[32]) {
  ayana_memcpy(out, "/proc/self/fd/", 14u);
  char d[16];
  int dt = 0;
  uint64_t uv = (uint64_t)fd;
  do { d[dt++] = (char)('0' + (uv % 10u)); uv /= 10u; } while (uv > 0u && dt < 15);
  int p = 14;
  while (dt > 0) out[p++] = d[--dt];
  out[p] = '\0';
}

/* Fast O_PATH RESOLVE_IN_ROOT path for newfstatat/statx/faccessat on rootfs:
 * eliminates parent openat2 + readlinkat(/proc/self/fd) + second kernel path walk,
 * returns -ENOENT in 1 syscall, and skips getxattr completely on symlinks/FIFOs.
 * Sets *out_handled = 1 if answered (success or definitive errno). */
static __attribute__((noinline))
long try_stat_or_access_opath(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                              long nr, const struct ayana_mount_match *m,
                              int nofollow, struct ayana_mount_scratch *sc,
                              const long args[6], int *out_handled) {
  *out_handled = 0;
  long ofd = ayana_mount_open_opath(&ctx->mount, m, nofollow, sc, t->ops->gate, &g_mnt_nrs);
  if (ofd < 0) {
    if (ofd == -E_NOENT || ofd == -E_NOTDIR || ofd == -E_LOOP || ofd == -E_NAMETOOLONG) {
      *out_handled = 1;
      return ofd;
    }
    return 0; /* tripwire -EACCES, -EXDEV, -ENOSYS -> fall back cleanly */
  }

  *out_handled = 1;
  if (fd_points_into_hidden_ayana(t, ctx, ofd, 1)) {
    t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
    return -E_NOENT;
  }
  int is_ss = (m->flags & AYANA_MNT_F_SHARED_STORAGE) ? 1 : 0;

  if (nr == NR_FACCESSAT || nr == NR_FACCESSAT2) {
    uint32_t want = (uint32_t)args[2] & 7u;
    if (want == 0u) {
      t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
      return 0; /* F_OK */
    }
    uint8_t *st = (uint8_t *)sc->cwd;
    long sr = t->ops->gate(NR_FSTAT, ofd, (long)(uintptr_t)st, 0, 0, 0, 0);
    if (sr < 0) { t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0); return sr; }
    uint32_t fmode = 0u;
    ayana_memcpy(&fmode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = fmode & 0170000u;
    struct ayana_xattr_meta meta;
    int has_m = 0;
    if (!is_ss && (ftype == 0100000u || ftype == 0040000u)) {
      char fdp[32];
      fmt_fd_proc_path(ofd, fdp);
      has_m = ayana_meta_get_path(t->ops->gate, NR_GETXATTR, fdp, &meta);
    }
    t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
    ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                             has_m ? &meta : NULL, is_ss);
    uint32_t fuid = 0u, fgid = 0u;
    ayana_memcpy(&fuid, st + STAT_UID_OFF, 4u);
    ayana_memcpy(&fgid, st + STAT_GID_OFF, 4u);
    ayana_memcpy(&fmode, st + STAT_MODE_OFF, 4u);
    return ayana_dac_check(cur_creds(t, ctx), fuid, fgid, fmode, want);
  }

  if (nr == NR_NEWFSTATAT) {
    uint8_t *st = (uint8_t *)sc->cwd;
    long r = t->ops->gate(NR_FSTAT, ofd, (long)(uintptr_t)st, 0, 0, 0, 0);
    if (r < 0) { t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0); return r; }
    uint32_t fmode = 0u;
    ayana_memcpy(&fmode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = fmode & 0170000u;
    if (ftype == 0120000u /* S_IFLNK */ &&
        hl_probe_store_link(t, ctx, ofd, "", NULL, 0u, sc->tmp, sizeof(sc->tmp))) {
      long r2 = t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->tmp,
                             (long)(uintptr_t)st, 0, 0, 0);
      if (r2 == 0) {
        struct ayana_xattr_meta hmeta;
        int hm = (!is_ss) ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, sc->tmp, &hmeta) : 0;
        t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
        ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                                 hm ? &hmeta : NULL, is_ss);
        long cr2 = t->ops->copy_to_user((void *)(uintptr_t)args[2], st, STAT_SIZE_BYTES);
        return cr2 < 0 ? cr2 : 0;
      }
    }
    struct ayana_xattr_meta meta;
    int has_m = 0;
    if (!is_ss && (ftype == 0100000u || ftype == 0040000u)) {
      char fdp[32];
      fmt_fd_proc_path(ofd, fdp);
      has_m = ayana_meta_get_path(t->ops->gate, NR_GETXATTR, fdp, &meta);
    }
    t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
    ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                             has_m ? &meta : NULL, is_ss);
    long cr = t->ops->copy_to_user((void *)(uintptr_t)args[2], st, STAT_SIZE_BYTES);
    return cr < 0 ? cr : 0;
  }

  /* NR_STATX */
  uint8_t *sx = (uint8_t *)sc->cwd;
  long r = t->ops->gate(NR_STATX, ofd, (long)(uintptr_t)"",
                        args[2] | AT_EMPTY_PATH_BIT, args[3], (long)(uintptr_t)sx, 0);
  if (r < 0) { t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0); return r; }
  uint16_t smode = 0u;
  ayana_memcpy(&smode, sx + 0x1cu, 2u); /* stx_mode offset 28 */
  uint32_t ftype = (uint32_t)smode & 0170000u;
  if (ftype == 0120000u /* S_IFLNK */ &&
      hl_probe_store_link(t, ctx, ofd, "", NULL, 0u, sc->tmp, sizeof(sc->tmp))) {
    long r2 = t->ops->gate(NR_STATX, AT_FDCWD_VAL, (long)(uintptr_t)sc->tmp,
                           0, args[3], (long)(uintptr_t)sx, 0);
    if (r2 == 0) {
      struct ayana_xattr_meta hmeta;
      int hm = (!is_ss) ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, sc->tmp, &hmeta) : 0;
      t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
      ayana_statx_patch(sx, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                        hm ? &hmeta : NULL, is_ss);
      long cr2 = t->ops->copy_to_user((void *)(uintptr_t)args[4], sx, STATX_SIZE_BYTES);
      return cr2 < 0 ? cr2 : 0;
    }
  }
  struct ayana_xattr_meta meta;
  int has_m = 0;
  if (!is_ss && (ftype == 0100000u || ftype == 0040000u)) {
    char fdp[32];
    fmt_fd_proc_path(ofd, fdp);
    has_m = ayana_meta_get_path(t->ops->gate, NR_GETXATTR, fdp, &meta);
  }
  t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
  ayana_statx_patch(sx, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                    has_m ? &meta : NULL, is_ss);
  long cr = t->ops->copy_to_user((void *)(uintptr_t)args[4], sx, STATX_SIZE_BYTES);
  return cr < 0 ? cr : 0;
}

static __attribute__((noinline))
long handle_stat_path(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                      long nr, const char *real_p, int is_shared_storage,
                      const long args[6]) {
  if (nr == NR_NEWFSTATAT) {
    uint8_t st[160];
    long r = t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                          (long)(uintptr_t)st, args[3], 0, 0);
    if (r < 0) return r;
    uint32_t pre_mode = 0u;
    ayana_memcpy(&pre_mode, st + STAT_MODE_OFF, 4u);
    uint32_t ftype = pre_mode & 0170000u;
    struct ayana_xattr_meta meta;
    int has_m = (!is_shared_storage && (ftype == 0100000u || ftype == 0040000u))
                    ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, real_p, &meta)
                    : 0;
    ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                             has_m ? &meta : NULL, is_shared_storage);
    long cr = t->ops->copy_to_user((void *)(uintptr_t)args[2], st, STAT_SIZE_BYTES);
    return cr < 0 ? cr : 0;
  }
  if (nr == NR_STATX) {
    uint8_t sx[STATX_SIZE_BYTES];
    long r = t->ops->gate(NR_STATX, AT_FDCWD_VAL, (long)(uintptr_t)real_p,
                          args[2], args[3], (long)(uintptr_t)sx, 0);
    if (r < 0) return r;
    uint16_t sm = 0u;
    ayana_memcpy(&sm, sx + 0x1cu, 2u);
    if (((uint32_t)sm & 0170000u) == 0120000u /* S_IFLNK */) {
      struct ayana_arena *ar = thread_arena(t, ctx);
      char *sp = ar ? (char *)ayana_arena_alloc(ar, AYANA_PATH_MAX) : NULL;
      if (sp) {
        if (hl_probe_store_link(t, ctx, AT_FDCWD_VAL, real_p, NULL, 0u, sp, AYANA_PATH_MAX)) {
          if (t->ops->gate(NR_STATX, AT_FDCWD_VAL, (long)(uintptr_t)sp,
                           0, args[3], (long)(uintptr_t)sx, 0) == 0) {
            struct ayana_xattr_meta hmeta;
            int hm = (!is_shared_storage) ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, sp, &hmeta) : 0;
            ayana_arena_free(ar, sp, AYANA_PATH_MAX);
            ayana_statx_patch(sx, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                              hm ? &hmeta : NULL, is_shared_storage);
            long cr2 = t->ops->copy_to_user((void *)(uintptr_t)args[4], sx, STATX_SIZE_BYTES);
            return cr2 < 0 ? cr2 : 0;
          }
        }
        ayana_arena_free(ar, sp, AYANA_PATH_MAX);
      }
    }
    struct ayana_xattr_meta meta;
    int has_m = (!is_shared_storage) ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, real_p, &meta) : 0;
    ayana_statx_patch(sx, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                      has_m ? &meta : NULL, is_shared_storage);
    long cr = t->ops->copy_to_user((void *)(uintptr_t)args[4], sx, STATX_SIZE_BYTES);
    return cr < 0 ? cr : 0;
  }
  return -E_NOSYS;
}

/* Table-driven path syscall translator (principle 7: driven by ayana_syscalls_aarch64). */
static __attribute__((noinline))
long handle_path_syscall(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                         long nr, const struct ayana_syscall_desc *d,
                         const long args[6]) {
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  struct ayana_mount_scratch *sc = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;

  long x[6];
  for (int i = 0; i < 6; i++) x[i] = args[i];

  /* Fast dedicated handling for openat / openat2 (+ non-root DAC check + disk mode rule). */
  if (nr == NR_OPENAT || nr == NR_OPENAT2) {
    long pr = t->ops->copy_str_from_user(sc->tmp, (const char *)(uintptr_t)args[1], sizeof(sc->tmp));
    if (pr < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return pr; }
    if (ctx->mount.active_ns) {
      struct ayana_mount_match hm_chk;
      if (ayana_mount_resolve_at(&ctx->mount, args[0], sc->tmp, sc, &hm_chk, t->ops->gate, &g_mnt_nrs) > 0 &&
          is_hidden_ayana_vpath(sc->virt)) {
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_NOENT;
      }
    }
    uint64_t oflags = (uint64_t)args[2];
    uint64_t omode = (uint64_t)args[3];
    if (nr == NR_OPENAT2) {
      struct ayana_open_how how;
      long cr = t->ops->copy_from_user(&how, (const void *)(uintptr_t)args[2], sizeof(how));
      if (cr < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return cr; }
      oflags = how.flags;
      omode = how.mode;
    }

    uint32_t disk_mode = (uint32_t)omode;
    int need_xattr_mode = 0;
    if ((oflags & (uint64_t)O_CREAT_VAL) != 0ULL) {
      need_xattr_mode = ayana_disk_mode_for_virt((uint32_t)omode, 0, &disk_mode);
    }

    /* Refuse hidden /.ayana targets reached through guest symlinks BEFORE the
     * kernel open: O_CREAT/O_TRUNC are side effects that a post-open check
     * cannot undo. refine_real follows links inside root (or resolves the
     * parent for a non-existent leaf), so sc->real is the true location. */
    if (ctx->mount.active_ns) {
      struct ayana_mount_match hm_pre;
      if (ayana_mount_resolve_at(&ctx->mount, args[0], sc->tmp, sc, &hm_pre, t->ops->gate, &g_mnt_nrs) > 0) {
        int nf_pre = ((oflags & (uint64_t)O_NOFOLLOW_VAL) != 0ULL) ? 1 : 0;
        if (ayana_mount_refine_real(&ctx->mount, &hm_pre, nf_pre, sc, t->ops->gate, &g_mnt_nrs) >= 0 &&
            is_hidden_ayana_real(ctx, sc->real, 1)) {
          ayana_arena_free(ar, sc, sizeof(*sc));
          return -E_NOENT;
        }
        if (!nf_pre) cgroup_follow_fd_link(t, ctx, sc);
        if (cgroup_tail(ctx, sc->real)) {
          long cfd = cgroup_open(t, ctx, sc, hm_pre.flags, oflags);
          ayana_arena_free(ar, sc, sizeof(*sc));
          return cfd;
        }
      }
    }

    /* Non-root virtual DAC check on existing target file (3.2). */
    if (cur_creds(t, ctx)->euid != 0u && !ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_DAC_OVERRIDE)) {
      struct ayana_mount_match dm;
      const char *chk_p = sc->tmp;
      int is_ss = 0;
      if (ctx->mount.active_ns) {
        if (ayana_mount_resolve_at(&ctx->mount, args[0], sc->tmp, sc, &dm, t->ops->gate, &g_mnt_nrs) > 0) {
          chk_p = sc->real;
          is_ss = (dm.flags & AYANA_MNT_F_SHARED_STORAGE) ? 1 : 0;
        }
      }
      uint8_t *st = (uint8_t *)sc->cwd; /* 1024 B arena scratch */
      if (t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)chk_p,
                       (long)(uintptr_t)st, 0, 0, 0) == 0) {
        struct ayana_xattr_meta meta;
        int hm = (!is_ss) ? ayana_meta_get_path(t->ops->gate, NR_LGETXATTR, chk_p, &meta) : 0;
        ayana_stat_patch_aarch64(st, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid,
                                 hm ? &meta : NULL, is_ss);
        uint32_t fuid = 0u, fgid = 0u, fmode = 0u;
        ayana_memcpy(&fuid, st + STAT_UID_OFF, 4u);
        ayana_memcpy(&fgid, st + STAT_GID_OFF, 4u);
        ayana_memcpy(&fmode, st + STAT_MODE_OFF, 4u);
        uint32_t acc = (uint32_t)(oflags & 3ULL);
        uint32_t want = (acc == 0u) ? 4u : ((acc == 1u) ? 2u : 6u);
        if ((oflags & (uint64_t)O_PATH_VAL) == 0ULL && ayana_dac_check(cur_creds(t, ctx), fuid, fgid, fmode, want) < 0) {
          ayana_arena_free(ar, sc, sizeof(*sc));
          return -E_ACCES;
        }
      }
    }

    /* Route keeper-generated /proc files through VFD_OPEN when keeper is connected (4.9). */
    if (t->keeper_conn && ((struct ayana_keeper_conn *)t->keeper_conn)->fd >= 0 &&
        ctx->shstate.base) {
      struct ayana_mount_match gm;
      const char *vp_chk = sc->tmp;
      if (ctx->mount.active_ns) {
        if (ayana_mount_resolve_at(&ctx->mount, args[0], sc->tmp, sc, &gm,
                                   t->ops->gate, &g_mnt_nrs) > 0) {
          vp_chk = sc->virt;
        }
      }
      if (ayana_vfd_is_generated_path(vp_chk)) {
        uint64_t acc = oflags & 3ULL;
        if ((acc == 1ULL || acc == 2ULL) &&
            (ayana_strcmp(vp_chk, "/proc/sys/kernel/hostname") == 0 ||
             ayana_strcmp(vp_chk, "/proc/sys/kernel/pid_max") == 0 ||
             ayana_strcmp(vp_chk, "/proc/ayana/ctl") == 0) &&
            !ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN)) {
          ayana_arena_free(ar, sc, sizeof(*sc));
          return -E_ACCES;
        }
        long vfd = ayana_vfd_open((struct ayana_keeper_conn *)t->keeper_conn,
                                  cur_pid(t, ctx)->pid_real, cur_pid(t, ctx)->pid_virt,
                                  vp_chk, oflags, t->ops->gate, &g_vfd_nrs);
        ayana_arena_free(ar, sc, sizeof(*sc));
        if (vfd >= 0) {
          if (ayana_fd_check_new(&ctx->fd_policy, vfd) < 0) {
            t->ops->gate(NR_CLOSE, vfd, 0, 0, 0, 0, 0);
            return -E_MFILE;
          }
          ofd_record_new(ctx, vfd);
          ayana_min_set_vfd_active(t);
        }
        return vfd;
      }
    }

    int creat_is_ss = 0;
    int creat_existed = 0;
    int creat_resolved = 0;
    if ((oflags & (uint64_t)O_CREAT_VAL) != 0ULL &&
        (need_xattr_mode || cur_creds(t, ctx)->fsuid != 0u || cur_creds(t, ctx)->fsgid != 0u)) {
      struct ayana_mount_match cm;
      const char *chk_p = sc->tmp;
      long chk_dfd = args[0];
      if (ctx->mount.active_ns) {
        if (ayana_mount_resolve_at(&ctx->mount, args[0], sc->tmp, sc, &cm,
                                   t->ops->gate, &g_mnt_nrs) > 0) {
          chk_p = sc->real;
          chk_dfd = AT_FDCWD_VAL;
          creat_resolved = 1;
          creat_is_ss = (cm.flags & AYANA_MNT_F_SHARED_STORAGE) ? 1 : 0;
        }
      }
      if (!creat_is_ss && (!ctx->mount.active_ns || creat_resolved)) {
        uint8_t *st_pre = (uint8_t *)sc->cwd;
        if (t->ops->gate(NR_NEWFSTATAT, chk_dfd, (long)(uintptr_t)chk_p,
                         (long)(uintptr_t)st_pre, AT_SYMLINK_NOFOLLOW, 0, 0) == 0) {
          creat_existed = 1;
        }
      }
    }

    long fd = ayana_mount_open(&ctx->mount, args[0], sc->tmp, oflags, (uint64_t)disk_mode,
                               sc, t->ops->gate, &g_mnt_nrs);
    if (fd == -40 /* -ELOOP */ && (oflags & (uint64_t)O_NOFOLLOW_VAL) != 0ULL && ctx->mount.active_ns) {
      struct ayana_mount_match hm;
      if (ayana_mount_resolve_at(&ctx->mount, args[0], sc->tmp, sc, &hm, t->ops->gate, &g_mnt_nrs) > 0 &&
          ayana_mount_refine_real(&ctx->mount, &hm, 1, sc, t->ops->gate, &g_mnt_nrs) >= 0 &&
          hl_probe_store_link(t, ctx, AT_FDCWD_VAL, sc->real, NULL, 0u, sc->cwd, sizeof(sc->cwd))) {
        fd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->cwd,
                          (long)(oflags & ~(uint64_t)O_NOFOLLOW_VAL), (long)disk_mode, 0, 0);
      }
    }
    if (fd >= 0 && (oflags & (uint64_t)O_CREAT_VAL) != 0ULL &&
        !creat_is_ss && !creat_existed &&
        (need_xattr_mode || cur_creds(t, ctx)->fsuid != 0u || cur_creds(t, ctx)->fsgid != 0u)) {
      struct ayana_xattr_meta meta;
      ayana_memset(&meta, 0, sizeof(meta));
      if (cur_creds(t, ctx)->fsuid != 0u) { meta.uid = cur_creds(t, ctx)->fsuid; meta.flags |= AYANA_META_F_HAS_UID; }
      if (cur_creds(t, ctx)->fsgid != 0u) { meta.gid = cur_creds(t, ctx)->fsgid; meta.flags |= AYANA_META_F_HAS_GID; }
      if (need_xattr_mode) { meta.mode = (uint32_t)omode & 07777u; meta.flags |= AYANA_META_F_HAS_MODE; }
      if (meta.flags != 0u) {
        long mr = ayana_meta_set_fd(t->ops->gate, NR_FSETXATTR, (int)fd, &meta);
        if (mr < 0) {
          t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
          if (!ctx->mount.active_ns) {
            t->ops->gate(NR_UNLINKAT, args[0], (long)(uintptr_t)sc->tmp, 0, 0, 0, 0);
          } else {
            struct ayana_mount_match um;
            /* Only unlink when the path resolved cleanly: on a refine error we
             * would otherwise unlink whatever sc->real currently holds (e.g. the
             * loop symlink itself). Leaving the created file is the safe outcome. */
            if (ayana_mount_resolve_at(&ctx->mount, args[0], sc->tmp, sc, &um,
                                       t->ops->gate, &g_mnt_nrs) > 0 &&
                ayana_mount_refine_real(&ctx->mount, &um, 1, sc, t->ops->gate, &g_mnt_nrs) >= 0) {
              t->ops->gate(NR_UNLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->real, 0, 0, 0, 0);
            }
          }
          ayana_arena_free(ar, sc, sizeof(*sc));
          return mr;
        }
      }
    }
    if (fd >= 0 && fd_points_into_hidden_ayana(t, ctx, fd, 1)) {
      t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
      ayana_arena_free(ar, sc, sizeof(*sc));
      return -E_NOENT;
    }
    int track_pfd = (fd >= 0 && (is_proc_fd_dir_path(sc->virt) || is_proc_fd_dir_path(sc->tmp))) ? 1 : 0;
    int track_rt = (fd >= 0 && ctx->mount.active_ns &&
                    (ayana_strcmp(sc->virt, "/") == 0 || ayana_strcmp(sc->tmp, "/") == 0)) ? 1 : 0;
    ayana_arena_free(ar, sc, sizeof(*sc));
    if (fd >= 0 && ayana_fd_check_new(&ctx->fd_policy, fd) < 0) {
      t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
      return -E_MFILE;
    }
    if (track_pfd && track_proc_fd_dir(ctx, (int)fd) < 0) {
      t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
      return -E_MFILE;
    }
    if (track_rt && track_root_dir(ctx, (int)fd) < 0) {
      untrack_proc_fd_dir(ctx, (int)fd);
      t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
      return -E_MFILE;
    }
    if (fd >= 0) ofd_record_new(ctx, fd);
    return fd;
  }

  /* Special empty-path cases (utimensat NULL path, newfstatat/statx AT_EMPTY_PATH). */
  if (nr == NR_UTIMENSAT && args[1] == 0) {
    ayana_arena_free(ar, sc, sizeof(*sc));
    return t->ops->gate(nr, args[0], args[1], args[2], args[3], args[4], args[5]);
  }
  if ((nr == NR_FCHOWNAT && (args[4] & AT_EMPTY_PATH_BIT) != 0) ||
      (nr == NR_FCHMODAT2 && (args[3] & AT_EMPTY_PATH_BIT) != 0)) {
    long pr = t->ops->copy_str_from_user(sc->tmp, (const char *)(uintptr_t)args[1], sizeof(sc->tmp));
    if (pr < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return pr; }
    if (sc->tmp[0] == '\0') {
      ayana_arena_free(ar, sc, sizeof(*sc));
      if (nr == NR_FCHOWNAT) {
        long fargs[6] = { args[0], args[2], args[3], 0, 0, 0 };
        return handle_fd_meta(t, ctx, NR_FCHOWN, fargs);
      }
      long fargs[6] = { args[0], args[2], 0, 0, 0, 0 };
      return handle_fd_meta(t, ctx, NR_FCHMOD, fargs);
    }
  }
  if ((nr == NR_NEWFSTATAT && (args[3] & AT_EMPTY_PATH_BIT) != 0) ||
      (nr == NR_STATX && (args[2] & AT_EMPTY_PATH_BIT) != 0)) {
    long pr = t->ops->copy_str_from_user(sc->tmp, (const char *)(uintptr_t)args[1], sizeof(sc->tmp));
    if (pr < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return pr; }
    if (sc->tmp[0] == '\0') {
      if (nr == NR_NEWFSTATAT) {
        ayana_arena_free(ar, sc, sizeof(*sc));
        long fargs[6] = { args[0], args[2], 0, 0, 0, 0 };
        return handle_fd_meta(t, ctx, NR_FSTAT, fargs);
      }
      uint8_t *sx = (uint8_t *)sc->real;
      long r = t->ops->gate(NR_STATX, args[0], args[1], args[2], args[3], (long)(uintptr_t)sx, 0);
      if (r == 0) {
        struct ayana_xattr_meta meta;
        int hm = ayana_meta_get_fd(t->ops->gate, NR_FGETXATTR, (int)args[0], &meta);
        ayana_statx_patch(sx, cur_creds(t, ctx)->real_uid, cur_creds(t, ctx)->real_gid, hm ? &meta : NULL, 0);
        long cr = t->ops->copy_to_user((void *)(uintptr_t)args[4], sx, STATX_SIZE_BYTES);
        if (cr < 0) r = cr;
      }
      ayana_arena_free(ar, sc, sizeof(*sc));
      return r;
    }
  }

  /* Translate up to 2 path arguments via mount table. */
  struct ayana_mount_scratch *sc2 = NULL;
  struct ayana_mount_match m[2];
  ayana_memset(m, 0, sizeof(m));

  for (int i = 0; i < 2; i++) {
    int pa = d->path_arg[i];
    if (pa < 0) continue;
    if (nr == NR_SYMLINKAT && i == 0) continue;

    const char *up = (const char *)(uintptr_t)args[pa];
    if (!up) {
      if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
      ayana_arena_free(ar, sc, sizeof(*sc));
      return -E_FAULT;
    }

    struct ayana_mount_scratch *cur = sc;
    if (i == 1) {
      sc2 = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc2));
      if (!sc2) { ayana_arena_free(ar, sc, sizeof(*sc)); return -E_NOMEM; }
      cur = sc2;
    }

    long pr = t->ops->copy_str_from_user(cur->tmp, up, sizeof(cur->tmp));
    if (pr < 0) {
      if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
      ayana_arena_free(ar, sc, sizeof(*sc));
      return pr;
    }

    if (ctx->mount.active_ns) {
      int da = d->dirfd_arg[i];
      long dfd = (da >= 0) ? (long)(int32_t)args[da] : AT_FDCWD_VAL;
      int rc = ayana_mount_resolve_at(&ctx->mount, dfd, cur->tmp, cur, &m[i],
                                      t->ops->gate, &g_mnt_nrs);
      if (rc < 0) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return rc;
      }
      if (is_hidden_ayana_vpath(cur->virt)) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_NOENT;
      }

      if ((nr == NR_UNLINKAT || nr == NR_RENAMEAT || nr == NR_RENAMEAT2) &&
          ayana_mount_is_mountpoint(&ctx->mount, cur->virt)) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_BUSY;
      }
      if (nr == NR_SYMLINKAT &&
          symlink_target_mentions_ayana(t, (const char *)(uintptr_t)args[0])) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_PERM;
      }
      if ((m[i].flags & AYANA_MNT_F_SHARED_STORAGE) != 0u && nr == NR_SYMLINKAT) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_PERM;
      }
      if ((m[i].flags & AYANA_MNT_F_RDONLY) != 0u && (d->flags & AYANA_SCF_DISK_MOD) != 0u) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_ROFS;
      }

      int nf = 1;
      if (nr == NR_NEWFSTATAT || nr == NR_STATX || nr == NR_FACCESSAT ||
          nr == NR_FACCESSAT2 || nr == NR_FCHMODAT || nr == NR_FCHMODAT2 ||
          nr == NR_FCHOWNAT || nr == NR_UTIMENSAT || nr == NR_CHDIR ||
          nr == NR_TRUNCATE) {
        nf = 0;
        if ((nr == NR_NEWFSTATAT && (args[3] & AT_SYMLINK_NOFOLLOW) != 0) ||
            (nr == NR_STATX && (args[2] & AT_SYMLINK_NOFOLLOW) != 0) ||
            (nr == NR_FCHOWNAT && (args[4] & AT_SYMLINK_NOFOLLOW) != 0) ||
            (nr == NR_UTIMENSAT && (args[3] & AT_SYMLINK_NOFOLLOW) != 0) ||
            ((nr == NR_FCHMODAT || nr == NR_FCHMODAT2) && (args[3] & AT_SYMLINK_NOFOLLOW) != 0)) {
          nf = 1;
        }
      }
      if (i == 0 && (nr == NR_NEWFSTATAT || nr == NR_STATX ||
                     nr == NR_FACCESSAT || nr == NR_FACCESSAT2) &&
          m[0].kind == AYANA_MNT_DIR && m[0].is_root && m[0].dir_fd >= 0 &&
          !ctx->mount.has_runtime_mounts) {
        int handled = 0;
        long fr = try_stat_or_access_opath(t, ctx, nr, &m[0], nf, cur, args, &handled);
        if (handled) {
          ayana_arena_free(ar, sc, sizeof(*sc));
          return fr;
        }
      }
      int rrc = ayana_mount_refine_real(&ctx->mount, &m[i], nf, cur, t->ops->gate, &g_mnt_nrs);
      if (rrc < 0) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return rrc;
      }
      if (is_hidden_ayana_real(ctx, cur->real, 1)) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_NOENT;
      }
      if ((m[i].flags & AYANA_MNT_F_RDONLY) != 0u && (d->flags & AYANA_SCF_DISK_MOD) != 0u) {
        if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
        ayana_arena_free(ar, sc, sizeof(*sc));
        return -E_ROFS;
      }
      x[pa] = (long)(uintptr_t)cur->real;
      if (da >= 0) x[da] = AT_FDCWD_VAL;
    } else {
      x[pa] = (long)(uintptr_t)cur->tmp;
    }
  }

  /* A zero kind marks an argument that was not translated. */
  const char *cg_tail[2] = { m[0].kind ? cgroup_tail(ctx, sc->real) : NULL,
                             (sc2 && m[1].kind) ? cgroup_tail(ctx, sc2->real) : NULL };
  if (cg_tail[0] || cg_tail[1]) {
    int cg_handled = 0;
    long cr = handle_cgroup_path(t, ctx, nr, args, sc, cg_tail, &cg_handled);
    if (cg_handled) {
      if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
      ayana_arena_free(ar, sc, sizeof(*sc));
      return cr;
    }
  }

  const char *p0 = (const char *)(uintptr_t)x[d->path_arg[0]];
  int ss0 = (m[0].flags & AYANA_MNT_F_SHARED_STORAGE) ? 1 : 0;
  long r;

  if (nr == NR_FCHMODAT || nr == NR_FCHMODAT2 || nr == NR_FCHOWNAT ||
      nr == NR_MKNODAT || nr == NR_MKDIRAT || nr == NR_FACCESSAT || nr == NR_FACCESSAT2) {
    r = handle_path_meta_ops(t, ctx, nr, p0, ss0, args);
  } else if (nr == NR_NEWFSTATAT || nr == NR_STATX) {
    r = handle_stat_path(t, ctx, nr, p0, ss0, args);
  } else if (is_platform_blocked(t, nr)) {
    r = -E_NOSYS;
  } else if (nr == NR_LINKAT) {
    const char *old_p = (const char *)(uintptr_t)x[1];
    const char *new_p = (const char *)(uintptr_t)x[3];
    if (ctx->mount.active_ns &&
        hl_probe_store_link(t, ctx, AT_FDCWD_VAL, old_p, NULL, 0u, NULL, 0u)) {
      r = hl_rpc_link(t, ctx, old_p, new_p, x[4]);
      if (r == -E_NOSYS) r = emu_hardlink_copy(t, sc, old_p, new_p, x[4]);
    } else {
      r = t->ops->gate(nr, x[0], x[1], x[2], x[3], x[4], x[5]);
      if (r == -E_ACCES || r == -E_PERM) {
        long hr = hl_rpc_link(t, ctx, old_p, new_p, x[4]);
        r = (hr == -E_NOSYS) ? emu_hardlink_copy(t, sc, old_p, new_p, x[4]) : hr;
      }
    }
  } else if (nr == NR_UNLINKAT || nr == NR_RENAMEAT || nr == NR_RENAMEAT2) {
    r = handle_hl_unlink_or_rename(t, ctx, nr, p0, x);
  } else {
    r = t->ops->gate(nr, x[0], x[1], x[2], x[3], x[4], x[5]);
  }

  if (sc2) ayana_arena_free(ar, sc2, sizeof(*sc2));
  ayana_arena_free(ar, sc, sizeof(*sc));
  return r;
}


static __attribute__((noinline))
long handle_vfd_io(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                   long nr, const long args[6], int *handled);

/* readv and writev on a virtual descriptor (musl uses them for stdio). The
 * parts of a write are gathered: a control file takes one value per write. */
static __attribute__((noinline))
long handle_vfd_iov(struct ayana_thread *t, struct ayana_min_ctx *ctx, long nr,
                    const long args[6], const struct ayana_sh_vfd *vfd) {
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if ((uint64_t)args[2] > 1024ULL) return -E_INVAL;
  uint8_t *kbuf = ar ? (uint8_t *)ayana_arena_alloc(ar, AYANA_KEEPER_MAX_IO) : NULL;
  if (!kbuf) return -E_NOMEM;
  long done = 0, err = 0;
  uint64_t fill = 0ULL;
  for (long i = 0; i < args[2]; i++) {
    struct { uint64_t base, len; } v;
    err = t->ops->copy_from_user(&v, (const void *)(uintptr_t)((uint64_t)args[1] + (uint64_t)i * sizeof(v)), sizeof(v));
    if (err < 0) break;
    if (nr == NR_WRITEV) {
      uint64_t n = AYANA_KEEPER_MAX_IO - fill;
      if (n > v.len) n = v.len;
      if (n != 0ULL) err = t->ops->copy_from_user(kbuf + fill, (const void *)(uintptr_t)v.base, n);
      if (err < 0) break;
      fill += n;
      if (fill == AYANA_KEEPER_MAX_IO) break;
      continue;
    }
    uint64_t off = 0ULL;
    while (off < v.len) {
      uint32_t want = (v.len - off > AYANA_KEEPER_MAX_IO) ? AYANA_KEEPER_MAX_IO : (uint32_t)(v.len - off);
      err = ayana_vfd_read(kc, vfd->cookie, kbuf, want, 0, 0ULL, t->ops->gate, &g_vfd_nrs);
      if (err <= 0) break;
      long cr = t->ops->copy_to_user((void *)(uintptr_t)(v.base + off), kbuf, (uint64_t)err);
      if (cr < 0) { err = cr; break; }
      off += (uint64_t)err;
      done += err;
    }
    if (off < v.len) break;
  }
  if (nr == NR_WRITEV && err >= 0 && fill != 0ULL) {
    done = ayana_vfd_write(kc, t->pid_real, vfd->cookie, kbuf, (uint32_t)fill, t->ops->gate, &g_vfd_nrs);
  }
  ayana_arena_free(ar, kbuf, AYANA_KEEPER_MAX_IO);
  return (done == 0 && err < 0) ? err : done;
}

long handle_vfd_io(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                   long nr, const long args[6], int *handled) {
  *handled = 0;
  if (!t->keeper_conn || ((struct ayana_keeper_conn *)t->keeper_conn)->fd < 0 || !ctx->shstate.base) {
    return 0;
  }
  int fd = (int)args[0];
  struct ayana_sh_vfd vfd;
  if (!ayana_vfd_lookup(&ctx->shstate, fd, &vfd, t->ops->gate, NR_GETSOCKOPT, NR_FSTAT)) {
    return 0;
  }
  *handled = 1;
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (nr == NR_LSEEK) {
    return ayana_vfd_lseek(kc, vfd.cookie, (int64_t)args[1], (int)args[2],
                           t->ops->gate, &g_vfd_nrs);
  }
  if (nr == NR_READ || nr == NR_PREAD64) {
    uint64_t want = (uint64_t)args[2];
    if (want == 0u) return 0;
    if (want > AYANA_KEEPER_MAX_IO) want = AYANA_KEEPER_MAX_IO;
    struct ayana_arena *ar = thread_arena(t, ctx);
    if (!ar) return -E_NOMEM;
    void *kbuf = ayana_arena_alloc(ar, (size_t)want);
    if (!kbuf) return -E_NOMEM;
    long n = ayana_vfd_read(kc, vfd.cookie, kbuf, (uint32_t)want,
                            (nr == NR_PREAD64) ? 1 : 0, (uint64_t)args[3],
                            t->ops->gate, &g_vfd_nrs);
    if (n > 0) {
      long cr = t->ops->copy_to_user((void *)(uintptr_t)args[1], kbuf, (uint64_t)n);
      if (cr < 0) n = cr;
    }
    ayana_arena_free(ar, kbuf, (size_t)want);
    return n;
  }
  if (nr == NR_READV || nr == NR_WRITEV) return handle_vfd_iov(t, ctx, nr, args, &vfd);
  if (nr == NR_FTRUNCATE) return (ayana_strncmp(vfd.path, "/sys/fs/cgroup:", 15u) == 0) ? 0 : -E_INVAL;
  if (nr == NR_WRITE || nr == NR_PWRITE64) {
    uint64_t want = (uint64_t)args[2];
    if (want == 0u) return 0;
    int is_kmsg = (ayana_strcmp(vfd.path, "/dev/kmsg") == 0);
    if (is_kmsg && want > (uint64_t)AYANA_KMSG_MAX_WRITE) return -E_MSGSIZE;
    if (want > AYANA_KEEPER_MAX_IO) want = AYANA_KEEPER_MAX_IO;
    struct ayana_arena *ar = thread_arena(t, ctx);
    if (!ar) return -E_NOMEM;
    void *kbuf = ayana_arena_alloc(ar, (size_t)want);
    if (!kbuf) return -E_NOMEM;
    long cr = t->ops->copy_from_user(kbuf, (const void *)(uintptr_t)args[1], want);
    long n = (cr < 0) ? cr : ayana_vfd_write(kc, t->pid_real, vfd.cookie, kbuf, (uint32_t)want,
                                             t->ops->gate, &g_vfd_nrs);
    if (n > 0 && ayana_strcmp(vfd.path, "/proc/sys/kernel/hostname") == 0) {
      size_t hlen = (size_t)n;
      const char *hb = (const char *)kbuf;
      while (hlen > 0u && (hb[hlen - 1u] == '\n' || hb[hlen - 1u] == '\r')) hlen--;
      if (hlen > 0u && hlen < AYANA_UTS_NAME_LEN) {
        ayana_memcpy(ctx->uts.nodename, hb, hlen);
        ctx->uts.nodename[hlen] = '\0';
      }
    }
    ayana_arena_free(ar, kbuf, (size_t)want);
    return n;
  }
  return -E_INVAL;
}


/* Translate PID/PGID/SID arguments for terminal job-control ioctls (TIOCGPGRP,
 * TIOCSPGRP, TIOCGSID) so interactive shells (bash, vim, less) work cleanly under
 * translated virtual PIDs such as --pid1. */
static __attribute__((noinline))
long handle_ioctl_tty_pid(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          const long args[6]) {
  long fd = (long)(int32_t)args[0];
  if (ayana_fd_is_reserved(&ctx->fd_policy, fd)) return -E_BADF;
  uint64_t req = (uint64_t)(uint32_t)args[1];
  if (req == TIOCGPGRP_CMD || req == TIOCGSID_CMD) {
    int32_t rval = 0;
    long r = t->ops->gate(NR_IOCTL, fd, (long)req, (long)(uintptr_t)&rval, 0, 0, 0);
    if (r < 0) return r;
    int32_t vval = (rval > 0) ? (int32_t)ayana_pid_r2v(cur_pid(t, ctx), &ctx->shstate, (uint32_t)rval) : rval;
    long cr = t->ops->copy_to_user((void *)(uintptr_t)args[2], &vval, sizeof(vval));
    return (cr < 0) ? cr : r;
  }
  if (req == TIOCSPGRP_CMD) {
    int32_t vpgid = 0;
    long cr = t->ops->copy_from_user(&vpgid, (const void *)(uintptr_t)args[2], sizeof(vpgid));
    if (cr < 0) return cr;
    if (vpgid <= 0) return -E_INVAL;
    uint32_t rpgid = vpgid_to_real(t, ctx, (uint32_t)vpgid);
    if (rpgid == 0u) return -E_PERM;
    int32_t rarg = (int32_t)rpgid;
    return t->ops->gate(NR_IOCTL, fd, (long)req, (long)(uintptr_t)&rarg, 0, 0, 0);
  }
  return t->ops->gate(NR_IOCTL, fd, args[1], args[2], args[3], args[4], args[5]);
}

static __attribute__((noinline))
void sync_reaped_child(struct ayana_thread *t, struct ayana_min_ctx *ctx, uint32_t child_rpid) {
  ayana_pid_forget_local_child(cur_pid(t, ctx), child_rpid);
  if (ctx->shstate.base && t->keeper_conn &&
      ((struct ayana_keeper_conn *)t->keeper_conn)->fd >= 0) {
    struct ayana_sh_proc sp;
    if (ayana_shstate_find_proc_by_rpid(&ctx->shstate, child_rpid, &sp) &&
        (sp.flags & AYANA_SHPROC_F_NEEDS_CLEANUP) != 0u &&
        (sp.flags & AYANA_SHPROC_F_CLEANED) == 0u) {
      struct ayana_keeper_req req;
      struct ayana_keeper_rep rep;
      ayana_memset(&req, 0, sizeof(req));
      ayana_memset(&rep, 0, sizeof(rep));
      req.op = AYANA_KOP_WAIT_CLEANUP;
      req.pid_real = cur_pid(t, ctx)->pid_real;
      req.pid_virt = cur_pid(t, ctx)->pid_virt;
      req.arg0 = (uint64_t)child_rpid;
      struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
      ayana_keeper_conn_rpc_io((struct ayana_keeper_conn *)t->keeper_conn,
                               &req, NULL, 0u, &rep, NULL, 0u, NULL, NULL,
                               t->ops->gate, &mnrs);
    }
  }
}


/* =========================================================================
 * Step 11a: Virtual ptrace control plane & runtime-window hiding (section 4.7)
 * ========================================================================= */
#define VPTRACE_PEEKTEXT    1L
#define VPTRACE_PEEKDATA    2L
#define VPTRACE_POKETEXT    4L
#define VPTRACE_POKEDATA    5L
#define VPTRACE_GETEVENTMSG 0x4201L
#define VPTRACE_GETSIGINFO  0x4202L
#define VPTRACE_SETSIGINFO  0x4203L
#define VPTRACE_GETREGSET   0x4204L
#define VPTRACE_SETREGSET   0x4205L
#define VPTRACE_GET_SYSCALL_INFO 0x420eL

struct ayana_user_iovec {
  uint64_t iov_base;
  uint64_t iov_len;
};

static __attribute__((noinline))
long handle_process_vm_rw(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          long nr, const long args[6]) {
  int32_t vpid = (int32_t)args[0];
  uint64_t riovcnt = (uint64_t)args[4];
  uint64_t riov_ptr = (uint64_t)args[3];
  if (vpid <= 0) return -E_SRCH;

  struct ayana_user_iovec stack_iov[8];
  struct ayana_arena *ar = thread_arena(t, ctx);
  struct ayana_user_iovec *heap_iov = NULL;
  struct ayana_user_iovec *riov_copy = NULL;
  size_t riov_bytes = 0u;
  long gate_riov = args[3];

  if (t->window_size != 0ULL && riovcnt > 0ULL) {
    if (riovcnt > 1024ULL) return -E_INVAL;
    if (riov_ptr == 0ULL) return -E_FAULT;
    riov_bytes = (size_t)riovcnt * sizeof(*riov_copy);
    if (riovcnt <= 8ULL) {
      riov_copy = stack_iov;
    } else {
      if (!ar) return -E_NOMEM;
      heap_iov = (struct ayana_user_iovec *)ayana_arena_alloc(ar, riov_bytes);
      if (!heap_iov) return -E_NOMEM;
      riov_copy = heap_iov;
    }
    long cr = t->ops->copy_from_user(riov_copy, (const void *)(uintptr_t)riov_ptr, (uint64_t)riov_bytes);
    if (cr < 0) {
      if (heap_iov) ayana_arena_free(ar, heap_iov, riov_bytes);
      return cr;
    }
    for (uint64_t i = 0ULL; i < riovcnt; i++) {
      if (riov_copy[i].iov_len > 0ULL &&
          ayana_overlaps_window(riov_copy[i].iov_base, riov_copy[i].iov_len,
                                t->window_base, t->window_size)) {
        if (heap_iov) ayana_arena_free(ar, heap_iov, riov_bytes);
        return -E_FAULT;
      }
    }
    gate_riov = (long)(uintptr_t)riov_copy;
  }

  uint32_t rpid = ctx ? ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)vpid)
                      : ((uint32_t)vpid == t->pid_virt ? t->pid_real : 0u);
  if (rpid == 0u) {
    if (heap_iov) ayana_arena_free(ar, heap_iov, riov_bytes);
    return -E_SRCH;
  }
  long r = t->ops->gate(nr, (long)rpid, args[1], args[2], gate_riov, args[4], args[5]);
  if (heap_iov) ayana_arena_free(ar, heap_iov, riov_bytes);
  return r;
}

static __attribute__((noinline))
long handle_ptrace(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  long req_op = args[0];
  int32_t target_vpid = (int32_t)args[1];
  uint64_t addr = (uint64_t)args[2];
  uint64_t data = (uint64_t)args[3];

  if (!t->keeper_conn || ((struct ayana_keeper_conn *)t->keeper_conn)->fd < 0) {
    return -E_NOSYS;
  }
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;

  if ((req_op == VPTRACE_PEEKTEXT || req_op == VPTRACE_PEEKDATA ||
       req_op == VPTRACE_POKETEXT || req_op == VPTRACE_POKEDATA) &&
      t->window_size != 0ULL &&
      ayana_overlaps_window(addr, 8ULL, t->window_base, t->window_size)) {
    return -E_IO;
  }

  struct ayana_arena *ar = thread_arena(t, ctx);
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PTRACE_OP;
  req.flags = ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_PTRACE) ? 1u : 0u;
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = cur_pid(t, ctx)->pid_virt ? cur_pid(t, ctx)->pid_virt : t->pid_virt;
  req.arg0 = (uint64_t)req_op;
  req.arg1 = (uint64_t)(uint32_t)target_vpid;
  req.arg2 = addr;
  req.arg3 = data;

  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };

  if (req_op == VPTRACE_GETSIGINFO) {
    if (data == 0ULL) return -E_FAULT;
    if (!ar) return -E_NOMEM;
    void *sbuf = ayana_arena_alloc(ar, 128u);
    if (!sbuf) return -E_NOMEM;
    uint32_t got = 0u;
    long r = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, sbuf, 128u, &got,
                                      NULL, t->ops->gate, &mnrs);
    if (r == 0) {
      if (got < 128u) ayana_memset((uint8_t *)sbuf + got, 0, 128u - got);
      long cr = t->ops->copy_to_user((void *)(uintptr_t)data, sbuf, 128ULL);
      if (cr < 0) r = cr;
    }
    ayana_arena_free(ar, sbuf, 128u);
    return r;
  }

  if (req_op == VPTRACE_GET_SYSCALL_INFO) {
    uint8_t info[88]; /* struct ptrace_syscall_info; the size of it is returned */
    uint32_t got = 0u;
    long r = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, info, sizeof(info), &got,
                                      NULL, t->ops->gate, &mnrs);
    if (r < 0) return r;
    long cr = (got > 0u) ? t->ops->copy_to_user((void *)(uintptr_t)data, info, (uint64_t)got) : 0;
    return (cr < 0) ? cr : (long)rep.val0;
  }

  if (req_op == VPTRACE_SETSIGINFO) {
    if (data == 0ULL) return -E_FAULT;
    if (!ar) return -E_NOMEM;
    void *sbuf = ayana_arena_alloc(ar, 128u);
    if (!sbuf) return -E_NOMEM;
    long cr = t->ops->copy_from_user(sbuf, (const void *)(uintptr_t)data, 128ULL);
    long r = (cr < 0) ? cr : ayana_keeper_conn_rpc_io(kc, &req, sbuf, 128u, &rep,
                                                      NULL, 0u, NULL, NULL, t->ops->gate, &mnrs);
    ayana_arena_free(ar, sbuf, 128u);
    return r;
  }

  if (req_op == VPTRACE_GETREGSET || req_op == VPTRACE_SETREGSET) {
    if (data == 0ULL) return -E_FAULT;
    struct ayana_user_iovec uiov;
    long cr = t->ops->copy_from_user(&uiov, (const void *)(uintptr_t)data, sizeof(uiov));
    if (cr < 0) return cr;
    if (uiov.iov_len == 0ULL) return 0;
    uint32_t rlen = (uiov.iov_len > (uint64_t)AYANA_KEEPER_MAX_IO)
                        ? (uint32_t)AYANA_KEEPER_MAX_IO
                        : (uint32_t)uiov.iov_len;
    if (uiov.iov_base == 0ULL) return -E_FAULT;
    if (!ar) return -E_NOMEM;
    void *rbuf = ayana_arena_alloc(ar, rlen);
    if (!rbuf) return -E_NOMEM;
    req.arg3 = (uint64_t)rlen;
    long r = 0;
    if (req_op == VPTRACE_SETREGSET) {
      cr = t->ops->copy_from_user(rbuf, (const void *)(uintptr_t)uiov.iov_base, (uint64_t)rlen);
      r = (cr < 0) ? cr : ayana_keeper_conn_rpc_io(kc, &req, rbuf, rlen, &rep,
                                                   NULL, 0u, NULL, NULL, t->ops->gate, &mnrs);
    } else {
      uint32_t got = 0u;
      r = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, rbuf, rlen, &got,
                                   NULL, t->ops->gate, &mnrs);
      if (r == 0) {
        if (got > 0u) {
          cr = t->ops->copy_to_user((void *)(uintptr_t)uiov.iov_base, rbuf, (uint64_t)got);
          if (cr < 0) r = cr;
        }
        if (r == 0) {
          uiov.iov_len = (uint64_t)got;
          cr = t->ops->copy_to_user((void *)(uintptr_t)data, &uiov, sizeof(uiov));
          if (cr < 0) r = cr;
        }
      }
    }
    ayana_arena_free(ar, rbuf, rlen);
    return r;
  }

  long r = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, NULL, 0u, NULL,
                                    NULL, t->ops->gate, &mnrs);
  if (r < 0) return r;

  if (req_op == VPTRACE_PEEKTEXT || req_op == VPTRACE_PEEKDATA || req_op == VPTRACE_GETEVENTMSG) {
    if (data == 0ULL) return -E_FAULT;
    uint64_t val = rep.val0;
    long cr = t->ops->copy_to_user((void *)(uintptr_t)data, &val, sizeof(val));
    return (cr < 0) ? cr : 0;
  }
  return 0;
}

static __attribute__((noinline))
long vptrace_poll_wait(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                       int32_t pid_arg, int32_t opts, uint32_t flags,
                       uint32_t *out_wstatus) {
  if (!t->keeper_conn || ((struct ayana_keeper_conn *)t->keeper_conn)->fd < 0) {
    return -E_CHILD;
  }
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PTRACE_WAIT;
  req.flags = flags;
  if ((flags & AYANA_KWAIT_F_BLOCK) != 0u) req.arg2 = (uint64_t)(uintptr_t)&t->wait_word;
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = cur_pid(t, ctx)->pid_virt ? cur_pid(t, ctx)->pid_virt : t->pid_virt;
  req.arg0 = (uint64_t)(int64_t)pid_arg;
  req.arg1 = (uint64_t)(uint32_t)opts;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  long r = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, NULL, 0u, NULL,
                                    NULL, t->ops->gate, &mnrs);
  if (r < 0) return r;
  if (out_wstatus) *out_wstatus = (uint32_t)rep.val0;
  return (long)rep.val1;
}

static __attribute__((noinline))
long vptrace_fill_waitid_siginfo(struct ayana_thread *t, void *uinfop,
                                 int32_t vpid_i, uint32_t vw) {
  uint8_t si_buf[128];
  ayana_memset(si_buf, 0, sizeof(si_buf));
  int32_t signo = 17; /* SIGCHLD */
  int32_t code = 4;   /* CLD_TRAPPED */
  int32_t st_i = (int32_t)((vw >> 8) & 0xffffu);
  if ((vw & 0xffu) != 0x7fu) {
    uint32_t st = vw;
    code = ayana_wait_status_info(&st);
    st_i = (int32_t)st;
  }
  ayana_memcpy(si_buf + 0u, &signo, 4u);
  ayana_memcpy(si_buf + 8u, &code, 4u);
  ayana_memcpy(si_buf + 16u, &vpid_i, 4u);
  ayana_memcpy(si_buf + 24u, &st_i, 4u);
  return t->ops->copy_to_user(uinfop, si_buf, sizeof(si_buf));
}

__attribute__((noinline))
long ayana_min_prog_seccomp_trace(struct ayana_thread *t, uint32_t data) {
  if (!t || !t->ops || !t->ops->gate) return -E_NOSYS;
  if (!t->keeper_conn || ((struct ayana_keeper_conn *)t->keeper_conn)->fd < 0) {
    return -E_NOSYS;
  }
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;

  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_PTRACE_EVENT;
  req.flags = 0u; /* raise event */
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = (ctx && cur_pid(t, ctx)->pid_virt) ? cur_pid(t, ctx)->pid_virt : t->pid_virt;
  req.arg0 = 7ULL; /* PTRACE_EVENT_SECCOMP */
  req.arg1 = (uint64_t)data;
  long r = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, NULL, 0u, NULL,
                                    NULL, t->ops->gate, &mnrs);
  if (r < 0) return r;
  if (rep.val0 == 0ULL) return 0; /* allowed immediately (no PTRACE_O_TRACESECCOMP) */

  int64_t delay_ns = 1000000LL; /* 1 ms -> exponential backoff up to 20 ms */
  for (;;) {
    if (t->header &&
        (__atomic_load_n(&t->header->stop_state, __ATOMIC_ACQUIRE) != 0ULL ||
         (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) & AYANA_EXIT_STOP_BOUNDARY) != 0ULL)) {
      ayana_min_wait_stop_boundary(t);
    }
    struct ayana_timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = delay_ns;
    (void)t->ops->gate(NR_NANOSLEEP, (long)(uintptr_t)&ts, 0, 0, 0, 0, 0);
    if (delay_ns < 20000000LL) {
      delay_ns *= 2LL;
      if (delay_ns > 20000000LL) delay_ns = 20000000LL;
    }
    ayana_memset(&req, 0, sizeof(req));
    ayana_memset(&rep, 0, sizeof(rep));
    req.op = AYANA_KOP_PTRACE_EVENT;
    req.flags = 1u; /* poll resume */
    req.pid_real = t->pid_real;
    req.tid_real = t->tid_real;
    req.pid_virt = (ctx && cur_pid(t, ctx)->pid_virt) ? cur_pid(t, ctx)->pid_virt : t->pid_virt;
    long pr = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, NULL, 0u, NULL,
                                       NULL, t->ops->gate, &mnrs);
    if (pr < 0) return pr;
    if (rep.val0 == 0ULL) return 0; /* resumed by tracer */
  }
}

__attribute__((noinline))
void ayana_min_siginfo_to_virt(struct ayana_thread *t, struct ayana_siginfo_raw *info) {
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;
  if (!ctx || !info) return;
  int from_process = (info->si_code == 0 /* SI_USER */ || info->si_code == -1 /* SI_QUEUE */ ||
                      info->si_code == -3 /* SI_MESGQ */ || info->si_code == -6 /* SI_TKILL */ ||
                      (info->si_signo == AYANA_SIGCHLD && info->si_code >= 1 && info->si_code <= 6)) ? 1 : 0;
  if (!from_process) return;
  uint32_t pid = 0u, uid = 0u;
  ayana_memcpy(&pid, &info->fields[0], sizeof(pid));
  ayana_memcpy(&uid, &info->fields[4], sizeof(uid));
  if (uid == cur_creds(t, ctx)->real_uid) {
    struct ayana_sh_proc p;
    if (pid != t->pid_real && ctx->shstate.base &&
        ayana_shstate_find_proc_by_rpid(&ctx->shstate, pid, &p)) {
      uid = p.uid;
    } else {
      uid = cur_creds(t, ctx)->ruid; /* itself, or a child that is gone already */
    }
    ayana_memcpy(&info->fields[4], &uid, sizeof(uid));
  }
  pid = ayana_pid_r2v(cur_pid(t, ctx), &ctx->shstate, pid);
  ayana_memcpy(&info->fields[0], &pid, sizeof(pid));
}

static __attribute__((noinline))
long handle_sigtimedwait(struct ayana_thread *t, const long args[6]) {
  long r = ayana_sig_program_gate(t, NR_RT_SIGTIMEDWAIT, args[0], args[1], args[2], args[3], args[4], args[5]);
  struct ayana_siginfo_raw info;
  if (r > 0 && args[1] != 0L &&
      t->ops->copy_from_user(&info, (const void *)(uintptr_t)args[1], sizeof(info)) == 0) {
    ayana_min_siginfo_to_virt(t, &info);
    (void)t->ops->copy_to_user((void *)(uintptr_t)args[1], &info, sizeof(info));
  }
  return r;
}

static __attribute__((noinline))
int waitid_finish_kernel_info(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                              int32_t opts, long uinfop) {
  if (uinfop == 0L) return 0;
  int32_t reaped_pid = 0;
  uint8_t *infop = (uint8_t *)(uintptr_t)uinfop;
  if (t->ops->copy_from_user(&reaped_pid, infop + 16u, sizeof(reaped_pid)) == 0 && reaped_pid > 0) {
    if (((long)opts & WNOWAIT_VAL) == 0L) {
      sync_reaped_child(t, ctx, (uint32_t)reaped_pid);
    }
    struct ayana_siginfo_raw info;
    if (t->ops->copy_from_user(&info, infop, 24u) == 0) {
      ayana_min_siginfo_to_virt(t, &info);
      (void)t->ops->copy_to_user(infop, &info, 24u);
    }
    return 1;
  }
  return 0;
}

static __attribute__((noinline))
long waitid_zero_empty_siginfo(struct ayana_thread *t, long uinfop) {
  if (uinfop == 0L) return 0;
  int32_t z = 0;
  uint8_t *infop = (uint8_t *)(uintptr_t)uinfop;
  long c1 = t->ops->copy_to_user(infop + 0u, &z, sizeof(z));
  if (c1 < 0) return c1;
  return t->ops->copy_to_user(infop + 16u, &z, sizeof(z));
}

struct wait_call {
  long     nr;
  long     a[5];
  int32_t  qpid;     /* wait4-style selector for virtual stops */
  int32_t  opts;
  uint32_t flags;    /* AYANA_KWAIT_F_WAITID or 0 */
  int      is_virt;  /* out: the result is a virtual stop, *wstatus is set */
  uint32_t wstatus;
};

/* Block until a child changes state in the kernel or a traced process stops
 * for the keeper, whichever comes first. The thread sleeps in the kernel; the
 * keeper wakes it for its own events. */
static __attribute__((noinline))
long wait_for_child(struct ayana_thread *t, struct ayana_min_ctx *ctx, struct wait_call *w) {
  const struct ayana_thread_sig_state *ss = (const struct ayana_thread_sig_state *)t->sig_state;
  uint32_t eagain_cnt = 0u;
  w->is_virt = 0;
  for (;;) {
    if (!t->ops->wait_gate) {
      return t->ops->gate(w->nr, w->a[0], w->a[1], w->a[2], w->a[3], w->a[4], 0);
    }
    __atomic_store_n(&t->wait_word, AYANA_WAIT_ARMED, __ATOMIC_RELEASE);
    long vr = vptrace_poll_wait(t, ctx, w->qpid, w->opts, w->flags | AYANA_KWAIT_F_BLOCK, &w->wstatus);
    if (vr > 0) {
      __atomic_store_n(&t->wait_word, AYANA_WAIT_IDLE, __ATOMIC_RELEASE);
      w->is_virt = 1;
      return vr;
    }
    if (vr == -E_AGAIN && ++eagain_cnt < 64u) {
      struct ayana_timespec ts = { 0, 2000000LL };
      if (t->ops->gate(NR_NANOSLEEP, (long)(uintptr_t)&ts, 0, 0, 0, 0, 0) != -E_INTR) continue;
      __atomic_store_n(&t->wait_word, AYANA_WAIT_IDLE, __ATOMIC_RELEASE);
      return -E_INTR;
    }
    long r = t->ops->wait_gate(&t->wait_word, w->nr, w->a[0], w->a[1], w->a[2], w->a[3], w->a[4], 0);
    if (r == -E_CHILD && vr == 0) {
      /* A tracer whose traced processes are not its children. */
      r = t->ops->wait_gate(&t->wait_word, NR_PPOLL, 0, 0, 0, 0, 0, 0);
    }
    uint32_t st = __atomic_exchange_n(&t->wait_word, AYANA_WAIT_IDLE, __ATOMIC_ACQ_REL);
    if ((r == -E_INTR || r == -(long)AYANA_E_RESTART) && st == AYANA_WAIT_KICKED && (!ss || ss->deferred_count == 0u)) continue;
    return r;
  }
}

static __attribute__((noinline))
long finish_waitid(struct ayana_thread *t, long uinfop, long vpid, uint32_t wstatus) {
  if (uinfop == 0L) return 0;
  long cr = vptrace_fill_waitid_siginfo(t, (void *)(uintptr_t)uinfop, (int32_t)vpid, wstatus);
  return (cr < 0) ? cr : 0;
}

static __attribute__((noinline))
long handle_waitid(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  int32_t idtype = (int32_t)args[0];
  int32_t id32 = (int32_t)args[1];
  struct wait_call w;
  ayana_memset(&w, 0, sizeof(w));
  w.nr = NR_WAITID;
  w.opts = (int32_t)args[3];
  w.flags = AYANA_KWAIT_F_WAITID;
  w.qpid = -1;
  w.a[0] = (long)idtype;
  w.a[1] = (long)id32;
  w.a[2] = args[2];
  w.a[3] = (long)w.opts;
  w.a[4] = args[4];
  if (idtype == 1 /* P_PID */ && id32 > 0) {
    uint32_t rpid = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)id32);
    if (rpid != 0u) w.a[1] = (long)rpid;
    w.qpid = id32;
  } else if (idtype == 2 /* P_PGID */) {
    uint32_t vpgid = (id32 <= 0) ? ayana_pid_own_pgid(cur_pid(t, ctx), &ctx->shstate) : (uint32_t)id32;
    uint32_t rpgid = vpgid_to_real(t, ctx, vpgid);
    if (rpgid == 0u) return -E_CHILD;
    w.a[1] = (long)rpgid;
    w.qpid = -(int32_t)vpgid;
  }
  int can_trace = (idtype >= 0 && idtype <= 2 && t->keeper_conn &&
                   ((struct ayana_keeper_conn *)t->keeper_conn)->fd >= 0) ? 1 : 0;

  long r;
  if (can_trace && (w.opts & 1 /* WNOHANG */) == 0) {
    r = wait_for_child(t, ctx, &w);
    if (w.is_virt) return finish_waitid(t, args[2], r, w.wstatus);
  } else {
    long vr = can_trace ? vptrace_poll_wait(t, ctx, w.qpid, w.opts, w.flags, &w.wstatus) : -E_CHILD;
    if (vr > 0) return finish_waitid(t, args[2], vr, w.wstatus);
    if (vr == 0) {
      long zrc = waitid_zero_empty_siginfo(t, args[2]);
      if (zrc < 0) return zrc;
    }
    r = t->ops->gate(NR_WAITID, w.a[0], w.a[1], w.a[2], w.a[3], w.a[4], 0);
    if (r == -E_CHILD && vr == 0) return 0;
  }
  if (r == 0) (void)waitid_finish_kernel_info(t, ctx, w.opts, args[2]);
  return r;
}

static __attribute__((noinline))
long handle_wait4(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  int32_t pid32 = (int32_t)args[0];
  struct wait_call w;
  ayana_memset(&w, 0, sizeof(w));
  w.nr = NR_WAIT4;
  w.opts = (int32_t)args[2];
  w.qpid = pid32;
  w.a[0] = (long)pid32;
  w.a[1] = args[1];
  w.a[2] = args[2];
  w.a[3] = args[3];
  if (pid32 > 0) {
    uint32_t rpid = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)pid32);
    if (rpid != 0u) w.a[0] = (long)rpid;
  } else if (pid32 < -1) {
    uint32_t vpgid = (uint32_t)(-(int64_t)pid32);
    uint32_t rpgid = vpgid_to_real(t, ctx, vpgid);
    if (rpgid == 0u) return -E_CHILD;
    w.a[0] = -(long)rpgid;
  }
  int can_trace = (t->keeper_conn && ((struct ayana_keeper_conn *)t->keeper_conn)->fd >= 0) ? 1 : 0;

  long r, vr = -E_CHILD;
  if (can_trace && (w.opts & 1 /* WNOHANG */) == 0) {
    r = wait_for_child(t, ctx, &w);
    if (w.is_virt) vr = r;
  } else {
    if (can_trace) vr = vptrace_poll_wait(t, ctx, pid32, w.opts, 0u, &w.wstatus);
    r = (vr > 0) ? 0 : t->ops->gate(NR_WAIT4, w.a[0], w.a[1], w.a[2], w.a[3], 0, 0);
    if (r == -E_CHILD && vr == 0) return 0;
  }
  if (vr > 0) {
    int32_t ws = (int32_t)w.wstatus;
    long cr = (args[1] != 0) ? t->ops->copy_to_user((void *)(uintptr_t)args[1], &ws, sizeof(ws)) : 0;
    return (cr < 0) ? cr : vr;
  }
  if (r > 0) {
    sync_reaped_child(t, ctx, (uint32_t)r);
    if (ctx->shstate.base) {
      return (long)ayana_pid_r2v(cur_pid(t, ctx), &ctx->shstate, (uint32_t)r);
    }
  }
  return r;
}

struct ayana_user_msghdr {
  void    *msg_name;
  uint32_t msg_namelen;
  uint32_t pad0;
  void    *msg_iov;
  uint64_t msg_iovlen;
  void    *msg_control;
  uint64_t msg_controllen;
  int32_t  msg_flags;
  uint32_t pad1;
};

struct ayana_user_mmsghdr {
  struct ayana_user_msghdr msg_hdr;
  uint32_t msg_len;
  uint32_t pad;
};

static inline uint16_t read_be16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void write_be16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)((v >> 8) & 0xffu);
  p[1] = (uint8_t)(v & 0xffu);
}

static int parse_inet_sockaddr(const uint8_t *sa, uint32_t len,
                               int *out_is_v6, uint16_t *out_port,
                               uint8_t out_addr[16], int *out_wildcard) {
  if (len < 16u) return 0;
  uint16_t fam = 0u;
  ayana_memcpy(&fam, sa, 2u);
  ayana_memset(out_addr, 0, 16u);
  if (fam == 2u /* AF_INET */) {
    *out_is_v6 = 0;
    *out_port = read_be16(sa + 2u);
    ayana_memcpy(out_addr, sa + 4u, 4u);
    *out_wildcard = (out_addr[0] == 0u && out_addr[1] == 0u &&
                     out_addr[2] == 0u && out_addr[3] == 0u) ? 1 : 0;
    return 1;
  }
  if (fam == 10u /* AF_INET6 */ && len >= 28u) {
    *out_port = read_be16(sa + 2u);
    int is_v4mapped = 1;
    for (int i = 0; i < 10; i++) if (sa[8 + i] != 0u) { is_v4mapped = 0; break; }
    if (is_v4mapped && sa[18] == 0xffu && sa[19] == 0xffu) {
      *out_is_v6 = 0;
      ayana_memcpy(out_addr, sa + 20u, 4u);
      *out_wildcard = (out_addr[0] == 0u && out_addr[1] == 0u &&
                       out_addr[2] == 0u && out_addr[3] == 0u) ? 1 : 0;
      return 1;
    }
    *out_is_v6 = 1;
    ayana_memcpy(out_addr, sa + 8u, 16u);
    int all_zero = 1;
    for (int i = 0; i < 16; i++) if (out_addr[i] != 0u) { all_zero = 0; break; }
    *out_wildcard = all_zero;
    return 1;
  }
  return 0;
}

static uint32_t query_socket_proto(struct ayana_thread *t, long fd) {
  int32_t stype = 0;
  uint32_t slen = (uint32_t)sizeof(stype);
  if (t->ops->gate(NR_GETSOCKOPT, fd, 1 /* SOL_SOCKET */, 3 /* SO_TYPE */,
                   (long)(uintptr_t)&stype, (long)(uintptr_t)&slen, 0) != 0) {
    return 0u;
  }
  if (stype == 1 /* SOCK_STREAM */) return AYANA_PORT_PROTO_TCP;
  if (stype == 2 /* SOCK_DGRAM */) return AYANA_PORT_PROTO_UDP;
  return 0u;
}

static long register_port_with_keeper(struct ayana_thread *t, uint32_t proto,
                                      int is_v6, int wildcard,
                                      uint16_t virt_port, uint16_t real_port,
                                      const uint8_t addr[16]) {
  if (!t->keeper_conn) return -E_ACCES;
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (kc->fd < 0) return -E_ACCES;
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  uint32_t flags = (is_v6 ? AYANA_PORT_F_IPV6 : 0u) | (wildcard ? AYANA_PORT_F_WILDCARD : 0u);
  req.op = AYANA_KOP_PORT_BIND;
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = t->pid_virt;
  req.arg0 = (uint64_t)(proto & 0xffu) |
             ((uint64_t)(flags & 0xffu) << 8) |
             ((uint64_t)virt_port << 16) |
             ((uint64_t)real_port << 32);
  ayana_memcpy(&req.arg1, addr, 8u);
  ayana_memcpy(&req.arg2, addr + 8u, 8u);
  req.arg3 = 1ULL;
  struct ayana_keeper_syscalls knrs = {
      NR_SOCKET, NR_CONNECT, NR_SENDTO, NR_RECVFROM, NR_CLOSE
  };
  return ayana_keeper_conn_rpc(kc, &req, &rep, t->ops->gate, &knrs);
}

static void maybe_reverse_user_sockaddr_len(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                            long fd, void *user_sa, uint32_t ulen) {
  if (!user_sa || ulen < 16u || !ayana_shstate_ports_nonempty(&ctx->shstate)) return;
  uint32_t clen = (ulen > 32u) ? 32u : ulen;
  uint8_t sa[32];
  if (t->ops->copy_from_user(sa, user_sa, clen) < 0) return;
  int is_v6 = 0, wild = 0;
  uint16_t rport = 0u;
  uint8_t addr[16];
  if (!parse_inet_sockaddr(sa, clen, &is_v6, &rport, addr, &wild) || rport == 0u) return;
  if (!ayana_shstate_port_has_real(&ctx->shstate, rport)) return;
  uint32_t proto = query_socket_proto(t, fd);
  if (proto == 0u) return;
  uint16_t vport = 0u;
  if (ayana_shstate_port_r2v(&ctx->shstate, 1u, proto, is_v6, rport, &vport) && vport != rport) {
    uint8_t be[2];
    write_be16(be, vport);
    t->ops->copy_to_user((uint8_t *)user_sa + 2u, be, 2u);
  }
}

static void maybe_reverse_user_sockaddr(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                        long fd, void *user_sa, uint32_t *user_len_ptr) {
  if (!user_sa || !user_len_ptr || !ayana_shstate_ports_nonempty(&ctx->shstate)) return;
  uint32_t ulen = 0u;
  if (t->ops->copy_from_user(&ulen, user_len_ptr, sizeof(ulen)) < 0 || ulen < 16u) return;
  maybe_reverse_user_sockaddr_len(t, ctx, fd, user_sa, ulen);
}

/* Container-wide port table translation (execution-model 3.5):
 * remaps platform-refused bind() ports (<1024) onto high ports and translates
 * both outbound (connect/sendto/sendmsg) and inbound (getsockname/getpeername/
 * recvfrom/recvmsg/accept/accept4) addresses transparently. */
struct ayana_sockaddr_un_u {
  uint16_t sun_family;
  char     sun_path[108];
};

static long register_unix_with_keeper(struct ayana_thread *t, const char *vname, uint16_t vlen,
                                      char out_real[AYANA_UNIX_RNAME_MAX], uint16_t *out_rlen) {
  if (!t->keeper_conn) return -E_NOSYS;
  struct ayana_keeper_conn *kc = (struct ayana_keeper_conn *)t->keeper_conn;
  if (kc->fd < 0) return -E_NOSYS;
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(&rep, 0, sizeof(rep));
  req.op = AYANA_KOP_UNIX_BIND;
  req.pid_real = t->pid_real;
  req.tid_real = t->tid_real;
  req.pid_virt = t->pid_virt;
  req.arg0 = vlen;
  req.arg3 = 1ULL;
  uint32_t got_len = 0u;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  long r = ayana_keeper_conn_rpc_io(kc, &req, vname, vlen, &rep,
                                    out_real, AYANA_UNIX_RNAME_MAX, &got_len, NULL,
                                    t->ops->gate, &mnrs);
  if (r < 0) return r;
  if (got_len == 0u || got_len > AYANA_UNIX_RNAME_MAX) return -E_INVAL;
  *out_rlen = (uint16_t)got_len;
  return 0;
}

static __attribute__((noinline))
void reverse_unix_sockaddr_with_cap(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                    void *user_sa, uint32_t *user_len_ptr, uint32_t orig_cap) {
  if (!user_sa || !user_len_ptr || orig_cap <= 2u) return;
  uint32_t ulen = 0u;
  if (t->ops->copy_from_user(&ulen, user_len_ptr, sizeof(ulen)) < 0 || ulen <= 2u) return;
  uint32_t clen = (ulen > sizeof(struct ayana_sockaddr_un_u)) ? (uint32_t)sizeof(struct ayana_sockaddr_un_u) : ulen;
  struct ayana_sockaddr_un_u sa;
  ayana_memset(&sa, 0, sizeof(sa));
  if (t->ops->copy_from_user(&sa, user_sa, clen) < 0 || sa.sun_family != 1u) return;

  if (sa.sun_path[0] == '\0') {
    if (clen <= 3u) return;
    uint16_t rlen = (uint16_t)(clen - 3u);
    char vbuf[AYANA_UNIX_VNAME_MAX];
    uint16_t vlen = 0u;
    if (ayana_shstate_unix_r2v(&ctx->shstate, 1u, sa.sun_path + 1, rlen, vbuf, &vlen)) {
      struct ayana_sockaddr_un_u out;
      ayana_memset(&out, 0, sizeof(out));
      out.sun_family = 1u;
      out.sun_path[0] = '\0';
      if (vlen > 107u) vlen = 107u;
      ayana_memcpy(out.sun_path + 1, vbuf, vlen);
      uint32_t new_len = 3u + (uint32_t)vlen;
      uint32_t copy_n = (new_len < orig_cap) ? new_len : orig_cap;
      t->ops->copy_to_user(user_sa, &out, copy_n);
      t->ops->copy_to_user(user_len_ptr, &new_len, sizeof(new_len));
    }
    return;
  }

  if (ctx->mount.active_ns) {
    size_t plen = ayana_strnlen(sa.sun_path, clen - 2u);
    char vpath[108];
    long vl = ayana_mount_unmap_real(&ctx->mount, sa.sun_path, (uint32_t)plen, vpath, sizeof(vpath));
    if (vl > 0 && (uint32_t)vl < 108u) {
      struct ayana_sockaddr_un_u out;
      ayana_memset(&out, 0, sizeof(out));
      out.sun_family = 1u;
      ayana_memcpy(out.sun_path, vpath, (size_t)vl);
      out.sun_path[vl] = '\0';
      uint32_t new_len = 2u + (uint32_t)vl + 1u;
      uint32_t copy_n = (new_len < orig_cap) ? new_len : orig_cap;
      t->ops->copy_to_user(user_sa, &out, copy_n);
      t->ops->copy_to_user(user_len_ptr, &new_len, sizeof(new_len));
    }
  }
}

/* Rewrite outbound AF_UNIX sockaddr (abstract namespace & long path via
 * /proc/self/fd/<dir>/<base>, execution-model section 3.5). */
static __attribute__((noinline))
int prepare_unix_outbound(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          long nr, const void *user_sa, uint32_t alen,
                          struct ayana_sockaddr_un_u *out_sa, uint32_t *out_len,
                          long *out_dir_fd) {
  *out_dir_fd = -1;
  if (!user_sa || alen <= 2u || alen > sizeof(struct ayana_sockaddr_un_u)) return 0;
  struct ayana_sockaddr_un_u sa;
  ayana_memset(&sa, 0, sizeof(sa));
  if (t->ops->copy_from_user(&sa, user_sa, alen) < 0) return -E_FAULT;
  if (sa.sun_family != 1u /* AF_UNIX */) return 0;

  if (sa.sun_path[0] == '\0') {
    if (alen <= 3u) return 0;
    uint16_t vlen = (uint16_t)(alen - 3u);
    if (vlen > 107u) vlen = 107u;
    char rname[AYANA_UNIX_RNAME_MAX];
    uint16_t rlen = 0u;
    int has_keeper = (t->keeper_conn && ((struct ayana_keeper_conn *)t->keeper_conn)->fd >= 0) ? 1 : 0;
    if (nr == NR_BIND) {
      if (!has_keeper) return 0;
      long kr = register_unix_with_keeper(t, sa.sun_path + 1, vlen, rname, &rlen);
      if (kr < 0) return (int)kr;
    } else {
      if (!ctx->shstate.base) return 0;
      if (!ayana_shstate_unix_v2r(&ctx->shstate, 1u, sa.sun_path + 1, vlen, rname, &rlen)) {
        return -E_CONNREFUSED;
      }
    }
    ayana_memset(out_sa, 0, sizeof(*out_sa));
    out_sa->sun_family = 1u;
    out_sa->sun_path[0] = '\0';
    ayana_memcpy(out_sa->sun_path + 1, rname, rlen);
    *out_len = 3u + (uint32_t)rlen;
    return 1;
  }

  if (!ctx->mount.active_ns) return 0;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  struct ayana_mount_scratch *sc = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;

  size_t plen = ayana_strnlen(sa.sun_path, alen - 2u);
  if (plen == 0u || plen >= sizeof(sc->tmp)) {
    ayana_arena_free(ar, sc, sizeof(*sc));
    return 0;
  }
  ayana_memcpy(sc->tmp, sa.sun_path, plen);
  sc->tmp[plen] = '\0';

  struct ayana_mount_match m;
  int rc = ayana_mount_resolve_at(&ctx->mount, AT_FDCWD_VAL, sc->tmp, sc, &m, t->ops->gate, &g_mnt_nrs);
  if (rc <= 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return rc; }
  int rrc = ayana_mount_refine_real(&ctx->mount, &m, (nr == NR_BIND) ? 1 : 0, sc, t->ops->gate, &g_mnt_nrs);
  if (rrc < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return rrc; }

  size_t rlen = ayana_strlen(sc->real);
  ayana_memset(out_sa, 0, sizeof(*out_sa));
  out_sa->sun_family = 1u;

  if (rlen < sizeof(out_sa->sun_path)) {
    ayana_memcpy(out_sa->sun_path, sc->real, rlen + 1u);
    *out_len = 2u + (uint32_t)rlen + 1u;
    ayana_arena_free(ar, sc, sizeof(*sc));
    return 1;
  }

  size_t slash = rlen;
  while (slash > 0u && sc->real[slash - 1u] != '/') slash--;
  if (slash <= 1u || slash >= rlen) {
    ayana_arena_free(ar, sc, sizeof(*sc));
    return -E_NAMETOOLONG;
  }
  size_t blen = rlen - slash;
  if (blen >= sizeof(out_sa->sun_path)) {
    ayana_arena_free(ar, sc, sizeof(*sc));
    return -E_NAMETOOLONG;
  }
  char base_copy[108];
  ayana_memcpy(base_copy, sc->real + slash, blen + 1u);
  sc->real[slash - 1u] = '\0';

  long dfd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)sc->real,
                          O_PATH_VAL | O_DIRECTORY_VAL | O_CLOEXEC_VAL, 0, 0, 0);
  ayana_arena_free(ar, sc, sizeof(*sc));
  if (dfd < 0) return (int)dfd;

  char fdp[32];
  fmt_fd_proc_path(dfd, fdp);
  size_t flen = ayana_strlen(fdp);
  if (flen + 1u + blen >= sizeof(out_sa->sun_path)) {
    t->ops->gate(NR_CLOSE, dfd, 0, 0, 0, 0, 0);
    return -E_NAMETOOLONG;
  }
  ayana_memcpy(out_sa->sun_path, fdp, flen);
  out_sa->sun_path[flen] = '/';
  ayana_memcpy(out_sa->sun_path + flen + 1u, base_copy, blen + 1u);
  *out_len = 2u + (uint32_t)(flen + 1u + blen + 1u);
  *out_dir_fd = dfd;
  return 1;
}

static __attribute__((noinline))
long handle_sendmmsg_port(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          long fd, const long args[6], int *handled) {
  *handled = 0;
  if (!ayana_shstate_ports_nonempty(&ctx->shstate) || args[1] == 0L || args[2] == 0L) return 0;
  uint32_t vlen = (uint32_t)args[2];
  if (vlen > 1024u) vlen = 1024u;
  struct ayana_arena *ar = thread_arena(t, ctx);
  struct sendmmsg_buf {
    struct ayana_user_mmsghdr mv[4];
    uint8_t sas[4][32];
  };
  struct sendmmsg_buf *sb = ar ? (struct sendmmsg_buf *)ayana_arena_alloc(ar, sizeof(*sb)) : NULL;
  if (!sb) return 0;

  /* Scan quickly to see whether any message targets a remapped virtual port. */
  uint32_t proto = 0u;
  int needs_remap = 0;
  for (uint32_t i = 0u; i < vlen; i++) {
    struct ayana_user_mmsghdr tmp;
    if (t->ops->copy_from_user(&tmp,
                               (const uint8_t *)(uintptr_t)args[1] + (size_t)i * sizeof(tmp),
                               sizeof(tmp)) < 0) {
      ayana_arena_free(ar, sb, sizeof(*sb));
      return 0;
    }
    if (!tmp.msg_hdr.msg_name || tmp.msg_hdr.msg_namelen < 16u || tmp.msg_hdr.msg_namelen > 32u) {
      continue;
    }
    if (t->ops->copy_from_user(sb->sas[0], tmp.msg_hdr.msg_name, tmp.msg_hdr.msg_namelen) < 0) {
      continue;
    }
    int is_v6 = 0, wild = 0;
    uint16_t vport = 0u;
    uint8_t addr[16];
    if (parse_inet_sockaddr(sb->sas[0], tmp.msg_hdr.msg_namelen, &is_v6, &vport, addr, &wild) &&
        vport != 0u && ayana_shstate_port_has_virt(&ctx->shstate, vport)) {
      if (proto == 0u) proto = query_socket_proto(t, fd);
      uint16_t rport = 0u;
      if (proto != 0u && ayana_shstate_port_v2r(&ctx->shstate, 1u, proto, is_v6, addr, vport, &rport) &&
          rport != vport) {
        needs_remap = 1;
        break;
      }
    }
  }
  if (!needs_remap) {
    ayana_arena_free(ar, sb, sizeof(*sb));
    return 0;
  }

  *handled = 1;
  long total_sent = 0;
  for (uint32_t off = 0u; off < vlen; off += 4u) {
    uint32_t batch = (vlen - off > 4u) ? 4u : (vlen - off);
    for (uint32_t i = 0u; i < batch; i++) {
      const uint8_t *src_m = (const uint8_t *)(uintptr_t)args[1] + (size_t)(off + i) * sizeof(sb->mv[i]);
      if (t->ops->copy_from_user(&sb->mv[i], src_m, sizeof(sb->mv[i])) < 0) {
        ayana_arena_free(ar, sb, sizeof(*sb));
        return total_sent > 0 ? total_sent : -E_FAULT;
      }
      if (!sb->mv[i].msg_hdr.msg_name || sb->mv[i].msg_hdr.msg_namelen < 16u ||
          sb->mv[i].msg_hdr.msg_namelen > 32u) {
        continue;
      }
      if (t->ops->copy_from_user(sb->sas[i], sb->mv[i].msg_hdr.msg_name,
                                 sb->mv[i].msg_hdr.msg_namelen) < 0) {
        continue;
      }
      int is_v6 = 0, wild = 0;
      uint16_t vport = 0u;
      uint8_t addr[16];
      if (!parse_inet_sockaddr(sb->sas[i], sb->mv[i].msg_hdr.msg_namelen, &is_v6, &vport, addr, &wild) ||
          vport == 0u) {
        continue;
      }
      uint16_t rport = 0u;
      if (proto != 0u && ayana_shstate_port_v2r(&ctx->shstate, 1u, proto, is_v6, addr, vport, &rport) &&
          rport != vport) {
        write_be16(sb->sas[i] + 2u, rport);
        sb->mv[i].msg_hdr.msg_name = sb->sas[i];
      }
    }
    long r = t->ops->gate(NR_SENDMMSG, fd, (long)(uintptr_t)sb->mv, (long)batch, args[3], 0, 0);
    if (r < 0) {
      ayana_arena_free(ar, sb, sizeof(*sb));
      return total_sent > 0 ? total_sent : r;
    }
    uint32_t sent_n = ((uint32_t)r < batch) ? (uint32_t)r : batch;
    for (uint32_t i = 0u; i < sent_n; i++) {
      uint8_t *dst_m = (uint8_t *)(uintptr_t)args[1] + (size_t)(off + i) * sizeof(sb->mv[i]);
      t->ops->copy_to_user(dst_m + sizeof(struct ayana_user_msghdr),
                           &sb->mv[i].msg_len, sizeof(sb->mv[i].msg_len));
    }
    total_sent += r;
    if (sent_n < batch) break;
  }
  ayana_arena_free(ar, sb, sizeof(*sb));
  return total_sent;
}

static __attribute__((noinline))
long try_unix_outbound_call(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                            long nr, long fd, const long args[6], int *did_unix) {
  *did_unix = 0;
  long sa_ptr = (nr == NR_SENDTO) ? args[4] : args[1];
  uint32_t alen = (uint32_t)((nr == NR_SENDTO) ? args[5] : args[2]);
  if (sa_ptr == 0L || alen <= 2u || alen > sizeof(struct ayana_sockaddr_un_u)) return 0;
  struct ayana_sockaddr_un_u usa;
  uint32_t ulen = 0u;
  long udfd = -1;
  int ur = prepare_unix_outbound(t, ctx, nr, (const void *)(uintptr_t)sa_ptr,
                                 alen, &usa, &ulen, &udfd);
  if (ur < 0) { *did_unix = 1; return ur; }
  if (ur == 0) return 0;
  *did_unix = 1;
  long r = 0;
  if (nr == NR_BIND) {
    r = t->ops->gate(NR_BIND, fd, (long)(uintptr_t)&usa, (long)ulen, 0, 0, 0);
  } else if (nr == NR_CONNECT) {
    r = t->ops->gate(NR_CONNECT, fd, (long)(uintptr_t)&usa, (long)ulen, 0, 0, 0);
  } else {
    r = t->ops->gate(NR_SENDTO, fd, args[1], args[2], args[3], (long)(uintptr_t)&usa, (long)ulen);
  }
  if (udfd >= 0) t->ops->gate(NR_CLOSE, udfd, 0, 0, 0, 0, 0);
  return r;
}

static __attribute__((noinline))
long handle_socket_port_ops(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                            long nr, const long args[6], int *handled) {
  *handled = 0;
  if (is_platform_blocked(t, nr)) {
    *handled = 1;
    return -E_NOSYS;
  }
  long fd = (long)(int32_t)args[0];
  if (ayana_fd_is_reserved(&ctx->fd_policy, fd)) {
    *handled = 1;
    return -E_BADF;
  }

  if (nr == NR_BIND) {
    *handled = 1;
    int did_u = 0;
    long ur = try_unix_outbound_call(t, ctx, NR_BIND, fd, args, &did_u);
    if (did_u) return ur;
    long r = t->ops->gate(NR_BIND, fd, args[1], args[2], 0, 0, 0);
    if (r != -E_ACCES || !ctx->shstate.base || args[1] == 0L) return r;
    uint32_t alen = (uint32_t)args[2];
    if (alen < 16u || alen > 32u) return r;
    uint8_t sa[32];
    if (t->ops->copy_from_user(sa, (const void *)(uintptr_t)args[1], alen) < 0) return r;
    int is_v6 = 0, wild = 0;
    uint16_t vport = 0u;
    uint8_t addr[16];
    if (!parse_inet_sockaddr(sa, alen, &is_v6, &vport, addr, &wild) || vport == 0u) return r;
    uint32_t proto = query_socket_proto(t, fd);
    if (proto == 0u) return r;
    write_be16(sa + 2u, 0u);
    long r2 = t->ops->gate(NR_BIND, fd, (long)(uintptr_t)sa, (long)alen, 0, 0, 0);
    if (r2 < 0) return r;
    uint8_t got_sa[32];
    uint32_t got_len = sizeof(got_sa);
    if (t->ops->gate(NR_GETSOCKNAME, fd, (long)(uintptr_t)got_sa, (long)(uintptr_t)&got_len, 0, 0, 0) == 0) {
      int g_v6 = 0, g_wild = 0;
      uint16_t rport = 0u;
      uint8_t g_addr[16];
      if (parse_inet_sockaddr(got_sa, got_len, &g_v6, &rport, g_addr, &g_wild) && rport != 0u) {
        long kr = register_port_with_keeper(t, proto, is_v6, wild, vport, rport, addr);
        if (kr < 0) return kr;
      }
    }
    return 0;
  }

  if (nr == NR_CONNECT || nr == NR_SENDTO) {
    int did_u = 0;
    long ur = try_unix_outbound_call(t, ctx, nr, fd, args, &did_u);
    if (did_u) { *handled = 1; return ur; }
    if (!ayana_shstate_ports_nonempty(&ctx->shstate)) return 0;
    long sa_ptr = (nr == NR_CONNECT) ? args[1] : args[4];
    uint32_t alen = (uint32_t)((nr == NR_CONNECT) ? args[2] : args[5]);
    if (sa_ptr == 0L || alen < 16u || alen > 32u) return 0;
    uint8_t sa[32];
    if (t->ops->copy_from_user(sa, (const void *)(uintptr_t)sa_ptr, alen) < 0) return 0;
    int is_v6 = 0, wild = 0;
    uint16_t vport = 0u;
    uint8_t addr[16];
    if (!parse_inet_sockaddr(sa, alen, &is_v6, &vport, addr, &wild) || vport == 0u) return 0;
    if (!ayana_shstate_port_has_virt(&ctx->shstate, vport)) return 0;
    uint32_t proto = query_socket_proto(t, fd);
    uint16_t rport = 0u;
    if (proto != 0u && ayana_shstate_port_v2r(&ctx->shstate, 1u, proto, is_v6, addr, vport, &rport) &&
        rport != vport) {
      *handled = 1;
      write_be16(sa + 2u, rport);
      if (nr == NR_CONNECT) {
        return t->ops->gate(NR_CONNECT, fd, (long)(uintptr_t)sa, (long)alen, 0, 0, 0);
      }
      return t->ops->gate(NR_SENDTO, fd, args[1], args[2], args[3],
                          (long)(uintptr_t)sa, (long)alen);
    }
    return 0;
  }

  if (nr == NR_SENDMSG) {
    if (!ayana_shstate_ports_nonempty(&ctx->shstate) || args[1] == 0L) return 0;
    struct ayana_user_msghdr mh;
    if (t->ops->copy_from_user(&mh, (const void *)(uintptr_t)args[1], sizeof(mh)) < 0) return 0;
    if (!mh.msg_name || mh.msg_namelen < 16u || mh.msg_namelen > 32u) return 0;
    uint8_t sa[32];
    if (t->ops->copy_from_user(sa, mh.msg_name, mh.msg_namelen) < 0) return 0;
    int is_v6 = 0, wild = 0;
    uint16_t vport = 0u;
    uint8_t addr[16];
    if (!parse_inet_sockaddr(sa, mh.msg_namelen, &is_v6, &vport, addr, &wild) || vport == 0u) return 0;
    if (!ayana_shstate_port_has_virt(&ctx->shstate, vport)) return 0;
    uint32_t proto = query_socket_proto(t, fd);
    uint16_t rport = 0u;
    if (proto != 0u && ayana_shstate_port_v2r(&ctx->shstate, 1u, proto, is_v6, addr, vport, &rport) &&
        rport != vport) {
      *handled = 1;
      write_be16(sa + 2u, rport);
      mh.msg_name = sa;
      return t->ops->gate(NR_SENDMSG, fd, (long)(uintptr_t)&mh, args[2], 0, 0, 0);
    }
    return 0;
  }

  if (nr == NR_RECVMSG) {
    if (!ayana_shstate_ports_nonempty(&ctx->shstate) || args[1] == 0L) return 0;
    *handled = 1;
    long r = ayana_sig_program_gate(t, NR_RECVMSG, fd, args[1], args[2], 0, 0, 0);
    if (r >= 0) {
      struct ayana_user_msghdr mh;
      if (t->ops->copy_from_user(&mh, (const void *)(uintptr_t)args[1], sizeof(mh)) == 0 &&
          mh.msg_name && mh.msg_namelen >= 16u) {
        maybe_reverse_user_sockaddr_len(t, ctx, fd, mh.msg_name, mh.msg_namelen);
      }
      ofd_record_scm_rights(t, ctx, args[1]);
    }
    return r;
  }

  if (nr == NR_GETSOCKNAME || nr == NR_GETPEERNAME) {
    *handled = 1;
    uint32_t orig_cap = 0u;
    if (args[2] != 0L) {
      t->ops->copy_from_user(&orig_cap, (const void *)(uintptr_t)args[2], sizeof(orig_cap));
    }
    long r = t->ops->gate(nr, fd, args[1], args[2], 0, 0, 0);
    if (r == 0 && args[1] != 0L && args[2] != 0L) {
      maybe_reverse_user_sockaddr(t, ctx, fd, (void *)(uintptr_t)args[1],
                                  (uint32_t *)(uintptr_t)args[2]);
      reverse_unix_sockaddr_with_cap(t, ctx, (void *)(uintptr_t)args[1],
                                     (uint32_t *)(uintptr_t)args[2], orig_cap);
    }
    return r;
  }

  if (nr == NR_RECVFROM) {
    if (args[4] == 0L || args[5] == 0L) return 0;
    *handled = 1;
    uint32_t orig_cap = 0u;
    t->ops->copy_from_user(&orig_cap, (const void *)(uintptr_t)args[5], sizeof(orig_cap));
    long r = ayana_sig_program_gate(t, NR_RECVFROM, fd, args[1], args[2], args[3], args[4], args[5]);
    if (r >= 0) {
      maybe_reverse_user_sockaddr(t, ctx, fd, (void *)(uintptr_t)args[4],
                                  (uint32_t *)(uintptr_t)args[5]);
      reverse_unix_sockaddr_with_cap(t, ctx, (void *)(uintptr_t)args[4],
                                     (uint32_t *)(uintptr_t)args[5], orig_cap);
    }
    return r;
  }

  if (nr == NR_ACCEPT || nr == NR_ACCEPT4) {
    *handled = 1;
    uint32_t orig_cap = 0u;
    if (args[2] != 0L) {
      t->ops->copy_from_user(&orig_cap, (const void *)(uintptr_t)args[2], sizeof(orig_cap));
    }
    long nfd = ayana_sig_program_gate(t, nr, fd, args[1], args[2], (nr == NR_ACCEPT4) ? args[3] : 0, 0, 0);
    if (nfd >= 0) {
      if (ayana_fd_check_new(&ctx->fd_policy, nfd) < 0) {
        t->ops->gate(NR_CLOSE, nfd, 0, 0, 0, 0, 0);
        return -E_MFILE;
      }
      if (args[1] != 0L && args[2] != 0L) {
        maybe_reverse_user_sockaddr(t, ctx, nfd, (void *)(uintptr_t)args[1],
                                    (uint32_t *)(uintptr_t)args[2]);
        reverse_unix_sockaddr_with_cap(t, ctx, (void *)(uintptr_t)args[1],
                                       (uint32_t *)(uintptr_t)args[2], orig_cap);
      }
      ofd_record_new(ctx, nfd);
    }
    return nfd;
  }

  if (nr == NR_SENDMMSG) {
    return handle_sendmmsg_port(t, ctx, fd, args, handled);
  }

  if (nr == NR_RECVMMSG) {
    if (!ayana_shstate_ports_nonempty(&ctx->shstate) || args[1] == 0L || args[2] == 0L) return 0;
    *handled = 1;
    long r = t->ops->gate(NR_RECVMMSG, fd, args[1], args[2], args[3], args[4], 0);
    if (r > 0) {
      uint32_t got_n = ((uint32_t)r < (uint32_t)args[2]) ? (uint32_t)r : (uint32_t)args[2];
      for (uint32_t i = 0u; i < got_n && i < 16u; i++) {
        struct ayana_user_mmsghdr mm;
        if (t->ops->copy_from_user(&mm,
                                   (const uint8_t *)(uintptr_t)args[1] + (size_t)i * sizeof(mm),
                                   sizeof(mm)) == 0 &&
            mm.msg_hdr.msg_name && mm.msg_hdr.msg_namelen >= 16u) {
          maybe_reverse_user_sockaddr_len(t, ctx, fd, mm.msg_hdr.msg_name, mm.msg_hdr.msg_namelen);
        }
      }
    }
    return r;
  }

  return 0;
}



/* =========================================================================
 * P3 Platform-Emulated Syscalls (execution-model section 11):
 *   - Memory policy hints (mbind, get/set_mempolicy, migrate/move_pages,
 *     set_mempolicy_home_node)
 *   - kcmp (container-scoped PID translation + same-process KCMP_FILE)
 *   - Virtual kernel keyrings (add_key, request_key, keyctl; lazy pool alloc)
 *   - fanotify_init / fanotify_mark (FAN_CLASS_NOTIF over inotify)
 *   - syslog (container log / dmesg)
 * ========================================================================= */

static inline void kr_lock(struct ayana_keyring_state *kr) {
  while (__atomic_exchange_n(&kr->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void kr_unlock(struct ayana_keyring_state *kr) {
  __atomic_store_n(&kr->lock, 0u, __ATOMIC_RELEASE);
}

static __attribute__((noinline))
struct ayana_keyring_state *ensure_keyrings(struct ayana_min_ctx *ctx) {
  if (!ctx || !ctx->pool) return NULL;
  struct ayana_keyring_state *kr = __atomic_load_n(&ctx->keyrings, __ATOMIC_ACQUIRE);
  if (kr) return kr;
  struct ayana_keyring_state *fresh =
      (struct ayana_keyring_state *)ayana_alloc_pool_carve(ctx->pool, sizeof(*fresh));
  if (!fresh) return NULL;
  ayana_memset(fresh, 0, sizeof(*fresh));
  fresh->next_serial = 1000;
  struct ayana_keyring_state *expected = NULL;
  if (!__atomic_compare_exchange_n(&ctx->keyrings, &expected, fresh, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    return expected;
  }
  return fresh;
}


static inline void spin_lock_u32(uint32_t *lk) {
  while (__atomic_exchange_n(lk, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void spin_unlock_u32(uint32_t *lk) {
  __atomic_store_n(lk, 0u, __ATOMIC_RELEASE);
}

static __attribute__((noinline))
struct ayana_ofd_table *ensure_ofds(struct ayana_min_ctx *ctx) {
  if (!ctx || !ctx->pool) return NULL;
  struct ayana_ofd_table *ot = __atomic_load_n(&ctx->ofds, __ATOMIC_ACQUIRE);
  if (ot) return ot;
  struct ayana_ofd_table *fresh =
      (struct ayana_ofd_table *)ayana_alloc_pool_carve(ctx->pool, sizeof(*fresh));
  if (!fresh) return NULL;
  ayana_memset(fresh, 0, sizeof(*fresh));
  fresh->next_id = 1ULL;
  struct ayana_ofd_table *expected = NULL;
  if (!__atomic_compare_exchange_n(&ctx->ofds, &expected, fresh, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    return expected;
  }
  return fresh;
}

static __attribute__((noinline))
void ofd_record_new(struct ayana_min_ctx *ctx, long fd) {
  if (!ctx || fd < 0 || (uint64_t)fd >= AYANA_OFD_TABLE_CAP) return;
  struct ayana_ofd_table *ot = ensure_ofds(ctx);
  if (!ot) return;
  spin_lock_u32(&ot->lock);
  ot->ids[fd] = ++ot->next_id;
  spin_unlock_u32(&ot->lock);
}

static __attribute__((noinline))
void ofd_record_dup(struct ayana_min_ctx *ctx, long oldfd, long newfd) {
  if (!ctx || oldfd < 0 || newfd < 0) return;
  if ((uint64_t)oldfd >= AYANA_OFD_TABLE_CAP || (uint64_t)newfd >= AYANA_OFD_TABLE_CAP) return;
  struct ayana_ofd_table *ot = ensure_ofds(ctx);
  if (!ot) return;
  spin_lock_u32(&ot->lock);
  uint64_t id = ot->ids[oldfd];
  if (id == 0ULL) {
    id = ++ot->next_id;
    ot->ids[oldfd] = id;
  }
  ot->ids[newfd] = id;
  spin_unlock_u32(&ot->lock);
}

static __attribute__((noinline))
void ofd_clear_fd(struct ayana_min_ctx *ctx, long fd) {
  if (!ctx || !ctx->ofds || fd < 0 || (uint64_t)fd >= AYANA_OFD_TABLE_CAP) return;
  struct ayana_ofd_table *ot = ctx->ofds;
  spin_lock_u32(&ot->lock);
  ot->ids[fd] = 0ULL;
  spin_unlock_u32(&ot->lock);
}

static __attribute__((noinline))
void ofd_clear_range(struct ayana_min_ctx *ctx, uint32_t first, uint32_t last) {
  if (!ctx || !ctx->ofds || first >= AYANA_OFD_TABLE_CAP) return;
  if (last >= AYANA_OFD_TABLE_CAP) last = AYANA_OFD_TABLE_CAP - 1u;
  struct ayana_ofd_table *ot = ctx->ofds;
  spin_lock_u32(&ot->lock);
  for (uint32_t i = first; i <= last; i++) ot->ids[i] = 0ULL;
  spin_unlock_u32(&ot->lock);
}

static __attribute__((noinline))
void ofd_record_scm_rights(struct ayana_thread *t, struct ayana_min_ctx *ctx, long umsg_ptr) {
  if (!t || !ctx || umsg_ptr == 0L) return;
  struct ayana_user_msghdr mh;
  if (t->ops->copy_from_user(&mh, (const void *)(uintptr_t)umsg_ptr, sizeof(mh)) != 0) return;
  if (!mh.msg_control || mh.msg_controllen < 20u) return;
  size_t clen = (mh.msg_controllen > 512u) ? 512u : mh.msg_controllen;
  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return;
  uint8_t *cbuf = (uint8_t *)ayana_arena_alloc(ar, clen);
  if (!cbuf) return;
  if (t->ops->copy_from_user(cbuf, mh.msg_control, (uint64_t)clen) == 0) {
    struct ayana_user_cmsghdr {
      uint64_t cmsg_len;
      int32_t  cmsg_level;
      int32_t  cmsg_type;
    };
    size_t pos = 0u;
    while (pos + sizeof(struct ayana_user_cmsghdr) <= clen) {
      struct ayana_user_cmsghdr ch;
      ayana_memcpy(&ch, cbuf + pos, sizeof(ch));
      if (ch.cmsg_len < sizeof(ch) || ch.cmsg_len > clen - pos) break;
      if (ch.cmsg_level == 1 && ch.cmsg_type == 1) {
        size_t dpos = pos + sizeof(ch);
        size_t dend = pos + (size_t)ch.cmsg_len;
        while (dpos + sizeof(int32_t) <= dend) {
          int32_t rfd = -1;
          ayana_memcpy(&rfd, cbuf + dpos, sizeof(rfd));
          if (rfd >= 0) ofd_record_new(ctx, (long)rfd);
          dpos += sizeof(int32_t);
        }
      }
      size_t step = ((size_t)ch.cmsg_len + 7u) & ~7u;
      if (step == 0u || step > clen - pos) break;
      pos += step;
    }
  }
  ayana_arena_free(ar, cbuf, clen);
}

static __attribute__((noinline))
struct ayana_fanotify_state *ensure_fanotify(struct ayana_min_ctx *ctx) {
  if (!ctx || !ctx->pool) return NULL;
  struct ayana_fanotify_state *fs = __atomic_load_n(&ctx->fanotify, __ATOMIC_ACQUIRE);
  if (fs) return fs;
  struct ayana_fanotify_state *fresh =
      (struct ayana_fanotify_state *)ayana_alloc_pool_carve(ctx->pool, sizeof(*fresh));
  if (!fresh) return NULL;
  ayana_memset(fresh, 0, sizeof(*fresh));
  struct ayana_fanotify_state *expected = NULL;
  if (!__atomic_compare_exchange_n(&ctx->fanotify, &expected, fresh, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    return expected;
  }
  return fresh;
}

static __attribute__((noinline))
void fanotify_untrack_fd(struct ayana_min_ctx *ctx, int32_t fd) {
  if (!ctx || !ctx->fanotify || fd < 0) return;
  struct ayana_fanotify_state *fs = ctx->fanotify;
  spin_lock_u32(&fs->lock);
  for (uint32_t i = 0; i < AYANA_FAN_MAX_FDS; i++) {
    if (fs->fds[i].in_use && fs->fds[i].ffd == fd) fs->fds[i].in_use = 0u;
  }
  for (uint32_t i = 0; i < AYANA_FAN_MAX_WATCHES; i++) {
    if (fs->watches[i].in_use && fs->watches[i].ffd == fd) fs->watches[i].in_use = 0u;
  }
  spin_unlock_u32(&fs->lock);
}

static __attribute__((noinline))
void fanotify_untrack_range(struct ayana_min_ctx *ctx, uint32_t first, uint32_t last) {
  if (!ctx || !ctx->fanotify) return;
  struct ayana_fanotify_state *fs = ctx->fanotify;
  spin_lock_u32(&fs->lock);
  for (uint32_t i = 0; i < AYANA_FAN_MAX_FDS; i++) {
    if (fs->fds[i].in_use && (uint32_t)fs->fds[i].ffd >= first && (uint32_t)fs->fds[i].ffd <= last) {
      fs->fds[i].in_use = 0u;
    }
  }
  for (uint32_t i = 0; i < AYANA_FAN_MAX_WATCHES; i++) {
    if (fs->watches[i].in_use && (uint32_t)fs->watches[i].ffd >= first && (uint32_t)fs->watches[i].ffd <= last) {
      fs->watches[i].in_use = 0u;
    }
  }
  spin_unlock_u32(&fs->lock);
}

static __attribute__((noinline))
int is_own_process_thread(struct ayana_thread *t, uint32_t tid) {
  if (!t || tid == 0u) return 0;
  if (tid == t->pid_real || tid == t->tid_real) return 1;
  char tp[48];
  ayana_memcpy(tp, "/proc/self/task/", 16u);
  size_t pos = 16u;
  char dig[12];
  size_t n = 0u;
  uint32_t v = tid;
  do { dig[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v > 0u && n < sizeof(dig));
  while (n > 0u) tp[pos++] = dig[--n];
  tp[pos] = '\0';
  uint8_t st[160];
  return (t->ops->gate(NR_NEWFSTATAT, AT_FDCWD_VAL, (long)(uintptr_t)tp,
                       (long)(uintptr_t)st, 0, 0, 0) == 0) ? 1 : 0;
}

static __attribute__((noinline))
long handle_fanotify_read(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                          const long args[6], int *handled) {
  *handled = 0;
  if (!ctx || !ctx->fanotify) return 0;
  int32_t ffd = (int32_t)args[0];
  void *ubuf = (void *)(uintptr_t)args[1];
  uint64_t ulen = (uint64_t)args[2];
  struct ayana_fanotify_state *fs = ctx->fanotify;

  int found = 0;
  uint32_t ev_flags = 0u;
  uint32_t init_flags = 0u;
  spin_lock_u32(&fs->lock);
  for (uint32_t i = 0; i < AYANA_FAN_MAX_FDS; i++) {
    if (fs->fds[i].in_use && fs->fds[i].ffd == ffd) {
      found = 1;
      ev_flags = fs->fds[i].event_f_flags;
      init_flags = fs->fds[i].init_flags;
      break;
    }
  }
  spin_unlock_u32(&fs->lock);
  if (!found) return 0;

  *handled = 1;
  if (ulen < sizeof(struct ayana_fanotify_event_metadata)) return -E_INVAL;
  if (!ubuf) return -E_FAULT;

  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  const uint32_t in_cap = 2048u;
  uint8_t *inbuf = (uint8_t *)ayana_arena_alloc(ar, in_cap);
  if (!inbuf) return -E_NOMEM;
  uint64_t max_out = (ulen > 4096ULL) ? 4096ULL : ulen;
  uint32_t max_ev = (uint32_t)(max_out / sizeof(struct ayana_fanotify_event_metadata));
  if (max_ev == 0u) max_ev = 1u;
  uint32_t out_cap = max_ev * (uint32_t)sizeof(struct ayana_fanotify_event_metadata);
  struct ayana_fanotify_event_metadata *outbuf =
      (struct ayana_fanotify_event_metadata *)ayana_arena_alloc(ar, out_cap);
  if (!outbuf) { ayana_arena_free(ar, inbuf, in_cap); return -E_NOMEM; }

  long total_ret = 0;
  for (int tries = 0; tries < 4; tries++) {
    long rn = t->ops->gate(NR_READ, (long)ffd, (long)(uintptr_t)inbuf, (long)in_cap, 0, 0, 0);
    if (rn <= 0) {
      total_ret = rn;
      break;
    }
    uint32_t pos = 0u;
    uint32_t out_n = 0u;
    while (pos + sizeof(struct ayana_inotify_event_hdr) <= (uint32_t)rn && out_n < max_ev) {
      struct ayana_inotify_event_hdr ih;
      ayana_memcpy(&ih, inbuf + pos, sizeof(ih));
      uint32_t step = (uint32_t)sizeof(ih) + ih.len;
      if (step < sizeof(ih) || pos + step > (uint32_t)rn) break;
      uint32_t name_off = pos + (uint32_t)sizeof(ih);
      pos += step;
      if ((ih.mask & 0x00008000u /* IN_IGNORED */) != 0u) continue;

      uint64_t fmask_out = 0ULL;
      if (ih.mask & 0x00000001u) fmask_out |= 0x00000001ULL; /* ACCESS */
      if (ih.mask & 0x00000002u) fmask_out |= 0x00000002ULL; /* MODIFY */
      if (ih.mask & 0x00000004u) fmask_out |= 0x00000004ULL; /* ATTRIB */
      if (ih.mask & 0x00000008u) fmask_out |= 0x00000008ULL; /* CLOSE_WRITE */
      if (ih.mask & 0x00000010u) fmask_out |= 0x00000010ULL; /* CLOSE_NOWRITE */
      if (ih.mask & 0x00000020u) fmask_out |= 0x00000020ULL; /* OPEN */
      if (ih.mask & 0x00000040u) fmask_out |= 0x00000040ULL; /* MOVED_FROM */
      if (ih.mask & 0x00000080u) fmask_out |= 0x00000080ULL; /* MOVED_TO */
      if (ih.mask & 0x00000100u) fmask_out |= 0x00000100ULL; /* CREATE */
      if (ih.mask & 0x00000200u) fmask_out |= 0x00000200ULL; /* DELETE */
      if (ih.mask & 0x00000400u) fmask_out |= 0x00000400ULL; /* DELETE_SELF */
      if (ih.mask & 0x00000800u) fmask_out |= 0x00000800ULL; /* MOVE_SELF */
      if (fmask_out == 0ULL) continue;

      int32_t ev_fd = -1; /* FAN_NOFD */
      char *wpath = (char *)ayana_arena_alloc(ar, AYANA_PATH_MAX);
      if (wpath) {
        wpath[0] = '\0';
        size_t wl = 0u;
        spin_lock_u32(&fs->lock);
        for (uint32_t w = 0; w < AYANA_FAN_MAX_WATCHES; w++) {
          if (fs->watches[w].in_use && fs->watches[w].ffd == ffd && fs->watches[w].wd == ih.wd) {
            wl = ayana_strnlen(fs->watches[w].real_path, AYANA_MOUNT_RPATH_MAX - 1u);
            ayana_memcpy(wpath, fs->watches[w].real_path, wl);
            wpath[wl] = '\0';
            break;
          }
        }
        spin_unlock_u32(&fs->lock);
        int can_open = (wpath[0] != '\0') ? 1 : 0;
        if (can_open && ih.len > 0u) {
          const char *cname = (const char *)(inbuf + name_off);
          size_t nlen = ayana_strnlen(cname, (size_t)ih.len);
          if (nlen > 0u) {
            if ((ih.mask & (0x00000200u | 0x00000040u)) != 0u) {
              can_open = 0;
            } else {
              size_t sep = (wl > 0u && wpath[wl - 1u] != '/') ? 1u : 0u;
              if (wl + sep + nlen + 1u <= AYANA_PATH_MAX) {
                if (sep) wpath[wl++] = '/';
                ayana_memcpy(wpath + wl, cname, nlen);
                wpath[wl + nlen] = '\0';
              } else {
                can_open = 0;
              }
            }
          }
        } else if (can_open && (ih.mask & 0x00000400u) != 0u) {
          can_open = 0;
        }
        if (can_open) {
          long ofl = (long)(ev_flags & 3u) | O_CLOEXEC_VAL;
          long ofd = t->ops->gate(NR_OPENAT, AT_FDCWD_VAL, (long)(uintptr_t)wpath, ofl, 0, 0, 0);
          if (ofd >= 0) {
            if (ayana_fd_check_new(&ctx->fd_policy, ofd) < 0) {
              t->ops->gate(NR_CLOSE, ofd, 0, 0, 0, 0, 0);
            } else {
              ofd_record_new(ctx, ofd);
              ev_fd = (int32_t)ofd;
            }
          }
        }
        ayana_arena_free(ar, wpath, AYANA_PATH_MAX);
      }

      struct ayana_fanotify_event_metadata *m = &outbuf[out_n++];
      m->event_len = (uint32_t)sizeof(*m);
      m->vers = 3u; /* FANOTIFY_METADATA_VERSION */
      m->reserved = 0u;
      m->metadata_len = (uint16_t)sizeof(*m);
      m->mask = fmask_out;
      m->fd = ev_fd;
      m->pid = (int32_t)(t->pid_virt ? t->pid_virt : t->pid_real);
    }
    if (out_n > 0u) {
      uint64_t bytes = (uint64_t)out_n * sizeof(struct ayana_fanotify_event_metadata);
      long cr = t->ops->copy_to_user(ubuf, outbuf, bytes);
      if (cr < 0) {
        for (uint32_t j = 0; j < out_n; j++) {
          if (outbuf[j].fd >= 0) t->ops->gate(NR_CLOSE, (long)outbuf[j].fd, 0, 0, 0, 0, 0);
        }
        total_ret = cr;
      } else {
        total_ret = (long)bytes;
      }
      break;
    }
    if ((init_flags & 0x02u /* FAN_NONBLOCK */) != 0u) {
      total_ret = -E_AGAIN;
      break;
    }
  }

  ayana_arena_free(ar, outbuf, out_cap);
  ayana_arena_free(ar, inbuf, in_cap);
  return total_ret;
}

static int32_t normalize_keyring_id(int32_t id) {
  switch (id) {
    case -1: return 101;
    case -2: return 102;
    case -3: return 103;
    case -4: return 104;
    case -5: return 105;
    case -6: return 106;
    default: return id;
  }
}

static size_t fmt_u32_dec(char *dst, size_t cap, uint32_t v) {
  char dig[12];
  size_t n = 0u;
  do { dig[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v > 0u && n < sizeof(dig));
  size_t out = 0u;
  while (n > 0u && out < cap) dst[out++] = dig[--n];
  return out;
}

static size_t fmt_u32_hex(char *dst, size_t cap, uint32_t v) {
  static const char hx[] = "0123456789abcdef";
  size_t out = 0u;
  for (int sh = 28; sh >= 0 && out < cap; sh -= 4) {
    dst[out++] = hx[(v >> sh) & 0xfu];
  }
  return out;
}

static __attribute__((noinline))
long handle_mempolicy(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                      long nr, const long args[6]) {
  if (nr == NR_MBIND) {
    uint64_t addr = (uint64_t)args[0];
    uint64_t len = (uint64_t)args[1];
    uint32_t mode = (uint32_t)args[2] & 0xffu;
    if (mode > 5u) return -E_INVAL;
    if (t->window_size != 0ULL && len != 0ULL &&
        ayana_overlaps_window(addr, len, t->window_base, t->window_size)) {
      return -E_NOMEM;
    }
    return 0;
  }
  if (nr == NR_SET_MEMPOLICY) {
    uint32_t mode = (uint32_t)args[0] & 0xffu;
    if (mode > 5u) return -E_INVAL;
    return 0;
  }
  if (nr == NR_GET_MEMPOLICY) {
    uint64_t flags = (uint64_t)args[4];
    if (flags & ~7ULL) return -E_INVAL;
    if (args[0] != 0) {
      int32_t m = 0;
      long cr = t->ops->copy_to_user((void *)(uintptr_t)args[0], &m, sizeof(m));
      if (cr < 0) return cr;
    }
    if (args[1] != 0 && (uint64_t)args[2] > 0ULL) {
      uint64_t maxnode = (uint64_t)args[2];
      uint64_t nbytes = ((maxnode > 64ULL ? 64ULL : maxnode) + 7ULL) / 8ULL;
      uint8_t mask[8];
      ayana_memset(mask, 0, sizeof(mask));
      if ((flags & 4ULL) != 0ULL) mask[0] = 1u;
      long cr = t->ops->copy_to_user((void *)(uintptr_t)args[1], mask, nbytes);
      if (cr < 0) return cr;
    }
    return 0;
  }
  if (nr == NR_MIGRATE_PAGES) {
    int32_t pid = (int32_t)args[0];
    if (pid < 0) return -E_INVAL;
    if (pid != 0 && ctx && ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)pid) == 0u) {
      return -E_SRCH;
    }
    return 0;
  }
  if (nr == NR_MOVE_PAGES) {
    int32_t pid = (int32_t)args[0];
    if (pid < 0) return -E_INVAL;
    if (pid != 0 && ctx && ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)pid) == 0u) {
      return -E_SRCH;
    }
    uint64_t count = (uint64_t)args[1];
    if (count > 0ULL && args[3] == 0 && args[4] != 0) {
      uint64_t lim = (count > 1024ULL) ? 1024ULL : count;
      int32_t zero = 0;
      for (uint64_t i = 0; i < lim; i++) {
        long cr = t->ops->copy_to_user((void *)(uintptr_t)((uint64_t)args[4] + i * 4ULL),
                                       &zero, sizeof(zero));
        if (cr < 0) return cr;
      }
    }
    return 0;
  }
  if (args[3] != 0 || args[2] != 0) return -E_INVAL;
  if (t->window_size != 0ULL && (uint64_t)args[1] != 0ULL &&
      ayana_overlaps_window((uint64_t)args[0], (uint64_t)args[1], t->window_base, t->window_size)) {
    return -E_NOMEM;
  }
  return 0;
}

static __attribute__((noinline))
long handle_kcmp(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  int32_t pid1 = (int32_t)args[0];
  int32_t pid2 = (int32_t)args[1];
  int32_t type = (int32_t)args[2];
  uint64_t idx1 = (uint64_t)args[3];
  uint64_t idx2 = (uint64_t)args[4];
  if (pid1 <= 0 || pid2 <= 0 || type < 0 || type > 7) return -E_INVAL;
  if (type == 7) return -E_OPNOTSUPP;

  uint32_t r1 = ctx ? ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)pid1)
                    : ((uint32_t)pid1 == t->pid_virt ? t->pid_real : 0u);
  if (r1 == 0u && is_own_process_thread(t, (uint32_t)pid1)) r1 = (uint32_t)pid1;
  uint32_t r2 = ctx ? ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)pid2)
                    : ((uint32_t)pid2 == t->pid_virt ? t->pid_real : 0u);
  if (r2 == 0u && is_own_process_thread(t, (uint32_t)pid2)) r2 = (uint32_t)pid2;
  if (r1 == 0u || r2 == 0u) return -E_SRCH;

  if (!is_platform_blocked(t, NR_KCMP)) {
    long kr = t->ops->gate(NR_KCMP, (long)r1, (long)r2, (long)type, (long)idx1, (long)idx2, 0);
    if (kr != -E_NOSYS) return kr;
  }

  int t1_self = is_own_process_thread(t, r1);
  int t2_self = is_own_process_thread(t, r2);
  if (type != 0) {
    if (r1 == r2 || (t1_self && t2_self)) return 0;
    return (r1 < r2) ? 1 : 2;
  }

  if (!t1_self || !t2_self) return -E_OPNOTSUPP;
  long fd1 = (long)(int32_t)idx1;
  long fd2 = (long)(int32_t)idx2;
  if (fd1 < 0 || fd2 < 0) return -E_BADF;
  if (ctx && (ayana_fd_is_reserved(&ctx->fd_policy, fd1) ||
              ayana_fd_is_reserved(&ctx->fd_policy, fd2))) {
    return -E_BADF;
  }
  uint8_t st1[160], st2[160];
  if (t->ops->gate(NR_FSTAT, fd1, (long)(uintptr_t)st1, 0, 0, 0, 0) < 0) return -E_BADF;
  if (fd1 == fd2) return 0;
  if (t->ops->gate(NR_FSTAT, fd2, (long)(uintptr_t)st2, 0, 0, 0, 0) < 0) return -E_BADF;

  /* 1. Fast exact path: both fds tracked in the in-engine OFD table.
   *    If either fd is untracked (e.g. inherited before engine start), fall
   *    through so a tracked dup and an untracked sibling of the same OFD match. */
  struct ayana_ofd_table *ot = (ctx && (uint64_t)fd1 < AYANA_OFD_TABLE_CAP &&
                                (uint64_t)fd2 < AYANA_OFD_TABLE_CAP)
                                   ? ensure_ofds(ctx)
                                   : NULL;
  if (ot) {
    spin_lock_u32(&ot->lock);
    uint64_t id1 = ot->ids[fd1];
    uint64_t id2 = ot->ids[fd2];
    spin_unlock_u32(&ot->lock);
    if (id1 != 0ULL && id2 != 0ULL) {
      if (id1 == id2) return 0;
      return (id1 < id2) ? 1 : 2;
    }
  }

  /* 2. Fallback for inherited/untracked fds: check inode, flags, then exact
   *    kernel OFD identity via a serialized O_NONBLOCK probe on fd1; cache the
   *    confirmed OFD identity so subsequent comparisons avoid F_SETFL. */
  uint64_t dev1 = 0ULL, ino1 = 0ULL, dev2 = 0ULL, ino2 = 0ULL;
  ayana_memcpy(&dev1, st1 + 0u, 8u);
  ayana_memcpy(&ino1, st1 + 8u, 8u);
  ayana_memcpy(&dev2, st2 + 0u, 8u);
  ayana_memcpy(&ino2, st2 + 8u, 8u);
  if (dev1 != dev2) return (dev1 < dev2) ? 1 : 2;
  if (ino1 != ino2) return (ino1 < ino2) ? 1 : 2;
  long fl1 = t->ops->gate(NR_FCNTL, fd1, 3L /* F_GETFL */, 0, 0, 0, 0);
  long fl2 = t->ops->gate(NR_FCNTL, fd2, 3L /* F_GETFL */, 0, 0, 0, 0);
  if (fl1 < 0 || fl2 < 0) return -E_BADF;
  if (fl1 != fl2) return (fl1 < fl2) ? 1 : 2;

  if (ot) spin_lock_u32(&ot->lock);
  int same_ofd = 0;
  long probed = fl1 ^ 04000L; /* O_NONBLOCK */
  if (t->ops->gate(NR_FCNTL, fd1, 4L /* F_SETFL */, probed, 0, 0, 0) == 0) {
    long fl2_after = t->ops->gate(NR_FCNTL, fd2, 3L /* F_GETFL */, 0, 0, 0, 0);
    (void)t->ops->gate(NR_FCNTL, fd1, 4L /* F_SETFL */, fl1, 0, 0, 0);
    if (fl2_after >= 0 && ((fl2_after ^ fl1) & 04000L) != 0L) {
      same_ofd = 1;
      if (ot) {
        uint64_t cid = ot->ids[fd1] ? ot->ids[fd1] : (ot->ids[fd2] ? ot->ids[fd2] : ++ot->next_id);
        ot->ids[fd1] = cid;
        ot->ids[fd2] = cid;
      }
    }
  }
  if (ot) spin_unlock_u32(&ot->lock);
  if (same_ofd) return 0;
  return (fd1 < fd2) ? 1 : 2;
}

static __attribute__((noinline))
long handle_keyring(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                    long nr, const long args[6]) {
  if (!ctx) return -E_NOSYS;
  struct ayana_keyring_state *kr = ensure_keyrings(ctx);
  if (!kr) return -E_NOMEM;

  if (nr == NR_ADD_KEY) {
    char ktype[AYANA_KEY_TYPE_MAX];
    char kdesc[AYANA_KEY_DESC_MAX];
    long tl = t->ops->copy_str_from_user(ktype, (const char *)(uintptr_t)args[0], sizeof(ktype));
    if (tl < 0) return tl;
    if (tl == 0) return -E_INVAL;
    long dl = t->ops->copy_str_from_user(kdesc, (const char *)(uintptr_t)args[1], sizeof(kdesc));
    if (dl < 0) return dl;
    if (dl == 0) return -E_INVAL;
    uint64_t plen = (uint64_t)args[3];
    if (plen > AYANA_KEY_PAY_MAX) return -E_INVAL;
    if (plen > 0ULL && args[2] == 0) return -E_FAULT;
    int32_t ring = normalize_keyring_id((int32_t)args[4]);

    struct ayana_arena *ar = thread_arena(t, ctx);
    void *pbuf = NULL;
    if (plen > 0ULL) {
      if (!ar) return -E_NOMEM;
      pbuf = ayana_arena_alloc(ar, (size_t)plen);
      if (!pbuf) return -E_NOMEM;
      long cr = t->ops->copy_from_user(pbuf, (const void *)(uintptr_t)args[2], plen);
      if (cr < 0) { ayana_arena_free(ar, pbuf, (size_t)plen); return cr; }
    }

    kr_lock(kr);
    int slot = -1;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      struct ayana_key_entry *e = &kr->entries[i];
      if (e->in_use && !e->revoked && e->keyring == ring &&
          ayana_strcmp(e->type, ktype) == 0 && ayana_strcmp(e->desc, kdesc) == 0) {
        slot = (int)i;
        break;
      }
      if (!e->in_use && slot < 0) slot = (int)i;
    }
    if (slot < 0) {
      kr_unlock(kr);
      if (pbuf) ayana_arena_free(ar, pbuf, (size_t)plen);
      return -E_NOMEM;
    }
    struct ayana_key_entry *e = &kr->entries[slot];
    if (!e->in_use) {
      ayana_memset(e, 0, sizeof(*e));
      e->in_use = 1u;
      e->serial = kr->next_serial++;
      e->keyring = ring;
      e->perm = 0x3f010000u;
      e->uid = cur_creds(t, ctx)->euid;
      e->gid = cur_creds(t, ctx)->egid;
      ayana_memcpy(e->type, ktype, (size_t)tl + 1u);
      ayana_memcpy(e->desc, kdesc, (size_t)dl + 1u);
    }
    e->payload_len = (uint32_t)plen;
    if (plen > 0ULL) ayana_memcpy(e->payload, pbuf, (size_t)plen);
    int32_t out_ser = e->serial;
    kr_unlock(kr);
    if (pbuf) ayana_arena_free(ar, pbuf, (size_t)plen);
    return (long)out_ser;
  }

  if (nr == NR_REQUEST_KEY) {
    char ktype[AYANA_KEY_TYPE_MAX];
    char kdesc[AYANA_KEY_DESC_MAX];
    long tl = t->ops->copy_str_from_user(ktype, (const char *)(uintptr_t)args[0], sizeof(ktype));
    if (tl < 0) return tl;
    long dl = t->ops->copy_str_from_user(kdesc, (const char *)(uintptr_t)args[1], sizeof(kdesc));
    if (dl < 0) return dl;
    kr_lock(kr);
    int32_t found = -E_NOKEY;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      struct ayana_key_entry *e = &kr->entries[i];
      if (e->in_use && !e->revoked &&
          ayana_strcmp(e->type, ktype) == 0 && ayana_strcmp(e->desc, kdesc) == 0) {
        found = e->serial;
        break;
      }
    }
    kr_unlock(kr);
    return (long)found;
  }

  int32_t cmd = (int32_t)args[0];
  int32_t id = (int32_t)args[1];
  if (cmd == 0) {
    if (id < 0 && id >= -6) return (long)normalize_keyring_id(id);
    if (id >= 101 && id <= 106) return (long)id;
    kr_lock(kr);
    int ok = 0;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      if (kr->entries[i].in_use && !kr->entries[i].revoked && kr->entries[i].serial == id) {
        ok = 1; break;
      }
    }
    kr_unlock(kr);
    return ok ? (long)id : -E_NOKEY;
  }
  if (cmd == 1) return 103L;
  if (cmd == 7) {
    int32_t ring = normalize_keyring_id(id);
    kr_lock(kr);
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      if (kr->entries[i].in_use && kr->entries[i].keyring == ring) {
        kr->entries[i].in_use = 0u;
      }
    }
    kr_unlock(kr);
    return 0;
  }
  if (cmd == 10) {
    int32_t ring = normalize_keyring_id(id);
    char ktype[AYANA_KEY_TYPE_MAX];
    char kdesc[AYANA_KEY_DESC_MAX];
    long tl = t->ops->copy_str_from_user(ktype, (const char *)(uintptr_t)args[2], sizeof(ktype));
    if (tl < 0) return tl;
    long dl = t->ops->copy_str_from_user(kdesc, (const char *)(uintptr_t)args[3], sizeof(kdesc));
    if (dl < 0) return dl;
    kr_lock(kr);
    int32_t found = -E_NOKEY;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      struct ayana_key_entry *e = &kr->entries[i];
      if (e->in_use && !e->revoked && e->keyring == ring &&
          ayana_strcmp(e->type, ktype) == 0 && ayana_strcmp(e->desc, kdesc) == 0) {
        found = e->serial;
        break;
      }
    }
    kr_unlock(kr);
    return (long)found;
  }
  if (cmd == 2) {
    uint64_t plen = (uint64_t)args[3];
    if (plen > AYANA_KEY_PAY_MAX) return -E_INVAL;
    if (plen > 0ULL && args[2] == 0) return -E_FAULT;
    struct ayana_arena *ar = thread_arena(t, ctx);
    void *pbuf = NULL;
    if (plen > 0ULL) {
      if (!ar) return -E_NOMEM;
      pbuf = ayana_arena_alloc(ar, (size_t)plen);
      if (!pbuf) return -E_NOMEM;
      long cr = t->ops->copy_from_user(pbuf, (const void *)(uintptr_t)args[2], plen);
      if (cr < 0) { ayana_arena_free(ar, pbuf, (size_t)plen); return cr; }
    }
    kr_lock(kr);
    long rc = -E_NOKEY;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      struct ayana_key_entry *e = &kr->entries[i];
      if (e->in_use && e->serial == id) {
        if (e->revoked) { rc = -E_KEYREVOKED; break; }
        e->payload_len = (uint32_t)plen;
        if (plen > 0ULL) ayana_memcpy(e->payload, pbuf, (size_t)plen);
        rc = 0;
        break;
      }
    }
    kr_unlock(kr);
    if (pbuf) ayana_arena_free(ar, pbuf, (size_t)plen);
    return rc;
  }
  if (cmd == 11) {
    uint64_t buflen = (uint64_t)args[3];
    struct ayana_arena *ar = thread_arena(t, ctx);
    kr_lock(kr);
    long rc = -E_NOKEY;
    uint32_t plen = 0u;
    void *tmp = NULL;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      struct ayana_key_entry *e = &kr->entries[i];
      if (e->in_use && e->serial == id) {
        if (e->revoked) { rc = -E_KEYREVOKED; break; }
        plen = e->payload_len;
        rc = (long)plen;
        if (args[2] != 0 && buflen > 0ULL && plen > 0u && ar) {
          uint32_t cp = (buflen < (uint64_t)plen) ? (uint32_t)buflen : plen;
          tmp = ayana_arena_alloc(ar, cp);
          if (!tmp) { rc = -E_NOMEM; break; }
          ayana_memcpy(tmp, e->payload, cp);
        }
        break;
      }
    }
    kr_unlock(kr);
    if (tmp) {
      uint32_t cp = (buflen < (uint64_t)plen) ? (uint32_t)buflen : plen;
      long cr = t->ops->copy_to_user((void *)(uintptr_t)args[2], tmp, cp);
      ayana_arena_free(ar, tmp, cp);
      if (cr < 0) return cr;
    }
    return rc;
  }
  if (cmd == 6) {
    char dbuf[224];
    kr_lock(kr);
    long rc = -E_NOKEY;
    size_t dlen = 0u;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      struct ayana_key_entry *e = &kr->entries[i];
      if (e->in_use && e->serial == id) {
        if (e->revoked) { rc = -E_KEYREVOKED; break; }
        size_t pos = 0u;
        size_t tl = ayana_strlen(e->type);
        ayana_memcpy(dbuf + pos, e->type, tl); pos += tl;
        dbuf[pos++] = ';';
        pos += fmt_u32_dec(dbuf + pos, sizeof(dbuf) - pos - 1u, e->uid);
        dbuf[pos++] = ';';
        pos += fmt_u32_dec(dbuf + pos, sizeof(dbuf) - pos - 1u, e->gid);
        dbuf[pos++] = ';';
        pos += fmt_u32_hex(dbuf + pos, sizeof(dbuf) - pos - 1u, e->perm);
        dbuf[pos++] = ';';
        size_t dl = ayana_strlen(e->desc);
        if (pos + dl + 1u > sizeof(dbuf)) dl = sizeof(dbuf) - pos - 1u;
        ayana_memcpy(dbuf + pos, e->desc, dl); pos += dl;
        dbuf[pos++] = '\0';
        dlen = pos;
        rc = (long)dlen;
        break;
      }
    }
    kr_unlock(kr);
    if (rc > 0 && args[2] != 0 && (uint64_t)args[3] > 0ULL) {
      size_t cp = ((uint64_t)args[3] < dlen) ? (size_t)args[3] : dlen;
      long cr = t->ops->copy_to_user((void *)(uintptr_t)args[2], dbuf, cp);
      if (cr < 0) return cr;
    }
    return rc;
  }
  if (cmd == 3 || cmd == 21 || cmd == 9 || cmd == 8 || cmd == 4 || cmd == 5 || cmd == 15) {
    kr_lock(kr);
    long rc = -E_NOKEY;
    for (uint32_t i = 0; i < AYANA_KEYRING_MAX_KEYS; i++) {
      struct ayana_key_entry *e = &kr->entries[i];
      if (e->in_use && e->serial == id) {
        if (cmd == 3) e->revoked = 1u;
        else if (cmd == 21) e->in_use = 0u;
        else if (cmd == 9) e->keyring = 0;
        else if (cmd == 8) e->keyring = normalize_keyring_id((int32_t)args[2]);
        else if (cmd == 4) {
          if ((int32_t)args[2] >= 0) e->uid = (uint32_t)args[2];
          if ((int32_t)args[3] >= 0) e->gid = (uint32_t)args[3];
        } else if (cmd == 5) e->perm = (uint32_t)args[2];
        rc = 0;
        break;
      }
    }
    kr_unlock(kr);
    return rc;
  }
  return -E_OPNOTSUPP;
}

static __attribute__((noinline))
long handle_fanotify(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                     long nr, const long args[6]) {
  if (nr == NR_FANOTIFY_INIT) {
    uint32_t flags = (uint32_t)args[0];
    uint32_t event_f_flags = (uint32_t)args[1];
    uint32_t cls = flags & 0x0cu;
    if (cls != 0u) return -E_OPNOTSUPP;
    long in_flags = 0L;
    if (flags & 0x01u) in_flags |= 02000000L;
    if (flags & 0x02u) in_flags |= 04000L;
    long fd = t->ops->gate(NR_INOTIFY_INIT1, in_flags, 0, 0, 0, 0, 0);
    if (fd < 0) return fd;
    if (ctx && ayana_fd_check_new(&ctx->fd_policy, fd) < 0) {
      t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
      return -E_MFILE;
    }
    if (ctx) {
      struct ayana_fanotify_state *fs = ensure_fanotify(ctx);
      if (!fs) {
        t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
        return -E_NOMEM;
      }
      int slot = -1;
      spin_lock_u32(&fs->lock);
      for (uint32_t i = 0; i < AYANA_FAN_MAX_FDS; i++) {
        if (!fs->fds[i].in_use) { slot = (int)i; break; }
      }
      if (slot >= 0) {
        fs->fds[slot].in_use = 1u;
        fs->fds[slot].ffd = (int32_t)fd;
        fs->fds[slot].init_flags = flags;
        fs->fds[slot].event_f_flags = event_f_flags;
      }
      spin_unlock_u32(&fs->lock);
      if (slot < 0) {
        t->ops->gate(NR_CLOSE, fd, 0, 0, 0, 0, 0);
        return -E_MFILE;
      }
      ofd_record_new(ctx, fd);
      ayana_min_set_vfd_active(t);
    }
    return fd;
  }

  long ffd = (long)(int32_t)args[0];
  uint32_t flags = (uint32_t)args[1];
  uint64_t fmask = (uint64_t)args[2];
  long dirfd = (long)(int32_t)args[3];
  const char *upath = (const char *)(uintptr_t)args[4];
  if (ffd < 0 || (ctx && ayana_fd_is_reserved(&ctx->fd_policy, ffd))) return -E_BADF;
  uint32_t act = flags & 0x83u;
  if (act != 0x01u && act != 0x02u && act != 0x80u) return -E_INVAL;
  if (flags & (0x10u | 0x100u)) return -E_OPNOTSUPP;

  struct ayana_fanotify_state *fs = (ctx && ctx->fanotify) ? ctx->fanotify : NULL;
  if (!fs) return -E_INVAL;
  int fd_valid = 0;
  spin_lock_u32(&fs->lock);
  for (uint32_t i = 0; i < AYANA_FAN_MAX_FDS; i++) {
    if (fs->fds[i].in_use && fs->fds[i].ffd == (int32_t)ffd) { fd_valid = 1; break; }
  }
  spin_unlock_u32(&fs->lock);
  if (!fd_valid) return -E_INVAL;

  if (act == 0x80u /* FAN_MARK_FLUSH */) {
    int32_t wds[AYANA_FAN_MAX_WATCHES];
    uint32_t wcnt = 0u;
    spin_lock_u32(&fs->lock);
    for (uint32_t i = 0; i < AYANA_FAN_MAX_WATCHES; i++) {
      if (fs->watches[i].in_use && fs->watches[i].ffd == (int32_t)ffd) {
        wds[wcnt++] = fs->watches[i].wd;
        fs->watches[i].in_use = 0u;
      }
    }
    spin_unlock_u32(&fs->lock);
    for (uint32_t i = 0; i < wcnt; i++) {
      (void)t->ops->gate(NR_INOTIFY_RM_WATCH, ffd, (long)wds[i], 0, 0, 0, 0);
    }
    return 0;
  }

  uint32_t imask = 0u;
  if (fmask & 0x00000001ULL) imask |= 0x00000001u;
  if (fmask & 0x00000002ULL) imask |= 0x00000002u;
  if (fmask & 0x00000004ULL) imask |= 0x00000004u;
  if (fmask & 0x00000008ULL) imask |= 0x00000008u;
  if (fmask & 0x00000010ULL) imask |= 0x00000010u;
  if (fmask & 0x00000020ULL) imask |= 0x00000020u;
  if (fmask & 0x00000040ULL) imask |= 0x00000040u;
  if (fmask & 0x00000080ULL) imask |= 0x00000080u;
  if (fmask & 0x00000100ULL) imask |= 0x00000100u;
  if (fmask & 0x00000200ULL) imask |= 0x00000200u;
  if (fmask & 0x00000400ULL) imask |= 0x00000400u;
  if (fmask & 0x00000800ULL) imask |= 0x00000800u;
  if (imask == 0u) return -E_INVAL;

  struct ayana_arena *ar = thread_arena(t, ctx);
  if (!ar) return -E_NOMEM;
  struct ayana_mount_scratch *sc = (struct ayana_mount_scratch *)ayana_arena_alloc(ar, sizeof(*sc));
  if (!sc) return -E_NOMEM;

  const char *rpath = NULL;
  if (upath) {
    long pn = t->ops->copy_str_from_user(sc->tmp, upath, sizeof(sc->tmp));
    if (pn < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return pn; }
    if (ctx && ctx->mount.active_ns) {
      struct ayana_mount_match m;
      int rc = ayana_mount_resolve_at(&ctx->mount, dirfd, sc->tmp, sc, &m, t->ops->gate, &g_mnt_nrs);
      if (rc < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return rc; }
      (void)ayana_mount_refine_real(&ctx->mount, &m, (flags & 0x04u) ? 1 : 0, sc, t->ops->gate, &g_mnt_nrs);
      rpath = sc->real;
    } else {
      rpath = sc->tmp;
    }
  } else {
    if (dirfd < 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return -E_BADF; }
    char fdp[32];
    fmt_fd_proc_path(dirfd, fdp);
    long rl = t->ops->gate(NR_READLINKAT, AT_FDCWD_VAL, (long)(uintptr_t)fdp,
                           (long)(uintptr_t)sc->real, (long)(sizeof(sc->real) - 1u), 0, 0);
    if (rl <= 0) { ayana_arena_free(ar, sc, sizeof(*sc)); return (rl < 0) ? rl : -E_BADF; }
    sc->real[rl] = '\0';
    rpath = sc->real;
  }

  long res = 0;
  if (act == 0x01u /* FAN_MARK_ADD */) {
    long wd = t->ops->gate(NR_INOTIFY_ADD_WATCH, ffd, (long)(uintptr_t)rpath, (long)imask, 0, 0, 0);
    if (wd < 0) {
      res = wd;
    } else {
      size_t rl = ayana_strnlen(rpath, AYANA_MOUNT_RPATH_MAX - 1u);
      int wslot = -1;
      spin_lock_u32(&fs->lock);
      for (uint32_t i = 0; i < AYANA_FAN_MAX_WATCHES; i++) {
        if (fs->watches[i].in_use && fs->watches[i].ffd == (int32_t)ffd &&
            fs->watches[i].wd == (int32_t)wd) {
          wslot = (int)i;
          break;
        }
        if (!fs->watches[i].in_use && wslot < 0) wslot = (int)i;
      }
      if (wslot >= 0) {
        fs->watches[wslot].in_use = 1u;
        fs->watches[wslot].ffd = (int32_t)ffd;
        fs->watches[wslot].wd = (int32_t)wd;
        fs->watches[wslot].fmask = fmask;
        ayana_memcpy(fs->watches[wslot].real_path, rpath, rl);
        fs->watches[wslot].real_path[rl] = '\0';
      }
      spin_unlock_u32(&fs->lock);
      if (wslot < 0) {
        (void)t->ops->gate(NR_INOTIFY_RM_WATCH, ffd, wd, 0, 0, 0, 0);
        res = -E_NOMEM;
      }
    }
  } else { /* FAN_MARK_REMOVE (0x02) */
    int32_t rm_wd = -1;
    spin_lock_u32(&fs->lock);
    for (uint32_t i = 0; i < AYANA_FAN_MAX_WATCHES; i++) {
      if (fs->watches[i].in_use && fs->watches[i].ffd == (int32_t)ffd &&
          ayana_strcmp(fs->watches[i].real_path, rpath) == 0) {
        rm_wd = fs->watches[i].wd;
        fs->watches[i].in_use = 0u;
        break;
      }
    }
    spin_unlock_u32(&fs->lock);
    if (rm_wd < 0) {
      res = -E_NOENT;
    } else {
      long rmr = t->ops->gate(NR_INOTIFY_RM_WATCH, ffd, (long)rm_wd, 0, 0, 0, 0);
      res = (rmr < 0) ? rmr : 0;
    }
  }
  ayana_arena_free(ar, sc, sizeof(*sc));
  return res;
}

static __attribute__((noinline))
long handle_syslog(struct ayana_thread *t, struct ayana_min_ctx *ctx, const long args[6]) {
  static const char kbanner[] = "<6>[    0.000000] Ayana container runtime initialized\n";
  const uint32_t blen = (uint32_t)(sizeof(kbanner) - 1u);
  int type = (int)args[0];
  void *ubuf = (void *)(uintptr_t)args[1];
  int len = (int)args[2];
  if (type < 0 || type > 10) return -E_INVAL;
  if (type == 10 /* SYSLOG_ACTION_SIZE_BUFFER */) return 16384L;

  struct ayana_keeper_conn *kc =
      (t->keeper_conn && ((struct ayana_keeper_conn *)t->keeper_conn)->fd >= 0)
          ? (struct ayana_keeper_conn *)t->keeper_conn
          : NULL;

  if (type == 0 || type == 1 || type == 5 || type == 6 || type == 7 || type == 8) {
    if ((type == 5 || type == 6 || type == 7 || type == 8) &&
        ctx && !ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN)) {
      return -E_PERM;
    }
    if (type == 5 /* SYSLOG_ACTION_CLEAR */) {
      if (kc) {
        struct ayana_keeper_req req;
        struct ayana_keeper_rep rep;
        ayana_memset(&req, 0, sizeof(req));
        ayana_memset(&rep, 0, sizeof(rep));
        req.op = AYANA_KOP_KMSG_READ;
        req.flags = 1u; /* clear */
        struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
        if (ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, NULL, 0u, NULL, NULL,
                                     t->ops->gate, &mnrs) == 0 && ctx) {
          ctx->syslog_read_off = rep.val1;
          ctx->syslog_cleared = 1u;
        }
      } else if (ctx) {
        ctx->syslog_cleared = 1u;
        ctx->syslog_read_off = 0ULL;
      }
    }
    return 0;
  }

  if (type == 9 /* SYSLOG_ACTION_SIZE_UNREAD */) {
    uint64_t roff = ctx ? ctx->syslog_read_off : 0ULL;
    if (kc) {
      struct ayana_keeper_req req;
      struct ayana_keeper_rep rep;
      ayana_memset(&req, 0, sizeof(req));
      ayana_memset(&rep, 0, sizeof(rep));
      req.op = AYANA_KOP_KMSG_READ;
      req.arg0 = roff;
      req.arg1 = 0u;
      struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
      if (ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, NULL, 0u, NULL, NULL,
                                   t->ops->gate, &mnrs) == 0) {
        return (rep.val0 > rep.val1) ? (long)(rep.val0 - rep.val1) : 0L;
      }
    }
    if (ctx && ctx->syslog_cleared) return 0L;
    return ((uint64_t)blen > roff) ? (long)((uint64_t)blen - roff) : 0L;
  }

  /* SYSLOG_ACTION_READ (2), READ_ALL (3), READ_CLEAR (4) */
  if (type == 4 && ctx && !ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN)) {
    return -E_PERM;
  }
  if (len < 0) return -E_INVAL;
  if (len == 0) return 0;
  if (!ubuf) return -E_FAULT;

  uint32_t want = (uint32_t)len;
  if (want > AYANA_KEEPER_MAX_IO) want = AYANA_KEEPER_MAX_IO;
  uint64_t roff = (type == 2 && ctx) ? ctx->syslog_read_off : 0ULL;

  if (kc) {
    struct ayana_arena *ar = thread_arena(t, ctx);
    if (!ar) return -E_NOMEM;
    void *kbuf = ayana_arena_alloc(ar, want);
    if (!kbuf) return -E_NOMEM;
    struct ayana_keeper_req req;
    struct ayana_keeper_rep rep;
    ayana_memset(&req, 0, sizeof(req));
    ayana_memset(&rep, 0, sizeof(rep));
    req.op = AYANA_KOP_KMSG_READ;
    req.flags = (type == 4) ? 1u : 0u;
    req.arg0 = roff;
    req.arg1 = want;
    uint32_t got = 0u;
    struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
    long kr = ayana_keeper_conn_rpc_io(kc, &req, NULL, 0u, &rep, kbuf, want, &got, NULL,
                                       t->ops->gate, &mnrs);
    long out_rc = kr;
    if (kr == 0) {
      if (got > 0u) {
        long cr = t->ops->copy_to_user(ubuf, kbuf, got);
        out_rc = (cr < 0) ? cr : (long)got;
      } else {
        out_rc = 0;
      }
      if (out_rc >= 0 && ctx) {
        if (type == 2) ctx->syslog_read_off = rep.val1;
        else if (type == 4) { ctx->syslog_read_off = rep.val1; ctx->syslog_cleared = 1u; }
      }
    }
    ayana_arena_free(ar, kbuf, want);
    return out_rc;
  }

  /* Standalone fallback without keeper */
  if (ctx && ctx->syslog_cleared) return 0;
  if (roff >= (uint64_t)blen) return 0;
  uint32_t avail = blen - (uint32_t)roff;
  uint32_t cp = (want < avail) ? want : avail;
  long cr = t->ops->copy_to_user(ubuf, kbanner + (uint32_t)roff, cp);
  if (cr < 0) return cr;
  if (ctx) {
    if (type == 2) ctx->syslog_read_off = roff + (uint64_t)cp;
    else if (type == 4) { ctx->syslog_cleared = 1u; ctx->syslog_read_off = 0ULL; }
  }
  return (long)cp;
}

#define AYANA_FUTEX_WAITERS         0x80000000u
#define AYANA_FUTEX_OWNER_DIED      0x40000000u
#define AYANA_FUTEX_TID_MASK        0x3fffffffu
#define AYANA_ROBUST_LIST_LIMIT     2048u
#define AYANA_FUTEX_WAKE_OP         1L
#define AYANA_FUTEX_UNLOCK_PI_OP    7L
#define AYANA_FUTEX_PRIVATE_BIT     128L

struct ayana_robust_list_head {
  uint64_t next;
  int64_t  futex_offset;
  uint64_t list_op_pending;
};

static __attribute__((noinline))
void robust_handle_death(struct ayana_thread *t, uint64_t entry_addr,
                         int64_t futex_offset, int pi, long nr_futex) {
  if (!t || !t->ops || !t->ops->copy_from_user || !t->ops->copy_to_user || !t->ops->gate) {
    return;
  }
  uint64_t uaddr = ayana_strip_tag(entry_addr) + (uint64_t)futex_offset;
  if (uaddr == 0ULL || (uaddr & 3ULL) != 0ULL) return;
  if (t->window_size != 0ULL &&
      ayana_overlaps_window(uaddr, 4ULL, t->window_base, t->window_size)) {
    return;
  }
  uint32_t uval = 0u;
  if (t->ops->copy_from_user(&uval, (const void *)(uintptr_t)uaddr, sizeof(uval)) != 0) {
    return;
  }
  uint32_t owner = uval & AYANA_FUTEX_TID_MASK;
  uint32_t my_vtid = t->tid_virt ? t->tid_virt : t->tid_real;
  if (owner == 0u || (owner != my_vtid && owner != t->tid_real)) {
    return;
  }
  uint32_t nval = (uval & AYANA_FUTEX_WAITERS) | AYANA_FUTEX_OWNER_DIED;
  if (t->ops->copy_to_user((void *)(uintptr_t)uaddr, &nval, sizeof(nval)) != 0) {
    return;
  }
  if (pi) {
    long up = t->ops->gate(nr_futex, (long)uaddr,
                           AYANA_FUTEX_UNLOCK_PI_OP | AYANA_FUTEX_PRIVATE_BIT,
                           0, 0, 0, 0);
    if (up < 0) {
      (void)t->ops->gate(nr_futex, (long)uaddr, AYANA_FUTEX_UNLOCK_PI_OP, 0, 0, 0, 0);
    }
  }
  long w = t->ops->gate(nr_futex, (long)uaddr,
                        AYANA_FUTEX_WAKE_OP | AYANA_FUTEX_PRIVATE_BIT,
                        1L, 0, 0, 0);
  if (w <= 0) {
    (void)t->ops->gate(nr_futex, (long)uaddr, AYANA_FUTEX_WAKE_OP, 1L, 0, 0, 0);
  }
}

void ayana_robust_list_exit(struct ayana_thread *t, long nr_futex) {
  if (!t || !t->ops || !t->ops->copy_from_user || t->robust_list_head == 0ULL) {
    return;
  }
  uint64_t head_addr = ayana_strip_tag(t->robust_list_head);
  t->robust_list_head = 0ULL;
  t->robust_list_len = 0ULL;
  if (head_addr == 0ULL || (head_addr & 7ULL) != 0ULL) return;
  if (t->window_size != 0ULL &&
      ayana_overlaps_window(head_addr, sizeof(struct ayana_robust_list_head),
                            t->window_base, t->window_size)) {
    return;
  }

  struct ayana_robust_list_head head;
  if (t->ops->copy_from_user(&head, (const void *)(uintptr_t)head_addr, sizeof(head)) != 0) {
    return;
  }

  uint64_t pending_raw = head.list_op_pending;
  uint64_t pending_addr = ayana_strip_tag(pending_raw) & ~1ULL;
  int pending_pi = (int)(pending_raw & 1ULL);

  uint64_t entry_raw = head.next;
  for (uint32_t count = 0u; count < AYANA_ROBUST_LIST_LIMIT; count++) {
    uint64_t entry_addr = ayana_strip_tag(entry_raw) & ~1ULL;
    int pi = (int)(entry_raw & 1ULL);
    if (entry_addr == 0ULL || entry_addr == head_addr) break;
    if (t->window_size != 0ULL &&
        ayana_overlaps_window(entry_addr, sizeof(uint64_t),
                              t->window_base, t->window_size)) {
      break;
    }
    uint64_t next_raw = 0ULL;
    if (t->ops->copy_from_user(&next_raw, (const void *)(uintptr_t)entry_addr, sizeof(next_raw)) != 0) {
      break;
    }
    if (entry_addr != pending_addr) {
      robust_handle_death(t, entry_addr, head.futex_offset, pi, nr_futex);
    }
    if ((ayana_strip_tag(next_raw) & ~1ULL) == entry_addr) break; /* self-loop guard */
    entry_raw = next_raw;
  }

  if (pending_addr != 0ULL && pending_addr != head_addr) {
    robust_handle_death(t, pending_addr, head.futex_offset, pending_pi, nr_futex);
  }
}

#define AYANA_FUTEX_WAIT_OP         0L

/* Park thread cleanly at a stop boundary until AYANA_EXIT_STOP_BOUNDARY is
 * cleared on t->header->pending_exit_work (execution-model section 9).
 * Uses a bounded 10 ms futex wait on the low 32-bit word so FUTEX_WAKE wakes
 * immediately and cross-process process_vm_writev clears wake within <= 10 ms. */
__attribute__((noinline))
void ayana_min_wait_stop_boundary(struct ayana_thread *t) {
  if (!t || !t->header || !t->ops || !t->ops->gate) return;
  int counted = 0;
  for (;;) {
    uint64_t ss = __atomic_load_n(&t->header->stop_state, __ATOMIC_ACQUIRE);
    uint64_t work = __atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE);
    if (ss == 0ULL && (work & AYANA_EXIT_STOP_BOUNDARY) == 0ULL) break;
    if (!counted) {
      __atomic_fetch_add(&t->header->parked_threads, 1ULL, __ATOMIC_RELEASE);
      counted = 1;
    }
    struct ayana_timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 10000000LL; /* 10 ms */
    if (ss != 0ULL) {
      uint32_t cur_lo = (uint32_t)ss;
      (void)t->ops->gate(NR_FUTEX, (long)(uintptr_t)&t->header->stop_state,
                         AYANA_FUTEX_WAIT_OP, (long)cur_lo, (long)(uintptr_t)&ts, 0, 0);
    } else {
      uint32_t cur_lo = (uint32_t)work;
      (void)t->ops->gate(NR_FUTEX, (long)(uintptr_t)&t->header->pending_exit_work,
                         AYANA_FUTEX_WAIT_OP, (long)cur_lo, (long)(uintptr_t)&ts, 0, 0);
    }
  }
  if (counted) {
    __atomic_fetch_sub(&t->header->parked_threads, 1ULL, __ATOMIC_RELEASE);
  }
}

static __attribute__((noinline))
long handle_stoppable_nanosleep(struct ayana_thread *t, struct ayana_min_ctx *ctx,
                                long nr, const long args[6]) {
  /* Honor any pending stop boundary before sleeping, then never swallow a real
   * signal -EINTR: always copy `rem` out and return -EINTR to the guest. */
  if (t->header &&
      (__atomic_load_n(&t->header->stop_state, __ATOMIC_ACQUIRE) != 0ULL ||
       (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) & AYANA_EXIT_STOP_BOUNDARY) != 0ULL)) {
    ayana_min_wait_stop_boundary(t);
  }
  int clk_id = (nr == NR_CLOCK_NSLEEP) ? (int)args[0] : 1;
  int flags = (nr == NR_CLOCK_NSLEEP) ? (int)args[1] : 0;
  const void *ureq = (const void *)(uintptr_t)((nr == NR_CLOCK_NSLEEP) ? args[2] : args[0]);
  void *urem = (void *)(uintptr_t)((nr == NR_CLOCK_NSLEEP) ? args[3] : args[1]);

  if ((flags & 1) != 0) {
    return (nr == NR_CLOCK_NSLEEP && ctx)
               ? ayana_time_clock_nanosleep(t, &ctx->time_ns, clk_id, flags, ureq, urem, NR_CLOCK_NSLEEP)
               : t->ops->gate(nr, args[0], args[1], args[2], args[3], args[4], args[5]);
  }

  struct ayana_timespec req, rem;
  long cr = t->ops->copy_from_user(&req, ureq, sizeof(req));
  if (cr < 0) return cr;
  if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000LL) return -E_INVAL;

  rem.tv_sec = 0;
  rem.tv_nsec = 0;
  long r = (nr == NR_CLOCK_NSLEEP)
               ? ayana_sig_program_gate(t, NR_CLOCK_NSLEEP, clk_id, 0, (long)(uintptr_t)&req, (long)(uintptr_t)&rem, 0, 0)
               : ayana_sig_program_gate(t, NR_NANOSLEEP, (long)(uintptr_t)&req, (long)(uintptr_t)&rem, 0, 0, 0, 0);
  if (r == -E_INTR && urem) {
    (void)t->ops->copy_to_user(urem, &rem, sizeof(rem));
  }
  return r;
}

void ayana_min_exit_robust_list(struct ayana_thread *t) {
  ayana_robust_list_exit(t, NR_FUTEX);
}

long ayana_engine_syscall(struct ayana_thread *t, long nr, long args[6], unsigned long site) {
  (void)site;
  if (!t || !t->ops || !t->ops->gate) return -E_NOSYS;
  struct ayana_min_ctx *ctx = (struct ayana_min_ctx *)t->engine_ctx;

  const struct ayana_syscall_desc *d =
      (nr >= 0 && nr < (long)AYANA_MAX_SYSCALL_NR && ayana_syscalls_aarch64[nr].valid)
          ? &ayana_syscalls_aarch64[nr]
          : NULL;

  if (d && (d->flags & AYANA_SCF_BLOCK) && t->lock_depth != 0u) {
    if (ctx) ctx->lock_violation_count++;
    return -E_INVAL;
  }

  if (t->header && (t->cond_flags & AYANA_COND_STOPPABLE) != 0u &&
      (__atomic_load_n(&t->header->stop_state, __ATOMIC_ACQUIRE) != 0ULL ||
       (__atomic_load_n(&t->header->pending_exit_work, __ATOMIC_ACQUIRE) & AYANA_EXIT_STOP_BOUNDARY) != 0ULL)) {
    ayana_min_wait_stop_boundary(t);
  }

  if (d && (d->flags & AYANA_SCF_ENOSYS)) return -E_NOSYS;
  if (d && (d->flags & AYANA_SCF_DISK_MOD) && t->header &&
      __atomic_load_n(&t->header->cold_word, __ATOMIC_ACQUIRE) != 0ULL) {
    cold_note_disk(t, ctx, nr, args);
  }
  if (nr == NR_SET_ROBUST) {
    /* Linux 64-bit sizeof(struct robust_list_head) == 24 bytes. */
    if ((uint64_t)args[1] != 24ULL) return -E_INVAL;
    t->robust_list_head = (uint64_t)args[0];
    t->robust_list_len = (uint64_t)args[1];
    return 0;
  }
  if (nr == NR_EXIT || nr == NR_EXIT_GROUP) {
    ayana_min_exit_robust_list(t);
  }
  if (nr == NR_GET_ROBUST) {
    int32_t qpid = (int32_t)args[0];
    if (qpid < 0) return -E_INVAL;
    uint64_t rhead = 0ULL, rlen = 24ULL;
    if (qpid == 0 || (uint32_t)qpid == t->tid_virt || (uint32_t)qpid == t->pid_virt) {
      rhead = t->robust_list_head;
      rlen = 24ULL;
    } else {
      if (!ctx) return -E_SRCH;
      uint32_t rpid = ayana_pid_v2r(cur_pid(t, ctx), &ctx->shstate, (uint32_t)qpid);
      if (rpid == 0u) return -E_SRCH;
      if (!ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN)) return -E_PERM;
    }
    if (!args[1] || !args[2]) return -E_FAULT;
    long c1 = t->ops->copy_to_user((void *)(uintptr_t)args[1], &rhead, sizeof(rhead));
    if (c1 < 0) return c1;
    long c2 = t->ops->copy_to_user((void *)(uintptr_t)args[2], &rlen, sizeof(rlen));
    return (c2 < 0) ? c2 : 0;
  }

  /* P3 platform-emulated syscalls (execution-model section 11). */
  if (nr == NR_MBIND || nr == NR_GET_MEMPOLICY || nr == NR_SET_MEMPOLICY ||
      nr == NR_MIGRATE_PAGES || nr == NR_MOVE_PAGES || nr == NR_SET_MEMPOLICY_HOME) {
    return handle_mempolicy(t, ctx, nr, args);
  }
  if (nr == NR_KCMP) {
    return handle_kcmp(t, ctx, args);
  }
  if (nr == NR_ADD_KEY || nr == NR_REQUEST_KEY || nr == NR_KEYCTL) {
    return handle_keyring(t, ctx, nr, args);
  }
  if (nr == NR_FANOTIFY_INIT || nr == NR_FANOTIFY_MARK) {
    return handle_fanotify(t, ctx, nr, args);
  }
  if (nr == NR_SYSLOG) {
    return handle_syslog(t, ctx, args);
  }

  /* Fanotify read translation (inotify_event -> 24-byte fanotify_event_metadata). */
  if (ctx && ctx->fanotify && nr == NR_READ) {
    int fh = 0;
    long fr = handle_fanotify_read(t, ctx, args, &fh);
    if (fh) return fr;
  }

  /* Virtual descriptor I/O (4.9) when AYANA_COND_VFD is active. */
  if (ctx && (t->cond_flags & AYANA_COND_VFD) != 0u &&
      (nr == NR_READ || nr == NR_PREAD64 || nr == NR_WRITE || nr == NR_LSEEK ||
       nr == NR_READV || nr == NR_WRITEV || nr == NR_PWRITE64 || nr == NR_FTRUNCATE)) {
    int vh = 0;
    long vr = handle_vfd_io(t, ctx, nr, args, &vh);
    if (vh) return vr;
  }

  if (ctx && nr == NR_FSTATFS) {
    int fh = 0;
    long fr = handle_cgroup_fstatfs(t, ctx, args, &fh);
    if (fh) return fr;
  }

  if (ctx && nr == NR_PTRACE &&
      t->keeper_conn && ((struct ayana_keeper_conn *)t->keeper_conn)->fd >= 0) {
    return handle_ptrace(t, ctx, args);
  }
  if (nr == NR_PROCESS_VM_READV || nr == NR_PROCESS_VM_WRITEV) {
    return handle_process_vm_rw(t, ctx, nr, args);
  }
  if (ctx && nr == NR_WAIT4) {
    return handle_wait4(t, ctx, args);
  }
  if (ctx && nr == NR_WAITID) {
    return handle_waitid(t, ctx, args);
  }

  /* Continuity across execve / execveat (4.5, B10, B16). */
  if ((nr == NR_EXECVE || nr == NR_EXECVEAT) && ctx) {
    return handle_execve(t, ctx, nr, args);
  }

  /* User and PID namespace syscalls (3.2, 3.3). */
  if (ctx) {
    int handled = 0;
    long ur = handle_user_ns_syscalls(t, ctx, nr, args, &handled);
    if (handled) return ur;
    long pr = handle_pid_ns_syscalls(t, ctx, nr, args, &handled);
    if (handled) return pr;
  }

  /* Mount namespace operations & reverse path translations (3.1, 4.6). */
  if (ctx) {
    if (nr == NR_GETCWD) return handle_getcwd(t, ctx, args);
    if (nr == NR_READLINKAT) return handle_readlinkat(t, ctx, args);
    if (nr == NR_GETDENTS64) return handle_getdents64_procfd(t, ctx, args);
    if (nr == NR_MOUNT || nr == NR_UMOUNT2) return handle_mount_umount(t, ctx, nr, args);
    if (nr == NR_CHROOT) return handle_chroot(t, ctx, args);
    if (nr == NR_UNSHARE) return handle_unshare(t, ctx, (uint64_t)args[0]);
    if (nr == NR_FSTAT || nr == NR_FCHMOD || nr == NR_FCHOWN) {
      return handle_fd_meta(t, ctx, nr, args);
    }
  }

  /* Virtual UTS and Time namespaces (3.4) -- gated by real virtual capabilities. */
  if (nr == NR_UNAME) {
    return handle_uname(t, ctx, (void *)(uintptr_t)args[0]);
  }
  if (ctx) {
    if (nr == NR_SETHOSTNAME) {
      long hr = ayana_uts_sethostname(&ctx->uts, t, (const void *)(uintptr_t)args[0], args[1],
                                      ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN));
      if (hr == 0) push_uts_to_keeper(t, ctx, 0u, ctx->uts.nodename);
      return hr;
    }
    if (nr == NR_SETDOMAINNAME) {
      long dr = ayana_uts_setdomainname(&ctx->uts, t, (const void *)(uintptr_t)args[0], args[1],
                                        ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_ADMIN));
      if (dr == 0) push_uts_to_keeper(t, ctx, 1u, ctx->uts.domainname);
      return dr;
    }
    if (nr == NR_CLOCK_GETTIME) {
      return ayana_time_clock_gettime(t, &ctx->time_ns, (int)args[0],
                                      (void *)(uintptr_t)args[1], NR_CLOCK_GETTIME);
    }
    if (nr == NR_GETTIMEOFDAY) {
      return ayana_time_gettimeofday(t, &ctx->time_ns, (void *)(uintptr_t)args[0],
                                     (void *)(uintptr_t)args[1], NR_GETTIMEOFDAY);
    }
    if (nr == NR_CLOCK_SETTIME) {
      long sr = ayana_time_clock_settime(t, &ctx->time_ns, (int)args[0],
                                         (const void *)(uintptr_t)args[1],
                                         ayana_creds_has_cap(cur_creds(t, ctx), AYANA_CAP_SYS_TIME),
                                         NR_CLOCK_GETTIME);
      if (sr == 0) sync_time_cond_flag(t, ctx);
      return sr;
    }
    if ((t->cond_flags & AYANA_COND_STOPPABLE) != 0u &&
        (nr == NR_NANOSLEEP || nr == NR_CLOCK_NSLEEP)) {
      return handle_stoppable_nanosleep(t, ctx, nr, args);
    }
    if (nr == NR_CLOCK_NSLEEP) {
      return ayana_time_clock_nanosleep(t, &ctx->time_ns, (int)args[0], (int)args[1],
                                        (const void *)(uintptr_t)args[2],
                                        (void *)(uintptr_t)args[3], NR_CLOCK_NSLEEP);
    }
  }

  /* Virtual signal syscalls (4.4). */
  if (ctx && t->sig_state) {
    struct ayana_thread_sig_state *ts = (struct ayana_thread_sig_state *)t->sig_state;
    if (nr == NR_RT_SIGACTION) {
      return ayana_sig_rt_sigaction(t, &ctx->sig_table, (int)args[0],
                                    (const void *)(uintptr_t)args[1],
                                    (void *)(uintptr_t)args[2],
                                    (uint64_t)args[3],
                                    ctx->sig_trampoline_addr, NR_RT_SIGACTION);
    }
    if (nr == NR_RT_SIGTIMEDWAIT) return handle_sigtimedwait(t, args);
    if (nr == NR_RT_SIGSUSPEND) {
      return ayana_sig_rt_sigsuspend(t, ts, (const void *)(uintptr_t)args[0],
                                     (uint64_t)args[1], NR_RT_SIGSUSPEND);
    }
    if (nr == NR_RT_SIGPROCMASK) {
      return ayana_sig_rt_sigprocmask(t, ts, (int)args[0],
                                      (const void *)(uintptr_t)args[1],
                                      (void *)(uintptr_t)args[2],
                                      (uint64_t)args[3], NR_RT_SIGPROCMASK);
    }
    if (nr == NR_RT_SIGPENDING) {
      return ayana_sig_rt_sigpending(t, ts, (void *)(uintptr_t)args[0],
                                     (uint64_t)args[1], NR_RT_SIGPENDING);
    }
    if (nr == NR_SIGALTSTACK) {
      return ayana_sig_sigaltstack(t, ts, (const void *)(uintptr_t)args[0],
                                   (void *)(uintptr_t)args[1], t->user_sp);
    }
  }

  if (nr == NR_SECCOMP && ctx) return handle_seccomp_syscall(t, ctx, args);
  if (nr == NR_PRCTL && ctx) return handle_prctl(t, ctx, args);

  if (nr == NR_BRK && ctx) {
    uint64_t r = ayana_brk_set(&ctx->brk, (uint64_t)args[0], t->ops->gate, NR_MMAP, NR_MUNMAP);
    sync_public_state(t, ctx);
    return (long)r;
  }

  if ((nr == NR_GETRLIMIT || nr == NR_SETRLIMIT || nr == NR_PRLIMIT64) && ctx) {
    return handle_rlimit(t, ctx, nr, args);
  }

  if (t->window_size != 0u) {
    if (nr == NR_MMAP) {
      uint64_t fl = (uint64_t)args[3];
      if ((fl & (MAP_FIXED_BIT | MAP_FIXED_NOREPLACE_BIT)) != 0u &&
          ayana_overlaps_window((uint64_t)args[0], (uint64_t)args[1],
                                t->window_base, t->window_size)) {
        return -E_NOMEM;
      }
    } else if (nr == NR_MUNMAP || nr == NR_MPROTECT || nr == NR_MADVISE || nr == NR_PKEY_MPROTECT) {
      if (ayana_overlaps_window((uint64_t)args[0], (uint64_t)args[1],
                                t->window_base, t->window_size)) {
        return (nr == NR_MUNMAP) ? 0 : -E_NOMEM;
      }
    } else if (nr == NR_MREMAP) {
      if (ayana_overlaps_window((uint64_t)args[0], (uint64_t)args[1],
                                t->window_base, t->window_size)) {
        return -E_NOMEM;
      }
      if (((uint64_t)args[3] & MREMAP_FIXED_BIT) != 0u &&
          ayana_overlaps_window((uint64_t)args[4], (uint64_t)args[2],
                                t->window_base, t->window_size)) {
        return -E_NOMEM;
      }
    }
  }

  /* Protect active patched-syscall stub blocks from guest visibility (section 4.8),
   * and clear stale code-page/site entries when a library mapping is unmapped/replaced. */
  if (ctx && ctx->patch_table) {
    if (nr == NR_MPROTECT || nr == NR_MADVISE || nr == NR_PKEY_MPROTECT) {
      if (ayana_patch_overlaps_block(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1])) {
        return -E_NOMEM;
      }
      if (nr != NR_MADVISE) {
        if (ayana_patch_has_site_in_range(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1]) &&
            ctx->patch_restore_range) {
          if (ctx->patch_restore_range((uint64_t)args[0], (uint64_t)args[1]) < 0) {
            return -E_NOMEM;
          }
        }
        ayana_patch_untrack_range(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1]);
      }
    } else if (nr == NR_MUNMAP) {
      if (ayana_patch_overlaps_block(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1])) {
        return 0;
      }
      ayana_patch_untrack_range(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1]);
    } else if (nr == NR_MMAP) {
      uint64_t fl = (uint64_t)args[3];
      if ((fl & (MAP_FIXED_BIT | MAP_FIXED_NOREPLACE_BIT)) != 0u) {
        if (ayana_patch_overlaps_block(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1])) {
          ayana_patch_retire_range(ctx->patch_table, t->header, (uint64_t)args[0], (uint64_t)args[1]);
        } else {
          ayana_patch_untrack_range(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1]);
        }
      }
    } else if (nr == NR_MREMAP) {
      if (ayana_patch_overlaps_block(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1])) {
        return -E_NOMEM;
      }
      if (ayana_patch_has_site_in_range(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1])) {
        if (!ctx->patch_restore_range ||
            ctx->patch_restore_range((uint64_t)args[0], (uint64_t)args[1]) < 0) {
          return -E_NOMEM;
        }
      }
      ayana_patch_untrack_range(ctx->patch_table, (uint64_t)args[0], (uint64_t)args[1]);
      if (((uint64_t)args[3] & MREMAP_FIXED_BIT) != 0u) {
        if (ayana_patch_overlaps_block(ctx->patch_table, (uint64_t)args[4], (uint64_t)args[2])) {
          ayana_patch_retire_range(ctx->patch_table, t->header, (uint64_t)args[4], (uint64_t)args[2]);
        } else {
          ayana_patch_untrack_range(ctx->patch_table, (uint64_t)args[4], (uint64_t)args[2]);
        }
      }
    }
  }

  if (ctx) {
    if (nr == NR_CLOSE) {
      long cfd0 = (long)(int32_t)args[0];
      if (ayana_fd_is_reserved(&ctx->fd_policy, cfd0)) return -E_BADF;
      untrack_proc_fd_dir(ctx, (int)cfd0);
      untrack_root_dir(ctx, (int)cfd0);
      ofd_clear_fd(ctx, cfd0);
      fanotify_untrack_fd(ctx, (int32_t)cfd0);
    } else if (nr == NR_CLOSE_RANGE) {
      uint32_t clamped = 0u;
      int rc = ayana_fd_clamp_close_range(&ctx->fd_policy,
                                          (uint32_t)args[0], (uint32_t)args[1], &clamped);
      if (rc < 0) return rc;
      if (rc == 0) return 0;
      long cr = t->ops->gate(NR_CLOSE_RANGE, args[0], (long)clamped, args[2], 0, 0, 0);
      if (cr == 0 && ((uint32_t)args[2] & CLOSE_RANGE_CLOEXEC_BIT) == 0u) {
        fd_set_remove_range(&ctx->proc_fd_dirs, (uint32_t)args[0], clamped);
        fd_set_remove_range(&ctx->root_fd_dirs, (uint32_t)args[0], clamped);
        ofd_clear_range(ctx, (uint32_t)args[0], clamped);
        fanotify_untrack_range(ctx, (uint32_t)args[0], clamped);
      }
      return cr;
    } else if (nr == NR_DUP) {
      long fd0 = (long)(int32_t)args[0];
      if (ayana_fd_is_reserved(&ctx->fd_policy, fd0)) return -E_BADF;
      long nfd = t->ops->gate(NR_DUP, fd0, 0, 0, 0, 0, 0);
      if (nfd >= 0 && ayana_fd_check_new(&ctx->fd_policy, nfd) < 0) {
        t->ops->gate(NR_CLOSE, nfd, 0, 0, 0, 0, 0);
        return -E_MFILE;
      }
      if (nfd >= 0) {
        if (is_tracked_proc_fd_dir(ctx, (int)fd0) && track_proc_fd_dir(ctx, (int)nfd) < 0) {
          t->ops->gate(NR_CLOSE, nfd, 0, 0, 0, 0, 0);
          return -E_MFILE;
        }
        if (is_tracked_root_dir(ctx, (int)fd0) && track_root_dir(ctx, (int)nfd) < 0) {
          untrack_proc_fd_dir(ctx, (int)nfd);
          t->ops->gate(NR_CLOSE, nfd, 0, 0, 0, 0, 0);
          return -E_MFILE;
        }
        ofd_record_dup(ctx, fd0, nfd);
      }
      return nfd;
    } else if (nr == NR_DUP3) {
      long oldfd = (long)(int32_t)args[0];
      long newfd = (long)(int32_t)args[1];
      if (ayana_fd_is_reserved(&ctx->fd_policy, oldfd)) return -E_BADF;
      long dc = ayana_fd_check_dup_target(&ctx->fd_policy, newfd);
      if (dc < 0) return dc;
      int old_pfd = is_tracked_proc_fd_dir(ctx, (int)oldfd);
      int old_rt = is_tracked_root_dir(ctx, (int)oldfd);
      long dr = t->ops->gate(NR_DUP3, oldfd, newfd, args[2], 0, 0, 0);
      if (dr >= 0) {
        if (!old_pfd) untrack_proc_fd_dir(ctx, (int)newfd);
        else if (track_proc_fd_dir(ctx, (int)newfd) < 0) {
          t->ops->gate(NR_CLOSE, newfd, 0, 0, 0, 0, 0);
          return -E_MFILE;
        }
        if (!old_rt) untrack_root_dir(ctx, (int)newfd);
        else if (track_root_dir(ctx, (int)newfd) < 0) {
          untrack_proc_fd_dir(ctx, (int)newfd);
          t->ops->gate(NR_CLOSE, newfd, 0, 0, 0, 0, 0);
          return -E_MFILE;
        }
        ofd_record_dup(ctx, oldfd, newfd);
      }
      return dr;
    } else if (nr == NR_FCNTL) {
      long fd0 = (long)(int32_t)args[0];
      long cmd = (long)(int32_t)args[1];
      if (ayana_fd_is_reserved(&ctx->fd_policy, fd0)) return -E_BADF;
      if (cmd == F_DUPFD_CMD || cmd == F_DUPFD_CLOEXEC_CMD) {
        long min_fd = (long)(int32_t)args[2];
        long fc = ayana_fd_check_fcntl_dup_arg(&ctx->fd_policy, min_fd);
        if (fc < 0) return fc;
        long nfd = t->ops->gate(NR_FCNTL, fd0, cmd, min_fd, 0, 0, 0);
        if (nfd >= 0 && ayana_fd_check_new(&ctx->fd_policy, nfd) < 0) {
          t->ops->gate(NR_CLOSE, nfd, 0, 0, 0, 0, 0);
          return -E_MFILE;
        }
        if (nfd >= 0) {
          if (is_tracked_proc_fd_dir(ctx, (int)fd0) && track_proc_fd_dir(ctx, (int)nfd) < 0) {
            t->ops->gate(NR_CLOSE, nfd, 0, 0, 0, 0, 0);
            return -E_MFILE;
          }
          if (is_tracked_root_dir(ctx, (int)fd0) && track_root_dir(ctx, (int)nfd) < 0) {
            untrack_proc_fd_dir(ctx, (int)nfd);
            t->ops->gate(NR_CLOSE, nfd, 0, 0, 0, 0, 0);
            return -E_MFILE;
          }
          ofd_record_dup(ctx, fd0, nfd);
        }
        return nfd;
      }
      int fh = 0;
      long fr = handle_fcntl_pid_ops(t, ctx, fd0, cmd, args[2], &fh);
      if (fh) return fr;
    } else if (nr == NR_IOCTL) {
      return handle_ioctl_tty_pid(t, ctx, args);
    } else {
      int ph = 0;
      long pr = handle_pid_arg_syscalls(t, ctx, nr, args, &ph);
      if (ph) return pr;
    }
  }

  /* Container-wide port table translation (bind/connect/sendto/sendmsg/
   * getsockname/getpeername/recvfrom/recvmsg/accept/accept4, section 3.5). */
  if (ctx && (nr == NR_BIND || nr == NR_CONNECT || nr == NR_SENDTO ||
              nr == NR_SENDMSG || nr == NR_RECVMSG ||
              nr == NR_SENDMMSG || nr == NR_RECVMMSG ||
              nr == NR_GETSOCKNAME || nr == NR_GETPEERNAME || nr == NR_RECVFROM ||
              nr == NR_ACCEPT || nr == NR_ACCEPT4)) {
    int sh = 0;
    long sr = handle_socket_port_ops(t, ctx, nr, args, &sh);
    if (sh) return sr;
  }

  /* Table-driven path translation for all remaining path syscalls. */
  if (ctx && d && (d->path_arg[0] >= 0 || d->path_arg[1] >= 0)) {
    return handle_path_syscall(t, ctx, nr, d, args);
  }

  /* Never forward an unemulated platform-killed syscall to the Android kernel. */
  if (is_platform_blocked(t, nr)) return -E_NOSYS;

  long r = ayana_sig_program_gate(t, nr, args[0], args[1], args[2], args[3], args[4], args[5]);

  if (ctx && d && r >= 0) {
    if (d->fd_out_kind == AYANA_FDOUT_RET) {
      if (ayana_fd_check_new(&ctx->fd_policy, r) < 0) {
        t->ops->gate(NR_CLOSE, r, 0, 0, 0, 0, 0);
        return -E_MFILE;
      }
      ofd_record_new(ctx, r);
    } else if (d->fd_out_kind == AYANA_FDOUT_PAIR0 || d->fd_out_kind == AYANA_FDOUT_PAIR3) {
      int pair_arg = (d->fd_out_kind == AYANA_FDOUT_PAIR0) ? 0 : 3;
      int fds[2] = {-1, -1};
      if (t->ops->copy_from_user(fds, (const void *)(uintptr_t)args[pair_arg], sizeof(fds)) == 0) {
        if (ayana_fd_check_pair(&ctx->fd_policy, fds[0], fds[1]) < 0) {
          t->ops->gate(NR_CLOSE, fds[0], 0, 0, 0, 0, 0);
          t->ops->gate(NR_CLOSE, fds[1], 0, 0, 0, 0, 0);
          return -E_MFILE;
        }
        ofd_record_new(ctx, (long)fds[0]);
        ofd_record_new(ctx, (long)fds[1]);
      }
    } else if (d->fd_out_kind == AYANA_FDOUT_RECVMSG && nr == NR_RECVMSG && args[1] != 0L) {
      ofd_record_scm_rights(t, ctx, args[1]);
    }
  }
  return r;
}
