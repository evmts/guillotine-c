#!/usr/bin/env bash
# Run with bash tests/verify.sh inside scripts/cf_run.sh.
set -euo pipefail
for mode in adaptive tier0 tier1; do
  tier0=OFF
  tier1=OFF
  case "$mode" in
    adaptive) export BUILD_DIR=build ;;
    tier0) export BUILD_DIR=tier0; tier0=ON ;;
    tier1) export BUILD_DIR=tier1; tier1=ON ;;
  esac
  cmake -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DFORCE_TIER0="$tier0" -DFORCE_TIER1="$tier1"
  ninja -C "$BUILD_DIR"
  "./$BUILD_DIR/guillotine_c_tests"
  "./$BUILD_DIR/thread_tests"
  python3 tests/eest.py
  python3 tests/trace.py
done
if cmake -B both -G Ninja -DFORCE_TIER0=ON -DFORCE_TIER1=ON > /tmp/both.log 2>&1; then
  echo "contradictory tier flags were accepted" >&2
  exit 1
fi
grep -F 'mutually exclusive' /tmp/both.log
cmake -S tests/consumer -B consumer -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C consumer
./consumer/consumer
python3 tests/build_cache.py
node tests/r2_put.mjs
