// Execute raw bytecode for all binary opcode forms. An independent stack
// model checks every surviving slot, including those below the result.
#include "evm.h"
#include <assert.h>

static U quotient_or_remainder(B op, U x, U y) {
  if (!y)
    return 0;
  mpz_t a, b, modulus;
  mpz_inits(a, b, modulus, NULL);
  mpz_import(a, 1, 1, sizeof x, 0, 0, &x);
  mpz_import(b, 1, 1, sizeof y, 0, 0, &y);
  mpz_setbit(modulus, 256);
  if (op & 1) {
    if (mpz_tstbit(a, 255))
      mpz_sub(a, a, modulus);
    if (mpz_tstbit(b, 255))
      mpz_sub(b, b, modulus);
  }
  if (op == 4 || op == 5)
    mpz_tdiv_q(a, a, b);
  else
    mpz_tdiv_r(a, a, b);
  mpz_mod(a, a, modulus);
  U result = 0;
  mpz_export(&result, NULL, 1, sizeof result, 0, 0, a);
  mpz_clears(a, b, modulus, NULL);
  return result;
}

static U binary(B op, U x, U y) {
  const U sign = (U)1 << 255;
  switch (op) {
  case 0x01: return x + y;
  case 0x02: return x * y;
  case 0x03: return x - y;
  case 0x04:
  case 0x05:
  case 0x06:
  case 0x07: return quotient_or_remainder(op, x, y);
  case 0x10: return x < y;
  case 0x11: return x > y;
  case 0x12: return (x ^ sign) < (y ^ sign);
  case 0x13: return (x ^ sign) > (y ^ sign);
  case 0x14: return x == y;
  case 0x16: return x & y;
  case 0x17: return x | y;
  case 0x18: return x ^ y;
  case 0x1a: return x < 32 ? (B)(y >> (8 * (31 - (int)x))) : 0;
  case 0x1b: return x < 256 ? y << (int)x : 0;
  case 0x1c: return x < 256 ? y >> (int)x : 0;
  case 0x1d: {
    U fill = y & sign ? ~(U)0 : 0;
    return x < 256 ? ((y ^ fill) >> (int)x) ^ fill : fill;
  }
  default: abort();
  }
}

static void encode_word(B *out, U word) {
  for (int i = 31; i >= 0; --i, word >>= 8)
    out[i] = (B)word;
}

enum Form { Push, Dup, Swap, PushSwap };
static void check_form(B op, enum Form form, unsigned depth, unsigned width,
                       U value, const U input[17]) {
  B data[17 * 32], expected[sizeof data], code[256];
  U stack[18];
  unsigned size = 0, pc = 0;
  for (unsigned i = 0; i < 17; i++) {
    stack[size++] = input[i];
    encode_word(data + i * 32, input[i]);
    code[pc++] = 0x61;
    code[pc++] = (i * 32) >> 8;
    code[pc++] = i * 32;
    code[pc++] = 0x35; // CALLDATALOAD
  }
  Gas gas = 17 * 6;
  if (form == Push || form == PushSwap) {
    B temp[32];
    encode_word(temp, value);
    code[pc++] = 0x5f + width;
    memcpy(code + pc, temp + 32 - width, width);
    pc += width;
    stack[size++] = value;
    gas += 3;
  }
  if (form == Dup) {
    code[pc++] = 0x7f + depth;
    stack[size] = stack[size - depth];
    size++;
    gas += 3;
  }
  if (form == Swap || form == PushSwap) {
    unsigned offset = form == PushSwap ? 1 : depth;
    code[pc++] = 0x8f + offset;
    U old = stack[size - 1];
    stack[size - 1] = stack[size - 1 - offset];
    stack[size - 1 - offset] = old;
    gas += 3;
  }
  code[pc++] = op;
  gas += op == 2 || (op >= 4 && op <= 7) ? 5 : 3;
  U x = stack[--size];
  stack[size - 1] = binary(op, x, stack[size - 1]);

  // Return the complete stack top first. Each PUSH2/MSTORE pair costs 6
  // plus 3 for expansion. The quadratic term is zero for <= 17 words.
  for (unsigned i = 0; i < size; i++) {
    encode_word(expected + i * 32, stack[size - i - 1]);
    code[pc++] = 0x61;
    code[pc++] = (i * 32) >> 8;
    code[pc++] = i * 32;
    code[pc++] = 0x52;
  }
  memcpy(code + pc, "\x59\x5f\xf3", 3); // MSIZE, PUSH0, RETURN
  pc += 3;
  gas += 9 * size + 4;
  World w = {.fork = Osaka};
  Account *a = account(&w, 310);
  a->exists = true;
  a->code = SPAN(code, pc);
  Frame f = {.self = a, .gas = gas, .input = SPAN(data, sizeof data)};
  // Reach adaptive promotion before the last exact/short pair. A schedule
  // exists immediately for short code, but the region starts in Tier 0.
  for (int visit = 1; visit <= HOT_VISITS; ++visit) {
    Result r = invoke(&w, f, 310, 241);
    bool ok = r.status == 1 && !r.gas && r.output.n == size * 32 &&
              !memcmp(r.output.p, expected, r.output.n);
    if (!ok)
      fprintf(stderr, "binary op=%02x form=%d depth=%u width=%u gas=%lld\n",
              op, form, depth, width, (long long)gas);
    assert(ok);
    Frame shortfall = f;
    shortfall.gas--;
    r = invoke(&w, shortfall, 310, 241);
    assert(!r.status && !r.gas && !r.output.n);
  }
  clear(&w.arena);
}

