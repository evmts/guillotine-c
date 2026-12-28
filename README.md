# Guillotine C

> **Guillotine C passes 100% of the official Ethereum state tests** (66,652/66,652 EEST v21.0.3, Frontier–Osaka). Its primary purpose is to serve as a cross-language testbed for improving the [official Zig Guillotine EVM](https://github.com/evmts/guillotine). Everyone is welcome to fork it.

A two-tier Ethereum Virtual Machine interpreter written in C. The Cloudflare
test target covers Frontier through Osaka. The interpreter, transaction runner,
Keccak, RLP and Merkle Patricia trie are implemented here. Cryptographic
precompiles use the libraries supplied in the container.

## Verification

The v21.0.3 state suite passed **66,652 / 66,652** cases. The comparison
runner matched Zig Guillotine on **45 / 45 workloads in both modes**, including
exact gas, success and output bytes. [BENCHMARKS.md](BENCHMARKS.md) records the
timings, methodology and Cloudflare jobs.

All commands below run inside Cloudflare via the repository wrapper. The host
needs the configured cfbox client and access to the project's R2 bundles.
Using the build cache also requires Python 3 on the host to hash the sources.
Builds, fixtures, executable files and benchmark workloads stay in Cloudflare.

```sh
SAVE_BUILD_CACHE=1 ./scripts/cf_run.sh '
  ninja -C build
  ./build/guillotine_c_tests
  ./build/thread_tests
  python3 tests/eest.py
  python3 tests/trace.py
'

NEED_EEST=1 USE_BUILD_CACHE=1 ./scripts/cf_run.sh '
  ./build/guillotine-c-eest --dir "$EEST_DIR" --threads 4
'

NEED_BENCH=1 USE_BUILD_CACHE=1 ./scripts/cf_run.sh '
  SAMPLES=9 WARMUP=2 python3 scripts/compare.py
'
```

If the native or EEST archive is missing, the Cloudflare wrapper downloads
checksum-verified upstream sources or fixtures. Run the signed load and binary fusion checks
from the repository root.

```sh
./scripts/cf_run.sh 'apt-get install -y python3-z3 && /usr/bin/python3 tests/prove_load_sar.py && /usr/bin/python3 tests/prove_fusions.py && python3 tests/check_load_sar.py'
```

The solver checks the fused 64-bit shift count and result against a 256-bit
arithmetic shift. Expect two unsatisfiable counterexample queries and two
satisfiable controls. The binary fusion model compares a separate top-of-stack
register against sequential stack operations for an arbitrary binary function.
It checks all four operand arrangements and every live stack position under
valid height and index assumptions. Expect four unsatisfiable queries and
two satisfiable controls. These proofs cover the models. The mutation runner
rebuilds temporary source copies and requires the real interpreter tests to
reject three signed-load variants and four binary dispatch variants.

The regular unit suite
checks memory size, gas and all returned bytes against a bit-by-bit reference.
It checks all 19 binary opcodes with 64 inputs across PUSH, DUP, SWAP and
PUSH/SWAP forms, comparing each returned stack word and testing exact gas
and one gas short. It also executes each of the 256 opcode bytes on all 15 forks, checking for
success, revert, or exceptional halt against an independent activation list.

With either cache flag the wrapper configures a clean Ninja build first.
The cache key covers sources, tests, scripts and `BUILD_CMAKE_ARGS` (default
`-DCMAKE_BUILD_TYPE=Release`). Set the same options for saving and loading,
for example `BUILD_CMAKE_ARGS="-DCMAKE_BUILD_TYPE=Release -DFORCE_TIER0=ON"`.
Before running your command, a restore checks the build files, Ninja commands,
compiler target, packages and dependency contents against a manifest. Rebuild
with `SAVE_BUILD_CACHE=1` and no restore after a miss or mismatch. The old
shared archive is unused. Failed multipart uploads drain active requests and
leave incomplete parts to the storage service's cleanup policy.

For a focused state-test run, append
`--filter <substring>` to the EEST command. The runner selects cases by the
post-state fork, including cases in transition directories. Amsterdam is beyond
the target range. Each worker checks variant indexes and signed fields against
the selected JSON transaction, validates the signature, applies the fork rules,
and compares the exception, state root and log hash. Traversal errors, malformed
selected fixtures, mismatches and empty selections fail the run.

The default build picks a tier per code region by heat. The mutually exclusive
options `-DFORCE_TIER1=ON` and `-DFORCE_TIER0=ON` select first-use compilation
and raw execution respectively. Schedules support at most 49,152 bytes.
Larger code, including pre-Shanghai initcode, runs in Tier 0 and produces a
diagnostic in a forced Tier 1 build. Run all three configurations, the conflict
check, the parent CMake consumer and the cache and uploader regressions with
`./scripts/cf_run.sh 'bash tests/verify.sh'`.

```sh
NEED_EEST=1 ./scripts/cf_run.sh '
  cmake -B scheduled -G Ninja -DCMAKE_BUILD_TYPE=Release -DFORCE_TIER1=ON
  ninja -C scheduled
  ./scheduled/guillotine_c_tests
  ./scheduled/guillotine-c-eest --dir "$EEST_DIR" --threads 4
'
```

To time an earlier `guillotine-c-bench` binary in the same container, set
`BASELINE=<path>` for `scripts/compare.py`.

## Tracing

Use one trace flag per invocation. Pass a file path or `-` for stdout.
Both flags bypass benchmark sampling.

Workloads require a name, supported hardfork, accounts array and a transaction
object with caller, destination (`to`) and unsigned `gas_limit` up to
`INT64_MAX`. Quantities accept JSON integers and hexadecimal strings. Input
defaults to empty bytes. A limit below intrinsic gas or the Prague calldata
floor reports `success=false` without executing any opcodes. Warm sampling
reuses schedules for initial account code only. Each sample starts initcode
and dynamically deployed contracts cold.

```sh
NEED_BENCH=1 USE_BUILD_CACHE=1 ./scripts/cf_run.sh '
  ./build/guillotine-c-bench --workload /tmp/workloads/counter.json --trace -
  ./build/guillotine-c-bench --workload /tmp/workloads/factorial.json --mode warm --trace-profile -
  python3 tests/trace.py
'
```

`--trace` runs once in Tier 0. Each NDJSON line shows the frame before an
opcode, including static gas cost (zero for fully dynamic charges), memory
size, transaction refund and bottom-to-top stack. The last line summarizes
the transaction. Step numbers continue across child calls.

`--trace-profile` reports a single JSON object. A normal execution supplies
`wall_ns`. A separately compiled interpreter replays the same cold or warm
start to count dispatches, compilation, promotions, proofs, fusions and
precompiles. An unfused replay counts logical opcodes and transaction-wide
trigrams, including instructions hidden by a failing block guard. All three
executions must agree on status, gas and output. The normal interpreter
contains no tracing branches or counters.

## Interpreter

- **Handlers** are `preserve_none` functions chained with `musttail`. The
  frame context, item pointer, stack pointer, gas counter and the four limbs
  of the top stack word travel in registers. Both tiers run the same handlers.
- **Tier 0** decodes one instruction at a time and checks stack and gas from a
  per-fork table. It proves a jump target locally: a 0x5b byte starts an
  instruction when none of the 32 bytes before it is a PUSH that covers it.
- **Tier 1** runs a flat schedule of 8-byte items. Each block starts with an
  item that checks stack bounds and charges static gas once. Blocks end only
  at GAS, SSTORE, calls, creates and control flow. A schedule fills in one
  region at a time: the jump map counts visits per entry and compiles a region
  on its third visit. A frame moves between tiers at jumps. Fusion covers
  immediate arithmetic and shifts in both operand orders, address masks,
  conditional branches, static jumps, DUP and SWAP combinations,
  indexed loads, signed high-limb loads, constant division, countdown loops
  and consecutive POPs.
- **Arithmetic** uses Clang's 256-bit integer type with a four-limb
  little-endian view, single-limb fast paths, hardware 128-by-64 division,
  prepared reciprocals and normalized long division. Native C reduction
  handles the full 257-bit ADDMOD sum and 512-bit MULMOD product.
- **State** uses a transaction arena backed by a per-thread chunk pool, a
  contiguous EVM stack region per active execution, reusable memory buffers and
  open-addressed storage tables. A 64-entry memo points to stable slots
  containing original, current and transient values plus warmth. Nested
  calls checkpoint state, refunds and the log buffer.
- **Precompiles** cover 0x01–0x11 and 0x100 with fork-specific activation and gas.
  The build uses Clang 19, ThinLTO, native CPU tuning, OpenSSL, GMP, pthreads,
  yyjson, secp256k1, blst, c-kzg and mcl. The prebuilt mcl archive requires
  the 384/256 ABI and the C++ runtime. The interpreter uses the C API.

## Embedding and scope

See [src/evm.h](src/evm.h) for the frame and world interfaces. Initialize a
fresh world per transaction. Supply the block context and a historical block
hash callback, populate accounts and original storage, then call `invoke`.
The state-test adapter supplies EEST's synthetic block hashes. Returned byte
spans live until `clear(&world.arena)`. A world is single-threaded. Independent
worlds can run concurrently, including synchronous calls from a block hash
callback. Leave `Frame.stack` null for independent executions. Worker exit
releases pooled chunks, cached stack mappings and P-256 objects. Callers still
own their live arenas. A CMake parent can use `add_subdirectory` and link
against `evm` alone, as in [tests/consumer](tests/consumer).

This project targets the supplied little-endian Linux environment. It uses
Clang C extensions and depends on the packaged crypto ABIs. The c-kzg bundle
omits transitive setup headers, so [src/pre.c](src/pre.c) declares the two
library entry points and reserves aligned opaque storage for settings. Verify
that interface when replacing the dependency bundle. The state-test adapter
expects the EEST JSON schema. A passing fixture suite does not establish safety
for arbitrary untrusted inputs or replace an independent audit.

[MIT license](LICENSE)

## Checking documented behavior

The [unit suite](tests/test.c) checks opcode activation by fork and exercises the [fused instructions](tests/fusion.c). The [trace checks](tests/trace.py) compare execution traces and profiles. They also confirm that the benchmark loader rejects a caller, recipient, account, access-list or coinbase address wider than 160 bits and accepts zero-padded addresses. The [fixture admission checks](tests/eest.py) do not require the complete state-test corpus. Without a saved build cache, configure the build directory before invoking Ninja.

Run the selected checks in a Cloudflare Container from the repository root.

```sh
./scripts/cf_run.sh 'cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && ninja -C build && ./build/guillotine_c_tests && ./build/thread_tests && python3 tests/eest.py && python3 tests/trace.py'
```

Update this page in the same change as a [linked test](.smithers/doc-tests.json). The [Smithers check](https://github.com/smithersai/action/blob/201f5da6e2334d60b13ad220f33c391a5403cbab/docs/impact.md) on GitHub checks that dependency. Compilation and test execution stay in Cloudflare.
