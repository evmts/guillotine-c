# Performance review

Reviewed revision: `271aba8`. Baseline: 2.30× warm and 3.38× cold behind Zig
Guillotine `cbf0abf` (median of 45 per-workload time ratios, `BENCHMARKS.md`).

The gap has four causes. Memory management costs more than the interpreter on
every short workload. Dispatch pays five to eight data-dependent branches per
instruction. Cold execution validates jump targets by scanning the whole
contract. Hashing and division use compact but slow kernels.

## Hotspots

| # | Hotspot | Where | Evidence | Worst workloads |
| --- | --- | --- | --- | --- |
| 1 | Arena chunks are `malloc`ed and `free`d per world, so the timed region page-faults fresh memory | `core.c` `alloc`, `clear` | `cold_large_contract` runs about 10 instructions in 3.4 µs warm | every workload under 10 µs |
| 2 | Each frame takes a 33 KB `Scratch` (1,024-word stack) from the arena | `vm.c` `execute` | 1,024 nested frames allocate 33 MB per sample | `deep_call_revert` 11.8× |
| 3 | One `while` loop tests `sched`, `fused`, three opcode ranges and `binary(op)` before an indirect jump or `switch` | `vm.c` `execute` | 4 ns per instruction against Zig's 1 ns | `loop_arithmetic` 4.0×, `loop_memory` 4.8×, `factorial` 3.7× |
| 4 | Every dispatch item checks stack bounds and charges gas, including items inside a pre-validated block | `vm.c` `execute` | two extra branches per instruction | all Tier 1 loops |
| 5 | Any impure opcode ends a block, so blocks average four instructions | `vm.c` `compile_code` | `MLOAD`, `MSTORE`, `SLOAD`, `KECCAK256` each form a singleton block | Solidity workloads |
| 6 | 16-byte dispatch items plus a 4-byte map entry cost 20 bytes per code byte | `vm.c` `compile_code` | a 24 KB contract compiles into 480 KB of fresh pages | `succinct_staking` cold 8.8×, `universal_router` cold 6.3× |
| 7 | Tier 0 validates a jump by decoding from byte 0 to the target into a `calloc`ed bitmap | `vm.c` case 86 | a jump to the end of a 24 KB contract costs 7 µs | `cold_large_contract` cold 17×, `fiat_token` cold 11.5×, `univ2_router` cold 13.9× |
| 8 | Promotion needs a second call to the same account. A loop in a contract called once stays in Tier 0 | `vm.c` `invoke` | cold loop workloads run 1.5–2× slower than warm | `factorial` cold 6.0×, `fibonacci` cold 6.0× |
| 9 | Tier 0 runs `cost(op)` (a 50-case `switch`) and the same branch chain per instruction | `vm.c` `execute` | cold penalty grows with executed instructions | `aggregation_router_v6` cold 5.1× |
| 10 | `save` is an out-of-line call with a variable-length `memcpy`; the journal starts at 16 entries | `core.c` `save` | `SSTORE` and `TSTORE` journal one or two entries each | `loop_storage` 3.5×, `loop_transient_storage` 2.1× |
| 11 | Keccak-f[1600] walks `pi[]` and `rot[]` tables with `% 5` indexing | `core.c` `permute` | 620 ns per hash against Zig's 367 ns | `hash_10k` 1.7× |
| 12 | `EXTCODEHASH` hashes the full code on every call | `vm.c` case 63 | 24 KB of Keccak costs 60 µs | proxy and router workloads |
| 13 | `divide` reaches `__udivti3` for every 128-by-64 step; the 64-bit fast path sits behind a cross-module call | `core.c` `divide` | `DIV`, `MOD`, `SDIV` are frequent in fixed-point math | `onchain_lm_v2` 3.3×, `snailtracer` 2.3×, `curve_*` |
| 14 | `LOG` builds its RLP with seven arena allocations and four copies | `vm.c` case 160 | each allocation rounds to 64 bytes | `erc20_transfer` 1.7× |
| 15 | `load` shifts a 256-bit accumulator per byte for every `PUSH` immediate | `core.c` `load` | used by Tier 0 `PUSH` and by `compile_code` | cold workloads |
| 16 | `invoke` looks up the caller and the target again after `CALL` already resolved them | `vm.c` `invoke` | two hash probes per call | `loop_staticcall` 1.4× |
| 17 | Precompiles: OpenSSL builds an `EC_KEY` per `P256VERIFY`; mcl pairing is 2× Zig | `pre.c` | library time, outside the interpreter | `precompile_p256verify` 2.5×, `precompile_bn254_pairing` 2.0× |

## Plan

```
impact
  ^
  |  [1,2] pooled arena + one contiguous EVM stack per thread
  |  [3,4,5,6] threaded 8-byte dispatch, block header items, larger blocks
  |  [7,8,9] local jumpdest proof, table-driven Tier 0, on-stack replacement
  |  [10..16] inline journal, unrolled Keccak, divq, cached code hash, direct LOG
  |  [17] precompile libraries (not in this sprint)
  +----------------------------------------------------------------> cost
```

1. **Memory.** Keep freed arena chunks in a per-thread pool by size class.
   Replace per-frame stack slabs with one lazily committed 33 MB region per
   thread. A child frame starts at its parent's stack pointer.
2. **Tier 1.** Shrink `DispatchItem` to 8 bytes: handler id, 16-bit operand,
   32-bit operand. Give each handler its own computed-goto tail. Emit one
   `BEGIN` item per block that checks stack depth and charges static gas once.
   A block now runs through impure opcodes and ends only at an opcode that
   reads the gas counter or leaves the frame: `GAS`, `SSTORE`, `CALL*`,
   `CREATE*`, `JUMP`, `JUMPI`, `STOP`, `RETURN`, `REVERT`, `SELFDESTRUCT`.
   Those opcodes are the last item of their block, so they see exact gas.
   Add `PUSH+MLOAD` and `PUSH+MSTORE` to the existing fusions.
3. **Tier 0.** Drive stack and gas checks from a per-fork 256-entry table.
   Execute each instruction through the Tier 1 handlers with a two-item
   scratch schedule, so both tiers share one handler body. Prove a jump
   target locally with Zig Guillotine's backstep rule: a byte starts an
   instruction when none of the 32 bytes before it is a `PUSH` long enough to
   cover it. Promote on heat: 512 per call and 16 per backward jump, compared
   against code size, with on-stack replacement at the jump target.
4. **Kernels.** Inline `save`. Unroll Keccak-f. Use `divq` for 128-by-64
   division and inline the 64-bit paths. Cache the code hash per account.
   Encode logs directly into the log buffer. Load `PUSH` immediates by limb.

## Rejected for this sprint

- **`preserve_none` + `musttail` handlers with TOS in four registers.** The
  handlers operate on `unsigned _BitInt(256)`, which the x86-64 ABI passes in
  memory. Register-passing needs every handler rewritten over four explicit
  limbs. Threaded computed goto removes the branch chain, which is the larger
  share of the cost. Revisit after the block and memory work lands and a
  profile shows stack load/store traffic on top.
- **Gas-correction for blocks spanning `GAS` and `CALL`.** Ending the block at
  those opcodes is exact without a per-item correction field.
- **Replacing mcl, OpenSSL or libsecp256k1.** `AGENTS.md` fixes the precompile
  libraries.

Results are in `BENCHMARKS.md`.
