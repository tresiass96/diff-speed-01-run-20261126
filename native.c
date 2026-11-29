// native.c — N-API glue for diff.c.
// Exports:
//   diff(old, new) -> string   (per-case, for testing; mirrors solve.js run())
//   runAll(casesBuffer) -> Buffer  (parses /input/cases.json bytes, diffs every
//     case, returns the answers.json bytes — avoids the JSON.parse/stringify
//     cost of the baseline driver)
#include <node_api.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include "diff-internal.h"

U16Buf *diff_patch(const uint16_t *, size_t, const uint16_t *, size_t);

// ---------- napi helpers ----------
static napi_value throw_type(napi_env env, const char *msg) {
  napi_throw_type_error(env, NULL, msg);
  napi_value u; napi_get_undefined(env, &u); return u;
}
static napi_value throw_err(napi_env env, const char *msg) {
  napi_throw_error(env, NULL, msg);
  napi_value u; napi_get_undefined(env, &u); return u;
}

// Get a JS string as UTF-16 code units (malloc'd). Returns 1 ok, 0 on error.
static int get_utf16(napi_env env, napi_value v, uint16_t **out, size_t *outLen) {
  size_t len = 0;
  napi_status st = napi_get_value_string_utf16(env, v, NULL, 0, &len);
  if (st != napi_ok) return 0;
  uint16_t *buf = (uint16_t*)malloc((len + 1) * sizeof(uint16_t));
  if (!buf) return 0;
  size_t copied = 0;
  st = napi_get_value_string_utf16(env, v, buf, len + 1, &copied);
  if (st != napi_ok) { free(buf); return 0; }
  *out = buf; *outLen = copied;
  return 1;
}

static napi_value Diff(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2)
    return throw_type(env, "makefun-diff: the input is { old, new }, two strings");
  napi_valuetype t0, t1;
  if (napi_typeof(env, argv[0], &t0) != napi_ok || napi_typeof(env, argv[1], &t1) != napi_ok ||
      t0 != napi_string || t1 != napi_string)
    return throw_type(env, "makefun-diff: the input is { old, new }, two strings");
  uint16_t *a = NULL, *b = NULL; size_t na = 0, nb = 0;
  if (!get_utf16(env, argv[0], &a, &na) || !get_utf16(env, argv[1], &b, &nb)) {
    free(a); free(b); return throw_err(env, "out of memory");
  }
  U16Buf *patch = diff_patch(a, na, b, nb);
  free(a); free(b);
  if (!patch) return throw_err(env, "out of memory");
  napi_value res;
  napi_status st = napi_create_string_utf16(env, (const char16_t*)patch->buf, patch->len, &res);
  free(patch->buf); free(patch);
  if (st != napi_ok) return throw_err(env, "out of memory");
  return res;
}

