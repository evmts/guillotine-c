#include "evm.h"
#include <pthread.h>
#include <sys/mman.h>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
// A schedule is a flat array of 8-byte items. Each item names a handler and
// carries a 16-bit and a 32-bit operand. Wider PUSH data follows its item as
// one or four raw words. Every block starts with a BEGIN item that checks the
// stack and charges the static gas of the whole block.
//
// A schedule fills in one region at a time. The map holds, for each region
// entry (offset zero, a JUMPDEST, or the fall-through of a region that hit its
// size cap), either the item index of its compiled block or a count of visits
// so far. An entry becomes hot on its third visit, and the region from there
// to the next unconditional exit or the size cap is compiled. Cold entries
// keep running in Tier 0, so code that runs once is never compiled.
typedef union {
  struct {
    uint16_t h, a;
    uint32_t b;
  };
  uint64_t raw;
} DispatchItem;
_Static_assert(sizeof(DispatchItem) == 8, "dispatch layout");
static inline U sdivide(U a, U b, bool rem) {
  bool neg = (I)a < 0, flip = (I)b < 0;
  U x = divide(neg ? -a : a, flip ? -b : b, rem);
  return (neg ^ (!rem && flip)) ? -x : x;
}
// name, opcode, result. `a` is the top of the stack and `b` the word below.
#define BINOPS(X)                                                              \
  X(ADD, 0x01, a + b)                                                          \
  X(MUL, 0x02, multiply(a, b))                                                 \
  X(SUB, 0x03, a - b)                                                          \
  X(DIV, 0x04, divide(a, b, false))                                            \
  X(SDIV, 0x05, sdivide(a, b, false))                                          \
  X(MOD, 0x06, divide(a, b, true))                                             \
  X(SMOD, 0x07, sdivide(a, b, true))                                           \
  X(LT, 0x10, a < b)                                                           \
  X(GT, 0x11, a > b)                                                           \
  X(SLT, 0x12, (I)a < (I)b)                                                    \
  X(SGT, 0x13, (I)a > (I)b)                                                    \
  X(EQ, 0x14, a == b)                                                          \
  X(AND, 0x16, a &b)                                                           \
  X(OR, 0x17, a | b)                                                           \
  X(XOR, 0x18, a ^ b)                                                          \
  X(BYTE, 0x1a, a >= 32 ? 0 : (B)(b >> (248 - 8 * (int)a)))                    \
  X(SHL, 0x1b, a >= 256 ? 0 : b << (int)a)                                     \
  X(SHR, 0x1c, a >= 256 ? 0 : b >> (int)a)                                     \
  X(SAR, 0x1d, (I)b >> (a >= 256 ? 255 : (int)a))
// Handler ids below 256 are opcodes. Each binary operation also has four
// fused forms at consecutive ids: PUSH+OP, DUPn+OP, SWAPn+OP and
// PUSH+SWAP1+OP.
enum {
  H_BEGIN = 256,
  H_T0NEXT,
  H_PUSH,
  H_PUSH64,
  H_PUSH256,
  H_POPN,
  H_JUMP_S,
  H_JUMPI_S,
  H_ISZERO_JUMPI,
  H_LT_JUMPI,
  H_GT_JUMPI,
  H_EQ_JUMPI,
  H_MASK160,
  H_DUP2_MSTORE,
  H_PUSH_MLOAD,
  H_PUSH_MSTORE,
  H_FALL,
  H_MLOAD_PUSH_SAR,
  H_DUP_ADD_MLOAD,
  H_DUP1_SWAP2_MUL,
  H_DUP1_SWAP2_ADD,
  H_DUP_DUP_LT_JUMPI,
  H_DUP_DUP_GT_JUMPI,
  H_DUP_DUP_EQ_JUMPI,
  H_PUSH_SWAP1_DIV,
  H_MUL_ADD,
  H_SWAP1_POP,
  H_COUNTDOWN,
  H_WIDE_ADD,
  H_WIDE_AND,
  H_WIDE_OR,
  H_WIDE_XOR,
  H_DUP_SHIFT_XOR,
  H_DUP_ISZERO_JUMPI,

#define X(N, O, E) H_IMM_##N, H_DUP_##N, H_SWAP_##N, H_RIMM_##N,
  BINOPS(X)
#undef X
      H_COUNT
};
#ifdef INSTRUMENT_VM
#include "trace.inc"
#define OBSERVE(...)                                                           \
  do {                                                                         \
    __VA_ARGS__;                                                               \
  } while (0)
