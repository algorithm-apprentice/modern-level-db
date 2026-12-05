# Benchmarking and Profiling

[Development guide](README.md)

Performance evidence is separated into:

1. ordinary comparative regression/baseline runs;
2. selected Google Benchmark workloads;
3. owned CPU capture.

Declare what a comparison changes and what it holds fixed. Do not pool
workloads, operation counts, access policies, ownership/durability modes,
binaries, or hosts as interchangeable samples. An intentional before/after
binary change is the treatment, not proof of one function's causal cost.

## Ordinary comparative benchmark

POSIX:

```bash
cmake --preset benchmarks
cmake --build --preset benchmarks
ctest --preset benchmarks
```

The POSIX checker retains the exact 20x severe-regression gate.

Windows:

```text
cmake --preset windows-benchmarks
cmake --build --preset windows-benchmarks
ctest --preset windows-benchmarks
```

Windows copied and default-mapped runs are diagnostic-only. Each configuration
publishes separately named version-1 samples, final policy, and SHA-256 run
binding. Metadata cannot select a weaker checker mode.

| Preset | Samples | Final policy | Run binding |
|---|---|---|---|
| `benchmarks` | `build/benchmarks/benchmarks/results-Release.json` | `benchmark_policy-Release.json` in the same directory | `results-Release.provenance.json` |
| `windows-benchmarks`, copied | `build/windows-benchmarks/benchmarks/results-Release.json` | `benchmark_policy-Release.json` in the same directory | `results-Release.provenance.json` |
| `windows-benchmarks`, mapped default | `build/windows-benchmarks/benchmarks/results-mapped-Release.json` | `benchmark_policy-mapped-Release.json` in the same directory | `results-mapped-Release.provenance.json` |

## Multi-core scaling benchmark

The `benchmarks` and `windows-benchmarks` presets also build
`modern_leveldb_multicore_bench` and run `benchmark.multicore_smoke` via CTest
([ADR-0102](../adr/0102-offline-summary-expanded-verification-and-multicore-benchmarks.md),
[ADR-0107](../adr/0107-concurrent-memtable-and-pipelined-writes.md)).
The executable measures aggregate throughput across configurable reader/writer
thread counts (`--entries`, `--threads`, `--batch`, `--trials`) for
point `Get`, batched `MultiGet`, single-key `Put`, batched `WriteExclusive`,
mixed read/write with subcompactions, and `PrefixBloom1` prefix-pruned scan
workloads.

## Selected workloads

POSIX:

```bash
cmake --preset profiling
cmake --build --preset profiling
ctest --preset profiling
```

Windows:

```text
cmake --preset windows-profiling
cmake --build --preset windows-profiling
ctest --preset windows-profiling
```

Native Windows selected-workload/reference runs require an ASCII absolute
build and output root because the pinned reference and Google Benchmark
command boundary remain narrow.

The selected cases are:

- `readrandom`, `readmissing`, `scan`, and `seek_reuse` at 4,096/65,536 records;
- overwrite, 32-key writebatch, writesync, and mixed50 at fixed work.

Run one case per new output directory:

```bash
python3 tools/run_performance.py \
  --binary build/profiling/benchmarks/modern_leveldb_performance \
  --case modern/readrandom/65536 \
  --output build/performance/modern-readrandom-64k
```

Native Windows uses the same case names:

```text
python tools\run_performance.py ^
  --binary build\windows-profiling\benchmarks\modern_leveldb_performance.exe ^
  --case modern/readrandom/65536 ^
  --output build\windows-performance\modern-readrandom-64k
```

Mutable cases reject adaptive `--min-time` and repeated measurements in one
process. Collect independent fresh processes in a predeclared alternating
order.

Selected workloads explicitly disable filters in both database adapters.
Their `filter_policy=none` context is derived from the same option factories
used to open the databases, with
`filter_configuration_semantics=shared-open-options-v1`. The runner rejects
missing semantics or an enabled filter rather than trusting an inherited
library default or an old literal label. The library's enabled-filter
production default is unchanged; a filter-policy experiment needs a separately
declared control, not silently different preparation.

## Access and ownership controls

| Platform | Modern copied control | Reference copied control |
|---|---|---|
| POSIX | `--modern-file-access pread` | `--reference-file-access pread` |
| Windows | `--modern-file-access copied` | `--reference-file-access copied` when the authenticated build-owned helper is available |

Reference copied controls are valid only for `readrandom` and `readmissing`.
They are unavailable when
`FETCHCONTENT_SOURCE_DIR_MODERN_LEVELDB_REFERENCE` selects an external source
override; the default reference access remains available.

Modern point reads default to reusable caller output. Use
`--modern-result-ownership owning` only for the point-read ownership control.

Modern writebatch defaults to public copying behavior; the explicit
`--modern-write-batch-ownership exclusive` control calls `WriteExclusive`.
Mutable Modern cases can select `--modern-wal-creation leveldb` to match the
pinned reference's WAL-creation policy. The manifest records every policy.

## Controlled read-path comparisons

