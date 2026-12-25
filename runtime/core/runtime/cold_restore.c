/*
 * Restore side of a cold snapshot (execution-model section 9). See
 * cold_restore.h. Freestanding: zero external symbols, frames <= 512 B, no
 * recursion; every system call goes through the gate it is given.
 *
 * Order, so that a refusal or failure never leaves a half-restored container:
 * everything is checked first; then the first process opens the shared files
 * and pipes, the tree is forked, and every process but the first lays out its
 * memory and waits. The first one goes last and then lets all of them run.
 */
#include "ayana/cold_restore.h"
#include "ayana/util.h"

#define E_IO    5
#define E_BADF  9
#define E_CHILD 10
#define E_INVAL 22
#define E_AGAIN 11
#define E_INTR  4
#define E_NOMEM 12
#define E_TIMEDOUT 110

#define NR_IOCTL       29
#define NR_DUP3        24
#define NR_FCNTL       25
#define NR_FCHDIR      50
#define NR_OPENAT      56
#define NR_CLOSE       57
#define NR_PIPE2       59
#define NR_LSEEK       62
#define NR_READ        63
#define NR_WRITE       64
#define NR_PREAD64     67
#define NR_READLINKAT  78
#define NR_GETCWD      17
#define NR_FSTAT       80
#define NR_EXIT_GROUP  94
#define NR_WAITID      95
#define NR_FUTEX       98
#define NR_CLOCK_GETTIME 113
#define NR_KILL        129
#define NR_RT_SIGACTION   134
#define NR_RT_SIGPROCMASK 135
#define NR_SETPRIORITY 140
#define NR_SETPGID     154
#define NR_GETPGID     155
#define NR_GETSID      156
#define NR_SETSID      157
#define NR_UMASK       166
#define NR_PRCTL       167
#define NR_GETPID      172
#define NR_MUNMAP      215
#define NR_MREMAP      216
#define NR_MMAP        222
#define NR_MPROTECT    226
#define NR_MADVISE     233
#define NR_WAIT4       260
#define NR_PRLIMIT64   261
#define NR_OPENAT2     437

#define AT_FDCWD_V     -100L
#define O_ACCMODE_V    3u
#define O_CREAT_V      0100u
#define O_EXCL_V       0200u
#define O_NOCTTY_V     0400u
#define O_TRUNC_V      01000u
#define O_NONBLOCK_V   04000u
#define O_NOFOLLOW_V   0100000u
#define O_CLOEXEC_V    02000000u
#define O_PATH_V       010000000u

#define PROT_R 1u
#define PROT_W 2u
#define PROT_X 4u
#define MAP_SHARED_V    0x01L
#define MAP_PRIVATE_V   0x02L
#define MAP_FIXED_V     0x10L
#define MAP_ANON_V      0x20L
#define MAP_GROWSDOWN_V 0x100L
#define MAP_NORESERVE_V 0x4000L

#define SIGKILL_V 9
#define SIGCHLD_V 17
#define SIGSTOP_V 19
#define SIGWINCH_V 28

#define PH_GO       1u
#define WAIT_MAX_MS 30000

struct ayana_cold_share {
  uint32_t phase;
  uint32_t failed;
  uint32_t alive;
  uint32_t grouped;
  uint32_t joined;
  uint32_t ready;
  int32_t  err;           /* what failed first, in whichever process */
  uint32_t pad;
  struct { uint32_t pid; uint32_t stand_in; } p[];
};

static const struct ayana_mount_syscalls g_mnrs = {
    NR_OPENAT, NR_OPENAT2, NR_READLINKAT, NR_GETCWD, NR_CLOSE,
};

#define G(e, nr, a, b, c, d, f, g) \
  (e)->gate((nr), (long)(a), (long)(b), (long)(c), (long)(d), (long)(f), (long)(g))
#define P(x) ((long)(uintptr_t)(x))

static long fail(struct ayana_cold_env *e, long rc) {
  if (e->sys_err == 0) e->sys_err = rc;
  return rc;
}

static void *scratch(struct ayana_cold_env *e, uint64_t len) {
  uint64_t at = (e->scratch_used + 63ULL) & ~63ULL;
  if (len > e->scratch_len || at > e->scratch_len - len) return NULL;
  e->scratch_used = at + len;
  return e->scratch + at;
}

static char *put_s(char *p, const char *s) {
  while (*s) *p++ = *s++;
  *p = '\0';
  return p;
}

