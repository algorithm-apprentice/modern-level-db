#ifndef MODERN_LEVELDB_ENGINE_DB_ITERATOR_H_
#define MODERN_LEVELDB_ENGINE_DB_ITERATOR_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine/internal_iterator.h"
#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

// Samples bytes examined by an iterator to estimate overlapping-file read cost.
// Either both functions are set or neither is.
struct ReadSampling {
    // Returns the number of key and value bytes to read before the next sample.
    std::function<std::uint64_t()> next_period;
    // Receives the internal key of each sampled entry.
    std::function<void(ByteView internal_key)> sample;
};

// Lazily returns the maximum range-tombstone sequence covering `user_key` at
// the iterator's read sequence (or 0 if uncovered).
using RangeDeletionProbe = std::function<Result<SequenceNumber>(const ByteView& user_key)>;

// Presents the newest visible value of each user key at or before a fixed
// sequence, hiding older versions and deletions. See docs/learning/06-reads-and-iterators.md.
//
// Initially unpositioned. key(), value(), Next(), and Prev() require valid().
// Key/value views remain valid until movement or destruction. A failed move,
// including a malformed internal key, leaves the iterator invalid. The user
// comparator and objects borrowed by the internal iterator must outlive it.
class DbIterator final {
public:
    // Requires a sequence of at most MaxSequenceNumber. With sampling, the
    // iterator counts the key and value bytes of each entry that it examines
    // while it finds the next or previous user key, drawing the first period at
    // the first such entry, and samples the entry once for each period that the
    // count passes.
    DbIterator(std::unique_ptr<InternalIterator> internal, const Comparator& user_comparator,
               SequenceNumber sequence, ReadSampling sampling = {},
               std::optional<std::vector<std::byte>> lower_bound = std::nullopt,
               std::optional<std::vector<std::byte>> upper_bound = std::nullopt,
               const PrefixExtractor* prefix_extractor = nullptr,
               RangeDeletionProbe range_del_probe = {}) noexcept;
    DbIterator(std::unique_ptr<InternalIterator> internal, const Comparator&& user_comparator,
               SequenceNumber sequence, ReadSampling sampling = {},
               std::optional<std::vector<std::byte>> lower_bound = std::nullopt,
               std::optional<std::vector<std::byte>> upper_bound = std::nullopt,
               const PrefixExtractor* prefix_extractor = nullptr,
               RangeDeletionProbe range_del_probe = {}) = delete;

    DbIterator(const DbIterator&) = delete;
    DbIterator& operator=(const DbIterator&) = delete;
    DbIterator(DbIterator&&) = delete;
    DbIterator& operator=(DbIterator&&) = delete;
    ~DbIterator() = default;

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] ByteView key() const noexcept;
    [[nodiscard]] ByteView value() const noexcept;

    [[nodiscard]] Status SeekToFirst();
    [[nodiscard]] Status SeekToLast();
    // Finds the first user key at or after the target. The caller supplies a
    // user-key length within the persistent representation.
    [[nodiscard]] Status Seek(const ByteView& user_key);
    [[nodiscard]] Status Next();
    [[nodiscard]] Status Prev();

private:
    [[nodiscard]] bool BeforeLower(ByteView user_key) const noexcept;
    [[nodiscard]] bool AtOrPastUpper(ByteView user_key) const noexcept;
    [[nodiscard]] bool MatchesActivePrefix(ByteView user_key) const noexcept;
    [[nodiscard]] Status SeekInternal(ByteView target, bool use_active_prefix);
    [[nodiscard]] Status AdvanceForNext();
    [[nodiscard]] Result<bool> PositionBeforeCurrentUser();
    [[nodiscard]] Result<bool> IsCoveredByRangeDeletion(const InternalKeyView& entry);
    [[nodiscard]] Result<bool> ConsiderNextEntry(const InternalKeyView& entry, bool& skipping);
    [[nodiscard]] Result<bool> ConsiderPreviousEntry(const InternalKeyView& entry, ValueKind& kind);
    void FinishReverseScan(ValueKind kind);
    [[nodiscard]] Status FindNextUserEntry(bool skipping);
    [[nodiscard]] Status FindPrevUserEntry();
    [[nodiscard]] Status Fail(Error error);
    // Counts the entry's bytes toward the next sample.
    void CountRead(ByteView key, ByteView value);

    std::unique_ptr<InternalIterator> internal_;
    const Comparator* user_comparator_;
    SequenceNumber sequence_;
    // Moving forward, the internal iterator is at the entry that the iterator
    // yields. Moving backward, the iterator yields the saved key and value, and
    // the internal iterator is at an entry before that user key's entries, with
    // only invisible entries between them, or past the beginning.
    bool forward_ = true;
    bool valid_ = false;
    bool empty_range_ = false;
    std::string saved_key_;
    std::vector<std::byte> saved_value_;
    std::optional<std::vector<std::byte>> lower_bound_;
    std::optional<std::vector<std::byte>> upper_bound_;
    const PrefixExtractor* prefix_extractor_ = nullptr;
    std::vector<std::byte> active_prefix_;
    bool has_active_prefix_ = false;
    ReadSampling sampling_;
    RangeDeletionProbe range_del_probe_;
    // The bytes to read before the next sample, once the first entry drew it.
    std::optional<std::uint64_t> bytes_until_sample_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_DB_ITERATOR_H_
