/*
 * Virtual PID namespace & strictly container-scoped signals (execution-model 3.3).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#include "ayana/ns_pid.h"
#include "ayana/util.h"
#include "ayana/errno.h"

#define SIGCONT_V 18

#define PR_SET_CHILD_SUBREAPER_OP 36L

static inline void pid_lock(struct ayana_pid_state *ps) {
  while (__atomic_exchange_n(&ps->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void pid_unlock(struct ayana_pid_state *ps) {
  __atomic_store_n(&ps->lock, 0u, __ATOMIC_RELEASE);
}

void ayana_pid_init(struct ayana_pid_state *ps,
                    uint32_t pid_real,
                    uint32_t pid_virt,
                    uint32_t ppid_virt,
                    uint32_t pgid_virt,
                    uint32_t sid_virt) {
  if (!ps) return;
  ayana_memset(ps, 0, sizeof(*ps));
  ps->ns_id = 1u;
  ps->pid_real = pid_real;
  ps->pid_virt = (pid_virt != 0u) ? pid_virt : pid_real;
  ps->ppid_virt = ppid_virt;
  ps->pgid_virt = (pgid_virt != 0u) ? pgid_virt : ps->pid_virt;
  ps->sid_virt = (sid_virt != 0u) ? sid_virt : ps->pid_virt;
  ps->nr = ps->pid_virt;
  ps->is_init = (ps->pid_virt == 1u) ? 1u : 0u;
  ps->is_translated = (ps->pid_virt != ps->pid_real) ? 1u : 0u;
}

void ayana_pid_post_fork(struct ayana_pid_state *ps,
                         uint32_t new_pid_real,
                         uint32_t new_pid_virt) {
  if (!ps) return;
  __atomic_store_n(&ps->lock, 0u, __ATOMIC_RELEASE);
  ps->ppid_virt = ps->pid_virt;
  ps->pid_real = new_pid_real;
  ps->pid_virt = ps->nr = (new_pid_virt != 0u) ? new_pid_virt : new_pid_real;
  ps->is_init = (ps->pid_virt == 1u) ? 1u : 0u;
  ps->is_translated = (ps->pid_virt != ps->pid_real) ? 1u : 0u;
  ps->local_child_count = 0u;
  ayana_memset(ps->local_children, 0, sizeof(ps->local_children));
}

void ayana_pid_record_local_child(struct ayana_pid_state *ps, uint32_t child_pid) {
  if (!ps || child_pid == 0u) return;
  pid_lock(ps);
  for (uint32_t i = 0; i < ps->local_child_count && i < AYANA_LOCAL_CHILDREN_MAX; i++) {
    if (ps->local_children[i] == child_pid) { pid_unlock(ps); return; }
  }
  if (ps->local_child_count < AYANA_LOCAL_CHILDREN_MAX) {
    ps->local_children[ps->local_child_count++] = child_pid;
  } else {
    ps->local_children[0] = child_pid;
  }
  pid_unlock(ps);
}

void ayana_pid_forget_local_child(struct ayana_pid_state *ps, uint32_t child_pid) {
  if (!ps || child_pid == 0u) return;
  pid_lock(ps);
  uint32_t n = ps->local_child_count;
  if (n > AYANA_LOCAL_CHILDREN_MAX) n = AYANA_LOCAL_CHILDREN_MAX;
  for (uint32_t i = 0; i < n; i++) {
    if (ps->local_children[i] == child_pid) {
      ps->local_children[i] = ps->local_children[n - 1u];
      ps->local_children[n - 1u] = 0u;
      ps->local_child_count = n - 1u;
      break;
    }
  }
  pid_unlock(ps);
}

static int is_local_child(const struct ayana_pid_state *ps, uint32_t pid) {
  if (!ps || pid == 0u) return 0;
  uint32_t n = ps->local_child_count;
  if (n > AYANA_LOCAL_CHILDREN_MAX) n = AYANA_LOCAL_CHILDREN_MAX;
  for (uint32_t i = 0; i < n; i++) {
    if (ps->local_children[i] == pid) return 1;
  }
  return 0;
}

long ayana_pid_enable_subreaper(ayana_gate_fn gate, long nr_prctl) {
  if (!gate) return -E_INVAL;
  return gate(nr_prctl, PR_SET_CHILD_SUBREAPER_OP, 1, 0, 0, 0, 0);
}

/* The first process of a process namespace, or the namespace it was made in. 0: it is not there (any more). */
static __attribute__((noinline)) uint32_t ns_row(const struct ayana_shstate_view *sh, uint32_t ns, int parent) {
  struct ayana_sh_ns row;
  if (!ayana_shstate_find_ns(sh, ns, &row) || row.kind != AYANA_NS_PID) return 0u;
  return parent ? row.u.pid.parent : row.u.pid.init;
}

