/*
 * Cold section of a container snapshot (.aysn version 2): everything a process
 * tree needs to come back after the whole app was killed (execution-model
 * section 9, "What is saved" and "Restore").
 *
 * File layout of a version 2 snapshot that carries the section:
 *
 *   header | version-1 shaped body | extra page and pipe payloads |
 *   metadata (records) | trailer
 *
 * The metadata is one contiguous run of { record header, payload, padding to
 * 8 bytes }. The trailer is the last thing in the file, so a file cut short
 * anywhere has no trailer and is never taken for a complete one.
 *
 * Fixed-width ABI: no pointers, no C `long`. Shared by the keeper (writer) and
 * the freestanding runtime (reader).
 */
#ifndef AYANA_COLD_H
#define AYANA_COLD_H

#include <stddef.h>
#include <stdint.h>
#include "ayana/abi.h"
#include "ayana/snapshot.h"

#define AYANA_COLD_TRAILER_MAGIC 0x544c4f43u /* "COLT" */
#define AYANA_COLD_VERSION       1u
#define AYANA_COLD_ARCH_AARCH64  183u
#define AYANA_COLD_ARCH_X86_64   62u         /* host tests of the save side */

#define AYANA_COLD_MAX_META      (256ULL * 1024ULL * 1024ULL)
#define AYANA_COLD_MAX_PATH      4096u
#define AYANA_COLD_VA_LIMIT      (1ULL << 48)
#define AYANA_COLD_MAX_PIPE      (1024u * 1024u)

struct ayana_cold_trailer {
  uint32_t magic;
  uint32_t version;
  uint64_t meta_off;
  uint64_t meta_len;
  uint64_t rec_count;
  uint64_t meta_hash;
};

/* Record types. Order inside the metadata: one CONTAINER, then for every
 * process one PROC followed by its own records, then PIPE and TTY records,
 * then one END. */
enum ayana_cold_rec_type {
  AYANA_COLD_R_CONTAINER = 1,
  AYANA_COLD_R_PROC      = 2,
  AYANA_COLD_R_CRED      = 3,
  AYANA_COLD_R_SIG       = 4,
  AYANA_COLD_R_THREAD    = 5,
  AYANA_COLD_R_REGSET    = 6,
  AYANA_COLD_R_VMA       = 7,
  AYANA_COLD_R_FD        = 8,
  AYANA_COLD_R_PAGES     = 9,
  AYANA_COLD_R_STR       = 10,
  AYANA_COLD_R_PIPE      = 11,
  AYANA_COLD_R_TTY       = 12,
  AYANA_COLD_R_END       = 13,
};

struct ayana_cold_rec {
  uint32_t type;
  uint32_t sub;  /* STR: which string; REGSET: note type; otherwise 0 */
  uint64_t len;  /* payload bytes, without the padding */
};

