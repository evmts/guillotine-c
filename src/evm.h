#pragma once
#include <gmp.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned _BitInt(256) U;
typedef _BitInt(256) I;
typedef union {
  U x;
  uint64_t limbs[4];
} uint256_t;
typedef uint8_t B;
typedef int64_t Gas;
typedef struct {
  B *p;
  size_t n;
} Bytes;
#define MASK (((U)1 << 160) - 1)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define SPAN(p, n) ((Bytes){p, n})
enum Fork {
  Frontier,
  Homestead,
  Tangerine,
  Spurious,
  Byzantium,
  Constantinople,
  Petersburg,
  Istanbul,
  Berlin,
  London,
  Paris,
  Shanghai,
  Cancun,
  Prague,
  Osaka
};
typedef struct Chunk Chunk;
typedef struct {
  Chunk *head;
} Arena;
void *alloc(Arena *, size_t);
void clear(Arena *);
Bytes dupbytes(Arena *, const void *, size_t);
U load(const B *, size_t);
void store(B *, U);
U keccak(const void *, size_t);
U hex(const char *);
Bytes decode(Arena *, const char *);
void printhex(Bytes);
int clz(U);
U divide_wide(U, U, bool);
U modular_wide(U, U, U, bool);
// Divide hi:lo by d. The caller guarantees hi < d, so the quotient fits.
static inline uint64_t div128(uint64_t hi, uint64_t lo, uint64_t d,
                              uint64_t *rem) {
#if defined(__x86_64__)
  uint64_t q, r;
  __asm__("divq %[d]" : "=a"(q), "=d"(r) : [d] "r"(d), "a"(lo), "d"(hi) : "cc");
  *rem = r;
  return q;
#else
  unsigned __int128 pair = ((unsigned __int128)hi << 64) | lo;
  *rem = (uint64_t)(pair % d);
  return (uint64_t)(pair / d);
#endif
}
typedef unsigned __int128 Wide;
// Sum each product column in halves so even the middle carry fits in Wide.
static inline U multiply(U x, U y) {
  if ((x | y) <= UINT64_MAX)
    return (Wide)(uint64_t)x * (uint64_t)y;
  uint256_t a = {x}, b = {y};
#define P(i, j) ((Wide)a.limbs[i] * b.limbs[j])
  Wide p00 = P(0, 0), p01 = P(0, 1), p10 = P(1, 0), p02 = P(0, 2),
       p11 = P(1, 1), p20 = P(2, 0);
  Wide c1 = (p00 >> 64) + (uint64_t)p01 + (uint64_t)p10;
  Wide c2 = (c1 >> 64) + (p01 >> 64) + (p10 >> 64) + (uint64_t)p02 +
            (uint64_t)p11 + (uint64_t)p20;
  uint64_t high = (c2 >> 64) + (p02 >> 64) + (p11 >> 64) + (p20 >> 64) +
                  P(0, 3) + P(1, 2) + P(2, 1) + P(3, 0);
#undef P
  return (uint256_t){.limbs = {(uint64_t)p00, (uint64_t)c1, (uint64_t)c2, high}}
      .x;
}
typedef struct {
  uint64_t d, inverse;
  unsigned shift;
} Divisor;
static inline Divisor divisor(uint64_t d) {
  unsigned shift = __builtin_clzll(d);
  d <<= shift;
  uint64_t unused;
  return (Divisor){d, div128(~d, UINT64_MAX, d, &unused), shift};
}
// One normalized two-by-one division, with hi < d.
static inline uint64_t recip_digit(uint64_t hi, uint64_t lo, uint64_t d,
                                   uint64_t inverse, uint64_t *rem) {
  Wide est = (Wide)inverse * hi + (((Wide)hi << 64) | lo);
  uint64_t digit = (est >> 64) + 1;
  uint64_t r = lo - digit * d;
  if (r > (uint64_t)est) {
    --digit;
    r += d;
  }
  if (r >= d) {
    ++digit;
    r -= d;
  }
  *rem = r;
  return digit;
}
// Möller–Granlund division. Normalize adjacent limbs, estimate each digit
// with the reciprocal, then correct against the low half of the estimate.
static inline U divide_prepared(U x, Divisor v, bool rem) {
  uint256_t a = {x}, q = {0};
  int i = 3;
  while (i && !a.limbs[i])
    --i;
  unsigned s = v.shift;
  uint64_t r = s ? a.limbs[i] >> (64 - s) : 0;
  for (; i >= 0; --i) {
    uint64_t lo = a.limbs[i] << s;
    if (s && i)
      lo |= a.limbs[i - 1] >> (64 - s);
    uint64_t digit = recip_digit(r, lo, v.d, v.inverse, &r);
    q.limbs[i] = digit;
  }
  return rem ? r >> s : q.x;
}
static inline U divide(U x, U y, bool rem) {
  if (y > UINT64_MAX)
    return divide_wide(x, y, rem);
  uint64_t d = (uint64_t)y, r = 0;
  if (!d)
    return 0;
  if (x <= UINT64_MAX)
    return rem ? (uint64_t)x % d : (uint64_t)x / d;
  if (x >> 128)
    return divide_prepared(x, divisor(d), rem);
  uint256_t a = {x}, q = {0};
  if (a.limbs[1] < d) {
    uint64_t digit = div128(a.limbs[1], a.limbs[0], d, &r);
    return rem ? r : digit;
  }
  for (int j = 1; j >= 0; j--)
    q.limbs[j] = div128(r, a.limbs[j], d, &r);
  return rem ? r : q.x;
}
static inline U modular(U x, U y, U m, bool mul) {
  if ((x | y | m) <= UINT64_MAX) {
    if (!m)
      return 0;
    unsigned __int128 a = (uint64_t)x;
    return (uint64_t)((mul ? a * (uint64_t)y : a + (uint64_t)y) % (uint64_t)m);
  }
  return modular_wide(x, y, m, mul);
}
typedef struct Slot {
  U k, v, original, transient;
  bool warm;
} Slot;
typedef struct Schedule Schedule;
typedef struct Account {
  U addr, balance, nonce;
  Bytes code;
  Slot **table;
  size_t cap, count;
  bool exists, warm, created, destroyed, touched;
  // Heat counts calls and backward jumps until the code earns a schedule.
  uint32_t heat;
  Schedule *schedule;
  // The cached hash is valid while hashed_code still equals code.p.
  const B *hashed_code;
  U code_hash;
  struct Account *next;
} Account;
// Index checkpoints survive growth of the contiguous journal.
typedef struct {
  void *p;
  B bytes[32];
  B n;
} Undo;
typedef struct {
  Arena arena;
  Account *accounts[1024];
  struct {
    Account *owner;
    Slot *entry;
  } memo[64];
  Undo *journal;
  size_t undo, journal_capacity, log_capacity;
  struct Scratch *spare;
  int fork;
  U origin, price, coinbase, time, number, random, limit, chain, base, blobbase,
      *hashes;
  size_t nhashes;
  U (*block_hash)(void *, uint64_t);
  void *host;
  Gas refund;
  Bytes logs;
} World;
Account *account(World *, U);
Slot *slot_lookup(World *, Account *, U);
static inline Slot *slot(World *w, Account *a, U key) {
  uint256_t k = {key};
  uint64_t mix = k.limbs[0] ^ __builtin_rotateleft64(k.limbs[1], 17) ^
                 __builtin_rotateleft64(k.limbs[2], 31) ^
                 __builtin_rotateleft64(k.limbs[3], 47) ^ (uint64_t)a->addr;
  size_t line = (mix * 0x9e3779b97f4a7c15ULL) >> 58;
  Slot *s = w->memo[line].entry;
  if (w->memo[line].owner == a && s->k == key)
    return s;
  s = slot_lookup(w, a, key);
  w->memo[line].owner = a;
  return w->memo[line].entry = s;
}
U code_hash(Account *);
void journal_grow(World *);
static inline void save(World *w, void *p, size_t n) {
  if (__builtin_expect(w->undo == w->journal_capacity, 0))
    journal_grow(w);
  Undo *u = &w->journal[w->undo++];
  u->p = p;
  u->n = (B)n;
  memcpy(u->bytes, p, n);
}
#define SAVE(w, x)                                                             \
  do {                                                                         \
    _Static_assert(sizeof(x) <= 32, "journal entry too wide");                 \
    save(w, &(x), sizeof(x));                                                  \
  } while (0)
void revert(World *, size_t);
typedef struct {
  Account *self;
  U caller, value;
  Bytes code, input;
  Gas gas;
  int depth;
  bool readonly;
  // The account whose code runs, when the caller already resolved it.
  Account *owner;
  // Internal child stack pointer. Leave NULL for independent executions.
  U *stack;
} Frame;
typedef struct {
  int status;
  Gas gas;
  Bytes output;
} Result;
Result execute(World *, Frame);
Result invoke(World *, Frame, U, int);
int pre_id(int, U);
Result precompile(World *, int, Bytes, Gas);
U recover(const B *, int, U, U);
U state_root(World *);
U create_address(U, U);
Bytes rlp(Arena *, Bytes, bool);
Bytes integer(Arena *, U);
Bytes concat(Arena *, Bytes *, size_t);
// Visits to a jump target before its region is compiled.
enum { HOT_VISITS = 3 };
Schedule *compile_code(Arena *, Bytes, int);
