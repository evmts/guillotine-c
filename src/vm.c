#include "evm.h"
// Most instructions occupy one 16-byte slot. Wide PUSH data occupies the
// next two slots. The PC map is consulted only on non-static jumps.
typedef union {
  struct {
    uint32_t cost;
    uint16_t next, need, peak;
    B op, fused;
    union {
      uint32_t literal, target;
    };
  };
  B data[16];
} DispatchItem;
_Static_assert(sizeof(DispatchItem) == 16, "dispatch layout");
enum { MASK160 = 0xb0, BRANCH = 0xb1 };
struct Schedule {
  DispatchItem *items;
  uint32_t *map;
};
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
static bool binary(int op) {
  return (op >= 1 && op <= 7) || (op >= 16 && op <= 20) ||
         (op >= 22 && op <= 24) || (op >= 26 && op <= 29);
}
Schedule *compile_code(Arena *a, Bytes code, int fork) {
  Schedule *s = alloc(a, sizeof(*s));
  if (code.n > 49152)
    return NULL;
  s->items = alloc(a, (code.n + 3) * sizeof(DispatchItem));
  s->map = alloc(a, (code.n + 1) * 4);
  memset(s->map, 255, (code.n + 1) * 4);
  size_t n = 0;
  DispatchItem *block = NULL;
  int delta = 0;
  for (size_t pc = 0; pc < code.n;) {
    size_t start = pc;
    B op = code.p[pc++];
    DispatchItem *d = s->items + n;
    s->map[start] = n++;
    *d = (DispatchItem){.op = op};
    int need = 0, change = 0, g = cost(op);
    bool batch = true;
    if ((op == 16 || op == 17 || op == 20 || op == 21) && pc < code.n &&
        code.p[pc] >= 96 && code.p[pc] <= 127 &&
        pc + code.p[pc] - 94 < code.n && code.p[pc + code.p[pc] - 94] == 87) {
      int len = code.p[pc++] - 95;
      U dest = load(code.p + pc, len);
      pc += len + 1;
      d->target = dest < code.n ? (uint32_t)dest : UINT32_MAX;
      d->fused = BRANCH;
      need = op == 21 ? 1 : 2;
      change = -need;
      g += 13;
      batch = false;
      if (op == 21)
        d->peak = 1;
    } else if (op >= 0x60 && op <= 0x7f) {
      int len = op - 95;
      U imm = 0;
      for (int i = 0; i < len; i++, pc++)
        imm = imm << 8 | (pc < code.n ? code.p[pc] : 0);
      change = 1;
      if (pc < code.n &&
          (binary(code.p[pc]) || code.p[pc] == 86 || code.p[pc] == 87)) {
        B b = d->fused = code.p[pc++];
        g += cost(b);
        need = b == 86 ? 0 : 1;
        change = b == 87 ? -1 : 0;
        if (b >= 86)
          batch = false;
      }
      if (!batch)
        d->target = imm < code.n ? (uint32_t)imm : UINT32_MAX;
      else if (d->fused == 22 && imm == MASK)
        d->fused = MASK160;
      else if (len <= 4)
        d->literal = imm;
      else {
        memcpy(d + 1, &imm, 32);
        n += 2;
      }
    } else if (op >= 128 && op <= 159) {
      need = op < 144 ? op - 127 : op - 142;
      change = op < 144;
      if (pc < code.n &&
          (binary(code.p[pc]) || (op == 129 && code.p[pc] == 82))) {
        d->fused = code.p[pc++];
        g += cost(d->fused);
        change--;
        if (d->fused == 82) {
          change = -1;
          batch = false;
        }
      }
    } else if (binary(op)) {
      need = 2;
      change = -1;
    } else if (op == 80) {
      while (pc < code.n && code.p[pc] == 80 && d->fused < 254) {
        pc++;
        d->fused++;
        g += 2;
      }
      need = 1 + d->fused;
      change = -need;
    } else if (op == 21 || op == 25 || op == 30)
      need = 1;
    else if (op == 95 && fork >= Shanghai)
      change = 1;
    else if (op != 91)
      batch = false;
    d->next = pc;
    if (!batch || op == 91)
      block = NULL;
    if (!block) {
      block = d;
      delta = 0;
    }
    if (need - delta > block->need)
      block->need = need - delta;
    if (op >= 95 && op <= 143 && delta + 1 > block->peak)
      block->peak = delta + 1;
    delta += change;
    block->cost += g;
    if (!batch)
      block = NULL;
  }
  // Fix forward references without scanning bytecode a second time.
  for (size_t i = 0; i < n; i++) {
    DispatchItem *d = s->items + i;
    if (d->op != 80 &&
        (d->fused == 86 || d->fused == 87 || d->fused == BRANCH)) {
      if (d->target >= code.n || code.p[d->target] != 91)
        d->target = UINT32_MAX;
      else
        d->target = s->map[d->target];
    } else if (d->op >= 100 && d->op <= 127 && d->fused != MASK160)
      i += 2;
  }
  return s;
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
  Account *a = f.self, *from = account(w, f.caller);
  if (f.depth > 1024 || (op != 244 && from->balance < f.value))
    return (Result){0, f.gas, {0}};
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
    if (!create) {
      Account *t = account(w, target);
      if (delegated(w, t))
        t = account(w, load(t->code.p + 3, 20));
      f.code = t->code;
      if (f.code.n && f.code.n <= 49152) {
        if (t->seen && !t->schedule)
          t->schedule = compile_code(&w->arena, f.code, w->fork);
        t->seen = true;
        f.schedule = t->schedule;
      }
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
      SAVE(w, a->seen);
      a->seen = false;
    }
  }
  if (r.status != 1) {
    revert(w, mark);
    w->logs.n = log_mark;
    w->refund = refund;
  }
  return r;
}
// Reuse aligned stack and memory slabs across sibling calls.
typedef struct Scratch {
  struct Scratch *next;
  B *memory;
  size_t capacity;
  _Alignas(64) U stack[1024];
} Scratch;
static bool expand(Arena *arena, B **mem, size_t *size, size_t *cap, U off,
                   U len, Gas *gas) {
  if (!len)
    return true;
  if (off > UINT32_MAX || len > UINT32_MAX)
    return false;
  size_t words = ((size_t)off + (size_t)len + 31) / 32, old = *size / 32;
  if (words <= old)
    return true;
  Gas c = 3 * (words - old) + words * words / 512 - old * old / 512;
  if (c > *gas)
    return false;
  *gas -= c;
  if (words * 32 > *cap) {
    *cap = words * 64;
    B *p = alloc(arena, *cap);
    if (*size)
      memcpy(p, *mem, *size);
    *mem = p;
  }
  memset(*mem + *size, 0, words * 32 - *size);
  *size = words * 32;
  return true;
}
static void copy(B *p, Bytes b, U off, size_t n) {
  size_t z = off >= b.n ? 0 : MIN(n, b.n - (size_t)off);
  if (z)
    memcpy(p, b.p + (size_t)off, z);
  if (n > z)
    memset(p + z, 0, n - z);
}
#define CHARGE(x)                                                              \
  do {                                                                         \
    Gas fee = (x);                                                             \
    if (fee > gas)                                                             \
      goto fail;                                                               \
    gas -= fee;                                                                \
  } while (0)
