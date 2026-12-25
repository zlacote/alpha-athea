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
#include <sys/statvfs.h>
#include "ayana/shared_state.h"
#include "ayana/snapshot.h"
#include "keeper.h"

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

static void on_term_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static long raw_ptrace(long req, pid_t pid, void *addr, void *data) {
  return syscall(__NR_ptrace, req, (long)pid, (long)(uintptr_t)addr, (long)(uintptr_t)data);
}

#define OFF_PROCS_0   4096u
#define OFF_PROCS_1   12288u
#define OFF_MOUNTS_0  20480u
#define OFF_MOUNTS_1  28672u
#define OFF_NS_0      36864u
#define OFF_NS_1      40960u
#define OFF_VFDS_0    45056u
#define OFF_VFDS_1    55296u
#define OFF_PORTS_0   65536u
#define OFF_PORTS_1   69632u
#define OFF_UNIX_0    73728u
#define OFF_UNIX_1    81920u

#define EP_KIND_SHIFT 28u
#define EP_KIND_LISTEN  1u
#define EP_KIND_CLIENT  2u
#define EP_KIND_PIDFD   3u
#define EP_KIND_VFD     4u
#define EP_KIND_TDONE   5u
#define EP_KIND_VEV     6u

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

struct vtrace_stop_msg {
  uint32_t pid_real;
  uint32_t stop_sig;
  uint32_t stop_event;
  uint32_t is_exit;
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
  int      in_syscall;
  int      awaiting_sigsys;
  int      in_trapped_emul;
  int      in_rt_sigreturn;
  int      synthesized_exit;
  int64_t  saved_syscall_nr;
  int      inject_sig;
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
  uint32_t uid;
  uint32_t gid;
  uint32_t flags;
  uint32_t ns_pid;
};

struct keeper_vfd_slot {
  int      in_use;
  int      owner_end_fd;
  uint64_t cookie;
  uint32_t owner_vpid;
  uint32_t owner_rpid;
  uint32_t open_flags;
  uint64_t offset;
  char     path[128];
  char     content[AYANA_KEEPER_VFD_BUF];
  uint32_t content_len;
  uint8_t  ctl_reply_ready;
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
};

struct keeper_port_slot {
  int                  in_use;
  struct ayana_sh_port row;
};

struct keeper_unix_slot {
  int                  in_use;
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
  int      test_hooks;
  int      fail_vattach_once;
  struct trace_reg_io treg_io;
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
  struct vptrace_entry    *vptrace;
  uint32_t vptrace_cap;

