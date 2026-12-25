/*
 * Save side of a cold restore (execution-model section 9): collects what a
 * stopped process tree needs to come back and appends it to a full snapshot.
 *
 * Called from the keeper's request loop only. It never calls ptrace itself:
 * registers come through a callback that asks the tracer thread.
 */
#ifndef AYANA_KEEPER_COLD_SAVE_H
#define AYANA_KEEPER_COLD_SAVE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "ayana/cold.h"

struct keeper_cold_row {
  uint32_t rpid;
  uint32_t vpid;
  uint32_t pgid;
  uint32_t sid;
  uint32_t uid;
  uint32_t gid;
  uint32_t caller; /* it waits for the answer to this very snapshot */
};

struct keeper_cold_regs {
  uint64_t gpr[AYANA_COLD_GPR_COUNT];
  uint8_t  fp[AYANA_COLD_FPSIMD_LEN];
  uint64_t tls;
  uint32_t keys_on;    /* pointer-authentication keys in use */
  uint32_t sve_active; /* vector state wider than 128 bits */
};

/* Fill *out for a stopped thread; 0 or a negative errno. */
typedef int (*keeper_cold_regs_fn)(void *arg, uint32_t tid, struct keeper_cold_regs *out);

struct keeper_cold;

struct keeper_cold *keeper_cold_begin(const char *root_real, int state_fd, uint32_t gen,
                                      keeper_cold_regs_fn regs, void *regs_arg);
int  keeper_cold_add(struct keeper_cold *cs, const struct keeper_cold_row *row);

/* After every process was sent SIGSTOP: give threads that were caught in the
 * middle of a call a short run to the next boundary, with a bounded number of
 * rounds. Returns 1 if all of them stand still afterwards. */
int  keeper_cold_settle(struct keeper_cold *cs);

/* Processes keeper_cold_settle() would let run; their (pid, start time) must be
 * on disk before it is called, so that a crash cannot leave them parked. */
uint32_t keeper_cold_unsettled(struct keeper_cold *cs, pid_t *pids, uint64_t *starts, uint32_t cap);

/* A page whose content the snapshot body already holds at file_off. */
void keeper_cold_note_page(struct keeper_cold *cs, uint32_t vpid,
                           const struct ayana_snap_page_desc *pd, uint64_t file_off);

/* Append the section at the end of fd. 0 or a negative errno. */
int  keeper_cold_write(struct keeper_cold *cs, int fd, uint32_t page_size);

/* Last step while everything still stands: from now on the first disk change
 * of a saved process is recorded. Also releases parked threads; returns 1 if
 * there were any. */
int  keeper_cold_release(struct keeper_cold *cs, int saved);
void keeper_cold_end(struct keeper_cold *cs);

/* Read side, for `snapshot verify` and `snapshot plan`: load and check the
 * section of an open snapshot. *meta is malloc'ed. */
int  keeper_cold_load(int fd, uint32_t page_size, uint8_t **meta, uint64_t *meta_len);
/* As above, plus the content of every page and pipe the section points to.
 * raw and tmp are page_size bytes each. */
int  keeper_cold_verify(int fd, uint32_t page_size, uint8_t *raw, uint8_t *tmp);
int  keeper_cold_format_plan(const uint8_t *meta, uint64_t meta_len, char *out, size_t cap);

/* Remove changed_<gen>_* records (gen 0: all). */
void keeper_cold_drop_records(const char *root_real, uint32_t gen);
/* From now on only this generation may be resumed. Must be on disk before the
 * processes run on, see AYANA_COLD_CURRENT_NAME. */
int  keeper_cold_set_current(const char *root_real, uint32_t gen);
int  keeper_cold_is_enabled(const char *root_real);

#endif /* AYANA_KEEPER_COLD_SAVE_H */
