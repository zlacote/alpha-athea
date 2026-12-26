#define _GNU_SOURCE
#include "net.h"

#include <errno.h>
#include <linux/fib_rules.h>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "ayana/shared_state.h"

#define NET_MTU     65536u
#define LINK_LOWER_UP 0x10000u /* <linux/if.h> does not go with <net/if.h> */
#define LINKS_MAX   1024u /* interfaces are numbered from 1 on */

/* What is on its way back. libc reads it a page at a time. */
struct out {
  struct net_asked *a;
  const struct nlmsghdr *to;
  const char *why; /* what is wrong, in words */
  size_t   n, last;
  uint8_t  b[3600] __attribute__((aligned(4)));
};

static void out_flush(struct out *o) {
  if (o->n != 0u) o->a->reply(o->a->ud, o->b, o->n);
  o->n = 0u;
}

/* One message; its attributes follow with out_attr(). */
static void *out_msg(struct out *o, uint16_t type, uint16_t flags, size_t body) {
  if (o->n + 700u > sizeof(o->b)) out_flush(o); /* none is longer */
  struct nlmsghdr h = { (uint32_t)(NLMSG_HDRLEN + body), type, flags, o->to->nlmsg_seq, o->a->port };
  o->last = o->n;
  memcpy(o->b + o->n, &h, sizeof(h));
  memset(o->b + o->n + NLMSG_HDRLEN, 0, NLMSG_ALIGN(body));
  o->n += NLMSG_HDRLEN + NLMSG_ALIGN(body);
  return o->b + o->last + NLMSG_HDRLEN;
}

static void out_attr(struct out *o, uint16_t type, const void *v, size_t n) {
  struct rtattr r = { (uint16_t)RTA_LENGTH(n), type };
  if (o->n + RTA_SPACE(n) > sizeof(o->b)) return;
  memcpy(o->b + o->n, &r, sizeof(r));
  memset(o->b + o->n + RTA_LENGTH(0), 0, RTA_SPACE(n) - RTA_LENGTH(0));
  memcpy(o->b + o->n + RTA_LENGTH(0), v, n);
  o->n += RTA_SPACE(n);
  uint32_t len = (uint32_t)(o->n - o->last);
  memcpy(o->b + o->last, &len, sizeof(len));
}

static void out_u32(struct out *o, uint16_t type, uint32_t v) { out_attr(o, type, &v, sizeof(v)); }
static void out_u8(struct out *o, uint16_t type, uint8_t v) { out_attr(o, type, &v, sizeof(v)); }
static void out_str(struct out *o, uint16_t type, const char *s) { out_attr(o, type, s, strlen(s) + 1u); }

static void out_status(struct out *o, int err) {
  struct nlmsgerr e = { err, *o->to };
  /* What went wrong is told with the message it is about. */
  const size_t all = o->to->nlmsg_len - NLMSG_HDRLEN, room = sizeof(o->b) - NLMSG_HDRLEN - sizeof(e) - 100u;
  const size_t body = (err && all <= room) ? all : 0u;
  out_flush(o);
  uint8_t *at = (uint8_t *)out_msg(o, NLMSG_ERROR, (uint16_t)((body == all ? 0u : NLM_F_CAPPED) | (o->why ? NLM_F_ACK_TLVS : 0u)), sizeof(e) + body);
  memcpy(at, &e, sizeof(e));
  memcpy(at + sizeof(e), (const uint8_t *)o->to + NLMSG_HDRLEN, body);
  if (o->why) out_str(o, NLMSGERR_ATTR_MSG, o->why);
}

static void out_done(struct out *o) { (void)out_msg(o, NLMSG_DONE, NLM_F_MULTI, sizeof(int)); }

/* ---- the links ---------------------------------------------------------- */

struct link {
  int      index;
  char     name[IFNAMSIZ];
  uint32_t flags, mtu, queue, lo;
};

