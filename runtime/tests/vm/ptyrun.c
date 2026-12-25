/* ptyrun <script> <program> [arg ...]: run a program on a new terminal as its session
 * leader and type into it. The script has one step per line:
 *   W <ms>    show output for this long
 *   S <text>  type the text and Enter
 *   C <x>     type Ctrl-x
 * After the last step ptyrun leaves; the terminal hangs up then. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void put(int fd, const char *b, size_t n) {
  while (n > 0u) {
    ssize_t w = write(fd, b, n);
    if (w <= 0) return;
    b += w;
    n -= (size_t)w;
  }
}

/* Copy the terminal's output for a while; 0 once nobody has the terminal open. */
static int show(int m, long ms) {
  long until = now_ms() + ms;
  for (;;) {
    char b[4096];
    long left = until - now_ms();
    struct pollfd p = { m, POLLIN, 0 };
    if (poll(&p, 1, left > 0 ? (int)left : 0) <= 0) return 1;
    ssize_t n = read(m, b, sizeof(b));
    if (n <= 0) return 0;
    put(1, b, (size_t)n);
  }
}

int main(int argc, char **argv) {
  FILE *f = (argc >= 3) ? fopen(argv[1], "re") : NULL;
  int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (!f || m < 0 || grantpt(m) != 0 || unlockpt(m) != 0) {
    perror("ptyrun");
    return 2;
  }
  const char *name = ptsname(m);
  pid_t pid = fork();
  if (pid == 0) {
    struct winsize ws = { 24, 100, 0, 0 };
    setsid();
    int s = open(name, O_RDWR);
    if (s < 0 || ioctl(s, TIOCSCTTY, 0) != 0) _exit(126);
    ioctl(s, TIOCSWINSZ, &ws);
    dup2(s, 0);
    dup2(s, 1);
    dup2(s, 2);
    if (s > 2) close(s);
    execv(argv[2], argv + 2);
    _exit(127);
  }
  char l[1024];
  int open_ = 1;
  while (open_ && fgets(l, sizeof(l), f)) {
    l[strcspn(l, "\n")] = '\0';
    if (l[0] == 'W') {
      open_ = show(m, atol(l + 1));
    } else if (l[0] == 'S' && l[1] == ' ') {
      put(m, l + 2, strlen(l + 2));
      put(m, "\n", 1u);
      open_ = show(m, 50);
    } else if (l[0] == 'C' && l[1] == ' ') {
      char x = (char)(l[2] & 0x1f);
      put(m, &x, 1u);
      open_ = show(m, 50);
    }
  }
  return 0;
}
