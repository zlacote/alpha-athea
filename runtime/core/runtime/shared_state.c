/*
 * Lock-free active/draft shared-state reader & keeper writer primitives
 * (execution-model 4.5, decisions D3, D5, D11).
 *
 * Built freestanding with zero libc, zero external symbols, stack <= 512 B.
 */
#include "ayana/shared_state.h"
#include "ayana/util.h"

#define E_NOMEM 12
#define E_INVAL 22

#define PROT_NONE_VAL   0L
#define PROT_READ_VAL   1L
#define MAP_SHARED_VAL  1L
#define MAP_PRIVATE_VAL 0x02L
#define MAP_FIXED_VAL   0x10L
#define MAP_ANON_VAL    0x20L

static inline int is_mmap_err(long r) {
  return (r < 0 && r >= -4095L);
}

static inline void sh_remap_lock(struct ayana_shstate_view *v) {
  while (__atomic_exchange_n(&v->remap_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#endif
  }
}

static inline void sh_remap_unlock(struct ayana_shstate_view *v) {
  __atomic_store_n(&v->remap_lock, 0u, __ATOMIC_RELEASE);
}

void ayana_shstate_post_fork(struct ayana_shstate_view *v) {
  if (!v) return;
  __atomic_store_n(&v->remap_lock, 0u, __ATOMIC_RELEASE);
}

long ayana_shstate_attach(struct ayana_shstate_view *v,
                          int fd, uint64_t initial_size,
                          ayana_gate_fn gate,
                          const struct ayana_shstate_syscalls *nrs) {
  if (!v || fd < 0 || !gate || !nrs ||
      initial_size < sizeof(struct ayana_shstate_header) ||
      initial_size > AYANA_SHSTATE_MAX_SIZE) {
    return -E_INVAL;
  }
  long res = gate(nrs->nr_mmap, 0, (long)AYANA_SHSTATE_MAX_SIZE, PROT_NONE_VAL,
                  MAP_PRIVATE_VAL | MAP_ANON_VAL, -1L, 0L);
  if (is_mmap_err(res)) return res;

  long m = gate(nrs->nr_mmap, res, (long)initial_size, PROT_READ_VAL,
                MAP_SHARED_VAL | MAP_FIXED_VAL, fd, 0);
  if (is_mmap_err(m)) {
    gate(nrs->nr_munmap, res, (long)AYANA_SHSTATE_MAX_SIZE, 0, 0, 0, 0);
    return m;
  }

  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)(uintptr_t)res;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || hdr->version != AYANA_SHSTATE_VERSION ||
      hdr->file_size < sizeof(struct ayana_shstate_header) ||
      hdr->file_size > AYANA_SHSTATE_MAX_SIZE) {
    gate(nrs->nr_munmap, res, (long)AYANA_SHSTATE_MAX_SIZE, 0, 0, 0, 0);
    return -E_INVAL;
  }

  v->fd = fd;
  v->remap_lock = 0u;
  v->base = (uint8_t *)(uintptr_t)res;
  v->reserved_size = AYANA_SHSTATE_MAX_SIZE;
  __atomic_store_n(&v->mapped_size, initial_size, __ATOMIC_RELEASE);

  if (hdr->file_size > initial_size) {
    int rr = ayana_shstate_check_remap(v, gate, nrs);
    if (rr < 0) {
      ayana_shstate_detach(v, gate, nrs);
      return rr;
    }
  }
  return 0;
}

void ayana_shstate_detach(struct ayana_shstate_view *v,
                          ayana_gate_fn gate,
                          const struct ayana_shstate_syscalls *nrs) {
  if (!v || !v->base || !gate || !nrs) return;
  uint64_t span = v->reserved_size ? v->reserved_size : v->mapped_size;
  gate(nrs->nr_munmap, (long)(uintptr_t)v->base, (long)span, 0, 0, 0, 0);
  v->base = NULL;
  v->mapped_size = 0u;
  v->reserved_size = 0u;
  v->remap_lock = 0u;
  v->fd = -1;
}

