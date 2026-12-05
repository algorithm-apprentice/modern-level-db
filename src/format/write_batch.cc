#include "format/write_batch.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "base/coding_internal.h"
#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {
constexpr std::size_t SequenceOffset = 0;
constexpr std::size_t CountOffset = sizeof(std::uint64_t);

namespace {

Status ValidateBatchRecord(ByteView& remaining) {
    if (remaining.empty()) {
        return std::unexpected(Error::Corruption("write batch count exceeds encoded records"));
    }

    const ValueKind kind = ConsumeValueKindTrusted(remaining);
    if (!IsValidValueKind(kind)) {
        return std::unexpected(Error::Corruption("write batch has an unknown value kind"));
    }

    Result<ByteView> key = ConsumeLengthPrefixed(remaining);
    if (!key.has_value()) {
        return std::unexpected(key.error());
    }
    if (ValueKindHasValuePayload(kind)) {
        Result<ByteView> value = ConsumeLengthPrefixed(remaining);
        if (!value.has_value()) {
            return std::unexpected(value.error());
        }
    }
    return {};
}

Status ValidateBatchRecords(ByteView remaining, std::uint32_t count) {
    for (std::uint32_t index = 0; index < count; ++index) {
        Status record = ValidateBatchRecord(remaining);
        if (!record.has_value()) {
            return std::unexpected(std::move(record).error());
        }
    }

    if (!remaining.empty()) {
        return std::unexpected(Error::Corruption("write batch has trailing bytes"));
    }

    return {};
}

std::size_t EncodedRecordSize(ValueKind kind, ByteView key, ByteView value) noexcept {
    const auto key_length = static_cast<std::uint32_t>(key.size());
    const auto value_length = static_cast<std::uint32_t>(value.size());
    return 1 + VarintLengthTrusted(key_length) + key.size() +
           (ValueKindHasValuePayload(kind) ? VarintLengthTrusted(value_length) + value.size() : 0);
}

void EncodeTrustedBatchRecord(MutableByteView& output, ValueKind kind, ByteView key,
                              ByteView value) noexcept {
    output.front() = static_cast<std::byte>(kind);
    output = output.subspan(1);
    EncodeLengthPrefixedTrusted(output, key);
    if (ValueKindHasValuePayload(kind)) {
        EncodeLengthPrefixedTrusted(output, value);
    }
}

}  // namespace

Result<WriteBatchReader> WriteBatchReader::Open(ByteView encoded) {
    if (encoded.size() < WriteBatchHeaderSize) {
        return std::unexpected(Error::Corruption("write batch is shorter than its header"));
    }

    const SequenceNumber sequence =
        DecodeFixed64(encoded.subspan<SequenceOffset, sizeof(SequenceNumber)>());
    const std::uint32_t count =
        DecodeFixed32(encoded.subspan<CountOffset, sizeof(std::uint32_t)>());

    // Validate everything once so iteration can decode borrowed records without
    // repeating recoverable checks. Mutating the backing bytes breaks this proof.
    Status records = ValidateBatchRecords(encoded.subspan(WriteBatchHeaderSize), count);
    if (!records.has_value()) {
        return std::unexpected(std::move(records).error());
    }
    return WriteBatchReader(encoded.subspan(WriteBatchHeaderSize), sequence, count);
}

WriteBatchReader WriteBatchReader::OpenTrusted(const EncodedWriteBatch& batch) noexcept {
    return WriteBatchReader(batch.encoded().subspan(WriteBatchHeaderSize), batch.sequence(),
                            batch.count());
}

WriteBatchReader WriteBatchReader::OpenTrusted(const EncodedWriteBatch& batch,
                                               SequenceNumber sequence) noexcept {
    return WriteBatchReader(batch.encoded().subspan(WriteBatchHeaderSize), sequence, batch.count());
}

std::optional<WriteBatchEntry> WriteBatchReader::Next() noexcept {
    if (index_ == count_) {
        return std::nullopt;
    }

    return ConsumeEntry();
}

// GCOVR_EXCL_START: GCC emits duplicate constructor ABI clones
EncodedWriteBatch::EncodedWriteBatch() noexcept : inline_size_(WriteBatchHeaderSize) {
    std::memset(inline_.data(), 0, WriteBatchHeaderSize);
}

EncodedWriteBatch::EncodedWriteBatch(const EncodedWriteBatch& source)
    : inline_size_(source.inline_size_), heap_(source.heap_) {
    if (!source.using_heap()) {
        std::memcpy(inline_.data(), source.inline_.data(), source.inline_size_);
    }
}

