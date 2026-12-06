#include "evm.h"
#include <assert.h>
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
  assert(a->schedule);
  // A 0x5b byte inside PUSH data is not a jump target in either tier.
  a->code = decode(&w.arena, "600456605b");
  a->schedule = NULL;
  a->heat = 0;
  for (int i = 0; i < 2; i++)
    assert(!invoke(&w, (Frame){.self = a, .gas = 100}, 300, 241).status);
  assert(a->schedule);
  // Count to 100. The first run starts in Tier 0 and moves to Tier 1 at a
  // backward jump. The second run starts in Tier 1. Both must agree.
  Account *loop = account(&w, 301);
  loop->exists = true;
  loop->code = decode(&w.arena, "60005b600101806064116002575f5260205ff3");
  Result first = invoke(&w, (Frame){.self = loop, .gas = 100000}, 301, 241);
  assert(first.status == 1 && load(first.output.p, 32) == 100 && loop->schedule);
  Result second = invoke(&w, (Frame){.self = loop, .gas = 100000}, 301, 241);
  assert(second.status == 1 && second.gas == first.gas &&
         load(second.output.p, 32) == 100);
  // PUSH1 costs 3, each of 100 loop passes 29, and the return sequence 13,
  // of which 3 pay for the first memory word.
  assert(100000 - first.gas == 3 + 100 * 29 + 13);
  // Out of gas inside the loop fails in both tiers.
  loop->schedule = NULL;
  loop->heat = 0;
  assert(!invoke(&w, (Frame){.self = loop, .gas = 20}, 301, 241).status);
  assert(!invoke(&w, (Frame){.self = loop, .gas = 1000}, 301, 241).status);
  // A truncated PUSH reads zero bytes past the end of the code.
  Account *tail = account(&w, 302);
  tail->exists = true;
  tail->code = decode(&w.arena, "61ff");
  for (int i = 0; i < 2; i++)
    assert(invoke(&w, (Frame){.self = tail, .gas = 3}, 302, 241).status == 1);
  U root = state_root(&w);
  size_t mark = w.undo;
  Slot *s = slot(&w, a, 17);
  SAVE(&w, s->v);
  s->v = 3;
  assert(root != state_root(&w));
  revert(&w, mark);
  assert(root == state_root(&w));
  for (int id = 1; id <= 17; id++) {
    Result r = precompile(&w, id, (Bytes){0}, 100000);
    assert(r.status == (id <= 8));
  }
  assert(precompile(&w, 256, (Bytes){0}, 6900).status);
  clear(&w.arena);
  puts("unit tests passed");
}
