#include "modern_leveldb/base/coding.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <source_location>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/coding_internal.h"
#include "base/coding_kernel.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {
namespace {

template <typename UInt>
void AppendFixed(std::vector<std::byte>& output, UInt value) {
    static_assert(std::is_unsigned_v<UInt>);
    std::array<std::byte, sizeof(UInt)> encoded;
    EncodeFixedTrusted(std::span(encoded), value);
    output.insert(output.end(), encoded.begin(), encoded.end());
}

template <typename UInt>
[[nodiscard]] Result<UInt> ConsumeFixed(ByteView& input, const char* truncated_message) {
    static_assert(std::is_unsigned_v<UInt>);
    constexpr std::size_t EncodedSize = sizeof(UInt);
    if (input.size() < EncodedSize) {
        return std::unexpected(Error::Corruption(truncated_message));
    }

    const UInt value = DecodeFixedTrusted<UInt>(input.first<EncodedSize>());
    input = input.subspan(EncodedSize);
    return value;
}

template <typename UInt>
bool EncodeVarint(MutableByteView& output, UInt value) noexcept {
    static_assert(std::is_unsigned_v<UInt>);
    if (output.size() < VarintLengthTrusted(value)) {
        return false;
    }
    EncodeVarintTrusted(output, value);
    return true;
}

template <typename UInt>
void AppendVarintWithSize(std::vector<std::byte>& output, UInt value, std::size_t encoded_size) {
    static_assert(std::is_unsigned_v<UInt>);
    const std::size_t old_size = output.size();
    output.resize(old_size + encoded_size);
    MutableByteView remaining(output.data() + old_size, output.size() - old_size);
    EncodeVarintTrusted(remaining, value);
}

template <typename UInt>
void AppendVarint(std::vector<std::byte>& output, UInt value) {
    AppendVarintWithSize(output, value, VarintLength(value));
}

[[nodiscard]] Error ConsumeVarintError(mldb_coding_status status) {
    if (status == MLDB_CODING_TRUNCATED) {
        return Error::Corruption("truncated varint");
    }
    return Error::Corruption("varint overflow");
}

template <typename UInt>
[[nodiscard]] Result<UInt> ConsumeVarint(ByteView& input) {
    static_assert(std::is_unsigned_v<UInt>);
    const auto* ptr = reinterpret_cast<const std::uint8_t*>(input.data());
    std::size_t size = input.size();
    UInt value = 0;
    mldb_coding_status st = MLDB_CODING_OK;
    if constexpr (sizeof(UInt) == sizeof(std::uint32_t)) {
        std::uint32_t out = 0;
        st = mldb_consume_varint32(&ptr, &size, &out);
        value = static_cast<UInt>(out);
    } else {
        static_assert(sizeof(UInt) == sizeof(std::uint64_t));
        std::uint64_t out = 0;
        st = mldb_consume_varint64(&ptr, &size, &out);
        value = static_cast<UInt>(out);
    }
    if (st != MLDB_CODING_OK) {
        return std::unexpected(ConsumeVarintError(st));
    }
    input = ByteView(reinterpret_cast<const std::byte*>(ptr), size);
    return value;
}

}  // namespace

void EncodeFixed32(std::span<std::byte, sizeof(std::uint32_t)> output,
                   std::uint32_t value) noexcept {
    EncodeFixedTrusted(output, value);
}

void EncodeFixed64(std::span<std::byte, sizeof(std::uint64_t)> output,
                   std::uint64_t value) noexcept {
    EncodeFixedTrusted(output, value);
}

std::uint32_t DecodeFixed32(std::span<const std::byte, sizeof(std::uint32_t)> input) noexcept {
    return DecodeFixedTrusted<std::uint32_t>(input);
}

std::uint64_t DecodeFixed64(std::span<const std::byte, sizeof(std::uint64_t)> input) noexcept {
    return DecodeFixedTrusted<std::uint64_t>(input);
}

void AppendFixed32(std::vector<std::byte>& output, std::uint32_t value) {
    AppendFixed(output, value);
}

void AppendFixed64(std::vector<std::byte>& output, std::uint64_t value) {
    AppendFixed(output, value);
}

Result<std::uint32_t> ConsumeFixed32(ByteView& input) {
    return ConsumeFixed<std::uint32_t>(input, "truncated fixed32");
}

Result<std::uint64_t> ConsumeFixed64(ByteView& input) {
    return ConsumeFixed<std::uint64_t>(input, "truncated fixed64");
}

void AppendVarint32(std::vector<std::byte>& output, std::uint32_t value) {
    AppendVarint(output, value);
}

void AppendVarint64(std::vector<std::byte>& output, std::uint64_t value) {
    AppendVarint(output, value);
}

bool EncodeVarint32(MutableByteView& output, std::uint32_t value) noexcept {
    return EncodeVarint(output, value);
}

Result<std::uint32_t> ConsumeVarint32(ByteView& input) {
    return ConsumeVarint<std::uint32_t>(input);
}

Result<std::uint64_t> ConsumeVarint64(ByteView& input) {
    return ConsumeVarint<std::uint64_t>(input);
}

void AppendLengthPrefixed(std::vector<std::byte>& output, ByteView value) {
    const auto length = static_cast<std::uint32_t>(value.size());
    const std::size_t prefix_size = VarintLength(length);
    const std::size_t old_size = output.size();
    output.resize(old_size + prefix_size + value.size());

    MutableByteView remaining(output.data() + old_size, output.size() - old_size);
    EncodeLengthPrefixedTrusted(remaining, value);
}

Result<ByteView> ConsumeLengthPrefixed(ByteView& input) {
    const auto* ptr = reinterpret_cast<const std::uint8_t*>(input.data());
    std::size_t size = input.size();
    const std::uint8_t* payload = nullptr;
    std::size_t payload_len = 0;
    const mldb_coding_status st = mldb_consume_length_prefixed(&ptr, &size, &payload, &payload_len);
    if (st == MLDB_CODING_TRUNCATED_PAYLOAD) {
        return std::unexpected(Error::Corruption("truncated length-prefixed value"));
    }
    if (st != MLDB_CODING_OK) {
        return std::unexpected(ConsumeVarintError(st));
    }
    input = ByteView(reinterpret_cast<const std::byte*>(ptr), size);
    return ByteView(reinterpret_cast<const std::byte*>(payload), payload_len);
}

std::size_t VarintLength(std::uint64_t value) noexcept { return VarintLengthTrusted(value); }

}  // namespace modern_leveldb