int ayana_shstate_check_remap(struct ayana_shstate_view *v,
                              ayana_gate_fn gate,
                              const struct ayana_shstate_syscalls *nrs) {
  if (!v || !v->base || v->fd < 0 || !gate || !nrs) return -E_INVAL;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  uint64_t cur_sz = __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE);
  uint64_t want = __atomic_load_n(&hdr->file_size, __ATOMIC_ACQUIRE);
  if (want <= cur_sz) return 0;
  uint64_t lim = v->reserved_size ? v->reserved_size : AYANA_SHSTATE_MAX_SIZE;
  if (want > lim) return -E_NOMEM;

  sh_remap_lock(v);
  cur_sz = __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE);
  want = __atomic_load_n(&hdr->file_size, __ATOMIC_ACQUIRE);
  if (want <= cur_sz) {
    sh_remap_unlock(v);
    return 0;
  }
  if (want > lim) {
    sh_remap_unlock(v);
    return -E_NOMEM;
  }
  long m = gate(nrs->nr_mmap, (long)(uintptr_t)v->base, (long)want, PROT_READ_VAL,
                MAP_SHARED_VAL | MAP_FIXED_VAL, v->fd, 0);
  if (is_mmap_err(m)) {
    sh_remap_unlock(v);
    return (int)m;
  }
  __atomic_store_n(&v->mapped_size, want, __ATOMIC_RELEASE);
  sh_remap_unlock(v);
  return 1;
}

int ayana_shstate_read_cell(const struct ayana_shstate_view *v,
                            uint32_t table_id,
                            uint32_t index,
                            void *out_buf,
                            uint32_t expected_cell_size) {
  if (!v || !v->base || !out_buf || table_id >= AYANA_SHSTATE_MAX_TABLES) return -E_INVAL;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || table_id >= hdr->table_count) return -E_INVAL;

  const struct ayana_shstate_table_dir *dir = &hdr->tables[table_id];
  if (dir->cell_size != expected_cell_size || expected_cell_size == 0u) return -E_INVAL;

  for (uint32_t attempt = 0; attempt < 64u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];

    if (index >= cnt) {
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
      if (seq1 == seq2) return 0;
      continue;
    }

    uint64_t cell_off = base_off + (uint64_t)index * (uint64_t)expected_cell_size;
    if (cell_off < base_off || cell_off + expected_cell_size > __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
      if (seq1 == seq2) return -E_NOMEM;
      continue;
    }

    ayana_memcpy(out_buf, v->base + cell_off, expected_cell_size);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) return 1;
  }
  return -E_INVAL;
}

static int find_proc_scan(const struct ayana_shstate_view *v,
                          uint32_t key, int match_real,
                          struct ayana_sh_proc *out_proc) {
  if (!v || !v->base || !out_proc) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_PROCS >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_PROCS];
  if (dir->cell_size != sizeof(struct ayana_sh_proc)) return 0;

  for (uint32_t attempt = 0; attempt < 64u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];
    int found = 0;

    if (base_off + (uint64_t)cnt * sizeof(struct ayana_sh_proc) <= __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < cnt; i++) {
        struct ayana_sh_proc tmp;
        ayana_memcpy(&tmp, v->base + base_off + (uint64_t)i * sizeof(tmp), sizeof(tmp));
        uint32_t k = match_real ? tmp.pid_real : tmp.pid_virt;
        if ((tmp.flags & (AYANA_SHPROC_F_ALIVE | AYANA_SHPROC_F_ZOMBIE)) != 0u && k == key) {
          *out_proc = tmp;
          found = 1;
          break;
        }
      }
    }

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) return found;
  }
  return 0;
}

int ayana_shstate_find_proc_by_vpid(const struct ayana_shstate_view *v,
                                    uint32_t pid_virt,
                                    struct ayana_sh_proc *out_proc) {
  return find_proc_scan(v, pid_virt, 0, out_proc);
}

