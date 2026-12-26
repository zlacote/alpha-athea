/*
 * Container snapshot file (.aysn): its header, page hashing, zero-page
 * detection and page packing (execution-model section 9). What
 * follows the header is described in cold.h. There is one version number for
 * the whole file, and a file of any other version is not read.
 *
 * Fixed-width ABI (zero pointers, zero C `long`), shared between the
 * freestanding runtime (libayanart.so) and the keeper daemon (libayanakeeper.so).
 */
#ifndef AYANA_SNAPSHOT_H
#define AYANA_SNAPSHOT_H

#include <stddef.h>
#include <stdint.h>

#define AYANA_SNAP_MAGIC          0x4e535941u /* "AYSN" */
#define AYANA_SNAP_VERSION        7u

#define AYANA_SNAP_F_CONSISTENT   (1u << 0) /* everything stood still */
#define AYANA_SNAP_F_BY_APP       (1u << 1) /* nobody in the container asked for it */

#define AYANA_PAGE_RAW            1u
#define AYANA_PAGE_PACKED         2u

#define AYANA_SNAP_MIN_FREE_BYTES (64ULL * 1024ULL * 1024ULL) /* 64 MB disk guard */

struct ayana_snap_header {
  uint32_t magic;
  uint32_t version;
  uint32_t generation;
  uint32_t flags;
  uint32_t page_size;
  uint32_t proc_count;
  uint64_t container_id;
  uint64_t timestamp_ns;
  uint64_t total_pages;      /* pages saved; zero pages are left out */
  uint64_t compressed_bytes; /* what they take in the file */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ayana_snap_header) == 56, "snap_header size");
#endif

int      ayana_snap_validate_header(const struct ayana_snap_header *h);
int      ayana_snap_is_excluded_vma(uint64_t start, uint64_t end,
                                    uint64_t win_base, uint64_t win_size);
int      ayana_snap_page_is_zero(const void *page, uint32_t page_size);
uint64_t ayana_snap_page_hash64(const void *page, uint32_t page_size);

/* Pages are packed as sequences of literal bytes and copies of what came before, which may lie in
 * the pages right before it, up to AYANA_SNAP_WINDOW in all: the memory of a program repeats
 * itself from page to page more than within one.
 *
 * Packs win[at .. at + len), len > 0 and at + len <= AYANA_SNAP_WINDOW. The table goes on from page
 * to page of one window and is all zeros at its start. Returns the length, or 0 if it is not below cap. */
#define AYANA_SNAP_WINDOW 65536u
#define AYANA_SNAP_TABLE  4096u
uint32_t ayana_snap_pack(const uint8_t *win, uint32_t at, uint32_t len, uint8_t *dst, uint32_t cap,
                         uint16_t table[AYANA_SNAP_TABLE]);
/* Fills dst[0 .. len), with the [back] bytes before dst to copy from. 0, or -1 for a broken input. */
int      ayana_snap_unpack(const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t len, uint32_t back);

#endif /* AYANA_SNAPSHOT_H */
