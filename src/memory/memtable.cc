#include "memory/memtable.h"

#include <cstddef>
#include <cstdint>

#include "base/coding_internal.h"
#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {
namespace {

// Private packed-record codec for MemTable storage. Shared length-prefix and
// internal-key primitives stay in base/format; this representation has no
// consumer outside MemTable and its SkipList comparator/iterator.
struct MemTableEntryView {
    ByteView internal_key;
    ByteView value;
};

bool MatchesMemTableUserKey(const Comparator& comparator, ByteView internal_key,
                            ByteView user_key) noexcept {
    const ByteView candidate_user_key =
        internal_key.first(internal_key.size() - InternalKeyTrailerSize);
    return comparator.Compare(candidate_user_key, user_key) == 0;
}

MemTableLookup ClassifyMemTableEntry(const MemTableEntryView& entry) noexcept {
    if (DecodeInternalKeyValueKind(entry.internal_key) == ValueKind::Deletion) {
        return {
            .kind = MemTableLookupKind::Deletion,
            .value = {},
        };
    }
    return {
        .kind = MemTableLookupKind::Value,
        .value = entry.value,
    };
}

ByteView DecodeMemTableInternalKey(const std::byte* entry) noexcept {
    return ConsumeLengthPrefixedTrusted(entry);
}

MemTableEntryView DecodeMemTableEntry(const std::byte* entry) noexcept {
    const ByteView internal_key = ConsumeLengthPrefixedTrusted(entry);
    const ByteView value = ConsumeLengthPrefixedTrusted(entry);
    return {
        .internal_key = internal_key,
        .value = value,
    };
}

std::size_t EncodedMemTableEntrySize(ByteView key, ByteView value) noexcept {
    const std::size_t internal_key_size = key.size() + InternalKeyTrailerSize;
    return VarintLengthTrusted(static_cast<std::uint32_t>(internal_key_size)) + internal_key_size +
           VarintLengthTrusted(static_cast<std::uint32_t>(value.size())) + value.size();
}

const std::byte* EncodeMemTableEntry(Arena& arena, SequenceNumber sequence, ValueKind kind,
                                     ByteView key, ByteView value, std::size_t encoded_size,
                                     bool concurrent) {
    std::byte* storage =
        concurrent ? arena.AllocateConcurrent(encoded_size) : arena.Allocate(encoded_size);
    MutableByteView output(storage, encoded_size);
    const std::byte* const entry = output.data();
    const std::size_t internal_key_size = key.size() + InternalKeyTrailerSize;
    EncodeVarint32Trusted(output, static_cast<std::uint32_t>(internal_key_size));

    EncodeInternalKeyTrusted(output, key, sequence, kind);

    EncodeLengthPrefixedTrusted(output, value);
    return entry;
}

}  // namespace

MemTable::MemTable(const Comparator& user_comparator)
    : entry_comparator_(user_comparator), table_(entry_comparator_, arena_) {}

void MemTable::AddRangeDeletion(SequenceNumber sequence, ByteView begin, ByteView end) {
    if (entry_comparator_.user_comparator().Compare(begin, end) >= 0) {
        return;
    }
    const std::size_t charge = begin.size() + end.size() + sizeof(RangeTombstone);
    {
        const std::lock_guard lock(range_del_mutex_);
        range_tombstones_.push_back({.start = std::vector<std::byte>(begin.begin(), begin.end()),
                                     .end = std::vector<std::byte>(end.begin(), end.end()),
                                     .sequence = sequence});
        range_tombstone_cache_.reset();
    }
    range_del_bytes_.fetch_add(charge, std::memory_order_relaxed);
    has_range_deletions_.store(true, std::memory_order_release);
}

std::shared_ptr<const FragmentedRangeTombstoneList> MemTable::GetRangeTombstoneList() const {
    if (!has_range_deletions_.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const std::lock_guard lock(range_del_mutex_);
    if (range_tombstone_cache_ == nullptr) {
        range_tombstone_cache_ = std::make_shared<FragmentedRangeTombstoneList>(
            range_tombstones_, entry_comparator_.user_comparator());
    }
    return range_tombstone_cache_;
}

void MemTable::Add(SequenceNumber sequence, ValueKind kind, ByteView key, ByteView value) {
    if (kind == ValueKind::RangeDeletion) {
        AddRangeDeletion(sequence, key, value);
        return;
    }
    const std::byte* const entry = EncodeMemTableEntry(
        arena_, sequence, kind, key, value, EncodedMemTableEntrySize(key, value), false);
    table_.Insert(entry);
}

void MemTable::AddConcurrent(SequenceNumber sequence, ValueKind kind, ByteView key,
                             ByteView value) {
    if (kind == ValueKind::RangeDeletion) {
        AddRangeDeletion(sequence, key, value);
        return;
    }
    const std::byte* const entry = EncodeMemTableEntry(
        arena_, sequence, kind, key, value, EncodedMemTableEntrySize(key, value), true);
    table_.InsertConcurrently(entry);
}

MemTableLookup MemTable::Lookup(const LookupKey& key) const {
    SequenceNumber tomb_seq = 0;
    if (has_range_deletions_.load(std::memory_order_acquire)) {
        const SequenceNumber snapshot =
            DecodeInternalKeySequence(DecodeInternalKeyTrailer(key.internal_key()));
        const auto tombstones = GetRangeTombstoneList();
        tomb_seq = tombstones->MaxCoveringTombstoneSeq(key.user_key(), snapshot);
    }

    // Descending sequence order skips versions newer than the lookup's sequence.
    // A lower-bound result still needs equality on the user-key portion.
    Table::Iterator iterator(table_);
    iterator.Seek(key.internal_key());
    if (iterator.valid()) {
        const MemTableEntryView entry = DecodeMemTableEntry(iterator.entry());
        if (MatchesMemTableUserKey(entry_comparator_.user_comparator(), entry.internal_key,
                                   key.user_key())) {
            const SequenceNumber entry_seq =
                DecodeInternalKeySequence(DecodeInternalKeyTrailer(entry.internal_key));
            if (tomb_seq > entry_seq) {
                return {.kind = MemTableLookupKind::Deletion, .value = {}};
            }
            return ClassifyMemTableEntry(entry);
        }
    }
    if (tomb_seq > 0) {
        return {.kind = MemTableLookupKind::Deletion, .value = {}};
    }
    return {};
}

int MemTable::EntryComparator::operator()(const std::byte* left,
                                          const std::byte* right) const noexcept {
    return (*this)(left, DecodeMemTableInternalKey(right));
}

int MemTable::EntryComparator::operator()(const std::byte* left,
                                          const ByteView& right) const noexcept {
    return internal_comparator.Compare(DecodeMemTableInternalKey(left), right);
}

MemTable::Iterator::Iterator(const MemTable& table) noexcept : iterator_(table.table_) {}

ByteView MemTable::Iterator::key() const {
    return DecodeMemTableEntry(iterator_.entry()).internal_key;
}

ByteView MemTable::Iterator::value() const { return DecodeMemTableEntry(iterator_.entry()).value; }

void MemTable::Iterator::Seek(const ByteView& internal_key) { iterator_.Seek(internal_key); }

}  // namespace modern_leveldb