static void out_link(struct out *o, const struct link *l, uint16_t flags) {
  static const uint8_t none[6];
  const int up = (l->flags & IFF_UP) != 0u, lo = (l->flags & IFF_LOOPBACK) != 0u;
  const int ether = !lo && (l->flags & IFF_BROADCAST) != 0u;
  struct ifinfomsg *m = (struct ifinfomsg *)out_msg(o, RTM_NEWLINK, flags, sizeof(*m));
  m->ifi_type = lo ? ARPHRD_LOOPBACK : ether ? ARPHRD_ETHER : ARPHRD_NONE;
  m->ifi_index = l->index;
  m->ifi_flags = l->flags;
  out_str(o, IFLA_IFNAME, l->name);
  out_u32(o, IFLA_TXQLEN, l->queue);
  out_u8(o, IFLA_OPERSTATE, !up ? 2u /* down */ : (lo || !(l->flags & IFF_RUNNING)) ? 0u /* unknown */ : 6u /* up */);
  out_u8(o, IFLA_LINKMODE, 0u);
  out_u32(o, IFLA_MTU, l->mtu);
  out_u32(o, IFLA_GROUP, 0u);
  out_u32(o, IFLA_PROMISCUITY, 0u);
  out_u32(o, IFLA_NUM_TX_QUEUES, 1u);
  out_u32(o, IFLA_NUM_RX_QUEUES, 1u);
  out_u8(o, IFLA_CARRIER, (l->flags & LINK_LOWER_UP) || lo ? 1u : 0u);
  out_str(o, IFLA_QDISC, (up || (o->a->own && (o->a->lo & AYANA_NETNS_F_LO_V4))) ? "noqueue" : "noop"); /* noop until it is first up */
  if (lo) {
    struct rtnl_link_stats64 s64;
    struct rtnl_link_stats s;
    memset(&s64, 0, sizeof(s64));
    memset(&s, 0, sizeof(s));
    out_attr(o, IFLA_STATS64, &s64, sizeof(s64));
    out_attr(o, IFLA_STATS, &s, sizeof(s));
  }
  if (lo || ether) { /* Android tells nobody the address of the phone's hardware */
    out_attr(o, IFLA_ADDRESS, none, sizeof(none));
    out_attr(o, IFLA_BROADCAST, none, sizeof(none));
  }
}

static int link_at(const struct net_asked *a, int s, int index, struct link *l) {
  struct ifreq r;
  memset(l, 0, sizeof(*l));
  l->index = index;
  if (a->own) {
    if (index != 1) return 0;
    strcpy(l->name, "lo");
    l->flags = IFF_LOOPBACK | ((a->lo & AYANA_NETNS_F_LO_UP) ? IFF_UP | IFF_RUNNING | LINK_LOWER_UP : 0u);
    l->mtu = NET_MTU;
    l->queue = 1000u;
    return 1;
  }
  memset(&r, 0, sizeof(r));
  r.ifr_ifindex = index;
  if (ioctl(s, SIOCGIFNAME, &r) != 0) return 0;
  memcpy(l->name, r.ifr_name, IFNAMSIZ);
  l->name[IFNAMSIZ - 1u] = '\0';
  if (ioctl(s, SIOCGIFFLAGS, &r) == 0) l->flags = (uint16_t)r.ifr_flags;
  if (l->flags & IFF_RUNNING) l->flags |= LINK_LOWER_UP;
  if (ioctl(s, SIOCGIFMTU, &r) == 0) l->mtu = (uint32_t)r.ifr_mtu;
  if (ioctl(s, SIOCGIFTXQLEN, &r) == 0) l->queue = (uint32_t)r.ifr_qlen;
  return 1;
}

static const void *attr_of(const struct nlmsghdr *h, size_t body, uint16_t type, size_t *n) {
  const uint8_t *p = (const uint8_t *)h + NLMSG_HDRLEN + NLMSG_ALIGN(body), *end = (const uint8_t *)h + h->nlmsg_len;
  while (p + sizeof(struct rtattr) <= end) {
    struct rtattr r;
    memcpy(&r, p, sizeof(r));
    if (r.rta_len < sizeof(r) || r.rta_len > end - p) break;
    if ((r.rta_type & NLA_TYPE_MASK) == type) { *n = r.rta_len - sizeof(r); return p + RTA_LENGTH(0); }
    p += RTA_ALIGN(r.rta_len);
  }
  return NULL;
}

