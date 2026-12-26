/*
 * Per-thread keeper request channel (execution-model 2.2, 3.6, 4.5, 4.9).
 *
 * Each thread holds its own AF_UNIX SOCK_SEQPACKET connection so replies can
 * never cross between threads or forked children. Supports payload data and
 * SCM_RIGHTS descriptor passing (for virtual descriptor placeholders).
 */
#ifndef AYANA_KEEPER_IPC_H
#define AYANA_KEEPER_IPC_H

#include <stddef.h>
#include <stdint.h>
#include "ayana/brk.h"

#define AYANA_KEEPER_MAGIC      0x41594b50u /* "AYKP" */
#define AYANA_KEEPER_VERSION    1u
#define AYANA_KEEPER_MAX_IO     4096u
#define AYANA_KMSG_MAX_WRITE    2047u

enum ayana_keeper_op {
  AYANA_KOP_PING         = 1,
  AYANA_KOP_PROC_FORK    = 2,
  AYANA_KOP_PROC_EXEC    = 3,
  AYANA_KOP_PROC_EXIT    = 4,
  AYANA_KOP_PROC_SETPGID = 5,
  AYANA_KOP_PROC_SETSID  = 6,
  AYANA_KOP_ATTACH_TRACE = 7,
  AYANA_KOP_WAIT_CLEANUP = 8,
  AYANA_KOP_VFD_OPEN     = 9,
  AYANA_KOP_VFD_READ     = 10,
  AYANA_KOP_VFD_LSEEK    = 11,
  AYANA_KOP_VFD_STAT     = 12,
  AYANA_KOP_VFD_CLOSE    = 13,
  AYANA_KOP_PORT_BIND    = 14,
  AYANA_KOP_PORT_UNBIND  = 15,
  AYANA_KOP_UNIX_BIND    = 16,
  AYANA_KOP_HL_LINK      = 17,
  AYANA_KOP_HL_UNLINK    = 18,
  AYANA_KOP_PATCH_LEARN  = 19,
  AYANA_KOP_PROC_RESERVE = 20,
  AYANA_KOP_PROC_RELEASE = 21,
  AYANA_KOP_VFD_WRITE    = 22,
  AYANA_KOP_KMSG_READ    = 23,
  AYANA_KOP_UTS_SET      = 24,
  AYANA_KOP_PTRACE_OP    = 25,
  AYANA_KOP_PTRACE_WAIT  = 26,
  AYANA_KOP_PTRACE_EVENT = 27,
  /* A process comes back from a snapshot under its old virtual pid. arg0 =
   * ppid, arg1 = pgid | sid << 32, arg2 = uid | gid << 32 (all virtual).
   * -EEXIST if another live process has the number. */
  AYANA_KOP_PROC_RESTORE = 28,
  /* Sent by the parent before its fork or vfork returns: arg0 = the child's ppid,
   * arg1 = reservation, arg2 = real pid of the child, payload = its identity.
   * Whoever comes first, parent or child, makes the row; replies with the pid. */
  AYANA_KOP_PROC_FORKED  = 29,
  AYANA_KOP_PROC_SETCRED = 40,
  /* Emulated cgroup v2. Paths are relative to the root of the hierarchy. */
  AYANA_KOP_CG_OPEN      = 32, /* arg0 = open flags, arg1 = euid | privileged << 32; replies with a vfd */
  AYANA_KOP_CG_DIR       = 33, /* arg0 = AYANA_CG_DIR_*, arg1 = mode, arg2 = uid | gid << 32 */
  AYANA_KOP_CG_NS        = 34, /* arg0 = AYANA_CG_NS_* */
  AYANA_KOP_CG_CLONE     = 35, /* room for a thread (arg0 = 1) or a vfork child (0)? */
  /* Namespaces. Payload and answer: the caller's struct ayana_ns_set. */
  AYANA_KOP_NS           = 36, /* arg0 = AYANA_NSOP_*, arg1 = its new kinds as bits, or one kind, arg2 = id */
  /* Mounts of the namespace arg1, for all who are in it. arg0 = AYANA_MNTOP_* | flags << 32 (as in
   * mount.h), arg2 = kind | mode << 32, or for AYANA_MNTOP_ADD the process namespace a proc shows << 32. Payload: two or three paths, each with its NUL. */
  AYANA_KOP_MOUNT        = 37,
  AYANA_KOP_NET          = 38, /* arg0 = AYANA_NETOP_*, arg1 = the network namespace */
};

enum { AYANA_NSOP_NEW = 1, AYANA_NSOP_JOIN = 2 };
enum {
  AYANA_NETOP_PORT = 1,  /* arg2 = protocol | its port there << 16, 0: any; answers with that port and with the phone's */
  AYANA_NETOP_LO = 2,    /* arg2 = 1: put the loopback interface up, 0: down */
  AYANA_NETOP_ROUTE = 3, /* arg2 = may it change anything | its user << 32, arg3 = its process as it knows itself; answers with an rtnetlink socket */
  AYANA_NETOP_NAME = 4,  /* arg1 = cookie of such a socket, arg2 = the number it is to have */
  AYANA_NETOP_BACK = 5,  /* arg1 is of the snapshot; answers with what it is now */
};
enum {
  AYANA_MNTOP_ADD = 1,     /* at, what it leads to; then, to have what is mounted below it too, its own path */
  AYANA_MNTOP_TMPFS = 2,   /* at */
  AYANA_MNTOP_REMOUNT = 3, /* at */
  AYANA_MNTOP_MOVE = 4,    /* from, to */
  AYANA_MNTOP_REMOVE = 5,  /* at; arg2 = 1: with all below it */
  AYANA_MNTOP_PIVOT = 6,   /* new root, where the old one goes */
};

