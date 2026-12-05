#ifndef MODERN_LEVELDB_FORMAT_WRITE_BATCH_H_
#define MODERN_LEVELDB_FORMAT_WRITE_BATCH_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "base/coding_internal.h"
#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

inline constexpr std::size_t WriteBatchHeaderSize = 12;

// fixed64(first_sequence) || fixed32(count) || ordered records. A Put record has
// a kind byte and length-prefixed key/value; Delete has only the key. Each record
// consumes the next sequence. Framing/checksums belong to the WAL, not this payload.
// See docs/learning/02-bytes-and-formats.md.
struct WriteBatchEntry {
    SequenceNumber sequence;
    ValueKind kind;
    ByteView key;
    ByteView value;
};

class EncodedWriteBatch;

class WriteBatchReader final {
public:
    // Validates the complete external representation before iteration: tags,
    // lengths, record count, and no trailing bytes. Like LevelDB, the batch
    // codec does not add a sequence-range policy. The reader and its entries
    // borrow the input, which must stay alive and unchanged.
    [[nodiscard]] static Result<WriteBatchReader> Open(ByteView encoded);
    // CommitGroup uses the owned batch's private encoding invariant instead of
    // rescanning disk bytes. The batch must remain alive and unchanged while read.
    [[nodiscard]] static WriteBatchReader OpenTrusted(const EncodedWriteBatch& batch) noexcept;
    // Same as OpenTrusted(batch) but overrides the starting sequence without mutating batch.
    [[nodiscard]] static WriteBatchReader OpenTrusted(const EncodedWriteBatch& batch,
                                                      SequenceNumber sequence) noexcept;

    WriteBatchReader(const WriteBatchReader&) = delete;
    WriteBatchReader& operator=(const WriteBatchReader&) = delete;
    WriteBatchReader(WriteBatchReader&&) noexcept = default;
    WriteBatchReader& operator=(WriteBatchReader&&) noexcept = default;
    ~WriteBatchReader() = default;

    [[nodiscard]] SequenceNumber sequence() const noexcept { return sequence_; }
    [[nodiscard]] std::uint32_t count() const noexcept { return count_; }
    [[nodiscard]] std::optional<WriteBatchEntry> Next() noexcept;

    // Advances before calling the consumer. Entry references last for that call;
    // copied views still borrow this reader's unchanged backing bytes.
    template <typename Consumer>
    void ForEachRemaining(Consumer&& consumer) {
        while (index_ != count_) {
            consumer(ConsumeEntry());
        }
    }

private:
    WriteBatchReader(ByteView records, SequenceNumber sequence, std::uint32_t count) noexcept
        : remaining_(records), sequence_(sequence), count_(count) {}

    WriteBatchEntry ConsumeEntry() noexcept {
        const ValueKind kind = ConsumeValueKindTrusted(remaining_);
        const ByteView key = ConsumeLengthPrefixedTrusted(remaining_);
        ByteView value;
        if (ValueKindHasValuePayload(kind)) {
            value = ConsumeLengthPrefixedTrusted(remaining_);
        }
        const SequenceNumber sequence = sequence_ + index_;
        ++index_;
        return {.sequence = sequence, .kind = kind, .key = key, .value = value};
    }

    ByteView remaining_;
    SequenceNumber sequence_;
    std::uint32_t count_;
    std::uint32_t index_ = 0;
};

// Owns bytes whose mutators preserve the record encoding and fixed32 count for
// practical caller-provided lengths. The write queue assigns a valid hidden
// starting sequence at the commit boundary and restores it before returning.
class EncodedWriteBatch final {
public:
    EncodedWriteBatch() noexcept;

    EncodedWriteBatch(const EncodedWriteBatch& source);
    EncodedWriteBatch& operator=(const EncodedWriteBatch& source);
    EncodedWriteBatch(EncodedWriteBatch&& source) noexcept;
    EncodedWriteBatch& operator=(EncodedWriteBatch&& source) noexcept;
    ~EncodedWriteBatch() = default;

    // Inputs are copied and must not refer to this batch's private encoding.
    void Put(ByteView key, ByteView value);
    void Delete(ByteView key);
    void DeleteRange(ByteView begin, ByteView end);
    void Append(const EncodedWriteBatch& source);
    // Stores the caller-reserved starting sequence without an exhaustion policy.
    void SetSequence(SequenceNumber sequence) noexcept {
        EncodeFixedTrusted(writable_bytes().first<sizeof(SequenceNumber)>(), sequence);
    }
    void Clear() noexcept;

    [[nodiscard]] SequenceNumber sequence() const noexcept {
        return DecodeFixedTrusted<SequenceNumber>(encoded().first<sizeof(SequenceNumber)>());
    }
    [[nodiscard]] std::uint32_t count() const noexcept {
        return DecodeFixedTrusted<std::uint32_t>(
            encoded().subspan<sizeof(SequenceNumber), sizeof(std::uint32_t)>());
    }
    [[nodiscard]] ByteView encoded() const noexcept {
        if (using_heap()) {
            return AsBytes(heap_);
        }
        return AsBytes(std::string_view(inline_.data(), inline_size_));
    }

private:
    static constexpr std::size_t InlineCapacity = 256;

    [[nodiscard]] bool using_heap() const noexcept { return !heap_.empty(); }
    [[nodiscard]] MutableByteView writable_bytes() noexcept {
        if (using_heap()) {
            return AsWritableBytes(std::span<char>(heap_.data(), heap_.size()));
        }
        return AsWritableBytes(std::span<char>(inline_.data(), inline_size_));
    }
    void AppendRecord(ValueKind kind, ByteView key, ByteView value);
    void SetCount(std::uint32_t count) noexcept {
        EncodeFixedTrusted(writable_bytes().subspan<sizeof(SequenceNumber), sizeof(std::uint32_t)>(),
                           count);
    }

    std::array<char, InlineCapacity> inline_;
    std::size_t inline_size_ = WriteBatchHeaderSize;
    std::string heap_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_FORMAT_WRITE_BATCH_H_