/* Why a process cannot be resumed. Fixed numbers: they are stored in files. */
enum ayana_cold_reason {
  AYANA_COLD_OK            = 0,
  AYANA_COLD_X_DISABLED    = 1,  /* snapshots are off for this container */
  AYANA_COLD_X_CALLER      = 2,  /* the process that asked for the snapshot */
  AYANA_COLD_X_RUNNING     = 3,  /* could not be stopped */
  AYANA_COLD_X_RUNTIME     = 4,  /* no or foreign runtime state */
  AYANA_COLD_X_THREADS     = 5,  /* more than one thread */
  AYANA_COLD_X_IN_RUNTIME  = 6,  /* thread caught in the middle of a call */
  AYANA_COLD_X_REGS        = 7,  /* registers could not be read */
  AYANA_COLD_X_PAC         = 8,  /* pointer-authentication keys are on */
  AYANA_COLD_X_SVE         = 9,  /* live SVE/SME state */
  AYANA_COLD_X_SIGNAL      = 10, /* signal pending or being delivered */
  AYANA_COLD_X_TRACED      = 11,
  AYANA_COLD_X_VFORK       = 12,
  AYANA_COLD_X_SECCOMP     = 13,
  AYANA_COLD_X_FEATURE     = 14, /* kernel state that cannot be read back */
  AYANA_COLD_X_MOUNTS      = 15,
  AYANA_COLD_X_VMA_SHARED  = 16,
  AYANA_COLD_X_VMA_DELETED = 17,
  AYANA_COLD_X_VMA_FOREIGN = 18, /* maps a file outside the container root */
  AYANA_COLD_X_VMA_FLAGS   = 19,
  AYANA_COLD_X_MAPS        = 20, /* mappings or page map unreadable */
  AYANA_COLD_X_PAGES       = 21, /* a page could not be read */
  AYANA_COLD_X_FD_SOCKET   = 22,
  AYANA_COLD_X_FD_ANON     = 23, /* epoll, eventfd, timerfd, pidfd, ... */
  AYANA_COLD_X_FD_DELETED  = 24,
  AYANA_COLD_X_FD_FOREIGN  = 25,
  AYANA_COLD_X_FD_PIPE     = 26, /* the other end is outside the container */
  AYANA_COLD_X_FD_SHARING  = 27, /* cannot tell shared from separate opens */
  AYANA_COLD_X_FD_LOCK     = 28,
  AYANA_COLD_X_FD_DEVICE   = 29,
  AYANA_COLD_X_FD_TTY      = 30, /* a terminal other than the session's own */
  AYANA_COLD_X_FD_READ     = 31, /* descriptor table unreadable */
  AYANA_COLD_X_CWD         = 32,
  AYANA_COLD_X_SESSION     = 33, /* session or group cannot be rebuilt */
  AYANA_COLD_X_TOO_BIG     = 34,
  AYANA_COLD_X_FS          = 35, /* fsuid/fsgid/umask/limits unreadable */
  /* Found only when restoring. */
  AYANA_COLD_X_DISK        = 40, /* it changed the disk after the snapshot */
  AYANA_COLD_X_FILE        = 41, /* a file it holds is not the saved one */
  AYANA_COLD_X_PARENT      = 42, /* its parent does not come back */
  AYANA_COLD_X_ALIVE       = 43, /* the saved process still runs */
  AYANA_COLD_X_LIMITS      = 44, /* more descriptors than this system allows */
};

/* Why a whole snapshot cannot be used for a cold restore. */
enum ayana_cold_refusal {
  AYANA_COLD_REF_NONE        = 0,
  AYANA_COLD_REF_V1          = 1,
  AYANA_COLD_REF_INCREMENTAL = 2,
  AYANA_COLD_REF_INCONSISTENT = 3,
  AYANA_COLD_REF_NO_SECTION  = 4,
  AYANA_COLD_REF_CORRUPT     = 5,
  AYANA_COLD_REF_ARCH        = 6,
  AYANA_COLD_REF_REBOOT      = 7,
  AYANA_COLD_REF_KERNEL      = 8,  /* another vDSO */
  AYANA_COLD_REF_NO_ROOT     = 9,  /* the requested process is not in it */
  AYANA_COLD_REF_ROOT        = 10, /* the root process cannot be resumed */
  AYANA_COLD_REF_TTY         = 11, /* needs a terminal, started without one */
  AYANA_COLD_REF_MISSING     = 12,
  AYANA_COLD_REF_SYSTEM      = 13, /* a system call of the restore failed */
  AYANA_COLD_REF_RUNTIME     = 14, /* made by another build of the runtime */
  AYANA_COLD_REF_OLD         = 15, /* a newer one was taken since */
  AYANA_COLD_REF_DISABLED    = 16,
  AYANA_COLD_REF_LIMITS      = 17,
  AYANA_COLD_REF_PAC         = 18,
  AYANA_COLD_REF_BUSY        = 19, /* a session with its numbers is running */
};

