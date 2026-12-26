/*
 * Network namespaces: sockets of a further one on the phone's loopback interface (execution-model 3.5).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#include "ayana/ns_net.h"
#include "ayana/util.h"
#include "ayana/errno.h"
#include "syscall_nr_gen.h"

#define FAMILY_UNIX 1u
#define FAMILY_4    2u
#define FAMILY_6    10u

#define SOL_SOCKET_N       1
#define SO_PROTOCOL_N      38
#define SO_BINDTODEVICE_N  25
#define SOL_IPV6_N         41
#define IPV6_V6ONLY_N      26

static const struct ayana_vfd_syscalls g_nrs = { NR_GETSOCKOPT, NR_FSTAT, NR_SENDMSG, NR_RECVMSG };

static int all_zero(const uint8_t *p, uint32_t n) {
  while (n > 0u && p[n - 1u] == 0u) n--;
  return n == 0u;
}

int ayana_net_parse(const uint8_t *sa, uint32_t len, int *is_v6, uint16_t *port, uint8_t addr[16], int *wildcard) {
  uint16_t fam = 0u;
  if (len < 16u) return 0;
  ayana_memcpy(&fam, sa, 2u);
  ayana_memset(addr, 0, 16u);
  *port = (uint16_t)(((uint32_t)sa[2] << 8) | sa[3]);
  if (fam == FAMILY_4 || (fam == FAMILY_6 && len >= 28u && all_zero(sa + 8, 10u) && sa[18] == 0xffu && sa[19] == 0xffu)) {
    *is_v6 = 0;
    ayana_memcpy(addr, sa + (fam == FAMILY_4 ? 4u : 20u), 4u);
    *wildcard = all_zero(addr, 4u);
    return 1;
  }
  if (fam != FAMILY_6 || len < 28u) return 0;
  *is_v6 = 1;
  ayana_memcpy(addr, sa + 8u, 16u);
  *wildcard = all_zero(addr, 16u);
  return 1;
}

void ayana_net_put_port(uint8_t *sa, uint16_t port) {
  sa[2] = (uint8_t)(port >> 8);
  sa[3] = (uint8_t)port;
}

uint32_t ayana_net_proto(ayana_gate_fn gate, long fd) {
  int32_t proto = 0;
  uint32_t n = (uint32_t)sizeof(proto);
  if (gate(NR_GETSOCKOPT, fd, SOL_SOCKET_N, SO_PROTOCOL_N, (long)(uintptr_t)&proto, (long)(uintptr_t)&n, 0) != 0) return 0u;
  return (proto == 6 || proto == 262 /* MPTCP */) ? AYANA_PORT_PROTO_TCP : proto == 17 ? AYANA_PORT_PROTO_UDP : 0u;
}

static uint64_t label_of(const struct ayana_net_call *c, long fd) {
  uint64_t v = 0ULL;
  uint32_t n = (uint32_t)sizeof(v);
  if (c->gate(NR_GETSOCKOPT, fd, SOL_SOCKET_N, AYANA_COLD_LABEL_OPT, (long)(uintptr_t)&v, (long)(uintptr_t)&n, 0) != 0) return 0ULL;
  return n == sizeof(v) ? v : 0ULL;
}

uint32_t ayana_net_of(const struct ayana_net_call *c, long fd) {
  if ((ayana_shstate_flags(c->sh) & AYANA_SHSTATE_F_NETS) == 0u) return 1u;
  uint64_t v = label_of(c, fd);
  if ((v >> 48) == AYANA_NET_LABEL_MAGIC) return (uint32_t)v;
  return ((v >> 48) == AYANA_COLD_LABEL_MAGIC) ? c->ns : 1u; /* one of a pair says something else there */
}

void ayana_net_mark(const struct ayana_net_call *c, long fd, uint32_t ns) {
  uint64_t v = AYANA_NET_LABEL(ns);
  uint16_t sa[14];
  uint32_t n = (uint32_t)sizeof(sa);
  if (c->gate(NR_GETSOCKNAME, fd, (long)(uintptr_t)sa, (long)(uintptr_t)&n, 0, 0, 0) != 0) return;
  if ((sa[0] == FAMILY_4 || sa[0] == FAMILY_6) &&
      c->gate(NR_SETSOCKOPT, fd, SOL_SOCKET_N, SO_BINDTODEVICE_N, (long)(uintptr_t)"lo", 3, 0) != 0) {
    v |= AYANA_NET_LOOSE;
  }
  c->gate(NR_SETSOCKOPT, fd, SOL_SOCKET_N, AYANA_COLD_LABEL_OPT, (long)(uintptr_t)&v, sizeof(v), 0);
}