#else
#define OBSERVE(...) ((void)0)
#endif
struct Schedule {
  DispatchItem *items, *end;
  uint32_t *map;
  uint32_t count;
};
static const uint16_t fused[256] = {
#define X(N, O, E) [O] = H_IMM_##N,
    BINOPS(X)
#undef X
};
// Tier 0 heat is two per call and one per taken jump. Code gets a schedule,
// and with it per-target visit counts, once its heat reaches one unit per 512
// bytes. Below that, clearing the map would cost more than it saves.
enum { CALL_HEAT = 2, HEAT_SHIFT = 9, MAX_SCHEDULED = 49152 };
// A region stops at the first conditional jump this many bytes past its
// entry, so a hot loop header does not drag a long cold tail into the schedule.
enum { REGION_BYTES = 128 };
// Map values from SEEN up count visits downward from UNSEEN. COLD and BAD are
// answers from visit(), never stored.
#define UNSEEN UINT32_MAX
#define BAD UINT32_MAX
#define COLD (UINT32_MAX - 1)
#define SEEN (UINT32_MAX - 255)
#ifdef FORCE_TIER1
#define HOT 1u
#else
#define HOT ((uint32_t)HOT_VISITS)
#endif
static int cost(B op) {
  if (op >= 0x60 && op <= 0x9f)
    return 3;
  switch (op) {
  case 1:
  case 3:
  case 0x10 ... 0x1d:
  case 0x35:
  case 0x37:
  case 0x39:
  case 0x3e:
  case 0x51 ... 0x53:
  case 0x5e:
  case 0x49:
    return 3;
  case 2:
  case 4 ... 7:
  case 11:
  case 0x1e:
  case 0x47:
    return 5;
  case 8:
  case 9:
  case 0x56:
    return 8;
  case 10:
  case 0x57:
    return 10;
  case 0x20:
    return 30;
  case 0x30:
  case 0x32 ... 0x34:
  case 0x36:
  case 0x38:
  case 0x3a:
  case 0x3d:
  case 0x41 ... 0x46:
  case 0x48:
  case 0x4a:
  case 0x50:
  case 0x58 ... 0x5a:
  case 0x5f:
    return 2;
  case 0x40:
    return 20;
  case 0x5b:
    return 1;
  case 0x5c:
  case 0x5d:
    return 100;
  case 0xf0:
  case 0xf5:
    return 32000;
  default:
    return 0;
  }
}
// Words popped and pushed by an opcode, or false when the fork lacks it.
static bool shape(int h, B op, int *in, int *out) {
  int since = Frontier, i, o;
  switch (op) {
  case 0x00:
  case 0x5b:
    i = 0, o = 0;
    break;
  case 0x01 ... 0x07:
  case 0x0a:
  case 0x0b:
  case 0x10 ... 0x14:
  case 0x16 ... 0x18:
  case 0x1a:
  case 0x20:
    i = 2, o = 1;
    break;
  case 0x1b ... 0x1d:
    i = 2, o = 1, since = Constantinople;
    break;
  case 0x08:
  case 0x09:
    i = 3, o = 1;
    break;
  case 0x15:
  case 0x19:
  case 0x31:
  case 0x35:
  case 0x3b:
  case 0x40:
  case 0x51:
  case 0x54:
    i = 1, o = 1;
    break;
  case 0x1e:
    i = 1, o = 1, since = Osaka;
    break;
  case 0x30:
  case 0x32 ... 0x34:
  case 0x36:
  case 0x38:
  case 0x3a:
  case 0x41 ... 0x45:
  case 0x58 ... 0x5a:
  case 0x60 ... 0x7f:
    i = 0, o = 1;
    break;
  case 0x37:
  case 0x39:
    i = 3, o = 0;
    break;
  case 0x3c:
    i = 4, o = 0;
    break;
  case 0x3d:
    i = 0, o = 1, since = Byzantium;
    break;
  case 0x3e:
    i = 3, o = 0, since = Byzantium;
    break;
  case 0x3f:
    i = 1, o = 1, since = Constantinople;
    break;
  case 0x46:
  case 0x47:
    i = 0, o = 1, since = Istanbul;
    break;
  case 0x48:
    i = 0, o = 1, since = London;
    break;
  case 0x49:
  case 0x5c:
    i = 1, o = 1, since = Cancun;
    break;
  case 0x4a:
    i = 0, o = 1, since = Cancun;
    break;
  case 0x50:
  case 0x56:
  case 0xff:
    i = 1, o = 0;
    break;
  case 0x52:
  case 0x53:
  case 0x55:
  case 0x57:
  case 0xf3:
    i = 2, o = 0;
    break;
  case 0x5d:
    i = 2, o = 0, since = Cancun;
    break;
  case 0x5e:
    i = 3, o = 0, since = Cancun;
    break;
  case 0x5f:
    i = 0, o = 1, since = Shanghai;
    break;
  case 0x80 ... 0x8f:
    i = op - 0x7f, o = i + 1;
    break;
  case 0x90 ... 0x9f:
    i = op - 0x8e, o = i;
    break;
  case 0xa0 ... 0xa4:
    i = op - 0xa0 + 2, o = 0;
    break;
  case 0xf0:
    i = 3, o = 1;
    break;
  case 0xf1:
  case 0xf2:
    i = 7, o = 1;
    break;
  case 0xf4:
    i = 6, o = 1, since = Homestead;
    break;
  case 0xf5:
    i = 4, o = 1, since = Constantinople;
    break;
  case 0xfa:
    i = 6, o = 1, since = Byzantium;
    break;
  case 0xfd:
    i = 2, o = 0, since = Byzantium;
    break;
  default:
    return false;
  }
  *in = i;
  *out = o;
  return h >= since;
}
// Per-fork stack and gas facts. An opcode is legal at depth n when
// n - need <= span as unsigned values. Undefined opcodes have need = INVALID.
typedef struct {
  uint16_t need, span, cost;
  int16_t delta;
} OpInfo;
enum { INVALID = 0xffff };
static OpInfo optab[Osaka + 1][256];
static pthread_once_t tables = PTHREAD_ONCE_INIT;
static void init_tables(void) {
  for (int h = 0; h <= Osaka; h++)
    for (int op = 0; op < 256; op++) {
      int in, out;
      if (!shape(h, op, &in, &out)) {
        optab[h][op] = (OpInfo){INVALID, 0, 0, 0};
        continue;
      }
      int limit = 1024 - (out > in ? out - in : 0);
      optab[h][op] = (OpInfo){in, limit - in, cost(op), out - in};
    }
}
// These opcodes read the gas counter or leave the frame, so each one is the
// last item of its block and runs after the block's whole static charge.
static bool ends_block(B op) {
  return op == 0x00 || op == 0x55 || op == 0x56 || op == 0x57 || op == 0x5a ||
         op >= 0xf0;
}
// Read a PUSH immediate, zero-filling bytes past the end of the code.
static inline U immediate(Bytes code, size_t at, size_t len) {
  if (len <= 8 && at + 8 <= code.n) {
    uint64_t x;
    memcpy(&x, code.p + at, 8);
    return __builtin_bswap64(x) >> (64 - 8 * len);
  }
  if (at + len <= code.n)
    return load(code.p + at, len);
  B wide[32] = {0};
  if (at < code.n)
    memcpy(wide, code.p + at, code.n - at);
  return load(wide, len);
}
// Create an empty schedule. Item space for the worst case is reserved but
// stays untouched until a region is compiled into it.
Schedule *compile_code(Arena *ar, Bytes code, int fork) {
  (void)fork;
  if (code.n > MAX_SCHEDULED)
    return NULL;
  size_t n = code.n;
  Schedule *s = alloc(ar, sizeof(*s));
  s->items = alloc(ar, (3 * n + 16) * sizeof(DispatchItem));
  s->end = s->items + 3 * n + 16;
  s->map = alloc(ar, (n + 1) * 4);
  memset(s->map, 255, (n + 1) * 4);
  s->count = 0;
  return s;
}
// Compile from `start`, which must begin an instruction, to the next
// unconditional exit, already compiled JUMPDEST, or conditional jump past the
// size cap. Returns the index of the region's first item. Every instruction is
// compiled at most once, so a schedule holds at most two items per code byte
// plus one per region.
static __attribute__((noinline)) uint32_t region(Schedule *s, Bytes code,
                                                 int fork, size_t start) {
  pthread_once(&tables, init_tables);
#ifdef INSTRUMENT_VM
  uint64_t started = clock_ns();
#endif
  const OpInfo *tab = optab[fork];
  const B *c = code.p;
  size_t n = code.n, pc = start;
  DispatchItem *out = s->items + s->count, *block = NULL;
  uint32_t first = s->count;
  int need = 0, peak = 0, delta = 0;
  uint32_t gas = 0;
#define OPEN()                                                                 \
  do {                                                                         \
    if (!block) {                                                              \
      block = out++;                                                           \
      OBSERVE(if (trace.dispatch) trace.blocks++);                             \
      need = peak = delta = 0;                                                 \
      gas = 0;                                                                 \
    }                                                                          \
  } while (0)
#define CLOSE()                                                                \
  do {                                                                         \
    if (block) {                                                               \
      block->h = H_BEGIN;                                                      \
      block->a = need > 1024 ? 1025 : need;                                    \
      block->b = gas | (uint32_t)(peak > 1024 ? 1025 : peak) << 20;            \
      block = NULL;                                                            \
    }                                                                          \
  } while (0)
#define USE(x)                                                                 \
  do {                                                                         \
    const OpInfo *q = &tab[x];                                                 \
    if (q->need - delta > need)                                                \
      need = q->need - delta;                                                  \
    delta += q->delta;                                                         \
    if (delta > peak)                                                          \
      peak = delta;                                                            \
    gas += q->cost;                                                            \
  } while (0)
#define EMIT(H, A, V)                                                          \
  do {                                                                         \
    *out++ = (DispatchItem){.h = (H), .a = (A), .b = (V)};                     \
  } while (0)
// Static targets stay code offsets. Offset n never maps to an item, and a
// target that is not a 0x5b byte is replaced by it.
#define DEST(x)                                                                \
  ((x) < n && c[(size_t)(x)] == 0x5b ? (uint32_t)(x) : (uint32_t)n)
// After a conditional jump: end the region once it is long enough.
#define CAP()                                                                  \
  do {                                                                         \
    CLOSE();                                                                   \
    if (pc - start >= REGION_BYTES && pc < n) {                                \
      EMIT(H_FALL, 0, (uint32_t)pc);                                           \
      goto done;                                                               \
    }                                                                          \
  } while (0)
#define FUSABLE(x) (fused[x] && tab[x].need != INVALID)
  while (pc < n) {
    B op = c[pc];
    if (op == 0x5b) {
      CLOSE();
      if (s->map[pc] < SEEN) {
        // Join the region that already owns this JUMPDEST. The item sits
        // outside any block, so it charges nothing.
        EMIT(H_FALL, 0, (uint32_t)pc);
        goto done;
      }
      OPEN();
      s->map[pc++] = (uint32_t)(block - s->items);
      gas = 1;
      continue;
    }
    // The gas field of a block header holds 20 bits.
    if (gas > 900000)
      CLOSE();
    OPEN();
    if (tab[op].need == INVALID) {
      EMIT(0xfe, 0, 0);
      goto done;
    }
    B nb = pc + 1 < n ? c[pc + 1] : 0;
    if (op == 0x51 && nb >= 0x60 && nb <= 0x7f && pc + nb - 0x5d < n &&
        c[pc + nb - 0x5d] == 0x1d && FUSABLE(0x1d)) {
      U shift = immediate(code, pc + 2, nb - 0x5f);
      if (shift >= 192) {
        USE(op);
        USE(nb);
        USE(0x1d);
        EMIT(H_MLOAD_PUSH_SAR, shift >= 256 ? 63 : (unsigned)shift - 192, 0);
        pc += nb - 0x5c;
        continue;
      }
    }
    if (op == 2 && nb == 1) {
      USE(op);
      USE(nb);
      EMIT(H_MUL_ADD, 0, 0);
      pc += 2;
    } else if (op >= 0x5f && op <= 0x7f) {
      size_t len = op - 0x5f, next = pc + 1 + len;
      U imm = len ? immediate(code, pc + 1, len) : 0;
      nb = next < n ? c[next] : 0;
      B after = next + 1 < n ? c[next + 1] : 0;
      USE(op);
      pc = next + 1;
      if (!imm && (nb == 1 || nb == 0x17 || nb == 0x18 || nb == 0x50 ||
                   ((nb == 0x1b || nb == 0x1c || nb == 0x1d) && FUSABLE(nb)))) {
        // Identity operations consume gas and require the intermediate stack
        // height even though there is no instruction left to dispatch.
        USE(nb);
      } else if (nb == 0x56) {
        USE(nb);
        EMIT(H_JUMP_S, 0, DEST(imm));
        goto done;
      } else if (nb == 0x57) {
        USE(nb);
        EMIT(H_JUMPI_S, 0, DEST(imm));
        CAP();
      } else if (imm <= UINT32_MAX && FUSABLE(nb)) {
        USE(nb);
        EMIT(fused[nb], 0, (uint32_t)imm);
      } else if (imm && imm <= UINT64_MAX && nb == 0x90 && after == 4) {
        Divisor v = divisor((uint64_t)imm);
        USE(nb);
        USE(after);
        EMIT(H_PUSH_SWAP1_DIV, v.shift, 0);
        (out++)->raw = v.d;
        (out++)->raw = v.inverse;
        pc++;
      } else if (imm <= UINT32_MAX && nb == 0x90 && FUSABLE(after)) {
        USE(nb);
        USE(after);
        EMIT(fused[after] + 3, 0, (uint32_t)imm);
        pc++;
      } else if (imm <= UINT32_MAX && (nb == 0x51 || nb == 0x52) &&
                 !(nb == 0x51 && after >= 0x60 && after <= 0x7f &&
                   next + after - 0x5d < n && c[next + after - 0x5d] == 0x1d)) {
        USE(nb);
        EMIT(nb == 0x51 ? H_PUSH_MLOAD : H_PUSH_MSTORE, 0, (uint32_t)imm);
      } else if (nb == 0x16 && imm == MASK) {
        USE(nb);
        EMIT(H_MASK160, 0, 0);
      } else if (imm > UINT32_MAX &&
                 (nb == 1 || nb == 0x16 || nb == 0x17 || nb == 0x18)) {
        USE(nb);
        EMIT(nb == 1      ? H_WIDE_ADD
             : nb == 0x16 ? H_WIDE_AND
             : nb == 0x17 ? H_WIDE_OR
                          : H_WIDE_XOR,
             0, 0);
        memcpy(out, &imm, 32);
        out += 4;
      } else {
        pc = next;
        if (imm <= UINT32_MAX)
          EMIT(H_PUSH, 0, (uint32_t)imm);
        else if (imm <= UINT64_MAX) {
          EMIT(H_PUSH64, 0, 0);
          (out++)->raw = (uint64_t)imm;
        } else {
          EMIT(H_PUSH256, 0, 0);
          memcpy(out, &imm, 32);
          out += 4;
        }
      }
    } else if ((op == 0x10 || op == 0x11 || op == 0x14 || op == 0x15) &&
               nb >= 0x60 && nb <= 0x7f && pc + nb - 0x5d < n &&
               c[pc + nb - 0x5d] == 0x57) {
      size_t len = nb - 0x5f;
      U dest = load(c + pc + 2, len);
      USE(op);
      USE(nb);
      USE(0x57);
      EMIT(op == 0x15   ? H_ISZERO_JUMPI
           : op == 0x10 ? H_LT_JUMPI
           : op == 0x11 ? H_GT_JUMPI
                        : H_EQ_JUMPI,
           0, DEST(dest));
      pc += len + 3;
      CAP();
    } else if (op >= 0x80 && op <= 0x9f) {
      bool dup = op < 0x90;
      USE(op);
      pc++;
      B third = pc + 1 < n ? c[pc + 1] : 0;
      B pushop = pc + 2 < n ? c[pc + 2] : 0;
      // SWAPn, PUSH1 k, SWAP1, SUB, DUP1, SWAP(n+1), SWAP1,
      // PUSH target, JUMPI. Only slot n changes, even on fallthrough.
      if (!dup && op < 0x9f && nb == 0x60 && pushop == 0x90 && pc + 7 < n &&
          c[pc + 3] == 3 && c[pc + 4] == 0x80 && c[pc + 5] == op + 1 &&
          c[pc + 6] == 0x90 && c[pc + 7] >= 0x60 && c[pc + 7] <= 0x7f &&
          pc + 8 + (c[pc + 7] - 0x5f) < n &&
          c[pc + 8 + (c[pc + 7] - 0x5f)] == 0x57) {
        size_t len = c[pc + 7] - 0x5f;
        U dest = immediate(code, pc + 8, len);
        USE(nb);
        USE(0x90);
        USE(3);
        USE(0x80);
        USE(op + 1);
        USE(0x90);
        USE(c[pc + 7]);
        USE(0x57);
        EMIT(H_COUNTDOWN, (third << 8) | (op - 0x8f), DEST(dest));
        pc += 9 + len;
        CAP();
      } else if (op == 0x80 && nb == 0x60 &&
                 (pushop == 0x1b || pushop == 0x1c) && FUSABLE(pushop) &&
                 pc + 3 < n && c[pc + 3] == 0x18) {
        USE(nb);
        USE(pushop);
        USE(0x18);
        EMIT(H_DUP_SHIFT_XOR, pushop, third);
        pc += 4;
      } else if (dup && nb >= 0x80 && nb <= 0x8f &&
                 (third == 0x10 || third == 0x11 || third == 0x14) &&
                 pushop >= 0x60 && pushop <= 0x7f &&
                 pc + 3 + (pushop - 0x5f) < n &&
                 c[pc + 3 + (pushop - 0x5f)] == 0x57) {
        size_t len = pushop - 0x5f;
        U dest = immediate(code, pc + 3, len);
        USE(nb);
        USE(third);
        USE(pushop);
        USE(0x57);
        EMIT(third == 0x10   ? H_DUP_DUP_LT_JUMPI
             : third == 0x11 ? H_DUP_DUP_GT_JUMPI
                             : H_DUP_DUP_EQ_JUMPI,
             (op - 0x80) | ((nb - 0x80) << 4), DEST(dest));
        pc += 4 + len;
        CAP();
      } else if (dup && nb == 0x15 && third >= 0x60 && third <= 0x7f &&
                 pc + 2 + (third - 0x5f) < n &&
                 c[pc + 2 + (third - 0x5f)] == 0x57) {
        size_t len = third - 0x5f;
        U dest = immediate(code, pc + 2, len);
        USE(nb);
        USE(third);
        USE(0x57);
        EMIT(H_DUP_ISZERO_JUMPI, op - 0x80, DEST(dest));
        pc += 3 + len;
        CAP();
      } else if (op == 0x90 && nb == 0x50) {
        USE(nb);
        EMIT(H_SWAP1_POP, 0, 0);
        pc++;
      } else if (dup && nb == 1 && third == 0x51) {
        USE(nb);
        USE(third);
        EMIT(H_DUP_ADD_MLOAD, op - 0x80, 0);
        pc += 2;
      } else if (op == 0x80 && nb == 0x91 && (third == 1 || third == 2)) {
        USE(nb);
        USE(third);
        EMIT(third == 1 ? H_DUP1_SWAP2_ADD : H_DUP1_SWAP2_MUL, 0, 0);
        pc += 2;
      } else if (FUSABLE(nb)) {
        USE(nb);
        EMIT(fused[nb] + (dup ? 1 : 2), dup ? op - 0x7f : op - 0x8f, 0);
        pc++;
      } else if (op == 0x81 && nb == 0x52) {
        USE(nb);
        EMIT(H_DUP2_MSTORE, 0, 0);
        pc++;
      } else
        EMIT(op, 0, 0);
    } else if (op == 0x50) {
      int k = 0;
      while (pc < n && c[pc] == 0x50 && k < 1000) {
        USE(0x50);
        pc++;
        k++;
      }
      EMIT(k == 1 ? 0x50 : H_POPN, k, 0);
    } else {
      USE(op);
      EMIT(op, 0, (uint32_t)pc);
      pc++;
      if (op == 0x00 || op == 0x56 || op == 0xf3 || op == 0xfd || op == 0xff)
        goto done;
      if (op == 0x57)
        CAP();
      else if (ends_block(op))
        CLOSE();
    }
  }
  // Running off the end of the code is STOP.
  EMIT(0x00, 0, 0);
done:
  CLOSE();
  if (out > s->end)
    abort();
  s->count = (uint32_t)(out - s->items);
  if (c[start] != 0x5b)
    s->map[start] = first;
  OBSERVE(if (trace.dispatch) trace.compile_ns += clock_ns() - started);
  return first;
#undef CAP
#undef OPEN
#undef CLOSE
#undef USE
#undef EMIT
#undef DEST
#undef FUSABLE
}
static bool warm(World *w, bool *p) {
  if (*p)
    return true;
  SAVE(w, *p);
  *p = true;
  return false;
}
static bool empty(Account *a) { return !a->nonce && !a->balance && !a->code.n; }
static bool delegated(World *w, Account *a) {
  return w->fork >= Prague && a->code.n == 23 &&
         !memcmp(a->code.p, "\xef\x01\0", 3);
}
static void touch(World *w, Account *a) {
  if (!a->touched) {
    SAVE(w, a->touched);
    a->touched = true;
  }
  if (!a->exists) {
    SAVE(w, a->exists);
    a->exists = true;
  }
}
Result invoke(World *w, Frame f, U target, int op) {
  bool create = op == 240 || op == 245;
  Account *a = f.self, *from = NULL;
  if (f.depth > 1024)
    return (Result){0, f.gas, {0}};
  if (f.value && op != 244) {
    from = account(w, f.caller);
    if (from->balance < f.value)
      return (Result){0, f.gas, {0}};
  }
  size_t mark = w->undo;
  Gas refund = w->refund;
  size_t log_mark = w->logs.n;
  if (create) {
    if (a->nonce || a->code.n)
      return (Result){0};
    for (size_t i = 0; i < a->cap; i++)
      if (a->table[i] && a->table[i]->v)
        return (Result){0};
    SAVE(w, a->created);
    a->created = true;
    SAVE(w, a->nonce);
    a->nonce = w->fork >= Spurious;
  }
  if (op != 244 && op != 242) {
    if (f.value) {
      SAVE(w, from->balance);
      SAVE(w, a->balance);
      from->balance -= f.value;
      a->balance += f.value;
    }
    // EIP-161's historical exception: a zero-value call to the existing
    // empty RIPEMD account leaves it touched even if the caller reverts.
    if (!create && !f.value && w->fork >= Spurious && a->addr == 3 &&
        a->exists && empty(a))
      a->touched = true;
    else if (create || a->exists || f.value || w->fork < Spurious)
      touch(w, a);
  }
  Result r;
  int id = create ? 0 : pre_id(w->fork, target);
  if (id) {
    OBSERVE(if (trace.dispatch) trace.pre[id]++);
    r = precompile(w, id, f.input, f.gas);
  } else {
    if (create)
      f.owner = NULL;
    else {
      Account *t = f.owner ? f.owner : account(w, target);
      if (delegated(w, t)) {
        t = account(w, load(t->code.p + 3, 20));
        // EIP-7702 resolves an active precompile to empty execution code.
        if (pre_id(w->fork, t->addr))
          return (Result){1, f.gas, {0}};
      }
      f.code = t->code;
      f.owner = t;
    }
    r = execute(w, f);
  }
  if (create && r.status == 1) {
    if ((w->fork >= Spurious && r.output.n > 24576) ||
        (w->fork >= London && r.output.n && r.output.p[0] == 239))
      r = (Result){0};
    else if (r.output.n > (size_t)r.gas / 200) {
      if (w->fork >= Homestead)
        r = (Result){0};
    } else {
      r.gas -= 200 * r.output.n;
      SAVE(w, a->code);
      a->code = r.output;
      SAVE(w, a->schedule);
      a->schedule = NULL;
      a->heat = 0;
    }
  }
  if (r.status != 1) {
    revert(w, mark);
    w->logs.n = log_mark;
    w->refund = refund;
  }
  return r;
}
// EVM children share their parent's region. An independent execution from a
// host callback borrows a temporary region while the thread's cache is busy.
enum { STACK_WORDS = 1025 * 1025 + 64 };
static pthread_key_t stack_key;
static pthread_once_t stack_once = PTHREAD_ONCE_INIT;
static _Thread_local U *stacks;
static _Thread_local bool stack_busy;
static void unmap_stack(void *p) {
  if (munmap(p, STACK_WORDS * sizeof(U)))
    abort();
  if (p == stacks)
    stacks = NULL;
}
static void init_stack_key(void) {
  if (pthread_key_create(&stack_key, unmap_stack))
    abort();
}
static __attribute__((noinline)) U *stack_region(void) {
  if (!stacks || stack_busy) {
    U *p = mmap(NULL, STACK_WORDS * sizeof(U), PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
      abort();
    if (stack_busy)
      return p;
    if (pthread_once(&stack_once, init_stack_key) ||
        pthread_setspecific(stack_key, p))
      abort();
    stacks = p;
  }
  stack_busy = true;
  return stacks;
}
// Memory buffers are reused across sibling calls.
typedef struct Scratch {
  struct Scratch *next;
  B *memory;
  size_t capacity;
} Scratch;
static void copy(B *p, Bytes b, U off, size_t n) {
  size_t z = off >= b.n ? 0 : MIN(n, b.n - (size_t)off);
  if (z)
    memcpy(p, b.p + (size_t)off, z);
  if (n > z)
    memset(p + z, 0, n - z);
}
// Distance back from `at` to the nearest byte that could be a PUSH whose
// data covers `at`, or 0 when no such byte exists.
static inline size_t backstep(const B *c, size_t at) {
#if defined(__AVX2__)
  if (at >= 32) {
    // Byte j of the window sits 32 - j before `at`. It covers `at` when it
    // lies in [0x5f + 32 - j, 0x7f], one unsigned compare after a subtract.
    static const B first[32] = {0x7f, 0x7e, 0x7d, 0x7c, 0x7b, 0x7a, 0x79, 0x78,
                                0x77, 0x76, 0x75, 0x74, 0x73, 0x72, 0x71, 0x70,
                                0x6f, 0x6e, 0x6d, 0x6c, 0x6b, 0x6a, 0x69, 0x68,
                                0x67, 0x66, 0x65, 0x64, 0x63, 0x62, 0x61, 0x60},
                   span[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10,
                               11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21,
                               22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
    __m256i d =
        _mm256_sub_epi8(_mm256_loadu_si256((const __m256i *)(c + at - 32)),
                        _mm256_loadu_si256((const __m256i *)first));
    uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(
        _mm256_min_epu8(d, _mm256_loadu_si256((const __m256i *)span)), d));
    return mask ? (size_t)__builtin_clz(mask) + 1 : 0;
  }
#endif
  size_t limit = at < 32 ? at : 32;
  for (size_t d = 1; d <= limit; d++)
    if (c[at - d] >= 0x5f + d && c[at - d] <= 0x7f)
      return d;
  return 0;
}
// Decide whether code[t], a 0x5b byte, starts an instruction. A byte starts
// one when none of the 32 bytes before it is a PUSH long enough to cover it.
// Step back to the nearest covering candidate until that holds, then decode
// forward. This avoids scanning the contract from offset zero.
static bool jumpdest(Bytes code, size_t t) {
  OBSERVE(if (trace.dispatch) trace.proofs++);
  const B *c = code.p;
  size_t at = t;
  for (int steps = 0; at; steps++) {
    size_t back = backstep(c, at);
    if (!back)
      break;
    at = steps < 64 ? at - back : 0;
  }
  while (at < t)
    at += c[at] >= 0x60 && c[at] <= 0x7f ? c[at] - 0x5e : 1;
  return at == t;
}
// Record an arrival at code offset t. Returns the item index of its block
// once the entry is hot, COLD while it should keep running in Tier 0, or BAD
// when a jump lands on a 0x5b byte inside PUSH data. `known` marks offsets
// reached by falling through, which start an instruction by construction.
static __attribute__((noinline)) uint32_t visit(Schedule *s, Bytes code,
                                                int fork, size_t t,
                                                bool known) {
  uint32_t v = s->map[t];
  if (v == UNSEEN && !known && !jumpdest(code, t))
    return BAD;
  if (UNSEEN - v + 1 >= HOT)
    return region(s, code, fork, t);
  s->map[t] = v - 1;
  return COLD;
}
static size_t rlp_head(B *p, size_t n, B base) {
  if (n < 56) {
    p[0] = base + n;
    return 1;
  }
  int k = 0;
  for (size_t x = n; x; x >>= 8)
    k++;
  p[0] = base + 55 + k;
  for (int i = 0; i < k; i++)
    p[k - i] = n >> (8 * i);
  return 1 + k;
}
// Append RLP([address, [topics...], data]) to the transaction's log buffer.
static void emit_log(World *w, U addr, const U *topics, int n, const B *data,
                     size_t len) {
  B dh[9], th[9], oh[9];
  size_t dn = len == 1 && data[0] < 128 ? 0 : rlp_head(dh, len, 128),
         tn = rlp_head(th, 33 * n, 192), body = 21 + tn + 33 * n + dn + len,
         on = rlp_head(oh, body, 192);
  if (w->logs.n + on + body > w->log_capacity) {
    w->log_capacity = 2 * (w->logs.n + on + body);
    B *next = alloc(&w->arena, w->log_capacity);
    if (w->logs.n)
      memcpy(next, w->logs.p, w->logs.n);
    w->logs.p = next;
  }
  B *p = w->logs.p + w->logs.n, word[32];
  memcpy(p, oh, on);
  p += on;
  store(word, addr);
  *p++ = 148;
  memcpy(p, word + 12, 20);
  p += 20;
  memcpy(p, th, tn);
  p += tn;
  for (int i = 0; i < n; i++) {
    *p++ = 160;
    store(p, topics[-i]);
    p += 32;
  }
  memcpy(p, dh, dn);
  p += dn;
  if (len)
    memcpy(p, data, len);
  w->logs.n += on + body;
}
// Handlers are separate functions that tail-call each other. With
// preserve_none every argument travels in a register: the frame context, the
// item pointer, the stack pointer, the gas counter and the four limbs of the
// top stack word. Arithmetic on the top word never touches memory.
//
// Stack layout for a frame holding n words: words 0..n-2 live in memory at
// c->stack[0..n-2], word n-1 lives in t0..t3, and sp == &c->stack[n-1], the
// slot the top word is written to when another word is pushed over it. An
// empty frame has sp == c->stack - 1, a scratch slot that absorbs that write.
#if defined(__clang__) && __has_attribute(preserve_none)
#define CC __attribute__((preserve_none))
#else
#define CC
#endif
typedef struct {
  World *w;
  const Frame *f;
  Bytes code, ret;
  B *mem;
  size_t size, pc;
  Scratch *scratch;
  U *stack;
  Account *self, *owner;
  Schedule *sched;
  DispatchItem *items;
  uint32_t *map;
  const OpInfo *tab;
  uint32_t *heat, threshold, local_heat;
  int h;
  DispatchItem tmp[2];
  // Jump targets this frame already proved, stored as target + 1.
  uint32_t proven[16];
#ifdef INSTRUMENT_VM
  bool in_tier1;
#endif
  Result r;
} Ctx;
#define ARGS                                                                   \
  Ctx *c, const DispatchItem *ip, U *sp, Gas gas, uint64_t t0, uint64_t t1,    \
      uint64_t t2, uint64_t t3
#define PASS c, ip, sp, gas, t0, t1, t2, t3
typedef CC void Handler(ARGS);
static Handler *const T[H_COUNT];
#define H(name) static CC void name(ARGS)
#define EACH16(X)                                                              \
  X(1)                                                                         \
  X(2)                                                                         \
  X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16)
