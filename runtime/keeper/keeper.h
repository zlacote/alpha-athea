/*
 * Ayana native keeper daemon (execution-model 2.2, 3.6, 4.5, 4.9).
 */
#ifndef AYANA_KEEPER_H
#define AYANA_KEEPER_H

#include <stdint.h>

#define AYANA_KEEPER_STATE_SIZE        106496u
#define AYANA_KEEPER_INIT_PROCS        128u
#define AYANA_KEEPER_INIT_VFDS         64u
#define AYANA_KEEPER_INIT_PORTS        64u
#define AYANA_KEEPER_INIT_UNIX         32u
#define AYANA_KEEPER_INIT_WAITERS      32u

#define AYANA_KEEPER_HARD_MAX_PROCS    16384u
#define AYANA_KEEPER_HARD_MAX_VFDS     4096u
#define AYANA_KEEPER_HARD_MAX_PORTS    4096u
#define AYANA_KEEPER_HARD_MAX_UNIX     4096u
#define AYANA_KEEPER_HARD_MAX_WAITERS  4096u

#define AYANA_KEEPER_MAX_PROCS         AYANA_KEEPER_INIT_PROCS
#define AYANA_KEEPER_MAX_VFDS          AYANA_KEEPER_INIT_VFDS
#define AYANA_KEEPER_MAX_PORTS         AYANA_KEEPER_INIT_PORTS
#define AYANA_KEEPER_MAX_UNIX          AYANA_KEEPER_INIT_UNIX
#define AYANA_KEEPER_VFD_BUF           32768u
#define AYANA_KEEPER_MAX_CLIENTS       128u
#define AYANA_KEEPER_MAX_WAITERS       AYANA_KEEPER_INIT_WAITERS

struct ayana_keeper_cfg {
  const char *lock_path;
  const char *state_path;
  const char *sock_path;
  uint64_t    container_id;
  int         nonblock_lock;
  const char *dns_ip;
  uint16_t    dns_udp_port;
  uint16_t    dns_tcp_port;
  const char *root_path;
  uint32_t    max_procs;      /* optional cap on tracked procs (0 -> AYANA_KEEPER_HARD_MAX_PROCS) */
  int         hide_links;     /* as if the kernel did not tell of the network interfaces, for tests */
  int         control;        /* read orders of the app from standard input */
  int         test_hooks;     /* enable host-test ptrace fault/skew hooks (0 in production) */
};

int ayana_keeper_run(const struct ayana_keeper_cfg *cfg);

#endif /* AYANA_KEEPER_H */
