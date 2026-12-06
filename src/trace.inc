// Private to the instrumented translation unit. A span records the original
// bytecode covered by one item, including JUMPDEST folded into a block header.
#include "trace.h"
#include <inttypes.h>
#include <time.h>
typedef struct {
  uint16_t pc, count;
} Span;
typedef struct {
  FILE *steps;
  uint64_t total, dispatches, tier1, promotions, blocks, compile_ns, proofs;
  uint64_t ops[256], fusions[H_COUNT], pre[257];
  uint64_t *triples;
} Trace;
static Trace trace;
static uint64_t clock_ns(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t))
    abort();
  return t.tv_sec * 1000000000ULL + t.tv_nsec;
}
static const char *opname(B op) {
  static const char *const names[256] = {
      [0x00] = "STOP",
      "ADD",
      "MUL",
      "SUB",
      "DIV",
      "SDIV",
      "MOD",
      "SMOD",
      "ADDMOD",
      "MULMOD",
      "EXP",
      "SIGNEXTEND",
      [0x10] = "LT",
      "GT",
      "SLT",
      "SGT",
      "EQ",
      "ISZERO",
      "AND",
      "OR",
      "XOR",
      "NOT",
      "BYTE",
      "SHL",
      "SHR",
      "SAR",
      "CLZ",
      [0x20] = "KECCAK256",
      [0x30] = "ADDRESS",
      "BALANCE",
      "ORIGIN",
      "CALLER",
      "CALLVALUE",
      "CALLDATALOAD",
      "CALLDATASIZE",
      "CALLDATACOPY",
      "CODESIZE",
      "CODECOPY",
      "GASPRICE",
      "EXTCODESIZE",
      "EXTCODECOPY",
      "RETURNDATASIZE",
      "RETURNDATACOPY",
      "EXTCODEHASH",
      [0x40] = "BLOCKHASH",
      "COINBASE",
      "TIMESTAMP",
      "NUMBER",
      "PREVRANDAO",
      "GASLIMIT",
      "CHAINID",
      "SELFBALANCE",
      "BASEFEE",
      "BLOBHASH",
      "BLOBBASEFEE",
      [0x50] = "POP",
      "MLOAD",
      "MSTORE",
      "MSTORE8",
      "SLOAD",
      "SSTORE",
      "JUMP",
      "JUMPI",
      "PC",
      "MSIZE",
      "GAS",
      "JUMPDEST",
      "TLOAD",
      "TSTORE",
      "MCOPY",
      [0xf0] = "CREATE",
      "CALL",
      "CALLCODE",
      "RETURN",
      "DELEGATECALL",
      "CREATE2",
      [0xfa] = "STATICCALL",
      [0xfd] = "REVERT",
      "INVALID",
      "SELFDESTRUCT",
      [0x5f] = "PUSH0",
      "PUSH1",
      "PUSH2",
      "PUSH3",
      "PUSH4",
      "PUSH5",
      "PUSH6",
      "PUSH7",
      "PUSH8",
      "PUSH9",
      "PUSH10",
      "PUSH11",
      "PUSH12",
      "PUSH13",
      "PUSH14",
      "PUSH15",
      "PUSH16",
      "PUSH17",
      "PUSH18",
      "PUSH19",
      "PUSH20",
      "PUSH21",
      "PUSH22",
      "PUSH23",
      "PUSH24",
      "PUSH25",
      "PUSH26",
      "PUSH27",
      "PUSH28",
      "PUSH29",
      "PUSH30",
      "PUSH31",
      "PUSH32",
      [0x80] = "DUP1",
      "DUP2",
      "DUP3",
      "DUP4",
      "DUP5",
      "DUP6",
      "DUP7",
      "DUP8",
      "DUP9",
      "DUP10",
      "DUP11",
      "DUP12",
      "DUP13",
      "DUP14",
      "DUP15",
      "DUP16",
      [0x90] = "SWAP1",
      "SWAP2",
      "SWAP3",
      "SWAP4",
      "SWAP5",
      "SWAP6",
      "SWAP7",
      "SWAP8",
      "SWAP9",
      "SWAP10",
      "SWAP11",
      "SWAP12",
      "SWAP13",
      "SWAP14",
      "SWAP15",
      "SWAP16",
      [0xa0] = "LOG0",
      "LOG1",
      "LOG2",
      "LOG3",
      "LOG4",
  };
  return names[op] ? names[op] : "INVALID";
}
static const char *const fusion[H_COUNT] = {
#define X(N, O, E)                                                             \
  [H_IMM_##N] = "PUSH_" #N, [H_DUP_##N] = "DUP_" #N,                           \
  [H_SWAP_##N] = "SWAP_" #N, [H_RIMM_##N] = "PUSH_SWAP1_" #N,
    BINOPS(X)
#undef X
        [H_POPN] = "POP_RUN",
    [H_JUMP_S] = "PUSH_JUMP",
    [H_JUMPI_S] = "PUSH_JUMPI",
    [H_ISZERO_JUMPI] = "ISZERO_PUSH_JUMPI",
    [H_LT_JUMPI] = "LT_PUSH_JUMPI",
    [H_GT_JUMPI] = "GT_PUSH_JUMPI",
    [H_EQ_JUMPI] = "EQ_PUSH_JUMPI",
    [H_MASK160] = "AND_MASK160",
    [H_DUP2_MSTORE] = "DUP2_MSTORE",
    [H_PUSH_MLOAD] = "PUSH_MLOAD",
    [H_PUSH_MSTORE] = "PUSH_MSTORE",
    [H_MLOAD_PUSH_SAR] = "MLOAD_PUSH_SAR",
    [H_DUP_ADD_MLOAD] = "DUP_ADD_MLOAD",
    [H_DUP1_SWAP2_MUL] = "DUP1_SWAP2_MUL",
    [H_DUP1_SWAP2_ADD] = "DUP1_SWAP2_ADD",
    [H_DUP_DUP_LT_JUMPI] = "DUP_DUP_LT_PUSH_JUMPI",
    [H_DUP_DUP_GT_JUMPI] = "DUP_DUP_GT_PUSH_JUMPI",
    [H_DUP_DUP_EQ_JUMPI] = "DUP_DUP_EQ_PUSH_JUMPI",
    [H_PUSH_SWAP1_DIV] = "PUSH_SWAP1_DIV",
    [H_MUL_ADD] = "MUL_ADD"};
void trace_start(FILE *steps) {
  trace = (Trace){.steps = steps};
  if (!steps) {
    trace.triples = calloc(1u << 24, sizeof(uint64_t));
    if (!trace.triples)
      abort();
  }
}
static void trace_step(size_t pc, B op, Gas gas, int cost, int depth,
                       const U *stack, size_t n, U top, size_t size,
                       Gas refund) {
  FILE *f = trace.steps;
  fprintf(f,
          "{\"step\":%" PRIu64
          ",\"pc\":%zu,\"op\":%u,\"opName\":\"%s\",\"gas\":%" PRId64
          ",\"gasCost\":%d,\"depth\":%d,\"stack\":[",
          trace.total++, pc, op, opname(op), gas, cost, depth + 1);
  for (size_t i = 0; i < n; i++) {
    uint256_t v = {i + 1 == n ? top : stack[i]};
    int j = 3;
    while (j && !v.limbs[j])
      j--;
    fprintf(f, "%s\"0x%" PRIx64, i ? "," : "", v.limbs[j]);
    while (j)
      fprintf(f, "%016" PRIx64, v.limbs[--j]);
    fputc('"', f);
  }
  fprintf(f, "],\"memSize\":%zu,\"refund\":%" PRId64 ",\"tier\":0}\n", size,
          refund);
}
// History belongs to a frame. Child calls neither inherit nor erase it.
static void record_op(uint32_t *history, B op) {
  trace.ops[op]++;
  trace.total++;
  uint32_t key = ((*history << 8) | op) & 0xffffff;
  if (*history >= 0x10000)
    trace.triples[key]++;
  *history = key | ((*history >= 0x100) ? 0x10000 : 0x100);
}
static void record_item(Bytes code, Span span, int h, uint32_t *history) {
  trace.dispatches++;
  if (span.count > 1)
    trace.fusions[h]++;
  trace.tier1 += span.count;
  size_t pc = span.pc;
  for (unsigned i = 0; i < span.count; i++) {
    B op = code.p[pc++];
    record_op(history, op);
    if (op >= 0x60 && op <= 0x7f)
      pc += op - 0x5f;
  }
}
static void ranking(FILE *f, const uint64_t *counts, unsigned n) {
  enum { LIMIT = 20 };
  unsigned top[LIMIT], used = 0;
  for (unsigned i = 0; i < n; i++) {
    if (!counts[i])
      continue;
    unsigned j = used;
    while (j && counts[top[j - 1]] < counts[i]) {
      if (j < LIMIT)
        top[j] = top[j - 1];
      j--;
    }
    if (j < LIMIT)
      top[j] = i;
    if (used < LIMIT)
      used++;
  }
  fputc('[', f);
  for (unsigned j = 0; j < used; j++) {
    unsigned i = top[j];
    fprintf(f, "%s[\"", j ? "," : "");
    if (n == 256)
      fputs(opname(i), f);
    else if (n == H_COUNT)
      fputs(fusion[i], f);
    else
      fprintf(f, "%s,%s,%s", opname(i >> 16), opname(i >> 8), opname(i));
    fprintf(f, "\",%" PRIu64 "]", counts[i]);
  }
  fputc(']', f);
}
void trace_finish(FILE *f, const char *name, const char *mode, Result r,
                  Gas limit, uint64_t wall) {
  if (trace.steps)
    fputs("{\"summary\":true,", f);
  else
    fprintf(f, "{\"schema_version\":1,\"mode\":\"%s\",", mode);
  fprintf(f,
          "\"engine\":\"guillotine-c\",\"workload\":%s,\"success\":%s,\"gas_"
          "used\":%" PRId64 ",\"output_hex\":\"0x",
          name, r.status == 1 ? "true" : "false", limit - r.gas);
  for (size_t i = 0; i < r.output.n; i++)
    fprintf(f, "%02x", r.output.p[i]);
  fputc('"', f);
#define FIELD(k, v) fprintf(f, ",\"" #k "\":%" PRIu64, (uint64_t)(v))
  if (trace.steps)
    FIELD(steps, trace.total);
  else {
    FIELD(wall_ns, wall);
    FIELD(total_evm_ops, trace.total);
    FIELD(total_dispatches, trace.dispatches);
    FIELD(tier0_ops, trace.total - trace.tier1);
    FIELD(tier1_ops, trace.tier1);
    FIELD(tier_promotions, trace.promotions);
    FIELD(blocks_compiled, trace.blocks);
    FIELD(compile_ns, trace.compile_ns);
    FIELD(jumpdest_proofs, trace.proofs);
    uint64_t *o = trace.ops;
    FIELD(sload_count, o[0x54]);
    FIELD(sstore_count, o[0x55]);
    FIELD(tload_count, o[0x5c]);
    FIELD(tstore_count, o[0x5d]);
    FIELD(keccak_count, o[0x20]);
    FIELD(call_count, o[0xf1] + o[0xf2] + o[0xf4] + o[0xfa]);
    FIELD(create_count, o[0xf0] + o[0xf5]);
    FIELD(log_count, o[0xa0] + o[0xa1] + o[0xa2] + o[0xa3] + o[0xa4]);
    fputs(",\"precompile_calls\":{", f);
    for (int i = 1; i <= 257 - 1; i++)
      if (i <= 17 || i == 256)
        fprintf(f, "%s\"0x%02x\":%" PRIu64, i == 1 ? "" : ",", i, trace.pre[i]);
    fputs("},\"top_opcodes\":", f);
    ranking(f, o, 256);
    fputs(",\"top_fusions\":", f);
    ranking(f, trace.fusions, H_COUNT);
    fputs(",\"top_trigrams\":", f);
    ranking(f, trace.triples, 1u << 24);
    free(trace.triples);
  }
#undef FIELD
  fputs("}\n", f);
}