#define TAIL(fn) __attribute__((musttail)) return fn(PASS)
// Count actual scheduled dispatches, including BEGIN and region links.
#define DISPATCH_PROFILE()                                                     \
  OBSERVE(if (trace.dispatch && ip->h != H_T0NEXT) {                           \
    if (!c->in_tier1) {                                                        \
      trace.promotions++;                                                      \
      c->in_tier1 = true;                                                      \
    }                                                                          \
    trace.dispatches++;                                                        \
    if (fusion[ip->h])                                                         \
      trace.fusions[ip->h]++;                                                  \
  })
#define NEXT                                                                   \
  do {                                                                         \
    ip++;                                                                      \
    DISPATCH_PROFILE();                                                        \
    TAIL(T[ip->h]);                                                            \
  } while (0)
#define FAIL TAIL(fail)
#define TOP ((U)t0 | (U)t1 << 64 | (U)t2 << 128 | (U)t3 << 192)
#define SET(x)                                                                 \
  do {                                                                         \
    U v_ = (x);                                                                \
    t0 = (uint64_t)v_;                                                         \
    t1 = (uint64_t)(v_ >> 64);                                                 \
    t2 = (uint64_t)(v_ >> 128);                                                \
    t3 = (uint64_t)(v_ >> 192);                                                \
  } while (0)
