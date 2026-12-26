/* What a program of the container reads in /proc about a process of the container.
 *
 * The kernel's own text is the base, so whatever it knows is there; only what the runtime keeps
 * itself (numbers, identity, signal state, the command) is put in its place. */
#ifndef AYANA_KEEPER_PROC_TEXT_H
#define AYANA_KEEPER_PROC_TEXT_H

#include <stdint.h>

#include "cgroup.h"

struct proc_text_who {
  uint32_t rpid;           /* 0: it is not there any more */
  uint32_t vpid, ppid, pgid, sid; /* the container's numbers */
  uint32_t tracer;
  char     state;          /* as the kernel's letter; '\0' when it cannot be told */
  const uint32_t *uids;    /* real, effective, saved, file system */
  const uint32_t *gids;
  int64_t  start_shift;    /* clock ticks between the boot of the phone and of the container */
  const char *root;        /* where the container's root is outside it */
  uint32_t (*shown)(void *ud, int gid, uint32_t id); /* the number its reader sees for a user or a group */
  uint32_t (*virt)(void *ud, uint32_t rpid); /* the container's number of a process, 0 for none */
  uint32_t (*number)(void *ud, uint32_t vpid); /* the number its reader sees for a process, 0 for none */
  /* The numbers it has from the process namespace of the reader down to its own, each after a tab. */
  void (*numbers)(void *ud, struct cg_buf *b, uint32_t vpid);
  void *ud;
};

/* Writes the file of that name; returns 0, or -1 when it is not one of those made here. */
int proc_text(struct cg_buf *b, const struct proc_text_who *w, const char *file);

/* The capabilities it has in effect; 0 when nobody can tell. */
uint64_t proc_text_caps(uint32_t rpid);

/* The processor time of a process and of its children it has waited for, in clock ticks. */
void proc_text_times(uint32_t rpid, uint64_t *user, uint64_t *sys);

#endif
