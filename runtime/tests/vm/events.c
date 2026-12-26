/*
 * A program with threads that wait in every usual way, event descriptors, locks and
 * memory shared with a file. It waits for a line on its input; the scenario events.sh
 * saves it there, kills everything and lets it go on. Then it tries all it has.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define N 8

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static __thread int t_own;
static int g_go, g_ids[N], g_ended[N], g_own[N], g_same[N], g_pipe[2], g_ep, g_efd, g_steps;
static uint64_t g_count;
static char g_read[8], g_name[N][16];
static volatile sig_atomic_t g_usr_by;

static void usr(int s) { (void)s; g_usr_by = (int)syscall(SYS_gettid); }

static void *thread(void *a) {
  int i = (int)(intptr_t)a;
  char name[16];
  snprintf(name, sizeof(name), "waiter-%d", i);
  prctl(PR_SET_NAME, name);
  t_own = i * 11;
  __atomic_store_n(&g_ids[i], (int)syscall(SYS_gettid), __ATOMIC_RELEASE);
  if (i < 3) {                                   /* for each other, without a limit and with one */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 600;
    pthread_mutex_lock(&g_mu);
    while (!g_go) i == 2 ? pthread_cond_timedwait(&g_cond, &g_mu, &ts) : pthread_cond_wait(&g_cond, &g_mu);
    pthread_mutex_unlock(&g_mu);
  } else if (i == 3) {                           /* for the time */
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) { usleep(50000); __atomic_add_fetch(&g_steps, 1, __ATOMIC_RELAXED); }
  } else if (i == 4) {                           /* for events */
    struct epoll_event ev[4];
    int n;
    while ((n = epoll_wait(g_ep, ev, 4, -1)) < 0 && errno == EINTR) {}
    if (n == 1 && ev[0].data.u64 == 0x1122334455667788ULL) (void)!read(g_efd, &g_count, 8);
  } else if (i == 5) {                           /* for data */
    for (int k = 0; k < 6;) { ssize_t n = read(g_pipe[0], g_read + k, (size_t)(6 - k)); if (n > 0) k += (int)n; }
  } else if (i == 6) {                           /* for anything, long */
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) poll(NULL, 0, 100);
  } else {                                       /* for nothing: it works */
    volatile uint64_t x = 1;
    while (!__atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) for (int k = 0; k < 1000; k++) x = x * 3u + 1u;
  }
  g_own[i] = t_own;
  g_same[i] = (int)syscall(SYS_gettid) == g_ids[i];
  prctl(PR_GET_NAME, g_name[i]);
  __atomic_store_n(&g_ended[i], 1, __ATOMIC_RELEASE);
  return NULL;
}

static int held_by_other(int fd, off_t at) {
  struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = at, .l_len = 1 };
  return fcntl(fd, F_SETLK, &fl) != 0;
}

static void *nothing(void *a) { *(int *)a = (int)syscall(SYS_gettid); return NULL; }

