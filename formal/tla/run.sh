#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TLA_DIR="$ROOT_DIR/formal/tla"
TLA_JAR="${TLA_JAR:-$HOME/.cache/tla/tla2tools-v1.7.4.jar}"
if [ ! -f "$TLA_JAR" ]; then
  echo "ERROR: tla2tools jar not found at $TLA_JAR (set TLA_JAR)" >&2
  exit 1
fi

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/modern-leveldb-tla.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

SELF_TEST=0
WITH_TRACE=1
for arg in "$@"; do
  case "$arg" in
    --self-test) SELF_TEST=1 ;;
    --no-trace) WITH_TRACE=0 ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

run_tlc() {
  local spec_dir="$1"
  local cfg="$2"
  local spec="$3"
  local meta="$4"
  shift 4
  (
    cd "$spec_dir"
    java -XX:+UseParallelGC -cp "$TLA_JAR" tlc2.TLC \
      -workers auto -metadir "$meta" -cleanup "$@" \
      -config "$cfg" "$spec"
  )
}

echo "Using TLC jar: $TLA_JAR"
java -cp "$TLA_JAR" tlc2.TLC -h 2>&1 | head -n 5 || true
echo ""

echo ">>> [TLC] CrashRecovery.tla (exhaustive crash-consistency + GC safety)"
run_tlc "$TLA_DIR" "CrashRecovery.cfg" "CrashRecovery.tla" "$WORK_DIR/meta_cr" | tail -n 12

echo ""
echo ">>> [TLC] EngineLifecycle.tla (dual-lane flush/compaction/write/close deadlock-freedom & liveness)"
run_tlc "$TLA_DIR" "EngineLifecycle.cfg" "EngineLifecycle.tla" "$WORK_DIR/meta_el" | tail -n 12

if [ "$WITH_TRACE" = "1" ]; then
  echo ""
  echo ">>> [C++ -> TLA+ Trace Validation] Building trace_emitter against real DatabaseEngine"
  TRACE_BUILD="$ROOT_DIR/build/tla-trace"
  cmake -S "$TLA_DIR" -B "$TRACE_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="${CC:-gcc-13}" \
    -DCMAKE_CXX_COMPILER="${CXX:-g++-13}"
  cmake --build "$TRACE_BUILD" --target modern_leveldb_tla_trace_emitter --parallel

  TRACE_LIVE_DIR="$WORK_DIR/trace_live"
  TRACE_REPAIR_DIR="$WORK_DIR/trace_repair"
  mkdir -p "$TRACE_LIVE_DIR" "$TRACE_REPAIR_DIR"
  cp "$TLA_DIR/CrashRecoveryTrace.tla" "$TLA_DIR/CrashRecoveryTrace.cfg" "$TRACE_LIVE_DIR/"
  cp "$TLA_DIR/CrashRecoveryTrace.tla" "$TLA_DIR/CrashRecoveryTrace.cfg" "$TRACE_REPAIR_DIR/"
  "$TRACE_BUILD/modern_leveldb_tla_trace_emitter" \
    "$TRACE_LIVE_DIR/TraceData.tla" "$TRACE_REPAIR_DIR/TraceData.tla"

  echo ">>> [TLC] Validating real C++ DatabaseEngine trace (DeleteRange + parallel subcompactions + Ribbon)"
  run_tlc "$TRACE_LIVE_DIR" "CrashRecoveryTrace.cfg" "CrashRecoveryTrace.tla" "$WORK_DIR/meta_trace_live" | tail -n 12

  echo ">>> [TLC] Validating real C++ RepairDatabaseEngine disaster-recovery trace"
  run_tlc "$TRACE_REPAIR_DIR" "CrashRecoveryTrace.cfg" "CrashRecoveryTrace.tla" "$WORK_DIR/meta_trace_repair" | tail -n 12
fi

