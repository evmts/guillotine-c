# Performance review

Reviewed revision: `271aba8`. Baseline: 2.30× warm and 3.38× cold behind Zig
Guillotine `cbf0abf` (median of 45 per-workload time ratios, `BENCHMARKS.md`).

The baseline measured 1.76× warm and 2.53× cold in the final same-container
job, and 2.2× to 2.3× warm on hosts with costlier page faults.

The gap has four causes. Memory management costs more than the interpreter on
every short workload. Dispatch pays five to eight data-dependent branches per
instruction. Cold execution validates jump targets by scanning the whole
contract. Hashing and division use compact but slow kernels.

## Hotspots

| # | Hotspot | Where | Evidence | Worst workloads |
| --- | --- | --- | --- | --- |
| 1 | Arena chunks are `malloc`ed and `free`d per world, so the timed region page-faults fresh memory | `core.c` `alloc`, `clear` | `cold_large_contract` runs about 10 instructions in 3.4 µs warm | every workload under 10 µs |
| 2 | Each frame takes a 33 KB `Scratch` (1,024-word stack) from the arena | `vm.c` `execute` | 1,024 nested frames allocate 33 MB per sample | `deep_call_revert` 11.8× |
| 3 | One `while` loop tests `sched`, `fused`, three opcode ranges and `binary(op)` before an indirect jump or `switch` | `vm.c` `execute` | `loop_arithmetic` runs 39,000 instructions in 247 µs (6.3 ns each) against Zig's 61 µs (1.6 ns) | `loop_arithmetic` 4.0×, `loop_memory` 4.8×, `factorial` 3.7× |
| 4 | Every dispatch item checks stack bounds and charges gas, including items inside a pre-validated block | `vm.c` `execute` | two extra branches per instruction | all Tier 1 loops |
| 5 | Any impure opcode ends a block, so blocks average four instructions | `vm.c` `compile_code` | `MLOAD`, `MSTORE`, `SLOAD`, `KECCAK256` each form a singleton block | Solidity workloads |
| 6 | 16-byte dispatch items plus a 4-byte map entry cost 20 bytes per code byte | `vm.c` `compile_code` | a 24 KB contract compiles into 480 KB of fresh pages | `succinct_staking` cold 8.8×, `universal_router` cold 6.3× |
| 7 | Tier 0 validates a jump by decoding from byte 0 to the target into a `calloc`ed bitmap | `vm.c` case 86 | a jump to the end of a 24 KB contract costs 7 µs | `cold_large_contract` cold 17×, `fiat_token` cold 11.5×, `univ2_router` cold 13.9× |
| 8 | Promotion needs a second call to the same account. A loop in a contract called once stays in Tier 0 | `vm.c` `invoke` | cold loop workloads run 1.5–2× slower than warm | `factorial` cold 6.0×, `fibonacci` cold 6.0× |
| 9 | Tier 0 runs `cost(op)` (a 50-case `switch`) and the same branch chain per instruction | `vm.c` `execute` | cold penalty grows with executed instructions | `aggregation_router_v6` cold 5.1× |
| 10 | `save` is an out-of-line call with a variable-length `memcpy`; the journal starts at 16 entries | `core.c` `save` | `SSTORE` and `TSTORE` journal one or two entries each | `loop_storage` 3.5×, `loop_transient_storage` 2.1× |
| 11 | Keccak-f[1600] walks `pi[]` and `rot[]` tables with `% 5` indexing | `core.c` `permute` | 620 ns per hash against Zig's 367 ns | `hash_10k` 1.7× |
| 12 | `EXTCODEHASH` hashes the full code on every call | `vm.c` case 63 | about 180 permutations for 24 KB of code, per call | proxy and router workloads |
| 13 | `divide` reaches `__udivti3` for every 128-by-64 step; the 64-bit fast path sits behind a cross-module call | `core.c` `divide` | `DIV`, `MOD`, `SDIV` are frequent in fixed-point math | `onchain_lm_v2` 3.3×, `snailtracer` 2.3×, `curve_*` |
| 14 | `LOG` builds its RLP with seven arena allocations and four copies | `vm.c` case 160 | each allocation rounds to 64 bytes | `erc20_transfer` 1.7× |
| 15 | `load` shifts a 256-bit accumulator per byte for every `PUSH` immediate | `core.c` `load` | used by Tier 0 `PUSH` and by `compile_code` | cold workloads |
| 16 | `invoke` looks up the caller and the target again after `CALL` already resolved them | `vm.c` `invoke` | two hash probes per call | `loop_staticcall` 1.4× |
| 17 | Precompiles: OpenSSL builds an `EC_KEY` per `P256VERIFY`; mcl pairing is 2× Zig | `pre.c` | library time, outside the interpreter | `precompile_p256verify` 2.5×, `precompile_bn254_pairing` 2.0× |

