#include "table/compression.h"

#include <snappy.h>
#include <zstd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

// GCOVR_EXCL_START: GCC emits duplicate constructor ABI clones
DecodedBlockBytes::DecodedBlockBytes(std::unique_ptr<std::byte[]> bytes,
                                     std::size_t length) noexcept
    : data(std::move(bytes)), size(length) {}

DecodedBlockBytes::DecodedBlockBytes(DecodedBlockBytes&& other) noexcept
    : data(std::move(other.data)), size(std::exchange(other.size, 0)) {}
// GCOVR_EXCL_STOP

ZstdCompressionContext::ZstdCompressionContext(ZstdCompressionContext&& other) noexcept
    : context_(std::exchange(other.context_, nullptr)) {}

ZstdCompressionContext& ZstdCompressionContext::operator=(ZstdCompressionContext&& other) noexcept {
    if (this != &other) {
        Reset();
        context_ = std::exchange(other.context_, nullptr);
    }
    return *this;
}

ZstdCompressionContext::~ZstdCompressionContext() { Reset(); }

void* ZstdCompressionContext::Acquire() noexcept {
    if (context_ == nullptr) {
        context_ = ZSTD_createCCtx();
    }
    return context_;
}

void ZstdCompressionContext::Reset() noexcept {
    if (context_ != nullptr) {
        static_cast<void>(ZSTD_freeCCtx(static_cast<ZSTD_CCtx*>(context_)));
        context_ = nullptr;
    }
}

namespace {

class ZstdDecompressionContext final {
public:
    ZstdDecompressionContext() noexcept = default;
    ZstdDecompressionContext(const ZstdDecompressionContext&) = delete;
    ZstdDecompressionContext& operator=(const ZstdDecompressionContext&) = delete;
    ~ZstdDecompressionContext() {
        if (context_ != nullptr) {
            static_cast<void>(ZSTD_freeDCtx(context_));
        }
    }

