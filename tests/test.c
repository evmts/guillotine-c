#include "evm.h"
#include <assert.h>
// Checks of which tier ran hold only when the build picks tiers by heat.
#if defined(FORCE_TIER0) || defined(FORCE_TIER1)
#define ADAPTIVE(x) (void)0
#else
#define ADAPTIVE(x) assert(x)
#endif
static uint64_t random_limb(void) {
  static uint64_t x = 0x71623aefd631859d;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return x;
}
static void divisions(void) {
  for (int i = 0; i < 50000; i++) {
    uint256_t a, b, q = {0}, r = {0};
    for (int j = 0; j < 4; j++) {
      a.limbs[j] = random_limb();
      b.limbs[j] = random_limb();
    }
    b.x >>= i % 256;
    if (!b.x)
      b.x = 1;
    mpn_tdiv_qr(q.limbs, r.limbs, 0, a.limbs, 4, b.limbs, 4 - clz(b.x) / 64);
    assert(divide(a.x, b.x, false) == q.x);
    assert(divide(a.x, b.x, true) == r.x);
    uint256_t y, low;
    for (int j = 0; j < 4; j++)
      y.limbs[j] = random_limb();
    uint64_t t[8], quotient[8];
    mpn_mul_n(t, a.limbs, y.limbs, 4);
    memcpy(low.limbs, t, 32);
    assert(multiply(a.x, y.x) == low.x);
    int n = 4 - clz(b.x) / 64;
    r.x = 0;
    mpn_tdiv_qr(quotient, r.limbs, 0, t, 8, b.limbs, n);
    assert(modular(a.x, y.x, b.x, true) == r.x);
    t[4] = mpn_add_n(t, a.limbs, y.limbs, 4);
    mpn_tdiv_qr(quotient, r.limbs, 0, t, 5, b.limbs, n);
    assert(modular(a.x, y.x, b.x, false) == r.x);
    // Exercise every normalization shift in the four-digit product path.
    unsigned shift = i % 64;
    b.x = (b.x | ((U)1 << 255)) >> shift;
    a.x >>= shift + 1;
    mpn_mul_n(t, a.limbs, y.limbs, 4);
    mpn_tdiv_qr(quotient, r.limbs, 0, t, 8, b.limbs, 4);
    assert(modular(a.x, y.x, b.x, true) == r.x);
  }
}
int main(void) {
  divisions();
  World w = {.fork = Osaka};
  Account *a = account(&w, 300);
  a->exists = true;
  assert(
      keccak(NULL, 0) ==
      hex("c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470"));
  assert(create_address(0, 0) ==
         hex("bd770416a3345f91e4b34576cb804a576fa48eb1"));
  assert(divide(~(U)0, ((U)1 << 128) + 1, false) == ((U)1 << 128) - 1);
  assert(modular(~(U)0, ~(U)0, ~(U)0 - 1, true) == 1);
  assert(modular(~(U)0, ~(U)0, ~(U)0 - 1, false) == 2);
  a->code = decode(&w.arena, "60026003016008565b5f5260205ff3");
  for (int i = 0; i < 3; i++) {
    Result r = invoke(&w, (Frame){.self = a, .gas = 100}, 300, 241);
    assert(r.status == 1 && r.output.n == 32 && load(r.output.p, 32) == 5 &&
           r.gas == 66);
  }
  // Code under 512 bytes gets a schedule on its first call.
  ADAPTIVE(a->schedule);
  // Zero padding makes code start in Tier 0. A schedule needs one call or
  // two taken jumps per 1,024 bytes of code first.
  char padded[8193];
  memset(padded, '0', 8192);
  padded[8192] = 0;
  // A 0x5b byte inside PUSH data is not a jump target in either tier.
  Account *bad = account(&w, 303);
  bad->exists = true;
  memcpy(padded, "600456605b", 10);
  bad->code = decode(&w.arena, padded);
  for (int i = 0; i < 6; i++) {
    assert(!invoke(&w, (Frame){.self = bad, .gas = 100}, 303, 241).status);
    ADAPTIVE(!bad->schedule == (i < 4));
  }
  // Count to 100. The small copy runs in Tier 1. The padded copy starts in
  // Tier 0 and moves to Tier 1 at its sixth jump. Both must agree.
  const char *counter = "60005b600101806064116002575f5260205ff3";
  Account *loop = account(&w, 301), *cold = account(&w, 304);
  loop->exists = cold->exists = true;
  loop->code = decode(&w.arena, counter);
  memcpy(padded, counter, strlen(counter));
  cold->code = decode(&w.arena, padded);
  Result first = invoke(&w, (Frame){.self = loop, .gas = 100000}, 301, 241);
  assert(first.status == 1 && load(first.output.p, 32) == 100);
  // PUSH1 costs 3, each of 100 loop passes 29, and the return sequence 13,
  // of which 3 pay for the first memory word.
  assert(100000 - first.gas == 3 + 100 * 29 + 13);
  ADAPTIVE(!cold->schedule);
  Result second = invoke(&w, (Frame){.self = cold, .gas = 100000}, 304, 241);
  assert(second.status == 1 && second.gas == first.gas &&
         load(second.output.p, 32) == 100);
  ADAPTIVE(cold->schedule);
  // Out of gas fails in Tier 1, in Tier 0, and after the tier switch.
  assert(!invoke(&w, (Frame){.self = loop, .gas = 1000}, 301, 241).status);
  cold->schedule = NULL;
  cold->heat = 0;
  assert(!invoke(&w, (Frame){.self = cold, .gas = 20}, 304, 241).status);
  ADAPTIVE(!cold->schedule);
  assert(!invoke(&w, (Frame){.self = cold, .gas = 1000}, 304, 241).status);
  ADAPTIVE(cold->schedule);
  // A truncated PUSH reads zero bytes past the end of the code.
  Account *tail = account(&w, 302);
  tail->exists = true;
  tail->code = decode(&w.arena, "61ff");
  assert(invoke(&w, (Frame){.self = tail, .gas = 3}, 302, 241).status == 1);
  U root = state_root(&w);
  size_t mark = w.undo;
  Slot *s = slot(&w, a, 17);
  SAVE(&w, s->v);
  s->v = 3;
  assert(root != state_root(&w));
  revert(&w, mark);
  assert(root == state_root(&w));
  // Evict memo lines and resize both tables while the journal holds pointers.
  mark = w.undo;
  SAVE(&w, s->transient);
  s->transient = 42;
  for (int k = 0; k < 1000; k++) {
    slot(&w, a, k)->v = k;
    slot(&w, bad, k)->v = 1000 - k;
  }
  for (int k = 999; k >= 0; k--) {
    assert(slot(&w, a, k)->v == (U)k);
    assert(slot(&w, bad, k)->v == (U)(1000 - k));
  }
  assert(slot(&w, a, 17) == s && s->transient == 42);
  revert(&w, mark);
  assert(!slot(&w, a, 17)->transient);
  for (int id = 1; id <= 17; id++) {
    Result r = precompile(&w, id, (Bytes){0}, 100000);
    assert(r.status == (id <= 8));
  }
  assert(precompile(&w, 256, (Bytes){0}, 6900).status);
  clear(&w.arena);
  puts("unit tests passed");
}
