/*
 * Content of a snapshot: record parsing, validation, the decision which
 * processes come back, and what may be saved for a stopped thread
 * (execution-model section 9).
 *
 * Pure logic without system calls: used by the keeper when it writes, by the
 * runtime when it restores, and by the host tests. Zero external symbols,
 * stack frames <= 512 B, no recursion.
 */
#include "ayana/cold.h"
#include "ayana/shared_state.h"
#include "ayana/util.h"
#include "ayana/errno.h"

const char *ayana_cold_reason_str(uint32_t reason) {
  switch (reason) {
    case AYANA_COLD_OK:            return "ok";
    case AYANA_COLD_X_DISABLED:    return "snapshots are off for this container";
    case AYANA_COLD_X_CALLER:      return "it asked for the snapshot";
    case AYANA_COLD_X_RUNNING:     return "it could not be stopped";
    case AYANA_COLD_X_RUNTIME:     return "its runtime state is not readable";
    case AYANA_COLD_X_THREADS:     return "it has too many threads, or they come and go too fast";
    case AYANA_COLD_X_IN_RUNTIME:  return "it was in the middle of a system call";
    case AYANA_COLD_X_REGS:        return "its registers are not readable";
    case AYANA_COLD_X_PAC:         return "pointer authentication is on";
    case AYANA_COLD_X_SVE:         return "it has live SVE registers";
    case AYANA_COLD_X_SIGNAL:      return "a signal was on its way";
    case AYANA_COLD_X_TRACED:      return "it was being debugged";
    case AYANA_COLD_X_VFORK:       return "it was inside vfork";
    case AYANA_COLD_X_SECCOMP:     return "it has its own seccomp filter";
    case AYANA_COLD_X_FEATURE:     return "it uses a timer or kernel state that cannot be saved";
    case AYANA_COLD_X_VMA_SHARED:  return "it maps shared writable memory";
    case AYANA_COLD_X_VMA_DELETED: return "it maps a deleted or replaced file";
    case AYANA_COLD_X_VMA_FOREIGN: return "it maps something outside the container";
    case AYANA_COLD_X_VMA_FLAGS:   return "it has locked or special memory";
    case AYANA_COLD_X_MAPS:        return "its memory map is not readable";
    case AYANA_COLD_X_PAGES:       return "its memory is not readable";
    case AYANA_COLD_X_FD_SOCKET:   return "it holds a socket that cannot be made again";
    case AYANA_COLD_X_FD_ANON:     return "it holds a special descriptor that cannot be made again";
    case AYANA_COLD_X_FD_DELETED:  return "it holds a deleted file";
    case AYANA_COLD_X_FD_FOREIGN:  return "it holds a file outside the container";
    case AYANA_COLD_X_FD_PIPE:     return "it holds a pipe to the outside";
    case AYANA_COLD_X_FD_SHARING:  return "its shared file positions cannot be told apart";
    case AYANA_COLD_X_FD_LOCK:     return "it holds a file lock";
    case AYANA_COLD_X_FD_DEVICE:   return "it holds a device";
    case AYANA_COLD_X_FD_TTY:      return "it holds another terminal";
    case AYANA_COLD_X_FD_READ:     return "its descriptors are not readable";
    case AYANA_COLD_X_CWD:         return "its directory is gone or outside the container";
    case AYANA_COLD_X_SESSION:     return "its session or process group cannot be rebuilt";
    case AYANA_COLD_X_TOO_BIG:     return "it is too large";
    case AYANA_COLD_X_FD_WATCH:    return "it waits for events of a file it has closed";
    case AYANA_COLD_X_FS:          return "its limits or umask are not readable";
    case AYANA_COLD_X_DISK:        return "it changed files after the snapshot";
    case AYANA_COLD_X_FILE:        return "a file it uses has changed";
    case AYANA_COLD_X_PARENT:      return "its parent does not come back";
    case AYANA_COLD_X_ALIVE:       return "it is still running";
    case AYANA_COLD_X_LIMITS:      return "it needs more descriptors than allowed here";
    default:                       return "unknown reason";
  }
}

const char *ayana_cold_refusal_str(uint32_t refusal) {
  switch (refusal) {
    case AYANA_COLD_REF_NONE:         return "ok";
    case AYANA_COLD_REF_INCONSISTENT: return "not every process could be stopped for the snapshot";
    case AYANA_COLD_REF_CORRUPT:      return "the snapshot file is damaged";
    case AYANA_COLD_REF_ARCH:         return "the snapshot is from another architecture";
    case AYANA_COLD_REF_REBOOT:       return "the phone was restarted since the snapshot";
    case AYANA_COLD_REF_KERNEL:       return "the system was updated since the snapshot";
    case AYANA_COLD_REF_NO_ROOT:      return "the requested process is not in the snapshot";
    case AYANA_COLD_REF_ROOT:         return "the first process cannot be resumed";
    case AYANA_COLD_REF_TTY:          return "the snapshot needs a terminal";
    case AYANA_COLD_REF_MISSING:      return "there is no snapshot";
    case AYANA_COLD_REF_SYSTEM:       return "a system call failed";
    case AYANA_COLD_REF_RUNTIME:      return "the app was updated since the snapshot";
    case AYANA_COLD_REF_OLD:          return "a newer snapshot was taken after it";
    case AYANA_COLD_REF_DISABLED:     return "snapshots are off for this container";
    case AYANA_COLD_REF_LIMITS:       return "it needs more descriptors or memory than allowed here";
    case AYANA_COLD_REF_BUSY:         return "a session with the same process numbers is running";
    case AYANA_COLD_REF_PAC:          return "pointer authentication cannot be switched off here";
    default:                          return "unknown reason";
  }
}