    [[nodiscard]] ZSTD_DCtx* Acquire() noexcept {
        if (context_ == nullptr) {
            context_ = ZSTD_createDCtx();
        }
        return context_;
    }

private:
    ZSTD_DCtx* context_ = nullptr;
};

ZSTD_DCtx* ThreadLocalZstdDCtx() noexcept {
    thread_local ZstdDecompressionContext context;
    return context.Acquire();
}

constexpr std::size_t MaxBlockSize = std::numeric_limits<std::uint32_t>::max();
constexpr std::size_t MaxDecodedSize = std::min(MaxBlockSize, std::vector<std::byte>{}.max_size());

Error CorruptCompression(const char* message) { return Error::Corruption(message); }

bool PrepareOutput(std::size_t size, std::vector<std::byte>& output) {
    if (size > std::min(MaxBlockSize, output.max_size())) {
        return false;
    }
    output.resize(size);
    return true;
}

bool CompressSnappyBlock(ByteView raw, std::vector<std::byte>& scratch) {
    const std::size_t bound = snappy::MaxCompressedLength(raw.size());
    if (!PrepareOutput(bound, scratch)) {
        return false;
    }
    std::size_t compressed_size = bound;
    snappy::RawCompress(reinterpret_cast<const char*>(raw.data()), raw.size(),
                        reinterpret_cast<char*>(scratch.data()), &compressed_size);
    scratch.resize(compressed_size);
    return true;
}

bool CompressZstdBlock(ByteView raw, int zstd_level, std::vector<std::byte>& scratch,
                       ZstdCompressionContext* zstd_context) {
    const std::size_t bound = ZSTD_compressBound(raw.size());
    if (ZSTD_isError(bound) != 0U || !PrepareOutput(bound, scratch)) {
        scratch.clear();
        return false;
    }
    ZSTD_CCtx* const context =
        zstd_context != nullptr ? static_cast<ZSTD_CCtx*>(zstd_context->Acquire()) : nullptr;
    const std::size_t compressed_size =
        context != nullptr ? ZSTD_compressCCtx(context, scratch.data(), scratch.size(), raw.data(),
                                               raw.size(), zstd_level)
                           : ZSTD_compress(scratch.data(), scratch.size(), raw.data(), raw.size(),
                                           zstd_level);
    if (ZSTD_isError(compressed_size) != 0U) {
        scratch.clear();
        return false;
    }
    scratch.resize(compressed_size);
    return true;
}

Result<DecodedBlockBytes> DecompressSnappyBlock(ByteView stored) {
    std::size_t uncompressed_size = 0;
    if (!snappy::GetUncompressedLength(reinterpret_cast<const char*>(stored.data()), stored.size(),
                                       &uncompressed_size)) {
        return std::unexpected(CorruptCompression("compressed Snappy block has an invalid length"));
    }
    if (uncompressed_size > MaxDecodedSize) {
        return std::unexpected(CorruptCompression("compressed Snappy block is too large"));
    }
    std::unique_ptr<std::byte[]> output;
    if (uncompressed_size != 0) {
        output = std::make_unique_for_overwrite<std::byte[]>(uncompressed_size);
    }
    char empty_output = '\0';
    char* const destination =
        uncompressed_size == 0 ? &empty_output : reinterpret_cast<char*>(output.get());
    if (!snappy::RawUncompress(reinterpret_cast<const char*>(stored.data()), stored.size(),
                               destination)) {
        return std::unexpected(CorruptCompression("compressed Snappy block has invalid contents"));
    }
    return DecodedBlockBytes(std::move(output), uncompressed_size);
}

Result<DecodedBlockBytes> DecompressZstdBlock(ByteView stored) {
    const unsigned long long declared = ZSTD_getFrameContentSize(stored.data(), stored.size());
    // The two Zstd error sentinels also exceed the block-size bound.
    static_assert(ZSTD_CONTENTSIZE_ERROR > MaxBlockSize && ZSTD_CONTENTSIZE_UNKNOWN > MaxBlockSize);
    if (declared == 0 || declared > MaxDecodedSize) {
        return std::unexpected(CorruptCompression("compressed Zstd block has an invalid size"));
    }
    const auto size = static_cast<std::size_t>(declared);
    auto output = std::make_unique_for_overwrite<std::byte[]>(size);
    ZSTD_DCtx* const context = ThreadLocalZstdDCtx();
    const std::size_t actual =
        context != nullptr
            ? ZSTD_decompressDCtx(context, output.get(), size, stored.data(), stored.size())
            : ZSTD_decompress(output.get(), size, stored.data(), stored.size());
    if (ZSTD_isError(actual) != 0U || actual != size) {
        return std::unexpected(CorruptCompression("compressed Zstd block has invalid contents"));
    }
    return DecodedBlockBytes(std::move(output), size);
}

}  // namespace

Status ValidateCompressionOptions(BlockCompression type, int zstd_level) {
    if (type == BlockCompression::None || type == BlockCompression::Snappy) {
        return {};
    }
    if (type != BlockCompression::Zstd) {
        return std::unexpected(Error::InvalidArgument("compression type is invalid"));
    }
    if (zstd_level < MinZstdCompressionLevel || zstd_level > MaxZstdCompressionLevel) {
        return std::unexpected(
            Error::InvalidArgument("Zstd compression level is outside [-5, 22]"));
    }
    return {};
}

bool TryCompressBlock(ByteView raw, BlockCompression requested, int zstd_level,
                      std::vector<std::byte>& scratch, ZstdCompressionContext* zstd_context) {
    scratch.clear();
    if (raw.empty()) {
        return false;
    }

    switch (requested) {
        case BlockCompression::None:
            return false;
        case BlockCompression::Snappy:
            if (!CompressSnappyBlock(raw, scratch)) {
                return false;
            }
            break;
        case BlockCompression::Zstd:
            if (!CompressZstdBlock(raw, zstd_level, scratch, zstd_context)) {
                return false;
            }
            break;
        default:
            return false;
    }

    if (!CompressionIsWorthwhile(raw.size(), scratch.size())) {
        scratch.clear();
        return false;
    }
    return true;
}

Result<DecodedBlockBytes> DecompressBlock(ByteView stored, BlockCompression type) {
    if (type == BlockCompression::Snappy) {
        return DecompressSnappyBlock(stored);
    }

    if (type == BlockCompression::Zstd) {
        return DecompressZstdBlock(stored);
    }

    return std::unexpected(CorruptCompression("block has an invalid compression type"));
}

}  // namespace modern_leveldb
