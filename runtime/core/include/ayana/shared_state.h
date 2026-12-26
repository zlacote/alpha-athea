/*
 * Container shared-state file layout and lock-free active/draft reader
 * (execution-model 4.5, decisions D3, D5, D11).
 *
 * One writer (the keeper) maps the file read-write; every container process
 * maps it read-only. Every table exists twice (active and draft) with fixed
 * cell widths and zero pointers. Readers take no lock: they read the active
 * copy and retry if the table's sequence counter changed while reading.
 * When the keeper grows a table and updates header->file_size, readers remap.
 */
#ifndef AYANA_SHARED_STATE_H
#define AYANA_SHARED_STATE_H

#include <stddef.h>
#include <stdint.h>
#include "ayana/brk.h"

#define AYANA_SHSTATE_MAGIC       0x41595353u /* "AYSS" */
#define AYANA_SHSTATE_VERSION     2u
#define AYANA_SHSTATE_MAX_SIZE    (16ULL * 1024ULL * 1024ULL)
#define AYANA_SHSTATE_MAX_TABLES  8u

enum ayana_shstate_table_id {
  AYANA_TBL_PROCS      = 0,
  AYANA_TBL_MOUNTS     = 1,
  AYANA_TBL_NAMESPACES = 2,
  AYANA_TBL_VFDS       = 3,
  AYANA_TBL_PORTS      = 4,
  AYANA_TBL_UNIX       = 5,
  AYANA_TBL_CGROUPS    = 6, /* created on first use, see keeper/cgroup.h */
};

/* Flags word in the first cell of AYANA_TBL_CGROUPS (byte offset 4). */
#define AYANA_SHCG_F_PIDS_LIMIT (1u << 0)

#define AYANA_SHPROC_F_ALIVE      (1u << 0)
#define AYANA_SHPROC_F_ZOMBIE     (1u << 1)
#define AYANA_SHPROC_F_TRANSLATED (1u << 2)
#define AYANA_SHPROC_F_TRACED     (1u << 3)
#define AYANA_SHPROC_F_SUBREAPER     (1u << 4)
#define AYANA_SHPROC_F_CLEANED       (1u << 5)
#define AYANA_SHPROC_F_NEEDS_CLEANUP (1u << 6)

#define AYANA_VFD_KIND_GENERATED     1u

struct ayana_sh_proc {
  uint32_t pid_virt;
  uint32_t pid_real;
  uint32_t ppid_virt;
  uint32_t pgid_virt;
  uint32_t sid_virt;
  uint32_t uid;
  uint32_t gid;
  uint32_t flags;
  uint32_t ns_pid;
  uint32_t ns_mnt;
  uint32_t ns_user;
  uint32_t ns_uts;
  uint32_t ns_ipc;
  uint32_t ns_net;
  uint32_t euid;
  uint32_t suid;
};

struct ayana_sh_mount {
  uint32_t ns_mnt;
  uint32_t kind;
  uint32_t flags;
  uint32_t pad;
  char     vprefix[128];
  char     real_path[256];
};

struct ayana_sh_ns {
  uint32_t ns_id;
  uint32_t kind;
  uint32_t parent_id;
  uint32_t owner_uid;
  uint32_t flags;
  uint32_t pad;
  int64_t  time_offset_ns;
  char     uts_nodename[68];
  char     uts_domainname[68];
};

struct ayana_sh_vfd {
  uint64_t cookie;
  uint32_t kind;
  uint32_t owner_pid;
  uint32_t flags;
  uint32_t pad;
  char     path[128];
};


#define AYANA_PORT_PROTO_TCP  1u
#define AYANA_PORT_PROTO_UDP  2u
#define AYANA_PORT_F_IPV6     (1u << 0)
#define AYANA_PORT_F_WILDCARD (1u << 1)
#define AYANA_PORT_F_SYSTEM   (1u << 2)

struct ayana_sh_port {
  uint32_t ns_net;
  uint32_t proto;
  uint32_t flags;
  uint32_t owner_pid;
  uint16_t virt_port;
  uint16_t real_port;
  uint32_t pad;
  uint8_t  addr[16];
};


#define AYANA_UNIX_VNAME_MAX 108u
#define AYANA_UNIX_RNAME_MAX 20u

struct ayana_sh_unix {
  uint32_t ns_net;
  uint32_t owner_pid;
  uint16_t virt_len;
  uint16_t real_len;
  uint32_t pad;
  char     virt_name[AYANA_UNIX_VNAME_MAX];
  char     real_name[AYANA_UNIX_RNAME_MAX];
};

struct ayana_shstate_table_dir {
  uint32_t active_idx;
  uint32_t cell_size;
  uint32_t capacity;
  uint32_t count[2];
  uint64_t offset[2];
  uint64_t seq;
};

struct ayana_shstate_header {
  uint32_t magic;
  uint32_t version;
  uint32_t table_count;
  uint32_t generation;
  uint64_t container_id;
  uint64_t file_size;
  uint64_t global_seq;
  struct ayana_shstate_table_dir tables[AYANA_SHSTATE_MAX_TABLES];
  uint32_t flags;
  uint32_t pad;
};

#define AYANA_SHSTATE_F_POINTS_CLOSED (1u << 0) /* see AYANA_ANDROID_MOUNTS in mount.h */

