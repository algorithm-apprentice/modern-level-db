#ifndef MODERN_LEVELDB_ENGINE_INTERNAL_ITERATOR_H_
#define MODERN_LEVELDB_ENGINE_INTERNAL_ITERATOR_H_

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

// Iterates internal keys and their values in a comparator's order. A new
// iterator is not positioned. Seek requires a valid, uint32-representable
// internal key and finds the first entry at or after the target. key() and
// value() require a valid position and remain valid until the iterator moves;
// Next and Prev require a valid position. A failed move leaves the iterator
// invalid, and the next seek starts over.
class InternalIterator {
public:
    InternalIterator(const InternalIterator&) = delete;
    InternalIterator& operator=(const InternalIterator&) = delete;
    InternalIterator(InternalIterator&&) = delete;
    InternalIterator& operator=(InternalIterator&&) = delete;
    virtual ~InternalIterator() = default;

    [[nodiscard]] virtual bool valid() const noexcept = 0;
    [[nodiscard]] virtual ByteView key() const noexcept = 0;
    [[nodiscard]] virtual ByteView value() const noexcept = 0;

    [[nodiscard]] virtual Status SeekToFirst() = 0;
    [[nodiscard]] virtual Status SeekToLast() = 0;
    [[nodiscard]] virtual Status Seek(const ByteView& target) = 0;
    // Like Seek, but allows table-backed iterators to skip tables whose prefix
    // Bloom filter proves no key has `prefix`. Precondition: target's user key
    // is in the database PrefixExtractor's domain and transforms to `prefix`,
    // and callers only observe entries sharing `prefix`. Defaults to Seek(target).
    [[nodiscard]] virtual Status SeekPrefix(const ByteView& target, const ByteView& prefix) {
        static_cast<void>(prefix);
        return Seek(target);
    }
    [[nodiscard]] virtual Status Next() = 0;
    [[nodiscard]] virtual Status Prev() = 0;

protected:
    InternalIterator() = default;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_INTERNAL_ITERATOR_H_
