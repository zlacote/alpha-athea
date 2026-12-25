/*
 * Milestone 4 - Step 11b host test suite (Full virtual ptrace filtering,
 * regsets, single-step over trapped syscall, breakpoint POKETEXT, debug_active,
 * and ayana-census fd safety, section 4.7).
 */
#define _GNU_SOURCE
#include <elf.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/keeper_ipc.h"
#include "ayana/ns_user.h"
#include "ayana/patch.h"
#include "ayana/shared_state.h"

static int g_checks = 0;
static int g_failures = 0;


static int read_bounded(int fd, void *buf, size_t n, int timeout_ms) {
  struct pollfd pfd = { fd, POLLIN, 0 };
  if (poll(&pfd, 1, timeout_ms) <= 0) return -1;
  ssize_t r = read(fd, buf, n);
  return (r == (ssize_t)n) ? 0 : -1;
}

static int waitpid_bounded(pid_t pid, int *out_st, int timeout_ms) {
  if (pid <= 0) return -1;
  int elapsed = 0;
  while (elapsed < timeout_ms) {
    int st = 0;
    pid_t w = waitpid(pid, &st, WNOHANG);
    if (w == pid) {
      if (out_st) *out_st = st;
      return 0;
    }
    if (w < 0) return -1;
    usleep(5000);
    elapsed += 5;
  }
  kill(pid, SIGKILL);
  waitpid(pid, out_st, 0);
  return -1;
}

static int mock_patch_write_cb(uint64_t page_addr, uint64_t page_size,
                               uint64_t page_off, const void *bytes,
                               uint32_t len, void *ctx) {
  (void)page_size; (void)ctx;
  memcpy((void *)(uintptr_t)(page_addr + page_off), bytes, len);
  return 0;
}

static const char *g_last_check = "the start";
static char g_trail[4096];
static size_t g_trail_len;

/* What the current scenario saw, printed only when the suite hangs. */
static void trail(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(g_trail + g_trail_len, sizeof(g_trail) - g_trail_len, fmt, ap);
  va_end(ap);
  if (n > 0 && g_trail_len + (size_t)n < sizeof(g_trail)) g_trail_len += (size_t)n;
}

static void show_file(int pid, int tid, const char *leaf) {
  char path[96], buf[2048];
  snprintf(path, sizeof(path), "/proc/%d/task/%d/%s", pid, tid, leaf);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  ssize_t n = (fd >= 0) ? read(fd, buf, sizeof(buf) - 1u) : -1;
  if (fd >= 0) close(fd);
  if (n <= 0) return;
  buf[n] = '\0';
  for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n")) {
    if (strcmp(leaf, "status") != 0 || strncmp(l, "State", 5) == 0 || strncmp(l, "TracerPid", 9) == 0 ||
        strncmp(l, "SigPnd", 6) == 0 || strncmp(l, "ShdPnd", 6) == 0 || strncmp(l, "SigBlk", 6) == 0) {
      fprintf(stderr, "    %d/%d %s: %s\n", pid, tid, leaf, l);
    }
  }
}

/* The suite needs a few seconds. When it hangs, say where, while every process
 * still stands as it hung (alarms are not inherited, so only the suite itself
 * gets here). */
static void on_hang(int sig) {
  static const char *const leaves[] = { "status", "wchan", "syscall" };
  (void)sig;
  int kids[64], nkids = 0;
  fprintf(stderr, "  hangs after: %s\n  seen since then: %s\n", g_last_check, g_trail);
  DIR *d = opendir("/proc");
  for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
    char path[300], buf[512], comm[64] = "", *cl;
    int pid = atoi(e->d_name), ppid = 0;
    if (pid <= 0) continue;
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE *f = fopen(path, "re");
    if (!f) continue;
    if (fgets(buf, sizeof(buf), f) && (cl = strrchr(buf, ')')) != NULL) {
      sscanf(cl + 1, " %*c %d", &ppid);
      sscanf(buf, "%*d (%63[^)]", comm);
    }
    fclose(f);
    if (pid != getpid() && ppid != getpid()) continue;
    if (pid != getpid() && nkids < 64) kids[nkids++] = pid;
    fprintf(stderr, "  process %d (%s)\n", pid, comm);
    snprintf(path, sizeof(path), "/proc/%d/task", pid);
    DIR *td = opendir(path);
    for (struct dirent *te; td && (te = readdir(td)) != NULL;) {
      for (size_t i = 0; atoi(te->d_name) > 0 && i < sizeof(leaves) / sizeof(leaves[0]); i++) {
        show_file(pid, atoi(te->d_name), leaves[i]);
      }
    }
    if (td) closedir(td);
  }
  if (d) closedir(d);
  while (nkids > 0) kill(kids[--nkids], SIGKILL); /* they would hold the output open */
  _exit(1);
}

static void check(const char *name, int cond) {
  g_checks++;
  g_last_check = name;
  g_trail_len = 0u;
  g_trail[0] = '\0';
  if (!cond) {
    g_failures++;
    fprintf(stderr, "  FAIL %s\n", name);
  }
}