#define SET64(x)                                                               \
  do {                                                                         \
    t0 = (uint64_t)(x);                                                        \
    t1 = t2 = t3 = 0;                                                          \
  } while (0)
// Stack spills come from four registers. Keep reloads scalar to avoid
// combining partially overlapping stores into a stalled 32-byte load.
static inline U reload(const U *p) {
  typedef uint64_t __attribute__((may_alias)) Limb;
  const volatile Limb *v = (const volatile Limb *)p;
  return (uint256_t){.limbs = {v[0], v[1], v[2], v[3]}}.x;
}
// Drop the top k words. The word below them becomes the top.
#define DROP(k)                                                                \
  do {                                                                         \
    SET(reload(sp - (k)));                                                     \
    sp -= (k);                                                                 \
  } while (0)
#define SPILL()                                                                \
  do {                                                                         \
    *sp = TOP;                                                                 \
    sp++;                                                                      \
  } while (0)
#define PUT(x)                                                                 \
  do {                                                                         \
    U x_ = (x);                                                                \
    SPILL();                                                                   \
    SET(x_);                                                                   \
    NEXT;                                                                      \
  } while (0)
#define CHARGE(x)                                                              \
  do {                                                                         \
    Gas fee_ = (Gas)(x);                                                       \
    if (fee_ > gas)                                                            \
      FAIL;                                                                    \
    gas -= fee_;                                                               \
  } while (0)
