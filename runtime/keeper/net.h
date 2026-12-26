/* Networks of the container.
 *
 * The first one is the phone's. Android does not tell an app of the links (RTM_GETLINK is denied to it,
 * and so is binding such a socket), so what a program asks is answered here: the links from what may be
 * known, all else by the kernel. A further network is a loopback interface and nothing else, and all that
 * is asked of it is answered here. */
#ifndef AYANA_KEEPER_NET_H
#define AYANA_KEEPER_NET_H

#include <stddef.h>
#include <stdint.h>

struct net_asked {
  int      own;        /* a further network, not the phone's */
  int      may_change;
  uint32_t lo;         /* AYANA_NETNS_F_*: how its loopback interface is; an order changes it */
  uint32_t port;       /* the number of the asking socket */
  uint32_t uid;        /* whose it is */
  void   (*reply)(void *ud, const void *data, size_t n);
  void    *ud;
};

/* Answers what a program has sent to an rtnetlink socket. */
void net_answer(struct net_asked *a, const void *data, size_t n);

/* Does the kernel keep the links to itself? */
int net_links_hidden(void);

/* Is anybody using this port (AYANA_PORT_PROTO_*) or this abstract name of the phone? */
int net_port_used(uint32_t proto, uint16_t port);
int net_name_used(const char *name, size_t len);

#endif