  uint64_t container_id;
  uint64_t next_reserve_tok;
  uint32_t next_unix_seq;
  uint32_t next_hl_seq;
  uint32_t next_cache_tmp_seq;
  uint32_t overflow_logged;
  uint32_t hl_mutated;
  char     kmsg_buf[16384];
  uint32_t kmsg_len;
  uint64_t kmsg_base_off;
  uint64_t kmsg_seq;
  uint8_t  kmsg_initialized;
  char     sysctl_hostname[65];
  char     sysctl_domainname[65];
  uint32_t sysctl_pid_max;
  pthread_mutex_t hl_mu;
  pthread_t recount_th;
  int      recount_started;
  char     root_real[512];
  uint32_t next_snap_gen;
  uint32_t snap_prev_gen;
  struct snap_page_hash_entry {
    uint32_t pid_virt;
    uint32_t pad;
    uint64_t vaddr;
    uint64_t hash64;
  } *snap_prev_hashes;
  uint32_t snap_prev_count;
  uint32_t snap_prev_cap;
  uint32_t recovered_paused_pids;
  uint32_t recovered_boundary_pids;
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

static int tracer_read_pc_and_nr(pid_t pid, uint64_t *out_pc, int64_t *out_nr) {
  if (out_pc) *out_pc = 0ULL;
  if (out_nr) *out_nr = -1LL;
#if defined(__aarch64__)
  uint64_t regs[34];
  struct iovec iov = { regs, sizeof(regs) };
  if (raw_ptrace(PTRACE_GETREGSET, pid, (void *)(uintptr_t)NT_PRSTATUS, &iov) != 0 ||
      iov.iov_len < 33u * sizeof(uint64_t)) {
    return 0;
  }
  if (out_pc) *out_pc = regs[32];
  if (out_nr) *out_nr = (int64_t)regs[8];
  return 1;
#elif defined(__x86_64__)
  uint64_t regs[27];
  struct iovec iov = { regs, sizeof(regs) };
  if (raw_ptrace(PTRACE_GETREGSET, pid, (void *)(uintptr_t)NT_PRSTATUS, &iov) != 0 ||
      iov.iov_len < 17u * sizeof(uint64_t)) {
    return 0;
  }
  if (out_pc) *out_pc = regs[16]; /* rip */
  if (out_nr) *out_nr = (int64_t)regs[15]; /* orig_rax */
  return 1;
#else
  (void)pid;
  return 0;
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

static void tracer_emit_vstop(struct keeper_ctx *k, pid_t wp, uint32_t stop_sig,
                              uint32_t stop_event, uint32_t is_exit, uint64_t event_msg,
                              const siginfo_t *si) {
  struct vtrace_stop_msg msg;
  memset(&msg, 0, sizeof(msg));
  msg.pid_real = (uint32_t)wp;
  msg.stop_sig = stop_sig;
  msg.stop_event = stop_event;
  msg.is_exit = is_exit;
  msg.event_msg = event_msg;
  if (si) {
    msg.has_siginfo = 1;
    memcpy(msg.siginfo, si, sizeof(*si) < sizeof(msg.siginfo) ? sizeof(*si) : sizeof(msg.siginfo));
  }
  ssize_t wr = write(k->vev_pipe[1], &msg, sizeof(msg));
  (void)wr;
}

static void tracer_resume_in_mode(pid_t wp, uint32_t vmode, uint64_t sig) {
  long req = PTRACE_CONT;
  if (vmode == TCMD_VMODE_SYSCALL) req = PTRACE_SYSCALL;
  else if (vmode == TCMD_VMODE_SINGLESTEP) req = PTRACE_SINGLESTEP;
  (void)raw_ptrace(req, wp, NULL, (void *)(uintptr_t)sig);
}

static void *tracer_thread_main(void *arg) {
  struct keeper_ctx *k = (struct keeper_ctx *)arg;
  uint32_t table_cap = AYANA_KEEPER_INIT_PROCS;
  struct traced_entry *table = (struct traced_entry *)calloc(table_cap, sizeof(*table));
  if (!table) return NULL;

  int cmd_fd = k->tcmd_pipe[0];
  int fl = fcntl(cmd_fd, F_GETFL, 0);
  if (fl >= 0) fcntl(cmd_fd, F_SETFL, fl | O_NONBLOCK);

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

      if (cmd.kind == TCMD_ATTACH) {
        if (cmd.pid_real > 0u) {
          if (slot < 0) {
            ack = -ENOMEM;
          } else if (!table[slot].active) {
            errno = 0;
            long pr = raw_ptrace(PTRACE_SEIZE, (pid_t)cmd.pid_real, NULL,
                                 (void *)(uintptr_t)(PTRACE_O_TRACEEXIT | PTRACE_O_TRACEFORK |
                                                     PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE));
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
            raw_ptrace(PTRACE_DETACH, (pid_t)cmd.pid_real, NULL, NULL);
            table[slot].active = 0;
          }
        }
        ack = 0;
      } else if (cmd.kind == TCMD_VATTACH && cmd.pid_real > 0u) {
        uint64_t popts = (uint64_t)(PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXIT | PTRACE_O_TRACEEXEC);
        if ((cmd.arg0 & VP_O_TRACEFORK) != 0ULL)  popts |= (uint64_t)PTRACE_O_TRACEFORK;
        if ((cmd.arg0 & VP_O_TRACEVFORK) != 0ULL) popts |= (uint64_t)PTRACE_O_TRACEVFORK;
        if ((cmd.arg0 & VP_O_TRACECLONE) != 0ULL) popts |= (uint64_t)PTRACE_O_TRACECLONE;
        if (slot < 0) {
          ack = -ENOMEM;
        } else {
          int newly_seized = 0;
          if (!table[slot].active) {
            errno = 0;
            long pr = raw_ptrace(PTRACE_SEIZE, (pid_t)cmd.pid_real, NULL, (void *)(uintptr_t)popts);
            if (pr != 0) {
              ack = (errno != 0) ? -errno : -EPERM;
            } else {
              memset(&table[slot], 0, sizeof(table[slot]));
              table[slot].active = 1;
              table[slot].pid_real = cmd.pid_real;
              newly_seized = 1;
              ack = 0;
            }
          } else {
            (void)raw_ptrace(PTRACE_SETOPTIONS, (pid_t)cmd.pid_real, NULL, (void *)(uintptr_t)popts);
            ack = 0;
          }
          if (ack == 0) {
            table[slot].vtraced = 1;
            table[slot].vseized = ((cmd.flags & 2u) != 0u) ? 1 : 0;
            table[slot].voptions = (uint32_t)cmd.arg0;
            table[slot].vmode = TCMD_VMODE_CONT;
            table[slot].in_syscall = 0;
            table[slot].awaiting_sigsys = 0;
            table[slot].in_trapped_emul = 0;
            table[slot].in_rt_sigreturn = 0;
            table[slot].synthesized_exit = 0;
            table[slot].pending_interrupt = 0;
            if ((cmd.flags & 1u) != 0u) {
              (void)raw_ptrace(PTRACE_INTERRUPT, (pid_t)cmd.pid_real, NULL, NULL);
              int stopped_now = 0;
              for (int tries = 0; tries < 50; tries++) {
                int wst = 0;
                pid_t wp = waitpid((pid_t)cmd.pid_real, &wst, __WALL | WNOHANG);
                if (wp == (pid_t)cmd.pid_real && WIFSTOPPED(wst)) {
                  stopped_now = 1;
                  break;
                }
                if (wp == (pid_t)cmd.pid_real && (WIFEXITED(wst) || WIFSIGNALED(wst))) {
                  if (newly_seized) table[slot].active = 0;
                  ack = -ESRCH;
                  break;
                }
                usleep(1000);
              }
              if (ack == 0) {
                table[slot].vstopped = stopped_now ? 1 : 0;
                if (!stopped_now) table[slot].pending_interrupt = 1;
              }
            } else {
              table[slot].vstopped = 0;
            }
          }
        }
      } else if (cmd.kind == TCMD_VDETACH && cmd.pid_real > 0u) {
        ack = 0;
        if (slot >= 0 && table[slot].active && table[slot].pid_real == cmd.pid_real) {
          uint64_t sig = cmd.arg0;
          table[slot].vtraced = 0;
          table[slot].vstopped = 0;
          table[slot].in_syscall = 0;
          table[slot].in_trapped_emul = 0;
          table[slot].in_rt_sigreturn = 0;
          if (table[slot].trace_reasons == 0u) {
            (void)raw_ptrace(PTRACE_DETACH, (pid_t)cmd.pid_real, NULL, (void *)(uintptr_t)sig);
            table[slot].active = 0;
          } else {
            (void)raw_ptrace(PTRACE_CONT, (pid_t)cmd.pid_real, NULL, (void *)(uintptr_t)sig);
          }
        }
      } else if (cmd.kind == TCMD_VSETOPTS && cmd.pid_real > 0u) {
        if (slot >= 0 && table[slot].active && table[slot].pid_real == cmd.pid_real) {
          table[slot].voptions = (uint32_t)cmd.arg0;
          uint64_t popts = (uint64_t)(PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXIT | PTRACE_O_TRACEEXEC);
          if ((cmd.arg0 & VP_O_TRACEFORK) != 0ULL)  popts |= (uint64_t)PTRACE_O_TRACEFORK;
          if ((cmd.arg0 & VP_O_TRACEVFORK) != 0ULL) popts |= (uint64_t)PTRACE_O_TRACEVFORK;
          if ((cmd.arg0 & VP_O_TRACECLONE) != 0ULL) popts |= (uint64_t)PTRACE_O_TRACECLONE;
          (void)raw_ptrace(PTRACE_SETOPTIONS, (pid_t)cmd.pid_real, NULL, (void *)(uintptr_t)popts);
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
            long pr = raw_ptrace(PTRACE_INTERRUPT, (pid_t)cmd.pid_real, NULL, NULL);
            if (pr == 0) {
              table[slot].pending_interrupt = 1;
              int stopped_now = 0;
              for (int tries = 0; tries < 50; tries++) {
                int wst = 0;
                pid_t wp = waitpid((pid_t)cmd.pid_real, &wst, __WALL | WNOHANG);
                if (wp == (pid_t)cmd.pid_real && WIFSTOPPED(wst)) {
                  stopped_now = 1;
                  break;
                }
                usleep(1000);
              }
              if (stopped_now) {
                table[slot].vstopped = 1;
                table[slot].pending_interrupt = 0;
              }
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
            long pr = raw_ptrace(PTRACE_LISTEN, (pid_t)cmd.pid_real, NULL, NULL);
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
            long p_req = (mode == TCMD_VMODE_SYSCALL) ? PTRACE_SYSCALL
                       : ((mode == TCMD_VMODE_SINGLESTEP) ? PTRACE_SINGLESTEP : PTRACE_CONT);
            errno = 0;
            long pr = raw_ptrace(p_req, (pid_t)cmd.pid_real, NULL, (void *)(uintptr_t)sig);
            ack = (pr == 0) ? 0 : ((errno != 0) ? -errno : -EIO);
          }
        }
      } else if (cmd.kind == TCMD_VGETREGSET && cmd.pid_real > 0u) {
        if (slot < 0 || !table[slot].active || table[slot].pid_real != cmd.pid_real) {
          ack = -ESRCH;
        } else {
          struct iovec riov = { k->treg_io.buf, (size_t)k->treg_io.len };
          errno = 0;
          long pr = raw_ptrace(PTRACE_GETREGSET, (pid_t)cmd.pid_real,
                               (void *)(uintptr_t)k->treg_io.regset_type, &riov);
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
          errno = 0;
          long pr = raw_ptrace(PTRACE_SETREGSET, (pid_t)cmd.pid_real,
                               (void *)(uintptr_t)k->treg_io.regset_type, &wiov);
          ack = (pr == 0) ? 0 : ((errno != 0) ? -errno : -EIO);
        }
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
      pid_t wp = waitpid(-1, &st, __WALL | WNOHANG);
      if (wp <= 0) break;
      any_event = 1;

      int idx = -1;
      for (uint32_t i = 0; i < table_cap; i++) {
        if (table[i].active && table[i].pid_real == (uint32_t)wp) { idx = (int)i; break; }
      }

      if (idx >= 0 && table[idx].vtraced) {
        struct traced_entry *te = &table[idx];
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
          te->active = 0;
          te->vtraced = 0;
          te->vstopped = 0;
          tracer_emit_vstop(k, wp, 0u, 0u, 1u, 0ULL, NULL);
          struct trace_done_msg dm = { (uint32_t)wp, 0u };
          ssize_t wr = write(k->tdone_pipe[1], &dm, sizeof(dm));
          (void)wr;
          continue;
        }
        if (!WIFSTOPPED(st)) continue;

        int ev = (st >> 16) & 0xff;
        int sig = WSTOPSIG(st);

        if (ev == PTRACE_EVENT_EXIT) {
          uint32_t cleaned = 0u;
          if ((te->trace_reasons & 1u) != 0u) {
            cleaned = walk_and_clean_robust_list(wp, te->robust_head);
          }
          if ((te->voptions & VP_O_TRACEEXIT) != 0u) {
            unsigned long emsg = 0UL;
            (void)raw_ptrace(PTRACE_GETEVENTMSG, wp, NULL, &emsg);
            te->vstopped = 1;
            tracer_emit_vstop(k, wp, SIGTRAP, PTRACE_EVENT_EXIT, 0u, (uint64_t)emsg, NULL);
          } else {
            te->active = 0;
            te->vtraced = 0;
            te->vstopped = 0;
            tracer_emit_vstop(k, wp, 0u, 0u, 1u, 0ULL, NULL);
            struct trace_done_msg dm = { (uint32_t)wp, cleaned };
            ssize_t wr = write(k->tdone_pipe[1], &dm, sizeof(dm));
            (void)wr;
            (void)raw_ptrace(PTRACE_CONT, wp, NULL, NULL);
          }
          continue;
        }

        if (ev == PTRACE_EVENT_STOP) {
          if (te->pending_interrupt || te->vmode == TCMD_VMODE_LISTEN) {
            te->pending_interrupt = 0;
            te->vstopped = 1;
            tracer_emit_vstop(k, wp, (uint32_t)sig, PTRACE_EVENT_STOP, 0u, 0ULL, NULL);
          } else {
            tracer_resume_in_mode(wp, te->vmode, 0ULL);
          }
          continue;
        }

        if (ev == 0 && sig == (SIGTRAP | 0x80)) {
          uint64_t pc = 0ULL;
          int64_t nr = -1LL;
          (void)tracer_read_pc_and_nr(wp, &pc, &nr);
          int in_win = (pc >= AYANA_WINDOW_BASE_64 && pc < AYANA_WINDOW_END_64) ? 1 : 0;

          if (te->in_trapped_emul) {
            if (te->in_rt_sigreturn) {
              te->in_rt_sigreturn = 0;
              te->in_trapped_emul = 0;
              te->in_syscall = 0;
              if (te->vmode == TCMD_VMODE_SYSCALL) {
                te->vstopped = 1;
                te->synthesized_exit = 1;
                uint32_t dsig = (te->voptions & VP_O_TRACESYSGOOD) ? (uint32_t)(SIGTRAP | 0x80) : (uint32_t)SIGTRAP;
                tracer_emit_vstop(k, wp, dsig, 0u, 0u, 0ULL, NULL);
              } else if (te->vmode == TCMD_VMODE_SINGLESTEP) {
                te->vstopped = 1;
                tracer_emit_vstop(k, wp, SIGTRAP, 0u, 0u, 0ULL, NULL);
              } else {
                (void)raw_ptrace(PTRACE_CONT, wp, NULL, NULL);
              }
            } else if (nr == HOST_NR_RT_SIGRETURN) {
              te->in_rt_sigreturn = 1;
              (void)raw_ptrace(PTRACE_SYSCALL, wp, NULL, NULL);
            } else {
              (void)raw_ptrace(PTRACE_SYSCALL, wp, NULL, NULL);
            }
            continue;
          }

          if (in_win) {
            (void)raw_ptrace(PTRACE_SYSCALL, wp, NULL, NULL);
            continue;
          }

          if (!te->in_syscall) {
            te->in_syscall = 1;
            te->saved_syscall_nr = nr;
            if (te->vmode == TCMD_VMODE_SYSCALL) {
              te->vstopped = 1;
              uint32_t dsig = (te->voptions & VP_O_TRACESYSGOOD) ? (uint32_t)(SIGTRAP | 0x80) : (uint32_t)SIGTRAP;
              tracer_emit_vstop(k, wp, dsig, 0u, 0u, 0ULL, NULL);
            } else {
              tracer_resume_in_mode(wp, te->vmode, 0ULL);
            }
          } else {
            if (proc_has_pending_sigsys(wp)) {
              te->awaiting_sigsys = 1;
              (void)raw_ptrace(PTRACE_SYSCALL, wp, NULL, NULL);
            } else {
              te->in_syscall = 0;
              if (te->vmode == TCMD_VMODE_SYSCALL) {
                te->vstopped = 1;
                uint32_t dsig = (te->voptions & VP_O_TRACESYSGOOD) ? (uint32_t)(SIGTRAP | 0x80) : (uint32_t)SIGTRAP;
                tracer_emit_vstop(k, wp, dsig, 0u, 0u, 0ULL, NULL);
              } else {
                tracer_resume_in_mode(wp, te->vmode, 0ULL);
              }
            }
          }
          continue;
        }

        if (ev == 0 && sig == SIGSYS) {
          siginfo_t si;
          memset(&si, 0, sizeof(si));
          (void)raw_ptrace(PTRACE_GETSIGINFO, wp, NULL, &si);
          if (si.si_code == 1 /* SYS_SECCOMP */ && ayana_is_runtime_tag((uint32_t)si.si_errno)) {
            te->awaiting_sigsys = 0;
            te->in_trapped_emul = 1;
            te->in_rt_sigreturn = 0;
            (void)raw_ptrace(PTRACE_SYSCALL, wp, NULL, (void *)(uintptr_t)SIGSYS);
            continue;
          }
          te->awaiting_sigsys = 0;
          te->in_syscall = 0;
          te->vstopped = 1;
          tracer_emit_vstop(k, wp, SIGSYS, 0u, 0u, 0ULL, &si);
          continue;
        }

        if (ev == 0) {
          if (te->inject_sig > 0 && sig == te->inject_sig) {
            te->inject_sig = 0;
            tracer_resume_in_mode(wp, te->vmode, (uint64_t)sig);
            continue;
          }
          if (te->in_trapped_emul && sig == SIGSEGV) {
            uint64_t pc = 0ULL;
            if (tracer_read_pc_and_nr(wp, &pc, NULL) &&
                pc >= AYANA_WINDOW_BASE_64 && pc < AYANA_WINDOW_END_64) {
              (void)raw_ptrace(PTRACE_SYSCALL, wp, NULL, (void *)(uintptr_t)SIGSEGV);
              continue;
            }
          }
          /* When single-stepping over a trapped syscall, x86_64/arm64 may deliver SIGTRAP
           * right as SIGSYS is queued on syscall exit: suppress that pre-SIGSYS trap so the
           * whole trapped emulation runs as one single step! */
          if (te->vmode == TCMD_VMODE_SINGLESTEP && sig == SIGTRAP && proc_has_pending_sigsys(wp)) {
            (void)raw_ptrace(PTRACE_SYSCALL, wp, NULL, NULL);
            continue;
          }
          siginfo_t si;
          memset(&si, 0, sizeof(si));
          int has_si = (raw_ptrace(PTRACE_GETSIGINFO, wp, NULL, &si) == 0) ? 1 : 0;
          te->vstopped = 1;
          tracer_emit_vstop(k, wp, (uint32_t)sig, 0u, 0u, 0ULL, has_si ? &si : NULL);
          continue;
        }

        if (ev == 4 /* PTRACE_EVENT_EXEC */) {
          /* execve replaces the entire image (no rt_sigreturn follows!). Clear all
           * in-flight trapped-syscall state so the new image is traced cleanly. */
          te->in_trapped_emul = 0;
          te->in_rt_sigreturn = 0;
          te->in_syscall = 0;
          te->awaiting_sigsys = 0;
          te->synthesized_exit = 0;
          if ((te->voptions & VP_O_TRACEEXEC) != 0u) {
            unsigned long emsg = 0UL;
            (void)raw_ptrace(PTRACE_GETEVENTMSG, wp, NULL, &emsg);
            te->vstopped = 1;
            tracer_emit_vstop(k, wp, SIGTRAP, 4u, 0u, (uint64_t)emsg, NULL);
          } else if (!te->vseized) {
            /* Legacy PTRACE_TRACEME/PTRACE_ATTACH delivers SIGTRAP on execve. */
            te->vstopped = 1;
            tracer_emit_vstop(k, wp, SIGTRAP, 0u, 0u, 0ULL, NULL);
          } else {
            tracer_resume_in_mode(wp, te->vmode, 0ULL);
          }
          continue;
        }
        int want_ev = 0;
        if (ev == 1 && (te->voptions & VP_O_TRACEFORK)) want_ev = 1;
        else if (ev == 2 && (te->voptions & VP_O_TRACEVFORK)) want_ev = 1;
        else if (ev == 3 && (te->voptions & VP_O_TRACECLONE)) want_ev = 1;
        if (want_ev) {
          unsigned long emsg = 0UL;
          (void)raw_ptrace(PTRACE_GETEVENTMSG, wp, NULL, &emsg);
          te->vstopped = 1;
          tracer_emit_vstop(k, wp, SIGTRAP, (uint32_t)ev, 0u, (uint64_t)emsg, NULL);
        } else {
          tracer_resume_in_mode(wp, te->vmode, 0ULL);
        }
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
          raw_ptrace(PTRACE_CONT, wp, NULL, NULL);
        } else if (ev != 0) {
          raw_ptrace(PTRACE_CONT, wp, NULL, NULL);
        } else {
          raw_ptrace(PTRACE_CONT, wp, NULL, (void *)(uintptr_t)(sig == SIGTRAP ? 0 : sig));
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
      struct pollfd pfd = { cmd_fd, POLLIN, 0 };
      poll(&pfd, 1, 2);
    }
  }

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
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < k->procs_cap && cnt < new_cap; i++) {
      if (!k->procs[i].in_use) continue;
      struct ayana_sh_proc *c = &cells[cnt++];
      memset(c, 0, sizeof(*c));
      c->pid_real = k->procs[i].pid_real;
      c->pid_virt = k->procs[i].pid_virt;
      c->ppid_virt = k->procs[i].ppid_virt;
      c->pgid_virt = k->procs[i].pgid_virt;
      c->sid_virt = k->procs[i].sid_virt;
      c->uid = k->procs[i].uid;
      c->gid = k->procs[i].gid;
      c->flags = k->procs[i].flags;
      c->ns_pid = k->procs[i].ns_pid;
      c->ns_mnt = 1u; c->ns_user = 1u; c->ns_uts = 1u; c->ns_ipc = 1u; c->ns_net = 1u;
    }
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
      c->kind = AYANA_VFD_KIND_GENERATED;
      c->owner_pid = k->vfds[i].owner_vpid;
      c->flags = k->vfds[i].open_flags;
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
    c->gid = k->procs[i].gid;
    c->flags = k->procs[i].flags;
    c->ns_pid = k->procs[i].ns_pid;
    c->ns_mnt = 1u;
    c->ns_user = 1u;
    c->ns_uts = 1u;
    c->ns_ipc = 1u;
    c->ns_net = 1u;
  }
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
    c->kind = AYANA_VFD_KIND_GENERATED;
    c->owner_pid = k->vfds[i].owner_vpid;
    c->flags = k->vfds[i].open_flags;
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