int ayana_shstate_find_proc_by_rpid(const struct ayana_shstate_view *v,
                                    uint32_t pid_real,
                                    struct ayana_sh_proc *out_proc) {
  return find_proc_scan(v, pid_real, 1, out_proc);
}


uint32_t ayana_shstate_cgroup_flags(const struct ayana_shstate_view *v) {
  if (!v || !v->base) return 0u;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (__atomic_load_n(&hdr->table_count, __ATOMIC_ACQUIRE) <= (uint32_t)AYANA_TBL_CGROUPS) return 0u;
  const struct ayana_shstate_table_dir *d = &hdr->tables[AYANA_TBL_CGROUPS];
  for (int tries = 0; tries < 8; tries++) {
    uint64_t s0 = __atomic_load_n(&d->seq, __ATOMIC_ACQUIRE);
    uint32_t act = __atomic_load_n(&d->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&d->count[act], __ATOMIC_ACQUIRE);
    uint64_t off = __atomic_load_n(&d->offset[act], __ATOMIC_ACQUIRE);
    if (cnt == 0u) return 0u;
    /* Not mapped yet after a growth: let the keeper decide. */
    if (off + 8u > v->mapped_size) return AYANA_SHCG_F_PIDS_LIMIT;
    uint32_t f = __atomic_load_n((const uint32_t *)(const void *)(v->base + off + 4u), __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&d->seq, __ATOMIC_ACQUIRE) == s0) return f;
  }
  return AYANA_SHCG_F_PIDS_LIMIT;
}

int ayana_shstate_ports_nonempty(const struct ayana_shstate_view *v) {
  if (!v || !v->base) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_PORTS >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_PORTS];
  uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
  return (__atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE) > 0u) ? 1 : 0;
}

int ayana_shstate_port_has_virt(const struct ayana_shstate_view *v, uint16_t virt_port) {
  if (!v || !v->base || virt_port == 0u) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_PORTS >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_PORTS];
  if (dir->cell_size != sizeof(struct ayana_sh_port)) return 0;
  for (uint32_t attempt = 0; attempt < 16u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];
    int found = 0;
    if (base_off + (uint64_t)cnt * sizeof(struct ayana_sh_port) <= __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < cnt; i++) {
        struct ayana_sh_port p;
        ayana_memcpy(&p, v->base + base_off + (uint64_t)i * sizeof(p), sizeof(p));
        if (p.virt_port == virt_port) { found = 1; break; }
      }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) return found;
  }
  return 0;
}

int ayana_shstate_port_has_real(const struct ayana_shstate_view *v, uint16_t real_port) {
  if (!v || !v->base || real_port == 0u) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_PORTS >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_PORTS];
  if (dir->cell_size != sizeof(struct ayana_sh_port)) return 0;
  for (uint32_t attempt = 0; attempt < 16u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];
    int found = 0;
    if (base_off + (uint64_t)cnt * sizeof(struct ayana_sh_port) <= __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < cnt; i++) {
        struct ayana_sh_port p;
        ayana_memcpy(&p, v->base + base_off + (uint64_t)i * sizeof(p), sizeof(p));
        if (p.real_port == real_port) { found = 1; break; }
      }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) return found;
  }
  return 0;
}