uint32_t ayana_cold_header_refusal(const struct ayana_snap_header *h) {
  if (!h || h->magic != AYANA_SNAP_MAGIC) return AYANA_COLD_REF_CORRUPT;
  if (h->version != AYANA_SNAP_VERSION) return AYANA_COLD_REF_RUNTIME;
  if (ayana_snap_validate_header(h) != 0) return AYANA_COLD_REF_CORRUPT;
  if ((h->flags & AYANA_SNAP_F_CONSISTENT) == 0u) return AYANA_COLD_REF_INCONSISTENT;
  return AYANA_COLD_REF_NONE;
}

int ayana_cold_plain_device(const char *path) {
  static const char *const ok[] = {
    "/dev/null", "/dev/zero", "/dev/full", "/dev/random", "/dev/urandom", "/dev/tty",
  };
  for (uint32_t i = 0u; i < sizeof(ok) / sizeof(ok[0]); i++) {
    if (ayana_strcmp(path, ok[i]) == 0) return 1;
  }
  return 0;
}

int ayana_cold_check_trailer(const struct ayana_cold_trailer *t, uint64_t file_size) {
  if (!t) return -E_INVAL;
  if (t->magic != AYANA_COLD_TRAILER_MAGIC) return -E_IO;
  if (file_size < sizeof(struct ayana_snap_header) + sizeof(*t)) return -E_IO;
  uint64_t body_end = file_size - sizeof(*t);
  if (t->meta_len == 0ULL || t->meta_len > AYANA_COLD_MAX_META || (t->meta_len & 7ULL) != 0ULL) {
    return -E_IO;
  }
  if (t->meta_off < sizeof(struct ayana_snap_header) || t->meta_off > body_end) return -E_IO;
  if (t->meta_len != body_end - t->meta_off) return -E_IO;
  return 0;
}

uint64_t ayana_cold_hash(const void *data, uint64_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint64_t h = 0xcbf29ce484222325ULL ^ len;
  uint64_t i = 0ULL;
  for (; i + 8ULL <= len; i += 8ULL) {
    uint64_t w;
    ayana_memcpy(&w, p + i, 8u);
    h = (h ^ w) * 0x9e3779b97f4a7c15ULL;
    h ^= h >> 32;
  }
  for (; i < len; i++) h = (h ^ (uint64_t)p[i]) * 0x100000001b3ULL;
  h ^= h >> 29;
  return h;
}

int ayana_cold_next(const uint8_t *meta, uint64_t len, uint64_t *off,
                    struct ayana_cold_rec *rec, const uint8_t **payload) {
  uint64_t o = *off;
  if (o == len) return 0;
  if (o > len || len - o < sizeof(*rec)) return -E_IO;
  ayana_memcpy(rec, meta + o, sizeof(*rec));
  uint64_t room = len - o - sizeof(*rec);
  if (rec->len > room) return -E_IO;
  uint64_t padded = (rec->len + 7ULL) & ~7ULL;
  if (padded > room) return -E_IO;
  *payload = meta + o + sizeof(*rec);
  *off = o + sizeof(*rec) + padded;
  return 1;
}

static int range_ok(uint64_t start, uint64_t end) {
  if (end <= start || end > AYANA_COLD_VA_LIMIT) return 0;
  return ayana_snap_is_excluded_vma(start, end, AYANA_WINDOW_BASE_64, AYANA_WINDOW_SIZE_64) ? 0 : 1;
}

/* Absolute, no "..", no empty component, no NUL, and nothing in the runtime's
 * hidden directory except what is behind hard links, a tmpfs and /dev/shm. */
static int path_ok(const uint8_t *p, uint32_t len) {
  if (len == 0u || len >= AYANA_COLD_MAX_PATH || p[0] != '/') return 0;
  uint32_t i = 0u;
  int first = 1;
  while (i < len) {
    uint32_t s = ++i; /* past the slash */
    while (i < len && p[i] != '/') {
      if (p[i] == 0u) return 0;
      i++;
    }
    uint32_t n = i - s;
    if (n == 0u && len != 1u) return 0;
    if (n == 2u && p[s] == '.' && p[s + 1u] == '.') return 0;
    if (first && n == 6u && ayana_strncmp((const char *)p + s, ".ayana", 6u) == 0 &&
        (len < 12u || ayana_strncmp((const char *)p, "/.ayana/hl/", 11u) != 0) &&
        (len < 15u || ayana_strncmp((const char *)p, "/.ayana/tmpfs/", 14u) != 0) &&
        (len < 13u || ayana_strncmp((const char *)p, "/.ayana/shm/", 12u) != 0)) {
      return 0;
    }
    first = 0;
  }
  return 1;
}

static int str_terminated(const char *s, uint32_t cap) {
  return ayana_strnlen(s, cap) < cap;
}

/* Everything the check of one process needs to remember between records. */
struct proc_check {
  const struct ayana_cold_proc *p;
  uint64_t vma_first;   /* offset of its first VMA record */
  uint64_t last_end;
  uint32_t vmas;
  uint32_t fds;
  int32_t  last_fd;
  uint32_t threads;
  uint32_t seen;        /* bit per single record type */
  uint32_t regsets;     /* of the last thread */
  uint32_t last_tid;
  uint32_t arch;
  uint64_t pages;
};

