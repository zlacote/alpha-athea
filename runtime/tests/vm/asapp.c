/* Run a program with no more than Android lets an app of the phone do.
 *
 * The system calls are those of bionic's lists for arm64 apps (SYSCALLS.TXT and SECCOMP_*.TXT)
 * and openat2, which phones let through; any other ends the caller with SIGSYS, as there. What
 * Android's SELinux policy refuses to an app even for its own processes and files is refused with
 * the same error: the limits of another process, and hard links. */
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static const unsigned short g_allowed[][2] = {
  {0, 17}, {19, 38}, {41, 41}, {43, 50}, {52, 57}, {59, 88}, {90, 98}, {101, 103}, {107, 111},
  {113, 115}, {117, 141}, {147, 148}, {150, 150}, {153, 158}, {160, 160}, {163, 169}, {172, 179},
  {198, 201}, {203, 216}, {220, 223}, {226, 233}, {240, 243}, {260, 261}, {267, 271}, {274, 287},
  {291, 291}, {424, 424}, {434, 438}, {440, 441}, {462, 462},
};

#define LOAD(at) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (at))
#define RET(what) BPF_STMT(BPF_RET | BPF_K, (what))
#define IS(value, skip) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (value), 0, (skip))

static int as_app(void) {
  struct sock_filter f[160];
  unsigned short n = 0;
#define ADD(...) f[n++] = (struct sock_filter)__VA_ARGS__
  ADD(LOAD(offsetof(struct seccomp_data, nr)));
  /* The C library of the emulated machine asks for these two; Android's own never does. */
  ADD(IS(__NR_set_robust_list, 1)); ADD(RET(SECCOMP_RET_ERRNO | ENOSYS));
  ADD(IS(__NR_rseq, 1)); ADD(RET(SECCOMP_RET_ERRNO | ENOSYS));
  ADD(IS(__NR_linkat, 1)); ADD(RET(SECCOMP_RET_ERRNO | EACCES));
  ADD(IS(__NR_prlimit64, 4));
  ADD(LOAD(offsetof(struct seccomp_data, args[0])));
  ADD(IS(0, 1)); ADD(RET(SECCOMP_RET_ALLOW));
  ADD(RET(SECCOMP_RET_ERRNO | EACCES));
  for (unsigned i = 0; i < sizeof(g_allowed) / sizeof(g_allowed[0]); i++) {
    ADD(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, g_allowed[i][0], 0, 2));
    ADD(BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, g_allowed[i][1], 1, 0));
    ADD(RET(SECCOMP_RET_ALLOW));
  }
  ADD(RET(SECCOMP_RET_TRAP));
  struct sock_fprog p = { n, f };
  return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p) != 0;
}

int main(int argc, char **argv) {
  if (argc < 2 || as_app() != 0) return 126;
  execv(argv[1], argv + 1);
  return 127;
}
