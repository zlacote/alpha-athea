/*
 * Host end-to-end tests for Milestone 1, Step 4 (native keeper + runtime VFD/IPC):
 *   1. Keeper flock election, nonblock contention, and instant standby takeover
 *      after SIGKILL of active keeper (generation increments, state preserved).
 *   2. Single-writer active/draft shared state: PROC_FORK registration +
 *      pidfd automatic death detection -> ZOMBIE | CLEANED.
 *   3. Dedicated ptrace tracer thread (PTRACE_SEIZE + PTRACE_O_TRACEEXIT):
 *      robust mutex in shared memory marked FUTEX_OWNER_DIED on SIGKILL +
 *      WAIT_CLEANUP synchronisation.
 *   4. Generated /proc virtual descriptors (4.9): VFD_OPEN via SCM_RIGHTS,
 *      SO_COOKIE lookup in AYANA_TBL_VFDS, VFD_READ / VFD_LSEEK(0) refresh /
 *      VFD_STAT, dup() lifetime preservation, and EPOLLHUP release on last close.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/futex.h>

#include "ayana/keeper_ipc.h"
#include "ayana/shared_state.h"
#include "ayana/vfd.h"

#ifndef FUTEX_OWNER_DIED
#define FUTEX_OWNER_DIED 0x40000000u
#endif
#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER 0x59616d61
#endif

static int read_yama_ptrace_scope(void) {
  int fd = open("/proc/sys/kernel/yama/ptrace_scope", O_RDONLY);
  if (fd < 0) return 0;
  char b[16] = {0};
  ssize_t n = read(fd, b, sizeof(b) - 1u);
  close(fd);
  return (n > 0) ? atoi(b) : 0;
}

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *label, int cond) {
  g_checks++;
  if (!cond) {
    if (g_failures < 25) fprintf(stderr, "  FAIL %s\n", label);
    g_failures++;
  }
}

static long host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(nr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static pid_t spawn_keeper_ex(const char *kbin, const char *lock_p, const char *state_p,
                             const char *sock_p, int nonblock, const char *root_p) {
  pid_t p = fork();
  if (p == 0) {
    if (nonblock) {
      execl(kbin, "ayana-keeper", "--lock", lock_p, "--state", state_p,
            "--sock", sock_p, "--nonblock", (char *)NULL);
    } else if (root_p) {
      execl(kbin, "ayana-keeper", "--lock", lock_p, "--state", state_p,
            "--sock", sock_p, "--root", root_p, "--container-id", "42", (char *)NULL);
    } else {
      execl(kbin, "ayana-keeper", "--lock", lock_p, "--state", state_p,
            "--sock", sock_p, (char *)NULL);
    }
    _exit(127);
  }
  return p;
}

static pid_t spawn_keeper(const char *kbin, const char *lock_p, const char *state_p,
                          const char *sock_p, int nonblock) {
  return spawn_keeper_ex(kbin, lock_p, state_p, sock_p, nonblock, NULL);
}

/* A keeper that starts to listen after a number of attempts. */
static int g_refuse, g_refusal, g_connects;
static long g_slept_ms, g_last_ms;

static long late_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  if (nr == __NR_socket) return 77;
  if (nr == __NR_nanosleep) {
    const struct timespec *ts = (const struct timespec *)(uintptr_t)a0;
    g_last_ms = ts->tv_nsec / 1000000L;
    g_slept_ms += ts->tv_sec * 1000L + g_last_ms;
  }
  if (nr != __NR_connect) return 0;
  g_connects++;
  return (g_refuse-- > 0) ? -g_refusal : 0;
}

static long late_connect(int refuse, int refusal, const struct ayana_keeper_syscalls *knrs) {
  struct ayana_keeper_conn c;
  ayana_keeper_conn_init(&c);
  g_refuse = refuse;
  g_refusal = refusal;
  g_connects = 0;
  g_slept_ms = g_last_ms = 0L;
  long r = ayana_keeper_conn_connect_wait(&c, "/k", 3u, late_gate, knrs, __NR_nanosleep);
  return (r == 0 && c.fd != 77) ? 1 : r;
}

