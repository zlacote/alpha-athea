/*
 * Emulated cgroup v2: hierarchy, control file parsing, accounting rules and
 * text formatting (execution-model 4.9).
 *
 * This module is pure logic: no file, process or socket access. The keeper is
 * its only user at run time (one writer, no locking); cgroup_srv.c applies the
 * decisions made here to real processes. Host tests drive it directly.
 */
#ifndef AYANA_KEEPER_CGROUP_H
#define AYANA_KEEPER_CGROUP_H

#include <stddef.h>
#include <stdint.h>

#define CG_ROOT          0u
#define CG_NONE          0xffffffffu
#define CG_MAX           (~0ULL)        /* the word "max" in a limit file */
#define CG_NAME_MAX      255u
#define CG_PATH_MAX      768u           /* longest path inside the hierarchy */
#define CG_MAX_NODES     1024u
#define CG_CELL_SIZE     512u
#define CG_CELL_MAGIC    0x43475231u    /* "CGR1" */

/* Controllers with a real effect. Nothing else is ever advertised. */
#define CG_C_CPU         (1u << 0)
#define CG_C_MEMORY      (1u << 1)
#define CG_C_PIDS        (1u << 2)
#define CG_C_ALL         (CG_C_CPU | CG_C_MEMORY | CG_C_PIDS)

#define CG_NF_FREEZE     (1u << 0)      /* cgroup.freeze = 1 */
#define CG_NF_OOM_GROUP  (1u << 1)      /* memory.oom.group = 1 */

/* Published in the header cell so that a client knows whether a clone needs a
 * pids check at all (nothing is asked while no pids.max exists). */
#define CG_HF_PIDS_LIMIT (1u << 0)

enum cg_cell_kind { CG_CELL_FREE = 0, CG_CELL_HEADER = 1, CG_CELL_NODE = 2, CG_CELL_MEMBERS = 3 };

/* One cgroup. Stored verbatim in the shared state (fixed width, no pointers). */
struct cg_node {
  uint32_t kind;
  uint32_t slot;
  uint32_t id;
  uint32_t parent;
  uint32_t ctl;            /* cgroup.subtree_control */
  uint32_t flags;
  uint32_t cpu_weight;
  uint32_t pad;
  uint64_t max_depth;
  uint64_t max_desc;
  uint64_t cpu_quota_us;
  uint64_t cpu_period_us;
  uint64_t pids_max;
  uint64_t pids_peak;
  uint64_t pids_ev_max;
  uint64_t mem_max;
  uint64_t swap_max;
  uint64_t mem_peak;
  uint64_t ev_max[2];      /* [0] hierarchical, [1] local */
  uint64_t ev_oom[2];
  uint64_t ev_oom_kill[2];
  uint64_t ev_oom_group[2];
  uint64_t cpu_ns;         /* time of processes that died or moved away */
  uint64_t cpu_user_ns;
  uint64_t nr_periods;
  uint64_t nr_throttled;
  uint64_t throttled_us;
  char     name[CG_NAME_MAX + 1u];
};

struct cg_header_cell {
  uint32_t kind;
  uint32_t flags;          /* CG_HF_*: read by clients, keep at offset 4 */
  uint32_t magic;
  uint32_t node_cells;
  uint32_t member_cells;
  uint32_t next_id;
};

struct cg_member_rec {
  uint32_t rpid;
  uint32_t node;
  uint32_t ns_slot;
  uint32_t ns_id;
  uint64_t starttime;
  uint64_t cpu_join_ns;
  int32_t  nice_delta;
  uint32_t pad;
};

#define CG_MEMBERS_PER_CELL 12u

struct cg_members_cell {
  uint32_t kind;
  uint32_t count;
  struct cg_member_rec rec[CG_MEMBERS_PER_CELL];
};

_Static_assert(sizeof(struct cg_node) <= CG_CELL_SIZE, "cgroup node fits its cell");
_Static_assert(sizeof(struct cg_members_cell) <= CG_CELL_SIZE, "member list fits its cell");

/* One process of the container. */
struct cg_member {
  uint32_t rpid;           /* 0 = free slot */
  uint32_t vpid;
  uint32_t node;
  uint32_t ns_slot;        /* cgroup namespace root */
  uint32_t ns_id;
  uint32_t nthr;           /* upper bound of the thread count, see cg_pids_charge */
  uint32_t vfork_pend;     /* children between vfork and exec */
  uint32_t hold_want;      /* HOLD_R_* reasons requested from the tracer */
  uint32_t hold_state;     /* HOLD_S_* as confirmed by the tracer */
  uint32_t hold_skip;      /* releases whose confirmation is still on its way */
  int32_t  nice_delta;
  uint64_t vfork_ms;
  uint64_t starttime;
  uint64_t cpu_join_ns;    /* CPU time when it entered this cgroup */
  uint64_t cpu_join_user_ns;
  uint64_t cpu_ns;         /* last sample */
  uint64_t cpu_user_ns;
  uint64_t mem;            /* last sample, bytes */
  uint64_t swap;
  uint64_t dying_ms;       /* SIGKILL was sent at this time */
};

