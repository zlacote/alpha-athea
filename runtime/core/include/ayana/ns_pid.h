/*
 * Virtual PID namespace: identity mapping by default, translated PIDs for
 * init (pid 1) and restored processes, real child subreaper for pid 1, and
 * strictly container-scoped signals (execution-model 3.3).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#ifndef AYANA_NS_PID_H
#define AYANA_NS_PID_H

#include <stdint.h>
#include "ayana/brk.h"
#include "ayana/engine.h"
#include "ayana/keeper_ipc.h"
#include "ayana/shared_state.h"
#include "ayana/ns_user.h"

#define AYANA_LOCAL_CHILDREN_MAX 32u

/* All numbers here are those of the container, the only ones the tables know (pid_virt), but for `nr`.
 * In a process namespace of its own (ns_id > 1) a process has the number 1 when it is the first there,
 * and the one of the container otherwise. */
struct ayana_pid_state {
  uint32_t lock;
  uint32_t ns_id;
  uint32_t nr; /* what this process is called in ns_id */
  uint32_t is_translated;
  uint32_t is_init;
  uint32_t pid_real;
  uint32_t pid_virt;
  uint32_t ppid_virt;
  uint32_t pgid_virt;
  uint32_t sid_virt;
  uint32_t local_child_count;
  uint32_t local_children[AYANA_LOCAL_CHILDREN_MAX];
};

void ayana_pid_init(struct ayana_pid_state *ps,
                    uint32_t pid_real,
                    uint32_t pid_virt,
                    uint32_t ppid_virt,
                    uint32_t pgid_virt,
                    uint32_t sid_virt);

void ayana_pid_post_fork(struct ayana_pid_state *ps,
                         uint32_t new_pid_real,
                         uint32_t new_pid_virt);

void ayana_pid_record_local_child(struct ayana_pid_state *ps, uint32_t child_pid);
void ayana_pid_forget_local_child(struct ayana_pid_state *ps, uint32_t child_pid);

long ayana_pid_enable_subreaper(ayana_gate_fn gate, long nr_prctl);

/* Is what is in the process namespace `ns` seen from `from`, which is the same or one around it? */
int ayana_pid_ns_sees(const struct ayana_shstate_view *sh, uint32_t from, uint32_t ns);
/* What the process `vpid` of the container is called in the namespace `ns`, and which one is called `nr`
 * there. 0: nobody. */
uint32_t ayana_pid_in_ns(const struct ayana_shstate_view *sh, uint32_t ns, uint32_t vpid);
uint32_t ayana_pid_of_ns(const struct ayana_shstate_view *sh, uint32_t ns, uint32_t nr);
/* The same as the process itself sees them. */
uint32_t ayana_pid_shown(const struct ayana_pid_state *ps, const struct ayana_shstate_view *sh, uint32_t vpid);
uint32_t ayana_pid_meant(const struct ayana_pid_state *ps, const struct ayana_shstate_view *sh, uint32_t nr);

/* The real number of the process `vpid` of the container. Returns 0 if it is unknown (NEVER falls back to
 * passing an unverified raw PID to the Android kernel). */
uint32_t ayana_pid_real(const struct ayana_pid_state *ps, const struct ayana_shstate_view *sh, uint32_t vpid);

/* From the number a program gives to the real one, and back. */
uint32_t ayana_pid_v2r(const struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t nr);

/* The process group is shared state: a parent may move its child, so the row in
 * the shared table wins over the process-local copy. */
uint32_t ayana_pid_own_pgid(const struct ayana_pid_state *ps,
                            const struct ayana_shstate_view *sh);

/* Real process group behind a virtual one, also when the group leader is gone
 * and only members are left. Returns 0 if the group is not in the container. */
uint32_t ayana_pid_pgid_v2r(const struct ayana_pid_state *ps,
                            const struct ayana_shstate_view *sh,
                            uint32_t vpgid,
                            ayana_gate_fn gate,
                            long nr_getpgid);

uint32_t ayana_pid_r2v(const struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t rpid);

/* These four are the calls themselves: they take and return what programs see. */
long ayana_pid_getpgid(const struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t nr,
                       ayana_gate_fn gate,
                       long nr_getpgid);

/* On success *out_rpid / *out_vpgid name the real process that moved and its new
 * virtual group, for the shared process table. */
long ayana_pid_setpgid(struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t nr, uint32_t pgrp_nr,
                       ayana_gate_fn gate,
                       long nr_setpgid, long nr_getpgid,
                       uint32_t *out_rpid, uint32_t *out_vpgid);

long ayana_pid_getsid(const struct ayana_pid_state *ps,
                      const struct ayana_shstate_view *sh,
                      uint32_t nr,
                      ayana_gate_fn gate,
                      long nr_getsid);

long ayana_pid_setsid(struct ayana_pid_state *ps,
                      ayana_gate_fn gate,
                      long nr_setsid);

/* `spared`: a process of the container that does not get this signal, though all looks as if; 0: none. */
long ayana_pid_kill(struct ayana_thread *t,
                    const struct ayana_pid_state *ps,
                    const struct ayana_shstate_view *sh,
                    int32_t pid_arg, int sig, uint32_t spared,
                    const struct ayana_creds *caller,
                    long nr_kill);

#endif /* AYANA_NS_PID_H */