int ayana_pid_ns_sees(const struct ayana_shstate_view *sh, uint32_t from, uint32_t ns) {
  for (uint32_t i = 0u; from > 1u && ns != from; i++) {
    if (ns <= 1u || i > AYANA_NS_DEPTH) return 0;
    ns = ns_row(sh, ns, 1);
  }
  return 1;
}

uint32_t ayana_pid_in_ns(const struct ayana_shstate_view *sh, uint32_t ns, uint32_t vpid) {
  struct ayana_sh_proc p;
  if (ns <= 1u || vpid == 0u || !sh || !sh->base) return vpid;
  uint32_t init = ns_row(sh, ns, 0);
  if (init == 0u || vpid == init) return init != 0u;
  if (vpid == 1u) return 0u;
  return (ayana_shstate_find_proc_by_vpid(sh, vpid, &p) && !ayana_pid_ns_sees(sh, ns, p.ns_pid)) ? 0u : vpid;
}

uint32_t ayana_pid_of_ns(const struct ayana_shstate_view *sh, uint32_t ns, uint32_t nr) {
  if (ns <= 1u || nr == 0u || !sh || !sh->base) return nr;
  if (nr == 1u) return ns_row(sh, ns, 0);
  return ayana_pid_in_ns(sh, ns, nr) == nr ? nr : 0u;
}

uint32_t ayana_pid_shown(const struct ayana_pid_state *ps, const struct ayana_shstate_view *sh, uint32_t vpid) {
  if (!ps || ps->ns_id <= 1u) return vpid;
  return (vpid == ps->pid_virt) ? ps->nr : ayana_pid_in_ns(sh, ps->ns_id, vpid);
}

uint32_t ayana_pid_meant(const struct ayana_pid_state *ps, const struct ayana_shstate_view *sh, uint32_t nr) {
  if (!ps || ps->ns_id <= 1u) return nr;
  return (nr == ps->nr) ? ps->pid_virt : ayana_pid_of_ns(sh, ps->ns_id, nr);
}

uint32_t ayana_pid_real(const struct ayana_pid_state *ps, const struct ayana_shstate_view *sh, uint32_t vpid) {
  struct ayana_sh_proc p;
  if (vpid == 0u) return 0u;
  if (ps && vpid == ps->pid_virt) return ps->pid_real;
  if (sh && sh->base && ayana_shstate_find_proc_by_vpid(sh, vpid, &p)) return p.pid_real;
  /* A child that has not registered its row yet is still our own child. */
  return is_local_child(ps, vpid) ? vpid : 0u;
}

uint32_t ayana_pid_v2r(const struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t nr) {
  if (nr == 0u) return ps ? ps->pid_real : 0u;
  return ayana_pid_real(ps, sh, ayana_pid_meant(ps, sh, nr));
}

uint32_t ayana_pid_own_pgid(const struct ayana_pid_state *ps,
                            const struct ayana_shstate_view *sh) {
  if (!ps) return 0u;
  if (sh && sh->base) {
    struct ayana_sh_proc p;
    if (ayana_shstate_find_proc_by_vpid(sh, ps->pid_virt, &p) &&
        p.pid_real == ps->pid_real && p.pgid_virt != 0u) {
      return p.pgid_virt;
    }
  }
  return ps->pgid_virt;
}

uint32_t ayana_pid_pgid_v2r(const struct ayana_pid_state *ps,
                            const struct ayana_shstate_view *sh,
                            uint32_t vpgid,
                            ayana_gate_fn gate,
                            long nr_getpgid) {
  if (!ps || vpgid == 0u) return 0u;
  uint32_t leader = ayana_pid_real(ps, sh, vpgid);
  if (leader != 0u || !gate) return leader;
  if (vpgid == ayana_pid_own_pgid(ps, sh)) {
    long own = gate(nr_getpgid, 0, 0, 0, 0, 0, 0);
    return (own > 0) ? (uint32_t)own : 0u;
  }
  if (!sh || !sh->base) return 0u;
  struct ayana_sh_proc p;
  for (uint32_t at = 0u; ayana_shstate_next_proc(sh, vpgid, at, &p); at = p.pid_virt) {
    long r = gate(nr_getpgid, (long)p.pid_real, 0, 0, 0, 0, 0);
    if (r > 0) return (uint32_t)r;
  }
  return 0u;
}