/* A fork that is reserved but not registered yet. */
struct cg_resv {
  uint64_t tok;
  uint32_t node;
  uint32_t parent_rpid;
  uint32_t killed;
  uint64_t lost_ms;        /* the parent went away without an answer */
};

/* State that is rebuilt instead of stored. */
struct cg_vol {
  uint32_t sub;            /* members + reservations in the subtree */
  uint32_t direct;         /* the same for this cgroup alone */
  uint32_t children;
  uint32_t populated;      /* last values reported through cgroup.events */
  uint32_t frozen;
  uint32_t throttled;
  uint64_t period_start_us;
  uint64_t period_base_ns; /* CPU time at the start of the period, with debt */
  uint64_t throttle_since_us;
  uint64_t mem;            /* last subtree sample */
  uint64_t swap;
  uint64_t mem_next_ms;    /* next check of memory.max */
  uint64_t mem_seen_ms;    /* time of the last exact sample */
  uint64_t cpu_next_us;    /* next step of cpu.max */
};

struct cg_tree {
  struct cg_node   *nodes;
  struct cg_vol    *vol;
  uint32_t          cap;
  uint32_t          count;     /* including the root */
  uint32_t          next_id;
  uint32_t          n_pids_limit;
  uint32_t          n_mem_limit;
  uint32_t          n_cpu_limit;
  uint32_t          n_freeze;
  uint32_t          n_weight;
  struct cg_member *members;
  uint32_t          members_cap;
  uint32_t          members_used;
  struct cg_resv   *resv;
  uint32_t          resv_cap;
  uint32_t          resv_used;
};

enum cg_file {
  CG_F_TYPE = 1, CG_F_PROCS, CG_F_THREADS, CG_F_CONTROLLERS, CG_F_SUBTREE,
  CG_F_EVENTS, CG_F_MAX_DESC, CG_F_MAX_DEPTH, CG_F_STAT, CG_F_FREEZE, CG_F_KILL,
  CG_F_CPU_STAT,
  CG_F_PIDS_MAX, CG_F_PIDS_CURRENT, CG_F_PIDS_PEAK, CG_F_PIDS_EVENTS,
  CG_F_MEM_CURRENT, CG_F_MEM_MIN, CG_F_MEM_LOW, CG_F_MEM_HIGH, CG_F_MEM_MAX,
  CG_F_MEM_PEAK, CG_F_MEM_EVENTS, CG_F_MEM_EVENTS_LOCAL, CG_F_MEM_STAT,
  CG_F_MEM_OOM_GROUP, CG_F_SWAP_CURRENT, CG_F_SWAP_MAX,
  CG_F_CPU_WEIGHT, CG_F_CPU_WEIGHT_NICE, CG_F_CPU_MAX,
};

#define CG_FF_NOT_ON_ROOT (1u << 0)
#define CG_FF_DELEGATABLE (1u << 1)     /* writable by the owner of a namespace root */

struct cg_fdef {
  const char *name;
  uint32_t    file;
  uint32_t    mode;
  uint32_t    ctl;         /* controller that must be enabled, 0 = core file */
  uint32_t    flags;
};

/* Table terminated by a NULL name. */
extern const struct cg_fdef cg_files[];

/* What the caller has to do after a successful write. */
enum cg_act_kind {
  CG_ACT_NONE = 0, CG_ACT_MOVE, CG_ACT_KILL, CG_ACT_FREEZE, CG_ACT_CTL,
  CG_ACT_PIDS, CG_ACT_MEM, CG_ACT_CPU_MAX, CG_ACT_WEIGHT,
};

struct cg_act {
  uint32_t kind;
  uint32_t vpid;           /* MOVE: 0 = the writer itself */
  uint32_t enable;         /* CTL: controllers switched on / off for the children */
  uint32_t disable;
};

/* Growing text buffer. A failed allocation sets oom and drops further text. */
struct cg_buf {
  char  *p;
  size_t len;
  size_t cap;
  int    oom;
};

