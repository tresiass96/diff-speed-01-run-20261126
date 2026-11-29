#ifndef DIFF_INTERNAL_H
#define DIFF_INTERNAL_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---------------- growable buffers ----------------
typedef struct { uint16_t *buf; size_t len, cap; } U16Buf;
static int u16_reserve(U16Buf *b, size_t extra) {
  if (b->len + extra <= b->cap) return 1;
  size_t nc = b->cap ? b->cap : 1024;
  while (nc < b->len + extra) nc *= 2;
  uint16_t *nb = (uint16_t*)realloc(b->buf, nc * sizeof(uint16_t));
  if (!nb) return 0;
  b->buf = nb; b->cap = nc; return 1;
}
static int u16_append(U16Buf *b, const uint16_t *s, size_t n) {
  if (!u16_reserve(b, n)) return 0;
  memcpy(b->buf + b->len, s, n * sizeof(uint16_t));
  b->len += n; return 1;
}
static int u16_push(U16Buf *b, uint16_t c) { return u16_append(b, &c, 1); }
static int u16_ascii(U16Buf *b, const char *s) {
  size_t n = strlen(s);
  if (!u16_reserve(b, n)) return 0;
  for (size_t i = 0; i < n; i++) b->buf[b->len++] = (uint16_t)(unsigned char)s[i];
  return 1;
}

typedef struct { uint8_t *buf; size_t len, cap; } U8Buf;
static int u8_reserve(U8Buf *b, size_t extra) {
  if (b->len + extra <= b->cap) return 1;
  size_t nc = b->cap ? b->cap : 4096;
  while (nc < b->len + extra) nc *= 2;
  uint8_t *nb = (uint8_t*)realloc(b->buf, nc);
  if (!nb) return 0;
  b->buf = nb; b->cap = nc; return 1;
}
static int u8_append(U8Buf *b, const void *s, size_t n) {
  if (!u8_reserve(b, n)) return 0;
  memcpy(b->buf + b->len, s, n);
  b->len += n; return 1;
}
static int u8_push(U8Buf *b, uint8_t c) { return u8_append(b, &c, 1); }

#endif /* DIFF_INTERNAL_H */