static __attribute__((noinline)) long net_rpc(const struct ayana_net_call *c, uint32_t op, uint64_t arg1, uint64_t arg2, uint64_t arg3,
                    struct ayana_keeper_rep *rep, int32_t *fd) {
  struct ayana_keeper_req req;
  struct ayana_keeper_msg_syscalls mnrs = { NR_SENDMSG, NR_RECVMSG };
  if (!c->kc || c->kc->fd < 0) return -E_NOSYS;
  ayana_memset(&req, 0, sizeof(req));
  ayana_memset(rep, 0, sizeof(*rep));
  req.op = AYANA_KOP_NET;
  req.pid_real = c->pid_real;
  req.pid_virt = c->pid_virt;
  req.arg0 = op;
  req.arg1 = arg1;
  req.arg2 = arg2;
  req.arg3 = arg3;
  return ayana_keeper_conn_rpc_io(c->kc, &req, NULL, 0u, rep, NULL, 0u, NULL, fd, c->gate, &mnrs);
}

void ayana_net_mark_back(const struct ayana_net_call *c, long fd, uint32_t saved) {
  struct ayana_keeper_rep rep;
  if (net_rpc(c, AYANA_NETOP_BACK, saved, 0ULL, 0ULL, &rep, NULL) >= 0 && rep.val0 > 1ULL) ayana_net_mark(c, fd, (uint32_t)rep.val0);
}

static __attribute__((noinline)) uint32_t loopback(const struct ayana_net_call *c, uint32_t ns) {
  struct ayana_sh_ns row;
  return ayana_shstate_find_ns(c->sh, ns, &row) ? row.flags : 0u;
}

/* Is it an address of the loopback interface? */
static int is_near(int is_v6, const uint8_t *addr, int wildcard) {
  return wildcard || (is_v6 ? all_zero(addr, 15u) && addr[15] == 1u : addr[0] == 127u);
}

/* The phone's port behind *port of `ns`, which gets one if it has none yet. */
static __attribute__((noinline)) long real_port(const struct ayana_net_call *c, uint32_t ns, uint32_t proto, uint16_t *port, uint16_t *real) {
  struct ayana_keeper_rep rep;
  *real = *port ? ayana_shstate_net_port(c->sh, ns, proto, *port, 0) : 0u;
  if (*real != 0u) return 0;
  long r = net_rpc(c, AYANA_NETOP_PORT, ns, (uint64_t)proto | ((uint64_t)*port << 16), 0ULL, &rep, NULL);
  if (r < 0) return r;
  *port = (uint16_t)rep.val0;
  *real = (uint16_t)rep.val1;
  return 0;
}

long ayana_net_bind_to(const struct ayana_net_call *c, long fd, uint32_t ns, uint8_t *sa, uint32_t len) {
  static const uint8_t mapped[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1 };
  int is_v6 = 0, wild = 0;
  uint16_t port = 0u, real = 0u;
  uint8_t addr[16];
  if (!ayana_net_parse(sa, len, &is_v6, &port, addr, &wild)) return 0;
  const int many = is_v6 ? addr[0] == 0xffu : (addr[0] & 0xf0u) == 0xe0u;
  if (!many && (!is_near(is_v6, addr, wild) || (is_v6 && !wild && (loopback(c, ns) & AYANA_NETNS_F_LO_V6) == 0u))) return -E_ADDRNOTAVAIL;
  const uint32_t proto = ayana_net_proto(c->gate, fd);
  if (proto == 0u) return 0;
  long r = real_port(c, ns, proto, &port, &real);
  if (r < 0) return r;
  ayana_net_put_port(sa, real);
  if (wild && (label_of(c, fd) & AYANA_NET_LOOSE) != 0ULL) { /* nobody from outside is to come in */
    int32_t only = 0;
    uint32_t n = (uint32_t)sizeof(only);
    if (is_v6) c->gate(NR_GETSOCKOPT, fd, SOL_IPV6_N, IPV6_V6ONLY_N, (long)(uintptr_t)&only, (long)(uintptr_t)&n, 0);
    if (!is_v6) ayana_memcpy(sa + (len >= 28u ? 20u : 4u), mapped + 12, 4u);
    else if (only) sa[23] = 1u;
    else ayana_memcpy(sa + 8, mapped, 16u);
  }
  return 0;
}

/* Datagrams are answered to the port they come from, so that has to be one of the namespace, too. */
static __attribute__((noinline))
long give_port(const struct ayana_net_call *c, long fd, uint32_t ns) {
  uint8_t sa[28];
  uint32_t n = (uint32_t)sizeof(sa);
  if (c->gate(NR_GETSOCKNAME, fd, (long)(uintptr_t)sa, (long)(uintptr_t)&n, 0, 0, 0) != 0 || n < 16u || sa[2] != 0u || sa[3] != 0u) return 0;
  long r = ayana_net_bind_to(c, fd, ns, sa, n);
  return r < 0 ? r : c->gate(NR_BIND, fd, (long)(uintptr_t)sa, (long)n, 0, 0, 0);
}

