/* What the kernel answers to calls about namespaces and mounts that make no sense, or that one
 * who is no longer root makes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void say(const char *what, long r) { printf("%s: %d\n", what, r < 0 ? errno : 0); }

int main(void) {
  int uts = open("/proc/self/ns/uts", O_RDONLY), file = open("/tmp/file", O_RDONLY);
  int self = (int)syscall(SYS_pidfd_open, getpid(), 0);
  say("an unknown flag", unshare(1));
  say("nothing to unshare", unshare(0));
  say("files", unshare(CLONE_FILES));
  say("another kind", setns(uts, CLONE_NEWNS));
  say("its own", setns(uts, CLONE_NEWUTS));
  say("any kind", setns(uts, 0));
  say("a process", setns(self, CLONE_NEWUTS | CLONE_NEWIPC));
  say("a process and no kind", setns(self, 0));
  say("no namespace", setns(file, 0));
  say("no file", setns(99, 0));
  if (setuid(5) != 0) return 1;
  say("user: unshare", unshare(CLONE_NEWNS));
  say("user: mount", mount("/tmp/a", "/tmp/m", NULL, MS_BIND, NULL));
  say("user: umount", umount("/tmp/m"));
  say("user: setns", setns(uts, 0));
  say("user: pivot_root", syscall(SYS_pivot_root, "/tmp/a", "/tmp/a/sub"));
  long p = syscall(SYS_clone, CLONE_NEWUTS | SIGCHLD, 0, 0, 0, 0);
  if (p == 0) _exit(0);
  say("user: clone", p);
  fflush(stdout);
  p = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWUTS | SIGCHLD, 0, 0, 0, 0);
  if (p == 0) { say("user: a name of its own", sethostname("mine", 4)); fflush(stdout); _exit(0); }
  return waitpid((pid_t)p, NULL, 0) == p ? 0 : 1;
}
