/*
 * Internal runtime-to-engine glue interface for libayanart.so.
 */
#ifndef AYANA_ENGINE_MIN_H
#define AYANA_ENGINE_MIN_H

#include <stdint.h>
#include "ayana/alloc.h"
#include "ayana/dispatch.h"
#include "ayana/engine.h"
#include "ayana/keeper_ipc.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/ns_user.h"
#include "ayana/prog_seccomp.h"
#include "ayana/patch.h"
#include "ayana/signals.h"

/* Credentials and process ids of a vfork child between vfork and exec. */
struct ayana_vfork_ident {
  struct ayana_creds creds;
  struct ayana_pid_state pid_ns;
  struct ayana_ns_set ns;
  /* What it shares with its parent and may change: the parent gets it back. */
  char root_before[AYANA_MOUNT_VPREFIX_MAX];
  char cwd_before[AYANA_MOUNT_CWD_MAX];
};

struct ayana_stack_pool;

struct ayana_min_setup_cfg {
  struct ayana_alloc_pool *pool;
  struct ayana_arena *arena;
  uint64_t brk_base;
  uint64_t real_nofile_max;
  uint64_t init_nofile_cur;
  uint64_t init_nofile_max;
  uint64_t gate64_lo;
  uint64_t gate64_hi;
  uint64_t sig_trampoline_addr;
  uint64_t sig_return_stub_addr;
  struct ayana_dispatch_targets disp_targets;
  const char *self_rt_path;
  const char *vexec_path;
  const char *root_real;
  const char *root_kreal;
  const char *chroot_prefix;
  const char *cwd_virt; /* NULL or "": not known */
  int32_t  root_fd;
  const char *uts_nodename;
  const char *uts_domainname;
  int64_t  time_mono_off_ns;
  int64_t  time_boot_off_ns;
  int64_t  time_real_off_ns;
  uint32_t real_uid;
  uint32_t real_gid;
  uint32_t has_tok_creds;
  uint32_t ruid, euid, suid, fsuid;
  uint32_t rgid, egid, sgid, fsgid;
  uint64_t cap_eff, cap_prm, cap_inh, cap_bnd, cap_amb;
  const uint32_t *groups;
  uint32_t ngroups;
  uint32_t ppid_virt;
  uint32_t pgid_virt;
  uint32_t sid_virt;
  const struct ayana_ns_set *ns; /* NULL: those of the container */
  const char *keeper_sock_path;
  uint32_t keeper_sock_len;
  int32_t  shstate_fd;
  uint32_t init_no_new_privs;
  uint32_t init_dumpable;
  uint32_t generation;
  uint32_t protect_dispatch;
  uint64_t *disp_table_rw;
  struct ayana_patch_table *patch_table;
  int (*patch_restore_range)(uint64_t addr, uint64_t len);
  const struct ayana_stack_pool *stacks; /* of the process's threads; may be NULL */
};

struct ayana_cold_src;
struct ayana_cold_proc;
struct ayana_cold_cred;
struct ayana_cold_sig;
struct ayana_cold_thread;

/* Cold snapshots (execution-model section 9). */
#define AYANA_COLD_RAW_TRAPS { 0u, 92u, 103u, 107u, 283u } /* seen only when snapshots are on */
void ayana_min_cold_publish(struct ayana_thread *t, struct ayana_cold_src *src);
void ayana_min_cold_note(struct ayana_thread *t, long nr, const long args[6]);
void ayana_min_cold_note_root_end(struct ayana_thread *t);
void ayana_min_note_watch(struct ayana_thread *t, int32_t fd, int32_t wd, const char *path);
long ayana_min_cold_name(struct ayana_thread *t, int bind, long fd, const void *sa, uint32_t len);
void ayana_min_cold_net(struct ayana_thread *t, long fd, uint32_t saved);
long ayana_min_cold_apply(struct ayana_thread *t, const struct ayana_cold_proc *p,
                          const struct ayana_cold_cred *cr, const struct ayana_cold_sig *sg,
                          const struct ayana_cold_thread *th, const char *exe, uint32_t exe_len,
                          const char *chroot_prefix, uint32_t chroot_len);

void ayana_min_engine_setup(struct ayana_thread *t, const struct ayana_min_setup_cfg *scfg);
void ayana_min_post_fork(struct ayana_thread *t, uint32_t child_tid);
void ayana_min_set_disp_rw(struct ayana_thread *t, uint64_t *disp_table_rw);
/* AYANA_SHCG_F_* flags of the cgroup table, refreshed after a table growth. */
uint32_t ayana_min_cgroup_flags(struct ayana_thread *t);

/* What getuid, geteuid, getgid and getegid answer. */
void ayana_min_program_ids(struct ayana_thread *t, uint64_t out[4]);
void ayana_min_record_child(struct ayana_thread *t, uint32_t child_pid);
void ayana_min_update_pid_virt(struct ayana_thread *t, uint32_t new_pid_virt);
/* Request and payload that register this process with the keeper
 * (AYANA_KOP_PROC_FORK / AYANA_KOP_PROC_EXEC). */
void ayana_min_build_proc_req(struct ayana_thread *t, uint32_t op, uint64_t reserve_tok,
                              struct ayana_keeper_req *req,
                              struct ayana_keeper_ident *ident);
void ayana_min_set_vfd_active(struct ayana_thread *t);
void ayana_min_sync_vfd_cond(struct ayana_thread *t);
void ayana_min_init_vfork_shadow(struct ayana_thread *t, struct ayana_vfork_shadow *out,
                                 struct ayana_vfork_ident *ident);
void ayana_min_vfork_child_ids(struct ayana_thread *t);
/* The parent of a vfork child goes on: its root is what it was. */
void ayana_min_vfork_done(struct ayana_thread *t, const struct ayana_vfork_ident *ident);
/* The CLONE_NEW* of a clone(2). First the parent asks whether it may (apply = 0), then its child does it. */
#define AYANA_CLONE_NEW_BITS 0x7e020000ULL
long ayana_min_clone_ns(struct ayana_thread *t, uint64_t flags, int apply);

/* Which number the process has in the process namespace it is in. To be told after it has started, once
 * the keeper knows it. */
void ayana_min_pid_ns_enter(struct ayana_thread *t);
void ayana_min_net_ns_enter(struct ayana_thread *t);
/* A restored process is in the namespaces the keeper has put it in. */
void ayana_min_cold_enlisted(struct ayana_thread *t, uint32_t vpid);
int  ayana_min_attach_shstate(struct ayana_thread *t, int fd, uint64_t initial_size);
struct ayana_sig_table *ayana_min_get_sig_table(struct ayana_thread *t);
const struct ayana_prog_seccomp_state *ayana_min_get_prog_seccomp(struct ayana_thread *t);

/* Linux robust futex list walk on thread exit (execution-model 4.2, 10):
 * walks t->robust_list_head using guarded uaccess, marks owned futex words
 * with FUTEX_OWNER_DIED, and wakes one waiter via `nr_futex`. */
void ayana_robust_list_exit(struct ayana_thread *t, long nr_futex);
void ayana_min_exit_robust_list(struct ayana_thread *t);
void ayana_min_wait_stop_boundary(struct ayana_thread *t);

/* Who sent a signal, in the container's own numbers (si_pid, si_uid). */
struct ayana_siginfo_raw;
void ayana_min_siginfo_to_virt(struct ayana_thread *t, struct ayana_siginfo_raw *info);
long ayana_min_prog_seccomp_trace(struct ayana_thread *t, uint32_t data);

#endif /* AYANA_ENGINE_MIN_H */