struct ayana_cold_container {
  uint32_t arch;
  uint32_t page_size;
  uint32_t proc_count;
  uint32_t pad0;
  uint64_t boottime_ns;
  uint64_t vdso_hash;
  uint64_t runtime_hash;  /* code of the runtime that made the frames in memory */
  char     boot_id[40];
};

#define AYANA_COLD_PF_ZOMBIE  (1u << 0) /* exited, not yet reaped */
#define AYANA_COLD_PF_CALLER  (1u << 1)
#define AYANA_COLD_PF_CTTY    (1u << 2) /* has the outside terminal as its own */
#define AYANA_COLD_PF_STOPPED (1u << 3) /* job-control stop, stays stopped */
#define AYANA_COLD_PF_SIGCHLD (1u << 4) /* a SIGCHLD was waiting for it */

#define AYANA_COLD_NLIMITS    16u

struct ayana_cold_proc {
  uint32_t vpid;
  uint32_t rpid;          /* real number at the snapshot (key for groups) */
  uint32_t ppid_virt;     /* its parent in the tree */
  uint32_t seen_ppid;     /* what getppid() told it */
  uint32_t pgid_virt;     /* as the process itself saw them */
  uint32_t sid_virt;
  uint32_t row_uid;       /* as the shared process table showed them */
  uint32_t row_gid;
  uint32_t row_pgid;
  uint32_t row_sid;
  uint32_t kpgid;         /* real group and session numbers in the kernel */
  uint32_t ksid;
  uint32_t ktpgid;        /* real foreground group of its terminal, or 0 */
  uint32_t flags;
  uint32_t reason;        /* enum ayana_cold_reason */
  uint32_t reason_detail;
  int32_t  exit_status;   /* wait status of a zombie */
  uint32_t pad0;
  uint64_t start_time;
  uint32_t umask;
  int32_t  nice;
  uint32_t no_new_privs;
  uint32_t dumpable;
  uint32_t generation;
  uint32_t vma_count;
  uint32_t fd_count;
  uint32_t thread_count;
  uint64_t page_count;
  uint64_t brk_base;
  uint64_t brk_cur;
  uint64_t brk_mapped_end;
  uint64_t nofile_cur;
  uint64_t nofile_max;
  int64_t  time_mono_off_ns;
  int64_t  time_boot_off_ns;
  int64_t  time_real_off_ns;
  uint64_t rlim_cur[AYANA_COLD_NLIMITS];
  uint64_t rlim_max[AYANA_COLD_NLIMITS];
  char     comm[16];
  char     nodename[68];
  char     domainname[68];
};

struct ayana_cold_cred {
  uint32_t ruid, euid, suid, fsuid;
  uint32_t rgid, egid, sgid, fsgid;
  uint32_t ngroups;
  uint32_t keep_caps;
  uint32_t groups[32];
  uint64_t cap_eff;
  uint64_t cap_prm;
  uint64_t cap_inh;
  uint64_t cap_bnd;
  uint64_t cap_amb;
};

struct ayana_cold_sigact {
  uint64_t handler;
  uint64_t flags;
  uint64_t restorer;
  uint64_t mask;
};

struct ayana_cold_sig {
  struct ayana_cold_sigact act[64];
};

/* Where the saved registers come from. */
#define AYANA_COLD_T_USER    1u /* running program code */
#define AYANA_COLD_T_RESTART 2u /* about to perform a syscall at its site */
#define AYANA_COLD_T_DONE    3u /* a syscall finished, result in x0 */

struct ayana_cold_thread {
  uint32_t tid_virt;
  uint32_t tid_real;
  uint32_t state;
  int32_t  nr;            /* syscall of T_RESTART / T_DONE */
  uint64_t sig_mask;
  uint64_t alt_sp;
  uint64_t alt_size;
  uint32_t alt_flags;
  uint32_t pad0;
  uint64_t robust_head;
  uint64_t robust_len;
};

