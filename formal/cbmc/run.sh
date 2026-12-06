#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CBMC_BIN="${CBMC_BIN:-$(command -v cbmc || true)}"
if [ -z "$CBMC_BIN" ]; then
  echo "ERROR: cbmc binary not found (install via apt-get install cbmc)" >&2
  exit 1
fi

COMMON_FLAGS=(
  -I"$ROOT_DIR/src"
  --bounds-check
  --pointer-check
  --memory-leak-check
  --div-by-zero-check
  --signed-overflow-check
  --pointer-overflow-check
  --undefined-shift-check
  --unwinding-assertions
)

# Each entry is "harness.c|extra_flags"
CASES=(
  "coding_check.c|--unsigned-overflow-check --unwind 13"
  "block_decoder_check.c|--unsigned-overflow-check --unwind 71"
  "wal_format_check.c|--unsigned-overflow-check --unwind 17"
  "write_batch_check.c|--unsigned-overflow-check --unwindset main.0:21,mldb_validate_write_batch_records.0:6,mldb_consume_varint32.0:6,mldb_consume_varint32_trusted.0:6,main.1:6"
  "full_filter_check.c|--unsigned-overflow-check --unwind 5"
  "table_format_and_internal_key_check.c|--unsigned-overflow-check --unwindset mldb_encode_varint64.0:11,mldb_consume_varint64.0:11,mldb_decode_footer.0:41,CompareBytewise.0:5,InitSymInternalKey.0:5,main.0:49"
  "range_tombstone_check.c|--unsigned-overflow-check --unwind 8"
  "ribbon_filter_check.c|--unsigned-overflow-check --unwind 9"
  "partitioned_index_filter_check.c|--unsigned-overflow-check --unwind 6"
)

SELF_TEST=0
if [ "${1:-}" = "--self-test" ]; then
  SELF_TEST=1
fi

echo "Using CBMC: $("$CBMC_BIN" --version)"
echo ""

for entry in "${CASES[@]}"; do
  IFS='|' read -r file extra <<< "$entry"
  src="$ROOT_DIR/formal/cbmc/$file"
  echo ">>> [CBMC] $file ($extra)"
  # shellcheck disable=SC2086
  "$CBMC_BIN" "${COMMON_FLAGS[@]}" $extra "$src" | tail -n 12
done

if [ "$SELF_TEST" = "1" ]; then
  echo ""
  echo "=== Running Negative Self-Tests (Proving CBMC Catches Injected Codec/Overflow Bugs) ==="
  for entry in "${CASES[@]}"; do
    IFS='|' read -r file extra <<< "$entry"
    src="$ROOT_DIR/formal/cbmc/$file"
    echo ">>> [Negative Self-Test -DCBMC_INJECT_BUG] $file"
    set +e
    # shellcheck disable=SC2086
    out=$("$CBMC_BIN" "${COMMON_FLAGS[@]}" $extra -DCBMC_INJECT_BUG "$src" 2>&1)
    rc=$?
    set -e
    if [ "$rc" -ne 10 ] || ! printf '%s\n' "$out" | grep -q "VERIFICATION FAILED"; then
      echo "ERROR: Negative self-test for $file did not produce CBMC VERIFICATION FAILED (rc=$rc)!" >&2
      printf '%s\n' "$out" | tail -n 20 >&2
      exit 1
    fi
    echo "    OK: CBMC found SAT counterexample for injected bug in $file (rc=10)"
  done
fi

echo ""
echo "ALL CBMC BOUNDED SYMBOLIC VERIFICATION PROOFS PASSED (9/9 codecs)."