/* Which one a message about a link means; 0: none it names, or none there. */
static int link_meant(const struct net_asked *a, int s, const struct nlmsghdr *h, struct link *l) {
  struct ifinfomsg m;
  size_t n = 0u;
  char want[IFNAMSIZ];
  memset(&m, 0, sizeof(m));
  if (h->nlmsg_len >= NLMSG_LENGTH(sizeof(m))) memcpy(&m, NLMSG_DATA(h), sizeof(m));
  if (m.ifi_index > 0) return link_at(a, s, m.ifi_index, l);
  const char *name = (const char *)attr_of(h, sizeof(m), IFLA_IFNAME, &n);
  if (!name) name = (const char *)attr_of(h, sizeof(m), IFLA_ALT_IFNAME, &n);
  if (!name || n == 0u || n > IFNAMSIZ) return 0;
  memset(want, 0, sizeof(want));
  memcpy(want, name, n < sizeof(want) ? n : sizeof(want) - 1u);
  for (int i = 1; i <= (int)LINKS_MAX; i++) if (link_at(a, s, i, l) && strcmp(l->name, want) == 0) return 1;
  return 0;
}

static void get_links(struct out *o) {
  struct link l;
  int s = o->a->own ? -1 : socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if ((o->to->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP) {
    for (int i = 1; i <= (int)LINKS_MAX; i++) if (link_at(o->a, s, i, &l)) out_link(o, &l, NLM_F_MULTI);
    out_done(o);
  } else if (link_meant(o->a, s, o->to, &l)) {
    out_link(o, &l, 0u);
  } else {
    out_status(o, -ENODEV);
  }
  if (s >= 0) close(s);
}

/* ---- a network of its own ----------------------------------------------- */

static void out_addr(struct out *o, int family, uint16_t flags) {
  uint8_t ip[16] = { 0 };
  const size_t n = family == AF_INET ? 4u : 16u;
  const struct ifa_cacheinfo ever = { 0xffffffffu, 0xffffffffu, 0u, 0u };
  struct ifaddrmsg *m = (struct ifaddrmsg *)out_msg(o, RTM_NEWADDR, flags, sizeof(*m));
  m->ifa_family = (uint8_t)family;
  m->ifa_prefixlen = family == AF_INET ? 8u : 128u;
  m->ifa_flags = IFA_F_PERMANENT;
  m->ifa_scope = RT_SCOPE_HOST;
  m->ifa_index = 1u;
  if (family == AF_INET) ip[0] = 127u;
  ip[n - 1u] = 1u;
  out_attr(o, IFA_ADDRESS, ip, n);
  if (family == AF_INET) {
    out_attr(o, IFA_LOCAL, ip, n);
    out_str(o, IFA_LABEL, "lo");
  }
  out_u32(o, IFA_FLAGS, IFA_F_PERMANENT);
  out_attr(o, IFA_CACHEINFO, &ever, sizeof(ever));
}

static void get_addrs(struct out *o) {
  const uint8_t family = o->to->nlmsg_len > NLMSG_HDRLEN ? *(const uint8_t *)NLMSG_DATA(o->to) : 0u;
  if ((o->a->lo & AYANA_NETNS_F_LO_V4) && (family == AF_UNSPEC || family == AF_INET)) out_addr(o, AF_INET, NLM_F_MULTI);
  if ((o->a->lo & AYANA_NETNS_F_LO_V6) && (family == AF_UNSPEC || family == AF_INET6)) out_addr(o, AF_INET6, NLM_F_MULTI);
  out_done(o);
}

/* The way to one address, for "ip route get". */
static int get_route(struct out *o) {
  const struct nlmsghdr *h = o->to;
  struct rtmsg r;
  size_t n = 0u;
  if (h->nlmsg_len < NLMSG_LENGTH(sizeof(r))) return -EINVAL;
  memcpy(&r, NLMSG_DATA(h), sizeof(r));
  const uint8_t *ip = (const uint8_t *)attr_of(h, sizeof(r), RTA_DST, &n);
  const int four = r.rtm_family == AF_INET && n == 4u && ip[0] == 127u;
  if (!ip || (four ? !(o->a->lo & AYANA_NETNS_F_LO_UP)
                   : !(o->a->lo & AYANA_NETNS_F_LO_V6) || n != 16u || memcmp(ip, &in6addr_loopback, 16u) != 0)) {
    return -ENETUNREACH;
  }
  struct rtmsg *m = (struct rtmsg *)out_msg(o, RTM_NEWROUTE, 0u, sizeof(*m));
  m->rtm_family = r.rtm_family;
  m->rtm_dst_len = (uint8_t)(n * 8u);
  m->rtm_table = four ? RT_TABLE_MAIN : RT_TABLE_LOCAL; /* the kernel says so, too */
  m->rtm_type = RTN_LOCAL;
  m->rtm_flags = four ? RTM_F_CLONED : 0u;
  out_u32(o, RTA_TABLE, m->rtm_table);
  out_attr(o, RTA_DST, ip, n);
  out_u32(o, RTA_OIF, 1u);
  out_attr(o, RTA_PREFSRC, four ? (const uint8_t *)"\x7f\0\0\1" : ip, n);
  if (four) out_u32(o, RTA_UID, o->a->uid);
  return 1;
}

/* Which tables are looked into, in the order every network starts with. */
static void get_rules(struct out *o) {
  static const uint32_t rules[3][2] = { { 0u, RT_TABLE_LOCAL }, { 32766u, RT_TABLE_MAIN }, { 32767u, RT_TABLE_DEFAULT } };
  const uint8_t asked = o->to->nlmsg_len > NLMSG_HDRLEN ? *(const uint8_t *)NLMSG_DATA(o->to) : 0u;
  for (int six = 0; six < 2; six++) {
    if (asked != AF_UNSPEC && asked != (six ? AF_INET6 : AF_INET)) continue;
    for (int i = 0; i < (six ? 2 : 3); i++) {
      struct fib_rule_hdr *m = (struct fib_rule_hdr *)out_msg(o, RTM_NEWRULE, NLM_F_MULTI, sizeof(*m));
      m->family = six ? AF_INET6 : AF_INET;
      m->table = (uint8_t)rules[i][1];
      m->action = FR_ACT_TO_TBL;
      if (i != 0) out_u32(o, FRA_PRIORITY, rules[i][0]);
      out_u32(o, FRA_TABLE, rules[i][1]);
    }
  }
  out_done(o);
}

static int set_link(struct out *o, const struct nlmsghdr *h) {
  struct net_asked *a = o->a;
  struct ifinfomsg m;
  struct link l;
  if (h->nlmsg_len < NLMSG_LENGTH(sizeof(m))) return -EINVAL;
  memcpy(&m, NLMSG_DATA(h), sizeof(m));
  if (!link_meant(a, -1, h, &l)) {
    if (h->nlmsg_type != RTM_NEWLINK || !(h->nlmsg_flags & NLM_F_CREATE)) return -ENODEV;
    o->why = "Unknown device type";
    return -EOPNOTSUPP;
  }
  if (h->nlmsg_type == RTM_DELLINK) return -EOPNOTSUPP;
  if ((h->nlmsg_flags & NLM_F_EXCL) != 0u) return -EEXIST;
  const uint32_t all = m.ifi_change ? m.ifi_change : 0xffffffffu;
  if ((all & IFF_UP) != 0u && (m.ifi_change | m.ifi_flags) != 0u) a->lo = ayana_net_lo_set(a->lo, (m.ifi_flags & IFF_UP) != 0u);
  return 0;
}

static int set_addr(struct out *o, const struct nlmsghdr *h) {
  struct net_asked *a = o->a;
  struct ifaddrmsg m;
  size_t n = 0u;
  if (h->nlmsg_len < NLMSG_LENGTH(sizeof(m))) return -EINVAL;
  memcpy(&m, NLMSG_DATA(h), sizeof(m));
  if (m.ifa_index != 1u) return -ENODEV;
  const uint8_t *ip = (const uint8_t *)attr_of(h, sizeof(m), IFA_LOCAL, &n);
  if (!ip) ip = (const uint8_t *)attr_of(h, sizeof(m), IFA_ADDRESS, &n);
  if (!ip) return -EINVAL;
  uint32_t which = 0u;
  if (m.ifa_family == AF_INET && n == 4u && memcmp(ip, "\x7f\0\0\1", 4u) == 0) which = AYANA_NETNS_F_LO_V4;
  if (m.ifa_family == AF_INET6 && n == 16u && memcmp(ip, &in6addr_loopback, 16u) == 0) which = AYANA_NETNS_F_LO_V6;
  if (h->nlmsg_type == RTM_DELADDR) {
    if (which == 0u || !(a->lo & which)) return -EADDRNOTAVAIL;
    a->lo &= ~which;
    return 0;
  }
  if (which == 0u) return -EOPNOTSUPP; /* it could not be reached for real */
  if (a->lo & which) {
    if (h->nlmsg_flags & NLM_F_REPLACE) return 0;
    o->why = which == AYANA_NETNS_F_LO_V4 ? "ipv4: Address already assigned" : "ipv6: address already assigned";
    return -EEXIST;
  }
  a->lo |= which;
  return 0;
}

static int own_answer(struct out *o) {
  struct net_asked *a = o->a;
  const struct nlmsghdr *h = o->to;
  const int dump = (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
  if (((h->nlmsg_type - RTM_BASE) & 3) != 2 && !a->may_change) return -EPERM;
  switch (h->nlmsg_type) {
    case RTM_GETLINK: get_links(o); return 1;
    case RTM_GETADDR: if (dump) { get_addrs(o); return 1; } return -EOPNOTSUPP;
    case RTM_GETROUTE: if (!dump) return get_route(o); break;
    case RTM_NEWLINK: case RTM_SETLINK: case RTM_DELLINK: return set_link(o, h);
    case RTM_NEWADDR: case RTM_DELADDR: return set_addr(o, h);
    case RTM_GETRULE: if (dump) { get_rules(o); return 1; } return -EOPNOTSUPP;
    case RTM_NEWROUTE: o->why = "Nexthop has invalid gateway"; return -ENETUNREACH;
    case RTM_DELROUTE: return -ESRCH;
    default: break;
  }
  if (((h->nlmsg_type - RTM_BASE) & 3) != 2 || !dump) return -EOPNOTSUPP;
  out_done(o); /* neither neighbours nor queues */
  return 1;
}

/* ---- the phone's network ------------------------------------------------ */

static int route_socket(void) {
  const struct timeval tv = { 0, 500000 };
  int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  if (s >= 0) (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  return s;
}

/* The kernel answers, as if the program had asked it. */
static int pass_on(struct out *o) {
  const struct sockaddr_nl to = { .nl_family = AF_NETLINK };
  union { struct nlmsghdr h; uint8_t b[32768]; } in;
  int s = route_socket(), r = 1;
  if (s < 0) return -errno;
  if (sendto(s, o->to, o->to->nlmsg_len, 0, (const struct sockaddr *)&to, sizeof(to)) < 0) r = -errno;
  for (int more = 1; more && r == 1;) {
    ssize_t n = recv(s, &in, sizeof(in), 0);
    if (n <= 0) { r = n < 0 ? -errno : -EIO; break; }
    more = 0;
    for (size_t at = 0u; at + NLMSG_HDRLEN <= (size_t)n;) {
      struct nlmsghdr *h = (struct nlmsghdr *)(void *)(in.b + at);
      if (h->nlmsg_len < NLMSG_HDRLEN || h->nlmsg_len > (size_t)n - at) break;
      h->nlmsg_pid = o->a->port;
      more = (h->nlmsg_flags & NLM_F_MULTI) != 0u && h->nlmsg_type != NLMSG_DONE;
      at += NLMSG_ALIGN(h->nlmsg_len);
    }
    o->a->reply(o->a->ud, in.b, (size_t)n);
  }
  close(s);
  return r;
}

void net_answer(struct net_asked *a, const void *data, size_t n) {
  static struct out o; /* only one thread answers */
  size_t at = 0u;
  o.a = a;
  o.n = 0u;
  while (at + NLMSG_HDRLEN <= n) {
    const struct nlmsghdr *h = (const struct nlmsghdr *)(const void *)((const uint8_t *)data + at);
    if (h->nlmsg_len < NLMSG_HDRLEN || h->nlmsg_len > n - at) return;
    at += NLMSG_ALIGN(h->nlmsg_len);
    if (!(h->nlmsg_flags & NLM_F_REQUEST) || h->nlmsg_type < RTM_BASE) {
      if (h->nlmsg_flags & NLM_F_ACK) { o.to = h; o.why = NULL; out_status(&o, 0); out_flush(&o); }
      continue;
    }
    o.to = h;
    o.why = NULL;
    int r;
    if (a->own) r = own_answer(&o);
    else if (h->nlmsg_type == RTM_GETLINK) { get_links(&o); r = 1; }
    else r = ((h->nlmsg_type - RTM_BASE) & 3) == 2 ? pass_on(&o) : -EPERM;
    if (r < 0 || (r == 0 && (h->nlmsg_flags & NLM_F_ACK))) out_status(&o, r);
    out_flush(&o);
  }
}

int net_links_hidden(void) {
  struct { struct nlmsghdr h; struct ifinfomsg m; } q;
  int s = route_socket(), hidden = 0;
  if (s < 0) return 1;
  memset(&q, 0, sizeof(q));
  q.h.nlmsg_len = sizeof(q);
  q.h.nlmsg_type = RTM_GETLINK;
  q.h.nlmsg_flags = NLM_F_REQUEST;
  q.m.ifi_index = 1;
  if (send(s, &q, sizeof(q), 0) < 0) {
    hidden = 1;
  } else {
    union { struct nlmsghdr h; uint8_t b[4096]; } in;
    ssize_t n = recv(s, &in, sizeof(in), 0);
    int err = 0;
    if (n >= (ssize_t)NLMSG_LENGTH(sizeof(err)) && in.h.nlmsg_type == NLMSG_ERROR) memcpy(&err, NLMSG_DATA(&in.h), sizeof(err));
    hidden = n <= 0 || err == -EACCES || err == -EPERM;
  }
  close(s);
  return hidden;
}

/* ---- ports and names ---------------------------------------------------- */

int net_port_used(uint32_t proto, uint16_t port) {
  const int type = (proto == AYANA_PORT_PROTO_UDP ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC, no = 0;
  struct sockaddr_in6 six = { .sin6_family = AF_INET6, .sin6_port = htons(port) };
  struct sockaddr_in four = { .sin_family = AF_INET, .sin_port = htons(port) };
  int r = -1, s = socket(AF_INET6, type, 0);
  if (s >= 0) { /* with IPv4 in it */
    (void)setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no));
    r = bind(s, (struct sockaddr *)&six, sizeof(six)) == 0 ? 0 : errno == EADDRINUSE ? 1 : -1;
    close(s);
  }
  if (r < 0 && (s = socket(AF_INET, type, 0)) >= 0) {
    r = bind(s, (struct sockaddr *)&four, sizeof(four)) != 0 && errno == EADDRINUSE;
    close(s);
  }
  return r > 0;
}

int net_name_used(const char *name, size_t len) {
  static const int types[3] = { SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET };
  struct sockaddr_un un = { .sun_family = AF_UNIX };
  int used = 0;
  if (len + 1u > sizeof(un.sun_path)) return 0;
  memcpy(un.sun_path + 1, name, len);
  for (int i = 0; i < 3 && !used; i++) {
    int s = socket(AF_UNIX, types[i] | SOCK_CLOEXEC, 0);
    if (s < 0) continue;
    used = bind(s, (struct sockaddr *)&un, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + len)) != 0 && errno == EADDRINUSE;
    close(s);
  }
  return used;
}
