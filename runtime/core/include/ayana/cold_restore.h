/*
 * Restore side of a cold snapshot (execution-model section 9): reads the file,
 * decides, builds the process tree again and jumps into the saved registers.
 *
 * Runs in the runtime image only: everything it needs lies inside the runtime
 * window, because the rest of the address space is replaced.
 */
#ifndef AYANA_COLD_RESTORE_H
#define AYANA_COLD_RESTORE_H

#include <stddef.h>
#include <stdint.h>
#include "ayana/brk.h"
#include "ayana/cold.h"
#include "ayana/mount.h"

/* Upper end of the stack pool: used only by a process with more than about
 * 3000 threads, and given back before the program runs. */
#define AYANA_COLD_SCRATCH_SIZE (128ULL * 1024ULL * 1024ULL)

struct ayana_cold_env;

/* What only the runtime's main module can do. */
struct ayana_cold_hooks {
  /* fork; in the child all runtime state is already its own */
  long (*fork)(struct ayana_cold_env *e, uint64_t exit_signal);
  /* tell the keeper; fails if the virtual number is taken */
  long (*enlist)(struct ayana_cold_env *e, const struct ayana_cold_proc *p);
  /* credentials, signals, brk, uts, time, numbers */
  long (*apply)(struct ayana_cold_env *e, const struct ayana_cold_proc *p,
                const struct ayana_cold_cred *cr, const struct ayana_cold_sig *sg,
                const struct ayana_cold_thread *th,
                const char *exe, uint32_t exe_len, const char *chr, uint32_t chr_len);
  /* the shared process table lay outside the window */
  long (*attach_state)(struct ayana_cold_env *e);
  void (*sync_code)(uint64_t addr, uint64_t len);
  /* start one of the other threads; it waits until enter() lets it go on */
  /* Bind a socket to an address as the program sees it, or connect it. */
  long (*name)(struct ayana_cold_env *e, int bind, long fd, const void *sa, uint32_t len);
  /* A socket of the network namespace that had this number in the snapshot. */
  void (*net)(struct ayana_cold_env *e, long fd, uint32_t saved);
  /* Note what a watch of an inotify descriptor is for. */
  void (*note)(struct ayana_cold_env *e, int32_t fd, int32_t wd, const char *path);
  long (*thread)(struct ayana_cold_env *e, const struct ayana_cold_thread *th,
                 const uint64_t *gpr, const uint8_t *fp, uint64_t tls);
  /* load everything and go, with all threads; does not return */
  void (*enter)(struct ayana_cold_env *e, const uint64_t *gpr, const uint8_t *fp,
                uint64_t tls, uint64_t sig_mask);
};

struct ayana_cold_special { uint64_t start, len, tmp; };

struct ayana_cold_env {
  ayana_gate_fn gate;
  const struct ayana_cold_hooks *hooks;
  void *ctx;
  const struct ayana_mount_table *mt;
  int32_t  root_fd;
  uint32_t page_size;
  uint64_t reserved_floor;
  uint32_t enabled;
  uint32_t keys_off;
  uint64_t text_start, text_end;
  uint64_t image_end;     /* page-aligned end of the runtime image, >= window end */
  uint32_t want_gen;      /* 0: the current one */
  uint32_t root_vpid;
  uint8_t *scratch;
  uint64_t scratch_len;
  uint64_t scratch_used;

  /* Filled by ayana_cold_open(). */
  int32_t  snap_fd;
  int32_t  tty_fd;
  uint32_t gen;
  uint32_t self;
  uint8_t *meta;
  uint64_t meta_len;
  struct ayana_cold_plan plan;
  struct ayana_mount_scratch *msc;
  char    *path;
  uint8_t *page;
  struct ayana_cold_special special[4];
  uint32_t special_n;
  uint32_t fd_base;
  uint32_t fd_top;
  struct ayana_cold_share *share;
  uint32_t old_umask;     /* for the way back after a failure; ~0: untouched */
  long     sys_err;       /* first failed system call, for the message */
  char    *text;          /* message buffer */
};

/* Read and check everything without changing anything. Returns
 * AYANA_COLD_REF_NONE or why there is nothing to resume. */
uint32_t ayana_cold_open(struct ayana_cold_env *e);

/* Say on descriptor 2 what will not come back, or why nothing does. */
void ayana_cold_report(struct ayana_cold_env *e, uint32_t refusal);

/* Rebuild the tree; must run on a stack inside the window. Returns only on a
 * failure, in the first process, with every other one gone. Its memory may be
 * gone too by then, so the caller may only use the window. */
long ayana_cold_run(struct ayana_cold_env *e);

#endif /* AYANA_COLD_RESTORE_H */
