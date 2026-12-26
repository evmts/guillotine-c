# Verification and benchmarks

## Cross-language sprint

The 214-workload fleet suite measured **1.460× warm and 1.623× cold**
relative to Zig Guillotine, with **428/428 exact results**. The combined
score was **1.515×**. In this section speed is Zig time divided by C time,
so higher is faster. Cloudflare job `1cc7f0a00adf9357ff79a4fe` ran both
engines in the same four-vCPU container.

| Mode | Fleet board C before | Tiered score | Micro | Combo | Realistic | Flat mean | C wins |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Warm | 1.167× | 1.460× | 1.530× | 1.614× | 1.278× | 1.439× | 144/214 |
| Cold | 1.296× | 1.623× | 1.625× | 1.847× | 1.450× | 1.638× | 143/214 |

The historical C++23 scores were 1.584× warm and 1.369× cold. The board
figures come from separate jobs. This run compared C and Zig directly.
The fleet runner uses clipped ratios and a geometric mean weighted 35%
micro, 30% combo and 35% realistic. Its overall score weights warm at 65%
and cold at 35%.

Three more full rounds in job `0991d7011f61e4f6cae7c22b` returned warm/cold
scores of 1.503×/1.556×, 1.446×/1.583× and 1.426×/1.707×. All six mode runs
matched Zig on every workload. Every round cleared 1.4× in both modes.

### Verification

| Check | Result | Cloudflare job |
| --- | --- | --- |
| Adaptive release, units and EEST v21.0.3 | 66,652 passed, 0 failed | `c2c0a71b1ff86ad942b7f239` |
| Forced Tier 1 UBSan, units and EEST | 66,652 passed, 0 failed | `f4887f22959f1dbd4967daec` |
| Forced Tier 0 UBSan, units and EEST | 66,652 passed, 0 failed | `7a836e587836a3cd708d75ee` |
| Canonical CLI checks and 45-workload Zig parity | Passed, 90/90 exact | `1cc7f0a00adf9357ff79a4fe` |
| Cold and warm profile JSON across the fleet | 428/428 parsed, tier totals matched | `4aa03b405fbc4821d7074c6e` |

Both forced builds used `-fsanitize=undefined -fno-sanitize-recover=all`.
Unit tests compare 50,000 deterministic cases against GMP for multiplication,
division, remainder, ADDMOD and MULMOD. An additional product in each case
exercises the four-limb reduction path across all 64 normalization shifts.
Storage checks cover memo eviction, account separation, growth and rollback.