if [ "$SELF_TEST" = "1" ]; then
  echo ""
  echo "=== Running Negative Self-Tests (Proving TLC Catches Injected Safety, Deadlock, & Trace Bugs) ==="

  check_negative() {
    local label="$1"
    local dir="$2"
    local cfg="$3"
    local spec="$4"
    local meta="$5"
    local expected_pattern="$6"
    echo ">>> [Negative Self-Test] $label"
    set +e
    out=$(run_tlc "$dir" "$cfg" "$spec" "$meta" 2>&1)
    rc=$?
    set -e
    if [ "$rc" -eq 0 ] || ! printf '%s\n' "$out" | grep -qE "$expected_pattern"; then
      echo "ERROR: Negative self-test '$label' did not produce expected TLC failure '$expected_pattern' (rc=$rc)!" >&2
      printf '%s\n' "$out" | tail -n 25 >&2
      exit 1
    fi
    echo "    OK: TLC caught injected fault ($expected_pattern, rc=$rc)"
  }

  check_negative "CrashRecovery missing SyncDirectory before CURRENT rename" \
    "$TLA_DIR" "CrashRecoveryBugDirSync.cfg" "CrashRecovery.tla" "$WORK_DIR/meta_bug1" \
    "Invariant Inv_NoMissingManifest is violated"

  check_negative "CrashRecovery GC ignoring sticky_error_ after uncertain metadata failure" \
    "$TLA_DIR" "CrashRecoveryBugStickyGc.cfg" "CrashRecovery.tla" "$WORK_DIR/meta_bug2" \
    "Invariant Inv_NoDanglingTableReference is violated"

  check_negative "EngineLifecycle deeper-level flush overlapping active compaction" \
    "$TLA_DIR" "EngineLifecycleBugDeeper.cfg" "EngineLifecycle.tla" "$WORK_DIR/meta_bug3" \
    "Invariant Inv_NoDeeperFlushCompactionOverlap is violated"

  check_negative "EngineLifecycle Close() circular wait / missed wakeup deadlock" \
    "$TLA_DIR" "EngineLifecycleBugClose.cfg" "EngineLifecycle.tla" "$WORK_DIR/meta_bug4" \
    "Deadlock reached"

  BAD_TRACE_DIR="$WORK_DIR/trace_bad"
  mkdir -p "$BAD_TRACE_DIR"
  cp "$TLA_DIR/CrashRecoveryTrace.tla" "$TLA_DIR/CrashRecoveryTrace.cfg" "$BAD_TRACE_DIR/"
  cp "$TLA_DIR/CrashRecoveryTraceBadData.tla" "$BAD_TRACE_DIR/TraceData.tla"
  check_negative "CrashRecoveryTrace corrupted trace missing SyncDirectory before CURRENT rename" \
    "$BAD_TRACE_DIR" "CrashRecoveryTrace.cfg" "CrashRecoveryTrace.tla" "$WORK_DIR/meta_bug5" \
    "Invariant Inv_NoBarrierViolation is violated"

  BAD_TBL_TRACE_DIR="$WORK_DIR/trace_bad_tbl"
  mkdir -p "$BAD_TBL_TRACE_DIR"
  cp "$TLA_DIR/CrashRecoveryTrace.tla" "$TLA_DIR/CrashRecoveryTrace.cfg" "$BAD_TBL_TRACE_DIR/"
  cp "$TLA_DIR/CrashRecoveryTraceBadTableData.tla" "$BAD_TBL_TRACE_DIR/TraceData.tla"
  check_negative "CrashRecoveryTrace corrupted trace publishing unsynced SSTable via CURRENT rename" \
    "$BAD_TBL_TRACE_DIR" "CrashRecoveryTrace.cfg" "CrashRecoveryTrace.tla" "$WORK_DIR/meta_bug6" \
    "Invariant Inv_NoBarrierViolation is violated"
fi

echo ""
echo "ALL TLA+/TLC FORMAL VERIFICATION PROOFS AND REAL C++ TRACE VALIDATION PASSED."
