/*
 * Ayana native keeper daemon implementation (2.2, 3.6, 4.5, 4.9).
 * Portable across Linux glibc (x86_64/aarch64) and Android Bionic API 29+.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <sys/utsname.h>
#include <sys/xattr.h>
#include "ayana/ns_user.h"

#include "ayana/keeper_ipc.h"
#include "ayana/ns_uts_time.h"
#include "ayana/mount.h"
#include "ayana/uaccess.h"
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include "ayana/shared_state.h"
#include "ayana/snapshot.h"
#include "ayana/stacks.h"
#include "keeper.h"
#include "cgroup_srv.h"
#include "mounts.h"
#include "userns.h"
#include "net.h"
#include "proc_text.h"
#include "hold.h"
#include "cold_save.h"

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef SO_COOKIE
#define SO_COOKIE 57
#endif
#ifndef PTRACE_CONT
#define PTRACE_CONT 7
#endif
#ifndef PTRACE_DETACH
#define PTRACE_DETACH 17
#endif
#ifndef PTRACE_SEIZE
#define PTRACE_SEIZE 0x4206
#endif
#ifndef PTRACE_O_TRACEFORK
#define PTRACE_O_TRACEFORK 0x00000002
#endif
#ifndef PTRACE_O_TRACEVFORK
#define PTRACE_O_TRACEVFORK 0x00000004
#endif
#ifndef PTRACE_O_TRACECLONE
#define PTRACE_O_TRACECLONE 0x00000008
#endif
#ifndef PTRACE_O_TRACEEXIT
#define PTRACE_O_TRACEEXIT 0x00000040
#endif
#ifndef PTRACE_PEEKTEXT
#define PTRACE_PEEKTEXT 1
#endif
#ifndef PTRACE_PEEKDATA
#define PTRACE_PEEKDATA 2
#endif
#ifndef PTRACE_POKETEXT
#define PTRACE_POKETEXT 4
#endif
#ifndef PTRACE_POKEDATA
#define PTRACE_POKEDATA 5
#endif
#ifndef PTRACE_SINGLESTEP
#define PTRACE_SINGLESTEP 9
#endif
#ifndef PTRACE_SYSCALL
#define PTRACE_SYSCALL 24
#endif
#ifndef PTRACE_SETOPTIONS
#define PTRACE_SETOPTIONS 0x4200
#endif
#ifndef PTRACE_GETEVENTMSG
#define PTRACE_GETEVENTMSG 0x4201
#endif
#ifndef PTRACE_GETSIGINFO
#define PTRACE_GETSIGINFO 0x4202
#endif
#ifndef PTRACE_SETSIGINFO
#define PTRACE_SETSIGINFO 0x4203
#endif
#ifndef PTRACE_GETREGSET
#define PTRACE_GETREGSET 0x4204
#endif
#ifndef PTRACE_SETREGSET
#define PTRACE_SETREGSET 0x4205
#endif
#ifndef PTRACE_INTERRUPT
#define PTRACE_INTERRUPT 0x4207
#endif
#ifndef PTRACE_LISTEN
#define PTRACE_LISTEN 0x4208
#endif
#ifndef PTRACE_O_TRACESYSGOOD
#define PTRACE_O_TRACESYSGOOD 0x00000001
#endif
#ifndef PTRACE_O_TRACEEXEC
#define PTRACE_O_TRACEEXEC 0x00000010
#endif
#ifndef PTRACE_O_TRACEVFORKDONE
#define PTRACE_O_TRACEVFORKDONE 0x00000020
#endif
#ifndef PTRACE_EVENT_FORK
#define PTRACE_EVENT_FORK 1
#define PTRACE_EVENT_VFORK 2
#define PTRACE_EVENT_CLONE 3
#define PTRACE_EVENT_EXEC 4
#define PTRACE_EVENT_VFORK_DONE 5
#endif
#ifndef PTRACE_EVENT_EXIT
#define PTRACE_EVENT_EXIT 6
#endif
#ifndef PTRACE_EVENT_STOP
#define PTRACE_EVENT_STOP 128
#endif
#ifndef NT_PRSTATUS
#define NT_PRSTATUS 1
#endif
#if defined(__aarch64__)
#define HOST_NR_RT_SIGRETURN 139L
#elif defined(__x86_64__)
#define HOST_NR_RT_SIGRETURN 15L
#else
#define HOST_NR_RT_SIGRETURN -1L
#endif
#ifndef FUTEX_OWNER_DIED
#define FUTEX_OWNER_DIED 0x40000000u
#endif
#ifndef FUTEX_TID_MASK
#define FUTEX_TID_MASK 0x3fffffffu
#endif

static volatile sig_atomic_t g_stop = 0;

static void on_child_signal(int sig) {
  (void)sig;
}

static void on_term_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static long raw_ptrace(long req, pid_t pid, void *addr, void *data) {
  return syscall(__NR_ptrace, req, (long)pid, (long)(uintptr_t)addr, (long)(uintptr_t)data);
}

#define OFF_PROCS_0   4096u
#define OFF_PROCS_1   16384u
#define OFF_MOUNTS_0  28672u
#define OFF_MOUNTS_1  36864u
#define OFF_NS_0      45056u
#define OFF_NS_1      53248u
#define OFF_VFDS_0    61440u
#define OFF_VFDS_1    71680u
#define OFF_PORTS_0   81920u
#define OFF_PORTS_1   86016u
#define OFF_UNIX_0    90112u
#define OFF_UNIX_1    98304u

#define EP_KIND_SHIFT 28u
#define EP_KIND_LISTEN  1u
#define EP_KIND_CLIENT  2u
#define EP_KIND_PIDFD   3u
#define EP_KIND_VFD     4u
#define EP_KIND_TDONE   5u
#define EP_KIND_VEV     6u
#define EP_KIND_HOLD    7u
#define EP_KIND_CONTROL 8u

static inline uint64_t ep_tag(uint32_t kind, uint32_t val) {
  return ((uint64_t)kind << EP_KIND_SHIFT) | (uint64_t)(val & 0x0fffffffu);
}
static inline uint32_t ep_kind(uint64_t tag) { return (uint32_t)(tag >> EP_KIND_SHIFT); }
static inline uint32_t ep_val(uint64_t tag)  { return (uint32_t)(tag & 0x0fffffffu); }

enum trace_cmd_kind {
  TCMD_ATTACH      = 1,
  TCMD_DETACH      = 2,
  TCMD_QUIT        = 3,
  TCMD_VATTACH     = 4,
  TCMD_VDETACH     = 5,
  TCMD_VRESUME     = 6,
  TCMD_VGETREGSET  = 7,
  TCMD_VSETREGSET  = 8,
  TCMD_VPOKE       = 9,
  TCMD_VSETOPTS    = 10,
  TCMD_VSETSIGINFO = 11,
  TCMD_COLD_REGS   = 12, /* registers of a thread, arg0, of a held process (section 9) */
  TCMD_HOLD        = 20, /* flags = HOLD_R_*, arg0 = start time */
  TCMD_UNHOLD      = 21, /* flags = HOLD_R_* */
  TCMD_HELD        = 22, /* the answer is that of hold_state() */
};

#define TCMD_VMODE_CONT       0u
#define TCMD_VMODE_SYSCALL    1u
#define TCMD_VMODE_SINGLESTEP 2u
#define TCMD_VMODE_LISTEN     3u
#define TCMD_VMODE_INTERRUPT  4u
#define TCMD_VMODE_INJECT_SIG 5u

struct trace_cmd {
  uint32_t kind;
  uint32_t pid_real;
  uint32_t seq;
  uint32_t flags;
  uint64_t arg0;
  uint64_t arg1;
};

struct trace_ack {
  uint32_t seq;
  int32_t  status;
};

struct trace_done_msg {
  uint32_t pid_real;
  uint32_t cleaned_locks;
};

struct hold_msg {
  uint32_t pid_real;
  uint32_t state;        /* HOLD_S_* */
};

struct vtrace_stop_msg {
  uint32_t pid_real;
  uint32_t stop_sig;
  uint32_t stop_event;
  uint32_t is_exit;
  uint32_t wait_status; /* is_exit: how it ended, in wait4() format */
  uint32_t group_stop;  /* stopped by job control, no signal information */
  uint32_t parent_real; /* first stop of a followed child: the process that forked it */
  uint32_t child_real;  /* fork event: the followed child */
  uint64_t event_msg;
  int      has_siginfo;
  uint8_t  siginfo[128];
};

struct trace_reg_io {
  uint64_t regset_type;
  uint32_t len;
  uint32_t pad;
  uint8_t  buf[AYANA_KEEPER_MAX_IO];
};

/* A signal that arrived while the runtime was at work. Linux reports signals
 * between a syscall and the program's next instruction, so it waits until then. */
struct held_signal {
  int       sig;
  int       sent; /* given back to the kernel, its stop comes next */
  siginfo_t si;
};

struct traced_entry {
  int      active;
  uint32_t pid_real;
  uint64_t robust_head;
  uint32_t trace_reasons;
  int      vtraced;
  int      vseized;
  int      vstopped;
  uint32_t voptions;
  uint32_t vmode;
  int      pending_interrupt;
  /* Where the thread is. The tracer sees only what plain Linux would show, so
   * everything between a program's syscall instruction and the runtime's return
   * to the program is one syscall. */
  int      synced;          /* 0: attached at an unknown point, no stop seen yet */
  int      window_seen;     /* has the runtime window: "inside" is decided by pc */
  int      in_syscall;
  int      in_trapped_emul; /* the runtime works on a trapped syscall */
  int      in_rt_sigreturn; /* the runtime's own rt_sigreturn is under way */
  int      loading;         /* exec done, the runtime still builds the program */
  int      stepping;        /* loading: 1 last runtime syscall, 2 single steps */
  int      exec_exit;       /* the exit stop of execve is still due */
  int      entry_due;       /* attached inside a blocked syscall: its entry stop is due */
  uint64_t exec_old_tid;
  int      synthesized_exit;
  int64_t  saved_syscall_nr;
  int      inject_sig;
  uint32_t newborn_of; /* followed child that has not made its first stop yet */
  uint32_t cleaned;    /* robust futexes released when it began to exit */
  struct held_signal held[4];
};

struct keeper_proc_slot {
  int      in_use;
  int      reserved;
  int      reserver_cfd;
  int      pidfd;
  uint64_t reserve_tok;
  uint32_t pid_real;
  uint32_t pid_virt;
  uint32_t ppid_virt;
  uint32_t pgid_virt;
  uint32_t sid_virt;
  uint32_t uid, euid, suid, fsuid;
  uint32_t gid, egid, sgid, fsgid;
  uint32_t flags;
  struct ayana_ns_set ns;
};

static const struct ayana_ns_set g_ns_first = { { 1u, 1u, 1u, 1u, 1u, 1u, 1u } };

/* A process in namespaces it made, which has no row yet: a vfork child has one only from its exec. */
struct keeper_ns_guest {
  uint32_t pid_real;
  struct ayana_ns_set ns;
};

struct keeper_vfd_slot {
  int      in_use;
  int      owner_end_fd;
  uint64_t cookie;
  uint32_t owner_vpid;
  uint32_t owner_rpid;
  uint32_t ns_pid; /* the process namespace whose numbers are in its text */
  uint32_t open_flags;
  uint64_t offset;
  char     path[128];
  char     content[AYANA_KEEPER_VFD_BUF];
  uint32_t content_len;
  uint8_t  ctl_reply_ready;
  uint32_t kind;     /* AYANA_VFD_KIND_* */
  uint32_t net_ns;   /* of an rtnetlink socket */
  uint32_t net_port;
  uint32_t net_uid;
  uint8_t  net_may_change;
  struct cgs_file cg;      /* used for control files of /sys/fs/cgroup */
  struct cg_buf   cg_text; /* their content can exceed the fixed buffer */
};

struct cleanup_waiter {
  int      in_use;
  int      client_fd;
  uint32_t req_seq;
  uint32_t wait_pid_real;
};

#define VPTRACE_INIT_CAP       256u
#define VPTRACE_STATE_RUNNING  0u
#define VPTRACE_STATE_STOPPED  1u
#define VPTRACE_STATE_EXITED   2u /* its tracer is not its parent and has not waited yet */

#define VP_TRACEME             0L
#define VP_PEEKTEXT            1L
#define VP_PEEKDATA            2L
#define VP_POKETEXT            4L
#define VP_POKEDATA            5L
#define VP_CONT                7L
#define VP_KILL                8L
#define VP_SINGLESTEP          9L
#define VP_ATTACH              16L
#define VP_DETACH              17L
#define VP_SYSCALL             24L
#define VP_SETOPTIONS          0x4200L
#define VP_GETEVENTMSG         0x4201L
#define VP_GETSIGINFO          0x4202L
#define VP_SETSIGINFO          0x4203L
#define VP_GETREGSET           0x4204L
#define VP_SETREGSET           0x4205L
#define VP_SEIZE               0x4206L
#define VP_INTERRUPT           0x4207L
#define VP_LISTEN              0x4208L
#define VP_GET_SYSCALL_INFO    0x420eL
#define VP_TEST_SKEW_STARTTIME 0x7f01L
#define VP_TEST_FAIL_VATTACH   0x7f02L

#define VP_O_TRACESYSGOOD      0x00000001u
#define VP_O_TRACEFORK         0x00000002u
#define VP_O_TRACEVFORK        0x00000004u
#define VP_O_TRACECLONE        0x00000008u
#define VP_O_TRACEEXEC         0x00000010u
#define VP_O_TRACEVFORKDONE    0x00000020u
#define VP_O_TRACEEXIT         0x00000040u
#define VP_O_TRACESECCOMP      0x00000080u
#define VP_O_EXITKILL          0x00100000u
#define VP_O_SUSPEND_SECCOMP   0x00200000u
#define VP_O_VALID_MASK        0x003000ffu

#define VP_EVENT_SECCOMP       7u
#define VP_EVENT_STOP          128u

struct vptrace_entry {
  int      active;
  uint32_t tracer_vpid;
  uint32_t tracer_rpid;
  uint32_t tracee_vpid;
  uint32_t tracee_rpid;
  uint64_t tracee_starttime;
  uint32_t options;
  uint32_t state;
  uint32_t stop_sig;
  uint32_t stop_event;
  uint32_t stop_delivered;
  uint32_t seized;
  uint32_t resume_mode;
  uint32_t stopped_by_signal;
  uint32_t real_seized;
  uint32_t real_vstopped;
  uint64_t event_msg;
  uint8_t  siginfo[128];
  int      has_siginfo;
  uint32_t group_stop;
  uint32_t wait_status; /* VPTRACE_STATE_EXITED */
  uint32_t parent_vpid; /* followed child without a process row yet */
};

/* An attach to a process that fork() has just returned and that has not
 * registered yet: answered as soon as it does, or when it is gone. */
struct vptrace_parked {
  int      in_use;
  int      client_fd;
  int64_t  until;          /* clock_monotonic_ms(); then the target will not come */
  struct ayana_keeper_req req;
};

/* stop_delivered values. A fresh stop is announced once (SIGCHLD to the
 * tracer, wakeup of its blocked wait) and delivered by a wait. */
#define VSTOP_NEW        0u
#define VSTOP_DELIVERED  1u
#define VSTOP_ANNOUNCED  2u

/* A thread blocked in wait4/waitid that a virtual stop has to wake. */
struct vptrace_waiter {
  int      in_use;
  int      client_fd;
  uint32_t tracer_vpid;
  uint32_t pid_real;
  uint32_t tid_real;
  int32_t  pid_arg;
  uint32_t opts;
  uint32_t flags;
  uint32_t had_match;
  uint64_t word;
};

struct keeper_port_slot {
  int                  in_use;
  int64_t              seen; /* when somebody asked for it, or it was looked at */
  struct ayana_sh_port row;
};

struct keeper_unix_slot {
  int                  in_use;
  int64_t              seen;
  struct ayana_sh_unix row;
};

struct keeper_ctx {
  int      lock_fd;
  int      state_fd;
  int      listen_fd;
  int      ep_fd;
  uint8_t *sh_rw;
  uint64_t sh_size;
  uint64_t sh_reserved;
  uint64_t sh_used;
  struct timespec start_ts;

  int      tcmd_pipe[2];
  int      tack_pipe[2];
  int      tdone_pipe[2];
  int      vev_pipe[2];
  int      hold_pipe[2];
  int      test_hooks;
  int      fail_vattach_once;
  struct trace_reg_io treg_io;
  struct keeper_cold_regs cold_regs;
  pthread_t tracer_th;
  int      tracer_started;
  uint32_t next_tcmd_seq;

  struct keeper_proc_slot *procs;
  uint32_t procs_cap;
  uint32_t procs_hard_cap;
  struct keeper_vfd_slot  *vfds;
  uint32_t vfds_cap;
  struct keeper_port_slot *ports;
  uint32_t ports_cap;
  struct keeper_unix_slot *unix_socks;
  uint32_t unix_cap;
  struct cleanup_waiter   *waiters;
  uint32_t waiters_cap;
  struct vptrace_waiter   *vwaiters;
  uint32_t vwaiters_cap;
  struct vptrace_parked  vparked[16];
  int                    vparked_any;
  struct vptrace_entry    *vptrace;
  uint32_t vptrace_cap;

  uint64_t container_id;
  uint64_t next_reserve_tok;
  uint32_t next_unix_seq;
  uint16_t next_port;      /* of a further network, and the phone's one behind it */
  uint16_t next_real_port;
  uint32_t ports_look_at;  /* with so many ports, see which are still used */
  uint32_t next_hl_seq;
  uint32_t next_cache_tmp_seq;
  uint32_t overflow_logged;
  uint32_t hl_mutated;
  char     kmsg_buf[16384];
  uint32_t kmsg_len;
  uint64_t kmsg_base_off;
  uint64_t kmsg_seq;
  uint8_t  kmsg_initialized;
  uint32_t sysctl_pid_max;
  pthread_mutex_t hl_mu;
  pthread_t recount_th;
  int      recount_started;
  char     root_real[512];
  uint32_t next_snap_gen;
  uint32_t recovered_boundary_pids;
  uint32_t (*kept)[2];     /* numbers of trees that may come back, see keeper_cold_places() */
  uint32_t kept_n;
  struct keeper_tab *tabs;
  uint32_t tabs_n, tabs_cap;
  int      saved_any;      /* there has been a snapshot, and then keeper_work() was */
  uint64_t saved_work;
  uint64_t cpu_user, cpu_sys; /* the most processor time the container is known to have used */
  char     control_in[512];
  uint32_t control_len;
  int      control_skip;   /* in the middle of a line that is too long */
  struct cgs *cg;
  int         cg_recovered;
  struct mnt_set mounts;
  uint32_t next_ns;           /* number of the next namespace of any kind */
  struct ayana_sh_ns *ns; /* the first is the container's own uts namespace */
  uint32_t ns_n;
  struct keeper_cold_spaces saved; /* of the snapshot that may be resumed */
  uint32_t *saved_now;             /* what its namespaces are now, 0: not there */
  struct keeper_ns_guest *guests;
  uint32_t guests_n;
};

static uint64_t query_sock_cookie_host(int fd) {
  uint64_t ck = 0ULL;
  socklen_t len = sizeof(ck);
  if (getsockopt(fd, SOL_SOCKET, SO_COOKIE, &ck, &len) == 0 && ck != 0ULL) {
    return ck;
  }
  struct stat st;
  if (fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode)) {
    return 0x8000000000000000ULL |
           (((uint64_t)st.st_dev & 0xffffULL) << 40) |
           ((uint64_t)st.st_ino & 0xffffffffffULL);
  }
  return 0ULL;
}

/* -------------------------------------------------------------------------
 * Dedicated ptrace tracer thread (sections 2.2, 3.6)
 * ------------------------------------------------------------------------- */
struct linux_robust_list_head_64 {
  uint64_t list_next;
  int64_t  futex_offset;
  uint64_t list_op_pending;
};

static int vm_read_remote(pid_t pid, uint64_t addr, void *buf, size_t len) {
  struct iovec li = { buf, len };
  struct iovec ri = { (void *)(uintptr_t)addr, len };
  long n = syscall(__NR_process_vm_readv, (long)pid, &li, 1L, &ri, 1L, 0L);
  return (n == (long)len) ? 0 : -1;
}

static int vm_write_remote(pid_t pid, uint64_t addr, const void *buf, size_t len) {
  struct iovec li = { (void *)(uintptr_t)buf, len };
  struct iovec ri = { (void *)(uintptr_t)addr, len };
  long n = syscall(__NR_process_vm_writev, (long)pid, &li, 1L, &ri, 1L, 0L);
  return (n == (long)len) ? 0 : -1;
}

static uint32_t walk_and_clean_robust_list(pid_t pid, uint64_t head_addr) {
  if (head_addr == 0ULL) return 0u;
  struct linux_robust_list_head_64 head;
  if (vm_read_remote(pid, head_addr, &head, sizeof(head)) != 0) return 0u;

  uint32_t cleaned = 0u;
  uint64_t cur = head.list_next;
  for (uint32_t step = 0; step < 64u && cur != 0ULL && cur != head_addr; step++) {
    uint64_t next_ptr = 0ULL;
    if (vm_read_remote(pid, cur, &next_ptr, sizeof(next_ptr)) != 0) break;
    uint64_t futex_addr = (uint64_t)((int64_t)cur + head.futex_offset);
    uint32_t fval = 0u;
    if (vm_read_remote(pid, futex_addr, &fval, sizeof(fval)) == 0) {
      if ((fval & FUTEX_TID_MASK) == (uint32_t)pid) {
        uint32_t new_val = (fval & ~FUTEX_TID_MASK) | FUTEX_OWNER_DIED;
        if (vm_write_remote(pid, futex_addr, &new_val, sizeof(new_val)) == 0) {
          cleaned++;
        }
      }
    }
    cur = next_ptr & ~1ULL;
  }
  if (head.list_op_pending != 0ULL) {
    uint64_t futex_addr = (uint64_t)((int64_t)(head.list_op_pending & ~1ULL) + head.futex_offset);
    uint32_t fval = 0u;
    if (vm_read_remote(pid, futex_addr, &fval, sizeof(fval)) == 0 &&
        (fval & FUTEX_TID_MASK) == (uint32_t)pid) {
      uint32_t new_val = (fval & ~FUTEX_TID_MASK) | FUTEX_OWNER_DIED;
      if (vm_write_remote(pid, futex_addr, &new_val, sizeof(new_val)) == 0) {
        cleaned++;
      }
    }
  }
  return cleaned;
}

static int proc_has_pending_sigsys(pid_t pid) {
  char p[64], buf[4096];
  snprintf(p, sizeof(p), "/proc/%d/status", (int)pid);
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1u);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = '\0';
  const char *s = strstr(buf, "SigPnd:\t");
  if (!s) return 0;
  unsigned long long mask = strtoull(s + 8, NULL, 16);
  return ((mask >> (SIGSYS - 1)) & 1ULL) ? 1 : 0;
}

struct tracer_place {
  uint64_t pc;
  uint64_t arg0;
  int64_t  nr;
  int      inside; /* in the runtime: its code, or kernel code running on its stack */
};

static int pc_in_window(uint64_t pc) {
  return (pc >= AYANA_WINDOW_BASE_64 && pc < AYANA_WINDOW_END_64) ? 1 : 0;
}

static void tracer_read_place(pid_t pid, struct tracer_place *pl) {
  memset(pl, 0, sizeof(*pl));
  pl->nr = -1LL;
#if defined(__aarch64__) || defined(__x86_64__)
  uint64_t regs[34];
  memset(regs, 0, sizeof(regs));
  struct iovec iov = { regs, sizeof(regs) };
  if (raw_ptrace(PTRACE_GETREGSET, pid, (void *)(uintptr_t)NT_PRSTATUS, &iov) != 0) return;
#if defined(__aarch64__)
  uint64_t sp = regs[31];
  pl->pc = regs[32];
  pl->nr = (int64_t)regs[8];
  pl->arg0 = regs[0];
#else
  uint64_t sp = regs[19];
  pl->pc = regs[16];          /* rip */
  pl->nr = (int64_t)regs[15]; /* orig_rax */
  pl->arg0 = regs[14];        /* rdi */
#endif
  /* The runtime's signal handlers return through the vdso: pc alone would miss it. */
  pl->inside = (pc_in_window(pl->pc) || pc_in_window(sp)) ? 1 : 0;
#else
  (void)pid;
#endif
}

static int tracer_regset_pc_in_window(uint64_t regset_type, const uint8_t *buf, uint32_t len) {
  if (regset_type != (uint64_t)NT_PRSTATUS) return 0;
  uint64_t pc = 0ULL;
#if defined(__aarch64__)
  if (len < 33u * sizeof(uint64_t)) return 0;
  memcpy(&pc, buf + 32u * sizeof(uint64_t), sizeof(pc));
#elif defined(__x86_64__)
  if (len < 17u * sizeof(uint64_t)) return 0;
  memcpy(&pc, buf + 16u * sizeof(uint64_t), sizeof(pc));
#else
  (void)buf; (void)len;
  return 0;
#endif
  return (pc >= AYANA_WINDOW_BASE_64 && pc < AYANA_WINDOW_END_64) ? 1 : 0;
}

static void tracer_emit(struct keeper_ctx *k, struct vtrace_stop_msg *msg, const siginfo_t *si) {
  if (si) {
    msg->has_siginfo = 1;
    memcpy(msg->siginfo, si, sizeof(*si) < sizeof(msg->siginfo) ? sizeof(*si) : sizeof(msg->siginfo));
  }
  ssize_t wr = write(k->vev_pipe[1], msg, sizeof(*msg));
  (void)wr;
}

/* View of the trace table for the hold module. */
struct tracer_view {
  struct keeper_ctx    *k;
  struct traced_entry **table;
  uint32_t             *cap;
};

static int tracer_hold_lookup(void *ud, uint32_t tid) {
  const struct tracer_view *tv = (const struct tracer_view *)ud;
  for (uint32_t i = 0u; i < *tv->cap; i++) {
    const struct traced_entry *te = &(*tv->table)[i];
    if (!te->active || te->pid_real != tid) continue;
    return te->vstopped ? HOLD_L_STOPPED : HOLD_L_TRACED;
  }
  return HOLD_L_UNKNOWN;
}

static void tracer_hold_notify(void *ud, uint32_t pid, uint32_t state) {
  const struct tracer_view *tv = (const struct tracer_view *)ud;
  struct hold_msg hm = { pid, state };
  ssize_t w = write(tv->k->hold_pipe[1], &hm, sizeof(hm));
  (void)w;
}

/* The hold of the tracer thread: every resume goes through it. */
static struct hold_set *tracer_hold;

/* The tracer sees the process stop. */
static void tracer_report(struct keeper_ctx *k, struct traced_entry *te, uint32_t sig,
                          uint32_t event, uint64_t event_msg, const siginfo_t *si) {
  struct vtrace_stop_msg msg;
  memset(&msg, 0, sizeof(msg));
  msg.pid_real = te->pid_real;
  msg.stop_sig = sig;
  msg.stop_event = event;
  msg.event_msg = event_msg;
  te->vstopped = 1;
  if (te->vseized) te->pending_interrupt = 0; /* any stop ends it, as in Linux */
  tracer_emit(k, &msg, si);
}

/* PTRACE_EVENTMSG_SYSCALL_ENTRY / _EXIT of the kernel ABI. */
#define SYSCALL_STOP_ENTRY 1u
#define SYSCALL_STOP_EXIT  2u

static void tracer_report_syscall(struct keeper_ctx *k, struct traced_entry *te, uint32_t dir) {
  uint32_t sig = (te->voptions & VP_O_TRACESYSGOOD) ? (uint32_t)(SIGTRAP | 0x80) : (uint32_t)SIGTRAP;
  tracer_report(k, te, sig, 0u, dir, NULL);
}

static int proc_read_tgid_ppid(pid_t pid, uint32_t *tgid, uint32_t *ppid) {
  char path[64], buf[1024];
  snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1u);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = '\0';
  const char *t = strstr(buf, "\nTgid:");
  const char *q = strstr(buf, "\nPPid:");
  if (!t || !q) return 0;
  *tgid = (uint32_t)strtoul(t + 6, NULL, 10);
  *ppid = (uint32_t)strtoul(q + 6, NULL, 10);
  return 1;
}

static void tracer_reset_place(struct traced_entry *te) {
  te->synced = 0;
  te->in_syscall = 0;
  te->in_trapped_emul = 0;
  te->in_rt_sigreturn = 0;
  te->loading = 0;
  te->stepping = 0;
  te->exec_exit = 0;
  te->entry_due = 0;
  te->synthesized_exit = 0;
  te->newborn_of = 0u;
  te->cleaned = 0u;
  memset(te->held, 0, sizeof(te->held));
}

/* PTRACE_O_TRACEFORK / TRACEVFORK / TRACECLONE: the kernel has already attached
 * the new process to this thread; give it an entry with its parent's settings.
 * The child's first stop and the parent's fork event arrive in either order, so
 * both lead here. Returns the entry, or -1 when there is nothing to follow (a
 * thread, a parent nobody debugs, a process that is already gone). */
static int tracer_follow_child(struct traced_entry **table, uint32_t *cap,
                               uint32_t parent_real, uint32_t child_real) {
  uint32_t tgid = 0u, ppid = 0u;
  if (child_real == 0u || !proc_read_tgid_ppid((pid_t)child_real, &tgid, &ppid) ||
      tgid != child_real) {
    return -1;
  }
  if (parent_real == 0u) parent_real = ppid;
  int parent = -1, slot = -1;
  for (uint32_t i = 0; i < *cap; i++) {
    if (!(*table)[i].active) {
      if (slot < 0) slot = (int)i;
    } else if ((*table)[i].pid_real == child_real) {
      return (int)i;
    } else if ((*table)[i].pid_real == parent_real) {
      parent = (int)i;
    }
  }
  if (parent < 0 || !(*table)[parent].vtraced ||
      ((*table)[parent].voptions & (VP_O_TRACEFORK | VP_O_TRACEVFORK | VP_O_TRACECLONE)) == 0u) {
    return -1;
  }
  if (slot < 0) {
    if (*cap >= AYANA_KEEPER_HARD_MAX_PROCS) return -1;
    uint32_t ncap = *cap * 2u;
    if (ncap > AYANA_KEEPER_HARD_MAX_PROCS) ncap = AYANA_KEEPER_HARD_MAX_PROCS;
    struct traced_entry *nt = (struct traced_entry *)realloc(*table, (size_t)ncap * sizeof(*nt));
    if (!nt) return -1;
    memset(nt + *cap, 0, (size_t)(ncap - *cap) * sizeof(*nt));
    slot = (int)*cap;
    *table = nt;
    *cap = ncap;
  }
  struct traced_entry *te = &(*table)[slot];
  *te = (*table)[parent];
  te->pid_real = child_real;
  te->trace_reasons = 0u;
  te->robust_head = 0ULL;
  te->vstopped = 0;
  te->vmode = TCMD_VMODE_CONT;
  te->pending_interrupt = 0;
  te->inject_sig = 0;
  tracer_reset_place(te);
  te->newborn_of = parent_real;
  return slot;
}

static int is_keeper_signal(const siginfo_t *si) {
  uint64_t v = 0ULL;
  memcpy(&v, &si->si_value, sizeof(v));
  return (uint32_t)(v >> 32) == AYANA_KEEPER_SIG_MAGIC;
}

/* -------------------------------------------------------------------------
 * What a tracer sees (4.7). The kernel stops the thread inside the runtime as
 * well; those stops are either skipped or moved to the next point where the
 * thread's state is the one plain Linux would show.
 * ------------------------------------------------------------------------- */

#define TRACER_GREGS_SIZE (34u * sizeof(uint64_t)) /* arm64 user_pt_regs */

static int is_stop_signal(int sig) {
  return (sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU) ? 1 : 0;
}

static uint64_t tracer_kernel_options(uint64_t vopts) {
  uint64_t o = (uint64_t)(PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXIT | PTRACE_O_TRACEEXEC);
  if ((vopts & VP_O_TRACEFORK) != 0ULL)      o |= (uint64_t)PTRACE_O_TRACEFORK;
  if ((vopts & VP_O_TRACEVFORK) != 0ULL)     o |= (uint64_t)PTRACE_O_TRACEVFORK;
  if ((vopts & VP_O_TRACECLONE) != 0ULL)     o |= (uint64_t)PTRACE_O_TRACECLONE;
  if ((vopts & VP_O_TRACEVFORKDONE) != 0ULL) o |= (uint64_t)PTRACE_O_TRACEVFORKDONE;
  return o;
}

/* Address of the program's registers while the thread is inside the runtime on
 * the program's behalf, 0 when the thread's own registers are the program's. */
static uint64_t tracer_program_regs(const struct traced_entry *te, uint64_t regset_type) {
#if defined(__aarch64__)
  if (regset_type != (uint64_t)NT_PRSTATUS || !te->in_trapped_emul) return 0ULL;
  uint64_t regs[34];
  struct iovec iov = { regs, sizeof(regs) };
  if (raw_ptrace(PTRACE_GETREGSET, (pid_t)te->pid_real, (void *)(uintptr_t)NT_PRSTATUS, &iov) != 0 ||
      !pc_in_window(regs[31])) {
    return 0ULL;
  }
  uint64_t slot = (regs[31] & ~(AYANA_SLOT_STRIDE - 1ULL)) + AYANA_SLOT_META_OFF;
  uint32_t magic = 0u;
  uint64_t at = 0ULL;
  if (vm_read_remote((pid_t)te->pid_real, slot, &magic, sizeof(magic)) != 0 ||
      magic != AYANA_SLOT_MAGIC ||
      vm_read_remote((pid_t)te->pid_real,
                     slot + offsetof(struct ayana_thread_slot, thread) +
                         offsetof(struct ayana_thread, trap_regs), &at, sizeof(at)) != 0) {
    return 0ULL;
  }
  return at;
#else
  (void)te; (void)regset_type;
  return 0ULL;
#endif
}

/* arm64 moves pc back to the svc instruction before it stops for a signal that
 * interrupted a blocking syscall. */
static int tracer_syscall_interrupted(pid_t pid, uint64_t pc) {
#if defined(__aarch64__)
  uint32_t insn = 0u;
  return (vm_read_remote(pid, pc, &insn, sizeof(insn)) == 0 && insn == 0xd4000001u) ? 1 : 0;
#else
  (void)pid; (void)pc;
  return 0;
#endif
}

static int proc_catches_signal(pid_t pid, int sig) {
  char p[64], buf[4096];
  snprintf(p, sizeof(p), "/proc/%d/status", (int)pid);
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1u);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = '\0';
  const char *s = strstr(buf, "SigCgt:\t");
  if (!s) return 0;
  return (int)((strtoull(s + 8, NULL, 16) >> (sig - 1)) & 1ULL);
}

static int tracer_hold_signal(struct traced_entry *te, int sig, const siginfo_t *si) {
  for (uint32_t i = 0u; i < sizeof(te->held) / sizeof(te->held[0]); i++) {
    if (te->held[i].sig != 0) continue;
    te->held[i].sig = sig;
    te->held[i].sent = 0;
    te->held[i].si = *si;
    return 1;
  }
  return 0;
}

static int tracer_has_held(const struct traced_entry *te) {
  for (uint32_t i = 0u; i < sizeof(te->held) / sizeof(te->held[0]); i++) {
    if (te->held[i].sig != 0 && !te->held[i].sent) return 1;
  }
  return 0;
}

static void tracer_send_held(struct traced_entry *te) {
  for (uint32_t i = 0u; i < sizeof(te->held) / sizeof(te->held[0]); i++) {
    if (te->held[i].sig == 0 || te->held[i].sent) continue;
    te->held[i].sent = 1;
    (void)syscall(SYS_tgkill, (long)te->pid_real, (long)te->pid_real, (long)te->held[i].sig);
  }
}

/* The stop of a signal sent by tracer_send_held(): put its origin back. */
static void tracer_take_held(struct traced_entry *te, int sig, siginfo_t *si) {
  for (uint32_t i = 0u; i < sizeof(te->held) / sizeof(te->held[0]); i++) {
    if (te->held[i].sig != sig || !te->held[i].sent) continue;
    *si = te->held[i].si;
    te->held[i].sig = 0;
    (void)raw_ptrace(PTRACE_SETSIGINFO, (pid_t)te->pid_real, NULL, si);
    return;
  }
}

/* The kernel drops a requested interrupt at the next stop of any kind. A stop
 * the tracer was not told about must not use it up. */
static void tracer_keep_interrupt(const struct traced_entry *te) {
  if (te->pending_interrupt) (void)raw_ptrace(PTRACE_INTERRUPT, (pid_t)te->pid_real, NULL, NULL);
}

/* Continue inside the runtime, watching for its return to the program. */
static void tracer_run_inside(struct traced_entry *te, int sig) {
  tracer_keep_interrupt(te);
  (void)hold_resume(tracer_hold, te->stepping == 2 ? PTRACE_SINGLESTEP : PTRACE_SYSCALL,
                    (pid_t)te->pid_real, (unsigned long)sig);
}

/* Continue the way the tracer asked for. */
static int tracer_resume(struct traced_entry *te, uint64_t sig) {
  long req = PTRACE_CONT;
  int inside = (te->in_trapped_emul || te->loading || te->newborn_of != 0u) ? 1 : 0;
  if (!inside) tracer_send_held(te);
  if (inside && (te->vmode != TCMD_VMODE_CONT || te->loading || te->newborn_of != 0u ||
                 tracer_has_held(te))) {
    req = PTRACE_SYSCALL;
  } else if (te->vmode == TCMD_VMODE_SYSCALL) {
    req = PTRACE_SYSCALL;
  } else if (te->vmode == TCMD_VMODE_SINGLESTEP) {
    req = PTRACE_SINGLESTEP;
  }
  if (req == PTRACE_CONT) te->in_rt_sigreturn = 0; /* its exit will not be seen */
  tracer_keep_interrupt(te);
  errno = 0;
  if (hold_resume(tracer_hold, req, (pid_t)te->pid_real, (unsigned long)sig) == 0) return 0;
  return (errno != 0) ? -errno : -EIO;
}

/* A stop that only the hold caused: go on the way the thread was going. */
static void tracer_hold_over(struct traced_entry *te) {
  if (te->loading || te->stepping || te->in_trapped_emul) tracer_run_inside(te, 0);
  else (void)tracer_resume(te, 0ULL);
}

static void tracer_report_newborn(struct keeper_ctx *k, struct traced_entry *te) {
  /* Linux: SIGSTOP for the child of an attached process, an event stop for the
   * child of a seized one. */
  struct vtrace_stop_msg msg;
  memset(&msg, 0, sizeof(msg));
  msg.pid_real = te->pid_real;
  msg.stop_sig = te->vseized ? SIGTRAP : SIGSTOP;
  msg.stop_event = te->vseized ? VP_EVENT_STOP : 0u;
  msg.parent_real = te->newborn_of;
  te->newborn_of = 0u;
  te->vstopped = 1;
  tracer_emit(k, &msg, NULL);
}

static void tracer_report_exec(struct keeper_ctx *k, struct traced_entry *te) {
  if ((te->voptions & VP_O_TRACEEXEC) != 0u) {
    tracer_report(k, te, SIGTRAP, PTRACE_EVENT_EXEC, te->exec_old_tid, NULL);
  } else if (!te->vseized) {
    /* Legacy PTRACE_TRACEME/PTRACE_ATTACH delivers SIGTRAP on execve. */
    tracer_report(k, te, SIGTRAP, 0u, 0ULL, NULL);
  } else if (te->exec_exit && te->vmode == TCMD_VMODE_SYSCALL) {
    te->exec_exit = 0;
    tracer_report_syscall(k, te, SYSCALL_STOP_EXIT);
  } else {
    te->exec_exit = 0;
    (void)tracer_resume(te, 0ULL);
  }
}

/* The runtime has given the thread back to the program. */
static void tracer_left_runtime(struct keeper_ctx *k, struct traced_entry *te) {
  int in_call = te->in_syscall;
  te->in_trapped_emul = 0;
  te->in_syscall = 0;
  if (te->newborn_of != 0u) {
    tracer_report_newborn(k, te);
  } else if (te->loading) {
    te->loading = 0;
    te->stepping = 0;
    te->exec_exit = 1;
    tracer_report_exec(k, te);
  } else if (in_call && te->vmode == TCMD_VMODE_SYSCALL) {
    te->synthesized_exit = 1;
    tracer_report_syscall(k, te, SYSCALL_STOP_EXIT);
  } else if (te->vmode == TCMD_VMODE_SINGLESTEP) {
    tracer_report(k, te, SIGTRAP, 0u, 0ULL, NULL);
  } else {
    (void)tracer_resume(te, 0ULL);
  }
}

static void tracer_on_syscall_stop(struct keeper_ctx *k, struct traced_entry *te) {
  pid_t wp = (pid_t)te->pid_real;
  struct tracer_place pl;
  unsigned long dir = 0UL;
  tracer_read_place(wp, &pl);
  (void)raw_ptrace(PTRACE_GETEVENTMSG, wp, NULL, &dir);
  if (pl.inside) te->window_seen = 1;

  if (te->in_rt_sigreturn) {
    te->in_rt_sigreturn = 0;
    if (pl.inside) {
      tracer_run_inside(te, 0); /* a handler nested in the runtime returned */
    } else {
      tracer_left_runtime(k, te);
    }
    return;
  }
  if (pl.inside || (te->in_trapped_emul && !te->window_seen)) {
    if (pl.nr == HOST_NR_RT_SIGRETURN) {
      te->in_rt_sigreturn = 1;
      if (!te->in_trapped_emul && te->newborn_of == 0u && pc_in_window(pl.pc)) {
        /* Not one of the runtime's handlers (they return through the vdso): the
         * program's own handler has finished. */
        te->in_syscall = 1;
        te->saved_syscall_nr = pl.nr;
        if (te->vmode == TCMD_VMODE_SYSCALL) {
          tracer_report_syscall(k, te, SYSCALL_STOP_ENTRY);
          return;
        }
      }
    } else if (te->loading && te->stepping == 1) {
      te->stepping = 2;
    } else if (te->loading && pl.nr == SYS_getpid && pl.arg0 == AYANA_KEEPER_SIG_MAGIC) {
      te->stepping = 1;
    } else if (dir == SYSCALL_STOP_ENTRY) {
      /* A signal that is waiting has to be able to interrupt this call. */
      tracer_send_held(te);
    }
    tracer_run_inside(te, 0);
    return;
  }

  te->in_trapped_emul = 0;
  int entering = (dir != 0UL) ? (dir == SYSCALL_STOP_ENTRY) : !te->in_syscall;
  if (entering) {
    te->in_syscall = 1;
    te->saved_syscall_nr = pl.nr;
  } else if (proc_has_pending_sigsys(wp)) {
    tracer_run_inside(te, 0);
    return;
  } else {
    te->in_syscall = 0;
  }
  if (te->vmode == TCMD_VMODE_SYSCALL) {
    tracer_report_syscall(k, te, entering ? SYSCALL_STOP_ENTRY : SYSCALL_STOP_EXIT);
  } else {
    (void)tracer_resume(te, 0ULL);
  }
}

/* First stop after an attach, and the thread is in the runtime. A blocked call
 * was interrupted and starts over, as on Linux: its entry stop comes with the
 * next PTRACE_SYSCALL. Any other call is already over. */
static void tracer_sync_inside(struct traced_entry *te, const struct tracer_place *pl) {
  if (!te->synced && !te->loading) {
    te->in_trapped_emul = 1;
    te->in_syscall = 0;
    te->entry_due = (te->newborn_of == 0u) ? tracer_syscall_interrupted((pid_t)te->pid_real, pl->pc) : 0;
  }
  te->synced = 1;
}

static void tracer_on_signal(struct keeper_ctx *k, struct traced_entry *te, int sig) {
  pid_t wp = (pid_t)te->pid_real;
  struct tracer_place pl;
  tracer_read_place(wp, &pl);
  if (pl.inside) te->window_seen = 1;

  if (te->stepping == 2 && sig == SIGTRAP) {
    if (pl.inside && pc_in_window(pl.pc)) tracer_run_inside(te, 0);
    else tracer_left_runtime(k, te);
    return;
  }

  siginfo_t si;
  memset(&si, 0, sizeof(si));
  errno = 0;
  int has_si = (raw_ptrace(PTRACE_GETSIGINFO, wp, NULL, &si) == 0) ? 1 : 0;
  if (!has_si && errno == ESRCH) return; /* killed meanwhile, its end is next */

  if (sig == SIGSYS && si.si_code == 1 /* SYS_SECCOMP */ && ayana_is_runtime_tag((uint32_t)si.si_errno)) {
    te->synced = 1;
    te->in_trapped_emul = 1;
    te->in_syscall = 1;
    te->in_rt_sigreturn = 0;
    te->saved_syscall_nr = si.si_syscall;
    if (te->window_seen) (void)tracer_resume(te, SIGSYS);
    else tracer_run_inside(te, SIGSYS);
    return;
  }
  if (sig == SIGSYS && si.si_code == SI_QUEUE && is_keeper_signal(&si)) {
    tracer_run_inside(te, SIGSYS);
    return;
  }

  /* When single-stepping over a trapped syscall, x86_64/arm64 may deliver SIGTRAP
   * right as SIGSYS is queued on syscall exit: suppress that pre-SIGSYS trap so the
   * whole trapped emulation runs as one single step! */
  if (te->vmode == TCMD_VMODE_SINGLESTEP && sig == SIGTRAP &&
      (pl.inside || proc_has_pending_sigsys(wp))) {
    tracer_run_inside(te, 0);
    return;
  }

  if (pl.inside) {
    tracer_sync_inside(te, &pl);
    if ((sig == SIGSEGV || sig == SIGBUS) && si.si_code > 0) {
      tracer_run_inside(te, sig); /* the runtime's guarded access to program memory */
      return;
    }
  } else if (te->window_seen || !te->synced) {
    te->synced = 1;
    te->in_trapped_emul = 0;
    te->in_syscall = 0;
  }

  if (te->inject_sig > 0 && sig == te->inject_sig) {
    te->inject_sig = 0;
    (void)tracer_resume(te, (uint64_t)sig);
    return;
  }
  tracer_take_held(te, sig, &si);
  if (pl.inside) {
    /* A caught signal goes to the runtime, which gives it back to the kernel at
     * its exit while a tracer is attached; any other one waits here. */
    if (proc_catches_signal(wp, sig)) {
      tracer_run_inside(te, sig);
      return;
    }
    /* SIGCONT has already acted when it was sent; sending it twice would act twice. */
    if (sig != SIGCONT && !tracer_syscall_interrupted(wp, pl.pc) && tracer_hold_signal(te, sig, &si)) {
      tracer_run_inside(te, 0);
      return;
    }
  }
  tracer_report(k, te, (uint32_t)sig, 0u, 0ULL, has_si ? &si : NULL);
}

/* PTRACE_EVENT_STOP: a job-control stop, PTRACE_INTERRUPT, or the first stop of
 * a followed child. */
static void tracer_on_event_stop(struct keeper_ctx *k, struct traced_entry *te, int sig) {
  struct tracer_place pl;
  tracer_read_place((pid_t)te->pid_real, &pl);
  if (pl.inside) {
    te->window_seen = 1;
    tracer_sync_inside(te, &pl);
  }
  te->synced = 1;
  if (te->newborn_of != 0u) {
    if (pl.inside) tracer_run_inside(te, 0);
    else tracer_report_newborn(k, te);
    return;
  }
  int asked = te->pending_interrupt;
  te->pending_interrupt = 0;
  if (te->vseized) {
    tracer_report(k, te, (uint32_t)sig, VP_EVENT_STOP, 0ULL, NULL);
  } else if (is_stop_signal(sig)) {
    struct vtrace_stop_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.pid_real = te->pid_real;
    msg.stop_sig = (uint32_t)sig;
    msg.group_stop = 1u;
    te->vstopped = 1;
    tracer_emit(k, &msg, NULL);
  } else if (asked) {
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    si.si_signo = SIGSTOP;
    si.si_code = SI_KERNEL;
    tracer_report(k, te, SIGSTOP, 0u, 0ULL, &si);
  } else {
    (void)tracer_resume(te, 0ULL);
  }
}

static void tracer_on_event(struct keeper_ctx *k, struct traced_entry **table, uint32_t *cap,
                            struct traced_entry *te, uint32_t ev) {
  pid_t wp = (pid_t)te->pid_real;
  unsigned long emsg = 0UL;
  (void)raw_ptrace(PTRACE_GETEVENTMSG, wp, NULL, &emsg);

  if (ev == PTRACE_EVENT_EXIT) {
    if ((te->trace_reasons & 1u) != 0u) te->cleaned = walk_and_clean_robust_list(wp, te->robust_head);
    if ((te->voptions & VP_O_TRACEEXIT) != 0u) {
      tracer_report(k, te, SIGTRAP, PTRACE_EVENT_EXIT, (uint64_t)emsg, NULL);
    } else {
      (void)hold_resume(tracer_hold, PTRACE_CONT, wp, 0UL);
    }
    return;
  }
  if (ev == PTRACE_EVENT_EXEC) {
    /* The new image starts afresh: no rt_sigreturn follows. With the runtime the
     * program itself is not there yet; its tracer hears of the exec when it is. */
    struct tracer_place pl;
    tracer_read_place(wp, &pl);
    te->in_trapped_emul = 0;
    te->in_rt_sigreturn = 0;
    te->in_syscall = 0;
    te->synthesized_exit = 0;
    te->stepping = 0;
    te->synced = 1;
    te->exec_old_tid = (uint64_t)emsg;
    te->loading = pl.inside;
    te->window_seen = te->loading;
    if (te->loading) tracer_run_inside(te, 0);
    else tracer_report_exec(k, te);
    return;
  }
  if ((ev == PTRACE_EVENT_FORK && (te->voptions & VP_O_TRACEFORK) != 0u) ||
      (ev == PTRACE_EVENT_VFORK && (te->voptions & VP_O_TRACEVFORK) != 0u) ||
      (ev == PTRACE_EVENT_CLONE && (te->voptions & VP_O_TRACECLONE) != 0u)) {
    struct vtrace_stop_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.pid_real = te->pid_real;
    msg.stop_sig = SIGTRAP;
    msg.stop_event = ev;
    msg.event_msg = (uint64_t)emsg;
    te->vstopped = 1;
    /* `te` is stale after this: the table may move. */
    if (tracer_follow_child(table, cap, (uint32_t)wp, (uint32_t)emsg) >= 0) {
      msg.child_real = (uint32_t)emsg;
    }
    tracer_emit(k, &msg, NULL);
    return;
  }
  if (ev == PTRACE_EVENT_VFORK_DONE && (te->voptions & VP_O_TRACEVFORKDONE) != 0u) {
    tracer_report(k, te, SIGTRAP, ev, (uint64_t)emsg, NULL);
    return;
  }
  (void)tracer_resume(te, 0ULL);
}

static void tracer_on_wait(struct keeper_ctx *k, struct traced_entry **table, uint32_t *cap,
                           int idx, int st) {
  struct traced_entry *te = &(*table)[idx];
  if (WIFEXITED(st) || WIFSIGNALED(st)) {
    struct vtrace_stop_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.pid_real = te->pid_real;
    msg.is_exit = 1u;
    msg.wait_status = (uint32_t)st & 0xffffu;
    tracer_emit(k, &msg, NULL);
    struct trace_done_msg dm = { te->pid_real, te->cleaned };
    ssize_t wr = write(k->tdone_pipe[1], &dm, sizeof(dm));
    (void)wr;
    te->active = 0;
    te->vtraced = 0;
    te->vstopped = 0;
    return;
  }
  if (!WIFSTOPPED(st)) return;
  uint32_t ev = ((uint32_t)st >> 16) & 0xffu;
  int sig = WSTOPSIG(st);
  if (ev == PTRACE_EVENT_STOP) {
    tracer_on_event_stop(k, te, sig);
  } else if (ev != 0u) {
    tracer_on_event(k, table, cap, te, ev);
  } else if (sig == (SIGTRAP | 0x80)) {
    tracer_on_syscall_stop(k, te);
  } else {
    tracer_on_signal(k, te, sig);
  }
}

/* Registers for a snapshot (section 9). The hold has the thread in a ptrace stop. */
static int tracer_read_cold_regs(pid_t tid, struct keeper_cold_regs *out) {
  int rc = 0;
  memset(out, 0, sizeof(*out));
  struct iovec io = { out->gpr, sizeof(out->gpr) };
#if defined(__aarch64__)
  if (raw_ptrace(PTRACE_GETREGSET, tid, (void *)(uintptr_t)NT_PRSTATUS, &io) != 0 ||
      io.iov_len != sizeof(out->gpr)) {
    rc = -EIO;
  }
  io.iov_base = out->fp;
  io.iov_len = sizeof(out->fp);
  if (rc == 0 && (raw_ptrace(PTRACE_GETREGSET, tid, (void *)2UL /* NT_PRFPREG */, &io) != 0 ||
                  io.iov_len != sizeof(out->fp))) {
    rc = -EIO;
  }
  io.iov_base = &out->tls;
  io.iov_len = sizeof(out->tls);
  if (rc == 0 && (raw_ptrace(PTRACE_GETREGSET, tid, (void *)0x401UL /* NT_ARM_TLS */, &io) != 0 ||
                  io.iov_len != sizeof(out->tls))) {
    rc = -EIO;
  }
  uint64_t keys = 0ULL;
  io.iov_base = &keys;
  io.iov_len = sizeof(keys);
  if (raw_ptrace(PTRACE_GETREGSET, tid, (void *)0x40aUL /* NT_ARM_PAC_ENABLED_KEYS */, &io) == 0) {
    out->keys_on = (keys != 0ULL) ? 1u : 0u;
  }
  uint16_t sve[8]; /* struct user_sve_header: size:32 max_size:32 vl max_vl flags */
  memset(sve, 0, sizeof(sve));
  io.iov_base = sve;
  io.iov_len = sizeof(sve);
  if (raw_ptrace(PTRACE_GETREGSET, tid, (void *)0x405UL /* NT_ARM_SVE */, &io) == 0) {
    out->sve_active = (sve[6] & 1u) ? 1u : 0u; /* SVE_PT_REGS_SVE */
  }
  io.iov_base = sve;
  io.iov_len = sizeof(sve);
  if (raw_ptrace(PTRACE_GETREGSET, tid, (void *)0x40bUL /* NT_ARM_SSVE */, &io) == 0 && (sve[6] & 1u)) {
    out->sve_active = 1u;
  }
#else
  uint64_t r[27];
  io.iov_base = r;
  io.iov_len = sizeof(r);
  if (raw_ptrace(PTRACE_GETREGSET, tid, (void *)(uintptr_t)NT_PRSTATUS, &io) != 0 ||
      io.iov_len != sizeof(r)) {
    rc = -EIO;
  } else {
    memcpy(out->gpr, r, sizeof(r));
    out->gpr[31] = r[19]; /* rsp */
    out->gpr[32] = r[16]; /* rip */
  }
#endif
  return rc;
}

static void *tracer_thread_main(void *arg) {
  struct keeper_ctx *k = (struct keeper_ctx *)arg;
  uint32_t table_cap = AYANA_KEEPER_INIT_PROCS;
  struct traced_entry *table = (struct traced_entry *)calloc(table_cap, sizeof(*table));
  if (!table) return NULL;
  struct tracer_view tview = { k, &table, &table_cap };
  struct hold_env henv = { &tview, tracer_hold_lookup, tracer_hold_notify };
  struct hold_set *hs = hold_new(&henv);
  if (!hs) { free(table); return NULL; }
  tracer_hold = hs;

  int cmd_fd = k->tcmd_pipe[0];
  int fl = fcntl(cmd_fd, F_GETFL, 0);
  if (fl >= 0) fcntl(cmd_fd, F_SETFL, fl | O_NONBLOCK);

  sigset_t wait_mask;
  pthread_sigmask(SIG_SETMASK, NULL, &wait_mask);
  sigdelset(&wait_mask, SIGCHLD);

  int running = 1;
  while (running && !g_stop) {
    struct trace_cmd cmd;
    while (read(cmd_fd, &cmd, sizeof(cmd)) == (ssize_t)sizeof(cmd)) {
      if (cmd.kind == TCMD_QUIT) {
        running = 0;
        break;
      }

      int slot = -1;
      if (cmd.pid_real > 0u) {
        for (uint32_t i = 0; i < table_cap; i++) {
          if (table[i].active && table[i].pid_real == cmd.pid_real) { slot = (int)i; break; }
          if (!table[i].active && slot < 0) slot = (int)i;
        }
        if (slot < 0 && table_cap < AYANA_KEEPER_HARD_MAX_PROCS &&
            (cmd.kind == TCMD_ATTACH || cmd.kind == TCMD_VATTACH)) {
          uint32_t ncap = table_cap * 2u;
          if (ncap > AYANA_KEEPER_HARD_MAX_PROCS) ncap = AYANA_KEEPER_HARD_MAX_PROCS;
          struct traced_entry *nt = (struct traced_entry *)realloc(table, (size_t)ncap * sizeof(*table));
          if (nt) {
            memset(nt + table_cap, 0, (size_t)(ncap - table_cap) * sizeof(*table));
            slot = (int)table_cap;
            table = nt;
            table_cap = ncap;
          }
        }
      }

      int32_t ack = -EINVAL;
      int need_ack = (cmd.seq != 0u) ? 1 : 0;

      if (cmd.kind == TCMD_HOLD) {
        ack = hold_add(hs, cmd.pid_real, cmd.arg0, cmd.flags);
        if (ack < 0) tracer_hold_notify(&tview, cmd.pid_real, HOLD_S_NONE);
      } else if (cmd.kind == TCMD_UNHOLD) {
        hold_drop(hs, cmd.pid_real, cmd.flags);
        if (cmd.arg0 != 0ULL) tracer_hold_notify(&tview, cmd.pid_real, HOLD_S_RELEASED);
        ack = 0;
      } else if (cmd.kind == TCMD_HELD) {
        ack = hold_state(hs, cmd.pid_real);
      } else if (cmd.kind == TCMD_ATTACH) {
        if (cmd.pid_real > 0u) {
          if (slot < 0) {
            ack = -ENOMEM;
          } else if (!table[slot].active) {
            errno = 0;
            long pr = hold_seize(hs, (pid_t)cmd.pid_real,
                                 PTRACE_O_TRACEEXIT | PTRACE_O_TRACEFORK |
                                     PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE);
            if (pr == 0) {
              memset(&table[slot], 0, sizeof(table[slot]));
              table[slot].active = 1;
              table[slot].pid_real = cmd.pid_real;
              table[slot].robust_head = cmd.arg0;
              table[slot].trace_reasons = 1u;
              ack = 0;
            } else {
              ack = (errno != 0) ? -errno : -EPERM;
            }
          } else {
            if (cmd.arg0 != 0ULL) table[slot].robust_head = cmd.arg0;
            table[slot].trace_reasons |= 1u;
            ack = 0;
          }
        }
      } else if (cmd.kind == TCMD_DETACH && cmd.pid_real > 0u) {
        if (slot >= 0 && table[slot].active && table[slot].pid_real == cmd.pid_real) {
          table[slot].trace_reasons &= ~1u;
          if (!table[slot].vtraced) {
            (void)hold_detach(hs, (pid_t)cmd.pid_real, 0UL);
            table[slot].active = 0;
          }
        }
        ack = 0;
      } else if (cmd.kind == TCMD_VATTACH && cmd.pid_real > 0u) {
        uint64_t popts = tracer_kernel_options(cmd.arg0);
        if (slot < 0) {
          ack = -ENOMEM;
        } else {
          if (!table[slot].active) {
            errno = 0;
            long pr = hold_seize(hs, (pid_t)cmd.pid_real, (unsigned long)popts);
            if (pr != 0) {
              ack = (errno != 0) ? -errno : -EPERM;
            } else {
              memset(&table[slot], 0, sizeof(table[slot]));
              table[slot].active = 1;
              table[slot].pid_real = cmd.pid_real;
              ack = 0;
            }
          } else {
            (void)hold_setoptions(hs, (pid_t)cmd.pid_real, (unsigned long)popts);
            ack = 0;
          }
          if (ack == 0) {
            table[slot].vtraced = 1;
            table[slot].vseized = ((cmd.flags & 2u) != 0u) ? 1 : 0;
            table[slot].voptions = (uint32_t)cmd.arg0;
            table[slot].vmode = TCMD_VMODE_CONT;
            tracer_reset_place(&table[slot]);
            table[slot].vstopped = 0;
            table[slot].pending_interrupt = 0;
            if ((cmd.flags & 1u) != 0u) {
              table[slot].pending_interrupt = 1;
              (void)hold_interrupt(hs, (pid_t)cmd.pid_real);
            }
          }
        }
      } else if (cmd.kind == TCMD_VDETACH && cmd.pid_real > 0u) {
        ack = 0;
        if (slot >= 0 && table[slot].active && table[slot].pid_real == cmd.pid_real) {
          uint64_t sig = cmd.arg0;
          tracer_send_held(&table[slot]);
          tracer_reset_place(&table[slot]);
          table[slot].vtraced = 0;
          table[slot].vstopped = 0;
          if (table[slot].trace_reasons == 0u) {
            (void)hold_detach(hs, (pid_t)cmd.pid_real, (unsigned long)sig);
            table[slot].active = 0;
          } else {
            (void)hold_resume(hs, PTRACE_CONT, (pid_t)cmd.pid_real, (unsigned long)sig);
          }
        }
      } else if (cmd.kind == TCMD_VSETOPTS && cmd.pid_real > 0u) {
        if (slot >= 0 && table[slot].active && table[slot].pid_real == cmd.pid_real) {
          table[slot].voptions = (uint32_t)cmd.arg0;
          uint64_t popts = tracer_kernel_options(cmd.arg0);
          (void)hold_setoptions(hs, (pid_t)cmd.pid_real, (unsigned long)popts);
          ack = 0;
        } else {
          ack = -ESRCH;
        }
      } else if (cmd.kind == TCMD_VRESUME && cmd.pid_real > 0u) {
        if (slot < 0 || !table[slot].active || table[slot].pid_real != cmd.pid_real) {
          ack = -ESRCH;
        } else {
          uint32_t mode = cmd.flags;
          uint64_t sig = cmd.arg0;
          if (mode == TCMD_VMODE_INTERRUPT) {
            errno = 0;
            long pr = hold_interrupt(hs, (pid_t)cmd.pid_real);
            if (pr >= 0) {
              table[slot].pending_interrupt = 1;
              ack = 0;
            } else {
              ack = (errno != 0) ? -errno : -EIO;
            }
          } else if (mode == TCMD_VMODE_INJECT_SIG) {
            table[slot].inject_sig = (int)sig;
            if (sig > 0ULL && sig <= 64ULL) {
              (void)kill((pid_t)cmd.pid_real, (int)sig);
            }
            ack = 0;
          } else if (mode == TCMD_VMODE_LISTEN) {
            errno = 0;
            long pr = hold_resume(hs, PTRACE_LISTEN, (pid_t)cmd.pid_real, 0UL);
            if (pr == 0 || errno == EIO) {
              table[slot].vmode = TCMD_VMODE_LISTEN;
              ack = 0;
            } else {
              ack = -errno;
            }
          } else {
            table[slot].vmode = mode;
            table[slot].vstopped = 0;
            table[slot].synthesized_exit = 0;
            if (table[slot].exec_exit && mode == TCMD_VMODE_SYSCALL) {
              table[slot].exec_exit = 0;
              tracer_report_syscall(k, &table[slot], SYSCALL_STOP_EXIT);
              ack = 0;
            } else if (table[slot].entry_due && mode == TCMD_VMODE_SYSCALL && sig == 0ULL) {
              table[slot].entry_due = 0;
              table[slot].in_syscall = 1;
              tracer_report_syscall(k, &table[slot], SYSCALL_STOP_ENTRY);
              ack = 0;
            } else {
              table[slot].exec_exit = 0;
              table[slot].entry_due = 0;
              ack = tracer_resume(&table[slot], sig);
            }
          }
        }
      } else if (cmd.kind == TCMD_VGETREGSET && cmd.pid_real > 0u) {
        if (slot < 0 || !table[slot].active || table[slot].pid_real != cmd.pid_real) {
          ack = -ESRCH;
        } else {
          struct iovec riov = { k->treg_io.buf, (size_t)k->treg_io.len };
          uint64_t saved = tracer_program_regs(&table[slot], k->treg_io.regset_type);
          errno = 0;
          long pr = 0;
          if (saved != 0ULL) {
            if (riov.iov_len > TRACER_GREGS_SIZE) riov.iov_len = TRACER_GREGS_SIZE;
            pr = vm_read_remote((pid_t)cmd.pid_real, saved, riov.iov_base, riov.iov_len);
          } else {
            pr = raw_ptrace(PTRACE_GETREGSET, (pid_t)cmd.pid_real,
                            (void *)(uintptr_t)k->treg_io.regset_type, &riov);
          }
          if (pr == 0) {
            k->treg_io.len = (uint32_t)riov.iov_len;
#if defined(__x86_64__)
            if (table[slot].synthesized_exit &&
                k->treg_io.regset_type == (uint64_t)NT_PRSTATUS &&
                k->treg_io.len >= 16u * sizeof(uint64_t)) {
              int64_t orig_nr = table[slot].saved_syscall_nr;
              memcpy(k->treg_io.buf + 15u * sizeof(uint64_t), &orig_nr, sizeof(orig_nr));
            }
#endif
            ack = 0;
          } else {
            ack = (errno != 0) ? -errno : -EIO;
          }
        }
      } else if (cmd.kind == TCMD_VSETREGSET && cmd.pid_real > 0u) {
        if (slot < 0 || !table[slot].active || table[slot].pid_real != cmd.pid_real) {
          ack = -ESRCH;
        } else if (tracer_regset_pc_in_window(k->treg_io.regset_type, k->treg_io.buf, k->treg_io.len)) {
          ack = -EIO;
        } else {
          struct iovec wiov = { k->treg_io.buf, (size_t)k->treg_io.len };
          uint64_t saved = tracer_program_regs(&table[slot], k->treg_io.regset_type);
          errno = 0;
          long pr = 0;
          if (saved != 0ULL) {
            if (wiov.iov_len > TRACER_GREGS_SIZE) wiov.iov_len = TRACER_GREGS_SIZE;
            pr = vm_write_remote((pid_t)cmd.pid_real, saved, wiov.iov_base, wiov.iov_len);
          } else {
            pr = raw_ptrace(PTRACE_SETREGSET, (pid_t)cmd.pid_real,
                            (void *)(uintptr_t)k->treg_io.regset_type, &wiov);
          }
          ack = (pr == 0) ? 0 : ((errno != 0) ? -errno : -EIO);
        }
      } else if (cmd.kind == TCMD_COLD_REGS && cmd.pid_real > 0u) {
        if (slot >= 0 && table[slot].active && table[slot].pid_real == cmd.pid_real) ack = -EBUSY;
        else if (hold_state(hs, cmd.pid_real) <= 0) ack = -ESRCH;
        else ack = tracer_read_cold_regs((pid_t)cmd.arg0, &k->cold_regs);
      } else if (cmd.kind == TCMD_VPOKE && cmd.pid_real > 0u) {
        if (slot < 0 || !table[slot].active || table[slot].pid_real != cmd.pid_real) {
          ack = -ESRCH;
        } else {
          long p_req = (cmd.flags != 0u) ? PTRACE_POKETEXT : PTRACE_POKEDATA;
          errno = 0;
          long pr = raw_ptrace(p_req, (pid_t)cmd.pid_real,
                               (void *)(uintptr_t)cmd.arg0, (void *)(uintptr_t)cmd.arg1);
          ack = (pr == 0) ? 0 : ((errno != 0) ? -errno : -EIO);
        }
      } else if (cmd.kind == TCMD_VSETSIGINFO && cmd.pid_real > 0u) {
        if (slot < 0 || !table[slot].active || table[slot].pid_real != cmd.pid_real) {
          ack = -ESRCH;
        } else {
          errno = 0;
          long pr = raw_ptrace(PTRACE_SETSIGINFO, (pid_t)cmd.pid_real, NULL, k->treg_io.buf);
          ack = (pr == 0) ? 0 : ((errno != 0) ? -errno : -EIO);
        }
      }

      if (need_ack) {
        struct trace_ack amsg = { cmd.seq, ack };
        ssize_t aw = write(k->tack_pipe[1], &amsg, sizeof(amsg));
        (void)aw;
      }
    }

    int any_event = 0;
    for (;;) {
      int st = 0;
      pid_t wp = hold_replay(hs, &st);
      if (wp <= 0) {
        wp = waitpid(-1, &st, __WALL | WNOHANG);
        if (wp <= 0) break;
        any_event = 1;
        if (hold_event(hs, wp, st)) continue;
      }
      any_event = 1;

      int idx = -1;
      for (uint32_t i = 0; i < table_cap; i++) {
        if (table[i].active && table[i].pid_real == (uint32_t)wp) { idx = (int)i; break; }
      }
      if (idx < 0 && WIFSTOPPED(st) && ((st >> 16) & 0xff) == PTRACE_EVENT_STOP) {
        idx = tracer_follow_child(&table, &table_cap, 0u, (uint32_t)wp);
      }

      if (hold_own_stop(hs, wp, st) && idx >= 0 && table[idx].vtraced && table[idx].newborn_of == 0u) {
        tracer_hold_over(&table[idx]);
        continue;
      }
      if (idx >= 0 && table[idx].vtraced) {
        tracer_on_wait(k, &table, &table_cap, idx, st);
        continue;
      }

      if (WIFSTOPPED(st)) {
        int ev = (st >> 16) & 0xff;
        int sig = WSTOPSIG(st);
        if (ev == PTRACE_EVENT_EXIT) {
          uint32_t cleaned = 0u;
          if (idx >= 0) {
            cleaned = walk_and_clean_robust_list(wp, table[idx].robust_head);
            table[idx].active = 0;
          }
          struct trace_done_msg dm = { (uint32_t)wp, cleaned };
          ssize_t wr = write(k->tdone_pipe[1], &dm, sizeof(dm));
          (void)wr;
          (void)hold_resume(hs, PTRACE_CONT, wp, 0UL);
        } else {
          uint64_t pass = (ev == 0 && sig != SIGTRAP && sig != (SIGTRAP | 0x80)) ? (uint64_t)sig : 0ULL;
          if (idx < 0) {
            /* Its tracer left while it was running: let go at the first stop. */
            (void)hold_detach(hs, wp, (unsigned long)pass);
          } else if (ev == PTRACE_EVENT_STOP && is_stop_signal(sig)) {
            (void)hold_resume(hs, PTRACE_LISTEN, wp, 0UL);
          } else {
            (void)hold_resume(hs, PTRACE_CONT, wp, (unsigned long)pass);
          }
        }
      } else if (WIFEXITED(st) || WIFSIGNALED(st)) {
        if (idx >= 0) {
          table[idx].active = 0;
          struct trace_done_msg dm = { (uint32_t)wp, 0u };
          ssize_t wr = write(k->tdone_pipe[1], &dm, sizeof(dm));
          (void)wr;
        }
      }
    }

    if (!any_event && running) {
      /* SIGCHLD is blocked everywhere else, so a stop after the last waitpid()
       * ends this wait at once. */
      struct pollfd pfd = { cmd_fd, POLLIN, 0 };
      int hold_ms = hold_tick(hs);
      if (hold_ms < 0 || hold_ms > 200) hold_ms = 200;
      struct timespec ts = { 0, hold_ms * 1000000L };
      (void)ppoll(&pfd, 1, &ts, &wait_mask);
    }
  }

  hold_drain(hs);
  hold_free(hs);

  for (uint32_t i = 0; i < table_cap; i++) {
    if (table[i].active) raw_ptrace(PTRACE_DETACH, (pid_t)table[i].pid_real, NULL, NULL);
  }
  free(table);
  return NULL;
}

/* -------------------------------------------------------------------------
 * Shared-state active/draft publishers (4.5)
 * ------------------------------------------------------------------------- */

static uint64_t sh_align_4k(uint64_t v) {
  return (v + 4095ULL) & ~4095ULL;
}

static void keeper_log_overflow_once(struct keeper_ctx *k, uint32_t bit, const char *msg) {
  if (!k || (k->overflow_logged & bit) != 0u) return;
  k->overflow_logged |= bit;
  fprintf(stderr, "ayana-keeper: %s\n", msg);
}

static int keeper_shstate_alloc_pair(struct keeper_ctx *k, uint64_t bytes,
                                     uint64_t *out_off0, uint64_t *out_off1) {
  if (!k || !k->sh_rw || bytes == 0ULL) return -EINVAL;
  uint64_t off0 = sh_align_4k(k->sh_used);
  uint64_t off1 = sh_align_4k(off0 + bytes);
  uint64_t end  = sh_align_4k(off1 + bytes);
  if (end < off0 || end > k->sh_reserved) {
    keeper_log_overflow_once(k, 1u << 0, "shared-state 16 MB limit reached (-ENOMEM)");
    return -ENOMEM;
  }
  if (end > k->sh_size) {
    if (ftruncate(k->state_fd, (off_t)end) != 0) return -errno;
    void *m = mmap(k->sh_rw, (size_t)end, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_FIXED, k->state_fd, 0);
    if (m == MAP_FAILED) return -errno;
    k->sh_size = end;
    struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
    __atomic_store_n(&hdr->file_size, end, __ATOMIC_RELEASE);
  }
  k->sh_used = end;
  *out_off0 = off0;
  *out_off1 = off1;
  return 0;
}

static void publish_procs_table(struct keeper_ctx *k);
static void publish_vfds_table(struct keeper_ctx *k);
static void publish_ports_table(struct keeper_ctx *k);
static void publish_unix_table(struct keeper_ctx *k);
static int64_t clock_monotonic_ms(void);

static uint32_t proc_rows(const struct keeper_ctx *k, struct ayana_sh_proc *cells) {
  uint32_t cnt = 0u;
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use) continue;
    struct ayana_sh_proc *c = &cells[cnt++];
    memset(c, 0, sizeof(*c));
    c->pid_real = k->procs[i].pid_real;
    c->pid_virt = k->procs[i].pid_virt;
    c->ppid_virt = k->procs[i].ppid_virt;
    c->pgid_virt = k->procs[i].pgid_virt;
    c->sid_virt = k->procs[i].sid_virt;
    c->uid = k->procs[i].uid;
    c->euid = k->procs[i].euid;
    c->suid = k->procs[i].suid;
    c->egid = k->procs[i].egid;
    c->gid = k->procs[i].gid;
    c->flags = k->procs[i].flags;
    memcpy(&c->ns_mnt, &k->procs[i].ns, sizeof(k->procs[i].ns));
  }
  return cnt;
}

static int grow_procs_table(struct keeper_ctx *k) {
  if (!k || k->procs_cap >= k->procs_hard_cap) {
    keeper_log_overflow_once(k, 1u << 1, "procs table hard cap reached (-ENOMEM)");
    return -ENOMEM;
  }
  uint32_t new_cap = k->procs_cap * 2u;
  if (new_cap > k->procs_hard_cap) new_cap = k->procs_hard_cap;
  uint64_t off0 = 0ULL, off1 = 0ULL;
  int gr = keeper_shstate_alloc_pair(k, (uint64_t)new_cap * sizeof(struct ayana_sh_proc), &off0, &off1);
  if (gr < 0) return gr;
  struct keeper_proc_slot *np = (struct keeper_proc_slot *)realloc(
      k->procs, (size_t)new_cap * sizeof(*k->procs));
  if (!np) return -ENOMEM;
  memset(np + k->procs_cap, 0, (size_t)(new_cap - k->procs_cap) * sizeof(*k->procs));
  for (uint32_t i = k->procs_cap; i < new_cap; i++) {
    np[i].pidfd = -1;
    np[i].reserver_cfd = -1;
  }
  k->procs = np;
  k->procs_cap = new_cap;

  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_proc *cells = (struct ayana_sh_proc *)ayana_shstate_writer_begin_grow(
      k->sh_rw, k->sh_size, AYANA_TBL_PROCS, new_cap, off0, off1, &drf);
  if (cells) {
    uint32_t cnt = proc_rows(k, cells);
    ayana_shstate_writer_commit_grow(hdr, AYANA_TBL_PROCS, drf, new_cap, cnt, off0, off1);
  }
  return 0;
}

static int grow_vfds_table(struct keeper_ctx *k) {
  if (!k || k->vfds_cap >= AYANA_KEEPER_HARD_MAX_VFDS) {
    keeper_log_overflow_once(k, 1u << 2, "vfds table hard cap reached (-ENOMEM)");
    return -ENOMEM;
  }
  uint32_t new_cap = k->vfds_cap * 2u;
  if (new_cap > AYANA_KEEPER_HARD_MAX_VFDS) new_cap = AYANA_KEEPER_HARD_MAX_VFDS;
  uint64_t off0 = 0ULL, off1 = 0ULL;
  int gr = keeper_shstate_alloc_pair(k, (uint64_t)new_cap * sizeof(struct ayana_sh_vfd), &off0, &off1);
  if (gr < 0) return gr;
  struct keeper_vfd_slot *nv = (struct keeper_vfd_slot *)realloc(
      k->vfds, (size_t)new_cap * sizeof(*k->vfds));
  if (!nv) return -ENOMEM;
  memset(nv + k->vfds_cap, 0, (size_t)(new_cap - k->vfds_cap) * sizeof(*k->vfds));
  for (uint32_t i = k->vfds_cap; i < new_cap; i++) nv[i].owner_end_fd = -1;
  k->vfds = nv;
  k->vfds_cap = new_cap;

  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_vfd *cells = (struct ayana_sh_vfd *)ayana_shstate_writer_begin_grow(
      k->sh_rw, k->sh_size, AYANA_TBL_VFDS, new_cap, off0, off1, &drf);
  if (cells) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < k->vfds_cap && cnt < new_cap; i++) {
      if (!k->vfds[i].in_use) continue;
      struct ayana_sh_vfd *c = &cells[cnt++];
      memset(c, 0, sizeof(*c));
      c->cookie = k->vfds[i].cookie;
      c->kind = k->vfds[i].kind;
      c->owner_pid = k->vfds[i].owner_vpid;
      c->flags = k->vfds[i].kind == AYANA_VFD_KIND_ROUTE ? k->vfds[i].net_port : k->vfds[i].open_flags;
      snprintf(c->path, sizeof(c->path), "%s", k->vfds[i].path);
    }
    ayana_shstate_writer_commit_grow(hdr, AYANA_TBL_VFDS, drf, new_cap, cnt, off0, off1);
  }
  return 0;
}

static int grow_ports_table(struct keeper_ctx *k) {
  if (!k || k->ports_cap >= AYANA_KEEPER_HARD_MAX_PORTS) {
    keeper_log_overflow_once(k, 1u << 3, "ports table hard cap reached (-ENOMEM)");
    return -ENOMEM;
  }
  uint32_t new_cap = k->ports_cap * 2u;
  if (new_cap > AYANA_KEEPER_HARD_MAX_PORTS) new_cap = AYANA_KEEPER_HARD_MAX_PORTS;
  uint64_t off0 = 0ULL, off1 = 0ULL;
  int gr = keeper_shstate_alloc_pair(k, (uint64_t)new_cap * sizeof(struct ayana_sh_port), &off0, &off1);
  if (gr < 0) return gr;
  struct keeper_port_slot *np = (struct keeper_port_slot *)realloc(
      k->ports, (size_t)new_cap * sizeof(*k->ports));
  if (!np) return -ENOMEM;
  memset(np + k->ports_cap, 0, (size_t)(new_cap - k->ports_cap) * sizeof(*k->ports));
  k->ports = np;
  k->ports_cap = new_cap;

  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_port *dst = (struct ayana_sh_port *)ayana_shstate_writer_begin_grow(
      k->sh_rw, k->sh_size, AYANA_TBL_PORTS, new_cap, off0, off1, &drf);
  if (dst) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < k->ports_cap && cnt < new_cap; i++) {
      if (!k->ports[i].in_use) continue;
      dst[cnt++] = k->ports[i].row;
    }
    ayana_shstate_writer_commit_grow(hdr, AYANA_TBL_PORTS, drf, new_cap, cnt, off0, off1);
  }
  return 0;
}

static int grow_unix_table(struct keeper_ctx *k) {
  if (!k || k->unix_cap >= AYANA_KEEPER_HARD_MAX_UNIX) {
    keeper_log_overflow_once(k, 1u << 4, "unix table hard cap reached (-ENOMEM)");
    return -ENOMEM;
  }
  uint32_t new_cap = k->unix_cap * 2u;
  if (new_cap > AYANA_KEEPER_HARD_MAX_UNIX) new_cap = AYANA_KEEPER_HARD_MAX_UNIX;
  uint64_t off0 = 0ULL, off1 = 0ULL;
  int gr = keeper_shstate_alloc_pair(k, (uint64_t)new_cap * sizeof(struct ayana_sh_unix), &off0, &off1);
  if (gr < 0) return gr;
  struct keeper_unix_slot *nu = (struct keeper_unix_slot *)realloc(
      k->unix_socks, (size_t)new_cap * sizeof(*k->unix_socks));
  if (!nu) return -ENOMEM;
  memset(nu + k->unix_cap, 0, (size_t)(new_cap - k->unix_cap) * sizeof(*k->unix_socks));
  k->unix_socks = nu;
  k->unix_cap = new_cap;

  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_unix *dst = (struct ayana_sh_unix *)ayana_shstate_writer_begin_grow(
      k->sh_rw, k->sh_size, AYANA_TBL_UNIX, new_cap, off0, off1, &drf);
  if (dst) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < k->unix_cap && cnt < new_cap; i++) {
      if (!k->unix_socks[i].in_use) continue;
      dst[cnt++] = k->unix_socks[i].row;
    }
    ayana_shstate_writer_commit_grow(hdr, AYANA_TBL_UNIX, drf, new_cap, cnt, off0, off1);
  }
  return 0;
}

static int grow_waiters_table(struct keeper_ctx *k) {
  if (!k || k->waiters_cap >= AYANA_KEEPER_HARD_MAX_WAITERS) {
    keeper_log_overflow_once(k, 1u << 5, "waiters table hard cap reached (-ENOMEM)");
    return -ENOMEM;
  }
  uint32_t new_cap = k->waiters_cap * 2u;
  if (new_cap > AYANA_KEEPER_HARD_MAX_WAITERS) new_cap = AYANA_KEEPER_HARD_MAX_WAITERS;
  struct cleanup_waiter *nw = (struct cleanup_waiter *)realloc(
      k->waiters, (size_t)new_cap * sizeof(*k->waiters));
  if (!nw) return -ENOMEM;
  memset(nw + k->waiters_cap, 0, (size_t)(new_cap - k->waiters_cap) * sizeof(*k->waiters));
  k->waiters = nw;
  k->waiters_cap = new_cap;
  return 0;
}

static void publish_procs_table(struct keeper_ctx *k) {
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_proc *cells = (struct ayana_sh_proc *)ayana_shstate_writer_begin_draft(
      k->sh_rw, k->sh_size, AYANA_TBL_PROCS, &drf);
  if (!cells) return;
  uint32_t cnt = proc_rows(k, cells);
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_PROCS, drf, cnt);
}

static void publish_vfds_table(struct keeper_ctx *k) {
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_vfd *cells = (struct ayana_sh_vfd *)ayana_shstate_writer_begin_draft(
      k->sh_rw, k->sh_size, AYANA_TBL_VFDS, &drf);
  if (!cells) return;
  uint32_t cnt = 0u;
  for (uint32_t i = 0; i < k->vfds_cap; i++) {
    if (!k->vfds[i].in_use) continue;
    struct ayana_sh_vfd *c = &cells[cnt++];
    memset(c, 0, sizeof(*c));
    c->cookie = k->vfds[i].cookie;
    c->kind = k->vfds[i].kind;
    c->owner_pid = k->vfds[i].owner_vpid;
    c->flags = k->vfds[i].kind == AYANA_VFD_KIND_ROUTE ? k->vfds[i].net_port : k->vfds[i].open_flags;
    snprintf(c->path, sizeof(c->path), "%s", k->vfds[i].path);
  }
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_VFDS, drf, cnt);
}

static void publish_ports_table(struct keeper_ctx *k) {
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_port *dst = (struct ayana_sh_port *)ayana_shstate_writer_begin_draft(
      k->sh_rw, k->sh_size, AYANA_TBL_PORTS, &drf);
  if (!dst) return;
  uint32_t cnt = 0u;
  for (uint32_t i = 0; i < k->ports_cap && cnt < k->ports_cap; i++) {
    if (!k->ports[i].in_use) continue;
    dst[cnt++] = k->ports[i].row;
  }
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_PORTS, drf, cnt);
}

static int upsert_port_row(struct keeper_ctx *k, const struct ayana_sh_port *row) {
  if (!row || row->virt_port == 0u || row->real_port == 0u) return -EINVAL;
  int slot = -1;
  for (uint32_t i = 0; i < k->ports_cap; i++) {
    if (k->ports[i].in_use &&
        k->ports[i].row.ns_net == row->ns_net &&
        k->ports[i].row.proto == row->proto &&
        k->ports[i].row.virt_port == row->virt_port &&
        ((k->ports[i].row.flags & (AYANA_PORT_F_IPV6 | AYANA_PORT_F_WILDCARD)) ==
         (row->flags & (AYANA_PORT_F_IPV6 | AYANA_PORT_F_WILDCARD))) &&
        memcmp(k->ports[i].row.addr, row->addr, 16u) == 0) {
      slot = (int)i;
      break;
    }
    if (!k->ports[i].in_use && slot < 0) slot = (int)i;
  }
  if (slot < 0) {
    uint32_t old_cap = k->ports_cap;
    int gr = grow_ports_table(k);
    if (gr < 0) return gr;
    slot = (int)old_cap;
  }
  k->ports[slot].in_use = 1;
  k->ports[slot].row = *row;
  publish_ports_table(k);
  return 0;
}

/* A socket can outlive who gave it its port or name: a server whose starter has ended. What nobody uses any
 * more is let go of; `owner` = 0 looks through all of a further network. */
#define SEEN_FOR_MS 2000
static void remove_ports_for_pid(struct keeper_ctx *k, uint32_t owner_pid) {
  const int64_t now = clock_monotonic_ms();
  int changed = 0;
  for (uint32_t i = 0; i < k->ports_cap; i++) {
    struct keeper_port_slot *p = &k->ports[i];
    if (!p->in_use || (p->row.flags & AYANA_PORT_F_SYSTEM) != 0u) continue;
    const int his = owner_pid != 0u && p->row.owner_pid == owner_pid;
    const int any = p->row.owner_pid == 0u || (owner_pid == 0u && (p->row.flags & AYANA_PORT_F_OWN) != 0u);
    if (!his && (!any || now - p->seen < SEEN_FOR_MS)) continue;
    p->seen = now;
    if (net_port_used(p->row.proto, p->row.real_port)) { if (his) p->row.owner_pid = 0u; continue; }
    p->in_use = 0;
    changed = 1;
  }
  if (changed) publish_ports_table(k);
}

static struct keeper_port_slot *free_port_slot(struct keeper_ctx *k) {
  for (uint32_t i = 0u; i < k->ports_cap; i++) if (!k->ports[i].in_use) return &k->ports[i];
  const uint32_t old = k->ports_cap;
  return grow_ports_table(k) < 0 ? NULL : &k->ports[old];
}

/* The port of the phone behind `*port` of the network `ns`; it stays the same for as long as somebody uses
 * it. `*port` = 0: any that is free there. */
static int own_port(struct keeper_ctx *k, uint32_t ns, uint32_t proto, uint32_t owner, uint16_t *port, uint16_t *real) {
  enum { ANY_FROM = 32768, ANY_TO = 60999, REAL_FROM = 20000, REAL_TO = 32767 }; /* the kernel gives nobody these on its own */
  static uint8_t taken[2][8192]; /* there, and of the phone */
  uint32_t used = 0u;
  if (ns <= 1u || (proto != AYANA_PORT_PROTO_TCP && proto != AYANA_PORT_PROTO_UDP)) return -EINVAL;
  for (int look = 0; look < 2; look++) {
    memset(taken, 0, sizeof(taken));
    used = 0u;
    for (uint32_t i = 0u; i < k->ports_cap; i++) {
      struct keeper_port_slot *p = &k->ports[i];
      if (!p->in_use || p->row.proto != proto) continue;
      used++;
      taken[1][p->row.real_port >> 3] |= (uint8_t)(1u << (p->row.real_port & 7u));
      if (p->row.ns_net != ns) continue;
      taken[0][p->row.virt_port >> 3] |= (uint8_t)(1u << (p->row.virt_port & 7u));
      if (p->row.virt_port != *port) continue;
      *real = p->row.real_port;
      p->seen = clock_monotonic_ms();
      return 0;
    }
    if (look == 0) {
      if (k->ports_look_at < 512u) k->ports_look_at = 512u;
      if (used < k->ports_look_at) break;
      remove_ports_for_pid(k, 0u);
    } else {
      k->ports_look_at = used * 2u;
    }
  }
  uint16_t virt = *port, r = 0u;
  for (uint32_t n = 0u; virt == 0u && n <= ANY_TO - ANY_FROM; n++) {
    k->next_port = (k->next_port < ANY_FROM || k->next_port >= ANY_TO) ? ANY_FROM : (uint16_t)(k->next_port + 1u);
    if (!(taken[0][k->next_port >> 3] & (1u << (k->next_port & 7u)))) virt = k->next_port;
  }
  for (uint32_t n = 0u; r == 0u && n <= REAL_TO - REAL_FROM; n++) {
    k->next_real_port = (k->next_real_port < REAL_FROM || k->next_real_port >= REAL_TO) ? REAL_FROM : (uint16_t)(k->next_real_port + 1u);
    if (!(taken[1][k->next_real_port >> 3] & (1u << (k->next_real_port & 7u))) && !net_port_used(proto, k->next_real_port)) r = k->next_real_port;
  }
  struct keeper_port_slot *slot = (virt && r) ? free_port_slot(k) : NULL;
  if (!slot) return -EADDRINUSE;
  memset(slot, 0, sizeof(*slot));
  slot->in_use = 1;
  slot->seen = clock_monotonic_ms();
  slot->row.ns_net = ns;
  slot->row.proto = proto;
  slot->row.flags = AYANA_PORT_F_OWN;
  slot->row.owner_pid = owner;
  slot->row.virt_port = virt;
  slot->row.real_port = r;
  publish_ports_table(k);
  *port = virt;
  *real = r;
  return 0;
}

static void seed_dns_proxy_ports(struct keeper_ctx *k, const struct ayana_keeper_cfg *cfg) {
  if (!cfg || (cfg->dns_udp_port == 0u && cfg->dns_tcp_port == 0u)) return;
  const char *ip_str = (cfg->dns_ip && cfg->dns_ip[0] != '\0') ? cfg->dns_ip : "127.0.0.35";
  uint8_t ip4[4] = { 127, 0, 0, 35 };
  if (inet_pton(AF_INET, ip_str, ip4) != 1) {
    ip4[0] = 127; ip4[1] = 0; ip4[2] = 0; ip4[3] = 35;
  }
  if (cfg->dns_udp_port != 0u) {
    struct ayana_sh_port p;
    memset(&p, 0, sizeof(p));
    p.ns_net = 1u;
    p.proto = AYANA_PORT_PROTO_UDP;
    p.flags = AYANA_PORT_F_SYSTEM;
    p.virt_port = 53u;
    p.real_port = cfg->dns_udp_port;
    memcpy(p.addr, ip4, 4u);
    upsert_port_row(k, &p);
  }
  if (cfg->dns_tcp_port != 0u) {
    struct ayana_sh_port p;
    memset(&p, 0, sizeof(p));
    p.ns_net = 1u;
    p.proto = AYANA_PORT_PROTO_TCP;
    p.flags = AYANA_PORT_F_SYSTEM;
    p.virt_port = 53u;
    p.real_port = cfg->dns_tcp_port;
    memcpy(p.addr, ip4, 4u);
    upsert_port_row(k, &p);
  }
}

static void publish_unix_table(struct keeper_ctx *k) {
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_unix *dst = (struct ayana_sh_unix *)ayana_shstate_writer_begin_draft(
      k->sh_rw, k->sh_size, AYANA_TBL_UNIX, &drf);
  if (!dst) return;
  uint32_t cnt = 0u;
  for (uint32_t i = 0; i < k->unix_cap && cnt < k->unix_cap; i++) {
    if (!k->unix_socks[i].in_use) continue;
    dst[cnt++] = k->unix_socks[i].row;
  }
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_UNIX, drf, cnt);
}

static int upsert_unix_row(struct keeper_ctx *k, uint32_t ns_net, uint32_t owner_pid,
                           const char *vname, uint16_t vlen,
                           char out_real[AYANA_UNIX_RNAME_MAX], uint16_t *out_rlen) {
  if (!vname || vlen == 0u || vlen > AYANA_UNIX_VNAME_MAX) return -EINVAL;
  int slot = -1;
  for (uint32_t i = 0; i < k->unix_cap; i++) {
    if (k->unix_socks[i].in_use &&
        k->unix_socks[i].row.ns_net == ns_net &&
        k->unix_socks[i].row.virt_len == vlen &&
        memcmp(k->unix_socks[i].row.virt_name, vname, vlen) == 0) {
      slot = (int)i;
      break;
    }
    if (!k->unix_socks[i].in_use && slot < 0) slot = (int)i;
  }
  if (slot < 0) {
    uint32_t old_cap = k->unix_cap;
    int gr = grow_unix_table(k);
    if (gr < 0) return gr;
    slot = (int)old_cap;
  }
  if (!k->unix_socks[slot].in_use) {
    memset(&k->unix_socks[slot], 0, sizeof(k->unix_socks[slot]));
    k->unix_socks[slot].in_use = 1;
    k->unix_socks[slot].row.ns_net = ns_net;
    k->unix_socks[slot].row.owner_pid = owner_pid;
    k->unix_socks[slot].row.virt_len = vlen;
    memcpy(k->unix_socks[slot].row.virt_name, vname, vlen);
    uint32_t seq = ++k->next_unix_seq;
    int rn = snprintf(k->unix_socks[slot].row.real_name, AYANA_UNIX_RNAME_MAX,
                      "ay%llu_%u", (unsigned long long)(k->container_id & 0xffffULL), seq);
    if (rn <= 0 || rn >= (int)AYANA_UNIX_RNAME_MAX) rn = (int)AYANA_UNIX_RNAME_MAX - 1;
    k->unix_socks[slot].row.real_len = (uint16_t)rn;
    publish_unix_table(k);
  } else {
    k->unix_socks[slot].row.owner_pid = owner_pid;
    publish_unix_table(k);
  }
  if (out_real) memcpy(out_real, k->unix_socks[slot].row.real_name, k->unix_socks[slot].row.real_len);
  if (out_rlen) *out_rlen = k->unix_socks[slot].row.real_len;
  return 0;
}

static void remove_unix_for_pid(struct keeper_ctx *k, uint32_t owner_pid) {
  if (owner_pid == 0u) return;
  const int64_t now = clock_monotonic_ms();
  int removed = 0;
  for (uint32_t i = 0; i < k->unix_cap; i++) {
    struct keeper_unix_slot *u = &k->unix_socks[i];
    if (!u->in_use || (u->row.owner_pid != owner_pid && (u->row.owner_pid != 0u || now - u->seen < SEEN_FOR_MS))) continue;
    u->seen = now;
    if (net_name_used(u->row.real_name, u->row.real_len)) { u->row.owner_pid = 0u; continue; }
    u->in_use = 0;
    removed = 1;
  }
  if (removed) publish_unix_table(k);
}

/* The network `ns` has ended. */
static void net_ns_end(struct keeper_ctx *k, uint32_t ns) {
  for (uint32_t i = 0u; i < k->ports_cap; i++) if (k->ports[i].in_use && k->ports[i].row.ns_net == ns) k->ports[i].in_use = 0;
  for (uint32_t i = 0u; i < k->unix_cap; i++) if (k->unix_socks[i].in_use && k->unix_socks[i].row.ns_net == ns) k->unix_socks[i].in_use = 0;
  publish_ports_table(k);
  publish_unix_table(k);
}

/* -------------------------------------------------------------------------
 * Hard-link store (/.ayana/hl/) with atomic RENAME_EXCHANGE, serialized
 * nlink updates, and startup orphan recount (execution-model section 11).
 * ------------------------------------------------------------------------- */
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2u
#endif
#define HL_VPREFIX "/.ayana/hl/"
#define HL_VPREFIX_LEN 11u

static int ensure_real_dir_nofollow(const char *path) {
  if (mkdir(path, 0700) != 0 && errno != EEXIST) return -errno;
  struct stat st;
  if (lstat(path, &st) != 0) return -errno;
  if (S_ISLNK(st.st_mode)) return -ELOOP;
  if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
  return 0;
}

static int hl_ensure_store_dir(const struct keeper_ctx *k, char out_dir[640]) {
  if (!k || k->root_real[0] == '\0') return -EINVAL;
  char top[600];
  int n1 = snprintf(top, sizeof(top), "%s/.ayana", k->root_real);
  if (n1 <= 0 || (size_t)n1 >= sizeof(top)) return -ENAMETOOLONG;
  int rc1 = ensure_real_dir_nofollow(top);
  if (rc1 < 0) return rc1;
  int n2 = snprintf(out_dir, 640u, "%s/hl", top);
  if (n2 <= 0 || n2 >= 640) return -ENAMETOOLONG;
  return ensure_real_dir_nofollow(out_dir);
}

static uint32_t hl_read_nlink(const char *store_path) {
  struct ayana_xattr_meta m;
  ssize_t r = lgetxattr(store_path, AYANA_XATTR_META_NAME, &m, sizeof(m));
  if (r == (ssize_t)sizeof(m) && m.magic == AYANA_XATTR_META_MAGIC &&
      (m.flags & AYANA_META_F_HAS_NLINK) != 0u) {
    return m.nlink;
  }
  return 1u;
}

static void hl_write_nlink(const char *store_path, uint32_t nlink) {
  struct ayana_xattr_meta m;
  ssize_t r = lgetxattr(store_path, AYANA_XATTR_META_NAME, &m, sizeof(m));
  if (r != (ssize_t)sizeof(m) || m.magic != AYANA_XATTR_META_MAGIC) {
    memset(&m, 0, sizeof(m));
    m.magic = AYANA_XATTR_META_MAGIC;
  }
  m.flags |= AYANA_META_F_HAS_NLINK;
  m.nlink = nlink;
  (void)lsetxattr(store_path, AYANA_XATTR_META_NAME, &m, sizeof(m), 0);
}

static int hl_is_valid_id(const char *id) {
  if (!id || id[0] == '\0') return 0;
  for (size_t i = 0; id[i] != '\0'; i++) {
    char c = id[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
          (c >= 'A' && c <= 'F') || c == '_')) {
      return 0;
    }
    if (i > 40u) return 0;
  }
  return 1;
}

static int hl_do_link(struct keeper_ctx *k, const char *old_real, const char *new_real,
                      uint32_t flags, uint32_t *out_nlink) {
  if (!k || !old_real || !new_real || old_real[0] != '/' || new_real[0] != '/') return -EINVAL;
  struct stat st_new;
  if (lstat(new_real, &st_new) == 0) return -EEXIST;

  struct stat st_old;
  if (lstat(old_real, &st_old) != 0) return -errno;

  char store_dir[640];
  int drc = hl_ensure_store_dir(k, store_dir);
  if (drc < 0) return drc;

  if (S_ISLNK(st_old.st_mode)) {
    char tgt[512];
    ssize_t tn = readlink(old_real, tgt, sizeof(tgt) - 1u);
    if (tn < 0) return -errno;
    tgt[tn] = '\0';
    if ((size_t)tn > HL_VPREFIX_LEN && strncmp(tgt, HL_VPREFIX, HL_VPREFIX_LEN) == 0 &&
        hl_is_valid_id(tgt + HL_VPREFIX_LEN)) {
      char store_real[768];
      int sn = snprintf(store_real, sizeof(store_real), "%s/%s", store_dir, tgt + HL_VPREFIX_LEN);
      if (sn <= 0 || (size_t)sn >= sizeof(store_real)) return -ENAMETOOLONG;
      struct stat st_s;
      if (lstat(store_real, &st_s) != 0) return -ENOENT;
      if (symlink(tgt, new_real) != 0) return -errno;
      uint32_t nl = hl_read_nlink(store_real) + 1u;
      hl_write_nlink(store_real, nl);
      if (out_nlink) *out_nlink = nl;
      return 0;
    }
    if ((flags & AT_SYMLINK_FOLLOW) == 0u) {
      if (symlink(tgt, new_real) != 0) return -errno;
      if (out_nlink) *out_nlink = 1u;
      return 0;
    }
    return -EXDEV;
  }

  if (!S_ISREG(st_old.st_mode)) return -EPERM;

  char id_buf[48];
  char vtarget[64];
  char store_real[768];
  for (int tries = 0; tries < 16; tries++) {
    uint32_t seq = ++k->next_hl_seq;
    snprintf(id_buf, sizeof(id_buf), "%04x_%08x",
             (unsigned)(k->container_id & 0xffffULL), (unsigned)seq);
    snprintf(vtarget, sizeof(vtarget), "%s%s", HL_VPREFIX, id_buf);
    int sn = snprintf(store_real, sizeof(store_real), "%s/%s", store_dir, id_buf);
    if (sn <= 0 || (size_t)sn >= sizeof(store_real)) return -ENAMETOOLONG;
    if (symlink(vtarget, store_real) == 0) break;
    if (errno != EEXIST) return -errno;
    if (tries == 15) return -EEXIST;
  }

  long er = syscall(__NR_renameat2, AT_FDCWD, old_real, AT_FDCWD, store_real, RENAME_EXCHANGE);
  if (er != 0) {
    int err = -errno;
    unlink(store_real);
    return err;
  }

  if (symlink(vtarget, new_real) != 0) {
    int err = -errno;
    hl_write_nlink(store_real, 1u);
    return err;
  }

  hl_write_nlink(store_real, 2u);
  if (out_nlink) *out_nlink = 2u;
  return 0;
}

static int hl_do_unlink(struct keeper_ctx *k, const char *vtarget, uint32_t *out_nlink) {
  if (!k || !vtarget || strncmp(vtarget, HL_VPREFIX, HL_VPREFIX_LEN) != 0) return -EINVAL;
  const char *id = vtarget + HL_VPREFIX_LEN;
  if (!hl_is_valid_id(id)) return -EINVAL;
  char store_real[768];
  int sn = snprintf(store_real, sizeof(store_real), "%s/.ayana/hl/%s", k->root_real, id);
  if (sn <= 0 || (size_t)sn >= sizeof(store_real)) return -ENAMETOOLONG;

  struct stat st;
  if (lstat(store_real, &st) != 0) {
    if (out_nlink) *out_nlink = 0u;
    return 0;
  }
  uint32_t nl = hl_read_nlink(store_real);
  if (nl <= 1u) {
    unlink(store_real);
    if (out_nlink) *out_nlink = 0u;
    return 0;
  }
  nl -= 1u;
  hl_write_nlink(store_real, nl);
  if (out_nlink) *out_nlink = nl;
  return 0;
}

struct hl_recount_item {
  char     id[48];
  uint32_t count;
};

#define POINT_NAME(path, flags) &path[1],
static const char *const g_mount_points[] = { AYANA_ANDROID_MOUNTS(POINT_NAME) };
#undef POINT_NAME
#define N_MOUNT_POINTS (sizeof(g_mount_points) / sizeof(g_mount_points[0]))

static int is_mount_point_name(const char *name) {
  for (size_t i = 0u; i < N_MOUNT_POINTS; i++) if (strcmp(name, g_mount_points[i]) == 0) return 1;
  return 0;
}

/* Removes what an image may bring along in a directory that is covered by a mount: directories,
 * links and empty files. 1 when nothing is left. */
static int empty_covered_dir(int dfd, const char *name, int depth) {
  int fd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return 0;
  DIR *d = fdopendir(fd);
  if (!d) { close(fd); return 0; }
  int left = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    struct stat st;
    int gone = 0;
    if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) gone = 0;
    else if (S_ISDIR(st.st_mode)) {
      gone = depth < 8 && empty_covered_dir(fd, de->d_name, depth + 1) && unlinkat(fd, de->d_name, AT_REMOVEDIR) == 0;
    } else if (S_ISLNK(st.st_mode) || (S_ISREG(st.st_mode) && st.st_size == 0)) {
      gone = unlinkat(fd, de->d_name, 0) == 0;
    }
    if (!gone) left = 1;
  }
  closedir(d);
  return !left;
}

static int close_mount_point(int rfd, dev_t dev, const char *name) {
  struct stat st;
  if (fstatat(rfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
    return errno == ENOENT && mkdirat(rfd, name, 0) == 0;
  }
  if (!S_ISDIR(st.st_mode) || st.st_dev != dev) return 0;
  if ((st.st_mode & 07777u) == 0u) return 1;
  return empty_covered_dir(rfd, name, 0) && fchmodat(rfd, name, 0, 0) == 0;
}

/* The mount points in the root of the container (AYANA_ANDROID_MOUNTS), and what is behind
 * /dev/shm. A root user passes through a closed directory, so there nothing is closed. */
static void keeper_prepare_mount_points(struct keeper_ctx *k) {
  if (k->root_real[0] == '\0' || strcmp(k->root_real, "/") == 0) return;
  int rfd = open(k->root_real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  struct stat st;
  if (rfd < 0) return;
  (void)mkdirat(rfd, ".ayana", 0700);
  const char *shm = &AYANA_SHM_DIR[1];
  if ((fstatat(rfd, shm, &st, AT_SYMLINK_NOFOLLOW) != 0 && renameat(rfd, "dev/shm", rfd, shm) != 0 &&
       mkdirat(rfd, shm, 0777) != 0) || fchmodat(rfd, shm, 01777, 0) != 0) {
    fprintf(stderr, "ayana-keeper: no room behind /dev/shm: %s\n", strerror(errno));
  }
  int all = geteuid() != 0 && fstat(rfd, &st) == 0;
  for (size_t i = 0u; all && i < N_MOUNT_POINTS; i++) {
    if (!close_mount_point(rfd, st.st_dev, g_mount_points[i])) {
      fprintf(stderr, "ayana-keeper: /%s of the container is not empty: paths are looked up the slow way\n",
              g_mount_points[i]);
      all = 0;
    }
  }
  close(rfd);
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  if (all) hdr->flags |= AYANA_SHSTATE_F_POINTS_CLOSED;
  else hdr->flags &= ~AYANA_SHSTATE_F_POINTS_CLOSED;
}

static void hl_walk_count(const char *dir_path, struct hl_recount_item *items,
                          size_t item_cnt, int depth, int *incomplete) {
  if (depth > 32) {
    *incomplete = 1;
    return;
  }
  DIR *d = opendir(dir_path);
  if (!d) {
    *incomplete = 1;
    return;
  }
  struct dirent *de;
  for (;;) {
    errno = 0;
    de = readdir(d);
    if (!de) {
      if (errno != 0) *incomplete = 1;
      break;
    }
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    if (depth == 0 && (strcmp(de->d_name, ".ayana") == 0 || is_mount_point_name(de->d_name))) continue;
    char child[1024];
    int cn = snprintf(child, sizeof(child), "%s/%s", dir_path, de->d_name);
    if (cn <= 0 || (size_t)cn >= sizeof(child)) {
      *incomplete = 1;
      continue;
    }
    struct stat st;
    if (lstat(child, &st) != 0) {
      *incomplete = 1;
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      hl_walk_count(child, items, item_cnt, depth + 1, incomplete);
    } else if (S_ISLNK(st.st_mode)) {
      char tgt[128];
      ssize_t tn = readlink(child, tgt, sizeof(tgt) - 1u);
      if (tn < 0) {
        *incomplete = 1;
      } else if (tn > (ssize_t)HL_VPREFIX_LEN && strncmp(tgt, HL_VPREFIX, HL_VPREFIX_LEN) == 0) {
        tgt[tn] = '\0';
        const char *id = tgt + HL_VPREFIX_LEN;
        for (size_t i = 0; i < item_cnt; i++) {
          if (strcmp(items[i].id, id) == 0) {
            items[i].count++;
            break;
          }
        }
      }
    }
  }
  closedir(d);
}

static void hl_recount_store(struct keeper_ctx *k) {
  if (!k || k->root_real[0] == '\0') return;
  char store_dir[640];
  int sn = snprintf(store_dir, sizeof(store_dir), "%s/.ayana/hl", k->root_real);
  if (sn <= 0 || (size_t)sn >= sizeof(store_dir)) return;

  DIR *d = opendir(store_dir);
  if (!d) return;
  struct hl_recount_item *items = NULL;
  size_t cnt = 0, cap = 0;
  int incomplete = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    if (!hl_is_valid_id(de->d_name)) continue;
    if (cnt == cap) {
      size_t ncap = cap ? cap * 2u : 32u;
      struct hl_recount_item *ni = (struct hl_recount_item *)realloc(items, ncap * sizeof(*ni));
      if (!ni) { incomplete = 1; break; }
      items = ni;
      cap = ncap;
    }
    memset(&items[cnt], 0, sizeof(items[cnt]));
    snprintf(items[cnt].id, sizeof(items[cnt].id), "%.47s", de->d_name);
    const char *us = strchr(de->d_name, '_');
    if (us) {
      uint32_t s = (uint32_t)strtoul(us + 1, NULL, 16);
      if (s > k->next_hl_seq) k->next_hl_seq = s;
    }
    cnt++;
  }
  closedir(d);
  if (cnt == 0) { free(items); return; }

  hl_walk_count(k->root_real, items, cnt, 0, &incomplete);
  pthread_mutex_lock(&k->hl_mu);
  if (k->hl_mutated) incomplete = 1;
  for (size_t i = 0; i < cnt; i++) {
    char sp[768];
    snprintf(sp, sizeof(sp), "%s/%s", store_dir, items[i].id);
    if (incomplete) {
      if (items[i].count > hl_read_nlink(sp)) {
        hl_write_nlink(sp, items[i].count);
      }
    } else if (items[i].count == 0u) {
      unlink(sp);
    } else {
      hl_write_nlink(sp, items[i].count);
    }
  }
  pthread_mutex_unlock(&k->hl_mu);
  free(items);
}

static void *hl_recount_thread_main(void *arg) {
  hl_recount_store((struct keeper_ctx *)arg);
  return NULL;
}

static int hl_store_has_entries(const struct keeper_ctx *k) {
  if (!k || k->root_real[0] == '\0') return 0;
  char store_dir[640];
  int sn = snprintf(store_dir, sizeof(store_dir), "%s/.ayana/hl", k->root_real);
  if (sn <= 0 || (size_t)sn >= sizeof(store_dir)) return 0;
  struct stat st;
  if (lstat(store_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
  DIR *d = opendir(store_dir);
  if (!d) return 0;
  int found = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0 && hl_is_valid_id(de->d_name)) {
      found = 1;
      break;
    }
  }
  closedir(d);
  return found;
}

/* -------------------------------------------------------------------------
 * Persistent code-cache learned syscall site store (/.ayana/cache/)
 * (execution-model section 4.8: single-writer atomic rename in keeper).
 * ------------------------------------------------------------------------- */
static int cache_learn_site(struct keeper_ctx *k, uint64_t dev, uint64_t ino,
                            uint64_t fsize, uint64_t ctime_sec, uint64_t site_off,
                            uint32_t *out_total) {
  if (!k || k->root_real[0] == '\0' || (site_off & 3ULL) != 0ULL) return -EINVAL;
  char top[1024], cdir[1088];
  int n1 = snprintf(top, sizeof(top), "%s/.ayana", k->root_real);
  if (n1 <= 0 || (size_t)n1 >= sizeof(top)) return -ENAMETOOLONG;
  int rc1 = ensure_real_dir_nofollow(top);
  if (rc1 < 0) return rc1;
  int n2 = snprintf(cdir, sizeof(cdir), "%s/cache", top);
  if (n2 <= 0 || (size_t)n2 >= sizeof(cdir)) return -ENAMETOOLONG;
  int rc2 = ensure_real_dir_nofollow(cdir);
  if (rc2 < 0) return rc2;

  char final_p[1280], tmp_p[1344];
  int fn = snprintf(final_p, sizeof(final_p), "%s/%llx_%llx_%llx_%llx.sites",
                    cdir, (unsigned long long)dev, (unsigned long long)ino,
                    (unsigned long long)fsize, (unsigned long long)ctime_sec);
  if (fn <= 0 || (size_t)fn >= sizeof(final_p)) return -ENAMETOOLONG;
  uint32_t tseq = ++k->next_cache_tmp_seq;
  int tn = snprintf(tmp_p, sizeof(tmp_p), "%s.tmp.%d.%u", final_p, (int)getpid(), tseq);
  if (tn <= 0 || (size_t)tn >= sizeof(tmp_p)) return -ENAMETOOLONG;

  const uint32_t max_sites = 4096u;
  uint64_t *sites = (uint64_t *)malloc((size_t)max_sites * sizeof(uint64_t));
  if (!sites) return -ENOMEM;
  uint32_t count = 0u;
  int rfd = open(final_p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (rfd >= 0) {
    struct ayana_cache_file_hdr ch;
    if (read(rfd, &ch, sizeof(ch)) == (ssize_t)sizeof(ch) &&
        ch.magic == 0x41594343u && ch.version == 1u &&
        ch.dev == dev && ch.ino == ino && ch.size == fsize && ch.ctime_sec == ctime_sec) {
      uint32_t to_read = (ch.site_count < max_sites) ? ch.site_count : max_sites;
      ssize_t rn = read(rfd, sites, (size_t)to_read * sizeof(uint64_t));
      if (rn > 0) count = (uint32_t)((size_t)rn / sizeof(uint64_t));
    }
    close(rfd);
  }

  for (uint32_t i = 0; i < count; i++) {
    if (sites[i] == site_off) {
      if (out_total) *out_total = count;
      free(sites);
      return 0;
    }
  }
  if (count >= max_sites) {
    free(sites);
    return -ENOMEM;
  }
  sites[count++] = site_off;

  int wfd = open(tmp_p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (wfd < 0) {
    int err = -errno;
    free(sites);
    return err;
  }
  struct ayana_cache_file_hdr ch;
  memset(&ch, 0, sizeof(ch));
  ch.magic = 0x41594343u;
  ch.version = 1u;
  ch.dev = dev;
  ch.ino = ino;
  ch.size = fsize;
  ch.ctime_sec = ctime_sec;
  ch.site_count = count;
  ssize_t w1 = write(wfd, &ch, sizeof(ch));
  ssize_t w2 = write(wfd, sites, (size_t)count * sizeof(uint64_t));
  close(wfd);
  free(sites);
  if (w1 != (ssize_t)sizeof(ch) || w2 != (ssize_t)((size_t)count * sizeof(uint64_t))) {
    unlink(tmp_p);
    return -EIO;
  }
  if (rename(tmp_p, final_p) != 0) {
    int err = -errno;
    unlink(tmp_p);
    return err;
  }
  if (out_total) *out_total = count;
  return 0;
}

/* Puts `n` cells into a table of the shared state, which grows for them. */
static int publish_cells(struct keeper_ctx *k, uint32_t table, const void *cells, uint32_t cell, uint32_t n) {
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u, cap = hdr->tables[table].capacity;
  if (n <= cap) {
    void *to = ayana_shstate_writer_begin_draft(k->sh_rw, k->sh_size, table, &drf);
    if (!to) return -EIO;
    if (n) memcpy(to, cells, (size_t)n * cell);
    ayana_shstate_writer_commit_draft(hdr, table, drf, n);
    return 0;
  }
  while (cap < n) cap *= 2u;
  uint64_t off0 = 0ULL, off1 = 0ULL;
  int rc = keeper_shstate_alloc_pair(k, (uint64_t)cap * cell, &off0, &off1);
  if (rc < 0) return rc;
  void *to = ayana_shstate_writer_begin_grow(k->sh_rw, k->sh_size, table, cap, off0, off1, &drf);
  if (!to) return -EIO;
  memcpy(to, cells, (size_t)n * cell);
  ayana_shstate_writer_commit_grow(hdr, table, drf, cap, n, off0, off1);
  return 0;
}

static int send_reply_io(int cfd, const struct ayana_keeper_rep *rep,
                         const void *payload, uint32_t payload_len, int send_fd) {
  struct iovec iov[2];
  iov[0].iov_base = (void *)(uintptr_t)rep;
  iov[0].iov_len = sizeof(*rep);
  size_t cnt = 1u;
  if (payload && payload_len > 0u) {
    iov[1].iov_base = (void *)(uintptr_t)payload;
    iov[1].iov_len = payload_len;
    cnt = 2u;
  }

  union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(sizeof(int))];
  } u;
  memset(&u, 0, sizeof(u));

  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = iov;
  msg.msg_iovlen = cnt;
  if (send_fd >= 0) {
    msg.msg_control = u.buf;
    msg.msg_controllen = sizeof(u.buf);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &send_fd, sizeof(int));
  }
  return (sendmsg(cfd, &msg, MSG_NOSIGNAL) >= (ssize_t)sizeof(*rep)) ? 0 : -1;
}

static void wake_cleanup_waiters(struct keeper_ctx *k, uint32_t pid_real) {
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  for (uint32_t i = 0; i < k->waiters_cap; i++) {
    if (!k->waiters[i].in_use || k->waiters[i].wait_pid_real != pid_real) continue;
    struct ayana_keeper_rep rep;
    memset(&rep, 0, sizeof(rep));
    rep.magic = AYANA_KEEPER_MAGIC;
    rep.version = AYANA_KEEPER_VERSION;
    rep.seq = k->waiters[i].req_seq;
    rep.status = 0;
    rep.shstate_seq = hdr->global_seq;
    send_reply_io(k->waiters[i].client_fd, &rep, NULL, 0u, -1);
    k->waiters[i].in_use = 0;
  }
}

static int proc_is_gone_esrch(uint32_t pid_real) {
  if (pid_real == 0u) return 1;
  return (kill((pid_t)pid_real, 0) == -1 && errno == ESRCH) ? 1 : 0;
}

static int proc_read_stat_info(pid_t pid, char *out_state, uint64_t *out_starttime);

static int keeper_tracer_rpc(struct keeper_ctx *k, uint32_t kind, uint32_t pid_real,
                             uint32_t flags, uint64_t arg0, uint64_t arg1) {
  if (!k || !k->tracer_started) return -EAGAIN;
  struct trace_ack stale;
  while (read(k->tack_pipe[0], &stale, sizeof(stale)) == (ssize_t)sizeof(stale)) {}
  uint32_t my_seq = ++k->next_tcmd_seq;
  if (my_seq == 0u) my_seq = ++k->next_tcmd_seq;
  struct trace_cmd cmd = { kind, pid_real, my_seq, flags, arg0, arg1 };
  if (write(k->tcmd_pipe[1], &cmd, sizeof(cmd)) != (ssize_t)sizeof(cmd)) {
    return -EIO;
  }
  struct timespec dl;
  clock_gettime(CLOCK_MONOTONIC, &dl);
  dl.tv_sec += 1;
  for (;;) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int rem_ms = (int)((dl.tv_sec - now.tv_sec) * 1000 + (dl.tv_nsec - now.tv_nsec) / 1000000);
    if (rem_ms <= 0) return -ETIMEDOUT;
    struct pollfd apf = { k->tack_pipe[0], POLLIN, 0 };
    int pr = poll(&apf, 1, rem_ms);
    if (pr <= 0) continue;
    struct trace_ack amsg;
    ssize_t ar = read(k->tack_pipe[0], &amsg, sizeof(amsg));
    if (ar == (ssize_t)sizeof(amsg) && amsg.seq == my_seq) {
      return amsg.status;
    }
  }
}

static int keeper_set_header_debug_active(pid_t rpid, uint64_t active) {
  if (rpid <= 1 || rpid == getpid()) return 0;
  struct ayana_header_page rhdr;
  memset(&rhdr, 0, sizeof(rhdr));
  struct iovec rloc = { &rhdr, sizeof(rhdr) };
  struct iovec rrem = { (void *)(uintptr_t)AYANA_HEADER_ADDR_64, sizeof(rhdr) };
  errno = 0;
  ssize_t rr = process_vm_readv(rpid, &rloc, 1, &rrem, 1, 0);
  if (rr < 0) {
    /* Non-runtime host processes do not map AYANA_HEADER_ADDR_64 -> EFAULT/ESRCH. */
    if (errno == EFAULT || errno == ESRCH) return 0;
    return -errno;
  }
  if (rr != (ssize_t)sizeof(rhdr) ||
      rhdr.magic != AYANA_HEADER_MAGIC || rhdr.version != AYANA_HEADER_VERSION) {
    return -EIO;
  }
  struct iovec wloc = { &active, sizeof(active) };
  struct iovec wrem = { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, debug_active)), sizeof(active) };
  errno = 0;
  ssize_t wr = process_vm_writev(rpid, &wloc, 1, &wrem, 1, 0);
  if (wr != (ssize_t)sizeof(active)) {
    return (errno != 0) ? -errno : -EIO;
  }
  return 0;
}

static int vptrace_verify_tracee_alive(const struct vptrace_entry *vp) {
  if (!vp) return 0;
  pid_t tr = (pid_t)vp->tracee_rpid;
  if (tr <= 1 || tr == getpid()) return 0;
  char stc = '\0';
  uint64_t cur_st = 0ULL;
  if (!proc_read_stat_info(tr, &stc, &cur_st)) return 0;
  if (stc == 'Z' || stc == 'X') return 0;
  if (vp->tracee_starttime == 0ULL || cur_st != vp->tracee_starttime) return 0;
  return 1;
}

static int vptrace_kill_tracee(const struct vptrace_entry *vp, int sig) {
  if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
  return (kill((pid_t)vp->tracee_rpid, sig) == 0) ? 0 : -errno;
}

static int vptrace_overlaps_window(uint64_t addr, uint64_t len) {
  if (len == 0ULL) return 0;
  uint64_t end = (addr + len < addr) ? ~0ULL : (addr + len);
  return (addr < AYANA_WINDOW_END_64 && end > AYANA_WINDOW_BASE_64) ? 1 : 0;
}

static struct vptrace_entry *vptrace_find_by_tracee(struct keeper_ctx *k, uint32_t tracee_vpid) {
  if (!k || !k->vptrace || tracee_vpid == 0u) return NULL;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    if (k->vptrace[i].active && k->vptrace[i].state != VPTRACE_STATE_EXITED &&
        k->vptrace[i].tracee_vpid == tracee_vpid) {
      return &k->vptrace[i];
    }
  }
  return NULL;
}

static struct vptrace_entry *vptrace_find_by_tracee_rpid(struct keeper_ctx *k, uint32_t tracee_rpid) {
  if (!k || !k->vptrace || tracee_rpid == 0u) return NULL;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    if (k->vptrace[i].active && k->vptrace[i].state != VPTRACE_STATE_EXITED &&
        k->vptrace[i].tracee_rpid == tracee_rpid) {
      return &k->vptrace[i];
    }
  }
  return NULL;
}

static struct keeper_proc_slot *find_proc_by_vpid(struct keeper_ctx *k, uint32_t vpid) {
  if (!k || !k->procs || vpid == 0u) return NULL;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) != 0u &&
        k->procs[i].pid_virt == vpid) {
      return &k->procs[i];
    }
  }
  return NULL;
}

static struct keeper_proc_slot *find_proc_by_rpid(struct keeper_ctx *k, uint32_t rpid) {
  if (!k || !k->procs || rpid == 0u) return NULL;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) != 0u &&
        k->procs[i].pid_real == rpid) {
      return &k->procs[i];
    }
  }
  return NULL;
}

static struct vptrace_entry *vptrace_alloc_slot(struct keeper_ctx *k) {
  if (!k || !k->vptrace) return NULL;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    if (!k->vptrace[i].active) return &k->vptrace[i];
  }
  if (k->vptrace_cap >= AYANA_KEEPER_HARD_MAX_PROCS) return NULL;
  uint32_t ncap = k->vptrace_cap * 2u;
  if (ncap > AYANA_KEEPER_HARD_MAX_PROCS) ncap = AYANA_KEEPER_HARD_MAX_PROCS;
  struct vptrace_entry *nv = (struct vptrace_entry *)realloc(k->vptrace, (size_t)ncap * sizeof(*nv));
  if (!nv) return NULL;
  memset(nv + k->vptrace_cap, 0, (size_t)(ncap - k->vptrace_cap) * sizeof(*nv));
  uint32_t old = k->vptrace_cap;
  k->vptrace = nv;
  k->vptrace_cap = ncap;
  return &k->vptrace[old];
}

static void vptrace_set_proc_traced_flag(struct keeper_ctx *k, uint32_t tracee_vpid, int traced) {
  struct keeper_proc_slot *ps = find_proc_by_vpid(k, tracee_vpid);
  if (!ps) return;
  if (traced) ps->flags |= AYANA_SHPROC_F_TRACED;
  else ps->flags &= ~AYANA_SHPROC_F_TRACED;
  publish_procs_table(k);
}

/* A followed child belongs to its parent's debugger from its first instruction.
 * It has no process row yet; PROC_FORK completes the entry (vptrace_on_fork). */
static int register_or_update_proc(struct keeper_ctx *k, uint32_t pid_real, uint32_t pid_virt_req,
                                   uint32_t ppid_virt, uint32_t uid, uint32_t gid);

/* A forked child has registered before its first stop. A vfork child does so only at exec,
 * but its tracer reads its memory, signals it and opens its /proc entry before that. */
static void pid_ns_joined(struct keeper_ctx *k, const struct keeper_proc_slot *ps);

static void vptrace_register_vfork_child(struct keeper_ctx *k, uint32_t parent_rpid, uint32_t child_rpid) {
  const struct keeper_proc_slot *pps = find_proc_by_rpid(k, parent_rpid);
  if (!pps || find_proc_by_rpid(k, child_rpid) != NULL) return;
  struct keeper_proc_slot parent = *pps; /* the table may move below */
  int s = register_or_update_proc(k, child_rpid, child_rpid, parent.pid_virt, parent.uid, parent.gid);
  if (s < 0) return;
  struct keeper_proc_slot *ps = &k->procs[s];
  ps->pgid_virt = parent.pgid_virt;
  ps->sid_virt = parent.sid_virt;
  ps->euid = parent.euid; ps->suid = parent.suid; ps->fsuid = parent.fsuid;
  ps->egid = parent.egid; ps->sgid = parent.sgid; ps->fsgid = parent.fsgid;
  ps->ns = parent.ns;
  ps->ns.id[AYANA_NS_PID] = parent.ns.id[AYANA_NS_PID_KIDS];
  pid_ns_joined(k, ps);
  publish_procs_table(k);
}

static void vptrace_follow_child(struct keeper_ctx *k, uint32_t parent_rpid, uint32_t child_rpid) {
  if (vptrace_find_by_tracee_rpid(k, child_rpid) != NULL) return;
  const struct vptrace_entry *pvp = vptrace_find_by_tracee_rpid(k, parent_rpid);
  if (!pvp) return;
  struct vptrace_entry parent = *pvp; /* the table may move below */
  char stc = '\0';
  uint64_t st_time = 0ULL;
  if (!proc_read_stat_info((pid_t)child_rpid, &stc, &st_time) || st_time == 0ULL) return;
  struct vptrace_entry *vp = vptrace_alloc_slot(k);
  if (!vp) return;
  const struct keeper_proc_slot *ps = find_proc_by_rpid(k, child_rpid);
  memset(vp, 0, sizeof(*vp));
  vp->active = 1;
  vp->tracer_vpid = parent.tracer_vpid;
  vp->tracer_rpid = parent.tracer_rpid;
  vp->tracee_vpid = ps ? ps->pid_virt : child_rpid;
  vp->tracee_rpid = child_rpid;
  vp->tracee_starttime = st_time;
  vp->parent_vpid = parent.tracee_vpid;
  vp->options = parent.options;
  vp->seized = parent.seized;
  vp->real_seized = 1u;
  vp->state = VPTRACE_STATE_RUNNING;
  vp->stop_delivered = 1u;
}

/* si_pid and si_uid of a stop as the tracer's container knows them. */
static void vptrace_virt_siginfo(struct keeper_ctx *k, const struct vptrace_entry *vp, uint8_t *raw) {
  siginfo_t si;
  memcpy(&si, raw, sizeof(si));
  if (si.si_code != SI_USER && si.si_code != SI_QUEUE && si.si_code != SI_TKILL &&
      si.si_code != SI_MESGQ && !(si.si_signo == SIGCHLD && si.si_code >= CLD_EXITED && si.si_code <= CLD_CONTINUED)) {
    return;
  }
  const struct keeper_proc_slot *from = NULL;
  for (uint32_t i = 0u; i < k->procs_cap && si.si_pid != 0; i++) {
    if (k->procs[i].in_use && k->procs[i].pid_real == (uint32_t)si.si_pid) from = &k->procs[i];
  }
  if (from) si.si_pid = (pid_t)from->pid_virt;
  if (si.si_uid == getuid()) {
    if (!from) from = find_proc_by_vpid(k, vp->tracee_vpid);
    if (from) si.si_uid = from->uid;
  }
  memcpy(raw, &si, sizeof(si));
}

static void keeper_drain_vtrace_events(struct keeper_ctx *k) {
  if (!k || k->vev_pipe[0] < 0) return;
  struct vtrace_stop_msg msg;
  while (read(k->vev_pipe[0], &msg, sizeof(msg)) == (ssize_t)sizeof(msg)) {
    if (msg.parent_real != 0u) {
      vptrace_register_vfork_child(k, msg.parent_real, msg.pid_real);
      vptrace_follow_child(k, msg.parent_real, msg.pid_real);
    }
    if (msg.child_real != 0u) {
      vptrace_follow_child(k, msg.pid_real, msg.child_real);
      const struct vptrace_entry *cvp = vptrace_find_by_tracee_rpid(k, msg.child_real);
      if (cvp) msg.event_msg = cvp->tracee_vpid;
    }
    struct vptrace_entry *vp = vptrace_find_by_tracee_rpid(k, msg.pid_real);
    if (!vp) continue;
    if (msg.is_exit) {
      uint32_t tv = vp->tracee_vpid;
      uint32_t parent = vp->parent_vpid;
      for (uint32_t i = 0u; i < k->procs_cap; i++) {
        if (k->procs[i].in_use && k->procs[i].pid_real == vp->tracee_rpid) parent = k->procs[i].ppid_virt;
      }
      vptrace_set_proc_traced_flag(k, tv, 0);
      if (parent == vp->tracer_vpid) {
        vp->active = 0; /* the kernel tells its parent */
      } else {
        vp->state = VPTRACE_STATE_EXITED;
        vp->wait_status = msg.wait_status;
        vp->stop_delivered = VSTOP_NEW;
      }
      continue;
    }
    vp->state = VPTRACE_STATE_STOPPED;
    vp->real_vstopped = 1u;
    vp->stop_sig = msg.stop_sig;
    vp->stop_event = msg.stop_event;
    vp->event_msg = msg.event_msg;
    vp->stop_delivered = VSTOP_NEW;
    vp->group_stop = msg.group_stop;
    if (msg.has_siginfo) {
      memcpy(vp->siginfo, msg.siginfo, sizeof(vp->siginfo));
      vptrace_virt_siginfo(k, vp, vp->siginfo);
      vp->has_siginfo = 1;
    } else {
      memset(vp->siginfo, 0, sizeof(vp->siginfo));
      int32_t s = (int32_t)(msg.stop_sig & 0x7fu);
      int32_t code = (msg.stop_event != 0u || msg.event_msg != 0ULL)
                         ? (int32_t)((msg.stop_event << 8) | msg.stop_sig) : 0;
      memcpy(vp->siginfo, &s, 4u);
      memcpy(vp->siginfo + 8u, &code, 4u);
      vp->has_siginfo = 1;
    }
  }
}

/* A followed child has registered: complete its entry and keep its code unpatched. */
static void vptrace_on_fork(struct keeper_ctx *k, uint32_t rpid, uint32_t vpid) {
  keeper_drain_vtrace_events(k);
  struct vptrace_entry *vp = vptrace_find_by_tracee_rpid(k, rpid);
  if (!vp) return;
  vp->tracee_vpid = vpid;
  (void)keeper_set_header_debug_active((pid_t)rpid, 1ULL);
  vptrace_set_proc_traced_flag(k, vpid, 1);
}

static void vptrace_on_proc_death(struct keeper_ctx *k, uint32_t dead_rpid, uint32_t dead_vpid) {
  if (!k || !k->vptrace) return;
  keeper_drain_vtrace_events(k);
  int changed = 0;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    struct vptrace_entry *vp = &k->vptrace[i];
    if (!vp->active) continue;
    if (vp->state != VPTRACE_STATE_EXITED &&
        ((dead_rpid != 0u && vp->tracee_rpid == dead_rpid) ||
         (dead_vpid != 0u && vp->tracee_vpid == dead_vpid))) {
      /* The tracer thread reports how it ended, once it has. */
      if (vp->real_seized) continue;
      vp->active = 0;
      changed = 1;
      continue;
    }
    if ((dead_rpid != 0u && vp->tracer_rpid == dead_rpid) ||
        (dead_vpid != 0u && vp->tracer_vpid == dead_vpid)) {
      struct vptrace_entry snap = *vp;
      uint32_t tv = vp->tracee_vpid;
      int kill_it = ((vp->options & VP_O_EXITKILL) != 0u) ? 1 : 0;
      int was_sigstopped = (vp->stopped_by_signal != 0u) ? 1 : 0;
      int was_seized = (vp->real_seized != 0u) ? 1 : 0;
      vp->active = 0;
      changed = 1;
      if (snap.state == VPTRACE_STATE_EXITED) continue;
      keeper_set_header_debug_active((pid_t)snap.tracee_rpid, 0ULL);
      if (was_seized) {
        (void)keeper_tracer_rpc(k, TCMD_VDETACH, snap.tracee_rpid, 0u, 0ULL, 0ULL);
      }
      if (kill_it) {
        (void)vptrace_kill_tracee(&snap, SIGKILL);
      } else if (was_sigstopped) {
        (void)vptrace_kill_tracee(&snap, SIGCONT);
      }
      struct keeper_proc_slot *ps = find_proc_by_vpid(k, tv);
      if (ps) ps->flags &= ~AYANA_SHPROC_F_TRACED;
    }
  }
  if (changed) publish_procs_table(k);
}

/* Linux __ptrace_may_access() with real credentials: every id of the target
 * must be the caller's own. */
static int proc_ptrace_permitted(const struct keeper_proc_slot *c, const struct keeper_proc_slot *t) {
  return c->uid == t->uid && c->uid == t->euid && c->uid == t->suid &&
         c->gid == t->gid && c->gid == t->egid && c->gid == t->sgid;
}

/* fork() returns to the parent before the child has introduced itself. */
#define VPTRACE_LATER 1
/* One that takes longer is no process of the container. */
#define VPTRACE_LATER_MS 2000

static int64_t clock_monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int vptrace_target_registers_soon(struct keeper_ctx *k, uint32_t vpid) {
  if (vpid == (uint32_t)getpid()) return 0;
  uint32_t tgid = 0u, ppid = 0u;
  char stc = '\0';
  uint64_t st_time = 0ULL;
  return (proc_read_tgid_ppid((pid_t)vpid, &tgid, &ppid) && tgid == vpid &&
          find_proc_by_rpid(k, ppid) != NULL &&
          proc_read_stat_info((pid_t)vpid, &stc, &st_time) && stc != 'Z' && stc != 'X') ? 1 : 0;
}

/* struct ptrace_syscall_info of the kernel ABI. */
struct vptrace_syscall_info {
  uint8_t  op;
  uint8_t  pad[3];
  uint32_t arch;
  uint64_t ip;
  uint64_t sp;
  union {
    struct { uint64_t nr; uint64_t args[6]; } entry;
    struct { int64_t rval; uint8_t is_error; } exit;
  } u;
};

static int vptrace_syscall_info(struct keeper_ctx *k, const struct vptrace_entry *vp, uint64_t user_size,
                                char *out_buf, uint32_t out_cap, uint32_t *out_len,
                                struct ayana_keeper_rep *rep) {
  uint64_t r[34];
  k->treg_io.regset_type = (uint64_t)NT_PRSTATUS;
  k->treg_io.len = sizeof(r);
  memset(k->treg_io.buf, 0, sizeof(r));
  int rc = keeper_tracer_rpc(k, TCMD_VGETREGSET, vp->tracee_rpid, 0u, 0ULL, 0ULL);
  if (rc < 0) return rc;
  memcpy(r, k->treg_io.buf, sizeof(r));
#if defined(__x86_64__)
  /* user_regs_struct: orig_rax, rip, rsp, rax; arguments in ABI order */
  static const uint8_t arg_at[6] = { 14, 13, 12, 7, 9, 8 };
  const uint32_t arch = AYANA_AUDIT_ARCH_X86_64;
  uint64_t nr = r[15], ip = r[16], sp = r[19], rval = r[10];
#else
  static const uint8_t arg_at[6] = { 0, 1, 2, 3, 4, 5 };
  const uint32_t arch = AYANA_AUDIT_ARCH_AARCH64;
  uint64_t nr = r[8], ip = r[32], sp = r[31], rval = r[0];
#endif
  struct vptrace_syscall_info si;
  memset(&si, 0, sizeof(si));
  si.arch = arch;
  si.ip = ip;
  si.sp = sp;
  uint32_t actual = (uint32_t)offsetof(struct vptrace_syscall_info, u);
  if (vp->stop_sig == (uint32_t)(SIGTRAP | 0x80) && vp->event_msg == SYSCALL_STOP_ENTRY) {
    si.op = SYSCALL_STOP_ENTRY;
    si.u.entry.nr = nr;
    for (int i = 0; i < 6; i++) si.u.entry.args[i] = r[arg_at[i]];
    actual += (uint32_t)sizeof(si.u.entry);
  } else if (vp->stop_sig == (uint32_t)(SIGTRAP | 0x80) && vp->event_msg == SYSCALL_STOP_EXIT) {
    si.op = SYSCALL_STOP_EXIT;
    si.u.exit.rval = (int64_t)rval;
    si.u.exit.is_error = (rval >= (uint64_t)-4095LL) ? 1u : 0u;
    actual += (uint32_t)(sizeof(si.u.exit.rval) + sizeof(si.u.exit.is_error));
  }
  uint32_t n = (user_size < (uint64_t)actual) ? (uint32_t)user_size : actual;
  if (n > out_cap) n = out_cap;
  memcpy(out_buf, &si, n);
  *out_len = n;
  rep->val0 = actual;
  return 0;
}

static int vptrace_handle_op(struct keeper_ctx *k, const struct ayana_keeper_req *req,
                             const char *pay, size_t pay_len,
                             struct ayana_keeper_rep *rep,
                             char *out_buf, uint32_t out_cap, uint32_t *out_len) {
  *out_len = 0u;
  keeper_drain_vtrace_events(k);
  long op = (long)req->arg0;
  uint32_t target_vpid = (uint32_t)req->arg1;
  uint64_t addr = req->arg2;
  uint64_t data = req->arg3;
  uint32_t caller_vpid = req->pid_virt;
  uint32_t caller_rpid = req->pid_real;
  int has_cap_ptrace = ((req->flags & 1u) != 0u) ? 1 : 0;

  struct keeper_proc_slot *caller_ps = find_proc_by_vpid(k, caller_vpid);
  if (!caller_ps && caller_rpid != 0u) caller_ps = find_proc_by_rpid(k, caller_rpid);
  if (caller_ps) {
    if (caller_vpid == 0u) caller_vpid = caller_ps->pid_virt;
    if (caller_rpid == 0u) caller_rpid = caller_ps->pid_real;
  }

  if (op == VP_TRACEME) {
    if (caller_vpid == 0u) return -EPERM;
    if (vptrace_find_by_tracee(k, caller_vpid) != NULL) return -EPERM;
    if (!caller_ps || caller_ps->ppid_virt == 0u) return -EPERM;
    struct keeper_proc_slot *par = find_proc_by_vpid(k, caller_ps->ppid_virt);
    if (!par) return -EPERM;
    char stc = '\0';
    uint64_t st_time = 0ULL;
    if (!proc_read_stat_info((pid_t)caller_rpid, &stc, &st_time) ||
        stc == 'Z' || stc == 'X' || st_time == 0ULL) {
      return -ESRCH;
    }
    struct vptrace_entry *vp = vptrace_alloc_slot(k);
    if (!vp) return -ENOMEM;
    memset(vp, 0, sizeof(*vp));
    vp->active = 1;
    vp->tracer_vpid = par->pid_virt;
    vp->tracer_rpid = par->pid_real;
    vp->tracee_vpid = caller_vpid;
    vp->tracee_rpid = caller_rpid;
    vp->tracee_starttime = st_time;
    vp->state = VPTRACE_STATE_RUNNING;
    vp->stop_delivered = 1u;
    int vrc = k->fail_vattach_once ? (k->fail_vattach_once = 0, -EPERM)
            : keeper_tracer_rpc(k, TCMD_VATTACH, caller_rpid, 0u, 0ULL, 0ULL);
    if (vrc < 0) {
      vp->active = 0;
      return vrc;
    }
    vp->real_seized = 1u;
    int drc = keeper_set_header_debug_active((pid_t)caller_rpid, 1ULL);
    if (drc < 0) {
      (void)keeper_tracer_rpc(k, TCMD_VDETACH, caller_rpid, 0u, 0ULL, 0ULL);
      vp->active = 0;
      return drc;
    }
    vptrace_set_proc_traced_flag(k, caller_vpid, 1);
    return 0;
  }

  if (op == VP_ATTACH || op == VP_SEIZE) {
    if (target_vpid == 0u) return -ESRCH;
    if (target_vpid == caller_vpid) return -EPERM;
    struct keeper_proc_slot *tps = find_proc_by_vpid(k, target_vpid);
    if (!tps) return vptrace_target_registers_soon(k, target_vpid) ? VPTRACE_LATER : -ESRCH;
    if (vptrace_find_by_tracee(k, target_vpid) != NULL) return -EPERM;
    if (!has_cap_ptrace && caller_ps && !proc_ptrace_permitted(caller_ps, tps)) return -EPERM;
    if (op == VP_SEIZE) {
      if (addr != 0ULL) return -EIO;
      if ((data & ~(uint64_t)VP_O_VALID_MASK) != 0ULL) return -EIO;
    }
    char stc = '\0';
    uint64_t st_time = 0ULL;
    if (!proc_read_stat_info((pid_t)tps->pid_real, &stc, &st_time) ||
        stc == 'Z' || stc == 'X' || st_time == 0ULL) {
      return -ESRCH;
    }
    struct vptrace_entry *vp = vptrace_alloc_slot(k);
    if (!vp) return -ENOMEM;
    memset(vp, 0, sizeof(*vp));
    vp->active = 1;
    vp->tracer_vpid = caller_vpid;
    vp->tracer_rpid = caller_rpid;
    vp->tracee_vpid = tps->pid_virt;
    vp->tracee_rpid = tps->pid_real;
    vp->tracee_starttime = st_time;
    uint32_t attach_flags = (op == VP_ATTACH) ? 1u : 2u /* seized */;
    uint64_t init_opts = (op == VP_SEIZE) ? data : 0ULL;
    int vrc = k->fail_vattach_once ? (k->fail_vattach_once = 0, -EPERM)
            : keeper_tracer_rpc(k, TCMD_VATTACH, tps->pid_real, attach_flags, init_opts, 0ULL);
    if (vrc < 0) {
      vp->active = 0;
      return vrc;
    }
    vp->real_seized = 1u;
    int drc = keeper_set_header_debug_active((pid_t)tps->pid_real, 1ULL);
    if (drc < 0) {
      (void)keeper_tracer_rpc(k, TCMD_VDETACH, tps->pid_real, 0u, 0ULL, 0ULL);
      vp->active = 0;
      return drc;
    }
    if (op == VP_SEIZE) {
      vp->seized = 1u;
      vp->options = (uint32_t)data;
      vp->state = VPTRACE_STATE_RUNNING;
      vp->stop_delivered = 1u;
    } else {
      vp->seized = 0u;
      vp->state = VPTRACE_STATE_RUNNING; /* its first stop is on the way */
      vp->stop_delivered = VSTOP_DELIVERED;
    }
    vptrace_set_proc_traced_flag(k, tps->pid_virt, 1);
    return 0;
  }

  if (op == VP_TEST_FAIL_VATTACH) {
    if (!k->test_hooks) return -EIO;
    k->fail_vattach_once = 1;
    return 0;
  }

  struct vptrace_entry *vp = vptrace_find_by_tracee(k, target_vpid);
  if (!vp || vp->tracer_vpid != caller_vpid) return -ESRCH;

  if (op == VP_TEST_SKEW_STARTTIME) {
    if (!k->test_hooks) return -EIO;
    vp->tracee_starttime ^= 1ULL;
    return 0;
  }

  if (op == VP_INTERRUPT) {
    if (!vp->seized) return -EIO;
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    if (vp->real_seized) {
      return keeper_tracer_rpc(k, TCMD_VRESUME, vp->tracee_rpid, TCMD_VMODE_INTERRUPT, 0ULL, 0ULL);
    }
    if (!vp->stopped_by_signal && vptrace_kill_tracee(vp, SIGSTOP) == 0) {
      vp->stopped_by_signal = 1u;
    }
    vp->state = VPTRACE_STATE_STOPPED;
    vp->stop_sig = SIGTRAP;
    vp->stop_event = VP_EVENT_STOP;
    vp->stop_delivered = 0u;
    return 0;
  }

  if (op == VP_KILL) {
    struct vptrace_entry snap = *vp;
    vp->active = 0;
    keeper_set_header_debug_active((pid_t)snap.tracee_rpid, 0ULL);
    if (snap.real_seized) {
      (void)keeper_tracer_rpc(k, TCMD_VDETACH, snap.tracee_rpid, 0u, 0ULL, 0ULL);
    }
    vptrace_set_proc_traced_flag(k, target_vpid, 0);
    (void)vptrace_kill_tracee(&snap, SIGKILL);
    return 0;
  }

  if (vp->state != VPTRACE_STATE_STOPPED) return -ESRCH;

  if (op == VP_SETOPTIONS) {
    if ((data & ~(uint64_t)VP_O_VALID_MASK) != 0ULL) return -EINVAL;
    vp->options = (uint32_t)data;
    if (vp->real_seized) {
      (void)keeper_tracer_rpc(k, TCMD_VSETOPTS, vp->tracee_rpid, 0u, data, 0ULL);
    }
    return 0;
  }
  if (op == VP_GETEVENTMSG) {
    rep->val0 = vp->event_msg;
    return 0;
  }
  if (op == VP_GET_SYSCALL_INFO) {
    return vptrace_syscall_info(k, vp, addr, out_buf, out_cap, out_len, rep);
  }
  if (op == VP_GETSIGINFO) {
    if (vp->group_stop) return -EINVAL;
    uint32_t sz = (out_cap < 128u) ? out_cap : 128u;
    if (vp->has_siginfo) {
      memcpy(out_buf, vp->siginfo, sz);
    } else {
      memset(out_buf, 0, sz);
      int32_t s = (int32_t)vp->stop_sig;
      if (sz >= 4u) memcpy(out_buf, &s, 4u);
    }
    *out_len = sz;
    return 0;
  }
  if (op == VP_SETSIGINFO) {
    if (pay_len < 128u) return -EINVAL;
    memcpy(vp->siginfo, pay, 128u);
    vp->has_siginfo = 1;
    if (vp->real_seized && vp->real_vstopped) {
      memcpy(k->treg_io.buf, pay, 128u);
      k->treg_io.len = 128u;
      (void)keeper_tracer_rpc(k, TCMD_VSETSIGINFO, vp->tracee_rpid, 0u, 0ULL, 0ULL);
    }
    return 0;
  }
  if (op == VP_PEEKTEXT || op == VP_PEEKDATA) {
    if (vptrace_overlaps_window(addr, 8ULL)) return -EIO;
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    uint64_t word = 0ULL;
    struct iovec loc = { &word, sizeof(word) };
    struct iovec rem = { (void *)(uintptr_t)addr, sizeof(word) };
    if (process_vm_readv((pid_t)vp->tracee_rpid, &loc, 1, &rem, 1, 0) != (ssize_t)sizeof(word)) {
      return -EIO;
    }
    rep->val0 = word;
    return 0;
  }
  if (op == VP_POKETEXT || op == VP_POKEDATA) {
    if (vptrace_overlaps_window(addr, 8ULL)) return -EIO;
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    if (vp->real_seized && vp->real_vstopped) {
      uint32_t is_text = (op == VP_POKETEXT) ? 1u : 0u;
      int prc = keeper_tracer_rpc(k, TCMD_VPOKE, vp->tracee_rpid, is_text, addr, data);
      if (prc == 0) return 0;
    }
    uint64_t word = data;
    struct iovec loc = { &word, sizeof(word) };
    struct iovec rem = { (void *)(uintptr_t)addr, sizeof(word) };
    if (process_vm_writev((pid_t)vp->tracee_rpid, &loc, 1, &rem, 1, 0) != (ssize_t)sizeof(word)) {
      return -EIO;
    }
    return 0;
  }
  if (op == VP_GETREGSET) {
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    if (!vp->real_seized || !vp->real_vstopped) return -EOPNOTSUPP;
    uint32_t want = (uint32_t)((data > out_cap) ? out_cap : data);
    if (want == 0u) return 0;
    k->treg_io.regset_type = addr;
    k->treg_io.len = want;
    int rrc = keeper_tracer_rpc(k, TCMD_VGETREGSET, vp->tracee_rpid, 0u, 0ULL, 0ULL);
    if (rrc < 0) return rrc;
    uint32_t got = (k->treg_io.len <= out_cap) ? k->treg_io.len : out_cap;
    memcpy(out_buf, k->treg_io.buf, got);
    *out_len = got;
    return 0;
  }
  if (op == VP_SETREGSET) {
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    if (!vp->real_seized || !vp->real_vstopped) return -EOPNOTSUPP;
    uint32_t wlen = (uint32_t)((pay_len > sizeof(k->treg_io.buf)) ? sizeof(k->treg_io.buf) : pay_len);
    k->treg_io.regset_type = addr;
    k->treg_io.len = wlen;
    if (wlen > 0u) memcpy(k->treg_io.buf, pay, wlen);
    return keeper_tracer_rpc(k, TCMD_VSETREGSET, vp->tracee_rpid, 0u, 0ULL, 0ULL);
  }
  if (op == VP_LISTEN) {
    if (!vp->seized) return -EIO;
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    if (vp->real_seized && vp->real_vstopped) {
      int lrc = keeper_tracer_rpc(k, TCMD_VRESUME, vp->tracee_rpid, TCMD_VMODE_LISTEN, 0ULL, 0ULL);
      if (lrc < 0) return lrc;
    }
    vp->stop_delivered = 1u;
    return 0;
  }
  if (op == VP_SYSCALL || op == VP_SINGLESTEP) {
    if (data > 64ULL) return -EIO;
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    if (!vp->real_seized || !vp->real_vstopped) return -EOPNOTSUPP;
    uint32_t mode = (op == VP_SYSCALL) ? TCMD_VMODE_SYSCALL : TCMD_VMODE_SINGLESTEP;
    int rrc = keeper_tracer_rpc(k, TCMD_VRESUME, vp->tracee_rpid, mode, data, 0ULL);
    if (rrc < 0) return rrc;
    vp->state = VPTRACE_STATE_RUNNING;
    vp->real_vstopped = 0u;
    vp->stop_delivered = 1u;
    vp->resume_mode = mode;
    return 0;
  }
  if (op == VP_CONT) {
    if (data > 64ULL) return -EIO;
    if (!vptrace_verify_tracee_alive(vp)) return -ESRCH;
    if (vp->real_seized && vp->real_vstopped) {
      int rrc = keeper_tracer_rpc(k, TCMD_VRESUME, vp->tracee_rpid, TCMD_VMODE_CONT, data, 0ULL);
      if (rrc < 0) return rrc;
      vp->real_vstopped = 0u;
      vp->state = VPTRACE_STATE_RUNNING;
      vp->stop_delivered = 1u;
      vp->resume_mode = 0u;
      return 0;
    }
    vp->state = VPTRACE_STATE_RUNNING;
    vp->stop_delivered = 1u;
    vp->resume_mode = 0u;
    if (vp->stopped_by_signal) {
      vp->stopped_by_signal = 0u;
      (void)vptrace_kill_tracee(vp, SIGCONT);
    }
    if (data > 0ULL && data != (uint64_t)SIGSTOP) {
      if (vp->real_seized) {
        (void)keeper_tracer_rpc(k, TCMD_VRESUME, vp->tracee_rpid, TCMD_VMODE_INJECT_SIG, data, 0ULL);
      } else {
        (void)vptrace_kill_tracee(vp, (int)data);
      }
    }
    return 0;
  }
  if (op == VP_DETACH) {
    if (data > 64ULL) return -EIO;
    struct vptrace_entry snap = *vp;
    int was_ss = (vp->stopped_by_signal != 0u) ? 1 : 0;
    vp->active = 0;
    keeper_set_header_debug_active((pid_t)snap.tracee_rpid, 0ULL);
    vptrace_set_proc_traced_flag(k, target_vpid, 0);
    if (snap.real_seized) {
      uint64_t dsig = (data > 0ULL && data != (uint64_t)SIGSTOP) ? data : 0ULL;
      (void)keeper_tracer_rpc(k, TCMD_VDETACH, snap.tracee_rpid, 0u, dsig, 0ULL);
      return 0;
    }
    if (was_ss) {
      (void)vptrace_kill_tracee(&snap, SIGCONT);
    }
    if (data > 0ULL && data != (uint64_t)SIGSTOP) {
      (void)vptrace_kill_tracee(&snap, (int)data);
    }
    return 0;
  }
  return -EIO;
}

/* First traced process of `tracer_vpid` selected by a wait4-style pid_arg whose
 * stop has not been delivered. *has_match: the selector names any at all. */
static struct vptrace_entry *vptrace_wait_find(struct keeper_ctx *k, uint32_t tracer_vpid,
                                               int32_t pid_arg, uint32_t opts, uint32_t flags,
                                               int *has_match) {
  *has_match = 0;
  uint32_t want_pgid = 0u;
  if (pid_arg == 0) {
    const struct keeper_proc_slot *cp = find_proc_by_vpid(k, tracer_vpid);
    want_pgid = cp ? cp->pgid_virt : 0u;
  } else if (pid_arg < -1) {
    want_pgid = (uint32_t)(-(int64_t)pid_arg);
  }
  int want_stop = ((flags & AYANA_KWAIT_F_WAITID) == 0u || (opts & 2u /* WSTOPPED */) != 0u) ? 1 : 0;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    struct vptrace_entry *vp = &k->vptrace[i];
    if (!vp->active || vp->tracer_vpid != tracer_vpid) continue;
    if (pid_arg > 0 && vp->tracee_vpid != (uint32_t)pid_arg) continue;
    if (want_pgid != 0u) {
      const struct keeper_proc_slot *tp = find_proc_by_vpid(k, vp->tracee_vpid);
      if (!tp || tp->pgid_virt != want_pgid) continue;
    }
    if (vp->state == VPTRACE_STATE_EXITED) {
      if ((flags & AYANA_KWAIT_F_WAITID) != 0u && (opts & 4u /* WEXITED */) == 0u) continue;
      *has_match = 1;
      return vp;
    }
    *has_match = 1;
    if (want_stop && vp->state == VPTRACE_STATE_STOPPED && vp->stop_delivered != VSTOP_DELIVERED) {
      return vp;
    }
  }
  return NULL;
}

static void vptrace_forget_waiter(struct keeper_ctx *k, int cfd) {
  for (uint32_t i = 0u; i < k->vwaiters_cap; i++) {
    if (k->vwaiters[i].in_use && k->vwaiters[i].client_fd == cfd) k->vwaiters[i].in_use = 0;
  }
  for (uint32_t i = 0u; i < sizeof(k->vparked) / sizeof(k->vparked[0]); i++) {
    if (k->vparked[i].in_use && k->vparked[i].client_fd == cfd) k->vparked[i].in_use = 0;
  }
}

static int vptrace_add_waiter(struct keeper_ctx *k, const struct vptrace_waiter *w) {
  for (uint32_t i = 0u; i < k->vwaiters_cap; i++) {
    if (!k->vwaiters[i].in_use) { k->vwaiters[i] = *w; return 0; }
  }
  uint32_t cap = k->vwaiters_cap ? k->vwaiters_cap * 2u : 16u;
  struct vptrace_waiter *nw = (struct vptrace_waiter *)realloc(k->vwaiters, (size_t)cap * sizeof(*nw));
  if (!nw) return -EAGAIN;
  memset(nw + k->vwaiters_cap, 0, (size_t)(cap - k->vwaiters_cap) * sizeof(*nw));
  nw[k->vwaiters_cap] = *w;
  k->vwaiters = nw;
  k->vwaiters_cap = cap;
  return 0;
}

static void keeper_queue_signal(uint32_t rpid, uint32_t tid, int sig, uint32_t from_pid, uint32_t low) {
  siginfo_t si;
  memset(&si, 0, sizeof(si));
  si.si_signo = sig;
  si.si_code = SI_QUEUE;
  si.si_pid = (pid_t)from_pid;
  uint64_t v = ((uint64_t)AYANA_KEEPER_SIG_MAGIC << 32) | (uint64_t)low;
  memcpy(&si.si_value, &v, sizeof(v));
  if (tid != 0u) {
    (void)syscall(SYS_rt_tgsigqueueinfo, (long)rpid, (long)tid, (long)sig, &si);
  } else {
    (void)syscall(SYS_rt_sigqueueinfo, (long)rpid, (long)sig, &si);
  }
}

/* Runs once per event batch, after all handlers: whatever produced a stop, the
 * tracer hears about it here, as Linux's do_notify_parent_cldstop does. */
static void vptrace_notify_tracers(struct keeper_ctx *k) {
  if (!k->vptrace) return;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    struct vptrace_entry *vp = &k->vptrace[i];
    if (!vp->active || vp->state == VPTRACE_STATE_RUNNING || vp->stop_delivered != VSTOP_NEW) continue;
    vp->stop_delivered = VSTOP_ANNOUNCED;
    if (vp->tracer_rpid != 0u) {
      keeper_queue_signal(vp->tracer_rpid, 0u, SIGCHLD, vp->tracee_vpid,
                          vp->state == VPTRACE_STATE_EXITED
                              ? (AYANA_KEEPER_CHLD_EXITED | vp->wait_status) : vp->stop_sig);
    }
  }
  for (uint32_t i = 0u; i < k->vwaiters_cap; i++) {
    struct vptrace_waiter *w = &k->vwaiters[i];
    if (!w->in_use) continue;
    int has_match = 0;
    const struct vptrace_entry *vp = vptrace_wait_find(k, w->tracer_vpid, w->pid_arg, w->opts,
                                                       w->flags, &has_match);
    if (!vp && (uint32_t)has_match >= w->had_match) continue;
    w->in_use = 0;
    /* The word is armed for as long as the thread is in that wait; afterwards
     * a signal would only disturb the program. Where the word cannot be read
     * (Yama lets only a declared tracer do it), a needless signal is still
     * better than a thread that sleeps for ever. */
    uint32_t word = AYANA_WAIT_IDLE;
    struct iovec lv = { &word, sizeof(word) };
    struct iovec rv = { (void *)(uintptr_t)w->word, sizeof(word) };
    if (process_vm_readv((pid_t)w->pid_real, &lv, 1, &rv, 1, 0) != (ssize_t)sizeof(word) ||
        word == AYANA_WAIT_ARMED) {
      keeper_queue_signal(w->pid_real, w->tid_real, SIGSYS, 0u, 0u);
    }
  }
}

static void vptrace_reply(struct keeper_ctx *k, int cfd, const struct ayana_keeper_req *req, int status,
                          struct ayana_keeper_rep *rep, const char *out, uint32_t out_len) {
  rep->magic = AYANA_KEEPER_MAGIC;
  rep->version = AYANA_KEEPER_VERSION;
  rep->seq = req->seq;
  if (status < 0) rep->status = status;
  rep->shstate_seq = ((struct ayana_shstate_header *)k->sh_rw)->global_seq;
  send_reply_io(cfd, rep, out_len ? out : NULL, out_len, -1);
}

static void vptrace_op_request(struct keeper_ctx *k, int cfd, const struct ayana_keeper_req *req,
                               const char *pay, size_t pay_len, int64_t until) {
  char out[AYANA_KEEPER_MAX_IO];
  uint32_t out_len = 0u;
  struct ayana_keeper_rep rep;
  memset(&rep, 0, sizeof(rep));
  int rc = vptrace_handle_op(k, req, pay, pay_len, &rep, out, sizeof(out), &out_len);
  if (rc == VPTRACE_LATER && clock_monotonic_ms() >= until) {
    rc = -ESRCH;
  } else if (rc == VPTRACE_LATER) {
    for (uint32_t i = 0u; i < sizeof(k->vparked) / sizeof(k->vparked[0]); i++) {
      if (k->vparked[i].in_use) continue;
      k->vparked[i].in_use = 1;
      k->vparked[i].client_fd = cfd;
      k->vparked[i].until = until;
      k->vparked[i].req = *req;
      k->vparked_any = 1;
      return;
    }
    rc = -EAGAIN;
  }
  vptrace_reply(k, cfd, req, rc, &rep, out, out_len);
}

static void vptrace_retry_parked(struct keeper_ctx *k) {
  if (!k->vparked_any) return;
  k->vparked_any = 0;
  for (uint32_t i = 0u; i < sizeof(k->vparked) / sizeof(k->vparked[0]); i++) {
    if (!k->vparked[i].in_use) continue;
    struct vptrace_parked p = k->vparked[i];
    k->vparked[i].in_use = 0;
    vptrace_op_request(k, p.client_fd, &p.req, NULL, 0u, p.until);
  }
}

static int vptrace_handle_wait(struct keeper_ctx *k, int cfd, const struct ayana_keeper_req *req,
                               struct ayana_keeper_rep *rep) {
  keeper_drain_vtrace_events(k);
  vptrace_forget_waiter(k, cfd);
  int32_t pid_arg = (int32_t)(int64_t)req->arg0;
  uint32_t opts = (uint32_t)req->arg1;
  uint32_t caller_vpid = req->pid_virt;
  if (caller_vpid == 0u && req->pid_real != 0u) {
    struct keeper_proc_slot *ps = find_proc_by_rpid(k, req->pid_real);
    if (ps) caller_vpid = ps->pid_virt;
  }
  if (caller_vpid == 0u) return -ECHILD;

  int has_match = 0;
  struct vptrace_entry *vp = vptrace_wait_find(k, caller_vpid, pid_arg, opts, req->flags, &has_match);
  if (vp) {
    int keep = ((opts & 0x01000000u /* WNOWAIT */) != 0u) ? 1 : 0;
    rep->val1 = (uint64_t)vp->tracee_vpid;
    if (vp->state == VPTRACE_STATE_EXITED) {
      rep->val0 = (uint64_t)vp->wait_status;
      if (!keep) vp->active = 0;
    } else {
      rep->val0 = (uint64_t)(((vp->stop_event & 0xffu) << 16) | ((vp->stop_sig & 0xffu) << 8) | 0x7fu);
      if (!keep) vp->stop_delivered = VSTOP_DELIVERED;
    }
    return 0;
  }
  if ((req->flags & AYANA_KWAIT_F_BLOCK) != 0u && req->arg2 != 0ULL) {
    struct vptrace_waiter w = {
      .in_use = 1, .client_fd = cfd, .tracer_vpid = caller_vpid, .pid_real = req->pid_real,
      .tid_real = req->tid_real, .pid_arg = pid_arg, .opts = opts, .flags = req->flags,
      .had_match = (uint32_t)has_match, .word = req->arg2,
    };
    int rc = vptrace_add_waiter(k, &w);
    if (rc < 0) return rc;
  }
  return has_match ? 0 : -ECHILD;
}

static int vptrace_handle_event(struct keeper_ctx *k, const struct ayana_keeper_req *req,
                                struct ayana_keeper_rep *rep) {
  keeper_drain_vtrace_events(k);
  uint32_t caller_vpid = req->pid_virt;
  if (caller_vpid == 0u && req->pid_real != 0u) {
    struct keeper_proc_slot *ps = find_proc_by_rpid(k, req->pid_real);
    if (ps) caller_vpid = ps->pid_virt;
  }
  struct vptrace_entry *vp = vptrace_find_by_tracee(k, caller_vpid);
  if ((req->flags & 1u) == 0u) {
    if (!vp) return -ENOSYS;
    uint32_t ev = (uint32_t)req->arg0;
    if (ev == VP_EVENT_SECCOMP && (vp->options & VP_O_TRACESECCOMP) == 0u) {
      return -ENOSYS;
    }
    vp->state = VPTRACE_STATE_STOPPED;
    vp->real_vstopped = 0u;
    vp->stop_sig = SIGTRAP;
    vp->stop_event = ev;
    vp->event_msg = req->arg1;
    vp->stop_delivered = 0u;
    int32_t s_sig = SIGTRAP;
    memset(vp->siginfo, 0, sizeof(vp->siginfo));
    memcpy(vp->siginfo, &s_sig, 4u);
    vp->has_siginfo = 1;
    rep->val0 = 1ULL;
    return 0;
  }
  if (!vp) {
    rep->val0 = 0ULL;
    return 0;
  }
  rep->val0 = (vp->state == VPTRACE_STATE_STOPPED) ? 1ULL : 0ULL;
  return 0;
}

static void ns_collect(struct keeper_ctx *k);
static void pid_ns_end(struct keeper_ctx *k, uint32_t init);
static void ns_restore(struct keeper_ctx *k, struct keeper_proc_slot *ps);
static void saved_spaces(struct keeper_ctx *k, int from_disk);
static void tmpfs_collect(struct keeper_ctx *k, int at_start);

static void mark_proc_dead_and_cleaned(struct keeper_ctx *k, uint32_t pid_real, int from_tracer) {
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use || k->procs[i].pid_real != pid_real) continue;
    uint32_t dead_vpid = k->procs[i].pid_virt;
    if (k->procs[i].pidfd >= 0) {
      epoll_ctl(k->ep_fd, EPOLL_CTL_DEL, k->procs[i].pidfd, NULL);
      close(k->procs[i].pidfd);
      k->procs[i].pidfd = -1;
    }
    k->procs[i].flags &= ~AYANA_SHPROC_F_ALIVE;
    k->procs[i].flags |= AYANA_SHPROC_F_ZOMBIE;
    if (from_tracer || (k->procs[i].flags & AYANA_SHPROC_F_NEEDS_CLEANUP) == 0u) {
      k->procs[i].flags |= AYANA_SHPROC_F_CLEANED;
    }
    vptrace_on_proc_death(k, pid_real, dead_vpid);
    cgs_proc_del(k->cg, pid_real);
    pid_ns_end(k, dead_vpid);
    ns_collect(k);
    publish_procs_table(k);
    remove_ports_for_pid(k, pid_real);
    remove_unix_for_pid(k, pid_real);
    if ((k->procs[i].flags & AYANA_SHPROC_F_CLEANED) != 0u) {
      wake_cleanup_waiters(k, pid_real);
    }
    return;
  }
  vptrace_on_proc_death(k, pid_real, 0u);
}

static int vpid_in_use(const struct keeper_ctx *k, uint32_t vpid) {
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) != 0u &&
        k->procs[i].pid_virt == vpid) {
      return 1;
    }
  }
  return 0;
}

static int vpid_kept(const struct keeper_ctx *k, uint32_t vpid) {
  for (uint32_t i = 0u; i < k->kept_n; i++) if (k->kept[i][0] == vpid) return 1;
  return 0;
}

/* The tree with this first process is back, or another has started in its place. */
static void vpid_give_place(struct keeper_ctx *k, uint32_t vpid, int whole_tree) {
  uint32_t n = 0u;
  for (uint32_t i = 0u; i < k->kept_n; i++) {
    if (k->kept[i][whole_tree ? 1 : 0] == vpid) continue;
    k->kept[n][0] = k->kept[i][0];
    k->kept[n++][1] = k->kept[i][1];
  }
  k->kept_n = n;
}

static uint32_t alloc_unique_vpid(const struct keeper_ctx *k, uint32_t want) {
  if (want != 0u && !vpid_in_use(k, want) && !vpid_kept(k, want)) return want;
  for (uint32_t cand = 2u; cand < 65536u; cand++) {
    if (!vpid_in_use(k, cand) && !vpid_kept(k, cand)) return cand;
  }
  return want ? want : 2u;
}

static int reserve_proc_slot(struct keeper_ctx *k, int cfd, uint64_t *out_tok) {
  int slot = -1;
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use && !k->procs[i].reserved) { slot = (int)i; break; }
  }
  if (slot < 0) {
    for (uint32_t i = 0; i < k->procs_cap; i++) {
      if (k->procs[i].in_use && !k->procs[i].reserved &&
          (k->procs[i].flags & AYANA_SHPROC_F_CLEANED) != 0u) {
        slot = (int)i;
        k->procs[i].in_use = 0;
        break;
      }
    }
  }
  if (slot < 0) {
    uint32_t old_cap = k->procs_cap;
    int gr = grow_procs_table(k);
    if (gr < 0) return gr;
    slot = (int)old_cap;
  }
  uint64_t tok = ++k->next_reserve_tok;
  if (tok == 0ULL) tok = ++k->next_reserve_tok;
  k->procs[slot].reserved = 1;
  k->procs[slot].reserver_cfd = cfd;
  k->procs[slot].reserve_tok = tok;
  if (out_tok) *out_tok = tok;
  return 0;
}

static void release_proc_reservation_tok(struct keeper_ctx *k, uint64_t tok) {
  if (!k || tok == 0ULL) return;
  cgs_unreserve(k->cg, tok);
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (k->procs[i].reserved && k->procs[i].reserve_tok == tok) {
      k->procs[i].reserved = 0;
      k->procs[i].reserver_cfd = -1;
      k->procs[i].reserve_tok = 0ULL;
      return;
    }
  }
}

static void release_proc_reservations_cfd(struct keeper_ctx *k, int cfd) {
  if (!k || cfd < 0) return;
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (k->procs[i].reserved && k->procs[i].reserver_cfd == cfd) {
      cgs_reserve_lost(k->cg, k->procs[i].reserve_tok);
      k->procs[i].reserved = 0;
      k->procs[i].reserver_cfd = -1;
      k->procs[i].reserve_tok = 0ULL;
    }
  }
}

/* The kernel knows the real group and session of every process, whatever order
 * fork, setpgid and registration happened in. A leader outside the container
 * has no row; the virtual ids sent by the runtime stay in that case. */
static void proc_sync_groups(struct keeper_ctx *k, struct keeper_proc_slot *ps) {
  pid_t rpg = getpgid((pid_t)ps->pid_real);
  pid_t rsid = getsid((pid_t)ps->pid_real);
  uint32_t vpg = 0u, vsid = 0u;
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    const struct keeper_proc_slot *q = &k->procs[i];
    if (!q->in_use) continue;
    if (rpg > 0 && q->pid_real == (uint32_t)rpg && (vpg == 0u || q->pidfd >= 0)) vpg = q->pid_virt;
    if (rsid > 0 && q->pid_real == (uint32_t)rsid && (vsid == 0u || q->pidfd >= 0)) vsid = q->pid_virt;
  }
  if (vpg != 0u) ps->pgid_virt = vpg;
  if (vsid != 0u) ps->sid_virt = vsid;
}

static void proc_apply_ident(struct keeper_proc_slot *ps, const struct ayana_keeper_ident *id) {
  ps->uid = id->uid;
  ps->euid = id->euid;
  ps->suid = id->suid;
  ps->fsuid = id->fsuid;
  ps->gid = id->gid;
  ps->egid = id->egid;
  ps->sgid = id->sgid;
  ps->fsgid = id->fsgid;
  if (id->ns.id[AYANA_NS_MNT] != 0u) ps->ns = id->ns;
}

/* A dead row whose pid the kernel has handed out again describes nobody. */
static void evict_dead_rows(struct keeper_ctx *k, uint32_t pid_real) {
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && k->procs[i].pid_real == pid_real && k->procs[i].pidfd < 0 &&
        (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) == 0u) {
      k->procs[i].in_use = 0;
    }
  }
}

static int register_or_update_proc_ex(struct keeper_ctx *k, uint32_t pid_real, uint32_t pid_virt_req,
                                      uint32_t ppid_virt, uint32_t uid, uint32_t gid,
                                      uint64_t reserve_tok) {
  int slot = -1;
  evict_dead_rows(k, pid_real);
  if (reserve_tok != 0ULL) {
    for (uint32_t i = 0; i < k->procs_cap; i++) {
      if (k->procs[i].reserved && k->procs[i].reserve_tok == reserve_tok) {
        slot = (int)i;
        k->procs[i].reserved = 0;
        k->procs[i].reserver_cfd = -1;
        k->procs[i].reserve_tok = 0ULL;
        break;
      }
    }
  }
  if (slot < 0) {
    for (uint32_t i = 0; i < k->procs_cap; i++) {
      if (k->procs[i].in_use && k->procs[i].pid_real == pid_real) { slot = (int)i; break; }
      if (!k->procs[i].in_use && !k->procs[i].reserved && slot < 0) slot = (int)i;
    }
  }
  if (slot < 0) {
    for (uint32_t i = 0; i < k->procs_cap; i++) {
      if (k->procs[i].in_use && !k->procs[i].reserved &&
          (k->procs[i].flags & AYANA_SHPROC_F_CLEANED) != 0u) {
        slot = (int)i;
        k->procs[i].in_use = 0;
        break;
      }
    }
  }
  if (slot < 0) {
    uint32_t old_cap = k->procs_cap;
    int gr = grow_procs_table(k);
    if (gr < 0) return gr;
    slot = (int)old_cap;
  }

  struct keeper_proc_slot *ps = &k->procs[slot];
  if (!ps->in_use) {
    uint32_t vpid = alloc_unique_vpid(k, pid_virt_req ? pid_virt_req : pid_real);
    /* Whoever had the number before has ended, and must not be found under it any more. */
    for (uint32_t i = 0u; i < k->procs_cap; i++) if (k->procs[i].in_use && k->procs[i].pid_virt == vpid) k->procs[i].pid_virt = 0u;
    memset(ps, 0, sizeof(*ps));
    ps->in_use = 1;
    ps->reserver_cfd = -1;
    ps->pidfd = -1;
    ps->pid_real = pid_real;
    ps->pid_virt = vpid;
    ps->ppid_virt = ppid_virt;
    ps->pgid_virt = vpid;
    ps->sid_virt = vpid;
    ps->uid = ps->euid = ps->suid = ps->fsuid = uid;
    ps->gid = ps->egid = ps->sgid = ps->fsgid = gid;
    ps->ns = g_ns_first;
    ps->flags = AYANA_SHPROC_F_ALIVE | ((ps->pid_virt != ps->pid_real) ? AYANA_SHPROC_F_TRANSLATED : 0u);

    long pfd = syscall(__NR_pidfd_open, (int)pid_real, 0);
    if (pfd >= 0) {
      fcntl((int)pfd, F_SETFD, FD_CLOEXEC);
      ps->pidfd = (int)pfd;
      struct epoll_event ev;
      ev.events = EPOLLIN;
      ev.data.u64 = ep_tag(EP_KIND_PIDFD, (uint32_t)slot);
      epoll_ctl(k->ep_fd, EPOLL_CTL_ADD, ps->pidfd, &ev);
    } else if (errno == ESRCH) {
      /* Killed after it had sent the request: nothing would remove its row. */
      memset(ps, 0, sizeof(*ps));
      ps->reserver_cfd = -1;
      ps->pidfd = -1;
      cgs_unreserve(k->cg, reserve_tok);
      return -ESRCH;
    }
  } else {
    ps->flags |= AYANA_SHPROC_F_ALIVE;
    ps->flags &= ~(AYANA_SHPROC_F_ZOMBIE | AYANA_SHPROC_F_CLEANED);
  }
  cgs_proc_add(k->cg, pid_real, ps->pid_virt, ppid_virt, reserve_tok);
  publish_procs_table(k);
  return slot;
}

/* Identity sent by the runtime with PROC_FORK / PROC_EXEC. */
static void register_proc_ident(struct keeper_ctx *k, int slot, const void *pay, size_t pay_len) {
  struct ayana_keeper_ident id;
  if (slot < 0 || pay_len != sizeof(id)) return;
  memcpy(&id, pay, sizeof(id));
  struct keeper_proc_slot *ps = &k->procs[slot];
  proc_apply_ident(ps, &id);
  for (uint32_t i = 0u; i < k->guests_n; i++) if (k->guests[i].pid_real == ps->pid_real) k->guests[i] = k->guests[--k->guests_n];
  if (id.pgid_virt != 0u) ps->pgid_virt = id.pgid_virt;
  if (id.sid_virt != 0u) ps->sid_virt = id.sid_virt;
  proc_sync_groups(k, ps);
  pid_ns_joined(k, ps);
  publish_procs_table(k);
}

static int register_or_update_proc(struct keeper_ctx *k, uint32_t pid_real, uint32_t pid_virt_req,
                                   uint32_t ppid_virt, uint32_t uid, uint32_t gid) {
  return register_or_update_proc_ex(k, pid_real, pid_virt_req, ppid_virt, uid, gid, 0ULL);
}


/* A process of a restored tree takes its old number and identity, or nothing:
 * unlike fork and exec it must never be given another number. */
static int keeper_proc_restore(struct keeper_ctx *k, const struct ayana_keeper_req *req) {
  if (req->pid_real <= 1u || req->pid_virt == 0u) return -EINVAL;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && k->procs[i].pid_real == req->pid_real) return -EEXIST;
  }
  if (vpid_in_use(k, req->pid_virt)) return -EEXIST;
  vpid_give_place(k, req->pid_virt, 0);
  int s = register_or_update_proc(k, req->pid_real, req->pid_virt, (uint32_t)req->arg0,
                                  (uint32_t)req->arg2, (uint32_t)(req->arg2 >> 32));
  if (s < 0) return s;
  if (k->procs[s].pid_virt != req->pid_virt) return -EEXIST;
  k->procs[s].pgid_virt = (uint32_t)req->arg1;
  k->procs[s].sid_virt = (uint32_t)(req->arg1 >> 32);
  ns_restore(k, &k->procs[s]);
  publish_procs_table(k);
  return 0;
}

static void ctl_scan_cache(struct keeper_ctx *k, int do_clear,
                           uint32_t *out_files, uint64_t *out_bytes) {
  if (out_files) *out_files = 0u;
  if (out_bytes) *out_bytes = 0ULL;
  if (!k || k->root_real[0] == '\0') return;
  char cdir[1088];
  int n = snprintf(cdir, sizeof(cdir), "%s/.ayana/cache", k->root_real);
  if (n <= 0 || (size_t)n >= sizeof(cdir)) return;
  int dfd = open(cdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dfd < 0) return;
  DIR *d = fdopendir(dfd);
  if (!d) { close(dfd); return; }
  uint32_t cnt = 0u;
  uint64_t tot = 0ULL;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    const char *nm = de->d_name;
    size_t nl = strlen(nm);
    if (nl < 7u || strcmp(nm + nl - 6u, ".sites") != 0) continue;
    struct stat st;
    if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
    if (!S_ISREG(st.st_mode)) continue;
    if (do_clear) {
      if (unlinkat(dfd, nm, 0) == 0) {
        cnt++;
        tot += (uint64_t)st.st_size;
      }
    } else {
      cnt++;
      tot += (uint64_t)st.st_size;
    }
  }
  closedir(d);
  if (out_files) *out_files = cnt;
  if (out_bytes) *out_bytes = tot;
}

static uint32_t ctl_count_snapshots(struct keeper_ctx *k, uint32_t *out_latest_gen, uint64_t *out_bytes) {
  if (out_latest_gen) *out_latest_gen = 0u;
  if (out_bytes) *out_bytes = 0ULL;
  if (!k || k->root_real[0] == '\0') return 0u;
  char sdir[1088];
  int n = snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", k->root_real);
  if (n <= 0 || (size_t)n >= sizeof(sdir)) return 0u;
  int dfd = open(sdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dfd < 0) return 0u;
  DIR *d = fdopendir(dfd);
  if (!d) { close(dfd); return 0u; }
  uint32_t cnt = 0u, latest = 0u;
  uint64_t tot = 0ULL;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    const char *nm = de->d_name;
    if (strncmp(nm, "snap_", 5u) != 0) continue;
    size_t nl = strlen(nm);
    if (nl < 11u || strcmp(nm + nl - 5u, ".aysn") != 0) continue;
    struct stat st;
    if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) continue;
    uint32_t g = (uint32_t)strtoul(nm + 5u, NULL, 10);
    if (g > latest) latest = g;
    cnt++;
    tot += (uint64_t)st.st_size;
  }
  closedir(d);
  if (out_latest_gen) *out_latest_gen = latest;
  if (out_bytes) *out_bytes = tot;
  return cnt;
}

static int snap_write_exact(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t done = 0u;
  while (done < len) {
    ssize_t w = write(fd, p + done, len - done);
    if (w < 0) {
      if (errno == EINTR) continue;
      return -errno;
    }
    if (w == 0) return -EIO;
    done += (size_t)w;
  }
  return 0;
}

static int proc_read_stat_info_ex(pid_t pid, char *out_state, pid_t *out_ppid, uint64_t *out_starttime) {
  if (out_state) *out_state = '\0';
  if (out_ppid) *out_ppid = 0;
  if (out_starttime) *out_starttime = 0ULL;
  char sp[64], buf[1024];
  snprintf(sp, sizeof(sp), "/proc/%d/stat", (int)pid);
  int fd = open(sp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1u);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = '\0';
  char *rp = strrchr(buf, ')');
  if (!rp || rp[1] != ' ' || rp[2] == '\0') return 0;
  if (out_state) *out_state = rp[2];
  const char *p = rp + 2;
  if (out_ppid || out_starttime) {
    /* Advance to field 4 (ppid, idx 1 after ") "). */
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    if (*p == '\0') return 0;
    if (out_ppid) {
      char *ep = NULL;
      long pp = strtol(p, &ep, 10);
      if (ep == p) return 0;
      *out_ppid = (pid_t)pp;
    }
    if (out_starttime) {
      /* Advance from idx 1 (field 4) to idx 19 (field 22 = starttime): 18 fields. */
      for (int f = 1; f < 19; f++) {
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        if (*p == '\0') return 0;
      }
      char *endp = NULL;
      unsigned long long st = strtoull(p, &endp, 10);
      if (endp == p) return 0;
      *out_starttime = (uint64_t)st;
    }
  }
  return 1;
}

static int proc_read_stat_info(pid_t pid, char *out_state, uint64_t *out_starttime) {
  return proc_read_stat_info_ex(pid, out_state, NULL, out_starttime);
}

static int is_caller_or_ancestor(pid_t target, pid_t caller) {
  if (target <= 0 || caller <= 0) return 0;
  pid_t cur = caller;
  for (int depth = 0; depth < 32 && cur > 1; depth++) {
    if (cur == target) return 1;
    pid_t ppid = 0;
    if (!proc_read_stat_info_ex(cur, NULL, &ppid, NULL) || ppid <= 1 || ppid == cur) break;
    cur = ppid;
  }
  return 0;
}

static char proc_read_state_char(pid_t pid) {
  char st = '\0';
  (void)proc_read_stat_info(pid, &st, NULL);
  return st;
}

static uint32_t proc_read_thread_count(pid_t pid) {
  char sp[64], buf[1024];
  snprintf(sp, sizeof(sp), "/proc/%d/status", (int)pid);
  int fd = open(sp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0u;
  ssize_t n = read(fd, buf, sizeof(buf) - 1u);
  close(fd);
  if (n <= 0) return 0u;
  buf[n] = '\0';
  char *tp = strstr(buf, "Threads:");
  if (!tp) return 0u;
  return (uint32_t)strtoul(tp + 8, NULL, 10);
}

static int snap_read_exact_fd(int fd, void *buf, size_t len) {
  uint8_t *p = (uint8_t *)buf;
  size_t done = 0u;
  while (done < len) {
    ssize_t r = read(fd, p + done, len - done);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -errno;
    }
    if (r == 0) return -EIO;
    done += (size_t)r;
  }
  return 0;
}

static int keeper_snapshot_verify(struct keeper_ctx *k, const char *arg,
                                  char *out, size_t out_cap) {
  if (!k || !arg || !out || out_cap == 0u || k->root_real[0] == '\0') return -EINVAL;
  char *endp = NULL;
  unsigned long g = strtoul(arg, &endp, 10);
  if (endp == arg || *endp != '\0' || g == 0UL || g > 0xffffffffUL) return -EINVAL;

  char fp[1280];
  int fn = snprintf(fp, sizeof(fp), "%s/.ayana/snapshots/snap_%lu.aysn", k->root_real, g);
  if (fn <= 0 || (size_t)fn >= sizeof(fp)) return -ENAMETOOLONG;

  int fd = open(fp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -errno;

  struct ayana_snap_header h;
  int rc = snap_read_exact_fd(fd, &h, sizeof(h));
  if (rc < 0 || ayana_snap_validate_header(&h) != 0 || h.generation != (uint32_t)g) {
    close(fd);
    return (rc < 0) ? rc : -EIO;
  }

  uint32_t ps = h.page_size;
  uint8_t *pbuf = (uint8_t *)malloc(AYANA_SNAP_WINDOW);
  uint8_t *cbuf = (uint8_t *)malloc(ps);
  if (!pbuf || !cbuf) {
    free(pbuf); free(cbuf); close(fd);
    return -ENOMEM;
  }

  uint64_t ver_pages = 0ULL;
  rc = keeper_cold_verify(fd, ps, pbuf, cbuf, &ver_pages);
  free(pbuf);
  free(cbuf);
  close(fd);
  if (rc < 0) return rc;
  if (ver_pages != h.total_pages) return -EIO;

  return snprintf(out, out_cap,
                  "ok=1 gen=%u consistent=%s procs=%u pages=%llu verified_bytes=%llu\n",
                  h.generation, (h.flags & AYANA_SNAP_F_CONSISTENT) ? "yes" : "no", h.proc_count,
                  (unsigned long long)ver_pages, (unsigned long long)(ver_pages * ps));
}

/* `snapshot plan <gen>`: what a cold restore of this snapshot would do. */
static int keeper_snapshot_plan(struct keeper_ctx *k, const char *arg, char *out, size_t out_cap) {
  if (!k || k->root_real[0] == '\0') return -EINVAL;
  char *endp = NULL;
  unsigned long g = strtoul(arg, &endp, 10);
  if (endp == arg || *endp != '\0' || g == 0UL || g > 0xffffffffUL) return -EINVAL;
  char fp[1280];
  int fn = snprintf(fp, sizeof(fp), "%s/.ayana/snapshots/snap_%lu.aysn", k->root_real, g);
  if (fn <= 0 || (size_t)fn >= sizeof(fp)) return -ENAMETOOLONG;
  int fd = open(fp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -errno;
  struct ayana_snap_header h;
  int rc = snap_read_exact_fd(fd, &h, sizeof(h));
  uint32_t why = ayana_cold_header_refusal(&h);
  if (rc == 0 && (why == AYANA_COLD_REF_CORRUPT || h.generation != (uint32_t)g)) rc = -EIO;
  if (rc < 0) { close(fd); return rc; }
  if (why != AYANA_COLD_REF_NONE) {
    close(fd);
    return snprintf(out, out_cap, "gen=%lu restorable=no reason=%s\n", g, ayana_cold_refusal_str(why));
  }
  uint8_t *meta = NULL;
  uint64_t len = 0ULL;
  rc = keeper_cold_load(fd, h.page_size, &meta, &len);
  close(fd);
  if (rc < 0) return rc;
  int n = snprintf(out, out_cap, "gen=%lu restorable=yes\n", g);
  if (n > 0 && (size_t)n < out_cap) n += keeper_cold_format_plan(meta, len, out + n, out_cap - (size_t)n);
  free(meta);
  return n;
}

/* `snapshot enable|disable`: takes effect for sessions started afterwards. */
static int keeper_snapshot_switch(struct keeper_ctx *k, int on) {
  if (!k || k->root_real[0] == '\0') return -EINVAL;
  char p[1280];
  int n = snprintf(p, sizeof(p), "%s/.ayana", k->root_real);
  if (n <= 0 || (size_t)n >= sizeof(p)) return -ENAMETOOLONG;
  int rc = ensure_real_dir_nofollow(p);
  if (rc < 0) return rc;
  n = snprintf(p, sizeof(p), "%s/.ayana/snapshots", k->root_real);
  if (n <= 0 || (size_t)n >= sizeof(p)) return -ENAMETOOLONG;
  rc = ensure_real_dir_nofollow(p);
  if (rc < 0) return rc;
  n = snprintf(p, sizeof(p), "%s/.ayana/snapshots/" AYANA_COLD_OFF_NAME, k->root_real);
  if (n <= 0 || (size_t)n >= sizeof(p)) return -ENAMETOOLONG;
  if (on) return (unlink(p) == 0 || errno == ENOENT) ? 0 : -errno;
  int fd = open(p, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return -errno;
  close(fd);
  return 0;
}

static int keeper_ring_doorbell_pageout(struct keeper_ctx *k,
                                        uint32_t *out_ringed, uint32_t *out_skipped) {
  uint32_t ringed = 0u, skipped = 0u;
  pid_t self_pid = getpid();
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use || (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
    pid_t rpid = (pid_t)k->procs[i].pid_real;
    if (rpid <= 0 || rpid == self_pid || kill(rpid, 0) != 0) { skipped++; continue; }

    struct ayana_header_page rhdr;
    memset(&rhdr, 0, sizeof(rhdr));
    struct iovec rloc = { &rhdr, sizeof(rhdr) };
    struct iovec rrem = { (void *)(uintptr_t)AYANA_HEADER_ADDR_64, sizeof(rhdr) };
    if (process_vm_readv(rpid, &rloc, 1, &rrem, 1, 0) != (ssize_t)sizeof(rhdr) ||
        rhdr.magic != AYANA_HEADER_MAGIC || rhdr.version != AYANA_HEADER_VERSION ||
        rhdr.doorbell_entry == 0ULL) {
      skipped++;
      continue;
    }

    uint64_t next_req = rhdr.pageout_req + 1ULL;
    uint64_t bell_addr = AYANA_DOORBELL_ADDR_64;
    struct iovec wloc[2] = {
      { &next_req, sizeof(next_req) },
      { &bell_addr, sizeof(bell_addr) },
    };
    struct iovec wrem[2] = {
      { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, pageout_req)), sizeof(next_req) },
      { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, dispatch_table)), sizeof(bell_addr) },
    };
    if (process_vm_writev(rpid, wloc, 2, wrem, 2, 0) == (ssize_t)(sizeof(next_req) + sizeof(bell_addr))) {
      ringed++;
    } else {
      skipped++;
    }
  }
  if (out_ringed) *out_ringed = ringed;
  if (out_skipped) *out_skipped = skipped;
  return 0;
}

struct bnd_pid_entry {
  pid_t    pid;
  uint64_t starttime;
};

static int keeper_load_boundary_entries(struct keeper_ctx *k,
                                        struct bnd_pid_entry **out_arr,
                                        uint32_t *out_n) {
  *out_arr = NULL;
  *out_n = 0u;
  if (!k || k->root_real[0] == '\0') return 0;
  char bfile[1280];
  int fn = snprintf(bfile, sizeof(bfile), "%s/.ayana/snapshots/.boundary_pids", k->root_real);
  if (fn <= 0 || (size_t)fn >= sizeof(bfile)) return 0;
  int fd = open(bfile, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) {
    close(fd);
    return 0;
  }
  size_t sz = (size_t)st.st_size;
  char *buf = (char *)malloc(sz + 1u);
  if (!buf) { close(fd); return -ENOMEM; }
  size_t got = 0u;
  while (got < sz) {
    ssize_t nr = read(fd, buf + got, sz - got);
    if (nr < 0) { if (errno == EINTR) continue; break; }
    if (nr == 0) break;
    got += (size_t)nr;
  }
  close(fd);
  buf[got] = '\0';

  uint32_t cap = 64u, cnt = 0u;
  struct bnd_pid_entry *arr = (struct bnd_pid_entry *)malloc((size_t)cap * sizeof(*arr));
  if (!arr) { free(buf); return -ENOMEM; }
  const char *p = buf;
  while (*p) {
    const char *eol = strchr(p, '\n');
    long pid_v = 0L;
    unsigned long long saved_st = 0ULL;
    if (sscanf(p, "%ld %llu", &pid_v, &saved_st) == 2 &&
        pid_v > 1L && pid_v < 4194304L) {
      if (cnt >= cap) {
        uint32_t nc = cap * 2u;
        struct bnd_pid_entry *na = (struct bnd_pid_entry *)realloc(arr, (size_t)nc * sizeof(*arr));
        if (!na) { free(arr); free(buf); return -ENOMEM; }
        arr = na; cap = nc;
      }
      arr[cnt].pid = (pid_t)pid_v;
      arr[cnt].starttime = (uint64_t)saved_st;
      cnt++;
    }
    if (!eol) break;
    p = eol + 1;
  }
  free(buf);
  *out_arr = arr;
  *out_n = cnt;
  return 0;
}

static int keeper_write_boundary_entries(struct keeper_ctx *k,
                                         const struct bnd_pid_entry *arr,
                                         uint32_t n) {
  if (!k || k->root_real[0] == '\0') return 0;
  char top[1024], sdir[1088], bfile[1280], tfile[1344];
  int n1 = snprintf(top, sizeof(top), "%s/.ayana", k->root_real);
  if (n1 <= 0 || (size_t)n1 >= sizeof(top)) return -ENAMETOOLONG;
  int rc1 = ensure_real_dir_nofollow(top);
  if (rc1 < 0) return rc1;
  int n2 = snprintf(sdir, sizeof(sdir), "%s/snapshots", top);
  if (n2 <= 0 || (size_t)n2 >= sizeof(sdir)) return -ENAMETOOLONG;
  int rc2 = ensure_real_dir_nofollow(sdir);
  if (rc2 < 0) return rc2;

  int fn = snprintf(bfile, sizeof(bfile), "%s/.boundary_pids", sdir);
  if (fn <= 0 || (size_t)fn >= sizeof(bfile)) return -ENAMETOOLONG;
  if (n == 0u || !arr) {
    (void)unlink(bfile);
    return 0;
  }
  int tn = snprintf(tfile, sizeof(tfile), "%s.tmp.%d", bfile, (int)getpid());
  if (tn <= 0 || (size_t)tn >= sizeof(tfile)) return -ENAMETOOLONG;

  size_t cap = (size_t)n * 40u + 64u;
  char *buf = (char *)malloc(cap);
  if (!buf) return -ENOMEM;
  size_t pos = 0u;
  for (uint32_t i = 0u; i < n; i++) {
    int w = snprintf(buf + pos, cap - pos, "%d %llu\n",
                     (int)arr[i].pid, (unsigned long long)arr[i].starttime);
    if (w <= 0 || (size_t)w >= cap - pos) {
      free(buf);
      return -E2BIG;
    }
    pos += (size_t)w;
  }
  int fd = open(tfile, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) { int err = -errno; free(buf); return err; }
  int wrc = (pos == 0u) ? 0 : snap_write_exact(fd, buf, pos);
  free(buf);
  if (wrc == 0) (void)fsync(fd);
  close(fd);
  if (wrc < 0) { unlink(tfile); return wrc; }
  if (rename(tfile, bfile) != 0) { int err = -errno; unlink(tfile); return err; }
  return 0;
}

/* Merge newly armed (pid, starttime) pairs into existing .boundary_pids so
 * subsequent targeted `boundary stop <pid>` never drops previously stopped procs. */
static int keeper_save_boundary_pids(struct keeper_ctx *k, const pid_t *pids,
                                     const uint64_t *starttimes, uint32_t n) {
  if (!k || k->root_real[0] == '\0' || !pids || !starttimes || n == 0u) return 0;
  struct bnd_pid_entry *merged = NULL;
  uint32_t merged_n = 0u;
  int lrc = keeper_load_boundary_entries(k, &merged, &merged_n);
  if (lrc < 0) return lrc;

  /* Prune dead or recycled PIDs from previously saved .boundary_pids entries. */
  if (merged && merged_n > 0u) {
    uint32_t alive_n = 0u;
    for (uint32_t j = 0u; j < merged_n; j++) {
      char stc = '\0';
      uint64_t cur_st = 0ULL;
      if (proc_read_stat_info(merged[j].pid, &stc, &cur_st) &&
          stc != 'Z' && stc != 'X' && cur_st == merged[j].starttime) {
        merged[alive_n++] = merged[j];
      }
    }
    merged_n = alive_n;
  }

  uint32_t cap = merged_n + n + 8u;
  struct bnd_pid_entry *arr = (struct bnd_pid_entry *)realloc(merged, (size_t)cap * sizeof(*arr));
  if (!arr) { free(merged); return -ENOMEM; }
  merged = arr;

  for (uint32_t i = 0u; i < n; i++) {
    int dup = 0;
    for (uint32_t j = 0u; j < merged_n; j++) {
      if (merged[j].pid == pids[i] && merged[j].starttime == starttimes[i]) {
        dup = 1;
        break;
      }
    }
    if (!dup) {
      merged[merged_n].pid = pids[i];
      merged[merged_n].starttime = starttimes[i];
      merged_n++;
    }
  }
  int wrc = keeper_write_boundary_entries(k, merged, merged_n);
  free(merged);
  return wrc;
}

static void keeper_remove_boundary_pid(struct keeper_ctx *k, pid_t target_rpid) {
  if (!k || k->root_real[0] == '\0' || target_rpid <= 0) return;
  struct bnd_pid_entry *arr = NULL;
  uint32_t n = 0u;
  if (keeper_load_boundary_entries(k, &arr, &n) != 0 || !arr || n == 0u) {
    free(arr);
    return;
  }
  uint32_t out_n = 0u;
  for (uint32_t i = 0u; i < n; i++) {
    if (arr[i].pid != target_rpid) {
      arr[out_n++] = arr[i];
    }
  }
  (void)keeper_write_boundary_entries(k, arr, out_n);
  free(arr);
}

static void keeper_clear_boundary_pids(struct keeper_ctx *k) {
  if (!k || k->root_real[0] == '\0') return;
  char bfile[1280];
  int fn = snprintf(bfile, sizeof(bfile), "%s/.ayana/snapshots/.boundary_pids", k->root_real);
  if (fn > 0 && (size_t)fn < sizeof(bfile)) (void)unlink(bfile);
}

static void keeper_recover_boundary_pids(struct keeper_ctx *k) {
  if (!k || k->root_real[0] == '\0') return;
  struct bnd_pid_entry *arr = NULL;
  uint32_t n = 0u;
  if (keeper_load_boundary_entries(k, &arr, &n) != 0) return;
  if (!arr || n == 0u) {
    free(arr);
    keeper_clear_boundary_pids(k);
    return;
  }

  uint32_t recovered = 0u;
  uint32_t remain_n = 0u;
  pid_t self_pid = getpid();
  for (uint32_t i = 0u; i < n; i++) {
    pid_t pid_v = arr[i].pid;
    uint64_t saved_st = arr[i].starttime;
    if (pid_v <= 1 || pid_v == self_pid) continue;
    char stc = '\0';
    uint64_t cur_st = 0ULL;
    if (proc_read_stat_info(pid_v, &stc, &cur_st) &&
        stc != 'Z' && stc != 'X' && cur_st == saved_st) {
      struct ayana_header_page rhdr;
      memset(&rhdr, 0, sizeof(rhdr));
      struct iovec rloc = { &rhdr, sizeof(rhdr) };
      struct iovec rrem = { (void *)(uintptr_t)AYANA_HEADER_ADDR_64, sizeof(rhdr) };
      errno = 0;
      ssize_t rn = process_vm_readv(pid_v, &rloc, 1, &rrem, 1, 0);
      if (rn != (ssize_t)sizeof(rhdr)) {
        /* Preserve only on a genuine transient read error (rn < 0 && errno != ESRCH)
         * after re-checking /proc/<pid>/stat to guard against the race where the
         * process exited or became a zombie between the outer check and process_vm_readv.
         * Short reads (rn >= 0), ESRCH, and zombies are dropped. */
        char stc2 = '\0';
        uint64_t cur_st2 = 0ULL;
        if (rn < 0 && errno != ESRCH &&
            proc_read_stat_info(pid_v, &stc2, &cur_st2) &&
            stc2 != 'Z' && stc2 != 'X' && cur_st2 == saved_st) {
          arr[remain_n++] = arr[i];
        }
      } else if (rhdr.magic == AYANA_HEADER_MAGIC && rhdr.version == AYANA_HEADER_VERSION &&
                 rhdr.stop_state != 0ULL) {
        uint64_t zero = 0ULL;
        struct iovec wloc = { &zero, sizeof(zero) };
        struct iovec wrem = { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, stop_state)), sizeof(zero) };
        errno = 0;
        if (process_vm_writev(pid_v, &wloc, 1, &wrem, 1, 0) == (ssize_t)sizeof(zero)) {
          recovered++;
        } else {
          char stc2 = '\0';
          uint64_t cur_st2 = 0ULL;
          if (errno != ESRCH &&
              proc_read_stat_info(pid_v, &stc2, &cur_st2) &&
              stc2 != 'Z' && stc2 != 'X' && cur_st2 == saved_st) {
            arr[remain_n++] = arr[i];
          }
        }
      }
    }
  }
  /* Only clear or rewrite .boundary_pids AFTER the recovery loop finishes so a
   * crash mid-recovery never loses unrecovered entries. */
  (void)keeper_write_boundary_entries(k, arr, remain_n);
  free(arr);
  if (recovered > 0u) {
    k->recovered_boundary_pids += recovered;
    fprintf(stderr, "ayana-keeper: recovered %u stop-boundary process(es) from prior crash\n", recovered);
  }
}

static int keeper_ring_doorbell_stop(struct keeper_ctx *k, uint32_t caller_rpid,
                                     uint32_t target_pid,
                                     uint32_t *out_stopped, uint32_t *out_parked,
                                     uint32_t *out_skipped) {
  uint32_t stopped = 0u, parked = 0u, skipped = 0u;
  int target_found = 0;
  pid_t self_pid = getpid();
  size_t ccap = (size_t)(k->procs_cap ? k->procs_cap : 1u);
  pid_t *cand_pids = (pid_t *)malloc(ccap * sizeof(pid_t));
  uint64_t *cand_st = (uint64_t *)malloc(ccap * sizeof(uint64_t));
  uint32_t cand_n = 0u;
  if (!cand_pids || !cand_st) {
    free(cand_pids); free(cand_st);
    return -ENOMEM;
  }

  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use || (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
    if (target_pid != 0u && k->procs[i].pid_virt != target_pid && k->procs[i].pid_real != target_pid) {
      continue;
    }
    target_found = 1;
    pid_t rpid = (pid_t)k->procs[i].pid_real;
    /* Never arm stop boundary on self, caller, or any ancestor of caller (prevents shell deadlock). */
    if (rpid <= 0 || rpid == self_pid || is_caller_or_ancestor(rpid, (pid_t)caller_rpid) ||
        kill(rpid, 0) != 0) {
      skipped++;
      continue;
    }
    uint64_t st_time = 0ULL;
    if (!proc_read_stat_info(rpid, NULL, &st_time)) { skipped++; continue; }
    struct ayana_header_page rhdr;
    memset(&rhdr, 0, sizeof(rhdr));
    struct iovec rloc = { &rhdr, sizeof(rhdr) };
    struct iovec rrem = { (void *)(uintptr_t)AYANA_HEADER_ADDR_64, sizeof(rhdr) };
    if (process_vm_readv(rpid, &rloc, 1, &rrem, 1, 0) != (ssize_t)sizeof(rhdr) ||
        rhdr.magic != AYANA_HEADER_MAGIC || rhdr.version != AYANA_HEADER_VERSION ||
        rhdr.doorbell_entry == 0ULL) {
      skipped++;
      continue;
    }
    cand_pids[cand_n] = rpid;
    cand_st[cand_n] = st_time;
    cand_n++;
  }

  if (target_pid != 0u && !target_found) {
    free(cand_pids); free(cand_st);
    return -ESRCH;
  }

  if (cand_n > 0u) {
    /* Merge into .boundary_pids BEFORE arming stop_state. */
    int brc = keeper_save_boundary_pids(k, cand_pids, cand_st, cand_n);
    if (brc < 0) {
      free(cand_pids); free(cand_st);
      return brc;
    }
    for (uint32_t i = 0u; i < cand_n; i++) {
      /* Single-writer stop_state = 1ULL + dispatch_table doorbell ring;
       * NEVER touches pending_exit_work OR doorbell_work! */
      uint64_t one = 1ULL;
      uint64_t bell_addr = AYANA_DOORBELL_ADDR_64;
      struct iovec wloc[2] = {
        { &one, sizeof(one) },
        { &bell_addr, sizeof(bell_addr) },
      };
      struct iovec wrem[2] = {
        { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, stop_state)), sizeof(one) },
        { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, dispatch_table)), sizeof(bell_addr) },
      };
      if (process_vm_writev(cand_pids[i], wloc, 2, wrem, 2, 0) ==
          (ssize_t)(sizeof(one) + sizeof(bell_addr))) {
        stopped++;
      } else {
        skipped++;
      }
    }
    usleep(5000);
    for (uint32_t i = 0u; i < cand_n; i++) {
      uint64_t pk = 0ULL;
      struct iovec ploc = { &pk, sizeof(pk) };
      struct iovec prem = { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, parked_threads)), sizeof(pk) };
      if (process_vm_readv(cand_pids[i], &ploc, 1, &prem, 1, 0) == (ssize_t)sizeof(pk) && pk > 0ULL) {
        parked++;
      }
    }
  }
  free(cand_pids);
  free(cand_st);
  if (out_stopped) *out_stopped = stopped;
  if (out_parked) *out_parked = parked;
  if (out_skipped) *out_skipped = skipped;
  return 0;
}

static int keeper_clear_stop_boundary(struct keeper_ctx *k, uint32_t target_pid,
                                      uint32_t *out_resumed, uint32_t *out_skipped) {
  uint32_t resumed = 0u, skipped = 0u;
  int target_found = 0;
  pid_t target_rpid = 0;
  pid_t self_pid = getpid();
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use || (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
    if (target_pid != 0u && k->procs[i].pid_virt != target_pid && k->procs[i].pid_real != target_pid) {
      continue;
    }
    target_found = 1;
    pid_t rpid = (pid_t)k->procs[i].pid_real;
    target_rpid = rpid;
    if (rpid <= 0 || rpid == self_pid || kill(rpid, 0) != 0) { skipped++; continue; }
    struct ayana_header_page rhdr;
    memset(&rhdr, 0, sizeof(rhdr));
    struct iovec rloc = { &rhdr, sizeof(rhdr) };
    struct iovec rrem = { (void *)(uintptr_t)AYANA_HEADER_ADDR_64, sizeof(rhdr) };
    if (process_vm_readv(rpid, &rloc, 1, &rrem, 1, 0) != (ssize_t)sizeof(rhdr) ||
        rhdr.magic != AYANA_HEADER_MAGIC || rhdr.version != AYANA_HEADER_VERSION) {
      skipped++;
      continue;
    }
    uint64_t zero = 0ULL;
    struct iovec wloc = { &zero, sizeof(zero) };
    struct iovec wrem = { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, stop_state)), sizeof(zero) };
    if (process_vm_writev(rpid, &wloc, 1, &wrem, 1, 0) == (ssize_t)sizeof(zero)) {
      resumed++;
    } else {
      skipped++;
    }
  }
  if (target_pid != 0u && !target_found) return -ESRCH;
  if (target_pid == 0u) {
    keeper_clear_boundary_pids(k);
  } else if (target_rpid > 0) {
    keeper_remove_boundary_pid(k, target_rpid);
  }
  if (out_resumed) *out_resumed = resumed;
  if (out_skipped) *out_skipped = skipped;
  return 0;
}

static int cold_op_hold(void *ud, uint32_t rpid, uint64_t starttime) {
  return keeper_tracer_rpc((struct keeper_ctx *)ud, TCMD_HOLD, rpid, HOLD_R_SNAPSHOT, starttime, 0ULL);
}

/* Waits for the answer, so whoever asks the keeper next finds the process running. */
static void cold_op_unhold(void *ud, uint32_t rpid) {
  (void)keeper_tracer_rpc((struct keeper_ctx *)ud, TCMD_UNHOLD, rpid, HOLD_R_SNAPSHOT, 0ULL, 0ULL);
}

static int cold_op_held(void *ud, uint32_t rpid) {
  int rc = keeper_tracer_rpc((struct keeper_ctx *)ud, TCMD_HELD, rpid, 0u, 0ULL, 0ULL);
  return (rc == -ETIMEDOUT) ? 0 : rc;
}

static int cold_op_regs(void *ud, uint32_t rpid, uint32_t tid, struct keeper_cold_regs *out) {
  struct keeper_ctx *k = (struct keeper_ctx *)ud;
  int rc = keeper_tracer_rpc(k, TCMD_COLD_REGS, rpid, 0u, tid, 0ULL);
  if (rc == 0) *out = k->cold_regs;
  return rc;
}

static uint32_t cold_op_name(void *ud, uint32_t proto, uint8_t *sa, uint32_t len, uint32_t cap) {
  struct keeper_ctx *k = (struct keeper_ctx *)ud;
  uint16_t fam;
  memcpy(&fam, sa, 2u);
  proto = proto == IPPROTO_UDP ? AYANA_PORT_PROTO_UDP : AYANA_PORT_PROTO_TCP;
  if ((fam == AF_INET && len >= 16u) || (fam == AF_INET6 && len >= 24u)) {
    uint16_t port = (uint16_t)((sa[2] << 8) | sa[3]);
    for (uint32_t i = 0u; i < k->ports_cap && port != 0u; i++) {
      const struct ayana_sh_port *r = &k->ports[i].row;
      if (!k->ports[i].in_use || r->real_port != port || r->proto != proto) continue;
      sa[2] = (uint8_t)(r->virt_port >> 8);
      sa[3] = (uint8_t)r->virt_port;
      break;
    }
  } else if (fam == AF_UNIX && len > 3u && sa[2] == 0u) {
    for (uint32_t i = 0u; i < k->unix_cap; i++) {
      const struct ayana_sh_unix *r = &k->unix_socks[i].row;
      if (!k->unix_socks[i].in_use || r->real_len != len - 3u || memcmp(r->real_name, sa + 3, r->real_len) != 0 ||
          3u + r->virt_len > cap) {
        continue;
      }
      memcpy(sa + 3, r->virt_name, r->virt_len);
      return 3u + r->virt_len;
    }
  }
  return len;
}

static struct keeper_cold *keeper_cold_collect(struct keeper_ctx *k, uint32_t gen, uint32_t caller_rpid) {
  struct keeper_cold_ops ops = { k, cold_op_hold, cold_op_unhold, cold_op_held, cold_op_regs, cold_op_name };
  struct keeper_cold *cs = keeper_cold_begin(k->root_real, k->state_fd, gen, &ops);
  if (!cs) return NULL;
  keeper_cold_set_spaces(cs, k->ns, k->ns_n, k->mounts.rows, k->mounts.n);
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    const struct keeper_proc_slot *ps = &k->procs[i];
    if (!ps->in_use || ps->pid_real <= 1u || ps->pid_real == (uint32_t)getpid() || kill((pid_t)ps->pid_real, 0) != 0) continue;
    struct keeper_cold_row row = { ps->pid_real, ps->pid_virt, ps->pgid_virt, ps->sid_virt,
                                   ps->uid, ps->gid, ps->pid_real == caller_rpid ? 1u : 0u, ps->ns };
    if (keeper_cold_add(cs, &row) == -ENOMEM) { keeper_cold_end(cs); return NULL; }
  }
  return cs;
}

/* Bring threads caught in the middle of a call to a point worth saving. The
 * list of parked processes is on disk first, as for `boundary stop`; *before
 * is what the list held until then. */
static int keeper_cold_quiet(struct keeper_ctx *k, struct keeper_cold *cs,
                             struct bnd_pid_entry **before, uint32_t *before_n) {
  uint32_t cap = k->procs_cap ? k->procs_cap : 1u;
  pid_t *pids = (pid_t *)malloc((size_t)cap * sizeof(*pids));
  uint64_t *starts = (uint64_t *)malloc((size_t)cap * sizeof(*starts));
  int still = 1;
  if (pids && starts) {
    uint32_t n = keeper_cold_unsettled(cs, pids, starts, cap);
    if (n > 0u && keeper_load_boundary_entries(k, before, before_n) == 0 &&
        keeper_save_boundary_pids(k, pids, starts, n) == 0) {
      still = keeper_cold_settle(cs);
    }
  }
  free(pids);
  free(starts);
  return still;
}

/* Everything that ends the special treatment of the frozen processes. */
static void keeper_cold_finish(struct keeper_ctx *k, struct keeper_cold *cs, int saved,
                               struct bnd_pid_entry *before, uint32_t before_n) {
  if (!cs) return;
  if (saved) keeper_cold_drop_records(k->root_real);
  if (keeper_cold_release(cs, saved)) (void)keeper_write_boundary_entries(k, before, before_n);
  keeper_cold_end(cs);
  free(before);
}

/* A terminal of the app: the first process in it, and the app's own name for it. */
struct keeper_tab {
  uint32_t rpid;
  uint64_t start;
  char     name[32];
};

static int keeper_tab_set(struct keeper_ctx *k, uint32_t rpid, const char *name) {
  uint64_t start = 0ULL;
  size_t nl = strlen(name);
  if (rpid <= 1u || nl == 0u || nl >= sizeof(k->tabs[0].name)) return -EINVAL;
  if (!proc_read_stat_info((pid_t)rpid, NULL, &start)) return -ESRCH;
  uint32_t n = 0u;
  for (uint32_t i = 0u; i < k->tabs_n; i++) {
    uint64_t st = 0ULL;
    if (strcmp(k->tabs[i].name, name) == 0 || k->tabs[i].rpid == rpid) continue;
    if (!proc_read_stat_info((pid_t)k->tabs[i].rpid, NULL, &st) || st != k->tabs[i].start) continue;
    k->tabs[n++] = k->tabs[i];
  }
  k->tabs_n = n;
  if (n == k->tabs_cap) {
    uint32_t nc = k->tabs_cap ? k->tabs_cap * 2u : 8u;
    struct keeper_tab *nt = (struct keeper_tab *)realloc(k->tabs, (size_t)nc * sizeof(*nt));
    if (!nt) return -ENOMEM;
    k->tabs = nt;
    k->tabs_cap = nc;
  }
  k->tabs[n].rpid = rpid;
  k->tabs[n].start = start;
  memcpy(k->tabs[n].name, name, nl + 1u);
  k->tabs_n = n + 1u;
  return 0;
}

/* "<name> <number of its first process>" for each terminal; NULL without any. */
static char *keeper_tabs_text(struct keeper_ctx *k) {
  size_t cap = (size_t)k->tabs_n * 48u + 1u, n = 0u;
  char *out = (char *)calloc(1u, cap);
  for (uint32_t i = 0u; out && i < k->tabs_n; i++) {
    uint64_t start = 0ULL;
    if (!proc_read_stat_info((pid_t)k->tabs[i].rpid, NULL, &start) || start != k->tabs[i].start) continue;
    for (uint32_t j = 0u; j < k->procs_cap; j++) {
      const struct keeper_proc_slot *ps = &k->procs[j];
      if (!ps->in_use || ps->pid_real != k->tabs[i].rpid || (ps->flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
      n += (size_t)snprintf(out + n, cap - n, "%s %u\n", k->tabs[i].name, ps->pid_virt);
      break;
    }
  }
  return out;
}

/* A number that changes when any process of the container starts, ends or runs. */
static uint64_t keeper_work(const struct keeper_ctx *k) {
  uint64_t sum = 0ULL;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    const struct keeper_proc_slot *ps = &k->procs[i];
    if (!ps->in_use || (ps->flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
    char path[64], b[1024];
    snprintf(path, sizeof(path), "/proc/%u/stat", ps->pid_real);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ssize_t n = read(fd, b, sizeof(b) - 1u);
    close(fd);
    if (n <= 0) continue;
    b[n] = '\0';
    char *c = strrchr(b, ')'), *save = NULL;
    uint64_t one = 0ULL;
    int f = 3;
    for (char *t = c ? strtok_r(c + 1, " ", &save) : NULL; t && f <= 22; t = strtok_r(NULL, " ", &save), f++) {
      if (f == 14 || f == 15 || f == 22) one = (one + strtoull(t, NULL, 10)) * 0x9e3779b97f4a7c15ULL;
    }
    sum += (one ^ (one >> 29)) * 0xbf58476d1ce4e5b9ULL;
  }
  return sum;
}

static uint32_t keeper_drop_older_snapshots(const char *sdir, uint32_t gen) {
  DIR *d = opendir(sdir);
  if (!d) return 0u;
  uint32_t dropped = 0u;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    char *end = NULL;
    if (strncmp(de->d_name, "snap_", 5u) != 0) continue;
    unsigned long g = strtoul(de->d_name + 5, &end, 10);
    if (g < gen && strcmp(end, ".aysn") == 0 && unlinkat(dirfd(d), de->d_name, 0) == 0) dropped++;
  }
  closedir(d);
  return dropped;
}

static int keeper_snapshot_save(struct keeper_ctx *k, uint32_t caller_rpid,
                                struct ayana_snap_header *out_hdr) {
  if (!k || k->root_real[0] == '\0') return -EINVAL;

  char top[1024], sdir[1088];
  int n1 = snprintf(top, sizeof(top), "%s/.ayana", k->root_real);
  if (n1 <= 0 || (size_t)n1 >= sizeof(top)) return -ENAMETOOLONG;
  int rc1 = ensure_real_dir_nofollow(top);
  if (rc1 < 0) return rc1;
  int n2 = snprintf(sdir, sizeof(sdir), "%s/snapshots", top);
  if (n2 <= 0 || (size_t)n2 >= sizeof(sdir)) return -ENAMETOOLONG;
  int rc2 = ensure_real_dir_nofollow(sdir);
  if (rc2 < 0) return rc2;

  /* Disk space guard (execution-model section 9: Storage). */
  struct statvfs svfs;
  uint64_t room = UINT64_MAX;
  if (statvfs(sdir, &svfs) == 0) {
    uint64_t avail = (uint64_t)svfs.f_bavail * (uint64_t)svfs.f_frsize;
    if (avail < AYANA_SNAP_MIN_FREE_BYTES) return -ENOSPC;
    /* The last one stays until this one is done, and the phone needs room for everything else:
     * no more than half of what is left. */
    room = avail - AYANA_SNAP_MIN_FREE_BYTES;
    if (room > avail / 2u) room = avail / 2u;
  }

  uint32_t existing_latest = 0u;
  (void)ctl_count_snapshots(k, &existing_latest, NULL);
  if (k->next_snap_gen <= existing_latest) k->next_snap_gen = existing_latest + 1u;
  if (k->next_snap_gen == 0u) k->next_snap_gen = 1u;
  uint32_t gen = k->next_snap_gen;

  uint32_t page_size = (uint32_t)sysconf(_SC_PAGESIZE);
  if (page_size < 4096u || page_size > 65536u) page_size = 4096u;

  char final_p[1280], tmp_p[1344];
  int fn = snprintf(final_p, sizeof(final_p), "%s/snap_%u.aysn", sdir, gen);
  if (fn <= 0 || (size_t)fn >= sizeof(final_p)) return -ENAMETOOLONG;
  int tn = snprintf(tmp_p, sizeof(tmp_p), "%s.tmp.%d.%u", final_p, (int)getpid(), ++k->next_cache_tmp_seq);
  if (tn <= 0 || (size_t)tn >= sizeof(tmp_p)) return -ENAMETOOLONG;

  int fd = open(tmp_p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return -errno;

  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  struct ayana_snap_header hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.magic = AYANA_SNAP_MAGIC;
  hdr.version = AYANA_SNAP_VERSION;
  hdr.generation = gen;
  hdr.page_size = page_size;
  hdr.container_id = k->container_id;
  hdr.timestamp_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;

  /* An empty header keeps the place: a file cut short is not a snapshot. */
  if (ftruncate(fd, (off_t)sizeof(hdr)) != 0) { int err = -errno; close(fd); unlink(tmp_p); return err; }

  /* Every process but the caller stands still from here to keeper_cold_finish(),
   * so memory, maps and descriptors are of one moment. */
  struct keeper_cold *cold = keeper_cold_collect(k, gen, caller_rpid);
  if (!cold) { close(fd); unlink(tmp_p); return -ENOMEM; }
  int still = keeper_cold_freeze(cold);
  if (caller_rpid != 0u && proc_read_thread_count((pid_t)caller_rpid) > 1u) still = 0;
  struct bnd_pid_entry *parked_before = NULL;
  uint32_t parked_before_n = 0u;
  if (!keeper_cold_quiet(k, cold, &parked_before, &parked_before_n)) still = 0;
  if (still) hdr.flags |= AYANA_SNAP_F_CONSISTENT;
  if (caller_rpid == 0u) hdr.flags |= AYANA_SNAP_F_BY_APP;
  int wrc = keeper_cold_write(cold, fd, &hdr, room);
  if (wrc == 0 && pwrite(fd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr)) wrc = -EIO;
  /* Only what can be resumed takes the place of the last one. */
  close(fd);
  if (wrc == 0 && rename(tmp_p, final_p) != 0) wrc = -errno;
  if (wrc == 0 && still) {
    char *tabs = keeper_tabs_text(k);
    wrc = keeper_cold_set_current(k->root_real, gen, tabs);
    free(tabs);
  }
  keeper_cold_finish(k, cold, wrc == 0 && still, parked_before, parked_before_n);
  if (wrc < 0) {
    fprintf(stderr, "ayana-keeper: snapshot %u was not saved: %s\n", gen, strerror(-wrc));
    unlink(tmp_p);
    unlink(final_p);
    return wrc;
  }
  k->next_snap_gen = gen + 1u;
  if (still) {
    /* What was before cannot be resumed any more, nor can anything else come back. */
    keeper_drop_older_snapshots(sdir, gen);
    k->kept_n = 0u;
    saved_spaces(k, 0);
    k->saved_work = keeper_work(k);
    k->saved_any = 1;
  }
  if (out_hdr) *out_hdr = hdr;
  return 0;
}

static int keeper_snapshot_list_fmt(struct keeper_ctx *k, char *out, size_t out_cap) {
  if (!k || !out || out_cap == 0u) return -EINVAL;
  out[0] = '\0';
  if (k->root_real[0] == '\0') {
    return snprintf(out, out_cap, "snapshots=0\n");
  }
  char sdir[1088];
  int sn = snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", k->root_real);
  if (sn <= 0 || (size_t)sn >= sizeof(sdir)) return -ENAMETOOLONG;
  int dfd = open(sdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dfd < 0) return snprintf(out, out_cap, "snapshots=0\n");
  DIR *d = fdopendir(dfd);
  if (!d) { close(dfd); return snprintf(out, out_cap, "snapshots=0\n"); }

  uint32_t gens[64];
  uint32_t ng = 0u;
  struct dirent *de;
  while (ng < 64u && (de = readdir(d)) != NULL) {
    const char *nm = de->d_name;
    size_t nl = strlen(nm);
    if (strncmp(nm, "snap_", 5u) != 0 || nl < 11u || strcmp(nm + nl - 5u, ".aysn") != 0) continue;
    gens[ng++] = (uint32_t)strtoul(nm + 5u, NULL, 10);
  }
  closedir(d);

  for (uint32_t i = 0u; i < ng; i++) {
    for (uint32_t j = i + 1u; j < ng; j++) {
      if (gens[j] < gens[i]) { uint32_t tmp = gens[i]; gens[i] = gens[j]; gens[j] = tmp; }
    }
  }
  size_t pos = 0u;
  pos += (size_t)snprintf(out + pos, out_cap - pos, "snapshots=%u\n", ng);
  for (uint32_t i = 0u; i < ng && pos + 160u < out_cap; i++) {
    char fp[1280];
    snprintf(fp, sizeof(fp), "%s/snap_%u.aysn", sdir, gens[i]);
    struct stat st;
    if (lstat(fp, &st) != 0 || !S_ISREG(st.st_mode)) continue;
    int sfd = open(fp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct ayana_snap_header h;
    memset(&h, 0, sizeof(h));
    if (sfd >= 0) {
      ssize_t rn = read(sfd, &h, sizeof(h));
      close(sfd);
      if (rn == (ssize_t)sizeof(h) && ayana_snap_validate_header(&h) == 0) {
        pos += (size_t)snprintf(out + pos, out_cap - pos,
                                "gen=%u consistent=%s procs=%u pages=%llu file_bytes=%llu age_sec=%lld by=%s\n",
                                h.generation, (h.flags & AYANA_SNAP_F_CONSISTENT) ? "yes" : "no",
                                h.proc_count, (unsigned long long)h.total_pages,
                                (unsigned long long)st.st_size, (long long)(time(NULL) - st.st_mtime),
                                (h.flags & AYANA_SNAP_F_BY_APP) ? "app" : "command");
      }
    }
  }
  return (int)pos;
}

static int keeper_snapshot_delete(struct keeper_ctx *k, const char *arg, uint32_t *out_deleted) {
  if (out_deleted) *out_deleted = 0u;
  if (!k || !arg || k->root_real[0] == '\0') return -EINVAL;
  char sdir[1088];
  int sn = snprintf(sdir, sizeof(sdir), "%s/.ayana/snapshots", k->root_real);
  if (sn <= 0 || (size_t)sn >= sizeof(sdir)) return -ENAMETOOLONG;
  if (strcmp(arg, "all") == 0) {
    char cur[1280];
    snprintf(cur, sizeof(cur), "%s/" AYANA_COLD_CURRENT_NAME, sdir);
    (void)unlink(cur);
    uint32_t cnt = keeper_drop_older_snapshots(sdir, UINT32_MAX);
    keeper_cold_drop_records(k->root_real);
    k->kept_n = 0u;
    saved_spaces(k, 1);
    k->saved_any = 0;
    if (out_deleted) *out_deleted = cnt;
    return 0;
  }
  char *endp = NULL;
  unsigned long g = strtoul(arg, &endp, 10);
  if (endp == arg || *endp != '\0' || g == 0UL || g > 0xffffffffUL) return -EINVAL;
  char fp[1280];
  snprintf(fp, sizeof(fp), "%s/snap_%lu.aysn", sdir, g);
  if (unlink(fp) != 0) return -errno;
  saved_spaces(k, 1);
  k->saved_work = 0ULL;
  if (out_deleted) *out_deleted = 1u;
  return 0;
}

static char *uts_name(struct keeper_ctx *k, uint32_t id, int domain);

static int ctl_format_status(struct keeper_ctx *k, char *out, size_t out_cap) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  double up = (double)(now.tv_sec - k->start_ts.tv_sec) +
              (double)(now.tv_nsec - k->start_ts.tv_nsec) / 1e9;
  if (up < 0.0) up = 0.0;
  uint32_t alive = 0u, vfds_used = 0u, ports_used = 0u, unix_used = 0u;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE)) alive++;
  }
  for (uint32_t i = 0u; i < k->vfds_cap; i++) {
    if (k->vfds[i].in_use) vfds_used++;
  }
  for (uint32_t i = 0u; i < k->ports_cap; i++) {
    if (k->ports[i].in_use) ports_used++;
  }
  for (uint32_t i = 0u; i < k->unix_cap; i++) {
    if (k->unix_socks[i].in_use) unix_used++;
  }
  uint32_t c_files = 0u, s_latest = 0u;
  uint64_t c_bytes = 0ULL, s_bytes = 0ULL;
  ctl_scan_cache(k, 0, &c_files, &c_bytes);
  uint32_t s_cnt = ctl_count_snapshots(k, &s_latest, &s_bytes);
  const char *hn = uts_name(k, 1u, 0);
  return snprintf(out, out_cap,
                  "keeper_pid=%d\n"
                  "uptime_sec=%.2f\n"
                  "hostname=%s\n"
                  "procs=%u/%u\n"
                  "vfds=%u/%u\n"
                  "ports=%u/%u\n"
                  "unix=%u/%u\n"
                  "shstate_bytes=%llu\n"
                  "cache_files=%u\n"
                  "cache_bytes=%llu\n"
                  "snapshots=%u\n"
                  "snapshot_latest_gen=%u\n"
                  "snapshot_bytes=%llu\n"
                  "recovered_boundary=%u\n",
                  (int)getpid(), up, hn,
                  alive, k->procs_hard_cap,
                  vfds_used, AYANA_KEEPER_HARD_MAX_VFDS,
                  ports_used, AYANA_KEEPER_HARD_MAX_PORTS,
                  unix_used, AYANA_KEEPER_HARD_MAX_UNIX,
                  (unsigned long long)k->sh_size,
                  c_files, (unsigned long long)c_bytes,
                  s_cnt, s_latest, (unsigned long long)s_bytes, k->recovered_boundary_pids);
}

static int ctl_handle_command(struct keeper_ctx *k, struct keeper_vfd_slot *vs,
                              uint32_t caller_rpid, const char *raw, uint32_t raw_len) {
  char cmd[256];
  uint32_t len = (raw_len < sizeof(cmd) - 1u) ? raw_len : (uint32_t)(sizeof(cmd) - 1u);
  memcpy(cmd, raw, len);
  cmd[len] = '\0';
  while (len > 0u && (cmd[len - 1u] == '\n' || cmd[len - 1u] == '\r' ||
                      cmd[len - 1u] == ' ' || cmd[len - 1u] == '\t')) {
    cmd[--len] = '\0';
  }
  char *p = cmd;
  while (*p == ' ' || *p == '\t') p++;
  if (*p == '\0') return -EINVAL;

  int n = 0;
  if (strcmp(p, "status") == 0) {
    n = ctl_format_status(k, vs->content, sizeof(vs->content));
  } else if (strcmp(p, "cache stats") == 0) {
    uint32_t cf = 0u; uint64_t cb = 0ULL;
    ctl_scan_cache(k, 0, &cf, &cb);
    n = snprintf(vs->content, sizeof(vs->content),
                 "cache_files=%u cache_bytes=%llu\n", cf, (unsigned long long)cb);
  } else if (strcmp(p, "cache clear") == 0) {
    uint32_t cf = 0u; uint64_t cb = 0ULL;
    ctl_scan_cache(k, 1, &cf, &cb);
    n = snprintf(vs->content, sizeof(vs->content),
                 "cleared=%u bytes=%llu\n", cf, (unsigned long long)cb);
  } else if (strcmp(p, "snapshot save") == 0 || strcmp(p, "snapshot save full") == 0) {
    struct ayana_snap_header sh;
    int sr = keeper_snapshot_save(k, caller_rpid, &sh);
    if (sr < 0) return sr;
    n = snprintf(vs->content, sizeof(vs->content),
                 "gen=%u consistent=%s procs=%u pages=%llu raw_bytes=%llu compressed_bytes=%llu\n",
                 sh.generation, (sh.flags & AYANA_SNAP_F_CONSISTENT) ? "yes" : "no", sh.proc_count,
                 (unsigned long long)sh.total_pages, (unsigned long long)(sh.total_pages * sh.page_size),
                 (unsigned long long)sh.compressed_bytes);
  } else if (strcmp(p, "snapshot list") == 0) {
    n = keeper_snapshot_list_fmt(k, vs->content, sizeof(vs->content));
  } else if (strncmp(p, "snapshot verify ", 16u) == 0) {
    const char *arg = p + 16;
    while (*arg == ' ' || *arg == '\t') arg++;
    n = keeper_snapshot_verify(k, arg, vs->content, sizeof(vs->content));
    if (n < 0) return n;
  } else if (strncmp(p, "snapshot plan ", 14u) == 0) {
    const char *arg = p + 14;
    while (*arg == ' ' || *arg == '\t') arg++;
    n = keeper_snapshot_plan(k, arg, vs->content, sizeof(vs->content));
    if (n < 0) return n;
  } else if (strcmp(p, "snapshot enable") == 0 || strcmp(p, "snapshot disable") == 0) {
    int on = (strcmp(p, "snapshot enable") == 0) ? 1 : 0;
    int er = keeper_snapshot_switch(k, on);
    if (er < 0) return er;
    n = snprintf(vs->content, sizeof(vs->content), "snapshots_enabled=%d applies_to=new_sessions\n", on);
  } else if (strncmp(p, "snapshot delete ", 16u) == 0) {
    const char *arg = p + 16;
    while (*arg == ' ' || *arg == '\t') arg++;
    uint32_t del = 0u;
    int dr = keeper_snapshot_delete(k, arg, &del);
    if (dr < 0) return dr;
    n = snprintf(vs->content, sizeof(vs->content), "deleted=%u\n", del);
  } else if (strcmp(p, "pageout") == 0) {
    uint32_t ringed = 0u, skipped = 0u;
    (void)keeper_ring_doorbell_pageout(k, &ringed, &skipped);
    n = snprintf(vs->content, sizeof(vs->content), "ringed=%u skipped=%u\n", ringed, skipped);
  } else if (strcmp(p, "boundary stop") == 0 || strncmp(p, "boundary stop ", 14u) == 0) {
    uint32_t tpid = 0u;
    if (p[13] == ' ') {
      const char *arg = p + 14;
      while (*arg == ' ' || *arg == '\t') arg++;
      char *endp = NULL;
      unsigned long v = strtoul(arg, &endp, 10);
      if (endp == arg || *endp != '\0' || v == 0UL || v > 0xffffffffUL) return -EINVAL;
      tpid = (uint32_t)v;
    }
    uint32_t stopped = 0u, parked = 0u, skipped = 0u;
    int brc = keeper_ring_doorbell_stop(k, caller_rpid, tpid, &stopped, &parked, &skipped);
    if (brc < 0) return brc;
    n = snprintf(vs->content, sizeof(vs->content), "stopped=%u parked=%u skipped=%u\n",
                 stopped, parked, skipped);
  } else if (strcmp(p, "boundary resume") == 0 || strncmp(p, "boundary resume ", 16u) == 0) {
    uint32_t tpid = 0u;
    if (p[15] == ' ') {
      const char *arg = p + 16;
      while (*arg == ' ' || *arg == '\t') arg++;
      char *endp = NULL;
      unsigned long v = strtoul(arg, &endp, 10);
      if (endp == arg || *endp != '\0' || v == 0UL || v > 0xffffffffUL) return -EINVAL;
      tpid = (uint32_t)v;
    }
    uint32_t resumed = 0u, skipped = 0u;
    int brc = keeper_clear_stop_boundary(k, tpid, &resumed, &skipped);
    if (brc < 0) return brc;
    n = snprintf(vs->content, sizeof(vs->content), "resumed=%u skipped=%u\n", resumed, skipped);
  } else {
    return -EINVAL;
  }

  vs->content_len = (n > 0) ? (uint32_t)n : 0u;
  if (vs->content_len > sizeof(vs->content)) vs->content_len = sizeof(vs->content);
  vs->offset = 0ULL;
  vs->ctl_reply_ready = 1u;
  return 0;
}

/* ---- namespaces ---------------------------------------------------------- */

static struct ayana_sh_ns *ns_row(const struct keeper_ctx *k, uint32_t id) {
  for (uint32_t i = 0u; i < k->ns_n; i++) if (k->ns[i].ns_id == id) return &k->ns[i];
  return NULL;
}

static struct userns_table userns_of(const struct keeper_ctx *k) {
  struct userns_table t = { k->ns, k->ns_n };
  return t;
}

/* The name of a uts namespace, 65 bytes; NULL when there is no such namespace. */
static char *uts_name(struct keeper_ctx *k, uint32_t id, int domain) {
  struct ayana_sh_ns *n = ns_row(k, id);
  if (!n || n->kind != AYANA_NS_UTS) return NULL;
  return domain ? n->u.uts.domainname : n->u.uts.nodename;
}

static void sh_flag(struct keeper_ctx *k, uint32_t flag, int on) {
  uint32_t *at = &((struct ayana_shstate_header *)k->sh_rw)->flags;
  if (on) (void)__atomic_or_fetch(at, flag, __ATOMIC_RELEASE);
  else (void)__atomic_and_fetch(at, ~flag, __ATOMIC_RELEASE);
}

static void publish_ns_table(struct keeper_ctx *k) {
  if (!k->sh_rw) return;
  (void)publish_cells(k, AYANA_TBL_NAMESPACES, k->ns, sizeof(k->ns[0]), k->ns_n);
  for (uint32_t i = 0u; i < k->ns_n; i++) if (k->ns[i].kind == AYANA_NS_NET) sh_flag(k, AYANA_SHSTATE_F_NETS, 1);
}

static void publish_mounts(struct keeper_ctx *k) {
  if (publish_cells(k, AYANA_TBL_MOUNTS, k->mounts.rows, sizeof(k->mounts.rows[0]), k->mounts.n) != 0) {
    fprintf(stderr, "ayana-keeper: no room for the mounts\n");
  }
}

static const char *const g_ns_names[AYANA_NS_KINDS] = AYANA_NS_NAMES;

/* An open file of /proc/<pid>/ns is known by such a name, which says what it stands for. */
static int ns_file_name(char *out, size_t cap, uint32_t kind, uint32_t id) {
  return snprintf(out, cap, "ns:%s:%u", g_ns_names[kind == AYANA_NS_PID_KIDS ? AYANA_NS_PID : kind], id);
}

/* The numbers of processes in a process namespace, as ayana_pid_in_ns and its like have them. */
static int pid_ns_sees(struct keeper_ctx *k, uint32_t from, uint32_t ns) {
  for (uint32_t i = 0u; from > 1u && ns != from; i++) {
    const struct ayana_sh_ns *n = (ns > 1u && i <= AYANA_NS_DEPTH) ? ns_row(k, ns) : NULL;
    if (!n) return 0;
    ns = n->u.pid.parent;
  }
  return 1;
}

static uint32_t pid_in_ns(struct keeper_ctx *k, uint32_t ns, uint32_t vpid) {
  if (ns <= 1u || vpid == 0u) return vpid;
  const struct ayana_sh_ns *n = ns_row(k, ns);
  if (!n || n->u.pid.init == 0u) return 0u;
  if (vpid == n->u.pid.init) return 1u;
  if (vpid == 1u) return 0u;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && k->procs[i].pid_virt == vpid) return pid_ns_sees(k, ns, k->procs[i].ns.id[AYANA_NS_PID]) ? vpid : 0u;
  }
  return vpid; /* a thread */
}

static uint32_t cg_op_number(void *ud, uint32_t ns, uint32_t pid, int to_container) {
  struct keeper_ctx *k = (struct keeper_ctx *)ud;
  if (ns <= 1u || !to_container) return pid_in_ns(k, ns, pid);
  if (pid != 1u) return pid_in_ns(k, ns, pid) == pid ? pid : 0u;
  const struct ayana_sh_ns *n = ns_row(k, ns);
  return n ? n->u.pid.init : 0u;
}

static void kill_slot(const struct keeper_proc_slot *ps) {
  if (ps->pidfd >= 0) (void)syscall(__NR_pidfd_send_signal, ps->pidfd, SIGKILL, NULL, 0);
}

/* A process is known to be in a process namespace: the first one there is its init. None can get into
 * one that has ended. */
static void pid_ns_joined(struct keeper_ctx *k, const struct keeper_proc_slot *ps) {
  struct ayana_sh_ns *n = ps->ns.id[AYANA_NS_PID] > 1u ? ns_row(k, ps->ns.id[AYANA_NS_PID]) : NULL;
  if (!n) return;
  if ((n->flags & AYANA_PIDNS_F_ENDED) != 0u) { kill_slot(ps); return; }
  if (n->u.pid.init != 0u) return;
  n->u.pid.init = ps->pid_virt;
  publish_ns_table(k);
}

/* With its first process a process namespace ends, and all who are in it or in one below it. */
static void pid_ns_end(struct keeper_ctx *k, uint32_t init) {
  for (uint32_t i = 1u; i < k->ns_n; i++) {
    struct ayana_sh_ns *n = &k->ns[i];
    if (n->kind != AYANA_NS_PID || n->u.pid.init != init || init == 0u) continue;
    n->flags |= AYANA_PIDNS_F_ENDED;
    for (uint32_t j = 0u; j < k->procs_cap; j++) {
      const struct keeper_proc_slot *ps = &k->procs[j];
      if (ps->in_use && (ps->flags & AYANA_SHPROC_F_ALIVE) != 0u && pid_ns_sees(k, n->ns_id, ps->ns.id[AYANA_NS_PID])) kill_slot(ps);
    }
    for (uint32_t j = 0u; j < k->guests_n; j++) {
      if (pid_ns_sees(k, n->ns_id, k->guests[j].ns.id[AYANA_NS_PID])) (void)kill((pid_t)k->guests[j].pid_real, SIGKILL);
    }
    n->u.pid.init = 0u; /* another process may get its number */
    publish_ns_table(k);
  }
}

static int in_ns(const struct ayana_ns_set *s, uint32_t kind, uint32_t id) {
  return s->id[kind] == id || (kind == AYANA_NS_PID && s->id[AYANA_NS_PID_KIDS] == id);
}

static int ns_in_use(const struct keeper_ctx *k, uint32_t kind, uint32_t id) {
  if (id == 1u) return 1;
  if (kind == AYANA_NS_PID_KIDS) kind = AYANA_NS_PID;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    const struct keeper_proc_slot *ps = &k->procs[i];
    if (ps->in_use && (ps->flags & AYANA_SHPROC_F_ALIVE) != 0u && in_ns(&ps->ns, kind, id)) return 1;
  }
  for (uint32_t i = 0u; i < k->guests_n; i++) if (in_ns(&k->guests[i].ns, kind, id)) return 1;
  char name[48];
  (void)ns_file_name(name, sizeof(name), kind, id);
  for (uint32_t i = 0u; i < k->vfds_cap; i++) if (k->vfds[i].in_use && strcmp(k->vfds[i].path, name) == 0) return 1;
  /* What was made in a user namespace belongs to it for as long as it is there. */
  for (uint32_t i = 0u; kind == AYANA_NS_USER && i < k->ns_n; i++) if (k->ns[i].parent_id == id) return 1;
  for (uint32_t i = 0u; kind == AYANA_NS_PID && i < k->ns_n; i++) if (k->ns[i].kind == kind && k->ns[i].u.pid.parent == id) return 1;
  return 0;
}

static int link_leads_below(const char *link, const char *dir, size_t len) {
  char to[1100];
  ssize_t n = readlink(link, to, sizeof(to) - 1u);
  if (n < (ssize_t)len) return 0;
  to[n] = '\0';
  return strncmp(to, dir, len) == 0 && (to[len] == '\0' || to[len] == '/');
}

/* Is a process in the tmpfs with this directory, or does it have a file of it open? */
static int tmpfs_busy(const struct keeper_ctx *k, const char *id) {
  char dir[900], p[96];
  int len = snprintf(dir, sizeof(dir), "%s" AYANA_TMPFS_DIR "/%s", k->root_real, id);
  if (len <= 0 || len >= (int)sizeof(dir)) return 0;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use || k->procs[i].pid_real <= 1u) continue;
    int n = snprintf(p, sizeof(p), "/proc/%u/cwd", k->procs[i].pid_real);
    if (link_leads_below(p, dir, (size_t)len)) return 1;
    snprintf(p + n - 3, sizeof(p) - (size_t)n + 3u, "fd");
    DIR *d = opendir(p);
    struct dirent *de;
    int found = 0;
    while (d && !found && (de = readdir(d)) != NULL) {
      snprintf(p + n - 1, sizeof(p) - (size_t)n + 1u, "/%.20s", de->d_name);
      found = de->d_name[0] != '.' && link_leads_below(p, dir, (size_t)len);
    }
    if (d) closedir(d);
    if (found) return 1;
  }
  return 0;
}

static void *tmpfs_remove_main(void *arg) {
  char *dir = (char *)arg;
  cgs_rm_tree(AT_FDCWD, dir);
  free(dir);
  return NULL;
}

/* The files of a tmpfs nobody has mounted any more are gone, but not those a snapshot or a process
 * still needs. There may be many: not in this thread.
 * `at_start`: also those an earlier keeper did not get done with. */
static void tmpfs_collect(struct keeper_ctx *k, int at_start) {
  char top[600];
  const struct mnt_set saved = { k->saved.mounts, k->saved.mounts_n, 0u, 0u };
  if (k->root_real[0] == '\0') return;
  snprintf(top, sizeof(top), "%s" AYANA_TMPFS_DIR, k->root_real);
  DIR *d = opendir(top);
  struct dirent *de;
  while (d && (de = readdir(d)) != NULL) {
    char from[900], *to = NULL;
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    if (de->d_name[0] == '.' ? !at_start : (mnt_has_tmpfs(&k->mounts, de->d_name) || mnt_has_tmpfs(&saved, de->d_name) || tmpfs_busy(k, de->d_name))) continue;
    if (snprintf(from, sizeof(from), "%s/%s", top, de->d_name) >= (int)sizeof(from)) continue;
    /* Under another name at once, so that nobody finds it and it is not taken twice. */
    if (asprintf(&to, "%s/.%s", top, de->d_name) < 0) break;
    pthread_t th;
    if (rename(from, to) != 0) { free(to); continue; }
    if (pthread_create(&th, NULL, tmpfs_remove_main, to) == 0) pthread_detach(th);
    else free(to); /* the next keeper does it */
  }
  if (d) closedir(d);
}

/* Lets go of the namespaces nobody is in any more. */
static void ns_collect(struct keeper_ctx *k) {
  if (k->ns_n <= 1u) return;
  for (uint32_t i = 0u; i < k->guests_n;) {
    if (kill((pid_t)k->guests[i].pid_real, 0) != 0 && errno == ESRCH) k->guests[i] = k->guests[--k->guests_n];
    else i++;
  }
  const uint32_t mounts = k->mounts.n, all = k->ns_n;
  for (uint32_t i = 1u; i < k->ns_n;) {
    const struct ayana_sh_ns n = k->ns[i];
    if (ns_in_use(k, n.kind, n.ns_id)) { i++; continue; }
    if (n.kind == AYANA_NS_MNT) mnt_drop_ns(&k->mounts, n.ns_id);
    if (n.kind == AYANA_NS_NET) net_ns_end(k, n.ns_id);
    k->ns[i] = k->ns[--k->ns_n];
    i = 1u; /* the one it was made in may have stayed only for it */
  }
  if (k->mounts.n != mounts) { publish_mounts(k); tmpfs_collect(k, 0); }
  if (k->ns_n != all) publish_ns_table(k);
}

/* A new namespace after the one its maker is in. A user namespace is made in `set`'s, all others belong to `user`. */
static int ns_add(struct keeper_ctx *k, uint32_t kind, uint32_t id, const struct ayana_ns_set *set, uint32_t user,
                  uint64_t maker) {
  struct ayana_sh_ns *all = (struct ayana_sh_ns *)realloc(k->ns, ((size_t)k->ns_n + 1u) * sizeof(*all));
  if (!all) return -ENOMEM;
  k->ns = all;
  const struct ayana_sh_ns *old = (kind == AYANA_NS_UTS || set->id[kind] > 1u) ? ns_row(k, set->id[kind]) : NULL;
  struct ayana_sh_ns n;
  memset(&n, 0, sizeof(n));
  if (kind == AYANA_NS_UTS && old) n.u.uts = old->u.uts;
  n.ns_id = id;
  n.kind = kind;
  n.parent_id = user;
  n.owner_uid = (uint32_t)maker;
  if (kind == AYANA_NS_USER) {
    uint32_t depth = 0u;
    n.parent_id = set->id[kind];
    n.flags = (old ? old->flags & AYANA_USERNS_F_NO_SETGROUPS : 0u) | ((maker >> 32) ? AYANA_USERNS_F_SETFCAP : 0u);
    for (const struct ayana_sh_ns *p = old; p; p = p->parent_id > 1u ? ns_row(k, p->parent_id) : NULL) depth++;
    if (depth > AYANA_NS_DEPTH) return -ENOSPC;
  }
  if (kind == AYANA_NS_PID) {
    uint32_t depth = 0u;
    n.u.pid.parent = set->id[kind];
    for (const struct ayana_sh_ns *p = old; p; p = p->u.pid.parent > 1u ? ns_row(k, p->u.pid.parent) : NULL) depth++;
    if (depth > AYANA_NS_DEPTH) return -ENOSPC;
  }
  if (kind == AYANA_NS_MNT) {
    int rc = mnt_copy_ns(&k->mounts, set->id[kind], id);
    if (rc < 0) return rc;
  }
  k->ns[k->ns_n++] = n;
  return 0;
}

static int ns_change(struct keeper_ctx *k, const struct ayana_keeper_req *req, struct ayana_ns_set *set) {
  struct ayana_ns_set next = *set;
  int rc = 0;
  if (req->arg0 == AYANA_NSOP_JOIN) {
    if (req->arg1 >= AYANA_NS_KINDS || !ns_in_use(k, (uint32_t)req->arg1, (uint32_t)req->arg2)) return -EINVAL;
    next.id[req->arg1] = (uint32_t)req->arg2;
  } else if (req->arg0 == AYANA_NSOP_NEW) {
    uint64_t kinds = req->arg1 & ((1ULL << AYANA_NS_KINDS) - 1ULL);
    const int enter = (kinds & (1ULL << AYANA_NS_PID)) != 0ULL; /* it has just been started for it */
    if ((kinds & (3ULL << AYANA_NS_PID)) != 0ULL) kinds = (kinds & ~(3ULL << AYANA_NS_PID)) | (1ULL << AYANA_NS_PID);
    for (uint32_t i = 0u; i < AYANA_NS_KINDS; i++) if (kinds & (1ULL << i)) next.id[i] = k->next_ns++;
    for (uint32_t i = 0u; i < AYANA_NS_KINDS && rc == 0; i++) {
      if (kinds & (1ULL << i)) rc = ns_add(k, i, next.id[i], set, next.id[AYANA_NS_USER], req->arg2);
    }
    if ((kinds & (1ULL << AYANA_NS_PID)) != 0ULL) next.id[AYANA_NS_PID_KIDS] = next.id[AYANA_NS_PID];
    if (!enter) next.id[AYANA_NS_PID] = set->id[AYANA_NS_PID];
  } else {
    return -EINVAL;
  }
  struct keeper_proc_slot *ps = NULL;
  for (uint32_t i = 0u; i < k->procs_cap && !ps; i++) {
    if (k->procs[i].in_use && k->procs[i].pid_real == req->pid_real && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) != 0u) ps = &k->procs[i];
  }
  if (rc == 0 && ps) {
    ps->ns = next;
    pid_ns_joined(k, ps);
    publish_procs_table(k);
  } else if (rc == 0) {
    uint32_t g = 0u;
    while (g < k->guests_n && k->guests[g].pid_real != req->pid_real) g++;
    if (g == k->guests_n) {
      struct keeper_ns_guest *n = (struct keeper_ns_guest *)realloc(k->guests, ((size_t)g + 1u) * sizeof(*n));
      if (!n) rc = -ENOMEM;
      else { k->guests = n; k->guests_n++; }
    }
    if (rc == 0) { k->guests[g].pid_real = req->pid_real; k->guests[g].ns = next; }
  }
  if (rc == 0 && req->arg0 == AYANA_NSOP_NEW) {
    if (next.id[AYANA_NS_MNT] != set->id[AYANA_NS_MNT]) publish_mounts(k);
    publish_ns_table(k);
  }
  if (rc == 0) *set = next;
  ns_collect(k);
  return rc;
}

/* Takes note of the namespaces and mounts of the last snapshot: as they are now, or from its file. */
static void saved_spaces(struct keeper_ctx *k, int from_disk) {
  struct keeper_cold_spaces *s = &k->saved;
  keeper_cold_spaces_free(s);
  if (from_disk) {
    keeper_cold_spaces(k->root_real, s);
  } else {
    s->ns = (struct ayana_sh_ns *)malloc((size_t)k->ns_n * sizeof(*s->ns));
    s->mounts = (struct ayana_sh_mount *)malloc(((size_t)k->mounts.n + 1u) * sizeof(*s->mounts));
    s->procs = malloc((size_t)k->procs_cap * sizeof(*s->procs));
    if (s->ns) memcpy(s->ns, k->ns, (size_t)k->ns_n * sizeof(*s->ns));
    if (s->ns) s->ns_n = k->ns_n;
    if (s->mounts && k->mounts.n) memcpy(s->mounts, k->mounts.rows, (size_t)k->mounts.n * sizeof(*s->mounts));
    if (s->mounts) s->mounts_n = k->mounts.n;
    for (uint32_t i = 0u; s->procs && i < k->procs_cap; i++) {
      if (!k->procs[i].in_use) continue;
      s->procs[s->procs_n].vpid = k->procs[i].pid_virt;
      s->procs[s->procs_n++].ns = k->procs[i].ns;
    }
  }
  free(k->saved_now);
  k->saved_now = (uint32_t *)calloc((size_t)s->ns_n + 1u, sizeof(*k->saved_now));
  if (!k->saved_now) keeper_cold_spaces_free(s);
  /* A new tmpfs must not get the directory of a saved one. */
  for (uint32_t i = 0u; i < s->mounts_n; i++) if (s->mounts[i].id >= k->mounts.next_id) k->mounts.next_id = s->mounts[i].id + 1u;
  tmpfs_collect(k, 0);
}

static uint32_t ns_back(struct keeper_ctx *k, uint32_t id, uint32_t depth);

/* The proc mounts of a mount namespace that is back show the process namespaces they showed. */
static void proc_mounts_back(struct keeper_ctx *k, uint32_t ns, uint32_t depth) {
  for (uint32_t i = 0u; i < k->mounts.n; i++) {
    struct ayana_sh_mount *r = &k->mounts.rows[i];
    if (r->ns_mnt == ns && r->ns_pid > 1u) r->ns_pid = ns_back(k, r->ns_pid, depth + 1u);
  }
}

/* A saved namespace is there again: its number now. The container's own keeps its number. */
static uint32_t ns_back(struct keeper_ctx *k, uint32_t id, uint32_t depth) {
  uint32_t i = 0u;
  while (i < k->saved.ns_n && (k->saved.ns[i].ns_id != id || id <= 1u)) i++;
  if (i == k->saved.ns_n || depth > 2u * AYANA_NS_DEPTH) return 1u;
  if (k->saved_now[i] != 0u && ns_row(k, k->saved_now[i])) return k->saved_now[i];
  struct ayana_sh_ns n = k->saved.ns[i];
  n.parent_id = ns_back(k, n.parent_id, depth + 1u);
  if (n.kind == AYANA_NS_PID) n.u.pid.parent = ns_back(k, n.u.pid.parent, depth + 1u);
  struct ayana_sh_ns *all = (struct ayana_sh_ns *)realloc(k->ns, ((size_t)k->ns_n + 1u) * sizeof(*all));
  if (!all) return 1u;
  k->ns = all;
  n.ns_id = k->next_ns++;
  if (n.kind == AYANA_NS_MNT) (void)mnt_take_ns(&k->mounts, k->saved.mounts, k->saved.mounts_n, id, n.ns_id);
  k->ns[k->ns_n++] = n;
  k->saved_now[i] = n.ns_id;
  if (n.kind == AYANA_NS_MNT) proc_mounts_back(k, n.ns_id, depth);
  return n.ns_id;
}

/* A process that comes back is in the namespaces it was in. What was changed in the container's own
 * comes back too, unless it has been changed again since. */
static void ns_restore(struct keeper_ctx *k, struct keeper_proc_slot *ps) {
  const struct keeper_cold_spaces *s = &k->saved;
  uint32_t i = 0u;
  while (i < s->procs_n && s->procs[i].vpid != ps->pid_virt) i++;
  if (i == s->procs_n) return;
  const uint32_t mounts = k->mounts.n;
  if (mnt_count(&k->mounts, 1u) == 0u && mnt_take_ns(&k->mounts, s->mounts, s->mounts_n, 1u, 1u) == 0) proc_mounts_back(k, 1u, 0u);
  uint32_t alive = 0u;
  for (uint32_t j = 0u; j < k->procs_cap; j++) if (k->procs[j].in_use && (k->procs[j].flags & AYANA_SHPROC_F_ALIVE) != 0u) alive++;
  if (alive == 1u && s->ns_n != 0u && s->ns[0].ns_id == 1u) k->ns[0].u.uts = s->ns[0].u.uts;
  for (uint32_t j = 0u; j < AYANA_NS_KINDS; j++) ps->ns.id[j] = ns_back(k, s->procs[i].ns.id[j], 0u);
  if (k->mounts.n != mounts) publish_mounts(k);
  publish_ns_table(k);
}

/* Two or three strings in one payload; missing ones are NULL. */
static int split_paths(const char *pay, size_t len, const char *out[3]) {
  int n = 0;
  out[0] = out[1] = out[2] = NULL;
  for (size_t at = 0u; at < len && n < 3; n++) {
    out[n] = pay + at;
    size_t l = strnlen(pay + at, len - at);
    if (at + l == len) return -EINVAL;
    at += l + 1u;
  }
  return n;
}

static int mount_change(struct keeper_ctx *k, const struct ayana_keeper_req *req, const char *pay, size_t len, uint64_t *made) {
  const char *p[3];
  const uint32_t op = (uint32_t)req->arg0, flags = (uint32_t)(req->arg0 >> 32), ns = (uint32_t)req->arg1;
  int n = split_paths(pay, len, p), rc = -EINVAL;
  if (n < 1 || (n < 2 && (op == AYANA_MNTOP_ADD || op == AYANA_MNTOP_MOVE || op == AYANA_MNTOP_PIVOT))) return -EINVAL;
  if (op == AYANA_MNTOP_ADD) {
    rc = mnt_add(&k->mounts, ns, (uint32_t)req->arg2, flags, (uint32_t)(req->arg2 >> 32), p[0], p[1], p[2]);
  } else if (op == AYANA_MNTOP_TMPFS) {
    char real[64], dir[600];
    if (k->root_real[0] == '\0') return -ENODEV;
    *made = k->mounts.next_id;
    snprintf(real, sizeof(real), "@" AYANA_TMPFS_DIR "/%u", k->mounts.next_id);
    snprintf(dir, sizeof(dir), "%s" AYANA_TMPFS_DIR, k->root_real);
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -errno;
    snprintf(dir, sizeof(dir), "%s%s", k->root_real, real + 1);
    if (mkdir(dir, 0700) != 0) return -errno;
    /* Without the rights of its owner Ayana itself could not go in. */
    rc = (chmod(dir, ((mode_t)(req->arg2 >> 32) & 07777u) | 0700u) == 0)
             ? mnt_add(&k->mounts, ns, AYANA_MNT_DIR, flags, 0u, p[0], real, NULL) : -errno;
    if (rc < 0) (void)rmdir(dir);
  } else if (op == AYANA_MNTOP_REMOUNT) {
    rc = mnt_remount(&k->mounts, ns, flags, p[0]);
  } else if (op == AYANA_MNTOP_MOVE) {
    rc = mnt_move(&k->mounts, ns, p[0], p[1]);
  } else if (op == AYANA_MNTOP_REMOVE) {
    const char *id = req->arg2 == 0ULL ? mnt_last_of_tmpfs(&k->mounts, ns, p[0]) : NULL;
    rc = (id && tmpfs_busy(k, id)) ? -EBUSY : mnt_remove(&k->mounts, ns, p[0], req->arg2 != 0ULL);
  } else if (op == AYANA_MNTOP_PIVOT) {
    rc = mnt_pivot(&k->mounts, ns, p[0], p[1]);
  }
  if (rc == 0) publish_mounts(k);
  if (rc == 0 && op == AYANA_MNTOP_REMOVE) tmpfs_collect(k, 0);
  return rc;
}

/* What an earlier keeper has left in the shared state. */
static void ns_recover(struct keeper_ctx *k) {
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)k->sh_rw;
  const struct ayana_shstate_table_dir *d = &hdr->tables[AYANA_TBL_MOUNTS];
  uint32_t act = d->active_idx & 1u, n = d->count[act];
  if (d->cell_size == sizeof(struct ayana_sh_mount) && n <= d->capacity &&
      d->offset[act] + (uint64_t)n * d->cell_size <= k->sh_size) {
    mnt_free(&k->mounts);
    (void)mnt_init(&k->mounts, (const struct ayana_sh_mount *)(const void *)(k->sh_rw + d->offset[act]), n);
  }
  d = &hdr->tables[AYANA_TBL_NAMESPACES];
  act = d->active_idx & 1u;
  n = d->count[act];
  if (d->cell_size == sizeof(struct ayana_sh_ns) && n <= d->capacity && d->offset[act] + (uint64_t)n * d->cell_size <= k->sh_size) {
    const struct ayana_sh_ns *c = (const struct ayana_sh_ns *)(const void *)(k->sh_rw + d->offset[act]);
    if (n > 0u && c[0].ns_id == 1u) {
      struct ayana_sh_ns *all = (struct ayana_sh_ns *)realloc(k->ns, (size_t)n * sizeof(*all));
      if (all) { k->ns = all; k->ns_n = n; memcpy(all, c, (size_t)n * sizeof(*all)); }
    }
  }
  for (uint32_t i = 0u; i < k->mounts.n; i++) if (k->mounts.rows[i].ns_mnt >= k->next_ns) k->next_ns = k->mounts.rows[i].ns_mnt + 1u;
  for (uint32_t i = 0u; i < k->ns_n; i++) if (k->ns[i].ns_id >= k->next_ns) k->next_ns = k->ns[i].ns_id + 1u;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    for (uint32_t j = 0u; k->procs[i].in_use && j < AYANA_NS_KINDS; j++) {
      if (k->procs[i].ns.id[j] >= k->next_ns) k->next_ns = k->procs[i].ns.id[j] + 1u;
    }
  }
}

static void kmsg_append_line(struct keeper_ctx *k, const char *raw, uint32_t raw_len) {
  if (!k || !raw || raw_len == 0u) return;
  uint32_t prio = 6u;
  uint32_t start = 0u;
  if (raw_len >= 3u && raw[0] == '<') {
    uint32_t v = 0u;
    uint32_t p = 1u;
    while (p < raw_len && p < 5u && raw[p] >= '0' && raw[p] <= '9') {
      v = v * 10u + (uint32_t)(raw[p] - '0');
      p++;
    }
    if (p > 1u && p < raw_len && raw[p] == '>') {
      prio = v;
      start = p + 1u;
    }
  }
  uint32_t mlen = (raw_len > start) ? (raw_len - start) : 0u;
  while (mlen > 0u && (raw[start + mlen - 1u] == '\n' || raw[start + mlen - 1u] == '\r')) {
    mlen--;
  }
  if (mlen > 512u) mlen = 512u;

  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  int64_t usec = (int64_t)(now.tv_sec - k->start_ts.tv_sec) * 1000000LL +
                 (int64_t)(now.tv_nsec - k->start_ts.tv_nsec) / 1000LL;
  if (usec < 0) usec = 0;

  char line[640];
  int ln = snprintf(line, sizeof(line), "%u,%llu,%lld,-;%.*s\n",
                    prio, (unsigned long long)k->kmsg_seq++, (long long)usec,
                    (int)mlen, raw + start);
  if (ln <= 0 || (size_t)ln >= sizeof(line)) return;

  size_t need = (size_t)ln;
  if (need >= sizeof(k->kmsg_buf)) return;
  if ((size_t)k->kmsg_len + need >= sizeof(k->kmsg_buf)) {
    size_t drop = (size_t)k->kmsg_len + need + 1u - sizeof(k->kmsg_buf);
    if (drop < (size_t)k->kmsg_len) {
      while (drop < (size_t)k->kmsg_len && k->kmsg_buf[drop - 1u] != '\n') drop++;
    }
    if (drop >= (size_t)k->kmsg_len) {
      k->kmsg_base_off += (uint64_t)k->kmsg_len;
      k->kmsg_len = 0u;
    } else {
      memmove(k->kmsg_buf, k->kmsg_buf + drop, (size_t)k->kmsg_len - drop);
      k->kmsg_base_off += (uint64_t)drop;
      k->kmsg_len -= (uint32_t)drop;
    }
  }
  memcpy(k->kmsg_buf + k->kmsg_len, line, need);
  k->kmsg_len += (uint32_t)need;
  k->kmsg_buf[k->kmsg_len] = '\0';
}

static int path_ends_with(const char *path, const char *tail) {
  size_t pl = strlen(path), tl = strlen(tail);
  return (pl >= tl && strcmp(path + pl - tl, tail) == 0) ? 1 : 0;
}

struct proc_reader {
  struct keeper_ctx *k;
  uint32_t user_ns;
  uint32_t ns_pid;  /* whose numbers it sees */
  uint32_t of_ns;   /* the process namespace of the process the text is about */
};

static uint32_t virt_of_real(void *ud, uint32_t rpid) {
  const struct keeper_ctx *k = ((const struct proc_reader *)ud)->k;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && k->procs[i].pid_real == rpid) return k->procs[i].pid_virt;
  }
  return 0u;
}

static uint32_t number_shown(void *ud, uint32_t vpid) {
  const struct proc_reader *r = (const struct proc_reader *)ud;
  return pid_in_ns(r->k, r->ns_pid, vpid);
}

static void numbers_shown(void *ud, struct cg_buf *b, uint32_t vpid) {
  const struct proc_reader *r = (const struct proc_reader *)ud;
  uint32_t way[AYANA_NS_DEPTH + 2u], n = 0u, ns = r->of_ns;
  for (; ns > 1u && ns != r->ns_pid && n <= AYANA_NS_DEPTH; n++) {
    const struct ayana_sh_ns *row = ns_row(r->k, ns);
    way[n] = ns;
    ns = row ? row->u.pid.parent : 1u;
  }
  cg_printf(b, "\t%u", pid_in_ns(r->k, r->ns_pid, vpid));
  while (n > 0u) cg_printf(b, "\t%u", pid_in_ns(r->k, way[--n], vpid));
}

/* The number in /proc/<number>/..., 0 for any other path. */
static uint32_t proc_path_pid(const char *path) {
  return (strncmp(path, "/proc/", 6) == 0 && path[6] >= '0' && path[6] <= '9') ? (uint32_t)strtoul(path + 6, NULL, 10) : 0u;
}

/* The process with that number. Its parent may have seen its end before the news of it came here:
 * the kernel is asked too. */
static const struct keeper_proc_slot *proc_slot_of(const struct keeper_ctx *k, uint32_t vpid) {
  const struct keeper_proc_slot *oldest = NULL;
  for (uint32_t i = 0u; i < k->procs_cap; i++) {
    const struct keeper_proc_slot *ps = &k->procs[i];
    if (ps->in_use && ps->pid_virt == vpid && (ps->flags & (AYANA_SHPROC_F_ALIVE | AYANA_SHPROC_F_ZOMBIE)) != 0u &&
        ((pid_t)ps->pid_real <= 0 || kill((pid_t)ps->pid_real, 0) == 0 || errno != ESRCH)) return ps;
    /* Number 1 is always there, as for the paths of the runtime (map_pid). */
    if (vpid == 1u && ps->in_use && (ps->flags & AYANA_SHPROC_F_ALIVE) != 0u &&
        (!oldest || ps->pid_virt < oldest->pid_virt)) oldest = ps;
  }
  return oldest;
}

/* The namespaces of the process with that number; those of the container when it has no row. */
static const struct ayana_ns_set *ns_set_of(const struct keeper_ctx *k, uint32_t vpid) {
  const struct keeper_proc_slot *ps = proc_slot_of(k, vpid);
  return ps ? &ps->ns : &g_ns_first;
}

/* The kind of namespace a path like /proc/<pid>/ns/net names; AYANA_NS_KINDS for any other path. */
static uint32_t ns_path_kind(const char *path) {
  const char *at = (strncmp(path, "/proc/", 6) == 0) ? strstr(path, "/ns/") : NULL;
  uint32_t i = at ? 0u : AYANA_NS_KINDS;
  while (i < AYANA_NS_KINDS && strcmp(at + 4, g_ns_names[i]) != 0) i++;
  return i;
}

/* Is that number a thread of the process that asks? Linux shows it under its own number too. */
static int is_thread_of(uint32_t rpid, uint32_t tid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/task/%u", rpid, tid);
  return (rpid != 0u && access(path, F_OK) == 0) ? 1 : 0;
}

/* The files of /proc about one process; 0 when the path is none of them. */
static uint32_t shown_id(void *ud, int gid, uint32_t id) {
  const struct proc_reader *r = (const struct proc_reader *)ud;
  struct userns_table t = userns_of(r->k);
  return userns_shown(&t, r->user_ns, gid, id);
}

static int proc_text_of(struct keeper_ctx *k, struct keeper_vfd_slot *vs, uint32_t vpid, double up) {
  const char *file = strrchr(vs->path, '/') + 1;
  struct timespec boot;
  clock_gettime(CLOCK_BOOTTIME, &boot);
  double since_boot = (double)boot.tv_sec + (double)boot.tv_nsec / 1e9 - up;
  const struct keeper_proc_slot *ps = proc_slot_of(k, vpid);
  uint32_t rpid = ps ? ps->pid_real : (vpid == vs->owner_vpid || is_thread_of(vs->owner_rpid, vpid)) ? vs->owner_rpid : 0u;
  if (!ps && rpid != 0u) ps = proc_slot_of(k, vs->owner_vpid);
  struct proc_text_who w = { rpid, vpid, 0u, vpid, vpid, 0u, '\0', NULL, NULL,
                             (int64_t)(since_boot * (double)sysconf(_SC_CLK_TCK)), k->root_real, shown_id, virt_of_real,
                             number_shown, numbers_shown, NULL };
  uint32_t uids[4] = { 0u, 0u, 0u, 0u }, gids[4] = { 0u, 0u, 0u, 0u };
  w.uids = uids;
  w.gids = gids;
  if (ps) {
    w.ppid = ps->ppid_virt;
    if (ps->pgid_virt) w.pgid = ps->pgid_virt;
    if (ps->sid_virt) w.sid = ps->sid_virt;
    uids[0] = ps->uid; uids[1] = ps->euid; uids[2] = ps->suid; uids[3] = ps->fsuid;
    gids[0] = ps->gid; gids[1] = ps->egid; gids[2] = ps->sgid; gids[3] = ps->fsgid;
  }
  struct proc_reader reader = { k, ns_set_of(k, vs->owner_vpid)->id[AYANA_NS_USER], vs->ns_pid, ps ? ps->ns.id[AYANA_NS_PID] : 1u };
  w.ud = &reader;
  const struct vptrace_entry *vp = vptrace_find_by_tracee(k, vpid);
  if (vp) w.tracer = vp->tracer_vpid;
  if (vp && vp->state == VPTRACE_STATE_STOPPED) w.state = 't';
  else w.state = cgs_visible_state(k->cg, w.rpid, w.rpid ? proc_read_state_char((pid_t)w.rpid) : '\0');
  if (w.rpid == vs->owner_rpid) w.state = 'R'; /* whoever reads this runs; it waits only for this answer */
  cg_buf_free(&vs->cg_text);
  if (rpid != 0u && proc_text(&vs->cg_text, &w, file) != 0) return 0;
  vs->content_len = (uint32_t)vs->cg_text.len;
  return 1;
}

static void generate_vfd_content(struct keeper_ctx *k, struct keeper_vfd_slot *vs) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  double up = (double)(now.tv_sec - k->start_ts.tv_sec) +
              (double)(now.tv_nsec - k->start_ts.tv_nsec) / 1e9;
  if (up < 0.01) up = 0.01;

  uint32_t alive = 0u;
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE)) alive++;
  }
  if (alive == 0u) alive = 1u;

  uint32_t named = proc_path_pid(vs->path), want_vpid = named ? named : vs->owner_vpid;
  if ((named != 0u || strncmp(vs->path, "/proc/self/", 11) == 0) && proc_text_of(k, vs, want_vpid, up)) return;

  enum userns_file uf = userns_file_of(vs->path);
  if (uf != USERNS_NO_FILE) {
    struct userns_table t = userns_of(k);
    cg_buf_free(&vs->cg_text);
    userns_read(&t, ns_set_of(k, vs->owner_vpid)->id[AYANA_NS_USER], ns_set_of(k, want_vpid)->id[AYANA_NS_USER], uf, &vs->cg_text);
    vs->content_len = (uint32_t)vs->cg_text.len;
    return;
  }

  int n = 0;
  if (strcmp(vs->path, "/proc/ayana/ctl") == 0) {
    n = ctl_format_status(k, vs->content, sizeof(vs->content));
  } else if (strcmp(vs->path, "/dev/kmsg") == 0) {
    if (!k->kmsg_initialized) {
      k->kmsg_initialized = 1u;
      kmsg_append_line(k, "Ayana container runtime initialized", 35u);
    }
    uint32_t cp = (k->kmsg_len < sizeof(vs->content) - 1u) ? k->kmsg_len : (uint32_t)(sizeof(vs->content) - 1u);
    memcpy(vs->content, k->kmsg_buf, cp);
    vs->content[cp] = '\0';
    n = (int)cp;
  } else if (strcmp(vs->path, "/proc/uptime") == 0) {
    n = snprintf(vs->content, sizeof(vs->content), "%.2f %.2f\n", up, up * 2.0);
  } else if (strcmp(vs->path, "/proc/loadavg") == 0) {
    struct sysinfo si;
    double one = 65536.0;
    if (sysinfo(&si) != 0) memset(&si, 0, sizeof(si));
    n = snprintf(vs->content, sizeof(vs->content), "%.2f %.2f %.2f 1/%u %u\n", (double)si.loads[0] / one,
                 (double)si.loads[1] / one, (double)si.loads[2] / one, alive, pid_in_ns(k, vs->ns_pid, vs->owner_vpid));
  } else if (strcmp(vs->path, "/proc/stat") == 0) {
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 32) ncpu = 32;
    /* Android does not tell how busy the processors are, so it is what the container has used.
     * Never less than before: a process nobody has waited for takes its time with it. */
    uint64_t user = 0ULL, sys = 0ULL;
    for (uint32_t i = 0u; i < k->procs_cap; i++) {
      if (k->procs[i].in_use && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE)) proc_text_times(k->procs[i].pid_real, &user, &sys);
    }
    if (user > k->cpu_user) k->cpu_user = user;
    if (sys > k->cpu_sys) k->cpu_sys = sys;
    uint64_t all = (uint64_t)(up * (double)sysconf(_SC_CLK_TCK)) * (uint64_t)ncpu, busy = k->cpu_user + k->cpu_sys;
    uint64_t idle = (all > busy) ? all - busy : 0ULL;
    size_t pos = 0;
    pos += (size_t)snprintf(vs->content + pos, sizeof(vs->content) - pos, "cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n",
                            (unsigned long long)k->cpu_user, (unsigned long long)k->cpu_sys, (unsigned long long)idle);
    for (long c = 0; c < ncpu && pos + 96u < sizeof(vs->content); c++) {
      uint64_t cn = (uint64_t)ncpu;
      pos += (size_t)snprintf(vs->content + pos, sizeof(vs->content) - pos, "cpu%ld %llu 0 %llu %llu 0 0 0 0 0 0\n", c,
                              (unsigned long long)(k->cpu_user / cn), (unsigned long long)(k->cpu_sys / cn),
                              (unsigned long long)(idle / cn));
    }
    pos += (size_t)snprintf(vs->content + pos, sizeof(vs->content) - pos,
                            "btime %lld\nprocesses %u\nprocs_running 1\nprocs_blocked 0\n",
                            (long long)time(NULL) - (long long)up, alive);
    n = (int)pos;
  } else if (strcmp(vs->path, "/proc/filesystems") == 0) {
    n = snprintf(vs->content, sizeof(vs->content),
                 "\text4\nnodev\tproc\nnodev\tsysfs\nnodev\ttmpfs\nnodev\tdevpts\n"
                 "nodev\tpipefs\nnodev\tsockfs\nnodev\tanon_inodefs\n%s",
                 k->cg ? "nodev\tcgroup2\n" : "");
  } else if (strcmp(vs->path, "/proc/cgroups") == 0) {
    n = cgs_proc_cgroups(k->cg, vs->content, sizeof(vs->content));
  } else if (path_ends_with(vs->path, "/cgroup")) {
    n = cgs_proc_cgroup(k->cg, vs->owner_rpid, want_vpid, vs->content, sizeof(vs->content));
  } else if (strcmp(vs->path, "/proc/version") == 0) {
    struct utsname u;
    if (uname(&u) == 0) {
      n = snprintf(vs->content, sizeof(vs->content), "Linux version %s %s\n", u.release, u.version);
    } else {
      n = snprintf(vs->content, sizeof(vs->content), "Linux version 5.15.0 (ayana)\n");
    }
  } else if (strcmp(vs->path, "/proc/sys/kernel/hostname") == 0) {
    n = snprintf(vs->content, sizeof(vs->content), "%s\n", uts_name(k, ns_set_of(k, vs->owner_vpid)->id[AYANA_NS_UTS], 0));
  } else if (strcmp(vs->path, "/proc/sys/kernel/osrelease") == 0) {
    struct utsname u;
    n = snprintf(vs->content, sizeof(vs->content), "%s\n", (uname(&u) == 0) ? u.release : "5.15.0");
  } else if (strcmp(vs->path, "/proc/sys/kernel/pid_max") == 0) {
    uint32_t pm = k->sysctl_pid_max ? k->sysctl_pid_max : 4194304u;
    n = snprintf(vs->content, sizeof(vs->content), "%u\n", pm);
  } else if (strcmp(vs->path, "/sys/devices/system/cpu/online") == 0 ||
             strcmp(vs->path, "/sys/devices/system/cpu/possible") == 0 ||
             strcmp(vs->path, "/sys/devices/system/cpu/present") == 0) {
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu <= 1) n = snprintf(vs->content, sizeof(vs->content), "0\n");
    else n = snprintf(vs->content, sizeof(vs->content), "0-%ld\n", ncpu - 1);
  } else if (strstr(vs->path, "/mounts") != NULL || strstr(vs->path, "/mountinfo") != NULL) {
    char cg_root[CG_PATH_MAX];
    int has_cg = cgs_root_from_ns(k->cg, vs->owner_rpid, cg_root, sizeof(cg_root)) >= 0;
    cg_buf_free(&vs->cg_text);
    mnt_text(&k->mounts, ns_set_of(k, want_vpid)->id[AYANA_NS_MNT], strstr(vs->path, "/mountinfo") != NULL,
             has_cg ? cg_root : NULL, &vs->cg_text);
    vs->content_len = (uint32_t)vs->cg_text.len;
    return;
  } else {
    n = 0;
  }

  vs->content_len = (n > 0) ? (uint32_t)n : 0u;
  if (vs->content_len > sizeof(vs->content)) vs->content_len = sizeof(vs->content);
}

static void release_vfd_slot(struct keeper_ctx *k, uint32_t idx) {
  if (idx >= k->vfds_cap || !k->vfds[idx].in_use) return;
  if (k->vfds[idx].owner_end_fd >= 0) {
    epoll_ctl(k->ep_fd, EPOLL_CTL_DEL, k->vfds[idx].owner_end_fd, NULL);
    close(k->vfds[idx].owner_end_fd);
    k->vfds[idx].owner_end_fd = -1;
  }
  k->vfds[idx].in_use = 0;
  cg_buf_free(&k->vfds[idx].cg_text);
  publish_vfds_table(k);
  if (strncmp(k->vfds[idx].path, "ns:", 3) == 0) ns_collect(k);
  if (k->vfds[idx].kind == AYANA_VFD_KIND_ROUTE) {
    uint32_t i = 0u;
    while (i < k->vfds_cap && !(k->vfds[i].in_use && k->vfds[i].kind == AYANA_VFD_KIND_ROUTE)) i++;
    if (i == k->vfds_cap) sh_flag(k, AYANA_SHSTATE_F_ROUTES, 0);
  }
}

/* New virtual descriptor for a client. *out_fd is the end to send to it. */
static int new_vfd_slot(struct keeper_ctx *k, const struct ayana_keeper_req *req,
                        const char *path, int type, int *out_fd) {
  int slot = -1;
  for (uint32_t i = 0; i < k->vfds_cap; i++) {
    if (!k->vfds[i].in_use) { slot = (int)i; break; }
  }
  if (slot < 0) {
    uint32_t old_v = k->vfds_cap;
    int gr = grow_vfds_table(k);
    if (gr != 0) return (gr == -ENOMEM) ? -ENOMEM : -EMFILE;
    slot = (int)old_v;
  }
  int sv[2] = { -1, -1 };
  if (socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, sv) != 0) return -errno;
  uint64_t ck = query_sock_cookie_host(sv[1]);
  if (ck == 0ULL) { close(sv[0]); close(sv[1]); return -EIO; }
  struct keeper_vfd_slot *vs = &k->vfds[slot];
  memset(vs, 0, sizeof(*vs));
  vs->in_use = 1;
  vs->kind = AYANA_VFD_KIND_GENERATED;
  vs->owner_end_fd = sv[0];
  vs->cookie = ck;
  vs->owner_vpid = req->pid_virt ? req->pid_virt : req->pid_real;
  vs->owner_rpid = req->pid_real;
  vs->open_flags = (uint32_t)req->arg0;
  snprintf(vs->path, sizeof(vs->path), "%.127s", path);

  struct epoll_event ev;
  ev.events = EPOLLHUP | EPOLLRDHUP | EPOLLERR;
  ev.data.u64 = ep_tag(EP_KIND_VFD, (uint32_t)slot);
  epoll_ctl(k->ep_fd, EPOLL_CTL_ADD, sv[0], &ev);
  *out_fd = sv[1];
  return slot;
}

/* ---- rtnetlink sockets --------------------------------------------------- */

static void route_reply(void *ud, const void *data, size_t n) {
  (void)send(((struct keeper_vfd_slot *)ud)->owner_end_fd, data, n, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void route_asked(struct keeper_ctx *k, uint32_t idx) {
  union { uint64_t align; uint8_t b[32768]; } in;
  for (;;) {
    struct keeper_vfd_slot *vs = &k->vfds[idx];
    struct ayana_sh_ns *ns = vs->net_ns > 1u ? ns_row(k, vs->net_ns) : NULL;
    ssize_t n = recv(vs->owner_end_fd, &in, sizeof(in), MSG_DONTWAIT);
    if (n <= 0) return;
    struct net_asked a = { vs->net_ns > 1u, vs->net_may_change, ns ? ns->flags : 0u, vs->net_port, vs->net_uid, route_reply, vs };
    net_answer(&a, in.b, (size_t)n);
    if (ns && a.lo != ns->flags) { ns->flags = a.lo; publish_ns_table(k); }
  }
}

/* The number of such a socket: that of its process, unless another one has it. */
static int route_name(struct keeper_ctx *k, uint32_t idx, uint32_t want, int only) {
  for (uint32_t i = 0u; i < k->vfds_cap; i++) {
    if (i == idx || !k->vfds[i].in_use || k->vfds[i].kind != AYANA_VFD_KIND_ROUTE || k->vfds[i].net_ns != k->vfds[idx].net_ns ||
        k->vfds[i].net_port != want) continue;
    if (only) return -EADDRINUSE;
    want = 0xffffe000u - idx;
    break;
  }
  k->vfds[idx].net_port = want;
  return 0;
}

static int net_request(struct keeper_ctx *k, const struct ayana_keeper_req *req, struct ayana_keeper_rep *rep, int *fd) {
  const uint32_t id = (uint32_t)req->arg1;
  struct ayana_sh_ns *ns = id > 1u ? ns_row(k, id) : NULL;
  if (req->arg0 == AYANA_NETOP_NAME) {
    for (uint32_t i = 0u; i < k->vfds_cap; i++) {
      if (!k->vfds[i].in_use || k->vfds[i].cookie != req->arg1 || k->vfds[i].kind != AYANA_VFD_KIND_ROUTE) continue;
      int rc = route_name(k, i, (uint32_t)req->arg2, 1);
      if (rc == 0) publish_vfds_table(k);
      return rc;
    }
    return -EBADF;
  }
  if (req->arg0 == AYANA_NETOP_BACK) {
    rep->val0 = k->saved_now ? ns_back(k, id, 0u) : 1u;
    publish_ns_table(k);
    return 0;
  }
  if (id > 1u && !ns) return -EINVAL;
  switch (req->arg0) {
    case AYANA_NETOP_PORT: {
      uint16_t virt = (uint16_t)(req->arg2 >> 16), real = 0u;
      int rc = own_port(k, id, (uint32_t)(req->arg2 & 0xffffULL), req->pid_real, &virt, &real);
      rep->val0 = virt;
      rep->val1 = real;
      return rc;
    }
    case AYANA_NETOP_LO:
      if (!ns) return -EPERM;
      ns->flags = ayana_net_lo_set(ns->flags, req->arg2 != 0ULL);
      publish_ns_table(k);
      return 0;
    case AYANA_NETOP_ROUTE: {
      int slot = new_vfd_slot(k, req, "route", SOCK_SEQPACKET, fd);
      if (slot < 0) return slot;
      struct keeper_vfd_slot *vs = &k->vfds[slot];
      vs->kind = AYANA_VFD_KIND_ROUTE;
      vs->net_ns = id;
      vs->net_may_change = (req->arg2 & 1ULL) != 0ULL;
      vs->net_uid = (uint32_t)(req->arg2 >> 32);
      (void)route_name(k, (uint32_t)slot, (uint32_t)req->arg3, 0);
      struct epoll_event ev = { .events = EPOLLIN | EPOLLHUP | EPOLLRDHUP | EPOLLERR, .data.u64 = ep_tag(EP_KIND_VFD, (uint32_t)slot) };
      epoll_ctl(k->ep_fd, EPOLL_CTL_MOD, vs->owner_end_fd, &ev);
      sh_flag(k, AYANA_SHSTATE_F_ROUTES, 1);
      publish_vfds_table(k);
      return 0;
    }
    default:
      return -EINVAL;
  }
}

/* ---- cgroup v2: callbacks of cgroup_srv.c and client requests ----------- */

static void cg_op_hold(void *ud, uint32_t rpid, uint64_t starttime, uint32_t reasons, int sync) {
  struct keeper_ctx *k = (struct keeper_ctx *)ud;
  if (sync) {
    (void)keeper_tracer_rpc(k, TCMD_HOLD, rpid, reasons, starttime, 0ULL);
    return;
  }
  struct trace_cmd cmd = { TCMD_HOLD, rpid, 0u, reasons, starttime, 0ULL };
  ssize_t w = write(k->tcmd_pipe[1], &cmd, sizeof(cmd));
  (void)w;
}

static void cg_op_unhold(void *ud, uint32_t rpid, uint32_t reasons, int confirm) {
  struct keeper_ctx *k = (struct keeper_ctx *)ud;
  struct trace_cmd cmd = { TCMD_UNHOLD, rpid, 0u, reasons, confirm ? 1ULL : 0ULL, 0ULL };
  ssize_t w = write(k->tcmd_pipe[1], &cmd, sizeof(cmd));
  (void)w;
}

static void cg_op_kill(void *ud, uint32_t rpid) {
  struct keeper_ctx *k = (struct keeper_ctx *)ud;
  if (rpid <= 1u || rpid == (uint32_t)getpid() || rpid == (uint32_t)getppid()) return;
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (!k->procs[i].in_use || k->procs[i].pid_real != rpid) continue;
    if (k->procs[i].pidfd >= 0) kill_slot(&k->procs[i]);
    else (void)kill((pid_t)rpid, SIGKILL);
    return;
  }
}

static int cg_op_publish(void *ud, const struct cg_tree *t, uint32_t count) {
  struct keeper_ctx *k = (struct keeper_ctx *)ud;
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t cap = (hdr->table_count > AYANA_TBL_CGROUPS) ? hdr->tables[AYANA_TBL_CGROUPS].capacity : 0u;
  uint32_t drf = 0u;
  if (count > cap) {
    uint32_t ncap = cap ? cap * 2u : 16u;
    while (ncap < count) ncap *= 2u;
    uint64_t off0 = 0ULL, off1 = 0ULL;
    int rc = keeper_shstate_alloc_pair(k, (uint64_t)ncap * CG_CELL_SIZE, &off0, &off1);
    if (rc < 0) return rc;
    hdr = (struct ayana_shstate_header *)k->sh_rw;
    if (cap == 0u) {
      ayana_shstate_writer_config_table(hdr, AYANA_TBL_CGROUPS, CG_CELL_SIZE, ncap, off0, off1);
    } else {
      uint8_t *g = (uint8_t *)ayana_shstate_writer_begin_grow(k->sh_rw, k->sh_size, AYANA_TBL_CGROUPS,
                                                              ncap, off0, off1, &drf);
      if (!g) return -EIO;
      cg_store(t, g);
      ayana_shstate_writer_commit_grow(hdr, AYANA_TBL_CGROUPS, drf, ncap, count, off0, off1);
      return 0;
    }
  }
  uint8_t *cells = (uint8_t *)ayana_shstate_writer_begin_draft(k->sh_rw, k->sh_size, AYANA_TBL_CGROUPS, &drf);
  if (!cells) return -EIO;
  cg_store(t, cells);
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_CGROUPS, drf, count);
  return 0;
}

/* Bring the hierarchy up once processes can be stopped (tracer running). */
static void keeper_start_cgroups(struct keeper_ctx *k) {
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)k->sh_rw;
  const uint8_t *cells = NULL;
  uint32_t count = 0u;
  if (k->cg_recovered && hdr->table_count > AYANA_TBL_CGROUPS) {
    const struct ayana_shstate_table_dir *d = &hdr->tables[AYANA_TBL_CGROUPS];
    uint32_t act = d->active_idx & 1u;
    uint64_t end = d->offset[act] + (uint64_t)d->count[act] * CG_CELL_SIZE;
    if (d->cell_size == CG_CELL_SIZE && d->count[act] <= d->capacity && end <= k->sh_size) {
      count = d->count[act];
      cells = k->sh_rw + d->offset[act];
    }
  }
  cgs_start(k->cg, cells, count);
}

static void handle_cgroup_msg(struct keeper_ctx *k, int cfd, const struct ayana_keeper_req *req,
                              const char *path, struct ayana_keeper_rep *rep) {
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)k->sh_rw;
  char text[CG_PATH_MAX];
  int peer = -1, n = 0;
  if (req->op == AYANA_KOP_CG_OPEN) {
    struct cgs_file h;
    rep->status = cgs_open(k->cg, path, (uint32_t)req->arg0, req->pid_real, (uint32_t)req->arg1,
                           (req->arg1 >> 32) != 0ULL, ns_set_of(k, req->pid_virt)->id[AYANA_NS_PID], &h);
    if (rep->status == 0) {
      snprintf(text, sizeof(text), "/sys/fs/cgroup:%s", h.f->name);
      int slot = new_vfd_slot(k, req, text, SOCK_STREAM, &peer);
      if (slot < 0) {
        rep->status = slot;
      } else {
        k->vfds[slot].cg = h;
        publish_vfds_table(k);
        rep->val0 = k->vfds[slot].cookie;
      }
    }
  } else if (req->op == AYANA_KOP_CG_DIR) {
    rep->status = (req->arg0 == AYANA_CG_DIR_MAKE)
                      ? cgs_mkdir(k->cg, path, (uint32_t)req->arg1, (uint32_t)req->arg2, (uint32_t)(req->arg2 >> 32))
                      : cgs_rmdir(k->cg, path);
  } else if (req->op == AYANA_KOP_CG_NS) {
    if (req->arg0 == AYANA_CG_NS_UNSHARE) {
      rep->status = cgs_unshare(k->cg, req->pid_real);
    } else {
      n = cgs_ns_path(k->cg, req->pid_real, text, sizeof(text));
      if (n < 0) rep->status = n;
    }
  } else {
    rep->status = cgs_clone_check(k->cg, req->pid_real, req->arg0 != 0ULL);
  }
  rep->shstate_seq = hdr->global_seq;
  send_reply_io(cfd, rep, (n > 0) ? text : NULL, (n > 0) ? (uint32_t)n : 0u, peer);
  if (peer >= 0) close(peer);
}

/* Content of a control file; produced by a read at offset 0 and kept for the
 * reads that follow, like a seq file. */
static void cg_vfd_read(struct keeper_ctx *k, int cfd, const struct ayana_keeper_req *req,
                        struct keeper_vfd_slot *vs, struct ayana_keeper_rep *rep) {
  int use_off = (req->flags & 1u) != 0u;
  uint64_t off = use_off ? req->arg1 : vs->offset;
  uint32_t n = 0u;
  if (off == 0ULL || vs->cg_text.p == NULL) rep->status = cgs_read(k->cg, &vs->cg, &vs->cg_text);
  if (rep->status == 0 && off < vs->cg_text.len) {
    uint64_t left = vs->cg_text.len - off;
    n = (uint32_t)((req->arg2 < left) ? req->arg2 : left);
    if (n > AYANA_KEEPER_MAX_IO) n = AYANA_KEEPER_MAX_IO;
  }
  if (!use_off) vs->offset = off + n;
  rep->val0 = n;
  send_reply_io(cfd, rep, n ? vs->cg_text.p + off : NULL, n, -1);
}

/* Orders of the app (--control), a line each, answered with a line:
 *   tab <pid> <name>   the terminal <name> of the app runs this process
 *   save               take a snapshot
 *   auto               the same, unless nothing has run since the last one
 * Unlike /proc/ayana/ctl nobody in the container asks, so nobody is left out. */
static void control_line(struct keeper_ctx *k, char *line) {
  char out[160];
  int rc = -EINVAL;
  if (strncmp(line, "tab ", 4u) == 0) {
    char *end = NULL;
    unsigned long pid = strtoul(line + 4, &end, 10);
    if (*end == ' ') rc = keeper_tab_set(k, (uint32_t)pid, end + 1);
    snprintf(out, sizeof(out), "ok\n");
  } else if (strcmp(line, "save") == 0 || strcmp(line, "auto") == 0) {
    if (!keeper_cold_is_enabled(k->root_real)) {
      rc = 0;
      snprintf(out, sizeof(out), "off\n");
    } else if (line[0] == 'a' && k->saved_any && keeper_work(k) == k->saved_work) {
      rc = 0;
      snprintf(out, sizeof(out), "same\n");
    } else {
      struct ayana_snap_header h;
      struct timespec a, b;
      clock_gettime(CLOCK_MONOTONIC, &a);
      rc = keeper_snapshot_save(k, 0u, &h);
      clock_gettime(CLOCK_MONOTONIC, &b);
      if (rc == 0 && (h.flags & AYANA_SNAP_F_CONSISTENT) == 0u) rc = -EBUSY;
      snprintf(out, sizeof(out), "saved gen=%u procs=%u bytes=%llu ms=%lld\n", h.generation, h.proc_count,
               (unsigned long long)h.compressed_bytes,
               (long long)(b.tv_sec - a.tv_sec) * 1000LL + (long long)(b.tv_nsec - a.tv_nsec) / 1000000LL);
    }
  }
  if (rc != 0) snprintf(out, sizeof(out), "error %s\n", strerror(-rc));
  size_t len = strlen(out), at = 0u;
  while (at < len) {
    ssize_t w = write(STDOUT_FILENO, out + at, len - at);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) break; /* the app is gone */
    at += (size_t)w;
  }
}

static void control_read(struct keeper_ctx *k) {
  size_t at_len = k->control_len, room = sizeof(k->control_in) - 1u;
  if (at_len >= room) { /* no order is that long: what is left of it is passed over too */
    at_len = 0u;
    k->control_len = 0u;
    k->control_skip = 1;
  }
  ssize_t n = read(STDIN_FILENO, k->control_in + at_len, room - at_len);
  if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
  if (n <= 0) { (void)epoll_ctl(k->ep_fd, EPOLL_CTL_DEL, STDIN_FILENO, NULL); return; }
  k->control_len += (uint32_t)n;
  k->control_in[k->control_len] = '\0';
  char *at = k->control_in, *nl;
  while ((nl = strchr(at, '\n')) != NULL) {
    *nl = '\0';
    if (!k->control_skip) control_line(k, at);
    k->control_skip = 0;
    at = nl + 1;
  }
  k->control_len = (uint32_t)strlen(at);
  memmove(k->control_in, at, (size_t)k->control_len + 1u);
}

static void handle_client_msg(struct keeper_ctx *k, int cfd) {
  struct ayana_keeper_req req;
  char pay[AYANA_KEEPER_MAX_IO + 1];
  struct iovec iov[2] = { { &req, sizeof(req) }, { pay, sizeof(pay) - 1u } };
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = iov;
  msg.msg_iovlen = 2;

  ssize_t nr = recvmsg(cfd, &msg, 0);
  if (nr <= 0) {
    vptrace_forget_waiter(k, cfd);
    for (uint32_t i = 0; i < k->waiters_cap; i++) {
      if (k->waiters[i].in_use && k->waiters[i].client_fd == cfd) {
        k->waiters[i].in_use = 0;
      }
    }
    release_proc_reservations_cfd(k, cfd);
    epoll_ctl(k->ep_fd, EPOLL_CTL_DEL, cfd, NULL);
    close(cfd);
    return;
  }
  if (nr < (ssize_t)sizeof(req) || req.magic != AYANA_KEEPER_MAGIC ||
      req.version != AYANA_KEEPER_VERSION) {
    return;
  }
  size_t pay_len = (size_t)nr - sizeof(req);
  pay[pay_len] = '\0';

  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  struct ayana_keeper_rep rep;
  memset(&rep, 0, sizeof(rep));
  rep.magic = AYANA_KEEPER_MAGIC;
  rep.version = AYANA_KEEPER_VERSION;
  rep.seq = req.seq;
  rep.shstate_seq = hdr->global_seq;

  switch (req.op) {
    case AYANA_KOP_PING:
      rep.val0 = req.arg0 ^ 0x55aaULL;
      rep.val1 = (uint64_t)getpid();
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;

    case AYANA_KOP_PROC_RESERVE: {
      uint64_t tok = 0ULL;
      int rc_r = reserve_proc_slot(k, cfd, &tok);
      if (rc_r == 0 && (rc_r = cgs_reserve(k->cg, req.pid_real, tok)) < 0) {
        release_proc_reservation_tok(k, tok);
      }
      if (rc_r < 0) rep.status = rc_r;
      else rep.val0 = tok;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PROC_RELEASE: {
      release_proc_reservation_tok(k, req.arg0);
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PROC_FORK: {
      uint32_t f_uid = (uint32_t)(req.arg2 & 0xffffffffULL);
      uint32_t f_gid = (uint32_t)(req.arg2 >> 32);
      if ((req.flags & AYANA_KPROC_F_PLACE) != 0u) vpid_give_place(k, req.pid_virt, 1);
      int s = register_or_update_proc_ex(k, req.pid_real, req.pid_virt,
                                         (uint32_t)req.arg0, f_uid, f_gid, req.arg1);
      register_proc_ident(k, s, pay, pay_len);
      if (s < 0) {
        rep.status = s;
      } else {
        rep.val0 = k->procs[s].pid_virt;
        vptrace_on_fork(k, req.pid_real, k->procs[s].pid_virt);
      }
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PROC_FORKED: {
      uint32_t child = (uint32_t)req.arg2;
      int s = -1;
      for (uint32_t i = 0; i < k->procs_cap && s < 0; i++) {
        if (k->procs[i].in_use && k->procs[i].pid_real == child &&
            (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) != 0u) {
          s = (int)i; /* the child was faster and knows itself better */
        }
      }
      if (s < 0 && child > 1u && kill((pid_t)child, 0) == 0) {
        s = register_or_update_proc_ex(k, child, 0u, (uint32_t)req.arg0, 0u, 0u, req.arg1);
        register_proc_ident(k, s, pay, pay_len);
      } else if (s < 0) {
        release_proc_reservation_tok(k, req.arg1);
        s = -ESRCH;
      }
      if (s < 0) rep.status = s;
      else rep.val0 = k->procs[s].pid_virt;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PROC_EXEC: {
      int s = register_or_update_proc(k, req.pid_real, req.pid_virt, (uint32_t)req.arg0, 0u, 0u);
      register_proc_ident(k, s, pay, pay_len);
      if (s < 0) {
        rep.status = s;
      } else {
        rep.val0 = k->procs[s].pid_virt;
        if (vptrace_find_by_tracee(k, k->procs[s].pid_virt) != NULL) {
          (void)keeper_set_header_debug_active((pid_t)req.pid_real, 1ULL);
        }
        if ((k->procs[s].flags & AYANA_SHPROC_F_NEEDS_CLEANUP) != 0u) {
          k->procs[s].flags &= ~AYANA_SHPROC_F_NEEDS_CLEANUP;
          if (vptrace_find_by_tracee(k, k->procs[s].pid_virt) == NULL) {
            k->procs[s].flags &= ~AYANA_SHPROC_F_TRACED;
          }
          struct trace_cmd cmd = { TCMD_DETACH, req.pid_real, 0u, 0u, 0ULL, 0ULL };
          ssize_t w = write(k->tcmd_pipe[1], &cmd, sizeof(cmd));
          (void)w;
          publish_procs_table(k);
        }
      }
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PROC_RESTORE:
      rep.status = keeper_proc_restore(k, &req);
      rep.val0 = req.pid_virt;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;

    case AYANA_KOP_PROC_EXIT:
      mark_proc_dead_and_cleaned(k, req.pid_real, 0);
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;

    case AYANA_KOP_PROC_SETPGID:
    case AYANA_KOP_PROC_SETSID:
    case AYANA_KOP_PROC_SETCRED: {
      /* SETPGID may name a child (arg1). A child without a row yet is fine:
       * registration reads its group from the kernel. */
      uint32_t target = (req.op == AYANA_KOP_PROC_SETPGID && req.arg1 != 0ULL)
                            ? (uint32_t)req.arg1 : req.pid_real;
      struct ayana_keeper_ident id;
      memset(&id, 0, sizeof(id));
      if (req.op == AYANA_KOP_PROC_SETCRED) {
        if (pay_len != sizeof(id)) {
          rep.status = -EINVAL;
          send_reply_io(cfd, &rep, NULL, 0u, -1);
          break;
        }
        memcpy(&id, pay, sizeof(id));
      }
      for (uint32_t i = 0; i < k->procs_cap; i++) {
        struct keeper_proc_slot *ps = &k->procs[i];
        if (!ps->in_use || ps->pid_real != target ||
            (ps->flags & AYANA_SHPROC_F_ALIVE) == 0u) {
          continue;
        }
        if (req.op == AYANA_KOP_PROC_SETSID) {
          ps->pgid_virt = ps->pid_virt;
          ps->sid_virt = ps->pid_virt;
        } else if (req.op == AYANA_KOP_PROC_SETPGID) {
          ps->pgid_virt = (uint32_t)req.arg0;
        } else {
          proc_apply_ident(ps, &id);
        }
        publish_procs_table(k);
        break;
      }
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_ATTACH_TRACE: {
      if (!k->tracer_started) {
        rep.status = -EAGAIN;
      } else {
        int s = register_or_update_proc(k, req.pid_real, req.pid_virt, 0u, 0u, 0u);
        if (s < 0) {
          rep.status = s;
        } else {
          /* Drain any stale ack left over from an earlier timed-out attach. */
          struct trace_ack stale;
          while (read(k->tack_pipe[0], &stale, sizeof(stale)) == (ssize_t)sizeof(stale)) {}
          uint32_t my_seq = ++k->next_tcmd_seq;
          if (my_seq == 0u) my_seq = ++k->next_tcmd_seq;
          struct trace_cmd cmd = { TCMD_ATTACH, req.pid_real, my_seq, 0u, req.arg0, 0ULL };
          int32_t ack = -ETIMEDOUT;
          if (write(k->tcmd_pipe[1], &cmd, sizeof(cmd)) == (ssize_t)sizeof(cmd)) {
            struct timespec t_start, t_now;
            clock_gettime(CLOCK_MONOTONIC, &t_start);
            for (;;) {
              clock_gettime(CLOCK_MONOTONIC, &t_now);
              int64_t elapsed_ms = (t_now.tv_sec - t_start.tv_sec) * 1000LL +
                                   (t_now.tv_nsec - t_start.tv_nsec) / 1000000LL;
              int rem_ms = (elapsed_ms >= 2000LL) ? 0 : (int)(2000LL - elapsed_ms);
              if (rem_ms <= 0) break;
              struct pollfd apf = { k->tack_pipe[0], POLLIN, 0 };
              int pr = poll(&apf, 1, rem_ms);
              if (pr <= 0) break;
              struct trace_ack amsg;
              ssize_t ar = read(k->tack_pipe[0], &amsg, sizeof(amsg));
              if (ar == (ssize_t)sizeof(amsg)) {
                if (amsg.seq == my_seq) { ack = amsg.status; break; }
                /* Discard stale ack from a previous seq and keep waiting. */
              }
            }
          }
          if (ack == 0) {
            k->procs[s].flags |= AYANA_SHPROC_F_TRACED | AYANA_SHPROC_F_NEEDS_CLEANUP;
            publish_procs_table(k);
            rep.status = 0;
          } else {
            k->procs[s].flags &= ~(AYANA_SHPROC_F_TRACED | AYANA_SHPROC_F_NEEDS_CLEANUP);
            if (k->procs[s].pidfd < 0 && (ack == -ESRCH || proc_is_gone_esrch(req.pid_real))) {
              mark_proc_dead_and_cleaned(k, req.pid_real, 0);
            } else {
              publish_procs_table(k);
            }
            rep.status = ack;
          }
        }
      }
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_WAIT_CLEANUP: {
      uint32_t target = (uint32_t)req.arg0;
      int already_clean = 1;
      for (uint32_t i = 0; i < k->procs_cap; i++) {
        if (k->procs[i].in_use && k->procs[i].pid_real == target) {
          if ((k->procs[i].flags & AYANA_SHPROC_F_NEEDS_CLEANUP) != 0u &&
              (k->procs[i].flags & AYANA_SHPROC_F_CLEANED) == 0u) {
            already_clean = 0;
          }
          break;
        }
      }
      if (already_clean) {
        send_reply_io(cfd, &rep, NULL, 0u, -1);
      } else {
        int wslot = -1;
        for (uint32_t i = 0; i < k->waiters_cap; i++) {
          if (!k->waiters[i].in_use) { wslot = (int)i; break; }
        }
        if (wslot < 0) {
          uint32_t old_w = k->waiters_cap;
          if (grow_waiters_table(k) == 0) wslot = (int)old_w;
        }
        if (wslot >= 0) {
          k->waiters[wslot].in_use = 1;
          k->waiters[wslot].client_fd = cfd;
          k->waiters[wslot].req_seq = req.seq;
          k->waiters[wslot].wait_pid_real = target;
        } else {
          rep.status = -ENOMEM;
          send_reply_io(cfd, &rep, NULL, 0u, -1);
        }
      }
      break;
    }

    case AYANA_KOP_VFD_OPEN: {
      int acc = (int)((uint32_t)req.arg0 & (uint32_t)O_ACCMODE);
      int is_writable_vfd = (strcmp(pay, "/dev/kmsg") == 0 ||
                             strcmp(pay, "/proc/sys/kernel/hostname") == 0 ||
                             strcmp(pay, "/proc/sys/kernel/pid_max") == 0 ||
                             strcmp(pay, "/proc/ayana/ctl") == 0 || userns_file_of(pay) != USERNS_NO_FILE);
      if ((acc == O_WRONLY || acc == O_RDWR) && !is_writable_vfd) {
        rep.status = -EACCES;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      uint32_t named = proc_path_pid(pay);
      if (named != 0u && named != req.pid_virt && !proc_slot_of(k, named) && !is_thread_of(req.pid_real, named)) {
        rep.status = -ENOENT;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      int peer = -1;
      int slot = new_vfd_slot(k, &req, pay, SOCK_STREAM, &peer);
      if (slot < 0) {
        rep.status = slot;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      uint32_t ns_kind = ns_path_kind(pay);
      if (ns_kind < AYANA_NS_KINDS) {
        (void)ns_file_name(k->vfds[slot].path, sizeof(k->vfds[slot].path), ns_kind,
                           ns_set_of(k, named ? named : k->vfds[slot].owner_vpid)->id[ns_kind]);
        k->vfds[slot].ctl_reply_ready = 1u; /* it has no text */
      } else {
        k->vfds[slot].ns_pid = (uint32_t)req.arg1;
        generate_vfd_content(k, &k->vfds[slot]);
      }
      publish_vfds_table(k);
      rep.val0 = k->vfds[slot].cookie;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, peer);
      close(peer);
      break;
    }

    case AYANA_KOP_VFD_READ: {
      uint64_t ck = req.arg0;
      struct keeper_vfd_slot *vs = NULL;
      for (uint32_t i = 0; i < k->vfds_cap; i++) {
        if (k->vfds[i].in_use && k->vfds[i].cookie == ck) { vs = &k->vfds[i]; break; }
      }
      if (!vs || (int)(vs->open_flags & (uint32_t)O_ACCMODE) == O_WRONLY) {
        rep.status = -EBADF;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      if (vs->cg.used) { cg_vfd_read(k, cfd, &req, vs, &rep); break; }
      int use_off = (req.flags & 1u) != 0u;
      uint64_t off = use_off ? req.arg1 : vs->offset;
      if (off == 0u && !vs->ctl_reply_ready) generate_vfd_content(k, vs);

      uint32_t want = (uint32_t)req.arg2;
      if (want > AYANA_KEEPER_MAX_IO) want = AYANA_KEEPER_MAX_IO;
      uint32_t avail = (off < vs->content_len) ? (vs->content_len - (uint32_t)off) : 0u;
      uint32_t send_n = (want < avail) ? want : avail;
      if (!use_off) vs->offset = off + send_n;
      rep.val0 = send_n;
      const char *text = vs->cg_text.p ? vs->cg_text.p : vs->content;
      send_reply_io(cfd, &rep, send_n ? (text + off) : NULL, send_n, -1);
      break;
    }

    case AYANA_KOP_VFD_WRITE: {
      uint64_t ck = req.arg0;
      struct keeper_vfd_slot *vs = NULL;
      for (uint32_t i = 0; i < k->vfds_cap; i++) {
        if (k->vfds[i].in_use && k->vfds[i].cookie == ck) { vs = &k->vfds[i]; break; }
      }
      if (!vs || (int)(vs->open_flags & (uint32_t)O_ACCMODE) == O_RDONLY) {
        rep.status = -EBADF;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      if (vs->cg.used) {
        rep.status = cgs_write(k->cg, &vs->cg, req.pid_real, pay, pay_len);
        rep.val0 = pay_len;
      } else if (userns_file_of(vs->path) != USERNS_NO_FILE) {
        const struct keeper_proc_slot *me = find_proc_by_rpid(k, req.pid_real);
        uint32_t of = proc_path_pid(vs->path);
        struct userns_who who = { me ? me->ns.id[AYANA_NS_USER] : 1u, me ? me->euid : 0u, me ? me->egid : 0u,
                                  proc_text_caps(req.pid_real) };
        struct userns_table t = userns_of(k);
        rep.status = me ? userns_write(&t, &who, ns_set_of(k, of ? of : vs->owner_vpid)->id[AYANA_NS_USER],
                                       userns_file_of(vs->path), pay, pay_len, vs->offset) : -EPERM;
        if (rep.status == 0) {
          publish_ns_table(k);
          vs->offset += pay_len;
          rep.val0 = pay_len;
        }
      } else if (strcmp(vs->path, "/dev/kmsg") == 0) {
        if (req.arg2 > AYANA_KMSG_MAX_WRITE || pay_len > AYANA_KMSG_MAX_WRITE) {
          rep.status = -EMSGSIZE;
          send_reply_io(cfd, &rep, NULL, 0u, -1);
          break;
        }
        if (!k->kmsg_initialized) {
          k->kmsg_initialized = 1u;
          kmsg_append_line(k, "Ayana container runtime initialized", 35u);
        }
        if (pay_len > 0u) kmsg_append_line(k, pay, pay_len);
        rep.val0 = pay_len;
      } else if (strcmp(vs->path, "/proc/sys/kernel/hostname") == 0) {
        uint32_t len = pay_len;
        while (len > 0u && (pay[len - 1u] == '\n' || pay[len - 1u] == '\r')) len--;
        char *name = uts_name(k, ns_set_of(k, vs->owner_vpid)->id[AYANA_NS_UTS], 0);
        if (!name || len == 0u || len >= AYANA_UTS_NAME_LEN) {
          rep.status = -EINVAL;
        } else {
          memcpy(name, pay, len);
          name[len] = '\0';
          publish_ns_table(k);
          rep.val0 = pay_len;
        }
      } else if (strcmp(vs->path, "/proc/sys/kernel/pid_max") == 0) {
        char *endp = NULL;
        unsigned long v = strtoul(pay, &endp, 10);
        if (endp == pay || v < 301UL || v > 4194304UL) {
          rep.status = -EINVAL;
        } else {
          k->sysctl_pid_max = (uint32_t)v;
          rep.val0 = pay_len;
        }
      } else if (strcmp(vs->path, "/proc/ayana/ctl") == 0) {
        uint32_t caller_rpid = 0u;
        struct ucred uc;
        socklen_t ulen = sizeof(uc);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) == 0 &&
            uc.pid > 0 && (pid_t)uc.pid != getpid()) {
          caller_rpid = (uint32_t)uc.pid;
        }
        if (caller_rpid == 0u) {
          caller_rpid = req.pid_real ? req.pid_real : vs->owner_rpid;
        }
        int crc = ctl_handle_command(k, vs, caller_rpid, pay, (uint32_t)pay_len);
        if (crc < 0) {
          const char *ename = NULL;
          switch (-crc) {
            case ESRCH:  ename = "ESRCH";  break;
            case ENOENT: ename = "ENOENT"; break;
            case EINVAL: ename = "EINVAL"; break;
            case EACCES: ename = "EACCES"; break;
            case ENOSPC: ename = "ENOSPC"; break;
            case ENOMEM: ename = "ENOMEM"; break;
            case EIO:    ename = "EIO";    break;
            case E2BIG:  ename = "E2BIG";  break;
            default:     ename = NULL;     break;
          }
          int en = ename
                       ? snprintf(vs->content, sizeof(vs->content), "error=%s\n", ename)
                       : snprintf(vs->content, sizeof(vs->content), "error=%d\n", -crc);
          vs->content_len = (en > 0) ? (uint32_t)en : 0u;
          vs->offset = 0ULL;
          vs->ctl_reply_ready = 1u;
          rep.status = crc;
        } else {
          rep.val0 = pay_len;
        }
      } else {
        rep.status = -EACCES;
      }
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_KMSG_READ: {
      if (!k->kmsg_initialized) {
        k->kmsg_initialized = 1u;
        kmsg_append_line(k, "Ayana container runtime initialized", 35u);
      }
      uint64_t base = k->kmsg_base_off;
      uint64_t tail = base + (uint64_t)k->kmsg_len;
      uint64_t eff = (req.arg0 < base) ? base : req.arg0;
      if (eff > tail) eff = tail;
      uint32_t loc = (uint32_t)(eff - base);
      uint32_t avail = (uint32_t)(tail - eff);
      uint32_t want = (uint32_t)req.arg1;
      if (want > AYANA_KEEPER_MAX_IO) want = AYANA_KEEPER_MAX_IO;
      uint32_t send_n = (want < avail) ? want : avail;
      rep.val0 = tail;
      if ((req.flags & 1u) != 0u) {
        /* Copy out before clearing; advance base_off to tail so cursors stay monotonic. */
        char tmp_copy[AYANA_KEEPER_MAX_IO];
        if (send_n > 0u) memcpy(tmp_copy, k->kmsg_buf + loc, send_n);
        k->kmsg_base_off = tail;
        k->kmsg_len = 0u;
        k->kmsg_buf[0] = '\0';
        rep.val1 = tail;
        send_reply_io(cfd, &rep, send_n ? tmp_copy : NULL, send_n, -1);
      } else {
        rep.val1 = eff + (uint64_t)send_n;
        send_reply_io(cfd, &rep, send_n ? (k->kmsg_buf + loc) : NULL, send_n, -1);
      }
      break;
    }

    case AYANA_KOP_PTRACE_OP: {
      vptrace_op_request(k, cfd, &req, pay, pay_len, clock_monotonic_ms() + VPTRACE_LATER_MS);
      break;
    }

    case AYANA_KOP_PTRACE_WAIT: {
      int wrc = vptrace_handle_wait(k, cfd, &req, &rep);
      if (wrc < 0) rep.status = wrc;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PTRACE_EVENT: {
      int erc = vptrace_handle_event(k, &req, &rep);
      if (erc < 0) rep.status = erc;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_UTS_SET: {
      uint32_t len = (uint32_t)pay_len;
      while (len > 0u && pay[len - 1u] == '\0') len--;
      char *name = uts_name(k, (uint32_t)req.arg0, (req.flags & 1u) != 0u);
      if (!name || len >= AYANA_UTS_NAME_LEN) {
        rep.status = -EINVAL;
      } else {
        memcpy(name, pay, len);
        name[len] = '\0';
        publish_ns_table(k);
        rep.shstate_seq = hdr->global_seq;
      }
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_NS: {
      struct ayana_ns_set set;
      rep.status = -EINVAL;
      if (pay_len == sizeof(set)) {
        memcpy(&set, pay, sizeof(set));
        rep.status = ns_change(k, &req, &set);
      }
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, rep.status == 0 ? &set : NULL, rep.status == 0 ? (uint32_t)sizeof(set) : 0u, -1);
      break;
    }

    case AYANA_KOP_MOUNT:
      rep.status = mount_change(k, &req, pay, pay_len, &rep.val0);
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;

    case AYANA_KOP_VFD_LSEEK: {
      uint64_t ck = req.arg0;
      struct keeper_vfd_slot *vs = NULL;
      for (uint32_t i = 0; i < k->vfds_cap; i++) {
        if (k->vfds[i].in_use && k->vfds[i].cookie == ck) { vs = &k->vfds[i]; break; }
      }
      if (!vs) { rep.status = -EBADF; send_reply_io(cfd, &rep, NULL, 0u, -1); break; }
      int64_t off = (int64_t)req.arg1;
      int whence = (int)req.arg2;
      int64_t next = -1;
      if (whence == SEEK_SET) next = off;
      else if (whence == SEEK_CUR) next = (int64_t)vs->offset + off;
      else if (whence == SEEK_END) next = (int64_t)(vs->cg.used ? 0u : vs->content_len) + off;
      if (next < 0) rep.status = -EINVAL;
      else { vs->offset = (uint64_t)next; rep.val0 = (uint64_t)next; }
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_VFD_STAT: {
      uint64_t ck = req.arg0;
      struct keeper_vfd_slot *vs = NULL;
      for (uint32_t i = 0; i < k->vfds_cap; i++) {
        if (k->vfds[i].in_use && k->vfds[i].cookie == ck) { vs = &k->vfds[i]; break; }
      }
      if (!vs) { rep.status = -EBADF; send_reply_io(cfd, &rep, NULL, 0u, -1); break; }
      if (vs->cg.used) {
        rep.val1 = 0100000u | vs->cg.f->mode;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      if (!vs->ctl_reply_ready) generate_vfd_content(k, vs);
      rep.val0 = vs->content_len;
      rep.val1 = 0100444u;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_NET: {
      int nfd = -1;
      rep.status = net_request(k, &req, &rep, &nfd);
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, nfd);
      if (nfd >= 0) close(nfd);
      break;
    }

    case AYANA_KOP_PORT_BIND: {
      struct ayana_sh_port row;
      memset(&row, 0, sizeof(row));
      row.ns_net = (req.arg3 != 0ULL) ? (uint32_t)req.arg3 : 1u;
      row.proto = (uint32_t)(req.arg0 & 0xffULL);
      row.flags = (uint32_t)((req.arg0 >> 8) & 0xffULL);
      row.virt_port = (uint16_t)((req.arg0 >> 16) & 0xffffULL);
      row.real_port = (uint16_t)((req.arg0 >> 32) & 0xffffULL);
      row.owner_pid = (row.flags & AYANA_PORT_F_SYSTEM) ? 0u : req.pid_real;
      memcpy(row.addr, &req.arg1, 8u);
      memcpy(row.addr + 8, &req.arg2, 8u);
      rep.status = upsert_port_row(k, &row);
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PORT_UNBIND: {
      uint32_t proto = (uint32_t)(req.arg0 & 0xffULL);
      uint16_t vport = (uint16_t)((req.arg0 >> 16) & 0xffffULL);
      uint16_t rport = (uint16_t)((req.arg0 >> 32) & 0xffffULL);
      int removed = 0;
      for (uint32_t i = 0; i < k->ports_cap; i++) {
        if (!k->ports[i].in_use) continue;
        if (proto != 0u && k->ports[i].row.proto != proto) continue;
        if ((vport != 0u && k->ports[i].row.virt_port == vport) ||
            (rport != 0u && k->ports[i].row.real_port == rport)) {
          if ((k->ports[i].row.flags & AYANA_PORT_F_SYSTEM) == 0u &&
              (req.pid_real == 0u || k->ports[i].row.owner_pid == req.pid_real)) {
            k->ports[i].in_use = 0;
            removed = 1;
          }
        }
      }
      if (removed) publish_ports_table(k);
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_UNIX_BIND: {
      uint32_t ns_net = (req.arg3 != 0ULL) ? (uint32_t)req.arg3 : 1u;
      uint16_t vlen = (uint16_t)req.arg0;
      if (vlen == 0u || vlen > AYANA_UNIX_VNAME_MAX || vlen > pay_len) {
        rep.status = -EINVAL;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      char rname[AYANA_UNIX_RNAME_MAX];
      uint16_t rlen = 0u;
      int urc = upsert_unix_row(k, ns_net, req.pid_real, pay, vlen, rname, &rlen);
      rep.status = urc;
      rep.val0 = rlen;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, (urc == 0) ? rname : NULL, (urc == 0) ? rlen : 0u, -1);
      break;
    }

    case AYANA_KOP_HL_LINK: {
      size_t len0 = (size_t)req.arg0;
      size_t len1 = (size_t)req.arg1;
      if (len0 == 0u || len1 == 0u || len0 + len1 + 2u > pay_len) {
        rep.status = -EINVAL;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      const char *old_p = pay;
      const char *new_p = pay + len0 + 1u;
      uint32_t nl = 0u;
      pthread_mutex_lock(&k->hl_mu);
      k->hl_mutated = 1u;
      rep.status = hl_do_link(k, old_p, new_p, (uint32_t)req.arg2, &nl);
      pthread_mutex_unlock(&k->hl_mu);
      rep.val0 = nl;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_HL_UNLINK: {
      uint32_t nl = 0u;
      pthread_mutex_lock(&k->hl_mu);
      k->hl_mutated = 1u;
      rep.status = hl_do_unlink(k, pay, &nl);
      pthread_mutex_unlock(&k->hl_mu);
      rep.val0 = nl;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PATCH_LEARN: {
      uint64_t ctime_sec = 0ULL;
      if (pay_len >= sizeof(uint64_t)) {
        memcpy(&ctime_sec, pay, sizeof(uint64_t));
      }
      uint32_t total = 0u;
      rep.status = cache_learn_site(k, req.arg0, req.arg1, req.arg2, ctime_sec, req.arg3, &total);
      rep.val0 = total;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_CG_OPEN:
    case AYANA_KOP_CG_DIR:
    case AYANA_KOP_CG_NS:
    case AYANA_KOP_CG_CLONE:
      handle_cgroup_msg(k, cfd, &req, pay, &rep);
      break;

    default:
      rep.status = -ENOSYS;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
  }
}

static int init_or_recover_shstate(struct keeper_ctx *k, const struct ayana_keeper_cfg *cfg) {
  k->state_fd = open(cfg->state_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (k->state_fd < 0) return -errno;

  struct stat st;
  if (fstat(k->state_fd, &st) != 0) return -errno;
  int existing = (st.st_size >= (off_t)AYANA_KEEPER_STATE_SIZE);
  uint64_t file_sz = existing ? (uint64_t)st.st_size : (uint64_t)AYANA_KEEPER_STATE_SIZE;
  if (file_sz > AYANA_SHSTATE_MAX_SIZE) return -ENOMEM;
  if (!existing) {
    if (ftruncate(k->state_fd, (off_t)file_sz) != 0) return -errno;
  }

  void *va = mmap(NULL, (size_t)AYANA_SHSTATE_MAX_SIZE, PROT_NONE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (va == MAP_FAILED) return -errno;
  void *rw = mmap(va, (size_t)file_sz, PROT_READ | PROT_WRITE,
                  MAP_SHARED | MAP_FIXED, k->state_fd, 0);
  if (rw == MAP_FAILED) {
    int e = -errno;
    munmap(va, (size_t)AYANA_SHSTATE_MAX_SIZE);
    return e;
  }
  k->sh_rw = (uint8_t *)va;
  k->sh_size = file_sz;
  k->sh_reserved = AYANA_SHSTATE_MAX_SIZE;
  k->sh_used = file_sz;

  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  if (existing && hdr->magic == AYANA_SHSTATE_MAGIC && hdr->version != AYANA_SHSTATE_VERSION) {
    fprintf(stderr, "ayana-keeper: incompatible shared-state ABI version %u (expected %u)\n",
            hdr->version, AYANA_SHSTATE_VERSION);
    return -EINVAL;
  }
  if (existing && hdr->magic == AYANA_SHSTATE_MAGIC && hdr->version == AYANA_SHSTATE_VERSION) {
    __atomic_fetch_add(&hdr->generation, 1u, __ATOMIC_ACQ_REL);
    struct ayana_shstate_view view = { k->state_fd, 0u, k->sh_rw, k->sh_size, k->sh_reserved };
    /* Copy the table first: every registration below publishes a new one. */
    uint32_t old_pcap = (AYANA_TBL_PROCS < hdr->table_count) ? hdr->tables[AYANA_TBL_PROCS].capacity : 0u;
    struct ayana_sh_proc *old = (struct ayana_sh_proc *)calloc(old_pcap ? old_pcap : 1u, sizeof(*old));
    if (!old) return -ENOMEM;
    uint32_t old_cnt = 0u;
    while (old_cnt < old_pcap &&
           ayana_shstate_read_cell(&view, AYANA_TBL_PROCS, old_cnt, &old[old_cnt], sizeof(*old)) > 0) {
      old_cnt++;
    }
    for (uint32_t i = 0; i < old_cnt; i++) {
      const struct ayana_sh_proc *cell = &old[i];
      if ((cell->flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
      int s = register_or_update_proc(k, cell->pid_real, cell->pid_virt, cell->ppid_virt,
                                      cell->uid, cell->gid);
      if (s < 0) continue;
      struct keeper_proc_slot *ps = &k->procs[s];
      ps->euid = ps->fsuid = cell->euid;
      ps->suid = cell->suid;
      if (cell->pgid_virt != 0u) ps->pgid_virt = cell->pgid_virt;
      if (cell->sid_virt != 0u) ps->sid_virt = cell->sid_virt;
      if (cell->ns_mnt != 0u) memcpy(&ps->ns, &cell->ns_mnt, sizeof(ps->ns));
      if (ps->pidfd < 0 && proc_is_gone_esrch(cell->pid_real)) {
        mark_proc_dead_and_cleaned(k, cell->pid_real, 1);
      }
    }
    free(old);
    publish_procs_table(k);
    publish_vfds_table(k);
    if (hdr->table_count <= AYANA_TBL_PORTS) {
      ayana_shstate_writer_config_table(hdr, AYANA_TBL_PORTS, sizeof(struct ayana_sh_port),
                                        k->ports_cap, OFF_PORTS_0, OFF_PORTS_1);
    } else {
      uint32_t old_ptcap = hdr->tables[AYANA_TBL_PORTS].capacity;
      for (uint32_t i = 0; i < old_ptcap; i++) {
        struct ayana_sh_port pcell;
        if (ayana_shstate_read_cell(&view, AYANA_TBL_PORTS, i, &pcell, sizeof(pcell)) <= 0) break;
        if ((pcell.flags & AYANA_PORT_F_SYSTEM) != 0u || !proc_is_gone_esrch(pcell.owner_pid)) {
          (void)upsert_port_row(k, &pcell);
        }
      }
    }
    publish_ports_table(k);
    seed_dns_proxy_ports(k, cfg);
    if (hdr->table_count <= AYANA_TBL_UNIX) {
      ayana_shstate_writer_config_table(hdr, AYANA_TBL_UNIX, sizeof(struct ayana_sh_unix),
                                        k->unix_cap, OFF_UNIX_0, OFF_UNIX_1);
    }
    publish_unix_table(k);
    ns_recover(k);
    publish_ns_table(k);
    ns_collect(k);
    k->cg_recovered = 1;
  } else {
    ayana_shstate_writer_init(hdr, cfg->container_id ? cfg->container_id : 1ULL, k->sh_size);
    __atomic_store_n(&hdr->magic, 0u, __ATOMIC_RELAXED);
    ayana_shstate_writer_config_table(hdr, AYANA_TBL_PROCS, sizeof(struct ayana_sh_proc),
                                      k->procs_cap, OFF_PROCS_0, OFF_PROCS_1);
    ayana_shstate_writer_config_table(hdr, AYANA_TBL_MOUNTS, sizeof(struct ayana_sh_mount),
                                      16u, OFF_MOUNTS_0, OFF_MOUNTS_1);
    ayana_shstate_writer_config_table(hdr, AYANA_TBL_NAMESPACES, sizeof(struct ayana_sh_ns),
                                      16u, OFF_NS_0, OFF_NS_1);
    ayana_shstate_writer_config_table(hdr, AYANA_TBL_VFDS, sizeof(struct ayana_sh_vfd),
                                      k->vfds_cap, OFF_VFDS_0, OFF_VFDS_1);
    ayana_shstate_writer_config_table(hdr, AYANA_TBL_PORTS, sizeof(struct ayana_sh_port),
                                      k->ports_cap, OFF_PORTS_0, OFF_PORTS_1);
    ayana_shstate_writer_config_table(hdr, AYANA_TBL_UNIX, sizeof(struct ayana_sh_unix),
                                      k->unix_cap, OFF_UNIX_0, OFF_UNIX_1);
    publish_ns_table(k);
    publish_procs_table(k);
    publish_vfds_table(k);
    publish_ports_table(k);
    publish_unix_table(k);
    seed_dns_proxy_ports(k, cfg);
    __atomic_store_n(&hdr->magic, AYANA_SHSTATE_MAGIC, __ATOMIC_RELEASE);
  }
  return 0;
}

static int bind_keeper_socket(const char *sock_path) {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -errno;

  struct sockaddr_un sa;
  memset(&sa, 0, sizeof(sa));
  sa.sun_family = AF_UNIX;
  size_t slen = strlen(sock_path);
  if (slen == 0u || slen >= sizeof(sa.sun_path)) { close(fd); return -EINVAL; }

  socklen_t addr_len;
  if (sock_path[0] == '@') {
    sa.sun_path[0] = '\0';
    memcpy(sa.sun_path + 1, sock_path + 1, slen - 1u);
    addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + slen);
  } else {
    unlink(sock_path);
    memcpy(sa.sun_path, sock_path, slen + 1u);
    addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + slen + 1u);
  }

  int bound = 0;
  for (int attempt = 0; attempt < 20; attempt++) {
    if (bind(fd, (struct sockaddr *)&sa, addr_len) == 0) { bound = 1; break; }
    if (errno != EADDRINUSE) break;
    struct timespec nap = { 0, 10000000 };
    nanosleep(&nap, NULL);
  }
  if (!bound || listen(fd, 4096) != 0) {
    int err = -errno;
    close(fd);
    return err;
  }
  return fd;
}

int ayana_keeper_run(const struct ayana_keeper_cfg *cfg) {
  if (!cfg || !cfg->lock_path || !cfg->state_path || !cfg->sock_path) return -EINVAL;

  g_stop = 0;
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_term_signal;
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);

  keeper_cold_probe();
  struct keeper_ctx *kp = (struct keeper_ctx *)calloc(1u, sizeof(*kp));
  if (!kp) return -ENOMEM;
  #define k (*kp)
  k.lock_fd = k.state_fd = k.listen_fd = k.ep_fd = -1;
  k.tcmd_pipe[0] = k.tcmd_pipe[1] = k.tack_pipe[0] = k.tack_pipe[1] = -1;
  k.tdone_pipe[0] = k.tdone_pipe[1] = -1;
  k.vev_pipe[0] = k.vev_pipe[1] = -1;
  k.hold_pipe[0] = k.hold_pipe[1] = -1;
  k.test_hooks = cfg->test_hooks;
  k.container_id = cfg->container_id ? cfg->container_id : 1ULL;
  if (cfg->root_path && cfg->root_path[0] != '\0') {
    snprintf(k.root_real, sizeof(k.root_real), "%s", cfg->root_path);
    size_t rl = strlen(k.root_real);
    while (rl > 1u && k.root_real[rl - 1u] == '/') k.root_real[--rl] = '\0';
  }
  int rc = 0;
  pthread_mutex_init(&k.hl_mu, NULL);
  clock_gettime(CLOCK_MONOTONIC, &k.start_ts);

  k.procs_hard_cap = (cfg->max_procs > 0u && cfg->max_procs <= AYANA_KEEPER_HARD_MAX_PROCS)
                         ? cfg->max_procs
                         : AYANA_KEEPER_HARD_MAX_PROCS;
  k.procs_cap = (k.procs_hard_cap < AYANA_KEEPER_INIT_PROCS) ? k.procs_hard_cap : AYANA_KEEPER_INIT_PROCS;
  k.vfds_cap = AYANA_KEEPER_INIT_VFDS;
  k.ports_cap = AYANA_KEEPER_INIT_PORTS;
  k.unix_cap = AYANA_KEEPER_INIT_UNIX;
  k.waiters_cap = AYANA_KEEPER_INIT_WAITERS;
  k.vptrace_cap = VPTRACE_INIT_CAP;
  k.next_ns = 2u;
  (void)mnt_init(&k.mounts, NULL, 0u);
  k.procs = (struct keeper_proc_slot *)calloc(k.procs_cap, sizeof(*k.procs));
  k.vfds = (struct keeper_vfd_slot *)calloc(k.vfds_cap, sizeof(*k.vfds));
  k.ports = (struct keeper_port_slot *)calloc(k.ports_cap, sizeof(*k.ports));
  k.unix_socks = (struct keeper_unix_slot *)calloc(k.unix_cap, sizeof(*k.unix_socks));
  k.waiters = (struct cleanup_waiter *)calloc(k.waiters_cap, sizeof(*k.waiters));
  k.vptrace = (struct vptrace_entry *)calloc(k.vptrace_cap, sizeof(*k.vptrace));
  if (!k.procs || !k.vfds || !k.ports || !k.unix_socks || !k.waiters || !k.vptrace) {
    free(k.procs); free(k.vfds); free(k.ports); free(k.unix_socks); free(k.waiters); free(k.vptrace);
    pthread_mutex_destroy(&k.hl_mu);
    free(kp);
    return -ENOMEM;
  }
  for (uint32_t i = 0; i < k.procs_cap; i++) { k.procs[i].pidfd = -1; k.procs[i].reserver_cfd = -1; }
  for (uint32_t i = 0; i < k.vfds_cap; i++) k.vfds[i].owner_end_fd = -1;

  k.lock_fd = open(cfg->lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (k.lock_fd < 0) { rc = -errno; goto out; }

  int fl_op = LOCK_EX | (cfg->nonblock_lock ? LOCK_NB : 0);
  while (flock(k.lock_fd, fl_op) != 0) {
    if (errno == EINTR && !g_stop) continue;
    rc = -errno;
    goto out;
  }
  keeper_recover_boundary_pids(&k);
  if (g_stop) { rc = 0; goto out; }

  if (ftruncate(k.lock_fd, 0) == 0) {
    char pbuf[32];
    int pn = snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
    if (pn > 0) { ssize_t w = pwrite(k.lock_fd, pbuf, (size_t)pn, 0); (void)w; }
  }

  k.ep_fd = epoll_create1(EPOLL_CLOEXEC);
  if (k.ep_fd < 0) { rc = -errno; goto out; }

  struct cgs_ops cg_ops = { &k, cg_op_hold, cg_op_unhold, cg_op_kill, cg_op_publish, cg_op_number };
  k.cg = cgs_new(k.root_real, &cg_ops);
  k.ns = (struct ayana_sh_ns *)calloc(1u, sizeof(*k.ns));
  if (!k.ns) { rc = -ENOMEM; goto out; }
  k.ns_n = 1u;
  k.ns[0].ns_id = 1u;
  k.ns[0].kind = AYANA_NS_UTS;
  k.ns[0].parent_id = 1u;
  snprintf(k.ns[0].u.uts.nodename, sizeof(k.ns[0].u.uts.nodename), "ayana");
  snprintf(k.ns[0].u.uts.domainname, sizeof(k.ns[0].u.uts.domainname), "(none)");
  rc = init_or_recover_shstate(&k, cfg);
  if (rc < 0) goto out;
  keeper_prepare_mount_points(&k);
  if (k.root_real[0] != '\0' && keeper_cold_is_enabled(k.root_real)) saved_spaces(&k, 1);
  sh_flag(&k, AYANA_SHSTATE_F_LINKS_HIDDEN, cfg->hide_links || net_links_hidden());
  tmpfs_collect(&k, 1);

  k.listen_fd = bind_keeper_socket(cfg->sock_path);
  if (k.listen_fd < 0) { rc = k.listen_fd; goto out; }

  /* Background recount starts after epoll registration below so accept never blocks. */

  if (pipe2(k.tcmd_pipe, O_CLOEXEC) != 0 || pipe2(k.tack_pipe, O_CLOEXEC | O_NONBLOCK) != 0 ||
      pipe2(k.tdone_pipe, O_CLOEXEC | O_NONBLOCK) != 0 ||
      pipe2(k.vev_pipe, O_CLOEXEC | O_NONBLOCK) != 0 ||
      pipe2(k.hold_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
    rc = -errno;
    goto out;
  }

  struct sigaction csa;
  memset(&csa, 0, sizeof(csa));
  csa.sa_handler = on_child_signal;
  sigaction(SIGCHLD, &csa, NULL);
  sigset_t chld;
  sigemptyset(&chld);
  sigaddset(&chld, SIGCHLD);
  pthread_sigmask(SIG_BLOCK, &chld, NULL);
  if (pthread_create(&k.tracer_th, NULL, tracer_thread_main, &k) == 0) {
    k.tracer_started = 1;
  }

  struct epoll_event ev;
  ev.events = EPOLLIN;
  ev.data.u64 = ep_tag(EP_KIND_LISTEN, (uint32_t)k.listen_fd);
  epoll_ctl(k.ep_fd, EPOLL_CTL_ADD, k.listen_fd, &ev);

  ev.events = EPOLLIN;
  ev.data.u64 = ep_tag(EP_KIND_TDONE, (uint32_t)k.tdone_pipe[0]);
  epoll_ctl(k.ep_fd, EPOLL_CTL_ADD, k.tdone_pipe[0], &ev);
  ev.events = EPOLLIN;
  ev.data.u64 = ep_tag(EP_KIND_VEV, (uint32_t)k.vev_pipe[0]);
  epoll_ctl(k.ep_fd, EPOLL_CTL_ADD, k.vev_pipe[0], &ev);
  ev.events = EPOLLIN;
  ev.data.u64 = ep_tag(EP_KIND_HOLD, (uint32_t)k.hold_pipe[0]);
  /* Reports are never waited for: leave room for every process at once. */
  (void)fcntl(k.hold_pipe[1], F_SETPIPE_SZ, 1 << 20);
  epoll_ctl(k.ep_fd, EPOLL_CTL_ADD, k.hold_pipe[0], &ev);
  if (cfg->control) {
    ev.events = EPOLLIN;
    ev.data.u64 = ep_tag(EP_KIND_CONTROL, 0u);
    epoll_ctl(k.ep_fd, EPOLL_CTL_ADD, STDIN_FILENO, &ev);
  }
  if (k.root_real[0] != '\0' && keeper_cold_is_enabled(k.root_real)) k.kept_n = keeper_cold_places(k.root_real, &k.kept);
  keeper_start_cgroups(&k);

  if (hl_store_has_entries(&k)) {
    if (pthread_create(&k.recount_th, NULL, hl_recount_thread_main, &k) == 0) {
      k.recount_started = 1;
    }
  }

  struct epoll_event events[32];
  while (!g_stop) {
    int cg_ms = cgs_tick(k.cg);
    int ep_ms = k.vparked_any ? 5 : 200;
    int n = epoll_wait(k.ep_fd, events, 32, (cg_ms >= 0 && cg_ms < ep_ms) ? cg_ms : ep_ms);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < n; i++) {
      uint32_t kind = ep_kind(events[i].data.u64);
      uint32_t val = ep_val(events[i].data.u64);
      if (kind == EP_KIND_LISTEN) {
        for (;;) {
          int cfd = accept4(k.listen_fd, NULL, NULL, SOCK_CLOEXEC);
          if (cfd < 0) break;
          struct epoll_event cev;
          cev.events = EPOLLIN;
          cev.data.u64 = ep_tag(EP_KIND_CLIENT, (uint32_t)cfd);
          epoll_ctl(k.ep_fd, EPOLL_CTL_ADD, cfd, &cev);
        }
      } else if (kind == EP_KIND_CLIENT) {
        handle_client_msg(&k, (int)val);
      } else if (kind == EP_KIND_PIDFD) {
        if (val < k.procs_cap && k.procs[val].in_use) {
          mark_proc_dead_and_cleaned(&k, k.procs[val].pid_real, 0);
        }
      } else if (kind == EP_KIND_VFD && (events[i].events & EPOLLIN) != 0u && k.vfds[val].in_use && k.vfds[val].kind == AYANA_VFD_KIND_ROUTE) {
        route_asked(&k, val); /* once it is closed nothing more comes in, only that */
        if (events[i].events & (EPOLLHUP | EPOLLERR)) release_vfd_slot(&k, val);
      } else if (kind == EP_KIND_VFD) {
        release_vfd_slot(&k, val);
      } else if (kind == EP_KIND_TDONE) {
        struct trace_done_msg dm;
        while (read(k.tdone_pipe[0], &dm, sizeof(dm)) == (ssize_t)sizeof(dm)) {
          mark_proc_dead_and_cleaned(&k, dm.pid_real, 1);
        }
      } else if (kind == EP_KIND_CONTROL) {
        control_read(&k);
      } else if (kind == EP_KIND_VEV) {
        keeper_drain_vtrace_events(&k);
      } else if (kind == EP_KIND_HOLD) {
        struct hold_msg hm;
        while (read(k.hold_pipe[0], &hm, sizeof(hm)) == (ssize_t)sizeof(hm)) {
          cgs_hold_state(k.cg, hm.pid_real, hm.state);
        }
      }
    }
    vptrace_retry_parked(&k);
    vptrace_notify_tracers(&k);
  }
  rc = 0;

out:
  if (k.recount_started) {
    pthread_join(k.recount_th, NULL);
    k.recount_started = 0;
  }
  pthread_mutex_destroy(&k.hl_mu);
  if (k.tracer_started) {
    struct trace_cmd q = { TCMD_QUIT, 0u, 0u, 0u, 0ULL, 0ULL };
    ssize_t w = write(k.tcmd_pipe[1], &q, sizeof(q));
    (void)w;
    pthread_join(k.tracer_th, NULL);
  }
  for (uint32_t i = 0; i < k.procs_cap; i++) {
    if (k.procs && k.procs[i].in_use && k.procs[i].pidfd >= 0) close(k.procs[i].pidfd);
  }
  for (uint32_t i = 0; i < k.vfds_cap; i++) {
    if (k.vfds && k.vfds[i].in_use && k.vfds[i].owner_end_fd >= 0) close(k.vfds[i].owner_end_fd);
    if (k.vfds && k.vfds[i].in_use) cg_buf_free(&k.vfds[i].cg_text);
  }
  mnt_free(&k.mounts);
  free(k.ns);
  keeper_cold_spaces_free(&k.saved);
  free(k.saved_now);
  free(k.guests);
  free(k.procs);
  free(k.vfds);
  free(k.ports);
  free(k.unix_socks);
  free(k.waiters);
  free(k.vwaiters);
  free(k.vptrace);
  free(k.kept);
  free(k.tabs);
  cgs_free(k.cg);
  if (k.tcmd_pipe[0] >= 0) close(k.tcmd_pipe[0]);
  if (k.tcmd_pipe[1] >= 0) close(k.tcmd_pipe[1]);
  if (k.tack_pipe[0] >= 0) close(k.tack_pipe[0]);
  if (k.tack_pipe[1] >= 0) close(k.tack_pipe[1]);
  if (k.tdone_pipe[0] >= 0) close(k.tdone_pipe[0]);
  if (k.tdone_pipe[1] >= 0) close(k.tdone_pipe[1]);
  if (k.vev_pipe[0] >= 0) close(k.vev_pipe[0]);
  if (k.vev_pipe[1] >= 0) close(k.vev_pipe[1]);
  if (k.hold_pipe[0] >= 0) close(k.hold_pipe[0]);
  if (k.hold_pipe[1] >= 0) close(k.hold_pipe[1]);
  if (k.listen_fd >= 0) close(k.listen_fd);
  if (k.ep_fd >= 0) close(k.ep_fd);
  if (k.sh_rw) munmap(k.sh_rw, (size_t)(k.sh_reserved ? k.sh_reserved : k.sh_size));
  if (k.state_fd >= 0) close(k.state_fd);
  if (k.lock_fd >= 0) close(k.lock_fd);
  #undef k
  free(kp);
  return rc;
}
