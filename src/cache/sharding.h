#ifndef MODERN_LEVELDB_CACHE_SHARDING_H_
#define MODERN_LEVELDB_CACHE_SHARDING_H_

#include <cstddef>
#include <cstdint>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/hash.h"

namespace modern_leveldb {

inline constexpr std::size_t CacheShardCount = 16;
inline constexpr unsigned int CacheShardBits = 4;

[[nodiscard]] inline std::uint32_t HashCacheKey(const ByteView& key) noexcept {
    return Hash32(key, 0U);
}

[[nodiscard]] constexpr std::size_t CacheShardIndex(std::uint32_t hash) noexcept {
    return hash >> (32U - CacheShardBits);
}

[[nodiscard]] constexpr std::size_t CacheShardCapacity(std::size_t capacity) noexcept {
    return capacity / CacheShardCount + (capacity % CacheShardCount != 0U ? 1U : 0U);
}

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_CACHE_SHARDING_H_