static int connect_with_retry(struct ayana_keeper_conn *c, const char *sock_abs, uint32_t slen,
                              const struct ayana_keeper_syscalls *knrs, int tries) {
  for (int i = 0; i < tries; i++) {
    if (ayana_keeper_conn_connect(c, sock_abs, slen, host_gate, knrs) == 0) return 0;
    struct timespec nap = { 0, 20000000 }; /* 20 ms */
    nanosleep(&nap, NULL);
  }
  return -1;
}

struct shared_robust_box {
  uint32_t futex_word;
  uint32_t pad;
  uint64_t next_ptr;
  uint64_t head_list_next;
  int64_t  head_futex_off;
  uint64_t head_pending;
};

int main(void) {
  alarm(30);
  const char *kbin = "./build/bin/ayana-keeper";
  char tmpdir[] = "/tmp/ayana-step4-XXXXXX";
  check("step4: mkdtemp", mkdtemp(tmpdir) != NULL);

  char lock_p[256], state_p[256], sock_arg[100], sock_wire[100];
  snprintf(lock_p, sizeof(lock_p), "%s/keeper.lock", tmpdir);
  snprintf(state_p, sizeof(state_p), "%s/state", tmpdir);
  int sl = snprintf(sock_arg, sizeof(sock_arg), "@ayana-ktest-%d", (int)getpid());
  sock_wire[0] = '\0';
  memcpy(sock_wire + 1, sock_arg + 1, (size_t)(sl - 1));
  uint32_t sock_len = (uint32_t)sl;

  struct ayana_keeper_syscalls knrs = {
      __NR_socket, __NR_connect, __NR_sendto, __NR_recvfrom, __NR_close,
  };
  struct ayana_shstate_syscalls snrs = { __NR_mmap, __NR_munmap };
  struct ayana_vfd_syscalls vnrs = {
      __NR_getsockopt, __NR_fstat, __NR_sendmsg, __NR_recvmsg,
  };

  check("client: a keeper that comes late is waited for", late_connect(3, ECONNREFUSED, &knrs) == 0 &&
        g_connects == 4 && g_slept_ms == 7L);
  check("client: and one whose queue is full", late_connect(1, EAGAIN, &knrs) == 0 && g_connects == 2);
  check("client: with longer pauses, not for ever", late_connect(1000, ECONNREFUSED, &knrs) == -ECONNREFUSED &&
        g_connects == 9 && g_slept_ms == 255L && g_last_ms == 128L);
  check("client: another error is final", late_connect(1000, ENOENT, &knrs) == -ENOENT && g_connects == 1);

  /* 1. Start active keeper #1 and verify nonblock contender fails immediately. */
  pid_t k1 = spawn_keeper_ex(kbin, lock_p, state_p, sock_arg, 0, tmpdir);
  check("keeper: spawn k1", k1 > 0);

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  check("keeper: connect to k1", connect_with_retry(&kc, sock_wire, sock_len, &knrs, 50) == 0);

  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PING;
  req.arg0 = 0x1111ULL;
  check("keeper: PING k1 returns k1 pid",
        ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0 &&
        rep.val0 == (0x1111ULL ^ 0x55aaULL) && rep.val1 == (uint64_t)k1);

  pid_t k_nb = spawn_keeper(kbin, lock_p, state_p, sock_arg, 1);
  int st_nb = 0;
  waitpid(k_nb, &st_nb, 0);
  check("keeper: nonblock contender refused while k1 holds flock",
        WIFEXITED(st_nb) && WEXITSTATUS(st_nb) != 0);

  /* Attach read-only shared-state view. */
  int sfd = open(state_p, O_RDONLY | O_CLOEXEC);
  check("shstate: open state file", sfd >= 0);
  struct ayana_shstate_view view;
  memset(&view, 0, sizeof(view));
  check("shstate: attach view", ayana_shstate_attach(&view, sfd, 4096u, host_gate, &snrs) == 0);

  /* 2. Spawn standby keeper #2 waiting on flock, register self, SIGKILL k1 -> k2 takes over! */
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PROC_FORK;
  req.pid_real = (uint32_t)getpid();
  req.pid_virt = 1u;
  check("keeper: register self as vpid 1",
        ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0 && rep.val0 == 1u);

  struct ayana_sh_proc sp;
  check("shstate: self visible as vpid 1",
        ayana_shstate_find_proc_by_vpid(&view, 1u, &sp) == 1 && sp.pid_real == (uint32_t)getpid());

  pid_t k2 = spawn_keeper_ex(kbin, lock_p, state_p, sock_arg, 0, tmpdir);
  check("keeper: spawn standby k2", k2 > 0);
  struct timespec nap50 = { 0, 50000000 };
  nanosleep(&nap50, NULL);
  ayana_keeper_conn_close(&kc, host_gate, __NR_close);

  kill(k1, SIGKILL);
  int st_k1 = 0;
  waitpid(k1, &st_k1, 0);
  check("keeper: k1 SIGKILLed", WIFSIGNALED(st_k1) && WTERMSIG(st_k1) == SIGKILL);

  check("keeper: reconnect to k2 after takeover",
        connect_with_retry(&kc, sock_wire, sock_len, &knrs, 80) == 0);
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PING;
  req.arg0 = 0x2222ULL;
  check("keeper: PING k2 returns k2 pid",
        ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0 && rep.val1 == (uint64_t)k2);

  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)view.base;
  check("keeper: generation incremented & vpid 1 survived takeover",
        hdr->generation >= 1u &&
        ayana_shstate_find_proc_by_vpid(&view, 1u, &sp) == 1 && sp.pid_real == (uint32_t)getpid());

  /* 3. pidfd death watcher: spawn a short-lived child, register, kill -> ZOMBIE | CLEANED. */
  pid_t ch = fork();
  if (ch == 0) { sleep(5); _exit(0); }
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PROC_FORK;
  req.pid_real = (uint32_t)ch;
  req.pid_virt = (uint32_t)ch;
  check("pidfd: register child", ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0);
  kill(ch, SIGKILL);
  waitpid(ch, NULL, 0);
  int cleaned_ok = 0;
  for (int i = 0; i < 40; i++) {
    if (ayana_shstate_find_proc_by_rpid(&view, (uint32_t)ch, &sp) == 1 &&
        (sp.flags & AYANA_SHPROC_F_CLEANED) != 0u &&
        (sp.flags & AYANA_SHPROC_F_ALIVE) == 0u) {
      cleaned_ok = 1;
      break;
    }
    struct timespec nap20 = { 0, 20000000 };
    nanosleep(&nap20, NULL);
  }
  check("pidfd: dead child automatically marked ZOMBIE|CLEANED", cleaned_ok);

  /* 4a. Failed ATTACH_TRACE on dead/nonexistent pid must return error & never hang WAIT_CLEANUP. */
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_ATTACH_TRACE;
  req.pid_real = 999999u;
  req.pid_virt = 999999u;
  check("tracer: ATTACH_TRACE nonexistent pid fails cleanly",
        ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) < 0);
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_WAIT_CLEANUP;
  req.arg0 = 999999u;
  check("tracer: WAIT_CLEANUP after failed attach returns immediately",
        ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0);

  /* 4b. PTRACE_SEIZE + PTRACE_EVENT_EXIT robust mutex death cleanup (3.6). */
  struct timespec nap40 = { 0, 40000000 };
  int yama_scope = read_yama_ptrace_scope();
  if (yama_scope >= 2 && geteuid() != 0) {
    printf("  step4_host: SKIP robust-mutex ptrace check (yama ptrace_scope=%d, non-root)\n", yama_scope);
  } else {
    struct shared_robust_box *box = (struct shared_robust_box *)mmap(
        NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check("tracer: shared box mmap", box != MAP_FAILED);
    memset(box, 0, sizeof(*box));

    int rpipe[2];
    check("tracer: pipe", pipe(rpipe) == 0);
    pid_t trc = fork();
    if (trc == 0) {
      close(rpipe[0]);
      /* Permit sibling keeper k2 to attach under Linux Yama ptrace_scope=1 (CI runners). */
      (void)prctl(PR_SET_PTRACER, (unsigned long)k2, 0, 0, 0);
      box->futex_word = (uint32_t)getpid();
      box->next_ptr = (uint64_t)(uintptr_t)&box->head_list_next;
      box->head_list_next = (uint64_t)(uintptr_t)&box->next_ptr;
      box->head_futex_off = (int64_t)((intptr_t)&box->futex_word - (intptr_t)&box->next_ptr);
      box->head_pending = 0ULL;
      char go = '1';
      ssize_t w = write(rpipe[1], &go, 1);
      (void)w;
      close(rpipe[1]);
      sleep(10);
      _exit(0);
    }
    close(rpipe[1]);
    char ch_ready = 0;
    ssize_t rr = read(rpipe[0], &ch_ready, 1);
    (void)rr;
    close(rpipe[0]);

    memset(&req, 0, sizeof(req));
    req.op = AYANA_KOP_ATTACH_TRACE;
    req.pid_real = (uint32_t)trc;
    req.pid_virt = (uint32_t)trc;
    req.arg0 = (uint64_t)(uintptr_t)&box->head_list_next;
    check("tracer: ATTACH_TRACE rpc ok (synchronous PTRACE_SEIZE)",
          ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0);

    kill(trc, SIGKILL);
    memset(&req, 0, sizeof(req));
    req.op = AYANA_KOP_WAIT_CLEANUP;
    req.arg0 = (uint64_t)(uint32_t)trc;
    check("tracer: WAIT_CLEANUP rpc ok", ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0);
    waitpid(trc, NULL, 0);
    check("tracer: FUTEX_OWNER_DIED set on shared futex after SIGKILL",
          (box->futex_word & FUTEX_OWNER_DIED) != 0u &&
          (box->futex_word & 0x3fffffffu) == 0u);
    munmap(box, 4096);
  }

  /* 5. Generated /proc virtual descriptors (4.9): VFD_OPEN, cookie lookup, read, lseek, dup, EPOLLHUP. */
  long vfd = ayana_vfd_open(&kc, (uint32_t)getpid(), 1u, 0u, "/proc/uptime", O_RDONLY, host_gate, &vnrs);
  check("vfd: open /proc/uptime returns placeholder fd", vfd >= 0);

  struct ayana_sh_vfd vcell;
  check("vfd: lookup by SO_COOKIE in shared state",
        vfd >= 0 && ayana_vfd_lookup(&view, (int)vfd, &vcell, host_gate, __NR_getsockopt, __NR_fstat) == 1 &&
        strcmp(vcell.path, "/proc/uptime") == 0);

  char rbuf[128];
  memset(rbuf, 0, sizeof(rbuf));
  long n1 = ayana_vfd_read(&kc, vcell.cookie, rbuf, sizeof(rbuf) - 1u, 0, 0, host_gate, &vnrs);
  check("vfd: read /proc/uptime returns content", n1 > 4 && strchr(rbuf, '.') != NULL);
  long n_eof = ayana_vfd_read(&kc, vcell.cookie, rbuf, sizeof(rbuf) - 1u, 0, 0, host_gate, &vnrs);
  check("vfd: second read at EOF returns 0", n_eof == 0);
  check("vfd: lseek(0, SEEK_SET) == 0", ayana_vfd_lseek(&kc, vcell.cookie, 0, SEEK_SET, host_gate, &vnrs) == 0);
  long n2 = ayana_vfd_read(&kc, vcell.cookie, rbuf, sizeof(rbuf) - 1u, 0, 0, host_gate, &vnrs);
  check("vfd: re-read after lseek(0) refreshes content", n2 > 4);

  uint64_t vsz = 0; uint32_t vmod = 0;
  check("vfd: stat returns size > 0 and S_IFREG",
        ayana_vfd_stat_meta(&kc, vcell.cookie, &vsz, &vmod, host_gate, &vnrs) == 0 &&
        vsz > 4u && (vmod & 0170000u) == 0100000u);

  /* dup() keeps the placeholder alive after closing original vfd! */
  int vfd_dup = dup((int)vfd);
  close((int)vfd);
  nanosleep(&nap40, NULL);
  check("vfd: dup keeps VFD alive after closing original",
        ayana_vfd_lookup(&view, vfd_dup, &vcell, host_gate, __NR_getsockopt, __NR_fstat) == 1);

  /* Closing the last copy triggers EPOLLHUP in keeper -> removes entry from AYANA_TBL_VFDS! */
  close(vfd_dup);
  int released = 0;
  for (int i = 0; i < 40; i++) {
    struct ayana_sh_vfd dummy;
    if (ayana_shstate_read_cell(&view, AYANA_TBL_VFDS, 0u, &dummy, sizeof(dummy)) == 0) {
      released = 1;
      break;
    }
    struct timespec nap20 = { 0, 20000000 };
    nanosleep(&nap20, NULL);
  }
  check("vfd: last close triggers EPOLLHUP release in keeper", released);

  /* 6. Port remap table (AYANA_TBL_PORTS, section 3.5): PORT_BIND + v2r/r2v + wildcard precedence. */
  uint8_t dns_ip[16] = { 127, 0, 0, 35 };
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PORT_BIND;
  req.pid_real = (uint32_t)getpid();
  req.arg0 = (uint64_t)AYANA_PORT_PROTO_UDP | ((uint64_t)AYANA_PORT_F_SYSTEM << 8) |
             (53ULL << 16) | (45353ULL << 32);
  memcpy(&req.arg1, dns_ip, 8u);
  memcpy(&req.arg2, dns_ip + 8u, 8u);
  req.arg3 = 1ULL;
  uint16_t got_rport = 0u, got_vport = 0u;
  check("ports: PORT_BIND 127.0.0.35:53 -> 45353 + v2r/r2v round-trip",
        ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0 &&
        ayana_shstate_ports_nonempty(&view) == 1 &&
        ayana_shstate_port_v2r(&view, 1u, AYANA_PORT_PROTO_UDP, 0, dns_ip, 53u, &got_rport) == 1 &&
        got_rport == 45353u &&
        ayana_shstate_port_r2v(&view, 1u, AYANA_PORT_PROTO_UDP, 0, 45353u, &got_vport) == 1 &&
        got_vport == 53u);

  uint8_t zero_ip[16] = {0};
  uint8_t other_ip[16] = { 127, 0, 0, 1 };
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_PORT_BIND;
  req.pid_real = (uint32_t)getpid();
  req.arg0 = (uint64_t)AYANA_PORT_PROTO_UDP | ((uint64_t)AYANA_PORT_F_WILDCARD << 8) |
             (53ULL << 16) | (49999ULL << 32);
  memcpy(&req.arg1, zero_ip, 8u);
  req.arg3 = 1ULL;
  uint16_t r_spec = 0u, r_wild = 0u;
  check("ports: exact address beats wildcard (127.0.0.35->45353, 127.0.0.1->49999)",
        ayana_keeper_conn_rpc(&kc, &req, &rep, host_gate, &knrs) == 0 &&
        ayana_shstate_port_v2r(&view, 1u, AYANA_PORT_PROTO_UDP, 0, dns_ip, 53u, &r_spec) == 1 &&
        r_spec == 45353u &&
        ayana_shstate_port_v2r(&view, 1u, AYANA_PORT_PROTO_UDP, 0, other_ip, 53u, &r_wild) == 1 &&
        r_wild == 49999u);

  /* 7. Step 7a: AYANA_KOP_UNIX_BIND + AYANA_TBL_UNIX (100-byte abstract name v2r/r2v). */
  char long_abs[101];
  for (int k = 0; k < 100; k++) long_abs[k] = (char)('a' + (k % 26));
  long_abs[100] = '\0';
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_UNIX_BIND;
  req.pid_real = (uint32_t)getpid();
  req.arg0 = 100ULL;
  req.arg3 = 1ULL;
  char u_real[AYANA_UNIX_RNAME_MAX];
  uint32_t u_rlen = 0u;
  char q_real[AYANA_UNIX_RNAME_MAX];
  uint16_t q_rlen = 0u;
  char q_virt[AYANA_UNIX_VNAME_MAX];
  uint16_t q_vlen = 0u;
  struct ayana_keeper_msg_syscalls mnrs = { __NR_sendmsg, __NR_recvmsg };
  long urpc = ayana_keeper_conn_rpc_io(&kc, &req, long_abs, 100u, &rep,
                                       u_real, sizeof(u_real), &u_rlen, NULL, host_gate, &mnrs);
  check("unix_tbl: UNIX_BIND registers 100-byte abstract name & v2r/r2v round-trip",
        urpc == 0 && u_rlen > 0u && u_rlen < 20u &&
        ayana_shstate_unix_v2r(&view, 1u, long_abs, 100u, q_real, &q_rlen) == 1 &&
        q_rlen == (uint16_t)u_rlen && memcmp(q_real, u_real, q_rlen) == 0 &&
        ayana_shstate_unix_r2v(&view, 1u, u_real, (uint16_t)u_rlen, q_virt, &q_vlen) == 1 &&
        q_vlen == 100u && memcmp(q_virt, long_abs, 100u) == 0);

  /* 8. Step 7a: Expanded generated /proc & /sys observation VFDs. */
  const char *obs_paths[] = {
      "/proc/self/limits",
      "/proc/self/stat",
      "/proc/self/mountinfo",
      "/proc/self/maps",
      "/proc/filesystems",
      "/proc/version",
      "/proc/sys/kernel/pid_max",
      "/sys/devices/system/cpu/online",
  };
  int obs_ok = 1;
  for (size_t oi = 0; oi < sizeof(obs_paths) / sizeof(obs_paths[0]); oi++) {
    if (!ayana_vfd_is_generated_path(obs_paths[oi])) { obs_ok = 0; break; }
    long fd_o = ayana_vfd_open(&kc, (uint32_t)getpid(), 1u, 0u, obs_paths[oi], O_RDONLY, host_gate, &vnrs);
    if (fd_o < 0) { fprintf(stderr, "  %s: open %ld\n", obs_paths[oi], fd_o); obs_ok = 0; break; }
    struct ayana_sh_vfd sv;
    int lu = ayana_vfd_lookup(&view, (int)fd_o, &sv, host_gate, __NR_getsockopt, __NR_fstat);
    char obuf[1024];
    memset(obuf, 0, sizeof(obuf));
    long rn = lu ? ayana_vfd_read(&kc, sv.cookie, obuf, sizeof(obuf) - 1u, 0, 0, host_gate, &vnrs) : -1;
    close((int)fd_o);
    if (!lu || rn <= 0) { fprintf(stderr, "  %s: found %d, read %ld\n", obs_paths[oi], lu, rn); obs_ok = 0; break; }
    if (strcmp(obs_paths[oi], "/proc/self/limits") == 0 && strstr(obuf, "Max open files") == NULL) obs_ok = 0;
    if (strcmp(obs_paths[oi], "/proc/self/maps") == 0 && strstr(obuf, "7f00000000") != NULL) obs_ok = 0;
    if (strcmp(obs_paths[oi], "/proc/filesystems") == 0 && strstr(obuf, "ext4") == NULL) obs_ok = 0;
    if (strcmp(obs_paths[oi], "/sys/devices/system/cpu/online") == 0 && obuf[0] != '0') obs_ok = 0;
    if (!obs_ok) { fprintf(stderr, "  %s: read %ld: %s\n", obs_paths[oi], rn, obuf); break; }
  }
  check("observation: keeper serves /proc/{limits,stat,mountinfo,maps,filesystems,version,pid_max} & /sys/cpu/online",
        obs_ok);

  /* 9. Step 7b: Keeper hard-link store (atomic RENAME_EXCHANGE, nlink 2->3->2->1->0). */
  char hl_a[256], hl_b[256], hl_c[256];
  snprintf(hl_a, sizeof(hl_a), "%s/hl_a.txt", tmpdir);
  snprintf(hl_b, sizeof(hl_b), "%s/hl_b.txt", tmpdir);
  snprintf(hl_c, sizeof(hl_c), "%s/hl_c.txt", tmpdir);
  int hfd = open(hl_a, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (hfd >= 0) { ssize_t w = write(hfd, "hello-hl", 8); (void)w; close(hfd); }

  char hl_pay[600];
  size_t la = strlen(hl_a), lb = strlen(hl_b), lc = strlen(hl_c);
  memcpy(hl_pay, hl_a, la + 1u);
  memcpy(hl_pay + la + 1u, hl_b, lb + 1u);
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_HL_LINK;
  req.pid_real = (uint32_t)getpid();
  req.arg0 = la;
  req.arg1 = lb;
  long hr1 = ayana_keeper_conn_rpc_io(&kc, &req, hl_pay, (uint32_t)(la + lb + 2u), &rep,
                                      NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t nl1 = rep.val0;

  char hl_tgt[128] = {0};
  ssize_t tlen = readlink(hl_a, hl_tgt, sizeof(hl_tgt) - 1u);
  if (tlen > 0) hl_tgt[tlen] = '\0';

  memcpy(hl_pay, hl_b, lb + 1u);
  memcpy(hl_pay + lb + 1u, hl_c, lc + 1u);
  req.arg0 = lb;
  req.arg1 = lc;
  long hr2 = ayana_keeper_conn_rpc_io(&kc, &req, hl_pay, (uint32_t)(lb + lc + 2u), &rep,
                                      NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t nl2 = rep.val0;

  char store_real[384];
  snprintf(store_real, sizeof(store_real), "%s%s", tmpdir, hl_tgt);
  struct stat st_store;
  int store_exists_before = (tlen > 11 && strncmp(hl_tgt, "/.ayana/hl/", 11) == 0 &&
                             lstat(store_real, &st_store) == 0 && S_ISREG(st_store.st_mode));
  unlink(hl_a);
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_HL_UNLINK;
  long hu1 = ayana_keeper_conn_rpc_io(&kc, &req, hl_tgt, (uint32_t)(strlen(hl_tgt) + 1u), &rep,
                                      NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t nlu1 = rep.val0;
  unlink(hl_b);
  long hu2 = ayana_keeper_conn_rpc_io(&kc, &req, hl_tgt, (uint32_t)(strlen(hl_tgt) + 1u), &rep,
                                      NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t nlu2 = rep.val0;
  unlink(hl_c);
  long hu3 = ayana_keeper_conn_rpc_io(&kc, &req, hl_tgt, (uint32_t)(strlen(hl_tgt) + 1u), &rep,
                                      NULL, 0u, NULL, NULL, host_gate, &mnrs);
  uint64_t nlu3 = rep.val0;
  int store_gone_after = (lstat(store_real, &st_store) != 0 && errno == ENOENT);
  check("hl_store: RENAME_EXCHANGE promotion, nlink 2->3->2->1->0, backing file removed",
        hr1 == 0 && nl1 == 2u && hr2 == 0 && nl2 == 3u && store_exists_before &&
        hu1 == 0 && nlu1 == 2u && hu2 == 0 && nlu2 == 1u && hu3 == 0 && nlu3 == 0u &&
        store_gone_after);

  char hl_dir[300], ay_dir[280];
  snprintf(hl_dir, sizeof(hl_dir), "%s/.ayana/hl", tmpdir);
  snprintf(ay_dir, sizeof(ay_dir), "%s/.ayana", tmpdir);
  rmdir(hl_dir);
  rmdir(ay_dir);

  /* Clean shutdown of keeper #2. */
  ayana_keeper_conn_close(&kc, host_gate, __NR_close);
  ayana_shstate_detach(&view, host_gate, &snrs);
  close(sfd);
  /* A keeper that does not run for a moment must not lose anybody. */
  static int storm[300];
  int queued = 0;
  struct sockaddr_un ksa;
  memset(&ksa, 0, sizeof(ksa));
  ksa.sun_family = AF_UNIX;
  memcpy(ksa.sun_path, sock_wire, sock_len);
  kill(k2, SIGSTOP);
  waitpid(k2, NULL, WUNTRACED);
  for (int i = 0; i < 300; i++) {
    storm[i] = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (connect(storm[i], (struct sockaddr *)&ksa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + sock_len)) == 0) queued++;
  }
  kill(k2, SIGCONT);
  check("keeper: 300 connections wait for a busy keeper", queued == 300);
  for (int i = 0; i < 300; i++) close(storm[i]);

  kill(k2, SIGTERM);
  waitpid(k2, NULL, 0);
  unlink(lock_p);
  unlink(state_p);
  rmdir(tmpdir);

  printf("  step4_host: %d checks, %d failures\n", g_checks, g_failures);
  printf("test_step4_host: %s\n", g_failures == 0 ? "OK" : "FAIL");
  return g_failures == 0 ? 0 : 1;
}
