# ADR-0086: Persisted Full-Table Filters

- Status: Implemented
- Date: 2026-10-22

## Context

Current offset-range filters need an index result before they can select a
filter. The retained experiment excluded 887,528 of 1,895,987 candidate SST
probes before index seek. The filter payload was 1,250,057 bytes over one
million stored keys. The experiment's full-SST scan at Open must not become
production behavior.

A cache-local representation also allows the independently measured SIMD
mechanism to be introduced without changing existing LevelDB Bloom bytes.
The format is an optional SST metadata extension: old readers can ignore it.

This design follows [ADR-0085](0085-reviewed-read-optimization-adoption.md).

## Public selection and compatibility

Add `BloomFilterLayout` to the public options with `Automatic`, `BlockBased`
and `FullTable`. Default to `Automatic`; default `bloom_bits_per_key` to ten.
An explicitly empty optional disables filters regardless of layout.

Automatic selection enables a full-table filter only when the comparator
is the built-in bytewise comparator, selected by a null comparator owner or
its exact known object identity. Do not infer byte equality from a comparator
name, dynamic type or ordering sample. Automatic selection disables filters
for other comparators. Explicit `BlockBased` or `FullTable` selection requires
the existing caller promise that comparator equality implies byte equality.

Validate the layout enumeration at Database Open, even when filtering is
disabled. Map public selection to a lower-layer internal layout; do not add a
dependency from the table implementation to public database options.

The layout controls newly written tables. When filtering is enabled, readers
recognize both legacy and new metadata, so reopening with a different write
selection remains correct. Filter-disabled opens continue to ignore filter
metadata rather than eagerly diagnosing previously ignored filter bytes.

Keep direct internal TableBuilderOptions defaults unchanged: no policy means
no filter, and its explicitly supplied policy defaults to the legacy layout.
The API boundary chooses the new effective default.

No existing SST needs rewriting on Open. Flush, recovery output and compaction
use the captured table-building selection. Old SSTs remain readable.
Native LevelDB and older Modern readers ignore the new metadata name and can
read the same data/index/footer using the existing checksum and compression
contracts. They simply do not obtain the new filter's exclusion benefit.

## Version-one representation

Use the unique metaindex key `filter.modern_leveldb.FullBloom1`.
Do not reuse `filter.leveldb.BuiltinBloomFilter2`.

The block payload is a 16-byte header followed by complete 64-byte regions:

| Bytes | Meaning |
|---|---|
| 0..3 | Little-endian fixed32 magic `0x31464c4d` (`MLF1`) |
| 4 | Probe count, 1 through 30 |
| 5..7 | Reserved zero bytes |
| 8..11 | Little-endian fixed32 region count |
| 12..15 | Reserved zero bytes |
| 16..end | Exactly `region_count * 64` bytes of filter bits |

The region count is at least one. An empty table has one all-zero region.
Require the complete payload to fit the existing uint32 filter-size domain.
Use wide arithmetic at construction/admission boundaries before narrowing.

Version one freezes these computations:

- Bucket hash: existing output-stable Hash32 with seed `0xbc9f1d34`.
- Probe hash: Hash32 with seed `0x9e3779b9`.
- Region: the high 32 bits of the uint64 product of bucket hash and region
  count, avoiding division while selecting within the admitted count.
- For every probe, use the top nine bits of the current probe hash as a bit
  address within the chosen 512-bit region, then multiply the hash by
  `0x9e3779b9` with uint32 wrapping.
- Bit numbering is low-bit-first within bytes, independent of host endianness.
- Probe count keeps the existing integer `bits_per_key * 69 / 100`, clamped
  to 1..30.
- Region count is `max(1, ceil(key_count * bits_per_key / 512))`.

These are compatibility identities, not tunable implementation details.
Different hashing, region mapping or bit progression needs a different
metadata name/version, even if its false-positive rate looks better.
Both scalar and accelerated readers must produce the same answers.

## Builder

Introduce a full-filter builder that collects fixed-size pairs of key hashes
while TableBuilder appends internal entries. Hash the complete user key;
include tombstones and every internal version. Duplicate user keys may set
the same bits and must never be dropped based on sequence visibility.

*2026-12-03 clarification:* Because `TableBuilder` receives internal keys in
sorted user-key order and Bloom filters already require byte-identical user-key
equality, `TableBuilder` skips redundant `FullFilterBuilder::AddKey` calls for
adjacent byte-identical `user_key`s across multiple MVCC versions or tombstones
while still hashing every distinct user key (including standalone tombstones)
at least once. `FullFilterBuilder` itself remains pure and hashes every key
passed to it directly. See
[ADR-0094](0094-architecture-remediation-representation-durability-and-packaging.md).

