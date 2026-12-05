# ADR-0105: CBMC Bounded Symbolic Verification of Binary Codecs and Parsers

- Status: Implemented
- Date: 2026-12-05

## Context

Modern LevelDB parses untrusted and crash-truncated binary encodings across its
storage wire formats (`src/base/coding.cc`, `src/base/coding_internal.h`,
`src/table/block.cc`, `src/format/wal_format.cc`, `src/format/write_batch.cc`,
`src/table/full_filter.cc`, `src/table/block_format.cc`, `src/table/table.cc`,
and `src/format/internal_key.{h,cc}`).

Fuzzing and unit tests cover finite random and boundary samples, but cannot
exhaustively prove the absence of corner-case integer wraparound, undefined
bit shifts, out-of-bounds pointer arithmetic, validate-once/trusted-decode
mismatches, or comparator strict-weak-ordering violations over all 2^32 / 2^64
inputs and arbitrary byte layouts.

## Decision

Add bit-precise bounded symbolic model checking via **CBMC 5.95.1**
(MiniSAT SAT backend with `--bounds-check`, `--pointer-check`,
`--memory-leak-check`, `--div-by-zero-check`, `--signed-overflow-check`,
`--unsigned-overflow-check`, `--pointer-overflow-check`,
`--undefined-shift-check`, and `--unwinding-assertions`) in `formal/cbmc/`:

- **6 codec verification harnesses (1,296 verification conditions, 0 failures)**
  driven by `formal/cbmc/run.sh`:
  1. `coding_check.c` (363 VCCs): Fixed32/Fixed64 and Varint32/Varint64 exact
     roundtrips across all 2^32 / 2^64 values, `VarintLengthTrusted` identity,
     and memory/overflow safety of `ConsumeVarint32`, `ConsumeVarint64`, and
     `ConsumeLengthPrefixed` on arbitrary symbolic buffers.
  2. `block_decoder_check.c` (263 VCCs): `ReadRestartCount` / `entries_end`
     footer arithmetic across all 64-bit block sizes and 32-bit restart counts,
     100% equivalence of `DecodeEntryInline`'s 3-byte fast path with the
     general 3-varint decoder, `HasEntryPayload` overflow safety, and 64-byte
     inline key reconstruction bounds (`src/table/block.cc`).
  3. `wal_format_check.c` (66 VCCs): `WalFragmenter::Cursor` multi-block state
     machine invariants across all 64-bit `initial_file_size` values and
     record sizes spanning up to 3 WAL blocks, plus `ReadWalPayloadSize` header
     bounds enforcement (`src/format/wal_format.cc`).
  4. `write_batch_check.c` (263 VCCs): validate-once / trusted-decode soundness
     (`ValidateBatchRecords` implies unchecked `ConsumeVarint32Trusted` and
     `ConsumeLengthPrefixedTrusted` never read out of bounds, terminate within
     5 varint bytes, and land strictly at buffer end).
  5. `full_filter_check.c` (42 VCCs): `IsFullFilterBlockSize` and
     `FullFilterReader::Create` sizing bounds, Lemire fast-range `RegionOf`
     upper-bound proofs, probe bit/byte shift bounds, and `MaximumKeyCount`
     overflow freedom in `FullFilterBuilder::Finish()` across all 2^64 key
     counts.
  6. `table_format_and_internal_key_check.c` (299 VCCs): `InBlockRegion` zero
     uint64/size_t overflow across all 64-bit offsets/sizes/file lengths,
     `BlockHandle` roundtrip and 48-byte `DecodeFooter` memory/padding safety,
     `InternalKey` 56-bit trailer bijection, and `InternalKeyComparator` strict
     weak ordering (irreflexivity, antisymmetry, and transitivity).
- **6 negative bug-injection self-tests (`--self-test`)**: Every harness
  includes a `-DCBMC_INJECT_BUG` defect asserted to fail with CBMC exit code 10
  (`VERIFICATION FAILED`), proving non-vacuity and counterexample sensitivity.
- **CI integration**: Add `formal-cbmc` job in `.github/workflows/ci.yml`
  (`ubuntu-24.04`, apt `cbmc`) running `bash formal/cbmc/run.sh --self-test` on
  every full CI run.

## Consequences

- Every PR and push to `main` mathematically proves 1,296 bit-precise SAT
  verification conditions across all binary wire codecs and parsers in ~40
  seconds, with zero runtime overhead or changes to production `src/` or
  `include/` code.
