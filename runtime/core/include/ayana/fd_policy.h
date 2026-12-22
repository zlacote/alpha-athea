/*
 * Virtual RLIMIT_NOFILE, reserved runtime descriptors, and process-wide
 * reserved keeper-fd bitmap (4.5, B13, B23).
 *
 * The kernel's real soft limit stays pinned to the real hard limit so the
 * runtime can always create internal descriptors in [reserved_floor, real_max).
 * Programs observe and modify only their virtual limits, enforced on new fds.
 */
#ifndef AYANA_FD_POLICY_H
#define AYANA_FD_POLICY_H

#include <stdint.h>

#define AYANA_RESERVED_FD_COUNT_LARGE  4096u
#define AYANA_RESERVED_FD_MIN_RLIM     32u
#define AYANA_DEFAULT_NOFILE           1024ULL
#define AYANA_RFD_POOL_WORDS           64u   /* 64 * 64 = 4096 bits max */

struct ayana_fd_policy {
  uint64_t real_max;       /* kernel hard limit (also pinned real soft limit) */
  uint64_t reserved_floor; /* lowest fd reserved for the runtime */
  uint64_t virt_cur;       /* program's virtual soft RLIMIT_NOFILE */
  uint64_t virt_max;       /* program's virtual hard RLIMIT_NOFILE (<= floor) */
};

/* Process-wide atomic bitmap of reserved keeper fds [base_fd, base_fd + capacity).
 * Shared by all threads of the process; reset in fork children. */
struct ayana_rfd_pool {
  uint32_t lock;
  uint32_t capacity;
  uint64_t base_fd;
  uint32_t in_use_count;
  uint32_t pad;
  uint64_t bits[AYANA_RFD_POOL_WORDS];
};

/* Unified reserved descriptor count used by both fd_policy_init and main.c:
 *   real_rlim_max >= 8192 -> 4096 (4088 keeper fds, covering all 3548 slots;
 *                                  guest virt_max is reduced by 4096)
 *   32 <= real_rlim_max < 8192 -> real_rlim_max / 2 (proportional split)
 *   real_rlim_max < 32 -> 0 (too small for runtime reserved descriptors) */
uint64_t ayana_fd_reserved_count(uint64_t real_rlim_max);

void ayana_fd_policy_init(struct ayana_fd_policy *p,
                          uint64_t real_rlim_max,
                          uint64_t init_virt_cur);

long ayana_fd_policy_setrlimit(struct ayana_fd_policy *p,
                               uint64_t new_cur,
                               uint64_t new_max,
                               int is_root);

static inline int ayana_fd_is_reserved(const struct ayana_fd_policy *p, long fd) {
  return (fd >= 0 && (uint64_t)fd >= p->reserved_floor) ? 1 : 0;
}

long ayana_fd_check_new(const struct ayana_fd_policy *p, long fd);
long ayana_fd_check_pair(const struct ayana_fd_policy *p, int fd0, int fd1);
long ayana_fd_check_dup_target(const struct ayana_fd_policy *p, long newfd);
long ayana_fd_check_fcntl_dup_arg(const struct ayana_fd_policy *p, long min_fd);
int  ayana_fd_clamp_close_range(const struct ayana_fd_policy *p,
                                uint32_t first,
                                uint32_t last,
                                uint32_t *out_last);

/* Process-wide reserved keeper-fd allocator (never aliases across live threads). */
void    ayana_rfd_pool_init(struct ayana_rfd_pool *rp,
                            uint64_t reserved_floor,
                            uint64_t reserved_count,
                            uint32_t keeper_base);
int32_t ayana_rfd_pool_alloc(struct ayana_rfd_pool *rp);
void    ayana_rfd_pool_free(struct ayana_rfd_pool *rp, int32_t fd);
void    ayana_rfd_pool_post_fork(struct ayana_rfd_pool *rp, int32_t keep_fd);

#endif /* AYANA_FD_POLICY_H */
