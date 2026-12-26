/* vforkns <program> <argument>...: starts it as Go starts a program with Cloneflags: in new mount
 * and UTS namespaces, from a child that shares the memory of its parent, which waits meanwhile. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

static char stack[65536] __attribute__((aligned(16)));

static int child(void *arg) {
  char **argv = arg;
  if (sethostname("inner", 5) != 0 || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
      mount("t", "/tmp/m", "tmpfs", 0, "mode=711") != 0 || chdir("/tmp/m") != 0) {
    _exit(errno);
  }
  execv(argv[0], argv);
  _exit(127);
}

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  int st = -1;
  pid_t p = clone(child, stack + sizeof(stack), CLONE_VM | CLONE_VFORK | CLONE_NEWNS | CLONE_NEWUTS | SIGCHLD, argv + 1);
  if (p < 0) { perror("clone"); return 1; }
  if (waitpid(p, &st, 0) != p) { perror("waitpid"); return 1; }
  char name[65] = "", dir[200] = "";
  gethostname(name, sizeof(name));
  printf("ended %d, here the name is %s, the directory %s\n", WEXITSTATUS(st), strcmp(name, "inner") ? "its own" : "changed",
         getcwd(dir, sizeof(dir)));
  return 0;
}
