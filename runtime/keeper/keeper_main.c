/*
 * Standalone CLI entry point for Ayana keeper (Android libayanakeeper.so and
 * Linux host test binary build/bin/ayana-keeper).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include "keeper.h"

int main(int argc, char **argv) {
  struct ayana_keeper_cfg cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.container_id = 1ULL;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--lock") == 0 && i + 1 < argc) {
      cfg.lock_path = argv[++i];
    } else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) {
      cfg.state_path = argv[++i];
    } else if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
      cfg.sock_path = argv[++i];
    } else if (strcmp(argv[i], "--nonblock") == 0) {
      cfg.nonblock_lock = 1;
    } else if (strcmp(argv[i], "--dns-ip") == 0 && i + 1 < argc) {
      cfg.dns_ip = argv[++i];
    } else if (strcmp(argv[i], "--dns-udp") == 0 && i + 1 < argc) {
      cfg.dns_udp_port = (uint16_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--dns-tcp") == 0 && i + 1 < argc) {
      cfg.dns_tcp_port = (uint16_t)atoi(argv[++i]);
    } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
      cfg.root_path = argv[++i];
    } else if (strcmp(argv[i], "--container-id") == 0 && i + 1 < argc) {
      cfg.container_id = strtoull(argv[++i], NULL, 0);
    } else if (strcmp(argv[i], "--max-procs") == 0 && i + 1 < argc) {
      cfg.max_procs = (uint32_t)strtoul(argv[++i], NULL, 0);
    } else if (strcmp(argv[i], "--hide-links") == 0) {
      cfg.hide_links = 1;
    } else if (strcmp(argv[i], "--control") == 0) {
      cfg.control = 1;
    } else if (strcmp(argv[i], "--test-hooks") == 0) {
      cfg.test_hooks = 1;
    } else {
      fprintf(stderr, "usage: ayana-keeper --lock FILE --state FILE --sock PATH [--nonblock] [--dns-ip IP --dns-udp PORT --dns-tcp PORT] [--root DIR] [--container-id N] [--control]\n");
      return 2;
    }
  }
  if (!cfg.lock_path || !cfg.state_path || !cfg.sock_path) {
    fprintf(stderr, "usage: ayana-keeper --lock FILE --state FILE --sock PATH [--nonblock] [--dns-ip IP --dns-udp PORT --dns-tcp PORT] [--root DIR] [--container-id N] [--control]\n");
    return 2;
  }
  /* Every process of the container has a connection or two here. */
  struct rlimit files;
  if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < files.rlim_max) {
    files.rlim_cur = files.rlim_max;
    (void)setrlimit(RLIMIT_NOFILE, &files);
  }
  int rc = ayana_keeper_run(&cfg);
  return (rc == 0) ? 0 : 1;
}