/* The namespaces a process is in, by the number the keeper gave each; 1 is the container itself.
 * The cgroup namespaces are kept elsewhere. The order is that of struct ayana_sh_proc. AYANA_NS_PID_KIDS
 * is the process namespace its children will be in; in all else a process namespace is AYANA_NS_PID. */
enum ayana_ns_kind {
  AYANA_NS_MNT = 0, AYANA_NS_USER, AYANA_NS_UTS, AYANA_NS_IPC, AYANA_NS_NET, AYANA_NS_PID, AYANA_NS_PID_KIDS,
  AYANA_NS_KINDS
};
#define AYANA_NS_NAMES { "mnt", "user", "uts", "ipc", "net", "pid", "pid_for_children" }
#define AYANA_NS_NAME_MAX 17u
struct ayana_ns_set { uint32_t id[AYANA_NS_KINDS]; };

#define AYANA_CG_DIR_MAKE   1u
#define AYANA_CG_DIR_REMOVE 2u
#define AYANA_CG_NS_UNSHARE 1u
#define AYANA_CG_NS_PATH    2u

struct ayana_keeper_req {
  uint32_t magic;
  uint32_t version;
  uint32_t op;
  uint32_t seq;
  uint32_t pid_real;
  uint32_t tid_real;
  uint32_t pid_virt;
  uint32_t flags;
  uint64_t arg0;
  uint64_t arg1;
  uint64_t arg2;
  uint64_t arg3;
};

/* PROC_FORK: pid_virt is a number kept for a tree of the last snapshot. */
#define AYANA_KPROC_F_PLACE 1u

/* Process identity that other processes act on (execution-model 4.5). Sent as
 * the payload of PROC_FORK, PROC_EXEC and PROC_SETCRED. */
/* AYANA_KOP_PTRACE_WAIT flags. */
#define AYANA_KWAIT_F_WAITID   1u
#define AYANA_KWAIT_F_BLOCK    2u  /* arg2: address of the caller's armed wait word */

/* Signals queued by the keeper (si_code SI_QUEUE) carry this in the high half
 * of si_value. SIGSYS: look at your wait word. SIGCHLD: a traced process
 * (si_pid) stopped, the low half is its wait status code, or it ended, the low
 * half is AYANA_KEEPER_CHLD_EXITED and its wait4() status. The magic number is
 * also the argument of the runtime's last syscall before it starts a program
 * that is being traced. */
#define AYANA_KEEPER_SIG_MAGIC  0x41594b57u
#define AYANA_KEEPER_CHLD_EXITED 0x10000u

struct ayana_keeper_ident {
  uint32_t uid, euid, suid, fsuid;
  uint32_t gid, egid, sgid, fsgid;
  uint32_t pgid_virt;
  uint32_t sid_virt;
  struct ayana_ns_set ns;
  uint32_t pad;
};

struct ayana_keeper_rep {
  uint32_t magic;
  uint32_t version;
  uint32_t seq;
  int32_t  status;
  uint64_t val0;
  uint64_t val1;
  uint64_t shstate_seq;
};

struct ayana_keeper_conn {
  int32_t  fd;
  uint32_t next_seq;
};

struct ayana_keeper_syscalls {
  long nr_socket;
  long nr_connect;
  long nr_sendto;
  long nr_recvfrom;
  long nr_close;
};

struct ayana_keeper_msg_syscalls {
  long nr_sendmsg;
  long nr_recvmsg;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ayana_keeper_req) == 64, "keeper_req size");
_Static_assert(sizeof(struct ayana_keeper_rep) == 40, "keeper_rep size");
_Static_assert(sizeof(struct ayana_keeper_ident) == 72, "keeper_ident size");
#endif

void ayana_keeper_conn_init(struct ayana_keeper_conn *c);

long ayana_keeper_conn_connect(struct ayana_keeper_conn *c,
                               const char *sock_path, uint32_t sock_len,
                               ayana_gate_fn gate,
                               const struct ayana_keeper_syscalls *nrs);

/* As above, but tries for a quarter of a second while nobody answers there: a
 * new keeper may be taking over from one that was killed. Waits with nanosleep. */
long ayana_keeper_conn_connect_wait(struct ayana_keeper_conn *c,
                                    const char *sock_path, uint32_t sock_len,
                                    ayana_gate_fn gate,
                                    const struct ayana_keeper_syscalls *nrs,
                                    long nr_nanosleep);

void ayana_keeper_conn_close(struct ayana_keeper_conn *c,
                             ayana_gate_fn gate, long nr_close);

long ayana_keeper_conn_rpc(struct ayana_keeper_conn *c,
                           const struct ayana_keeper_req *req,
                           struct ayana_keeper_rep *rep,
                           ayana_gate_fn gate,
                           const struct ayana_keeper_syscalls *nrs);

long ayana_keeper_conn_rpc_io(struct ayana_keeper_conn *c,
                              const struct ayana_keeper_req *req,
                              const void *send_buf, uint32_t send_len,
                              struct ayana_keeper_rep *rep,
                              void *recv_buf, uint32_t recv_cap,
                              uint32_t *out_recv_len,
                              int32_t *out_fd,
                              ayana_gate_fn gate,
                              const struct ayana_keeper_msg_syscalls *mnrs);

#endif /* AYANA_KEEPER_IPC_H */