void test_binary_fusions(void) {
  static const B ops[] = {1, 2, 3, 4, 5, 6, 7, 0x10, 0x11, 0x12,
                          0x13, 0x14, 0x16, 0x17, 0x18, 0x1a, 0x1b, 0x1c, 0x1d};
  static const U edges[] = {0, 1, 31, 32, 63, 64, 127, 128, 255, 256, 257,
                            UINT32_MAX, UINT64_MAX, ((U)1 << 160) - 1,
                            (U)1 << 255, ~(U)0};
  uint32_t seed = 0x165a;
  for (unsigned i = 0; i < 64; i++) {
    U input[17] = {0};
    for (unsigned k = 0; k < 17; k++) {
      for (unsigned j = 0; j < 8; j++) {
        seed = seed * 1664525u + 1013904223u;
        input[k] = input[k] << 32 | seed;
      }
    }
    unsigned depth = i % 16 + 1;
    U value = i < 16 ? edges[i] : input[0] >> (8 * (31 - i % 32));
    if (i >= 16 && i < 32)
      input[16] = edges[i - 16];
    else if (i >= 32 && i < 48)
      input[16 - depth] = edges[i - 32];
    unsigned width = i < 16 ? 32 : i % 32 + 1;
    for (unsigned j = 0; j < sizeof ops; j++)
      for (int form = Push; form <= PushSwap; form++)
        check_form(ops[j], form, depth, width, value, input);
  }
}

