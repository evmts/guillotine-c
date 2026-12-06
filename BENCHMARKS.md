# Verification and benchmarks

## Correctness

Cloudflare Containers, four vCPUs, Clang 19.1.7, Linux x86-64. Release builds
use `-O3 -march=native -flto=thin` and LLD 19.

| Check | Result | Cloudflare job |
| --- | --- | --- |
| Adaptive release, unit tests and EEST v21.0.3 | 66,652 passed, 0 failed | `d3de82bf234d7f0051a49972` |
| Forced Tier 1, UBSan, unit tests and EEST v21.0.3 | 66,652 passed, 0 failed | `8038c22e1d1155e3dea8c405` |
| Zig Guillotine `cbf0abf`, cold and warm | 90 comparisons, 0 mismatches | `d3de82bf234d7f0051a49972` |

The EEST denominator counts individual Frontier–Osaka post-state cases.
The forced build uses `-DFORCE_TIER1=ON` and
`-DCMAKE_C_FLAGS="-fsanitize=undefined -fno-sanitize-recover=all"`.
Unit checks include 50,000 deterministic division and remainder comparisons
against GMP.

## Changes relative to the first parity build

Cloudflare job `9046e5bbbb239d018ed008fb` built both C revisions in the same
container. Each row uses two warmups and nine timed warm samples per revision,
with the earlier binary first. Both returned identical gas and output on each
workload. The ratio divides the earlier median by the optimized median.

| Workload | `8a5e2e96` ns | Optimized ns | Speedup |
| --- | ---: | ---: | ---: |
| erc20_transfer | 807,411,685 | 7,394,144 | 109.20× |
| loop_arithmetic | 215,143 | 180,972 | 1.19× |
| loop_memory | 146,871 | 106,149 | 1.38× |
| hash_10k | 4,800,503 | 4,621,915 | 1.04× |
| deep_call_revert | 195,113 | 138,197 | 1.41× |

The largest improvement came on the log-heavy ERC-20 workload. Appending to a
geometrically growing buffer avoids copying all earlier log entries on every
LOG. Reverting a frame restores the saved length. Other changes include
reusable frame slabs, Robin Hood storage probing, a contiguous undo journal,
16-byte dispatch items, fused branches and four-limb long division. This
comparison measures those changes together. The five workloads are a targeted
sample and do not estimate the speedup across the full suite.

## Cross-engine measurements

The release job ran `SAMPLES=9 WARMUP=2 python3 scripts/compare.py` with
`NEED_BENCH=1`. For each workload, the script ran Zig first and then C.
It compares the name, status, mode, success flag, gas and output hex exactly.
Timing is descriptive and has no pass threshold.

Each C sample starts with freshly populated accounts and storage. Cold runs
start without a dispatch schedule. Warm runs retain analyzed code across
samples. The C timer covers execution and refund and floor accounting. JSON
parsing, world setup, intrinsic gas preparation and teardown are outside it.
The runners have independent timing boundaries. CPU placement and contention
can affect these short samples, particularly the sub-microsecond cases.

The median of the 45 per-workload C/Zig time ratios was **2.30× warm** and
**3.38× cold**. Zig was faster overall. C had a lower median on
4 warm and 2 cold workloads. Each table entry is a median in nanoseconds.
Gas is identical across both modes and engines.

