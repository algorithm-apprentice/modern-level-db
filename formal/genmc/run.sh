#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
GENMC_BIN="${GENMC_BIN:-$(command -v genmc || true)}"
if [ -z "$GENMC_BIN" ] && [ -x "$HOME/.cache/genmc/install/bin/genmc/genmc" ]; then
  GENMC_BIN="$HOME/.cache/genmc/install/bin/genmc/genmc"
fi
if [ -z "$GENMC_BIN" ]; then
  echo "ERROR: genmc binary not found (set GENMC_BIN or add genmc to PATH)" >&2
  exit 1
fi

# Each entry is "harness.cc:scenario_id" (disjoint scenarios run independently
# to avoid artificial Cartesian-product blowup while preserving 100% RC11 coverage).
CASES=(
  "reuse_shard_check.cc:1"
  "reuse_shard_check.cc:2"
  "pinned_table_cache_check.cc:1"
  "pinned_table_cache_check.cc:2"
  "pinned_table_cache_check.cc:3"
  "super_version_dekker_check.cc:1"
  "super_version_dekker_check.cc:2"
  "super_version_dekker_check.cc:3"
  "helper_completion_check.cc:1"
  "helper_completion_check.cc:2"
  "clock_block_cache_protocol_check.cc:1"
  "clock_block_cache_protocol_check.cc:2"
  "skiplist_check.cc:1"
  "concurrent_skiplist_check.cc:1"
  "pipelined_write_check.cc:1"
  "pipelined_write_check.cc:2"
)

SELF_TEST=0
if [ "${1:-}" = "--self-test" ]; then
  SELF_TEST=1
fi

echo "Using GenMC: $("$GENMC_BIN" --version | tr '\n' ' ')"
echo ""

for entry in "${CASES[@]}"; do
  harness="${entry%%:*}"
  scenario="${entry##*:}"
  src="$ROOT_DIR/formal/genmc/$harness"
  echo ">>> [GenMC --rc11] $harness (scenario $scenario)"
  "$GENMC_BIN" --rc11 --disable-estimation --disable-ipr --disable-sr -- \
    -x c++ -std=c++23 "-DGENMC_SCENARIO=$scenario" \
    -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" \
    "$src"
done

if [ "$SELF_TEST" = "1" ]; then
  echo ""
  echo "=== Running Negative Self-Tests (Proving Harnesses Catch Injected Weak-Memory Bugs) ==="
  NEGATIVE_CASES=(
    "reuse_shard_check.cc:2:-DGENMC_INJECT_BUG"
    "pinned_table_cache_check.cc:1:-DGENMC_INJECT_BUG"
    "super_version_dekker_check.cc:1:-DGENMC_INJECT_DEKKER_BUG"
    "super_version_dekker_check.cc:2:-DGENMC_INJECT_SHUTDOWN_BUG"
    "helper_completion_check.cc:1:-DGENMC_INJECT_BUG"
    "clock_block_cache_protocol_check.cc:1:-DGENMC_INJECT_BUG"
    "clock_block_cache_protocol_check.cc:2:-DGENMC_INJECT_BUG"
    "skiplist_check.cc:1:-DGENMC_INJECT_BUG"
    "concurrent_skiplist_check.cc:1:-DGENMC_INJECT_BUG"
    "pipelined_write_check.cc:1:-DGENMC_INJECT_BUG"
    "pipelined_write_check.cc:2:-DGENMC_INJECT_MPSC_BUG"
  )
  for entry in "${NEGATIVE_CASES[@]}"; do
    IFS=':' read -r file scenario flag <<< "$entry"
    echo ">>> [Negative Self-Test $flag] $file (scenario $scenario)"
    set +e
    out=$("$GENMC_BIN" --rc11 --disable-estimation --disable-ipr --disable-sr -- \
      -x c++ -std=c++23 "-DGENMC_SCENARIO=$scenario" "$flag" \
      -I"$ROOT_DIR/include" -I"$ROOT_DIR/src" \
      "$ROOT_DIR/formal/genmc/$file" 2>&1)
    rc=$?
    set -e
    if [ "$rc" -ne 42 ]; then
      echo "ERROR: Negative self-test for $file ($flag) did not return GenMC verification failure rc=42 (got rc=$rc)!" >&2
      printf '%s\n' "$out" | tail -n 20 >&2
      exit 1
    fi
    echo "    OK: GenMC caught injected weak-memory bug ($flag, rc=42)"
  done
fi

echo ""
echo "ALL GENMC FORMAL VERIFICATION CHECKS PASSED (16/16 scenarios)."
