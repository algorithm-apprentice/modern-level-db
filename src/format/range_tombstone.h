#ifndef MODERN_LEVELDB_FORMAT_RANGE_TOMBSTONE_H_
#define MODERN_LEVELDB_FORMAT_RANGE_TOMBSTONE_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"

namespace modern_leveldb {

// Metaindex key for the optional SSTable range-deletion block. Sorts bytewise
// strictly after all "filter.*" entries.
inline constexpr std::string_view RangeDelMetaKey = "modern_leveldb.range_del";

// Owning half-open range tombstone [start, end) at a specific sequence number.
struct RangeTombstone {
    std::vector<std::byte> start;
    std::vector<std::byte> end;
    SequenceNumber sequence = 0;
};

// Borrowed half-open range tombstone [start, end) at a specific sequence number.
struct RangeTombstoneView {
    ByteView start;
    ByteView end;
    SequenceNumber sequence = 0;
};

// Immutable set of pairwise-disjoint, sorted half-open range tombstone fragments.
// Built once via sweep-line fragmentation over arbitrary overlapping/nested/duplicate
// raw tombstones (empty or inverted [start, end) ranges where start >= end are ignored).
// All const queries are lock-free and safe for concurrent readers.
// The comparator must outlive this list.
class FragmentedRangeTombstoneList final {
public:
    FragmentedRangeTombstoneList(std::span<const RangeTombstoneView> raw_tombstones,
                                 const Comparator& user_comparator);
    FragmentedRangeTombstoneList(std::span<const RangeTombstone> raw_tombstones,
                                 const Comparator& user_comparator);
    FragmentedRangeTombstoneList(std::span<const RangeTombstoneView>,
                                 const Comparator&&) = delete;
    FragmentedRangeTombstoneList(std::span<const RangeTombstone>, const Comparator&&) = delete;

    FragmentedRangeTombstoneList(const FragmentedRangeTombstoneList&) = delete;
    FragmentedRangeTombstoneList& operator=(const FragmentedRangeTombstoneList&) = delete;
    FragmentedRangeTombstoneList(FragmentedRangeTombstoneList&&) noexcept = default;
    FragmentedRangeTombstoneList& operator=(FragmentedRangeTombstoneList&&) noexcept = default;
    ~FragmentedRangeTombstoneList() = default;

    [[nodiscard]] bool empty() const noexcept { return fragments_.empty(); }
    [[nodiscard]] std::size_t fragment_count() const noexcept { return fragments_.size(); }

    // Returns the highest tombstone sequence <= snapshot covering user_key, or 0
    // if no range tombstone covers user_key at or before snapshot.
    [[nodiscard]] SequenceNumber MaxCoveringTombstoneSeq(const ByteView& user_key,
                                                         SequenceNumber snapshot) const noexcept;

    // Requires !empty().
    [[nodiscard]] ByteView smallest_user_key() const noexcept;
    [[nodiscard]] ByteView largest_user_key() const noexcept;

    // Access individual disjoint fragment `index` (< fragment_count()).
    [[nodiscard]] ByteView fragment_start(std::size_t index) const noexcept;
    [[nodiscard]] ByteView fragment_end(std::size_t index) const noexcept;
    [[nodiscard]] std::span<const SequenceNumber> fragment_sequences(
        std::size_t index) const noexcept;

    // Materializes all fragments clipped to optional [lower, upper) bounds,
    // keeping sequence entries needed to preserve snapshots >= min_snapshot_seq
    // (or all sequences when keep_all_for_deeper_levels is true).
    [[nodiscard]] std::vector<RangeTombstone> ClipToRange(
        std::optional<ByteView> lower, std::optional<ByteView> upper,
        SequenceNumber smallest_snapshot, bool keep_below_snapshot) const;

private:
    struct Fragment {
        std::size_t start_offset;
        std::size_t start_size;
        std::size_t end_offset;
        std::size_t end_size;
        std::size_t seq_offset;
        std::size_t seq_count;
    };

    void Build(std::span<const RangeTombstoneView> raw_tombstones);
    [[nodiscard]] std::size_t AppendBytes(ByteView bytes);
    [[nodiscard]] ByteView Slice(std::size_t offset, std::size_t size) const noexcept;

    const Comparator* user_comparator_;
    std::vector<std::byte> key_arena_;
    std::vector<Fragment> fragments_;
    std::vector<SequenceNumber> sequences_;
};

// Aggregates immutable FragmentedRangeTombstoneLists from MemTables and SSTables
// for point lookups and iterators. Empty aggregator checks incur a single boolean test.
class RangeDelAggregator final {
public:
    RangeDelAggregator() noexcept = default;

    void AddTombstones(std::shared_ptr<const FragmentedRangeTombstoneList> list);

    [[nodiscard]] bool empty() const noexcept { return lists_.empty(); }

    [[nodiscard]] SequenceNumber MaxCoveringTombstoneSeq(const ByteView& user_key,
                                                         SequenceNumber snapshot) const noexcept;

    [[nodiscard]] bool IsCovered(const ByteView& user_key, SequenceNumber entry_sequence,
                                 SequenceNumber snapshot) const noexcept {
        return !lists_.empty() && MaxCoveringTombstoneSeq(user_key, snapshot) > entry_sequence;
    }

private:
    std::vector<std::shared_ptr<const FragmentedRangeTombstoneList>> lists_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_FORMAT_RANGE_TOMBSTONE_H_
