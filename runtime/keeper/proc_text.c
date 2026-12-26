#define _GNU_SOURCE
#include "proc_text.h"

#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#include "ayana/abi.h"

#define ALL_CAPS   ((1ULL << 41) - 1ULL)
#define MAX_ARGS   (1u << 20)

static ssize_t slurp(uint32_t pid, const char *file, char *out, size_t cap) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%u/%s", pid, file);
  int fd = pid ? open(path, O_RDONLY | O_CLOEXEC) : -1;
  if (fd < 0) return -1;
  size_t n = 0u;
  while (n < cap - 1u) {
    ssize_t r = read(fd, out + n, cap - 1u - n);
    if (r <= 0) break;
    n += (size_t)r;
  }
  close(fd);
  out[n] = '\0';
  return (ssize_t)n;
}

/* What the runtime of the process says of it; 0 for a process without the runtime. */
static int read_public(uint32_t rpid, struct ayana_proc_public *pub) {
  struct iovec to = { pub, sizeof(*pub) };
  struct iovec from = { (void *)(uintptr_t)AYANA_PUBLIC_STATE_ADDR_64, sizeof(*pub) };
  /* An odd number is a change under way, another one at the end a change meanwhile. */
  for (int i = 0; rpid && i < 100; i++) {
    uint64_t end = 0ULL;
    struct iovec to_end = { &end, sizeof(end) }, from_end = { from.iov_base, sizeof(end) };
    if (process_vm_readv((pid_t)rpid, &to, 1, &from, 1, 0) != (ssize_t)sizeof(*pub) || pub->seq == 0ULL) break;
    if ((pub->seq & 1ULL) == 0ULL && process_vm_readv((pid_t)rpid, &to_end, 1, &from_end, 1, 0) == (ssize_t)sizeof(end) &&
        end == pub->seq) return 1;
    sched_yield();
  }
  memset(pub, 0, sizeof(*pub));
  return 0;
}

uint64_t proc_text_caps(uint32_t rpid) {
  struct ayana_proc_public pub;
  return read_public(rpid, &pub) ? pub.cap_eff : 0ULL;
}

static void comm_of(uint32_t rpid, char out[32]) {
  ssize_t n = slurp(rpid, "comm", out, 32u);
  while (n > 0 && out[n - 1] == '\n') out[--n] = '\0';
  if (n <= 0) snprintf(out, 32u, "?");
}

static const char *state_text(char st) {
  switch (st) {
    case 'R': return "R (running)";
    case 'S': return "S (sleeping)";
    case 'D': return "D (disk sleep)";
    case 'T': return "T (stopped)";
    case 't': return "t (tracing stop)";
    case 'Z': return "Z (zombie)";
    case 'X': return "X (dead)";
    case 'I': return "I (idle)";
    default:  return "? (unknown)";
  }
}

static void ids(struct cg_buf *b, const struct proc_text_who *w, int gid) {
  cg_printf(b, gid ? "Gid:" : "Uid:");
  for (uint32_t i = 0u; i < 4u; i++) cg_printf(b, "\t%u", w->shown(w->ud, gid, (gid ? w->gids : w->uids)[i]));
  cg_printf(b, "\n");
}

/* Its parent as the reader sees it. Another may have taken it in since it was started: the kernel knows. */
static uint32_t parent_of(const struct proc_text_who *w, unsigned long real) {
  uint32_t v = real ? w->virt(w->ud, (uint32_t)real) : 0u;
  return w->number(w->ud, v ? v : w->ppid);
}