/* REGSET payloads (record field `sub` = note type). */
#define AYANA_COLD_NT_PRSTATUS 1u      /* x0..x30, sp, pc, pstate */
#define AYANA_COLD_NT_PRFPREG  2u      /* v0..v31, fpsr, fpcr */
#define AYANA_COLD_NT_ARM_TLS  0x401u
#define AYANA_COLD_GPR_COUNT   34u
#define AYANA_COLD_FPSIMD_LEN  528u

#define AYANA_COLD_VK_ANON   1u
#define AYANA_COLD_VK_FILE   2u
#define AYANA_COLD_VK_VDSO   3u /* vDSO code and its data pages */

#define AYANA_COLD_VF_GROWSDOWN  (1u << 0)
#define AYANA_COLD_VF_NORESERVE  (1u << 1)
#define AYANA_COLD_VF_DONTFORK   (1u << 2)
#define AYANA_COLD_VF_WIPEFORK   (1u << 3)
#define AYANA_COLD_VF_DONTDUMP   (1u << 4)
#define AYANA_COLD_VF_HUGEPAGE   (1u << 5)
#define AYANA_COLD_VF_NOHUGEPAGE (1u << 6)
#define AYANA_COLD_VF_SHARED     (1u << 7) /* read-only MAP_SHARED of a file */

#define AYANA_COLD_PROT_BTI      0x10u

/* Followed by path_len bytes of the virtual path (no terminator). */
struct ayana_cold_vma {
  uint64_t start;
  uint64_t end;
  uint64_t offset;
  uint32_t prot;
  uint32_t kind;
  uint32_t flags;
  uint32_t path_len;
  uint64_t dev;
  uint64_t ino;
  uint64_t size;
  uint64_t ctime_sec;
  uint32_t ctime_nsec;
  uint32_t pad0;
};

#define AYANA_COLD_FK_FILE   1u /* regular file or directory of the root */
#define AYANA_COLD_FK_DEVICE 2u /* /dev/null and the like, by path */
#define AYANA_COLD_FK_TTY    3u /* the terminal the tree was started on */
#define AYANA_COLD_FK_PIPE_R 4u
#define AYANA_COLD_FK_PIPE_W 5u
#define AYANA_COLD_FK_PIPE_RW 6u

/* Followed by path_len bytes of the virtual path. Descriptors with the same
 * ofd number share one open file (position and status flags). */
struct ayana_cold_fd {
  int32_t  fd;
  uint32_t kind;
  uint32_t oflags;        /* fcntl(F_GETFL) value, arm64 numbers */
  uint32_t cloexec;
  uint32_t ofd;           /* 1-based, unique in the file */
  uint32_t path_len;
  uint64_t pos;
  uint64_t dev;
  uint64_t ino;           /* pipes: the pipe's number, key of its PIPE record */
  uint64_t size;
  uint64_t ctime_sec;
  uint32_t ctime_nsec;
  uint32_t mode;
};

struct ayana_cold_page {
  uint64_t vaddr;
  uint64_t file_off;      /* payload position in the snapshot file */
  uint64_t hash64;
  uint32_t stored_len;
  uint32_t kind;          /* AYANA_PAGE_RAW or AYANA_PAGE_RLE */
};

#define AYANA_COLD_S_CWD    1u
#define AYANA_COLD_S_EXE    2u
#define AYANA_COLD_S_CHROOT 3u

struct ayana_cold_pipe {
  uint64_t ino;
  uint64_t file_off;
  uint64_t hash64;
  uint32_t data_len;
  uint32_t capacity;
};

struct ayana_cold_tty {
  uint8_t  termios[60];   /* TCGETS as the kernel gave it */
  uint32_t termios_len;
  uint32_t root_vpid;     /* the tree that has this terminal */
  uint32_t pad0;
};

