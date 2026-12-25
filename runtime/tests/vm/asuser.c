/* Run a program as an ordinary app user, uid and gid 10000. */
#include <grp.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc < 2 || setgroups(0, NULL) != 0 || setgid(10000) != 0 || setuid(10000) != 0) return 126;
  execv(argv[1], argv + 1);
  return 127;
}