int ayana_shstate_port_v2r(const struct ayana_shstate_view *v, uint32_t ns_net,
                           uint32_t proto, int is_ipv6, const uint8_t *addr,
                           uint16_t virt_port, uint16_t *out_real_port) {
  if (!v || !v->base || !addr || virt_port == 0u) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_PORTS >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_PORTS];
  if (dir->cell_size != sizeof(struct ayana_sh_port)) return 0;
  size_t alen = is_ipv6 ? 16u : 4u;

  for (uint32_t attempt = 0; attempt < 32u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];
    uint16_t exact = 0u;
    uint16_t wild = 0u;
    if (base_off + (uint64_t)cnt * sizeof(struct ayana_sh_port) <= __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < cnt; i++) {
        struct ayana_sh_port p;
        ayana_memcpy(&p, v->base + base_off + (uint64_t)i * sizeof(p), sizeof(p));
        if (p.ns_net != ns_net || p.proto != proto || p.virt_port != virt_port) continue;
        int row_v6 = (p.flags & AYANA_PORT_F_IPV6) ? 1 : 0;
        if (row_v6 == is_ipv6 && (p.flags & AYANA_PORT_F_WILDCARD) == 0u &&
            ayana_memcmp(p.addr, addr, alen) == 0) {
          exact = p.real_port;
          break;
        }
        if ((p.flags & AYANA_PORT_F_WILDCARD) != 0u && (row_v6 == is_ipv6 || row_v6 == 1)) {
          wild = p.real_port;
        }
      }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) {
      uint16_t chosen = exact ? exact : wild;
      if (chosen != 0u) {
        if (out_real_port) *out_real_port = chosen;
        return 1;
      }
      return 0;
    }
  }
  return 0;
}

int ayana_shstate_port_r2v(const struct ayana_shstate_view *v, uint32_t ns_net,
                           uint32_t proto, int is_ipv6, uint16_t real_port,
                           uint16_t *out_virt_port) {
  if (!v || !v->base || real_port == 0u) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_PORTS >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_PORTS];
  if (dir->cell_size != sizeof(struct ayana_sh_port)) return 0;

  for (uint32_t attempt = 0; attempt < 32u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];
    uint16_t found = 0u;
    if (base_off + (uint64_t)cnt * sizeof(struct ayana_sh_port) <= __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < cnt; i++) {
        struct ayana_sh_port p;
        ayana_memcpy(&p, v->base + base_off + (uint64_t)i * sizeof(p), sizeof(p));
        if (p.ns_net != ns_net || p.proto != proto || p.real_port != real_port) continue;
        int row_v6 = (p.flags & AYANA_PORT_F_IPV6) ? 1 : 0;
        if (row_v6 == is_ipv6 || ((p.flags & AYANA_PORT_F_WILDCARD) != 0u && row_v6 == 1)) {
          found = p.virt_port;
          break;
        }
      }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) {
      if (found != 0u) {
        if (out_virt_port) *out_virt_port = found;
        return 1;
      }
      return 0;
    }
  }
  return 0;
}


int ayana_shstate_unix_v2r(const struct ayana_shstate_view *v, uint32_t ns_net,
                           const char *virt_name, uint16_t virt_len,
                           char out_real[AYANA_UNIX_RNAME_MAX], uint16_t *out_real_len) {
  if (!v || !v->base || !virt_name || virt_len == 0u || virt_len > AYANA_UNIX_VNAME_MAX) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_UNIX >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_UNIX];
  if (dir->cell_size != sizeof(struct ayana_sh_unix)) return 0;

  for (uint32_t attempt = 0; attempt < 32u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];
    int found = 0;
    char rbuf[AYANA_UNIX_RNAME_MAX];
    uint16_t rlen = 0u;
    if (base_off + (uint64_t)cnt * sizeof(struct ayana_sh_unix) <= __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < cnt; i++) {
        struct ayana_sh_unix u;
        ayana_memcpy(&u, v->base + base_off + (uint64_t)i * sizeof(u), sizeof(u));
        if (u.ns_net == ns_net && u.virt_len == virt_len && u.real_len > 0u &&
            u.real_len <= AYANA_UNIX_RNAME_MAX &&
            ayana_memcmp(u.virt_name, virt_name, virt_len) == 0) {
          ayana_memcpy(rbuf, u.real_name, u.real_len);
          rlen = u.real_len;
          found = 1;
          break;
        }
      }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) {
      if (found) {
        if (out_real) ayana_memcpy(out_real, rbuf, rlen);
        if (out_real_len) *out_real_len = rlen;
        return 1;
      }
      return 0;
    }
  }
  return 0;
}

