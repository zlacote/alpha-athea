/*
 * Threads that create threads and go on working at once, before the new one has run.
 * Every line printed must be the same on plain Linux and inside the runtime. The first
 * threads end before the workers begin, so that what a new thread gets from the runtime
 * is older than what its creator has.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define WORKERS 4
#define FIRST 12
#define ROUNDS 300
#define LEAVER_STACK 65536

static pthread_barrier_t g_workers_up, g_first_gone;
static int g_wrong;

/* Data through a pipe: what is read must be what was written, however often. */
static void talk(int id, int times) {
  int p[2];
  if (pipe(p) != 0) { __atomic_fetch_add(&g_wrong, 1, __ATOMIC_RELAXED); return; }
  for (int i = 0; i < times; i++) {
    char out[64], in[64];
    memset(out, 'a' + (id * 7 + i) % 26, sizeof(out));
    memset(in, 0, sizeof(in));
    if (write(p[1], out, sizeof(out)) != (ssize_t)sizeof(out) || read(p[0], in, sizeof(in)) != (ssize_t)sizeof(in) ||
        memcmp(in, out, sizeof(in)) != 0) __atomic_fetch_add(&g_wrong, 1, __ATOMIC_RELAXED);
  }
  close(p[0]);
  close(p[1]);
}

static void *born(void *arg) { talk((int)(long)arg, 2); return arg; }

static void *first(void *arg) {
  pthread_barrier_wait(&g_workers_up);
  return arg;
}

static void *worker(void *arg) {
  long id = (long)arg;
  pthread_barrier_wait(&g_workers_up);
  pthread_barrier_wait(&g_first_gone);
  for (long i = 0; i < ROUNDS; i++) {
    pthread_t t;
    void *back = NULL;
    if (pthread_create(&t, NULL, born, (void *)i) != 0) { __atomic_fetch_add(&g_wrong, 1, __ATOMIC_RELAXED); continue; }
    talk((int)id, 4);
    if (pthread_join(t, &back) != 0 || back != (void *)i) __atomic_fetch_add(&g_wrong, 1, __ATOMIC_RELAXED);
  }
  return NULL;
}

/* The last steps of a detached thread of musl: its own stack goes first, then the thread. */
static int leave(void *stack) {
  register long x8 __asm__("x8") = 215 /* munmap */;
  register long x0 __asm__("x0") = (long)stack;
  register long x1 __asm__("x1") = LEAVER_STACK;
  __asm__ volatile("svc #0\n mov x0, #0\n mov x8, #93\n svc #0\n brk #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
  return 0;
}

static void leavers(void) {
  for (int i = 0; i < 200; i++) {
    static int there;
    __atomic_store_n(&there, 1, __ATOMIC_RELEASE);
    char *s = mmap(NULL, LEAVER_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (s == MAP_FAILED || clone(leave, s + LEAVER_STACK, CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                                 CLONE_SYSVSEM | CLONE_CHILD_CLEARTID, s, NULL, NULL, &there) < 0) { g_wrong = 1; return; }
    while (__atomic_load_n(&there, __ATOMIC_ACQUIRE) != 0) usleep(50);
  }
}

static int run(void) {
  leavers();
  pthread_t f[FIRST], w[WORKERS];
  pthread_barrier_init(&g_workers_up, NULL, FIRST + WORKERS);
  pthread_barrier_init(&g_first_gone, NULL, WORKERS + 1);
  for (long i = 0; i < FIRST; i++) if (pthread_create(&f[i], NULL, first, (void *)i) != 0) return 2;
  for (long i = 0; i < WORKERS; i++) if (pthread_create(&w[i], NULL, worker, (void *)i) != 0) return 2;
  for (int i = 0; i < FIRST; i++) pthread_join(f[i], NULL);
  pthread_barrier_wait(&g_first_gone);
  for (int i = 0; i < WORKERS; i++) pthread_join(w[i], NULL);
  return g_wrong ? 1 : 0;
}

int main(void) {
  pid_t c = fork();
  if (c == 0) _exit(run());
  int st = 0;
  waitpid(c, &st, 0);
  printf("exit %d signal %d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1, WIFSIGNALED(st) ? WTERMSIG(st) : 0);
  return 0;
}