#define SEEN_CRED  1u
#define SEEN_SIG   2u
#define SEEN_PAGES 4u
#define SEEN_CWD   8u
#define SEEN_EXE   16u
#define SEEN_CHROOT 32u

static int proc_head_ok(const struct ayana_cold_proc *p, uint32_t ps) {
  if (p->vpid == 0u || p->rpid == 0u) return 0;
  if (!str_terminated(p->comm, sizeof(p->comm)) ||
      !str_terminated(p->nodename, sizeof(p->nodename)) ||
      !str_terminated(p->domainname, sizeof(p->domainname))) {
    return 0;
  }
  if (p->reason != AYANA_COLD_OK || (p->flags & AYANA_COLD_PF_ZOMBIE) != 0u) return 1;
  if (p->thread_count == 0u || p->thread_count > AYANA_COLD_MAX_THREADS) return 0;
  if (p->brk_cur < p->brk_base || p->brk_mapped_end < p->brk_base ||
      (p->brk_base & (ps - 1u)) != 0u || (p->brk_mapped_end & (ps - 1u)) != 0u) {
    return 0;
  }
  uint64_t top = (p->brk_cur > p->brk_mapped_end) ? p->brk_cur : p->brk_mapped_end;
  return (top == p->brk_base) ? range_ok(p->brk_base, p->brk_base + 1ULL)
                              : range_ok(p->brk_base, top);
}

static int proc_tail_ok(const struct proc_check *c) {
  const struct ayana_cold_proc *p = c->p;
  if (!p) return 1;
  if (p->reason != AYANA_COLD_OK || (p->flags & AYANA_COLD_PF_ZOMBIE) != 0u) return 1;
  const uint32_t all = SEEN_CRED | SEEN_SIG | SEEN_PAGES | SEEN_CWD | SEEN_EXE | SEEN_CHROOT;
  return c->seen == all && c->regsets == 7u && c->threads == p->thread_count &&
         c->vmas == p->vma_count && c->fds == p->fd_count && c->pages == p->page_count;
}

static int take_vma(struct proc_check *c, const struct ayana_cold_rec *r,
                    const uint8_t *pl, uint32_t ps, uint64_t rec_off) {
  struct ayana_cold_vma v;
  if (r->len < sizeof(v)) return -E_IO;
  ayana_memcpy(&v, pl, sizeof(v));
  if (r->len != sizeof(v) + (uint64_t)v.path_len) return -E_IO;
  if (((v.start | v.end | v.offset) & ((uint64_t)ps - 1ULL)) != 0ULL) return -E_IO;
  if (!range_ok(v.start, v.end) || v.start < c->last_end) return -E_IO;
  if ((v.prot & ~(7u | AYANA_COLD_PROT_BTI)) != 0u) return -E_IO;
  if (v.kind == AYANA_COLD_VK_FILE) {
    if (!path_ok(pl + sizeof(v), v.path_len)) return -E_IO;
  } else if ((v.kind != AYANA_COLD_VK_ANON && v.kind != AYANA_COLD_VK_VDSO) || v.path_len != 0u) {
    return -E_IO;
  }
  if (c->vmas == 0u) c->vma_first = rec_off;
  c->last_end = v.end;
  c->vmas++;
  return 0;
}

static int take_fd(struct proc_check *c, const struct ayana_cold_rec *r, const uint8_t *pl) {
  struct ayana_cold_fd f;
  if (r->len < sizeof(f)) return -E_IO;
  ayana_memcpy(&f, pl, sizeof(f));
  if (r->len != sizeof(f) + (uint64_t)f.path_len) return -E_IO;
  if (f.fd <= c->last_fd || f.ofd == 0u) return -E_IO; /* ascending, so unique */
  if (f.kind == 0u || f.kind > AYANA_COLD_FK_LAST) return -E_IO;
  if (f.kind == AYANA_COLD_FK_FILE || f.kind == AYANA_COLD_FK_DEVICE) {
    if (!path_ok(pl + sizeof(f), f.path_len)) return -E_IO;
  } else if (f.kind == AYANA_COLD_FK_EPOLL) {
    if ((f.path_len % sizeof(struct ayana_cold_watch)) != 0u) return -E_IO;
  } else if (f.kind == AYANA_COLD_FK_INOTIFY) {
    struct ayana_cold_note n;
    int32_t last = 0;
    for (uint32_t at = 0u; at < f.path_len; at += (uint32_t)sizeof(n) + n.path_len) {
      if (f.path_len - at < sizeof(n)) return -E_IO;
      ayana_memcpy(&n, pl + sizeof(f) + at, sizeof(n));
      if (n.wd <= last || n.wd > AYANA_COLD_NOTE_LAST_WD || n.path_len > f.path_len - at - sizeof(n)) return -E_IO;
      if (n.path_len != 0u && !path_ok(pl + sizeof(f) + at + sizeof(n), n.path_len)) return -E_IO;
      last = n.wd;
    }
  } else if (f.path_len != ((f.kind == AYANA_COLD_FK_TIMERFD) ? sizeof(struct ayana_cold_timer) : 0u)) {
    return -E_IO;
  }
  c->last_fd = f.fd;
  c->fds++;
  return 0;
}

static int take_lock(const struct proc_check *c, const struct ayana_cold_rec *r, const uint8_t *pl) {
  struct ayana_cold_lock l;
  if (r->len != sizeof(l)) return -E_IO;
  ayana_memcpy(&l, pl, sizeof(l));
  if (l.fd < 0 || l.fd > c->last_fd || l.kind == 0u || l.kind > AYANA_COLD_LK_FLOCK) return -E_IO;
  return ((l.start | l.len) >> 63) ? -E_IO : 0;
}

