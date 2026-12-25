/*
 * Signals that land at any moment of a syscall. Every line printed must be the
 * same on plain Linux and inside the runtime. The loops make their syscall
 * sites hot first, so inside the runtime they run through patched stubs.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_pipe[2];
static volatile sig_atomic_t g_hits;

static void on_sig(int sig) {
  int e = errno;
  g_hits++;
  char c = (char)sig;
  if (write(g_pipe[1], &c, 1) != 1) _exit(99);
  errno = e;
}

static void count_only(int sig) { (void)sig; g_hits++; }

static void handler(int sig, void (*fn)(int), int flags) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = fn;
  sa.sa_flags = flags;
  sigaction(sig, &sa, NULL);
}

static void timer_us(long us) {
  struct itimerval it = { { 0, 0 }, { us / 1000000, us % 1000000 } };
  setitimer(ITIMER_REAL, &it, NULL);
}

static void warm(void) {
  struct pollfd p = { g_pipe[0], POLLIN, 0 };
  struct timespec z = { 0, 0 };
  for (int i = 0; i < 20; i++) ppoll(&p, 1, &z, NULL);
}

/* The self-pipe trick: a handler that does not run before the wait ends is a hang. */
static void self_pipe(int rounds) {
  int lost = 0, wrong = 0;
  g_hits = 0;
  handler(SIGALRM, on_sig, SA_RESTART);
  struct pollfd p = { g_pipe[0], POLLIN, 0 };
  for (int i = 0; i < rounds; i++) {
    timer_us(1 + (i * 7) % 600);
    for (volatile int spin = 0; spin < (i * 13) % 900; spin++) { }
    struct timespec lim = { 3, 0 };
    int r;
    do r = ppoll(&p, 1, &lim, NULL); while (r < 0 && errno == EINTR);
    if (r == 0) { lost++; continue; }
    char c = 0;
    if (read(g_pipe[0], &c, 1) != 1 || c != SIGALRM) wrong++;
  }
  printf("self-pipe rounds=%d hits=%d lost=%d wrong=%d\n", rounds, (int)g_hits, lost, wrong);
}

/* A signal that only the mask of the wait lets through. */
static void masked_wait(int rounds) {
  int bad = 0;
  sigset_t block, old;
  sigemptyset(&block);
  sigaddset(&block, SIGALRM);
  sigprocmask(SIG_BLOCK, &block, &old);
  g_hits = 0;
  handler(SIGALRM, count_only, SA_RESTART);
  for (int i = 0; i < rounds; i++) {
    int before = g_hits;
    timer_us(1 + (i * 11) % 700);
    struct timespec lim = { 3, 0 };
    int r = ppoll(NULL, 0, &lim, &old);
    if (r != -1 || errno != EINTR || g_hits != before + 1) bad++;
    sigset_t now;
    sigprocmask(SIG_SETMASK, NULL, &now);
    if (!sigismember(&now, SIGALRM)) bad++;
  }
  for (int i = 0; i < rounds; i++) {
    int before = g_hits;
    timer_us(1 + (i * 11) % 700);
    sigsuspend(&old);
    if (g_hits != before + 1) bad++;
  }
  sigprocmask(SIG_SETMASK, &old, NULL);
  printf("masked waits rounds=%d hits=%d bad=%d\n", rounds, (int)g_hits, bad);
}

static void blocked_read(int flags, const char *name) {
  int fds[2];
  char c = 0;
  if (pipe(fds) != 0) return;
  g_hits = 0;
  handler(SIGALRM, count_only, flags);
  pid_t w = fork();
  if (w == 0) {
    usleep(300000);
    if (write(fds[1], "x", 1) != 1) _exit(1);
    _exit(0);
  }
  timer_us(100000);
  ssize_t r = read(fds[0], &c, 1);
  int e = r < 0 ? errno : 0;
  printf("read %s r=%zd errno=%d hits=%d\n", name, r, e, (int)g_hits);
  while (waitpid(w, NULL, 0) < 0 && errno == EINTR) { }
  close(fds[0]);
  close(fds[1]);
}

/* Syscall results and callee registers survive a storm of handlers. */
static void storm(void) {
  g_hits = 0;
  handler(SIGALRM, count_only, SA_RESTART);
  /* Not faster: with pointer authentication off, as it is where programs can be saved, the
   * kernel switches it on and off again at each entry, which costs the emulator 14 us. */
  struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
  setitimer(ITIMER_REAL, &it, NULL);
  pid_t me = getpid(), up = getppid();
  int fds[2], bad = 0;
  if (pipe(fds) != 0) return;
  double acc = 1.0;
  for (int i = 0; i < 6000; i++) {
    unsigned v = (unsigned)i * 2654435761u, got = 0;
    acc += 0.5;
    if (write(fds[1], &v, sizeof(v)) != (ssize_t)sizeof(v)) bad++;
    if (getppid() != up || getpid() != me) bad++;
    if (read(fds[0], &got, sizeof(got)) != (ssize_t)sizeof(got) || got != v) bad++;
  }
  timer_us(0);
  printf("storm bad=%d acc=%.1f handlers=%s\n", bad, acc, g_hits > 3 ? "many" : "few");
}

static void nested_children(void) {
  g_hits = 0;
  handler(SIGCHLD, count_only, SA_RESTART);
  int bad = 0;
  for (int i = 0; i < 40; i++) {
    pid_t c = fork();
    if (c == 0) _exit(i);
    int st = 0;
    if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != i) bad++;
  }
  printf("children bad=%d hits=%d\n", bad, (int)g_hits);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (pipe(g_pipe) != 0) return 1;
  warm();
  self_pipe(400);
  masked_wait(150);
  blocked_read(0, "plain");
  blocked_read(SA_RESTART, "restart");
  storm();
  nested_children();
  return 0;
}
