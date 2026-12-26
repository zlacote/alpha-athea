/*
 * Freestanding memory and string primitives (zero libc).
 *
 * Compiler barriers inside the loops keep -O2 from turning them into calls
 * to an external memcpy/memset/memmove.
 */
#include "ayana/util.h"

typedef uint64_t __attribute__((aligned(1), may_alias)) word; /* at any address */
#define BARRIER() __asm__ volatile("" ::: "memory")

/* Also right for overlapping ranges when dst is below src. */
void *ayana_memcpy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  for (; n >= 32u; n -= 32u, d += 32, s += 32) {
    const word *sw = (const word *)s;
    word *dw = (word *)d;
    uint64_t a = sw[0], b = sw[1], c = sw[2], e = sw[3];
    dw[0] = a; dw[1] = b; dw[2] = c; dw[3] = e;
    BARRIER();
  }
  for (; n >= 8u; n -= 8u, d += 8, s += 8) {
    *(word *)d = *(const word *)s;
    BARRIER();
  }
  while (n--) {
    *d++ = *s++;
    BARRIER();
  }
  return dst;
}

void *ayana_memmove(void *dst, const void *src, size_t n) {
  if (dst == src || n == 0u) return dst;
  if ((uintptr_t)dst < (uintptr_t)src) return ayana_memcpy(dst, src, n);
  uint8_t *d = (uint8_t *)dst + n;
  const uint8_t *s = (const uint8_t *)src + n;
  for (; n >= 8u; n -= 8u) {
    d -= 8;
    s -= 8;
    *(word *)d = *(const word *)s;
    BARRIER();
  }
  while (n--) {
    *--d = *--s;
    BARRIER();
  }
  return dst;
}

void *ayana_memset(void *dst, int c, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint64_t v = (uint64_t)(uint8_t)c * 0x0101010101010101ULL;
  for (; n >= 32u; n -= 32u, d += 32) {
    word *w = (word *)d;
    w[0] = v; w[1] = v; w[2] = v; w[3] = v;
    BARRIER();
  }
  for (; n >= 8u; n -= 8u, d += 8) {
    *(word *)d = v;
    BARRIER();
  }
  while (n--) {
    *d++ = (uint8_t)c;
    BARRIER();
  }
  return dst;
}

int ayana_memcmp(const void *a, const void *b, size_t n) {
  const uint8_t *pa = (const uint8_t *)a;
  const uint8_t *pb = (const uint8_t *)b;
  while (n >= 8u && *(const word *)pa == *(const word *)pb) {
    n -= 8u;
    pa += 8;
    pb += 8;
  }
  for (size_t i = 0; i < n; i++) {
    if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
  }
  return 0;
}

size_t ayana_strlen(const char *s) {
  size_t n = 0;
  while (s[n]) n++;
  return n;
}

size_t ayana_strnlen(const char *s, size_t max_len) {
  size_t n = 0;
  while (n < max_len && s[n]) n++;
  return n;
}

int ayana_strcmp(const char *a, const char *b) {
  while (*a && *a == *b) {
    a++;
    b++;
  }
  return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int ayana_strncmp(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i] || a[i] == '\0') {
      return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
    }
  }
  return 0;
}