## What was done

```
#      fix                                                         status
1      per-thread arena chunk pool by size class                   done
2      one contiguous EVM stack region per thread                  done
3      preserve_none + musttail handlers, TOS in four registers    done
4      BEGIN item per block; other items check nothing             done
5      blocks end only where gas is observed or the frame exits    done
6      8-byte items; schedules compile per region on third visit   done
7      local jumpdest proof with a 32-byte AVX2 backstep           done
8      heat per call and per jump; tier switch at any jump         done
9      per-fork table drives Tier 0 stack and gas checks           done
10     inline journal append, 256-entry start                      done
11     Keccak-f unrolled over 25 scalars                           done, still 1.3x Zig on hash_10k
12     code hash cached per account                                done
13     divq per limb, inline single-limb divisor path              done
14     logs encoded straight into the log buffer                   done
15     PUSH immediates loaded by limb                              done
16     CALL passes the resolved account to invoke                  done
17     P256 order multiplication and duplicate G2 check removed    done; library time remains
```

Measured result in one container (job `a7a687535f9589ed07231d13`): the median
C/Zig time ratio went from 1.76× to 1.00× warm and from 2.53× to 0.90× cold.
`BENCHMARKS.md` has the per-workload table.

## Design notes

1. **Dispatch.** Each handler is a function with the signature
   `(Ctx *, const DispatchItem *ip, U *sp, Gas gas, t0, t1, t2, t3)`.
   `preserve_none` puts all eight arguments in registers and `musttail` makes
   every transfer a jump. The top stack word lives in `t0..t3`. Words below it
   live in memory. Binary operations read one operand from memory and write
   nothing.

   The first attempt used computed goto inside one function. LLVM 19 does not
   tail-duplicate an indirect branch with more than 16 predecessors, so all
   handlers shared one dispatch jump until
   `-mllvm -tail-dup-pred-size=4096 -tail-dup-succ-size=4096` restored one jump
   per handler. That version still stored and reloaded the top word on every
   instruction: factorial ran at 2.9× Zig's time against 1.0× with the top
   word in registers.

2. **Blocks.** A block's `BEGIN` item checks stack depth against the block's
   minimum and peak and charges its static gas. Pre-charging is exact because
   every exit from the middle of a block is a failure that consumes all gas.
   An opcode that reads the gas counter (`GAS`, `SSTORE`, calls, creates) or
   leaves the frame is the last item of its block, so it sees exact gas with
   no per-item correction.

3. **Tiers.** Tier 0 decodes one instruction, checks it against a per-fork
   table, and runs the shared handler through a two-item scratch schedule
   whose second item returns to the decoder. Both tiers therefore execute the
   same handler bodies. A contract earns a schedule after one call or two
   taken jumps per 1,024 bytes of code. From then on the jump map counts
   visits per entry, and a region compiles on its third visit. Compiling costs
   about 2 to 3 ns per code byte (measured: 24 KB in 45 to 70 µs), which is
   why code that runs once stays in Tier 0. A region ends at an unconditional
   exit, an already compiled JUMPDEST, or the first conditional jump 128 bytes
   past its entry.

4. **Jump validation.** A 0x5b byte starts an instruction when none of the 32
   bytes before it is a PUSH long enough to cover it. One AVX2 compare decides
   the common case. Otherwise the proof steps back to the nearest candidate
   and repeats, then decodes forward. This is Zig Guillotine's
   `coverBackstep` rule.

## Follow-up

The cross-language sprint implemented native wide modular reduction, reciprocal
division, numeric fusions, scalar stack reloads, rolling-parity Keccak and a
64-entry storage memo. The benchmark now supports opcode traces and adaptive
dispatch profiles. See [BENCHMARKS.md](BENCHMARKS.md) for new measurements.

## Open questions at the time of the original review

- **Wide modular arithmetic.** `ADDMOD` and `MULMOD` above 64 bits still call
  GMP. The two Vyper/Uniswap math workloads are the worst warm ratios left.
  This is a guess from the code, not a profile.
- **Vectorized Keccak.** `hash_10k` is at 1.29× Zig.
- **Precompile libraries.** `AGENTS.md` fixes mcl, OpenSSL, blst, c-kzg and
  libsecp256k1. Five of the eleven workloads still behind Zig are library
  time.
- **A profile.** `perf` does not run in the container. The remaining gaps
  need `valgrind --tool=callgrind` on a non-AVX-512 build before more
  interpreter work.
