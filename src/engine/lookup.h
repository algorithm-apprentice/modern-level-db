#ifndef MODERN_LEVELDB_ENGINE_LOOKUP_H_
#define MODERN_LEVELDB_ENGINE_LOOKUP_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "memory/memtable.h"
#include "metadata/version.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"
#include "table/table.h"

namespace modern_leveldb {

class PinnedTableCache;

// A file that a point read searched without deciding the read before it
// searched another: repeated multi-file probes spend this file's seek budget
// and can trigger compaction even when its level is not full.
struct SeekCharge {
    std::uint32_t level;
    const Version::File* file;
};

// Reads the value of the newest entry of the key's user key whose sequence is
// at most the key's sequence, and nothing if that entry is a deletion or there
// is none. The mutable memtable is searched first, then the immutable memtable if there
// is one, then the version: its level-0 files whose range holds the user key
// from newest to oldest, then at most one file in each deeper level. The first
// source with an entry decides, and later tables are not opened. A read that
// reaches a second file reports the first as its seek before searching the
// second, including when that search fails. The errors of the table cache and
// the tables are returned unchanged. `seek` is reset at entry.
//
// Every source and the table cache must use the comparator. The caller captures
// the memtables and the version together and keeps them alive during the call.
[[nodiscard]] Result<bool> LookupValue(const MemTable& mutable_memtable,
                                       std::span<const MemTable* const> immutable_memtables,
                                       const Version& version, TableCache& table_cache,
                                       const InternalKeyComparator& comparator,
                                       const LookupKey& key, std::vector<std::byte>& value,
                                       std::optional<SeekCharge>& seek,
                                       const TableReadOptions& options = {},
                                       const PinnedTableCache* pinned_tables = nullptr);
Result<bool> LookupValue(const MemTable& mutable_memtable,
                         std::span<const MemTable* const> immutable_memtables,
                         const Version& version, TableCache& table_cache,
                         const InternalKeyComparator&& comparator, const LookupKey& key,
                         std::vector<std::byte>& value, std::optional<SeekCharge>& seek,
                         const TableReadOptions& options = {},
                         const PinnedTableCache* pinned_tables = nullptr) = delete;

[[nodiscard]] Result<bool> LookupValue(const MemTable& mutable_memtable,
                                       const MemTable* immutable_memtable, const Version& version,
                                       TableCache& table_cache,
                                       const InternalKeyComparator& comparator,
                                       const LookupKey& key, std::vector<std::byte>& value,
                                       std::optional<SeekCharge>& seek,
                                       const TableReadOptions& options = {},
                                       const PinnedTableCache* pinned_tables = nullptr);
Result<bool> LookupValue(const MemTable& mutable_memtable, const MemTable* immutable_memtable,
                         const Version& version, TableCache& table_cache,
                         const InternalKeyComparator&& comparator, const LookupKey& key,
                         std::vector<std::byte>& value, std::optional<SeekCharge>& seek,
                         const TableReadOptions& options = {},
                         const PinnedTableCache* pinned_tables = nullptr) = delete;

// One entry in a sorted LookupValues batch. `key` and `value` must be non-null;
// `result` and `seek` are overwritten with the per-key lookup outcome and seek charge.
struct BatchLookupRequest {
    const LookupKey* key = nullptr;
    std::vector<std::byte>* value = nullptr;
    Result<bool> result = false;
    std::optional<SeekCharge> seek{};
};

// Batched equivalent of LookupValue for requests ordered in non-decreasing
// comparator order of key->internal_key() (e.g., sorted user keys at one read
// sequence). Groups overlapping keys per SSTable so TableCache::MultiGet and
// Table::MultiGet coalesce table lookups, index seeks, and data block reads.
// If `stop` is non-null and becomes true, remaining table work is skipped.
void LookupValues(const MemTable& mutable_memtable,
                  std::span<const MemTable* const> immutable_memtables, const Version& version,
                  TableCache& table_cache, const InternalKeyComparator& comparator,
                  std::span<BatchLookupRequest> requests, const TableReadOptions& options = {},
                  const std::atomic<bool>* stop = nullptr,
                  const PinnedTableCache* pinned_tables = nullptr);
void LookupValues(const MemTable& mutable_memtable,
                  std::span<const MemTable* const> immutable_memtables, const Version& version,
                  TableCache& table_cache, const InternalKeyComparator&& comparator,
                  std::span<BatchLookupRequest> requests, const TableReadOptions& options = {},
                  const std::atomic<bool>* stop = nullptr,
                  const PinnedTableCache* pinned_tables = nullptr) = delete;

// Returns the first file, with its level, that a point read at the internal
// key would search in the version, if it would search at least two, as
// sampled reads charge the first unnecessary overlapping file. Requires a valid
// internal key; the sample estimates read amplification rather than doing I/O.
[[nodiscard]] std::optional<SeekCharge> SampleCharge(const Version& version,
                                                     const InternalKeyComparator& comparator,
                                                     ByteView internal_key);
std::optional<SeekCharge> SampleCharge(const Version& version,
                                       const InternalKeyComparator&& comparator,
                                       ByteView internal_key) = delete;

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_LOOKUP_H_
