/* Starts programs in the ways that break first: many times from one process (posix_spawn, as
 * shells, make and node do), with very many arguments, and with mounts of their own (unshare). */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int run(const char *path, char **argv) {
  pid_t pid = 0;
  int st = 0, e = posix_spawn(&pid, path, NULL, NULL, argv, environ);
  if (e) return -e;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 256;
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "again") == 0) return 7;
  char *again[] = { "start_many", "again", NULL };
  int n = argc > 1 ? atoi(argv[1]) : 100, bad = 0;
  for (int i = 0; i < n && !bad; i++) {
    int r = run("/proc/self/exe", again);
    if (r != 7) { bad = 1; printf("start %d: %d\n", i, r); }
  }
  printf("started all: %d\n", !bad);

  static char *many[3002];
  many[0] = "count-arguments";
  for (int i = 1; i < 3001; i++) many[i] = "an argument";
  printf("script with 3000 arguments: %d\n", run("/tmp/count", many));
  printf("script run by a script: %d\n", run("/tmp/nested", (char *[]){ "nested", "x", "y", NULL }));

  printf("own mounts: %d", unshare(CLONE_NEWNS));
  printf(" %d\n", mount("none", "/dev", NULL, MS_REC | MS_PRIVATE, NULL));
  printf("no source: %d", mount(NULL, "/tmp", NULL, MS_BIND, NULL));
  printf(" %s\n", strerror(errno));
  return 0;
}
