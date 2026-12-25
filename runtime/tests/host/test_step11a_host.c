/*
 * Milestone 4 - Step 11a host test suite (Virtual ptrace foundation, section 4.7).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/keeper_ipc.h"
#include "ayana/mount.h"
#include "ayana/ns_user.h"
#include "ayana/shared_state.h"
#include "ayana/vfd.h"

static int g_checks = 0;
static int g_failures = 0;


static long translated_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5);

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

static pid_t spawn_sleeper_ptraceable(void) {
  int rp[2] = {-1, -1};
  if (pipe(rp) != 0) return -1;
  pid_t p = fork();
  if (p == 0) {
    close(rp[0]);
#ifdef PR_SET_PTRACER
    (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
    char b = 'R';
    ssize_t _w = write(rp[1], &b, 1); (void)_w;
    close(rp[1]);
    sleep(30);
    _exit(0);
  }
  close(rp[1]);
  char b = 0;
  (void)read_bounded(rp[0], &b, 1, 2000);
  close(rp[0]);
  return p;
}

static int g_inj_mode = 0;
static int g_inj_recv_cnt = 0;
static int g_inj_saw_spin = 0;

static long waitid_inject_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  if (nr == 211 /* NR_SENDMSG */ && g_inj_mode != 0) {
    return (long)sizeof(struct ayana_keeper_req);
  }
  if (nr == 212 /* NR_RECVMSG */ && g_inj_mode != 0) {
    g_inj_recv_cnt++;
    if (g_inj_recv_cnt > 80) {
      g_inj_saw_spin = 1;
      return -ECHILD;
    }
    return (g_inj_mode == 1) ? -EIO : -EAGAIN;
  }
  if (nr == 101 /* NR_NANOSLEEP */ && g_inj_mode != 0) {
    return 0;
  }
  return translated_gate(nr, a0, a1, a2, a3, a4, a5);
}

static void check(const char *name, int cond) {
  g_checks++;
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
    case 17:  return __NR_getcwd;
    case 25:  return __NR_fcntl;
    case 56:  return __NR_openat;
    case 57:  return __NR_close;
    case 63:  return __NR_read;
    case 64:  return __NR_write;
    case 78:  return __NR_readlinkat;
    case 79:  return __NR_newfstatat;
    case 80:  return __NR_fstat;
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
    case 270: return __NR_process_vm_readv;
    case 271: return __NR_process_vm_writev;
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
                         uint32_t rpid, uint32_t vpid, uint32_t uid, uint64_t caps) {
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
  scfg.ruid = uid; scfg.euid = uid; scfg.suid = uid; scfg.fsuid = uid;
  scfg.cap_eff = caps;
  scfg.cap_prm = caps;
  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &scfg);
}

static long vfd_read_path(struct ayana_thread *t, const char *path, char *out, size_t cap) {
  out[0] = '\0';
  long fd = ayana_engine_syscall(t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)path, O_RDONLY, 0, 0, 0}, 0);
  if (fd < 0) return fd;
  long r = ayana_engine_syscall(t, 63, (long[6]){fd, (long)(uintptr_t)out, (long)(cap - 1u), 0, 0, 0}, 0);
  if (r >= 0) out[r] = '\0';
  ayana_engine_syscall(t, 57, (long[6]){fd, 0, 0, 0, 0, 0}, 0);
  return r;
}

static int register_proc(struct ayana_keeper_conn *kc, uint32_t rpid, uint32_t vpid,
                         uint32_t ppid_v, uint32_t uid) {
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  struct ayana_keeper_req rq;
  struct ayana_keeper_rep rp;
  memset(&rq, 0, sizeof(rq));
  rq.op = AYANA_KOP_PROC_FORK;
  rq.pid_real = rpid;
  rq.tid_real = rpid;
  rq.pid_virt = vpid;
  rq.arg0 = ppid_v;
  rq.arg1 = 0ULL;
  rq.arg2 = (uint64_t)uid;
  return (ayana_keeper_conn_rpc(kc, &rq, &rp, translated_gate, &knrs) == 0) ? 1 : 0;
}

struct seccomp_trace_arg {
  struct ayana_thread *t;
  uint32_t data;
  volatile int started;
  volatile int finished;
  long rc;
};

static void *seccomp_trace_thread(void *arg) {
  struct seccomp_trace_arg *a = (struct seccomp_trace_arg *)arg;
  __atomic_store_n(&a->started, 1, __ATOMIC_RELEASE);
  a->rc = ayana_min_prog_seccomp_trace(a->t, a->data);
  __atomic_store_n(&a->finished, 1, __ATOMIC_RELEASE);
  return NULL;
}

struct intr_delay_arg {
  struct ayana_thread *tracer;
  int32_t target_vpid;
};

static void *delayed_interrupt_thread(void *arg) {
  struct intr_delay_arg *a = (struct intr_delay_arg *)arg;
  usleep(15000);
  (void)ayana_engine_syscall(a->tracer, 117, (long[6]){0x4207 /* INTERRUPT */, a->target_vpid, 0, 0, 0, 0}, 0);
  return NULL;
}

static volatile sig_atomic_t g_usr1_got = 0;
static void on_usr1_test(int sig) {
  (void)sig;
  g_usr1_got = 1;
}

static void run_step11a_suite(void) {
  char base[] = "/tmp/ayana-s11a-XXXXXX";
  check("s11a: mkdtemp", mkdtemp(base) != NULL);

  char lock_p[128], state_p[128], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-s11a-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "110", "--test-hooks", (char *)NULL);
    _exit(127);
  }
