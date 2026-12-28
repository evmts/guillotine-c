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
// Exercise the same vectors directly and through the CALL entry point. An
// inactive precompile address with no deployed code must retain all its gas.
static void precompile_vectors(void) {
  static const struct {
    int id, fork;
    Gas cost;
    const char *input, *expected;
  } cases[] = {
#include "precompile_vectors.inc"
  };
  for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
    int id = cases[i].id;
    Gas cost = cases[i].cost;
    World w = {.fork = cases[i].fork};
    Account *a = account(&w, id);
    Bytes input = decode(&w.arena, cases[i].input);
    Bytes saved = dupbytes(&w.arena, input.p, input.n);
    Bytes want = decode(&w.arena, cases[i].expected);
    for (Gas gas = cost - 1; gas <= cost + 1; gas++) {
      Frame frame = {.self = a, .gas = gas, .input = input};
      Result direct = precompile(&w, id, input, gas);
      Result call = invoke(&w, frame, id, 241);
      Result results[] = {direct, call};
      for (int j = 0; j < 2; j++) {
        Result r = results[j];
        if (gas < cost) {
          assert(!r.status && !r.gas && !r.output.n);
        } else {
          assert(r.status == 1 && r.gas == gas - cost && r.output.n == want.n);
          assert(!want.n || !memcmp(r.output.p, want.p, want.n));
        }
      }
      assert(!memcmp(input.p, saved.p, input.n));
    }
    if (id >= 5) {
      w.fork = id <= 8 ? Spurious : id == 9 ? Petersburg : id == 10 ? Shanghai
                         : id <= 17 ? Cancun : Prague;
      Frame frame = {.self = a, .gas = cost, .input = input};
      Result r = invoke(&w, frame, id, 241);
      assert(r.status == 1 && r.gas == cost && !r.output.n);
    }
    clear(&w.arena);
  }
}

