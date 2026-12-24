/*
 * Milestone 4 - Step 11a host test suite (Virtual ptrace foundation, section 4.7).
 */
#define _GNU_SOURCE
#include <errno.h>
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
          "--root", base, "--container-id", "110", (char *)NULL);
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
  struct ayana_runtime_ops ops = { translated_gate, host_copy_from, host_copy_to, host_copy_str };
  struct ayana_header_page h1, h2, h3, h4;
  struct ayana_thread t_tracer, t_other, t_tracee, t_tr2;
  uint32_t self_rpid = (uint32_t)getpid();
  setup_engine(&t_tracer, &pool1, &ar1, &h1, &ops, base, self_rpid, 100u, 0u, AYANA_CAP_FULL_MASK);
  setup_engine(&t_other,  &pool2, &ar2, &h2, &ops, base, 3999101u,  101u, 1000u, 0ULL);
  setup_engine(&t_tracee, &pool3, &ar3, &h3, &ops, base, (uint32_t)(child > 0 ? child : 3999200), 200u, 0u, 0ULL);
  setup_engine(&t_tr2,    &pool4, &ar4, &h4, &ops, base, 3999201u,  201u, 0u, 0ULL);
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
               register_proc(&kc, 3999101u, 101u, 1u, 1000u) &&
               register_proc(&kc, (uint32_t)child, 200u, 100u, 0u) &&
               register_proc(&kc, 3999201u, 201u, 100u, 0u);

  /* S11a-1 */
  long r_self  = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 100, 0, 0, 0, 0}, 0) : 0;
  long r_srch  = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 9999, 0, 0, 0, 0}, 0) : 0;
  long r_noper = reg_ok ? ayana_engine_syscall(&t_other,  117, (long[6]){16, 200, 0, 0, 0, 0}, 0) : 0;
  long r_att   = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 200, 0, 0, 0, 0}, 0) : -1;
  long r_dup   = reg_ok ? ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 200, 0, 0, 0, 0}, 0) : 0;

  char st_tr[1024];
  long rs_tr = reg_ok ? vfd_read_path(&t_tracer, "/proc/200/status", st_tr, sizeof(st_tr)) : -1;
  int wstatus = 0;
  long w_rc = reg_ok ? ayana_engine_syscall(&t_tracer, 260, (long[6]){200, (long)(uintptr_t)&wstatus, 0, 0, 0, 0}, 0) : -1;
  long w_nh = reg_ok ? ayana_engine_syscall(&t_tracer, 260, (long[6]){200, (long)(uintptr_t)&wstatus, 1, 0, 0, 0}, 0) : -1;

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
  if (child > 0) waitpid(child, NULL, 0);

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
  check("s11a-4: SECCOMP_RET_TRACE returns -ENOSYS untraced, 0 without TRACESECCOMP, and parks/delivers EVENT_SECCOMP + GETEVENTMSG with TRACESECCOMP",
        sc_untraced == -ENOSYS && sc_noopt == 0 && sth_ok &&
        w_sc == 201 && WIFSTOPPED(ws_sc) && WSTOPSIG(ws_sc) == SIGTRAP &&
        ((ws_sc >> 16) & 0xff) == 7 && parked_sc &&
        r_evmsg == 0 && ev_msg == 0x5678ULL && r_cont2 == 0 && sta.rc == 0 && r_det2 == 0);

  /* S11a-5: Tracer death cleanup */
  pid_t c_norm = fork();
  if (c_norm == 0) { sleep(30); _exit(0); }
  pid_t c_kill = fork();
  if (c_kill == 0) { sleep(30); _exit(0); }
  int d_ok = 0;
  if (c_norm > 0 && c_kill > 0) {
    register_proc(&kc, (uint32_t)c_norm, 301u, 100u, 0u);
    register_proc(&kc, (uint32_t)c_kill, 302u, 100u, 0u);
    long a1 = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 301, 0, 0, 0, 0}, 0);
    long a2 = ayana_engine_syscall(&t_tracer, 117, (long[6]){16, 302, 0, 0, 0, 0}, 0);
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
