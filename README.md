# Guillotine C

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
Builds, fixtures, executable files and benchmark workloads stay in Cloudflare.

```sh
SAVE_BUILD_CACHE=1 ./scripts/cf_run.sh '
  cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
  ninja -C build
  ./build/guillotine_c_tests
'

NEED_EEST=1 USE_BUILD_CACHE=1 ./scripts/cf_run.sh '
  ./build/guillotine-c-eest --dir "$EEST_DIR" --threads 4
'

NEED_BENCH=1 USE_BUILD_CACHE=1 ./scripts/cf_run.sh '
  SAMPLES=9 WARMUP=2 python3 scripts/compare.py
'
```

Rebuild the cache after source changes. For a focused state-test run, append
`--filter <substring>` to the EEST command. The runner selects cases by the
post-state fork, including cases in transition directories. Amsterdam is beyond
the target range. Each worker validates the transaction signature, applies the
fork rules, and compares the exception, state root and log hash. Any mismatch,
file parse error or empty selection fails the run.

To exercise the analyzer on first use, configure a separate build.

```sh
NEED_EEST=1 ./scripts/cf_run.sh '
  cmake -B scheduled -G Ninja -DCMAKE_BUILD_TYPE=Release -DFORCE_TIER1=ON
  ninja -C scheduled
  ./scheduled/guillotine_c_tests
  ./scheduled/guillotine-c-eest --dir "$EEST_DIR" --threads 4
'
```

## Interpreter

- **Tier 0** executes raw bytes. A taken jump lazily allocates a bitmap and
  advances a scan cursor through the requested destination, skipping PUSH data.
- **Tier 1** promotes repeatedly called code. One bytecode pass builds a flat
  schedule with 16-byte slots, inline literals and a PC map. A fixup pass over
  the schedule resolves forward jumps. Static runs batch gas and stack bounds.
  GAS, dynamic charges and control flow delimit runs. Fusion covers immediate
  arithmetic and shifts, address masks, conditional branches, static jumps,
  DUP and SWAP combinations, DUP2 with MSTORE and consecutive POPs.
- **Arithmetic** uses Clang's 256-bit integer type with a four-limb little-endian
  view, computed-goto arithmetic dispatch, narrow fast paths, normalized long
  division and GMP limb operations for full-width modular intermediates.
- **State** uses a transaction arena, reusable aligned stack and memory slabs,
  Robin Hood storage tables, inline warmth flags and an indexed undo journal.
  Nested calls checkpoint state, refunds and the log buffer.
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
worlds can run concurrently.

This project targets the supplied little-endian Linux environment. It uses
Clang C extensions and depends on the packaged crypto ABIs. The c-kzg bundle
omits transitive setup headers, so [src/pre.c](src/pre.c) declares the two
library entry points and reserves aligned opaque storage for settings. Verify
that interface when replacing the dependency bundle. The state-test adapter
expects the EEST JSON schema. A passing fixture suite does not establish safety
for arbitrary untrusted inputs or replace an independent audit.

[MIT license](LICENSE)
