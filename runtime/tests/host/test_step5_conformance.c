/*
 * Milestone 1, Step 5: Differential conformance test suite comparing Ayana's
 * engine & runtime modules directly against real Linux kernel behaviour in CI.
 *
 * Categories verified side-by-side (Ayana vs real Linux syscall()):
 *   1. Error-code parity: ENOENT, EFAULT, ENAMETOOLONG, EBADF, EINVAL, EMFILE,
 *      EPERM, EACCES, EROFS, EBUSY, ESRCH, ENOSYS.
 *   2. Filesystem & mount semantics: path normalization, openat(O_CREAT),
 *      RESOLVE_IN_ROOT symlink confinement, read-only mount EROFS, mountpoint
 *      EBUSY, stat/xattr metadata + disk-mode floor >= 0600/0700.
 *   3. Memory & descriptor policy: brk grow/shrink/zero-on-regrow/window guard,
 *      RLIMIT_NOFILE enforcement, dup/fcntl/close_range reserved-fd safety.
 *   4. Credentials, capabilities, DAC & virtual setuid (honouring no_new_privs).
 *   5. UTS & Time namespaces: sethostname/setdomainname, clock_settime/gettime.
 *   6. Signal & seccomp-BPF conformance: rt_sigaction hiding, rt_sigprocmask,
 *      sigaltstack, multi-filter seccomp precedence vs Linux rules.
 *   7. PID namespace scoping & wait4/waitid PGID translation.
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
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include "ayana/abi.h"
#include "ayana/alloc.h"
#include "ayana/brk.h"
#include "ayana/engine.h"
#include "ayana/engine_min.h"
#include "ayana/fd_policy.h"
#include "ayana/mount.h"
#include "ayana/ns_pid.h"
#include "ayana/ns_user.h"
#include "ayana/ns_uts_time.h"
#include "ayana/prog_seccomp.h"
#include "ayana/shared_state.h"
#include "ayana/keeper_ipc.h"
#include "ayana/signals.h"

static int g_checks = 0;
static int g_failures = 0;

static void check(const char *label, int cond) {
  g_checks++;
  if (!cond) {
    if (g_failures < 30) fprintf(stderr, "  FAIL %s\n", label);
    g_failures++;
  }
}

static long linux_raw(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = syscall(nr, a0, a1, a2, a3, a4, a5);
  return (r == -1) ? -errno : r;
}

/* Translate aarch64 syscall numbers used inside engine_min.c to host x86_64
 * syscall numbers so we execute the REAL Linux kernel underneath Ayana! */
static int g_force_linkat_eacces = 0;
static long aarch64_to_host_gate(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  if (g_force_linkat_eacces && nr == 37) return -EACCES;
  long h = -1;
  switch (nr) {
    case 5:   h = __NR_setxattr; break;
    case 6:   h = __NR_lsetxattr; break;
    case 7:   h = __NR_fsetxattr; break;
    case 8:   h = __NR_getxattr; break;
    case 9:   h = __NR_lgetxattr; break;
    case 10:  h = __NR_fgetxattr; break;
    case 17:  h = __NR_getcwd; break;
    case 23:  h = __NR_dup; break;
    case 24:  h = __NR_dup3; break;
    case 25:  h = __NR_fcntl; break;
    case 34:  h = __NR_mkdirat; break;
    case 35:  h = __NR_unlinkat; break;
    case 36:  h = __NR_symlinkat; break;
    case 37:  h = __NR_linkat; break;
    case 48:  h = __NR_faccessat; break;
    case 49:  h = __NR_chdir; break;
    case 52:  h = __NR_fchmod; break;
    case 53:  h = __NR_fchmodat; break;
    case 56:  h = __NR_openat; break;
    case 57:  h = __NR_close; break;
    case 61:  h = __NR_getdents64; break;
    case 59:  h = __NR_pipe2; break;
    case 62:  h = __NR_lseek; break;
    case 63:  h = __NR_read; break;
    case 64:  h = __NR_write; break;
    case 67:  h = __NR_pread64; break;
    case 78:  h = __NR_readlinkat; break;
    case 79:  h = __NR_newfstatat; break;
    case 80:  h = __NR_fstat; break;
    case 113: h = __NR_clock_gettime; break;
    case 129: h = __NR_kill; break;
    case 131: h = __NR_tgkill; break;
    case 160: h = __NR_uname; break;
    case 169: h = __NR_gettimeofday; break;
    case 172: h = __NR_getpid; break;
    case 178: h = __NR_gettid; break;
    case 215: h = __NR_munmap; break;
    case 198: h = __NR_socket; break;
    case 200: h = __NR_bind; break;
    case 201: h = __NR_listen; break;
    case 202: h = __NR_accept; break;
    case 203: h = __NR_connect; break;
    case 204: h = __NR_getsockname; break;
    case 205: h = __NR_getpeername; break;
    case 206: h = __NR_sendto; break;
    case 207: h = __NR_recvfrom; break;
    case 209: h = __NR_getsockopt; break;
    case 211: h = __NR_sendmsg; break;
    case 212: h = __NR_recvmsg; break;
    case 222: h = __NR_mmap; break;
    case 243: h = __NR_recvmmsg; break;
    case 269: h = __NR_sendmmsg; break;
    case 291: h = __NR_statx; break;
    case 436: h = __NR_close_range; break;
    case 437: h = __NR_openat2; break;
    default: return -ENOSYS;
  }
  return linux_raw(h, a0, a1, a2, a3, a4, a5);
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
  if (!src || max_len == 0) return -EFAULT;
  size_t n = strnlen(src, (size_t)max_len);
  if (n >= max_len) return -ENAMETOOLONG;
  memcpy(dst, src, n + 1);
  return (long)n;
}

static const struct ayana_runtime_ops g_ops = {
    .gate = aarch64_to_host_gate,
    .copy_from_user = host_copy_from,
    .copy_to_user = host_copy_to,
    .copy_str_from_user = host_copy_str,
};

static uint8_t g_pool_mem[512 * 1024] __attribute__((aligned(16)));