int ayana_shstate_unix_r2v(const struct ayana_shstate_view *v, uint32_t ns_net,
                           const char *real_name, uint16_t real_len,
                           char out_virt[AYANA_UNIX_VNAME_MAX], uint16_t *out_virt_len) {
  if (!v || !v->base || !real_name || real_len == 0u || real_len > AYANA_UNIX_RNAME_MAX) return 0;
  const struct ayana_shstate_header *hdr = (const struct ayana_shstate_header *)v->base;
  if (hdr->magic != AYANA_SHSTATE_MAGIC || AYANA_TBL_UNIX >= hdr->table_count) return 0;
  const struct ayana_shstate_table_dir *dir = &hdr->tables[AYANA_TBL_UNIX];
  if (dir->cell_size != sizeof(struct ayana_sh_unix)) return 0;

  for (uint32_t attempt = 0; attempt < 32u; attempt++) {
    uint64_t seq1 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    uint32_t active = __atomic_load_n(&dir->active_idx, __ATOMIC_ACQUIRE) & 1u;
    uint32_t cnt = __atomic_load_n(&dir->count[active], __ATOMIC_ACQUIRE);
    uint64_t base_off = dir->offset[active];
    int found = 0;
    char vbuf[AYANA_UNIX_VNAME_MAX];
    uint16_t vlen = 0u;
    if (base_off + (uint64_t)cnt * sizeof(struct ayana_sh_unix) <= __atomic_load_n(&v->mapped_size, __ATOMIC_ACQUIRE)) {
      for (uint32_t i = 0; i < cnt; i++) {
        struct ayana_sh_unix u;
        ayana_memcpy(&u, v->base + base_off + (uint64_t)i * sizeof(u), sizeof(u));
        if (u.ns_net == ns_net && u.real_len == real_len && u.virt_len > 0u &&
            u.virt_len <= AYANA_UNIX_VNAME_MAX &&
            ayana_memcmp(u.real_name, real_name, real_len) == 0) {
          ayana_memcpy(vbuf, u.virt_name, u.virt_len);
          vlen = u.virt_len;
          found = 1;
          break;
        }
      }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t seq2 = __atomic_load_n(&dir->seq, __ATOMIC_ACQUIRE);
    if (seq1 == seq2) {
      if (found) {
        if (out_virt) ayana_memcpy(out_virt, vbuf, vlen);
        if (out_virt_len) *out_virt_len = vlen;
        return 1;
      }
      return 0;
    }
  }
  return 0;
}

void ayana_shstate_writer_init(struct ayana_shstate_header *hdr,
                               uint64_t container_id,
                               uint64_t total_size) {
  if (!hdr) return;
  ayana_memset(hdr, 0, sizeof(*hdr));
  hdr->magic = AYANA_SHSTATE_MAGIC;
  hdr->version = AYANA_SHSTATE_VERSION;
  hdr->container_id = container_id;
  hdr->file_size = total_size;
}

void ayana_shstate_writer_config_table(struct ayana_shstate_header *hdr,
                                       uint32_t table_id,
                                       uint32_t cell_size,
                                       uint32_t capacity,
                                       uint64_t off0,
                                       uint64_t off1) {
  if (!hdr || table_id >= AYANA_SHSTATE_MAX_TABLES) return;
  struct ayana_shstate_table_dir *d = &hdr->tables[table_id];
  d->active_idx = 0u;
  d->cell_size = cell_size;
  d->capacity = capacity;
  d->count[0] = 0u;
  d->count[1] = 0u;
  d->offset[0] = off0;
  d->offset[1] = off1;
  d->seq = 0u;
  if (table_id + 1u > hdr->table_count) hdr->table_count = table_id + 1u;
}

void *ayana_shstate_writer_begin_draft(uint8_t *rw_base,
                                       uint64_t rw_size,
                                       uint32_t table_id,
                                       uint32_t *out_draft_idx) {
  if (!rw_base || table_id >= AYANA_SHSTATE_MAX_TABLES) return NULL;
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)rw_base;
  struct ayana_shstate_table_dir *d = &hdr->tables[table_id];
  uint32_t act = d->active_idx & 1u;
  uint32_t drf = act ^ 1u;
  uint64_t bytes = (uint64_t)d->count[act] * (uint64_t)d->cell_size;
  if (d->offset[act] + bytes > rw_size ||
      d->offset[drf] + (uint64_t)d->capacity * (uint64_t)d->cell_size > rw_size) {
    return NULL;
  }
  if (bytes > 0u) {
    ayana_memcpy(rw_base + d->offset[drf], rw_base + d->offset[act], (size_t)bytes);
  }
  d->count[drf] = d->count[act];
  if (out_draft_idx) *out_draft_idx = drf;
  return rw_base + d->offset[drf];
}