void cg_buf_free(struct cg_buf *b);
void cg_add(struct cg_buf *b, const void *p, size_t n); /* bytes as they are */
void cg_printf(struct cg_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

int  cg_tree_init(struct cg_tree *t);
void cg_tree_free(struct cg_tree *t);

int  cg_valid(const struct cg_tree *t, uint32_t slot, uint32_t id);
int  cg_is_descendant(const struct cg_tree *t, uint32_t node, uint32_t ancestor);
uint32_t cg_controllers(const struct cg_tree *t, uint32_t node);
int  cg_file_present(const struct cg_tree *t, uint32_t node, const struct cg_fdef *f);

/* Returns 0 for a directory, 1 for a control file (*out_file set), or -errno. */
int  cg_resolve(const struct cg_tree *t, const char *path, uint32_t *out_node,
                const struct cg_fdef **out_file);
int  cg_path(const struct cg_tree *t, uint32_t node, char *out, size_t cap);
/* Path as seen from a cgroup namespace rooted at ns. */
int  cg_path_from(const struct cg_tree *t, uint32_t node, uint32_t ns, char *out, size_t cap);

int  cg_mkdir(struct cg_tree *t, uint32_t parent, const char *name, uint32_t *out_node);
int  cg_rmdir_check(const struct cg_tree *t, uint32_t node);
int  cg_rmdir(struct cg_tree *t, uint32_t node);

/* Membership. Populated state is derived from the counters kept here. */
struct cg_member *cg_member_by_rpid(struct cg_tree *t, uint32_t rpid);
struct cg_member *cg_member_by_vpid(struct cg_tree *t, uint32_t vpid);
struct cg_member *cg_member_add(struct cg_tree *t, uint32_t rpid, uint32_t vpid, uint32_t node);
void cg_member_del(struct cg_tree *t, struct cg_member *m);
void cg_member_move(struct cg_tree *t, struct cg_member *m, uint32_t node);
int  cg_can_host(const struct cg_tree *t, uint32_t node);

int  cg_resv_add(struct cg_tree *t, uint64_t tok, uint32_t node, uint32_t parent_rpid);
/* Removes a reservation; returns 1 and fills *out when it existed. */
int  cg_resv_del(struct cg_tree *t, uint64_t tok, struct cg_resv *out);

/* pids controller: number of tasks in a subtree from the cached counts. */
uint64_t cg_pids_count(const struct cg_tree *t, uint32_t node);
/* Closest ancestor-or-self whose pids.max is exceeded by n more tasks. */
uint32_t cg_pids_over(const struct cg_tree *t, uint32_t node, uint32_t n);
void cg_pids_event(struct cg_tree *t, uint32_t node);
void cg_pids_note_peak(struct cg_tree *t, uint32_t node);

int  cg_eff_freeze(const struct cg_tree *t, uint32_t node);
int  cg_eff_throttled(const struct cg_tree *t, uint32_t node);

/* cpu.weight to a nice level increase (never negative: an app may only lower). */
int  cg_weight_to_nice(uint32_t weight);
uint32_t cg_nice_to_weight(int nice);
int  cg_eff_nice(const struct cg_tree *t, uint32_t node);

/* One step of the cpu.max bookkeeping. usage_ns is the total CPU time of the
 * subtree. Returns 1 while the cgroup must be stopped, and the next time to
 * look in *next_us. */
int  cg_cpu_step(struct cg_tree *t, uint32_t node, uint64_t now_us, uint64_t usage_ns,
                 uint64_t *next_us);

/* Memory that counts against memory.max: swap above memory.swap.max could not
 * have been swapped out on Linux, so it is counted as memory. */
uint64_t cg_mem_charged(const struct cg_node *n, uint64_t mem, uint64_t swap);

/* Parse a write and store the new setting. Returns 0 or -errno. */
int  cg_write(struct cg_tree *t, uint32_t node, const struct cg_fdef *f,
              const char *text, size_t len, struct cg_act *act);
/* Format a control file from cached state (process lists come from the caller). */
int  cg_read(const struct cg_tree *t, uint32_t node, const struct cg_fdef *f, struct cg_buf *b);

/* Storage: header cell, node cells, member cells of CG_CELL_SIZE bytes each. */
uint32_t cg_store_cells(const struct cg_tree *t);
void cg_store(const struct cg_tree *t, uint8_t *cells);
/* Rebuild the tree. Members are handed to cb because they must be checked
 * against live processes first. A damaged image yields -EINVAL and the caller
 * starts with an empty hierarchy. */
int  cg_load(struct cg_tree *t, const uint8_t *cells, uint32_t count,
             void (*cb)(void *ud, const struct cg_member_rec *rec), void *ud);

#endif /* AYANA_KEEPER_CGROUP_H */
