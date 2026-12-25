/*
 * Freestanding container snapshot primitives (execution-model section 9).
 * Zero libc, zero external symbols, stack frames <= 512 B.
 */
#include "ayana/snapshot.h"
#include "ayana/util.h"

int ayana_snap_validate_header(const struct ayana_snap_header *h) {
  if (!h) return -22;
  if (h->magic != AYANA_SNAP_MAGIC) return -22;
  if (h->version < AYANA_SNAP_VERSION_MIN || h->version > AYANA_SNAP_VERSION) return -22;
  if (h->version < 2u && (h->flags & AYANA_SNAP_F_COLD) != 0u) return -22;
  if (h->page_size < 4096u || h->page_size > 65536u ||
      (h->page_size & (h->page_size - 1u)) != 0u) {
    return -22;
  }
  if (h->generation == 0u) return -22;
  if ((h->flags & AYANA_SNAP_F_INCREMENTAL) != 0u && h->parent_gen == 0u) return -22;
  return 0;
}

int ayana_snap_is_excluded_vma(uint64_t start, uint64_t end,
                               uint64_t win_base, uint64_t win_size) {
  if (end <= start) return 1;
  if (win_size == 0ULL) return 0;
  return ayana_overlaps_window(start, end - start, win_base, win_size);
}

int ayana_snap_page_is_zero(const void *page, uint32_t page_size) {
  if (!page || page_size == 0u) return 1;
  const uint8_t *p = (const uint8_t *)page;
  uint32_t i = 0u;
  if (((uintptr_t)p & 7u) == 0u) {
    const uint64_t *w = (const uint64_t *)page;
    uint32_t nw = page_size >> 3;
    for (uint32_t k = 0u; k < nw; k++) {
      if (w[k] != 0ULL) return 0;
    }
    i = nw << 3;
  }
  for (; i < page_size; i++) {
    if (p[i] != 0u) return 0;
  }
  return 1;
}

uint64_t ayana_snap_page_hash64(const void *page, uint32_t page_size) {
  if (!page || page_size == 0u) return 0ULL;
  uint64_t h = 0xcbf29ce484222325ULL ^ (uint64_t)page_size;
  const uint8_t *p = (const uint8_t *)page;
  uint32_t i = 0u;
  if (((uintptr_t)p & 7u) == 0u) {
    const uint64_t *w = (const uint64_t *)page;
    uint32_t nw = page_size >> 3;
    for (uint32_t k = 0u; k < nw; k++) {
      uint64_t v = w[k];
      h ^= v;
      h *= 0x100000001b3ULL;
      h ^= (h >> 33);
    }
    i = nw << 3;
  }
  for (; i < page_size; i++) {
    h ^= (uint64_t)p[i];
    h *= 0x100000001b3ULL;
  }
  h ^= (h >> 33);
  h *= 0xff51afd7ed558ccdULL;
  h ^= (h >> 33);
  return h;
}

/* PackBits-style byte-run RLE:
 *   ctrl in [0..127]   -> literal run of (ctrl + 1) bytes follow
 *   ctrl in [128..255] -> repeat next 1 byte (ctrl - 128 + 3) times (3..130)
 */
uint32_t ayana_snap_rle_compress(const uint8_t *src, uint32_t src_len,
                                 uint8_t *dst, uint32_t dst_cap) {
  if (!src || !dst || src_len == 0u || dst_cap == 0u) return 0u;
  uint32_t i = 0u;
  uint32_t o = 0u;
  while (i < src_len) {
    uint32_t run = 1u;
    while (i + run < src_len && run < 130u && src[i + run] == src[i]) {
      run++;
    }
    if (run >= 3u) {
      if (o + 2u > dst_cap) return 0u;
      dst[o++] = (uint8_t)(128u + (run - 3u));
      dst[o++] = src[i];
      i += run;
    } else {
      uint32_t lit_start = i;
      uint32_t lit_len = 0u;
      while (i < src_len && lit_len < 128u) {
        if (i + 2u < src_len && src[i] == src[i + 1u] && src[i] == src[i + 2u]) {
          break;
        }
        i++;
        lit_len++;
      }
      if (lit_len == 0u) {
        lit_len = 1u;
        i++;
      }
      if (o + 1u + lit_len > dst_cap) return 0u;
      dst[o++] = (uint8_t)(lit_len - 1u);
      ayana_memcpy(dst + o, src + lit_start, lit_len);
      o += lit_len;
    }
  }
  return o;
}

uint32_t ayana_snap_rle_decompress(const uint8_t *src, uint32_t src_len,
                                   uint8_t *dst, uint32_t dst_cap) {
  if (!src || !dst || src_len == 0u || dst_cap == 0u) return 0u;
  uint32_t i = 0u;
  uint32_t o = 0u;
  while (i < src_len) {
    uint8_t ctrl = src[i++];
    if (ctrl < 128u) {
      uint32_t lit_len = (uint32_t)ctrl + 1u;
      if (i + lit_len > src_len || o + lit_len > dst_cap) return 0u;
      ayana_memcpy(dst + o, src + i, lit_len);
      i += lit_len;
      o += lit_len;
    } else {
      uint32_t rep_len = (uint32_t)(ctrl - 128u) + 3u;
      if (i >= src_len || o + rep_len > dst_cap) return 0u;
      uint8_t val = src[i++];
      ayana_memset(dst + o, (int)val, rep_len);
      o += rep_len;
    }
  }
  return o;
}