static void write_status(struct cg_buf *b, const struct proc_text_who *w) {
  char raw[8192];
  struct ayana_proc_public pub;
  int own = read_public(w->rpid, &pub);
  if (!own && w->uids[1] == 0u) pub.cap_prm = pub.cap_eff = ALL_CAPS;
  if (!own) pub.cap_bnd = ALL_CAPS;
  if (slurp(w->rpid, "status", raw, sizeof(raw)) <= 0) {
    snprintf(raw, sizeof(raw), "Name:\t?\nState:\nTgid:\nPid:\nPPid:\nTracerPid:\nUid:\nGid:\nGroups:\n"
                               "NoNewPrivs:\nSeccomp:\nSeccomp_filters:\n");
  }
  char *save = NULL;
  for (char *l = strtok_r(raw, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
    size_t k = strcspn(l, ":") + 1u;
#define KEY(name) (k == sizeof(name) - 1u && strncmp(l, name, k) == 0)
#define MASK(name, v) if (KEY(name)) { cg_printf(b, name "\t%016llx\n", (unsigned long long)(v)); continue; }
#define NUMBER(name, v) if (KEY(name)) { cg_printf(b, name "\t%u\n", (v)); continue; }
    if (KEY("State:")) { cg_printf(b, "State:\t%s\n", state_text(w->state)); continue; }
    NUMBER("Tgid:", w->number(w->ud, w->vpid))
    NUMBER("Pid:", w->number(w->ud, w->vpid))
    NUMBER("PPid:", parent_of(w, strtoul(l + 5, NULL, 10)))
    NUMBER("TracerPid:", w->number(w->ud, w->tracer))
    if (KEY("Uid:")) { ids(b, w, 0); continue; }
    if (KEY("Gid:")) { ids(b, w, 1); continue; }
    if (KEY("Groups:")) {
      cg_printf(b, "Groups:\t");
      for (uint32_t i = 0u; i < pub.ngroups && i < sizeof(pub.groups) / sizeof(pub.groups[0]); i++) {
        cg_printf(b, "%u ", w->shown(w->ud, 1, pub.groups[i]));
      }
      static const char *const names[4] = { "\nNStgid:", "\nNSpid:", "\nNSpgid:", "\nNSsid:" };
      const uint32_t of[4] = { w->vpid, w->vpid, w->pgid, w->sid };
      for (int i = 0; i < 4; i++) { cg_printf(b, "%s", names[i]); w->numbers(w->ud, b, of[i]); }
      cg_printf(b, "\n");
      continue;
    }
    if (strncmp(l, "NS", 2u) == 0) continue;
    if (own) {
      MASK("SigBlk:", pub.sig_mask)
      MASK("SigIgn:", pub.sig_ignored)
      MASK("SigCgt:", pub.sig_caught)
    }
    MASK("CapInh:", pub.cap_inh)
    MASK("CapPrm:", pub.cap_prm)
    MASK("CapEff:", pub.cap_eff)
    MASK("CapBnd:", pub.cap_bnd)
    MASK("CapAmb:", pub.cap_amb)
    NUMBER("NoNewPrivs:", pub.no_new_privs)
    NUMBER("Seccomp:", pub.seccomp_mode)
    NUMBER("Seccomp_filters:", pub.seccomp_filters)
    cg_printf(b, "%s\n", l);
#undef NUMBER
#undef MASK
#undef KEY
  }
}

static void write_stat(struct cg_buf *b, const struct proc_text_who *w) {
  char raw[1024], comm[32];
  struct ayana_proc_public pub;
  int own = read_public(w->rpid, &pub);
  comm_of(w->rpid, comm);
  if (slurp(w->rpid, "stat", raw, sizeof(raw)) <= 0) raw[0] = '\0';
  char *at = strrchr(raw, ')'), *save = NULL;
  unsigned long parent = 0ul;
  if (at) (void)sscanf(at + 1, " %*c %lu", &parent);
  cg_printf(b, "%u (%s) %c %u %u %u", w->number(w->ud, w->vpid), comm, w->state ? w->state : '?', parent_of(w, parent),
            w->number(w->ud, w->pgid), w->number(w->ud, w->sid));
  char *t = at ? strtok_r(at + 1, " \n", &save) : NULL;
  for (int f = 3; f <= 52; f++) {
    if (f > 6) {
      long long v = t ? strtoll(t, NULL, 10) : 0;
      if (f == 8 && v > 0) v = (long long)w->number(w->ud, w->virt(w->ud, (uint32_t)v));
      if (f == 22) v = (v > w->start_shift) ? v - w->start_shift : 0;
      if (own && f == 32) v = (long long)(pub.sig_mask & 0x7fffffffULL);
      if (own && f == 33) v = (long long)(pub.sig_ignored & 0x7fffffffULL);
      if (own && f == 34) v = (long long)(pub.sig_caught & 0x7fffffffULL);
      if (f == 25) cg_printf(b, " %s", t ? t : "0"); /* the limit of its memory needs all 64 bits */
      else cg_printf(b, " %lld", v);
    }
    if (t) t = strtok_r(NULL, " \n", &save);
  }
  cg_printf(b, "\n");
}

static void write_limits(struct cg_buf *b, const struct proc_text_who *w) {
  char raw[4096];
  struct ayana_proc_public pub;
  int own = read_public(w->rpid, &pub);
  if (slurp(w->rpid, "limits", raw, sizeof(raw)) <= 0) return;
  char *save = NULL;
  for (char *l = strtok_r(raw, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
    if (own && strncmp(l, "Max open files ", 15u) == 0) {
      cg_printf(b, "%-25s %-20llu %-20llu %-10s\n", "Max open files", (unsigned long long)pub.rlimit_nofile_cur,
                (unsigned long long)pub.rlimit_nofile_max, "files");
    } else {
      cg_printf(b, "%s\n", l);
    }
  }
}

static void write_maps(struct cg_buf *b, const struct proc_text_who *w) {
  char path[64], line[4608];
  snprintf(path, sizeof(path), "/proc/%u/maps", w->rpid);
  FILE *fp = w->rpid ? fopen(path, "re") : NULL;
  if (!fp) return;
  size_t rlen = strlen(w->root);
  while (fgets(line, sizeof(line), fp)) {
    unsigned long long lo = 0, hi = 0;
    if (sscanf(line, "%llx-%llx", &lo, &hi) == 2 && lo < AYANA_WINDOW_END_64 && hi > AYANA_WINDOW_BASE_64) continue;
    char *hit = (rlen > 1u) ? strstr(line, w->root) : NULL;
    if (hit && (hit[rlen] == '/' || hit[rlen] == '\n')) memmove(hit, hit + rlen, strlen(hit + rlen) + 1u);
    cg_printf(b, "%s", line);
  }
  fclose(fp);
}

/* The program may have written over its arguments, so they are read from where they are. The
 * kernel's own answer is the command that started the runtime. */
static void write_cmdline(struct cg_buf *b, const struct proc_text_who *w) {
  struct ayana_proc_public pub;
  if (w->state == 'Z') return;
  if (!read_public(w->rpid, &pub)) {
    char raw[4096];
    ssize_t n = slurp(w->rpid, "cmdline", raw, sizeof(raw));
    if (n > 0) cg_add(b, raw, (size_t)n);
    return;
  }
  size_t len = (pub.arg_end > pub.arg_start) ? (size_t)(pub.arg_end - pub.arg_start) : 0u;
  if (len == 0u || len > MAX_ARGS) return;
  char *buf = (char *)malloc(len);
  if (!buf) return;
  struct iovec to = { buf, len }, from = { (void *)(uintptr_t)pub.arg_start, len };
  ssize_t n = process_vm_readv((pid_t)w->rpid, &to, 1, &from, 1, 0);
  if (n > 0) cg_add(b, buf, (size_t)n);
  free(buf);
}

int proc_text(struct cg_buf *b, const struct proc_text_who *w, const char *file) {
  static const struct { const char *name; void (*write)(struct cg_buf *, const struct proc_text_who *); } g_files[] = {
    { "status", write_status }, { "stat", write_stat }, { "limits", write_limits },
    { "maps", write_maps },     { "cmdline", write_cmdline },
  };
  for (size_t i = 0u; i < sizeof(g_files) / sizeof(g_files[0]); i++) {
    if (strcmp(file, g_files[i].name) != 0) continue;
    g_files[i].write(b, w);
    return 0;
  }
  return -1;
}

void proc_text_times(uint32_t rpid, uint64_t *user, uint64_t *sys) {
  char raw[1024];
  if (slurp(rpid, "stat", raw, sizeof(raw)) <= 0) return;
  char *at = strrchr(raw, ')');
  unsigned long long u = 0, s = 0, cu = 0, cs = 0;
  if (!at || sscanf(at + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %llu %llu", &u, &s, &cu, &cs) != 4) return;
  *user += u + cu;
  *sys += s + cs;
}