struct ayana_cold_end {
  uint32_t proc_count;
  uint32_t complete;      /* 1: every process listed was saved to the end */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ayana_cold_trailer) == 40, "cold trailer size");
_Static_assert(sizeof(struct ayana_cold_rec) == 16, "cold record header size");
_Static_assert(sizeof(struct ayana_cold_container) == 80, "cold container size");
_Static_assert(sizeof(struct ayana_cold_proc) == 592, "cold proc size");
_Static_assert(sizeof(struct ayana_cold_cred) == 208, "cold cred size");
_Static_assert(sizeof(struct ayana_cold_sig) == 2048, "cold sig size");
_Static_assert(sizeof(struct ayana_cold_thread) == 64, "cold thread size");
_Static_assert(sizeof(struct ayana_cold_vma) == 80, "cold vma size");
_Static_assert(sizeof(struct ayana_cold_fd) == 72, "cold fd size");
_Static_assert(sizeof(struct ayana_cold_page) == 32, "cold page size");
_Static_assert(sizeof(struct ayana_cold_pipe) == 32, "cold pipe size");
_Static_assert(sizeof(struct ayana_cold_tty) == 72, "cold tty size");
#endif

const char *ayana_cold_reason_str(uint32_t reason);
const char *ayana_cold_refusal_str(uint32_t refusal);

/* 1 if the header alone already rules a cold restore out, with the reason. */
uint32_t ayana_cold_header_refusal(const struct ayana_snap_header *h);

/* The devices that may be opened again by name. */
int ayana_cold_plain_device(const char *path);

/* Trailer bounds against the real file size (all arithmetic overflow-safe). */
int ayana_cold_check_trailer(const struct ayana_cold_trailer *t, uint64_t file_size);

/* Iterate records: returns 1 and advances *off, 0 at the end, -EIO if broken. */
int ayana_cold_next(const uint8_t *meta, uint64_t len, uint64_t *off,
                    struct ayana_cold_rec *rec, const uint8_t **payload);

uint64_t ayana_cold_hash(const void *data, uint64_t len);

/* Full structural check of the metadata; nothing else may be read before it
 * passed. data_end is the first byte after the payload area of the file. */
int ayana_cold_validate(const uint8_t *meta, uint64_t len, uint64_t rec_count,
                        uint32_t page_size, uint64_t data_end);

/* ---- Restore plan ------------------------------------------------------- */

#define AYANA_COLD_A_RESUME 1u
#define AYANA_COLD_A_ZOMBIE 2u /* give its exit status back to the parent */
#define AYANA_COLD_A_END    3u /* parent sees it end */
#define AYANA_COLD_A_SKIP   4u /* belongs to another tree, or its parent ended */

#define AYANA_COLD_NOBODY   0xffffffffu

struct ayana_cold_plan_proc {
  const struct ayana_cold_proc *p;
  uint64_t rec_off;       /* first record after PROC */
  uint64_t rec_end;
  uint32_t parent;        /* index, or AYANA_COLD_NOBODY for the root */
  uint32_t action;
  uint32_t reason;
  uint32_t group;         /* index of the process that leads its group */
  uint32_t early;         /* forked before the parent makes its own session */
  uint32_t new_session;
  uint32_t make_group;    /* starts the stand-in for a leader that is gone */
  uint32_t group_maker;   /* index of the process with make_group, or NOBODY */
  uint32_t real_pid;      /* filled while restoring */
};

struct ayana_cold_plan {
  struct ayana_cold_plan_proc *procs;
  uint32_t cap;
  uint32_t count;
  uint32_t root;
  uint32_t resumed;
  uint32_t max_fd;
  uint32_t max_ofd;
  uint32_t needs_tty;
  const struct ayana_cold_container *cont;
};

/* Collect processes of validated metadata and decide each one's fate for the
 * tree under root_vpid. Verdicts found outside (changed files, disk markers)
 * are entered with ayana_cold_plan_deny() before ayana_cold_plan_finish(). */