/* Pages ascend like the VMA records do, so one walk over both is enough. */
static int take_pages(struct proc_check *c, const struct ayana_cold_rec *r, const uint8_t *pl,
                      const uint8_t *meta, uint64_t len, uint32_t ps, uint64_t data_end) {
  if ((r->len % sizeof(struct ayana_cold_page)) != 0ULL) return -E_IO;
  uint64_t n = r->len / sizeof(struct ayana_cold_page);
  uint64_t voff = c->vma_first;
  struct ayana_cold_vma v;
  uint32_t left = c->vmas;
  uint64_t prev = 0ULL;
  uint32_t prev_back = 0u;
  v.start = 0ULL; v.end = 0ULL; v.kind = 0u; v.offset = 0ULL; v.prot = 0u;
  for (uint64_t i = 0ULL; i < n; i++) {
    struct ayana_cold_page pg;
    ayana_memcpy(&pg, pl + i * sizeof(pg), sizeof(pg));
    if ((pg.vaddr & ((uint64_t)ps - 1ULL)) != 0ULL || (i != 0ULL && pg.vaddr <= prev)) return -E_IO;
    const int follows = i != 0ULL && pg.vaddr == prev + ps;
    if (pg.back != 0u && (!follows || pg.back > prev_back + 1u || (pg.back + 1ULL) * ps > AYANA_SNAP_WINDOW)) return -E_IO;
    prev = pg.vaddr;
    prev_back = pg.back;
    while (pg.vaddr >= v.end) {
      struct ayana_cold_rec vr;
      const uint8_t *vp;
      if (left == 0u || ayana_cold_next(meta, len, &voff, &vr, &vp) != 1 ||
          vr.type != AYANA_COLD_R_VMA) {
        return -E_IO;
      }
      ayana_memcpy(&v, vp, sizeof(v));
      left--;
    }
    if (pg.vaddr - pg.back * (uint64_t)ps < v.start || pg.vaddr < v.start || v.kind == AYANA_COLD_VK_VDSO) return -E_IO;
    if (pg.kind == AYANA_PAGE_RAW) {
      if (pg.stored_len != ps) return -E_IO;
    } else if (pg.kind != AYANA_PAGE_PACKED || pg.stored_len == 0u || pg.stored_len >= ps) {
      return -E_IO;
    }
    if (pg.file_off < sizeof(struct ayana_snap_header) || pg.file_off > data_end ||
        (uint64_t)pg.stored_len > data_end - pg.file_off) {
      return -E_IO;
    }
  }
  c->pages += n;
  return 0;
}

static int take_single(struct proc_check *c, uint32_t bit, uint64_t have, uint64_t want) {
  if ((c->seen & bit) != 0u || have != want) return -E_IO;
  c->seen |= bit;
  return 0;
}

static int take_regset(struct proc_check *c, const struct ayana_cold_rec *r, const uint8_t *pl) {
  if (c->threads == 0u) return -E_IO;
  if (r->sub == AYANA_COLD_NT_PRSTATUS) {
    uint64_t sp_pc[2];
    if (r->len != AYANA_COLD_GPR_COUNT * 8u || (c->regsets & 1u) != 0u) return -E_IO;
    ayana_memcpy(sp_pc, pl + 31u * 8u, sizeof(sp_pc));
    if (!range_ok(sp_pc[0] - 16ULL, sp_pc[0]) || !range_ok(sp_pc[1], sp_pc[1] + 4ULL) ||
        (c->arch == AYANA_COLD_ARCH_AARCH64 && (sp_pc[1] & 3ULL) != 0ULL)) {
      return -E_IO;
    }
    c->regsets |= 1u;
  } else if (r->sub == AYANA_COLD_NT_PRFPREG) {
    if (r->len != AYANA_COLD_FPSIMD_LEN || (c->regsets & 2u) != 0u) return -E_IO;
    c->regsets |= 2u;
  } else if (r->sub == AYANA_COLD_NT_ARM_TLS) {
    if (r->len != 8u || (c->regsets & 4u) != 0u) return -E_IO;
    c->regsets |= 4u;
  } else {
    return -E_IO; /* never drop registers silently */
  }
  return 0;
}

static int take_thread(struct proc_check *c, const struct ayana_cold_rec *r, const uint8_t *pl) {
  struct ayana_cold_thread th;
  if (r->len != sizeof(th)) return -E_IO;
  ayana_memcpy(&th, pl, sizeof(th));
  if (th.state < AYANA_COLD_T_USER || th.state > AYANA_COLD_T_DONE) return -E_IO;
  if (th.alt_size != 0ULL &&
      (th.alt_sp + th.alt_size < th.alt_sp || !range_ok(th.alt_sp, th.alt_sp + th.alt_size))) {
    return -E_IO;
  }
  if (th.clear_tid != 0ULL && ((th.clear_tid & 3ULL) != 0ULL || !range_ok(th.clear_tid, th.clear_tid + 4ULL))) {
    return -E_IO;
  }
  if (!str_terminated(th.comm, sizeof(th.comm))) return -E_IO;
  if (c->threads == 0u) {
    if (th.tid_virt != c->p->vpid) return -E_IO;
  } else {
    if (c->regsets != 7u || th.tid_virt == c->p->vpid || th.tid_virt <= c->last_tid) return -E_IO;
    c->last_tid = th.tid_virt;
  }
  c->regsets = 0u;
  c->threads++;
  return 0;
}