uint32_t ayana_pid_r2v(const struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t rpid) {
  if (rpid == 0u) return 0u;
  if (ps && rpid == ps->pid_real) return ps->nr;
  if (sh && sh->base) {
    struct ayana_sh_proc p;
    if (ayana_shstate_find_proc_by_rpid(sh, rpid, &p)) {
      return ayana_pid_shown(ps, sh, p.pid_virt);
    }
  }
  return rpid;
}

long ayana_pid_getpgid(const struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t nr,
                       ayana_gate_fn gate,
                       long nr_getpgid) {
  if (!ps) return -E_INVAL;
  uint32_t vpid = ayana_pid_meant(ps, sh, nr);
  if (nr == 0u || vpid == ps->pid_virt) return (long)ayana_pid_shown(ps, sh, ayana_pid_own_pgid(ps, sh));
  if (sh && sh->base) {
    struct ayana_sh_proc p;
    if (vpid != 0u && ayana_shstate_find_proc_by_vpid(sh, vpid, &p)) {
      return (long)ayana_pid_shown(ps, sh, p.pgid_virt);
    }
  }
  uint32_t rpid = ayana_pid_real(ps, sh, vpid);
  if (rpid == 0u || !gate) return -E_SRCH;
  long r = gate(nr_getpgid, (long)rpid, 0, 0, 0, 0, 0);
  return (r > 0) ? (long)ayana_pid_r2v(ps, sh, (uint32_t)r) : r;
}

long ayana_pid_setpgid(struct ayana_pid_state *ps,
                       const struct ayana_shstate_view *sh,
                       uint32_t nr, uint32_t pgrp_nr,
                       ayana_gate_fn gate,
                       long nr_setpgid, long nr_getpgid,
                       uint32_t *out_rpid, uint32_t *out_vpgid) {
  if (!ps || !gate || (int32_t)pgrp_nr < 0) return -E_INVAL;
  uint32_t target = (nr == 0u) ? ps->pid_virt : ayana_pid_meant(ps, sh, nr);
  if (target == 0u) return -E_SRCH;
  uint32_t new_pg = (pgrp_nr == 0u) ? target : ayana_pid_meant(ps, sh, pgrp_nr);
  if (new_pg == 0u) return -E_PERM;
  int self = (target == ps->pid_virt);
  if (self && ps->sid_virt == ps->pid_virt && new_pg != ps->pid_virt) return -E_PERM;

  uint32_t rpid = ayana_pid_real(ps, sh, target);
  if (rpid == 0u) return -E_SRCH;
  uint32_t rpgid = 0u; /* 0: the target leads its own group */
  if (new_pg != target) {
    rpgid = ayana_pid_pgid_v2r(ps, sh, new_pg, gate, nr_getpgid);
    /* Without a shared table a sibling's id is unknown here, and real and
     * virtual ids are equal; the kernel only accepts groups of this session. */
    if (rpgid == 0u && (!sh || !sh->base) && !ps->is_translated) rpgid = new_pg;
    if (rpgid == 0u) return -E_PERM;
  }
  long r = gate(nr_setpgid, self ? 0L : (long)rpid, (long)rpgid, 0, 0, 0, 0);
  if (r < 0) return r;
  if (self) ps->pgid_virt = new_pg;
  if (out_rpid) *out_rpid = rpid;
  if (out_vpgid) *out_vpgid = new_pg;
  return 0;
}

long ayana_pid_getsid(const struct ayana_pid_state *ps,
                      const struct ayana_shstate_view *sh,
                      uint32_t nr,
                      ayana_gate_fn gate,
                      long nr_getsid) {
  if (!ps) return -E_INVAL;
  uint32_t vpid = ayana_pid_meant(ps, sh, nr);
  if (nr == 0u || vpid == ps->pid_virt) return (long)ayana_pid_shown(ps, sh, ps->sid_virt);
  if (sh && sh->base) {
    struct ayana_sh_proc p;
    if (vpid != 0u && ayana_shstate_find_proc_by_vpid(sh, vpid, &p)) {
      return (long)ayana_pid_shown(ps, sh, p.sid_virt);
    }
  }
  uint32_t rpid = ayana_pid_real(ps, sh, vpid);
  if (rpid == 0u || !gate) return -E_SRCH;
  long r = gate(nr_getsid, (long)rpid, 0, 0, 0, 0, 0);
  return (r > 0) ? (long)ayana_pid_r2v(ps, sh, (uint32_t)r) : r;
}