long ayana_net_reach(const struct ayana_net_call *c, long fd, uint32_t ns, uint8_t *sa, uint32_t len, int send) {
  int is_v6 = 0, wild = 0;
  uint16_t port = 0u, real = 0u;
  uint8_t addr[16];
  if (!ayana_net_parse(sa, len, &is_v6, &port, addr, &wild)) return 0;
  const uint32_t lo = loopback(c, ns);
  if (is_v6 && (lo & AYANA_NETNS_F_LO_V6) == 0u) return -E_ADDRNOTAVAIL;
  if (!is_near(is_v6, addr, wild) || (!is_v6 && (lo & AYANA_NETNS_F_LO_UP) == 0u && !(wild && send))) return -E_NETUNREACH;
  const uint32_t proto = ayana_net_proto(c->gate, fd);
  if (proto == 0u) return 0;
  if (proto == AYANA_PORT_PROTO_UDP) {
    long r = give_port(c, fd, ns);
    if (r < 0) return r;
  }
  if (port == 0u) return 0;
  /* A port nobody has given out yet gets one where nobody listens, and the kernel says so. */
  if (real_port(c, ns, proto, &port, &real) < 0) return -E_CONNREFUSED;
  ayana_net_put_port(sa, real);
  return 0;
}

long ayana_net_ioctl(const struct ayana_net_call *c, uint32_t ns, uint32_t req, uint8_t r[40], int may_change, int *done) {
  static const uint8_t home[16] = { FAMILY_4, 0, 0, 0, 127, 0, 0, 1 };
  struct ayana_keeper_rep rep;
  const uint32_t lo = loopback(c, ns);
  uint8_t *v = r + 16;
  uint32_t n = 0u;
  *done = 1;
  if (req == 0x8910u /* SIOCGIFNAME */) {
    ayana_memcpy(&n, v, 4u);
    if (n != 1u) return -E_NODEV;
    ayana_memset(r, 0, 16u);
    r[0] = 'l'; r[1] = 'o';
    return 0;
  }
  if (req < 0x8913u || req > 0x8948u) { *done = 0; return 0; }
  r[15] = 0u;
  if (ayana_strcmp((const char *)r, "lo") != 0) return -E_NODEV;
  const int asks = req == 0x8913u || req == 0x8915u || req == 0x8917u || req == 0x8919u || req == 0x891bu || req == 0x891du ||
                   req == 0x8921u || req == 0x8927u || req == 0x8933u || req == 0x8942u;
  if (asks) {
    if ((req == 0x8915u || req == 0x8917u || req == 0x8919u || req == 0x891bu) && (lo & AYANA_NETNS_F_LO_V4) == 0u) return -E_ADDRNOTAVAIL;
    ayana_memset(v, 0, 24u);
  }
  switch (req) {
    case 0x8913u: v[0] = (lo & AYANA_NETNS_F_LO_UP) ? 0x49u : 0x08u; return 0; /* flags */
    case 0x8915u: case 0x8917u: ayana_memcpy(v, home, 16u); return 0; /* address, the other end's */
    case 0x8919u: v[0] = FAMILY_4; return 0; /* to reach all */
    case 0x891bu: v[0] = FAMILY_4; v[4] = 255u; return 0; /* mask */
    case 0x891du: return 0; /* metric */
    case 0x8921u: v[2] = 1u; return 0; /* longest packet: 65536 */
    case 0x8927u: v[0] = 0x04u; v[1] = 0x03u; return 0; /* ARPHRD_LOOPBACK, all zeroes */
    case 0x8933u: v[0] = 1u; return 0; /* number */
    case 0x8942u: v[0] = 0xe8u; v[1] = 0x03u; return 0; /* queue: 1000 */
    case 0x8914u: /* set flags */
      if (!may_change) return -E_PERM;
      return net_rpc(c, AYANA_NETOP_LO, ns, v[0] & 1u, 0ULL, &rep, NULL);
    default:
      return may_change ? -E_OPNOTSUPP : -E_PERM;
  }
}

long ayana_net_route_open(const struct ayana_net_call *c, uint32_t uid, uint32_t nr, int may_change) {
  struct ayana_keeper_rep rep;
  int32_t fd = -1;
  long r = net_rpc(c, AYANA_NETOP_ROUTE, c->ns, (may_change ? 1ULL : 0ULL) | ((uint64_t)uid << 32), nr, &rep, &fd);
  return r < 0 ? r : fd >= 0 ? (long)fd : -E_NOMEM;
}

long ayana_net_route_name(const struct ayana_net_call *c, uint64_t cookie, uint32_t number) {
  struct ayana_keeper_rep rep;
  return net_rpc(c, AYANA_NETOP_NAME, cookie, number, 0ULL, &rep, NULL);
}

int ayana_net_is_route(const struct ayana_net_call *c, long fd, uint64_t *cookie, uint32_t *number) {
  struct ayana_sh_vfd v;
  if ((ayana_shstate_flags(c->sh) & AYANA_SHSTATE_F_ROUTES) == 0u ||
      !ayana_vfd_lookup(c->sh, (int)fd, &v, c->gate, g_nrs.nr_getsockopt, g_nrs.nr_fstat) || v.kind != AYANA_VFD_KIND_ROUTE) return 0;
  *cookie = v.cookie;
  *number = v.flags;
  return 1;
}