static __attribute__((noinline)) void grow(Ctx *c, size_t bytes) {
  Scratch *s = c->scratch;
  if (bytes > s->capacity) {
    size_t cap = bytes < 2048 ? 4096 : 2 * bytes;
    B *p = alloc(&c->w->arena, cap);
    if (c->size)
      memcpy(p, c->mem, c->size);
    s->memory = c->mem = p;
    s->capacity = cap;
  }
  memset(c->mem + c->size, 0, bytes - c->size);
  c->size = bytes;
}
// Make memory [o, o + n) addressable and charge for new words.
#define MEM(o, n)                                                              \
  do {                                                                         \
    U o_ = (o), n_ = (n);                                                      \
    if (n_) {                                                                  \
      if ((o_ | n_) > UINT32_MAX)                                              \
        FAIL;                                                                  \
      size_t end_ = (size_t)o_ + (size_t)n_;                                   \
      if (end_ > c->size) {                                                    \
        size_t words_ = (end_ + 31) / 32, old_ = c->size / 32;                 \
        Gas c_ = (Gas)(3 * (words_ - old_) + words_ * words_ / 512 -           \
                       old_ * old_ / 512);                                     \
        if (c_ > gas)                                                          \
          FAIL;                                                                \
        gas -= c_;                                                             \
        grow(c, words_ * 32);                                                  \
      }                                                                        \
    }                                                                          \
  } while (0)
