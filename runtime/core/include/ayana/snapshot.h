/*
 * Cross-version container snapshot format, incremental page hashing,
 * zero-page detection, and fast RLE page compression (execution-model section 9).
 *
 * Fixed-width ABI (zero pointers, zero C `long`), shared between the
 * freestanding runtime (libayanart.so) and the keeper daemon (libayanakeeper.so).
 */
#ifndef AYANA_SNAPSHOT_H
#define AYANA_SNAPSHOT_H

#include <stddef.h>
#include <stdint.h>

#define AYANA_SNAP_MAGIC          0x4e535941u /* "AYSN" */
#define AYANA_SNAP_VERSION        2u
#define AYANA_SNAP_VERSION_MIN    1u /* still listed and verified, never cold-restored */

#define AYANA_SNAP_F_INCREMENTAL  (1u << 0)
#define AYANA_SNAP_F_CONSISTENT   (1u << 1)
#define AYANA_SNAP_F_COLD         (1u << 2) /* cold section and trailer follow (cold.h) */

#define AYANA_PAGE_ZERO           0u
#define AYANA_PAGE_SAME_AS_PARENT 1u
#define AYANA_PAGE_RAW            2u
#define AYANA_PAGE_RLE            3u

#define AYANA_SNAP_MIN_FREE_BYTES (64ULL * 1024ULL * 1024ULL) /* 64 MB disk guard */
#define AYANA_SNAP_MAX_PATH       256u
#define AYANA_SNAP_MAX_UTS        68u

struct ayana_snap_header {
  uint32_t magic;
  uint32_t version;
  uint32_t generation;
  uint32_t parent_gen;
  uint32_t flags;
  uint32_t page_size;
  uint32_t proc_count;
  uint32_t pad0;
  uint64_t container_id;
  uint64_t timestamp_ns;
  uint64_t total_pages;
  uint64_t changed_pages;
  uint64_t zero_pages;
  uint64_t same_pages;
  uint64_t raw_bytes;
  uint64_t compressed_bytes;
};

struct ayana_snap_proc_hdr {
  uint32_t pid_virt;
  uint32_t pid_real;
  uint32_t ppid_virt;
  uint32_t pgid_virt;
  uint32_t sid_virt;
  uint32_t uid;
  uint32_t gid;
  uint32_t flags;
  uint32_t vma_count;
  uint32_t fd_count;
  uint32_t page_count;
  uint32_t pad0;
  uint64_t brk_base;
  uint64_t brk_cur;
  char     uts_nodename[AYANA_SNAP_MAX_UTS];
  uint32_t pad1;
};

struct ayana_snap_vma {
  uint64_t start;
  uint64_t end;
  uint64_t offset;
  uint32_t prot;
  uint32_t flags;
  uint32_t page_count;
  uint32_t pad0;
  char     path[AYANA_SNAP_MAX_PATH];
};

struct ayana_snap_page_desc {
  uint64_t vaddr;
  uint64_t hash64;
  uint32_t stored_len;
  uint32_t kind;
};

struct ayana_snap_fd {
  int32_t  fd;
  uint32_t flags;
  uint64_t offset;
  uint32_t kind;
  uint32_t pad0;
  char     path[AYANA_SNAP_MAX_PATH];
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ayana_snap_header) == 96, "snap_header size");
_Static_assert(sizeof(struct ayana_snap_page_desc) == 24, "snap_page_desc size");
#endif

int      ayana_snap_validate_header(const struct ayana_snap_header *h);
int      ayana_snap_is_excluded_vma(uint64_t start, uint64_t end,
                                    uint64_t win_base, uint64_t win_size);
int      ayana_snap_page_is_zero(const void *page, uint32_t page_size);
uint64_t ayana_snap_page_hash64(const void *page, uint32_t page_size);

/* Fast zero-allocation byte-run RLE codec for snapshot pages.
 * Returns compressed/decompressed byte count (> 0), or 0 if output overflows dst_cap
 * or input is malformed. */
uint32_t ayana_snap_rle_compress(const uint8_t *src, uint32_t src_len,
                                 uint8_t *dst, uint32_t dst_cap);
uint32_t ayana_snap_rle_decompress(const uint8_t *src, uint32_t src_len,
                                   uint8_t *dst, uint32_t dst_cap);

#endif /* AYANA_SNAPSHOT_H */
