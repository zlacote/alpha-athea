/* inroot <directory> <file>...: make the directory the root and show the first line of each file. */
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv) {
  char line[256];
  if (argc < 3 || chroot(argv[1]) != 0 || chdir("/") != 0) { perror("inroot"); return 1; }
  for (int i = 2; i < argc; i++) {
    FILE *f = fopen(argv[i], "r");
    if (!f) { perror(argv[i]); continue; }
    printf("%s: %s", argv[i], fgets(line, sizeof(line), f) ? line : "(empty)\n");
    fclose(f);
  }
  return 0;
}