void ayana_shstate_writer_commit_draft(struct ayana_shstate_header *hdr,
                                       uint32_t table_id,
                                       uint32_t draft_idx,
                                       uint32_t new_count) {
  if (!hdr || table_id >= AYANA_SHSTATE_MAX_TABLES) return;
  struct ayana_shstate_table_dir *d = &hdr->tables[table_id];
  uint32_t drf = draft_idx & 1u;
  __atomic_store_n(&d->count[drf], new_count, __ATOMIC_RELEASE);
  __atomic_store_n(&d->active_idx, drf, __ATOMIC_RELEASE);
  __atomic_fetch_add(&d->seq, 1ULL, __ATOMIC_ACQ_REL);
  __atomic_fetch_add(&hdr->global_seq, 1ULL, __ATOMIC_RELEASE);
}

void *ayana_shstate_writer_begin_grow(uint8_t *rw_base, uint64_t rw_size,
                                      uint32_t table_id, uint32_t new_capacity,
                                      uint64_t new_off0, uint64_t new_off1,
                                      uint32_t *out_draft_idx) {
  if (!rw_base || !out_draft_idx || table_id >= AYANA_SHSTATE_MAX_TABLES) return NULL;
  struct ayana_shstate_header *hdr = (struct ayana_shstate_header *)rw_base;
  if (table_id >= hdr->table_count) return NULL;
  struct ayana_shstate_table_dir *d = &hdr->tables[table_id];
  uint32_t active = __atomic_load_n(&d->active_idx, __ATOMIC_RELAXED) & 1u;
  uint32_t draft = 1u - active;
  uint64_t off = (draft == 0u) ? new_off0 : new_off1;
  uint64_t bytes = (uint64_t)new_capacity * (uint64_t)d->cell_size;
  if (bytes == 0u || off + bytes < off || off + bytes > rw_size) return NULL;
  *out_draft_idx = draft;
  return rw_base + off;
}

void ayana_shstate_writer_commit_grow(struct ayana_shstate_header *hdr,
                                      uint32_t table_id, uint32_t draft_idx,
                                      uint32_t new_capacity, uint32_t new_count,
                                      uint64_t new_off0, uint64_t new_off1) {
  if (!hdr || table_id >= hdr->table_count) return;
  struct ayana_shstate_table_dir *d = &hdr->tables[table_id];
  uint32_t draft = draft_idx & 1u;
  uint32_t old_active = 1u - draft;
  uint64_t draft_off = (draft == 0u) ? new_off0 : new_off1;
  uint64_t other_off = (old_active == 0u) ? new_off0 : new_off1;
  if (new_count > new_capacity) new_count = new_capacity;
  __atomic_store_n(&d->offset[draft], draft_off, __ATOMIC_RELAXED);
  __atomic_store_n(&d->count[draft], new_count, __ATOMIC_RELAXED);
  __atomic_store_n(&d->capacity, new_capacity, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  __atomic_store_n(&d->active_idx, draft, __ATOMIC_RELEASE);
  __atomic_fetch_add(&d->seq, 1ULL, __ATOMIC_ACQ_REL);
  __atomic_fetch_add(&hdr->global_seq, 1ULL, __ATOMIC_ACQ_REL);
  __atomic_store_n(&d->offset[old_active], other_off, __ATOMIC_RELEASE);
}