#define PTR(o, n) ((n) ? c->mem + (size_t)(o) : NULL)
#define WORDS(n) (((size_t)(n) + 31) / 32)
#define DEPTH ((size_t)(sp - c->stack) + 1)
static __attribute__((noinline)) void adopt(Ctx *c) {
  if (!c->owner || !c->owner->schedule) {
    Schedule *s = compile_code(&c->w->arena, c->code, c->h);
    if (c->owner)
      c->owner->schedule = s;
    c->sched = s;
  } else
    c->sched = c->owner->schedule;
  c->items = c->sched->items;
  c->map = c->sched->map;
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
H(fail) { c->r = (Result){0}; }
H(op_stop) { c->r = (Result){1, gas, {0}}; }
H(t0_next);
// Continue at code offset t: in its compiled block when it has one, otherwise
// in Tier 0. A jump passes known = false and must have checked that t is a
// 0x5b byte inside the code.
#define LAND(t, known)                                                         \
  do {                                                                         \
    size_t t_ = (t);                                                           \
    uint32_t i_ = c->map[t_];                                                  \
    if (__builtin_expect(i_ >= SEEN, 0)) {                                     \
      if (t_ >= c->code.n)                                                     \
        FAIL;                                                                  \
      i_ = visit(c->sched, c->code, c->h, t_, known);                          \
      if (i_ == BAD)                                                           \
        FAIL;                                                                  \
      if (i_ == COLD) {                                                        \
        c->pc = t_;                                                            \
        TAIL(t0_next);                                                         \
      }                                                                        \
    }                                                                          \
    ip = c->items + i_;                                                        \
    DISPATCH_PROFILE();                                                        \
    TAIL(T[ip->h]);                                                            \
  } while (0)
// A taken Tier 0 jump. Without a schedule the target is proved locally and
// the jump adds heat. With one, the map decides which tier continues.
#define T0_TAKE(d)                                                             \
  do {                                                                         \
    if ((d) >= c->code.n)                                                      \
      FAIL;                                                                    \
    size_t to_ = (size_t)(d);                                                  \
    if (c->code.p[to_] != 0x5b)                                                \
      FAIL;                                                                    \
    if (c->sched)                                                              \
      LAND(to_, false);                                                        \
    if (c->proven[to_ & 15] != to_ + 1) {                                      \
      if (!jumpdest(c->code, to_))                                             \
        FAIL;                                                                  \
      c->proven[to_ & 15] = (uint32_t)(to_ + 1);                               \
    }                                                                          \
    if (c->threshold != UINT32_MAX && ++*c->heat >= c->threshold &&           \
        c->code.n <= MAX_SCHEDULED) {                                          \
      adopt(c);                                                                \
      LAND(to_, false);                                                        \
    }                                                                          \
    c->pc = to_;                                                               \
    TAIL(t0_next);                                                             \
  } while (0)
H(t0_jump) {
  U dest = TOP;
  DROP(1);
  T0_TAKE(dest);
}
H(t0_jumpi) {
  U dest = TOP;
  bool take = reload(sp - 1) != 0;
  DROP(2);
  if (!take) {
    c->pc++;
    TAIL(t0_next);
  }
  T0_TAKE(dest);
}
H(t0_jumpdest) {
  if (c->sched && c->map[c->pc] < SEEN) {
    // Fell through into a compiled block. Its header charges the JUMPDEST.
    gas++;
    ip = c->items + c->map[c->pc];
    DISPATCH_PROFILE();
    TAIL(T[ip->h]);
  }
  c->pc++;
  TAIL(t0_next);
}
// Tier 0: decode one instruction, check it against the per-fork table, and
// run its handler through the two-item scratch schedule, whose second item
// returns here.
H(t0_next) {
  size_t pc = c->pc;
  if (pc >= c->code.n)
    TAIL(op_stop);
  B op = c->code.p[pc];
  const OpInfo *o = &c->tab[op];
#ifdef INSTRUMENT_VM
  if (trace.steps)
    trace_step(pc, op, gas, o->cost, c->f->depth, c->stack, DEPTH, TOP, c->size,
               c->w->refund);
  else if (trace.raw)
    record_op(op);
  else if (trace.dispatch &&
           !(op == 0x5b && c->sched && c->map[pc] < SEEN && gas >= 1)) {
    c->in_tier1 = false;
    trace.dispatches++;
    trace.tier0++;
  }
#endif
  if ((uint32_t)(DEPTH - o->need) > o->span)
    FAIL;
  if ((gas -= o->cost) < 0)
    FAIL;
  if (op >= 0x60 && op <= 0x7f) {
    size_t len = op - 0x5f;
    SPILL();
    SET(immediate(c->code, pc + 1, len));
    c->pc = pc + 1 + len;
    TAIL(t0_next);
  }
  if (op == 0x56)
    TAIL(t0_jump);
  if (op == 0x57)
    TAIL(t0_jumpi);
  if (op == 0x5b)
    TAIL(t0_jumpdest);
  c->tmp[0].h = op;
  c->tmp[0].b = (uint32_t)pc;
  c->pc = pc + 1;
  ip = c->tmp;
  TAIL(T[op]);
}
H(begin) {
  size_t n = DEPTH;
  if (n < ip->a || n + (ip->b >> 20) > 1024)
    FAIL;
  if ((gas -= ip->b & 0xfffff) < 0)
    FAIL;
  NEXT;
}
// Each binary operation in five forms: plain, PUSH+OP, DUPk+OP, SWAPk+OP
// and PUSH+SWAP1+OP. `a` is the operand nearer the top.
#define X(N, O, E)                                                             \
  H(op_##N) {                                                                  \
    U a = TOP, b = reload(sp - 1);                                             \
    sp--;                                                                      \
    SET(E);                                                                    \
    NEXT;                                                                      \
  }                                                                            \
  H(imm_##N) {                                                                 \
    U a = ip->b, b = TOP;                                                      \
    SET(E);                                                                    \
    NEXT;                                                                      \
  }                                                                            \
  H(dup_##N) {                                                                 \
    U b = TOP, a = ip->a == 1 ? b : reload(sp + (1 - (int)ip->a));             \
    SET(E);                                                                    \
    NEXT;                                                                      \
  }                                                                            \
  H(swap_##N) {                                                                \
    U a = reload(sp - ip->a);                                                  \
    sp[-(int)ip->a] = TOP;                                                     \
    U b = reload(sp - 1);                                                      \
    sp--;                                                                      \
    SET(E);                                                                    \
    NEXT;                                                                      \
  }                                                                            \
  H(rimm_##N) {                                                                \
    U a = TOP, b = ip->b;                                                      \
    SET(E);                                                                    \
    NEXT;                                                                      \
  }
BINOPS(X)
#undef X
#define X(n)                                                                   \
  H(dup##n) {                                                                  \
    U v = n == 1 ? TOP : reload(sp + (1 - n));                                 \
    SPILL();                                                                   \
    SET(v);                                                                    \
    NEXT;                                                                      \
  }                                                                            \
  H(swap##n) {                                                                 \
    U v = reload(sp - n);                                                      \
    sp[-n] = TOP;                                                              \
    SET(v);                                                                    \
    NEXT;                                                                      \
  }
EACH16(X)
#undef X
H(push) {
  SPILL();
  SET64(ip->b);
  NEXT;
}
H(push64) {
  SPILL();
  SET64(ip[1].raw);
  ip++;
  NEXT;
}
H(push256) {
  SPILL();
  t0 = ip[1].raw;
  t1 = ip[2].raw;
  t2 = ip[3].raw;
  t3 = ip[4].raw;
  ip += 4;
  NEXT;
}
H(op_push0) {
  SPILL();
  SET64(0);
  NEXT;
}
H(op_pop) {
  DROP(1);
  NEXT;
}
H(popn) {
  DROP((int)ip->a);
  NEXT;
}
H(mask160) {
  t2 &= UINT32_MAX;
  t3 = 0;
  NEXT;
}
H(op_jump) {
  U dest = TOP;
  DROP(1);
  if (dest >= c->code.n || c->code.p[(size_t)dest] != 0x5b)
    FAIL;
  LAND((size_t)dest, false);
}
H(op_jumpi) {
  U dest = TOP;
  bool take = reload(sp - 1) != 0;
  DROP(2);
  if (!take)
    NEXT;
  if (dest >= c->code.n || c->code.p[(size_t)dest] != 0x5b)
    FAIL;
  LAND((size_t)dest, false);
}
H(jump_s) { LAND(ip->b, false); }
H(fall) { LAND(ip->b, true); }
H(jumpi_s) {
  bool take = (t0 | t1 | t2 | t3) != 0;
  DROP(1);
  if (!take)
    NEXT;
  LAND(ip->b, false);
}
H(iszero_jumpi) {
  bool take = (t0 | t1 | t2 | t3) == 0;
  DROP(1);
  if (!take)
    NEXT;
  LAND(ip->b, false);
}
H(lt_jumpi) {
  bool take = TOP < reload(sp - 1);
  DROP(2);
  if (!take)
    NEXT;
  LAND(ip->b, false);
}
H(gt_jumpi) {
  bool take = TOP > reload(sp - 1);
  DROP(2);
  if (!take)
    NEXT;
  LAND(ip->b, false);
}
H(eq_jumpi) {
  bool take = TOP == reload(sp - 1);
  DROP(2);
  if (!take)
    NEXT;
  LAND(ip->b, false);
}
H(op_addmod) {
  U r = modular(TOP, reload(sp - 1), reload(sp - 2), false);
  sp -= 2;
  SET(r);
  NEXT;
}
H(op_mulmod) {
  U r = modular(TOP, reload(sp - 1), reload(sp - 2), true);
  sp -= 2;
  SET(r);
  NEXT;
}
H(op_exp) {
  U a = TOP, b = reload(sp - 1), r = 1;
  sp--;
  CHARGE((32 - clz(b) / 8) * (c->h >= Spurious ? 50 : 10));
  if (a == 2) {
    SET(b >= 256 ? 0 : (U)1 << (unsigned)b);
    NEXT;
  }
  while (b) {
    if (b & 1)
      r = multiply(r, a);
    a = multiply(a, a);
    b >>= 1;
  }
  SET(r);
  NEXT;
}
H(op_signextend) {
  U a = TOP, x = reload(sp - 1);
  sp--;
  if (a < 31) {
    int shift = 248 - (int)a * 8;
    x = (I)(x << shift) >> shift;
  }
  SET(x);
  NEXT;
}
H(op_iszero) {
  SET64(!(t0 | t1 | t2 | t3));
  NEXT;
}
H(op_not) {
  t0 = ~t0;
  t1 = ~t1;
  t2 = ~t2;
  t3 = ~t3;
  NEXT;
}
H(op_clz) {
  SET64(clz(TOP));
  NEXT;
}
H(op_keccak) {
  U a = TOP, b = reload(sp - 1);
  sp--;
  MEM(a, b);
  CHARGE(6 * WORDS(b));
  SET(keccak(PTR(a, b), b));
  NEXT;
}
H(op_address) { PUT(c->self->addr); }
H(op_ext) {
  int op = ip->h, h = c->h;
  World *w = c->w;
  Account *t = account(w, TOP);
  CHARGE(h >= Berlin     ? (warm(w, &t->warm) ? 100 : 2600)
         : h >= Istanbul ? 700
         : op == 63      ? 400
         : h < Tangerine ? 20
         : op == 49      ? 400
                         : 700);
  if (op == 49)
    SET(t->balance);
  else if (op == 59)
    SET64(t->code.n);
  else if (op == 63)
    SET(!t->exists || empty(t) ? 0 : code_hash(t));
  else {
    U a = reload(sp - 1), b = reload(sp - 2), n = reload(sp - 3);
    MEM(a, n);
    CHARGE(3 * WORDS(n));
    copy(PTR(a, n), t->code, b, n);
    DROP(4);
  }
  NEXT;
}
H(op_origin) { PUT(c->w->origin); }
H(op_caller) { PUT(c->f->caller); }
H(op_callvalue) { PUT(c->f->value); }
H(op_calldataload) {
  U a = TOP;
  Bytes in = c->f->input;
  if (a < in.n && in.n - (size_t)a >= 32)
    SET(load(in.p + (size_t)a, 32));
  else {
    B buf[32];
    copy(buf, in, a, 32);
    SET(load(buf, 32));
  }
  NEXT;
}
H(op_calldatasize) { PUT(c->f->input.n); }
H(op_copy) {
  int op = ip->h;
  U a = TOP, b = reload(sp - 1), n = reload(sp - 2);
  if (op == 62 && (b > c->ret.n || n > c->ret.n - (size_t)b))
    FAIL;
  MEM(a, n);
  CHARGE(3 * WORDS(n));
  copy(PTR(a, n), op == 55 ? c->f->input : op == 57 ? c->code : c->ret, b, n);
  DROP(3);
  NEXT;
}
H(op_codesize) { PUT(c->code.n); }
H(op_gasprice) { PUT(c->w->price); }
H(op_returndatasize) { PUT(c->ret.n); }
H(op_blockhash) {
  World *w = c->w;
  U a = TOP;
  SET(a < w->number && w->number - a <= 256 && w->block_hash
          ? w->block_hash(w->host, (uint64_t)a)
          : 0);
  NEXT;
}
H(op_coinbase) { PUT(c->w->coinbase); }
H(op_timestamp) { PUT(c->w->time); }
H(op_number) { PUT(c->w->number); }
H(op_random) { PUT(c->w->random); }
H(op_gaslimit) { PUT(c->w->limit); }
H(op_chainid) { PUT(c->w->chain); }
H(op_selfbalance) { PUT(c->self->balance); }
H(op_basefee) { PUT(c->w->base); }
H(op_blobhash) {
  U a = TOP;
  SET(a < c->w->nhashes ? c->w->hashes[(size_t)a] : 0);
  NEXT;
}
H(op_blobbasefee) { PUT(c->w->blobbase); }
H(mload_push_sar) {
  MEM(TOP, 32);
  uint64_t high;
  memcpy(&high, c->mem + t0, 8);
  SET((I)((int64_t)__builtin_bswap64(high) >> ip->a));
  NEXT;
}
H(dup_add_mload) {
  U offset = TOP + (ip->a ? reload(sp - ip->a) : TOP);
  MEM(offset, 32);
  SET(load(c->mem + (size_t)offset, 32));
  NEXT;
}
H(countdown) {
  U *counter = sp - (ip->a & 255);
  U next = reload(counter) - (ip->a >> 8);
  *counter = next;
  if (next)
    LAND(ip->b, false);
  NEXT;
}
H(dup_shift_xor) {
  U x = TOP;
  SET(x ^ (ip->a == 0x1b ? x << ip->b : x >> ip->b));
  NEXT;
}
#define WIDE(name, op)                                                         \
  H(name) {                                                                    \
    U value;                                                                   \
    memcpy(&value, ip + 1, 32);                                                \
    SET(TOP op value);                                                         \
    ip += 4;                                                                   \
    NEXT;                                                                      \
  }
WIDE(wide_add, +)
WIDE(wide_and, &)
WIDE(wide_or, |)
WIDE(wide_xor, ^)
#undef WIDE
H(swap1_pop) {
  sp--;
  NEXT;
}
H(dup_iszero_jumpi) {
  if (!(ip->a ? reload(sp - ip->a) : TOP))
    LAND(ip->b, false);
  NEXT;
}
H(mul_add) {
  U sum = multiply(TOP, reload(sp - 1)) + reload(sp - 2);
  sp -= 2;
  SET(sum);
  NEXT;
}
H(dup1_swap2_mul) {
  U other = reload(sp - 1);
  sp[-1] = TOP;
  SET(multiply(TOP, other));
  NEXT;
}
H(dup1_swap2_add) {
  U other = reload(sp - 1);
  sp[-1] = TOP;
  SET(TOP + other);
  NEXT;
}
H(push_swap1_div) {
  Divisor v = {ip[1].raw, ip[2].raw, ip->a};
  SET(divide_prepared(TOP, v, false));
  ip += 2;
  NEXT;
}
// The second DUP indexes the stack after the first duplicate was pushed.
#define PAIR(name, cmp)                                                        \
  H(name) {                                                                    \
    int i = ip->a & 15, j = ip->a >> 4;                                        \
    U first = i ? reload(sp - i) : TOP;                                        \
    U second = j == 0 ? first : j == 1 ? TOP : reload(sp + (1 - j));           \
    if (second cmp first)                                                      \
      LAND(ip->b, false);                                                      \
    NEXT;                                                                      \
  }
PAIR(dup_dup_lt_jumpi, <)
PAIR(dup_dup_gt_jumpi, >)
PAIR(dup_dup_eq_jumpi, ==)
#undef PAIR
H(op_mload) {
  U a = TOP;
  MEM(a, 32);
  SET(load(c->mem + (size_t)a, 32));
  NEXT;
}
H(op_mstore) {
  U a = TOP;
  MEM(a, 32);
  store(c->mem + (size_t)a, reload(sp - 1));
  DROP(2);
  NEXT;
}
H(dup2_mstore) {
  U a = reload(sp - 1);
  MEM(a, 32);
  store(c->mem + (size_t)a, TOP);
  DROP(1);
  NEXT;
}
H(push_mload) {
  MEM(ip->b, 32);
  SPILL();
  SET(load(c->mem + ip->b, 32));
  NEXT;
}
H(push_mstore) {
  MEM(ip->b, 32);
  store(c->mem + ip->b, TOP);
  DROP(1);
  NEXT;
}
H(op_mstore8) {
  U a = TOP;
  MEM(a, 1);
  c->mem[(size_t)a] = (B)reload(sp - 1);
  DROP(2);
  NEXT;
}
H(op_sload) {
  int h = c->h;
  World *w = c->w;
  Slot *l = slot(w, c->self, TOP);
  if (h >= Berlin)
    CHARGE(warm(w, &l->warm) ? 100 : 2100);
  else
    CHARGE(h >= Istanbul ? 800 : h >= Tangerine ? 200 : 50);
  SET(l->v);
  NEXT;
}
H(op_sstore) {
  int h = c->h;
  World *w = c->w;
  if (c->f->readonly || (h >= Istanbul && gas <= 2300))
    FAIL;
  Slot *l = slot(w, c->self, TOP);
  U v = reload(sp - 1);
  Gas read = h >= Berlin      ? 100
             : h >= Istanbul  ? 800
             : h >= Tangerine ? 200
                              : 50,
      reset = h >= Berlin ? 2900 : 5000, refund = h >= London ? 4800 : 15000;
  if (h >= Berlin && !warm(w, &l->warm))
    CHARGE(2100);
  if (h < Istanbul && h != Constantinople) {
    CHARGE(!l->v && v ? 20000 : 5000);
    if (l->v && !v)
      w->refund += refund;
  } else if (v == l->v) {
    CHARGE(read);
  } else if (l->original == l->v) {
    CHARGE(l->v ? reset : 20000);
    if (l->v && !v)
      w->refund += refund;
  } else {
    CHARGE(read);
    if (l->original) {
      if (!l->v)
        w->refund -= refund;
      if (!v)
        w->refund += refund;
    }
    if (v == l->original)
      w->refund += (v ? reset : 20000) - read;
  }
  SAVE(w, l->v);
  l->v = v;
  DROP(2);
  NEXT;
}
H(op_tload) {
  SET(slot(c->w, c->self, TOP)->transient);
  NEXT;
}
H(op_tstore) {
  if (c->f->readonly)
    FAIL;
  Slot *l = slot(c->w, c->self, TOP);
  SAVE(c->w, l->transient);
  l->transient = reload(sp - 1);
  DROP(2);
  NEXT;
}
H(op_pc) { PUT(ip->b); }
H(op_msize) { PUT(c->size); }
H(op_gas) { PUT(gas); }
H(op_mcopy) {
  U a = TOP, b = reload(sp - 1), n = reload(sp - 2);
  MEM(a, n);
  MEM(b, n);
  CHARGE(3 * WORDS(n));
  if (n)
    memmove(c->mem + (size_t)a, c->mem + (size_t)b, n);
  DROP(3);
  NEXT;
}
H(op_log) {
  if (c->f->readonly)
    FAIL;
  int n = ip->h - 160;
  U a = TOP, b = reload(sp - 1);
  MEM(a, b);
  CHARGE(375 * (1 + n) + 8 * (Gas)b);
  emit_log(c->w, c->self->addr, sp - 2, n, PTR(a, b), b);
  DROP(2 + n);
  NEXT;
}
H(op_create) {
  int op = ip->h, h = c->h;
  World *w = c->w;
  Account *self = c->self;
  if (c->f->readonly)
    FAIL;
  U v = TOP, a = reload(sp - 1), b = reload(sp - 2),
    salt = op == 245 ? reload(sp - 3) : 0;
  // The result replaces the deepest argument and becomes the top word.
  sp -= op == 245 ? 3 : 2;
  if (h >= Shanghai && b > 49152)
    FAIL;
  MEM(a, b);
  CHARGE(WORDS(b) * ((h >= Shanghai ? 2 : 0) + (op == 245 ? 6 : 0)));
  c->ret = (Bytes){0};
  if (self->balance < v || c->f->depth >= 1024 || self->nonce >= UINT64_MAX) {
    SET64(0);
    NEXT;
  }
  U addr;
  if (op == 240)
    addr = create_address(self->addr, self->nonce);
  else {
    B data[97];
    store(data, self->addr);
    data[11] = 255;
    store(data + 32, salt);
    store(data + 64, keccak(PTR(a, b), b));
    addr = keccak(data + 11, 85) & MASK;
  }
  SAVE(w, self->nonce);
  self->nonce++;
  Account *t = account(w, addr);
  if (h >= Berlin)
    warm(w, &t->warm);
  Gas give = h >= Tangerine ? gas - gas / 64 : gas;
  gas -= give;
  Frame child = {.self = t,
                 .caller = self->addr,
                 .value = v,
                 .code = SPAN(PTR(a, b), b),
                 .gas = give,
                 .depth = c->f->depth + 1,
                 .stack = sp + 1};
  Result z = invoke(w, child, addr, op);
  gas += z.gas;
  if (z.status == -1)
    c->ret = z.output;
  SET(z.status == 1 ? addr : 0);
  NEXT;
}
H(op_call) {
  int op = ip->h, h = c->h, at = op <= 242 ? 3 : 2;
  World *w = c->w;
  const Frame *f = c->f;
  Account *self = c->self;
  U request = TOP, addr = reload(sp - 1) & MASK,
    v = at == 3 ? reload(sp - 2) : 0;
  if (f->readonly && op == 241 && v)
    FAIL;
  U a = reload(sp - at), b = reload(sp + (-at - 1)),
    out = reload(sp + (-at - 2)), k = reload(sp + (-at - 3));
  // The result replaces the deepest argument and becomes the top word.
  sp -= at + 3;
  MEM(a, b);
  MEM(out, k);
  Account *t = account(w, addr);
  CHARGE(h >= Berlin      ? (warm(w, &t->warm) ? 100 : 2600)
         : h >= Tangerine ? 700
                          : 40);
  if (delegated(w, t)) {
    Account *target = account(w, load(t->code.p + 3, 20));
    CHARGE(warm(w, &target->warm) ? 100 : 2600);
  }
  if (op == 241 && (h >= Spurious ? (v && empty(t)) : !t->exists))
    CHARGE(25000);
  if (v)
    CHARGE(9000);
  if (h < Tangerine && request > (U)gas)
    FAIL;
  Gas give = MIN(request, (U)(h >= Tangerine ? gas - gas / 64 : gas));
  gas -= give;
  Frame child = {.self = op == 242 || op == 244 ? self : t,
                 .caller = op == 244 ? f->caller : self->addr,
                 .value = op == 244 ? f->value : v,
                 .input = SPAN(PTR(a, b), b),
                 .gas = give + (v ? 2300 : 0),
                 .depth = f->depth + 1,
                 .readonly = f->readonly || op == 250,
                 .owner = t,
                 .stack = sp + 1};
  Result z = invoke(w, child, addr, op);
  gas += z.gas;
  c->ret = z.output;
  if (z.output.n && k)
    memcpy(c->mem + (size_t)out, z.output.p, MIN(z.output.n, (size_t)k));
  SET64(z.status == 1);
  NEXT;
}
H(op_return) {
  U a = TOP, b = reload(sp - 1);
  MEM(a, b);
  c->r = (Result){ip->h == 243 ? 1 : -1, gas,
                  dupbytes(&c->w->arena, PTR(a, b), b)};
}
H(op_selfdestruct) {
  int h = c->h;
  World *w = c->w;
  Account *self = c->self;
  if (c->f->readonly)
    FAIL;
  Account *t = account(w, TOP);
  if (h >= Berlin && !warm(w, &t->warm))
    CHARGE(2600);
  if (h >= Tangerine) {
    CHARGE(5000);
    if (h >= Spurious ? (empty(t) && self->balance) : !t->exists)
      CHARGE(25000);
  }
  if (self->balance || h < Spurious || t->exists)
    touch(w, t);
  SAVE(w, t->balance);
  SAVE(w, self->balance);
  U v = self->balance;
  self->balance = 0;
  t->balance += v;
  if (h < Cancun || self->created) {
    if (h < London && !self->destroyed)
      w->refund += 24000;
    SAVE(w, self->destroyed);
    self->destroyed = true;
    self->balance = 0;
  }
  TAIL(op_stop);
}
#pragma clang diagnostic pop
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winitializer-overrides"
static Handler *const T[H_COUNT] = {
    [0 ... H_COUNT - 1] = fail,
#define X(N, O, E)                                                             \
  [O] = op_##N, [H_IMM_##N] = imm_##N, [H_DUP_##N] = dup_##N,                  \
  [H_SWAP_##N] = swap_##N, [H_RIMM_##N] = rimm_##N,
    BINOPS(X)
#undef X
#define X(n) [0x7f + n] = dup##n, [0x8f + n] = swap##n,
        EACH16(X)
#undef X
            [H_MLOAD_PUSH_SAR] = mload_push_sar,
    [H_DUP_ADD_MLOAD] = dup_add_mload,
    [H_DUP1_SWAP2_MUL] = dup1_swap2_mul,
    [H_DUP1_SWAP2_ADD] = dup1_swap2_add,
    [H_DUP_DUP_LT_JUMPI] = dup_dup_lt_jumpi,
    [H_DUP_DUP_GT_JUMPI] = dup_dup_gt_jumpi,
    [H_DUP_DUP_EQ_JUMPI] = dup_dup_eq_jumpi,
    [H_PUSH_SWAP1_DIV] = push_swap1_div,
    [H_MUL_ADD] = mul_add,
    [H_SWAP1_POP] = swap1_pop,
    [H_COUNTDOWN] = countdown,
    [H_DUP_SHIFT_XOR] = dup_shift_xor,
    [H_WIDE_ADD] = wide_add,
    [H_WIDE_AND] = wide_and,
    [H_WIDE_OR] = wide_or,
    [H_WIDE_XOR] = wide_xor,
    [H_DUP_ISZERO_JUMPI] = dup_iszero_jumpi,
    [0x00] = op_stop,
    [0x08] = op_addmod,
    [0x09] = op_mulmod,
    [0x0a] = op_exp,
    [0x0b] = op_signextend,
    [0x15] = op_iszero,
    [0x19] = op_not,
    [0x1e] = op_clz,
    [0x20] = op_keccak,
    [0x30] = op_address,
    [0x31] = op_ext,
    [0x32] = op_origin,
    [0x33] = op_caller,
    [0x34] = op_callvalue,
    [0x35] = op_calldataload,
    [0x36] = op_calldatasize,
    [0x37] = op_copy,
    [0x38] = op_codesize,
    [0x39] = op_copy,
    [0x3a] = op_gasprice,
    [0x3b] = op_ext,
    [0x3c] = op_ext,
    [0x3d] = op_returndatasize,
    [0x3e] = op_copy,
    [0x3f] = op_ext,
    [0x40] = op_blockhash,
    [0x41] = op_coinbase,
    [0x42] = op_timestamp,
    [0x43] = op_number,
    [0x44] = op_random,
    [0x45] = op_gaslimit,
    [0x46] = op_chainid,
    [0x47] = op_selfbalance,
    [0x48] = op_basefee,
    [0x49] = op_blobhash,
    [0x4a] = op_blobbasefee,
    [0x50] = op_pop,
    [0x51] = op_mload,
    [0x52] = op_mstore,
    [0x53] = op_mstore8,
    [0x54] = op_sload,
    [0x55] = op_sstore,
    [0x56] = op_jump,
    [0x57] = op_jumpi,
    [0x58] = op_pc,
    [0x59] = op_msize,
    [0x5a] = op_gas,
    [0x5c] = op_tload,
    [0x5d] = op_tstore,
    [0x5e] = op_mcopy,
    [0x5f] = op_push0,
    [0xa0 ... 0xa4] = op_log,
    [0xf0] = op_create,
    [0xf1] = op_call,
    [0xf2] = op_call,
    [0xf3] = op_return,
    [0xf4] = op_call,
    [0xf5] = op_create,
    [0xfa] = op_call,
    [0xfd] = op_return,
    [0xff] = op_selfdestruct,
    [H_BEGIN] = begin,
    [H_T0NEXT] = t0_next,
    [H_PUSH] = push,
    [H_PUSH64] = push64,
    [H_PUSH256] = push256,
    [H_POPN] = popn,
    [H_JUMP_S] = jump_s,
    [H_JUMPI_S] = jumpi_s,
    [H_ISZERO_JUMPI] = iszero_jumpi,
    [H_LT_JUMPI] = lt_jumpi,
    [H_GT_JUMPI] = gt_jumpi,
    [H_EQ_JUMPI] = eq_jumpi,
    [H_MASK160] = mask160,
    [H_DUP2_MSTORE] = dup2_mstore,
    [H_PUSH_MLOAD] = push_mload,
    [H_PUSH_MSTORE] = push_mstore,
    [H_FALL] = fall,
};
#pragma clang diagnostic pop
// Run one frame. Cold code starts in Tier 0. Code with a schedule starts in
// Tier 1 once offset zero is hot. A frame moves between the tiers at jumps:
// into Tier 1 when the target has a compiled block, back to Tier 0 when it
// does not.
Result execute(World *w, Frame f) {
  if (!f.code.n)
    return (Result){1, f.gas, {0}};
  pthread_once(&tables, init_tables);
  Scratch *scratch = w->spare;
  if (scratch)
    w->spare = scratch->next;
  else {
    scratch = alloc(&w->arena, sizeof(*scratch));
    scratch->memory = NULL;
    scratch->capacity = 0;
  }
  Ctx ctx = {.w = w,
             .f = &f,
             .code = f.code,
             .mem = scratch->memory,
             .scratch = scratch,
             .stack = f.stack ? f.stack : stack_region() + 1,
             .self = f.self,
             .owner = f.owner,
             .tab = optab[w->fork],
             .h = w->fork,
             .tmp = {{.h = 0}, {.h = H_T0NEXT}}},
      *c = &ctx;
  c->heat = c->owner ? &c->owner->heat : &c->local_heat;
#if defined(FORCE_TIER1)
  c->threshold = 0;
  if (f.code.n > MAX_SCHEDULED)
    fprintf(stderr, "FORCE_TIER1: %zu-byte code exceeds %d, using Tier 0\n",
            f.code.n, MAX_SCHEDULED);
#elif defined(FORCE_TIER0)
  c->threshold = UINT32_MAX;
#else
  c->threshold = (uint32_t)(c->code.n >> HEAT_SHIFT);
#endif
  OBSERVE(if (trace.steps || trace.raw) c->threshold = UINT32_MAX);
  if (c->threshold != UINT32_MAX && c->code.n <= MAX_SCHEDULED) {
    if ((c->owner && c->owner->schedule) || *c->heat >= c->threshold)
      adopt(c);
    else
      *c->heat += CALL_HEAT;
  }
  Handler *start = t0_next;
  const DispatchItem *ip = c->tmp;
  if (c->sched) {
    // Offset zero counts calls the way other entries count jumps.
    uint32_t i = c->map[0];
    if (i >= SEEN)
      i = visit(c->sched, c->code, c->h, 0, true);
    if (i != COLD) {
      ip = c->items + i;
      DISPATCH_PROFILE();
      start = T[ip->h];
    }
  }
  start(c, ip, c->stack - 1, f.gas, 0, 0, 0, 0);
  if (!f.stack) {
    if (c->stack - 1 == stacks)
      stack_busy = false;
    else
      unmap_stack(c->stack - 1);
  }
  scratch->next = w->spare;
  w->spare = scratch;
  return c->r;
}
