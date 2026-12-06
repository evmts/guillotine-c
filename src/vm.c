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
// A schedule fills in one region at a time. The map holds, for each JUMPDEST,
// either the item index of its compiled block or a count of visits so far.
// A target becomes hot on its third visit, and the region from there to the
// next unconditional exit is compiled. Cold targets keep running in Tier 0,
// so code that runs once is never compiled.
typedef union {
  struct {
    uint16_t h, a;
    uint32_t b;
  };
  uint64_t raw;
} DispatchItem;
_Static_assert(sizeof(DispatchItem) == 8, "dispatch layout");
struct Schedule {
  DispatchItem *items, *end;
  uint32_t *map;
  uint32_t count, entry;
};
static inline U sdivide(U a, U b, bool rem) {
  bool neg = (I)a < 0, flip = (I)b < 0;
  U x = divide(neg ? -a : a, flip ? -b : b, rem);
  return (neg ^ (!rem && flip)) ? -x : x;
}
// name, opcode, result. `a` is the top of the stack and `b` the word below.
#define BINOPS(X)                                                              \
  X(ADD, 0x01, a + b)                                                          \
  X(MUL, 0x02, a * b)                                                          \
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
  X(AND, 0x16, a & b)                                                          \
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
#define X(N, O, E) H_IMM_##N, H_DUP_##N, H_SWAP_##N, H_RIMM_##N,
  BINOPS(X)