static long host_nr_from_a64(long a64_nr) {
#if defined(__aarch64__)
  return a64_nr;
#else
  switch (a64_nr) {
    case 56:  return __NR_openat;
    case 57:  return __NR_close;
    case 63:  return __NR_read;
    case 64:  return __NR_write;
    case 73:  return __NR_ppoll;
    case 95:  return __NR_waitid;
    case 101: return __NR_nanosleep;
    case 198: return __NR_socket;
    case 203: return __NR_connect;
    case 206: return __NR_sendto;
    case 207: return __NR_recvfrom;
    case 209: return __NR_getsockopt;
    case 211: return __NR_sendmsg;
    case 212: return __NR_recvmsg;
    case 215: return __NR_munmap;
    case 222: return __NR_mmap;
    case 260: return __NR_wait4;
    default:  return a64_nr;
  }
#endif
}

#define WAIT_GATE_NR(nr) host_nr_from_a64(nr)
#include "wait_gate_host.h"

static long translated_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(host_nr_from_a64(nr), a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

static long host_copy_from(void *dst, const void *src, uint64_t len) {
  if (!src && len > 0) return -EFAULT;
  if (len > 0) memcpy(dst, src, (size_t)len);
  return 0;
}

static long host_copy_to(void *dst, const void *src, uint64_t len) {
  if (!dst && len > 0) return -EFAULT;
  if (len > 0) memcpy(dst, src, (size_t)len);
  return 0;
}

static long host_copy_str(char *dst, const char *src, uint64_t max_len) {
  if (!src) return -EFAULT;
  size_t n = strnlen(src, (size_t)max_len);
  if (n >= (size_t)max_len) return -ENAMETOOLONG;
  memcpy(dst, src, n + 1u);
  return (long)n;
}

static void setup_engine(struct ayana_thread *t, struct ayana_alloc_pool *pool,
                         struct ayana_arena *ar, struct ayana_header_page *hdr,
                         struct ayana_runtime_ops *ops, const char *root_dir,
                         uint32_t rpid, uint32_t vpid) {
  memset(hdr, 0, sizeof(*hdr));
  memset(t, 0, sizeof(*t));
  t->ops = ops; t->header = hdr; t->arena = ar;
  t->window_base = AYANA_WINDOW_BASE_64;
  t->window_size = AYANA_WINDOW_SIZE_64;
  t->pid_real = rpid; t->pid_virt = vpid;
  t->tid_real = rpid; t->tid_virt = vpid;

  struct ayana_min_setup_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.pool = pool; scfg.arena = ar;
  scfg.brk_base = 0x20000000ULL;
  scfg.real_nofile_max = 4096ULL;
  scfg.init_nofile_cur = 1024ULL;
  scfg.init_nofile_max = 1024ULL;
  scfg.root_real = root_dir;
  scfg.root_kreal = root_dir;
  scfg.root_fd = -1;
  scfg.real_uid = (uint32_t)getuid();
  scfg.real_gid = (uint32_t)getgid();
  scfg.has_tok_creds = 1u;
  scfg.cap_eff = AYANA_CAP_FULL_MASK;
  scfg.cap_prm = AYANA_CAP_FULL_MASK;
  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &scfg);
}

static int register_proc(struct ayana_keeper_conn *kc, uint32_t rpid, uint32_t vpid, uint32_t ppid_v) {
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  struct ayana_keeper_req rq;
  struct ayana_keeper_rep rp;
  memset(&rq, 0, sizeof(rq));
  rq.op = AYANA_KOP_PROC_FORK;
  rq.pid_real = rpid;
  rq.tid_real = rpid;
  rq.pid_virt = vpid;
  rq.arg0 = ppid_v;
  return (ayana_keeper_conn_rpc(kc, &rq, &rp, translated_gate, &knrs) == 0) ? 1 : 0;
}

static void on_runtime_sigsys(int sig, siginfo_t *si, void *uc_v) {
  (void)sig; (void)si;
  /* Mimic Ayana runtime gate issuing an internal syscall (getpid) + writing emulated result 7777! */
  (void)syscall(__NR_getpid);
#if defined(__x86_64__)
  ucontext_t *uc = (ucontext_t *)uc_v;
  uc->uc_mcontext.gregs[REG_RAX] = 7777;
#elif defined(__aarch64__)
  ucontext_t *uc = (ucontext_t *)uc_v;
  uc->uc_mcontext.regs[0] = 7777;
#else
  (void)uc_v;
#endif
}

static int install_getuid_trap_filter(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = on_runtime_sigsys;
  sa.sa_flags = SA_SIGINFO;
  if (sigaction(SIGSYS, &sa, NULL) != 0) return -1;

  struct sock_filter flt[] = {
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, nr)),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)__NR_getuid, 0, 1),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | AYANA_TAG_ENGINE),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = { (unsigned short)(sizeof(flt) / sizeof(flt[0])), flt };
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
  return (int)syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog);
}

static int read_prstatus(struct ayana_thread *tracer, int32_t vpid,
                         uint64_t *out_nr, uint64_t *out_ret, uint64_t *out_pc,
                         void *raw_out, size_t raw_cap, size_t *raw_got) {
  uint8_t buf[512];
  memset(buf, 0, sizeof(buf));
  struct { uint64_t base; uint64_t len; } iov = { (uint64_t)(uintptr_t)buf, sizeof(buf) };
  long r = ayana_engine_syscall(tracer, 117, (long[6]){0x4204 /* GETREGSET */, vpid, NT_PRSTATUS, (long)(uintptr_t)&iov, 0, 0}, 0);
  if (r != 0) return -1;
  if (raw_out && raw_cap > 0u) {
    size_t n = (iov.len < raw_cap) ? (size_t)iov.len : raw_cap;
    memcpy(raw_out, buf, n);
    if (raw_got) *raw_got = n;
  }
#if defined(__x86_64__)
  uint64_t *u = (uint64_t *)buf;
  if (out_nr)  *out_nr  = u[15]; /* orig_rax */
  if (out_ret) *out_ret = u[10]; /* rax */
  if (out_pc)  *out_pc  = u[16]; /* rip */
#elif defined(__aarch64__)
  uint64_t *u = (uint64_t *)buf;
  if (out_nr)  *out_nr  = u[8];  /* x8 */
  if (out_ret) *out_ret = u[0];  /* x0 */
  if (out_pc)  *out_pc  = u[32]; /* pc */
#endif
  return 0;
}

