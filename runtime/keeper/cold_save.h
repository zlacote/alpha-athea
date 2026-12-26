/*
 * Save side of a cold restore (execution-model section 9): collects what a
 * stopped process tree needs to come back and writes it to the snapshot file.
 *
 * Called from the keeper's request loop only. It never calls ptrace itself:
 * processes are stopped, let go and read through callbacks that ask the tracer
 * thread (hold.h), so the stop is the invisible one of the cgroup freezer.
 */
#ifndef AYANA_KEEPER_COLD_SAVE_H
#define AYANA_KEEPER_COLD_SAVE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "ayana/cold.h"
#include "ayana/keeper_ipc.h"
#include "ayana/shared_state.h"

struct keeper_cold_row {
  uint32_t rpid;
  uint32_t vpid;
  uint32_t pgid;
  uint32_t sid;
  uint32_t uid;
  uint32_t gid;
  uint32_t caller; /* it waits for the answer to this very snapshot */
  struct ayana_ns_set ns;
};

/* The namespaces and mounts of a snapshot. */
struct keeper_cold_spaces {
  struct ayana_sh_ns *ns;
  struct ayana_sh_mount *mounts;
  uint32_t ns_n, mounts_n;
  struct { uint32_t vpid; struct ayana_ns_set ns; } *procs;
  uint32_t procs_n;
};

struct keeper_cold_regs {
  uint64_t gpr[AYANA_COLD_GPR_COUNT];
  uint8_t  fp[AYANA_COLD_FPSIMD_LEN];
  uint64_t tls;
  uint32_t keys_on;    /* pointer-authentication keys in use */
  uint32_t sve_active; /* vector state wider than 128 bits */
};

struct keeper_cold_ops {
  void *ud;
  /* Begin and end the stop of a whole process; 0 or a negative errno. */
  int  (*hold)(void *ud, uint32_t rpid, uint64_t starttime);
  void (*unhold)(void *ud, uint32_t rpid);
  int  (*held)(void *ud, uint32_t rpid);                /* as hold_state() */
  /* Registers of one thread of a held process; -EBUSY when it has a tracer of its own. */
  int  (*regs)(void *ud, uint32_t rpid, uint32_t tid, struct keeper_cold_regs *out);
  /* Replace the address of a socket by the one the program gave it: ports and names
   * that the container has for itself. Returns the length. NULL: there are none. */
  uint32_t (*name)(void *ud, uint32_t proto, uint8_t *sa, uint32_t len, uint32_t cap);
};

struct keeper_cold;

/* Finds out what the system allows. It forks: call it once, before any thread
 * exists and before anybody waits for children. */
void keeper_cold_probe(void);

struct keeper_cold *keeper_cold_begin(const char *root_real, int state_fd, uint32_t gen,
                                      const struct keeper_cold_ops *ops);
int  keeper_cold_add(struct keeper_cold *cs, const struct keeper_cold_row *row);
/* What its processes are in; both lists are the caller's and stay as they are until the end. */
void keeper_cold_set_spaces(struct keeper_cold *cs, const struct ayana_sh_ns *ns, uint32_t ns_n,
                            const struct ayana_sh_mount *mounts, uint32_t mounts_n);

/* Stop every process but the caller. Returns 1 if all of them stand still. */
int  keeper_cold_freeze(struct keeper_cold *cs);

/* Give threads that were caught in the middle of a call a short run to the next
 * boundary, with a bounded number of rounds. Returns 1 if all processes stand
 * still afterwards. */
int  keeper_cold_settle(struct keeper_cold *cs);

/* Processes keeper_cold_settle() would let run; their (pid, start time) must be
 * on disk before it is called, so that a crash cannot leave them parked. */
uint32_t keeper_cold_unsettled(struct keeper_cold *cs, pid_t *pids, uint64_t *starts, uint32_t cap);

/* Append everything after the header, and enter in *h what that amounts to
 * (h->page_size is the caller's). 0 or a negative errno: -ENOSPC if memory does
 * not fit into the first room bytes of the file. */
int  keeper_cold_write(struct keeper_cold *cs, int fd, struct ayana_snap_header *h, uint64_t room);

/* From now on the first disk change of a saved process is recorded. Then lets
 * every process go on, parked threads too; returns 1 if there were any. */
int  keeper_cold_release(struct keeper_cold *cs, int saved);
void keeper_cold_end(struct keeper_cold *cs);

/* Read side, for `snapshot verify` and `snapshot plan`: load and check the
 * metadata of an open snapshot. *meta is malloc'ed. */
int  keeper_cold_load(int fd, uint32_t page_size, uint8_t **meta, uint64_t *meta_len);
/* As above, plus the content of every page and pipe it points to. win is
 * AYANA_SNAP_WINDOW bytes, tmp page_size; *pages is the number of pages. */
int  keeper_cold_verify(int fd, uint32_t page_size, uint8_t *win, uint8_t *tmp, uint64_t *pages);
int  keeper_cold_format_plan(const uint8_t *meta, uint64_t meta_len, char *out, size_t cap);

/* Remove all changed_<gen>_* records. */
void keeper_cold_drop_records(const char *root_real);
/* From now on only this generation may be resumed. Must be on disk before the
 * processes run on, see AYANA_COLD_CURRENT_NAME. */
int  keeper_cold_set_current(const char *root_real, uint32_t gen, const char *tabs);
int  keeper_cold_is_enabled(const char *root_real);

/* The numbers in the snapshot that a restart would resume: they are kept for its
 * trees until those are back. *out is an array of (number, number of the first
 * process of its tree), to be freed. 0 entries when nothing can come back. */
uint32_t keeper_cold_places(const char *root_real, uint32_t (**out)[2]);
/* The namespaces of the snapshot that may be resumed; nothing when there is none. */
void keeper_cold_spaces(const char *root_real, struct keeper_cold_spaces *out);
void keeper_cold_spaces_free(struct keeper_cold_spaces *s);

#endif /* AYANA_KEEPER_COLD_SAVE_H */
