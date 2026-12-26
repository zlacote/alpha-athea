/*
 * Emulated cgroup v2, service side: applies the hierarchy of cgroup.c to the
 * processes of the container and mirrors it as real directories.
 *
 * <root>/.ayana/cgroup holds one directory per cgroup with empty placeholder
 * files. The runtime maps /sys/fs/cgroup onto it, so directory descriptors,
 * fchdir, getcwd, relative paths, readdir, ownership and inotify are the
 * kernel's own; only the contents of control files come from here.
 *
 * Runs on the keeper's request loop. Processes are stopped, resumed and killed
 * through the callbacks of the keeper, which only knows container processes.
 */
#ifndef AYANA_KEEPER_CGROUP_SRV_H
#define AYANA_KEEPER_CGROUP_SRV_H

#include <stdint.h>
#include "cgroup.h"

struct cgs;

struct cgs_ops {
  void *ud;
  /* Stop or resume a process for the given HOLD_R_* reasons. With sync set the
   * stop has been requested from every thread when the call returns. */
  void (*hold)(void *ud, uint32_t rpid, uint64_t starttime, uint32_t reasons, int sync);
  /* With confirm set, HOLD_S_RELEASED is reported when it is done. */
  void (*unhold)(void *ud, uint32_t rpid, uint32_t reasons, int confirm);
  /* Must be safe against pid reuse. */
  void (*kill)(void *ud, uint32_t rpid);
  /* Store count cells of CG_CELL_SIZE bytes, written by cg_store. */
  int  (*publish)(void *ud, const struct cg_tree *t, uint32_t count);
  /* A process of the container as it is called in the process namespace `ns`, or the other way round; 0: nobody. */
  uint32_t (*number)(void *ud, uint32_t ns, uint32_t pid, int to_container);
};

/* An open control file, kept in the virtual descriptor of the keeper. */
struct cgs_file {
  uint32_t used;
  uint32_t node;
  uint32_t node_id;
  uint32_t ns_slot;
  uint32_t ns_id;
  uint32_t euid;           /* credentials of the opener decide, as on Linux */
  uint32_t privileged;
  uint32_t ns_pid;         /* its text has the numbers of this process namespace */
  const struct cg_fdef *f;
};

/* Returns NULL without a container root: there is no hierarchy then. */
struct cgs *cgs_new(const char *root_real, const struct cgs_ops *ops);
void cgs_free(struct cgs *c);
/* After the process table is known. cells may be NULL (fresh container). */
void cgs_start(struct cgs *c, const uint8_t *cells, uint32_t count);

/* Process life cycle. All are cheap no-ops while no cgroup exists. */
int  cgs_reserve(struct cgs *c, uint32_t parent_rpid, uint64_t tok);
void cgs_unreserve(struct cgs *c, uint64_t tok);
/* The connection of the parent closed. Its child may exist and register later,
 * so the reservation keeps its place in the cgroup for a while. */
void cgs_reserve_lost(struct cgs *c, uint64_t tok);
void cgs_proc_add(struct cgs *c, uint32_t rpid, uint32_t vpid, uint32_t ppid_virt, uint64_t tok);
void cgs_proc_del(struct cgs *c, uint32_t rpid);
int  cgs_clone_check(struct cgs *c, uint32_t rpid, int is_thread);

/* Files and directories. Paths are relative to the root of the hierarchy. */
int  cgs_open(struct cgs *c, const char *path, uint32_t oflags, uint32_t rpid,
              uint32_t euid, int privileged, uint32_t ns_pid, struct cgs_file *out);
int  cgs_read(struct cgs *c, const struct cgs_file *h, struct cg_buf *b);
int  cgs_write(struct cgs *c, const struct cgs_file *h, uint32_t rpid, const char *text, size_t len);
int  cgs_mkdir(struct cgs *c, const char *path, uint32_t mode, uint32_t uid, uint32_t gid);
int  cgs_rmdir(struct cgs *c, const char *path);

/* Removes a directory with all that is in it, or a file. */
void cgs_rm_tree(int dfd, const char *name);

/* cgroup namespaces. */
int  cgs_unshare(struct cgs *c, uint32_t rpid);
int  cgs_ns_path(struct cgs *c, uint32_t rpid, char *out, size_t cap);

/* Text of /proc/<vpid>/cgroup and /proc/cgroups. */
int  cgs_proc_cgroup(struct cgs *c, uint32_t reader_rpid, uint32_t vpid, char *out, size_t cap);
/* Root of the mount as seen from the reader's cgroup namespace. */
int  cgs_root_from_ns(struct cgs *c, uint32_t rpid, char *out, size_t cap);
int  cgs_proc_cgroups(struct cgs *c, char *out, size_t cap);
/* State letter that a held process must show instead of the ptrace stop. */
char cgs_visible_state(struct cgs *c, uint32_t rpid, char st);

/* Confirmation from the tracer (HOLD_S_*). */
void cgs_hold_state(struct cgs *c, uint32_t rpid, uint32_t state);
/* Enforce time based limits. Returns the milliseconds until the next call is
 * needed, or -1 while no such limit exists. */
int  cgs_tick(struct cgs *c);

#endif /* AYANA_KEEPER_CGROUP_SRV_H */
