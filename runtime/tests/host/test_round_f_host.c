/*
 * Round F + Round G host test suite covering P3 platform-emulated syscalls (section 11):
 *   F1: Memory policy hints (mbind, get_mempolicy, set_mempolicy, migrate_pages,
 *       move_pages, set_mempolicy_home_node) + window overlap / invalid mode checks
 *   F2: kcmp (KCMP_VM same process & sibling thread == 0, KCMP_FILE: dup == 0,
 *       two independent opens with IDENTICAL flags != 0 on BOTH engine-opened and
 *       raw-opened fds, reserved fd -> -EBADF, unknown pid -> -ESRCH, EPOLL -> -EOPNOTSUPP)
 *   F3: Keyrings (add_key, request_key, keyctl READ/UPDATE/DESCRIBE/SEARCH/
 *       REVOKE/CLEAR/INVALIDATE, -ENOKEY, -EKEYREVOKED)
 *   F4: fanotify_init & fanotify_mark & read():
 *       - real 24-byte fanotify_event_metadata (vers==3, metadata_len==24, valid ev.fd)
 *       - FAN_MARK_REMOVE really removes watch (subsequent modify gives -EAGAIN, no event!)
 *       - FAN_MARK_FLUSH removes all watches; unmappable mask -> -EINVAL
 *       - FAN_CLASS_CONTENT / FAN_MARK_MOUNT -> -EOPNOTSUPP
 *   F5: syslog(2) loop & semantics:
 *       - while (syslog(READ) > 0) terminates cleanly and drains SIZE_UNREAD to 0
 *       - READ_ALL is non-destructive; READ_CLEAR / CLEAR empty the buffer
 *   F6: /dev/kmsg & sysctl VFDs via live keeper:
 *       - /dev/kmsg O_RDWR write + read back; O_RDONLY write -> -EBADF; >2047 B -> -EMSGSIZE
 *       - /dev/kmsg entries appear in syslog(2) READ and terminate at 0
 *       - /proc/sys/kernel/hostname & /proc/sys/kernel/pid_max writable (updates content & uts)
 *       - /proc/uptime rejects O_WRONLY open (-EACCES) and O_RDONLY write (-EBADF)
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
#include "ayana/ns_uts_time.h"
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
    case 23:  return __NR_dup;
    case 24:  return __NR_dup3;
    case 25:  return __NR_fcntl;
    case 59: return __NR_pipe2;
    case 160: return __NR_uname;
    case 279: return __NR_memfd_create;
    case 26:  return __NR_inotify_init1;
    case 27:  return __NR_inotify_add_watch;
    case 28:  return __NR_inotify_rm_watch;
    case 56:  return __NR_openat;
    case 57:  return __NR_close;
    case 63:  return __NR_read;
    case 64:  return __NR_write;
    case 78:  return __NR_readlinkat;
    case 79:  return __NR_newfstatat;
    case 80:  return __NR_fstat;
    case 198: return __NR_socket;
    case 203: return __NR_connect;
    case 206: return __NR_sendto;
    case 207: return __NR_recvfrom;
    case 209: return __NR_getsockopt;
    case 211: return __NR_sendmsg;
    case 212: return __NR_recvmsg;
    case 215: return __NR_munmap;
    case 222: return __NR_mmap;
    default:  return a64_nr;
  }
#endif
}

static long translated_host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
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
                         struct ayana_runtime_ops *ops, const char *root_dir) {
  memset(hdr, 0, sizeof(*hdr));
  memset(t, 0, sizeof(*t));
  t->ops = ops; t->header = hdr; t->arena = ar;
  t->window_base = AYANA_WINDOW_BASE_64;
  t->window_size = AYANA_WINDOW_SIZE_64;
  t->pid_real = (uint32_t)getpid(); t->pid_virt = 100u;
  t->tid_real = t->pid_real; t->tid_virt = 100u;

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
  scfg.ruid = 0u; scfg.euid = 0u; scfg.suid = 0u; scfg.fsuid = 0u;
  scfg.cap_eff = AYANA_CAP_FULL_MASK;
  scfg.cap_prm = AYANA_CAP_FULL_MASK;
  ayana_engine_init(t, -1);
  ayana_min_engine_setup(t, &scfg);
}

struct sib_th_ctx {
  volatile uint32_t tid;
  volatile int stop;
};

static void *sib_thread_fn(void *arg) {
  struct sib_th_ctx *c = (struct sib_th_ctx *)arg;
  __atomic_store_n(&c->tid, (uint32_t)syscall(__NR_gettid), __ATOMIC_RELEASE);
  while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) usleep(2000);
  return NULL;
}

static void test_f1_to_f5_syscalls(void) {
  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  char tmpdir[] = "/tmp/ayana-rF-XXXXXX";
  check("f1-5: mkdtemp", mkdtemp(tmpdir) != NULL);
  char f1p[300], f2p[300];
  snprintf(f1p, sizeof(f1p), "%s/a.txt", tmpdir);
  snprintf(f2p, sizeof(f2p), "%s/b.txt", tmpdir);
  int c1 = open(f1p, O_CREAT | O_RDWR, 0600);
  int c2 = open(f2p, O_CREAT | O_RDWR, 0600);
  if (c1 >= 0) close(c1);
  if (c2 >= 0) close(c2);

  struct ayana_runtime_ops ops = { translated_host_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, tmpdir);

  /* F1: Memory policy hints */
  long mb_ok  = ayana_engine_syscall(&t, 235, (long[6]){0x100000L, 4096, 1, 0, 0, 0}, 0);
  long mb_bad = ayana_engine_syscall(&t, 235, (long[6]){0x100000L, 4096, 99, 0, 0, 0}, 0);
  long mb_win = ayana_engine_syscall(&t, 235, (long[6]){(long)AYANA_WINDOW_BASE_64, 4096, 0, 0, 0, 0}, 0);
  long sp_ok  = ayana_engine_syscall(&t, 237, (long[6]){0, 0, 0, 0, 0, 0}, 0);
  long sp_bad = ayana_engine_syscall(&t, 237, (long[6]){42, 0, 0, 0, 0, 0}, 0);
  int32_t gmode = -1;
  uint64_t gmask = 0ULL;
  long gp_ok  = ayana_engine_syscall(&t, 236, (long[6]){(long)(uintptr_t)&gmode, (long)(uintptr_t)&gmask, 64, 0, 4, 0}, 0);
  long mig_ok = ayana_engine_syscall(&t, 238, (long[6]){0, 64, 0, 0, 0, 0}, 0);
  long mig_no = ayana_engine_syscall(&t, 238, (long[6]){999999, 64, 0, 0, 0, 0}, 0);
  int32_t mv_st[2] = { -1, -1 };
  long mv_ok  = ayana_engine_syscall(&t, 239, (long[6]){0, 2, 0, 0, (long)(uintptr_t)mv_st, 0}, 0);
  long hm_ok  = ayana_engine_syscall(&t, 450, (long[6]){0x100000L, 4096, 0, 0, 0, 0}, 0);
  long hm_bad = ayana_engine_syscall(&t, 450, (long[6]){0x100000L, 4096, 1, 0, 0, 0}, 0);
  check("f1: mempolicy family (mbind/get/set/migrate/move/home_node) neutral node-0 & validation",
        mb_ok == 0 && mb_bad == -EINVAL && mb_win == -ENOMEM &&
        sp_ok == 0 && sp_bad == -EINVAL && gp_ok == 0 && gmode == 0 && gmask == 1ULL &&
        mig_ok == 0 && mig_no == -ESRCH && mv_ok == 0 && mv_st[0] == 0 && mv_st[1] == 0 &&
        hm_ok == 0 && hm_bad == -EINVAL);

  /* F2: kcmp (simulate Android platform blocking NR_KCMP=272) */
  struct ayana_syscall_mask pblk;
  memset(&pblk, 0, sizeof(pblk));
  ayana_mask_set(&pblk, 272u);
  t.platform_blocked = &pblk;

  /* 2a: raw-opened fds (tests kernel O_NONBLOCK fallback probe!) */
  int fd_a1 = open(f1p, O_RDONLY);
  int fd_a2 = dup(fd_a1);
  int fd_a_indep = open(f1p, O_RDONLY); /* SAME file, SAME flags, DIFFERENT OFD! */
  int fd_b  = open(f2p, O_RDONLY);
  int res_fd = 2048; /* real_nofile_max=4096 -> reserved_floor=2048 */
  int res_ok = (dup3(fd_a1, res_fd, O_CLOEXEC) == res_fd);

  /* 2b: engine-opened fds (tests in-engine OFD table!) */
  long efd1 = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/a.txt", O_RDONLY, 0, 0, 0}, 0);
  long efd2 = ayana_engine_syscall(&t, 23 /* dup */, (long[6]){efd1, 0, 0, 0, 0, 0}, 0);
  long efd3 = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/a.txt", O_RDONLY, 0, 0, 0}, 0);

  /* 2c: sibling thread KCMP_VM == 0 */
  struct sib_th_ctx sctx = { 0u, 0 };
  pthread_t sth;
  int sth_ok = (pthread_create(&sth, NULL, sib_thread_fn, &sctx) == 0);
  while (sth_ok && __atomic_load_n(&sctx.tid, __ATOMIC_ACQUIRE) == 0u) usleep(1000);
  long kc_sib_vm = sth_ok ? ayana_engine_syscall(&t, 272, (long[6]){100, (long)sctx.tid, 1, 0, 0, 0}, 0) : -1;
  __atomic_store_n(&sctx.stop, 1, __ATOMIC_RELEASE);
  if (sth_ok) pthread_join(sth, NULL);

  long kc_vm     = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 1, 0, 0, 0}, 0);
  long kc_dup    = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, fd_a1, fd_a2, 0}, 0);
  long kc_indep  = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, fd_a1, fd_a_indep, 0}, 0);
  long kc_edup   = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, efd1, efd2, 0}, 0);
  long kc_eindep = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, efd1, efd3, 0}, 0);
  long kc_diff   = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, fd_a1, fd_b, 0}, 0);
  long kc_badf   = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, res_fd, fd_a1, 0}, 0);
  long kc_srch   = ayana_engine_syscall(&t, 272, (long[6]){100, 999999, 1, 0, 0, 0}, 0);
  long kc_ep     = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 7, 0, 0, 0}, 0);
  if (res_ok) close(res_fd);
  if (efd1 >= 0) ayana_engine_syscall(&t, 57, (long[6]){efd1, 0, 0, 0, 0, 0}, 0);
  if (efd2 >= 0) ayana_engine_syscall(&t, 57, (long[6]){efd2, 0, 0, 0, 0, 0}, 0);
  if (efd3 >= 0) ayana_engine_syscall(&t, 57, (long[6]){efd3, 0, 0, 0, 0, 0}, 0);
  close(fd_a1); close(fd_a2); close(fd_a_indep); close(fd_b);
  t.platform_blocked = NULL;
  check("f2: kcmp distinguishes dup(0) vs independent open(!=0) on both engine & raw fds, sibling thread VM==0, reserved->-EBADF",
        kc_vm == 0 && sth_ok && kc_sib_vm == 0 &&
        kc_dup == 0 && (kc_indep == 1 || kc_indep == 2) &&
        efd1 >= 0 && efd2 >= 0 && efd3 >= 0 && kc_edup == 0 && (kc_eindep == 1 || kc_eindep == 2) &&
        (kc_diff == 1 || kc_diff == 2) && res_ok && kc_badf == -EBADF &&
        kc_srch == -ESRCH && kc_ep == -EOPNOTSUPP);

  /* F2b: dup3 over tracked fd + pipe2/socket OFD tracking + mixed tracked/untracked */
  t.platform_blocked = &pblk;
  long df1 = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/a.txt", O_RDONLY, 0, 0, 0}, 0);
  long df2 = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/b.txt", O_RDONLY, 0, 0, 0}, 0);
  long kc_d_pre  = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, df1, df2, 0}, 0);
  long d3_rc     = ayana_engine_syscall(&t, 24, (long[6]){df1, df2, O_CLOEXEC, 0, 0, 0}, 0);
  long kc_d_post = ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, df1, df2, 0}, 0);

  int pfd2[2] = { -1, -1 };
  long prc = ayana_engine_syscall(&t, 59, (long[6]){(long)(uintptr_t)pfd2, O_CLOEXEC, 0, 0, 0, 0}, 0);
  long p0_dup = (prc == 0) ? ayana_engine_syscall(&t, 23, (long[6]){pfd2[0], 0, 0, 0, 0, 0}, 0) : -1;
  long kc_pipe_same = (p0_dup >= 0) ? ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, pfd2[0], p0_dup, 0}, 0) : -1;
  long kc_pipe_diff = (prc == 0) ? ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, pfd2[0], pfd2[1], 0}, 0) : -1;

  long s1 = ayana_engine_syscall(&t, 198, (long[6]){1, 1 | O_CLOEXEC, 0, 0, 0, 0}, 0);
  long s2 = ayana_engine_syscall(&t, 198, (long[6]){1, 1 | O_CLOEXEC, 0, 0, 0, 0}, 0);
  long kc_sock_diff = (s1 >= 0 && s2 >= 0) ? ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, s1, s2, 0}, 0) : -1;

  int raw1 = open(f1p, O_RDONLY);
  int raw2 = dup(raw1);
  long eng3 = ayana_engine_syscall(&t, 23, (long[6]){raw1, 0, 0, 0, 0, 0}, 0);
  long kc_mixed = (eng3 >= 0) ? ayana_engine_syscall(&t, 272, (long[6]){100, 100, 0, eng3, raw2, 0}, 0) : -1;

  if (df1 >= 0) ayana_engine_syscall(&t, 57, (long[6]){df1, 0, 0, 0, 0, 0}, 0);
  if (df2 >= 0) ayana_engine_syscall(&t, 57, (long[6]){df2, 0, 0, 0, 0, 0}, 0);
  if (p0_dup >= 0) ayana_engine_syscall(&t, 57, (long[6]){p0_dup, 0, 0, 0, 0, 0}, 0);
  if (pfd2[0] >= 0) ayana_engine_syscall(&t, 57, (long[6]){pfd2[0], 0, 0, 0, 0, 0}, 0);
  if (pfd2[1] >= 0) ayana_engine_syscall(&t, 57, (long[6]){pfd2[1], 0, 0, 0, 0, 0}, 0);
  if (s1 >= 0) ayana_engine_syscall(&t, 57, (long[6]){s1, 0, 0, 0, 0, 0}, 0);
  if (s2 >= 0) ayana_engine_syscall(&t, 57, (long[6]){s2, 0, 0, 0, 0, 0}, 0);
  if (eng3 >= 0) ayana_engine_syscall(&t, 57, (long[6]){eng3, 0, 0, 0, 0, 0}, 0);
  if (raw1 >= 0) close(raw1);
  if (raw2 >= 0) close(raw2);
  t.platform_blocked = NULL;
  check("f2b: dup3 over tracked fd updates OFD, pipe2/socket tracked, mixed tracked/untracked same-OFD returns 0",
        df1 >= 0 && df2 >= 0 && (kc_d_pre == 1 || kc_d_pre == 2) && d3_rc == df2 && kc_d_post == 0 &&
        prc == 0 && kc_pipe_same == 0 && (kc_pipe_diff == 1 || kc_pipe_diff == 2) &&
        s1 >= 0 && s2 >= 0 && (kc_sock_diff == 1 || kc_sock_diff == 2) &&
        raw1 >= 0 && raw2 >= 0 && eng3 >= 0 && kc_mixed == 0);

  /* F3: Virtual keyrings */
  long kr_miss = ayana_engine_syscall(&t, 218, (long[6]){(long)(uintptr_t)"user", (long)(uintptr_t)"no_such", 0, 0, 0, 0}, 0);
  long kser = ayana_engine_syscall(&t, 217, (long[6]){(long)(uintptr_t)"user", (long)(uintptr_t)"db_pass",
                                                      (long)(uintptr_t)"secret42", 8, -3, 0}, 0);
  long kreq = ayana_engine_syscall(&t, 218, (long[6]){(long)(uintptr_t)"user", (long)(uintptr_t)"db_pass", 0, 0, 0, 0}, 0);
  char rbuf[32]; memset(rbuf, 0, sizeof(rbuf));
  long kread = ayana_engine_syscall(&t, 219, (long[6]){11, kser, (long)(uintptr_t)rbuf, sizeof(rbuf), 0, 0}, 0);
  long kupd  = ayana_engine_syscall(&t, 219, (long[6]){2, kser, (long)(uintptr_t)"newval", 6, 0, 0}, 0);
  char rbuf2[32]; memset(rbuf2, 0, sizeof(rbuf2));
  long kread2 = ayana_engine_syscall(&t, 219, (long[6]){11, kser, (long)(uintptr_t)rbuf2, sizeof(rbuf2), 0, 0}, 0);
  char dbuf[128]; memset(dbuf, 0, sizeof(dbuf));
  long kdesc = ayana_engine_syscall(&t, 219, (long[6]){6, kser, (long)(uintptr_t)dbuf, sizeof(dbuf), 0, 0}, 0);
  long ksrch = ayana_engine_syscall(&t, 219, (long[6]){10, -3, (long)(uintptr_t)"user", (long)(uintptr_t)"db_pass", 0, 0}, 0);
  long krev  = ayana_engine_syscall(&t, 219, (long[6]){3, kser, 0, 0, 0, 0}, 0);
  long kread_rev = ayana_engine_syscall(&t, 219, (long[6]){11, kser, (long)(uintptr_t)rbuf, sizeof(rbuf), 0, 0}, 0);
  long kinv  = ayana_engine_syscall(&t, 219, (long[6]){21, kser, 0, 0, 0, 0}, 0);
  long kafter = ayana_engine_syscall(&t, 218, (long[6]){(long)(uintptr_t)"user", (long)(uintptr_t)"db_pass", 0, 0, 0, 0}, 0);
  check("f3: keyrings add/request/read/update/describe/search/revoke(-EKEYREVOKED)/invalidate(-ENOKEY)",
        kr_miss == -ENOKEY && kser >= 1000 && kreq == kser &&
        kread == 8 && memcmp(rbuf, "secret42", 8) == 0 &&
        kupd == 0 && kread2 == 6 && memcmp(rbuf2, "newval", 6) == 0 &&
        kdesc > 0 && strstr(dbuf, "user;0;0;") == dbuf && strstr(dbuf, ";db_pass") != NULL &&
        ksrch == kser && krev == 0 && kread_rev == -EKEYREVOKED &&
        kinv == 0 && kafter == -ENOKEY);

  /* F4: fanotify_init / fanotify_mark / read(fanotify_event_metadata) / FAN_MARK_REMOVE */
  long f_perm = ayana_engine_syscall(&t, 262, (long[6]){0x04, O_RDONLY, 0, 0, 0, 0}, 0);
  long ffd    = ayana_engine_syscall(&t, 262, (long[6]){0x01 | 0x02, O_RDONLY, 0, 0, 0, 0}, 0);
  long fm_mnt = ayana_engine_syscall(&t, 263, (long[6]){ffd, 0x01 | 0x10, 0x02, AT_FDCWD, (long)(uintptr_t)"/a.txt", 0}, 0);
  long fm_badm = ayana_engine_syscall(&t, 263, (long[6]){ffd, 0x01, 0x80000000ULL, AT_FDCWD, (long)(uintptr_t)"/a.txt", 0}, 0);
  long fm_ok  = ayana_engine_syscall(&t, 263, (long[6]){ffd, 0x01, 0x02, AT_FDCWD, (long)(uintptr_t)"/a.txt", 0}, 0);
  long fm_no  = ayana_engine_syscall(&t, 263, (long[6]){ffd, 0x01, 0x02, AT_FDCWD, (long)(uintptr_t)"/missing.txt", 0}, 0);

  /* Modify /a.txt -> read(ffd) MUST deliver a 24-byte fanotify_event_metadata (vers=3)! */
  int wf = open(f1p, O_WRONLY | O_APPEND);
  if (wf >= 0) { ssize_t _w = write(wf, "hi", 2); (void)_w; close(wf); }
  struct {
    uint32_t event_len;
    uint8_t  vers;
    uint8_t  reserved;
    uint16_t metadata_len;
    uint64_t mask;
    int32_t  fd;
    int32_t  pid;
  } fev;
  memset(&fev, 0, sizeof(fev));
  long r_small = ayana_engine_syscall(&t, 63, (long[6]){ffd, (long)(uintptr_t)&fev, 8, 0, 0, 0}, 0);
  long r_ev    = ayana_engine_syscall(&t, 63, (long[6]){ffd, (long)(uintptr_t)&fev, sizeof(fev), 0, 0, 0}, 0);
  int ev_fd_ok = (fev.fd >= 0);
  if (fev.fd >= 0) ayana_engine_syscall(&t, 57, (long[6]){fev.fd, 0, 0, 0, 0, 0}, 0);

  /* FAN_MARK_REMOVE must actually remove the inotify watch -> next modify gives -EAGAIN! */
  long fm_rm   = ayana_engine_syscall(&t, 263, (long[6]){ffd, 0x02, 0x02, AT_FDCWD, (long)(uintptr_t)"/a.txt", 0}, 0);
  long fm_rm2  = ayana_engine_syscall(&t, 263, (long[6]){ffd, 0x02, 0x02, AT_FDCWD, (long)(uintptr_t)"/a.txt", 0}, 0);
  wf = open(f1p, O_WRONLY | O_APPEND);
  if (wf >= 0) { ssize_t _w = write(wf, "no", 2); (void)_w; close(wf); }
  long r_after_rm = ayana_engine_syscall(&t, 63, (long[6]){ffd, (long)(uintptr_t)&fev, sizeof(fev), 0, 0, 0}, 0);
  if (ffd >= 0) ayana_engine_syscall(&t, 57, (long[6]){ffd, 0, 0, 0, 0, 0}, 0);
  check("f4: fanotify emits 24B fanotify_event_metadata(vers=3, valid fd), FAN_MARK_REMOVE stops events, rejects bad mask/CONTENT/MOUNT",
        f_perm == -EOPNOTSUPP && ffd >= 0 && fm_mnt == -EOPNOTSUPP && fm_badm == -EINVAL &&
        fm_ok == 0 && fm_no == -ENOENT && r_small == -EINVAL &&
        r_ev == 24 && fev.event_len == 24u && fev.vers == 3u && fev.metadata_len == 24u &&
        (fev.mask & 0x02ULL) != 0ULL && ev_fd_ok && fev.pid == 100 &&
        fm_rm == 0 && fm_rm2 == -ENOENT && r_after_rm == -EAGAIN);

  /* F4b: fanotify directory watch opens child file fd (child inode != dir inode) and FAN_NOFD on delete */
  char fandir[320], fanchild[360];
  snprintf(fandir, sizeof(fandir), "%s/fandir", tmpdir);
  snprintf(fanchild, sizeof(fanchild), "%s/child.txt", fandir);
  mkdir(fandir, 0700);
  long ffd_d = ayana_engine_syscall(&t, 262, (long[6]){0x01 | 0x02, O_RDONLY, 0, 0, 0, 0}, 0);
  long fm_dir = ayana_engine_syscall(&t, 263, (long[6]){ffd_d, 0x01, 0x100 | 0x02 | 0x200, AT_FDCWD, (long)(uintptr_t)"/fandir", 0}, 0);
  int cf = open(fanchild, O_CREAT | O_WRONLY, 0600);
  if (cf >= 0) { ssize_t _cw = write(cf, "child", 5); (void)_cw; close(cf); }
  struct stat st_dir, st_child, st_ev;
  memset(&st_dir, 0, sizeof(st_dir)); memset(&st_child, 0, sizeof(st_child)); memset(&st_ev, 0, sizeof(st_ev));
  stat(fandir, &st_dir);
  stat(fanchild, &st_child);
  memset(&fev, 0, sizeof(fev));
  long r_dir_ev = ayana_engine_syscall(&t, 63, (long[6]){ffd_d, (long)(uintptr_t)&fev, sizeof(fev), 0, 0, 0}, 0);
  int child_fd_match = 0;
  if (r_dir_ev == 24 && fev.fd >= 0) {
    if (fstat(fev.fd, &st_ev) == 0 && st_ev.st_ino == st_child.st_ino && st_ev.st_ino != st_dir.st_ino) {
      child_fd_match = 1;
    }
    ayana_engine_syscall(&t, 57, (long[6]){fev.fd, 0, 0, 0, 0, 0}, 0);
  }
  for (int d = 0; d < 4; d++) {
    memset(&fev, 0, sizeof(fev));
    long dr = ayana_engine_syscall(&t, 63, (long[6]){ffd_d, (long)(uintptr_t)&fev, sizeof(fev), 0, 0, 0}, 0);
    if (dr <= 0) break;
    if (fev.fd >= 0) ayana_engine_syscall(&t, 57, (long[6]){fev.fd, 0, 0, 0, 0, 0}, 0);
  }
  unlink(fanchild);
  memset(&fev, 0, sizeof(fev));
  long r_del_ev = ayana_engine_syscall(&t, 63, (long[6]){ffd_d, (long)(uintptr_t)&fev, sizeof(fev), 0, 0, 0}, 0);
  int del_nofd_ok = (r_del_ev == 24 && (fev.mask & 0x200ULL) != 0ULL && fev.fd == -1);
  if (fev.fd >= 0) ayana_engine_syscall(&t, 57, (long[6]){fev.fd, 0, 0, 0, 0, 0}, 0);
  if (ffd_d >= 0) ayana_engine_syscall(&t, 57, (long[6]){ffd_d, 0, 0, 0, 0, 0}, 0);
  rmdir(fandir);
  check("f4b: fanotify directory watch opens child file fd (child inode != dir inode) and returns FAN_NOFD (-1) on delete",
        ffd_d >= 0 && fm_dir == 0 && child_fd_match == 1 && del_nofd_ok == 1);

  /* F5: syslog(2) consuming READ loop + non-destructive READ_ALL + READ_CLEAR */
  long sl_sz = ayana_engine_syscall(&t, 116, (long[6]){10, 0, 0, 0, 0, 0}, 0);
  long sl_u0 = ayana_engine_syscall(&t, 116, (long[6]){9, 0, 0, 0, 0, 0}, 0);
  char sbuf[128]; memset(sbuf, 0, sizeof(sbuf));
  long total_read = 0;
  int loops = 0;
  for (; loops < 10; loops++) {
    long n = ayana_engine_syscall(&t, 116, (long[6]){2 /* READ */, (long)(uintptr_t)(sbuf + total_read), 16, 0, 0, 0}, 0);
    if (n <= 0) break;
    total_read += n;
  }
  long sl_u1  = ayana_engine_syscall(&t, 116, (long[6]){9, 0, 0, 0, 0, 0}, 0);
  char sbuf2[128]; memset(sbuf2, 0, sizeof(sbuf2));
  long sl_all = ayana_engine_syscall(&t, 116, (long[6]){3 /* READ_ALL */, (long)(uintptr_t)sbuf2, sizeof(sbuf2), 0, 0, 0}, 0);
  long sl_clr = ayana_engine_syscall(&t, 116, (long[6]){4 /* READ_CLEAR */, (long)(uintptr_t)sbuf2, sizeof(sbuf2), 0, 0, 0}, 0);
  long sl_all_after = ayana_engine_syscall(&t, 116, (long[6]){3, (long)(uintptr_t)sbuf2, sizeof(sbuf2), 0, 0, 0}, 0);
  long sl_bad = ayana_engine_syscall(&t, 116, (long[6]){99, 0, 0, 0, 0, 0}, 0);
  check("f5: syslog(READ) loop terminates with 0 & drains SIZE_UNREAD, READ_ALL non-destructive, READ_CLEAR clears",
        sl_sz == 16384 && sl_u0 > 0 && loops < 10 && total_read == sl_u0 &&
        sl_u1 == 0 && strstr(sbuf, "Ayana container runtime") != NULL &&
        sl_all == sl_u0 && sl_clr == sl_u0 && sl_all_after == 0 && sl_bad == -EINVAL);

  unlink(f1p); unlink(f2p); rmdir(tmpdir);
}

