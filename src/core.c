#include "evm.h"
#include <pthread.h>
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
static _Thread_local bool registered;
static pthread_key_t pool_key;
static pthread_once_t pool_once = PTHREAD_ONCE_INIT;
static void free_pool(void *arg) {
  Chunk **heads = arg;
  for (int k = 0; k < CLASSES; k++)
    while (heads[k]) {
      Chunk *c = heads[k];
      heads[k] = c->next;
      free(c);
    }
  pooled = 0;
  registered = false;
}
static void init_pool_key(void) {
  if (pthread_key_create(&pool_key, free_pool))
    abort();
}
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
  if (a->head && !registered) {
    if (pthread_once(&pool_once, init_pool_key) ||
        pthread_setspecific(pool_key, pool))
      abort();
    registered = true;
  }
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
// A quotient is requested only for 256-bit inputs. Modular reduction
// uses the same normalized division with up to eight dividend limbs.
static U reduce_limbs(const uint64_t *a, int m, U y, bool rem) {
  uint256_t b = {y}, q = {0}, r = {0};
  int n = 4 - clz(y) / 64;
  if (m < n) {
    memcpy(r.limbs, a, m * sizeof(*a));
    return rem ? r.x : 0;
  }
  if (n == 1) {
    uint64_t carry = 0;
    for (int j = m - 1; j >= 0; --j) {
      uint64_t digit = div128(carry, a[j], (uint64_t)y, &carry);
      if (!rem)
        q.limbs[j] = digit;
    }
    return rem ? carry : q.x;
  }
  // Knuth D. Normalize so the high divisor limb is at least 2^63.
  unsigned shift = __builtin_clzll(b.limbs[n - 1]);
  uint64_t u[9] = {0}, v[4] = {0};
  for (int i = 0; i < m; i++) {
    Wide t = (Wide)a[i] << shift;
    u[i] |= (uint64_t)t;
    u[i + 1] = t >> 64;
  }
  b.x <<= shift;
  memcpy(v, b.limbs, sizeof(v));
  uint64_t unused;
  uint64_t inverse =
      m - n >= 2 ? div128(~v[n - 1], UINT64_MAX, v[n - 1], &unused) : 0;
  for (int j = m - n; j >= 0; j--) {
    Wide pair = ((Wide)u[j + n] << 64) | u[j + n - 1];
    uint64_t digit = UINT64_MAX, low;
    Wide residue;
    if (u[j + n] < v[n - 1]) {
      digit = m - n >= 2
                  ? recip_digit(u[j + n], u[j + n - 1], v[n - 1], inverse, &low)
                  : div128(u[j + n], u[j + n - 1], v[n - 1], &low);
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
    if (!rem)
      q.limbs[j] = digit;
  }
  memcpy(r.limbs, u, sizeof(r.limbs[0]) * n);
  return rem ? r.x >> shift : q.x;
}
U divide_wide(U x, U y, bool rem) {
  if (!y)
    return 0;
  if ((x | y) <= UINT64_MAX)
    return rem ? (uint64_t)x % (uint64_t)y : (uint64_t)x / (uint64_t)y;
  if (x < y)
    return rem ? x : 0;
  if (x - y < y)
    return rem ? x - y : 1;
  uint256_t a = {x};
  return reduce_limbs(a.limbs, 4 - clz(x) / 64, y, rem);
}
// For a full-width modulus the upper half of a reduced product is
// already below m. Keep the four-limb remainder in registers and shift
// one dividend limb into it per digit. Knuth's leading-limb estimate can
// overshoot by at most two, so add the divisor back until nonnegative.
static inline U reduce_product(const uint64_t t[8], U m, U upper) {
  unsigned s = __builtin_clzll((uint64_t)(m >> 192));
  U d = m << s;
  uint64_t top = d >> 192, unused;
  uint64_t inverse = div128(~top, UINT64_MAX, top, &unused);
  U r = (upper << s) | ((Wide)t[3] << s >> 64);
  typedef unsigned _BitInt(320) Window;
  for (int j = 3; j >= 0; --j) {
    uint64_t hi = r >> 192, lo = r >> 128;
    uint64_t q =
        hi == top ? UINT64_MAX : recip_digit(hi, lo, top, inverse, &unused);
    uint64_t limb = t[j] << s;
    if (j)
      limb |= (Wide)t[j - 1] << s >> 64;
    Window diff = (((Window)r << 64) | limb) - (Window)d * q;
    if (diff >> 319) {
      diff += d;
      if (diff >> 319)
        diff += d;
    }
    r = (U)diff;
  }
  return r >> s;
}
U modular_wide(U x, U y, U m, bool mul) {
  if (!m)
    return 0;
  if ((x | y | m) <= UINT64_MAX) {
    unsigned __int128 a = (uint64_t)x;
    return (mul ? a * (uint64_t)y : a + (uint64_t)y) % (uint64_t)m;
  }
  uint256_t a = {x}, b = {y};
  uint64_t t[8] = {0};
  if (mul) {
    if (!x || !y)
      return 0;
    for (int i = 0; i < 4; i++) {
      uint64_t carry = 0;
      for (int j = 0; j < 4; j++) {
        Wide p = (Wide)a.limbs[i] * b.limbs[j] + t[i + j] + carry;
        t[i + j] = p;
        carry = p >> 64;
      }
      t[i + 4] = carry;
    }
    U upper;
    memcpy(&upper, t + 4, 32);
    if ((m >> 192) && upper < m)
      return reduce_product(t, m, upper);
  } else {
    U sum = x + y;
    if (x < m && y < m)
      return sum < x || sum >= m ? sum - m : sum;
    memcpy(t, &sum, sizeof(sum));
    t[4] = sum < x;
  }
  int n = mul ? 8 : 5;
  while (n && !t[n - 1])
    --n;
  return reduce_limbs(t, n, m, true);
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
// Form one chi row at a time, accumulating the next theta parities.
static inline __attribute__((always_inline)) void
round_keccak(const uint64_t *restrict in, uint64_t *restrict out, uint64_t c[5],
             uint64_t rc) {
  uint64_t d[5];
  for (int i = 0; i < 5; i++)
    d[i] = c[(i + 4) % 5] ^ __builtin_rotateleft64(c[(i + 1) % 5], 1);
  memset(c, 0, 5 * sizeof(*c));
#define L(i, k) __builtin_rotateleft64(in[i] ^ d[(i) % 5], k)
#define ROW(y, a, b, e, f, g)                                                  \
  do {                                                                         \
    uint64_t row[5] = {a, b, e, f, g};                                         \
    for (int x = 0; x < 5; x++) {                                              \
      uint64_t v = row[x] ^ (~row[(x + 1) % 5] & row[(x + 2) % 5]);            \
      if ((y) == 0 && !x)                                                      \
        v ^= rc;                                                               \
      out[5 * (y) + x] = v;                                                    \
      c[x] ^= v;                                                               \
    }                                                                          \
  } while (0)
  ROW(0, L(0, 0), L(6, 44), L(12, 43), L(18, 21), L(24, 14));
  ROW(1, L(3, 28), L(9, 20), L(10, 3), L(16, 45), L(22, 61));
  ROW(2, L(1, 1), L(7, 6), L(13, 25), L(19, 8), L(20, 18));
  ROW(3, L(4, 27), L(5, 36), L(11, 10), L(17, 15), L(23, 56));
  ROW(4, L(2, 62), L(8, 55), L(14, 39), L(15, 41), L(21, 2));
#undef ROW
#undef L
}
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
  uint64_t tmp[25], c[5];
  for (int i = 0; i < 5; i++)
    c[i] =
        state[i] ^ state[i + 5] ^ state[i + 10] ^ state[i + 15] ^ state[i + 20];
  for (int r = 0; r < 24; r += 2) {
    round_keccak(state, tmp, c, rc[r]);
    round_keccak(tmp, state, c, rc[r + 1]);
  }
}
U keccak(const void *data, size_t n) {
  if (!n)
    return (uint256_t){.limbs = {0x7bfad8045d85a470ULL, 0xe500b653ca82273bULL,
                                 0x927e7db2dcc703c0ULL, 0xc5d2460186f7233cULL}}
        .x;
  uint64_t s[25] = {0};
  B *b = (B *)s;
  const B *p = data;
  if (n < 136) {
    if (n == 32)
      memcpy(s, p, 32);
    else if (n == 64)
      memcpy(s, p, 64);
    else
      memcpy(s, p, n);
    b[n] = 1;
    b[135] |= 128;
    permute(s);
    return load(b, 32);
  }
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
// Rehash pointers only. Journal and memo entries keep stable slot addresses.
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
Slot *slot_lookup(World *w, Account *a, U k) {
  size_t i = 0;
  if (a->cap) {
    size_t mask = a->cap - 1;
    i = hash(k) & mask;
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
    i = hash(k) & (a->cap - 1);
    while (a->table[i])
      i = (i + 1) & (a->cap - 1);
  }
  Slot *s = alloc(&w->arena, sizeof(Slot));
  *s = (Slot){.k = k};
  a->table[i] = s;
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