// ---------------- JSON driver: runAll ----------------
typedef struct { const uint8_t *p, *end; } Cur;
static void skip_ws(Cur *c) {
  while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r')) c->p++;
}
static int hexval(uint8_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
// Append a raw UTF-8 run (no '"' or '\\' inside) as UTF-16 code units.
static int json_append_utf8_run(U16Buf *out, const uint8_t *s, size_t n) {
  // fast path: pure ASCII (the generator data is ASCII)
  size_t i = 0;
  while (i < n && (s[i] & 0x80) == 0) i++;
  if (i == n) {
    if (!u16_reserve(out, n)) return 0;
    for (size_t k = 0; k < n; k++) out->buf[out->len++] = s[k];
    return 1;
  }
  // general UTF-8 decode, one code point at a time
  i = 0;
  while (i < n) {
    uint8_t ch = s[i];
    if (ch < 0x80) { if (!u16_push(out, ch)) return 0; i++; continue; }
    if ((ch & 0xE0) == 0xC0 && i + 1 < n) {
      uint32_t cp = ((ch & 0x1F) << 6) | (s[i + 1] & 0x3F);
      if (!u16_push(out, (uint16_t)cp)) return 0;
      i += 2; continue;
    }
    if ((ch & 0xF0) == 0xE0 && i + 2 < n) {
      uint32_t cp = ((ch & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
      if (!u16_push(out, (uint16_t)cp)) return 0;
      i += 3; continue;
    }
    if ((ch & 0xF8) == 0xF0 && i + 3 < n) {
      uint32_t cp = ((ch & 0x07) << 18) | ((s[i + 1] & 0x3F) << 12) | ((s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
      cp -= 0x10000;
      if (!u16_push(out, (uint16_t)(0xD800 + (cp >> 10)))) return 0;
      if (!u16_push(out, (uint16_t)(0xDC00 + (cp & 0x3FF)))) return 0;
      i += 4; continue;
    }
    return 0;
  }
  return 1;
}
// Decode a JSON string (c->p at '"') into UTF-16 code units. Returns 1 ok.
static int json_decode_string(Cur *c, U16Buf *out) {
  if (c->p >= c->end || *c->p != '"') return 0;
  c->p++;
  while (c->p < c->end) {
    const uint8_t *start = c->p;
    const uint8_t *q = start;
    while (q < c->end && *q != '"' && *q != '\\') q++;
    if (!json_append_utf8_run(out, start, (size_t)(q - start))) return 0;
    c->p = q;
    if (c->p >= c->end) return 0;
    if (*c->p == '"') { c->p++; return 1; }
    c->p++; // backslash
    if (c->p >= c->end) return 0;
    uint8_t e = *c->p++;
    switch (e) {
      case '"': if (!u16_push(out, '"')) return 0; break;
      case '\\': if (!u16_push(out, '\\')) return 0; break;
      case '/': if (!u16_push(out, '/')) return 0; break;
      case 'b': if (!u16_push(out, '\b')) return 0; break;
      case 'f': if (!u16_push(out, '\f')) return 0; break;
      case 'n': if (!u16_push(out, '\n')) return 0; break;
      case 'r': if (!u16_push(out, '\r')) return 0; break;
      case 't': if (!u16_push(out, '\t')) return 0; break;
      case 'u': {
        if (c->end - c->p < 4) return 0;
        int v = 0;
        for (int i = 0; i < 4; i++) { int h = hexval(c->p[i]); if (h < 0) return 0; v = v * 16 + h; }
        c->p += 4;
        if (!u16_push(out, (uint16_t)v)) return 0;
        break;
      }
      default: return 0;
    }
  }
  return 0; // unterminated
}
// Skip a JSON string (c->p at '"'), escape-aware. Returns 1 ok.
static int json_skip_string(Cur *c) {
  if (c->p >= c->end || *c->p != '"') return 0;
  c->p++;
  while (c->p < c->end) {
    uint8_t ch = *c->p++;
    if (ch == '\\') { if (c->p < c->end) c->p++; continue; }
    if (ch == '"') return 1;
  }
  return 0;
}
// Skip any JSON value. Returns 1 ok.
static int json_skip_value(Cur *c) {
  skip_ws(c);
  if (c->p >= c->end) return 0;
  uint8_t ch = *c->p;
  if (ch == '"') return json_skip_string(c);
  if (ch == '{') {
    c->p++;
    skip_ws(c);
    if (c->p < c->end && *c->p == '}') { c->p++; return 1; }
    while (1) {
      skip_ws(c);
      if (!json_skip_string(c)) return 0;
      skip_ws(c);
      if (c->p >= c->end || *c->p != ':') return 0;
      c->p++;
      if (!json_skip_value(c)) return 0;
      skip_ws(c);
      if (c->p < c->end && *c->p == ',') { c->p++; continue; }
      if (c->p < c->end && *c->p == '}') { c->p++; return 1; }
      return 0;
    }
  }
  if (ch == '[') {
    c->p++;
    skip_ws(c);
    if (c->p < c->end && *c->p == ']') { c->p++; return 1; }
    while (1) {
      if (!json_skip_value(c)) return 0;
      skip_ws(c);
      if (c->p < c->end && *c->p == ',') { c->p++; continue; }
      if (c->p < c->end && *c->p == ']') { c->p++; return 1; }
      return 0;
    }
  }
  // number / true / false / null: consume until delimiter
  while (c->p < c->end) {
    uint8_t d = *c->p;
    if (d == ',' || d == '}' || d == ']' || d == ' ' || d == '\t' || d == '\n' || d == '\r') break;
    c->p++;
  }
  return 1;
}

// Append a patch (UTF-16) as a JSON string (UTF-8 bytes) into out.
static int json_escape_patch(U8Buf *out, const uint16_t *s, size_t n) {
  static const char hexd[] = "0123456789abcdef";
  if (!u8_push(out, '"')) return 0;
  size_t i = 0;
  while (i < n) {
    // raw run of plain ASCII (printable, not '"' or '\\')
    size_t j = i;
    while (j < n) {
      uint16_t c = s[j];
      if (c < 0x20 || c >= 0x7F || c == '"' || c == '\\') break;
      j++;
    }
    if (j > i) {
      if (!u8_reserve(out, j - i)) return 0;
      for (size_t k = i; k < j; k++) out->buf[out->len++] = (uint8_t)s[k];
      i = j;
    }
    if (i >= n) break;
    uint16_t c = s[i];
    if (c == '"') { if (!u8_append(out, "\\\"", 2)) return 0; }
    else if (c == '\\') { if (!u8_append(out, "\\\\", 2)) return 0; }
    else if (c == '\n') { if (!u8_append(out, "\\n", 2)) return 0; }
    else if (c == '\r') { if (!u8_append(out, "\\r", 2)) return 0; }
    else if (c == '\t') { if (!u8_append(out, "\\t", 2)) return 0; }
    else if (c == '\b') { if (!u8_append(out, "\\b", 2)) return 0; }
    else if (c == '\f') { if (!u8_append(out, "\\f", 2)) return 0; }
    else if (c < 0x20) {
      char esc[7] = {'\\','u','0','0', hexd[(c >> 4) & 0xF], hexd[c & 0xF], 0};
      if (!u8_append(out, esc, 6)) return 0;
    }
    else if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
      uint32_t cp = 0x10000 + ((uint32_t)(c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
      uint8_t b4[4] = { (uint8_t)(0xF0 | (cp >> 18)), (uint8_t)(0x80 | ((cp >> 12) & 0x3F)),
                        (uint8_t)(0x80 | ((cp >> 6) & 0x3F)), (uint8_t)(0x80 | (cp & 0x3F)) };
      if (!u8_append(out, b4, 4)) return 0;
      i++;
    }
    else if (c < 0x800) {
      uint8_t b2[2] = { (uint8_t)(0xC0 | (c >> 6)), (uint8_t)(0x80 | (c & 0x3F)) };
      if (!u8_append(out, b2, 2)) return 0;
    }
    else if (c >= 0xD800 && c <= 0xDFFF) { // lone surrogate: \uXXXX
      char esc[7] = {'\\','u', hexd[(c >> 12) & 0xF], hexd[(c >> 8) & 0xF], hexd[(c >> 4) & 0xF], hexd[c & 0xF], 0};
      if (!u8_append(out, esc, 6)) return 0;
    }
    else {
      uint8_t b3[3] = { (uint8_t)(0xE0 | (c >> 12)), (uint8_t)(0x80 | ((c >> 6) & 0x3F)), (uint8_t)(0x80 | (c & 0x3F)) };
      if (!u8_append(out, b3, 3)) return 0;
    }
    i++;
  }
  if (!u8_push(out, '"')) return 0;
  return 1;
}

// Parse one case object member key (short ASCII string) into buf (NUL-terminated).
static int json_key(Cur *c, char *buf, size_t bufCap) {
  U16Buf tmp = {0};
  if (!json_decode_string(c, &tmp)) { free(tmp.buf); return 0; }
  size_t n = tmp.len < bufCap - 1 ? tmp.len : bufCap - 1;
  for (size_t i = 0; i < n; i++) buf[i] = (char)tmp.buf[i];
  buf[n] = 0;
  free(tmp.buf);
  return 1;
}

static napi_value RunAll(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1)
    return throw_err(env, "runAll: expected a Buffer");
  bool isBuf = false;
  if (napi_is_buffer(env, argv[0], &isBuf) != napi_ok || !isBuf)
    return throw_err(env, "runAll: expected a Buffer");
  void *data = NULL; size_t len = 0;
  if (napi_get_buffer_info(env, argv[0], &data, &len) != napi_ok)
    return throw_err(env, "runAll: bad Buffer");
  Cur c = { (const uint8_t*)data, (const uint8_t*)data + len };
  U8Buf out = {0};

  int ok = 0;
  skip_ws(&c);
  if (c.p >= c.end || *c.p != '[') goto done;
  c.p++;
  if (!u8_push(&out, '[')) goto done;
  int first = 1;
  while (1) {
    skip_ws(&c);
    if (c.p < c.end && *c.p == ']') { c.p++; break; }
    if (c.p >= c.end || *c.p != '{') goto done;
    c.p++;
    U16Buf oldS = {0}, newS = {0};
    int haveOld = 0, haveNew = 0;
    skip_ws(&c);
    if (c.p < c.end && *c.p == '}') { c.p++; }
    else {
      while (1) {
        char key[32];
        skip_ws(&c);
        if (!json_key(&c, key, sizeof key)) { free(oldS.buf); free(newS.buf); goto done; }
        skip_ws(&c);
        if (c.p >= c.end || *c.p != ':') { free(oldS.buf); free(newS.buf); goto done; }
        c.p++;
        skip_ws(&c);
        if (strcmp(key, "input") == 0) {
          if (c.p >= c.end || *c.p != '{') { free(oldS.buf); free(newS.buf); goto done; }
          c.p++;
          skip_ws(&c);
          if (c.p < c.end && *c.p == '}') { c.p++; }
          else {
            while (1) {
              char k2[32];
              skip_ws(&c);
              if (!json_key(&c, k2, sizeof k2)) { free(oldS.buf); free(newS.buf); goto done; }
              skip_ws(&c);
              if (c.p >= c.end || *c.p != ':') { free(oldS.buf); free(newS.buf); goto done; }
              c.p++;
              skip_ws(&c);
              if (strcmp(k2, "old") == 0) {
                if (!json_decode_string(&c, &oldS)) { free(oldS.buf); free(newS.buf); goto done; }
                haveOld = 1;
              } else if (strcmp(k2, "new") == 0) {
                if (!json_decode_string(&c, &newS)) { free(oldS.buf); free(newS.buf); goto done; }
                haveNew = 1;
              } else {
                if (!json_skip_value(&c)) { free(oldS.buf); free(newS.buf); goto done; }
              }
              skip_ws(&c);
              if (c.p < c.end && *c.p == ',') { c.p++; continue; }
              if (c.p < c.end && *c.p == '}') { c.p++; break; }
              free(oldS.buf); free(newS.buf); goto done;
            }
          }
        } else {
          if (!json_skip_value(&c)) { free(oldS.buf); free(newS.buf); goto done; }
        }
        skip_ws(&c);
        if (c.p < c.end && *c.p == ',') { c.p++; continue; }
        if (c.p < c.end && *c.p == '}') { c.p++; break; }
        free(oldS.buf); free(newS.buf); goto done;
      }
    }
    if (!haveOld || !haveNew) { free(oldS.buf); free(newS.buf); goto done; }
    U16Buf *patch = diff_patch(oldS.buf, oldS.len, newS.buf, newS.len);
    free(oldS.buf); free(newS.buf);
    if (!patch) goto done;
    if (!first) { if (!u8_push(&out, ',')) { free(patch->buf); free(patch); goto done; } }
    first = 0;
    if (!json_escape_patch(&out, patch->buf, patch->len)) { free(patch->buf); free(patch); goto done; }
    free(patch->buf); free(patch);
    skip_ws(&c);
    if (c.p < c.end && *c.p == ',') { c.p++; continue; }
    if (c.p < c.end && *c.p == ']') { c.p++; break; }
    goto done;
  }
  if (!u8_push(&out, ']')) goto done;
  ok = 1;
done:;
  if (!ok) { free(out.buf); return throw_err(env, "runAll: could not parse cases.json"); }
  napi_value res;
  napi_status st = napi_create_buffer_copy(env, out.len, out.buf, NULL, &res);
  free(out.buf);
  if (st != napi_ok) return throw_err(env, "runAll: out of memory");
  return res;
}

NAPI_MODULE_INIT() {
  napi_value diffFn, runAllFn;
  napi_create_function(env, "diff", NAPI_AUTO_LENGTH, Diff, NULL, &diffFn);
  napi_create_function(env, "runAll", NAPI_AUTO_LENGTH, RunAll, NULL, &runAllFn);
  napi_set_named_property(env, exports, "diff", diffFn);
  napi_set_named_property(env, exports, "runAll", runAllFn);
  return exports;
}