long ayana_pid_setsid(struct ayana_pid_state *ps,
                      ayana_gate_fn gate,
                      long nr_setsid) {
  if (!ps) return -E_INVAL;
  if (gate) {
    long kr = gate(nr_setsid, 0, 0, 0, 0, 0, 0);
    if (kr < 0) return kr;
  }
  ps->pgid_virt = ps->pid_virt;
  ps->sid_virt = ps->pid_virt;
  return (long)ps->nr;
}

static int kill_permitted(const struct ayana_pid_state *ps, const struct ayana_sh_proc *p,
                          int sig, const struct ayana_creds *c) {
  if (c->euid == p->uid || c->euid == p->suid || c->ruid == p->uid || c->ruid == p->suid ||
      ayana_creds_has_cap_in(c, p->ns_user, AYANA_CAP_KILL)) {
    return 1;
  }
  return sig == SIGCONT_V && p->sid_virt == ps->sid_virt;
}

long ayana_pid_kill(struct ayana_thread *t,
                    const struct ayana_pid_state *ps,
                    const struct ayana_shstate_view *sh,
                    int32_t pid_arg, int sig, uint32_t spared,
                    const struct ayana_creds *caller,
                    long nr_kill) {
  if (!t || !ps || !t->ops || !t->ops->gate) return -E_INVAL;
  if (sig < 0 || sig > 64) return -E_INVAL;

  /* Single target (pid > 0): strictly container-scoped (never leaks to Android). */
  if (pid_arg > 0) {
    uint32_t vpid = ayana_pid_meant(ps, sh, (uint32_t)pid_arg);
    if (vpid == 0u) return -E_SRCH;
    if (vpid == spared) return 0;
    if (vpid == ps->pid_virt) {
      return t->ops->gate(nr_kill, (long)ps->pid_real, sig, 0, 0, 0, 0);
    }
    if (sh && sh->base) {
      struct ayana_sh_proc p;
      if (ayana_shstate_find_proc_by_vpid(sh, vpid, &p)) {
        if (!kill_permitted(ps, &p, sig, caller)) return -E_PERM;
        return t->ops->gate(nr_kill, (long)p.pid_real, sig, 0, 0, 0, 0);
      }
    }
    if (is_local_child(ps, vpid)) {
      return t->ops->gate(nr_kill, (long)vpid, sig, 0, 0, 0, 0);
    }
    return -E_SRCH;
  }

  /* Multi-process forms: pid == -1, pid == 0, pid < -1. */
  int is_all = (pid_arg == -1);
  uint32_t want_pgid = (pid_arg == 0) ? ayana_pid_own_pgid(ps, sh) : ayana_pid_meant(ps, sh, (uint32_t)(-(int64_t)pid_arg));

  if (sh && sh->base) {
    int matched = 0;
    int permitted = 0;
    int self_too = 0;
    long last_err = 0;
    struct ayana_sh_proc p;
    for (uint32_t at = 0u; (is_all || want_pgid != 0u) &&
                           ayana_shstate_next_proc(sh, is_all ? 0u : want_pgid, at, &p); at = p.pid_virt) {
      if (is_all && (p.pid_virt == ps->pid_virt || !ayana_pid_ns_sees(sh, ps->ns_id, p.ns_pid) ||
                     ayana_pid_shown(ps, sh, p.pid_virt) == 1u)) continue;
      matched++;
      if (!kill_permitted(ps, &p, sig, caller)) {
        last_err = -E_PERM;
        continue;
      }
      permitted++;
      if (p.pid_virt == spared) continue;
      if (p.pid_real == ps->pid_real) { /* last: the signal may end this process on the spot */
        self_too = 1;
        continue;
      }
      long kr = t->ops->gate(nr_kill, (long)p.pid_real, sig, 0, 0, 0, 0);
      if (kr < 0) last_err = kr;
    }
    if (self_too) {
      long kr = t->ops->gate(nr_kill, (long)ps->pid_real, sig, 0, 0, 0, 0);
      if (kr < 0) last_err = kr;
    }
    if (matched == 0) {
      /* A child that leads a new group but has not registered its row yet. */
      if (!is_all && is_local_child(ps, want_pgid)) {
        return t->ops->gate(nr_kill, -(long)want_pgid, sig, 0, 0, 0, 0);
      }
      return -E_SRCH;
    }
    return (permitted > 0) ? 0 : (last_err ? last_err : -E_PERM);
  }

  if (is_all) return -E_SRCH;
  if (want_pgid == ps->pgid_virt) {
    return t->ops->gate(nr_kill, (long)ps->pid_real, sig, 0, 0, 0, 0);
  }
  return -E_SRCH;
}
