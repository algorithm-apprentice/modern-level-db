#ifndef MODERN_LEVELDB_PLATFORM_MAPPED_RANDOM_ACCESS_FILE_H_
#define MODERN_LEVELDB_PLATFORM_MAPPED_RANDOM_ACCESS_FILE_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <utility>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"

namespace modern_leveldb {

// Platform-neutral RandomAccessFile over an owned immutable read-only mapping.
// Region exposes data() and length(); ValidateRequest validates platform offset
// and size limits and returns the bounded byte count for Read().
template <typename Region, typename ValidateRequest>
class MappedRandomAccessFile final : public RandomAccessFile {
public:
    explicit MappedRandomAccessFile(Region&& region) noexcept : region_(std::move(region)) {}

    ~MappedRandomAccessFile() override = default;

    Result<std::size_t> Read(std::uint64_t offset, MutableByteView output) const override {
        if (output.empty()) {
            return 0U;
        }
        const Result<std::size_t> request = ValidateRequest{}(offset, output.size());
        if (!request.has_value()) {
            return std::unexpected(request.error());
        }
        if (offset >= region_.length()) {
            return 0U;
        }
        const auto start = static_cast<std::size_t>(offset);
        const std::size_t count = std::min(*request, region_.length() - start);
        std::memcpy(output.data(), region_.data() + start, count);
        return count;
    }

    std::optional<ByteView> TryReadView(std::uint64_t offset,
                                        std::size_t size) const noexcept override {
        if (offset > region_.length()) {
            return std::nullopt;
        }
        const auto start = static_cast<std::size_t>(offset);
        if (size > region_.length() - start) {
            return std::nullopt;
        }
        return ByteView(region_.data() + start, size);
    }

private:
    Region region_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_PLATFORM_MAPPED_RANDOM_ACCESS_FILE_H_