static int take_string(struct proc_check *c, const struct ayana_cold_rec *r, const uint8_t *pl) {
  if (r->len >= AYANA_COLD_MAX_PATH || !path_ok(pl, (uint32_t)r->len)) return -E_IO;
  uint32_t bit = (r->sub == AYANA_COLD_S_CWD) ? SEEN_CWD :
                 (r->sub == AYANA_COLD_S_EXE) ? SEEN_EXE :
                 (r->sub == AYANA_COLD_S_CHROOT) ? SEEN_CHROOT : 0u;
  if (bit == 0u) return -E_IO;
  return take_single(c, bit, 0ULL, 0ULL);
}

static __attribute__((noinline))
int take_proc_record(struct proc_check *c, const struct ayana_cold_rec *r, const uint8_t *pl,
                     const uint8_t *meta, uint64_t len, uint64_t rec_off,
                     uint32_t ps, uint64_t data_end) {
  if (!c->p) return -E_IO;
  switch (r->type) {
    case AYANA_COLD_R_CRED: {
      struct ayana_cold_cred cr;
      if (take_single(c, SEEN_CRED, r->len, sizeof(cr)) != 0) return -E_IO;
      ayana_memcpy(&cr, pl, sizeof(cr));
      return (cr.ngroups <= 32u) ? 0 : -E_IO;
    }
    case AYANA_COLD_R_SIG:    return take_single(c, SEEN_SIG, r->len, sizeof(struct ayana_cold_sig));
    case AYANA_COLD_R_THREAD: return take_thread(c, r, pl);
    case AYANA_COLD_R_REGSET: return take_regset(c, r, pl);
    case AYANA_COLD_R_VMA:    return take_vma(c, r, pl, ps, rec_off);
    case AYANA_COLD_R_FD:     return take_fd(c, r, pl);
    case AYANA_COLD_R_LOCK:   return take_lock(c, r, pl);
    case AYANA_COLD_R_STR:    return take_string(c, r, pl);
    case AYANA_COLD_R_PAGES:
      if (take_single(c, SEEN_PAGES, 0ULL, 0ULL) != 0) return -E_IO;
      return take_pages(c, r, pl, meta, len, ps, data_end);
    default: return -E_IO;
  }
}

/* No two processes with one number, and a parent always before its children. */
static __attribute__((noinline))
int proc_order_ok(const uint8_t *meta, uint64_t len, const struct ayana_cold_proc *cur) {
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *pl;
  int before = 1;
  while (ayana_cold_next(meta, len, &off, &r, &pl) == 1) {
    if (r.type != AYANA_COLD_R_PROC) continue;
    const struct ayana_cold_proc *o = (const struct ayana_cold_proc *)(const void *)pl;
    if (o == cur) { before = 0; continue; }
    if (r.len < sizeof(*o)) return 0;
    if (o->vpid == cur->vpid || o->rpid == cur->rpid) return 0;
    if (!before && o->vpid == cur->ppid_virt) return 0;
  }
  return cur->ppid_virt != cur->vpid;
}

static __attribute__((noinline))
int check_sock(const struct ayana_cold_rec *r, const uint8_t *pl, uint64_t data_end) {
  struct ayana_cold_sock k;
  if (r->len != sizeof(k)) return -E_IO;
  ayana_memcpy(&k, pl, sizeof(k));
  if (k.role == 0u || k.role > AYANA_COLD_SR_LOST || k.local_len > sizeof(k.local) ||
      k.peer_len > sizeof(k.peer) || (k.local_len != 0u && k.local_len < 2u) ||
      (k.peer_len != 0u && k.peer_len < 2u)) {
    return -E_IO;
  }
  if (k.data_len > AYANA_COLD_MAX_PIPE || (k.data_len != 0u && k.role != AYANA_COLD_SR_PAIR) ||
      k.file_off > data_end || (uint64_t)k.data_len > data_end - k.file_off) {
    return -E_IO;
  }
  return 0;
}

