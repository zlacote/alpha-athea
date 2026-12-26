/*
 * Network namespaces (execution-model 3.5). The first one is the phone's network. A further one is a loopback
 * interface and nothing else: its sockets are ones of the phone's loopback interface, each port of theirs is
 * another port there, and only what the namespace itself has given a port can be reached.
 *
 * A socket belongs to the namespace it was made in, wherever it is handed to, so it carries a label.
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#ifndef AYANA_NS_NET_H
#define AYANA_NS_NET_H

#include <stdint.h>
#include "ayana/cold.h"
#include "ayana/engine.h"
#include "ayana/keeper_ipc.h"
#include "ayana/shared_state.h"
#include "ayana/vfd.h"

/* The label is an option of sockets that says nothing at such values, that is kept with whoever has the
 * socket and that the connections a listening one takes have too. */
#define AYANA_NET_LABEL(ns)   ((AYANA_NET_LABEL_MAGIC << 48) | (uint64_t)(ns))
#define AYANA_NET_LOOSE       (1ULL << 32) /* this kernel does not let an app tie it to the loopback interface */

struct ayana_net_call {
  const struct ayana_shstate_view *sh;
  struct ayana_keeper_conn *kc;
  ayana_gate_fn gate;
  uint32_t pid_real, pid_virt;
  uint32_t ns;  /* of the calling process */
};

/* An address of IPv4 or IPv6 (one of IPv4 within IPv6 counts as the former), or 0. */
int ayana_net_parse(const uint8_t *sa, uint32_t len, int *is_v6, uint16_t *port, uint8_t addr[16], int *wildcard);
void ayana_net_put_port(uint8_t *sa, uint16_t port);
uint32_t ayana_net_proto(ayana_gate_fn gate, long fd); /* AYANA_PORT_PROTO_*, 0: neither */

/* The namespace of a socket. */
uint32_t ayana_net_of(const struct ayana_net_call *c, long fd);
/* A socket that has just been made, or that such a one was given. */
void ayana_net_mark(const struct ayana_net_call *c, long fd, uint32_t ns);

/* A socket of the network namespace that had the number `saved` when the snapshot was taken. */
void ayana_net_mark_back(const struct ayana_net_call *c, long fd, uint32_t saved);

/* Put in place of an address of the namespace `ns` (> 1) the one it is for the kernel: to bind the socket to,
 * or to reach (`send`: with this message only). The kernel's answer to a wrong one, or 0. */
long ayana_net_bind_to(const struct ayana_net_call *c, long fd, uint32_t ns, uint8_t *sa, uint32_t len);
long ayana_net_reach(const struct ayana_net_call *c, long fd, uint32_t ns, uint8_t *sa, uint32_t len, int send);

/* ioctl on network interfaces (SIOCGIFCONF aside) of `ns`; `r` is a struct ifreq. *done: 0 when it is not one. */
long ayana_net_ioctl(const struct ayana_net_call *c, uint32_t ns, uint32_t req, uint8_t r[40], int may_change, int *done);

/* An rtnetlink socket the keeper answers. */
long ayana_net_route_open(const struct ayana_net_call *c, uint32_t uid, uint32_t nr, int may_change);
long ayana_net_route_name(const struct ayana_net_call *c, uint64_t cookie, uint32_t number);
/* Is it one? Then *number is what it is called. */
int ayana_net_is_route(const struct ayana_net_call *c, long fd, uint64_t *cookie, uint32_t *number);

#endif
