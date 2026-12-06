#include "evm.h"
struct Chunk {
  Chunk *next;
  size_t used, size;
  _Alignas(64) B data[];
};
void *alloc(Arena *a, size_t n) {
  if (n > SIZE_MAX - 128)
    abort();
  n = (n + 63) & ~(size_t)63;
  Chunk *c = a->head;
  if (!c || n > c->size - c->used) {
    size_t size = n > 65536 ? n : 65536;
    c = aligned_alloc(64, sizeof(*c) + size);
    if (!c)
      abort();
    c->next = a->head;
    c->used = 0;
    c->size = size;
    a->head = c;
  }
  void *p = c->data + c->used;
  c->used += n;
  return p;
}
void clear(Arena *a) {
  while (a->head) {
    Chunk *c = a->head;
    a->head = c->next;
    free(c);
  }
}
Bytes dupbytes(Arena *a, const void *p, size_t n) {
  B *b = alloc(a, n);
  if (n)
    memcpy(b, p, n);
  return SPAN(b, n);
}
U load(const B *p, size_t n) {
  if (n == 32) {
    uint256_t v;
    for (int i = 0; i < 4; i++) {
      uint64_t limb;
      memcpy(&limb, p + 8 * i, 8);
      v.limbs[3 - i] = __builtin_bswap64(limb);
    }
    return v.x;
  }
  U x = 0;
  for (size_t i = 0; i < n; i++)
    x = x << 8 | p[i];
  return x;
}
void store(B *p, U x) {
  uint256_t t = {x};
  for (int i = 0; i < 4; i++) {
    uint64_t v = __builtin_bswap64(t.limbs[3 - i]);
    memcpy(p + i * 8, &v, 8);
  }
}
int clz(U x) {
  uint256_t t = {x};
  for (int i = 3; i >= 0; i--)
    if (t.limbs[i])
      return (3 - i) * 64 + __builtin_clzll(t.limbs[i]);
  return 256;
}
U divide(U x, U y, bool rem) {
  if (!y)
    return 0;
  if ((x | y) <= UINT64_MAX)
    return rem ? (uint64_t)x % (uint64_t)y : (uint64_t)x / (uint64_t)y;
  if (x < y)
    return rem ? x : 0;
  typedef unsigned __int128 Wide;
  uint256_t a = {x}, b = {y}, q = {0}, r = {0};
  int n = 4 - clz(y) / 64, m = 4 - clz(x) / 64;
  if (n == 1) {
    uint64_t carry = 0;
    for (int j = m - 1; j >= 0; j--) {
      Wide pair = ((Wide)carry << 64) | a.limbs[j];
      q.limbs[j] = pair / b.limbs[0];
      carry = pair % b.limbs[0];
    }
    return rem ? carry : q.x;
  }
  // Knuth D. Normalize so the high divisor limb is at least 2^63.
  unsigned shift = __builtin_clzll(b.limbs[n - 1]);
  uint64_t u[5] = {0}, v[4] = {0};
  for (int i = 0; i < m; i++) {
    Wide t = (Wide)a.limbs[i] << shift;
    u[i] |= (uint64_t)t;
    u[i + 1] = t >> 64;
  }
  b.x <<= shift;
  memcpy(v, b.limbs, sizeof(v));
  for (int j = m - n; j >= 0; j--) {
    Wide pair = ((Wide)u[j + n] << 64) | u[j + n - 1];
    uint64_t digit =
        u[j + n] == v[n - 1] ? UINT64_MAX : (uint64_t)(pair / v[n - 1]);
    Wide residue = pair - (Wide)digit * v[n - 1];
    while (residue <= UINT64_MAX &&
           (Wide)digit * v[n - 2] > ((residue << 64) | u[j + n - 2])) {
      digit--;
      residue += v[n - 1];
    }
    uint64_t borrow = 0;
    for (int i = 0; i < n; i++) {
      Wide t = (Wide)digit * v[i] + borrow;
      borrow = (t >> 64) + (u[j + i] < (uint64_t)t);
      u[j + i] -= (uint64_t)t;
    }
    if (u[j + n] < borrow) {
      digit--;
      uint64_t carry = 0;
      for (int i = 0; i < n; i++) {
        Wide sum = (Wide)u[j + i] + v[i] + carry;
        u[j + i] = sum;
        carry = sum >> 64;
      }
    }
    q.limbs[j] = digit;
  }
  memcpy(r.limbs, u, sizeof(r.limbs[0]) * n);
  return rem ? r.x >> shift : q.x;
}
U modular(U x, U y, U m, bool mul) {
  if (!m)
    return 0;
  if ((x | y | m) <= UINT64_MAX) {
    unsigned __int128 a = (uint64_t)x;
    return (mul ? a * (uint64_t)y : a + (uint64_t)y) % (uint64_t)m;
  }
  uint256_t a = {x}, b = {y}, d = {m}, r = {0};
  mp_limb_t t[8] = {0}, q[8];
  if (mul)
    mpn_mul_n(t, a.limbs, b.limbs, 4);
  else
    t[4] = mpn_add_n(t, a.limbs, b.limbs, 4);
  mpn_tdiv_qr(q, r.limbs, 0, t, 8, d.limbs, 4 - clz(m) / 64);
  return r.x;
}
static int digit(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  c |= 32;
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  fprintf(stderr, "bad hex digit %d\n", c);
  exit(2);
}
U hex(const char *s) {
  U v = 0;
  if (!s)
    return 0;
  if (*s == '0' && (s[1] | 32) == 'x')
    s += 2;
  while (*s)
    v = v << 4 | digit(*s++);
  return v;
}
Bytes decode(Arena *a, const char *s) {
  if (!s)
    return (Bytes){0};
  if (*s == '0' && (s[1] | 32) == 'x')
    s += 2;
  size_t n = strlen(s);
  B *b = alloc(a, (n + 1) / 2);
  size_t i = 0;
  if (n % 2)
    b[i++] = digit(*s++);
  while (*s) {
    b[i++] = digit(*s) * 16 + digit(s[1]);
    s += 2;
  }
  return SPAN(b, i);
}
void printhex(Bytes b) {
  printf("0x");
  for (size_t i = 0; i < b.n; i++)
    printf("%02x", b.p[i]);
}
#define ROT(x, k) (((x) << (k)) | ((x) >> (64 - (k))))
static void permute(uint64_t *s) {
  static const uint64_t rc[] = {1,
                                0x8082,
                                0x800000000000808a,
                                0x8000000080008000,
                                0x808b,
                                0x80000001,
                                0x8000000080008081,
                                0x8000000000008009,
                                0x8a,
                                0x88,
                                0x80008009,
                                0x8000000a,
                                0x8000808b,
                                0x800000000000008b,
                                0x8000000000008089,
                                0x8000000000008003,
                                0x8000000000008002,
                                0x8000000000000080,
                                0x800a,
                                0x800000008000000a,
                                0x8000000080008081,
                                0x8000000000008080,
                                0x80000001,
                                0x8000000080008008};
  static const int rot[] = {1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
                            27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44},
                   pi[] = {10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
                           15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1};
  for (int r = 0; r < 24; r++) {
    uint64_t c[5];
    for (int i = 0; i < 5; i++)
      c[i] = s[i] ^ s[i + 5] ^ s[i + 10] ^ s[i + 15] ^ s[i + 20];
    for (int i = 0; i < 5; i++) {
      uint64_t d = c[(i + 4) % 5] ^ ROT(c[(i + 1) % 5], 1);
      for (int j = i; j < 25; j += 5)
        s[j] ^= d;
    }
    uint64_t t = s[1];
    for (int i = 0; i < 24; i++) {
      uint64_t v = s[pi[i]];
      s[pi[i]] = ROT(t, rot[i]);
      t = v;
    }
    for (int j = 0; j < 25; j += 5) {
      memcpy(c, s + j, 40);
      for (int i = 0; i < 5; i++)
        s[j + i] = c[i] ^ (~c[(i + 1) % 5] & c[(i + 2) % 5]);
    }
    s[0] ^= rc[r];
  }
}
U keccak(const void *data, size_t n) {
  uint64_t s[25] = {0};
  B *b = (B *)s;
  const B *p = data;
  while (n >= 136) {
    for (int i = 0; i < 136; i++)
      b[i] ^= p[i];
    permute(s);
    p += 136;
    n -= 136;
  }
  for (size_t i = 0; i < n; i++)
    b[i] ^= p[i];
  b[n] ^= 1;
  b[135] ^= 128;
  permute(s);
  return load(b, 32);
}
static size_t hash(U k) {
  uint256_t v = {k};
  uint64_t h = v.limbs[0] ^ v.limbs[1] ^ v.limbs[2] ^ v.limbs[3];
  h = (h ^ (h >> 32)) * 0xd6e8feb86659fd93ULL;
  return h ^ (h >> 32);
}
Account *account(World *w, U addr) {
  addr &= MASK;
  Account **p = w->accounts + (hash(addr) & 1023);
  for (Account *a = *p; a; a = a->next)
    if (a->addr == addr)
      return a;
  Account *a = alloc(&w->arena, sizeof(*a));
  *a = (Account){.addr = addr, .next = *p};
  return *p = a;
}
// Robin Hood probing moves pointers only. Journal entries keep stable slot
// addresses.
static void insert(Account *a, Slot *s) {
  size_t mask = a->cap - 1, i = hash(s->k) & mask, distance = 0;
  while (a->table[i]) {
    Slot *other = a->table[i];
    size_t theirs = (i - hash(other->k)) & mask;
    if (theirs < distance) {
      a->table[i] = s;
      s = other;
      distance = theirs;
    }
    i = (i + 1) & mask;
    distance++;
  }
  a->table[i] = s;
}
Slot *slot(World *w, Account *a, U k) {
  if (a->cap) {
    size_t mask = a->cap - 1, i = hash(k) & mask;
    while (a->table[i]) {
      Slot *s = a->table[i];
      if (s->k == k)
        return s;
      i = (i + 1) & mask;
    }
  }
  if (a->count * 4 >= a->cap * 3) {
    Slot **old = a->table;
    size_t n = a->cap;
    a->cap = n ? 2 * n : 8;
    a->table = alloc(&w->arena, a->cap * sizeof(Slot *));
    memset(a->table, 0, a->cap * sizeof(Slot *));
    for (size_t i = 0; i < n; i++)
      if (old[i])
        insert(a, old[i]);
  }
  Slot *s = alloc(&w->arena, sizeof(Slot));
  *s = (Slot){.k = k};
  insert(a, s);
  a->count++;
  return s;
}
// Index checkpoints survive growth of the contiguous journal.
struct Undo {
  void *p;
  B bytes[32];
  B n;
};
void save(World *w, void *p, size_t n) {
  if (n > 32)
    abort();
  if (w->undo == w->journal_capacity) {
    w->journal_capacity = w->undo ? 2 * w->undo : 16;
    Undo *next = alloc(&w->arena, w->journal_capacity * sizeof(Undo));
    if (w->undo)
      memcpy(next, w->journal, w->undo * sizeof(Undo));
    w->journal = next;
  }
  Undo *u = &w->journal[w->undo++];
  u->p = p;
  u->n = n;
  memcpy(u->bytes, p, n);
}
void revert(World *w, size_t mark) {
  while (w->undo > mark) {
    Undo *u = &w->journal[--w->undo];
    memcpy(u->p, u->bytes, u->n);
  }
}