Collecting eight bytes per input key avoids keeping all key strings. It also
allows sizing the final region array once, rather than rebuilding it as data
blocks flush. Enforce representable output size before accepting another key.
After an allocation or callback exception, the enclosing table builder remains
unusable under its existing exception contract.

Keep the legacy builder unchanged. TableBuilder owns at most one active
filter builder. StartBlock applies only to the legacy layout. Finish writes
the selected payload as an ordinary uncompressed, CRC32C-protected metadata
block and records its handle under the selected metadata key.

Preserve error latching, append/Sync/Close ordering, last-key ordering,
compression selection and output cleanup. A new filter error must not
install a partially written SST.

## Reader and ownership

When filtering is enabled, read and validate the metaindex once. Prefer the
recognized full-table metadata key; otherwise use the existing legacy key.
An unknown key is ignored. A malformed recognized filter is Corruption, not a
quiet fallback to another filter or an empty result.
When a recognized full filter is selected, unselected legacy handles and
payloads are not separately decoded or read. Generic metaindex physical
validation still applies. Thus valid full metadata plus malformed legacy
payload is usable, while malformed selected full metadata plus valid legacy
payload is Corruption. An unknown full-version metadata name does not suppress
selection/validation of a recognized legacy filter.

Read the filter through existing stored-block CRC and ownership handling.
Before reading/allocating its payload, reject an inadmissible selected full
handle size. Version one has at most 67,108,863 regions; its payload is at
least 80 bytes, at most 4,294,967,248 bytes, and has the 16-plus-multiple-of-64
shape. File-region bounds and checked wide arithmetic still apply.
Admit the full layout once: magic, zero-reserved fields, probe domain,
nonzero region count, representable byte count and exact payload length.
Retain its BlockContents, preserving owned/vector/mmap-backed lifetimes and
move-stable backing addresses. The table's file owner outlives borrowed bytes.

Table Get tests the complete user key against the full filter before creating
or seeking an index iterator. A negative result is Missing, not a tombstone,
and permits looking in older candidate files. Positive results continue
through the unchanged index/data key, sequence and tombstone checks.
Legacy offset-range filtering remains after index seek when no full filter
was loaded. Iteration is not filtered.

Do not lazily introduce a scan or rebuild a filter in the reader.
This slice retains eager index loading/validation at Table Open; it avoids
repeated Get index seeks, not the first index read on every cold Open.
It does not change lazy data-entry corruption validation.

## Scalar and ISA boundary

First implement and review the scalar reader with exact format goldens.
Then add a separate AVX2 leaf over the same admitted 64-byte region.
The hot leaf accepts only a valid probe count and a complete region.
No recoverable bounds checks are repeated inside the probe loop.

Compile AVX2 only into its leaf translation unit. Do not change library-wide
architecture flags. Runtime selection must check CPU and OS YMM-state support
before executing it. Other architectures and unsupported x86 CPUs use scalar.
Select and retain the function pointer when admitting the reader, outside
the Get loop.

Use distinct namespaces/symbols for scalar and ISA-dependent definitions;
do not repeat differently conditioned inline definitions across translation
units. Inspect the linked functions, owners and actual instructions, not just
compiler flags or matching results. Both timed paths call the actual leaf
through the same one-indirect-call interface.

Implement the SIMD method as an equivalent bit test, not a new persisted
policy. Its loads stay within the admitted region, including unaligned data.

## Required evidence

- Literal header/bit goldens, not expectations regenerated by the production
  builder under test.
- Independent hash/bit oracle, all supported probe domains and region choices.
- Empty keys, binary keys, high-bit bytes, duplicate versions, tombstones,
  empty tables, small/large density and overflow boundaries.
- No false negatives for all inserted keys; false-positive evidence is
  diagnostic and not a correctness substitute.
- Owned and borrowed reader moves, all relevant backing alignments and exact
  final-region loads.
- Malformed magic/probes/reserved fields/counts/lengths and stored CRC errors,
  with explicit errors when the filter is configured.
- Mixed legacy/new/unfiltered files, enabled/disabled/configuration-change
  reopens and custom-comparator default/explicit behavior.
- Native reads of new metadata and Modern reads of native legacy filters;
  existing compression, mmap and copied-read paths.