A focused experiment needs a declared contract beyond a successful smoke
run. Record the source/header revisions, compiler commands, providers,
executable/symbol hashes, input image, filter layout, logical cache budget,
checksums, output ownership, readers, affinity, warmup, and timed work.
State whether background work is queued or completed within the boundary.
Equal cache charge does not establish equal RSS or miss behavior.

Compile every driver and library against matching headers. If a candidate
changes a signature or class contract, separately compile its caller; do not
reuse an incompatible old object to preserve a supposedly common driver.
Normalize only declared output-path differences when comparing compiler
options. Verify actual linked objects and selected callees, not only source
expressions or an unlinked prototype.

For isolated process samples, run one owned workload process at a time
unless cross-process contention is the stated experiment. A total of many
fresh processes is not a request to run them concurrently. Match deliberate
within-workload reader concurrency, and avoid local builds or stack sampling
during accepted timing.

Use a predeclared balanced order and work count. Read-only calibration remains
available in the selected harness; do not mix calibrated and fixed work as
if operation counts and measured boundaries were identical.
When using A/A controls, retain the exact reference executable rather than
relinking a no-op copy. Preserve every round, command, raw result, run identity,
and cleanup record; invocation intervals can verify serial execution.
Report directional control drift and adverse pairs, never subtract drift or
select favorable replacement rounds.

For fixed work, elapsed time divided by total operations is inverse aggregate
throughput, not per-request latency with multiple readers. Distinguish paired
median cost ratios, ratios of aggregate medians, and median per-process QPS;
they are not generally interchangeable.
Keep exact campaign results in their ADR rather than duplicating changing
percentage tables in learning and operational guides. See
[ADR-0091](../adr/0091-native-get-cost-model-parity.md) for one retained example.

## Current completion/report schemas

- Ordinary comparative samples: schema 1.
- Read-family selected-workload completion: schema 1.
- Mutable selected-workload completion: schema 3.
- Native Windows stack report: schema 2.
- Native Windows epoch ledger: schema 1.

Executable validators define the exact accepted fields, types, counts, and
cross-artifact identities. Historical schema descriptions remain in ADRs and
handoff documents and are not the current consumer reference.

## Retired read instrumentation

Fine-grained read diagnostics and their dedicated executable, report schema,
and runner mode have been retired under
[ADR-0076](../adr/0076-textbook-source-composition.md). Ordinary throughput
workloads, access-mode controls, and CPU capture remain supported.
The ordinary provenance field `read_diagnostics_compiled` remains the constant
`false` for report compatibility.

## CPU capture

macOS uses the supported Xcode Time Profiler path from the POSIX profiling
build.

```bash
python3 tools/run_performance.py \
  --binary build/profiling/benchmarks/modern_leveldb_performance \
  --case modern/readrandom/65536 \
  --output build/performance/modern-readrandom-64k-cpu \
  --capture-cpu
```

This requires an AppleClang build plus Xcode `xctrace` and `dsymutil`.

Native Windows capture requires explicit benchmark symbols and the owned
collector:

```text
python tools\run_performance.py ^
  --binary build\windows-profiling\benchmarks\modern_leveldb_performance.exe ^
  --case modern/readrandom/65536 ^
  --output build\windows-profile-readrandom ^
  --capture-cpu ^
  --native-symbols build\windows-profiling\benchmarks\modern_leveldb_performance.pdb ^
  --native-collector build\windows-profiling\benchmarks\modern_leveldb_windows_cpu_profile.exe
```

The collector launches only its own job-contained workload. It validates
benchmark PDB identity, thread ownership, measured epochs, calibration
coverage, module-relative stacks, cleanup, and raw artifact hashes. It does
not attach to arbitrary PIDs or start global tracing.

Capture perturbs execution. Captured-run timings are not throughput or speedup
evidence; use a separate ordinary run for timing conclusions.

## Artifacts and provenance

In `tools/run_performance.py`, `benchmark_arguments` constructs the workload
command as a pure stage: report paths, adaptive read timing or fixed mutation
counts, and engine-specific controls. `run_case` validates inputs before
creating output, owns execution/capture, binds validated artifact hashes, and
cleans up only its verified scratch. Capture-only profile markers are appended
by the lifecycle, never mixed into ordinary workload construction.

Every runner output directory contains a versioned manifest with:

- executable and relevant symbol/collector hashes;
- arguments and command logs;
- build/source/reference/dependency identity;
- workload/access/ownership/durability policies;
- validated raw artifact hashes for throughput and CPU-capture modes;
- cleanup status and failure diagnostics.

Never pair results from one run with a rebuilt binary or another policy file.
Failed or partially covered captures remain explicit non-success evidence.

## Historical design evidence

- [Profiling research handoff](../profiling-design.md)
- [Write profiling handoff](../write-profiling-design.md)
- [Profiling foundation ADR](../adr/0042-benchmark-profiling-foundation.md)
- [Fixed-work write profiling ADR](../adr/0045-fixed-work-write-profiling.md)
- [Write-path parity ADR](../adr/0060-leveldb-write-path-parity.md)
- [Native Windows profiling ADR](../adr/0069-native-windows-selected-workload-profiling.md)
