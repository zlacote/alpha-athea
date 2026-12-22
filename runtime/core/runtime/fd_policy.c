/*
 * Virtual RLIMIT_NOFILE, reserved runtime descriptors, and process-wide
 * reserved keeper-fd bitmap (4.5, B13, B23).
 */
#include "ayana/fd_policy.h"

#define E_PERM  1
#define E_BADF  9
#define E_AGAIN 11
#define E_INVAL 22
#define E_MFILE 24

static inline void rfd_lock(struct ayana_rfd_pool *rp) {
  while (__atomic_exchange_n(&rp->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void rfd_unlock(struct ayana_rfd_pool *rp) {
  __atomic_store_n(&rp->lock, 0u, __ATOMIC_RELEASE);
}

uint64_t ayana_fd_reserved_count(uint64_t real_rlim_max) {
  if (real_rlim_max < (uint64_t)AYANA_RESERVED_FD_MIN_RLIM) return 0ULL;
  if (real_rlim_max >= 8192ULL) return (uint64_t)AYANA_RESERVED_FD_COUNT_LARGE;
  return real_rlim_max / 2ULL;
}

void ayana_fd_policy_init(struct ayana_fd_policy *p,
                          uint64_t real_rlim_max,
                          uint64_t init_virt_cur) {
  if (!p) return;
  uint64_t res = ayana_fd_reserved_count(real_rlim_max);
  p->real_max = real_rlim_max;
  if (res == 0ULL) {
    p->reserved_floor = real_rlim_max;
    p->virt_max = 0ULL;
    p->virt_cur = 0ULL;
    return;
  }
  p->reserved_floor = real_rlim_max - res;
  p->virt_max = p->reserved_floor;
  if (init_virt_cur == 0ULL) init_virt_cur = AYANA_DEFAULT_NOFILE;
  if (init_virt_cur > p->virt_max) init_virt_cur = p->virt_max;
  p->virt_cur = init_virt_cur;
}

long ayana_fd_policy_setrlimit(struct ayana_fd_policy *p,
                               uint64_t new_cur,
                               uint64_t new_max,
                               int is_root) {
  if (!p) return -E_INVAL;
  if (new_cur > new_max) return -E_INVAL;
  if (new_max > p->virt_max) {
    if (!is_root) return -E_PERM;
    if (new_max > p->reserved_floor) new_max = p->reserved_floor;
    if (new_cur > new_max) new_cur = new_max;
  }
  p->virt_cur = new_cur;
  p->virt_max = new_max;
  return 0;
}

long ayana_fd_check_new(const struct ayana_fd_policy *p, long fd) {
  if (!p || fd < 0) return 0;
  if ((uint64_t)fd >= p->virt_cur || (uint64_t)fd >= p->reserved_floor) {
    return -E_MFILE;
  }
  return 0;
}

long ayana_fd_check_pair(const struct ayana_fd_policy *p, int fd0, int fd1) {
  if (ayana_fd_check_new(p, (long)fd0) != 0) return -E_MFILE;
  if (ayana_fd_check_new(p, (long)fd1) != 0) return -E_MFILE;
  return 0;
}

long ayana_fd_check_dup_target(const struct ayana_fd_policy *p, long newfd) {
  if (!p || newfd < 0) return -E_BADF;
  if ((uint64_t)newfd >= p->virt_cur || (uint64_t)newfd >= p->reserved_floor) {
    return -E_BADF;
  }
  return 0;
}

long ayana_fd_check_fcntl_dup_arg(const struct ayana_fd_policy *p, long min_fd) {
  if (!p || min_fd < 0) return -E_INVAL;
  if ((uint64_t)min_fd >= p->virt_cur || (uint64_t)min_fd >= p->reserved_floor) {
    return -E_INVAL;
  }
  return 0;
}

int ayana_fd_clamp_close_range(const struct ayana_fd_policy *p,
                               uint32_t first,
                               uint32_t last,
                               uint32_t *out_last) {
  if (!p || !out_last || first > last) return -E_INVAL;
  if (p->reserved_floor == 0ULL || (uint64_t)first >= p->reserved_floor) {
    return 0;
  }
  uint64_t max_user = p->reserved_floor - 1ULL;
  *out_last = ((uint64_t)last > max_user) ? (uint32_t)max_user : last;
  return 1;
}

void ayana_rfd_pool_init(struct ayana_rfd_pool *rp,
                         uint64_t reserved_floor,
                         uint64_t reserved_count,
                         uint32_t keeper_base) {
  if (!rp) return;
  rp->lock = 0u;
  rp->in_use_count = 0u;
  rp->pad = 0u;
  for (uint32_t i = 0; i < AYANA_RFD_POOL_WORDS; i++) rp->bits[i] = 0ULL;
  if (reserved_count <= (uint64_t)keeper_base) {
    rp->capacity = 0u;
    rp->base_fd = reserved_floor;
    return;
  }
  uint64_t cap = reserved_count - (uint64_t)keeper_base;
  uint64_t max_bits = (uint64_t)AYANA_RFD_POOL_WORDS * 64ULL;
  if (cap > max_bits) cap = max_bits;
  rp->capacity = (uint32_t)cap;
  rp->base_fd = reserved_floor + (uint64_t)keeper_base;
}

int32_t ayana_rfd_pool_alloc(struct ayana_rfd_pool *rp) {
  if (!rp) return -E_AGAIN;
  rfd_lock(rp);
  uint32_t cap = rp->capacity;
  for (uint32_t i = 0; i < cap; i++) {
    uint32_t w = i >> 6;
    uint64_t m = 1ULL << (i & 63u);
    if ((rp->bits[w] & m) == 0ULL) {
      rp->bits[w] |= m;
      rp->in_use_count++;
      int32_t fd = (int32_t)(rp->base_fd + (uint64_t)i);
      rfd_unlock(rp);
      return fd;
    }
  }
  rfd_unlock(rp);
  return -E_AGAIN;
}

void ayana_rfd_pool_free(struct ayana_rfd_pool *rp, int32_t fd) {
  if (!rp || fd < 0) return;
  uint64_t ufd = (uint64_t)(uint32_t)fd;
  if (ufd < rp->base_fd) return;
  uint64_t idx = ufd - rp->base_fd;
  if (idx >= (uint64_t)rp->capacity) return;
  rfd_lock(rp);
  uint32_t w = (uint32_t)(idx >> 6);
  uint64_t m = 1ULL << (idx & 63u);
  if ((rp->bits[w] & m) != 0ULL) {
    rp->bits[w] &= ~m;
    if (rp->in_use_count > 0u) rp->in_use_count--;
  }
  rfd_unlock(rp);
}

void ayana_rfd_pool_post_fork(struct ayana_rfd_pool *rp, int32_t keep_fd) {
  if (!rp) return;
  __atomic_store_n(&rp->lock, 0u, __ATOMIC_RELEASE);
  for (uint32_t i = 0; i < AYANA_RFD_POOL_WORDS; i++) rp->bits[i] = 0ULL;
  rp->in_use_count = 0u;
  if (keep_fd >= 0) {
    uint64_t ufd = (uint64_t)(uint32_t)keep_fd;
    if (ufd >= rp->base_fd) {
      uint64_t idx = ufd - rp->base_fd;
      if (idx < (uint64_t)rp->capacity) {
        rp->bits[idx >> 6] |= (1ULL << (idx & 63u));
        rp->in_use_count = 1u;
      }
    }
  }
}
