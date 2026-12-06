# guillotine-c — Open-Source Pure C Guillotine EVM Interpreter

## Mission
Build a complete, production-grade, ultra-fast open-source **pure C (C23/C11)** implementation of the **Guillotine EVM interpreter** (`evmts/guillotine-c`):
1. Pass **100% of Ethereum Execution Spec Tests (EEST `tests@v21.0.3`, 66,652 state-test cases across Frontier through Osaka)** on Cloudflare Containers.
2. Implement Guillotine's signature high-performance architecture idiomatically in pure C:
   - **Adaptive Two-Tier Interpreter**:
     - **Tier 0 (Cold Baseline)**: Raw bytecode execution with lazy JUMPDEST bitmap scanning (`scan_through` on first `JUMP`/`JUMPI`, zero full-contract analysis on 1-shot contracts).
     - **Tier 1 (Fused Dispatch Schedule)**: Single-pass bytecode analyzer producing a compact flat `DispatchItem` array (union of handler fn ptr / inline immediate / block header) with **basic-block static gas metering**, **basic-block stack min/max pre-validation**, **static jump resolution**, and **superinstruction / opcode fusion** (`PUSH+ADD/SUB/MUL/DIV/AND/OR/XOR/SHL/SHR`, `ISZERO+PUSH+JUMPI`, `EQ/LT/GT+PUSH+JUMPI`, `PUSH+JUMPI`, `PUSH+JUMP`, `AND_MASK160`, `DUP2+MSTORE`, `SWAP+OP`, `DUP+OP`, multi-`POP`).
   - **Pure C Low-Level Performance**:
     - Clang `__attribute__((musttail))` register-passing tail-call handlers (caching TOS in 4 `uint64_t` registers) or computed-goto threaded dispatch; `-O3 -march=native -flto=thin`.
     - Custom 4-limb little-endian `uint256_t` (`struct { uint64_t limbs[4]; }`) with `unsigned __int128`, narrow 64-bit fast paths, Knuth Algorithm D division, branchless `SDIV`/`SMOD`/`SIGNEXTEND`/`SAR`/`CLZ`, exact 257-bit `ADDMOD` & 512-bit `MULMOD`.
     - Flat cache-aligned arenas/slabs for frames, stack (`alignas(64)`), memory, open-addressed Robin-Hood/Swiss hash tables for `SlotStore`, flat `UndoLog`, and inline EIP-2929 `AccessList`.
   - **Complete Consensus Coverage (Frontier → Osaka)**:
     - Every opcode including `PUSH0`, `TLOAD`/`TSTORE`, `MCOPY`, `BLOBHASH`/`BLOBBASEFEE`, `CLZ` (Osaka), EIP-6780 `SELFDESTRUCT`, EIP-7702 delegation, EIP-7623 calldata floor, EIP-7825 tx gas cap (`16,777,216`).
     - Every precompile (`0x01`–`0x0a`, BLS12-381 `0x0b`–`0x11`, `0x100` `P256VERIFY`) linked against the prebuilt `/opt/evm-deps` C static libraries + OpenSSL (`libcrypto`) + GMP (`libgmp`)!
3. Optimize relentlessly using pure C best practices, bytecode analysis, superinstruction fusion, profiling, and cross-EVM benchmarking against Zig Guillotine (`guillotine-compare`).

## HARD RULE: Cloudflare Only — ZERO Local Builds or EEST Downloads!
- **NEVER** compile locally or download EEST fixtures onto this Mac. Keep this local workspace source-only (<5 MB).
- **ALWAYS** run builds, unit tests, EEST runs, and benchmarks inside Cloudflare Containers via `./scripts/cf_run.sh`:
  - Build & unit test: `./scripts/cf_run.sh "cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && ninja -C build && ./build/guillotine_c_tests"`
  - Run EEST (`66,652` cases at `$EEST_DIR`): `NEED_EEST=1 ./scripts/cf_run.sh "./build/guillotine-c-eest --dir \$EEST_DIR --threads 4"` (use `USE_BUILD_CACHE=1 SAVE_BUILD_CACHE=1` for fast incremental builds!)
  - Run 45-workload cross-EVM benchmark vs Zig Guillotine: `NEED_BENCH=1 USE_BUILD_CACHE=1 ./scripts/cf_run.sh "..."`
- Available in `/opt/evm-deps` inside Cloudflare:
  - Headers (`/opt/evm-deps/include`): `secp256k1.h`, `secp256k1_recovery.h`, `blst.h`, `ckzg.h`, `yyjson.h`, `mcl/bn_c256.h`
  - Static libs (`/opt/evm-deps/lib`): `libckzg.a`, `libblst.a`, `libsecp256k1.a`, `libmcl.a`, `libyyjson.a` (+ system `-lgmp -lcrypto -lstdc++ -lpthread -lm`)
  - KZG trusted setup: `/opt/evm-deps/trusted_setup.txt`

## Reference EVM
You may inspect `/Users/williamcory/Guillotine` (read-only!) for exact Guillotine architecture, hardfork rules, gas tables, fusion passes, and EEST state-test runner logic.

## Required Binaries & Benchmark CLI Contract
1. `build/guillotine_c_tests`: Unit + opcode + MPT/RLP + precompile tests.
2. `build/guillotine-c-eest`: Parallel pthread EEST state-test runner (`--dir <path>`, `--filter <substr>`, `--threads N`). Verifies exact post-state MPT root, logs hash, and expected tx exceptions across ALL forks Frontier..Osaka. Prints `EEST SUMMARY: passed=X failed=Y total=Z`.
3. `build/guillotine-c-bench`: Cross-EVM benchmark CLI compatible with `guillotine-compare` & `evm-hillclimb`:
   - Flags: `--workload <path.json> --engine guillotine-c --mode cold|warm --warmup N --min-samples N --max-samples N --target-ms N`
   - Prints one JSON line to stdout: `{"status":"ok","engine":"guillotine-c","mode":"...","workload":"...","success":true,"gas_used":12345,"output_hex":"0x...","median_ns":...,"mean_ns":...,"p95_ns":...,"samples":...}`

## Version Control: `jj` Only & Push Early/Often
- Always use `jj` (NEVER raw `git`).
- Commit and push verified milestones directly to `main`:
  `jj describe -m "feat: ..." && jj bookmark set main -r @ && jj git push --bookmark main && jj new`
- Zero stubs, zero skipped tests, zero ignored errors.