int  ayana_cold_plan_init(struct ayana_cold_plan *pl, struct ayana_cold_plan_proc *arr,
                          uint32_t cap, const uint8_t *meta, uint64_t len,
                          uint32_t root_vpid);
void ayana_cold_plan_deny(struct ayana_cold_plan *pl, uint32_t idx, uint32_t reason);
uint32_t ayana_cold_plan_finish(struct ayana_cold_plan *pl, const uint8_t *meta);

/* What to call a process in a message: its program, or its short name. off is
 * where the records after its PROC record begin. Printable ASCII only. */
void ayana_cold_proc_name(const uint8_t *meta, uint64_t len, uint64_t off,
                          const struct ayana_cold_proc *p, char *out, uint32_t cap);

/* 1 if any saved mapping touches [lo, hi). Only on validated metadata. */
int ayana_cold_maps_into(const uint8_t *meta, uint64_t len, uint64_t lo, uint64_t hi);

/* Same file as at the snapshot? strict adds size and ctime. */
int ayana_cold_same_file(uint64_t dev, uint64_t ino, uint64_t size,
                         uint64_t ctime_sec, uint32_t ctime_nsec,
                         uint64_t s_dev, uint64_t s_ino, uint64_t s_size,
                         uint64_t s_ctime_sec, uint32_t s_ctime_nsec, int strict);

/* ---- What a running process shows the keeper ---------------------------- */

/* Per-thread capture record, written by the runtime on every entry, inside the
 * slot's metadata page (after struct ayana_thread_slot). It says where the
 * program's registers lie while the thread is inside the runtime. */
#define AYANA_COLD_PH_ENTERED    1u /* nothing done yet for this syscall */
#define AYANA_COLD_PH_PERFORMING 2u
#define AYANA_COLD_PH_DONE       3u /* result known, nothing left to do */

#define AYANA_COLD_FROM_TRAP 1u /* frame = kernel ucontext of the SIGSYS trap */
#define AYANA_COLD_FROM_STUB 2u /* frame = register block of the entry stub */

struct ayana_cold_capture {
  uint32_t phase;
  uint32_t from;
  uint64_t frame;
  int64_t  nr;
  int64_t  ret;
  uint32_t in_signal;     /* the runtime's signal trampoline is on the stack */
  uint32_t pad0;
};

/* The record's place: slot metadata address + this. */
#define AYANA_COLD_CAPTURE_OFF 0x3000u

/* Kernel state of the process that cannot be read back from outside
 * (header->cold_block). Timers die with fork, all but interval timers and the
 * process attributes die with exec. */
#define AYANA_COLD_BLK_ITIMER  (1ULL << 0) /* one bit each for REAL, VIRTUAL, PROF */
#define AYANA_COLD_BLK_ITIMERS (7ULL << 0)
#define AYANA_COLD_BLK_TIMER   (1ULL << 3)
#define AYANA_COLD_BLK_AIO     (1ULL << 4)
#define AYANA_COLD_BLK_MEMBAR  (1ULL << 5)
#define AYANA_COLD_BLK_PRCTL   (1ULL << 6)
#define AYANA_COLD_BLK_PERSONA (1ULL << 7)
#define AYANA_COLD_BLK_OVER_FORK (AYANA_COLD_BLK_PRCTL | AYANA_COLD_BLK_PERSONA)
#define AYANA_COLD_BLK_OVER_EXEC (AYANA_COLD_BLK_OVER_FORK | AYANA_COLD_BLK_ITIMERS)

/* Names inside /.ayana/snapshots. */
#define AYANA_COLD_ENABLED_NAME  "enabled"
#define AYANA_COLD_CURRENT_NAME  "current" /* the only generation to resume from: a
                                            * process records its changes for one
                                            * snapshot, the last */
#define AYANA_COLD_CHANGED_PREFIX "changed_" /* changed_<gen>_<vpid> */