| Workload | Gas | Warm C | Warm Zig | Cold C | Cold Zig |
| --- | ---: | ---: | ---: | ---: | ---: |
| aggregation_router_v6 | 321,324 | 1,083,630 | 276,320 | 3,557,602 | 584,671 |
| airdrop | 23,435 | 620 | 940 | 4,670 | 1,570 |
| balancer_vault | 77,348 | 109,460 | 56,870 | 957,851 | 149,430 |
| bswap64 | 21,986 | 7,740 | 1,260 | 9,650 | 1,820 |
| bswap64_opt | 21,836 | 6,410 | 2,540 | 7,290 | 2,970 |
| burntpix | 92,399,448 | 130,806,753 | 69,962,513 | 207,382,179 | 61,385,429 |
| cold_large_contract | 21,036 | 4,670 | 660 | 14,540 | 1,270 |
| counter | 43,363 | 4,550 | 1,110 | 5,220 | 2,650 |
| curve_3pool | 55,057 | 41,760 | 17,000 | 108,370 | 31,010 |
| curve_stableswap | 157,780 | 183,830 | 75,270 | 263,890 | 110,600 |
| curve_tricrypto2 | 100,307 | 201,620 | 50,141 | 631,741 | 178,120 |
| deep_call_revert | 745,513 | 274,130 | 33,390 | 294,540 | 265,940 |
| entry_point_v0_7 | 251,245 | 436,330 | 300,790 | 1,937,221 | 430,021 |
| erc20_transfer | 13,529,850 | 16,348,768 | 11,160,085 | 27,956,223 | 13,812,587 |
| factorial | 87,203 | 122,890 | 20,420 | 200,200 | 30,570 |
| fiat_token | 23,445 | 4,690 | 1,400 | 16,880 | 1,370 |
| fibonacci | 84,203 | 76,120 | 30,390 | 187,030 | 29,520 |
| hash_10k | 2,572,907 | 9,093,355 | 5,258,842 | 11,409,255 | 6,655,593 |
| loop_arithmetic | 154,141 | 383,990 | 103,300 | 467,550 | 106,140 |
| loop_create2_deploy | 1,103,743 | 89,750 | 141,230 | 70,510 | 187,680 |
| loop_keccak_unique | 199,200 | 1,472,300 | 1,472,390 | 1,602,141 | 1,156,851 |
| loop_memory | 143,910 | 279,330 | 88,990 | 294,510 | 95,950 |
| loop_staticcall | 68,576 | 113,920 | 54,590 | 129,950 | 56,640 |
| loop_storage | 427,409 | 187,280 | 58,210 | 223,720 | 88,940 |
| loop_transient_storage | 540,116 | 482,331 | 123,690 | 496,030 | 128,740 |
| onchain_lm_v2 | 456,640,284 | 990,519,983 | 279,433,714 | 1,604,437,415 | 292,910,010 |
| precompile_bls12_381 | 29,320 | 8,390 | 6,850 | 7,610 | 6,570 |
| precompile_bn254_pairing | 140,120 | 1,770,811 | 1,303,631 | 2,969,702 | 1,450,371 |
| precompile_ecrecover | 25,676 | 63,080 | 49,260 | 82,340 | 50,500 |
| precompile_kzg | 73,988 | 2,020,861 | 1,940,051 | 2,209,821 | 2,338,281 |
| precompile_modexp | 3,699,628 | 1,997,671 | 1,909,101 | 2,157,721 | 2,109,971 |
| precompile_p256verify | 30,460 | 191,690 | 71,890 | 222,400 | 87,220 |
| precompile_sha256 | 61,900 | 2,380 | 1,880 | 2,300 | 1,930 |
| push0_proxy | 23,652 | 4,600 | 1,360 | 6,620 | 1,650 |
| seaport | 24,051 | 6,240 | 2,390 | 11,240 | 3,470 |
| snailtracer | 205,087,902 | 158,107,796 | 71,154,444 | 264,424,526 | 85,450,491 |
| succinct_staking | 49,735 | 22,940 | 14,110 | 526,700 | 43,820 |
| uniswap_v2_pair | 23,568 | 2,640 | 1,510 | 13,330 | 3,040 |
| uniswap_v3_pool | 79,765 | 44,910 | 19,530 | 127,260 | 35,420 |
| uniswap_v4_pool_manager | 100,521 | 24,340 | 32,550 | 103,500 | 13,850 |
| univ2_router | 22,601 | 11,570 | 2,080 | 45,130 | 2,390 |
| universal_router | 116,932 | 184,200 | 134,080 | 1,248,871 | 163,960 |
| usdc_proxy | 25,644 | 8,620 | 1,750 | 19,090 | 3,290 |
| usdt | 41,285 | 6,490 | 4,420 | 29,370 | 11,090 |
| weth | 51,318 | 5,480 | 2,990 | 17,190 | 3,520 |