// A conditional jump may target a real marker or a 0x5b in PUSH data.
// Only the taken branch should inspect the destination. Change the input
// between visits so that a linked target cannot become unconditional.
static void check_branch(B op, unsigned depth, bool valid) {
  B code[128], data[17 * 32] = {0};
  unsigned pc = 0;
  for (unsigned i = 0; i < 17; ++i) {
    code[pc++] = 0x61;
    code[pc++] = (i * 32) >> 8;
    code[pc++] = i * 32;
    code[pc++] = 0x35;
  }
  unsigned a = 16, b = 15;
  Gas gas = 17 * 6 + 3 + 3 + 10; // operands, comparison, PUSH1, JUMPI
  if (depth) {
    code[pc++] = 0x7f + depth;
    gas += 3;
    a = 17 - depth;
    if (op != 0x15) {
      b = a;
      unsigned second = depth == 1 ? 3 : 2;
      code[pc++] = 0x7f + second;
      gas += 3;
      a = 18 - second;
    }
  }
  code[pc++] = op;
  code[pc++] = 0x60;
  unsigned target = pc++;
  code[pc++] = 0x57;
  // Return 0x11 on fallthrough and 0x22 on the taken branch. Each exit
  // costs 16 including one memory word, plus one for a taken JUMPDEST.
  memcpy(code + pc, "\x60\x11\x5f\x52\x60\x20\x5f\xf3", 8);
  pc += 8;
  code[target] = valid ? pc : pc + 10;
  code[pc++] = 0x5b;
  memcpy(code + pc, "\x60\x22\x5f\x52\x60\x20\x5f\xf3\x60\x5b", 10);
  pc += 10;
  World w = {.fork = Osaka};
  Account *account_code = account(&w, 311);
  account_code->exists = true;
  account_code->code = SPAN(code, pc);
  for (int visit = 0; visit < HOT_VISITS * 2; ++visit) {
    bool taken = visit % 2 == 0;
    // LT compares a < 1, GT compares a > 1, EQ compares a == 1.
    if (op != 0x15)
      encode_word(data + 32 * b, 1);
    U x = op == 0x11 ? (taken ? 2 : 1)
          : op == 0x14 ? taken
                       : !taken;
    encode_word(data + 32 * a, x);
    Frame frame = {.self = account_code, .gas = gas + 16 + taken,
                   .input = SPAN(data, sizeof data)};
    Result r = invoke(&w, frame, 311, 241);
    if (taken && !valid) {
      assert(!r.status && !r.gas && !r.output.n);
    } else {
      assert(r.status == 1 && !r.gas && r.output.n == 32);
      assert(load(r.output.p, 32) == (taken ? 0x22 : 0x11));
    }
  }
  clear(&w.arena);
}

void test_branch_fusions(void) {
  static const B comparisons[] = {0x10, 0x11, 0x14, 0x15};
  for (unsigned i = 0; i < sizeof comparisons; i++)
    for (unsigned depth = 0; depth <= 16; depth++) {
      check_branch(comparisons[i], depth, false);
      check_branch(comparisons[i], depth, true);
    }
}

// The loop decrements the bottom slot, leaving every sentinel above it
// unchanged. Compare all slots after falling through at zero.
static void check_countdown(unsigned depth, unsigned step, unsigned rounds) {
  unsigned start = step * rounds;
  B code[160] = {0x61, start >> 8, start};
  unsigned pc = 3;
  for (unsigned i = 1; i <= depth; i++) {
    code[pc++] = 0x60;
    code[pc++] = i;
  }
  unsigned target = pc;
  B loop[] = {0x5b, 0x8f + depth, 0x60, step, 0x90, 0x03,
              0x80, 0x90 + depth, 0x90, 0x60, target, 0x57};
  memcpy(code + pc, loop, sizeof loop);
  pc += sizeof loop;
  for (unsigned slot = 0; slot <= depth; slot++) {
    code[pc++] = 0x61;
    code[pc++] = (32 * slot) >> 8;
    code[pc++] = 32 * slot;
    code[pc++] = 0x52;
  }
  memcpy(code + pc, "\x59\x5f\xf3", 3);
  pc += 3;
  // The loop body pays for one marker, eight 3-gas operations and JUMPI.
  Gas gas = 12 * (depth + 1) + 35 * rounds + 4;
  World w = {.fork = Osaka};
  Account *a = account(&w, 312);
  a->exists = true;
  a->code = SPAN(code, pc);
  for (int visit = 0; visit < HOT_VISITS; ++visit) {
    Frame frame = {.self = a, .gas = gas};
    Result r = invoke(&w, frame, 312, 241);
    assert(r.status == 1 && !r.gas && r.output.n == (depth + 1) * 32);
    for (unsigned slot = 0; slot <= depth; ++slot)
      assert(load(r.output.p + 32 * slot, 32) == depth - slot);
    frame.gas--;
    r = invoke(&w, frame, 312, 241);
    assert(!r.status && !r.gas && !r.output.n);
  }
  clear(&w.arena);
}

void test_countdown_fusions(void) {
  static const B steps[] = {1, 7, 255};
  static const B rounds[] = {1, 2, 5, 17};
  for (unsigned depth = 1; depth <= 15; ++depth)
    for (unsigned i = 0; i < sizeof steps; ++i)
      for (unsigned j = 0; j < sizeof rounds; ++j)
        check_countdown(depth, steps[i], rounds[j]);
}
