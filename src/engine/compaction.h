#ifndef MODERN_LEVELDB_ENGINE_COMPACTION_H_
#define MODERN_LEVELDB_ENGINE_COMPACTION_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <vector>

#include "engine/compaction_picker.h"
#include "engine/internal_iterator.h"
#include "engine/rate_limiter.h"
#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "format/range_tombstone.h"
#include "metadata/version_edit.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "table/table_builder.h"

namespace modern_leveldb {

struct CompactionOptions {
    TableBuilderOptions table_options{};
    // Ends an output at this size, or earlier when grandparent overlap exceeds
    // ten times it, bounding the work of a future compaction.
    std::uint64_t target_file_size = std::uint64_t{2} << 20U;
    // Maximum parallel subcompaction workers for RunParallelCompaction.
    std::size_t max_subcompactions = 1;
    // Optional background write rate limiter (non-owning).
    RateLimiter* rate_limiter = nullptr;
};

// The engine's steps within a compaction, which may take the database mutex.
// When RunParallelCompaction executes with max_subcompactions > 1, callbacks
// may be invoked concurrently from subcompaction worker threads.
struct CompactionHooks {
    // Returns a fresh file number for an output and protects it from
    // obsolete-file cleanup.
    std::function<std::uint64_t()> new_file_number;
    // Optional callback invoked before each input entry. An error stops the
    // compaction.
    std::function<Status()> before_entry;
    // Optional fast lock-free stop flag checked before each input entry.
    const std::atomic<bool>* stop_flag = nullptr;
    // Optional cancellation token interrupting rate-limited output writes.
    std::stop_token stop_token{};
};

// Half-open user-key partition [lower, upper) assigned to one subcompaction
// worker. Views borrow immutable metadata owned by Compaction.
struct SubcompactionRange {
    std::optional<ByteView> lower{};
    std::optional<ByteView> upper{};
};

// Partitions a compaction into 1..max_subcompactions disjoint user-key ranges
// using input and grandparent file boundaries with zero disk I/O. Every version
// of a given user key belongs to exactly one range, preserving snapshot/tombstone
// semantics and producing globally sorted, disjoint output tables.
[[nodiscard]] std::vector<SubcompactionRange> PlanSubcompactions(
    const Compaction& compaction, const Comparator& user_comparator,
    std::size_t max_subcompactions);
std::vector<SubcompactionRange> PlanSubcompactions(const Compaction&& compaction,
                                                   const Comparator& user_comparator,
                                                   std::size_t max_subcompactions) = delete;

// Merges overlapping level-0 files individually and each deeper level as a
// disjoint run, optionally pruning files outside [lower_bound, upper_bound).
// Reads do not fill the block cache; construction performs no I/O.
// Retains the Version but borrows input lists: the unchanged compaction,
// table cache, and comparator must outlive the iterator.
[[nodiscard]] std::unique_ptr<InternalIterator> NewCompactionIterator(
    const Compaction& compaction, TableCache& table_cache, const InternalKeyComparator& comparator,
    std::optional<ByteView> lower_bound = std::nullopt,
    std::optional<ByteView> upper_bound = std::nullopt);
std::unique_ptr<InternalIterator> NewCompactionIterator(
    const Compaction&& compaction, TableCache& table_cache, const InternalKeyComparator& comparator,
    std::optional<ByteView> lower_bound = std::nullopt,
    std::optional<ByteView> upper_bound = std::nullopt) = delete;
std::unique_ptr<InternalIterator> NewCompactionIterator(
    const Compaction& compaction, TableCache& table_cache, const InternalKeyComparator&& comparator,
    std::optional<ByteView> lower_bound = std::nullopt,
    std::optional<ByteView> upper_bound = std::nullopt) = delete;

// Rewrites sorted history into output_level and returns the edit, not its installation.
// Drops a shadowed entry of either kind once a newer entry is visible to every
// active snapshot. An otherwise unshadowed tombstone must itself be visible to
// every snapshot and have no deeper value to hide. Other entries remain in order.
//
// Outputs split at target size or excessive passed-grandparent overlap. Each
// output is synced and checked through the table cache, then the directory's
// backend namespace barrier is requested once. MANIFEST publication is the caller's job.
//
// Calls before_entry before each entry and new_file_number for each output.
// Returns the first error of the hooks, the input, the table builder, or a file
// operation, and Corruption for a key that is not an internal key; outputs
// written before an error stay for obsolete-file cleanup. Touches only its
// arguments, so the caller need not hold the database mutex.
[[nodiscard]] Result<VersionEdit> RunCompaction(
    FileSystem& file_system, const std::filesystem::path& directory,
    const InternalKeyComparator& comparator, const CompactionOptions& options,
    TableCache& table_cache, const Compaction& compaction, InternalIterator& input,
    SequenceNumber smallest_snapshot, const CompactionHooks& hooks,
    const FragmentedRangeTombstoneList* range_tombstones = nullptr);

// Plans and executes up to options.max_subcompactions disjoint user-key ranges
// in parallel over internal-key SSTables, syncing the directory once and
// returning one atomic VersionEdit containing all outputs in global key order.
// When only one subrange is planned, runs directly on the caller thread without
// spawning worker threads.
[[nodiscard]] Result<VersionEdit> RunParallelCompaction(
    FileSystem& file_system, const std::filesystem::path& directory,
    const InternalKeyComparator& comparator, const CompactionOptions& options,
    TableCache& table_cache, const Compaction& compaction, SequenceNumber smallest_snapshot,
    const CompactionHooks& hooks);

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_COMPACTION_H_