EncodedWriteBatch::EncodedWriteBatch(EncodedWriteBatch&& source) noexcept
    : inline_size_(source.inline_size_), heap_(std::move(source.heap_)) {
    if (!using_heap()) {
        std::memcpy(inline_.data(), source.inline_.data(), inline_size_);
    }
    source.heap_.clear();
    source.inline_size_ = WriteBatchHeaderSize;
    std::memset(source.inline_.data(), 0, WriteBatchHeaderSize);
}
// GCOVR_EXCL_STOP

EncodedWriteBatch& EncodedWriteBatch::operator=(const EncodedWriteBatch& source) {
    if (this != &source) {
        if (source.using_heap()) {
            heap_ = source.heap_;
            inline_size_ = WriteBatchHeaderSize;
        } else {
            heap_.clear();
            inline_size_ = source.inline_size_;
            std::memcpy(inline_.data(), source.inline_.data(), source.inline_size_);
        }
    }
    return *this;
}

EncodedWriteBatch& EncodedWriteBatch::operator=(EncodedWriteBatch&& source) noexcept {
    if (this != &source) {
        heap_ = std::move(source.heap_);
        inline_size_ = source.inline_size_;
        if (!using_heap()) {
            std::memcpy(inline_.data(), source.inline_.data(), inline_size_);
        }
        source.heap_.clear();
        source.inline_size_ = WriteBatchHeaderSize;
        std::memset(source.inline_.data(), 0, WriteBatchHeaderSize);
    }
    return *this;
}

void EncodedWriteBatch::Put(ByteView key, ByteView value) {
    AppendRecord(ValueKind::Value, key, value);
}

void EncodedWriteBatch::Delete(ByteView key) { AppendRecord(ValueKind::Deletion, key, {}); }

void EncodedWriteBatch::DeleteRange(ByteView begin, ByteView end) {
    AppendRecord(ValueKind::RangeDeletion, begin, end);
}

void EncodedWriteBatch::Append(const EncodedWriteBatch& source) {
    const std::uint32_t source_count = source.count();
    if (source_count == 0) {
        return;
    }

    const ByteView payload = source.encoded().subspan(WriteBatchHeaderSize);
    if (!using_heap() && payload.size() <= InlineCapacity - inline_size_) {
        std::memmove(inline_.data() + inline_size_, payload.data(), payload.size());
        inline_size_ += payload.size();
        SetCount(count() + source_count);
        return;
    }

    if (!using_heap()) {
        heap_.reserve(inline_size_ + payload.size());
        heap_.assign(inline_.data(), inline_size_);
    }
    if (source.using_heap()) {
        heap_.append(source.heap_, WriteBatchHeaderSize, std::string::npos);
    } else {
        heap_.append(source.inline_.data() + WriteBatchHeaderSize, payload.size());
    }
    SetCount(count() + source_count);
}

void EncodedWriteBatch::AppendRecord(ValueKind kind, ByteView key, ByteView value) {
    const std::size_t record_size = EncodedRecordSize(kind, key, value);
    if (!using_heap() && record_size <= InlineCapacity - inline_size_) {
        MutableByteView output =
            AsWritableBytes(std::span<char>(inline_.data() + inline_size_, record_size));
        EncodeTrustedBatchRecord(output, kind, key, value);
        inline_size_ += record_size;
        SetCount(count() + 1U);
        return;
    }

    if (!using_heap()) {
        heap_.reserve(inline_size_ + record_size);
        heap_.assign(inline_.data(), inline_size_);
    }
    const std::size_t old_size = heap_.size();
    heap_.resize_and_overwrite(old_size + record_size, [=](char* data, std::size_t) noexcept {
        MutableByteView output = AsWritableBytes(std::span<char>(data + old_size, record_size));
        EncodeTrustedBatchRecord(output, kind, key, value);
        return old_size + record_size;
    });
    SetCount(count() + 1U);
}

void EncodedWriteBatch::Clear() noexcept {
    if (using_heap()) {
        heap_.resize(WriteBatchHeaderSize);
        std::memset(heap_.data(), 0, WriteBatchHeaderSize);
    } else {
        inline_size_ = WriteBatchHeaderSize;
        std::memset(inline_.data(), 0, WriteBatchHeaderSize);
    }
}

}  // namespace modern_leveldb