#define MEM(o, n)                                                              \
  do {                                                                         \
    if (!expand(&w->arena, &mem, &size, &cap, o, n, &gas))                     \
      goto fail;                                                               \
  } while (0)
#define PTR(o, n) ((n) ? mem + (size_t)(o) : NULL)
#define NEED(n)                                                                \
  do {                                                                         \
    if (!sched && sp < (n))                                                    \
      goto fail;                                                               \
  } while (0)
#define CHECK(n)                                                               \
  do {                                                                         \
    if (sp < (n))                                                              \
      goto fail;                                                               \
  } while (0)
#define POP stack[--sp]
#define PUSH(x)                                                                \
  do {                                                                         \
    U tmp = (x);                                                               \
    if (sp >= 1024)                                                            \
      goto fail;                                                               \
    stack[sp++] = tmp;                                                         \
  } while (0)
#define TOP stack[sp - 1]
#define WORDS(n) (((size_t)(n) + 31) / 32)
Result execute(World *w, Frame f) {
  if (!f.code.n)
    return (Result){1, f.gas, {0}};
  Scratch *scratch = w->spare;
  if (scratch)
    w->spare = scratch->next;
  else {
    scratch = alloc(&w->arena, sizeof(*scratch));
    scratch->capacity = 0;
    scratch->memory = NULL;
  }
  U *stack = scratch->stack;
  int sp = 0, h = w->fork;
  Gas gas = f.gas;
  Bytes code = f.code, ret = {0};
  B *mem = scratch->memory, *bitmap = NULL;
  size_t pc = 0, scan = 0, size = 0, cap = scratch->capacity;
  Account *self = f.self;
  Schedule *sched = f.schedule;
#ifdef FORCE_TIER1
  if (!sched)
    sched = compile_code(&w->arena, code, h);
#endif
  DispatchItem *ip = sched ? sched->items : NULL;
  Result r = {0};
  while (pc < code.n) {
    size_t start = pc;
    B op = code.p[pc++];
    DispatchItem *d = NULL;
    U a, b, c, k, v;
    Account *t;
    Slot *l;
    if (sched) {
      d = ip++;
      op = d->op;
      pc = d->next;
      if (sp < d->need || sp + d->peak > 1024)
        goto fail;
      CHARGE(d->cost);
      if (d->fused == BRANCH && op != 80) {
        a = POP;
        bool take = !a;
        if (op != 21) {
          b = POP;
          take = op == 16 ? a < b : op == 17 ? a > b : a == b;
        }
        if (take)
          goto static_jump;
        continue;
      }
    } else
      CHARGE(cost(op));
    if (op >= 96 && op <= 159) {
      if (op <= 127) {
        if (d) {
          if (d->fused == MASK160) {
            TOP &= MASK;
            continue;
          }
          if (d->fused == 86 || d->fused == 87) {
            if (d->fused == 87 && !POP)
              continue;
          static_jump:
            if (d->target == UINT32_MAX)
              goto fail;
            ip = sched->items + d->target;
            pc = ip->next - 1;
            continue;
          }
          if (op <= 99)
            a = d->literal;
          else {
            memcpy(&a, ip, 32);
            ip += 2;
          }
        } else {
          a = 0;
          for (int i = 95; i < op; i++, pc++)
            a = a << 8 | (pc < code.n ? code.p[pc] : 0);
        }
        if (d && d->fused) {
          b = TOP;
          op = d->fused;
          goto binary_dispatch;
        }
        PUSH(a);
      } else if (op <= 143) {
        if (d && d->fused == 82) {
          a = stack[sp - 2];
          b = POP;
          MEM(a, 32);
          store(mem + (size_t)a, b);
          continue;
        }
        NEED(op - 127);
        PUSH(stack[sp - (op - 127)]);
      } else {
        NEED(op - 142);
        a = TOP;
        TOP = stack[sp - (op - 142)];
        stack[sp - (op - 142)] = a;
      }
      if (!d || !d->fused)
        continue;
      op = d->fused;
    }
    if (binary(op)) {
      NEED(2);
      a = POP;
      b = TOP;
    binary_dispatch:;
      static const void *dispatch[] = {
          [1] = &&add,   [2] = &&mul,  [3] = &&sub,   [4] = &&divu,
          [5] = &&divs,  [6] = &&modu, [7] = &&mods,  [16] = &&lt,
          [17] = &&gt,   [18] = &&slt, [19] = &&sgt,  [20] = &&eq,
          [22] = &&and_, [23] = &&or_, [24] = &&xor_, [26] = &&byte,
          [27] = &&shl,  [28] = &&shr, [29] = &&sar};
      goto *dispatch[op];
    add:
      TOP = a + b;
      continue;
    mul:
      TOP = a * b;
      continue;
    sub:
      TOP = a - b;
      continue;
    divu:
      TOP = divide(a, b, false);
      continue;
    modu:
      TOP = divide(a, b, true);
      continue;
    divs:
    mods: {
      bool neg = (I)a < 0;
      U x = divide(neg ? -a : a, (I)b < 0 ? -b : b, op == 7);
      TOP = (neg ^ (op == 5 && (I)b < 0)) ? -x : x;
      continue;
    }
    lt:
      TOP = a < b;
      continue;
    gt:
      TOP = a > b;
      continue;
    slt:
      TOP = (I)a < (I)b;
      continue;
    sgt:
      TOP = (I)a > (I)b;
      continue;
    eq:
      TOP = a == b;
      continue;
    and_:
      TOP = a & b;
      continue;
    or_:
      TOP = a | b;
      continue;
    xor_:
      TOP = a ^ b;
      continue;
    byte:
      TOP = a >= 32 ? 0 : (B)(b >> (248 - 8 * (int)a));
      continue;
    shl:
      if (h < Constantinople)
        goto fail;
      TOP = a >= 256 ? 0 : b << (int)a;
      continue;
    shr:
      if (h < Constantinople)
        goto fail;
      TOP = a >= 256 ? 0 : b >> (int)a;
      continue;
    sar:
      if (h < Constantinople)
        goto fail;
      TOP = (I)b >> (a >= 256 ? 255 : (int)a);
      continue;
    }
    switch (op) {
    case 0:
      goto success;
    case 8:
    case 9:
      CHECK(3);
      a = POP;
      b = POP;
      TOP = modular(a, b, TOP, op == 9);
      break;
    case 10:
      CHECK(2);
      a = POP;
      b = TOP;
      CHARGE((32 - clz(b) / 8) * (h >= Spurious ? 50 : 10));
      c = 1;
      while (b) {
        if (b & 1)
          c *= a;
        a *= a;
        b >>= 1;
      }
      TOP = c;
      break;
    case 11:
      CHECK(2);
      a = POP;
      if (a < 31) {
        int shift = 248 - (int)a * 8;
        TOP = (I)(TOP << shift) >> shift;
      }
      break;
    case 21:
      NEED(1);
      TOP = !TOP;
      break;
    case 25:
      NEED(1);
      TOP = ~TOP;
      break;
    case 30:
      NEED(1);
      if (h < Osaka)
        goto fail;
      TOP = clz(TOP);
      break;
    case 32:
      CHECK(2);
      a = POP;
      b = POP;
      MEM(a, b);
      CHARGE(6 * WORDS(b));
      PUSH(keccak(PTR(a, b), b));
      break;
    case 48:
      PUSH(self->addr);
      break;
    case 49:
    case 59:
    case 60:
    case 63: {
      CHECK(op == 60 ? 4 : 1);
      if (op == 63 && h < Constantinople)
        goto fail;
      a = POP;
      t = account(w, a);
      CHARGE(h >= Berlin     ? (warm(w, &t->warm) ? 100 : 2600)
             : h >= Istanbul ? 700
             : op == 63      ? 400
             : h < Tangerine ? 20
             : op == 49      ? 400
                             : 700);
      if (op == 49)
        PUSH(t->balance);
      else if (op == 59)
        PUSH(t->code.n);
      else if (op == 63)
        PUSH(!t->exists || empty(t) ? 0 : keccak(t->code.p, t->code.n));
      else {
        a = POP;
        b = POP;
        c = POP;
        MEM(a, c);
        CHARGE(3 * WORDS(c));
        copy(PTR(a, c), t->code, b, c);
      }
      break;
    }
    case 50:
      PUSH(w->origin);
      break;
    case 51:
      PUSH(f.caller);
      break;
    case 52:
      PUSH(f.value);
      break;
    case 53: {
      CHECK(1);
      B buf[32];
      copy(buf, f.input, TOP, 32);
      TOP = load(buf, 32);
      break;
    }
    case 54:
      PUSH(f.input.n);
      break;
    case 55:
    case 57:
    case 62:
      CHECK(3);
      a = POP;
      b = POP;
      c = POP;
      if (op == 62 && (h < Byzantium || b > ret.n || c > ret.n - (size_t)b))
        goto fail;
      MEM(a, c);
      CHARGE(3 * WORDS(c));
      copy(PTR(a, c), op == 55 ? f.input : op == 57 ? code : ret, b, c);
      break;
    case 56:
      PUSH(code.n);
      break;
    case 58:
      PUSH(w->price);
      break;
    case 61:
      if (h < Byzantium)
        goto fail;
      PUSH(ret.n);
      break;
    case 64: {
      CHECK(1);
      TOP = TOP < w->number && w->number - TOP <= 256 && w->block_hash
                ? w->block_hash(w->host, (uint64_t)TOP)
                : 0;
      break;
    }
    case 65:
      PUSH(w->coinbase);
      break;
    case 66:
      PUSH(w->time);
      break;
    case 67:
      PUSH(w->number);
      break;
    case 68:
      PUSH(w->random);
      break;
    case 69:
      PUSH(w->limit);
      break;
    case 70:
      if (h < Istanbul)
        goto fail;
      PUSH(w->chain);
      break;
    case 71:
      if (h < Istanbul)
        goto fail;
      PUSH(self->balance);
      break;
    case 72:
      if (h < London)
        goto fail;
      PUSH(w->base);
      break;
    case 73:
      CHECK(1);
      if (h < Cancun)
        goto fail;
      TOP = TOP < w->nhashes ? w->hashes[(size_t)TOP] : 0;
      break;
    case 74:
      if (h < Cancun)
        goto fail;
      PUSH(w->blobbase);
      break;
    case 80:
      NEED(1);
      sp -= 1 + (d ? d->fused : 0);
      break;
    case 81:
      CHECK(1);
      a = TOP;
      MEM(a, 32);
      TOP = load(mem + (size_t)a, 32);
      break;
    case 82:
    case 83:
      CHECK(2);
      a = POP;
      b = POP;
      MEM(a, op == 82 ? 32 : 1);
      if (op == 82)
        store(mem + (size_t)a, b);
      else
        mem[(size_t)a] = b;
      break;
    case 84:
    case 85:
    case 92:
    case 93: {
      CHECK(op & 1 ? 2 : 1);
      k = POP;
      l = slot(w, self, k);
      if (op >= 92) {
        if (h < Cancun)
          goto fail;
        if (op == 92)
          PUSH(l->transient);
        else {
          if (f.readonly)
            goto fail;
          SAVE(w, l->transient);
          l->transient = POP;
        }
        break;
      }
      bool cold = h >= Berlin && !warm(w, &l->warm);
      Gas read = h >= Berlin      ? 100
                 : h >= Istanbul  ? 800
                 : h >= Tangerine ? 200
                                  : 50;
      if (op == 84) {
        CHARGE(cold ? 2100 : read);
        PUSH(l->v);
        break;
      }
      if (f.readonly || (h >= Istanbul && gas <= 2300))
        goto fail;
      v = POP;
      if (cold)
        CHARGE(2100);
      Gas reset = h >= Berlin ? 2900 : 5000,
          refund = h >= London ? 4800 : 15000;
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
      break;
    }
    case 86:
    case 87:
      CHECK(op == 86 ? 1 : 2);
      a = POP;
      if (op == 87 && !POP)
        break;
      if (a >= code.n || code.p[(size_t)a] != 91)
        goto fail;
      pc = a;
      if (sched) {
        if (sched->map[pc] == UINT32_MAX)
          goto fail;
        ip = sched->items + sched->map[pc];
      } else {
        if (!bitmap) {
          bitmap = calloc((code.n + 7) / 8, 1);
          if (!bitmap)
            abort();
        }
        while (scan <= pc) {
          B o = code.p[scan];
          if (o == 91)
            bitmap[scan / 8] |= 1 << (scan % 8);
          scan += 1 + (o >= 96 && o <= 127 ? o - 95 : 0);
        }
        if (!(bitmap[pc / 8] & (1 << (pc % 8))))
          goto fail;
      }
      break;
    case 88:
      PUSH(start);
      break;
    case 89:
      PUSH(size);
      break;
    case 90:
      PUSH(gas);
      break;
    case 91:
      break;
    case 94:
      if (h < Cancun)
        goto fail;
      CHECK(3);
      a = POP;
      b = POP;
      c = POP;
      MEM(a, c);
      MEM(b, c);
      CHARGE(3 * WORDS(c));
      if (c)
        memmove(mem + (size_t)a, mem + (size_t)b, c);
      break;
    case 95:
      if (h < Shanghai)
        goto fail;
      PUSH(0);
      break;
    case 160 ... 164: {
      if (f.readonly)
        goto fail;
      int n = op - 160;
      CHECK(n + 2);
      a = POP;
      b = POP;
      MEM(a, b);
      CHARGE(375 * (1 + n) + 8 * (Gas)b);
      Arena *ar = &w->arena;
      B buf[32];
      store(buf, self->addr);
      Bytes topics[4], fields[3];
      fields[0] = rlp(ar, SPAN(buf + 12, 20), false);
      for (int i = 0; i < n; i++) {
        store(buf, POP);
        topics[i] = rlp(ar, SPAN(buf, 32), false);
      }
      fields[1] = rlp(ar, concat(ar, topics, n), true);
      fields[2] = rlp(ar, SPAN(PTR(a, b), b), false);
      Bytes entry = rlp(ar, concat(ar, fields, 3), true);
      if (w->logs.n + entry.n > w->log_capacity) {
        w->log_capacity = 2 * (w->logs.n + entry.n);
        B *next = alloc(ar, w->log_capacity);
        if (w->logs.n)
          memcpy(next, w->logs.p, w->logs.n);
        w->logs.p = next;
      }
      memcpy(w->logs.p + w->logs.n, entry.p, entry.n);
      w->logs.n += entry.n;
      break;
    }
    case 240:
    case 245: {
      if (f.readonly || (op == 245 && h < Constantinople))
        goto fail;
      CHECK(op == 245 ? 4 : 3);
      v = POP;
      a = POP;
      b = POP;
      U salt = op == 245 ? POP : 0;
      if (h >= Shanghai && b > 49152)
        goto fail;
      MEM(a, b);
      CHARGE(WORDS(b) * ((h >= Shanghai ? 2 : 0) + (op == 245 ? 6 : 0)));
      ret = (Bytes){0};
      if (self->balance < v || f.depth >= 1024 || self->nonce >= UINT64_MAX) {
        PUSH(0);
        break;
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
      t = account(w, addr);
      if (h >= Berlin)
        warm(w, &t->warm);
      Gas give = h >= Tangerine ? gas - gas / 64 : gas;
      gas -= give;
      Frame child = {.self = t,
                     .caller = self->addr,
                     .value = v,
                     .code = SPAN(PTR(a, b), b),
                     .gas = give,
                     .depth = f.depth + 1};
      Result z = invoke(w, child, addr, op);
      gas += z.gas;
      if (z.status == -1)
        ret = z.output;
      PUSH(z.status == 1 ? addr : 0);
      break;
    }
    case 241:
    case 242:
    case 244:
    case 250: {
      if ((op == 244 && h < Homestead) || (op == 250 && h < Byzantium))
        goto fail;
      CHECK(op <= 242 ? 7 : 6);
      U request = POP;
      U addr = POP & MASK;
      v = op <= 242 ? POP : 0;
      if (f.readonly && op == 241 && v)
        goto fail;
      a = POP;
      b = POP;
      c = POP;
      k = POP;
      MEM(a, b);
      MEM(c, k);
      t = account(w, addr);
      CHARGE(h >= Berlin      ? (warm(w, &t->warm) ? 100 : 2600)
             : h >= Tangerine ? 700
                              : 40);
      if (delegated(w, t)) {
        Account *dest = account(w, load(t->code.p + 3, 20));
        CHARGE(warm(w, &dest->warm) ? 100 : 2600);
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
                     .readonly = f.readonly || op == 250};
      Result z = invoke(w, child, addr, op);
      gas += z.gas;
      ret = z.output;
      if (ret.n && k)
        memcpy(mem + (size_t)c, ret.p, MIN(ret.n, (size_t)k));
      PUSH(z.status == 1);
      break;
    }
    case 243:
    case 253:
      if (op == 253 && h < Byzantium)
        goto fail;
      CHECK(2);
      a = POP;
      b = POP;
      MEM(a, b);
      r = (Result){op == 243 ? 1 : -1, gas, dupbytes(&w->arena, PTR(a, b), b)};
      goto done;
    case 255:
      if (f.readonly)
        goto fail;
      CHECK(1);
      t = account(w, POP);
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
      v = self->balance;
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
    default:
      goto fail;
    }
  }
success:
  r = (Result){1, gas, {0}};
  goto done;
fail:
  r = (Result){0};
done:
  scratch->memory = mem;
  scratch->capacity = cap;
  scratch->next = w->spare;
  w->spare = scratch;
  free(bitmap);
  return r;
}
