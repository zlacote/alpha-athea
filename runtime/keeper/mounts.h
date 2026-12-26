/*
 * Mount namespaces (execution-model 3.1, 4.6): what is mounted where. The keeper owns the rows and
 * publishes them; every process of a namespace takes them from the shared state. No calls to the
 * system here, so all of it can be tested by itself.
 */
#ifndef AYANA_KEEPER_MOUNTS_H
#define AYANA_KEEPER_MOUNTS_H

#include <stdint.h>
#include "ayana/mount.h"
#include "ayana/shared_state.h"
#include "cgroup.h"

struct mnt_set {
  struct ayana_sh_mount *rows; /* of all namespaces; those of one are in the order they were made */
  uint32_t n, cap;
  uint32_t next_id;            /* of a mount, and of the directory of a tmpfs */
};

void mnt_free(struct mnt_set *s);
/* Rows from before, or none. */
int  mnt_init(struct mnt_set *s, const struct ayana_sh_mount *rows, uint32_t n);

/* How many rows a namespace has; 0: what every container starts with. */
uint32_t mnt_count(const struct mnt_set *s, uint32_t ns);

/* Mounts `real` at `vp`. With `src` also what is mounted below that path comes along. */
int mnt_add(struct mnt_set *s, uint32_t ns, uint32_t kind, uint32_t flags, uint32_t ns_pid, const char *vp,
            const char *real, const char *src);
/* Sets the flags of AYANA_MNT_F_SETTABLE of the mount at `vp`. */
int mnt_remount(struct mnt_set *s, uint32_t ns, uint32_t flags, const char *vp);
int mnt_move(struct mnt_set *s, uint32_t ns, const char *from, const char *to);
/* Without `detach` a mount that has others below it is busy. */
int mnt_remove(struct mnt_set *s, uint32_t ns, const char *vp, int detach);
/* The mount at `new_root` becomes `/`, what was `/` is then at `put_old`. */
int mnt_pivot(struct mnt_set *s, uint32_t ns, const char *new_root, const char *put_old);

/* Rows from elsewhere: those of `from` there become those of `to` here. */
int  mnt_take_ns(struct mnt_set *s, const struct ayana_sh_mount *rows, uint32_t n, uint32_t from, uint32_t to);
int  mnt_copy_ns(struct mnt_set *s, uint32_t from, uint32_t to);
void mnt_drop_ns(struct mnt_set *s, uint32_t ns);

/* Is a tmpfs with this id (the name of its directory) mounted anywhere, whole or in part? */
int mnt_has_tmpfs(const struct mnt_set *s, const char *id);
/* The name of the directory of the tmpfs at `vp` when that is the only place it is mounted, else NULL. */
const char *mnt_last_of_tmpfs(const struct mnt_set *s, uint32_t ns, const char *vp);

/* /proc/<pid>/mounts, or mountinfo. `cg_root`: the cgroup at the root of the reader's hierarchy,
 * NULL when there is none. */
void mnt_text(const struct mnt_set *s, uint32_t ns, int info, const char *cg_root, struct cg_buf *b);

#endif