static char *put_u(char *p, uint64_t v) {
  char d[24];
  int n = 0;
  do { d[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
  while (n) *p++ = d[--n];
  *p = '\0';
  return p;
}

static long read_whole(struct ayana_cold_env *e, long dfd, const char *path, char *dst, uint64_t cap) {
  long fd = G(e, NR_OPENAT, dfd, P(path), O_CLOEXEC_V | O_NOFOLLOW_V, 0, 0, 0);
  if (fd < 0) return fd;
  uint64_t got = 0ULL;
  long r = 0;
  while (got + 1ULL < cap) {
    r = G(e, NR_READ, fd, P(dst + got), cap - 1ULL - got, 0, 0, 0);
    if (r == -E_INTR) continue;
    if (r <= 0) break;
    got += (uint64_t)r;
  }
  G(e, NR_CLOSE, fd, 0, 0, 0, 0, 0);
  dst[got] = '\0';
  return (r < 0) ? r : (long)got;
}

static long pread_full(struct ayana_cold_env *e, long fd, void *dst, uint64_t len, uint64_t off) {
  uint8_t *d = (uint8_t *)dst;
  while (len > 0ULL) {
    long r = G(e, NR_PREAD64, fd, P(d), len, off, 0, 0);
    if (r == -E_INTR) continue;
    if (r <= 0) return (r < 0) ? r : -E_IO; /* cut short: never half a page */
    d += r;
    off += (uint64_t)r;
    len -= (uint64_t)r;
  }
  return 0;
}

struct file_id { uint64_t dev, ino, size, cs; uint32_t cns; };

static long file_id(struct ayana_cold_env *e, long fd, struct file_id *id) {
  uint64_t st[24]; /* struct stat of the kernel; same places on every 64-bit arch */
  ayana_memset(st, 0, sizeof(st));
  long r = G(e, NR_FSTAT, fd, P(st), 0, 0, 0, 0);
  if (r < 0) return r;
  id->dev = st[0]; id->ino = st[1]; id->size = st[6]; id->cs = st[13]; id->cns = (uint32_t)st[14];
  return 0;
}

/* Open a saved path inside the container and make sure that it is the saved
 * file. The first open cannot touch, block on or truncate anything; the real
 * one goes through that very descriptor, so the file cannot change between. */
static long open_saved(struct ayana_cold_env *e, const uint8_t *path, uint32_t len, uint32_t flags,
                       const struct file_id *want, int strict) {
  struct file_id is;
  if (len >= AYANA_COLD_MAX_PATH) return -E_INVAL;
  ayana_memcpy(e->path, path, len);
  e->path[len] = '\0';
  long p = ayana_mount_open(e->mt, AT_FDCWD_V, e->path, O_PATH_V | O_NOFOLLOW_V | O_CLOEXEC_V, 0ULL,
                            e->msc, e->gate, &g_mnrs);
  if (p < 0) return p;
  long r = file_id(e, p, &is);
  if (r == 0 && !ayana_cold_same_file(want->dev, want->ino, want->size, want->cs, want->cns,
                                      is.dev, is.ino, is.size, is.cs, is.cns, strict)) {
    r = -E_IO;
  }
  if (r < 0 || (flags & O_PATH_V) != 0u) {
    if (r < 0) G(e, NR_CLOSE, p, 0, 0, 0, 0, 0);
    return (r < 0) ? r : p;
  }
  char self[40];
  put_u(put_s(self, "/proc/self/fd/"), (uint64_t)p);
  flags &= ~(O_CREAT_V | O_EXCL_V | O_TRUNC_V | O_NOFOLLOW_V);
  long fd = G(e, NR_OPENAT, AT_FDCWD_V, P(self), flags | O_CLOEXEC_V | O_NOCTTY_V, 0, 0, 0);
  G(e, NR_CLOSE, p, 0, 0, 0, 0, 0);
  return fd;
}

static void vma_id(const struct ayana_cold_vma *v, struct file_id *id) {
  id->dev = v->dev; id->ino = v->ino; id->size = v->size; id->cs = v->ctime_sec; id->cns = v->ctime_nsec;
}

static void fd_id(const struct ayana_cold_fd *f, struct file_id *id) {
  id->dev = f->dev; id->ino = f->ino; id->size = f->size; id->cs = f->ctime_sec; id->cns = f->ctime_nsec;
}

/* A file open for reading is found again at its position whatever was appended;
 * one that is written, and code in memory, must be exactly as it was. */
static int fd_strict(const struct ayana_cold_fd *f) {
  return (f->oflags & O_ACCMODE_V) != 0u && (f->oflags & O_PATH_V) == 0u;
}

/* ---- Checks before anything is touched ------------------------------------ */

static uint32_t files_unchanged(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *pp) {
  uint64_t off = pp->rec_off;
  struct ayana_cold_rec r;
  const uint8_t *pl;
  while (off < pp->rec_end && ayana_cold_next(e->meta, pp->rec_end, &off, &r, &pl) == 1) {
    struct file_id id;
    long fd;
    if (r.type == AYANA_COLD_R_VMA) {
      struct ayana_cold_vma v;
      ayana_memcpy(&v, pl, sizeof(v));
      if (v.kind != AYANA_COLD_VK_FILE) continue;
      vma_id(&v, &id);
      fd = open_saved(e, pl + sizeof(v), v.path_len, O_PATH_V, &id, 1);
    } else if (r.type == AYANA_COLD_R_FD) {
      struct ayana_cold_fd f;
      ayana_memcpy(&f, pl, sizeof(f));
      if (f.kind != AYANA_COLD_FK_FILE) continue;
      fd_id(&f, &id);
      fd = open_saved(e, pl + sizeof(f), f.path_len, O_PATH_V, &id, fd_strict(&f));
    } else {
      continue;
    }
    if (fd < 0) return AYANA_COLD_X_FILE;
    G(e, NR_CLOSE, fd, 0, 0, 0, 0, 0);
  }
  return AYANA_COLD_OK;
}

/* Is the very process of the snapshot still there (number and start time)? */
static int still_alive(struct ayana_cold_env *e, const struct ayana_cold_proc *p) {
  char *b = (char *)e->page;
  put_s(put_u(put_s(e->path, "/proc/"), p->rpid), "/stat");
  long n = read_whole(e, AT_FDCWD_V, e->path, b, e->page_size);
  if (n <= 0) return 0;
  long i = n;
  while (i > 0 && b[i - 1] != ')') i--;
  uint32_t field = 2u;
  uint64_t v = 0ULL;
  for (; i < n; i++) {
    if (b[i] == ' ') {
      if (field == 22u) break;
      field++;
      v = 0ULL;
    } else if (b[i] >= '0' && b[i] <= '9') {
      v = v * 10ULL + (uint64_t)(b[i] - '0');
    }
  }
  return field == 22u && v == p->start_time;
}

static int changed_disk(struct ayana_cold_env *e, uint32_t vpid) {
  char *q = put_s(e->path, ".ayana/snapshots/" AYANA_COLD_CHANGED_PREFIX);
  q = put_u(q, e->gen);
  *q++ = '_';
  put_u(q, vpid);
  long fd = G(e, NR_OPENAT, e->root_fd, P(e->path), O_PATH_V | O_NOFOLLOW_V | O_CLOEXEC_V, 0, 0, 0);
  if (fd == -2L /* ENOENT */) return 0;
  if (fd >= 0) G(e, NR_CLOSE, fd, 0, 0, 0, 0, 0);
  return 1; /* also when it cannot be told */
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

/* Find the kernel's own mappings, which move instead of being mapped again. */
static uint32_t find_special(struct ayana_cold_env *e, uint64_t *vdso_hash) {
  uint64_t cap = 1024ULL * 1024ULL;
  uint64_t mark = e->scratch_used;
  char *b = (char *)scratch(e, cap);
  if (!b) return AYANA_COLD_REF_LIMITS;
  long n = read_whole(e, AT_FDCWD_V, "/proc/self/maps", b, cap);
  e->scratch_used = mark;
  if (n <= 0) return AYANA_COLD_REF_SYSTEM;
  *vdso_hash = 0ULL;
  e->special_n = 0u;
  for (char *l = b; *l;) {
    char *end = l;
    while (*end && *end != '\n') end++;
    char *name = l;
    while (name < end && *name != '[') name++;
    int code = ayana_strncmp(name, "[vdso]", 6u) == 0;
    if (code || ayana_strncmp(name, "[vvar", 5u) == 0) {
      uint64_t lo = 0ULL, hi = 0ULL;
      char *c = l;
      for (; hex_val(*c) >= 0; c++) lo = lo * 16ULL + (uint64_t)hex_val(*c);
      for (c++; hex_val(*c) >= 0; c++) hi = hi * 16ULL + (uint64_t)hex_val(*c);
      if (hi <= lo || e->special_n >= 4u) return AYANA_COLD_REF_KERNEL;
      e->special[e->special_n].start = lo;
      e->special[e->special_n++].len = hi - lo;
      if (code) *vdso_hash = ayana_cold_hash((const void *)(uintptr_t)lo, hi - lo);
    }
    l = (*end) ? end + 1 : end;
  }
  return AYANA_COLD_REF_NONE;
}

static uint32_t parse_u32(const char *s) {
  uint64_t v = 0ULL;
  while (*s >= '0' && *s <= '9' && v < 0x100000000ULL) v = v * 10ULL + (uint64_t)(*s++ - '0');
  return (v < 0x100000000ULL && (*s == '\0' || *s == '\n')) ? (uint32_t)v : 0u;
}

static uint32_t load_meta(struct ayana_cold_env *e, uint64_t *rec_count) {
  struct ayana_snap_header h;
  struct ayana_cold_trailer t;
  char num[24];
  if (!e->enabled) return AYANA_COLD_REF_DISABLED;
  long n = read_whole(e, e->root_fd, ".ayana/snapshots/" AYANA_COLD_CURRENT_NAME, num, sizeof(num));
  uint32_t cur = (n > 0) ? parse_u32(num) : 0u;
  e->gen = e->want_gen ? e->want_gen : cur;
  if (e->gen == 0u) return AYANA_COLD_REF_MISSING;
  put_s(put_u(put_s(e->path, ".ayana/snapshots/snap_"), e->gen), ".aysn");
  long fd = G(e, NR_OPENAT, e->root_fd, P(e->path), O_NOFOLLOW_V | O_CLOEXEC_V, 0, 0, 0);
  if (fd < 0) return AYANA_COLD_REF_MISSING;
  e->snap_fd = (int32_t)fd;
  struct file_id id;
  if (pread_full(e, fd, &h, sizeof(h), 0ULL) != 0 || ayana_snap_validate_header(&h) != 0 ||
      h.generation != e->gen || file_id(e, fd, &id) != 0) {
    return AYANA_COLD_REF_CORRUPT;
  }
  uint32_t why = ayana_cold_header_refusal(&h);
  if (why != AYANA_COLD_REF_NONE) return why;
  if (e->gen != cur) return AYANA_COLD_REF_OLD;
  if (h.page_size != e->page_size) return AYANA_COLD_REF_KERNEL;
  if (id.size < sizeof(t) || pread_full(e, fd, &t, sizeof(t), id.size - sizeof(t)) != 0 ||
      ayana_cold_check_trailer(&t, id.size) != 0) {
    return AYANA_COLD_REF_CORRUPT;
  }
  e->meta = (uint8_t *)scratch(e, t.meta_len);
  if (!e->meta) return AYANA_COLD_REF_LIMITS;
  e->meta_len = t.meta_len;
  if (pread_full(e, fd, e->meta, t.meta_len, t.meta_off) != 0 ||
      ayana_cold_hash(e->meta, t.meta_len) != t.meta_hash ||
      ayana_cold_validate(e->meta, t.meta_len, t.rec_count, e->page_size, t.meta_off) != 0) {
    return AYANA_COLD_REF_CORRUPT;
  }
  /* The window itself is refused by the format; its owner is not. */
  if (e->image_end < AYANA_WINDOW_END_64 ||
      ayana_cold_maps_into(e->meta, t.meta_len, AYANA_WINDOW_BASE_64, e->image_end)) {
    return AYANA_COLD_REF_CORRUPT;
  }
  *rec_count = t.rec_count;
  return AYANA_COLD_REF_NONE;
}

static uint32_t same_system(struct ayana_cold_env *e, const struct ayana_cold_container *c) {
  char id[48];
  uint64_t vh = 0ULL;
#if defined(__aarch64__)
  if (c->arch != AYANA_COLD_ARCH_AARCH64) return AYANA_COLD_REF_ARCH;
#else
  if (c->arch != AYANA_COLD_ARCH_X86_64) return AYANA_COLD_REF_ARCH;
#endif
  long n = read_whole(e, AT_FDCWD_V, "/proc/sys/kernel/random/boot_id", id, sizeof(id));
  if (n <= 0 || c->boot_id[0] == '\0') return AYANA_COLD_REF_REBOOT;
  if (id[n - 1] == '\n') id[n - 1] = '\0';
  if (ayana_strcmp(id, c->boot_id) != 0) return AYANA_COLD_REF_REBOOT;
  uint32_t r = find_special(e, &vh);
  if (r != AYANA_COLD_REF_NONE) return r;
  if (c->vdso_hash != vh) return AYANA_COLD_REF_KERNEL;
  if (e->text_end <= e->text_start || c->runtime_hash == 0ULL ||
      ayana_cold_hash((const void *)(uintptr_t)e->text_start, e->text_end - e->text_start) !=
          c->runtime_hash) {
    return AYANA_COLD_REF_RUNTIME;
  }
  return e->keys_off ? AYANA_COLD_REF_NONE : AYANA_COLD_REF_PAC;
}

/* Any of the caller's three descriptors that is a terminal. */
static int32_t find_tty(struct ayana_cold_env *e) {
  for (int32_t fd = 0; fd < 3; fd++) {
    if (G(e, NR_IOCTL, fd, 0x5401, P(e->page), 0, 0, 0) == 0) return fd;
  }
  return -1;
}

uint32_t ayana_cold_open(struct ayana_cold_env *e) {
  uint64_t recs = 0ULL;
  e->snap_fd = -1;
  e->tty_fd = -1;
  e->scratch_used = 0ULL;
  e->path = (char *)scratch(e, AYANA_COLD_MAX_PATH);
  e->text = (char *)scratch(e, AYANA_COLD_MAX_PATH);
  e->msc = (struct ayana_mount_scratch *)scratch(e, sizeof(*e->msc));
  e->page = (uint8_t *)scratch(e, e->page_size);
  if (!e->path || !e->text || !e->msc || !e->page) return AYANA_COLD_REF_LIMITS;
  uint32_t r = load_meta(e, &recs);
  if (r != AYANA_COLD_REF_NONE) return r;
  const struct ayana_cold_container *c =
      (const struct ayana_cold_container *)(const void *)(e->meta + sizeof(struct ayana_cold_rec));
  r = same_system(e, c);
  if (r != AYANA_COLD_REF_NONE) return r;
  uint32_t cap = c->proc_count ? c->proc_count : 1u;
  struct ayana_cold_plan_proc *arr =
      (struct ayana_cold_plan_proc *)scratch(e, (uint64_t)cap * sizeof(*arr));
  if (!arr) return AYANA_COLD_REF_LIMITS;
  if (ayana_cold_plan_init(&e->plan, arr, cap, e->meta, e->meta_len, e->root_vpid) != 0) {
    return AYANA_COLD_REF_CORRUPT;
  }
  for (uint32_t i = 0u; i < e->plan.count; i++) {
    const struct ayana_cold_proc *p = arr[i].p;
    if (arr[i].reason != AYANA_COLD_OK) continue;
    if (still_alive(e, p)) ayana_cold_plan_deny(&e->plan, i, AYANA_COLD_X_ALIVE);
    else if ((p->flags & AYANA_COLD_PF_ZOMBIE) != 0u) continue;
    else if (changed_disk(e, p->vpid)) ayana_cold_plan_deny(&e->plan, i, AYANA_COLD_X_DISK);
    else if (files_unchanged(e, &arr[i]) != AYANA_COLD_OK) ayana_cold_plan_deny(&e->plan, i, AYANA_COLD_X_FILE);
  }
  r = ayana_cold_plan_finish(&e->plan, e->meta);
  if (r != AYANA_COLD_REF_NONE) return r;
  e->tty_fd = find_tty(e);
  if (e->plan.needs_tty && e->tty_fd < 0) return AYANA_COLD_REF_TTY;
  return AYANA_COLD_REF_NONE;
}

static void say(struct ayana_cold_env *e, char *end) {
  G(e, NR_WRITE, 2, P(e->text), end - e->text, 0, 0, 0);
}

static const uint8_t *find_rec(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *pp,
                               uint32_t type, uint32_t sub, uint64_t *len) {
  uint64_t off = pp->rec_off;
  struct ayana_cold_rec rec;
  const uint8_t *pl;
  while (off < pp->rec_end && ayana_cold_next(e->meta, pp->rec_end, &off, &rec, &pl) == 1) {
    if (rec.type == type && (sub == 0u || rec.sub == sub)) { *len = rec.len; return pl; }
  }
  *len = 0ULL;
  return NULL;
}

void ayana_cold_report(struct ayana_cold_env *e, uint32_t refusal) {
  if (!e->text) return;
  if (refusal != AYANA_COLD_REF_NONE) {
    if (refusal == AYANA_COLD_REF_MISSING || refusal == AYANA_COLD_REF_DISABLED) return;
    char *p = put_s(put_s(e->text, "ayana: the session is not restored: "), ayana_cold_refusal_str(refusal));
    if (refusal == AYANA_COLD_REF_ROOT && e->plan.root != AYANA_COLD_NOBODY) {
      p = put_s(put_s(p, ", "), ayana_cold_reason_str(e->plan.procs[e->plan.root].reason));
    }
    if (refusal == AYANA_COLD_REF_SYSTEM && e->sys_err < 0) {
      p = put_u(put_s(p, ", error "), (uint64_t)-e->sys_err);
    }
    say(e, put_s(p, "\n"));
    return;
  }
  for (uint32_t i = 0u; i < e->plan.count; i++) {
    const struct ayana_cold_plan_proc *pp = &e->plan.procs[i];
    if (pp->action != AYANA_COLD_A_END || pp->reason == AYANA_COLD_X_CALLER) continue;
    char *p = put_s(e->text, "ayana: ");
    ayana_cold_proc_name(e->meta, pp->rec_end, pp->rec_off, pp->p, p, 256u);
    while (*p) p++;
    p = put_s(put_u(put_s(p, " ("), pp->p->vpid), ") is not resumed: ");
    say(e, put_s(put_s(p, ayana_cold_reason_str(pp->reason)), "\n"));
  }
}

/* ---- Waiting for each other ------------------------------------------------ */

static void wake(struct ayana_cold_env *e, uint32_t *w) {
  G(e, NR_FUTEX, P(w), 1 /* WAKE */, 0x7fffffff, 0, 0, 0);
}

static void bump(struct ayana_cold_env *e, uint32_t *w) {
  __atomic_fetch_add(w, 1u, __ATOMIC_ACQ_REL);
  wake(e, w);
}

static void give_up(struct ayana_cold_env *e, long err) {
  int32_t none = 0;
  (void)__atomic_compare_exchange_n(&e->share->err, &none, (int32_t)err, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  __atomic_store_n(&e->share->failed, 1u, __ATOMIC_RELEASE);
}

static uint64_t now_ms(struct ayana_cold_env *e) {
  int64_t ts[2] = { 0, 0 };
  G(e, NR_CLOCK_GETTIME, 1, P(ts), 0, 0, 0, 0);
  return (uint64_t)ts[0] * 1000ULL + (uint64_t)ts[1] / 1000000ULL;
}

/* Has a child ended that is to be resumed? Those that are not have ended or
 * are about to, and stay visible for their parent. */
static __attribute__((noinline)) int lost_child(struct ayana_cold_env *e) {
  for (uint32_t i = 0u; i < e->plan.count; i++) {
    const struct ayana_cold_plan_proc *c = &e->plan.procs[i];
    uint32_t pid = e->share->p[i].pid;
    if (c->parent != e->self || c->action != AYANA_COLD_A_RESUME || i == e->self || pid == 0u) continue;
    uint32_t si[32];
    ayana_memset(si, 0, sizeof(si));
    long r = G(e, NR_WAITID, 1 /* P_PID */, pid, P(si), 4 | 1 | 0x01000000, 0, 0);
    if (r == 0 && si[4] != 0u) return 1;
  }
  return 0;
}

/* Until *w reaches want. A child that dies meanwhile is a failure: any child,
 * or with all == 0 one that is to be resumed. */
static long await(struct ayana_cold_env *e, uint32_t *w, uint32_t want, int all) {
  uint64_t end = now_ms(e) + WAIT_MAX_MS;
  for (;;) {
    uint32_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
    if (v >= want) return 0;
    if (__atomic_load_n(&e->share->failed, __ATOMIC_ACQUIRE) != 0u) return -E_IO;
    if (!all) {
      if (lost_child(e)) return -E_CHILD;
    } else {
      uint32_t si[32];
      ayana_memset(si, 0, sizeof(si));
      long r = G(e, NR_WAITID, 0, 0, P(si), 4 | 1 | 0x01000000 /* WEXITED|WNOHANG|WNOWAIT */, 0, 0);
      /* It may have ended because the count was reached in the meantime. */
      if (r == 0 && si[4] != 0u) return (__atomic_load_n(w, __ATOMIC_ACQUIRE) >= want) ? 0 : -E_CHILD;
    }
    if (now_ms(e) > end) return -E_TIMEDOUT;
    int64_t ts[2] = { 0, 20000000 };
    G(e, NR_FUTEX, P(w), 0 /* WAIT */, v, P(ts), 0, 0);
  }
}

/* ---- Descriptors, opened once for the whole tree --------------------------- */

static long place(struct ayana_cold_env *e, long fd, uint32_t want) {
  if (fd < 0) return fd;
  if ((uint32_t)fd == want) return 0;
  long r = G(e, NR_DUP3, fd, want, O_CLOEXEC_V, 0, 0, 0);
  G(e, NR_CLOSE, fd, 0, 0, 0, 0, 0);
  return (r < 0) ? r : 0;
}

static uint32_t pipe_slot(struct ayana_cold_env *e, uint64_t ino, struct ayana_cold_pipe *out) {
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *pl;
  uint32_t k = 0u;
  while (ayana_cold_next(e->meta, e->meta_len, &off, &r, &pl) == 1) {
    if (r.type != AYANA_COLD_R_PIPE) continue;
    ayana_memcpy(out, pl, sizeof(*out));
    if (out->ino == ino) return e->fd_base + e->plan.max_ofd + 3u + 2u * k;
    k++;
  }
  return 0u;
}

static uint32_t count_pipes(struct ayana_cold_env *e) {
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *pl;
  uint32_t k = 0u;
  while (ayana_cold_next(e->meta, e->meta_len, &off, &r, &pl) == 1) k += (r.type == AYANA_COLD_R_PIPE);
  return k;
}

static int fd_open(struct ayana_cold_env *e, uint32_t fd) {
  return G(e, NR_FCNTL, fd, 1 /* F_GETFD */, 0, 0, 0, 0) >= 0;
}

/* The pipe with its unread data, both ends parked at `at` and `at` + 1. */
static long make_pipe(struct ayana_cold_env *e, uint32_t at, const struct ayana_cold_pipe *pp) {
  int32_t two[2] = { -1, -1 };
  long r = G(e, NR_PIPE2, P(two), O_CLOEXEC_V | O_NONBLOCK_V, 0, 0, 0, 0);
  if (r < 0) return r;
  r = place(e, two[0], at);
  long r2 = place(e, two[1], at + 1u);
  if (r < 0 || r2 < 0) return (r < 0) ? r : r2;
  r = G(e, NR_FCNTL, at + 1u, 1031 /* F_SETPIPE_SZ */, pp->capacity, 0, 0, 0);
  if (r < 0) return r;
  if (pp->data_len == 0u) return 0;
  uint64_t mark = e->scratch_used;
  uint8_t *d = (uint8_t *)scratch(e, pp->data_len);
  if (!d) return -E_NOMEM;
  r = pread_full(e, e->snap_fd, d, pp->data_len, pp->file_off);
  if (r == 0 && ayana_cold_hash(d, pp->data_len) != pp->hash64) r = -E_IO;
  uint32_t done = 0u;
  while (r == 0 && done < pp->data_len) {
    long w = G(e, NR_WRITE, at + 1u, P(d + done), pp->data_len - done, 0, 0, 0);
    if (w <= 0) r = (w < 0) ? w : -E_IO;
    else done += (uint32_t)w;
  }
  e->scratch_used = mark;
  return r;
}

static long reopen(struct ayana_cold_env *e, uint32_t from, uint32_t flags, uint32_t to) {
  char self[40];
  put_u(put_s(self, "/proc/self/fd/"), from);
  flags &= ~(O_CREAT_V | O_EXCL_V | O_TRUNC_V | O_NOFOLLOW_V);
  return place(e, G(e, NR_OPENAT, AT_FDCWD_V, P(self), flags | O_CLOEXEC_V | O_NOCTTY_V, 0, 0, 0), to);
}

static long open_one(struct ayana_cold_env *e, const struct ayana_cold_fd *f, const uint8_t *path) {
  uint32_t at = e->fd_base + f->ofd;
  long r;
  if (fd_open(e, at)) return 0; /* shared with a descriptor seen before */
  if (f->kind == AYANA_COLD_FK_FILE) {
    struct file_id id;
    fd_id(f, &id);
    r = place(e, open_saved(e, path, f->path_len, f->oflags, &id, fd_strict(f)), at);
    if (r < 0 || (f->oflags & O_PATH_V) != 0u || f->pos == 0ULL) return r;
    r = G(e, NR_LSEEK, at, f->pos, 0, 0, 0, 0);
    return (r < 0) ? r : 0;
  }
  if (f->kind == AYANA_COLD_FK_DEVICE) {
    ayana_memcpy(e->path, path, f->path_len);
    e->path[f->path_len] = '\0';
    if (!ayana_cold_plain_device(e->path)) return -E_INVAL;
    return place(e, G(e, NR_OPENAT, AT_FDCWD_V, P(e->path),
                      (f->oflags & ~(O_CREAT_V | O_EXCL_V | O_TRUNC_V)) | O_CLOEXEC_V | O_NOCTTY_V, 0, 0, 0), at);
  }
  if (f->kind == AYANA_COLD_FK_TTY) {
    r = reopen(e, (uint32_t)e->tty_fd, f->oflags, at);
    if (r == 0) return 0;
    r = G(e, NR_DUP3, e->tty_fd, at, O_CLOEXEC_V, 0, 0, 0); /* no right to open it by name */
    return (r < 0) ? r : 0;
  }
  struct ayana_cold_pipe pp;
  uint32_t ps = pipe_slot(e, f->ino, &pp);
  if (ps == 0u) return -E_IO;
  if (!fd_open(e, ps)) {
    r = make_pipe(e, ps, &pp);
    if (r < 0) return r;
  }
  return reopen(e, (f->kind == AYANA_COLD_FK_PIPE_R) ? ps : ps + 1u, f->oflags, at);
}

static long open_all(struct ayana_cold_env *e) {
  uint32_t pipes = count_pipes(e);
  uint64_t base = (uint64_t)((e->plan.max_fd < 15u) ? 15u : e->plan.max_fd) + 1ULL;
  uint64_t top = base + (uint64_t)e->plan.max_ofd + 3ULL + 2ULL * (uint64_t)pipes;
  if (top >= e->reserved_floor) return -24L; /* EMFILE */
  /* Whatever was inherited up there would be taken for an opened one. */
  for (uint64_t i = base; i < top; i++) {
    if ((int64_t)i != e->snap_fd) G(e, NR_CLOSE, i, 0, 0, 0, 0, 0);
  }
  e->fd_base = (uint32_t)base;
  e->fd_top = (uint32_t)top;
  uint32_t keep = e->fd_base + e->plan.max_ofd + 1u;
  long r = place(e, e->snap_fd, keep);
  if (r < 0) return r;
  e->snap_fd = (int32_t)keep;
  if (e->tty_fd >= 0) {
    r = G(e, NR_DUP3, e->tty_fd, keep + 1u, O_CLOEXEC_V, 0, 0, 0);
    if (r < 0) return r;
    e->tty_fd = (int32_t)(keep + 1u);
  }
  for (uint32_t i = 0u; i < e->plan.count; i++) {
    const struct ayana_cold_plan_proc *pp = &e->plan.procs[i];
    if (pp->action != AYANA_COLD_A_RESUME) continue;
    uint64_t off = pp->rec_off;
    struct ayana_cold_rec rec;
    const uint8_t *pl;
    while (off < pp->rec_end && ayana_cold_next(e->meta, pp->rec_end, &off, &rec, &pl) == 1) {
      if (rec.type != AYANA_COLD_R_FD) continue;
      struct ayana_cold_fd f;
      ayana_memcpy(&f, pl, sizeof(f));
      r = open_one(e, &f, pl + sizeof(f));
      if (r < 0) return r;
    }
  }
  return 0;
}

/* Give this process its own numbers and drop everything else below the
 * runtime's reserved range. */
static long take_fds(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *pp) {
  uint64_t off = pp->rec_off;
  struct ayana_cold_rec rec;
  const uint8_t *pl;
  uint32_t next = 0u;
  while (off < pp->rec_end && ayana_cold_next(e->meta, pp->rec_end, &off, &rec, &pl) == 1) {
    if (rec.type != AYANA_COLD_R_FD) continue;
    struct ayana_cold_fd f;
    ayana_memcpy(&f, pl, sizeof(f));
    for (; next < (uint32_t)f.fd; next++) G(e, NR_CLOSE, next, 0, 0, 0, 0, 0);
    next = (uint32_t)f.fd + 1u;
    long r = G(e, NR_DUP3, e->fd_base + f.ofd, f.fd, f.cloexec ? O_CLOEXEC_V : 0u, 0, 0, 0);
    if (r < 0) return r;
  }
  for (; next < e->fd_base; next++) G(e, NR_CLOSE, next, 0, 0, 0, 0, 0);
  return 0;
}

static void drop_parked_fds(struct ayana_cold_env *e) {
  for (uint32_t i = e->fd_base; i < e->fd_top; i++) G(e, NR_CLOSE, i, 0, 0, 0, 0, 0);
}

/* ---- Memory ---------------------------------------------------------------- */

/* Everything outside the window goes, except what the kernel gave us once. */
static long clear_space(struct ayana_cold_env *e) {
  uint64_t tmp = (uint64_t)(uintptr_t)e->scratch + e->scratch_len;
  for (uint32_t i = 0u; i < e->special_n; i++) {
    tmp -= e->special[i].len;
    long r = G(e, NR_MREMAP, e->special[i].start, e->special[i].len, e->special[i].len, 3, tmp, 0);
    if (r < 0) return r;
    e->special[i].tmp = tmp;
  }
  long r = G(e, NR_MUNMAP, 0, AYANA_WINDOW_BASE_64, 0, 0, 0, 0);
  if (r < 0) return r;
  static const uint8_t bits[] = { 52u, 48u, 47u, 42u, 39u };
  uint64_t lo = e->image_end;
  r = -E_INVAL;
  for (uint32_t i = 0u; i < sizeof(bits) && r < 0; i++) {
    r = G(e, NR_MUNMAP, lo, (1ULL << bits[i]) - lo, 0, 0, 0, 0);
  }
  return r;
}

static long map_one(struct ayana_cold_env *e, const struct ayana_cold_vma *v, const uint8_t *path,
                    uint32_t *special_at) {
  uint64_t len = v->end - v->start;
  long want = (long)v->start, r;
  if (v->kind == AYANA_COLD_VK_VDSO) {
    uint32_t k = (*special_at)++;
    if (k >= e->special_n || e->special[k].len != len) return -E_INVAL;
    r = G(e, NR_MREMAP, e->special[k].tmp, len, len, 3, v->start, 0);
    return (r == want) ? 0 : (r < 0 ? r : -E_IO);
  }
  long flags = MAP_FIXED_V | ((v->flags & AYANA_COLD_VF_NORESERVE) ? MAP_NORESERVE_V : 0);
  if (v->kind == AYANA_COLD_VK_ANON) {
    flags |= MAP_PRIVATE_V | MAP_ANON_V | ((v->flags & AYANA_COLD_VF_GROWSDOWN) ? MAP_GROWSDOWN_V : 0);
    r = G(e, NR_MMAP, want, len, v->prot, flags, -1, 0);
    return (r == want) ? 0 : (r < 0 ? r : -E_IO);
  }
  struct file_id id;
  vma_id(v, &id);
  long fd = open_saved(e, path, v->path_len, 0u, &id, 1);
  if (fd < 0) return fd;
  flags |= (v->flags & AYANA_COLD_VF_SHARED) ? MAP_SHARED_V : MAP_PRIVATE_V;
  r = G(e, NR_MMAP, want, len, v->prot, flags, fd, v->offset);
  G(e, NR_CLOSE, fd, 0, 0, 0, 0, 0);
  return (r == want) ? 0 : (r < 0 ? r : -E_IO);
}

static long each_vma(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *pp, uint64_t *off,
                     struct ayana_cold_vma *v, const uint8_t **path) {
  struct ayana_cold_rec rec;
  const uint8_t *pl;
  while (*off < pp->rec_end && ayana_cold_next(e->meta, pp->rec_end, off, &rec, &pl) == 1) {
    if (rec.type != AYANA_COLD_R_VMA) continue;
    ayana_memcpy(v, pl, sizeof(*v));
    if (path) *path = pl + sizeof(*v);
    return 1;
  }
  return 0;
}

static long load_page(struct ayana_cold_env *e, const struct ayana_cold_page *pg) {
  uint8_t *dst = (uint8_t *)(uintptr_t)pg->vaddr;
  if (pg->kind == AYANA_PAGE_RAW) {
    long r = pread_full(e, e->snap_fd, dst, e->page_size, pg->file_off);
    if (r < 0) return r;
  } else {
    long r = pread_full(e, e->snap_fd, e->page, pg->stored_len, pg->file_off);
    if (r < 0) return r;
    if (ayana_snap_rle_decompress(e->page, pg->stored_len, dst, e->page_size) != e->page_size) return -E_IO;
  }
  return (ayana_snap_page_hash64(dst, e->page_size) == pg->hash64) ? 0 : -E_IO;
}

static long advise(struct ayana_cold_env *e, const struct ayana_cold_vma *v) {
  static const struct { uint32_t flag; uint8_t advice; uint8_t must; } a[] = {
    { AYANA_COLD_VF_DONTFORK, 10u, 1u }, { AYANA_COLD_VF_WIPEFORK, 18u, 1u },
    { AYANA_COLD_VF_DONTDUMP, 16u, 0u }, { AYANA_COLD_VF_HUGEPAGE, 14u, 0u },
    { AYANA_COLD_VF_NOHUGEPAGE, 15u, 0u },
  };
  for (uint32_t i = 0u; i < sizeof(a) / sizeof(a[0]); i++) {
    if ((v->flags & a[i].flag) == 0u) continue;
    long r = G(e, NR_MADVISE, v->start, v->end - v->start, a[i].advice, 0, 0, 0);
    if (r < 0 && a[i].must) return r;
  }
  return 0;
}

/* Pages of a mapping that may not be written now: open it, fill, close it. */
static long fill_vma(struct ayana_cold_env *e, const struct ayana_cold_vma *v, const uint8_t *pages,
                     uint64_t n, uint64_t *at) {
  const uint32_t rw = PROT_R | PROT_W;
  int opened = 0;
  while (*at < n) {
    struct ayana_cold_page pg;
    ayana_memcpy(&pg, pages + *at * sizeof(pg), sizeof(pg));
    if (pg.vaddr >= v->end) break;
    if (!opened && (v->prot & rw) != rw) {
      long r = G(e, NR_MPROTECT, v->start, v->end - v->start, rw, 0, 0, 0);
      if (r < 0) return r;
      opened = 1;
    }
    long r = load_page(e, &pg);
    if (r < 0) return r;
    (*at)++;
  }
  if (opened) {
    if ((v->prot & PROT_X) != 0u) e->hooks->sync_code(v->start, v->end - v->start);
    long r = G(e, NR_MPROTECT, v->start, v->end - v->start, v->prot, 0, 0, 0);
    if (r < 0) return r;
  } else if ((v->prot & PROT_X) != 0u && v->kind == AYANA_COLD_VK_ANON && (v->prot & rw) == rw) {
    e->hooks->sync_code(v->start, v->end - v->start);
  }
  return advise(e, v);
}

static __attribute__((noinline))
long build_memory(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *pp) {
  struct ayana_cold_vma v;
  const uint8_t *path = NULL;
  uint64_t off = pp->rec_off, plen = 0ULL, at = 0ULL;
  uint32_t special_at = 0u;
  long r = clear_space(e);
  if (r < 0) return r;
  while (each_vma(e, pp, &off, &v, &path) == 1) {
    r = map_one(e, &v, path, &special_at);
    if (r < 0) return r;
  }
  if (special_at != e->special_n) return -E_INVAL;
  const uint8_t *pages = find_rec(e, pp, AYANA_COLD_R_PAGES, 0u, &plen);
  off = pp->rec_off;
  while (each_vma(e, pp, &off, &v, NULL) == 1) {
    if (v.kind == AYANA_COLD_VK_VDSO) continue;
    r = fill_vma(e, &v, pages, plen / sizeof(struct ayana_cold_page), &at);
    if (r < 0) return r;
  }
  return 0;
}

/* ---- One process ------------------------------------------------------------ */

static __attribute__((noinline))
long set_attributes(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *pp) {
  const struct ayana_cold_proc *p = pp->p;
  uint64_t n = 0ULL;
  const uint8_t *cwd = find_rec(e, pp, AYANA_COLD_R_STR, AYANA_COLD_S_CWD, &n);
  if (!cwd || n >= AYANA_COLD_MAX_PATH) return -E_INVAL;
  ayana_memcpy(e->path, cwd, n);
  e->path[n] = '\0';
  long d = ayana_mount_open(e->mt, AT_FDCWD_V, e->path, O_PATH_V | O_NOFOLLOW_V | O_CLOEXEC_V, 0ULL,
                            e->msc, e->gate, &g_mnrs);
  if (d < 0) return d;
  long r = G(e, NR_FCHDIR, d, 0, 0, 0, 0, 0);
  G(e, NR_CLOSE, d, 0, 0, 0, 0, 0);
  if (r < 0) return r;
  e->old_umask = (uint32_t)G(e, NR_UMASK, p->umask, 0, 0, 0, 0, 0);
  for (uint32_t i = 0u; i < AYANA_COLD_NLIMITS; i++) {
    uint64_t rl[2] = { p->rlim_cur[i], p->rlim_max[i] };
    if (i == 7u) continue; /* open files: the runtime keeps its own room */
    r = G(e, NR_PRLIMIT64, 0, i, P(rl), 0, 0, 0);
    if (r < 0) return r;
  }
  if (p->nice > 0) G(e, NR_SETPRIORITY, 0, 0, p->nice, 0, 0, 0);
  G(e, NR_PRCTL, 15 /* PR_SET_NAME */, P(p->comm), 0, 0, 0, 0);
  return 0;
}

static __attribute__((noinline))
long build_process(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *pp) {
  uint64_t l1, l2, l3, l4, l5;
  const uint8_t *cr = find_rec(e, pp, AYANA_COLD_R_CRED, 0u, &l1);
  const uint8_t *sg = find_rec(e, pp, AYANA_COLD_R_SIG, 0u, &l2);
  const uint8_t *th = find_rec(e, pp, AYANA_COLD_R_THREAD, 0u, &l3);
  const uint8_t *ex = find_rec(e, pp, AYANA_COLD_R_STR, AYANA_COLD_S_EXE, &l4);
  const uint8_t *ch = find_rec(e, pp, AYANA_COLD_R_STR, AYANA_COLD_S_CHROOT, &l5);
  if (!cr || !sg || !th || !ex || !ch) return -E_IO;
  long r = set_attributes(e, pp);
  if (r == 0) r = e->hooks->apply(e, pp->p, (const struct ayana_cold_cred *)(const void *)cr,
                                  (const struct ayana_cold_sig *)(const void *)sg,
                                  (const struct ayana_cold_thread *)(const void *)th,
                                  (const char *)ex, (uint32_t)l4, (const char *)ch, (uint32_t)l5);
  if (r == 0) r = build_memory(e, pp);
  if (r == 0) r = take_fds(e, pp);
  if (r == 0) r = e->hooks->attach_state(e);
  return r;
}

static uint32_t index_of_rpid(const struct ayana_cold_plan *pl, uint32_t rpid) {
  for (uint32_t i = 0u; i < pl->count; i++) {
    if (pl->procs[i].p->rpid == rpid && pl->procs[i].action != AYANA_COLD_A_SKIP) return i;
  }
  return AYANA_COLD_NOBODY;
}

/* Real number of the group a process belonged to; 0: the one we started in. */
static uint32_t group_now(struct ayana_cold_env *e, uint32_t kpgid) {
  uint32_t k = index_of_rpid(&e->plan, kpgid);
  if (k != AYANA_COLD_NOBODY) return e->share->p[k].pid;
  for (uint32_t i = 0u; i < e->plan.count; i++) {
    if (e->plan.procs[i].make_group && e->plan.procs[i].p->kpgid == kpgid) return e->share->p[i].stand_in;
  }
  return 0u;
}

/* The terminal's foreground group and settings, by its session's leader. */
static __attribute__((noinline))
void restore_tty(struct ayana_cold_env *e, const struct ayana_cold_proc *root) {
  if (e->tty_fd < 0) return;
  uint32_t fg = root->ktpgid ? group_now(e, root->ktpgid) : 0u;
  if (fg != 0u) G(e, NR_IOCTL, e->tty_fd, 0x5410 /* TIOCSPGRP */, P(&fg), 0, 0, 0);
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *pl;
  while (ayana_cold_next(e->meta, e->meta_len, &off, &r, &pl) == 1) {
    if (r.type != AYANA_COLD_R_TTY) continue;
    struct ayana_cold_tty t;
    ayana_memcpy(&t, pl, sizeof(t));
    if (t.root_vpid == root->vpid && t.termios_len != 0u) {
      G(e, NR_IOCTL, e->tty_fd, 0x5402 /* TCSETS */, P(t.termios), 0, 0, 0);
    }
  }
}

static __attribute__((noreturn)) void end_now(struct ayana_cold_env *e, int32_t status) {
  uint32_t sig = (uint32_t)status & 0x7fu;
  if (sig != 0u) {
    uint64_t dfl[4] = { 0ULL, 0ULL, 0ULL, 0ULL }, bit = 1ULL << (sig - 1u);
    long me = G(e, NR_GETPID, 0, 0, 0, 0, 0, 0);
    G(e, NR_RT_SIGACTION, sig, P(dfl), 0, 8, 0, 0);
    G(e, NR_RT_SIGPROCMASK, 1 /* UNBLOCK */, P(&bit), 0, 8, 0, 0);
    G(e, NR_KILL, me, sig, 0, 0, 0, 0);
    G(e, NR_KILL, me, SIGKILL_V, 0, 0, 0, 0);
  }
  for (;;) G(e, NR_EXIT_GROUP, ((uint32_t)status >> 8) & 0xffu, 0, 0, 0, 0, 0);
}

/* Fork everything below this process; returns in every process once, with
 * e->self set. Children that were there before their parent made a session of
 * its own are forked before it does so again. */
static __attribute__((noinline)) long fork_tree(struct ayana_cold_env *e) {
  for (;;) {
    struct ayana_cold_plan_proc *me = &e->plan.procs[e->self];
    uint32_t born = AYANA_COLD_NOBODY;
    for (uint32_t early = 2u; early-- > 0u && born == AYANA_COLD_NOBODY;) {
      if (early == 0u && me->new_session) {
        long s = G(e, NR_SETSID, 0, 0, 0, 0, 0, 0);
        if (s < 0) return s;
      }
      for (uint32_t i = 0u; i < e->plan.count; i++) {
        const struct ayana_cold_plan_proc *c = &e->plan.procs[i];
        if (c->parent != e->self || c->action == AYANA_COLD_A_SKIP || c->early != early || i == e->self) continue;
        long pid = e->hooks->fork(e, SIGCHLD_V);
        if (pid < 0) return pid;
        if (pid == 0) { born = i; break; }
      }
    }
    if (born == AYANA_COLD_NOBODY) return 0;
    e->self = born;
  }
}

static __attribute__((noinline)) long join_groups(struct ayana_cold_env *e, uint32_t total) {
  const struct ayana_cold_plan_proc *me = &e->plan.procs[e->self];
  struct ayana_cold_share *sh = e->share;
  int is_root = (e->self == e->plan.root);
  long stand_in = 0, r = 0;
  if (me->p->kpgid == me->p->rpid && G(e, NR_GETPGID, 0, 0, 0, 0, 0, 0) != sh->p[e->self].pid) {
    r = G(e, NR_SETPGID, 0, 0, 0, 0, 0, 0);
  }
  if (r == 0 && me->make_group) {
    /* The leader of this group is gone; somebody must hold its number while
     * the members gather. Not a child that wait() would ever show. */
    stand_in = G(e, 220 /* clone */, 0, 0, 0, 0, 0, 0);
    if (stand_in == 0) for (;;) {
      int64_t ts[2] = { 1, 0 };
      if (__atomic_load_n(&sh->failed, __ATOMIC_ACQUIRE) != 0u) end_now(e, 0);
      G(e, NR_FUTEX, P(&sh->failed), 0, 0, P(ts), 0, 0);
    }
    if (stand_in > 0) r = G(e, NR_SETPGID, stand_in, stand_in, 0, 0, 0, 0);
    else r = stand_in;
    sh->p[e->self].stand_in = (uint32_t)stand_in;
  }
  if (r < 0) return r;
  bump(e, &sh->grouped);
  r = await(e, &sh->grouped, total, 1);
  if (r < 0) return r;
  uint32_t g = group_now(e, me->p->kpgid);
  if (g != 0u && g != sh->p[e->self].pid && G(e, NR_GETPGID, 0, 0, 0, 0, 0, 0) != g) {
    r = G(e, NR_SETPGID, 0, g, 0, 0, 0, 0);
    if (r < 0) return r;
  }
  if (is_root) restore_tty(e, me->p);
  bump(e, &sh->joined);
  r = await(e, &sh->joined, total, 1);
  if (stand_in > 0) {
    int32_t st = 0;
    G(e, NR_KILL, stand_in, SIGKILL_V, 0, 0, 0, 0);
    while (G(e, NR_WAIT4, stand_in, P(&st), 0x40000000 /* __WALL */, 0, 0, 0) == -E_INTR) {}
  }
  return r;
}

/* Those that do not come back end here, and their parents see it before they
 * go on. */
static __attribute__((noinline)) void end_or_wait(struct ayana_cold_env *e) {
  const struct ayana_cold_plan_proc *me = &e->plan.procs[e->self];
  if (me->action == AYANA_COLD_A_ZOMBIE) end_now(e, me->p->exit_status > 0 ? me->p->exit_status : 0);
  if (me->action == AYANA_COLD_A_END) {
    end_now(e, (me->p->flags & AYANA_COLD_PF_CALLER) ? 0 : SIGKILL_V);
  }
  for (uint32_t i = 0u; i < e->plan.count; i++) {
    const struct ayana_cold_plan_proc *c = &e->plan.procs[i];
    if (c->parent != e->self || (c->action != AYANA_COLD_A_ZOMBIE && c->action != AYANA_COLD_A_END)) continue;
    uint32_t si[32];
    while (G(e, NR_WAITID, 1 /* P_PID */, e->share->p[i].pid, P(si), 4 | 0x01000000, 0, 0) == -E_INTR) {}
  }
}

static __attribute__((noinline)) void start(struct ayana_cold_env *e, const struct ayana_cold_plan_proc *me) {
  const struct ayana_cold_proc *p = me->p;
  uint64_t gpr[AYANA_COLD_GPR_COUNT], tls = 0ULL, n = 0ULL;
  struct ayana_cold_thread th;
  long self = G(e, NR_GETPID, 0, 0, 0, 0, 0, 0);
  ayana_memcpy(gpr, find_rec(e, me, AYANA_COLD_R_REGSET, AYANA_COLD_NT_PRSTATUS, &n), sizeof(gpr));
  ayana_memcpy(&tls, find_rec(e, me, AYANA_COLD_R_REGSET, AYANA_COLD_NT_ARM_TLS, &n), sizeof(tls));
  ayana_memcpy(&th, find_rec(e, me, AYANA_COLD_R_THREAD, 0u, &n), sizeof(th));
  drop_parked_fds(e);
  /* Signals are blocked until the registers are loaded, so these wait. */
  if ((p->flags & AYANA_COLD_PF_SIGCHLD) != 0u) G(e, NR_KILL, self, SIGCHLD_V, 0, 0, 0, 0);
  if ((p->flags & AYANA_COLD_PF_CTTY) != 0u && p->ktpgid != 0u && p->kpgid == p->ktpgid) {
    G(e, NR_KILL, self, SIGWINCH_V, 0, 0, 0, 0); /* a new terminal: draw again */
  }
  if ((p->flags & AYANA_COLD_PF_STOPPED) != 0u) G(e, NR_KILL, self, SIGSTOP_V, 0, 0, 0, 0);
  e->hooks->enter(e, gpr, find_rec(e, me, AYANA_COLD_R_REGSET, AYANA_COLD_NT_PRFPREG, &n), tls, th.sig_mask);
}

static __attribute__((noinline)) long go_on(struct ayana_cold_env *e, uint32_t total) {
  struct ayana_cold_share *sh = e->share;
  struct ayana_cold_plan_proc *me = &e->plan.procs[e->self];
  int is_root = (e->self == e->plan.root);
  sh->p[e->self].pid = (uint32_t)G(e, NR_GETPID, 0, 0, 0, 0, 0, 0);
  long r = e->hooks->enlist(e, me->p);
  if (r < 0) return r;
  bump(e, &sh->alive);
  r = await(e, &sh->alive, total, 1);
  if (r == 0) r = join_groups(e, total);
  if (r < 0) return r;
  end_or_wait(e);
  if (is_root) {
    r = await(e, &sh->ready, e->plan.resumed - 1u, 0);
    if (r == 0) r = build_process(e, me);
    if (r < 0) return r;
    __atomic_store_n(&sh->phase, PH_GO, __ATOMIC_RELEASE);
    wake(e, &sh->phase);
  } else {
    r = build_process(e, me);
    if (r < 0) return r;
    bump(e, &sh->ready);
    r = await(e, &sh->phase, PH_GO, 0);
    if (r < 0) return r;
  }
  start(e, me);
  return -E_IO;
}

long ayana_cold_run(struct ayana_cold_env *e) {
  uint64_t need = sizeof(struct ayana_cold_share) + (uint64_t)e->plan.count * 8ULL;
  uint64_t ps = e->page_size, all = (need + ps - 1ULL) & ~(ps - 1ULL);
  uint64_t none = ~0ULL;
  G(e, NR_RT_SIGPROCMASK, 0 /* BLOCK */, P(&none), 0, 8, 0, 0);
  uint8_t *raw = (uint8_t *)scratch(e, all + ps);
  if (!raw) return fail(e, -E_NOMEM);
  uint64_t at = ((uint64_t)(uintptr_t)raw + ps - 1ULL) & ~(ps - 1ULL);
  long r = G(e, NR_MMAP, at, all, PROT_R | PROT_W, MAP_SHARED_V | MAP_ANON_V | MAP_FIXED_V, -1, 0);
  if (r != (long)at) return fail(e, r < 0 ? r : -E_IO);
  e->share = (struct ayana_cold_share *)(uintptr_t)at;
  r = open_all(e);
  if (r < 0) return fail(e, r);

  uint32_t total = 0u;
  for (uint32_t i = 0u; i < e->plan.count; i++) total += (e->plan.procs[i].action != AYANA_COLD_A_SKIP);
  /* The first process keeps the session the terminal gave it, if it has one. */
  struct ayana_cold_plan_proc *root = &e->plan.procs[e->plan.root];
  long me = G(e, NR_GETPID, 0, 0, 0, 0, 0, 0);
  root->new_session = 0u;
  if (root->p->ksid == root->p->rpid && G(e, NR_GETSID, 0, 0, 0, 0, 0, 0) != me &&
      G(e, NR_GETPGID, 0, 0, 0, 0, 0, 0) != me) {
    root->new_session = 1u;
  }
  e->self = e->plan.root;
  r = fork_tree(e);
  if (r == 0) r = go_on(e, total);
  /* Only failures come here. */
  give_up(e, r);
  if (e->self != e->plan.root) end_now(e, SIGKILL_V);
  fail(e, __atomic_load_n(&e->share->err, __ATOMIC_ACQUIRE));
  for (uint32_t i = 0u; i < e->plan.count; i++) {
    if (i != e->plan.root && e->share->p[i].pid > 1u) G(e, NR_KILL, e->share->p[i].pid, SIGKILL_V, 0, 0, 0, 0);
  }
  for (uint32_t i = 0u; i < 1000u; i++) {
    int32_t st = 0;
    long w = G(e, NR_WAIT4, -1, P(&st), 0x40000001 /* __WALL|WNOHANG */, 0, 0, 0);
    if (w == -E_CHILD) break;
    if (w == 0) {
      int64_t ts[2] = { 0, 10000000 };
      G(e, NR_FUTEX, P(&e->share->phase), 0, __atomic_load_n(&e->share->phase, __ATOMIC_ACQUIRE), P(ts), 0, 0);
    }
  }
  return r;
}
