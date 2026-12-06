#ifndef MODERN_LEVELDB_FORMAT_INTERNAL_KEY_H_
#define MODERN_LEVELDB_FORMAT_INTERNAL_KEY_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "base/coding_internal.h"
#include "format/internal_key_kernel.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

using SequenceNumber = std::uint64_t;

// History is encoded as user_key || fixed64((sequence << 8) | kind). The trailer
// holds a 56-bit sequence and an 8-bit kind. Comparison orders user keys ascending
// and numeric trailers descending, so a snapshot seek finds the newest visible entry.
// See docs/learning/02-bytes-and-formats.md and docs/learning/03-memory-and-mvcc.md.
inline constexpr SequenceNumber MaxSequenceNumber = MLDB_MAX_SEQUENCE_NUMBER;
inline constexpr std::size_t InternalKeyTrailerSize = MLDB_INTERNAL_KEY_TRAILER_SIZE;

enum class ValueKind : std::uint8_t {
    Deletion = MLDB_VALUE_KIND_DELETION,
    Value = MLDB_VALUE_KIND_VALUE,
    RangeDeletion = MLDB_VALUE_KIND_RANGE_DELETION,
};

inline constexpr ValueKind SeekValueKind = ValueKind::Value;

[[nodiscard]] constexpr bool IsValidValueKind(ValueKind kind) noexcept {
    return mldb_is_valid_value_kind(static_cast<std::uint8_t>(kind));
}

[[nodiscard]] constexpr bool ValueKindHasValuePayload(ValueKind kind) noexcept {
    return mldb_value_kind_has_payload(static_cast<std::uint8_t>(kind));
}

[[nodiscard]] constexpr ValueKind DecodeValueKind(std::byte encoded) noexcept {
    return static_cast<ValueKind>(std::to_integer<std::uint8_t>(encoded));
}

// Requires a present kind byte and advances past it.
[[nodiscard]] inline ValueKind ConsumeValueKindTrusted(ByteView& input) noexcept {
    const ValueKind kind = DecodeValueKind(input.front());
    input = input.subspan(1);
    return kind;
}

[[nodiscard]] constexpr std::uint64_t PackInternalKeyTrailer(SequenceNumber sequence,
                                                             ValueKind kind) noexcept {
    return mldb_pack_internal_key_trailer(sequence, static_cast<std::uint8_t>(kind));
}

[[nodiscard]] constexpr SequenceNumber DecodeInternalKeySequence(std::uint64_t trailer) noexcept {
    return mldb_decode_internal_key_sequence(trailer);
}

[[nodiscard]] constexpr ValueKind DecodeInternalKeyValueKind(std::uint64_t trailer) noexcept {
    return DecodeValueKind(static_cast<std::byte>(mldb_decode_internal_key_value_kind(trailer)));
}

// Requires a complete internal-key trailer.
[[nodiscard]] inline std::uint64_t DecodeInternalKeyTrailer(ByteView encoded) noexcept {
    return DecodeFixedTrusted<std::uint64_t>(encoded.last<InternalKeyTrailerSize>());
}

[[nodiscard]] inline ValueKind DecodeInternalKeyValueKind(ByteView encoded) noexcept {
    return DecodeInternalKeyValueKind(DecodeInternalKeyTrailer(encoded));
}

// Decoded view over borrowed encoded bytes; user_key never owns its storage.
struct InternalKeyView {
    ByteView user_key;
    SequenceNumber sequence;
    ValueKind kind;
};

[[nodiscard]] Result<InternalKeyView> ParseInternalKey(ByteView encoded);

// Requires enough output, a 56-bit sequence and a valid kind; advances past the key.
inline void EncodeInternalKeyTrusted(MutableByteView& output, ByteView user_key,
                                     SequenceNumber sequence, ValueKind kind) noexcept {
    std::ranges::copy(user_key, output.begin());
    output = output.subspan(user_key.size());
    EncodeFixedTrusted(
        std::span<std::byte, InternalKeyTrailerSize>(output.data(), InternalKeyTrailerSize),
        PackInternalKeyTrailer(sequence, kind));
    output = output.subspan(InternalKeyTrailerSize);
}

