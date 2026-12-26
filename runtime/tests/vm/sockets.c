/*
 * Two processes with every kind of socket. The scenario events.sh saves them while they
 * wait for a line, kills everything and lets them go on. What stays inside the container
 * must work as before; what led out of it must look like a connection that broke.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static struct sockaddr_in in4(int port) {
  struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return a;
}

static int ask(int fd, char *out, size_t cap) {
  struct pollfd p = { fd, POLLIN, 0 };
  if (poll(&p, 1, 3000) != 1) return -ETIMEDOUT;
  ssize_t n = recv(fd, out, cap - 1u, 0);
  out[n > 0 ? n : 0] = '\0';
  return n < 0 ? -errno : (int)n;
}

static int fail(int where) {
  printf("failed at %d: %s\n", where, strerror(errno));
  return where;
}

int main(void) {
  char b[64], line[16];
  int on = 1;
  int sp[2], dg[2], half[2], lone[2];
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGPIPE, SIG_IGN);
  socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sp);
  socketpair(AF_UNIX, SOCK_DGRAM, 0, dg);
  socketpair(AF_UNIX, SOCK_STREAM, 0, half);
  socketpair(AF_UNIX, SOCK_SEQPACKET, 0, lone);
  pid_t kid = fork();
  if (kid == 0) { /* answers what it gets, until nobody is left */
    close(sp[0]); close(dg[0]); close(half[0]); close(lone[0]); close(lone[1]);
    for (;;) {
      struct pollfd p = { sp[1], POLLIN, 0 };
      if (poll(&p, 1, -1) < 0) continue;
      ssize_t n = read(sp[1], b, sizeof(b));
      if (n == 0) _exit(5);
      if (n > 0) for (ssize_t i = 0; i < n; i++) b[i] = (char)(b[i] ^ 0x20);
      if (n > 0) (void)!write(sp[1], b, (size_t)n);
    }
  }
  close(sp[1]);
  (void)!write(dg[1], "first", 5); (void)!write(dg[1], "", 0); (void)!write(dg[1], "second!", 7);
  (void)!write(half[1], "last words", 10); shutdown(half[1], SHUT_WR);
  (void)!write(lone[1], "bye", 3); close(lone[1]);

  int ls = socket(AF_INET, SOCK_STREAM, 0), us = socket(AF_UNIX, SOCK_STREAM, 0), as = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_in a = in4(4321);
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 7) != 0) return fail(2);
  struct sockaddr_un u = { .sun_family = AF_UNIX, .sun_path = "/tmp/listen.sock" };
  unlink(u.sun_path);
  if (bind(us, (struct sockaddr *)&u, sizeof(u)) != 0 || chmod(u.sun_path, 0640) != 0 || listen(us, 5) != 0) return fail(3);
  struct sockaddr_un x = { .sun_family = AF_UNIX, .sun_path = "\0hidden" };
  if (bind(as, (struct sockaddr *)&x, 9) != 0 || listen(as, 5) != 0) return fail(4);
  int ud = socket(AF_INET, SOCK_DGRAM, 0), ud2 = socket(AF_INET, SOCK_DGRAM, 0);
  a = in4(4322);
  if (bind(ud, (struct sockaddr *)&a, sizeof(a)) != 0 || connect(ud2, (struct sockaddr *)&a, sizeof(a)) != 0) return fail(5);
  int c = socket(AF_INET, SOCK_STREAM, 0), uc = socket(AF_UNIX, SOCK_STREAM, 0);
  a = in4(4321);
  setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
  if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0 || connect(uc, (struct sockaddr *)&u, sizeof(u)) != 0) return fail(6);
  int s = accept(ls, NULL, NULL), ep = epoll_create1(0);
  struct epoll_event ev = { EPOLLIN | EPOLLET, { .fd = ls } };
  epoll_ctl(ep, EPOLL_CTL_ADD, ls, &ev);
  ev.data.fd = c;
  epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev);
  printf("ready with sockets\n");
  if (!fgets(line, sizeof(line), stdin)) return fail(7);

  (void)!write(sp[0], "hello", 5);
  int n = ask(sp[0], b, sizeof(b));
  printf("child: %d %s flags %d\n", n, b, (fcntl(sp[0], F_GETFL) & O_NONBLOCK) != 0);
  n = ask(dg[0], b, sizeof(b)); printf("message: %d %s", n, b);
  n = ask(dg[0], b, sizeof(b)); printf(", %d %s", n, b);
  n = ask(dg[0], b, sizeof(b)); printf(", %d %s\n", n, b);
  n = ask(half[0], b, sizeof(b)); printf("half closed: %d %s", n, b);
  n = ask(half[0], b, sizeof(b)); printf(", then %d", n);
  (void)!write(half[0], "back", 4);
  n = ask(half[1], b, sizeof(b)); printf(", back %d %s\n", n, b);
  n = ask(lone[0], b, sizeof(b)); printf("left alone: %d %s", n, b);
  n = ask(lone[0], b, sizeof(b)); printf(", then %d\n", n);
  n = epoll_wait(ep, &ev, 1, 0);
  printf("connection: event %d for it %d", n, ev.data.fd == c);
  n = ask(c, b, sizeof(b)); printf(" read %d", n);
  int len = 0;
  socklen_t ol = sizeof(len);
  getsockopt(c, IPPROTO_TCP, TCP_NODELAY, &len, &ol);
  printf(" write %d option %d; other end %d; by name %d\n", write(c, "x", 1) < 0, len != 0, ask(s, b, sizeof(b)), ask(uc, b, sizeof(b)));
  int c2 = socket(AF_INET, SOCK_STREAM, 0);
  a = in4(4321);
  n = connect(c2, (struct sockaddr *)&a, sizeof(a));
  int e = epoll_wait(ep, &ev, 1, 2000), s2 = accept(ls, NULL, NULL);
  (void)!write(s2, "served", 6);
  int r = ask(c2, b, sizeof(b));
  printf("port: %d event %d on it %d, %d %s\n", n, e, ev.data.fd == ls, r, b);
  int c3 = socket(AF_UNIX, SOCK_STREAM, 0), c4 = socket(AF_UNIX, SOCK_STREAM, 0);
  struct stat st;
  stat(u.sun_path, &st);
  n = connect(c3, (struct sockaddr *)&u, sizeof(u));
  r = connect(c4, (struct sockaddr *)&x, 9);
  printf("names: %d %o %d\n", n, st.st_mode & 0777, r);
  (void)!write(ud2, "datagram", 8);
  n = ask(ud, b, sizeof(b));
  printf("udp: %d %s\n", n, b);
  close(sp[0]);
  int w = 0;
  waitpid(kid, &w, 0);
  printf("child ended: %d\nover\n", WEXITSTATUS(w));
  return 0;
}
