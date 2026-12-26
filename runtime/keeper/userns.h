/* User namespaces: which number a user has in which of them, and who may say so.
 *
 * Everywhere in Ayana users and groups have the numbers of the container's first namespace. A namespace
 * only shows them differently to those who are in it. */
#ifndef AYANA_KEEPER_USERNS_H
#define AYANA_KEEPER_USERNS_H

#include <stdint.h>

#include "ayana/shared_state.h"
#include "cgroup.h"

struct userns_who {
  uint32_t ns;     /* the user namespace it is in */
  uint32_t euid, egid;
  uint64_t caps;   /* the effective ones */
};

struct userns_table {
  struct ayana_sh_ns *rows;
  uint32_t n;
};

/* The files of /proc/<pid>. */
enum userns_file { USERNS_UID_MAP = 0, USERNS_GID_MAP, USERNS_SETGROUPS, USERNS_NO_FILE };
enum userns_file userns_file_of(const char *path);

void userns_read(const struct userns_table *t, uint32_t reader_ns, uint32_t ns, enum userns_file f, struct cg_buf *b);

/* What a write of `len` bytes at `offset` gives: 0 or a negative error. */
int userns_write(struct userns_table *t, const struct userns_who *who, uint32_t ns, enum userns_file f,
                 const char *text, uint32_t len, uint64_t offset);

/* The number a reader in `reader_ns` sees for a user (`gid` = 0) or a group (1). */
uint32_t userns_shown(const struct userns_table *t, uint32_t reader_ns, int gid, uint32_t id);

#endif