- API validation and unchanged builder failure/Close behavior.
- Scalar/AVX2 equivalence and runtime-gating tests, plus linked-ISA proof on
  the measured MSVC build.
- Fresh fixed-work one/four-reader Get measurements with newly written
  filters, identical logical data, retained layout/provider controls,
  explicit filter/builder memory accounting and all original rounds.

## Review and delivery

This proposal must receive independent architecture review before production
edits. Resolve format, default-selection, lifetime and error-order findings.
Characterization, scalar format, writer/reader routing, public defaults and
ISA acceleration remain small commits. An independent implementation persona
reviews each complete bounded behavior change before publication.

Update [API and options](../reference/api-and-options.md),
[architecture](../architecture.md) and the
[tables/filter/cache lesson](../learning/05-tables-filters-and-caches.md)
when the behavior is implemented. Preserve ordinary compatibility,
coverage, sanitizer and CI gates.

The independent storage-architect review approved this bounded design.
Its two clarifications are incorporated above: selected handle size is admitted
before payload I/O/allocation, and full/legacy corruption precedence follows
explicit selection. This approval does not replace the independent
implementation review or the default-selection measurements.

## Implementation and measured default admission

The scalar format, SST routing, public selection and isolated ISA implementation
received separate independent implementation reviews. The production source
measured here is `51c000a`; it includes the accepted Hash/LookupKey baseline.
Debug validation executed 1,006 unit/public cases and 19 actual extended-preset
cases, including native cross-reader and process-recovery contracts.

The retained campaign is
`build/read-adoption-20261022/full-production-v2/`. Its source archive,
production library, original/native executables, codec/CRC libraries, command
lines, images, all raw outputs and independent verifier are preserved.
The 47 SSTs contain one million entries. A controlled offline fixture rebuild
uses the production TableBuilder, not a scan added to Open. Unfiltered
reconstruction is byte-identical; full/legacy images preserve every data block,
stored index block, file number, key range and level. Only optional metadata,
footer locations and corresponding MANIFEST sizes differ.

Preflight caught a fixture MANIFEST bug before accepted timing: a same-level,
same-number replacement history makes native recovery retain the earlier file
size. The rejected v1, its native metadata/file-size diagnosis and zero accepted
timings remain preserved. V2 emits a fresh final-state MANIFEST snapshot and
passes actual native reads; no production format workaround was introduced.

The admitted matrix has six fresh processes per arm/cell, one million total
Get operations across one/four readers, 8/512 MiB logical budgets, physical-core
affinity, balanced ordering and frozen original/native controls. Selected filter
payload is subtracted from the block-cache budget. Current-disabled and full
arms read the exact same full-filter image. New headers are compiled with the
new library rather than mixed with the old Options ABI.

Paired median Get-cost improvements on this Windows/MSVC machine were:

| Logical budget | Readers | Scalar full vs legacy | Runtime full vs legacy | Runtime full vs disabled |
|---|---:|---:|---:|---:|
| 8 MiB | 1 | 11.79% | 12.69% | 35.00% |
| 8 MiB | 4 | 6.21% | 8.61% | 32.41% |
| 512 MiB | 1 | 15.22% | 12.54% | 30.45% |
| 512 MiB | 4 | 10.76% | 11.63% | 24.95% |

Each table comparison improved in all six pairs. These are measured corpus
results, not promised hardware-independent gains. In particular, do not add
the filter and ISA percentages: runtime versus scalar alone ranged from
-1.31% to +3.95%, with only 3/6 faster pairs in both resident-cache cells.
The complete persisted-filter mechanism is supported more strongly than a
universal incremental SIMD gain.

Twenty-four additional scan processes retained the iterator control. Runtime
full versus disabled improved 2.70% at 8 MiB (6/6), and was essentially unchanged
at 512 MiB (-0.04%, 3/6). All 168 accepted processes and original rounds remain
in the report; independent verification checks raw outputs, exact work,
budget, topology and pair calculations.

The full payload totals 1,252,208 bytes versus 1,470,247 legacy bytes. The
same-element-size, same-push-sequence MSVC vector model reports a largest
218,480-byte reserved hash buffer and 247,744-byte hash-plus-final-payload
buffer peak. This is an explicit builder-buffer model, not whole-builder or
process RSS. `sizeof(Table)` is 240 bytes, FullFilterReader 48 and the legacy
reader 56 on this build. Allocator overhead, other builder buffers, active
leases and OS/mmap caching remain separate.