// Owns a seek target in both length-prefixed memtable and internal-key forms.
// Views borrow this object; reacquire them after a move (inline storage can relocate).
class LookupKey final {
public:
    // The user key follows the persistent uint32 length representation.
    [[nodiscard]] static Result<LookupKey> Create(const ByteView& user_key,
                                                  SequenceNumber sequence);
    // DatabaseEngine supplies a published sequence and practical user-key length.
    [[nodiscard]] static LookupKey CreateTrusted(const ByteView& user_key, SequenceNumber sequence);

    LookupKey(const LookupKey&) = delete;
    LookupKey& operator=(const LookupKey&) = delete;
    LookupKey(LookupKey&& source) noexcept;
    LookupKey& operator=(LookupKey&& source) noexcept;
    ~LookupKey() = default;

    [[nodiscard]] ByteView memtable_key() const noexcept;
    [[nodiscard]] ByteView internal_key() const noexcept;
    [[nodiscard]] ByteView user_key() const noexcept;

private:
    static constexpr std::size_t InlineCapacity = 200;

    LookupKey(std::size_t encoded_size, std::size_t prefix_size);

    [[nodiscard]] std::byte* data() noexcept;
    [[nodiscard]] const std::byte* data() const noexcept;
    void ResetToCanonicalEmpty() noexcept;
    void TransferStorageFrom(LookupKey& source) noexcept;
    void InitializeCanonicalEmpty() noexcept;

    std::array<std::byte, InlineCapacity> inline_storage_{};
    std::unique_ptr<std::byte[]> heap_storage_;
    std::size_t encoded_size_ = 0;
    std::size_t internal_key_offset_ = 0;
};

// Owns one version's encoded key. Views require live, unmoved owning storage.
class InternalKey final {
public:
    [[nodiscard]] static Result<InternalKey> Create(ByteView user_key, SequenceNumber sequence,
                                                    ValueKind kind);
    [[nodiscard]] static Result<InternalKey> Decode(ByteView encoded);

    InternalKey(const InternalKey&) = default;
    InternalKey& operator=(const InternalKey&) = default;
    InternalKey(InternalKey&&) noexcept = default;
    InternalKey& operator=(InternalKey&&) noexcept = default;
    ~InternalKey() = default;

    [[nodiscard]] ByteView encoded() const noexcept { return encoded_; }
    [[nodiscard]] ByteView user_key() const noexcept;
    [[nodiscard]] SequenceNumber sequence() const noexcept;
    [[nodiscard]] ValueKind kind() const noexcept;

private:
    explicit InternalKey(std::vector<std::byte> encoded) : encoded_(std::move(encoded)) {}

    [[nodiscard]] std::uint64_t trailer() const noexcept;
    std::vector<std::byte> encoded_;
};

class InternalKeyComparator final : public Comparator {
public:
    explicit InternalKeyComparator(const Comparator& user_comparator)
        : user_comparator_(user_comparator) {}
    InternalKeyComparator(Comparator&&) = delete;
    InternalKeyComparator(const Comparator&&) = delete;

    [[nodiscard]] int Compare(const ByteView& left, const ByteView& right) const noexcept override;
    // Both operands must contain a trailer. Encoders and checked read boundaries
    // establish this comparator domain; malformed bytes are errors, not sortable keys.
    [[nodiscard]] int Compare(const InternalKey& left, const InternalKey& right) const noexcept {
        return Compare(left.encoded(), right.encoded());
    }

    [[nodiscard]] std::string_view Name() const noexcept override;
    void FindShortestSeparator(std::vector<std::byte>& start, ByteView limit) const override;
    void FindShortSuccessor(std::vector<std::byte>& key) const override;

    [[nodiscard]] const Comparator& user_comparator() const noexcept { return user_comparator_; }

private:
    const Comparator& user_comparator_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_FORMAT_INTERNAL_KEY_H_
