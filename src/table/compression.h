#ifndef MODERN_LEVELDB_TABLE_COMPRESSION_H_
#define MODERN_LEVELDB_TABLE_COMPRESSION_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

enum class BlockCompression : std::uint8_t {
    None = 0,
    Snappy = 1,
    Zstd = 2,
};

inline constexpr int MinZstdCompressionLevel = -5;
inline constexpr int MaxZstdCompressionLevel = 22;

// Owns fully initialized decoded bytes. Moving preserves their address and
// leaves the source empty. A null pointer requires size zero.
struct DecodedBlockBytes final {
    std::unique_ptr<std::byte[]> data;
    std::size_t size;

    DecodedBlockBytes(std::unique_ptr<std::byte[]> bytes, std::size_t length) noexcept;
    DecodedBlockBytes(const DecodedBlockBytes&) = delete;
    DecodedBlockBytes& operator=(const DecodedBlockBytes&) = delete;
    DecodedBlockBytes(DecodedBlockBytes&& other) noexcept;
    DecodedBlockBytes& operator=(DecodedBlockBytes&&) = delete;
};

[[nodiscard]] Status ValidateCompressionOptions(BlockCompression type, int zstd_level);

[[nodiscard]] constexpr bool CompressionIsWorthwhile(std::size_t raw_size,
                                                     std::size_t compressed_size) noexcept {
    return compressed_size < raw_size - raw_size / 8U;
}

// Lazily owns a reusable Zstd compression context for one serialized writer.
class ZstdCompressionContext final {
public:
    ZstdCompressionContext() noexcept = default;
    ZstdCompressionContext(const ZstdCompressionContext&) = delete;
    ZstdCompressionContext& operator=(const ZstdCompressionContext&) = delete;
    ZstdCompressionContext(ZstdCompressionContext&& other) noexcept;
    ZstdCompressionContext& operator=(ZstdCompressionContext&& other) noexcept;
    ~ZstdCompressionContext();

    [[nodiscard]] void* Acquire() noexcept;

private:
    void Reset() noexcept;

    void* context_ = nullptr;
};

// Reuses scratch and returns whether it contains the representation to store.
// False means the caller stores raw with type None.
[[nodiscard]] bool TryCompressBlock(ByteView raw, BlockCompression requested, int zstd_level,
                                    std::vector<std::byte>& scratch,
                                    ZstdCompressionContext* zstd_context = nullptr);

// Decompresses into final, address-stable owned storage. Partial output is
// discarded on failure.
[[nodiscard]] Result<DecodedBlockBytes> DecompressBlock(ByteView stored, BlockCompression type);

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_TABLE_COMPRESSION_H_