static void remove_ports_for_pid(struct keeper_ctx *k, uint32_t owner_pid) {
  if (owner_pid == 0u) return;
  int removed = 0;
  for (uint32_t i = 0; i < k->ports_cap; i++) {
    if (k->ports[i].in_use &&
        (k->ports[i].row.flags & AYANA_PORT_F_SYSTEM) == 0u &&
        k->ports[i].row.owner_pid == owner_pid) {
      k->ports[i].in_use = 0;
      removed = 1;
    }
  }
  if (removed) publish_ports_table(k);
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
  int removed = 0;
  for (uint32_t i = 0; i < k->unix_cap; i++) {
    if (k->unix_socks[i].in_use && k->unix_socks[i].row.owner_pid == owner_pid) {
      k->unix_socks[i].in_use = 0;
      removed = 1;
    }
  }
  if (removed) publish_unix_table(k);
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
    if (depth == 0 && (strcmp(de->d_name, ".ayana") == 0 ||
                       strcmp(de->d_name, "proc") == 0 ||
                       strcmp(de->d_name, "sys") == 0 ||
                       strcmp(de->d_name, "dev") == 0)) {
      continue;
    }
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
struct ayana_cache_file_hdr {
  uint32_t magic;      /* "AYCC" 0x41594343 */
  uint32_t version;    /* 1 */
  uint64_t dev;
  uint64_t ino;
  uint64_t size;
  uint64_t ctime_sec;
  uint32_t site_count;
  uint32_t pad;
};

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

static void publish_default_mounts(struct keeper_ctx *k) {
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)k->sh_rw;
  uint32_t drf = 0u;
  struct ayana_sh_mount *cells = (struct ayana_sh_mount *)ayana_shstate_writer_begin_draft(
      k->sh_rw, k->sh_size, AYANA_TBL_MOUNTS, &drf);
  if (!cells) return;
  memset(cells, 0, 2u * sizeof(*cells));
  cells[0].ns_mnt = 1u; cells[0].kind = 1u;
  snprintf(cells[0].vprefix, sizeof(cells[0].vprefix), "/");
  snprintf(cells[0].real_path, sizeof(cells[0].real_path), "ayana-rootfs");
  cells[1].ns_mnt = 1u; cells[1].kind = 3u;
  snprintf(cells[1].vprefix, sizeof(cells[1].vprefix), "/proc");
  snprintf(cells[1].real_path, sizeof(cells[1].real_path), "proc");
  ayana_shstate_writer_commit_draft(hdr, AYANA_TBL_MOUNTS, drf, 2u);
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
    if (k->vptrace[i].active && k->vptrace[i].tracee_vpid == tracee_vpid) {
      return &k->vptrace[i];
    }
  }
  return NULL;
}