`tests/trace.py` parses file and stdout output, checks stack order, gas,
depth, memory, precompiles and fusion counts, and compares logical steps
with profile totals even on stack underflow. The timed pass uses the ordinary
VM. The instrumented pass counts one dispatch per Tier 0 opcode or Tier 1
schedule item, including block headers and links. Promotions count entries
into compiled execution. Compilation time covers region generation during
the measured replay. A separate Tier 0 pass supplies opcode and trigram
counts. Rankings show up to 20 entries. [Tracing examples](README.md#tracing)

### 45-workload results

The median of the 45 Zig/C ratios was **1.080× warm** (29 wins) and
**1.144× cold** (27 wins), using three warmups and 15 samples per mode.
Selected medians in nanoseconds follow. The two math contracts and warm
hash loop still took longer in C than in Zig in this job.

| Workload | Warm Zig | Warm C | Cold Zig | Cold C |
| --- | ---: | ---: | ---: | ---: |
| curve_tricrypto2 | 23,080 | 36,920 | 84,190 | 91,350 |
| uniswap_v3_pool | 8,220 | 12,080 | 18,720 | 24,810 |
| hash_10k | 3,551,313 | 3,882,143 | 4,605,464 | 4,267,214 |
| loop_storage | 29,730 | 24,220 | 57,870 | 25,709 |
| loop_transient_storage | 91,020 | 42,100 | 100,870 | 38,840 |
| onchain_lm_v2 | 185,914,329 | 181,127,724 | 208,811,318 | 179,045,413 |

### What the profiles showed

Job `7359bb6f2d2ef0c6547104e9` profiled the warm workloads separately.
`onchain_lm_v2` executed 133,832,441 logical opcodes in 74,975,355
dispatches. The indexed load fusion ran 6,640,047 times and the paired DUP
with LT and static JUMPI ran 3,529,278 times. The raw stream contained
3,208,800 MLOAD/PUSH1/SAR sequences, many overlapping indexed loads.

`curve_tricrypto2` executed 311 DIV instructions and `uniswap_v3_pool`
executed 75. Neither placed MULMOD in its 20 most common opcodes. These
counts do not establish how much time each opcode took. The earlier guess
that GMP explained both gaps remains unproven.

### Reproduction

```sh
NEED_BENCH=1 NEED_HILLCLIMB=1 ./scripts/cf_run.sh '
  cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
  ninja -C build
  ./build/guillotine_c_tests
  python3 tests/trace.py
  SAMPLES=15 WARMUP=3 python3 scripts/compare.py
  cp build/guillotine-c-bench /tmp/bins/
  cd /tmp/hillclimb
  python3 -u runner/hillclimb.py --engines guillotine,guillotine-c --tier full --modes warm,cold
'
```

---

## Historical report before the cross-language sprint

The remaining sections preserve the earlier comparison against C `271aba8`.
The historical timing tables use **C time divided by Zig time**.

### Correctness

Cloudflare Containers, four vCPUs, AMD EPYC, Clang 19.1.7, Linux x86-64.
Release builds use `-O3 -march=native -flto=thin` and LLD 19.

| Check | Result | Cloudflare job |
| --- | --- | --- |
| Adaptive release, unit tests and EEST v21.0.3 | 66,652 passed, 0 failed | `54d0cc4d78bcda4dbd58b8d8` |
| Forced Tier 1, UBSan, unit tests and EEST v21.0.3 | 66,652 passed, 0 failed | `35eaadfd5e05afb212aca0b1` |
| Forced Tier 0, UBSan, unit tests and EEST v21.0.3 | 66,652 passed, 0 failed | `20a49d350fee49f4590e2475` |
| Zig Guillotine `cbf0abf`, cold and warm | 90 comparisons, 0 mismatches | `a7a687535f9589ed07231d13` |
| Baseline C `271aba8`, cold and warm | 90 comparisons, 0 mismatches | `a7a687535f9589ed07231d13` |

The EEST denominator counts individual Frontier–Osaka post-state cases.
The adaptive build picks a tier per region by heat. `-DFORCE_TIER1=ON` gives
code up to 49,152 bytes a schedule on its first call and compiles each region
on its first visit. Larger inputs run in Tier 0. `-DFORCE_TIER0=ON` never
leaves the instruction-at-a-time tier.
Both forced builds add
`-DCMAKE_C_FLAGS="-fsanitize=undefined -fno-sanitize-recover=all"`.
Unit checks include 50,000 deterministic division and remainder comparisons
against GMP, a Tier 0 to Tier 1 switch in the middle of a loop with exact gas,
and jump targets inside PUSH data in both tiers.

### Result

Median of the 45 per-workload time ratios, C time divided by Zig time. Below
1.00 means C is faster.

```
C time / Zig time, median of 45 workloads (1.00 = parity)

warm  baseline 271aba8  1.76x  ##################
warm  this revision     1.00x  ##########
cold  baseline 271aba8  2.53x  #########################
cold  this revision     0.90x  #########
```

| Mode | Baseline C / Zig | New C / Zig | Median speedup over baseline | Workloads faster than Zig | Within 10% of Zig or faster | Faster than baseline |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Warm | 1.76× | 1.00× | 1.84× | 23 of 45 (was 8) | 33 of 45 | 44 of 45 |
| Cold | 2.53× | 0.90× | 3.12× | 29 of 45 (was 6) | 32 of 45 | 43 of 45 |

All three binaries ran in one container, job `a7a687535f9589ed07231d13`. An
earlier job (`9b7bfbc5d4968d52506eb96e`) measured the baseline alone at 2.22×
warm and 2.73× cold, and the original report measured 2.30× and 3.38×. The
baseline allocates and frees its arena inside the timed region, so its ratio
moves with the host's page-fault cost. Compare columns within one job only.

### Method

The job ran
`BASELINE=/tmp/base/guillotine-c-bench SAMPLES=15 WARMUP=3 python3 scripts/compare.py`
with `NEED_BENCH=1`. For each workload the script ran Zig, then the baseline C
binary built from `271aba8`, then this revision. It compares the name, status,
mode, success flag, gas and output hex exactly across all three. Timing is
descriptive and has no pass threshold.

Each C sample starts with freshly populated accounts and storage. The C timer
covers execution and refund and floor accounting. JSON parsing, world setup,
intrinsic gas preparation and teardown are outside it. The runners have
independent timing boundaries. CPU placement and contention can affect these
short samples, particularly the sub-microsecond cases.

Three things about the C runner changed with this revision. Each is stated
here because it affects what the numbers mean.

- **Cold** runs start with no schedule and no heat for any contract. Memory
  is not cold: arena chunks and the EVM stack region stay mapped in the process
  between samples, as Zig's allocator keeps its pages.
- **Warm** runs keep schedules for initial account code across samples.
  After the reference run the runner repeats the transaction three times
  untimed. Initcode and contracts created during the transaction start fresh
  each sample. Their Tier 0 work and any compilation count towards the timing.
- **Code hashes** are computed during world setup, outside the timer. A state
  database stores each account's code hash, so `EXTCODEHASH` is a lookup.

### What changed

| Change | Where | Workloads it moved most |
| --- | --- | --- |
| Handlers are `preserve_none` functions chained with `musttail`; context, item pointer, stack pointer, gas and the four limbs of the top stack word travel in registers | `vm.c` | factorial, fibonacci, loop_arithmetic, snailtracer, onchain_lm_v2 |
| 8-byte dispatch items; one `BEGIN` item per block checks stack depth and charges static gas; blocks end only at `GAS`, `SSTORE`, calls, creates and control flow | `vm.c` `region` | every Tier 1 workload |
| Schedules compile one region at a time on the third visit; cold targets stay in Tier 0; frames switch tiers at jumps | `vm.c` `visit`, `region` | all cold Solidity workloads |
| Tier 0 proves jump targets locally with a 32-byte AVX2 backstep in place of a scan from offset zero | `vm.c` `jumpdest` | cold_large_contract, fiat_token, univ2_router cold |
| Arena chunks pooled per thread by size class | `core.c` `alloc`, `clear` | every workload under 10 µs, succinct_staking cold |
| One contiguous EVM stack region per thread; a child frame starts above its parent's stack pointer | `vm.c` `stack_region` | deep_call_revert |
| `PUSH+SWAP1+OP`, `PUSH+MLOAD` and `PUSH+MSTORE` fusions | `vm.c` `region` | loop_arithmetic, loop_memory |
| One `divq` per limb for single-limb divisors, inlined; `divq` in Knuth D | `evm.h` `divide`, `core.c` | loop_arithmetic, curve_*, onchain_lm_v2 |
| Keccak-f[1600] unrolled over 25 scalars | `core.c` `permute` | hash_10k, loop_keccak_unique |
| Journal append inlined; journal starts at 256 entries | `evm.h` `save` | loop_storage, loop_transient_storage |
| Logs RLP-encoded straight into the log buffer | `vm.c` `emit_log` | erc20_transfer |
| P256VERIFY skips the redundant order multiplication and reuses its key; BN254 checks the G2 subgroup once and shares one Miller loop | `pre.c` | precompile_p256verify, precompile_bn254_pairing |

[PERF_REVIEW.md](PERF_REVIEW.md) holds the diagnosis behind each row.

### Where C is still behind

Workloads at 1.15× Zig's warm time or worse in the final job. No profiler runs
in the container (`perf` is unavailable), so the last column separates what
the code shows from what is a guess.

| Workload | Warm C / Zig | What is known |
| --- | ---: | --- |
| curve_tricrypto2 | 1.73× | Not profiled. Guess: wide `MULMOD` and `DIV`, which go through GMP in `modular_wide` and Knuth D in `divide_wide`. |
| uniswap_v3_pool | 1.58× | Not profiled. Same guess: 512-bit `mulDiv` math. |
| precompile_bn254_pairing | 1.50× | Library time in mcl. This revision already removed a duplicate G2 subgroup check. |
| precompile_p256verify | 1.41× | Library time in OpenSSL `ECDSA_do_verify`. This revision already removed the order multiplication. |
| universal_router | 1.39× | Not profiled. |
| precompile_kzg | 1.35× | Library time in c-kzg `verify_kzg_proof`. |
| precompile_ecrecover | 1.31× | Library time in libsecp256k1 recovery. |
| precompile_bls12_381 | 1.30× | Library time in blst on a 4 µs workload. |
| hash_10k | 1.29× | 10,000 `KECCAK256` calls; the scalar permutation in `core.c` is the remaining cost. |
| univ2_router | 1.17× | Not profiled. 1.6 µs workload, within run-to-run noise. |
| entry_point_v0_7 | 1.16× | Not profiled. |

### Measurements

Medians in nanoseconds from job `a7a687535f9589ed07231d13`. "Old" is baseline C
`271aba8`, "New" is this revision. Gas is identical across all three binaries
and both modes.

| Workload | Gas | Warm old | Warm new | Warm Zig | New / Zig | Cold old | Cold new | Cold Zig | New / Zig |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| aggregation_router_v6 | 321,324 | 240,641 | 130,471 | 126,320 | 1.03× | 1,517,682 | 281,190 | 283,241 | 0.99× |
| airdrop | 23,435 | 370 | 250 | 570 | 0.44× | 1,430 | 1,070 | 1,720 | 0.62× |
| balancer_vault | 77,348 | 64,940 | 29,350 | 32,590 | 0.90× | 403,751 | 90,700 | 89,890 | 1.01× |
| bswap64 | 21,986 | 3,700 | 660 | 1,280 | 0.52× | 4,300 | 930 | 1,970 | 0.47× |
| bswap64_opt | 21,836 | 1,460 | 410 | 1,240 | 0.33× | 2,140 | 820 | 1,149 | 0.71× |
| burntpix | 92,399,448 | 77,493,755 | 26,458,493 | 29,237,377 | 0.90× | 103,894,767 | 25,636,722 | 31,335,671 | 0.82× |
| cold_large_contract | 21,036 | 210 | 150 | 650 | 0.23× | 6,690 | 370 | 540 | 0.69× |
| counter | 43,363 | 290 | 190 | 720 | 0.26× | 1,100 | 560 | 1,500 | 0.37× |
| curve_3pool | 55,057 | 29,910 | 12,080 | 12,790 | 0.94× | 51,590 | 34,280 | 24,650 | 1.39× |
| curve_stableswap | 157,780 | 93,611 | 36,330 | 33,311 | 1.09× | 150,421 | 50,240 | 52,910 | 0.95× |
| curve_tricrypto2 | 100,307 | 88,330 | 38,750 | 22,450 | 1.73× | 276,650 | 75,820 | 68,880 | 1.10× |
| deep_call_revert | 745,513 | 173,950 | 5,740 | 16,690 | 0.34× | 176,650 | 8,249 | 106,561 | 0.08× |
| entry_point_v0_7 | 251,245 | 253,861 | 173,941 | 149,470 | 1.16× | 869,692 | 261,451 | 256,050 | 1.02× |
| erc20_transfer | 13,529,850 | 8,863,524 | 6,505,221 | 5,960,690 | 1.09× | 12,928,410 | 5,694,100 | 6,515,400 | 0.87× |
| factorial | 87,203 | 44,050 | 17,070 | 16,840 | 1.01× | 69,970 | 13,350 | 19,340 | 0.69× |
| fiat_token | 23,445 | 410 | 270 | 580 | 0.47× | 8,720 | 420 | 870 | 0.48× |
| fibonacci | 84,203 | 48,740 | 16,900 | 19,940 | 0.85× | 69,030 | 22,480 | 14,380 | 1.56× |
| hash_10k | 2,572,907 | 5,460,108 | 4,014,807 | 3,107,235 | 1.29× | 6,061,910 | 3,521,245 | 3,536,446 | 1.00× |
| loop_arithmetic | 154,141 | 212,630 | 57,320 | 52,630 | 1.09× | 257,370 | 53,730 | 67,230 | 0.80× |
| loop_create2_deploy | 1,103,743 | 51,141 | 35,390 | 81,130 | 0.44× | 43,151 | 28,330 | 63,500 | 0.45× |
| loop_keccak_unique | 199,200 | 887,582 | 670,821 | 694,361 | 0.97× | 888,652 | 635,101 | 638,741 | 0.99× |
| loop_memory | 143,910 | 165,690 | 37,080 | 62,660 | 0.59× | 181,781 | 50,310 | 42,670 | 1.18× |
| loop_staticcall | 68,576 | 67,360 | 35,290 | 32,800 | 1.08× | 50,400 | 31,500 | 34,730 | 0.91× |
| loop_storage | 427,409 | 88,810 | 29,230 | 25,510 | 1.15× | 152,720 | 35,190 | 51,230 | 0.69× |
| loop_transient_storage | 540,116 | 230,780 | 93,051 | 92,810 | 1.00× | 216,431 | 91,950 | 92,050 | 1.00× |
| onchain_lm_v2 | 456,640,284 | 578,752,733 | 179,748,370 | 185,964,840 | 0.97× | 775,886,981 | 172,365,408 | 191,003,068 | 0.90× |
| precompile_bls12_381 | 29,320 | 5,861 | 4,320 | 3,329 | 1.30× | 4,300 | 4,310 | 3,500 | 1.23× |
| precompile_bn254_pairing | 140,120 | 1,391,342 | 816,961 | 543,851 | 1.50× | 1,193,612 | 829,831 | 581,671 | 1.43× |
| precompile_ecrecover | 25,676 | 39,370 | 36,940 | 28,170 | 1.31× | 42,030 | 40,390 | 31,150 | 1.30× |
| precompile_kzg | 73,988 | 1,340,782 | 1,265,382 | 938,871 | 1.35× | 1,388,722 | 1,319,972 | 959,782 | 1.38× |
| precompile_modexp | 3,699,628 | 1,383,502 | 1,359,072 | 1,321,992 | 1.03× | 1,365,112 | 1,587,973 | 1,365,642 | 1.16× |
| precompile_p256verify | 30,460 | 127,080 | 70,640 | 50,180 | 1.41× | 129,220 | 60,860 | 50,980 | 1.19× |
| precompile_sha256 | 61,900 | 1,120 | 1,010 | 1,080 | 0.94× | 1,160 | 1,030 | 1,180 | 0.87× |
| push0_proxy | 23,652 | 210 | 160 | 480 | 0.33× | 620 | 211 | 630 | 0.33× |
| seaport | 24,051 | 900 | 970 | 910 | 1.07× | 3,250 | 1,751 | 2,290 | 0.76× |
| snailtracer | 205,087,902 | 93,691,621 | 35,027,826 | 35,078,776 | 1.00× | 133,745,275 | 33,010,783 | 43,801,811 | 0.75× |
| succinct_staking | 49,735 | 9,790 | 6,360 | 6,400 | 0.99× | 166,480 | 11,420 | 17,590 | 0.65× |
| uniswap_v2_pair | 23,568 | 740 | 590 | 700 | 0.84× | 4,690 | 900 | 1,710 | 0.53× |
| uniswap_v3_pool | 79,765 | 22,060 | 11,930 | 7,550 | 1.58× | 74,780 | 18,290 | 15,120 | 1.21× |
| uniswap_v4_pool_manager | 100,521 | 8,460 | 7,320 | 7,200 | 1.02× | 58,960 | 9,710 | 7,310 | 1.33× |
| univ2_router | 22,601 | 1,820 | 1,570 | 1,340 | 1.17× | 26,320 | 1,990 | 1,569 | 1.27× |
| universal_router | 116,932 | 86,590 | 44,410 | 32,030 | 1.39× | 509,980 | 50,550 | 71,070 | 0.71× |
| usdc_proxy | 25,644 | 1,020 | 290 | 960 | 0.30× | 2,310 | 740 | 1,190 | 0.62× |
| usdt | 41,285 | 5,910 | 2,430 | 3,060 | 0.79× | 19,340 | 4,190 | 3,870 | 1.08× |
| weth | 51,318 | 2,760 | 1,410 | 2,850 | 0.49× | 7,960 | 3,780 | 4,250 | 0.89× |