int ayana_cold_validate(const uint8_t *meta, uint64_t len, uint64_t rec_count,
                        uint32_t page_size, uint64_t data_end) {
  if (!meta || ((uintptr_t)meta & 7u) != 0u || (len & 7ULL) != 0ULL) return -E_INVAL;
  if (page_size < 4096u || page_size > 65536u || (page_size & (page_size - 1u)) != 0u) return -E_IO;
  struct proc_check c;
  ayana_memset(&c, 0, sizeof(c));
  uint64_t off = 0ULL, n = 0ULL;
  uint32_t procs = 0u, want = 0u, arch = 0u;
  int in_procs = 0, ended = 0;
  struct ayana_cold_rec r;
  const uint8_t *pl = NULL;
  for (;;) {
    uint64_t at = off;
    int g = ayana_cold_next(meta, len, &off, &r, &pl);
    if (g < 0) return g;
    if (g == 0) break;
    if (ended) return -E_IO;
    n++;
    if (n == 1ULL) {
      const struct ayana_cold_container *ct = (const struct ayana_cold_container *)(const void *)pl;
      if (r.type != AYANA_COLD_R_CONTAINER || r.len != sizeof(*ct)) return -E_IO;
      if (ct->page_size != page_size || !str_terminated(ct->boot_id, sizeof(ct->boot_id))) return -E_IO;
      want = ct->proc_count;
      arch = ct->arch;
      in_procs = 1;
      continue;
    }
    if (r.type == AYANA_COLD_R_PROC) {
      const struct ayana_cold_proc *p = (const struct ayana_cold_proc *)(const void *)pl;
      if (!in_procs || r.len != sizeof(*p) || !proc_tail_ok(&c)) return -E_IO;
      if (!proc_head_ok(p, page_size)) return -E_IO;
      if (!proc_order_ok(meta, len, p)) return -E_IO;
      ayana_memset(&c, 0, sizeof(c));
      c.p = p;
      c.arch = arch;
      c.last_fd = -1;
      procs++;
    } else if (r.type == AYANA_COLD_R_NS || r.type == AYANA_COLD_R_MOUNT) {
      in_procs = 0;
      if (r.len != (r.type == AYANA_COLD_R_NS ? sizeof(struct ayana_sh_ns) : sizeof(struct ayana_sh_mount))) return -E_IO;
    } else if (r.type == AYANA_COLD_R_SOCK) {
      in_procs = 0;
      if (check_sock(&r, pl, data_end) != 0) return -E_IO;
    } else if (r.type == AYANA_COLD_R_PIPE || r.type == AYANA_COLD_R_TTY) {
      in_procs = 0;
      if (r.type == AYANA_COLD_R_TTY) {
        const struct ayana_cold_tty *tt = (const struct ayana_cold_tty *)(const void *)pl;
        if (r.len != sizeof(*tt) || tt->termios_len > sizeof(tt->termios)) return -E_IO;
        continue;
      }
      struct ayana_cold_pipe pp;
      if (r.len != sizeof(pp)) return -E_IO;
      ayana_memcpy(&pp, pl, sizeof(pp));
      if (pp.data_len > AYANA_COLD_MAX_PIPE || pp.data_len > pp.capacity ||
          pp.file_off > data_end || (uint64_t)pp.data_len > data_end - pp.file_off) {
        return -E_IO;
      }
    } else if (r.type == AYANA_COLD_R_END) {
      const struct ayana_cold_end *e = (const struct ayana_cold_end *)(const void *)pl;
      if (r.len != sizeof(*e) || e->complete != 1u || e->proc_count != procs) return -E_IO;
      ended = 1;
    } else {
      if (!in_procs) return -E_IO;
      int rc = take_proc_record(&c, &r, pl, meta, len, at, page_size, data_end);
      if (rc != 0) return rc;
    }
  }
  if (!ended || !proc_tail_ok(&c) || procs != want || n != rec_count) return -E_IO;
  return 0;
}

/* ---- Plan ---------------------------------------------------------------- */

int ayana_cold_plan_init(struct ayana_cold_plan *pl, struct ayana_cold_plan_proc *arr,
                         uint32_t cap, const uint8_t *meta, uint64_t len,
                         uint32_t root_vpid) {
  if (!pl || !arr || !meta) return -E_INVAL;
  ayana_memset(pl, 0, sizeof(*pl));
  pl->procs = arr;
  pl->cap = cap;
  pl->root = AYANA_COLD_NOBODY;
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *p = NULL;
  for (;;) {
    uint64_t at = off;
    int g = ayana_cold_next(meta, len, &off, &r, &p);
    if (g < 0) return g;
    if (g == 0) break;
    if (r.type == AYANA_COLD_R_CONTAINER) {
      pl->cont = (const struct ayana_cold_container *)(const void *)p;
    } else if (r.type == AYANA_COLD_R_PROC) {
      if (pl->count > 0u && arr[pl->count - 1u].rec_end == 0ULL) arr[pl->count - 1u].rec_end = at;
      if (pl->count >= cap) return -E_2BIG;
      struct ayana_cold_plan_proc *e = &arr[pl->count];
      ayana_memset(e, 0, sizeof(*e));
      e->p = (const struct ayana_cold_proc *)(const void *)p;
      e->rec_off = off;
      e->parent = AYANA_COLD_NOBODY;
      e->group = AYANA_COLD_NOBODY;
      e->group_maker = AYANA_COLD_NOBODY;
      e->reason = e->p->reason;
      for (uint32_t i = 0u; i < pl->count; i++) {
        if (arr[i].p->vpid == e->p->ppid_virt) { e->parent = i; break; }
      }
      if (e->p->vpid == root_vpid) {
        pl->root = pl->count;
        e->parent = AYANA_COLD_NOBODY;
      }
      pl->count++;
    } else if (r.type == AYANA_COLD_R_PIPE || r.type == AYANA_COLD_R_TTY ||
               r.type == AYANA_COLD_R_SOCK || r.type == AYANA_COLD_R_NS ||
               r.type == AYANA_COLD_R_MOUNT || r.type == AYANA_COLD_R_END) {
      if (pl->count > 0u && arr[pl->count - 1u].rec_end == 0ULL) arr[pl->count - 1u].rec_end = at;
    }
  }
  return 0;
}

void ayana_cold_plan_deny(struct ayana_cold_plan *pl, uint32_t idx, uint32_t reason) {
  if (pl && idx < pl->count && pl->procs[idx].reason == AYANA_COLD_OK) {
    pl->procs[idx].reason = reason;
  }
}

static void decide_session(struct ayana_cold_plan *pl, uint32_t i) {
  struct ayana_cold_plan_proc *e = &pl->procs[i];
  const struct ayana_cold_proc *par = pl->procs[e->parent].p;
  if (e->p->ksid == e->p->rpid) {
    e->new_session = 1u;
    return;
  }
  if (e->p->ksid == par->ksid) return;
  /* Forked before the parent called setsid()? Only one level is rebuilt. */
  const struct ayana_cold_plan_proc *pe = &pl->procs[e->parent];
  if (pe->new_session && !pe->early && e->parent != pl->root) {
    const struct ayana_cold_proc *gp = pl->procs[pe->parent].p;
    if (gp->ksid == e->p->ksid) {
      e->early = 1u;
      return;
    }
  }
  if (e->reason == AYANA_COLD_OK) e->reason = AYANA_COLD_X_SESSION;
}