#ifdef PR_SET_PTRACER
  if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif

  struct ayana_keeper_conn kc, kc_other, kc_tracee;
  ayana_keeper_conn_init(&kc);
  ayana_keeper_conn_init(&kc_other);
  ayana_keeper_conn_init(&kc_tracee);
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  int conn_ok = 0;
  for (int w = 0; w < 60; w++) {
    if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0) {
      conn_ok = 1; break;
    }
    usleep(20000);
  }
  int c2_ok = conn_ok && (ayana_keeper_conn_connect(&kc_other, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0);
  int c3_ok = conn_ok && (ayana_keeper_conn_connect(&kc_tracee, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0);
  int shfd = open(state_p, O_RDONLY | O_CLOEXEC);

  int tpipe[2] = {-1, -1}, rpipe[2] = {-1, -1};
  int pipes_ok = (pipe(tpipe) == 0 && pipe(rpipe) == 0);
  pid_t child = pipes_ok ? fork() : -1;
  uint64_t child_word_addr = 0ULL;
  if (child == 0) {
    close(tpipe[0]); close(rpipe[1]);
#ifdef PR_SET_PTRACER
    if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
    static volatile uint64_t magic_word = 0x1122334455667788ULL;
    uint64_t addr = (uint64_t)(uintptr_t)&magic_word;
    ssize_t _w = write(tpipe[1], &addr, sizeof(addr)); (void)_w;
    char go = 0;
    ssize_t _r = read(rpipe[0], &go, 1); (void)_r;
    uint64_t after = magic_word;
    ssize_t _w2 = write(tpipe[1], &after, sizeof(after)); (void)_w2;
    _exit(0);
  }
  if (pipes_ok) {
    close(tpipe[1]); close(rpipe[0]);
    ssize_t _r = read(tpipe[0], &child_word_addr, sizeof(child_word_addr)); (void)_r;
  }

  static uint8_t p1[512 * 1024], p2[512 * 1024], p3[512 * 1024], p4[512 * 1024];
  struct ayana_alloc_pool pool1, pool2, pool3, pool4;
  struct ayana_arena ar1, ar2, ar3, ar4;
  ayana_alloc_pool_init(&pool1, p1, sizeof(p1)); ayana_arena_init(&ar1, &pool1);
  ayana_alloc_pool_init(&pool2, p2, sizeof(p2)); ayana_arena_init(&ar2, &pool2);
  ayana_alloc_pool_init(&pool3, p3, sizeof(p3)); ayana_arena_init(&ar3, &pool3);
  ayana_alloc_pool_init(&pool4, p4, sizeof(p4)); ayana_arena_init(&ar4, &pool4);
  wait_gate_install();
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str, host_wait_gate };
  struct ayana_header_page h1, h2, h3, h4;
  struct ayana_thread t_tracer, t_other, t_tracee, t_tr2;
  uint32_t self_rpid = (uint32_t)getpid();
  setup_engine(&t_tracer, &pool1, &ar1, &h1, &ops, base, self_rpid, 100u, 0u, AYANA_CAP_FULL_MASK);
  pid_t child101 = spawn_sleeper_ptraceable();
  setup_engine(&t_other,  &pool2, &ar2, &h2, &ops, base, (uint32_t)child101, 101u, 1000u, 0ULL);
  setup_engine(&t_tracee, &pool3, &ar3, &h3, &ops, base, (uint32_t)(child > 0 ? child : 3999200), 200u, 0u, 0ULL);
  pid_t child201 = spawn_sleeper_ptraceable();
  setup_engine(&t_tr2,    &pool4, &ar4, &h4, &ops, base, (uint32_t)(child201 > 0 ? child201 : 3999201), 201u, 0u, 0ULL);
  t_tracer.keeper_conn = &kc;
  t_other.keeper_conn = &kc_other;
  t_tracee.keeper_conn = &kc_tracee;
  t_tr2.keeper_conn = &kc_tracee;

  int att_ok = (conn_ok && c2_ok && c3_ok && shfd >= 0 && child > 0 && child_word_addr != 0ULL &&
                ayana_min_attach_shstate(&t_tracer, shfd, 98304u) == 0 &&
                ayana_min_attach_shstate(&t_other,  shfd, 98304u) == 0 &&
                ayana_min_attach_shstate(&t_tracee, shfd, 98304u) == 0 &&
                ayana_min_attach_shstate(&t_tr2,    shfd, 98304u) == 0);
  int reg_ok = att_ok &&
               register_proc(&kc, self_rpid, 100u, 1u, 0u) &&
               register_proc(&kc, (uint32_t)child101, 101u, 1u, 1000u) &&
               register_proc(&kc, (uint32_t)child, 200u, 100u, 0u) &&
               register_proc(&kc, (uint32_t)(child201 > 0 ? child201 : 3999201), 201u, 100u, 0u);

  /* S11a-1 */
  long r_self  = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 100, 0, 0, 0, 0}, 0) : 0;
  long r_srch  = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 9999, 0, 0, 0, 0}, 0) : 0;
  long r_noper = reg_ok ? ayana_engine_syscall(&t_other,  117, (long[6]){16, 200, 0, 0, 0, 0}, 0) : 0;
  long r_att   = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 200, 0, 0, 0, 0}, 0) : -1;
  long r_dup   = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 200, 0, 0, 0, 0}, 0) : 0;

  int wstatus = 0;
  long w_rc = reg_ok ? ayana_engine_syscall(&t_tracer, 260, (long[6]){200, (long)(uintptr_t)&wstatus, 0, 0, 0, 0}, 0) : -1;
  long w_nh = reg_ok ? ayana_engine_syscall(&t_tracer, 260, (long[6]){200, (long)(uintptr_t)&wstatus, 1, 0, 0, 0}, 0) : -1;
  /* Attaching does not wait for the stop, wait4 does. */
  char st_tr[1024];
  long rs_tr = reg_ok ? vfd_read_path(&t_tracer, "/proc/200/status", st_tr, sizeof(st_tr)) : -1;

  /* S11a-2 */
  uint64_t peek1 = 0ULL, peek2 = 0ULL, peek_win = 0ULL;
  long r_pk1   = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){2, 200, (long)child_word_addr, (long)(uintptr_t)&peek1, 0, 0}, 0) : -1;
  long r_poke  = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){5, 200, (long)child_word_addr, (long)0xdeadbeefcafebabeULL, 0, 0}, 0) : -1;
  long r_pk2   = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){2, 200, (long)child_word_addr, (long)(uintptr_t)&peek2, 0, 0}, 0) : -1;
  /* Point t_tracer's runtime window at the real mapped page containing child_word_addr
   * so window hiding is tested against live readable memory (not an unmapped page). */
  uint64_t saved_wb = t_tracer.window_base, saved_ws = t_tracer.window_size;
  t_tracer.window_base = child_word_addr & ~4095ULL;
  t_tracer.window_size = 4096ULL;
  long r_pkwin = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){2, 200, (long)child_word_addr, (long)(uintptr_t)&peek_win, 0, 0}, 0) : 0;
  long r_powin = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){4, 200, (long)child_word_addr, 0, 0, 0}, 0) : 0;

  struct { uint64_t base; uint64_t len; } liov = { (uint64_t)(uintptr_t)&peek_win, 8ULL },
                                          riov = { child_word_addr, 8ULL };
  long r_vmwin = reg_ok ? ayana_engine_syscall(&t_tracer, 270,
                                               (long[6]){200, (long)(uintptr_t)&liov, 1, (long)(uintptr_t)&riov, 1, 0}, 0) : 0;
  t_tracer.window_base = saved_wb;
  t_tracer.window_size = saved_ws;

  long r_tm_conflict = reg_ok ? ayana_engine_syscall(&t_tracee, 117, (long[6]){0, 0, 0, 0, 0, 0}, 0) : 0;

  long r_det = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 200, 0, 0, 0, 0}, 0) : -1;
  char st_det[1024];
  long rs_det = reg_ok ? vfd_read_path(&t_tracer, "/proc/200/status", st_det, sizeof(st_det)) : -1;

  char go = 'G';
  uint64_t child_final = 0ULL;
  if (pipes_ok) {
    ssize_t _gw = write(rpipe[1], &go, 1); (void)_gw;
    ssize_t _gr = read(tpipe[0], &child_final, sizeof(child_final)); (void)_gr;
    close(rpipe[1]); close(tpipe[0]);
  }
  if (child > 0) (void)waitpid_bounded(child, NULL, 3000);

  check("s11a-1: PTRACE_ATTACH enforces conflicts, sets TracerPid & State: t, delivers wait4 SIGSTOP, DETACH clears TracerPid",
        reg_ok && r_self == -EPERM && r_srch == -ESRCH && r_noper == -EPERM &&
        r_att == 0 && r_dup == -EPERM &&
        rs_tr > 0 && strstr(st_tr, "TracerPid:\t100\n") != NULL &&
        strstr(st_tr, "State:\tt (tracing stop)\n") != NULL &&
        w_rc == 200 && WIFSTOPPED(wstatus) && WSTOPSIG(wstatus) == SIGSTOP && w_nh == 0 &&
        r_det == 0 && rs_det > 0 && strstr(st_det, "TracerPid:\t0\n") != NULL);

  check("s11a-2: PEEKDATA/POKEDATA modifies tracee memory and hides runtime window (-EIO / process_vm_readv -EFAULT)",
        r_pk1 == 0 && peek1 == 0x1122334455667788ULL &&
        r_poke == 0 && r_pk2 == 0 && peek2 == 0xdeadbeefcafebabeULL &&
        child_final == 0xdeadbeefcafebabeULL &&
        r_pkwin == -EIO && r_powin == -EIO && r_vmwin == -EFAULT);

  /* S11a-3 & S11a-4 */
  long sc_untraced = ayana_min_prog_seccomp_trace(&t_tr2, 0x1234u);
  long r_seize = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4206, 201, 0, 0, 0, 0}, 0);
  long sc_noopt = ayana_min_prog_seccomp_trace(&t_tr2, 0x1234u);
  long r_intr  = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4207, 201, 0, 0, 0, 0}, 0);
  int ws_intr = 0;
  long w_intr = ayana_engine_syscall(&t_tracer, 260, (long[6]){201, (long)(uintptr_t)&ws_intr, 0, 0, 0, 0}, 0);
  long r_opt_bad = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4200, 201, 0, (long)0x80000000ULL, 0, 0}, 0);
  long r_opt_ok  = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4200, 201, 0, 0x80, 0, 0}, 0);
  uint8_t si_set[128], si_get[128];
  memset(si_set, 0, sizeof(si_set)); memset(si_get, 0, sizeof(si_get));
  int32_t custom_sig = 10; memcpy(si_set, &custom_sig, 4u); si_set[16] = 0x5au;
  long r_ssi = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4203, 201, 0, (long)(uintptr_t)si_set, 0, 0}, 0);
  long r_gsi = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4202, 201, 0, (long)(uintptr_t)si_get, 0, 0}, 0);
  long r_cont1 = ayana_engine_syscall(&t_tracer, 117, (long[6]){7, 201, 0, 0, 0, 0}, 0);

  check("s11a-3: PTRACE_SEIZE + INTERRUPT (EVENT_STOP) + SETOPTIONS + GET/SETSIGINFO + TRACEME conflict (-EPERM)",
        r_tm_conflict == -EPERM && r_seize == 0 && r_intr == 0 &&
        w_intr == 201 && WIFSTOPPED(ws_intr) && ((ws_intr >> 16) & 0xff) == 128 &&
        r_opt_bad == -EINVAL && r_opt_ok == 0 &&
        r_ssi == 0 && r_gsi == 0 && memcmp(si_set, si_get, 128u) == 0 && r_cont1 == 0);

  struct seccomp_trace_arg sta = { &t_tr2, 0x5678u, 0, 0, -1 };
  pthread_t sth;
  int sth_ok = (pthread_create(&sth, NULL, seccomp_trace_thread, &sta) == 0);
  while (sth_ok && __atomic_load_n(&sta.started, __ATOMIC_ACQUIRE) == 0) usleep(1000);
  int ws_sc = 0;
  long w_sc = -1;
  for (int tries = 0; sth_ok && tries < 100; tries++) {
    w_sc = ayana_engine_syscall(&t_tracer, 260, (long[6]){201, (long)(uintptr_t)&ws_sc, 1 /* WNOHANG */, 0, 0, 0}, 0);
    if (w_sc > 0) break;
    if (__atomic_load_n(&sta.finished, __ATOMIC_ACQUIRE) != 0) break;
    usleep(2000);
  }
  int parked_sc = (__atomic_load_n(&sta.finished, __ATOMIC_ACQUIRE) == 0);
  uint64_t ev_msg = 0ULL;
  long r_evmsg = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4201, 201, 0, (long)(uintptr_t)&ev_msg, 0, 0}, 0);
  long r_cont2 = ayana_engine_syscall(&t_tracer, 117, (long[6]){7, 201, 0, 0, 0, 0}, 0);
  if (sth_ok) pthread_join(sth, NULL);
  (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4207, 201, 0, 0, 0, 0}, 0);
  int ws_end = 0;
  (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){201, (long)(uintptr_t)&ws_end, 0, 0, 0, 0}, 0);
  long r_det2 = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 201, 0, 0, 0, 0}, 0);
  check("s11a-4: SECCOMP_RET_TRACE returns -ENOSYS untraced and without TRACESECCOMP, and parks/delivers EVENT_SECCOMP + GETEVENTMSG with TRACESECCOMP",
        sc_untraced == -ENOSYS && sc_noopt == -ENOSYS && sth_ok &&
        w_sc == 201 && WIFSTOPPED(ws_sc) && WSTOPSIG(ws_sc) == SIGTRAP &&
        ((ws_sc >> 16) & 0xff) == 7 && parked_sc &&
        r_evmsg == 0 && ev_msg == 0x5678ULL && r_cont2 == 0 && sta.rc == 0 && r_det2 == 0);

  /* A new child may not have introduced itself yet, so attaching waits for it, but not for
   * ever: this one never will. The keeper is a child here too, and must not wait for itself. */
  {
    pid_t mute = spawn_sleeper_ptraceable();
    struct timespec b0, b1;
    clock_gettime(CLOCK_MONOTONIC, &b0);
    long r_mute = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, (long)mute, 0, 0, 0, 0}, 0);
    clock_gettime(CLOCK_MONOTONIC, &b1);
    double waited = (double)(b1.tv_sec - b0.tv_sec) + (double)(b1.tv_nsec - b0.tv_nsec) / 1e9;
    long r_kp = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, (long)kp, 0, 0, 0, 0}, 0);
    check("attaching to a child that never registers ends with ESRCH after a while",
          r_mute == -ESRCH && waited > 1.0);
    check("the keeper is nobody's program", r_kp == -ESRCH);
    kill(mute, SIGKILL);
    (void)waitpid_bounded(mute, NULL, 3000);
  }

  /* S11a-6: Detached grandchild (NOT a kernel child of harness) waitid(WSTOPPED),
   * waitid(WNOHANG|WSTOPPED) -> 0 + si_pid==0 (never -ECHILD), blocking waitid on
   * subsequent PTRACE_INTERRUPT, SINGLESTEP/SYSCALL -> -EOPNOTSUPP keeping State: t,
   * and PTRACE_LISTEN on seized tracee returning 0 while keeping State: t. */
  int s6_ok = 0;
  {
    int gp[2] = {-1, -1};
    if (pipe(gp) == 0) {
      pid_t mid = fork();
      if (mid == 0) {
        close(gp[0]);
        int grp[2] = {-1, -1};
        if (pipe(grp) != 0) _exit(127);
        pid_t gc = fork();
        if (gc == 0) {
          close(gp[1]); close(grp[0]);
#ifdef PR_SET_PTRACER
          (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
          char rb = 'R';
          ssize_t _gw = write(grp[1], &rb, 1); (void)_gw;
          close(grp[1]);
          sleep(30);
          _exit(0);
        }
        close(grp[1]);
        char rb = 0;
        (void)read_bounded(grp[0], &rb, 1, 2000);
        close(grp[0]);
        ssize_t _w = write(gp[1], &gc, sizeof(gc)); (void)_w;
        close(gp[1]);
        _exit(0);
      }
      close(gp[1]);
      pid_t gcpid = -1;
      ssize_t _r = read(gp[0], &gcpid, sizeof(gcpid)); (void)_r;
      close(gp[0]);
      if (mid > 0) (void)waitpid_bounded(mid, NULL, 3000);

      if (gcpid > 0) {
        int greged = register_proc(&kc, (uint32_t)gcpid, 250u, 1u, 0u);
        long ga = greged ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16 /* ATTACH */, 250, 0, 0, 0, 0}, 0) : -1;
        uint8_t si1[128]; memset(si1, 0, sizeof(si1));
        long gw1 = ayana_engine_syscall(&t_tracer, 95 /* waitid */, (long[6]){1 /* P_PID */, 250, (long)(uintptr_t)si1, 2 /* WSTOPPED */, 0, 0}, 0);
        int32_t si1_code = 0, si1_pid = 0;
        memcpy(&si1_code, si1 + 8u, 4u);
        memcpy(&si1_pid,  si1 + 16u, 4u);

        /* After consuming stop, WNOHANG|WSTOPPED on detached grandchild MUST return 0 with si_pid==0! */
        uint8_t si_nh[128]; memset(si_nh, 0x55, sizeof(si_nh));
        long gw_nh = ayana_engine_syscall(&t_tracer, 95, (long[6]){1, 250, (long)(uintptr_t)si_nh, 1 | 2 /* WNOHANG|WSTOPPED */, 0, 0}, 0);
        int32_t si_nh_pid = -1;
        memcpy(&si_nh_pid, si_nh + 16u, 4u);

        /* LISTEN on non-seized -> -EIO, tracee stays State: t! */
        long r_ln_ns = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4208 /* LISTEN */, 250, 0, 0, 0, 0}, 0);
        char st_t1[1024];
        long rs_t1 = vfd_read_path(&t_tracer, "/proc/250/status", st_t1, sizeof(st_t1));
        long r_det_g1 = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 250, 0, 0, 0, 0}, 0);

        /* Re-attach with PTRACE_SEIZE (tracee is RUNNING): PTRACE_CONT on running tracee MUST return -ESRCH! */
        long r_sz_g = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4206 /* SEIZE */, 250, 0, 0, 0, 0}, 0);
        long r_cont_run = ayana_engine_syscall(&t_tracer, 117, (long[6]){7 /* CONT */, 250, 0, 0, 0, 0}, 0);
        struct ayana_keeper_conn kc_intr;
        ayana_keeper_conn_init(&kc_intr);
        int ki_ok = (ayana_keeper_conn_connect(&kc_intr, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0);
        static uint8_t p5[256 * 1024];
        struct ayana_alloc_pool pool5; struct ayana_arena ar5;
        ayana_alloc_pool_init(&pool5, p5, sizeof(p5)); ayana_arena_init(&ar5, &pool5);
        struct ayana_header_page h5; struct ayana_thread t_intr;
        setup_engine(&t_intr, &pool5, &ar5, &h5, &ops, base, self_rpid, 100u, 0u, AYANA_CAP_FULL_MASK);
        t_intr.keeper_conn = &kc_intr;
        (void)ayana_min_attach_shstate(&t_intr, shfd, 98304u);

        struct intr_delay_arg ida = { &t_intr, 250 };
        pthread_t ith;
        int ith_ok = ki_ok && (pthread_create(&ith, NULL, delayed_interrupt_thread, &ida) == 0);
        uint8_t si_blk[128]; memset(si_blk, 0, sizeof(si_blk));
        long gw_blk = ith_ok ? ayana_engine_syscall(&t_tracer, 95, (long[6]){1, 250, (long)(uintptr_t)si_blk, 2 /* WSTOPPED */, 0, 0}, 0) : -1;
        if (ith_ok) pthread_join(ith, NULL);
        ayana_keeper_conn_close(&kc_intr, translated_gate, 57);
        int32_t si_blk_pid = 0;
        memcpy(&si_blk_pid, si_blk + 16u, 4u);

        long r_ln_ok = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4208 /* LISTEN */, 250, 0, 0, 0, 0}, 0);
        char st_t2[1024];
        long rs_t2 = vfd_read_path(&t_tracer, "/proc/250/status", st_t2, sizeof(st_t2));
        long r_det_g2 = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 250, 0, 0, 0, 0}, 0);
        kill(gcpid, SIGKILL);

        s6_ok = (ga == 0 && gw1 == 0 && si1_code == 4 && si1_pid == 250 &&
                 gw_nh == 0 && si_nh_pid == 0 &&
                 r_ln_ns == -EIO && r_cont_run == -ESRCH &&
                 rs_t1 > 0 && strstr(st_t1, "State:\tt (tracing stop)\n") != NULL &&
                 r_det_g1 == 0 && r_sz_g == 0 && gw_blk == 0 && si_blk_pid == 250 &&
                 r_ln_ok == 0 && rs_t2 > 0 && strstr(st_t2, "State:\tt (tracing stop)\n") != NULL &&
                 r_det_g2 == 0);
      }
    }
  }
  check("s11a-6: detached grandchild waitid(WNOHANG|WSTOPPED)->0+si_pid=0 & blocking waitid; CONT-on-running->-ESRCH & LISTEN keep State: t",
        s6_ok == 1);

  /* S11a-7: PTRACE_CONT(SIGUSR1) delivers signal even on non-SIGSTOP virtual stop +
   * process_vm_readv succeeds on valid remote memory via TOCTOU-safe arena iovec copy. */
  int s7_ok = 0;
  {
    int sp7[2] = {-1, -1};
    if (pipe(sp7) == 0) {
      pid_t c7 = fork();
      if (c7 == 0) {
        close(sp7[0]);
#ifdef PR_SET_PTRACER
        if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
        g_usr1_got = 0;
        signal(SIGUSR1, on_usr1_test);
        static volatile uint64_t val7 = 0x55aa12349876fedcULL;
        uint64_t a7 = (uint64_t)(uintptr_t)&val7;
        ssize_t _w = write(sp7[1], &a7, sizeof(a7)); (void)_w;
        for (int i = 0; i < 200 && !g_usr1_got; i++) usleep(5000);
        uint8_t got = (uint8_t)(g_usr1_got ? 1 : 0);
        ssize_t _w2 = write(sp7[1], &got, 1); (void)_w2;
        close(sp7[1]);
        _exit(0);
      }
      close(sp7[1]);
      uint64_t addr7 = 0ULL;
      ssize_t _r7 = read(sp7[0], &addr7, sizeof(addr7)); (void)_r7;
      if (c7 > 0 && addr7 != 0ULL) {
        int r7 = register_proc(&kc, (uint32_t)c7, 260u, 100u, 0u);
        uint64_t read_back = 0ULL;
        struct { uint64_t base; uint64_t len; } l7 = { (uint64_t)(uintptr_t)&read_back, 8ULL },
                                                rem7 = { addr7, 8ULL };
        long vm_ok = r7 ? ayana_engine_syscall(&t_tracer, 270, (long[6]){260, (long)(uintptr_t)&l7, 1, (long)(uintptr_t)&rem7, 1, 0}, 0) : -1;

        /* SEIZE with TRACESECCOMP (stopped_by_signal stays 0!), raise virtual seccomp stop
         * from a thread, resume with PTRACE_CONT(SIGUSR1) -> real child c7 MUST receive SIGUSR1! */
        long sz7 = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4206, 260, 0, 0x80 /* TRACESECCOMP */, 0, 0}, 0);
        struct ayana_keeper_conn kc_c7;
        ayana_keeper_conn_init(&kc_c7);
        int kc7_ok = (ayana_keeper_conn_connect(&kc_c7, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0);
        static uint8_t p6[256 * 1024];
        struct ayana_alloc_pool pool6; struct ayana_arena ar6;
        ayana_alloc_pool_init(&pool6, p6, sizeof(p6)); ayana_arena_init(&ar6, &pool6);
        struct ayana_header_page h6; struct ayana_thread t_c7;
        setup_engine(&t_c7, &pool6, &ar6, &h6, &ops, base, (uint32_t)c7, 260u, 0u, 0ULL);
        t_c7.keeper_conn = &kc_c7;
        (void)ayana_min_attach_shstate(&t_c7, shfd, 98304u);

        struct seccomp_trace_arg sta7 = { &t_c7, 0x99u, 0, 0, -1 };
        pthread_t th7;
        int th7_ok = kc7_ok && (pthread_create(&th7, NULL, seccomp_trace_thread, &sta7) == 0);
        while (th7_ok && __atomic_load_n(&sta7.started, __ATOMIC_ACQUIRE) == 0) usleep(1000);
        int ws7 = 0;
        long w7 = -1;
        for (int tries = 0; th7_ok && tries < 100; tries++) {
          w7 = ayana_engine_syscall(&t_tracer, 260, (long[6]){260, (long)(uintptr_t)&ws7, 1, 0, 0, 0}, 0);
          if (w7 > 0) break;
          usleep(2000);
        }
        long c_sig = ayana_engine_syscall(&t_tracer, 117, (long[6]){7 /* CONT */, 260, 0, SIGUSR1, 0, 0}, 0);
        int th7_resumed_clean = 0;
        if (th7_ok) {
          for (int wt = 0; wt < 250; wt++) {
            if (__atomic_load_n(&sta7.finished, __ATOMIC_ACQUIRE) != 0) {
              th7_resumed_clean = 1;
              break;
            }
            usleep(2000);
          }
          if (!th7_resumed_clean) {
            /* Stuck in spurious stop (e.g. broken INJECT_SIG): force DETACH so th7 exits cleanly! */
            (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){17 /* DETACH */, 260, 0, 0, 0, 0}, 0);
          }
          pthread_join(th7, NULL);
        }
        ayana_keeper_conn_close(&kc_c7, translated_gate, 57);

        uint8_t got_sig = 0u;
        int rd7_ok = (read_bounded(sp7[0], &got_sig, 1, 1500) == 0);
        int wp7_ok = (waitpid_bounded(c7, NULL, 1500) == 0);
        s7_ok = (vm_ok == 8 && read_back == 0x55aa12349876fedcULL &&
                 sz7 == 0 && w7 == 260 && c_sig == 0 && th7_resumed_clean &&
                 sta7.rc == 0 && rd7_ok && wp7_ok && got_sig == 1u);
      }
      close(sp7[0]);
    }
  }
  check("s11a-7: PTRACE_CONT(SIGUSR1) delivers signal to live child after virtual event stop and process_vm_readv works via stack-copied iovec",
        s7_ok == 1);

  /* S11a-8: PID-reuse protection (skewed starttime -> PEEKDATA, CONT(SIGUSR1), GETREGSET all
   * return -ESRCH and child never receives SIGUSR1) + fail-closed ATTACH on a process that is gone -> -ESRCH! */
  int s8_ok = 0;
  {
    pid_t c_gone = spawn_sleeper_ptraceable();
    register_proc(&kc, (uint32_t)c_gone, 280u, 100u, 0u);
    if (c_gone > 0) { kill(c_gone, SIGKILL); waitpid(c_gone, NULL, 0); }
    long r_att_dead = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 280, 0, 0, 0, 0}, 0);

    int sp8[2] = {-1, -1}, gp8[2] = {-1, -1};
    if (pipe(sp8) == 0 && pipe(gp8) == 0) {
      pid_t c8 = fork();
      if (c8 == 0) {
        close(sp8[0]); close(gp8[1]);
#ifdef PR_SET_PTRACER
        if (kp > 0) (void)prctl(PR_SET_PTRACER, (unsigned long)kp, 0, 0, 0);
#endif
        g_usr1_got = 0;
        signal(SIGUSR1, on_usr1_test);
        static volatile uint64_t word8 = 0x123456789abcdef0ULL;
        uint64_t a8 = (uint64_t)(uintptr_t)&word8;
        ssize_t _w = write(sp8[1], &a8, sizeof(a8)); (void)_w;
        char go8 = 0;
        ssize_t _r = read(gp8[0], &go8, 1); (void)_r;
        uint8_t got8 = (uint8_t)(g_usr1_got ? 1 : 0);
        ssize_t _w2 = write(sp8[1], &got8, 1); (void)_w2;
        _exit(0);
      }
      close(sp8[1]); close(gp8[0]);
      uint64_t addr8 = 0ULL;
      ssize_t _r8 = read(sp8[0], &addr8, sizeof(addr8)); (void)_r8;
      if (c8 > 0 && addr8 != 0ULL) {
        register_proc(&kc, (uint32_t)c8, 281u, 100u, 0u);
        long a8 = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 281, 0, 0, 0, 0}, 0);
        int ws8 = 0;
        (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){281, (long)(uintptr_t)&ws8, 0, 0, 0, 0}, 0);
        long sk8 = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x7f01L /* VP_TEST_SKEW_STARTTIME */, 281, 0, 0, 0, 0}, 0);
        uint64_t pk8 = 0ULL;
        long r_pk_skew = ayana_engine_syscall(&t_tracer, 117, (long[6]){2, 281, (long)addr8, (long)(uintptr_t)&pk8, 0, 0}, 0);
        long r_ct_skew = ayana_engine_syscall(&t_tracer, 117, (long[6]){7, 281, 0, SIGUSR1, 0, 0}, 0);
        uint8_t regbuf8[64];
        struct { uint64_t base; uint64_t len; } riov8 = { (uint64_t)(uintptr_t)regbuf8, sizeof(regbuf8) };
        long r_gr_skew = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4204, 281, 1, (long)(uintptr_t)&riov8, 0, 0}, 0);
        long r_det8 = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 281, 0, 0, 0, 0}, 0);
        uint8_t got_sig8 = 1u;
        if (r_det8 == 0) {
          char gch = 'G';
          ssize_t _gw8 = write(gp8[1], &gch, 1); (void)_gw8;
          (void)read_bounded(sp8[0], &got_sig8, 1, 2000);
        } else {
          (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){8 /* KILL */, 281, 0, 0, 0, 0}, 0);
          kill(c8, SIGKILL);
        }
        (void)waitpid_bounded(c8, NULL, 3000);
        s8_ok = (r_att_dead == -ESRCH && a8 == 0 && sk8 == 0 &&
                 r_pk_skew == -ESRCH && r_ct_skew == -ESRCH && r_gr_skew == -ESRCH &&
                 r_det8 == 0 && got_sig8 == 0u);
      }
      close(sp8[0]); close(gp8[1]);
    }
  }
  check("s11a-8: PID-reuse starttime mismatch rejects PEEKDATA/CONT(SIGUSR1)/GETREGSET with -ESRCH (no stray signal) and fail-closed ATTACH rejects dead rpid",
        s8_ok == 1);

  /* S11a-9: A blocking waitid / wait4 that loses the keeper (-EIO at once, or -EAGAIN
   * 64 times in a row) continues as a plain kernel wait. The tracee is not a child of
   * this process, so that wait answers -ECHILD; -EIO and -EAGAIN are not wait errors. */
  int s9_ok = 0;
  {
    int gp9[2] = {-1, -1};
    if (pipe(gp9) == 0) {
      pid_t mid9 = fork();
      if (mid9 == 0) {
        close(gp9[0]);
        int grp9[2] = {-1, -1};
        if (pipe(grp9) != 0) _exit(127);
        pid_t gc9 = fork();
        if (gc9 == 0) {
          close(gp9[1]); close(grp9[0]);
#ifdef PR_SET_PTRACER
          (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
          char rb = 'R';
          ssize_t _gw = write(grp9[1], &rb, 1); (void)_gw;
          close(grp9[1]);
          sleep(30);
          _exit(0);
        }
        close(grp9[1]);
        char rb = 0;
        (void)read_bounded(grp9[0], &rb, 1, 2000);
        close(grp9[0]);
        ssize_t _w = write(gp9[1], &gc9, sizeof(gc9)); (void)_w;
        close(gp9[1]);
        _exit(0);
      }
      close(gp9[1]);
      pid_t gc9 = -1;
      (void)read_bounded(gp9[0], &gc9, sizeof(gc9), 2000);
      close(gp9[0]);
      if (mid9 > 0) (void)waitpid_bounded(mid9, NULL, 2000);

      if (gc9 > 0) {
        register_proc(&kc, (uint32_t)gc9, 285u, 1u, 0u);
        long sz9 = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4206 /* SEIZE */, 285, 0, 0, 0, 0}, 0);
        struct ayana_runtime_ops inj_ops = { waitid_inject_gate, host_copy_from, host_copy_to, host_copy_str, host_wait_gate };
        uint8_t si9[128];
        memset(si9, 0, sizeof(si9));

        long nr9[2] = { 95 /* waitid */, 260 /* wait4 */ };
        long arg9[2][6] = { { 1 /* P_PID */, 285, (long)(uintptr_t)si9, 2 /* WSTOPPED */, 0, 0 },
                            { 285, (long)(uintptr_t)si9, 0, 0, 0, 0 } };
        int inj_ok = 1;
        for (int n = 0; n < 2; n++) {
          for (int mode = 1; mode <= 2; mode++) {
            struct ayana_keeper_conn kc_inj;
            ayana_keeper_conn_init(&kc_inj);
            int ki = (ayana_keeper_conn_connect(&kc_inj, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0);
            struct ayana_thread t_inj = t_tracer;
            t_inj.ops = &inj_ops;
            t_inj.keeper_conn = &kc_inj;
            g_inj_mode = mode; g_inj_recv_cnt = 0; g_inj_saw_spin = 0;
            long r9 = ki ? ayana_engine_syscall(&t_inj, nr9[n], arg9[n], 0) : -1;
            g_inj_mode = 0;
            ayana_keeper_conn_close(&kc_inj, translated_gate, 57);
            int want_cnt = (mode == 1) ? 1 : 64;
            if (r9 != -ECHILD || g_inj_saw_spin != 0 || g_inj_recv_cnt != want_cnt) {
              printf("  s11a-9 detail: nr=%ld mode=%d r=%ld spin=%d polls=%d\n", nr9[n], mode, r9,
                     g_inj_saw_spin, g_inj_recv_cnt);
              inj_ok = 0;
            }
          }
        }

        long ir9 = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4207 /* INTERRUPT */, 285, 0, 0, 0, 0}, 0);
        int ws9 = 0;
        (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){285, (long)(uintptr_t)&ws9, 0, 0, 0, 0}, 0);
        long d9 = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 285, 0, 0, 0, 0}, 0);
        kill(gc9, SIGKILL);
        s9_ok = (sz9 == 0 && inj_ok && ir9 == 0 && d9 == 0);
      }
    }
  }
  check("s11a-9: blocking waitid and wait4 fall back to the kernel wait when the keeper fails (-EIO, 64 x -EAGAIN)",
        s9_ok == 1);

  /* S11a-10: Fail-closed TCMD_VATTACH rollback (VP_TEST_FAIL_VATTACH -> ATTACH fails with -EPERM,
   * TracerPid stays 0, and subsequent ATTACH succeeds). */
  int s10_ok = 0;
  {
    pid_t c10 = spawn_sleeper_ptraceable();
    if (c10 > 0) {
      register_proc(&kc, (uint32_t)c10, 286u, 100u, 0u);
      long arm = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x7f02L /* VP_TEST_FAIL_VATTACH */, 286, 0, 0, 0, 0}, 0);
      long a_fail = ayana_engine_syscall(&t_tracer, 117, (long[6]){16 /* ATTACH */, 286, 0, 0, 0, 0}, 0);
      char st10[1024];
      long rs10 = vfd_read_path(&t_tracer, "/proc/286/status", st10, sizeof(st10));
      long a_ok = ayana_engine_syscall(&t_tracer, 117, (long[6]){16 /* ATTACH */, 286, 0, 0, 0, 0}, 0);
      int ws10 = 0; /* the attach stop is asynchronous and DETACH needs it */
      (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){286, (long)(uintptr_t)&ws10, 0, 0, 0, 0}, 0);
      long d10 = ayana_engine_syscall(&t_tracer, 117, (long[6]){17, 286, 0, 0, 0, 0}, 0);
      kill(c10, SIGKILL); (void)waitpid_bounded(c10, NULL, 2000);
      s10_ok = (arm == 0 && a_fail == -EPERM && rs10 > 0 &&
                strstr(st10, "TracerPid:\t0\n") != NULL && a_ok == 0 && d10 == 0);
    }
  }
  check("s11a-10: failed TCMD_VATTACH rolls back virtual entry (-EPERM, TracerPid: 0) and allows clean retry",
        s10_ok == 1);

  /* S11a-10b: the same rollback for SEIZE, and for TRACEME sent by the tracee itself. */
  for (int me = 0; me < 2; me++) {
    int ok = 0;
    pid_t c = spawn_sleeper_ptraceable();
    if (c > 0) {
      uint32_t v = 287u + (uint32_t)me;
      char path[64], st[1024];
      snprintf(path, sizeof(path), "/proc/%u/status", v);
      register_proc(&kc, (uint32_t)c, v, 100u, 0u);
      struct ayana_thread t_me = t_tracer; /* the request carries the tracee's ids */
      static struct ayana_vfork_ident me_ident;
      t_me.pid_real = t_me.tid_real = (uint32_t)c;
      t_me.pid_virt = t_me.tid_virt = v;
      ayana_min_init_vfork_shadow(&t_tracer, &t_me.vfork, &me_ident);
      t_me.is_vfork_child = 1u;
      ayana_min_vfork_child_ids(&t_me);
      struct ayana_thread *who = me ? &t_me : &t_tracer;
      long req[6] = { me ? 0 /* TRACEME */ : 0x4206 /* SEIZE */, me ? 0 : (long)v, 0, 0, 0, 0 };
      long arm = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x7f02L, (long)v, 0, 0, 0, 0}, 0);
      long r_fail = ayana_engine_syscall(who, 117, req, 0);
      long rs = vfd_read_path(&t_tracer, path, st, sizeof(st));
      int clean = (rs > 0 && strstr(st, "TracerPid:\t0\n") != NULL);
      long r_ok = ayana_engine_syscall(who, 117, req, 0);
      rs = vfd_read_path(&t_tracer, path, st, sizeof(st));
      int traced = (rs > 0 && strstr(st, "TracerPid:\t100\n") != NULL);
      kill(c, SIGKILL); (void)waitpid_bounded(c, NULL, 2000);
      ok = (arm == 0 && r_fail == -EPERM && clean && r_ok == 0 && traced);
      if (!ok) printf("  s11a-10b detail: me=%d arm=%ld fail=%ld clean=%d ok=%ld traced=%d\n", me, arm, r_fail, clean, r_ok, traced);
    }
    check(me ? "s11a-10b: failed TRACEME leaves no tracer behind and a retry works"
             : "s11a-10b: failed SEIZE leaves no tracer behind and a retry works", ok);
  }

  /* S11a-11: following forks. 0: SEIZE with TRACEFORK, 1: ATTACH + SETOPTIONS(TRACEFORK),
   * 2: SEIZE without it. The tracee forks a child that exits 7 and passes that code on. */
  for (int m = 0; m < 3; m++) {
    int ok = 0;
    long ev_st = 0, msg = 0, ch_st = 0, r_att = -1, r_opt = 0, r_w = -1, r_cw = -1, r_wall = 0;
    int exit_code = -1;
    int go[2] = {-1, -1}, up[2] = {-1, -1};
    if (pipe(go) != 0 || pipe(up) != 0) { check("s11a-11: pipes", 0); break; }
    pid_t c = fork();
    if (c == 0) {
      close(go[1]); close(up[0]);
      (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
      char b = 'R';
      ssize_t _w = write(up[1], &b, 1); (void)_w;
      while (read(go[0], &b, 1) < 0 && errno == EINTR) { }
      pid_t g = fork();
      if (g == 0) _exit(7);
      int gs = 0;
      while (waitpid(g, &gs, 0) < 0 && errno == EINTR) { }
      _exit(WIFEXITED(gs) ? WEXITSTATUS(gs) : 99);
    }
    close(go[0]); close(up[1]);
    char b = 0;
    uint32_t v = 290u + (uint32_t)m;
    if (c > 0 && read_bounded(up[0], &b, 1, 2000) == 0) {
      register_proc(&kc, (uint32_t)c, v, 100u, 0u);
      if (m == 1) {
        int ast = 0;
        r_att = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, (long)v, 0, 0, 0, 0}, 0);
        (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){(long)v, (long)(uintptr_t)&ast, 0, 0, 0, 0}, 0);
        r_opt = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4200, (long)v, 0, 2, 0, 0}, 0);
        (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){7 /* CONT */, (long)v, 0, 0, 0, 0}, 0);
      } else {
        r_att = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4206, (long)v, 0, (m == 0) ? 2 : 0, 0, 0}, 0);
      }
      ssize_t _w = write(go[1], &b, 1); (void)_w;
      if (m < 2) {
        int st = 0;
        r_w = ayana_engine_syscall(&t_tracer, 260, (long[6]){(long)v, (long)(uintptr_t)&st, 0, 0, 0, 0}, 0);
        ev_st = st;
        (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4201, (long)v, 0, (long)(uintptr_t)&msg, 0, 0}, 0);
        /* The child is a tracee of the same debugger and has not run yet. */
        st = 0;
        r_cw = (msg > 0) ? ayana_engine_syscall(&t_tracer, 260, (long[6]){msg, (long)(uintptr_t)&st, 0x40000000L, 0, 0, 0}, 0) : -1;
        ch_st = st;
        r_wall = ayana_engine_syscall(&t_tracer, 117, (long[6]){7, msg, 0, 0, 0, 0}, 0);
        (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){7, (long)v, 0, 0, 0, 0}, 0);
      }
      /* SIGCHLD stops a traced parent like any other signal: hand it over. */
      int sst = 0;
      long r_s = ayana_engine_syscall(&t_tracer, 260, (long[6]){(long)v, (long)(uintptr_t)&sst, 0, 0, 0, 0}, 0);
      if (r_s == (long)v && WIFSTOPPED(sst)) {
        (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){7, (long)v, 0, (long)WSTOPSIG(sst), 0, 0}, 0);
      }
      int st = 0;
      if (waitpid_bounded(c, &st, 3000) == 0 && WIFEXITED(st)) exit_code = WEXITSTATUS(st);
      long want_ch = (m == 0) ? ((128L << 16) | (SIGTRAP << 8) | 0x7f) : ((SIGSTOP << 8) | 0x7f);
      ok = (r_att == 0 && r_opt == 0 && exit_code == 7 && sst == ((SIGCHLD << 8) | 0x7f) &&
            (m == 2 || (r_w == (long)v && ev_st == ((1L << 16) | (SIGTRAP << 8) | 0x7f) &&
                        msg > 0 && r_cw == msg && ch_st == want_ch && r_wall == 0)));
    }
    if (!ok) {
      printf("  s11a-11 detail: m=%d att=%ld opt=%ld w=%ld ev=%lx msg=%ld cw=%ld ch=%lx cont=%ld exit=%d\n",
             m, r_att, r_opt, r_w, ev_st, msg, r_cw, ch_st, r_wall, exit_code);
      if (c > 0) { kill(c, SIGKILL); (void)waitpid_bounded(c, NULL, 2000); }
    }
    close(go[1]); close(up[0]);
    check(m == 0 ? "s11a-11: SEIZE + TRACEFORK reports the fork and the new child stops for the debugger"
          : m == 1 ? "s11a-11: ATTACH + SETOPTIONS(TRACEFORK) follows a fork, first child stop is SIGSTOP"
                   : "s11a-11: without TRACEFORK a fork is not reported and the child runs", ok);
  }

  /* S11a-12: the end of a tracee that is not the tracer's child. The kernel tells only
   * its parent, so wait4 (0: exit 3) and waitid (1: killed by SIGTERM) get it from the
   * keeper, once. */
  for (int m = 0; m < 2; m++) {
    int ok = 0;
    int go[2] = {-1, -1};
    int up[2] = {-1, -1};
    if (pipe(go) != 0 || pipe(up) != 0) { check("s11a-12: pipes", 0); break; }
    pid_t mid = fork();
    if (mid == 0) {
      pid_t c = fork();
      if (c != 0) _exit(0);
      close(go[1]);
      (void)prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
      c = getpid();
      if (write(up[1], &c, sizeof(c)) != (ssize_t)sizeof(c)) _exit(98);
      char b;
      while (read(go[0], &b, 1) < 0 && errno == EINTR) { }
      _exit(3);
    }
    close(go[0]); close(up[1]);
    pid_t c = -1;
    (void)read_bounded(up[0], &c, sizeof(c), 2000);
    close(up[0]);
    if (mid > 0) (void)waitpid_bounded(mid, NULL, 2000);
    uint32_t v = 293u + (uint32_t)m;
    if (c > 0) {
      register_proc(&kc, (uint32_t)c, v, 1u, 0u);
      long rs = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4206, (long)v, 0, 0, 0, 0}, 0);
      if (m == 0) {
        close(go[1]);
        go[1] = -1;
        int st = 0;
        long r = ayana_engine_syscall(&t_tracer, 260, (long[6]){(long)v, (long)(uintptr_t)&st, 0x40000000L, 0, 0, 0}, 0);
        ok = (rs == 0 && r == (long)v && WIFEXITED(st) && WEXITSTATUS(st) == 3);
      } else {
        siginfo_t si;
        memset(&si, 0, sizeof(si));
        int sg = kill(c, SIGTERM);
        int sst = 0;
        long r = ayana_engine_syscall(&t_tracer, 260, (long[6]){(long)v, (long)(uintptr_t)&sst, 0, 0, 0, 0}, 0);
        int stopped = (r == (long)v && WIFSTOPPED(sst) && WSTOPSIG(sst) == SIGTERM);
        (void)ayana_engine_syscall(&t_tracer, 117, (long[6]){7, (long)v, 0, SIGTERM, 0, 0}, 0);
        r = ayana_engine_syscall(&t_tracer, 95, (long[6]){P_PID, (long)v, (long)(uintptr_t)&si, WEXITED, 0, 0}, 0);
        ok = (rs == 0 && sg == 0 && stopped && r == 0 && si.si_pid == (pid_t)v && si.si_signo == SIGCHLD &&
              si.si_code == CLD_KILLED && si.si_status == SIGTERM);
      }
      if (!ok) kill(c, SIGKILL);
    }
    if (go[1] >= 0) close(go[1]);
    check(m == 0 ? "s11a-12: wait4 gives a tracer the exit status of somebody else's child"
                 : "s11a-12: waitid gives a tracer the fatal signal of somebody else's child", ok);
  }

  /* S11a-13: a child is attached to right after fork, before it has registered. */
  {
    pid_t c = spawn_sleeper_ptraceable();
    pid_t helper = fork();
    if (helper == 0) {
      struct ayana_keeper_conn hk;
      ayana_keeper_conn_init(&hk);
      usleep(150000);
      _exit(ayana_keeper_conn_connect(&hk, sock_p, (uint32_t)strlen(sock_p), translated_gate, &knrs) == 0 &&
            register_proc(&hk, (uint32_t)c, (uint32_t)c, 100u, 0u) ? 0 : 1);
    }
    long r = ayana_engine_syscall(&t_tracer, 117, (long[6]){16 /* ATTACH */, (long)c, 0, 0, 0, 0}, 0);
    int st = 0;
    long w = ayana_engine_syscall(&t_tracer, 260, (long[6]){(long)c, (long)(uintptr_t)&st, 0, 0, 0, 0}, 0);
    int hs = 1;
    (void)waitpid_bounded(helper, &hs, 2000);
    check("s11a-13: ATTACH waits for a new child to register instead of failing with ESRCH",
          r == 0 && w == (long)c && st == ((SIGSTOP << 8) | 0x7f) && hs == 0);
    long none = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 4000000, 0, 0, 0, 0}, 0);
    check("s11a-13: ATTACH to a pid that nobody has fails at once", none == -ESRCH);
    kill(c, SIGKILL);
    (void)waitpid_bounded(c, NULL, 2000);
  }

  /* S11a-5: Tracer death cleanup */
  pid_t c_norm = spawn_sleeper_ptraceable();
  pid_t c_kill = spawn_sleeper_ptraceable();
  int d_ok = 0;
  if (c_norm > 0 && c_kill > 0) {
    register_proc(&kc, (uint32_t)c_norm, 301u, 100u, 0u);
    register_proc(&kc, (uint32_t)c_kill, 302u, 100u, 0u);
    long a1 = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 301, 0, 0, 0, 0}, 0);
    long a2 = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 302, 0, 0, 0, 0}, 0);
    /* The attach stop is asynchronous: options need a stopped process. */
    (void)ayana_engine_syscall(&t_tracer, 260, (long[6]){302, 0, 0, 0, 0, 0}, 0);
    long o2 = ayana_engine_syscall(&t_tracer, 117, (long[6]){0x4200, 302, 0, 0x00100000L, 0, 0}, 0);

    struct ayana_keeper_req exq; struct ayana_keeper_rep exr;
    memset(&exq, 0, sizeof(exq));
    exq.op = AYANA_KOP_PROC_EXIT;
    exq.pid_real = self_rpid;
    exq.pid_virt = 100u;
    int ex_ok = (ayana_keeper_conn_rpc(&kc, &exq, &exr, translated_gate, &knrs) == 0);

    int wk = 0, killed_ok = 0;
    for (int tries = 0; tries < 50; tries++) {
      if (waitpid(c_kill, &wk, WNOHANG) == c_kill && WIFSIGNALED(wk) && WTERMSIG(wk) == SIGKILL) {
        killed_ok = 1;
        break;
      }
      usleep(5000);
    }
    char st_norm[1024];
    int norm_ok = 0;
    for (int tries = 0; tries < 40; tries++) {
      long rn = vfd_read_path(&t_other, "/proc/301/status", st_norm, sizeof(st_norm));
      if (rn > 0 && strstr(st_norm, "TracerPid:\t0\n") != NULL &&
          strstr(st_norm, "State:\tS (sleeping)\n") != NULL) {
        norm_ok = 1;
        break;
      }
      usleep(5000);
    }
    kill(c_norm, SIGKILL); waitpid(c_norm, NULL, 0);
    if (!killed_ok) { kill(c_kill, SIGKILL); waitpid(c_kill, NULL, 0); }
    d_ok = (a1 == 0 && a2 == 0 && o2 == 0 && ex_ok && killed_ok && norm_ok);
  }
  check("s11a-5: tracer exit detaches/resumes normal tracee (TracerPid: 0, State: S) and SIGKILLs EXITKILL tracee",
        d_ok == 1);

  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc_tracee, translated_gate, 57);
  ayana_keeper_conn_close(&kc_other, translated_gate, 57);
  ayana_keeper_conn_close(&kc, translated_gate, 57);
  if (child101 > 0) { kill(child101, SIGKILL); waitpid(child101, NULL, 0); }
  if (child201 > 0) { kill(child201, SIGKILL); waitpid(child201, NULL, 0); }
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}

int main(void) {
  run_step11a_suite();
  printf("  step11a_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_step11a_host: FAIL\n");
    return 1;
  }
  printf("test_step11a_host: OK\n");
  return 0;
}
