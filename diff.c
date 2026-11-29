// diff.c — native implementation of makefun-diff 1.0.0, mirroring solve.js (v1)
// exactly: LIS anchors (unique lines) + exact trace-Myers gaps + reference patch.
// All text is UTF-16 code units (uint16_t), matching JS string semantics.
// Lines are spans that include their trailing '\n' when present; a bare final
// line is a span without it, so span identity == line identity (incl. bare).
#include <node_api.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define KEEP 0
#define DEL 1
#define INS 2

#include "diff-internal.h"

// ---------------- lines ----------------
typedef struct { const uint16_t *ptr; uint32_t len; } Span;

// Split text into line spans (each includes trailing '\n' when present).
// Returns count; *out is malloc'd (or NULL when count==0).
static size_t split_lines(const uint16_t *t, size_t n, Span **out) {
  if (n == 0) { *out = NULL; return 0; }
  size_t cap = 64, cnt = 0;
  Span *sp = (Span*)malloc(cap * sizeof(Span));
  if (!sp) return 0;
  size_t start = 0;
  for (size_t i = 0; i < n; i++) {
    if (t[i] == '\n') {
      if (cnt == cap) { cap *= 2; Span *np = (Span*)realloc(sp, cap * sizeof(Span)); if (!np) { free(sp); return 0; } sp = np; }
      sp[cnt].ptr = t + start; sp[cnt].len = (uint32_t)(i + 1 - start); cnt++;
      start = i + 1;
    }
  }
  if (start < n) {
    if (cnt == cap) { cap *= 2; Span *np = (Span*)realloc(sp, cap * sizeof(Span)); if (!np) { free(sp); return 0; } sp = np; }
    sp[cnt].ptr = t + start; sp[cnt].len = (uint32_t)(n - start); cnt++;
  }
  *out = sp;
  return cnt;
}

// ---------------- intern (hash table over spans) ----------------
static uint64_t hash_span(const uint16_t *p, uint32_t len) {
  uint64_t h = 1469598103934665603ULL ^ (uint64_t)len;
  const uint8_t *b = (const uint8_t*)p;
  size_t nbytes = (size_t)len * 2, i = 0;
  for (; i + 8 <= nbytes; i += 8) {
    uint64_t w; memcpy(&w, b + i, 8);
    h ^= w; h *= 1099511628211ULL;
  }
  for (; i < nbytes; i++) { h ^= b[i]; h *= 1099511628211ULL; }
  h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33;
  return h;
}

typedef struct {
  uint64_t hash; const uint16_t *ptr; uint32_t len; int32_t id; uint8_t used;
} HEntry;

typedef struct {
  HEntry *tab; size_t cap; // power of two
  int32_t *cntA, *cntB, *posB; size_t cntCap;
  int32_t nextId;
} Intern;

static int intern_init(Intern *in, size_t need) {
  size_t cap = 16;
  while (cap < need * 2) cap *= 2;
  in->tab = (HEntry*)calloc(cap, sizeof(HEntry));
  if (!in->tab) return 0;
  in->cap = cap;
  in->cntCap = 64;
  in->cntA = (int32_t*)calloc(64, sizeof(int32_t));
  in->cntB = (int32_t*)calloc(64, sizeof(int32_t));
  in->posB = (int32_t*)malloc(64 * sizeof(int32_t));
  if (!in->cntA || !in->cntB || !in->posB) return 0;
  for (size_t i = 0; i < 64; i++) in->posB[i] = -1;
  in->nextId = 0;
  return 1;
}
static void intern_free(Intern *in) {
  free(in->tab); free(in->cntA); free(in->cntB); free(in->posB);
}
static int intern_grow_counts(Intern *in, int32_t id) {
  if ((size_t)id < in->cntCap) return 1;
  size_t nc = in->cntCap;
  while (nc <= (size_t)id) nc *= 2;
  int32_t *na = (int32_t*)realloc(in->cntA, nc * sizeof(int32_t));
  int32_t *nb = (int32_t*)realloc(in->cntB, nc * sizeof(int32_t));
  int32_t *np = (int32_t*)realloc(in->posB, nc * sizeof(int32_t));
  if (!na || !nb || !np) return 0;
  for (size_t i = in->cntCap; i < nc; i++) { na[i] = 0; nb[i] = 0; np[i] = -1; }
  in->cntA = na; in->cntB = nb; in->posB = np; in->cntCap = nc;
  return 1;
}
// Look up span; insert with a fresh id when absent. Returns id or -1 on OOM.
static int32_t intern_lookup(Intern *in, const uint16_t *ptr, uint32_t len) {
  uint64_t h = hash_span(ptr, len);
  size_t mask = in->cap - 1;
  size_t i = (size_t)h & mask;
  while (1) {
    HEntry *e = &in->tab[i];
    if (!e->used) {
      int32_t id = in->nextId++;
      if (!intern_grow_counts(in, id)) return -1;
      e->used = 1; e->hash = h; e->ptr = ptr; e->len = len; e->id = id;
      return id;
    }
    if (e->hash == h && e->len == len && memcmp(e->ptr, ptr, (size_t)len * 2) == 0) return e->id;
    i = (i + 1) & mask;
  }
}

