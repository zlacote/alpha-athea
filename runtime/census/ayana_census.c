/*
 * Fast per-device platform seccomp census (execution-model principle 7, section 7).
 *
 * Probes syscall numbers 0..511 in short-lived forked children (batched 16 at a
 * time) and writes a single comma-separated line of numbers terminated by SIGSYS
 * (platform seccomp kill) to stdout. Cached per Build.FINGERPRINT by the app.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_NR    512
#define BATCH_SZ  16

static int is_exit_nr(long nr) {
#if defined(__aarch64__)
  return nr == 93 || nr == 94 || nr == 139; /* exit, exit_group, rt_sigreturn */
#else
  return nr == __NR_exit || nr == __NR_exit_group || nr == __NR_rt_sigreturn;
#endif
}

int main(void) {
  unsigned char killed[MAX_NR];
  for (int i = 0; i < MAX_NR; i++) killed[i] = 0;

  for (int base = 0; base < MAX_NR; base += BATCH_SZ) {
    pid_t pids[BATCH_SZ];
    int n = (base + BATCH_SZ <= MAX_NR) ? BATCH_SZ : (MAX_NR - base);

    for (int i = 0; i < n; i++) {
      long nr = base + i;
      if (is_exit_nr(nr)) {
        pids[i] = -1;
        continue;
      }
      pid_t p = fork();
      if (p == 0) {
        /* Close fd 0/1/2 so syscall(nr, 0/1/2, ...) never mutates inherited
         * stdin/stdout/stderr (e.g. fchmod(0, 0) on /dev/null or stderr log). */
        close(0);
        close(1);
        close(2);
        alarm(1);
        (void)syscall(nr, 0L, 0L, 0L, 0L, 0L, 0L);
        syscall(__NR_exit_group, 0L);
        _exit(0);
      }
      pids[i] = p;
    }

    for (int i = 0; i < n; i++) {
      if (pids[i] <= 0) continue;
      int st = 0;
      while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR) {}
      if (WIFSTOPPED(st)) {
        kill(pids[i], SIGKILL);
        while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR) {}
      }
      if (WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS) {
        killed[base + i] = 1;
      }
    }
  }

  int first = 1;
  for (int i = 0; i < MAX_NR; i++) {
    if (!killed[i]) continue;
    if (!first) putchar(',');
    printf("%d", i);
    first = 0;
  }
  putchar('\n');
  return 0;
}