Linked COFF/PE verification matches the actual scalar/AVX2 bodies to their
source objects outside relocations, proves distinct addresses and AVX2-only
`vpmulld`, checks the runtime pointer and executes a separately compiled scalar
dispatch control. Both Get variants use the identical KeyMayMatch caller and
one indirect call to the stored actual leaf.

The first ordinary CI follow-up removed a process-static dispatch guard:
CPU/OS selection ran at reader admission, and the reader still retained its
pointer outside Get. The measured KeyMayMatch, scalar and AVX2 machine-code
bodies are unchanged. The public-only fixture uses checked exact-size file
reads instead of a GCC-13 `istreambuf_iterator` optimization warning; no warning
or coverage exclusion was added.

Admit Automatic with density ten for the known built-in bytewise comparator.
Keep explicit disable and legacy selection, conservative custom-comparator
handling, portable scalar fallback and ordinary CI gates. This decision does
not admit a different cache policy, reader-reuse default or batch API.

### Admission-time CPU selection correction

Later reader-pressure investigation found a control mismatch: frozen revision
`51c000a` cached RuntimeProbe selection, while accepted revision `05033d5`
repeated CPU/OS detection at every reader admission after the CI repair.
The retained reader campaigns therefore measure a cumulative change, not an
isolated reader-reuse cost. Keep those raw observations, but require matched
accepted-main controls before attributing their whole-Get difference.

Twelve fresh selector-only processes, six order-balanced rounds with one
million calls each, used identical drivers and verified the same actual AVX2
leaf. Repeated selection measured a median 1.91285 ns for the cached original
and 10,366.35 ns for the per-reader detector on this host. This quantifies only
selector cost, not the amount of any whole-Get regression.

Restore process-scoped selection without a hidden function-local static
initialization guard. The bounded repair uses a `constinit` atomic function
pointer initialized to null and one private helper shared with deterministic
tests. A cached pointer returns immediately; only a cold miss invokes the
typed nonthrowing detector and publishes its nonnull safe leaf.

Concurrent cold calls may detect redundantly, but the concurrently callable
detector must select the same process-stable CPU/OS-safe leaf. Relaxed atomic
publication is sufficient:
the pointer identifies immutable executable code and publishes no separately
initialized payload. Readers still retain that pointer; Get never loads the
process cache or performs CPU detection.

The private helper accepts the cache and a detector function pointer so fresh
test caches can count real detector invocations without resetting production
state or adding profiling hooks. The detector must return a nonnull,
process-stable leaf. No public knob, allocation, pointer tagging, conditional
inline variant, exception fallback or coverage exclusion is part of the repair.
Require independent design/implementation review, deterministic cold/warm and
concurrent initialization evidence, actual linked runtime/scalar leaf checks,
and unchanged KeyMayMatch/scalar/AVX2 hot bodies before publication.
Independent architecture re-review approved this bounded correction, not its
implementation or a whole-Get performance attribution.

The implementation at `e7fde2e` received an independent implementation review.
Three deterministic behavioral RED cases first demonstrated repeated
detection, detection despite a selected leaf, and missing publication after a
forced eight-reader cold wave. The minimal cache implementation passes those
cases and all 27 selected full-filter/reader/public-default contracts, with
strict portable syntax checks.

A second, exact-object control campaign retains 18 fresh processes: six
order-balanced rounds of one million selections with the original
`51c000a`, accepted `05033d5`, and corrected dispatcher objects sharing the same
driver and scalar/AVX2 providers.

| Actual dispatcher | Median selection time |
|---|---:|
| Original cached `51c000a` | 1.89055 ns |
| Repeated-detection `05033d5` | 10,265.45 ns |
| Corrected atomic cache | 2.19925 ns |

This restores constant-time repeated admission selection, not a claim that the
atomic hit outperforms the original guarded hit or that a particular percentage
of whole-Get time has been recovered. Fresh matched reader controls are still
required.

Both actual linked runtime-AVX2 and scalar-only dispatch targets are verified.
Normalized COFF and linked executable bodies remain identical for KeyMayMatch
(126 bytes), ScalarMayMatch (95 bytes), and AVX2 MayMatch (249 bytes).
Source, exact objects, raw selector samples, linked images/maps and proof are
retained under `build\read-adoption-20261022\probe-selection-proof`; the earlier
two-role control and its zero-sample line-ending preflight correction remain
under `reader-route-probe`. No original observation was discarded.