static void run_step11b_suite(void) {
  char base[] = "/tmp/ayana-s11b-XXXXXX";
  check("s11b: mkdtemp", mkdtemp(base) != NULL);

  char lock_p[128], state_p[128], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s11b-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "111", (char *)NULL);
    _exit(127);
  }

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  int conn_ok = 0;
  for (int w = 0; w < 60; w++) {
    if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0) {
      conn_ok = 1; break;
    }
    usleep(20000);
  }
  int shfd = open(state_p, O_RDONLY | O_CLOEXEC);

  static uint8_t p1[512 * 1024];
  struct ayana_alloc_pool pool1; struct ayana_arena ar1;
  ayana_alloc_pool_init(&pool1, p1, sizeof(p1)); ayana_arena_init(&ar1, &pool1);
  wait_gate_install();
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, host_wait_gate };
  struct ayana_header_page h1; struct ayana_thread t_tracer;
  setup_engine(&t_tracer, &pool1, &ar1, &h1, &ops, base, (uint32_t)getpid(), 100u);
  t_tracer.keeper_conn = &kc;
  int att_ok = (conn_ok && shfd >= 0 && ayana_min_attach_shstate(&t_tracer, shfd, 98304u) == 0 &&
                register_proc(&kc, (uint32_t)getpid(), 100u, 1u));

  /* S11b-1: Real PTRACE_GETREGSET / PTRACE_SETREGSET + runtime-window PC guard (-EIO)
   * + verify VP_TEST_SKEW_STARTTIME is refused (-EIO) when --test-hooks is NOT passed! */
  int s1_ok = 0;
  {
    int p[2] = {-1, -1};
    if (att_ok && pipe(p) == 0) {
      pid_t c = fork();
      if (c == 0) {
        close(p[0]);
#ifdef PR_SET_PTRACER
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
        char rdy = 'R';
        ssize_t _w = write(p[1], &rdy, 1); (void)_w;
        close(p[1]);
        sleep(30);
        _exit(0);
      }
      close(p[1]);
      char rdy = 0;
      ssize_t _r = read(p[0], &rdy, 1); (void)_r;
      close(p[0]);
      if (c > 0) {
        register_proc(&kc, (uint32_t)c, 210u, 100u);
        long ra = ayana_engine_syscall(&t_tracer, 117, (long[6]){16 /* ATTACH */, 210, 0, 0, 0, 0}, 0);
        int ws = 0;
        long rw = ayana_engine_syscall(&t_tracer, 260, (long[6]){210, (long)(uintptr_t)&ws, 0, 0, 0, 0}, 0);
        long r_hook_off = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x7f01L, 210, 0, 0, 0, 0}, 0);
        long r_hook2_off = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x7f02L, 210, 0, 0, 0, 0}, 0);

        uint8_t rbuf[512], rbuf2[512];
        size_t rlen = 0u, rlen2 = 0u;
        uint64_t nr1 = 0, ret1 = 0, pc1 = 0;
        int gr1 = read_prstatus(&t_tracer, 210, &nr1, &ret1, &pc1, rbuf, sizeof(rbuf), &rlen);

        /* Mutate a callee-saved/scratch register, SETREGSET, read back and verify! */
        uint8_t mod[512];
        memcpy(mod, rbuf, sizeof(mod));
        uint64_t sentinel = 0x13572468abcdef01ULL;
#if defined(__x86_64__)
        size_t test_reg_off = 0u; /* r15 */
        size_t pc_off = 16u * sizeof(uint64_t);
#elif defined(__aarch64__)
        size_t test_reg_off = 19u * sizeof(uint64_t); /* x19 */
        size_t pc_off = 32u * sizeof(uint64_t);
