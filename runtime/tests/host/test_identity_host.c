/*
 * Process identity host tests (execution-model 4.5): credentials, process group
 * and session travel from the runtime through the keeper into the shared table,
 * survive a keeper restart, and stay private to a vfork child until exec.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/keeper_ipc.h"
#include "ayana/shared_state.h"
#include "ayana/signals.h"

#define NR_KILL_A64      129
#define NR_SETUID_A64    146
#define NR_SETRESUID_A64 147
#define NR_SETPGID_A64   154
#define NR_GETPGID_A64   155
#define NR_GETSID_A64    156
#define NR_SETSID_A64    157
#define NR_GETGROUPS_A64 158
#define NR_GETUID_A64    174

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *name, int cond) {
  g_checks++;
  if (!cond) {
    g_failures++;
    fprintf(stderr, "  FAIL %s\n", name);
  }
}

static long host_nr_from_a64(long nr) {
#if defined(__aarch64__)
  return nr;
#else
  switch (nr) {
    case 57:  return __NR_close;
    case 129: return __NR_kill;
    case 154: return __NR_setpgid;
    case 155: return __NR_getpgid;
    case 156: return __NR_getsid;
    case 157: return __NR_setsid;
    case 198: return __NR_socket;
    case 203: return __NR_connect;
    case 206: return __NR_sendto;
    case 207: return __NR_recvfrom;
    case 211: return __NR_sendmsg;
    case 212: return __NR_recvmsg;
    case 215: return __NR_munmap;
    case 222: return __NR_mmap;
    default:  return -1;
  }
#endif
}

static long host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long hn = host_nr_from_a64(nr);
  if (hn < 0) return -ENOSYS;
  long r = syscall(hn, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static long host_copy_from(void *dst, const void *src, uint64_t len) {
  if (!src && len > 0) return -EFAULT;
  memcpy(dst, src, (size_t)len);
  return 0;
}

static long host_copy_to(void *dst, const void *src, uint64_t len) {
  if (!dst && len > 0) return -EFAULT;
  memcpy(dst, src, (size_t)len);
  return 0;
}

static long host_copy_str(char *dst, const char *src, uint64_t max_len) {
  size_t n = strnlen(src, (size_t)max_len);
  if (n >= (size_t)max_len) return -ENAMETOOLONG;
  memcpy(dst, src, n + 1u);
  return (long)n;
}

#define WAIT_GATE_NR(nr) ((nr) == 73 ? __NR_ppoll : (nr) == 63 ? __NR_read : host_nr_from_a64(nr))
#include "wait_gate_host.h"

static const struct ayana_runtime_ops g_ops = { host_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
static const struct ayana_keeper_syscalls g_nrs = { 198, 203, 206, 207, 57 };
static const struct ayana_keeper_msg_syscalls g_mnrs = { 211, 212 };

static uint8_t g_pool_mem[512 * 1024];
static struct ayana_alloc_pool g_pool;
static struct ayana_arena g_arena;
static struct ayana_thread g_t;
static struct ayana_keeper_conn g_kc;
static char g_base[64], g_lock[128], g_state[128], g_sock[108];

static long sys1(struct ayana_thread *t, long nr, long a0, long a1, long a2) {
  long a[6] = { a0, a1, a2, 0, 0, 0 };
  return ayana_engine_syscall(t, nr, a, 0);
}

static int connect_keeper(struct ayana_keeper_conn *kc) {
  ayana_keeper_conn_init(kc);
  for (int i = 0; i < 100; i++) {
    if (ayana_keeper_conn_connect(kc, g_sock, (uint32_t)strlen(g_sock), host_gate, &g_nrs) == 0) return 1;
    usleep(20000);
  }
  return 0;
}

static pid_t start_keeper(void) {
  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper", "--lock", g_lock, "--state", g_state,
          "--sock", g_sock, "--root", g_base, "--container-id", "9", (char *)NULL);
    _exit(127);
  }
  return kp;
}

/* What the runtime does at start and after fork: build the request, send it. */
static long register_self(struct ayana_thread *t, struct ayana_keeper_conn *kc, uint32_t op) {
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  struct ayana_keeper_ident id;
  ayana_min_build_proc_req(t, op, 0ULL, &req, &id);
  return ayana_keeper_conn_rpc_io(kc, &req, &id, (uint32_t)sizeof(id), &rep, NULL, 0u, NULL, NULL,
                                  host_gate, &g_mnrs);
}