static void decide_group(struct ayana_cold_plan *pl, uint32_t i) {
  struct ayana_cold_plan_proc *e = &pl->procs[i];
  if (e->action == AYANA_COLD_A_SKIP) return;
  for (uint32_t k = 0u; k < pl->count; k++) {
    if (pl->procs[k].p->rpid == e->p->kpgid && pl->procs[k].action != AYANA_COLD_A_SKIP) {
      e->group = k;
      return;
    }
  }
  /* The root's own group belongs to whoever started it: it is inherited. */
  if (e->p->kpgid == pl->procs[pl->root].p->kpgid) return;
  for (uint32_t k = 0u; k < i; k++) {
    if (pl->procs[k].make_group && pl->procs[k].p->kpgid == e->p->kpgid) {
      e->group_maker = k;
      return;
    }
  }
  /* Only a process that lives on can wait for the stand-in. */
  if (e->action == AYANA_COLD_A_RESUME) {
    e->make_group = 1u;
    e->group_maker = i;
  }
}

static __attribute__((noinline))
void scan_descriptors(struct ayana_cold_plan *pl, uint32_t i, const uint8_t *meta) {
  const struct ayana_cold_plan_proc *e = &pl->procs[i];
  uint64_t off = e->rec_off;
  struct ayana_cold_rec r;
  const uint8_t *p = NULL;
  while (off < e->rec_end && ayana_cold_next(meta, e->rec_end, &off, &r, &p) == 1) {
    if (r.type != AYANA_COLD_R_FD) continue;
    struct ayana_cold_fd f;
    ayana_memcpy(&f, p, sizeof(f));
    if ((uint32_t)f.fd > pl->max_fd) pl->max_fd = (uint32_t)f.fd;
    if (f.ofd > pl->max_ofd) pl->max_ofd = f.ofd;
    if (f.kind == AYANA_COLD_FK_TTY) pl->needs_tty = 1u;
  }
}

uint32_t ayana_cold_plan_finish(struct ayana_cold_plan *pl, const uint8_t *meta) {
  if (!pl || pl->root == AYANA_COLD_NOBODY) return AYANA_COLD_REF_NO_ROOT;
  struct ayana_cold_plan_proc *root = &pl->procs[pl->root];
  if (root->reason != AYANA_COLD_OK || (root->p->flags & AYANA_COLD_PF_ZOMBIE) != 0u) {
    return AYANA_COLD_REF_ROOT;
  }
  pl->resumed = 0u;
  for (uint32_t i = 0u; i < pl->count; i++) {
    struct ayana_cold_plan_proc *e = &pl->procs[i];
    if (i == pl->root) {
      e->action = AYANA_COLD_A_RESUME;
    } else if (e->parent == AYANA_COLD_NOBODY || i < pl->root) {
      e->action = AYANA_COLD_A_SKIP; /* another tree */
    } else if (pl->procs[e->parent].action != AYANA_COLD_A_RESUME) {
      e->action = AYANA_COLD_A_SKIP;
      if (e->reason == AYANA_COLD_OK && pl->procs[e->parent].reason != AYANA_COLD_OK) {
        e->reason = AYANA_COLD_X_PARENT;
      }
    } else {
      decide_session(pl, i);
      if ((e->p->flags & AYANA_COLD_PF_ZOMBIE) != 0u) e->action = AYANA_COLD_A_ZOMBIE;
      else e->action = (e->reason == AYANA_COLD_OK) ? AYANA_COLD_A_RESUME : AYANA_COLD_A_END;
    }
    if (e->action == AYANA_COLD_A_RESUME) {
      pl->resumed++;
      scan_descriptors(pl, i, meta);
    }
  }
  for (uint32_t i = 0u; i < pl->count; i++) decide_group(pl, i);
  if (pl->procs[pl->root].make_group) return AYANA_COLD_REF_ROOT;
  return AYANA_COLD_REF_NONE;
}

void ayana_cold_proc_name(const uint8_t *meta, uint64_t len, uint64_t off,
                          const struct ayana_cold_proc *p, char *out, uint32_t cap) {
  struct ayana_cold_rec r;
  const uint8_t *pl;
  const char *s = p->comm;
  uint64_t n = 0ULL;
  while (n < sizeof(p->comm) && p->comm[n] != '\0') n++;
  while (ayana_cold_next(meta, len, &off, &r, &pl) == 1 && r.type != AYANA_COLD_R_PROC) {
    if (r.type != AYANA_COLD_R_STR || r.sub != AYANA_COLD_S_EXE || r.len == 0ULL) continue;
    s = (const char *)pl;
    n = r.len;
    break;
  }
  uint32_t k = 0u;
  for (; k + 1u < cap && k < n; k++) out[k] = (s[k] > ' ' && s[k] < 0x7f) ? s[k] : '?';
  if (cap != 0u) out[k] = '\0';
}

int ayana_cold_maps_into(const uint8_t *meta, uint64_t len, uint64_t lo, uint64_t hi) {
  uint64_t off = 0ULL;
  struct ayana_cold_rec r;
  const uint8_t *pl;
  while (ayana_cold_next(meta, len, &off, &r, &pl) == 1) {
    struct ayana_cold_vma v;
    if (r.type != AYANA_COLD_R_VMA) continue;
    ayana_memcpy(&v, pl, sizeof(v));
    if (v.start < hi && v.end > lo) return 1;
  }
  return 0;
}