#undef X
      H_COUNT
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
  s->entry = UNSEEN;
  return s;
}
// Compile from `start`, which must begin an instruction, to the next
// unconditional exit or already compiled JUMPDEST. Returns the index of the
// region's first item. Every instruction is compiled at most once, so a
// schedule holds at most two items per code byte plus one per region.
static __attribute__((noinline)) uint32_t region(Schedule *s, Bytes code,
                                                 int fork, size_t start) {
  pthread_once(&tables, init_tables);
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
#define EMIT(H, A, V) (*out++ = (DispatchItem){.h = (H), .a = (A), .b = (V)})
// Static targets stay code offsets. Offset n never maps to an item.
#define DEST(x) ((x) < n ? (uint32_t)(x) : (uint32_t)n)
#define FUSABLE(x) (fused[x] && tab[x].need != INVALID)
  while (pc < n) {
    B op = c[pc];
    if (op == 0x5b) {
      CLOSE();
      if (s->map[pc] < SEEN) {
        // Join the region that already owns this JUMPDEST. The item sits
        // outside any block, so it charges nothing.
        EMIT(H_JUMP_S, 0, (uint32_t)pc);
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
    if (op >= 0x60 && op <= 0x7f) {
      size_t len = op - 0x5f, next = pc + 1 + len;
      U imm = immediate(code, pc + 1, len);
      nb = next < n ? c[next] : 0;
      B after = next + 1 < n ? c[next + 1] : 0;
      USE(op);
      pc = next + 1;
      if (nb == 0x56) {
        USE(nb);
        EMIT(H_JUMP_S, 0, DEST(imm));
        goto done;
      } else if (nb == 0x57) {
        USE(nb);
        EMIT(H_JUMPI_S, 0, DEST(imm));
        CLOSE();
      } else if (imm <= UINT32_MAX && FUSABLE(nb)) {
        USE(nb);
        EMIT(fused[nb], 0, (uint32_t)imm);
      } else if (imm <= UINT32_MAX && nb == 0x90 && FUSABLE(after)) {
        USE(nb);
        USE(after);
        EMIT(fused[after] + 3, 0, (uint32_t)imm);
        pc++;
      } else if (imm <= UINT32_MAX && (nb == 0x51 || nb == 0x52)) {
        USE(nb);
        EMIT(nb == 0x51 ? H_PUSH_MLOAD : H_PUSH_MSTORE, 0, (uint32_t)imm);
      } else if (nb == 0x16 && imm == MASK) {
        USE(nb);
        EMIT(H_MASK160, 0, 0);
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
      CLOSE();
      pc += len + 3;
    } else if (op >= 0x80 && op <= 0x9f) {
      bool dup = op < 0x90;
      USE(op);
      pc++;
      if (FUSABLE(nb)) {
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
      if (ends_block(op))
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
  return first;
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
    if (create || a->exists || f.value || w->fork < Spurious)
      touch(w, a);
  }
  Result r;
  int id = create ? 0 : pre_id(w->fork, target);
  if (id)
    r = precompile(w, id, f.input, f.gas);
  else {
    if (create)
      f.owner = NULL;
    else {
      Account *t = f.owner ? f.owner : account(w, target);
      if (delegated(w, t))
        t = account(w, load(t->code.p + 3, 20));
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
// One region per thread holds the EVM stacks of every nested frame. A child
// frame starts at its parent's stack pointer. Pages are committed on first
// touch and stay hot for later transactions.
enum { STACK_WORDS = 1025 * 1024 + 64 };
static _Thread_local U *stacks;
static __attribute__((noinline)) U *stack_region(void) {
  if (!stacks) {
    stacks = mmap(NULL, STACK_WORDS * sizeof(U), PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (stacks == MAP_FAILED)
      abort();
  }
  return stacks;
}
// Memory buffers are reused across sibling calls.
typedef struct Scratch {
  struct Scratch *next;
  B *memory;
  size_t capacity;
} Scratch;
static __attribute__((noinline)) B *grow(World *w, Scratch *s, B *mem,
                                         size_t size, size_t bytes) {
  if (bytes > s->capacity) {
    size_t cap = bytes < 2048 ? 4096 : 2 * bytes;
    B *p = alloc(&w->arena, cap);
    if (size)
      memcpy(p, mem, size);
    s->memory = mem = p;
    s->capacity = cap;
  }
  memset(mem + size, 0, bytes - size);
  return mem;
}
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
    __m256i d = _mm256_sub_epi8(
        _mm256_loadu_si256((const __m256i *)(c + at - 32)),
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
// Record a jump to code offset t. Returns the item index of its block once
// the target is hot, COLD while it should keep running in Tier 0, or BAD when
// t is not a JUMPDEST.
static __attribute__((noinline)) uint32_t visit(Schedule *s, Bytes code,
                                                int fork, size_t t) {
  if (t >= code.n)
    return BAD;
  uint32_t v = s->map[t];
  if (v == UNSEEN && (code.p[t] != 0x5b || !jumpdest(code, t)))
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
#define CHARGE(x)                                                              \
  do {                                                                         \
    Gas fee_ = (Gas)(x);                                                       \
    if (fee_ > gas)                                                            \
      goto fail;                                                               \
    gas -= fee_;                                                               \
  } while (0)
// Make memory [o, o + n) addressable and charge for new words.
#define MEM(o, n)                                                              \
  do {                                                                         \
    U o_ = (o), n_ = (n);                                                      \
    if (n_) {                                                                  \
      if ((o_ | n_) > UINT32_MAX)                                              \
        goto fail;                                                             \
      size_t end_ = (size_t)o_ + (size_t)n_;                                   \
      if (end_ > size) {                                                       \
        size_t words_ = (end_ + 31) / 32, old_ = size / 32;                    \
        Gas c_ = (Gas)(3 * (words_ - old_) + words_ * words_ / 512 -           \
                       old_ * old_ / 512);                                     \
        if (c_ > gas)                                                          \
          goto fail;                                                           \
        gas -= c_;                                                             \
        mem = grow(w, scratch, mem, size, words_ * 32);                        \
        size = words_ * 32;                                                    \
      }                                                                        \
    }                                                                          \
  } while (0)
#define PTR(o, n) ((n) ? mem + (size_t)(o) : NULL)
#define WORDS(n) (((size_t)(n) + 31) / 32)
#define NEXT                                                                   \
  do {                                                                         \
    ip++;                                                                      \
    goto *T[ip->h];                                                            \
  } while (0)
#define ENTER(i)                                                               \
  do {                                                                         \
    ip = items + (i);                                                          \
    goto *T[ip->h];                                                            \
  } while (0)
// Jump to code offset t: into its compiled block when it has one, otherwise
// into Tier 0.
#define LAND(t)                                                                \
  do {                                                                         \
    size_t t_ = (t);                                                           \
    uint32_t i_ = map[t_];                                                     \
    if (__builtin_expect(i_ >= SEEN, 0)) {                                     \
      i_ = visit(sched, code, h, t_);                                          \
      if (i_ == BAD)                                                           \
        goto fail;                                                             \
      if (i_ == COLD) {                                                        \
        pc = t_;                                                               \
        goto t0_loop;                                                          \
      }                                                                        \
    }                                                                          \
    ENTER(i_);                                                                 \
  } while (0)
#define ADOPT(s)                                                               \
  do {                                                                         \
    sched = (s);                                                               \
    items = sched->items;                                                      \
    map = sched->map;                                                          \
  } while (0)
#define PUT(x)                                                                 \
  do {                                                                         \
    *sp++ = (x);                                                               \
    NEXT;                                                                      \
  } while (0)
#define EACH16(X)                                                              \
  X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14)   \
  X(15) X(16)
// Both tiers run the handlers below. Tier 1 walks a schedule whose BEGIN items
// validated stack and static gas for a whole block. Tier 0 decodes one
// instruction at a time, checks it against the per-fork table, and runs its
// handler through a two-item scratch schedule that returns to the decoder.
// A frame moves between the tiers at jumps: into Tier 1 when the target has a
// compiled block, back to Tier 0 when it does not.
Result execute(World *w, Frame f) {
  if (!f.code.n)
    return (Result){1, f.gas, {0}};
  pthread_once(&tables, init_tables);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winitializer-overrides"
  static const void *const T[H_COUNT] = {
      [0 ... H_COUNT - 1] = &&fail,
#define X(N, O, E)                                                             \
  [O] = &&op_##N, [H_IMM_##N] = &&imm_##N, [H_DUP_##N] = &&dup_##N,            \
  [H_SWAP_##N] = &&swap_##N, [H_RIMM_##N] = &&rimm_##N,
      BINOPS(X)
#undef X
#define X(n) [0x7f + n] = &&dup##n, [0x8f + n] = &&swap##n,
          EACH16(X)
#undef X
      [0x00] = &&success,
      [0x08] = &&op_addmod,
      [0x09] = &&op_mulmod,
      [0x0a] = &&op_exp,
      [0x0b] = &&op_signextend,
      [0x15] = &&op_iszero,
      [0x19] = &&op_not,
      [0x1e] = &&op_clz,
      [0x20] = &&op_keccak,
      [0x30] = &&op_address,
      [0x31] = &&op_ext,
      [0x32] = &&op_origin,
      [0x33] = &&op_caller,
      [0x34] = &&op_callvalue,
      [0x35] = &&op_calldataload,
      [0x36] = &&op_calldatasize,
      [0x37] = &&op_copy,
      [0x38] = &&op_codesize,
      [0x39] = &&op_copy,
      [0x3a] = &&op_gasprice,
      [0x3b] = &&op_ext,
      [0x3c] = &&op_ext,
      [0x3d] = &&op_returndatasize,
      [0x3e] = &&op_copy,
      [0x3f] = &&op_ext,
      [0x40] = &&op_blockhash,
      [0x41] = &&op_coinbase,
      [0x42] = &&op_timestamp,
      [0x43] = &&op_number,
      [0x44] = &&op_random,
      [0x45] = &&op_gaslimit,
      [0x46] = &&op_chainid,
      [0x47] = &&op_selfbalance,
      [0x48] = &&op_basefee,
      [0x49] = &&op_blobhash,
      [0x4a] = &&op_blobbasefee,
      [0x50] = &&op_pop,
      [0x51] = &&op_mload,
      [0x52] = &&op_mstore,
      [0x53] = &&op_mstore8,
      [0x54] = &&op_sload,
      [0x55] = &&op_sstore,
      [0x56] = &&op_jump,
      [0x57] = &&op_jumpi,
      [0x58] = &&op_pc,
      [0x59] = &&op_msize,
      [0x5a] = &&op_gas,
      [0x5c] = &&op_tload,
      [0x5d] = &&op_tstore,
      [0x5e] = &&op_mcopy,
      [0x5f] = &&op_push0,
      [0xa0 ... 0xa4] = &&op_log,
      [0xf0] = &&op_create,
      [0xf1] = &&op_call,
      [0xf2] = &&op_call,
      [0xf3] = &&op_return,
      [0xf4] = &&op_call,
      [0xf5] = &&op_create,
      [0xfa] = &&op_call,
      [0xfd] = &&op_return,
      [0xff] = &&op_selfdestruct,
      [H_BEGIN] = &&begin,
      [H_T0NEXT] = &&t0_loop,
      [H_PUSH] = &&push,
      [H_PUSH64] = &&push64,
      [H_PUSH256] = &&push256,
      [H_POPN] = &&popn,
      [H_JUMP_S] = &&jump_s,
      [H_JUMPI_S] = &&jumpi_s,
      [H_ISZERO_JUMPI] = &&iszero_jumpi,
      [H_LT_JUMPI] = &&lt_jumpi,
      [H_GT_JUMPI] = &&gt_jumpi,
      [H_EQ_JUMPI] = &&eq_jumpi,
      [H_MASK160] = &&mask160,
      [H_DUP2_MSTORE] = &&dup2_mstore,
      [H_PUSH_MLOAD] = &&push_mload,
      [H_PUSH_MSTORE] = &&push_mstore,
  };
  static const void *const T0[256] = {
      [0 ... 255] = &&t0_generic,
      [0x56] = &&t0_jump,
      [0x57] = &&t0_jumpi,
      [0x5b] = &&t0_jumpdest,
      [0x60 ... 0x7f] = &&t0_push,
  };
#pragma clang diagnostic pop
  Scratch *scratch = w->spare;
  if (scratch)
    w->spare = scratch->next;
  else {
    scratch = alloc(&w->arena, sizeof(*scratch));
    scratch->memory = NULL;
    scratch->capacity = 0;
  }
  U *const stack = f.stack ? f.stack : stack_region();
  U *sp = stack;
  const int h = w->fork;
  Gas gas = f.gas;
  const Bytes code = f.code;
  Bytes ret = {0};
  B *mem = scratch->memory;
  size_t size = 0, pc = 0;
  Account *const self = f.self, *const owner = f.owner;
  Schedule *sched = NULL;
  DispatchItem *items = NULL;
  uint32_t *map = NULL;
  const OpInfo *const tab = optab[h];
  DispatchItem tmp[2] = {{.h = 0}, {.h = H_T0NEXT}};
  const DispatchItem *ip = tmp;
  // Jump targets this frame already proved, stored as target + 1.
  uint32_t proven[16] = {0}, local_heat = 0;
  uint32_t *const heat = owner ? &owner->heat : &local_heat;
#if defined(FORCE_TIER1)
  const uint32_t threshold = 0;
#elif defined(FORCE_TIER0)
  const uint32_t threshold = UINT32_MAX;
#else
  const uint32_t threshold = (uint32_t)(code.n >> HEAT_SHIFT);
#endif
  U dest;
  Result r;
  if (owner && owner->schedule)
    ADOPT(owner->schedule);
  else if (code.n <= MAX_SCHEDULED) {
    if (*heat >= threshold) {
      ADOPT(compile_code(&w->arena, code, h));
      if (owner)
        owner->schedule = sched;
    } else
      *heat += CALL_HEAT;
  }
  if (sched) {
    // Offset zero counts calls the way the map counts jumps.
    uint32_t i = sched->entry;
    if (i >= SEEN) {
      if (UNSEEN - i + 1 < HOT) {
        sched->entry = i - 1;
        goto t0_loop;
      }
      i = sched->entry = region(sched, code, h, 0);
    }
    ENTER(i);
  }
t0_loop:
  if (pc >= code.n)
    goto success;
  {
    B op = code.p[pc];
    const OpInfo *o = &tab[op];
    if ((uint32_t)((sp - stack) - o->need) > o->span)
      goto fail;
    if ((gas -= o->cost) < 0)
      goto fail;
    tmp[0].h = op;
    goto *T0[op];
  }
t0_generic:
  tmp[0].b = (uint32_t)pc++;
  ip = tmp;
  goto *T[tmp[0].h];
t0_push: {
  size_t len = code.p[pc] - 0x5f;
  *sp++ = immediate(code, pc + 1, len);
  pc += 1 + len;
  goto t0_loop;
}
t0_jumpdest:
  if (sched && map[pc] < SEEN) {
    // Fell through into a compiled block. Its header charges the JUMPDEST.
    gas++;
    ENTER(map[pc]);
  }
  pc++;
  goto t0_loop;
t0_jumpi:
  sp -= 2;
  dest = sp[1];
  if (!sp[0]) {
    pc++;
    goto t0_loop;
  }
  goto t0_take;
t0_jump:
  dest = *--sp;
t0_take: {
  if (dest >= code.n)
    goto fail;
  size_t t = (size_t)dest;
  if (sched)
    LAND(t);
  if (code.p[t] != 0x5b)
    goto fail;
  if (proven[t & 15] != t + 1) {
    if (!jumpdest(code, t))
      goto fail;
    proven[t & 15] = (uint32_t)(t + 1);
  }
  if (++*heat >= threshold && code.n <= MAX_SCHEDULED) {
    ADOPT(owner && owner->schedule ? owner->schedule
                                   : compile_code(&w->arena, code, h));
    if (owner)
      owner->schedule = sched;
    LAND(t);
  }
  pc = t;
  goto t0_loop;
}
begin: {
  size_t n = sp - stack;
  if (n < ip->a || n + (ip->b >> 20) > 1024)
    goto fail;
  if ((gas -= ip->b & 0xfffff) < 0)
    goto fail;
  NEXT;
}
#define X(N, O, E)                                                             \
  op_##N : {                                                                   \
    U a = sp[-1], b = sp[-2];                                                  \
    sp--;                                                                      \
    sp[-1] = (E);                                                              \
    NEXT;                                                                      \
  }                                                                            \
  imm_##N : {                                                                  \
    U a = ip->b, b = sp[-1];                                                   \
    sp[-1] = (E);                                                              \
    NEXT;                                                                      \
  }                                                                            \
  dup_##N : {                                                                  \
    U a = sp[-(int)ip->a], b = sp[-1];                                         \
    sp[-1] = (E);                                                              \
    NEXT;                                                                      \
  }                                                                            \
  swap_##N : {                                                                 \
    U a = sp[-1 - (int)ip->a];                                                 \
    sp[-1 - (int)ip->a] = sp[-1];                                              \
    U b = sp[-2];                                                              \
    sp--;                                                                      \
    sp[-1] = (E);                                                              \
    NEXT;                                                                      \
  }                                                                            \
  rimm_##N : {                                                                 \
    U a = sp[-1], b = ip->b;                                                   \
    sp[-1] = (E);                                                              \
    NEXT;                                                                      \
  }
  BINOPS(X)
#undef X
#define X(n)                                                                   \
  dup##n : sp[0] = sp[-n];                                                     \
  sp++;                                                                        \
  NEXT;                                                                        \
  swap##n : {                                                                  \
    U t_ = sp[-1];                                                             \
    sp[-1] = sp[-1 - n];                                                       \
    sp[-1 - n] = t_;                                                           \
    NEXT;                                                                      \
  }
  EACH16(X)
#undef X
push:
  PUT(ip->b);
push64:
  *sp++ = ip[1].raw;
  ip++;
  NEXT;
push256:
  memcpy(sp++, ip + 1, 32);
  ip += 4;
  NEXT;
op_pop:
  sp--;
  NEXT;
popn:
  sp -= ip->a;
  NEXT;
mask160:
  sp[-1] &= MASK;
  NEXT;
op_jumpi:
  sp -= 2;
  dest = sp[1];
  if (!sp[0])
    NEXT;
  goto jump;
op_jump:
  dest = *--sp;
jump:
  if (dest >= code.n)
    goto fail;
  LAND(dest);
iszero_jumpi:
  if (*--sp)
    NEXT;
  goto jump_s;
lt_jumpi:
  sp -= 2;
  if (!(sp[1] < sp[0]))
    NEXT;
  goto jump_s;
gt_jumpi:
  sp -= 2;
  if (!(sp[1] > sp[0]))
    NEXT;
  goto jump_s;
eq_jumpi:
  sp -= 2;
  if (sp[1] != sp[0])
    NEXT;
  goto jump_s;
jumpi_s:
  if (!*--sp)
    NEXT;
jump_s:
  LAND(ip->b);
op_addmod:
  sp -= 2;
  sp[-1] = modular(sp[1], sp[0], sp[-1], false);
  NEXT;
op_mulmod:
  sp -= 2;
  sp[-1] = modular(sp[1], sp[0], sp[-1], true);
  NEXT;
op_exp: {
  U a = sp[-1], b = sp[-2], c = 1;
  sp--;
  CHARGE((32 - clz(b) / 8) * (h >= Spurious ? 50 : 10));
  while (b) {
    if (b & 1)
      c *= a;
    a *= a;
    b >>= 1;
  }
  sp[-1] = c;
  NEXT;
}
op_signextend: {
  U a = *--sp;
  if (a < 31) {
    int shift = 248 - (int)a * 8;
    sp[-1] = (I)(sp[-1] << shift) >> shift;
  }
  NEXT;
}
op_iszero:
  sp[-1] = !sp[-1];
  NEXT;
op_not:
  sp[-1] = ~sp[-1];
  NEXT;
op_clz:
  sp[-1] = clz(sp[-1]);
  NEXT;
op_keccak: {
  U a = sp[-1], b = sp[-2];
  sp--;
  MEM(a, b);
  CHARGE(6 * WORDS(b));
  sp[-1] = keccak(PTR(a, b), b);
  NEXT;
}
op_address:
  PUT(self->addr);
op_ext: {
  int op = ip->h;
  Account *t = account(w, sp[-1]);
  CHARGE(h >= Berlin     ? (warm(w, &t->warm) ? 100 : 2600)
         : h >= Istanbul ? 700
         : op == 63      ? 400
         : h < Tangerine ? 20
         : op == 49      ? 400
                         : 700);
  if (op == 49)
    sp[-1] = t->balance;
  else if (op == 59)
    sp[-1] = t->code.n;
  else if (op == 63)
    sp[-1] = !t->exists || empty(t) ? 0 : code_hash(t);
  else {
    U a = sp[-2], b = sp[-3], c = sp[-4];
    sp -= 4;
    MEM(a, c);
    CHARGE(3 * WORDS(c));
    copy(PTR(a, c), t->code, b, c);
  }
  NEXT;
}
op_origin:
  PUT(w->origin);
op_caller:
  PUT(f.caller);
op_callvalue:
  PUT(f.value);
op_calldataload: {
  U a = sp[-1];
  if (a < f.input.n && f.input.n - (size_t)a >= 32)
    sp[-1] = load(f.input.p + (size_t)a, 32);
  else {
    B buf[32];
    copy(buf, f.input, a, 32);
    sp[-1] = load(buf, 32);
  }
  NEXT;
}
op_calldatasize:
  PUT(f.input.n);
op_copy: {
  int op = ip->h;
  U a = sp[-1], b = sp[-2], c = sp[-3];
  sp -= 3;
  if (op == 62 && (b > ret.n || c > ret.n - (size_t)b))
    goto fail;
  MEM(a, c);
  CHARGE(3 * WORDS(c));
  copy(PTR(a, c), op == 55 ? f.input : op == 57 ? code : ret, b, c);
  NEXT;
}
op_codesize:
  PUT(code.n);
op_gasprice:
  PUT(w->price);
op_returndatasize:
  PUT(ret.n);
op_blockhash: {
  U a = sp[-1];
  sp[-1] = a < w->number && w->number - a <= 256 && w->block_hash
               ? w->block_hash(w->host, (uint64_t)a)
               : 0;
  NEXT;
}
op_coinbase:
  PUT(w->coinbase);
op_timestamp:
  PUT(w->time);
op_number:
  PUT(w->number);
op_random:
  PUT(w->random);
op_gaslimit:
  PUT(w->limit);
op_chainid:
  PUT(w->chain);
op_selfbalance:
  PUT(self->balance);
op_basefee:
  PUT(w->base);
op_blobhash:
  sp[-1] = sp[-1] < w->nhashes ? w->hashes[(size_t)sp[-1]] : 0;
  NEXT;
op_blobbasefee:
  PUT(w->blobbase);
op_mload: {
  U a = sp[-1];
  MEM(a, 32);
  sp[-1] = load(mem + (size_t)a, 32);
  NEXT;
}
op_mstore: {
  U a = sp[-1], b = sp[-2];
  sp -= 2;
  MEM(a, 32);
  store(mem + (size_t)a, b);
  NEXT;
}
dup2_mstore: {
  U a = sp[-2], b = *--sp;
  MEM(a, 32);
  store(mem + (size_t)a, b);
  NEXT;
}
push_mload: {
  MEM(ip->b, 32);
  *sp++ = load(mem + ip->b, 32);
  NEXT;
}
push_mstore: {
  MEM(ip->b, 32);
  store(mem + ip->b, *--sp);
  NEXT;
}
op_mstore8: {
  U a = sp[-1], b = sp[-2];
  sp -= 2;
  MEM(a, 1);
  mem[(size_t)a] = (B)b;
  NEXT;
}
op_sload: {
  Slot *l = slot(w, self, sp[-1]);
  if (h >= Berlin)
    CHARGE(warm(w, &l->warm) ? 100 : 2100);
  else
    CHARGE(h >= Istanbul ? 800 : h >= Tangerine ? 200 : 50);
  sp[-1] = l->v;
  NEXT;
}
op_sstore: {
  if (f.readonly || (h >= Istanbul && gas <= 2300))
    goto fail;
  Slot *l = slot(w, self, sp[-1]);
  U v = sp[-2];
  sp -= 2;
  Gas read = h >= Berlin ? 100 : h >= Istanbul ? 800 : h >= Tangerine ? 200 : 50,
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
  NEXT;
}
op_tload:
  sp[-1] = slot(w, self, sp[-1])->transient;
  NEXT;
op_tstore: {
  if (f.readonly)
    goto fail;
  Slot *l = slot(w, self, sp[-1]);
  SAVE(w, l->transient);
  l->transient = sp[-2];
  sp -= 2;
  NEXT;
}
op_pc:
  PUT(ip->b);
op_msize:
  PUT(size);
op_gas:
  PUT(gas);
op_mcopy: {
  U a = sp[-1], b = sp[-2], c = sp[-3];
  sp -= 3;
  MEM(a, c);
  MEM(b, c);
  CHARGE(3 * WORDS(c));
  if (c)
    memmove(mem + (size_t)a, mem + (size_t)b, c);
  NEXT;
}
op_push0:
  PUT(0);
op_log: {
  if (f.readonly)
    goto fail;
  int n = ip->h - 160;
  U a = sp[-1], b = sp[-2];
  sp -= 2 + n;
  MEM(a, b);
  CHARGE(375 * (1 + n) + 8 * (Gas)b);
  emit_log(w, self->addr, sp + n - 1, n, PTR(a, b), b);
  NEXT;
}
op_create: {
  int op = ip->h;
  if (f.readonly)
    goto fail;
  U v = sp[-1], a = sp[-2], b = sp[-3], salt = op == 245 ? sp[-4] : 0;
  sp -= op == 245 ? 3 : 2;
  if (h >= Shanghai && b > 49152)
    goto fail;
  MEM(a, b);
  CHARGE(WORDS(b) * ((h >= Shanghai ? 2 : 0) + (op == 245 ? 6 : 0)));
  ret = (Bytes){0};
  if (self->balance < v || f.depth >= 1024 || self->nonce >= UINT64_MAX) {
    sp[-1] = 0;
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
                 .depth = f.depth + 1,
                 .stack = sp};
  Result z = invoke(w, child, addr, op);
  gas += z.gas;
  if (z.status == -1)
    ret = z.output;
  sp[-1] = z.status == 1 ? addr : 0;
  NEXT;
}
op_call: {
  int op = ip->h, value = op <= 242;
  U request = sp[-1], addr = sp[-2] & MASK, v = value ? sp[-3] : 0;
  if (f.readonly && op == 241 && v)
    goto fail;
  sp -= 3 + value;
  U a = sp[0], b = sp[-1], c = sp[-2], k = sp[-3];
  sp -= 2;
  MEM(a, b);
  MEM(c, k);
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
    goto fail;
  Gas give = MIN(request, (U)(h >= Tangerine ? gas - gas / 64 : gas));
  gas -= give;
  Frame child = {.self = op == 242 || op == 244 ? self : t,
                 .caller = op == 244 ? f.caller : self->addr,
                 .value = op == 244 ? f.value : v,
                 .input = SPAN(PTR(a, b), b),
                 .gas = give + (v ? 2300 : 0),
                 .depth = f.depth + 1,
                 .readonly = f.readonly || op == 250,
                 .owner = t,
                 .stack = sp};
  Result z = invoke(w, child, addr, op);
  gas += z.gas;
  ret = z.output;
  if (ret.n && k)
    memcpy(mem + (size_t)c, ret.p, MIN(ret.n, (size_t)k));
  sp[-1] = z.status == 1;
  NEXT;
}
op_return: {
  U a = sp[-1], b = sp[-2];
  MEM(a, b);
  r = (Result){ip->h == 243 ? 1 : -1, gas, dupbytes(&w->arena, PTR(a, b), b)};
  goto done;
}
op_selfdestruct: {
  if (f.readonly)
    goto fail;
  Account *t = account(w, sp[-1]);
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
  goto success;
}
success:
  r = (Result){1, gas, {0}};
  goto done;
fail:
  r = (Result){0};
done:
  scratch->next = w->spare;
  w->spare = scratch;
  return r;
}
