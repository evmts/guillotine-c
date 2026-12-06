#include "evm.h"
struct Chunk {
  Chunk *next;
  size_t used, size;
  _Alignas(64) B data[];
};
// Freed chunks stay mapped in a per-thread pool, one list per power-of-two
// size class. A new world reuses pages the last one already faulted in.
enum { CHUNK = 65536, CLASSES = 12, POOL_LIMIT = 64 << 20 };
static _Thread_local Chunk *pool[CLASSES];
static _Thread_local size_t pooled;
static Chunk *chunk(size_t n) {
  size_t size = CHUNK;
  int k = 0;
  while (size < n) {
    size <<= 1;
    k++;
  }
  Chunk *c;
  if (k < CLASSES && pool[k]) {
    c = pool[k];
    pool[k] = c->next;
    pooled -= size;
  } else {
    c = aligned_alloc(64, sizeof(*c) + size);
    if (!c)
      abort();
  }
  c->used = 0;
  c->size = size;
  return c;
}
void *alloc(Arena *a, size_t n) {
  if (n > SIZE_MAX / 4)
    abort();
  n = (n + 63) & ~(size_t)63;
  Chunk *c = a->head;
  if (!c || n > c->size - c->used) {
    Chunk *fresh = chunk(n);
    if (c && n >= CHUNK / 4) {
      // A large block gets its own chunk behind the head, which keeps
      // serving small requests.
      fresh->next = c->next;
      c->next = fresh;
    } else {
      fresh->next = c;
      a->head = fresh;
    }
    c = fresh;
  }
  void *p = c->data + c->used;
  c->used += n;
  return p;
}
void clear(Arena *a) {
  while (a->head) {
    Chunk *c = a->head;
    a->head = c->next;
    int k = __builtin_ctzll(c->size / CHUNK);
    if (k < CLASSES && pooled + c->size <= POOL_LIMIT) {
      c->next = pool[k];
      pool[k] = c;
      pooled += c->size;
    } else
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
  if (n <= 8) {
    uint64_t x = 0;
    for (size_t i = 0; i < n; i++)
      x = x << 8 | p[i];
    return x;
  }
  if (n > 32)
    abort();
  B wide[32] = {0};
  memcpy(wide + 32 - n, p, n);
  return load(wide, 32);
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
typedef unsigned __int128 Wide;
// Divide hi:lo by d. The caller guarantees hi < d, so the quotient fits.
static inline uint64_t div128(uint64_t hi, uint64_t lo, uint64_t d,
                              uint64_t *rem) {
#if defined(__x86_64__)
  uint64_t q, r;
  __asm__("divq %[d]" : "=a"(q), "=d"(r) : [d] "r"(d), "a"(lo), "d"(hi) : "cc");
  *rem = r;
  return q;
#else
  Wide pair = ((Wide)hi << 64) | lo;
  *rem = (uint64_t)(pair % d);
  return (uint64_t)(pair / d);
#endif
}
U divide_wide(U x, U y, bool rem) {
  if (!y)
    return 0;
  if ((x | y) <= UINT64_MAX)
    return rem ? (uint64_t)x % (uint64_t)y : (uint64_t)x / (uint64_t)y;
  if (x < y)
    return rem ? x : 0;
  uint256_t a = {x}, b = {y}, q = {0}, r = {0};
  int n = 4 - clz(y) / 64, m = 4 - clz(x) / 64;
  if (n == 1) {
    // Möller–Granlund division by an invariant limb: one divq builds the
    // reciprocal of the normalized divisor, then each quotient limb costs
    // two multiplications.
    unsigned shift = __builtin_clzll(b.limbs[0]);
    uint64_t d = b.limbs[0] << shift, unused,
             v = div128(~d, UINT64_MAX, d, &unused),
             carry = shift ? a.limbs[m - 1] >> (64 - shift) : 0;
    for (int j = m - 1; j >= 0; j--) {
      uint64_t low = a.limbs[j] << shift;
      if (shift && j)
        low |= a.limbs[j - 1] >> (64 - shift);
      Wide t = (Wide)v * carry + (((Wide)carry << 64) | low);
      uint64_t digit = (uint64_t)(t >> 64) + 1, r = low - digit * d;
      if (r > (uint64_t)t) {
        digit--;
        r += d;
      }
      if (r >= d) {
        digit++;
        r -= d;
      }
      q.limbs[j] = digit;
      carry = r;
    }
    return rem ? carry >> shift : q.x;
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
    uint64_t digit = UINT64_MAX, low;
    Wide residue;
    if (u[j + n] < v[n - 1]) {
      digit = div128(u[j + n], u[j + n - 1], v[n - 1], &low);
      residue = low;
    } else
      residue = pair - (Wide)digit * v[n - 1];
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
U modular_wide(U x, U y, U m, bool mul) {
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
// Keccak-f[1600] with theta, rho-pi and chi unrolled over 25 scalars.
static void permute(uint64_t *state) {
  static const uint64_t rc[24] = {
      0x0000000000000001, 0x0000000000008082, 0x800000000000808a,
      0x8000000080008000, 0x000000000000808b, 0x0000000080000001,
      0x8000000080008081, 0x8000000000008009, 0x000000000000008a,
      0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
      0x000000008000808b, 0x800000000000008b, 0x8000000000008089,
      0x8000000000008003, 0x8000000000008002, 0x8000000000000080,
      0x000000000000800a, 0x800000008000000a, 0x8000000080008081,
      0x8000000000008080, 0x0000000080000001, 0x8000000080008008};
  uint64_t s[25], c0, c1, c2, c3, c4, t;
  memcpy(s, state, sizeof(s));
#define THETA(i, x)                                                            \
  t = x;                                                                       \
  s[i] ^= t;                                                                   \
  s[i + 5] ^= t;                                                               \
  s[i + 10] ^= t;                                                              \
  s[i + 15] ^= t;                                                              \
  s[i + 20] ^= t
#define CHI(j)                                                                 \
  c0 = s[j];                                                                   \
  c1 = s[j + 1];                                                               \
  c2 = s[j + 2];                                                               \
  c3 = s[j + 3];                                                               \
  c4 = s[j + 4];                                                               \
  s[j] = c0 ^ (~c1 & c2);                                                      \
  s[j + 1] = c1 ^ (~c2 & c3);                                                  \
  s[j + 2] = c2 ^ (~c3 & c4);                                                  \
  s[j + 3] = c3 ^ (~c4 & c0);                                                  \
  s[j + 4] = c4 ^ (~c0 & c1)
  for (int r = 0; r < 24; r++) {
    c0 = s[0] ^ s[5] ^ s[10] ^ s[15] ^ s[20];
    c1 = s[1] ^ s[6] ^ s[11] ^ s[16] ^ s[21];
    c2 = s[2] ^ s[7] ^ s[12] ^ s[17] ^ s[22];
    c3 = s[3] ^ s[8] ^ s[13] ^ s[18] ^ s[23];
    c4 = s[4] ^ s[9] ^ s[14] ^ s[19] ^ s[24];
    THETA(0, c4 ^ ROT(c1, 1));
    THETA(1, c0 ^ ROT(c2, 1));
    THETA(2, c1 ^ ROT(c3, 1));
    THETA(3, c2 ^ ROT(c4, 1));
    THETA(4, c3 ^ ROT(c0, 1));
    t = s[1];
    s[1] = ROT(s[6], 44);
    s[6] = ROT(s[9], 20);
    s[9] = ROT(s[22], 61);
    s[22] = ROT(s[14], 39);
    s[14] = ROT(s[20], 18);
    s[20] = ROT(s[2], 62);
    s[2] = ROT(s[12], 43);
    s[12] = ROT(s[13], 25);
    s[13] = ROT(s[19], 8);
    s[19] = ROT(s[23], 56);
    s[23] = ROT(s[15], 41);
    s[15] = ROT(s[4], 27);
    s[4] = ROT(s[24], 14);
    s[24] = ROT(s[21], 2);
    s[21] = ROT(s[8], 55);
    s[8] = ROT(s[16], 45);
    s[16] = ROT(s[5], 36);
    s[5] = ROT(s[3], 28);
    s[3] = ROT(s[18], 21);
    s[18] = ROT(s[17], 15);
    s[17] = ROT(s[11], 10);
    s[11] = ROT(s[7], 6);
    s[7] = ROT(s[10], 3);
    s[10] = ROT(t, 1);
    CHI(0);
    CHI(5);
    CHI(10);
    CHI(15);
    CHI(20);
    s[0] ^= rc[r];
  }
#undef THETA
#undef CHI
  memcpy(state, s, sizeof(s));
}
U keccak(const void *data, size_t n) {
  uint64_t s[25] = {0};
  B *b = (B *)s;
  const B *p = data;
  while (n >= 136) {
    for (int i = 0; i < 17; i++) {
      uint64_t lane;
      memcpy(&lane, p + 8 * i, 8);
      s[i] ^= lane;
    }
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
void journal_grow(World *w) {
  w->journal_capacity = w->undo ? 2 * w->undo : 256;
  Undo *next = alloc(&w->arena, w->journal_capacity * sizeof(Undo));
  if (w->undo)
    memcpy(next, w->journal, w->undo * sizeof(Undo));
  w->journal = next;
}
U code_hash(Account *a) {
  if (!a->code.n)
    return keccak(NULL, 0);
  if (a->hashed_code != a->code.p) {
    a->code_hash = keccak(a->code.p, a->code.n);
    a->hashed_code = a->code.p;
  }
  return a->code_hash;
}
void revert(World *w, size_t mark) {
  while (w->undo > mark) {
    Undo *u = &w->journal[--w->undo];
    memcpy(u->p, u->bytes, u->n);
  }
}
