#!/usr/bin/env bash
# Run any build/test/EEST/bench command for guillotine-c on Cloudflare Containers (cfbox).
# Zero local disk usage: all compilation, dependencies, EEST fixtures, and artifacts stay on Cloudflare/R2.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CFBOX="$HOME/.vibe-orch/bin/cfbox"

NEED_EEST="${NEED_EEST:-0}"
NEED_BENCH="${NEED_BENCH:-0}"
NEED_HILLCLIMB="${NEED_HILLCLIMB:-0}"
USE_BUILD_CACHE="${USE_BUILD_CACHE:-0}"
SAVE_BUILD_CACHE="${SAVE_BUILD_CACHE:-0}"
export BUILD_CMAKE_ARGS="${BUILD_CMAKE_ARGS:--DCMAKE_BUILD_TYPE=Release}"
CMD="${*:-bash -c 'echo Provide a command to run inside /work'}"

DEPS_URL=$("$CFBOX" sign --hours 24 cache/guillotine-cc-deps.tzst)
EEST_URL=$("$CFBOX" sign --hours 24 cache/guillotine-eest-v21.0.3.tzst)
W45_URL=$("$CFBOX" sign --hours 24 cache/evm2-turbo-workloads-45.tzst)
GUIL_URL=$("$CFBOX" sign --hours 24 cache/evm2-turbo-guillotine-bins.tzst)
HC_URL=$("$CFBOX" sign --hours 24 cache/evm-hillclimb-suite.tzst)
BUILD_KEY=""
BUILD_URL=""
if [[ "$USE_BUILD_CACHE" == "1" || "$SAVE_BUILD_CACHE" == "1" ]]; then
  BUILD_KEY=$(cd "$REPO_ROOT" && python3 scripts/build_cache.py key)
  BUILD_URL=$("$CFBOX" sign --hours 24 "cache/guillotine-c-build-$BUILD_KEY.tzst")
fi

"$CFBOX" run --cpu 4 --r2 \
  --env "DEPS_URL=$DEPS_URL" \
  --env "EEST_URL=$EEST_URL" \
  --env "W45_URL=$W45_URL" \
  --env "GUIL_URL=$GUIL_URL" \
  --env "HC_URL=$HC_URL" \
  --env "BUILD_URL=$BUILD_URL" \
  --env "BUILD_KEY=$BUILD_KEY" \
  --env "BUILD_CMAKE_ARGS=$BUILD_CMAKE_ARGS" \
  --env "NEED_EEST=$NEED_EEST" \
  --env "NEED_BENCH=$NEED_BENCH" \
  --env "NEED_HILLCLIMB=$NEED_HILLCLIMB" \
  --env "USE_BUILD_CACHE=$USE_BUILD_CACHE" \
  --env "SAVE_BUILD_CACHE=$SAVE_BUILD_CACHE" \
  --env "USER_CMD=$CMD" \
  "$REPO_ROOT" -- bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq clang-19 lld-19 cmake ninja-build libgmp-dev libssl-dev zstd python3 > /dev/null
mkdir -p /opt /tmp/eest /tmp/bins /tmp/hillclimb
curl -fsS "$DEPS_URL" | zstd -dcq | tar -xf - -C /opt &
P1=$!
P2=""; P3=""; P4=""; P5=""; P6=""
if [[ "$NEED_EEST" == "1" ]]; then
  curl -fsS "$EEST_URL" | zstd -dcq | tar -xf - -C /tmp/eest &
  P2=$!
fi
if [[ "$NEED_BENCH" == "1" ]]; then
  curl -fsS "$W45_URL" | zstd -dcq | tar -xf - -C /tmp &
  P3=$!
  curl -fsS "$GUIL_URL" | zstd -dcq | tar -xf - -C /tmp/bins &
  P4=$!
fi
if [[ "$NEED_HILLCLIMB" == "1" ]]; then
  curl -fsS "$HC_URL" | zstd -dcq | tar -xf - -C /tmp/hillclimb &
  P5=$!
fi
if [[ "$USE_BUILD_CACHE" == "1" ]]; then
  curl -fsS "$BUILD_URL" -o /tmp/restore.tzst &
  P6=$!
fi
for pid in "$P1" "$P2" "$P3" "$P4" "$P5" "$P6"; do
  if [[ -n "$pid" ]]; then wait "$pid"; fi
done
export EVM_DEPS=/opt/evm-deps
export EEST_DIR=/tmp/eest/fixtures/state_tests
export CC=clang-19
cd /work
if [[ -n "$BUILD_KEY" ]]; then
  python3 scripts/build_cache.py prepare
fi
if [[ "$USE_BUILD_CACHE" == "1" ]]; then
  mv build /tmp/cache-configure
  zstd -dcq /tmp/restore.tzst | tar -xf - -C /work
  python3 scripts/build_cache.py verify
fi
bash -euo pipefail -c "$USER_CMD"
if [[ "$SAVE_BUILD_CACHE" == "1" ]]; then
  python3 scripts/build_cache.py save
  tar -cf - -C /work build | zstd -1 -T4 -q -o /tmp/build.tzst
  node /work/scripts/r2_put.mjs /tmp/build.tzst "$BUILD_URL"
  rm -f /tmp/build.tzst
fi
'