/* What the runtime of the parent does before its fork returns. */
static long report_child(uint32_t child, uint32_t *out_vpid) {
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  struct ayana_keeper_ident id;
  memset(&rep, 0, sizeof(rep));
  ayana_min_build_proc_req(&g_t, AYANA_KOP_PROC_FORKED, 0ULL, &req, &id);
  req.arg0 = g_t.pid_virt;
  req.arg2 = child;
  long r = ayana_keeper_conn_rpc_io(&g_kc, &req, &id, (uint32_t)sizeof(id), &rep, NULL, 0u, NULL,
                                    NULL, host_gate, &g_mnrs);
  *out_vpid = (uint32_t)rep.val0;
  return r;
}

/* A container process driven over pipes: one command byte in, one long out. */
struct proc { pid_t pid; int in, out; };

static void child_main(int in, int out) {
  struct ayana_thread *t = &g_t;
  t->pid_real = t->pid_virt = t->tid_real = t->tid_virt = (uint32_t)getpid();
  t->keeper_conn = NULL;
  ayana_min_post_fork(t, t->tid_real);
  static struct ayana_keeper_conn kc;
  char c;
  while (read(in, &c, 1) == 1) {
    long r = -1;
    if (c == 'r') {
      r = connect_keeper(&kc) ? register_self(t, &kc, AYANA_KOP_PROC_FORK) : -1;
      t->keeper_conn = &kc;
    } else if (c == 'g') {
      r = sys1(t, NR_GETPGID_A64, 0, 0, 0);
    } else if (c == 's') {
      r = sys1(t, NR_SETSID_A64, 0, 0, 0);
    } else if (c == 'u') {
      r = sys1(t, NR_SETRESUID_A64, 1000, 1001, 1002);
    } else if (c == 'v') {
      r = sys1(t, NR_SETRESUID_A64, 1000, 1000, 1000);
    } else if (c == 'k') { /* signal the root process 100 as a plain user */
      r = sys1(t, NR_KILL_A64, 100, 0, 0);
    }
    if (write(out, &r, sizeof(r)) != (ssize_t)sizeof(r)) break;
  }
  _exit(0);
}

static struct proc spawn(void) {
  struct proc p = { -1, -1, -1 };
  int a[2], b[2];
  if (pipe(a) != 0 || pipe(b) != 0) return p;
  p.pid = fork();
  if (p.pid == 0) {
    close(a[1]); close(b[0]);
    child_main(a[0], b[1]);
  }
  close(a[0]); close(b[1]);
  p.in = a[1]; p.out = b[0];
  ayana_min_record_child(&g_t, (uint32_t)p.pid);
  return p;
}

static long ask(const struct proc *p, char c) {
  long r = -9999;
  struct pollfd pfd = { p->out, POLLIN, 0 };
  if (write(p->in, &c, 1) != 1 || poll(&pfd, 1, 5000) <= 0 ||
      read(p->out, &r, sizeof(r)) != (ssize_t)sizeof(r)) {
    return -9999;
  }
  return r;
}

static void finish(struct proc *p) {
  if (p->pid <= 0) return;
  close(p->in); close(p->out);
  kill(p->pid, SIGKILL);
  (void)waitpid(p->pid, NULL, 0);
  p->pid = -1;
}

/* Row of the live process with this real pid, read the way the runtime reads it. */
static int row_of(struct ayana_shstate_view *v, pid_t rpid, struct ayana_sh_proc *out) {
  memset(out, 0, sizeof(*out));
  return ayana_shstate_find_proc_by_rpid(v, (uint32_t)rpid, out);
}