// ---------------- runs ----------------
typedef struct { int32_t kind; int32_t count; } Run;
typedef struct { Run *v; size_t len, cap; } Runs;
static int push_run(Runs *r, int32_t kind, int32_t count) {
  if (count <= 0) return 1;
  if (r->len > 0 && r->v[r->len - 1].kind == kind) { r->v[r->len - 1].count += count; return 1; }
  if (r->len == r->cap) {
    size_t nc = r->cap ? r->cap * 2 : 64;
    Run *nv = (Run*)realloc(r->v, nc * sizeof(Run));
    if (!nv) return 0;
    r->v = nv; r->cap = nc;
  }
  r->v[r->len].kind = kind; r->v[r->len].count = count; r->len++;
  return 1;
}

// ---------------- exact trace-Myers on id slices ----------------
typedef struct {
  int32_t *rows; // row d at rows + d*d, length 2d+1
  size_t cap;    // entries
} Trace;

static int trace_ensure(Trace *t, size_t need) {
  if (need <= t->cap) return 1;
  size_t nc = t->cap ? t->cap : 1024;
  while (nc < need) nc *= 2;
  int32_t *nr = (int32_t*)realloc(t->rows, nc * sizeof(int32_t));
  if (!nr) return 0;
  t->rows = nr; t->cap = nc; return 1;
}