static inline struct ayana_cold_capture *ayana_cold_capture_of(void *slot) {
  return (struct ayana_cold_capture *)(void *)((uint8_t *)slot + AYANA_COLD_CAPTURE_OFF);
}

/* Published through ayana_header_page.cold_src: where the runtime keeps what
 * the keeper copies. Sizes let the keeper refuse another build's layout. */
#define AYANA_COLD_SRC_MAGIC 0x53434f4cu
struct ayana_cold_src {
  uint32_t magic;
  uint32_t size;
  uint32_t enabled;       /* container uses snapshots */
  uint32_t keys_off;      /* pointer-authentication keys are off */
  uint64_t gate_svc;      /* the gate's svc instruction, */
  uint64_t wait_svc;      /* and that of the gate for calls a signal can cancel */
  uint64_t stack_pool;
  uint64_t patch_table;   uint64_t patch_table_size;
  uint64_t creds;         uint64_t creds_size;
  uint64_t sig_table;     uint64_t sig_table_size;
  uint64_t brk;           uint64_t brk_size;
  uint64_t uts;           uint64_t uts_size;
  uint64_t time_ns;       uint64_t time_ns_size;
  uint64_t pid_ns;        uint64_t pid_ns_size;
  uint64_t mount;         uint64_t mount_size;
  uint64_t fd_policy;     uint64_t fd_policy_size;
  uint64_t vexec_path;
  uint64_t slot_size;
  uint64_t nnp_addr;      /* u32 virt_no_new_privs */
  uint64_t dumpable_addr; /* u32 virt_dumpable */
  uint64_t generation_addr;
  uint64_t keyrings_addr; /* u64, non-zero: has virtual keyrings */
  uint64_t fanotify_addr; /* u64, non-zero: has a fanotify group */
  uint64_t text_start;    /* code of the runtime image */
  uint64_t text_end;
  uint64_t image_end;     /* its variables reach a little beyond the window */
};

/* The largest part of the runtime image that may lie above the window. */
#define AYANA_COLD_IMAGE_TAIL_MAX (16ULL * 1024ULL * 1024ULL)

struct ayana_cold_live {
  uint64_t pc;
  uint64_t sp;
  uint64_t x8;
  uint32_t in_runtime;
  uint32_t pad0;
  uint64_t gate_svc;
  uint64_t wait_svc;
  uint64_t win_base;
  uint64_t win_size;
  struct ayana_cold_capture cap;
};

/* Decide what may be saved for a stopped thread: AYANA_COLD_T_USER / _RESTART /
 * _DONE, or 0 when it is in the middle of runtime work and must go on first. */
uint32_t ayana_cold_classify(const struct ayana_cold_live *l, int in_stub_block);

/* 1 if the runtime does nothing with an effect before the first gate call of
 * this syscall, so that starting it again from its site is the same. */
int ayana_cold_restartable(int64_t nr);

/* Program registers out of the entry stub's register block and its 160-byte
 * stub frame (both already copied): fills x0..x30, sp, pc, pstate. */
#define AYANA_COLD_STUB_REGS   30u              /* u64 in the trampoline frame */
#define AYANA_COLD_STUB_FRAME  (AYANA_COLD_STUB_REGS * 8u)
void ayana_cold_regs_from_stub(const uint64_t frame[AYANA_COLD_STUB_REGS],
                               uint64_t stub_x16, uint64_t stub_x17,
                               uint64_t stub_x30, uint64_t frame_addr,
                               uint64_t site, uint64_t out[AYANA_COLD_GPR_COUNT]);

/* Turn captured registers into "about to perform nr at its site" or "nr
 * returned ret". pc on entry is the address after the svc. */
void ayana_cold_regs_finish(uint64_t gpr[AYANA_COLD_GPR_COUNT], uint32_t state,
                            int64_t ret);

#endif /* AYANA_COLD_H */