int ayana_cold_same_file(uint64_t dev, uint64_t ino, uint64_t size,
                         uint64_t ctime_sec, uint32_t ctime_nsec,
                         uint64_t s_dev, uint64_t s_ino, uint64_t s_size,
                         uint64_t s_ctime_sec, uint32_t s_ctime_nsec, int strict) {
  if (dev != s_dev || ino != s_ino) return 0;
  if (!strict) return 1;
  return size == s_size && ctime_sec == s_ctime_sec && ctime_nsec == s_ctime_nsec;
}

/* ---- Stopped threads ------------------------------------------------------ */

int ayana_cold_restartable(int64_t nr) {
  switch (nr) {
    case 29:  /* ioctl: a background terminal call waits before it does anything */
    case 63:  /* read */
    case 64:  /* write */
    case 65:  /* readv */
    case 66:  /* writev */
    case 72:  /* pselect6 */
    case 73:  /* ppoll */
    case 95:  /* waitid */
    case 98:  /* futex */
    case 101: /* nanosleep */
    case 115: /* clock_nanosleep */
    case 133: /* rt_sigsuspend */
    case 137: /* rt_sigtimedwait */
    case 260: /* wait4 */
      return 1;
    default:
      return 0;
  }
}

static int in_window(const struct ayana_cold_live *l, uint64_t a) {
  return a >= l->win_base && a - l->win_base < l->win_size;
}

int64_t ayana_cold_restarted_nr(const uint32_t *code, uint32_t n, const uint64_t *gpr) {
  for (uint32_t i = n; i-- > 0u;) {
    uint32_t in = code[i];
    if ((in & 0x7fe0001fu) == 0x52800008u) { /* movz x8 or w8, #nr */
      int64_t nr = (int64_t)((in >> 5) & 0xffffu);
      return (nr == 98 || nr == 101 || nr == 115) ? nr : -1;
    }
    if ((in & 0x1fu) == 8u || (in & 0x7c000000u) == 0x14000000u || (in & 0xfe000000u) == 0xd6000000u) break;
  }
  /* The three calls that go on by restart_syscall, told apart by what they get:
   * a clock and a flag, a word and an operation with a time, two addresses. */
  if (gpr[0] < 16ULL && gpr[1] <= 1ULL && gpr[2] >= 4096ULL) return 115;
  if (gpr[0] < 4096ULL || (gpr[0] & 3ULL) != 0ULL) return -1;
  uint64_t op = gpr[1] & ~0x180ULL;
  if (gpr[1] != 0ULL && gpr[1] < 4096ULL && (op == 0ULL || op == 9ULL) && gpr[3] >= 4096ULL) return 98;
  if (gpr[1] >= 4096ULL) return 101;
  return -1;
}

uint32_t ayana_cold_classify(const struct ayana_cold_live *l, int in_stub_block) {
  if (!l) return 0u;
  if (!in_window(l, l->pc)) {
    /* Program code, unless it still stands on a runtime stack or in a stub. */
    if (in_stub_block || in_window(l, l->sp) || l->in_runtime != 0u) return 0u;
    return AYANA_COLD_T_USER;
  }
  /* Inside the runtime only a thread waiting in the gate is well defined: the
   * kernel puts pc back on the svc when the call was interrupted undone. */
  if (l->in_runtime == 0u || l->cap.in_signal != 0u) return 0u;
  if (l->pc != l->gate_svc && l->pc != l->wait_svc) return 0u;
  if (l->cap.from != AYANA_COLD_FROM_TRAP && l->cap.from != AYANA_COLD_FROM_STUB) return 0u;
  if (l->cap.phase == AYANA_COLD_PH_ENTERED) return AYANA_COLD_T_RESTART;
  if (l->cap.phase == AYANA_COLD_PH_DONE) return AYANA_COLD_T_DONE;
  /* 128 = restart_syscall: a timed wait that was already stopped once before. */
  if (l->cap.phase == AYANA_COLD_PH_PERFORMING &&
      (l->x8 == (uint64_t)l->cap.nr || l->x8 == 128ULL) &&
      ayana_cold_restartable(l->cap.nr)) {
    return AYANA_COLD_T_RESTART;
  }
  return 0u;
}

void ayana_cold_regs_from_stub(const uint64_t frame[AYANA_COLD_STUB_REGS],
                               uint64_t stub_x16, uint64_t stub_x17,
                               uint64_t stub_x30, uint64_t frame_addr,
                               uint64_t site, uint64_t out[AYANA_COLD_GPR_COUNT]) {
  /* Frame: x0..x15, x18, nzcv, x29, stub return, x19..x28. */
  for (uint32_t i = 0u; i < 16u; i++) out[i] = frame[i];
  out[16] = stub_x16;
  out[17] = stub_x17;
  out[18] = frame[16];
  for (uint32_t i = 0u; i < 10u; i++) out[19u + i] = frame[20u + i];
  out[29] = frame[18];
  out[30] = stub_x30;
  out[31] = frame_addr + AYANA_COLD_STUB_FRAME + 160ULL;
  out[32] = site + 4ULL;
  out[33] = frame[17] & 0xf0000000ULL;
}

void ayana_cold_regs_finish(uint64_t gpr[AYANA_COLD_GPR_COUNT], uint32_t state, int64_t ret) {
  if (state == AYANA_COLD_T_RESTART) gpr[32] -= 4ULL;
  else if (state == AYANA_COLD_T_DONE) gpr[0] = (uint64_t)ret;
}