// Append runs for the gap aIds[aOff..aOff+na) vs bIds[bOff..bOff+nb).
// Returns 1 on success, 0 on OOM. trace scratch reused across gaps.
static int gap_runs(const int32_t *aIds, size_t aOff, int32_t na,
                    const int32_t *bIds, size_t bOff, int32_t nb,
                    Runs *runs, Trace *tr) {
  if (na == 0) return push_run(runs, INS, nb);
  if (nb == 0) return push_run(runs, DEL, na);
  if (na == nb) {
    int same = 1;
    for (int32_t i = 0; i < na; i++) if (aIds[aOff + i] != bIds[bOff + i]) { same = 0; break; }
    if (same) return push_run(runs, KEEP, na);
  }
  int32_t maxD = na + nb;
  // d = 0
  if (!trace_ensure(tr, 1)) return 0;
  int32_t x = 0;
  while (x < na && x < nb && aIds[aOff + x] == bIds[bOff + x]) x++;
  tr->rows[0] = x;
  if (x >= na && x >= nb) return 1;
  int32_t D = -1, Kend = 0;
  for (int32_t d = 1; d <= maxD; d++) {
    size_t need = (size_t)(d + 1) * (d + 1);
    if (!trace_ensure(tr, need)) return 0;
    int32_t *row = tr->rows + (size_t)d * d;
    memset(row, -1, (size_t)(2 * d + 1) * sizeof(int32_t));
    int32_t *prev = tr->rows + (size_t)(d - 1) * (d - 1);
    int32_t prevLen = 2 * (d - 1) + 1;
    int done = 0;
    for (int32_t k = -d; k <= d; k += 2) {
      int32_t idx = k + d;
      int32_t di = k + d - 2; // index of prev[k-1]
      int32_t ii = k + d;     // index of prev[k+1]
      int32_t xDelPrev = (di >= 0 && di < prevLen) ? prev[di] : -1;
      int32_t xInsPrev = (ii >= 0 && ii < prevLen) ? prev[ii] : -1;
      int canDel = xDelPrev >= 0 && xDelPrev < na;
      int canIns = xInsPrev >= 0 && (xInsPrev - (k + 1)) < nb;
      if (!canDel && !canIns) { row[idx] = -1; continue; }
      int32_t xDelStart = canDel ? xDelPrev + 1 : -2;
      int32_t xInsStart = canIns ? xInsPrev : -2;
      int isDel = xDelStart >= xInsStart;
      int32_t xx = isDel ? xDelStart : xInsStart;
      int32_t yy = xx - k;
      while (xx < na && yy < nb && aIds[aOff + xx] == bIds[bOff + yy]) { xx++; yy++; }
      row[idx] = xx;
      if (xx >= na && yy >= nb) { D = d; Kend = k; done = 1; break; }
    }
    if (done) break;
  }
  if (D < 0) return 0; // no path (cannot happen)
  // reconstruct backwards into rev runs (small stack buffer, grows if needed)
  Run *rev = NULL; size_t revLen = 0, revCap = 0;
  int32_t xx = na, k = Kend;
  for (int32_t d = D; d >= 1; d--) {
    int32_t *prev = tr->rows + (size_t)(d - 1) * (d - 1);
    int32_t prevLen = 2 * (d - 1) + 1;
    int32_t di = k + d - 2, ii = k + d;
    int32_t xDelPrev = (di >= 0 && di < prevLen) ? prev[di] : -1;
    int32_t xInsPrev = (ii >= 0 && ii < prevLen) ? prev[ii] : -1;
    int canDel = xDelPrev >= 0 && xDelPrev < na;
    int canIns = xInsPrev >= 0 && (xInsPrev - (k + 1)) < nb;
    int32_t xDelStart = canDel ? xDelPrev + 1 : -2;
    int32_t xInsStart = canIns ? xInsPrev : -2;
    int isDel = xDelStart >= xInsStart;
    int32_t xStart = isDel ? xDelStart : xInsStart;
    int32_t snake = xx - xStart;
    if (revLen + 2 > revCap) {
      size_t nc = revCap ? revCap * 2 : 16;
      Run *nr = (Run*)realloc(rev, nc * sizeof(Run));
      if (!nr) { free(rev); return 0; }
      rev = nr; revCap = nc;
    }
    if (snake > 0) { rev[revLen].kind = KEEP; rev[revLen].count = snake; revLen++; }
    rev[revLen].kind = isDel ? DEL : INS; rev[revLen].count = 1; revLen++;
    if (isDel) { xx = xStart - 1; k = k - 1; } else { xx = xStart; k = k + 1; }
  }
  if (xx > 0) {
    if (revLen + 1 > revCap) {
      Run *nr = (Run*)realloc(rev, (revCap + 1) * sizeof(Run));
      if (!nr) { free(rev); return 0; }
      rev = nr; revCap++;
    }
    rev[revLen].kind = KEEP; rev[revLen].count = xx; revLen++;
  }
  int ok = 1;
  for (size_t i = revLen; i-- > 0;) if (!push_run(runs, rev[i].kind, rev[i].count)) { ok = 0; break; }
  free(rev);
  return ok;
}

