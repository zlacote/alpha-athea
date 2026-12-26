/*
 * Freestanding container snapshot primitives (execution-model section 9).
 * Zero libc, zero external symbols, stack frames <= 512 B.
 */
#include "ayana/snapshot.h"
#include "ayana/util.h"

int ayana_snap_validate_header(const struct ayana_snap_header *h) {
  if (!h) return -22;
  if (h->magic != AYANA_SNAP_MAGIC) return -22;
  if (h->version != AYANA_SNAP_VERSION) return -22;
  if (h->page_size < 4096u || h->page_size > 65536u ||
      (h->page_size & (h->page_size - 1u)) != 0u) {
    return -22;
  }
  if (h->generation == 0u) return -22;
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

static uint32_t word_at(const uint8_t *p) {
  uint32_t v;
  ayana_memcpy(&v, p, 4u);
  return v;
}

/* A length that does not fit the four bits of the first byte goes on in bytes of 255. */
static uint32_t put_len(uint8_t *dst, uint32_t o, uint32_t cap, uint32_t n) {
  for (; n >= 255u && o < cap; n -= 255u) dst[o++] = 255u;
  if (o < cap) dst[o++] = (uint8_t)n;
  return o;
}

/* [lit] bytes as they are, then a copy of [copy] bytes from [from] back; none if copy is 0. */
static uint32_t put_piece(uint8_t *dst, uint32_t o, uint32_t cap, const uint8_t *lits, uint32_t lit,
                          uint32_t copy, uint32_t from) {
  uint32_t c = copy ? copy - 4u : 0u;
  if (o >= cap) return cap;
  dst[o++] = (uint8_t)(((lit < 15u ? lit : 15u) << 4) | (c < 15u ? c : 15u));
  if (lit >= 15u) o = put_len(dst, o, cap, lit - 15u);
  if (lit > cap - o) return cap;
  ayana_memcpy(dst + o, lits, lit);
  o += lit;
  if (copy == 0u) return o;
  if (cap - o < 2u) return cap;
  dst[o++] = (uint8_t)from;
  dst[o++] = (uint8_t)(from >> 8);
  return (c >= 15u) ? put_len(dst, o, cap, c - 15u) : o;
}

uint32_t ayana_snap_pack(const uint8_t *win, uint32_t at, uint32_t len, uint8_t *dst, uint32_t cap,
                         uint16_t table[AYANA_SNAP_TABLE]) {
  const uint32_t end = at + len;
  uint32_t i = at, lit = at, o = 0u;
  while (i + 4u <= end && o < cap) {
    const uint32_t w = word_at(win + i), h = (w * 2654435761u) >> 20;
    const uint32_t seen = table[h];
    table[h] = (uint16_t)i;
    /* Place 0 stands for none. */
    if (seen == 0u || seen >= i || word_at(win + seen) != w) {
      i += 1u + ((i - lit) >> 6); /* what does not repeat is passed faster and faster */
      continue;
    }
    uint32_t n = 4u;
    while (i + n < end && win[seen + n] == win[i + n]) n++;
    o = put_piece(dst, o, cap, win + lit, i - lit, n, i - seen);
    i += n;
    lit = i;
    if (i + 2u <= end && i >= 2u) table[(word_at(win + i - 2u) * 2654435761u) >> 20] = (uint16_t)(i - 2u);
  }
  if (lit < end) o = put_piece(dst, o, cap, win + lit, end - lit, 0u, 0u);
  return (o < cap) ? o : 0u;
}

static uint32_t take_len(const uint8_t *src, uint32_t *i, uint32_t src_len, uint32_t n) {
  if (n < 15u) return n;
  while (*i < src_len) {
    uint8_t b = src[(*i)++];
    n += b;
    if (b != 255u || n > AYANA_SNAP_WINDOW) return n;
  }
  return ~0u;
}

int ayana_snap_unpack(const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t len, uint32_t back) {
  uint32_t i = 0u, o = 0u;
  while (i < src_len) {
    const uint32_t b = src[i++];
    const uint32_t lit = take_len(src, &i, src_len, b >> 4);
    if (lit > src_len - i || lit > len - o) return -1;
    ayana_memcpy(dst + o, src + i, lit);
    i += lit;
    o += lit;
    if (o == len) return (i == src_len) ? 0 : -1;
    if (src_len - i < 2u) return -1;
    const uint32_t from = (uint32_t)src[i] | ((uint32_t)src[i + 1u] << 8);
    i += 2u;
    uint32_t n = take_len(src, &i, src_len, b & 15u);
    if (n == ~0u || n + 4u > len - o || from == 0u || from > o + back) return -1;
    n += 4u;
    const uint8_t *s = dst + o - from;
    if (from >= n) {
      ayana_memcpy(dst + o, s, n);
    } else {
      for (uint32_t k = 0u; k < n; k++) dst[o + k] = s[k]; /* it repeats what it is just writing */
    }
    o += n;
    if (o == len) return (i == src_len) ? 0 : -1;
  }
  return -1;
}