// Every size through 16 words, including zero. Mutating the caller's input
// after return must leave the arena-owned snapshot unchanged.
static void identity_lengths(void) {
  B input[512], snapshot[512];
  uint32_t seed = 0x404;
  for (size_t n = 0; n <= sizeof input; n++) {
    World w = {.fork = Osaka};
    for (size_t i = 0; i < n; i++) {
      seed = seed * 1664525u + 1013904223u;
      snapshot[i] = input[i] = (B)(seed >> 24);
    }
    Gas cost = 15 + 3 * (n / 32 + (n % 32 != 0));
    Result r = precompile(&w, 4, SPAN(input, n), cost);
    assert(r.status == 1 && r.gas == 0 && r.output.n == n);
    memset(input, 0, n);
    assert(!n || !memcmp(r.output.p, snapshot, n));
    r = precompile(&w, 4, SPAN(input, n), cost - 1);
    assert(!r.status && !r.gas && !r.output.n);
    clear(&w.arena);
  }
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
// Exercise MLOAD, PUSHn, SAR both as separate opcodes and as a single
// scheduled handler. Build the answer bit by bit from calldata, without
// using native signed shifts, EVM load helpers, or the fused 64-bit shortcut.
static void check_load_sar(U shift, unsigned width, unsigned offset) {
  World w = {.fork = Osaka};
  Account *a = account(&w, 306);
  a->exists = true;
  B code[48] = {0x5f, 0x35, 0x5f, 0x52, // MSTORE(0, CALLDATALOAD(0))
                0x61, offset >> 8, offset, 0x51, 0x5f + width};
  for (unsigned i = 0; i < width; ++i)
    code[9 + i] = (B)(shift >> (8 * (width - i - 1)));
  // Return all memory so that a load that expands by only 8 bytes fails.
  memcpy(code + 9 + width, "\x1d\x5f\x52\x59\x5f\xf3", 6);
  a->code = SPAN(code, 15 + width);
  const unsigned words = 1 + offset / 32 + (offset % 32 != 0);
  // 10 for input and MSTORE, 12 for PUSH2 MLOAD PUSHn SAR, 9 for output.
  const Gas gas = 31 + 3 * words + words * words / 512;
  for (unsigned trial = 0; trial < 8; ++trial) {
    B input[32], expected[32] = {0};
    for (unsigned i = 0; i < 32; ++i)
      input[i] = (B)random_limb();
    if (offset < 32)
      input[offset] = (input[offset] & 127) | ((trial & 1) << 7);
    // Count from the most significant bit. Positions left of the word
    // repeat its sign, and bytes beyond calldata are zero.
    for (unsigned i = 0; i < 256; ++i) {
      unsigned source = shift > i ? 0 : i - (unsigned)shift;
      unsigned byte = offset + source / 8;
      if (byte < 32 && (input[byte] & (0x80 >> (source % 8))))
        expected[i / 8] |= 0x80 >> (i % 8);
    }
    Frame f = {.self = a, .gas = gas, .input = SPAN(input, 32)};
    Result r = invoke(&w, f, 306, 241);
    assert(r.status == 1 && r.gas == 0 && r.output.n == 32 * words);
    assert(memcmp(r.output.p, expected, 32) == 0);
    for (size_t i = 32; i < r.output.n; ++i)
      assert(!r.output.p[i]);
    scheduled(a, true);
    --f.gas;
    r = invoke(&w, f, 306, 241);
    assert(!r.status && !r.gas && !r.output.n);
  }
  clear(&w.arena);
}

static void load_sar(void) {
  for (unsigned shift = 0; shift <= 257; ++shift) {
    check_load_sar(shift, shift < 256 ? 1 : 2, 0);
    check_load_sar(shift, 32, 1 + shift % 31);
  }
  for (unsigned width = 1; width <= 32; ++width) {
    check_load_sar(192, width, 1);
    check_load_sar(255, width, 31);
    if (width > 1)
      check_load_sar(((U)1 << (width * 8 - 1)) | 192, width, 7);
  }
  check_load_sar(~(U)0, 32, 0);
  check_load_sar(192, 1, 33);
  check_load_sar(192, 1, 673); // first quadratic memory charge
  check_load_sar(192, 1, 4095);
}

// Opcode activation by wire byte. Exercise every byte, including reserved
// ranges, in each fork. Supply enough zero operands for SWAP16, CALL and LOG4.
static bool active_opcode(int fork, B op) {
  if (op <= 0x0b || (op >= 0x10 && op <= 0x1a) || op == 0x20 ||
      (op >= 0x30 && op <= 0x3c) || (op >= 0x40 && op <= 0x45) ||
      (op >= 0x50 && op <= 0x5b) || (op >= 0x60 && op <= 0xa4) ||
      (op >= 0xf0 && op <= 0xf3) || op == 0xff)
    return true;
  if (op == 0xf4)
    return fork >= Homestead;
  if (op == 0x3d || op == 0x3e || op == 0xfa || op == 0xfd)
    return fork >= Byzantium;
  if ((op >= 0x1b && op <= 0x1d) || op == 0x3f || op == 0xf5)
    return fork >= Constantinople;
  if (op == 0x46 || op == 0x47)
    return fork >= Istanbul;
  if (op == 0x48)
    return fork >= London;
  if (op == 0x5f)
    return fork >= Shanghai;
  if (op == 0x49 || op == 0x4a || (op >= 0x5c && op <= 0x5e))
    return fork >= Cancun;
  return op == 0x1e && fork >= Osaka;
}

static void opcode_activations(void) {
  for (int fork = Frontier; fork <= Osaka; ++fork) {
    for (int op = 0; op <= 255; ++op) {
      World w = {.fork = fork};
      Account *a = account(&w, 307);
      a->exists = true;
      B code[37] = {0};
      for (int i = 0; i < 17; ++i)
        code[2 * i] = 0x60;
      if (op == 0x56)
        code[33] = 35; // JUMP to the marker after the opcode
      code[34] = op;
      code[35] = 0x5b;
      a->code = SPAN(code, sizeof(code));
      Result r = invoke(&w, (Frame){.self = a, .gas = 100000}, 307, 241);
      int want = !active_opcode(fork, op) ? 0 : op == 0xfd ? -1 : 1;
      if (r.status != want)
        fprintf(stderr, "fork=%d opcode=0x%02x got=%d want=%d\n", fork, op,
                r.status, want);
      assert(r.status == want);
      assert((r.gas == 0) == (want == 0));
      assert(!r.output.n);
      clear(&w.arena);
    }
  }
}

// The fused reader must reject oversized offsets before narrowing the stack word.
static void load_sar_invalid_offsets(void) {
  const char *programs[] = {
      "6401000000005160c01d00",         // 2^32
      "680100000000000000005160c01d00", // 2^64
      "63ffffffff5160c01d00",           // maximum offset, unaffordable growth
  };
  for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
    World w = {.fork = Osaka};
    Account *a = account(&w, 308);
    a->exists = true;
    a->code = decode(&w.arena, programs[i]);
    Result r = invoke(&w, (Frame){.self = a, .gas = 100000}, 308, 241);
    assert(!r.status && !r.gas && !r.output.n);
    scheduled(a, true);
    clear(&w.arena);
  }
}

void test_binary_fusions(void);
void test_branch_fusions(void);
void test_countdown_fusions(void);

int main(void) {
  test_binary_fusions();
  test_branch_fusions();
  test_countdown_fusions();
  opcode_activations();
  load_sar_invalid_offsets();
  load_sar();
  shift_boundaries();
  reentry();
  precompile_calls();
  precompile_vectors();
  identity_lengths();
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