static int status_line(uint32_t vpid, const char *want) {
  struct ayana_keeper_req req;
  struct ayana_keeper_rep rep;
  char path[64], buf[2048];
  int32_t fd = -1;
  uint32_t n = 0u;
  memset(&req, 0, sizeof(req));
  req.op = AYANA_KOP_VFD_OPEN;
  req.pid_real = (uint32_t)getpid();
  req.pid_virt = 100u;
  snprintf(path, sizeof(path), "/proc/%u/status", vpid);
  if (ayana_keeper_conn_rpc_io(&g_kc, &req, path, (uint32_t)strlen(path) + 1u, &rep, NULL, 0u, NULL,
                               &fd, host_gate, &g_mnrs) != 0) {
    return 0;
  }
  uint64_t cookie = rep.val0;
  req.op = AYANA_KOP_VFD_READ;
  req.arg0 = cookie;
  req.arg2 = sizeof(buf) - 1u;
  long r = ayana_keeper_conn_rpc_io(&g_kc, &req, NULL, 0u, &rep, buf, sizeof(buf) - 1u, &n, NULL,
                                    host_gate, &g_mnrs);
  if (fd >= 0) close(fd);
  buf[n < sizeof(buf) ? n : sizeof(buf) - 1u] = '\0';
  int hit = (r >= 0 && strstr(buf, want) != NULL);
  if (!hit) printf("  status detail: r=%ld fd=%d want=%s got=%.300s\n", r, fd, want, buf);
  return hit;
}

static void test_vfork_identity(void) {
  static struct ayana_vfork_ident ident;
  struct ayana_thread child = g_t;
  child.is_vfork_child = 1u;
  child.keeper_conn = NULL;
  ayana_min_init_vfork_shadow(&g_t, &child.vfork, &ident);
  child.pid_real = child.pid_virt = child.tid_real = child.tid_virt = 777777u;
  ayana_min_vfork_child_ids(&child);

  long pg0 = sys1(&g_t, NR_GETPGID_A64, 0, 0, 0);
  check("vfork: child starts in the parent's group", sys1(&child, NR_GETPGID_A64, 0, 0, 0) == pg0);
  /* The kernel calls hit this test process, so use only what stays virtual here. */
  check("vfork: child setresuid", sys1(&child, NR_SETRESUID_A64, 1000, 1000, 1000) == 0);
  check("vfork: child is uid 1000 and the parent still root",
        sys1(&child, NR_GETUID_A64, 0, 0, 0) == 1000 && sys1(&g_t, NR_GETUID_A64, 0, 0, 0) == 0);
  ident.pid_ns.pgid_virt = ident.pid_ns.sid_virt = 777777u;
  struct ayana_keeper_req req;
  struct ayana_keeper_ident id;
  ayana_min_build_proc_req(&child, AYANA_KOP_PROC_EXEC, 5ULL, &req, &id);
  check("vfork: the child's request carries its own ids and the parent as ppid",
        req.pid_real == 777777u && req.arg0 == 100ULL && req.arg1 == 5ULL && id.uid == 1000u &&
        id.pgid_virt == 777777u && id.sid_virt == 777777u);
  check("vfork: the parent's group is untouched", sys1(&g_t, NR_GETPGID_A64, 0, 0, 0) == pg0);

  /* fork() from the vfork child: the new process keeps the child's identity. */
  pid_t f = fork();
  if (f == 0) {
    child.pid_real = child.pid_virt = child.tid_real = child.tid_virt = (uint32_t)getpid();
    ayana_min_post_fork(&child, child.tid_real);
    ayana_min_build_proc_req(&child, AYANA_KOP_PROC_FORK, 0ULL, &req, &id);
    _exit(child.is_vfork_child == 0u && id.uid == 1000u && id.pgid_virt == 777777u &&
          req.arg0 == 777777ULL ? 0 : 1);
  }
  int st = -1;
  (void)waitpid(f, &st, 0);
  check("vfork: fork from a vfork child continues with that child's identity", st == 0);
}

