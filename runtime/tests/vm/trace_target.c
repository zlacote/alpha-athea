/* Traced program: a fixed series of syscalls, signals and children. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void on_usr1(int s) { (void)s; (void)syscall(SYS_getppid); }

int main(int argc, char **argv) {
  const char *m = argc > 1 ? argv[1] : "calls";
  if (!strcmp(m, "calls")) {
    char b[16];
    (void)syscall(SYS_getuid);
    int fd = open("/etc/passwd", O_RDONLY);
    for (int i = 0; i < 3; i++) (void)!read(fd, b, sizeof(b));
    (void)!write(1, "x", 0);
    close(fd);
    struct timespec ts = { 0, 1000000 };
    nanosleep(&ts, NULL);
    return 3;
  }
  if (!strcmp(m, "signal")) {
    signal(SIGUSR1, on_usr1);
    kill(getpid(), SIGUSR1);
    (void)syscall(SYS_getuid);
    raise(SIGCHLD);
    kill(getpid(), SIGTERM);
    return 9;
  }
  if (!strcmp(m, "fork")) {
    for (int i = 0; i < 2; i++) {
      pid_t p = fork();
      if (p == 0) { (void)syscall(SYS_getuid); _exit(5 + i); }
      int st;
      waitpid(p, &st, 0);
    }
    pid_t p = vfork();
    if (p == 0) { execl(argv[0], argv[0], "exit", (char *)0); _exit(1); }
    int st;
    waitpid(p, &st, 0);
    return 0;
  }
  if (!strcmp(m, "sleep")) { for (;;) pause(); }
  return 7;
}
