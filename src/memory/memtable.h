#ifndef MODERN_LEVELDB_MEMORY_MEMTABLE_H_
#define MODERN_LEVELDB_MEMORY_MEMTABLE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "format/internal_key.h"
#include "format/range_tombstone.h"
#include "memory/arena.h"
#include "memory/skiplist.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

enum class MemTableLookupKind {
    Missing,
    Value,
    Deletion,
};

// Missing permits looking in older sources; Deletion decides absence and prevents
// an older value from resurfacing. A Value view borrows the memtable's arena.
struct MemTableLookup {
    MemTableLookupKind kind = MemTableLookupKind::Missing;
    ByteView value;
};

// Stores immutable versioned entries in an arena-backed skip list. One serialized
// writer can publish entries while readers traverse; sequence filtering controls
// visibility. The user comparator must outlive the table; the table must outlive
// readers and iterators.
// See docs/learning/03-memory-and-mvcc.md.
class MemTable final {
private:
    // Composes internal-key ordering with the packed-entry representation consumed
    // by the SkipList. The owned internal comparator carries the single borrowed
    // user-comparator reference.
    struct EntryComparator {
        explicit EntryComparator(const Comparator& user_comparator)
            : internal_comparator(user_comparator) {}

        [[nodiscard]] int operator()(const std::byte* left, const std::byte* right) const noexcept;
        [[nodiscard]] int operator()(const std::byte* left, const ByteView& right) const noexcept;
        [[nodiscard]] const Comparator& user_comparator() const noexcept {
            return internal_comparator.user_comparator();
        }

        InternalKeyComparator internal_comparator;
    };

    using Table = SkipList<const std::byte*, EntryComparator>;

public:
    explicit MemTable(const Comparator& user_comparator);
    MemTable(Comparator&&) = delete;
    MemTable(const Comparator&&) = delete;

    MemTable(const MemTable&) = delete;
    MemTable& operator=(const MemTable&) = delete;
    MemTable(MemTable&&) = delete;
    MemTable& operator=(MemTable&&) = delete;
    ~MemTable() = default;

    // Requires a validated batch entry with representable lengths, a reserved
    // sequence, a supported kind, and a unique internal key.
    void Add(SequenceNumber sequence, ValueKind kind, ByteView key, ByteView value);
    // Thread-safe concurrent insertion for multi-writer memtable commits.
    void AddConcurrent(SequenceNumber sequence, ValueKind kind, ByteView key, ByteView value);
    [[nodiscard]] MemTableLookup Lookup(const LookupKey& key) const;
    [[nodiscard]] bool has_range_deletions() const noexcept {
        return has_range_deletions_.load(std::memory_order_acquire);
    }
    // Returns an immutable fragmented snapshot of all range tombstones currently
    // in this memtable, or nullptr if none have been added.
    [[nodiscard]] std::shared_ptr<const FragmentedRangeTombstoneList> GetRangeTombstoneList() const;
    [[nodiscard]] std::size_t memory_usage() const noexcept {
        return arena_.memory_usage() + range_del_bytes_.load(std::memory_order_relaxed);
    }

    // Borrowing counter, not a shared owner. The engine retains a rotated table
    // while these pins exist; other callers must keep the table alive themselves.
    class ReadPin final {
    public:
        ReadPin(const ReadPin&) = delete;
        ReadPin& operator=(const ReadPin&) = delete;
        ReadPin(ReadPin&& source) noexcept;
        ReadPin& operator=(ReadPin&&) = delete;
        ~ReadPin();

        [[nodiscard]] const MemTable& value() const noexcept;

    private:
        friend class MemTable;

        explicit ReadPin(const MemTable& table) noexcept;

        const MemTable* table_ = nullptr;
    };

    // The caller externally synchronizes pin creation, observation, and destruction.
    [[nodiscard]] ReadPin PinRead() const noexcept { return ReadPin(*this); }
    [[nodiscard]] bool has_read_pins() const noexcept { return read_pins_ != 0; }

    class Iterator final {
    public:
        explicit Iterator(const MemTable& table) noexcept;

        Iterator(const Iterator&) = delete;
        Iterator& operator=(const Iterator&) = delete;
        Iterator(Iterator&&) = delete;
        Iterator& operator=(Iterator&&) = delete;
        ~Iterator() = default;

        [[nodiscard]] bool valid() const noexcept { return iterator_.valid(); }
        [[nodiscard]] ByteView key() const;
        [[nodiscard]] ByteView value() const;
        void Next() { iterator_.Next(); }
        void Prev() { iterator_.Prev(); }
        // Requires a valid internally constructed internal key.
        void Seek(const ByteView& internal_key);
        void SeekToFirst() { iterator_.SeekToFirst(); }
        void SeekToLast() { iterator_.SeekToLast(); }

    private:
        Table::Iterator iterator_;
    };

private:
    void AddRangeDeletion(SequenceNumber sequence, ByteView begin, ByteView end);

    EntryComparator entry_comparator_;
    Arena arena_;
    Table table_;
    std::atomic<bool> has_range_deletions_{false};
    std::atomic<std::size_t> range_del_bytes_{0};
    mutable std::mutex range_del_mutex_;
    std::vector<RangeTombstone> range_tombstones_;
    mutable std::shared_ptr<const FragmentedRangeTombstoneList> range_tombstone_cache_;
    mutable std::size_t read_pins_ = 0;
};

inline MemTable::ReadPin::ReadPin(const MemTable& table) noexcept : table_(&table) {
    ++table_->read_pins_;
}

inline MemTable::ReadPin::ReadPin(ReadPin&& source) noexcept
    : table_(std::exchange(source.table_, nullptr)) {}

inline MemTable::ReadPin::~ReadPin() {
    if (table_ != nullptr) {
        --table_->read_pins_;
    }
}

inline const MemTable& MemTable::ReadPin::value() const noexcept { return *table_; }

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_MEMORY_MEMTABLE_H_