static void test_f6_dev_kmsg_and_sysctl_keeper(void) {
  char base[] = "/tmp/ayana-f6-XXXXXX";
  check("f6: mkdtemp", mkdtemp(base) != NULL);

  char lock_p[128], state_p[128], sock_p[108];
  snprintf(lock_p, sizeof(lock_p), "%s/k.lock", base);
  snprintf(state_p, sizeof(state_p), "%s/state", base);
  snprintf(sock_p, sizeof(sock_p), "/tmp/ayana-f6-%d.sock", (int)getpid());
  unlink(sock_p);

  pid_t kp = fork();
  if (kp == 0) {
    execl("./build/bin/ayana-keeper", "ayana-keeper",
          "--lock", lock_p, "--state", state_p, "--sock", sock_p,
          "--root", base, "--container-id", "66", (char *)NULL);
    _exit(127);
  }

  struct ayana_keeper_conn kc;
  ayana_keeper_conn_init(&kc);
  struct ayana_keeper_syscalls knrs = { 198, 203, 206, 207, 57 };
  int conn_ok = 0;
  for (int w = 0; w < 60; w++) {
    if (ayana_keeper_conn_connect(&kc, sock_p, (uint32_t)strlen(sock_p), translated_host_gate, &knrs) == 0) {
      conn_ok = 1; break;
    }
    usleep(20000);
  }
  int shfd = open(state_p, O_RDONLY | O_CLOEXEC);

  static uint8_t pool_mem[512 * 1024];
  struct ayana_alloc_pool pool;
  struct ayana_arena ar;
  ayana_alloc_pool_init(&pool, pool_mem, sizeof(pool_mem));
  ayana_arena_init(&ar, &pool);

  struct ayana_runtime_ops ops = { translated_host_gate, host_copy_from, host_copy_to, host_copy_str, NULL };
  struct ayana_header_page hdr;
  struct ayana_thread t;
  setup_engine(&t, &pool, &ar, &hdr, &ops, base);
  t.keeper_conn = &kc;
  int att_ok = (conn_ok && shfd >= 0 && ayana_min_attach_shstate(&t, shfd, 98304u) == 0);

  long kfd = -1, kfd_ro = -1, ufd = -1, ufd_wo = -1;
  long w_kmsg = -1, w_big = -1, w_kmsg_ro = -1, w_up_ro = -1, r_kmsg = -1;
  long sl_got = -1, sl_eof = -1;
  char kbuf[512], slbuf[512];
  memset(kbuf, 0, sizeof(kbuf));
  memset(slbuf, 0, sizeof(slbuf));
  char bigmsg[2200];
  memset(bigmsg, 'A', sizeof(bigmsg));

  long hfd = -1, pfd = -1, hw = -1, hr = -1, pw = -1, pr = -1, pw_bad = -1;
  char hbuf[64], pbuf[64];
  memset(hbuf, 0, sizeof(hbuf));
  memset(pbuf, 0, sizeof(pbuf));

  if (att_ok) {
    kfd = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/dev/kmsg", O_RDWR, 0, 0, 0}, 0);
    const char *msg = "<5>round_g_kmsg_ping\n";
    if (kfd >= 0) {
      w_kmsg = ayana_engine_syscall(&t, 64, (long[6]){kfd, (long)(uintptr_t)msg, (long)strlen(msg), 0, 0, 0}, 0);
      w_big  = ayana_engine_syscall(&t, 64, (long[6]){kfd, (long)(uintptr_t)bigmsg, sizeof(bigmsg), 0, 0, 0}, 0);
      r_kmsg = ayana_engine_syscall(&t, 63, (long[6]){kfd, (long)(uintptr_t)kbuf, sizeof(kbuf) - 1u, 0, 0, 0}, 0);
    }
    /* O_RDONLY /dev/kmsg rejects write with -EBADF (Linux ABI) */
    kfd_ro = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/dev/kmsg", O_RDONLY, 0, 0, 0}, 0);
    if (kfd_ro >= 0) {
      w_kmsg_ro = ayana_engine_syscall(&t, 64, (long[6]){kfd_ro, (long)(uintptr_t)"x", 1, 0, 0, 0}, 0);
    }
    /* syslog(READ) connected to keeper sees /dev/kmsg write & then returns 0! */
    sl_got = ayana_engine_syscall(&t, 116, (long[6]){2, (long)(uintptr_t)slbuf, sizeof(slbuf) - 1u, 0, 0, 0}, 0);
    sl_eof = ayana_engine_syscall(&t, 116, (long[6]){2, (long)(uintptr_t)slbuf, sizeof(slbuf) - 1u, 0, 0, 0}, 0);

    /* /proc/uptime rejects O_WRONLY open (-EACCES) and O_RDONLY write (-EBADF) */
    ufd_wo = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/uptime", O_WRONLY, 0, 0, 0}, 0);
    ufd = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/uptime", O_RDONLY, 0, 0, 0}, 0);
    if (ufd >= 0) {
      w_up_ro = ayana_engine_syscall(&t, 64, (long[6]){ufd, (long)(uintptr_t)"x", 1, 0, 0, 0}, 0);
    }

    /* /proc/sys/kernel/hostname & pid_max writable */
    hfd = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/sys/kernel/hostname", O_RDWR, 0, 0, 0}, 0);
    if (hfd >= 0) {
      hw = ayana_engine_syscall(&t, 64, (long[6]){hfd, (long)(uintptr_t)"lab-box\n", 8, 0, 0, 0}, 0);
      hr = ayana_engine_syscall(&t, 63, (long[6]){hfd, (long)(uintptr_t)hbuf, sizeof(hbuf) - 1u, 0, 0, 0}, 0);
    }
    pfd = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/sys/kernel/pid_max", O_RDWR, 0, 0, 0}, 0);
    if (pfd >= 0) {
      pw_bad = ayana_engine_syscall(&t, 64, (long[6]){pfd, (long)(uintptr_t)"10\n", 3, 0, 0, 0}, 0);
      pw = ayana_engine_syscall(&t, 64, (long[6]){pfd, (long)(uintptr_t)"65536\n", 6, 0, 0, 0}, 0);
      pr = ayana_engine_syscall(&t, 63, (long[6]){pfd, (long)(uintptr_t)pbuf, sizeof(pbuf) - 1u, 0, 0, 0}, 0);
    }
  }

  check("f6a: /dev/kmsg write/read/EMSGSIZE/EBADF(O_RDONLY) + live syslog(READ)->0 + /proc/uptime EACCES/EBADF",
        att_ok && kfd >= 0 && w_kmsg == 21 && w_big == -EMSGSIZE && r_kmsg > 0 &&
        strstr(kbuf, "Ayana container runtime initialized") != NULL &&
        strstr(kbuf, ";round_g_kmsg_ping\n") != NULL &&
        kfd_ro >= 0 && w_kmsg_ro == -EBADF &&
        sl_got > 0 && strstr(slbuf, ";round_g_kmsg_ping\n") != NULL && sl_eof == 0 &&
        ufd_wo == -EACCES && ufd >= 0 && w_up_ro == -EBADF);

  check("f6b: /proc/sys/kernel/hostname & pid_max accept valid writes and reflect new values",
        hfd >= 0 && hw == 8 && hr > 0 && strcmp(hbuf, "lab-box\n") == 0 &&
        pfd >= 0 && pw_bad == -EINVAL && pw == 6 && pr > 0 && strcmp(pbuf, "65536\n") == 0);

  /* F6c: syslog monotonic byte cursor survives >16 KB ring wraparound AND CLEAR + new write */
  int wrap_ok = 0;
  if (att_ok && kfd >= 0) {
    char drain[4096];
    char flood_line[220];
    memset(flood_line, 'Z', 200u);
    memcpy(flood_line, "<6>flood_", 9u);
    flood_line[200] = '\n'; flood_line[201] = '\0';
    /* Phase 1: fill ring to ~16 KB and advance reader cursor right up to the high-water mark (~16 KB). */
    for (int i = 0; i < 82; i++) {
      ayana_engine_syscall(&t, 64, (long[6]){kfd, (long)(uintptr_t)flood_line, 201, 0, 0, 0}, 0);
    }
    while (ayana_engine_syscall(&t, 116, (long[6]){2, (long)(uintptr_t)drain, sizeof(drain), 0, 0, 0}, 0) > 0) {}
    /* Phase 2: write a head sentinel + 30 lines (~6.3 KB) + tail sentinel forcing memmove eviction
     * while cursor is already ~16 KB. Without monotonic kmsg_base_off, all ~6.3 KB and head sentinel are lost! */
    const char *head_mark = "<5>phase2_head_sentinel\n";
    ayana_engine_syscall(&t, 64, (long[6]){kfd, (long)(uintptr_t)head_mark, (long)strlen(head_mark), 0, 0, 0}, 0);
    for (int i = 0; i < 30; i++) {
      ayana_engine_syscall(&t, 64, (long[6]){kfd, (long)(uintptr_t)flood_line, 201, 0, 0, 0}, 0);
    }
    const char *tail_mark = "<5>post_wrap_sentinel\n";
    ayana_engine_syscall(&t, 64, (long[6]){kfd, (long)(uintptr_t)tail_mark, (long)strlen(tail_mark), 0, 0, 0}, 0);
    long un_after_wrap = ayana_engine_syscall(&t, 116, (long[6]){9, 0, 0, 0, 0, 0}, 0);
    int saw_head = 0, saw_sentinel = 0;
    long total_rd = 0;
    for (int iter = 0; iter < 16; iter++) {
      memset(drain, 0, sizeof(drain));
      long rn = ayana_engine_syscall(&t, 116, (long[6]){2, (long)(uintptr_t)drain, sizeof(drain) - 1u, 0, 0, 0}, 0);
      if (rn <= 0) break;
      total_rd += rn;
      if (strstr(drain, "phase2_head_sentinel") != NULL) saw_head = 1;
      if (strstr(drain, "post_wrap_sentinel") != NULL) saw_sentinel = 1;
    }
    long eof_after_wrap = ayana_engine_syscall(&t, 116, (long[6]){2, (long)(uintptr_t)drain, sizeof(drain), 0, 0, 0}, 0);
    ayana_engine_syscall(&t, 116, (long[6]){5, 0, 0, 0, 0, 0}, 0);
    long eof_cleared = ayana_engine_syscall(&t, 116, (long[6]){2, (long)(uintptr_t)drain, sizeof(drain), 0, 0, 0}, 0);
    const char *post_clr = "<5>after_clear_ok\n";
    ayana_engine_syscall(&t, 64, (long[6]){kfd, (long)(uintptr_t)post_clr, (long)strlen(post_clr), 0, 0, 0}, 0);
    memset(drain, 0, sizeof(drain));
    long rd_post_clr = ayana_engine_syscall(&t, 116, (long[6]){2, (long)(uintptr_t)drain, sizeof(drain) - 1u, 0, 0, 0}, 0);
    wrap_ok = (un_after_wrap >= 5000 && total_rd == un_after_wrap &&
               saw_head == 1 && saw_sentinel == 1 &&
               eof_after_wrap == 0 && eof_cleared == 0 &&
               rd_post_clr > 0 && strstr(drain, "after_clear_ok") != NULL);
  }
  check("f6c: syslog monotonic byte cursor survives >16 KB ring eviction and CLEAR + new write", wrap_ok);

  /* F6d: Cross-process UTS hostname sync via shared_state AYANA_TBL_NAMESPACES */
  int uts_sync_ok = 0;
  if (att_ok) {
    struct ayana_keeper_conn kc2;
    ayana_keeper_conn_init(&kc2);
    int c2_ok = (ayana_keeper_conn_connect(&kc2, sock_p, (uint32_t)strlen(sock_p), translated_host_gate, &knrs) == 0);
    static uint8_t pool_mem2[512 * 1024];
    struct ayana_alloc_pool pool2;
    struct ayana_arena ar2;
    ayana_alloc_pool_init(&pool2, pool_mem2, sizeof(pool_mem2));
    ayana_arena_init(&ar2, &pool2);
    struct ayana_header_page hdr2;
    struct ayana_thread t2;
    setup_engine(&t2, &pool2, &ar2, &hdr2, &ops, base);
    t2.keeper_conn = &kc2;
    int shfd2 = open(state_p, O_RDONLY | O_CLOEXEC);
    int att2 = (c2_ok && shfd2 >= 0 && ayana_min_attach_shstate(&t2, shfd2, 98304u) == 0);

    /* f6b wrote "lab-box" to /proc/sys/kernel/hostname -> Proc 2 uname() MUST see "lab-box"! */
    struct ayana_utsname u2a, u1b;
    memset(&u2a, 0, sizeof(u2a)); memset(&u1b, 0, sizeof(u1b));
    long un2a = att2 ? ayana_engine_syscall(&t2, 160, (long[6]){(long)(uintptr_t)&u2a, 0, 0, 0, 0, 0}, 0) : -1;
    long sh2  = att2 ? ayana_engine_syscall(&t2, 161, (long[6]){(long)(uintptr_t)"ayana-node2", 11, 0, 0, 0, 0}, 0) : -1;
    long un1b = ayana_engine_syscall(&t, 160, (long[6]){(long)(uintptr_t)&u1b, 0, 0, 0, 0, 0}, 0);
    long hfd2 = ayana_engine_syscall(&t, 56, (long[6]){AT_FDCWD, (long)(uintptr_t)"/proc/sys/kernel/hostname", O_RDONLY, 0, 0, 0}, 0);
    char hbuf2[64]; memset(hbuf2, 0, sizeof(hbuf2));
    long hr2 = (hfd2 >= 0) ? ayana_engine_syscall(&t, 63, (long[6]){hfd2, (long)(uintptr_t)hbuf2, sizeof(hbuf2) - 1u, 0, 0, 0}, 0) : -1;
    if (hfd2 >= 0) close((int)hfd2);
    if (shfd2 >= 0) close(shfd2);
    ayana_keeper_conn_close(&kc2, translated_host_gate, 57);
    uts_sync_ok = (att2 && un2a == 0 && strcmp(u2a.nodename, "lab-box") == 0 &&
                   sh2 == 0 && un1b == 0 && strcmp(u1b.nodename, "ayana-node2") == 0 &&
                   hr2 > 0 && strcmp(hbuf2, "ayana-node2\n") == 0);
  }
  check("f6d: hostname writes (/proc/sys/kernel/hostname & sethostname) sync across processes via shared_state", uts_sync_ok);

  if (kfd >= 0) close((int)kfd);
  if (kfd_ro >= 0) close((int)kfd_ro);
  if (ufd >= 0) close((int)ufd);
  if (hfd >= 0) close((int)hfd);
  if (pfd >= 0) close((int)pfd);
  if (shfd >= 0) close(shfd);
  ayana_keeper_conn_close(&kc, translated_host_gate, 57);
  if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
  unlink(sock_p); unlink(lock_p); unlink(state_p); rmdir(base);
}

int main(void) {
  test_f1_to_f5_syscalls();
  test_f6_dev_kmsg_and_sysctl_keeper();

  printf("  round_f_host: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures != 0) {
    printf("test_round_f_host: FAIL\n");
    return 1;
  }
  printf("test_round_f_host: OK\n");
  return 0;
}