#endif
        memcpy(mod + test_reg_off, &sentinel, sizeof(sentinel));
        struct { uint64_t base; uint64_t len; } wiov = { (uint64_t)(uintptr_t)mod, (uint64_t)rlen };
        long sr_ok = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4205 /* SETREGSET */, 210, NT_PRSTATUS, (long)(uintptr_t)&wiov, 0, 0}, 0);
        int gr2 = read_prstatus(&t_tracer, 210, NULL, NULL, NULL, rbuf2, sizeof(rbuf2), &rlen2);
        uint64_t got_sent = 0ULL;
        memcpy(&got_sent, rbuf2 + test_reg_off, sizeof(got_sent));

        /* Attempt SETREGSET with PC inside runtime window [0x7f00000000, 0x7f40000000) -> -EIO! */
        uint8_t badpc[512];
        memcpy(badpc, rbuf, sizeof(badpc));
        uint64_t win_pc = AYANA_WINDOW_BASE_64 + 0x2000ULL;
        memcpy(badpc + pc_off, &win_pc, sizeof(win_pc));
        struct { uint64_t base; uint64_t len; } biov = { (uint64_t)(uintptr_t)badpc, (uint64_t)rlen };
        long sr_bad = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4205, 210, NT_PRSTATUS, (long)(uintptr_t)&biov, 0, 0}, 0);

        long rd = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 210, 0, 0, 0, 0}, 0);
        kill(c, SIGKILL); (void)waitpid_bounded(c, NULL, 3000);
        s1_ok = (ra == 0 && rw == 210 && r_hook_off == -EIO && r_hook2_off == -EIO &&
                 gr1 == 0 && rlen >= 216u && pc1 != 0ULL &&
                 sr_ok == 0 && gr2 == 0 && got_sent == sentinel &&
                 sr_bad == -EIO && rd == 0);
      }
    }
  }
  check("s11b-1: real PTRACE_GETREGSET/SETREGSET round-trips registers, blocks window PC (-EIO), and rejects test hook without --test-hooks",
        s1_ok == 1);

  /* S11b-2: PTRACE_SYSCALL filtering across seccomp RET_TRAP | AYANA_TAG_ENGINE!
   * Verifies debugger sees clean (entry getuid, exit getuid with return 7777) and
   * NEVER sees SIGSYS (31), internal gate getpid, or rt_sigreturn! */
  int s2_ok = 0;
  {
    int p[2] = {-1, -1}, g[2] = {-1, -1};
    if (att_ok && pipe(p) == 0 && pipe(g) == 0) {
      pid_t c = fork();
      if (c == 0) {
        close(p[0]); close(g[1]);
#ifdef PR_SET_PTRACER
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
        if (install_getuid_trap_filter() != 0) _exit(99);
        char rdy = 'R';
        ssize_t _w = write(p[1], &rdy, 1); (void)_w;
        char go = 0;
        ssize_t _r = read(g[0], &go, 1); (void)_r;
        long u_res = syscall(__NR_getuid);
        ssize_t _w2 = write(p[1], &u_res, sizeof(u_res)); (void)_w2;
        close(p[1]); close(g[0]);
        _exit(0);
      }
      close(p[1]); close(g[0]);
      char rdy = 0;
      ssize_t _r = read(p[0], &rdy, 1); (void)_r;
      if (c > 0) {
        register_proc(&kc, (uint32_t)c, 220u, 100u);
        long ra = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 220, 0, 0, 0, 0}, 0);
        int ws = 0;
        (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){220, (long)(uintptr_t)&ws, 0, 0, 0, 0}, 0);
        long ro = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4200, 220, 0, 1 /* PTRACE_O_TRACESYSGOOD */, 0, 0}, 0);
        /* Unblock child's read() before resuming with PTRACE_SYSCALL */
        char go = 'G';
        ssize_t _wg = write(g[1], &go, 1); (void)_wg;
        close(g[1]);

        int saw_sigsys = 0, saw_getpid = 0, saw_sigret = 0;
        int info_ok = 0;
        int saw_getuid_total = 0, saw_getuid_enter = 0, saw_getuid_exit_7777 = 0;
        long r_res = ayana_engine_syscall(&t_tracer, 117, (long[6]){24 /* SYSCALL */, 220, 0, 0, 0, 0}, 0);
        for (int iter = 0; r_res == 0 && iter < 40; iter++) {
          int wst = 0;
          long wp = ayana_engine_syscall(&t_tracer, 260, (long[6]){220, (long)(uintptr_t)&wst, 0, 0, 0, 0}, 0);
          trail(" [%ld %x", wp, (unsigned)wst);
          if (wp <= 0) break;
          if (WIFEXITED(wst) || WIFSIGNALED(wst)) break;
          if (!WIFSTOPPED(wst)) break;
          int sig = WSTOPSIG(wst);
          if (sig == SIGSYS) saw_sigsys = 1;
          if (sig == (SIGTRAP | 0x80)) {
            uint64_t nr = 0, rv = 0;
            if (read_prstatus(&t_tracer, 220, &nr, &rv, NULL, NULL, 0u, NULL) == 0) {
              trail(" nr %ld ret %ld", (long)nr, (long)rv);
              if ((long)nr == __NR_getpid) saw_getpid = 1;
              if ((long)nr == __NR_rt_sigreturn) saw_sigret = 1;
              if ((long)nr == __NR_getuid) {
                saw_getuid_total++;
                if ((int64_t)rv == -ENOSYS) saw_getuid_enter++;
                else if (rv == 7777ULL) saw_getuid_exit_7777++;
                struct { uint8_t op, pad[3]; uint32_t arch; uint64_t ip, sp, v[7]; } gi;
                memset(&gi, 0xee, sizeof(gi));
                long gn = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x420e /* GET_SYSCALL_INFO */, 220, (long)sizeof(gi), (long)(uintptr_t)&gi, 0, 0}, 0);
                if ((int64_t)rv == -ENOSYS) {
                  info_ok += (gn == 80 && gi.op == 1u && gi.v[0] == (uint64_t)__NR_getuid && gi.sp != 0ULL);
                } else {
                  info_ok += (gn == 33 && gi.op == 2u && gi.v[0] == 7777ULL && (gi.v[1] & 0xffULL) == 0ULL);
                }
              }
            }
          }
          r_res = ayana_engine_syscall(&t_tracer, 117, (long[6]){24, 220, 0, 0, 0, 0}, 0);
          trail(" go %ld]", r_res);
        }
        long child_u = -1;
        (void)read_bounded(p[0], &child_u, sizeof(child_u), 2000);
        close(p[0]);
        (void)waitpid_bounded(c, NULL, 3000);
        s2_ok = (ra == 0 && ro == 0 && !saw_sigsys && !saw_getpid && !saw_sigret &&
                 saw_getuid_total == 2 && saw_getuid_enter == 1 && saw_getuid_exit_7777 == 1 && child_u == 7777L);
        check("s11b-2: PTRACE_GET_SYSCALL_INFO tells the entry from the exit", info_ok == 2);
      } else {
        close(p[0]); close(g[1]);
      }
    }
  }
  check("s11b-2: PTRACE_SYSCALL hides SIGSYS/gate/rt_sigreturn and delivers clean (entry getuid, exit getuid == 7777)",
        s2_ok == 1);

  /* S11b-3: PTRACE_SINGLESTEP steps cleanly across normal instructions AND steps over a
   * trapped seccomp syscall as one step (no SIGSYS leak, emulated return 7777 intact)! */
  int s3_ok = 0;
  {
    int p[2] = {-1, -1};
    if (att_ok && pipe(p) == 0) {
      pid_t c = fork();
      if (c == 0) {
        close(p[0]);
#ifdef PR_SET_PTRACER
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
        if (install_getuid_trap_filter() != 0) _exit(99);
        char rdy = 'R';
        ssize_t _w = write(p[1], &rdy, 1); (void)_w;
        /* Stop ourselves so tracer steps directly over the trapped getuid call! */
        raise(SIGSTOP);
        long u_res = syscall(__NR_getuid);
        ssize_t _w2 = write(p[1], &u_res, sizeof(u_res)); (void)_w2;
        close(p[1]);
        _exit(0);
      }
      close(p[1]);
      char rdy = 0;
      ssize_t _r = read(p[0], &rdy, 1); (void)_r;
      usleep(10000); /* let child reach raise(SIGSTOP) */
      if (c > 0) {
        register_proc(&kc, (uint32_t)c, 230u, 100u);
        long ra = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 230, 0, 0, 0, 0}, 0);
        int ws = 0;
        (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){230, (long)(uintptr_t)&ws, 0, 0, 0, 0}, 0);
        kill(c, SIGCONT);

        int saw_sigsys = 0, trap_steps = 0, saw_7777 = 0;
        uint64_t prev_pc = 0ULL;
        int pc_moved = 0;
        for (int step = 0; step < 80; step++) {
          long rss = ayana_engine_syscall(&t_tracer, 117, (long[6]){9 /* SINGLESTEP */, 230, 0, 0, 0, 0}, 0);
          if (rss != 0) break;
          int wst = 0;
          long wp = ayana_engine_syscall(&t_tracer, 260, (long[6]){230, (long)(uintptr_t)&wst, 0, 0, 0, 0}, 0);
          if (wp <= 0 || !WIFSTOPPED(wst)) break;
          int sig = WSTOPSIG(wst);
          if (sig == SIGSYS) { saw_sigsys = 1; break; }
          if (sig == SIGTRAP) {
            trap_steps++;
            uint64_t retv = 0ULL, cur_pc = 0ULL;
            if (read_prstatus(&t_tracer, 230, NULL, &retv, &cur_pc, NULL, 0u, NULL) == 0) {
              if (prev_pc != 0ULL && cur_pc != prev_pc) pc_moved = 1;
              prev_pc = cur_pc;
              if (retv == 7777ULL) { saw_7777 = 1; break; }
            }
          }
        }
        long rd = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 230, 0, 0, 0, 0}, 0);
        long child_u = -1;
        (void)read_bounded(p[0], &child_u, sizeof(child_u), 2000);
        close(p[0]);
        (void)waitpid_bounded(c, NULL, 3000);
        s3_ok = (ra == 0 && !saw_sigsys && trap_steps >= 2 && pc_moved && saw_7777 && rd == 0 && child_u == 7777L);
      } else {
        close(p[0]);
      }
    }
  }
  check("s11b-3: PTRACE_SINGLESTEP advances PC and steps over trapped seccomp syscall cleanly without SIGSYS leak",
        s3_ok == 1);

  /* S11b-4: PTRACE_POKETEXT writes into a read-only PROT_READ|PROT_EXEC code page (gdb breakpoint)
   * AND keeper toggles header->debug_active 0 -> 1 on ATTACH and 1 -> 0 on DETACH! */
  int s4_ok = 0;
  {
    int p[2] = {-1, -1};
    if (att_ok && pipe(p) == 0) {
      pid_t c = fork();
      if (c == 0) {
        close(p[0]);
#ifdef PR_SET_PTRACER
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
        /* Map a read-only executable page + mock ayana_header_page at AYANA_HEADER_ADDR_64! */
        void *ro_code = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint64_t orig_word = 0x9090909090909090ULL;
        if (ro_code != MAP_FAILED) {
          memcpy(ro_code, &orig_word, sizeof(orig_word));
          mprotect(ro_code, 4096, PROT_READ | PROT_EXEC);
        }
        void *hdr_pg = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        uint64_t has_hdr = 0ULL;
        if (hdr_pg == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) {
          struct ayana_header_page *hp = (struct ayana_header_page *)hdr_pg;
          memset(hp, 0, sizeof(*hp));
          hp->magic = AYANA_HEADER_MAGIC;
          hp->version = AYANA_HEADER_VERSION;
          has_hdr = 1ULL;
        }
        uint64_t msg[2] = { (uint64_t)(uintptr_t)ro_code, has_hdr };
        ssize_t _w = write(p[1], msg, sizeof(msg)); (void)_w;
        sleep(30);
        _exit(0);
      }
      close(p[1]);
      uint64_t msg[2] = {0ULL, 0ULL};
      ssize_t _r = read(p[0], msg, sizeof(msg)); (void)_r;
      close(p[0]);
      if (c > 0 && msg[0] != 0ULL && msg[1] == 1ULL) {
        register_proc(&kc, (uint32_t)c, 240u, 100u);
        long ra = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 240, 0, 0, 0, 0}, 0);
        int ws = 0;
        (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){240, (long)(uintptr_t)&ws, 0, 0, 0, 0}, 0);

        /* Verify header->debug_active == 1 while attached! */
        uint64_t dbg1 = 0ULL;
        struct iovec loc1 = { &dbg1, sizeof(dbg1) };
        struct iovec rem1 = { (void *)(uintptr_t)(AYANA_HEADER_ADDR_64 + offsetof(struct ayana_header_page, debug_active)), sizeof(dbg1) };
        ssize_t rd1 = process_vm_readv(c, &loc1, 1, &rem1, 1, 0);

        /* PTRACE_POKETEXT into read-only PROT_READ|PROT_EXEC code page (breakpoint 0xcc)! */
        uint64_t bp_word = 0x90909090909090ccULL, read_bp = 0ULL;
        long r_pt = ayana_engine_syscall(&t_tracer, 117, (long[6]){4 /* POKETEXT */, 240, (long)msg[0], (long)bp_word, 0, 0}, 0);
        long r_gt = ayana_engine_syscall(&t_tracer, 117, (long[6]){1 /* PEEKTEXT */, 240, (long)msg[0], (long)(uintptr_t)&read_bp, 0, 0}, 0);
        long r_det = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 240, 0, 0, 0, 0}, 0);

        /* Verify header->debug_active == 0 after DETACH! */
        uint64_t dbg2 = 99ULL;
        struct iovec loc2 = { &dbg2, sizeof(dbg2) };
        ssize_t rd2 = process_vm_readv(c, &loc2, 1, &rem1, 1, 0);

        kill(c, SIGKILL); (void)waitpid_bounded(c, NULL, 3000);
        s4_ok = (ra == 0 && rd1 == 8 && dbg1 == 1ULL &&
                 r_pt == 0 && r_gt == 0 && read_bp == bp_word &&
                 r_det == 0 && rd2 == 8 && dbg2 == 0ULL);
      } else if (c > 0) {
        kill(c, SIGKILL); (void)waitpid_bounded(c, NULL, 3000);
      }
    }
  }
  check("s11b-4: PTRACE_POKETEXT patches read-only PROT_READ|PROT_EXEC code page and keeper toggles header->debug_active 0->1->0",
        s4_ok == 1);

  /* S11b-5: ayana-census probes every syscall with small numeric arguments. Its probe
   * children must not reach the caller's stdin that way, and it writes only to stdout. */
  int s5_ok = 0;
  {
    char cen_in[256], cen_err[256];
    snprintf(cen_in, sizeof(cen_in), "%s/census_stdin", base);
    snprintf(cen_err, sizeof(cen_err), "%s/census_stderr", base);
    int cfd0 = open(cen_in, O_RDWR | O_CREAT | O_TRUNC, 0666);
    int cfd2 = open(cen_err, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (cfd0 >= 0 && cfd2 >= 0) {
      fchmod(cfd0, 0666);
      fchmod(cfd2, 0666);
      pid_t cp = fork();
      if (cp == 0) {
        dup2(cfd0, 0);
        dup2(cfd2, 2);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 1); close(dn); }
        close(cfd0); close(cfd2);
        execl("./build/bin/ayana-census", "ayana-census", (char *)NULL);
        _exit(127);
      }
      int cst = 0;
      /* census takes about 3 s here; its worst case is 32 batches of ~1 s alarm waits, so bound at 60 s */
      int w_ok = (cp > 0 && waitpid_bounded(cp, &cst, 60000) == 0);
      struct stat st0, st2;
      memset(&st0, 0, sizeof(st0));
      memset(&st2, 0, sizeof(st2));
      if (w_ok && fstat(cfd0, &st0) == 0 && fstat(cfd2, &st2) == 0 &&
          WIFEXITED(cst) && WEXITSTATUS(cst) == 0) {
        s5_ok = ((st0.st_mode & 0777) == 0666 && st2.st_size == 0);
      }
      if (s5_ok != 1) {
        printf("  s11b-5 detail: waited=%d exited=%d exit_status=%d stdin_mode=%o stderr_size=%lld\n",
               w_ok, WIFEXITED(cst) ? 1 : 0, WIFEXITED(cst) ? WEXITSTATUS(cst) : -1,
               (unsigned)(st0.st_mode & 0777), (long long)st2.st_size);
      }
    }
    if (cfd0 >= 0) close(cfd0);
    if (cfd2 >= 0) close(cfd2);
    unlink(cen_in);
    unlink(cen_err);
  }
  check("s11b-5: ayana-census leaves the caller's stdin mode alone and prints nothing on stderr",
        s5_ok == 1);

  /* S11b-6: ayana_patch_sync_debug restores patched sites to original `svc #0` on
   * debug_active 0 -> 1 without marking them permanently unpatchable, and allows
   * re-patching once debug_active returns to 0 (debug-mode patch lifecycle). */
  int s6_ok = 0;
  {
    void *mem = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem != MAP_FAILED) {
      uint64_t code_pg = (uint64_t)(uintptr_t)mem;
      uint64_t stub_pg = code_pg + 4096ULL;
      uint64_t site_pc = code_pg + 64ULL;
      uint32_t orig_svc = AYANA_AARCH64_SVC0_INSN;
      memcpy((void *)(uintptr_t)site_pc, &orig_svc, 4u);

      struct ayana_patch_table pt;
      ayana_patch_table_init(&pt);
      int blk_ok = (ayana_patch_add_block(&pt, stub_pg, 4096ULL, stub_pg, 4096ULL) == 0);
      uint64_t stub_pc = 0ULL;
      uint32_t stub_insns[AYANA_PATCH_STUB_INSNS];
      uint32_t bl_word = 0u;
      int mk_ok = blk_ok && (ayana_patch_alloc_site(&pt, site_pc, &stub_pc, &bl_word, stub_insns) >= 0);
      if (mk_ok) memcpy((void *)(uintptr_t)site_pc, &bl_word, 4u);
      uint32_t patched_word = 0u;
      memcpy(&patched_word, (void *)(uintptr_t)site_pc, 4u);

      uint32_t unpatched_flag = 0u;
      int allow_dbg = ayana_patch_sync_debug(&pt, 1ULL, &unpatched_flag, 4096ULL, mock_patch_write_cb, NULL);
      uint32_t flag_during = unpatched_flag;
      uint32_t restored_word = 0u;
      memcpy(&restored_word, (void *)(uintptr_t)site_pc, 4u);
      int still_patchable = !ayana_patch_is_unpatchable(&pt, site_pc);

      int allow_after = ayana_patch_sync_debug(&pt, 0ULL, &unpatched_flag, 4096ULL, mock_patch_write_cb, NULL);
      uint64_t stub_pc2 = 0ULL;
      uint32_t bl_word2 = 0u;
      int repatch_ok = (ayana_patch_alloc_site(&pt, site_pc, &stub_pc2, &bl_word2, stub_insns) >= 0);
      if (repatch_ok) memcpy((void *)(uintptr_t)site_pc, &bl_word2, 4u);

      uint64_t rtail = ayana_patch_unpatch_and_make_retry_ex(&pt, stub_pc2 + 4ULL, 4096ULL, 0,
                                                             mock_patch_write_cb, NULL);
      uint32_t tmp_restored = 0u;
      memcpy(&tmp_restored, (void *)(uintptr_t)site_pc, 4u);
      int tmp_still_patchable = !ayana_patch_is_unpatchable(&pt, site_pc);

      munmap(mem, 3 * 4096);
      s6_ok = (mk_ok && patched_word != orig_svc &&
               allow_dbg == 0 && flag_during == 1u &&
               restored_word == orig_svc && still_patchable &&
               allow_after == 1 && unpatched_flag == 0u &&
               repatch_ok && rtail != 0ULL &&
               tmp_restored == orig_svc && tmp_still_patchable);
    }
  }
  check("s11b-6: ayana_patch_sync_debug restores svc #0 on debug_active 0->1 and temporary unpatch stays re-patchable after DETACH",
        s6_ok == 1);

  /* S11b-7: Corrupt mapped AYANA_HEADER_ADDR_64 magic fails PTRACE_ATTACH with -EIO and
   * rolls back the virtual trace entry cleanly (fail-closed header verification). */
  int s7_ok = 0;
  {
    int p7[2] = {-1, -1};
    if (att_ok && pipe(p7) == 0) {
      pid_t c7 = fork();
      if (c7 == 0) {
        close(p7[0]);
#ifdef PR_SET_PTRACER
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
        void *bad_hdr = mmap((void *)(uintptr_t)AYANA_HEADER_ADDR_64, 4096,
                             PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        uint8_t mapped = 0u;
        if (bad_hdr == (void *)(uintptr_t)AYANA_HEADER_ADDR_64) {
          memset(bad_hdr, 0xaa, 4096);
          mapped = 1u;
        }
        ssize_t _w = write(p7[1], &mapped, 1); (void)_w;
        sleep(30);
        _exit(0);
      }
      close(p7[1]);
      uint8_t mapped = 0u;
      (void)read_bounded(p7[0], &mapped, 1, 2000);
      close(p7[0]);
      if (c7 > 0 && mapped == 1u) {
        register_proc(&kc, (uint32_t)c7, 244u, 100u);
        long ra_bad = ayana_engine_syscall(&t_tracer, 117, (long[6]){16 /* ATTACH */, 244, 0, 0, 0, 0}, 0);
        long rd_none = ayana_engine_syscall(&t_tracer, 117, (long[6]){17 /* DETACH */, 244, 0, 0, 0, 0}, 0);
        kill(c7, SIGKILL); (void)waitpid_bounded(c7, NULL, 2000);
        s7_ok = (ra_bad == -EIO && rd_none == -ESRCH);
      } else if (c7 > 0) {
        kill(c7, SIGKILL); (void)waitpid_bounded(c7, NULL, 2000);
      }
    }
  }
  check("s11b-7: corrupt AYANA_HEADER_ADDR_64 rejects PTRACE_ATTACH with -EIO and rolls back cleanly",
        s7_ok == 1);

  /* S11b-8: End-to-end strace flow (PTRACE_TRACEME + execve -> PTRACE_EVENT_EXEC resets
   * in_trapped_emul and subsequent PTRACE_SYSCALL traces the exec'd binary cleanly to exit!). */
  int s8_ok = 0;
  {
    int p8[2] = {-1, -1}, g8[2] = {-1, -1};
    if (att_ok && pipe(p8) == 0 && pipe(g8) == 0) {
      pid_t c8 = fork();
      if (c8 == 0) {
        close(p8[0]); close(g8[1]);
#ifdef PR_SET_PTRACER
        (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
        char rdy = 'R';
        ssize_t _w = write(p8[1], &rdy, 1); (void)_w;
        char go = 0;
        ssize_t _r = read(g8[0], &go, 1); (void)_r;
        close(p8[1]); close(g8[0]);
        raise(SIGSTOP);
        char *const av[] = { "/bin/true", NULL };
        char *const ev[] = { NULL };
        execve("/bin/true", av, ev);
        execve("/usr/bin/true", av, ev);
        _exit(127);
      }
      close(p8[1]); close(g8[0]);
      char rdy = 0;
      (void)read_bounded(p8[0], &rdy, 1, 2000);
      close(p8[0]);
      if (c8 > 0) {
        register_proc(&kc, (uint32_t)c8, 245u, 100u);
        struct ayana_keeper_conn kc_c8;
        ayana_keeper_conn_init(&kc_c8);
        int kc8_ok = (ayana_keeper_conn_connect(&kc_c8, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0);
        static uint8_t p8_mem[256 * 1024];
        struct ayana_alloc_pool pool8; struct ayana_arena ar8;
        ayana_alloc_pool_init(&pool8, p8_mem, sizeof(p8_mem)); ayana_arena_init(&ar8, &pool8);
        struct ayana_header_page h8; struct ayana_thread t_c8;
        setup_engine(&t_c8, &pool8, &ar8, &h8, &ops, base, (uint32_t)c8, 245u);
        t_c8.keeper_conn = &kc_c8;
        (void)ayana_min_attach_shstate(&t_c8, shfd, 98304u);

        long tm_rc = kc8_ok ? ayana_engine_syscall(&t_c8, 117, (long[6]){0 /* TRACEME */, 0, 0, 0, 0, 0}, 0) : -1;
        ayana_keeper_conn_close(&kc_c8, translated_gate, 57);

        char go = 'G';
        ssize_t _wg = write(g8[1], &go, 1); (void)_wg;
        close(g8[1]);

        int ws0 = 0;
        long w0 = (tm_rc == 0) ? ayana_engine_syscall(&t_tracer, 260, (long[6]){245, (long)(uintptr_t)&ws0, 0, 0, 0, 0}, 0) : -1;
        long ro8 = (w0 == 245) ? ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4200, 245, 0, 1 | 0x10 /* TRACESYSGOOD|TRACEEXEC */, 0, 0}, 0) : -1;
        long r_res = (ro8 == 0) ? ayana_engine_syscall(&t_tracer, 117, (long[6]){24 /* SYSCALL */, 245, 0, 0, 0, 0}, 0) : -1;

        int saw_exec_ev = 0, post_exec_syscalls = 0, exited_clean = 0;
        for (int iter = 0; r_res == 0 && iter < 400; iter++) {
          int wst = 0;
          long wp = ayana_engine_syscall(&t_tracer, 260, (long[6]){245, (long)(uintptr_t)&wst, 0, 0, 0, 0}, 0);
          if (wp <= 0) break;
          if (WIFEXITED(wst)) { exited_clean = (WEXITSTATUS(wst) == 0); break; }
          if (WIFSIGNALED(wst)) break;
          if (!WIFSTOPPED(wst)) break;
          int ev = (wst >> 16) & 0xff;
          int sig = WSTOPSIG(wst);
          if (ev == 4 /* PTRACE_EVENT_EXEC */) {
            saw_exec_ev = 1;
          } else if (saw_exec_ev && sig == (SIGTRAP | 0x80)) {
            post_exec_syscalls++;
          }
          r_res = ayana_engine_syscall(&t_tracer, 117, (long[6]){24, 245, 0, 0, 0, 0}, 0);
        }
        if (!exited_clean) {
          int wst = 0;
          if (waitpid_bounded(c8, &wst, 2000) == 0 && WIFEXITED(wst) && WEXITSTATUS(wst) == 0) {
            exited_clean = 1;
          }
        }
        s8_ok = (tm_rc == 0 && w0 == 245 && ro8 == 0 && saw_exec_ev == 1 &&
                 post_exec_syscalls >= 2 && exited_clean == 1);
      } else {
        close(g8[1]);
      }
    }
  }
  check("s11b-8: strace TRACEME + execve delivers PTRACE_EVENT_EXEC and traces post-exec syscalls cleanly to exit",
        s8_ok == 1);

  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}

int main(void) {
  signal(SIGALRM, on_hang);
  alarm(40);
  run_step11b_suite();
  printf("  step11b_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_step11b_host: FAIL\n");
    return 1;
  }
  printf("test_step11b_host: OK\n");
  return 0;
}