static void test_token_groups(void) {
  static uint8_t mem[256 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena arena;
  ayana_alloc_pool_init(&pool, mem, sizeof(mem));
  ayana_arena_init(&arena, &pool);
  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &g_ops;
  t.arena = &arena;
  const uint32_t in[3] = { 1000u, 27u, 3003u };
  struct ayana_min_setup_cfg s;
  memset(&s, 0, sizeof(s));
  s.pool = &pool;
  s.arena = &arena;
  s.brk_base = 0x20000000ULL;
  s.real_nofile_max = 4096u;
  s.init_nofile_cur = 1024u;
  s.has_tok_creds = 1u;
  s.ruid = s.euid = s.suid = s.fsuid = 1000u;
  s.rgid = s.egid = s.sgid = s.fsgid = 1000u;
  s.groups = in;
  s.ngroups = 3u;
  ayana_min_engine_setup(&t, &s);
  uint32_t out[8] = {0};
  check("exec: supplementary groups come back from the token",
        sys1(&t, NR_GETGROUPS_A64, 8, (long)(uintptr_t)out, 0) == 3 && memcmp(in, out, sizeof(in)) == 0);
}

/* ayana_sig_program_gate: a deferred signal cancels the call, a late wakeup does not. */
static struct ayana_thread g_gt;
static struct ayana_thread_sig_state g_gs;

static void on_usr1(int sig, siginfo_t *si, void *uc_v) { /* as ayana_sig_trampoline_c does */
  ucontext_t *uc = (ucontext_t *)uc_v;
  struct ayana_header_page h;
  memset(&h, 0, sizeof(h));
  (void)ayana_sig_defer_push(&g_gs, &h, sig, (const struct ayana_siginfo_raw *)si);
#if defined(__x86_64__)
  uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
  (void)ayana_wait_kick(&g_gt.wait_word, &pc);
  uc->uc_mcontext.gregs[REG_RIP] = (greg_t)pc;
#else
  uint64_t pc = uc->uc_mcontext.pc;
  (void)ayana_wait_kick(&g_gt.wait_word, &pc);
  uc->uc_mcontext.pc = pc;
#endif
}

static void drop_deferred(void) {
  g_gs.deferred_count = 0u;
  g_gs.deferred_head = 0u;
  g_gs.deferred_tail = 0u;
}

static void test_program_gate(void) {
  static struct ayana_runtime_ops ops;
  ops = g_ops;
  ops.wait_gate = host_wait_gate;
  g_gt.ops = &ops;
  g_gt.sig_state = &g_gs;
  wait_gate_install();
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = on_usr1;
  sa.sa_flags = SA_SIGINFO;
  (void)sigaction(SIGUSR1, &sa, NULL);

  struct timespec lim = { 5, 0 };
  raise(SIGUSR1);
  long r = ayana_sig_program_gate(&g_gt, 73, 0, 0, (long)(uintptr_t)&lim, 0, 0, 0);
  check("gate: a signal deferred before the call cancels it", r == -AYANA_E_RESTART && lim.tv_sec == 5);
  drop_deferred();

  pid_t me = getpid(), k = fork();
  if (k == 0) { usleep(100000); kill(me, SIGUSR1); _exit(0); }
  r = ayana_sig_program_gate(&g_gt, 73, 0, 0, (long)(uintptr_t)&lim, 0, 0, 0);
  check("gate: a signal during the call interrupts it", r == -EINTR && g_gs.deferred_count == 1u);
  (void)waitpid(k, NULL, 0);
  drop_deferred();

  int p[2];
  char b = 0;
  if (pipe(p) != 0) { check("gate: pipe", 0); return; }
  for (int m = 0; m < 2; m++) { /* read() goes on in the kernel, ppoll() in the gate */
    int before = (int)g_wait_kicks;
    k = fork();
    if (k == 0) {
      usleep(100000);
      siginfo_t si;
      memset(&si, 0, sizeof(si));
      si.si_code = SI_QUEUE;
      uint64_t v = (uint64_t)AYANA_KEEPER_SIG_MAGIC << 32;
      memcpy(&si.si_value, &v, sizeof(v));
      (void)syscall(__NR_rt_tgsigqueueinfo, me, me, SIGSYS, &si);
      usleep(100000);
      _exit(write(p[1], "z", 1) == 1 ? 0 : 1);
    }
    struct pollfd pf = { p[0], POLLIN, 0 };
    r = (m == 0) ? ayana_sig_program_gate(&g_gt, 63, p[0], (long)(uintptr_t)&b, 1, 0, 0, 0)
                 : ayana_sig_program_gate(&g_gt, 73, (long)(uintptr_t)&pf, 1, 0, 0, 0, 0);
    check(m == 0 ? "gate: a late wakeup does not disturb read()" : "gate: a late wakeup does not disturb ppoll()",
          r == 1 && g_wait_kicks == before + 1 && (m == 0 ? b == 'z' : pf.revents == POLLIN));
    (void)waitpid(k, NULL, 0);
  }
  close(p[0]);
  close(p[1]);
}

int main(void) {
  strcpy(g_base, "/tmp/ayana-ident-XXXXXX");
  if (!mkdtemp(g_base)) return 1;
  snprintf(g_lock, sizeof(g_lock), "%s/k.lock", g_base);
  snprintf(g_state, sizeof(g_state), "%s/state", g_base);
  snprintf(g_sock, sizeof(g_sock), "/tmp/ayana-ident-%d.sock", (int)getpid());

  ayana_alloc_pool_init(&g_pool, g_pool_mem, sizeof(g_pool_mem));
  ayana_arena_init(&g_arena, &g_pool);
  static struct ayana_header_page hdr;
  memset(&g_t, 0, sizeof(g_t));
  g_t.ops = &g_ops;
  g_t.header = &hdr;
  g_t.arena = &g_arena;
  g_t.pid_real = g_t.tid_real = (uint32_t)getpid();
  g_t.pid_virt = g_t.tid_virt = 100u;
  struct ayana_min_setup_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.pool = &g_pool;
  scfg.arena = &g_arena;
  scfg.brk_base = 0x20000000ULL;
  scfg.real_nofile_max = 4096u;
  scfg.init_nofile_cur = 1024u;
  scfg.root_real = scfg.root_kreal = g_base;
  scfg.root_fd = -1;
  scfg.real_uid = (uint32_t)getuid();
  scfg.real_gid = (uint32_t)getgid();
  ayana_min_engine_setup(&g_t, &scfg);

  test_token_groups();

  pid_t kp = start_keeper();
  check("setup: keeper", connect_keeper(&g_kc));
  g_t.keeper_conn = &g_kc;
  int shfd = open(g_state, O_RDONLY | O_CLOEXEC);
  check("setup: shared state", shfd >= 0 && ayana_min_attach_shstate(&g_t, shfd, 98304u) == 0);
  check("setup: register", register_self(&g_t, &g_kc, AYANA_KOP_PROC_FORK) == 0);
  struct ayana_shstate_view v;
  struct ayana_shstate_syscalls snrs = { 222, 215 };
  memset(&v, 0, sizeof(v));
  check("setup: view", ayana_shstate_attach(&v, shfd, 98304u, host_gate, &snrs) == 0);
  struct ayana_sh_proc r;

  /* A child is ours before it has a row: signals and groups must reach it. */
  struct proc a = spawn();
  long apid = (long)a.pid;
  check("unregistered child: kill(child, 0) works", sys1(&g_t, NR_KILL_A64, apid, 0, 0) == 0);
  check("unregistered child: a stranger is still ESRCH", sys1(&g_t, NR_KILL_A64, 1, 0, 0) == -ESRCH);
  check("unregistered child: parent moves it to its own group",
        sys1(&g_t, NR_SETPGID_A64, apid, apid, 0) == 0 && getpgid(a.pid) == a.pid);
  check("unregistered child: kill(-group, 0) works", sys1(&g_t, NR_KILL_A64, -apid, 0, 0) == 0);
  check("a registers", ask(&a, 'r') == 0);
  check("registration takes the group the parent set before it",
        row_of(&v, a.pid, &r) && r.pgid_virt == (uint32_t)a.pid && r.sid_virt == 100u &&
        r.ppid_virt == 100u);
  check("the child itself sees that group", ask(&a, 'g') == apid);

  /* A shell pipeline: the second child joins the first one's group. */
  struct proc b = spawn();
  long bpid = (long)b.pid;
  check("b registers in the parent's group", ask(&b, 'r') == 0 && row_of(&v, b.pid, &r) &&
        r.pgid_virt == 100u && r.sid_virt == 100u);
  check("parent moves b into a's group", sys1(&g_t, NR_SETPGID_A64, bpid, apid, 0) == 0);
  check("the kernel, the table and b agree", getpgid(b.pid) == a.pid && row_of(&v, b.pid, &r) &&
        r.pgid_virt == (uint32_t)a.pid && ask(&b, 'g') == apid);
  check("getpgid(b) from the parent", sys1(&g_t, NR_GETPGID_A64, bpid, 0, 0) == apid);
  check("setpgid to a group that does not exist is EPERM",
        sys1(&g_t, NR_SETPGID_A64, bpid, 54321, 0) == -EPERM);
  finish(&a);
  usleep(100000);
  struct proc c = spawn();
  check("a group outlives its leader", ask(&c, 'r') == 0 &&
        sys1(&g_t, NR_SETPGID_A64, (long)c.pid, apid, 0) == 0 && getpgid(c.pid) == (pid_t)apid);

  /* Session and credentials reach the table. */
  check("c starts a session", ask(&c, 's') == (long)c.pid);
  struct proc d = spawn();
  check("d registers and calls setsid", ask(&d, 'r') == 0 && ask(&d, 's') == (long)d.pid);
  check("setsid is in the table", row_of(&v, d.pid, &r) && r.sid_virt == (uint32_t)d.pid &&
        r.pgid_virt == (uint32_t)d.pid);
  check("setresuid", ask(&d, 'u') == 0);
  check("credentials are in the table", row_of(&v, d.pid, &r) && r.uid == 1000u &&
        r.euid == 1001u && r.suid == 1002u);
  check("/proc/<pid>/status shows all four ids", status_line((uint32_t)d.pid, "Uid:\t1000\t1001\t1002\t1001\n"));
  check("a plain user may not signal root's process", ask(&d, 'k') == -EPERM);
  check("b becomes the same plain user", ask(&b, 'v') == 0);
  {
    struct ayana_thread u = g_t;
    static struct ayana_vfork_ident ui;
    ayana_min_init_vfork_shadow(&g_t, &u.vfork, &ui);
    u.is_vfork_child = 1u;
    u.keeper_conn = NULL;
    (void)sys1(&u, NR_SETRESUID_A64, 1000, 1000, 1000);
    check("a plain user may signal its own process", sys1(&u, NR_KILL_A64, bpid, 0, 0) == 0);
  }

  test_vfork_identity();

  /* A shell puts both ends of a pipeline into one group before either has run. */
  {
    struct ayana_sh_proc r1, r2;
    uint32_t v1 = 0u, v2 = 0u, gone = 0u;
    struct proc p1 = spawn(), p2 = spawn(), p3 = spawn();
    check("born: known before it runs", report_child((uint32_t)p1.pid, &v1) == 0 &&
          report_child((uint32_t)p2.pid, &v2) == 0 && v1 == (uint32_t)p1.pid &&
          v2 == (uint32_t)p2.pid && row_of(&v, p1.pid, &r1) && r1.ppid_virt == 100u);
    check("born: group made by the parent", sys1(&g_t, NR_SETPGID_A64, p1.pid, p1.pid, 0) == 0 &&
          sys1(&g_t, NR_SETPGID_A64, p2.pid, p1.pid, 0) == 0 &&
          row_of(&v, p2.pid, &r2) && r2.pgid_virt == (uint32_t)p1.pid);
    check("born: and kept when the child comes", ask(&p2, 'r') == 0 && row_of(&v, p2.pid, &r2) &&
          r2.pgid_virt == (uint32_t)p1.pid && ask(&p2, 'g') == (long)p1.pid);
    check("born: a child that was faster knows itself better", ask(&p3, 'r') == 0 &&
          ask(&p3, 'u') == 0 && report_child((uint32_t)p3.pid, &v2) == 0 &&
          row_of(&v, p3.pid, &r2) && r2.uid == 1000u && r2.euid == 1001u);
    pid_t dead = p1.pid;
    finish(&p1);
    /* Until the keeper has heard of the end, the number is still that child's. */
    for (int i = 0; i < 500 && row_of(&v, dead, &r1); i++) usleep(10000);
    check("born: nobody left to name", report_child((uint32_t)dead, &gone) == -ESRCH && gone == 0u);
    finish(&p2);
    finish(&p3);
  }

  /* A keeper restart keeps every row, not only the first. */
  ayana_keeper_conn_close(&g_kc, host_gate, 57);
  kill(kp, SIGKILL);
  (void)waitpid(kp, NULL, 0);
  kp = start_keeper();
  check("restart: keeper", connect_keeper(&g_kc));
  struct ayana_sh_proc rb, rc, rd;
  check("restart: all rows are back", row_of(&v, getpid(), &r) && row_of(&v, b.pid, &rb) &&
        row_of(&v, c.pid, &rc) && row_of(&v, d.pid, &rd));
  check("restart: groups, sessions and credentials are kept",
        rb.pgid_virt == (uint32_t)apid && rb.uid == 1000u && rd.sid_virt == (uint32_t)d.pid &&
        rd.euid == 1001u && rd.suid == 1002u);

  /* Signals name their sender in the container's numbers. */
  {
    struct ayana_siginfo_raw si;
    memset(&si, 0, sizeof(si));
    uint32_t real = (uint32_t)getuid(), from = (uint32_t)d.pid, got[2];
    si.si_signo = SIGUSR1;
    si.si_code = SI_USER;
    memcpy(&si.fields[0], &from, 4u);
    memcpy(&si.fields[4], &real, 4u);
    ayana_min_siginfo_to_virt(&g_t, &si);
    memcpy(got, si.fields, sizeof(got));
    check("siginfo: the uid is the sender's virtual one", got[0] == from && got[1] == 1000u);
    si.si_code = 1; /* a fault: these bytes are an address */
    memcpy(&si.fields[4], &real, 4u);
    ayana_min_siginfo_to_virt(&g_t, &si);
    memcpy(got, si.fields, sizeof(got));
    check("siginfo: codes without a sender are left alone", got[1] == real);
  }

  /* The kernel reuses a pid: the new process must not meet the dead one's row. */
  {
    struct ayana_keeper_req q;
    struct ayana_keeper_rep p;
    memset(&q, 0, sizeof(q));
    q.op = AYANA_KOP_PROC_EXIT;
    q.pid_real = (uint32_t)b.pid;
    int ok = ayana_keeper_conn_rpc(&g_kc, &q, &p, host_gate, &g_nrs) == 0;
    q.op = AYANA_KOP_PROC_FORK;
    q.pid_virt = 4242u;
    q.arg0 = 100ULL;
    q.arg2 = 5ULL;
    ok = ok && ayana_keeper_conn_rpc(&g_kc, &q, &p, host_gate, &g_nrs) == 0;
    check("a reused pid gets a new row", ok && row_of(&v, b.pid, &r) && r.pid_virt == 4242u &&
          r.uid == 5u && (r.flags & AYANA_SHPROC_F_ALIVE) != 0u);
  }

  finish(&b); finish(&c); finish(&d);
  test_program_gate();
  ayana_keeper_conn_close(&g_kc, host_gate, 57);
  kill(kp, SIGTERM);
  (void)waitpid(kp, NULL, 0);
  unlink(g_sock); unlink(g_lock); unlink(g_state);
  char cmd[128];
  snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_base);
  if (system(cmd) != 0) return 1;

  printf("  identity_host: %d checks, %d failures\n", g_checks, g_failures);
  printf("test_identity_host: %s\n", g_failures ? "FAIL" : "OK");
  return g_failures ? 1 : 0;
}