int main(void) {
  pthread_t th[N];
  char line[16];
  int ino = inotify_init1(IN_NONBLOCK);
  mkdir("/root/w1", 0755); mkdir("/root/w2", 0755); mkdir("/root/w3", 0755);
  int wd = inotify_add_watch(ino, "/root/w1", IN_CREATE);
  inotify_rm_watch(ino, wd);
  int wd2 = inotify_add_watch(ino, "/root/w2", IN_CREATE | IN_DELETE);
  if (chdir("/root") != 0) return 1;
  int wd3 = inotify_add_watch(ino, "w3", IN_CREATE);
  while (read(ino, line, sizeof(line)) > 0) {}
  int lg = open("/root/log", O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (write(lg, "first\n", 6) != 6) return 1;
  struct itimerspec it = { { 0, 0 }, { 6, 0 } };
  uint64_t v = 0;
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGUSR1, usr);
  int sem = eventfd(3, EFD_SEMAPHORE), all = epoll_create1(0), tfd = timerfd_create(CLOCK_MONOTONIC, 0);
  g_ep = epoll_create1(EPOLL_CLOEXEC);
  g_efd = eventfd(0, 0);
  struct epoll_event ev = { EPOLLIN, { .u64 = 0x1122334455667788ULL } };
  epoll_ctl(g_ep, EPOLL_CTL_ADD, g_efd, &ev);
  ev.events = EPOLLIN | EPOLLET;
  epoll_ctl(all, EPOLL_CTL_ADD, sem, &ev);
  epoll_ctl(all, EPOLL_CTL_ADD, tfd, &ev);
  timerfd_settime(tfd, 0, &it, NULL);
  sigset_t s;
  sigemptyset(&s); sigaddset(&s, SIGUSR2);
  sigprocmask(SIG_BLOCK, &s, NULL);
  int sfd = signalfd(-1, &s, 0), pfd = (int)syscall(SYS_pidfd_open, getpid(), 0);
  int f = open("/root/map", O_RDWR | O_CREAT, 0644), g = open("/root/locked", O_RDWR | O_CREAT, 0644);
  if (ftruncate(f, 8192) != 0 || pipe(g_pipe) != 0) return 1;
  char *m = (char *)mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
  strcpy(m, "before"); strcpy(m + 4096, "page");
  struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 3, .l_len = 5 };
  if (sfd < 0 || pfd < 0 || fcntl(g, F_SETLK, &fl) != 0 || flock(f, LOCK_EX) != 0) return 2;
  for (int i = 0; i < N; i++) pthread_create(&th[i], NULL, thread, (void *)(intptr_t)i);
  for (int i = 0; i < N; i++) while (!__atomic_load_n(&g_ids[i], __ATOMIC_ACQUIRE)) usleep(1000);
  (void)!write(g_pipe[1], "one", 3);
  usleep(300000);
  printf("ready with threads\n");
  /* It lives on after the snapshot, with a line in its log and a sign of life. */
  struct pollfd in = { 0, POLLIN, 0 };
  for (int i = 0; poll(&in, 1, 200) == 0; i++) {
    if (write(lg, "alive\n", 6) != 6 || utimensat(AT_FDCWD, "/root/w2", NULL, 0) != 0) return 1;
  }
  if (!fgets(line, sizeof(line), stdin)) return 3;
  if (write(lg, "last\n", 5) != 5) return 1;

  printf("went on as %d\n", getpid());
  int was = __atomic_load_n(&g_steps, __ATOMIC_RELAXED);
  usleep(400000);
  printf("time goes on: %d\n", __atomic_load_n(&g_steps, __ATOMIC_RELAXED) > was);
  for (int i = 0; i < 3; i++) g_usr_by = 0, syscall(SYS_tgkill, getpid(), g_ids[i * 3], SIGUSR1), usleep(100000),
    printf("signal to thread %d: %d\n", i * 3, g_usr_by == g_ids[i * 3]);
  pthread_mutex_lock(&g_mu);
  __atomic_store_n(&g_go, 1, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_mu);
  close(open("/root/w1/a", O_CREAT | O_WRONLY, 0644));
  close(open("/root/w3/c", O_CREAT | O_WRONLY, 0644));
  close(open("/root/w2/b", O_CREAT | O_WRONLY, 0644));
  unlink("/root/w2/b");
  char ib[1024];
  printf("files seen:");
  for (ssize_t at = 0, got = read(ino, ib, sizeof(ib)); at < got;) {
    struct inotify_event *e = (struct inotify_event *)(ib + at);
    printf(" %s-%s-%x", e->wd == wd2 ? "w2" : e->wd == wd3 ? "w3" : "?", e->len ? e->name : "", e->mask);
    at += (ssize_t)(sizeof(*e) + e->len);
  }
  printf(" next %d\n", inotify_add_watch(ino, "/root/w1", IN_CREATE) - wd3);
  v = 7;
  (void)!write(g_efd, &v, 8);
  (void)!write(g_pipe[1], "two", 3);
  for (int k = 0, n = 0; k < 50 && n < N; k++, usleep(100000)) {
    n = 0;
    for (int i = 0; i < N; i++) n += __atomic_load_n(&g_ended[i], __ATOMIC_ACQUIRE);
  }
  for (int i = 0; i < N; i++) {
    int e = g_ended[i];
    printf("thread %d: ended %d own %d number %d name %s\n", i, e, g_own[i], g_same[i], g_name[i]);
    if (e) pthread_join(th[i], NULL); /* the kernel clears the word that a join waits for */
  }
  printf("event %llu, data %s\n", (unsigned long long)g_count, g_read);
  struct epoll_event got[4];
  int n = epoll_wait(all, got, 4, 0);
  v = 0; (void)!read(sem, &v, 8);
  printf("counter %llu", (unsigned long long)v);
  v = 0; (void)!read(tfd, &v, 8);
  printf(" timer %llu ready %d\n", (unsigned long long)v, n >= 1);
  struct signalfd_siginfo si;
  syscall(SYS_pidfd_send_signal, pfd, SIGUSR2, NULL, 0);
  memset(&si, 0, sizeof(si));
  (void)!read(sfd, &si, sizeof(si));
  printf("signal by descriptor: %d\n", si.ssi_signo == SIGUSR2);
  m[1] = 'E';
  if (system("grep -c first /root/log; tail -n 1 /root/log") != 0) return 1;
  char b[8] = "", c[8] = "";
  (void)!pread(f, b, 6, 0); (void)!pread(f, c, 4, 4096);
  printf("file memory %s %s\n", b, c);
  pid_t p = fork();
  if (p == 0) {
    int f2 = open("/root/map", O_RDWR), g2 = open("/root/locked", O_RDWR);
    printf("locks: %d %d %d %d\n", held_by_other(g2, 2), held_by_other(g2, 3), held_by_other(g2, 7),
           flock(f2, LOCK_EX | LOCK_NB) != 0);
    exit(0);
  }
  waitpid(p, NULL, 0);
  int twice = 0;
  for (int i = 0; i < 20; i++) {
    pthread_t t;
    int id = 0;
    if (pthread_create(&t, NULL, nothing, &id) != 0) { twice = 100; break; }
    pthread_join(t, NULL);
    if (id == getpid() || id == 0) twice++;
  }
  printf("new threads: %d\n", twice);
  printf("over\n");
  return 0;
}