// ---------------- the diff itself ----------------
// Returns malloc'd U16Buf (caller frees .buf), or NULL on OOM.
U16Buf *diff_patch(const uint16_t *oldT, size_t oldN, const uint16_t *newT, size_t newN) {
  U16Buf *out = (U16Buf*)calloc(1, sizeof(U16Buf));
  if (!out) return NULL;
  Span *aSp = NULL, *bSp = NULL;
  size_t n = split_lines(oldT, oldN, &aSp);
  size_t m = split_lines(newT, newN, &bSp);
  if ((oldN > 0 && !aSp) || (newN > 0 && !bSp)) goto fail;
  // identical fast path
  if (oldN == newN && (oldN == 0 || memcmp(oldT, newT, oldN * 2) == 0)) {
    char hdr[128];
    snprintf(hdr, sizeof hdr, "makefun-diff/1 old=%zu new=%zu hunks=0 deleted=0 inserted=0\n", n, n);
    if (!u16_ascii(out, hdr)) goto fail;
    free(aSp); free(bSp);
    return out;
  }
  {
    Intern in;
    if (!intern_init(&in, n + m + 1)) goto fail;
    int32_t *aIds = NULL, *bIds = NULL;
    aIds = (int32_t*)malloc((n ? n : 1) * sizeof(int32_t));
    bIds = (int32_t*)malloc((m ? m : 1) * sizeof(int32_t));
    if (!aIds || !bIds) { free(aIds); free(bIds); intern_free(&in); goto fail; }
    int oom = 0;
    for (size_t i = 0; i < n; i++) {
      int32_t id = intern_lookup(&in, aSp[i].ptr, aSp[i].len);
      if (id < 0) { oom = 1; break; }
      aIds[i] = id; in.cntA[id]++;
    }
    for (size_t j = 0; !oom && j < m; j++) {
      int32_t id = intern_lookup(&in, bSp[j].ptr, bSp[j].len);
      if (id < 0) { oom = 1; break; }
      bIds[j] = id;
      int32_t cb = in.cntB[id];
      if (cb == 0) in.posB[id] = (int32_t)j;
      else if (cb == 1) in.posB[id] = -1;
      in.cntB[id] = cb + 1;
    }
    if (oom) { free(aIds); free(bIds); intern_free(&in); goto fail; }
    int32_t prefix = 0;
    while (prefix < (int32_t)n && prefix < (int32_t)m && aIds[prefix] == bIds[prefix]) prefix++;
    int32_t suffix = 0;
    while (suffix < (int32_t)n - prefix && suffix < (int32_t)m - prefix &&
           aIds[n - 1 - suffix] == bIds[m - 1 - suffix]) suffix++;
    int32_t a0 = prefix, a1 = (int32_t)n - suffix, b0 = prefix, b1 = (int32_t)m - suffix;
    int32_t na = a1 - a0, nb = b1 - b0;
    Runs runs = {0};
    Trace tr = {0};
    int ok = 1;
    if (prefix > 0) ok = push_run(&runs, KEEP, prefix);
    if (ok && na > 0 && nb > 0) {
      // pairs of unique lines in the middle
      int32_t np = 0;
      int32_t *pairI = (int32_t*)malloc((na > 0 ? na : 1) * sizeof(int32_t));
      int32_t *pairJ = (int32_t*)malloc((na > 0 ? na : 1) * sizeof(int32_t));
      if (!pairI || !pairJ) { free(pairI); free(pairJ); ok = 0; }
      else {
        for (int32_t i = a0; i < a1; i++) {
          int32_t id = aIds[i];
          if (in.cntA[id] == 1 && in.cntB[id] == 1) {
            int32_t j = in.posB[id];
            if (j >= b0 && j < b1) { pairI[np] = i - a0; pairJ[np] = j - b0; np++; }
          }
        }
        // LIS (patience, strictly increasing j)
        int32_t *tails = (int32_t*)malloc((np > 0 ? np : 1) * sizeof(int32_t));
        int32_t *pred = (int32_t*)malloc((np > 0 ? np : 1) * sizeof(int32_t));
        if (!tails || !pred) { free(tails); free(pred); ok = 0; }
        else {
          int32_t nt = 0;
          for (int32_t p = 0; p < np; p++) {
            int32_t v = pairJ[p];
            int32_t lo = 0, hi = nt;
            while (lo < hi) { int32_t mid = (lo + hi) >> 1; if (pairJ[tails[mid]] < v) lo = mid + 1; else hi = mid; }
            pred[p] = lo > 0 ? tails[lo - 1] : -1;
            if (lo == nt) tails[nt++] = p; else tails[lo] = p;
          }
          // reconstruct anchors into (ai,aj) arrays (reversed then forward)
          int32_t *ancI = (int32_t*)malloc((nt > 0 ? nt : 1) * sizeof(int32_t));
          int32_t *ancJ = (int32_t*)malloc((nt > 0 ? nt : 1) * sizeof(int32_t));
          if (!ancI || !ancJ) { free(ancI); free(ancJ); ok = 0; }
          else {
            int32_t na2 = 0;
            int32_t cur = nt > 0 ? tails[nt - 1] : -1;
            while (cur != -1) { ancI[na2] = pairI[cur]; ancJ[na2] = pairJ[cur]; na2++; cur = pred[cur]; }
            // reverse anc arrays in place
            for (int32_t i = 0, j = na2 - 1; i < j; i++, j--) {
              int32_t t2 = ancI[i]; ancI[i] = ancI[j]; ancI[j] = t2;
              t2 = ancJ[i]; ancJ[i] = ancJ[j]; ancJ[j] = t2;
            }
            // filterAnchors: runs of >=2 consecutive pairs, offset within 16 of a neighbour run
            // compact kept anchors in place
            int32_t kept = 0;
            int32_t r = 0;
            while (r < na2) {
              int32_t s = r;
              while (r + 1 < na2 && ancI[r + 1] == ancI[r] + 1 && ancJ[r + 1] == ancJ[r] + 1) r++;
              int32_t e = r + 1; // [s,e)
              int32_t runLen = e - s;
              int32_t off = ancJ[s] - ancI[s];
              int keep = 0;
              if (runLen >= 2) {
                if (s == 0 && e == na2) keep = 1; // single run
                else {
                  // neighbour offsets: previous run's offset, next run's offset
                  int32_t prevOff = 0, nextOff = 0, hasPrev = 0, hasNext = 0;
                  if (s > 0) {
                    // previous run ends at s; its start is the last index before s not consecutive
                    int32_t ps = s - 1;
                    while (ps > 0 && ancI[ps] == ancI[ps - 1] + 1 && ancJ[ps] == ancJ[ps - 1] + 1) ps--;
                    prevOff = ancJ[ps] - ancI[ps]; hasPrev = 1;
                  }
                  if (e < na2) {
                    int32_t ns = e;
                    // next run's start is e; its offset is ancJ[e]-ancI[e]
                    nextOff = ancJ[ns] - ancI[ns]; hasNext = 1;
                  }
                  int nearPrev = hasPrev && (off - prevOff <= 16 && off - prevOff >= -16);
                  int nearNext = hasNext && (off - nextOff <= 16 && off - nextOff >= -16);
                  if (nearPrev || nearNext) keep = 1;
                }
              }
              if (keep) {
                for (int32_t t = s; t < e; t++) { ancI[kept] = ancI[t]; ancJ[kept] = ancJ[t]; kept++; }
              }
              r = e;
            }
            int32_t pa = 0, pb = 0;
            for (int32_t t = 0; t <= kept && ok; t++) {
              int32_t ai = t < kept ? ancI[t] : na;
              int32_t aj = t < kept ? ancJ[t] : nb;
              if (!gap_runs(aIds, a0 + pa, ai - pa, bIds, b0 + pb, aj - pb, &runs, &tr)) ok = 0;
              if (t < kept) { if (!push_run(&runs, KEEP, 1)) ok = 0; pa = ai + 1; pb = aj + 1; }
            }
            free(ancI); free(ancJ);
          }
          free(tails); free(pred);
        }
        free(pairI); free(pairJ);
      }
    } else if (ok && na == 0) {
      if (nb > 0) ok = push_run(&runs, INS, nb);
    } else if (ok && nb == 0) {
      if (na > 0) ok = push_run(&runs, DEL, na);
    }
    if (ok && suffix > 0) ok = push_run(&runs, KEEP, suffix);
    free(tr.rows);
    if (ok) {
      // build patch from runs (mirror buildPatch)
      typedef struct { int32_t o, p, dels, ins; } Change;
      Change *changes = NULL; size_t nch = 0, chCap = 0;
      int32_t o = 0, p = 0, deleted = 0, inserted = 0;
      for (size_t ri = 0; ri < runs.len && ok; ri++) {
        Run *rr = &runs.v[ri];
        if (rr->kind == KEEP) { o += rr->count; p += rr->count; continue; }
        Change *c = NULL;
        if (nch > 0) {
          Change *last = &changes[nch - 1];
          if (last->o + last->dels == o && last->p + last->ins == p) c = last;
        }
        if (!c) {
          if (nch == chCap) {
            size_t nc = chCap ? chCap * 2 : 16;
            Change *nv = (Change*)realloc(changes, nc * sizeof(Change));
            if (!nv) { ok = 0; break; }
            changes = nv; chCap = nc;
          }
          c = &changes[nch++]; c->o = o; c->p = p; c->dels = 0; c->ins = 0;
        }
        if (rr->kind == DEL) { c->dels += rr->count; o += rr->count; deleted += rr->count; }
        else { c->ins += rr->count; p += rr->count; inserted += rr->count; }
      }
      if (ok) {
        // hunks: changes grouped while gap <= 6 kept lines
        typedef struct { size_t start, count; } Hunk; // indices into changes
        Hunk *hunks = NULL; size_t nh = 0, hCap = 0;
        for (size_t ci = 0; ci < nch && ok; ci++) {
          Change *c = &changes[ci];
          if (nh > 0) {
            Hunk *h = &hunks[nh - 1];
            Change *prev = &changes[h->start + h->count - 1];
            if (c->o - (prev->o + prev->dels) <= 6) { h->count++; continue; }
          }
          if (nh == hCap) {
            size_t nc = hCap ? hCap * 2 : 8;
            Hunk *nv = (Hunk*)realloc(hunks, nc * sizeof(Hunk));
            if (!nv) { ok = 0; break; }
            hunks = nv; hCap = nc;
          }
          hunks[nh].start = ci; hunks[nh].count = 1; nh++;
        }
        if (ok) {
          char hdr[160];
          snprintf(hdr, sizeof hdr, "makefun-diff/1 old=%zu new=%zu hunks=%zu deleted=%d inserted=%d\n",
                   n, m, nh, deleted, inserted);
          ok = u16_ascii(out, hdr);
        }
        for (size_t hi = 0; hi < nh && ok; hi++) {
          Change *first = &changes[hunks[hi].start];
          Change *last = &changes[hunks[hi].start + hunks[hi].count - 1];
          int32_t oldStart = first->o - 3; if (oldStart < 0) oldStart = 0;
          int32_t newStart = first->p - (first->o - oldStart);
          int32_t after = (int32_t)n - (last->o + last->dels); if (after > 3) after = 3; if (after < 0) after = 0;
          int32_t oldEnd = last->o + last->dels + after;
          int32_t newEnd = last->p + last->ins + after;
          char hhdr[160];
          snprintf(hhdr, sizeof hhdr, "@ %d %d %d %d\n", oldStart + 1, oldEnd - oldStart, newStart + 1, newEnd - newStart);
          if (!u16_ascii(out, hhdr)) { ok = 0; break; }
          int32_t at = oldStart;
          for (size_t ci = hunks[hi].start; ci < hunks[hi].start + hunks[hi].count && ok; ci++) {
            Change *c = &changes[ci];
            for (; at < c->o && ok; at++) {
              if (!u16_push(out, '=')) { ok = 0; break; }
              if (!u16_append(out, aSp[at].ptr, aSp[at].len)) { ok = 0; break; }
              if (aSp[at].len == 0 || aSp[at].ptr[aSp[at].len - 1] != '\n') {
                if (!u16_ascii(out, "\n%\n")) { ok = 0; break; }
                }
            }
            for (int32_t i = 0; i < c->dels && ok; i++) {
              int32_t li = c->o + i;
              if (!u16_push(out, '-')) { ok = 0; break; }
              if (!u16_append(out, aSp[li].ptr, aSp[li].len)) { ok = 0; break; }
              if (aSp[li].len == 0 || aSp[li].ptr[aSp[li].len - 1] != '\n') {
                if (!u16_ascii(out, "\n%\n")) { ok = 0; break; }
                }
            }
            for (int32_t i = 0; i < c->ins && ok; i++) {
              int32_t li = c->p + i;
              if (!u16_push(out, '+')) { ok = 0; break; }
              if (!u16_append(out, bSp[li].ptr, bSp[li].len)) { ok = 0; break; }
              if (bSp[li].len == 0 || bSp[li].ptr[bSp[li].len - 1] != '\n') {
                if (!u16_ascii(out, "\n%\n")) { ok = 0; break; }
                }
            }
            at = c->o + c->dels;
          }
          for (; at < oldEnd && ok; at++) {
            if (!u16_push(out, '=')) { ok = 0; break; }
            if (!u16_append(out, aSp[at].ptr, aSp[at].len)) { ok = 0; break; }
            if (aSp[at].len == 0 || aSp[at].ptr[aSp[at].len - 1] != '\n') {
              if (!u16_ascii(out, "\n%\n")) { ok = 0; break; }
              }
          }
        }
        free(hunks);
      }
      free(changes);
    }
    free(runs.v);
    free(aIds); free(bIds);
    intern_free(&in);
    if (!ok) goto fail;
  }
  free(aSp); free(bSp);
  return out;
fail:
  free(aSp); free(bSp);
  free(out->buf); free(out);
  return NULL;
}
