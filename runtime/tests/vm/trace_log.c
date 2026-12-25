/*
 * Minimal tracer that prints every stop it sees. Run under plain Linux and
 * inside the container, the two logs must be equal.
 *
 * usage: trace_log traceme|seize|attach cont|syscall TARGET MODE
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

struct regs { unsigned long long x[31], sp, pc, pstate; };

static struct { pid_t pid; int insys; } g_p[32];
static int g_n;

static int idx(pid_t p) {
  for (int i = 0; i < g_n; i++) if (g_p[i].pid == p) return i;
  g_p[g_n].pid = p;
  return g_n++;
}

int main(int argc, char **argv) {
  if (argc < 5) return 2;
  int seize = !strcmp(argv[1], "seize"), attach = !strcmp(argv[1], "attach");
  int sysmode = !strcmp(argv[2], "syscall");
  long opts = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK |
              PTRACE_O_TRACECLONE;
  setvbuf(stdout, NULL, _IOLBF, 0);
  pid_t c = fork();
  if (c == 0) {
    if (!seize && !attach) {
      if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0) _exit(120);
      raise(SIGSTOP);
    } else {
      raise(SIGSTOP);
    }
    execl(argv[3], argv[3], argv[4], (char *)0);
    _exit(121);
  }
  /* Known starting point: the child has stopped itself. */
  if (seize || attach) (void)waitpid(c, NULL, WUNTRACED);
  if (seize) printf("seize %d\n", ptrace(PTRACE_SEIZE, c, 0, opts) == 0 ? 0 : errno);
  if (attach) printf("attach %d\n", ptrace(PTRACE_ATTACH, c, 0, 0) == 0 ? 0 : errno);
  (void)idx(c);
  int first = 1, conts = 0;
  for (int k = 0; k < 400; k++) {
    int st = 0;
    pid_t p = waitpid(-1, &st, __WALL);
    if (p < 0) { printf("end errno=%d\n", errno); break; }
    int i = idx(p), sig = 0;
    if (WIFEXITED(st)) { printf("p%d exit %d\n", i, WEXITSTATUS(st)); continue; }
    if (WIFSIGNALED(st)) { printf("p%d killed %d\n", i, WTERMSIG(st)); continue; }
    int s = WSTOPSIG(st), ev = st >> 16;
    struct regs r;
    struct iovec v = { &r, sizeof(r) };
    memset(&r, 0, sizeof(r));
    if (s == (SIGTRAP | 0x80)) {
      if (ptrace(PTRACE_GETREGSET, p, (void *)NT_PRSTATUS, &v) != 0) printf("regs errno %d\n", errno);
      if (!g_p[i].insys) {
        printf("p%d enter %lld\n", i, r.x[8]);
      } else {
        long long ret = (long long)r.x[0];
        printf("p%d leave %lld %s\n", i, r.x[8], ret < 0 && ret > -4096 ? strerror((int)-ret) : "ok");
      }
      g_p[i].insys = !g_p[i].insys;
    } else if (ev) {
      unsigned long msg = 0;
      ptrace(PTRACE_GETEVENTMSG, p, 0, &msg);
      printf("p%d event %d sig %d msg %s\n", i, ev, s,
             ev == PTRACE_EVENT_EXEC || ev == 128 ? "-" : (msg > 0 ? "pid" : "0"));
      if (ev >= 1 && ev <= 3) (void)idx((pid_t)msg);
      if (ev == 128 && (s == SIGSTOP) && conts++ == 0) {
        kill(c, SIGCONT); /* leave the initial group stop */
      }
    } else {
      siginfo_t si;
      memset(&si, 0, sizeof(si));
      int gi = ptrace(PTRACE_GETSIGINFO, p, 0, &si);
      printf("p%d signal %d code %d gi %d\n", i, s, si.si_code, gi);
      sig = (s == SIGSTOP || s == SIGTRAP) ? 0 : s;
      if (first && !seize) ptrace(PTRACE_SETOPTIONS, p, 0, opts);
      if (attach && first) kill(c, SIGCONT);
      first = 0;
    }
    if (ptrace(sysmode ? PTRACE_SYSCALL : PTRACE_CONT, p, 0, sig) != 0) printf("resume errno %d\n", errno);
  }
  return 0;
}