static struct vptrace_entry *vptrace_find_by_tracee_rpid(struct keeper_ctx *k, uint32_t tracee_rpid) {
  if (!k || !k->vptrace || tracee_rpid == 0u) return NULL;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    if (k->vptrace[i].active && k->vptrace[i].tracee_rpid == tracee_rpid) {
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

static void keeper_drain_vtrace_events(struct keeper_ctx *k) {
  if (!k || k->vev_pipe[0] < 0) return;
  struct vtrace_stop_msg msg;
  while (read(k->vev_pipe[0], &msg, sizeof(msg)) == (ssize_t)sizeof(msg)) {
    struct vptrace_entry *vp = vptrace_find_by_tracee_rpid(k, msg.pid_real);
    if (!vp) continue;
    if (msg.is_exit) {
      uint32_t tv = vp->tracee_vpid;
      vp->active = 0;
      vptrace_set_proc_traced_flag(k, tv, 0);
      continue;
    }
    vp->state = VPTRACE_STATE_STOPPED;
    vp->real_vstopped = 1u;
    vp->stop_sig = msg.stop_sig;
    vp->stop_event = msg.stop_event;
    vp->event_msg = msg.event_msg;
    vp->stop_delivered = 0u;
    if (msg.has_siginfo) {
      memcpy(vp->siginfo, msg.siginfo, sizeof(vp->siginfo));
      vp->has_siginfo = 1;
    } else {
      memset(vp->siginfo, 0, sizeof(vp->siginfo));
      int32_t s = (int32_t)(msg.stop_sig & 0x7fu);
      memcpy(vp->siginfo, &s, 4u);
      vp->has_siginfo = 1;
    }
  }
}

static void vptrace_on_proc_death(struct keeper_ctx *k, uint32_t dead_rpid, uint32_t dead_vpid) {
  if (!k || !k->vptrace) return;
  keeper_drain_vtrace_events(k);
  int changed = 0;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    struct vptrace_entry *vp = &k->vptrace[i];
    if (!vp->active) continue;
    if ((dead_rpid != 0u && vp->tracee_rpid == dead_rpid) ||
        (dead_vpid != 0u && vp->tracee_vpid == dead_vpid)) {
      if (vp->real_seized) {
        (void)keeper_tracer_rpc(k, TCMD_VDETACH, vp->tracee_rpid, 0u, 0ULL, 0ULL);
      }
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
    if (!tps) return -ESRCH;
    if (vptrace_find_by_tracee(k, target_vpid) != NULL) return -EPERM;
    if (!has_cap_ptrace && caller_ps && caller_ps->uid != tps->uid) return -EPERM;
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
      vp->state = VPTRACE_STATE_STOPPED;
      vp->stop_sig = SIGSTOP;
      vp->stop_event = 0u;
      vp->stop_delivered = 0u;
      int32_t s_sig = SIGSTOP;
      memcpy(vp->siginfo + 0u, &s_sig, 4u);
      vp->has_siginfo = 1;
      vp->real_vstopped = 1u;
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
      int rrc = keeper_tracer_rpc(k, TCMD_VRESUME, vp->tracee_rpid, TCMD_VMODE_INTERRUPT, 0ULL, 0ULL);
      if (rrc < 0) return rrc;
      vp->real_vstopped = 1u;
    } else if (!vp->stopped_by_signal && vptrace_kill_tracee(vp, SIGSTOP) == 0) {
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
  if (op == VP_GETSIGINFO) {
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

static int vptrace_handle_wait(struct keeper_ctx *k, const struct ayana_keeper_req *req,
                               struct ayana_keeper_rep *rep) {
  keeper_drain_vtrace_events(k);
  int32_t pid_arg = (int32_t)(int64_t)req->arg0;
  uint32_t opts = (uint32_t)req->arg1;
  uint32_t caller_vpid = req->pid_virt;
  if (caller_vpid == 0u && req->pid_real != 0u) {
    struct keeper_proc_slot *ps = find_proc_by_rpid(k, req->pid_real);
    if (ps) caller_vpid = ps->pid_virt;
  }
  if (!k->vptrace || caller_vpid == 0u) return -ECHILD;

  int has_match = 0;
  for (uint32_t i = 0u; i < k->vptrace_cap; i++) {
    struct vptrace_entry *vp = &k->vptrace[i];
    if (!vp->active || vp->tracer_vpid != caller_vpid) continue;
    if (pid_arg > 0 && vp->tracee_vpid != (uint32_t)pid_arg) continue;
    has_match = 1;
    int want_stop = ((req->flags & 1u) == 0u || (opts & 2u /* WSTOPPED */) != 0u) ? 1 : 0;
    if (want_stop && vp->state == VPTRACE_STATE_STOPPED && !vp->stop_delivered) {
      uint32_t wstatus = ((vp->stop_event & 0xffu) << 16) |
                         ((vp->stop_sig & 0xffu) << 8) | 0x7fu;
      if ((opts & 0x01000000u /* WNOWAIT */) == 0u) {
        vp->stop_delivered = 1u;
      }
      rep->val0 = (uint64_t)wstatus;
      rep->val1 = (uint64_t)vp->tracee_vpid;
      return 0;
    }
  }
  if (!has_match) return -ECHILD;
  rep->val0 = 0ULL;
  rep->val1 = 0ULL;
  return 0;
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

static int vpid_in_use(const struct keeper_ctx *k, uint32_t vpid, uint32_t ns_pid) {
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && (k->procs[i].flags & AYANA_SHPROC_F_ALIVE) != 0u &&
        k->procs[i].ns_pid == ns_pid && k->procs[i].pid_virt == vpid) {
      return 1;
    }
  }
  return 0;
}

static uint32_t alloc_unique_vpid(const struct keeper_ctx *k, uint32_t want, uint32_t ns_pid) {
  if (want != 0u && !vpid_in_use(k, want, ns_pid)) return want;
  for (uint32_t cand = 2u; cand < 65536u; cand++) {
    if (!vpid_in_use(k, cand, ns_pid)) return cand;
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
      k->procs[i].reserved = 0;
      k->procs[i].reserver_cfd = -1;
      k->procs[i].reserve_tok = 0ULL;
    }
  }
}

static int register_or_update_proc_ex(struct keeper_ctx *k, uint32_t pid_real, uint32_t pid_virt_req,
                                      uint32_t ppid_virt, uint32_t uid, uint32_t gid,
                                      uint64_t reserve_tok) {
  int slot = -1;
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
    uint32_t vpid = alloc_unique_vpid(k, pid_virt_req ? pid_virt_req : pid_real, 1u);
    memset(ps, 0, sizeof(*ps));
    ps->in_use = 1;
    ps->reserver_cfd = -1;
    ps->pidfd = -1;
    ps->pid_real = pid_real;
    ps->pid_virt = vpid;
    ps->ppid_virt = ppid_virt;
    ps->pgid_virt = vpid;
    ps->sid_virt = vpid;
    ps->uid = uid;
    ps->gid = gid;
    ps->ns_pid = 1u;
    ps->flags = AYANA_SHPROC_F_ALIVE | ((ps->pid_virt != ps->pid_real) ? AYANA_SHPROC_F_TRANSLATED : 0u);

    long pfd = syscall(__NR_pidfd_open, (int)pid_real, 0);
    if (pfd >= 0) {
      fcntl((int)pfd, F_SETFD, FD_CLOEXEC);
      ps->pidfd = (int)pfd;
      struct epoll_event ev;
      ev.events = EPOLLIN;
      ev.data.u64 = ep_tag(EP_KIND_PIDFD, (uint32_t)slot);
      epoll_ctl(k->ep_fd, EPOLL_CTL_ADD, ps->pidfd, &ev);
    }
  } else {
    ps->flags |= AYANA_SHPROC_F_ALIVE;
    ps->flags &= ~(AYANA_SHPROC_F_ZOMBIE | AYANA_SHPROC_F_CLEANED);
  }
  publish_procs_table(k);
  return slot;
}

static int register_or_update_proc(struct keeper_ctx *k, uint32_t pid_real, uint32_t pid_virt_req,
                                   uint32_t ppid_virt, uint32_t uid, uint32_t gid) {
  return register_or_update_proc_ex(k, pid_real, pid_virt_req, ppid_virt, uid, gid, 0ULL);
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

static int snap_prev_lookup(const struct keeper_ctx *k, uint32_t pid_virt,
                            uint64_t vaddr, uint64_t hash64) {
  if (!k || !k->snap_prev_hashes || k->snap_prev_count == 0u) return 0;
  for (uint32_t i = 0u; i < k->snap_prev_count; i++) {
    if (k->snap_prev_hashes[i].pid_virt == pid_virt &&
        k->snap_prev_hashes[i].vaddr == vaddr) {
      return (k->snap_prev_hashes[i].hash64 == hash64) ? 1 : 0;
    }
  }
  return 0;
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

static int snap_read_remote_page(pid_t rpid, uint64_t vaddr, void *buf, uint32_t page_size) {
  struct iovec local = { buf, page_size };
  struct iovec remote = { (void *)(uintptr_t)vaddr, page_size };
  ssize_t n = process_vm_readv(rpid, &local, 1, &remote, 1, 0);
  if (n == (ssize_t)page_size) return 0;
  char memp[64];
  snprintf(memp, sizeof(memp), "/proc/%d/mem", (int)rpid);
  int mfd = open(memp, O_RDONLY | O_CLOEXEC);
  if (mfd < 0) return -errno;
  ssize_t pr = pread(mfd, buf, page_size, (off_t)vaddr);
  int err = (pr == (ssize_t)page_size) ? 0 : (pr < 0 ? -errno : -EIO);
  close(mfd);
  return err;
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

static const char *proc_state_label(char st) {
  switch (st) {
    case 'R': return "R (running)";
    case 'S': return "S (sleeping)";
    case 'D': return "D (disk sleep)";
    case 'T': return "T (stopped)";
    case 't': return "t (tracing stop)";
    case 'Z': return "Z (zombie)";
    case 'X': return "X (dead)";
    case 'I': return "I (idle)";
    default:  return "? (unknown)";
  }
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
  uint8_t *pbuf = (uint8_t *)malloc(ps);
  uint8_t *cbuf = (uint8_t *)malloc(ps);
  if (!pbuf || !cbuf) {
    free(pbuf); free(cbuf); close(fd);
    return -ENOMEM;
  }

  uint64_t ver_pages = 0ULL;
  uint64_t ver_bytes = 0ULL;
  for (uint32_t pi = 0u; pi < h.proc_count; pi++) {
    struct ayana_snap_proc_hdr ph;
    rc = snap_read_exact_fd(fd, &ph, sizeof(ph));
    if (rc < 0) break;
    for (uint32_t vi = 0u; vi < ph.vma_count; vi++) {
      struct ayana_snap_vma vma;
      rc = snap_read_exact_fd(fd, &vma, sizeof(vma));
      if (rc < 0) break;
      if (ayana_snap_is_excluded_vma(vma.start, vma.end,
                                     AYANA_WINDOW_BASE_64, AYANA_WINDOW_SIZE_64)) {
        rc = -EIO;
        break;
      }
    }
    if (rc < 0) break;
    for (uint32_t fi = 0u; fi < ph.fd_count; fi++) {
      struct ayana_snap_fd sfd;
      rc = snap_read_exact_fd(fd, &sfd, sizeof(sfd));
      if (rc < 0) break;
    }
    if (rc < 0) break;
    for (uint32_t pg = 0u; pg < ph.page_count; pg++) {
      struct ayana_snap_page_desc pd;
      rc = snap_read_exact_fd(fd, &pd, sizeof(pd));
      if (rc < 0) break;
      if ((pd.vaddr & ((uint64_t)ps - 1ULL)) != 0ULL ||
          ayana_snap_is_excluded_vma(pd.vaddr, pd.vaddr + (uint64_t)ps,
                                     AYANA_WINDOW_BASE_64, AYANA_WINDOW_SIZE_64)) {
        rc = -EIO;
        break;
      }
      if (pd.kind == AYANA_PAGE_ZERO) {
        if (pd.stored_len != 0u || pd.hash64 != 0ULL) { rc = -EIO; break; }
      } else if (pd.kind == AYANA_PAGE_SAME_AS_PARENT) {
        if (pd.stored_len != 0u) { rc = -EIO; break; }
      } else if (pd.kind == AYANA_PAGE_RAW) {
        if (pd.stored_len != ps) { rc = -EIO; break; }
        rc = snap_read_exact_fd(fd, pbuf, ps);
        if (rc < 0) break;
        if (ayana_snap_page_hash64(pbuf, ps) != pd.hash64) { rc = -EIO; break; }
        ver_bytes += ps;
      } else if (pd.kind == AYANA_PAGE_RLE) {
        if (pd.stored_len == 0u || pd.stored_len > ps) { rc = -EIO; break; }
        rc = snap_read_exact_fd(fd, cbuf, pd.stored_len);
        if (rc < 0) break;
        if (ayana_snap_rle_decompress(cbuf, pd.stored_len, pbuf, ps) != ps) { rc = -EIO; break; }
        if (ayana_snap_page_hash64(pbuf, ps) != pd.hash64) { rc = -EIO; break; }
        ver_bytes += ps;
      } else {
        rc = -EIO;
        break;
      }
      ver_pages++;
    }
    if (rc < 0) break;
  }

  free(pbuf);
  free(cbuf);
  close(fd);
  if (rc < 0) return rc;
  if (ver_pages != h.total_pages) return -EIO;

  return snprintf(out, out_cap,
                  "ok=1 gen=%u kind=%s consistent=%s parent=%u procs=%u pages=%llu changed=%llu zero=%llu same=%llu verified_bytes=%llu\n",
                  h.generation,
                  (h.flags & AYANA_SNAP_F_INCREMENTAL) ? "inc" : "full",
                  (h.flags & AYANA_SNAP_F_CONSISTENT) ? "yes" : "no",
                  h.parent_gen, h.proc_count,
                  (unsigned long long)ver_pages,
                  (unsigned long long)h.changed_pages,
                  (unsigned long long)h.zero_pages,
                  (unsigned long long)h.same_pages,
                  (unsigned long long)ver_bytes);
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

static int keeper_save_paused_pids(struct keeper_ctx *k, const pid_t *pids,
                                   const uint64_t *starttimes, uint32_t n) {
  if (!k || k->root_real[0] == '\0' || !pids || !starttimes || n == 0u) return 0;
  char pfile[1280], tfile[1344];
  int fn = snprintf(pfile, sizeof(pfile), "%s/.ayana/snapshots/.paused_pids", k->root_real);
  if (fn <= 0 || (size_t)fn >= sizeof(pfile)) return -ENAMETOOLONG;
  int tn = snprintf(tfile, sizeof(tfile), "%s.tmp.%d", pfile, (int)getpid());
  if (tn <= 0 || (size_t)tn >= sizeof(tfile)) return -ENAMETOOLONG;
  size_t cap = (size_t)n * 40u + 64u;
  char *buf = (char *)malloc(cap);
  if (!buf) return -ENOMEM;
  size_t pos = 0u;
  for (uint32_t i = 0u; i < n; i++) {
    int w = snprintf(buf + pos, cap - pos, "%d %llu\n",
                     (int)pids[i], (unsigned long long)starttimes[i]);
    if (w <= 0 || (size_t)w >= cap - pos) {
      free(buf);
      return -E2BIG;
    }
    pos += (size_t)w;
  }
  int fd = open(tfile, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) {
    int err = -errno;
    free(buf);
    return err;
  }
  int wrc = (pos == 0u) ? 0 : snap_write_exact(fd, buf, pos);
  free(buf);
  if (wrc == 0) (void)fsync(fd);
  close(fd);
  if (wrc < 0) { unlink(tfile); return wrc; }
  if (rename(tfile, pfile) != 0) {
    int err = -errno;
    unlink(tfile);
    return err;
  }
  return 0;
}

static void keeper_clear_paused_pids(struct keeper_ctx *k) {
  if (!k || k->root_real[0] == '\0') return;
  char pfile[1280];
  int fn = snprintf(pfile, sizeof(pfile), "%s/.ayana/snapshots/.paused_pids", k->root_real);
  if (fn > 0 && (size_t)fn < sizeof(pfile)) (void)unlink(pfile);
}

static void keeper_recover_paused_pids(struct keeper_ctx *k) {
  if (!k || k->root_real[0] == '\0') return;
  char pfile[1280];
  int fn = snprintf(pfile, sizeof(pfile), "%s/.ayana/snapshots/.paused_pids", k->root_real);
  if (fn <= 0 || (size_t)fn >= sizeof(pfile)) return;
  int fd = open(pfile, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) {
    close(fd);
    (void)unlink(pfile);
    return;
  }
  size_t sz = (size_t)st.st_size;
  char *buf = (char *)malloc(sz + 1u);
  if (!buf) {
    close(fd);
    return;
  }
  size_t got = 0u;
  while (got < sz) {
    ssize_t nr = read(fd, buf + got, sz - got);
    if (nr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (nr == 0) break;
    got += (size_t)nr;
  }
  close(fd);
  (void)unlink(pfile);
  if (got == 0u) { free(buf); return; }
  buf[got] = '\0';
  uint32_t resumed = 0u;
  const char *p = buf;
  while (*p) {
    const char *eol = strchr(p, '\n');
    long pid_v = 0L;
    unsigned long long saved_st = 0ULL;
    if (sscanf(p, "%ld %llu", &pid_v, &saved_st) == 2 &&
        pid_v > 1L && pid_v < 4194304L && (pid_t)pid_v != getpid()) {
      char stc = '\0';
      uint64_t cur_st = 0ULL;
      if (proc_read_stat_info((pid_t)pid_v, &stc, &cur_st) &&
          (stc == 'T' || stc == 't') && cur_st == (uint64_t)saved_st) {
        if (kill((pid_t)pid_v, SIGCONT) == 0) resumed++;
      }
    }
    if (!eol) break;
    p = eol + 1;
  }
  free(buf);
  if (resumed > 0u) {
    k->recovered_paused_pids += resumed;
    fprintf(stderr, "ayana-keeper: recovered %u SIGSTOP-paused process(es) from prior crash\n", resumed);
  }
}

static int keeper_snapshot_save(struct keeper_ctx *k, int incremental,
                                uint32_t caller_rpid,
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
  if (statvfs(sdir, &svfs) == 0) {
    uint64_t avail = (uint64_t)svfs.f_bavail * (uint64_t)svfs.f_frsize;
    if (avail < AYANA_SNAP_MIN_FREE_BYTES) return -ENOSPC;
  }

  uint32_t existing_latest = 0u;
  (void)ctl_count_snapshots(k, &existing_latest, NULL);
  if (k->next_snap_gen <= existing_latest) k->next_snap_gen = existing_latest + 1u;
  if (k->next_snap_gen == 0u) k->next_snap_gen = 1u;
  uint32_t gen = k->next_snap_gen;

  int use_inc = (incremental && k->snap_prev_gen != 0u && k->snap_prev_count > 0u) ? 1 : 0;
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
  hdr.parent_gen = use_inc ? k->snap_prev_gen : 0u;
  hdr.flags = use_inc ? AYANA_SNAP_F_INCREMENTAL : 0u;
  hdr.page_size = page_size;
  hdr.container_id = k->container_id;
  hdr.timestamp_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;

  /* Write placeholder header; finalized via pwrite() after payload completes. */
  int wrc = snap_write_exact(fd, &hdr, sizeof(hdr));
  if (wrc < 0) { close(fd); unlink(tmp_p); return wrc; }

  uint8_t *pbuf = (uint8_t *)malloc(page_size);
  uint8_t *cbuf = (uint8_t *)malloc(page_size);
  uint32_t new_cap = 2048u;
  struct snap_page_hash_entry *new_hashes =
      (struct snap_page_hash_entry *)malloc((size_t)new_cap * sizeof(*new_hashes));
  uint32_t new_cnt = 0u;
  if (!pbuf || !cbuf || !new_hashes) {
    free(pbuf); free(cbuf); free(new_hashes);
    close(fd); unlink(tmp_p);
    return -ENOMEM;
  }

  /* Quiesce other alive container processes via SIGSTOP so memory, maps, and fds
   * reflect a consistent point in time (resumed unconditionally via SIGCONT below). */
  pid_t *paused_pids = (pid_t *)malloc((size_t)(k->procs_cap ? k->procs_cap : 1u) * sizeof(pid_t));
  uint32_t paused_n = 0u;
  int all_quiesced = (paused_pids != NULL) ? 1 : 0;
  pid_t self_pid = getpid();
  if (paused_pids) {
    size_t ccap = (size_t)(k->procs_cap ? k->procs_cap : 1u);
    pid_t *cand_pids = (pid_t *)malloc(ccap * sizeof(pid_t));
    uint64_t *cand_st = (uint64_t *)malloc(ccap * sizeof(uint64_t));
    uint32_t cand_n = 0u;
    if (!cand_pids || !cand_st) {
      free(cand_pids); free(cand_st); free(paused_pids);
      free(pbuf); free(cbuf); free(new_hashes);
      close(fd); unlink(tmp_p);
      return -ENOMEM;
    }
    for (uint32_t pi = 0u; pi < k->procs_cap; pi++) {
      if (!k->procs[pi].in_use || (k->procs[pi].flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
      pid_t rpid = (pid_t)k->procs[pi].pid_real;
      if (rpid <= 0 || rpid == self_pid || kill(rpid, 0) != 0) continue;
      if ((uint32_t)rpid == caller_rpid) {
        uint32_t tc = proc_read_thread_count(rpid);
        if (tc > 1u) all_quiesced = 0;
        continue;
      }
      char st = '\0';
      uint64_t st_time = 0ULL;
      if (!proc_read_stat_info(rpid, &st, &st_time)) continue;
      if (st == 'T' || st == 't') continue;
      cand_pids[cand_n] = rpid;
      cand_st[cand_n] = st_time;
      cand_n++;
    }
    if (cand_n > 0u) {
      /* Persist recovery list (pid + starttime) BEFORE SIGSTOP; abort save if write fails. */
      int prc = keeper_save_paused_pids(k, cand_pids, cand_st, cand_n);
      if (prc < 0) {
        free(cand_pids); free(cand_st); free(paused_pids);
        free(pbuf); free(cbuf); free(new_hashes);
        close(fd); unlink(tmp_p);
        return prc;
      }
      for (uint32_t i = 0u; i < cand_n; i++) {
        if (kill(cand_pids[i], SIGSTOP) == 0) {
          paused_pids[paused_n++] = cand_pids[i];
        } else {
          all_quiesced = 0;
        }
      }
    }
    free(cand_pids);
    free(cand_st);
    for (uint32_t i = 0u; i < paused_n; i++) {
      int stopped = 0;
      for (int tries = 0; tries < 50; tries++) {
        char st = proc_read_state_char(paused_pids[i]);
        if (st == 'T' || st == 't' || st == 'Z' || st == '\0') { stopped = 1; break; }
        usleep(1000);
      }
      if (!stopped) all_quiesced = 0;
    }
  }
  if (all_quiesced) hdr.flags |= AYANA_SNAP_F_CONSISTENT;

  /* Cap total pages per snapshot to keep host/device save bounded & fast (64 MB max scan). */
  const uint64_t max_scan_pages = 16384ULL;
  uint64_t scanned_pages = 0ULL;
  const char *hn = k->sysctl_hostname[0] ? k->sysctl_hostname : "ayana";

  for (uint32_t pi = 0u; pi < k->procs_cap; pi++) {
    if (!k->procs[pi].in_use || (k->procs[pi].flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
    pid_t rpid = (pid_t)k->procs[pi].pid_real;
    if (rpid <= 0 || kill(rpid, 0) != 0) continue;

    char maps_p[64];
    snprintf(maps_p, sizeof(maps_p), "/proc/%d/maps", (int)rpid);
    FILE *mf = fopen(maps_p, "r");
    if (!mf) continue;

    struct ayana_snap_vma vmas[256];
    uint32_t vma_n = 0u;
    char line[512];
    while (vma_n < 256u && fgets(line, sizeof(line), mf) != NULL) {
      unsigned long long lo = 0ULL, hi = 0ULL, off = 0ULL;
      char perms[8] = {0};
      int path_off = 0;
      if (sscanf(line, "%llx-%llx %7s %llx %*x:%*x %*u %n", &lo, &hi, perms, &off, &path_off) < 4) {
        continue;
      }
      /* Save private writable readable mappings outside the runtime window (section 9). */
      if (perms[0] != 'r' || perms[1] != 'w' || perms[3] != 'p') continue;
      if (ayana_snap_is_excluded_vma((uint64_t)lo, (uint64_t)hi,
                                     AYANA_WINDOW_BASE_64, AYANA_WINDOW_SIZE_64)) {
        continue;
      }
      const char *mp = (path_off > 0 && line[path_off]) ? (line + path_off) : "";
      while (*mp == ' ' || *mp == '\t') mp++;
      if (strncmp(mp, "[vvar]", 6) == 0 || strncmp(mp, "[vdso]", 6) == 0 ||
          strncmp(mp, "[vsyscall]", 10) == 0) {
        continue;
      }
      struct ayana_snap_vma *v = &vmas[vma_n++];
      memset(v, 0, sizeof(*v));
      v->start = (uint64_t)lo;
      v->end = (uint64_t)hi;
      v->offset = (uint64_t)off;
      v->prot = ((perms[0] == 'r') ? 1u : 0u) | ((perms[1] == 'w') ? 2u : 0u) | ((perms[2] == 'x') ? 4u : 0u);
      v->flags = 0x02u; /* MAP_PRIVATE */
      size_t ml = strcspn(mp, "\r\n");
      if (ml >= sizeof(v->path)) ml = sizeof(v->path) - 1u;
      memcpy(v->path, mp, ml);
      v->path[ml] = '\0';
      v->page_count = (uint32_t)((v->end - v->start) / page_size);
    }
    fclose(mf);

    /* Collect open fds for this process (excluding high runtime-reserved descriptors). */
    struct ayana_snap_fd fds_arr[128];
    uint32_t fd_n = 0u;
    char fddir_p[64];
    snprintf(fddir_p, sizeof(fddir_p), "/proc/%d/fd", (int)rpid);
    DIR *fdd = opendir(fddir_p);
    if (fdd) {
      struct dirent *fde;
      while (fd_n < 128u && (fde = readdir(fdd)) != NULL) {
        if (fde->d_name[0] < '0' || fde->d_name[0] > '9') continue;
        int fnum = atoi(fde->d_name);
        if (fnum < 0 || fnum >= 61440) continue;
        char lp[96], targ[AYANA_SNAP_MAX_PATH];
        snprintf(lp, sizeof(lp), "/proc/%d/fd/%d", (int)rpid, fnum);
        ssize_t rl = readlink(lp, targ, sizeof(targ) - 1u);
        if (rl < 0) continue;
        targ[rl] = '\0';
        struct ayana_snap_fd *sf = &fds_arr[fd_n++];
        memset(sf, 0, sizeof(*sf));
        sf->fd = fnum;
        memcpy(sf->path, targ, (size_t)rl + 1u);
      }
      closedir(fdd);
    }

    struct ayana_snap_proc_hdr ph;
    memset(&ph, 0, sizeof(ph));
    ph.pid_virt = k->procs[pi].pid_virt;
    ph.pid_real = k->procs[pi].pid_real;
    ph.ppid_virt = k->procs[pi].ppid_virt;
    ph.pgid_virt = k->procs[pi].pgid_virt;
    ph.sid_virt = k->procs[pi].sid_virt;
    ph.uid = k->procs[pi].uid;
    ph.gid = k->procs[pi].gid;
    ph.flags = k->procs[pi].flags;
    ph.vma_count = vma_n;
    ph.fd_count = fd_n;
    snprintf(ph.uts_nodename, sizeof(ph.uts_nodename), "%.64s", hn);

    off_t ph_off = lseek(fd, 0, SEEK_CUR);
    wrc = snap_write_exact(fd, &ph, sizeof(ph));
    if (wrc < 0) break;
    if (vma_n > 0u) {
      wrc = snap_write_exact(fd, vmas, (size_t)vma_n * sizeof(vmas[0]));
      if (wrc < 0) break;
    }
    if (fd_n > 0u) {
      wrc = snap_write_exact(fd, fds_arr, (size_t)fd_n * sizeof(fds_arr[0]));
      if (wrc < 0) break;
    }

    uint32_t proc_pages = 0u;
    for (uint32_t vi = 0u; vi < vma_n && scanned_pages < max_scan_pages; vi++) {
      uint64_t va = vmas[vi].start;
      uint64_t ve = vmas[vi].end;
      for (; va + page_size <= ve && scanned_pages < max_scan_pages; va += page_size) {
        if (snap_read_remote_page(rpid, va, pbuf, page_size) != 0) continue;
        scanned_pages++;
        proc_pages++;
        hdr.total_pages++;
        hdr.raw_bytes += page_size;

        struct ayana_snap_page_desc pd;
        memset(&pd, 0, sizeof(pd));
        pd.vaddr = va;

        if (ayana_snap_page_is_zero(pbuf, page_size)) {
          pd.kind = AYANA_PAGE_ZERO;
          pd.hash64 = 0ULL;
          pd.stored_len = 0u;
          hdr.zero_pages++;
          wrc = snap_write_exact(fd, &pd, sizeof(pd));
          if (wrc < 0) break;
        } else {
          uint64_t h64 = ayana_snap_page_hash64(pbuf, page_size);
          pd.hash64 = h64;
          if (new_cnt >= new_cap && new_cap < 65536u) {
            uint32_t nc = new_cap * 2u;
            struct snap_page_hash_entry *nh =
                (struct snap_page_hash_entry *)realloc(new_hashes, (size_t)nc * sizeof(*nh));
            if (nh) { new_hashes = nh; new_cap = nc; }
          }
          if (new_cnt < new_cap) {
            new_hashes[new_cnt].pid_virt = ph.pid_virt;
            new_hashes[new_cnt].pad = 0u;
            new_hashes[new_cnt].vaddr = va;
            new_hashes[new_cnt].hash64 = h64;
            new_cnt++;
          }
          if (use_inc && snap_prev_lookup(k, ph.pid_virt, va, h64)) {
            pd.kind = AYANA_PAGE_SAME_AS_PARENT;
            pd.stored_len = 0u;
            hdr.same_pages++;
            wrc = snap_write_exact(fd, &pd, sizeof(pd));
            if (wrc < 0) break;
          } else {
            uint32_t clen = ayana_snap_rle_compress(pbuf, page_size, cbuf, page_size);
            if (clen > 0u && clen < page_size) {
              pd.kind = AYANA_PAGE_RLE;
              pd.stored_len = clen;
              hdr.changed_pages++;
              hdr.compressed_bytes += clen;
              wrc = snap_write_exact(fd, &pd, sizeof(pd));
              if (wrc == 0) wrc = snap_write_exact(fd, cbuf, clen);
            } else {
              pd.kind = AYANA_PAGE_RAW;
              pd.stored_len = page_size;
              hdr.changed_pages++;
              hdr.compressed_bytes += page_size;
              wrc = snap_write_exact(fd, &pd, sizeof(pd));
              if (wrc == 0) wrc = snap_write_exact(fd, pbuf, page_size);
            }
            if (wrc < 0) break;
          }
        }
      }
      if (wrc < 0) break;
    }
    if (wrc < 0) break;
    ph.page_count = proc_pages;
    if (ph_off >= 0 && pwrite(fd, &ph, sizeof(ph), ph_off) != (ssize_t)sizeof(ph)) {
      wrc = -EIO;
      break;
    }
    hdr.proc_count++;
  }

  if (paused_pids) {
    for (uint32_t i = 0u; i < paused_n; i++) {
      (void)kill(paused_pids[i], SIGCONT);
    }
    if (paused_n > 0u) keeper_clear_paused_pids(k);
    free(paused_pids);
  }
  free(pbuf);
  free(cbuf);
  if (wrc < 0) {
    free(new_hashes);
    close(fd);
    unlink(tmp_p);
    return wrc;
  }

  if (pwrite(fd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr)) {
    free(new_hashes);
    close(fd);
    unlink(tmp_p);
    return -EIO;
  }
  (void)fsync(fd);
  close(fd);
  if (rename(tmp_p, final_p) != 0) {
    int err = -errno;
    free(new_hashes);
    unlink(tmp_p);
    return err;
  }

  free(k->snap_prev_hashes);
  k->snap_prev_hashes = new_hashes;
  k->snap_prev_count = new_cnt;
  k->snap_prev_cap = new_cap;
  k->snap_prev_gen = gen;
  k->next_snap_gen = gen + 1u;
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
                                "gen=%u kind=%s consistent=%s parent=%u procs=%u pages=%llu changed=%llu zero=%llu same=%llu file_bytes=%llu\n",
                                h.generation,
                                (h.flags & AYANA_SNAP_F_INCREMENTAL) ? "inc" : "full",
                                (h.flags & AYANA_SNAP_F_CONSISTENT) ? "yes" : "no",
                                h.parent_gen, h.proc_count,
                                (unsigned long long)h.total_pages,
                                (unsigned long long)h.changed_pages,
                                (unsigned long long)h.zero_pages,
                                (unsigned long long)h.same_pages,
                                (unsigned long long)st.st_size);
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
    int dfd = open(sdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) return 0;
    DIR *d = fdopendir(dfd);
    if (!d) { close(dfd); return 0; }
    uint32_t cnt = 0u;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      const char *nm = de->d_name;
      size_t nl = strlen(nm);
      if (strncmp(nm, "snap_", 5u) != 0 || nl < 11u || strcmp(nm + nl - 5u, ".aysn") != 0) continue;
      if (unlinkat(dfd, nm, 0) == 0) cnt++;
    }
    closedir(d);
    free(k->snap_prev_hashes);
    k->snap_prev_hashes = NULL;
    k->snap_prev_count = 0u;
    k->snap_prev_cap = 0u;
    k->snap_prev_gen = 0u;
    if (out_deleted) *out_deleted = cnt;
    return 0;
  }
  char *endp = NULL;
  unsigned long g = strtoul(arg, &endp, 10);
  if (endp == arg || *endp != '\0' || g == 0UL || g > 0xffffffffUL) return -EINVAL;
  char fp[1280];
  snprintf(fp, sizeof(fp), "%s/snap_%lu.aysn", sdir, g);
  if (unlink(fp) != 0) return -errno;
  if ((uint32_t)g == k->snap_prev_gen) {
    free(k->snap_prev_hashes);
    k->snap_prev_hashes = NULL;
    k->snap_prev_count = 0u;
    k->snap_prev_cap = 0u;
    k->snap_prev_gen = 0u;
  }
  if (out_deleted) *out_deleted = 1u;
  return 0;
}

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
  const char *hn = k->sysctl_hostname[0] ? k->sysctl_hostname : "ayana";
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
                  "recovered_paused=%u\n"
                  "recovered_boundary=%u\n",
                  (int)getpid(), up, hn,
                  alive, k->procs_cap,
                  vfds_used, k->vfds_cap,
                  ports_used, k->ports_cap,
                  unix_used, k->unix_cap,
                  (unsigned long long)k->sh_size,
                  c_files, (unsigned long long)c_bytes,
                  s_cnt, s_latest, (unsigned long long)s_bytes, k->recovered_paused_pids, k->recovered_boundary_pids);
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
  } else if (strcmp(p, "snapshot save") == 0 || strcmp(p, "snapshot save full") == 0 ||
             strcmp(p, "snapshot save inc") == 0) {
    int inc = (strcmp(p, "snapshot save inc") == 0) ? 1 : 0;
    struct ayana_snap_header sh;
    int sr = keeper_snapshot_save(k, inc, caller_rpid, &sh);
    if (sr < 0) return sr;
    n = snprintf(vs->content, sizeof(vs->content),
                 "gen=%u kind=%s consistent=%s parent=%u procs=%u pages=%llu changed=%llu zero=%llu same=%llu raw_bytes=%llu compressed_bytes=%llu\n",
                 sh.generation, (sh.flags & AYANA_SNAP_F_INCREMENTAL) ? "inc" : "full",
                 (sh.flags & AYANA_SNAP_F_CONSISTENT) ? "yes" : "no",
                 sh.parent_gen, sh.proc_count,
                 (unsigned long long)sh.total_pages, (unsigned long long)sh.changed_pages,
                 (unsigned long long)sh.zero_pages, (unsigned long long)sh.same_pages,
                 (unsigned long long)sh.raw_bytes, (unsigned long long)sh.compressed_bytes);
  } else if (strcmp(p, "snapshot list") == 0) {
    n = keeper_snapshot_list_fmt(k, vs->content, sizeof(vs->content));
  } else if (strncmp(p, "snapshot verify ", 16u) == 0) {
    const char *arg = p + 16;
    while (*arg == ' ' || *arg == '\t') arg++;
    n = keeper_snapshot_verify(k, arg, vs->content, sizeof(vs->content));
    if (n < 0) return n;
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

static void publish_ns_table(struct keeper_ctx *k) {
  if (!k || !k->sh_rw) return;
  uint32_t draft_idx = 0u;
  struct ayana_sh_ns *dst = (struct ayana_sh_ns *)ayana_shstate_writer_begin_draft(
      k->sh_rw, k->sh_size, AYANA_TBL_NAMESPACES, &draft_idx);
  if (!dst) return;
  memset(&dst[0], 0, sizeof(dst[0]));
  dst[0].ns_id = 1u;
  dst[0].kind = 1u;
  const char *hn = k->sysctl_hostname[0] ? k->sysctl_hostname : "ayana";
  const char *dn = k->sysctl_domainname[0] ? k->sysctl_domainname : "(none)";
  snprintf(dst[0].uts_nodename, sizeof(dst[0].uts_nodename), "%.64s", hn);
  snprintf(dst[0].uts_domainname, sizeof(dst[0].uts_domainname), "%.64s", dn);
  ayana_shstate_writer_commit_draft((struct ayana_shstate_header *)k->sh_rw,
                                    AYANA_TBL_NAMESPACES, draft_idx, 1u);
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

  uint32_t want_vpid = vs->owner_vpid;
  if (strncmp(vs->path, "/proc/", 6) == 0 && vs->path[6] >= '0' && vs->path[6] <= '9') {
    want_vpid = (uint32_t)strtoul(vs->path + 6, NULL, 10);
  }
  uint32_t target_rpid = vs->owner_rpid;
  uint32_t ppid = 0u, pgid = want_vpid, sid = want_vpid, uid = 0u, gid = 0u;
  for (uint32_t i = 0; i < k->procs_cap; i++) {
    if (k->procs[i].in_use && k->procs[i].pid_virt == want_vpid) {
      target_rpid = k->procs[i].pid_real;
      ppid = k->procs[i].ppid_virt;
      pgid = k->procs[i].pgid_virt ? k->procs[i].pgid_virt : want_vpid;
      sid = k->procs[i].sid_virt ? k->procs[i].sid_virt : want_vpid;
      uid = k->procs[i].uid;
      gid = k->procs[i].gid;
      break;
    }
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
    n = snprintf(vs->content, sizeof(vs->content), "0.05 0.03 0.01 1/%u %u\n", alive, vs->owner_vpid);
  } else if (strcmp(vs->path, "/proc/stat") == 0) {
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 32) ncpu = 32;
    size_t pos = 0;
    pos += (size_t)snprintf(vs->content + pos, sizeof(vs->content) - pos,
                            "cpu  10 0 10 1000 0 0 0 0 0 0\n");
    for (long c = 0; c < ncpu && pos + 64u < sizeof(vs->content); c++) {
      pos += (size_t)snprintf(vs->content + pos, sizeof(vs->content) - pos,
                              "cpu%ld 2 0 2 200 0 0 0 0 0 0\n", c);
    }
    pos += (size_t)snprintf(vs->content + pos, sizeof(vs->content) - pos,
                            "btime %lld\nprocesses %u\nprocs_running 1\nprocs_blocked 0\n",
                            (long long)time(NULL) - (long long)up, alive);
    n = (int)pos;
  } else if (strcmp(vs->path, "/proc/filesystems") == 0) {
    n = snprintf(vs->content, sizeof(vs->content),
                 "\text4\nnodev\tproc\nnodev\tsysfs\nnodev\ttmpfs\nnodev\tdevpts\n"
                 "nodev\tpipefs\nnodev\tsockfs\nnodev\tanon_inodefs\n");
  } else if (strcmp(vs->path, "/proc/version") == 0) {
    struct utsname u;
    if (uname(&u) == 0) {
      n = snprintf(vs->content, sizeof(vs->content), "Linux version %s %s\n", u.release, u.version);
    } else {
      n = snprintf(vs->content, sizeof(vs->content), "Linux version 5.15.0 (ayana)\n");
    }
  } else if (strcmp(vs->path, "/proc/sys/kernel/hostname") == 0) {
    const char *hn = k->sysctl_hostname[0] ? k->sysctl_hostname : "ayana";
    n = snprintf(vs->content, sizeof(vs->content), "%s\n", hn);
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
  } else if (strcmp(vs->path, "/proc/mounts") == 0 || strstr(vs->path, "/mounts") != NULL) {
    n = snprintf(vs->content, sizeof(vs->content),
                 "ayana-rootfs / ext4 rw,relatime 0 0\n"
                 "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
                 "sysfs /sys sysfs ro,nosuid,nodev,noexec,relatime 0 0\n"
                 "tmpfs /tmp tmpfs rw,nosuid,nodev 0 0\n");
  } else if (strstr(vs->path, "/mountinfo") != NULL) {
    n = snprintf(vs->content, sizeof(vs->content),
                 "1 1 0:1 / / rw,relatime - ext4 ayana-rootfs rw\n"
                 "2 1 0:2 / /proc rw,nosuid,nodev,noexec,relatime - proc proc rw\n"
                 "3 1 0:3 / /sys ro,nosuid,nodev,noexec,relatime - sysfs sysfs ro\n");
  } else if (strstr(vs->path, "/status") != NULL) {
    char comm[32] = "ayana-proc";
    if (target_rpid > 0u) {
      char cpath[64];
      snprintf(cpath, sizeof(cpath), "/proc/%u/comm", target_rpid);
      int cfd2 = open(cpath, O_RDONLY | O_CLOEXEC);
      if (cfd2 >= 0) {
        ssize_t cn = read(cfd2, comm, sizeof(comm) - 1u);
        close(cfd2);
        if (cn > 0) {
          while (cn > 0 && (comm[cn - 1] == '\n' || comm[cn - 1] == '\0')) cn--;
          comm[cn] = '\0';
          if (cn == 0) snprintf(comm, sizeof(comm), "ayana-proc");
        }
      }
    }
    struct vptrace_entry *vp_st = vptrace_find_by_tracee(k, want_vpid);
    uint32_t tracer_vpid = vp_st ? vp_st->tracer_vpid : 0u;
    char stc = (vp_st && vp_st->state == VPTRACE_STATE_STOPPED)
                   ? 't'
                   : ((target_rpid > 0u) ? proc_read_state_char((pid_t)target_rpid) : '\0');
    const char *st_label = proc_state_label(stc);
    n = snprintf(vs->content, sizeof(vs->content),
                 "Name:\t%s\n"
                 "State:\t%s\n"
                 "Tgid:\t%u\n"
                 "Pid:\t%u\n"
                 "PPid:\t%u\n"
                 "TracerPid:\t%u\n"
                 "Uid:\t%u\t%u\t%u\t%u\n"
                 "Gid:\t%u\t%u\t%u\t%u\n"
                 "NStgid:\t%u\n"
                 "NSpid:\t%u\n"
                 "NSpgid:\t%u\n"
                 "NSsid:\t%u\n"
                 "NoNewPrivs:\t0\n"
                 "Seccomp:\t0\n"
                 "Seccomp_filters:\t0\n",
                 comm, st_label, want_vpid, want_vpid, ppid, tracer_vpid,
                 uid, uid, uid, uid, gid, gid, gid, gid,
                 want_vpid, want_vpid, pgid, sid);
  } else if (strstr(vs->path, "/limits") != NULL) {
    n = snprintf(vs->content, sizeof(vs->content),
                 "Limit                     Soft Limit           Hard Limit           Units     \n"
                 "Max cpu time              unlimited            unlimited            seconds   \n"
                 "Max file size             unlimited            unlimited            bytes     \n"
                 "Max data size             unlimited            unlimited            bytes     \n"
                 "Max stack size            8388608              unlimited            bytes     \n"
                 "Max open files            1024                 4032                 files     \n"
                 "Max address space         unlimited            unlimited            bytes     \n");
  } else if (strstr(vs->path, "/maps") != NULL) {
    size_t pos = 0;
    if (target_rpid > 0u) {
      char mpath[64];
      snprintf(mpath, sizeof(mpath), "/proc/%u/maps", target_rpid);
      FILE *fp = fopen(mpath, "r");
      if (fp) {
        char line[1024];
        size_t rlen = strlen(k->root_real);
        while (fgets(line, sizeof(line), fp)) {
          unsigned long long lo = 0, hi = 0;
          if (sscanf(line, "%llx-%llx", &lo, &hi) == 2) {
            if (lo < 0x7f40000000ULL && hi > 0x7f00000000ULL) continue;
          }
          if (rlen > 1u) {
            char *hit = strstr(line, k->root_real);
            if (hit && (hit[rlen] == '/' || hit[rlen] == '\n' || hit[rlen] == '\0')) {
              memmove(hit, hit + rlen, strlen(hit + rlen) + 1u);
            }
          }
          size_t ll = strlen(line);
          if (pos + ll >= sizeof(vs->content)) break;
          memcpy(vs->content + pos, line, ll);
          pos += ll;
        }
        fclose(fp);
      }
    }
    vs->content[pos] = '\0';
    n = (int)pos;
  } else if (strstr(vs->path, "/stat") != NULL) {
    char comm[32] = "ayana-proc";
    if (target_rpid > 0u) {
      char cpath[64];
      snprintf(cpath, sizeof(cpath), "/proc/%u/comm", target_rpid);
      int cfd2 = open(cpath, O_RDONLY | O_CLOEXEC);
      if (cfd2 >= 0) {
        ssize_t cn = read(cfd2, comm, sizeof(comm) - 1u);
        close(cfd2);
        if (cn > 0) {
          while (cn > 0 && (comm[cn - 1] == '\n' || comm[cn - 1] == '\0')) cn--;
          comm[cn] = '\0';
          if (cn == 0) snprintf(comm, sizeof(comm), "ayana-proc");
        }
      }
    }
    struct vptrace_entry *vp_st2 = vptrace_find_by_tracee(k, want_vpid);
    char stc = (vp_st2 && vp_st2->state == VPTRACE_STATE_STOPPED)
                   ? 't'
                   : ((target_rpid > 0u) ? proc_read_state_char((pid_t)target_rpid) : '\0');
    if (stc == '\0') stc = '?';
    n = snprintf(vs->content, sizeof(vs->content),
                 "%u (%s) %c %u %u %u 0 -1 4194304 0 0 0 0 0 0 0 0 20 0 1 0 1 0 0 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n",
                 want_vpid, comm, stc, ppid, pgid, sid);
  } else if (strstr(vs->path, "/cmdline") != NULL) {
    n = snprintf(vs->content, sizeof(vs->content), "ayana-proc");
    if (n >= 0 && (size_t)n + 1u < sizeof(vs->content)) n++;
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
  publish_vfds_table(k);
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
      int s = register_or_update_proc_ex(k, req.pid_real, req.pid_virt,
                                         (uint32_t)req.arg0, f_uid, f_gid, req.arg1);
      if (s < 0) rep.status = s;
      else rep.val0 = k->procs[s].pid_virt;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

    case AYANA_KOP_PROC_EXEC: {
      int s = register_or_update_proc(k, req.pid_real, req.pid_virt, (uint32_t)req.arg0, 0u, 0u);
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

    case AYANA_KOP_PROC_EXIT:
      mark_proc_dead_and_cleaned(k, req.pid_real, 0);
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;

    case AYANA_KOP_PROC_SETPGID:
    case AYANA_KOP_PROC_SETSID: {
      for (uint32_t i = 0; i < k->procs_cap; i++) {
        if (k->procs[i].in_use && k->procs[i].pid_real == req.pid_real) {
          if (req.op == AYANA_KOP_PROC_SETSID) {
            k->procs[i].pgid_virt = k->procs[i].pid_virt;
            k->procs[i].sid_virt = k->procs[i].pid_virt;
          } else {
            k->procs[i].pgid_virt = (uint32_t)req.arg0;
          }
          publish_procs_table(k);
          break;
        }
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
                             strcmp(pay, "/proc/ayana/ctl") == 0);
      if ((acc == O_WRONLY || acc == O_RDWR) && !is_writable_vfd) {
        rep.status = -EACCES;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      int slot = -1;
      for (uint32_t i = 0; i < k->vfds_cap; i++) {
        if (!k->vfds[i].in_use) { slot = (int)i; break; }
      }
      if (slot < 0) {
        uint32_t old_v = k->vfds_cap;
        int gr = grow_vfds_table(k);
        if (gr == 0) {
          slot = (int)old_v;
        } else {
          rep.status = (gr == -ENOMEM) ? -ENOMEM : -EMFILE;
          send_reply_io(cfd, &rep, NULL, 0u, -1);
          break;
        }
      }
      int sv[2] = { -1, -1 };
      if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        rep.status = -errno;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      uint64_t ck = query_sock_cookie_host(sv[1]);
      if (ck == 0ULL) {
        close(sv[0]); close(sv[1]);
        rep.status = -EIO;
        send_reply_io(cfd, &rep, NULL, 0u, -1);
        break;
      }
      struct keeper_vfd_slot *vs = &k->vfds[slot];
      memset(vs, 0, sizeof(*vs));
      vs->in_use = 1;
      vs->owner_end_fd = sv[0];
      vs->cookie = ck;
      vs->owner_vpid = req.pid_virt ? req.pid_virt : req.pid_real;
      vs->owner_rpid = req.pid_real;
      vs->open_flags = (uint32_t)req.arg0;
      snprintf(vs->path, sizeof(vs->path), "%.127s", pay);
      generate_vfd_content(k, vs);

      struct epoll_event ev;
      ev.events = EPOLLHUP | EPOLLRDHUP | EPOLLERR;
      ev.data.u64 = ep_tag(EP_KIND_VFD, (uint32_t)slot);
      epoll_ctl(k->ep_fd, EPOLL_CTL_ADD, sv[0], &ev);

      publish_vfds_table(k);
      rep.val0 = ck;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, NULL, 0u, sv[1]);
      close(sv[1]);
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
      int use_off = (req.flags & 1u) != 0u;
      uint64_t off = use_off ? req.arg1 : vs->offset;
      if (off == 0u && !vs->ctl_reply_ready) generate_vfd_content(k, vs);

      uint32_t want = (uint32_t)req.arg2;
      if (want > AYANA_KEEPER_MAX_IO) want = AYANA_KEEPER_MAX_IO;
      uint32_t avail = (off < vs->content_len) ? (vs->content_len - (uint32_t)off) : 0u;
      uint32_t send_n = (want < avail) ? want : avail;
      if (!use_off) vs->offset = off + send_n;
      rep.val0 = send_n;
      send_reply_io(cfd, &rep, send_n ? (vs->content + off) : NULL, send_n, -1);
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
      if (strcmp(vs->path, "/dev/kmsg") == 0) {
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
        if (len == 0u || len >= sizeof(k->sysctl_hostname)) {
          rep.status = -EINVAL;
        } else {
          memcpy(k->sysctl_hostname, pay, len);
          k->sysctl_hostname[len] = '\0';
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
      char out_buf[AYANA_KEEPER_MAX_IO];
      uint32_t out_len = 0u;
      int prc = vptrace_handle_op(k, &req, pay, pay_len, &rep, out_buf, sizeof(out_buf), &out_len);
      if (prc < 0) rep.status = prc;
      rep.shstate_seq = hdr->global_seq;
      send_reply_io(cfd, &rep, out_len ? out_buf : NULL, out_len, -1);
      break;
    }

    case AYANA_KOP_PTRACE_WAIT: {
      int wrc = vptrace_handle_wait(k, &req, &rep);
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
      if (len >= sizeof(k->sysctl_hostname)) {
        rep.status = -EINVAL;
      } else if ((req.flags & 1u) == 0u) {
        memcpy(k->sysctl_hostname, pay, len);
        k->sysctl_hostname[len] = '\0';
        publish_ns_table(k);
        rep.shstate_seq = hdr->global_seq;
      } else {
        memcpy(k->sysctl_domainname, pay, len);
        k->sysctl_domainname[len] = '\0';
        publish_ns_table(k);
        rep.shstate_seq = hdr->global_seq;
      }
      send_reply_io(cfd, &rep, NULL, 0u, -1);
      break;
    }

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
      else if (whence == SEEK_END) next = (int64_t)vs->content_len + off;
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
      if (!vs->ctl_reply_ready) generate_vfd_content(k, vs);
      rep.val0 = vs->content_len;
      rep.val1 = 0100444u;
      send_reply_io(cfd, &rep, NULL, 0u, -1);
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
    uint32_t old_pcap = (AYANA_TBL_PROCS < hdr->table_count) ? hdr->tables[AYANA_TBL_PROCS].capacity : k->procs_cap;
    for (uint32_t i = 0; i < old_pcap; i++) {
      struct ayana_sh_proc cell;
      if (ayana_shstate_read_cell(&view, AYANA_TBL_PROCS, i, &cell, sizeof(cell)) <= 0) break;
      if ((cell.flags & AYANA_SHPROC_F_ALIVE) == 0u) continue;
      int s = register_or_update_proc(k, cell.pid_real, cell.pid_virt, cell.ppid_virt, cell.uid, cell.gid);
      if (s >= 0 && k->procs[s].pidfd < 0 && proc_is_gone_esrch(cell.pid_real)) {
        mark_proc_dead_and_cleaned(k, cell.pid_real, 1);
      }
    }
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
    publish_ns_table(k);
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
    publish_default_mounts(k);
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
  if (!bound || listen(fd, 64) != 0) {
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

  struct keeper_ctx *kp = (struct keeper_ctx *)calloc(1u, sizeof(*kp));
  if (!kp) return -ENOMEM;
  #define k (*kp)
  k.lock_fd = k.state_fd = k.listen_fd = k.ep_fd = -1;
  k.tcmd_pipe[0] = k.tcmd_pipe[1] = k.tack_pipe[0] = k.tack_pipe[1] = -1;
  k.tdone_pipe[0] = k.tdone_pipe[1] = -1;
  k.vev_pipe[0] = k.vev_pipe[1] = -1;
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
  keeper_recover_paused_pids(&k);
  keeper_recover_boundary_pids(&k);
  if (g_stop) { rc = 0; goto out; }

  if (ftruncate(k.lock_fd, 0) == 0) {
    char pbuf[32];
    int pn = snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
    if (pn > 0) { ssize_t w = pwrite(k.lock_fd, pbuf, (size_t)pn, 0); (void)w; }
  }

  k.ep_fd = epoll_create1(EPOLL_CLOEXEC);
  if (k.ep_fd < 0) { rc = -errno; goto out; }

  rc = init_or_recover_shstate(&k, cfg);
  if (rc < 0) goto out;

  k.listen_fd = bind_keeper_socket(cfg->sock_path);
  if (k.listen_fd < 0) { rc = k.listen_fd; goto out; }

  /* Background recount starts after epoll registration below so accept never blocks. */

  if (pipe2(k.tcmd_pipe, O_CLOEXEC) != 0 || pipe2(k.tack_pipe, O_CLOEXEC | O_NONBLOCK) != 0 ||
      pipe2(k.tdone_pipe, O_CLOEXEC | O_NONBLOCK) != 0 ||
      pipe2(k.vev_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
    rc = -errno;
    goto out;
  }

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

  if (hl_store_has_entries(&k)) {
    if (pthread_create(&k.recount_th, NULL, hl_recount_thread_main, &k) == 0) {
      k.recount_started = 1;
    }
  }

  struct epoll_event events[32];
  while (!g_stop) {
    int n = epoll_wait(k.ep_fd, events, 32, 200);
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
      } else if (kind == EP_KIND_VFD) {
        release_vfd_slot(&k, val);
      } else if (kind == EP_KIND_TDONE) {
        struct trace_done_msg dm;
        while (read(k.tdone_pipe[0], &dm, sizeof(dm)) == (ssize_t)sizeof(dm)) {
          mark_proc_dead_and_cleaned(&k, dm.pid_real, 1);
        }
      } else if (kind == EP_KIND_VEV) {
        keeper_drain_vtrace_events(&k);
      }
    }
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
  }
  free(k.procs);
  free(k.vfds);
  free(k.ports);
  free(k.unix_socks);
  free(k.waiters);
  free(k.vptrace);
  free(k.snap_prev_hashes);
  if (k.tcmd_pipe[0] >= 0) close(k.tcmd_pipe[0]);
  if (k.tcmd_pipe[1] >= 0) close(k.tcmd_pipe[1]);
  if (k.tack_pipe[0] >= 0) close(k.tack_pipe[0]);
  if (k.tack_pipe[1] >= 0) close(k.tack_pipe[1]);
  if (k.tdone_pipe[0] >= 0) close(k.tdone_pipe[0]);
  if (k.tdone_pipe[1] >= 0) close(k.tdone_pipe[1]);
  if (k.vev_pipe[0] >= 0) close(k.vev_pipe[0]);
  if (k.vev_pipe[1] >= 0) close(k.vev_pipe[1]);
  if (k.listen_fd >= 0) close(k.listen_fd);
  if (k.ep_fd >= 0) close(k.ep_fd);
  if (k.sh_rw) munmap(k.sh_rw, (size_t)(k.sh_reserved ? k.sh_reserved : k.sh_size));
  if (k.state_fd >= 0) close(k.state_fd);
  if (k.lock_fd >= 0) close(k.lock_fd);
  #undef k
  free(kp);
  return rc;
}
