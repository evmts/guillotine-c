#include "evm.h"
Bytes concat(Arena *a, Bytes *v, size_t n) {
  size_t len = 0;
  for (size_t i = 0; i < n; i++)
    len += v[i].n;
  B *p = alloc(a, len);
  size_t off = 0;
  for (size_t i = 0; i < n; i++) {
    if (v[i].n)
      memcpy(p + off, v[i].p, v[i].n);
    off += v[i].n;
  }
  return SPAN(p, len);
}
Bytes rlp(Arena *a, Bytes d, bool list) {
  if (!list && d.n == 1 && *d.p < 128)
    return dupbytes(a, d.p, 1);
  int base = list ? 192 : 128, k = 0;
  if (d.n >= 56)
    for (size_t n = d.n; n; n >>= 8)
      k++;
  B *p = alloc(a, 1 + k + d.n);
  p[0] = base + (k ? 55 + k : d.n);
  for (int i = 0; i < k; i++)
    p[k - i] = d.n >> (8 * i);
  if (d.n)
    memcpy(p + 1 + k, d.p, d.n);
  return SPAN(p, 1 + k + d.n);
}
Bytes integer(Arena *a, U v) {
  B p[32];
  store(p, v);
  int i = clz(v) / 8;
  return rlp(a, SPAN(p + i, 32 - i), false);
}
static Bytes list(Arena *a, Bytes *v, int n) {
  return rlp(a, concat(a, v, n), true);
}
U create_address(U from, U nonce) {
  Arena a = {0};
  B b[32];
  store(b, from);
  Bytes v[] = {rlp(&a, SPAN(b + 12, 20), false), integer(&a, nonce)};
  Bytes r = list(&a, v, 2);
  U x = keccak(r.p, r.n) & MASK;
  clear(&a);
  return x;
}
typedef struct {
  B key[32];
  Bytes val;
} Pair;
static int cmp(const void *a, const void *b) { return memcmp(a, b, 32); }
static int nib(Pair *p, int i) {
  return (p->key[i / 2] >> (i % 2 ? 0 : 4)) & 15;
}
static Bytes hashstr(Arena *a, U v) {
  B b[32];
  store(b, v);
  return rlp(a, SPAN(b, 32), false);
}
static Bytes node(Arena *a, Pair *p, size_t n, int depth) {
  int end = depth;
  while (end < 64 && nib(p, end) == nib(p + n - 1, end))
    end++;
  Bytes v[17], out;
  if (n == 1 || end > depth) {
    B key[33] = {0};
    int len = end - depth;
    key[0] = (n == 1 ? 32 : 0) + (len % 2 ? 16 : 0);
    for (int i = 0; i < len; i++) {
      int k = i + 2 - len % 2;
      key[k / 2] |= nib(p, depth + i) << (k % 2 ? 0 : 4);
    }
    v[0] = rlp(a, SPAN(key, 1 + len / 2), false);
    v[1] = n == 1 ? rlp(a, p->val, false) : node(a, p, n, end);
    out = list(a, v, 2);
  } else {
    size_t i = 0;
    Bytes empty = integer(a, 0);
    for (int j = 0; j < 16; j++) {
      size_t start = i;
      while (i < n && nib(p + i, depth) == j)
        i++;
      v[j] = i > start ? node(a, p + start, i - start, depth + 1) : empty;
    }
    v[16] = empty;
    out = list(a, v, 17);
  }
  if (depth && out.n >= 32)
    return hashstr(a, keccak(out.p, out.n));
  return out;
}
static U root(Arena *a, Pair *p, size_t n) {
  if (!n)
    return keccak("\x80", 1);
  qsort(p, n, sizeof(*p), cmp);
  Bytes b = node(a, p, n, 0);
  return keccak(b.p, b.n);
}
U state_root(World *w) {
  Arena tmp = {0};
  Arena *a = &tmp;
  size_t count = 0;
  for (int i = 0; i < 1024; i++)
    for (Account *x = w->accounts[i]; x; x = x->next)
      count += x->exists;
  Pair *p = alloc(a, count * sizeof(Pair));
  size_t n = 0;
  for (int i = 0; i < 1024; i++)
    for (Account *x = w->accounts[i]; x; x = x->next) {
      if (!x->exists || x->destroyed ||
          (w->fork >= Spurious && x->touched && !x->nonce && !x->balance &&
           !x->code.n))
        continue;
      Pair *s = alloc(a, x->count * sizeof(Pair));
      size_t m = 0;
      B b[32];
      for (size_t j = 0; j < x->cap; j++) {
        Slot *t = x->table[j];
        if (!t || !t->v)
          continue;
        store(b, t->k);
        store(s[m].key, keccak(b, 32));
        s[m++].val = integer(a, t->v);
      }
      Bytes v[] = {integer(a, x->nonce), integer(a, x->balance),
                   hashstr(a, root(a, s, m)),
                   hashstr(a, keccak(x->code.p, x->code.n))};
      store(b, x->addr);
      store(p[n].key, keccak(b + 12, 20));
      p[n++].val = list(a, v, 4);
    }
  U h = root(a, p, n);
  clear(a);
  return h;
}