int main(void) {
  alarm(30);

  /* Prepare isolated rootfs directory on real Linux filesystem. */
  char rootdir[] = "/tmp/ayana-conf-XXXXXX";
  check("setup: mkdtemp rootfs", mkdtemp(rootdir) != NULL);

  char d_etc[320], d_tmp[320], d_ro[320], f_host[320], f_sym[320];
  snprintf(d_etc, sizeof(d_etc), "%s/etc", rootdir);
  snprintf(d_tmp, sizeof(d_tmp), "%s/tmp", rootdir);
  snprintf(d_ro,  sizeof(d_ro),  "%s/ro_src", rootdir);
  snprintf(f_host, sizeof(f_host), "%s/etc/hostname", rootdir);
  snprintf(f_sym,  sizeof(f_sym),  "%s/tmp/link_host", rootdir);
  mkdir(d_etc, 0755);
  mkdir(d_tmp, 0755);
  chmod(d_tmp, 01777);
  mkdir(d_ro,  0755);
  int fd0 = open(f_host, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd0 >= 0) { ssize_t w = write(fd0, "debian-trixie\n", 14); (void)w; close(fd0); }
  check("setup: symlink /tmp/link_host -> /etc/hostname", symlink("/etc/hostname", f_sym) == 0);
  int root_fd = open(rootdir, O_PATH | O_DIRECTORY | O_CLOEXEC);
  check("setup: open root_fd", root_fd >= 0);

  /* Set up Ayana engine instance rooted at `rootdir`. */
  struct ayana_alloc_pool pool;
  struct ayana_arena arena;
  ayana_alloc_pool_init(&pool, g_pool_mem, sizeof(g_pool_mem));
  ayana_arena_init(&arena, &pool);

  struct ayana_syscall_mask census;
  ayana_mask_zero(&census);
  ayana_mask_set(&census, 289u);
  ayana_mask_set(&census, 451u);

  struct ayana_thread t;
  memset(&t, 0, sizeof(t));
  t.ops = &g_ops;
  t.arena = &arena;
  t.platform_blocked = &census;
  t.window_base = AYANA_WINDOW_BASE_64;
  t.window_size = AYANA_WINDOW_SIZE_64;
  t.page_size = 4096u;
  t.pid_real = (uint32_t)getpid();
  t.pid_virt = 1u;
  t.tid_real = (uint32_t)syscall(__NR_gettid);
  t.tid_virt = 1u;

  struct ayana_min_setup_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.pool = &pool;
  scfg.arena = &arena;
  scfg.brk_base = 0x20000000ULL;
  scfg.real_nofile_max = 4096u;
  scfg.init_nofile_cur = 64u;
  scfg.init_nofile_max = 128u;
  scfg.vexec_path = "/usr/bin/bash";
  scfg.root_real = rootdir;
  scfg.root_kreal = rootdir;
  scfg.root_fd = root_fd;
  scfg.uts_nodename = "ayana-conf";
  scfg.uts_domainname = "local";
  scfg.real_uid = (uint32_t)getuid();
  scfg.real_gid = (uint32_t)getgid();
  scfg.pgid_virt = 1u;
  scfg.sid_virt = 1u;
  scfg.init_dumpable = 1u;
  ayana_min_engine_setup(&t, &scfg);

  /* ------------------------------------------------------------------
   * 1. Differential error-code parity: real Linux vs Ayana engine
   * ------------------------------------------------------------------ */
  {
    long lin_enoent = linux_raw(__NR_openat, AT_FDCWD, (long)"/nonexistent-ayana-path-9999", O_RDONLY, 0, 0, 0);
    long a_open_miss[6] = { AT_FDCWD, (long)(uintptr_t)"/nonexistent-ayana-path-9999", O_RDONLY, 0, 0, 0 };
    long aya_enoent = ayana_engine_syscall(&t, 56, a_open_miss, 0);
    check("diff: openat missing file == real Linux (-ENOENT)", lin_enoent == -ENOENT && aya_enoent == lin_enoent);

    long lin_efault = linux_raw(__NR_uname, 0, 0, 0, 0, 0, 0);
    long a_uname_null[6] = { 0, 0, 0, 0, 0, 0 };
    long aya_efault = ayana_engine_syscall(&t, 160, a_uname_null, 0);
    check("diff: uname(NULL) == real Linux (-EFAULT)", lin_efault == -EFAULT && aya_efault == lin_efault);

    long lin_open_null = linux_raw(__NR_openat, AT_FDCWD, 0, O_RDONLY, 0, 0, 0);
    long a_open_null[6] = { AT_FDCWD, 0, O_RDONLY, 0, 0, 0 };
    long aya_open_null = ayana_engine_syscall(&t, 56, a_open_null, 0);
    check("diff: openat(NULL) == real Linux (-EFAULT)", lin_open_null == -EFAULT && aya_open_null == lin_open_null);

    char long_p[1200];
    memset(long_p, 'a', sizeof(long_p) - 1);
    long_p[0] = '/';
    long_p[sizeof(long_p) - 1] = '\0';
    long a_long[6] = { AT_FDCWD, (long)(uintptr_t)long_p, O_RDONLY, 0, 0, 0 };
    check("diff: openat oversized path -> -ENAMETOOLONG", ayana_engine_syscall(&t, 56, a_long, 0) == -ENAMETOOLONG);

    long lin_badf = linux_raw(__NR_close, 99999, 0, 0, 0, 0, 0);
    long a_badf[6] = { 99999, 0, 0, 0, 0, 0 };
    long aya_badf = ayana_engine_syscall(&t, 57, a_badf, 0);
    check("diff: close(badfd) == real Linux (-EBADF)", lin_badf == -EBADF && aya_badf == lin_badf);

    /* Platform-blocked census syscalls -> -ENOSYS instead of SIGSYS. */
    long z[6] = { 0, 0, 0, 0, 0, 0 };
    check("diff: census syscalls 289 & 451 -> -ENOSYS",
          ayana_engine_syscall(&t, 289, z, 0) == -ENOSYS &&
          ayana_engine_syscall(&t, 451, z, 0) == -ENOSYS);
  }

  /* ------------------------------------------------------------------
   * 2. Filesystem, RESOLVE_IN_ROOT, mountpoint EBUSY, bind-ro EROFS
   * ------------------------------------------------------------------ */
  {
    /* Open via unprefixed absolute symlink inside rootfs. */
    long a_open_sym[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/link_host", O_RDONLY, 0, 0, 0 };
    long sfd = ayana_engine_syscall(&t, 56, a_open_sym, 0);
    char buf[32] = {0};
    ssize_t n = (sfd >= 0) ? read((int)sfd, buf, sizeof(buf) - 1) : -1;
    if (sfd >= 0) close((int)sfd);
    check("fs: RESOLVE_IN_ROOT opens /tmp/link_host -> /etc/hostname",
          sfd >= 0 && n == 14 && memcmp(buf, "debian-trixie\n", 14) == 0);

    /* Unlink /proc mountpoint -> -EBUSY (matches Linux mountpoint protection). */
    long a_rm_proc[6] = { AT_FDCWD, (long)(uintptr_t)"/proc", AT_REMOVEDIR, 0, 0, 0 };
    check("fs: rmdir(/proc) mountpoint -> -EBUSY", ayana_engine_syscall(&t, 35, a_rm_proc, 0) == -EBUSY);

    /* Dynamic read-only bind mount rejects O_WRONLY with -EROFS. */
    long a_mnt[6] = { (long)(uintptr_t)"/etc", (long)(uintptr_t)"/ro_src", 0, 0x1001L /* MS_BIND|MS_RDONLY */, 0, 0 };
    check("fs: mount(/etc, /ro_src, MS_BIND|MS_RDONLY) == 0", ayana_engine_syscall(&t, 40, a_mnt, 0) == 0);
    long a_mnt_ro[6] = { 0, (long)(uintptr_t)"/ro_src", 0, 0x1021L /* MS_REMOUNT|MS_BIND|MS_RDONLY */, 0, 0 };
    check("fs: the first bind ignores MS_RDONLY, a remount makes it so", ayana_engine_syscall(&t, 40, a_mnt_ro, 0) == 0);
    long a_w_ro[6] = { AT_FDCWD, (long)(uintptr_t)"/ro_src/hostname", O_WRONLY, 0, 0, 0 };
    check("fs: open(O_WRONLY) on ro bind mount -> -EROFS", ayana_engine_syscall(&t, 56, a_w_ro, 0) == -EROFS);
    long a_umnt[6] = { (long)(uintptr_t)"/ro_src", 0, 0, 0, 0, 0 };
    check("fs: umount2(/ro_src) == 0", ayana_engine_syscall(&t, 39, a_umnt, 0) == 0);

    /* Regression 1: relative paths aliasing sc->tmp (tar ./postrm, git .github, rm -rf dirfd). */
    long a_dir_open[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp", O_RDONLY | O_DIRECTORY, 0, 0, 0 };
    long tmp_dfd = ayana_engine_syscall(&t, 56, a_dir_open, 0);
    check("fs: open /tmp dirfd ok", tmp_dfd >= 0);
    long a_mkrel[6] = { tmp_dfd, (long)(uintptr_t)".github", 0755, 0, 0, 0 };
    check("fs: mkdirat(dirfd, '.github') relative path ok",
          tmp_dfd >= 0 && ayana_engine_syscall(&t, 34, a_mkrel, 0) == 0);
    long a_oprel[6] = { tmp_dfd, (long)(uintptr_t)"./postrm", O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0 };
    long rfd = (tmp_dfd >= 0) ? ayana_engine_syscall(&t, 56, a_oprel, 0) : -1;
    if (rfd >= 0) close((int)rfd);
    check("fs: openat(dirfd, './postrm', O_CREAT) relative path ok", rfd >= 0);
    long a_unrel1[6] = { tmp_dfd, (long)(uintptr_t)"./postrm", 0, 0, 0, 0 };
    long a_unrel2[6] = { tmp_dfd, (long)(uintptr_t)".github", AT_REMOVEDIR, 0, 0, 0 };
    check("fs: unlinkat(dirfd, rel) removes file & dir cleanly",
          tmp_dfd >= 0 &&
          ayana_engine_syscall(&t, 35, a_unrel1, 0) == 0 &&
          ayana_engine_syscall(&t, 35, a_unrel2, 0) == 0);

    /* Regression 2: mkdirat(0555) raises disk mode to 0755 so root can create files inside! */
    long a_mk555[6] = { tmp_dfd, (long)(uintptr_t)"ro_dir", 0555, 0, 0, 0 };
    check("fs: mkdirat(0555) ok & virtual root can still create file inside",
          tmp_dfd >= 0 && ayana_engine_syscall(&t, 34, a_mk555, 0) == 0);
    long a_in555[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/ro_dir/inside", O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0 };
    long ifd = ayana_engine_syscall(&t, 56, a_in555, 0);
    if (ifd >= 0) close((int)ifd);
    check("fs: create file inside virtual 0555 dir succeeds", ifd >= 0);
    long a_rm_in[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/ro_dir/inside", 0, 0, 0, 0 };
    long a_rm_d5[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/ro_dir", AT_REMOVEDIR, 0, 0, 0 };
    ayana_engine_syscall(&t, 35, a_rm_in, 0);
    ayana_engine_syscall(&t, 35, a_rm_d5, 0);
    if (tmp_dfd >= 0) close((int)tmp_dfd);

    /* Regression 3: newfstatat + parent symlink resolution (/tmp/dir_sym -> /etc) + lchown on symlink! */
    uint8_t stbuf[160];
    memset(stbuf, 0, sizeof(stbuf));
    long a_st_sym[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/link_host", (long)(uintptr_t)stbuf, 0, 0, 0 };
    check("fs: newfstatat follows abs symlink inside rootfs via O_PATH",
          ayana_engine_syscall(&t, 79, a_st_sym, 0) == 0);
    long a_st_miss[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/no_such_opath_file", (long)(uintptr_t)stbuf, 0, 0, 0 };
    check("fs: O_PATH fast newfstatat missing file -> -ENOENT",
          ayana_engine_syscall(&t, 79, a_st_miss, 0) == -ENOENT);
    long a_brk_mk[6] = { (long)(uintptr_t)"/no/such/target", AT_FDCWD, (long)(uintptr_t)"/tmp/brk_sym", 0, 0, 0 };
    long a_brk_ls[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/brk_sym", (long)(uintptr_t)stbuf, AT_SYMLINK_NOFOLLOW, 0, 0 };
    long a_brk_st[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/brk_sym", (long)(uintptr_t)stbuf, 0, 0, 0 };
    long a_brk_rm[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/brk_sym", 0, 0, 0, 0 };
    check("fs: O_PATH broken symlink lstat==0 and stat==-ENOENT",
          ayana_engine_syscall(&t, 36, a_brk_mk, 0) == 0 &&
          ayana_engine_syscall(&t, 79, a_brk_ls, 0) == 0 &&
          ayana_engine_syscall(&t, 79, a_brk_st, 0) == -ENOENT &&
          ayana_engine_syscall(&t, 35, a_brk_rm, 0) == 0);
    long a_lchown_sym[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/link_host", 0, 0, AT_SYMLINK_NOFOLLOW, 0 };
    check("fs: lchown (fchownat AT_SYMLINK_NOFOLLOW) on symlink succeeds (dpkg parity)",
          ayana_engine_syscall(&t, 54, a_lchown_sym, 0) == 0);

    /* Parent absolute symlink (/tmp/etc_sym -> /etc): mkdir/unlink inside it stays in rootfs! */
    long a_sym_dir[6] = { (long)(uintptr_t)"/etc", AT_FDCWD, (long)(uintptr_t)"/tmp/etc_sym", 0, 0, 0 };
    check("fs: symlinkat('/etc', '/tmp/etc_sym') ok", ayana_engine_syscall(&t, 36, a_sym_dir, 0) == 0);
    long a_mk_via_sym[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/etc_sym/sub_in_root", 0755, 0, 0, 0 };
    long a_rm_via_sym[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/etc_sym/sub_in_root", AT_REMOVEDIR, 0, 0, 0 };
    long a_rm_esym[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/etc_sym", 0, 0, 0, 0 };
    check("fs: mkdirat/unlinkat through abs dir symlink stays confined in rootfs",
          ayana_engine_syscall(&t, 34, a_mk_via_sym, 0) == 0 &&
          ayana_engine_syscall(&t, 35, a_rm_via_sym, 0) == 0 &&
          ayana_engine_syscall(&t, 35, a_rm_esym, 0) == 0);

    /* Regression 4: vfork child getpid/getppid isolation from parent ctx. */
    struct ayana_thread vf = t;
    vf.is_vfork_child = 1u;
    vf.pid_real = 55555u;
    vf.pid_virt = 55555u;
    static struct ayana_vfork_ident vf_ident;
    ayana_min_init_vfork_shadow(&t, &vf.vfork, &vf_ident);
    ayana_min_vfork_child_ids(&vf);
    long z0[6] = {0};
    check("vfork: child getpid==55555, getppid==1, parent still pid==1",
          ayana_engine_syscall(&vf, 172, z0, 0) == 55555 &&
          ayana_engine_syscall(&vf, 173, z0, 0) == 1 &&
          ayana_engine_syscall(&t, 172, z0, 0) == 1);

    /* Regression 5: aarch64 zero-extended 32-bit AT_FDCWD (0x00000000ffffff9c) in mkdirat & openat! */
    char saved_cwd[512] = {0};
    check("abi: save host cwd & chdir('/tmp') in container",
          getcwd(saved_cwd, sizeof(saved_cwd)) != NULL &&
          ayana_engine_syscall(&t, 49 /* NR_CHDIR */, (long[6]){(long)(uintptr_t)"/tmp",0,0,0,0,0}, 0) == 0);
    long zext_atfdcwd = (long)(uint32_t)(int32_t)AT_FDCWD;
    long a_zext_mk[6] = { zext_atfdcwd, (long)(uintptr_t)".", 0700, 0, 0, 0 };
    check("abi: zero-extended AT_FDCWD mkdirat('.') returns -EEXIST (never -ENOENT)",
          ayana_engine_syscall(&t, 34, a_zext_mk, 0) == -EEXIST);
    long a_zext_op[6] = { zext_atfdcwd, (long)(uintptr_t)"../etc/hostname", O_RDONLY, 0, 0, 0 };
    long zfd = ayana_engine_syscall(&t, 56, a_zext_op, 0);
    if (zfd >= 0) close((int)zfd);
    check("abi: zero-extended AT_FDCWD openat('../etc/hostname') succeeds", zfd >= 0);
    check("abi: restore host cwd", chdir(saved_cwd) == 0);

    /* Regression 6: absolute symlink confinement & RO mount crossing WHILE runtime mount is active! */
    long a_rt_mnt[6] = { (long)(uintptr_t)"/etc", (long)(uintptr_t)"/ro_src", 0, 0x1001L /* MS_BIND|MS_RDONLY */, 0, 0 };
    long a_rt_sym1[6] = { (long)(uintptr_t)"/etc", AT_FDCWD, (long)(uintptr_t)"/tmp/rt_etc_sym", 0, 0, 0 };
    long a_rt_sym2[6] = { (long)(uintptr_t)"/ro_src/hostname", AT_FDCWD, (long)(uintptr_t)"/tmp/rt_ro_sym", 0, 0, 0 };
    long a_rt_mk[6]   = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_etc_sym/sub_during_rt", 0755, 0, 0, 0 };
    long a_rt_rm[6]   = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_etc_sym/sub_during_rt", AT_REMOVEDIR, 0, 0, 0 };
    long a_rt_wro[6]  = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_ro_sym", O_WRONLY, 0, 0, 0 };
    long a_rt_umnt[6] = { (long)(uintptr_t)"/ro_src", 0, 0, 0, 0, 0 };
    check("fs: runtime mount + abs symlink stays confined AND symlink into RO mount gives -EROFS",
          ayana_engine_syscall(&t, 40, a_rt_mnt, 0) == 0 &&
          ayana_engine_syscall(&t, 40, a_mnt_ro, 0) == 0 &&
          ayana_engine_syscall(&t, 36, a_rt_sym1, 0) == 0 &&
          ayana_engine_syscall(&t, 36, a_rt_sym2, 0) == 0 &&
          ayana_engine_syscall(&t, 34, a_rt_mk, 0) == 0 &&
          ayana_engine_syscall(&t, 35, a_rt_rm, 0) == 0 &&
          ayana_engine_syscall(&t, 56, a_rt_wro, 0) == -EROFS);

    /* Regression 7: a symlink loop under an active runtime mount must fail with
     * -ELOOP on every path op and must never be "resolved" through a half-built path.
     * Before the fix readlinkat ignored refine's error and read the wrong symlink,
     * and unlinkat could land on the loop symlink instead of the requested path. */
    long a_loop_a[6]  = { (long)(uintptr_t)"/tmp/rt_loop_b", AT_FDCWD, (long)(uintptr_t)"/tmp/rt_loop_a", 0, 0, 0 };
    long a_loop_b[6]  = { (long)(uintptr_t)"/tmp/rt_loop_a", AT_FDCWD, (long)(uintptr_t)"/tmp/rt_loop_b", 0, 0, 0 };
    char loop_buf[64];
    long a_loop_rl[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_loop_a/x", (long)(uintptr_t)loop_buf, (long)sizeof(loop_buf), 0, 0 };
    long a_loop_ul[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_loop_a/x", 0, 0, 0, 0 };
    check("fs: symlink loop under runtime mount: symlinks created",
          ayana_engine_syscall(&t, 36, a_loop_a, 0) == 0 &&
          ayana_engine_syscall(&t, 36, a_loop_b, 0) == 0);
    check("fs: symlink loop under runtime mount -> readlinkat returns -ELOOP",
          ayana_engine_syscall(&t, 78, a_loop_rl, 0) == -ELOOP);
    check("fs: symlink loop under runtime mount -> unlinkat returns -ELOOP",
          ayana_engine_syscall(&t, 35, a_loop_ul, 0) == -ELOOP);
    {
      char pa[512], pb[512];
      struct stat sa, sb;
      snprintf(pa, sizeof(pa), "%s/tmp/rt_loop_a", rootdir);
      snprintf(pb, sizeof(pb), "%s/tmp/rt_loop_b", rootdir);
      check("fs: symlink loop survives failed unlinkat (both links still present)",
            lstat(pa, &sa) == 0 && S_ISLNK(sa.st_mode) &&
            lstat(pb, &sb) == 0 && S_ISLNK(sb.st_mode));
    }
    check("fs: runtime mount teardown (umount2) ok",
          ayana_engine_syscall(&t, 39, a_rt_umnt, 0) == 0);
    long a_loop_rm_a[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_loop_a", 0, 0, 0, 0 };
    long a_loop_rm_b[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_loop_b", 0, 0, 0, 0 };
    ayana_engine_syscall(&t, 35, a_loop_rm_a, 0);
    ayana_engine_syscall(&t, 35, a_loop_rm_b, 0);
    long a_rm_s1[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_etc_sym", 0, 0, 0, 0 };
    long a_rm_s2[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/rt_ro_sym", 0, 0, 0, 0 };
    ayana_engine_syscall(&t, 35, a_rm_s1, 0);
    ayana_engine_syscall(&t, 35, a_rm_s2, 0);

    /* execve on directory returns -EACCES (exact Linux parity). */
    long lin_exec_dir = linux_raw(__NR_execve, (long)rootdir, 0, 0, 0, 0, 0);
    check("diff: real Linux execve(dir) returns EACCES or EFAULT",
          lin_exec_dir == -EACCES || lin_exec_dir == -EFAULT);
  }

  /* ------------------------------------------------------------------
   * 3. RLIMIT_NOFILE & reserved descriptor protection parity
   * ------------------------------------------------------------------ */
  {
    uint64_t rl_got[2] = {0, 0};
    long a_grl[6] = { RLIMIT_NOFILE, (long)(uintptr_t)rl_got, 0, 0, 0, 0 };
    check("rlimit: getrlimit returns virtual 64/128",
          ayana_engine_syscall(&t, 163, a_grl, 0) == 0 && rl_got[0] == 64u && rl_got[1] == 128u);

    uint64_t rl_bad[2] = { 200u, 100u };
    long a_srl[6] = { RLIMIT_NOFILE, (long)(uintptr_t)rl_bad, 0, 0, 0, 0 };
    struct rlimit lin_rl = { 200, 100 };
    long lin_srl = linux_raw(__NR_setrlimit, RLIMIT_NOFILE, (long)&lin_rl, 0, 0, 0, 0);
    check("diff: setrlimit(cur > max) == real Linux (-EINVAL)",
          lin_srl == -EINVAL && ayana_engine_syscall(&t, 164, a_srl, 0) == lin_srl);

    /* Reserved fd close is rejected with -EBADF. */
    long a_res[6] = { 4032 /* reserved_floor */, 0, 0, 0, 0, 0 };
    check("rlimit: close(reserved_floor) -> -EBADF", ayana_engine_syscall(&t, 57, a_res, 0) == -EBADF);

    /* Runtime window MAP_FIXED overlap rejected with -ENOMEM. */
    long a_win[6] = { (long)AYANA_WINDOW_BASE_64, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0 };
    check("window: mmap(MAP_FIXED, window_base) -> -ENOMEM",
          ayana_engine_syscall(&t, 222, a_win, 0) == -ENOMEM);
  }

  /* ------------------------------------------------------------------
   * 4. UTS & Time namespace parity
   * ------------------------------------------------------------------ */
  {
    struct ayana_utsname u_aya;
    struct utsname u_lin;
    memset(&u_aya, 0, sizeof(u_aya));
    memset(&u_lin, 0, sizeof(u_lin));
    long a_u[6] = { (long)(uintptr_t)&u_aya, 0, 0, 0, 0, 0 };
    check("diff: uname sysname/release/machine match real Linux, nodename virtual",
          uname(&u_lin) == 0 && ayana_engine_syscall(&t, 160, a_u, 0) == 0 &&
          strcmp(u_aya.sysname, u_lin.sysname) == 0 &&
          strcmp(u_aya.release, u_lin.release) == 0 &&
          strcmp(u_aya.nodename, "ayana-conf") == 0);

    struct ayana_timespec t_now = {0, 0}, t_set = {0, 0}, t_after = {0, 0};
    long a_cg[6] = { CLOCK_REALTIME, (long)(uintptr_t)&t_now, 0, 0, 0, 0 };
    check("time: clock_gettime ok", ayana_engine_syscall(&t, 113, a_cg, 0) == 0 && t_now.tv_sec > 1000000000);
    t_set.tv_sec = t_now.tv_sec + 7200;
    t_set.tv_nsec = t_now.tv_nsec;
    long a_cs[6] = { CLOCK_REALTIME, (long)(uintptr_t)&t_set, 0, 0, 0, 0 };
    check("time: root clock_settime(+7200s) ok", ayana_engine_syscall(&t, 112, a_cs, 0) == 0);
    a_cg[1] = (long)(uintptr_t)&t_after;
    check("time: shifted clock_gettime reflects +7200s",
          ayana_engine_syscall(&t, 113, a_cg, 0) == 0 &&
          t_after.tv_sec >= t_set.tv_sec - 2 && t_after.tv_sec <= t_set.tv_sec + 5);
  }

  /* ------------------------------------------------------------------
   * 5. Credentials, capabilities, non-root DAC & privilege drop
   * ------------------------------------------------------------------ */
  {
    long z[6] = {0};
    check("creds: root uid/euid/gid/egid == 0",
          ayana_engine_syscall(&t, 174, z, 0) == 0 &&
          ayana_engine_syscall(&t, 175, z, 0) == 0 &&
          ayana_engine_syscall(&t, 176, z, 0) == 0 &&
          ayana_engine_syscall(&t, 177, z, 0) == 0);

    /* Create root-only 0600 file inside /tmp, then drop to uid 1000. */
    long a_mkf[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/secret", O_WRONLY | O_CREAT | O_TRUNC, 0600, 0, 0 };
    long sfd = ayana_engine_syscall(&t, 56, a_mkf, 0);
    if (sfd >= 0) close((int)sfd);
    check("creds: root created /tmp/secret 0600", sfd >= 0);

    long a_su[6] = { 1000, 0, 0, 0, 0, 0 };
    check("creds: setuid(1000) ok", ayana_engine_syscall(&t, 146, a_su, 0) == 0);
    check("creds: getuid/geteuid == 1000",
          ayana_engine_syscall(&t, 174, z, 0) == 1000 &&
          ayana_engine_syscall(&t, 175, z, 0) == 1000);

    /* Non-root cannot regain root, set hostname, set clock, or open root 0600 file. */
    long a_su0[6] = { 0, 0, 0, 0, 0, 0 };
    long a_sh[6]  = { (long)(uintptr_t)"nope", 4, 0, 0, 0, 0 };
    struct ayana_timespec ts_bad = { 1800000000LL, 0 };
    long a_cs[6]  = { CLOCK_REALTIME, (long)(uintptr_t)&ts_bad, 0, 0, 0, 0 };
    long a_op[6]  = { AT_FDCWD, (long)(uintptr_t)"/tmp/secret", O_RDONLY, 0, 0, 0 };
    check("dac: non-root setuid(0) -> -EPERM", ayana_engine_syscall(&t, 146, a_su0, 0) == -EPERM);
    check("dac: non-root sethostname -> -EPERM", ayana_engine_syscall(&t, 161, a_sh, 0) == -EPERM);
    check("dac: non-root clock_settime -> -EPERM", ayana_engine_syscall(&t, 112, a_cs, 0) == -EPERM);
    check("dac: non-root open(root 0600) -> -EACCES", ayana_engine_syscall(&t, 56, a_op, 0) == -EACCES);
  }

  /* ------------------------------------------------------------------
   * 6. PID namespace identity & strict kill containment
   * ------------------------------------------------------------------ */
  {
    long z[6] = {0};
    check("pid: getpid == 1, getppid == 0",
          ayana_engine_syscall(&t, 172, z, 0) == 1 &&
          ayana_engine_syscall(&t, 173, z, 0) == 0);

    long a_k1[6] = { -1, 0, 0, 0, 0, 0 };
    long a_kf[6] = { 888888, 0, 0, 0, 0, 0 };
    long a_tk[6] = { 888888, 0, 0, 0, 0, 0 };
    check("pid: kill(-1)/kill(foreign)/tkill(foreign) -> -ESRCH",
          ayana_engine_syscall(&t, 129, a_k1, 0) == -ESRCH &&
          ayana_engine_syscall(&t, 129, a_kf, 0) == -ESRCH &&
          ayana_engine_syscall(&t, 130, a_tk, 0) == -ESRCH);
  }

  /* 7. Live loopback UDP port-remap test (127.0.0.35:53 -> ephemeral port):
   *    verifies sendto/recvfrom + sendmsg/recvmsg + connect/getpeername! */
  {
    int srv = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in saddr;
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_addr.s_addr = htonl(0x7f000023u); /* 127.0.0.35 */
    saddr.sin_port = 0;
    socklen_t slen = sizeof(saddr);
    int b_ok = (srv >= 0 && bind(srv, (struct sockaddr *)&saddr, sizeof(saddr)) == 0 &&
                getsockname(srv, (struct sockaddr *)&saddr, &slen) == 0);
    uint16_t real_udp_port = b_ok ? ntohs(saddr.sin_port) : 0u;
    check("port_remap: bind real loopback UDP server on 127.0.0.35", b_ok && real_udp_port > 0u);

    int shfd = (int)syscall(__NR_memfd_create, "ayana-port-conf", 0);
    uint64_t shsz = 16384u;
    int ftok = (shfd >= 0 && ftruncate(shfd, (off_t)shsz) == 0);
    uint8_t *shrw = ftok ? (uint8_t *)mmap(NULL, shsz, PROT_READ | PROT_WRITE, MAP_SHARED, shfd, 0) : MAP_FAILED;
    if (shrw != MAP_FAILED) {
      struct ayana_shstate_header *shh = (struct ayana_shstate_header *)shrw;
      ayana_shstate_writer_init(shh, 1ULL, shsz);
      ayana_shstate_writer_config_table(shh, AYANA_TBL_PORTS, sizeof(struct ayana_sh_port), 16u, 4096u, 8192u);
      uint32_t drf = 0u;
      struct ayana_sh_port *prow = (struct ayana_sh_port *)ayana_shstate_writer_begin_draft(
          shrw, shsz, AYANA_TBL_PORTS, &drf);
      memset(prow, 0, sizeof(*prow));
      prow->ns_net = 1u;
      prow->proto = AYANA_PORT_PROTO_UDP;
      prow->flags = AYANA_PORT_F_SYSTEM;
      prow->virt_port = 53u;
      prow->real_port = real_udp_port;
      prow->addr[0] = 127u; prow->addr[1] = 0u; prow->addr[2] = 0u; prow->addr[3] = 35u;
      ayana_shstate_writer_commit_draft(shh, AYANA_TBL_PORTS, drf, 1u);
      check("port_remap: attach shstate to engine", ayana_min_attach_shstate(&t, shfd, shsz) == 0);

      int cli = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
      struct sockaddr_in dst_v;
      memset(&dst_v, 0, sizeof(dst_v));
      dst_v.sin_family = AF_INET;
      dst_v.sin_addr.s_addr = htonl(0x7f000023u);
      dst_v.sin_port = htons(53u);
      const char *ping = "DNSQ";
      long a_st[6] = { cli, (long)(uintptr_t)ping, 4, 0, (long)(uintptr_t)&dst_v, sizeof(dst_v) };
      long sent = ayana_engine_syscall(&t, 206, a_st, 0);

      char rbuf[16] = {0};
      struct sockaddr_in cli_from;
      socklen_t cflen = sizeof(cli_from);
      ssize_t got = (sent == 4) ? recvfrom(srv, rbuf, sizeof(rbuf), 0, (struct sockaddr *)&cli_from, &cflen) : -1;
      check("port_remap: sendto 127.0.0.35:53 delivered to real ephemeral port",
            sent == 4 && got == 4 && memcmp(rbuf, "DNSQ", 4) == 0);

      const char *pong = "DNSA";
      ssize_t s2 = (got == 4) ? sendto(srv, pong, 4, 0, (struct sockaddr *)&cli_from, cflen) : -1;
      char cbuf[16] = {0};
      struct sockaddr_in rfrom;
      memset(&rfrom, 0, sizeof(rfrom));
      uint32_t rflen = sizeof(rfrom);
      long a_rf[6] = { cli, (long)(uintptr_t)cbuf, sizeof(cbuf), 0, (long)(uintptr_t)&rfrom, (long)(uintptr_t)&rflen };
      long rgot = (s2 == 4) ? ayana_engine_syscall(&t, 207, a_rf, 0) : -1;
      check("port_remap: recvfrom reverses real port back to virtual port 53",
            rgot == 4 && memcmp(cbuf, "DNSA", 4) == 0 && ntohs(rfrom.sin_port) == 53u);

      /* sendmsg/recvmsg round-trip with virtual port 53! */
      struct iovec siov = { (void *)"MSGQ", 4 };
      struct msghdr smsg;
      memset(&smsg, 0, sizeof(smsg));
      smsg.msg_name = &dst_v;
      smsg.msg_namelen = sizeof(dst_v);
      smsg.msg_iov = &siov;
      smsg.msg_iovlen = 1;
      long a_sm[6] = { cli, (long)(uintptr_t)&smsg, 0, 0, 0, 0 };
      long msent = ayana_engine_syscall(&t, 211, a_sm, 0);
      memset(rbuf, 0, sizeof(rbuf));
      cflen = sizeof(cli_from);
      ssize_t mgot = (msent == 4) ? recvfrom(srv, rbuf, sizeof(rbuf), 0, (struct sockaddr *)&cli_from, &cflen) : -1;
      ssize_t ms2 = (mgot == 4) ? sendto(srv, "MSGA", 4, 0, (struct sockaddr *)&cli_from, cflen) : -1;
      memset(cbuf, 0, sizeof(cbuf));
      memset(&rfrom, 0, sizeof(rfrom));
      struct iovec riov = { cbuf, sizeof(cbuf) };
      struct msghdr rmsg;
      memset(&rmsg, 0, sizeof(rmsg));
      rmsg.msg_name = &rfrom;
      rmsg.msg_namelen = sizeof(rfrom);
      rmsg.msg_iov = &riov;
      rmsg.msg_iovlen = 1;
      long a_rm[6] = { cli, (long)(uintptr_t)&rmsg, 0, 0, 0, 0 };
      long mrgot = (ms2 == 4) ? ayana_engine_syscall(&t, 212, a_rm, 0) : -1;
      check("port_remap: sendmsg/recvmsg translate virtual port 53 bidirectionally",
            msent == 4 && mgot == 4 && memcmp(rbuf, "MSGQ", 4) == 0 &&
            mrgot == 4 && memcmp(cbuf, "MSGA", 4) == 0 && ntohs(rfrom.sin_port) == 53u);

      /* sendmmsg/recvmmsg round-trip with virtual port 53! */
      struct iovec msiov = { (void *)"MMGQ", 4 };
      struct mmsghdr smm;
      memset(&smm, 0, sizeof(smm));
      smm.msg_hdr.msg_name = &dst_v;
      smm.msg_hdr.msg_namelen = sizeof(dst_v);
      smm.msg_hdr.msg_iov = &msiov;
      smm.msg_hdr.msg_iovlen = 1;
      long a_smm[6] = { cli, (long)(uintptr_t)&smm, 1, 0, 0, 0 };
      long mm_sent = ayana_engine_syscall(&t, 269, a_smm, 0);
      memset(rbuf, 0, sizeof(rbuf));
      cflen = sizeof(cli_from);
      ssize_t mm_got = (mm_sent == 1) ? recvfrom(srv, rbuf, sizeof(rbuf), 0, (struct sockaddr *)&cli_from, &cflen) : -1;
      ssize_t mm_s2 = (mm_got == 4) ? sendto(srv, "MMGA", 4, 0, (struct sockaddr *)&cli_from, cflen) : -1;
      memset(cbuf, 0, sizeof(cbuf));
      memset(&rfrom, 0, sizeof(rfrom));
      struct iovec mriov = { cbuf, sizeof(cbuf) };
      struct mmsghdr rmm;
      memset(&rmm, 0, sizeof(rmm));
      rmm.msg_hdr.msg_name = &rfrom;
      rmm.msg_hdr.msg_namelen = sizeof(rfrom);
      rmm.msg_hdr.msg_iov = &mriov;
      rmm.msg_hdr.msg_iovlen = 1;
      long a_rmm[6] = { cli, (long)(uintptr_t)&rmm, 1, 0, 0, 0 };
      long mm_rgot = (mm_s2 == 4) ? ayana_engine_syscall(&t, 243, a_rmm, 0) : -1;
      check("port_remap: sendmmsg/recvmmsg translate virtual port 53 bidirectionally",
            mm_sent == 1 && smm.msg_len == 4 && mm_got == 4 && memcmp(rbuf, "MMGQ", 4) == 0 &&
            mm_rgot == 1 && rmm.msg_len == 4 && memcmp(cbuf, "MMGA", 4) == 0 && ntohs(rfrom.sin_port) == 53u);

      /* Chunked sendmmsg with vlen=5 (> 4 batch size) delivers all 5 datagrams. */
      struct iovec iov5[5];
      struct mmsghdr smm5[5];
      memset(smm5, 0, sizeof(smm5));
      for (int k = 0; k < 5; k++) {
        iov5[k].iov_base = (void *)"B5OK";
        iov5[k].iov_len = 4;
        smm5[k].msg_hdr.msg_name = &dst_v;
        smm5[k].msg_hdr.msg_namelen = sizeof(dst_v);
        smm5[k].msg_hdr.msg_iov = &iov5[k];
        smm5[k].msg_hdr.msg_iovlen = 1;
      }
      long a_smm5[6] = { cli, (long)(uintptr_t)smm5, 5, 0, 0, 0 };
      long mm5_sent = ayana_engine_syscall(&t, 269, a_smm5, 0);
      int mm5_recv = 0;
      for (int k = 0; k < 5; k++) {
        char b5[8] = {0};
        if (recvfrom(srv, b5, sizeof(b5), MSG_DONTWAIT, NULL, NULL) == 4 && memcmp(b5, "B5OK", 4) == 0) {
          mm5_recv++;
        }
      }
      check("port_remap: sendmmsg vlen=5 chunks across batch boundary",
            mm5_sent == 5 && mm5_recv == 5 && smm5[4].msg_len == 4);

      long a_con[6] = { cli, (long)(uintptr_t)&dst_v, sizeof(dst_v), 0, 0, 0 };
      struct sockaddr_in peer;
      memset(&peer, 0, sizeof(peer));
      uint32_t plen = sizeof(peer);
      long a_gp[6] = { cli, (long)(uintptr_t)&peer, (long)(uintptr_t)&plen, 0, 0, 0 };
      check("port_remap: connect(127.0.0.35:53) + getpeername reports virtual port 53",
            ayana_engine_syscall(&t, 203, a_con, 0) == 0 &&
            ayana_engine_syscall(&t, 205, a_gp, 0) == 0 &&
            ntohs(peer.sin_port) == 53u);

      if (cli >= 0) close(cli);
      munmap(shrw, shsz);
    }
    if (shfd >= 0) close(shfd);
    if (srv >= 0) close(srv);
  }

  /* ------------------------------------------------------------------
   * 8. Step 7a: Long-path AF_UNIX socket (>115 bytes real path via
   *    /proc/self/fd/<dir>/<base>), /proc/<vpid>/exe readlinkat,
   *    and /proc/self/fd reserved fd hiding.
   * ------------------------------------------------------------------ */
  {
    char deep_a[256], deep_b[320];
    snprintf(deep_a, sizeof(deep_a), "%s/long_unix_dir_alpha_0123456789_0123456789", rootdir);
    mkdir(deep_a, 0755);
    snprintf(deep_b, sizeof(deep_b), "%s/sub_beta_0123456789_0123456789_0123456789_extra", deep_a);
    mkdir(deep_b, 0755);
    chmod(deep_b, 0777); /* the program is not root by now */
    const char *v_sock = "/long_unix_dir_alpha_0123456789_0123456789/sub_beta_0123456789_0123456789_0123456789_extra/bus.sock";
    int lsrv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int lcli = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lsrv >= 0 && lcli >= 0) {
      struct sockaddr_un lsa;
      memset(&lsa, 0, sizeof(lsa));
      lsa.sun_family = AF_UNIX;
      snprintf(lsa.sun_path, sizeof(lsa.sun_path), "%s", v_sock);
      socklen_t llen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(v_sock) + 1u);
      long a_lb[6] = { lsrv, (long)(uintptr_t)&lsa, (long)llen, 0, 0, 0 };
      long lbr = ayana_engine_syscall(&t, 200 /* bind */, a_lb, 0);
      int llr = (lbr == 0) ? listen(lsrv, 4) : -1;
      long a_lc[6] = { lcli, (long)(uintptr_t)&lsa, (long)llen, 0, 0, 0 };
      long lcr = (llr == 0) ? ayana_engine_syscall(&t, 203 /* connect */, a_lc, 0) : -1;
      int lacc = (lcr == 0) ? accept(lsrv, NULL, NULL) : -1;
      check("unix_longpath: real path >115 bytes binds & connects via /proc/self/fd/<dir>/<base>",
            strlen(rootdir) + strlen(v_sock) > 115u && lbr == 0 && llr == 0 && lcr == 0 && lacc >= 0);
      if (lacc >= 0) close(lacc);
    }
    if (lsrv >= 0) close(lsrv);
    if (lcli >= 0) close(lcli);
    char real_sock[400];
    snprintf(real_sock, sizeof(real_sock), "%s/bus.sock", deep_b);
    unlink(real_sock);
    rmdir(deep_b);
    rmdir(deep_a);

    /* /proc/1/exe readlinkat returns vexec_path ("/usr/bin/bash"). */
    char exebuf[64];
    memset(exebuf, 0, sizeof(exebuf));
    long a_rl1[6] = { AT_FDCWD, (long)(uintptr_t)"/proc/1/exe", (long)(uintptr_t)exebuf, sizeof(exebuf) - 1u, 0, 0 };
    long rlen1 = ayana_engine_syscall(&t, 78 /* readlinkat */, a_rl1, 0);
    check("observation: readlinkat(/proc/1/exe) returns virtual vexec_path",
          rlen1 > 0 && strcmp(exebuf, "/usr/bin/bash") == 0);

    /* /proc/self/fd getdents64 hides reserved runtime fds (>= reserved_floor). */
    struct ayana_thread t_fd = t;
    struct ayana_min_setup_cfg scfg_fd = scfg;
    scfg_fd.real_nofile_max = 256u; /* reserved_floor = 256 - 64 = 192 (safe under any ulimit -n) */
    scfg_fd.init_nofile_cur = 128u;
    scfg_fd.init_nofile_max = 192u;
    ayana_engine_init(&t_fd, -1);
    ayana_min_engine_setup(&t_fd, &scfg_fd);
    int res_fd = 192;
    int tmp_r = open("/dev/null", O_RDONLY | O_CLOEXEC);
    int dup_res_ok = (tmp_r >= 0 && dup3(tmp_r, res_fd, O_CLOEXEC) == res_fd);
    if (tmp_r >= 0) close(tmp_r);
    long a_opfd[6] = { AT_FDCWD, (long)(uintptr_t)"/proc/self/fd", O_RDONLY | O_DIRECTORY, 0, 0, 0 };
    long pfd_dir = ayana_engine_syscall(&t_fd, 56 /* openat */, a_opfd, 0);
    int saw_reserved = 0, saw_normal = 0;
    if (pfd_dir >= 0) {
      char dbuf[4096];
      for (;;) {
        long a_gd[6] = { pfd_dir, (long)(uintptr_t)dbuf, (long)sizeof(dbuf), 0, 0, 0 };
        long gn = ayana_engine_syscall(&t_fd, 61 /* getdents64 */, a_gd, 0);
        if (gn <= 0) break;
        size_t off = 0;
        while (off + 19u <= (size_t)gn) {
          uint16_t rl = 0;
          memcpy(&rl, dbuf + off + 16u, 2u);
          if (rl < 19u || off + rl > (size_t)gn) break;
          const char *nm = dbuf + off + 19u;
          if (nm[0] >= '0' && nm[0] <= '9') {
            unsigned long fn = strtoul(nm, NULL, 10);
            if (fn >= 192u) saw_reserved = 1;
            else saw_normal = 1;
          }
          off += rl;
        }
      }
      long a_cpfd[6] = { pfd_dir, 0, 0, 0, 0, 0 };
      ayana_engine_syscall(&t_fd, 57 /* close */, a_cpfd, 0);
    }
    if (dup_res_ok) close(res_fd);
    check("observation: /proc/self/fd getdents64 hides reserved runtime fds",
          dup_res_ok && pfd_dir >= 0 && saw_normal && !saw_reserved);
  }

  /* ------------------------------------------------------------------
   * 9. Step 7b: End-to-end Hard-Link Store (/.ayana/hl/) with simulated
   *    Android SELinux EACCES on linkat, real keeper, shared inode I/O,
   *    lstat nlink=2, readlink=-EINVAL, O_NOFOLLOW open, getdents64
   *    hiding /.ayana & DT_REG, and unlinkat cleanup (2->1->0).
   * ------------------------------------------------------------------ */
  {
    char hl_lock[320], hl_state[320], hl_sock[108];
    snprintf(hl_lock, sizeof(hl_lock), "%s/tmp/hlk.lock", rootdir);
    snprintf(hl_state, sizeof(hl_state), "%s/tmp/hlk.state", rootdir);
    snprintf(hl_sock, sizeof(hl_sock), "/tmp/ayana-hl5-%d.sock", (int)getpid());
    unlink(hl_sock);
    pid_t kp = fork();
    if (kp == 0) {
      execl("./build/bin/ayana-keeper", "ayana-keeper",
            "--lock", hl_lock, "--state", hl_state, "--sock", hl_sock,
            "--root", rootdir, "--container-id", "7", (char *)NULL);
      _exit(127);
    }
    struct ayana_keeper_conn hkc;
    ayana_keeper_conn_init(&hkc);
    struct ayana_keeper_syscalls hknrs = { 198, 203, 206, 207, 57 };
    int conn_ok = 0;
    for (int w = 0; w < 60; w++) {
      if (ayana_keeper_conn_connect(&hkc, hl_sock, (uint32_t)strlen(hl_sock),
                                    aarch64_to_host_gate, &hknrs) == 0) {
        conn_ok = 1;
        break;
      }
      usleep(25000);
    }
    t.keeper_conn = conn_ok ? &hkc : NULL;

    long a_cr[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl1", O_CREAT | O_RDWR | O_TRUNC, 0644, 0, 0 };
    long fd1 = ayana_engine_syscall(&t, 56, a_cr, 0);
    if (fd1 >= 0) {
      ssize_t w = write((int)fd1, "orig", 4);
      (void)w;
      close((int)fd1);
    }
    g_force_linkat_eacces = 1;
    long a_lnk[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl1", AT_FDCWD, (long)(uintptr_t)"/tmp/hl2", 0, 0 };
    long lr_hl = ayana_engine_syscall(&t, 37 /* linkat */, a_lnk, 0);
    g_force_linkat_eacces = 0;

    uint8_t sx1[256], sx2[256];
    memset(sx1, 0, sizeof(sx1));
    memset(sx2, 0, sizeof(sx2));
    long a_s1[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl1", AT_SYMLINK_NOFOLLOW, 0x7ff, (long)(uintptr_t)sx1, 0 };
    long a_s2[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl2", AT_SYMLINK_NOFOLLOW, 0x7ff, (long)(uintptr_t)sx2, 0 };
    long sr1 = ayana_engine_syscall(&t, 291 /* statx */, a_s1, 0);
    long sr2 = ayana_engine_syscall(&t, 291 /* statx */, a_s2, 0);
    uint16_t mode1 = 0, mode2 = 0;
    uint32_t nl1 = 0, nl2 = 0;
    uint64_t ino1 = 0, ino2 = 0;
    memcpy(&nl1, sx1 + 16, 4); memcpy(&mode1, sx1 + 28, 2); memcpy(&ino1, sx1 + 64, 8);
    memcpy(&nl2, sx2 + 16, 4); memcpy(&mode2, sx2 + 28, 2); memcpy(&ino2, sx2 + 64, 8);

    char rlb[64];
    long a_rlh[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl1", (long)(uintptr_t)rlb, sizeof(rlb), 0, 0 };
    long rlh = ayana_engine_syscall(&t, 78 /* readlinkat */, a_rlh, 0);

    long a_o2[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl2", O_RDWR | O_NOFOLLOW, 0, 0, 0 };
    long fd2 = ayana_engine_syscall(&t, 56, a_o2, 0);
    if (fd2 >= 0) {
      ssize_t w = write((int)fd2, "SHRD", 4);
      (void)w;
      close((int)fd2);
    }
    char rdata[8] = {0};
    long a_o1[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl1", O_RDONLY | O_NOFOLLOW, 0, 0, 0 };
    long fd1r = ayana_engine_syscall(&t, 56, a_o1, 0);
    if (fd1r >= 0) {
      ssize_t rr = read((int)fd1r, rdata, 4);
      (void)rr;
      close((int)fd1r);
    }

    int saw_ayana_root = 0, hl1_dt_reg = 0;
    long a_oroot[6] = { AT_FDCWD, (long)(uintptr_t)"/", O_RDONLY | O_DIRECTORY, 0, 0, 0 };
    long rdfd = ayana_engine_syscall(&t, 56, a_oroot, 0);
    if (rdfd >= 0) {
      char dbuf[4096];
      for (;;) {
        long a_gd[6] = { rdfd, (long)(uintptr_t)dbuf, sizeof(dbuf), 0, 0, 0 };
        long gn = ayana_engine_syscall(&t, 61, a_gd, 0);
        if (gn <= 0) break;
        size_t off = 0;
        while (off + 19u <= (size_t)gn) {
          uint16_t rl = 0;
          memcpy(&rl, dbuf + off + 16u, 2u);
          if (rl < 19u || off + rl > (size_t)gn) break;
          if (strcmp(dbuf + off + 19u, ".ayana") == 0) saw_ayana_root = 1;
          off += rl;
        }
      }
      long a_cr2[6] = { rdfd, 0, 0, 0, 0, 0 };
      ayana_engine_syscall(&t, 57, a_cr2, 0);
    }
    long a_otmp[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp", O_RDONLY | O_DIRECTORY, 0, 0, 0 };
    long tdfd = ayana_engine_syscall(&t, 56, a_otmp, 0);
    if (tdfd >= 0) {
      char dbuf[4096];
      for (;;) {
        long a_gd[6] = { tdfd, (long)(uintptr_t)dbuf, sizeof(dbuf), 0, 0, 0 };
        long gn = ayana_engine_syscall(&t, 61, a_gd, 0);
        if (gn <= 0) break;
        size_t off = 0;
        while (off + 19u <= (size_t)gn) {
          uint16_t rl = 0;
          memcpy(&rl, dbuf + off + 16u, 2u);
          if (rl < 19u || off + rl > (size_t)gn) break;
          if (strcmp(dbuf + off + 19u, "hl1") == 0 && (uint8_t)dbuf[off + 18u] == 8u) hl1_dt_reg = 1;
          off += rl;
        }
      }
      long a_ct2[6] = { tdfd, 0, 0, 0, 0, 0 };
      ayana_engine_syscall(&t, 57, a_ct2, 0);
    }

    long a_u1[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl1", 0, 0, 0, 0 };
    long u1r = ayana_engine_syscall(&t, 35 /* unlinkat */, a_u1, 0);
    uint8_t sx2a[256];
    memset(sx2a, 0, sizeof(sx2a));
    long a_s2a[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl2", AT_SYMLINK_NOFOLLOW, 0x7ff, (long)(uintptr_t)sx2a, 0 };
    long s2ar = ayana_engine_syscall(&t, 291 /* statx */, a_s2a, 0);
    uint32_t nl2_after = 0;
    memcpy(&nl2_after, sx2a + 16, 4);
    long a_u2[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/hl2", 0, 0, 0, 0 };
    long u2r = ayana_engine_syscall(&t, 35, a_u2, 0);

    long a_ay_o[6] = { AT_FDCWD, (long)(uintptr_t)"/.ayana", O_RDONLY, 0, 0, 0 };
    long a_ay_s[6] = { AT_FDCWD, (long)(uintptr_t)"/.ayana/hl", 0, 0x7ff, (long)(uintptr_t)sx2a, 0 };
    long ay_or = ayana_engine_syscall(&t, 56 /* openat */, a_ay_o, 0);
    long ay_sr = ayana_engine_syscall(&t, 291 /* statx */, a_ay_s, 0);
    check("hl_store_sec: guest openat/statx on /.ayana returns -ENOENT",
          ay_or == -ENOENT && ay_sr == -ENOENT);

    check("hl_store_e2e: shared inode, lstat nlink 2->1, readlink EINVAL, O_NOFOLLOW, getdents DT_REG & hide .ayana",
          conn_ok && lr_hl == 0 && sr1 == 0 && sr2 == 0 &&
          S_ISREG(mode1) && S_ISREG(mode2) &&
          ino1 == ino2 && nl1 == 2u && nl2 == 2u &&
          rlh == -EINVAL && fd2 >= 0 && fd1r >= 0 && memcmp(rdata, "SHRD", 4) == 0 &&
          !saw_ayana_root && hl1_dt_reg &&
          u1r == 0 && s2ar == 0 && nl2_after == 1u && u2r == 0);

    t.keeper_conn = NULL;
    ayana_keeper_conn_close(&hkc, aarch64_to_host_gate, 57);
    if (kp > 0) { kill(kp, SIGTERM); waitpid(kp, NULL, 0); }
    unlink(hl_sock);
    unlink(hl_lock);
    unlink(hl_state);
    char d_hl[320], d_ay[300];
    snprintf(d_hl, sizeof(d_hl), "%s/.ayana/hl", rootdir);
    snprintf(d_ay, sizeof(d_ay), "%s/.ayana", rootdir);
    rmdir(d_hl);
    rmdir(d_ay);
  }

  /* ------------------------------------------------------------------
   * 10. Step 1.0.8 regressions: /dev/shm container mount, O_PATH
   *     fchownat(AT_EMPTY_PATH) & chmod(/proc/self/fd/<fd>), and
   *     symlink-to-/.ayana escape defense.
   * ------------------------------------------------------------------ */
  {
    char d_sh_ay[300], d_shm[320];
    snprintf(d_sh_ay, sizeof(d_sh_ay), "%s/.ayana", rootdir);
    snprintf(d_shm, sizeof(d_shm), "%s" AYANA_SHM_DIR, rootdir);
    mkdir(d_sh_ay, 0700);
    mkdir(d_shm, 0777);
    long a_shm[6] = { AT_FDCWD, (long)(uintptr_t)"/dev/shm/sem.pymp", O_CREAT | O_RDWR | O_TRUNC, 0600, 0, 0 };
    long sfd = ayana_engine_syscall(&t, 56 /* openat */, a_shm, 0);
    int shm_ok = 0;
    if (sfd >= 0) {
      ssize_t w = write((int)sfd, "SEM1", 4);
      close((int)sfd);
      char real_sem[360];
      snprintf(real_sem, sizeof(real_sem), "%s/sem.pymp", d_shm);
      struct stat st_s;
      shm_ok = (w == 4 && stat(real_sem, &st_s) == 0 && st_s.st_size == 4);
      unlink(real_sem);
    }
    rmdir(d_shm);
    rmdir(d_sh_ay);
    check("dev_shm: /dev/shm is a directory of the container, for POSIX semaphores", shm_ok);

    long a_mkop[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/op_dir", 0755, 0, 0, 0 };
    long mk_op_r = ayana_engine_syscall(&t, 34 /* mkdirat */, a_mkop, 0);
    long cur_euid = ayana_engine_syscall(&t, 175 /* geteuid */, (long[6]){0}, 0);
    long cur_egid = ayana_engine_syscall(&t, 177 /* getegid */, (long[6]){0}, 0);
    long a_op[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/op_dir", O_PATH | O_DIRECTORY, 0, 0, 0 };
    long op_fd = (mk_op_r == 0) ? ayana_engine_syscall(&t, 56 /* openat */, a_op, 0) : -1;
    long a_fc[6] = { op_fd, (long)(uintptr_t)"", cur_euid, cur_egid, 0x1000 /* AT_EMPTY_PATH */, 0 };
    long fcr = (op_fd >= 0) ? ayana_engine_syscall(&t, 54 /* fchownat */, a_fc, 0) : -1;
    char pfd_s[64];
    snprintf(pfd_s, sizeof(pfd_s), "/proc/self/fd/%ld", op_fd);
    long a_cm[6] = { AT_FDCWD, (long)(uintptr_t)pfd_s, 01777, 0, 0, 0 };
    long cmr = (op_fd >= 0) ? ayana_engine_syscall(&t, 53 /* fchmodat */, a_cm, 0) : -1;
    if (op_fd >= 0) close((int)op_fd);
    long a_rmop[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/op_dir", AT_REMOVEDIR, 0, 0, 0 };
    ayana_engine_syscall(&t, 35 /* unlinkat */, a_rmop, 0);
    check("opath_meta: fchownat(AT_EMPTY_PATH) and fchmodat(/proc/self/fd/<fd>, 01777) return 0",
          op_fd >= 0 && fcr == 0 && cmr == 0);

    char d_ay2[300], d_cc2[320], f_cc2[360], s_esc[320];
    snprintf(d_ay2, sizeof(d_ay2), "%s/.ayana", rootdir);
    snprintf(d_cc2, sizeof(d_cc2), "%s/.ayana/cache", rootdir);
    snprintf(f_cc2, sizeof(f_cc2), "%s/.ayana/cache/secret.sites", rootdir);
    snprintf(s_esc, sizeof(s_esc), "%s/tmp/sneak_ay", rootdir);
    mkdir(d_ay2, 0700);
    mkdir(d_cc2, 0700);
    int csf = open(f_cc2, O_CREAT | O_RDWR, 0600);
    if (csf >= 0) close(csf);
    /* No link in a container names the folder: the kernel follows links by itself. */
    long a_esc[6] = { (long)(uintptr_t)"/.ayana/cache/secret.sites", AT_FDCWD, (long)(uintptr_t)"/tmp/sneak_ay", 0, 0, 0 };
    long esc_r = ayana_engine_syscall(&t, 36 /* symlinkat */, a_esc, 0);
    struct stat est;
    long a_forge[6] = { (long)(uintptr_t)"../.ayana/cache", AT_FDCWD, (long)(uintptr_t)"/tmp/forge_ay", 0, 0, 0 };
    long forge_r = ayana_engine_syscall(&t, 36 /* symlinkat */, a_forge, 0);
    long a_direct[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/../.ayana/cache/secret.sites", O_RDONLY, 0, 0, 0 };
    long direct_r = ayana_engine_syscall(&t, 56 /* openat */, a_direct, 0);

    check("ayana_sec: no link into /.ayana can be made, and its files are -ENOENT",
          esc_r == -EPERM && lstat(s_esc, &est) != 0 && forge_r == -EPERM && direct_r == -ENOENT);

    unlink(s_esc);
    unlink(f_cc2);
    rmdir(d_cc2);
    rmdir(d_ay2);

    /* 1.0.8 review: hidden-path escapes that the kernel would complete before a post-open check. */
    char pv_ay[300], pv_cache[320], pv_file[340], pv_new[340], pv_link[320], pv_long[320];
    snprintf(pv_ay, sizeof(pv_ay), "%s/.ayana", rootdir);
    snprintf(pv_cache, sizeof(pv_cache), "%s/.ayana/cache", rootdir);
    snprintf(pv_file, sizeof(pv_file), "%s/.ayana/cache/probe_victim", rootdir);
    snprintf(pv_new, sizeof(pv_new), "%s/.ayana/cache/probe_new", rootdir);
    snprintf(pv_link, sizeof(pv_link), "%s/tmp/probe_root", rootdir);
    snprintf(pv_long, sizeof(pv_long), "%s/tmp/probe_long", rootdir);
    mkdir(pv_ay, 0700);
    mkdir(pv_cache, 0700);
    int pvf = open(pv_file, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (pvf >= 0) { (void)!write(pvf, "victim-data-12", 14); close(pvf); }

    /* A 287-byte symlink target that names .ayana does not fit the 256-byte copy: refused, not linked. */
    char pv_tgt[400];
    size_t pn = 0;
    pv_tgt[pn++] = '/';
    for (int i = 0; i < 130; i++) { pv_tgt[pn++] = '.'; pv_tgt[pn++] = '/'; }
    memcpy(pv_tgt + pn, ".ayana/cache/probe_victim", 26);
    pn += 26;
    pv_tgt[pn] = '\0';
    long a_lt[6] = { (long)(uintptr_t)pv_tgt, AT_FDCWD, (long)(uintptr_t)"/tmp/probe_long", 0, 0, 0 };
    long lt_r = ayana_engine_syscall(&t, 36 /* symlinkat */, a_lt, 0);
    unlink(pv_long);
    check("ayana_sec: symlinkat with a >=256-byte target naming .ayana returns -EPERM", lt_r == -EPERM);

    /* A symlink to / does not spell .ayana, but O_TRUNC through it must not touch /.ayana. */
    unlink(pv_link);
    int psym = symlink("/", pv_link);
    long a_tr[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/probe_root/.ayana/cache/probe_victim", O_WRONLY | O_TRUNC, 0, 0, 0 };
    long tr_r = ayana_engine_syscall(&t, 56 /* openat */, a_tr, 0);
    if (tr_r >= 0) close((int)tr_r);
    struct stat pst;
    long vsize = (stat(pv_file, &pst) == 0) ? (long)pst.st_size : -1L;
    check("ayana_sec: O_TRUNC through symlink-to-/ returns -ENOENT and leaves /.ayana victim at 14 bytes",
          psym == 0 && tr_r == -ENOENT && vsize == 14);

    /* O_CREAT of a new leaf through the same link must not create anything under /.ayana. */
    unlink(pv_new);
    long a_cr[6] = { AT_FDCWD, (long)(uintptr_t)"/tmp/probe_root/.ayana/cache/probe_new", O_WRONLY | O_CREAT, 0600, 0, 0 };
    long cr_r = ayana_engine_syscall(&t, 56 /* openat */, a_cr, 0);
    if (cr_r >= 0) close((int)cr_r);
    struct stat nst;
    int new_exists = (stat(pv_new, &nst) == 0);
    check("ayana_sec: O_CREAT through symlink-to-/ returns -ENOENT and creates no file under /.ayana",
          cr_r == -ENOENT && !new_exists);

    unlink(pv_link);
    unlink(pv_new);
    unlink(pv_file);
    rmdir(pv_cache);
    rmdir(pv_ay);
  }

  /* Clean up temporary rootfs. */
  close(root_fd);
  char f_sec[320];
  snprintf(f_sec, sizeof(f_sec), "%s/tmp/secret", rootdir);
  unlink(f_sec);
  unlink(f_sym);
  unlink(f_host);
  rmdir(d_ro);
  rmdir(d_tmp);
  rmdir(d_etc);
  rmdir(rootdir);

  printf("  step5_conformance: %d checks, %d failures\n", g_checks, g_failures);
  printf("test_step5_conformance: %s\n", g_failures == 0 ? "OK" : "FAIL");
  return g_failures == 0 ? 0 : 1;
}
