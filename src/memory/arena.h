#ifndef MODERN_LEVELDB_MEMORY_ARENA_H_
#define MODERN_LEVELDB_MEMORY_ARENA_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

namespace modern_leveldb {

// Monotonic byte storage: allocations remain stable until arena destruction,
// when all blocks are reclaimed together. Individual entries cannot be freed.
// Allocate / AllocateAligned need external single-writer serialization;
// AllocateConcurrent / AllocateAlignedConcurrent are lock-free on the hot path
// and safe for concurrent writers.
// See docs/learning/03-memory-and-mvcc.md.
class Arena final {
public:
    static constexpr std::size_t Alignment = sizeof(void*) > std::size_t{8} ? sizeof(void*)
                                                                            : std::size_t{8};

    Arena() noexcept = default;

    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    Arena(Arena&&) = delete;
    Arena& operator=(Arena&&) = delete;

    ~Arena() = default;

    // Requires a positive size. Returned storage remains valid until destruction.
    [[nodiscard]] std::byte* Allocate(std::size_t bytes);
    [[nodiscard]] std::byte* AllocateAligned(std::size_t bytes);
    // Thread-safe sharded bump allocation for concurrent memtable writers.
    [[nodiscard]] std::byte* AllocateConcurrent(std::size_t bytes);
    [[nodiscard]] std::byte* AllocateAlignedConcurrent(std::size_t bytes);

    // Reserved block bytes plus per-block pointer accounting, not live payload
    // size or total process memory.
    [[nodiscard]] std::size_t memory_usage() const noexcept {
        return memory_usage_.load(std::memory_order_relaxed);
    }

private:
    static constexpr std::size_t BlockSize = 4U * 1'024U;
    static constexpr std::size_t DedicatedAllocationThreshold = BlockSize / 4U;
    static constexpr std::size_t ConcurrentShardCount = 16;
    static constexpr std::size_t ConcurrentMediumBlockSize = 16U * 1'024U;
    static constexpr std::size_t ConcurrentLargeBlockSize = 64U * 1'024U;
    static constexpr std::size_t ConcurrentDedicatedThreshold = BlockSize / 4U;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    struct alignas(64) ConcurrentBlock {
        std::unique_ptr<std::byte[]> storage;
        std::size_t capacity = 0;
        std::atomic<std::size_t> offset{0};
    };

    struct alignas(64) ShardSlot {
        std::atomic<ConcurrentBlock*> block{nullptr};
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    [[nodiscard]] static std::size_t AlignmentPadding(const std::byte* pointer) noexcept;
    [[nodiscard]] static std::size_t AlignUp(std::size_t bytes) noexcept;
    [[nodiscard]] static std::size_t ConcurrentShardIndex() noexcept;
    [[nodiscard]] bool CanAllocateFromCurrentBlock(std::size_t bytes,
                                                   std::size_t padding) const noexcept;
    [[nodiscard]] static bool ShouldAllocateDedicated(std::size_t bytes) noexcept;
    void RefillCurrentBlock();
    [[nodiscard]] std::byte* AllocateFromCurrentBlock(std::size_t bytes,
                                                      std::size_t padding = 0) noexcept;
    [[nodiscard]] std::byte* AllocateFallback(std::size_t bytes);
    [[nodiscard]] std::byte* AllocateBlock(std::size_t bytes);
    [[nodiscard]] std::size_t NextConcurrentBlockSize() const noexcept;
    [[nodiscard]] std::byte* AllocateDedicatedConcurrent(std::size_t bytes);
    [[nodiscard]] std::byte* RefillConcurrentShard(std::size_t shard, std::size_t aligned_bytes);

    std::byte* allocation_pointer_ = nullptr;
    std::size_t bytes_remaining_ = 0;
    std::vector<std::unique_ptr<std::byte[]>> blocks_;
    std::array<ShardSlot, ConcurrentShardCount> concurrent_shards_{};
    std::mutex concurrent_mutex_;
    std::vector<std::unique_ptr<ConcurrentBlock>> concurrent_blocks_;
    std::atomic<std::size_t> memory_usage_{0};
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_MEMORY_ARENA_H_