struct ayana_shstate_view {
  int      fd;
  uint32_t remap_lock;
  uint8_t *base;
  uint64_t mapped_size;
  uint64_t reserved_size;
};

struct ayana_shstate_syscalls {
  long nr_mmap;
  long nr_munmap;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ayana_sh_proc) == 64, "sh_proc size");
_Static_assert(sizeof(struct ayana_sh_vfd) == 152, "sh_vfd size");
_Static_assert(sizeof(struct ayana_sh_port) == 40, "sh_port size");
_Static_assert(sizeof(struct ayana_sh_unix) == 144, "sh_unix size");
_Static_assert(sizeof(struct ayana_shstate_header) <= 4096, "shstate header fits in 4K");
#endif

long ayana_shstate_attach(struct ayana_shstate_view *v,
                          int fd, uint64_t initial_size,
                          ayana_gate_fn gate,
                          const struct ayana_shstate_syscalls *nrs);

void ayana_shstate_detach(struct ayana_shstate_view *v,
                          ayana_gate_fn gate,
                          const struct ayana_shstate_syscalls *nrs);

void ayana_shstate_post_fork(struct ayana_shstate_view *v);
int  ayana_shstate_check_remap(struct ayana_shstate_view *v,
                               ayana_gate_fn gate,
                               const struct ayana_shstate_syscalls *nrs);

int  ayana_shstate_read_cell(const struct ayana_shstate_view *v,
                             uint32_t table_id,
                             uint32_t index,
                             void *out_buf,
                             uint32_t expected_cell_size);

/* The living process of `ns_pid` with the smallest number above `after_vpid`, in the group `pgid_virt`
 * unless that is 0. Going from one to the next visits each of them once, whatever changes meanwhile. */
int  ayana_shstate_next_proc(const struct ayana_shstate_view *v, uint32_t ns_pid,
                             uint32_t pgid_virt, uint32_t after_vpid,
                             struct ayana_sh_proc *out_proc);

int  ayana_shstate_find_vfd(const struct ayana_shstate_view *v, uint64_t cookie,
                            struct ayana_sh_vfd *out);

int  ayana_shstate_find_proc_by_vpid(const struct ayana_shstate_view *v,
                                     uint32_t pid_virt,
                                     struct ayana_sh_proc *out_proc);

int  ayana_shstate_find_proc_by_rpid(const struct ayana_shstate_view *v,
                                     uint32_t pid_real,
                                     struct ayana_sh_proc *out_proc);


/* Flags of the cgroup table, 0 while no cgroup was ever created. */
uint32_t ayana_shstate_cgroup_flags(const struct ayana_shstate_view *v);

int ayana_shstate_ports_nonempty(const struct ayana_shstate_view *v);
int ayana_shstate_port_has_virt(const struct ayana_shstate_view *v, uint16_t virt_port);
int ayana_shstate_port_has_real(const struct ayana_shstate_view *v, uint16_t real_port);
int ayana_shstate_port_v2r(const struct ayana_shstate_view *v, uint32_t ns_net,
                           uint32_t proto, int is_ipv6, const uint8_t *addr,
                           uint16_t virt_port, uint16_t *out_real_port);
int ayana_shstate_port_r2v(const struct ayana_shstate_view *v, uint32_t ns_net,
                           uint32_t proto, int is_ipv6, uint16_t real_port,
                           uint16_t *out_virt_port);


int ayana_shstate_unix_v2r(const struct ayana_shstate_view *v, uint32_t ns_net,
                           const char *virt_name, uint16_t virt_len,
                           char out_real[AYANA_UNIX_RNAME_MAX], uint16_t *out_real_len);
int ayana_shstate_unix_r2v(const struct ayana_shstate_view *v, uint32_t ns_net,
                           const char *real_name, uint16_t real_len,
                           char out_virt[AYANA_UNIX_VNAME_MAX], uint16_t *out_virt_len);

void ayana_shstate_writer_init(struct ayana_shstate_header *hdr,
                               uint64_t container_id,
                               uint64_t total_size);

void ayana_shstate_writer_config_table(struct ayana_shstate_header *hdr,
                                       uint32_t table_id,
                                       uint32_t cell_size,
                                       uint32_t capacity,
                                       uint64_t off0,
                                       uint64_t off1);

void *ayana_shstate_writer_begin_draft(uint8_t *rw_base,
                                       uint64_t rw_size,
                                       uint32_t table_id,
                                       uint32_t *out_draft_idx);

void *ayana_shstate_writer_begin_grow(uint8_t *rw_base, uint64_t rw_size,
                                      uint32_t table_id, uint32_t new_capacity,
                                      uint64_t new_off0, uint64_t new_off1,
                                      uint32_t *out_draft_idx);
void ayana_shstate_writer_commit_grow(struct ayana_shstate_header *hdr,
                                      uint32_t table_id, uint32_t draft_idx,
                                      uint32_t new_capacity, uint32_t new_count,
                                      uint64_t new_off0, uint64_t new_off1);
void ayana_shstate_writer_commit_draft(struct ayana_shstate_header *hdr,
                                       uint32_t table_id,
                                       uint32_t draft_idx,
                                       uint32_t new_count);

#endif /* AYANA_SHARED_STATE_H */
