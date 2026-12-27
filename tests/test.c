#include "evm.h"
#include <assert.h>
static void scheduled(Account *a, bool adaptive) {
#ifdef FORCE_TIER0
  adaptive = false;
#elif defined(FORCE_TIER1)
  adaptive = true;
#endif
  assert((a->schedule != NULL) == adaptive);
}
static U nested_hash(void *host, uint64_t number) {
  World *w = host;
  assert(number == 0);
  Result r = invoke(w, (Frame){.self = account(w, 300), .gas = 100}, 300, 241);
  assert(r.status == 1 && r.gas == 94);
  return 1;
}
static void reentry(void) {
  World inner = {.fork = Osaka};
  World outer = {.fork = Osaka, .number = 1, .block_hash = nested_hash,
                 .host = &inner};
  Account *a = account(&outer, 300), *b = account(&inner, 300);
  a->exists = b->exists = true;
  a->code = decode(&outer.arena, "602a5f40505f5260205ff3");
  b->code = decode(&inner.arena, "6007600800");
  for (int i = 0; i <= HOT_VISITS; i++) {
    Result r = invoke(&outer, (Frame){.self = a, .gas = 100}, 300, 241);
    assert(r.status == 1 && r.output.n == 32 && load(r.output.p, 32) == 42);
  }
  scheduled(b, true);
  clear(&outer.arena);
  clear(&inner.arena);
}
static void precompile_calls(void) {
  World w = {.fork = Prague};
  Account *a = account(&w, 300), *ripemd = account(&w, 3), *id = account(&w, 4);
  a->exists = ripemd->exists = id->exists = true;
  // CALL each empty account with zero value, then revert both calls.
  a->code = decode(&w.arena, "5f5f5f5f5f600361fffff150"
                             "5f5f5f5f5f600461fffff1505f5ffd");
  ripemd->exists = false;
  U expected = state_root(&w);
  ripemd->exists = true;
  assert(state_root(&w) != expected);
  Result r = invoke(&w, (Frame){.self = a, .gas = 100000}, 300, 241);
  assert(r.status == -1 && ripemd->touched && !id->touched);
  assert(state_root(&w) == expected);
  Account *d = account(&w, 301);
  d->exists = true;
  d->code = decode(&w.arena, "ef01000000000000000000000000000000000000000004");
  id->code = decode(&w.arena, "fe");
  Frame f = {.self = d, .gas = 100, .input = decode(&w.arena, "abcd")};
  r = invoke(&w, f, 301, 241);
  assert(r.status == 1 && r.gas == 100 && !r.output.n);
  f.self = id;
  r = invoke(&w, f, 4, 241);
  assert(r.status == 1 && r.gas == 82 && r.output.n == 2 &&
         load(r.output.p, 2) == 0xabcd);
  clear(&w.arena);
}
static void large_initcode(void) {
  World w = {.fork = London};
  Bytes code = SPAN(alloc(&w.arena, 49153), 49153);
  memset(code.p, 0, code.n);
  memcpy(code.p, "\x60\x03\x56\x5b", 4);
  assert(!compile_code(&w.arena, code, w.fork));
  Frame f = {.self = account(&w, 300), .code = code, .gas = 100};
  Result r = invoke(&w, f, 300, 240);
  assert(r.status == 1 && r.gas == 88 && f.self->created);
  clear(&w.arena);
}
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
static void shift_boundaries(void) {
  // Shift one and return the full word. Use fresh code accounts so that
  // neither the scheduled program nor its heat survives a change of shift.
  const char *programs[] = {"600160001b5f5260205ff3", "600160ff1b5f5260205ff3",
                            "60016101001b5f5260205ff3", "60016101011b5f5260205ff3"};
  const U expected[] = {1, (U)1 << 255, 0, 0};
  for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
    World w = {.fork = Osaka};
    Account *a = account(&w, 305);
    a->exists = true;
    a->code = decode(&w.arena, programs[i]);
    // Two pushes and SHL cost 9, storing and returning the word costs 13.
    Result r = invoke(&w, (Frame){.self = a, .gas = 22}, 305, 241);
    assert(r.status == 1 && r.gas == 0 && r.output.n == 32);
    assert(load(r.output.p, 32) == expected[i]);
    scheduled(a, true);
    assert(!invoke(&w, (Frame){.self = a, .gas = 21}, 305, 241).status);
    clear(&w.arena);
  }
}
int main(void) {
  shift_boundaries();
  reentry();
  precompile_calls();
  large_initcode();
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
  scheduled(a, true);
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
    scheduled(bad, i >= 4);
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
  assert(!cold->schedule);
  Result second = invoke(&w, (Frame){.self = cold, .gas = 100000}, 304, 241);
  assert(second.status == 1 && second.gas == first.gas &&
         load(second.output.p, 32) == 100);
  scheduled(cold, true);
  // Out of gas fails in Tier 1, in Tier 0, and after the tier switch.
  assert(!invoke(&w, (Frame){.self = loop, .gas = 1000}, 301, 241).status);
  cold->schedule = NULL;
  cold->heat = 0;
  assert(!invoke(&w, (Frame){.self = cold, .gas = 20}, 304, 241).status);
  scheduled(cold, false);
  assert(!invoke(&w, (Frame){.self = cold, .gas = 1000}, 304, 241).status);
  scheduled(cold, true);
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
