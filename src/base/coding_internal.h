#ifndef MODERN_LEVELDB_BASE_CODING_INTERNAL_H_
#define MODERN_LEVELDB_BASE_CODING_INTERNAL_H_

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

#include "base/coding_kernel.h"
#include "modern_leveldb/base/bytes.h"

namespace modern_leveldb {

// Requires a complete unsigned word in stable backing storage; alignment is unrestricted.
template <typename UInt, std::size_t Extent>
inline UInt DecodeFixedTrusted(std::span<const std::byte, Extent> input) noexcept {
    static_assert(std::is_unsigned_v<UInt>);
    static_assert(Extent == sizeof(UInt));
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(input.data());
    if constexpr (sizeof(UInt) == sizeof(std::uint32_t)) {
        return static_cast<UInt>(mldb_decode_fixed32(bytes));
    } else {
        static_assert(sizeof(UInt) == sizeof(std::uint64_t));
        return static_cast<UInt>(mldb_decode_fixed64(bytes));
    }
}

template <typename UInt, std::size_t Extent>
inline void EncodeFixedTrusted(std::span<std::byte, Extent> output, UInt value) noexcept {
    static_assert(std::is_unsigned_v<UInt>);
    static_assert(Extent == sizeof(UInt));
    auto* bytes = reinterpret_cast<std::uint8_t*>(output.data());
    if constexpr (sizeof(UInt) == sizeof(std::uint32_t)) {
        mldb_encode_fixed32(bytes, static_cast<std::uint32_t>(value));
    } else {
        static_assert(sizeof(UInt) == sizeof(std::uint64_t));
        mldb_encode_fixed64(bytes, static_cast<std::uint64_t>(value));
    }
}

// Requires a seven-bit payload and a shift within the unsigned result width.
template <typename UInt>
inline void FoldVarintPayload(UInt& value, unsigned int payload, std::size_t shift) noexcept {
    static_assert(std::is_unsigned_v<UInt>);
    value |= static_cast<UInt>(payload) << shift;
}

inline std::size_t VarintLengthTrusted(std::uint64_t value) noexcept {
    return mldb_varint_length_u64(value);
}

// Requires enough output for the canonical encoding and advances past it.
template <typename UInt>
inline void EncodeVarintTrusted(MutableByteView& output, UInt value) noexcept {
    static_assert(std::is_unsigned_v<UInt>);
    auto* out = reinterpret_cast<std::uint8_t*>(output.data());
    std::size_t written = 0;
    if constexpr (sizeof(UInt) == sizeof(std::uint32_t)) {
        written = mldb_encode_varint32(out, static_cast<std::uint32_t>(value));
    } else {
        static_assert(sizeof(UInt) == sizeof(std::uint64_t));
        written = mldb_encode_varint64(out, static_cast<std::uint64_t>(value));
    }
    output = output.subspan(written);
}

inline void EncodeVarint32Trusted(MutableByteView& output, std::uint32_t value) noexcept {
    EncodeVarintTrusted(output, value);
}
// Requires enough output for the uint32 length and payload, then advances past both.
inline void EncodeLengthPrefixedTrusted(MutableByteView& output, ByteView value) noexcept {
    EncodeVarint32Trusted(output, static_cast<std::uint32_t>(value.size()));
    std::ranges::copy(value, output.begin());
    output = output.subspan(value.size());
}

// Requires a complete varint terminating within the result width's maximum byte
// count, in stable backing storage. Checked decoders establish this domain once.
inline std::uint32_t ConsumeVarint32Trusted(const std::byte*& input) noexcept {
    const auto* cursor = reinterpret_cast<const std::uint8_t*>(input);
    const std::uint32_t value = mldb_consume_varint32_trusted(&cursor);
    input = reinterpret_cast<const std::byte*>(cursor);
    return value;
}

inline std::uint64_t ConsumeVarint64Trusted(const std::byte*& input) noexcept {
    const auto* cursor = reinterpret_cast<const std::uint8_t*>(input);
    const std::uint64_t value = mldb_consume_varint64_trusted(&cursor);
    input = reinterpret_cast<const std::byte*>(cursor);
    return value;
}

inline std::uint32_t ConsumeVarint32Trusted(ByteView& input) noexcept {
    const std::byte* const begin = input.data();
    const std::byte* cursor = begin;
    const std::uint32_t value = ConsumeVarint32Trusted(cursor);
    input = input.subspan(static_cast<std::size_t>(cursor - begin));
    return value;
}

inline ByteView ConsumeLengthPrefixedTrusted(const std::byte*& input) noexcept {
    const auto* cursor = reinterpret_cast<const std::uint8_t*>(input);
    const std::uint8_t* slice = nullptr;
    std::uint32_t length = 0;
    mldb_consume_length_prefixed_trusted(&cursor, &slice, &length);
    input = reinterpret_cast<const std::byte*>(cursor);
    return ByteView(reinterpret_cast<const std::byte*>(slice), length);
}

inline ByteView ConsumeLengthPrefixedTrusted(ByteView& input) noexcept {
    const std::uint32_t length = ConsumeVarint32Trusted(input);
    const ByteView value = input.first(length);
    input = input.subspan(length);
    return value;
}

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_BASE_CODING_INTERNAL_H_
