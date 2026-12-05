#include "memory/arena.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace modern_leveldb {

std::byte* Arena::Allocate(std::size_t bytes) {
    if (bytes <= bytes_remaining_) {
        return AllocateFromCurrentBlock(bytes);
    }
    return AllocateFallback(bytes);
}

std::byte* Arena::AllocateAligned(std::size_t bytes) {
    static_assert((Alignment & (Alignment - 1U)) == 0U);

    const std::size_t padding = AlignmentPadding(allocation_pointer_);
    if (CanAllocateFromCurrentBlock(bytes, padding)) {
        std::byte* result = AllocateFromCurrentBlock(bytes, padding);
        return result;
    }

    std::byte* result = AllocateFallback(bytes);
    return result;
}

std::size_t Arena::AlignmentPadding(const std::byte* pointer) noexcept {
    if (pointer == nullptr) {
        return 0;
    }
    const auto address = reinterpret_cast<std::uintptr_t>(pointer);
    const std::size_t misalignment = address & (Alignment - 1U);
    return misalignment == 0U ? 0U : Alignment - misalignment;
}

bool Arena::CanAllocateFromCurrentBlock(std::size_t bytes, std::size_t padding) const noexcept {
    return bytes <= bytes_remaining_ - padding;
}

bool Arena::ShouldAllocateDedicated(std::size_t bytes) noexcept {
    return bytes > DedicatedAllocationThreshold;
}

void Arena::RefillCurrentBlock() {
    allocation_pointer_ = AllocateBlock(BlockSize);
    bytes_remaining_ = BlockSize;
}

std::byte* Arena::AllocateFromCurrentBlock(std::size_t bytes, std::size_t padding) noexcept {
    std::byte* result = allocation_pointer_ + padding;
    allocation_pointer_ += padding + bytes;
    bytes_remaining_ -= padding + bytes;
    return result;
}

std::byte* Arena::AllocateFallback(std::size_t bytes) {
    // Large requests get a dedicated block without replacing the current small
    // allocation block, preserving its remaining space for subsequent entries.
    if (ShouldAllocateDedicated(bytes)) {
        return AllocateBlock(bytes);
    }

    RefillCurrentBlock();
    return AllocateFromCurrentBlock(bytes);
}

std::byte* Arena::AllocateBlock(std::size_t bytes) {
    auto block = std::unique_ptr<std::byte[]>(new std::byte[bytes]);
    std::byte* result = block.get();
    blocks_.push_back(std::move(block));
    memory_usage_.fetch_add(bytes + sizeof(std::byte*), std::memory_order_relaxed);
    return result;
}

std::size_t Arena::AlignUp(std::size_t bytes) noexcept {
    static_assert((Alignment & (Alignment - 1U)) == 0U);
    return (bytes + Alignment - 1U) & ~(Alignment - 1U);
}

std::size_t Arena::ConcurrentShardIndex() noexcept {
    static std::atomic<std::size_t> next_shard{0};
    thread_local const std::size_t shard =
        next_shard.fetch_add(1, std::memory_order_relaxed) & (ConcurrentShardCount - 1U);
    return shard;
}

std::byte* Arena::AllocateConcurrent(std::size_t bytes) {
    return AllocateAlignedConcurrent(bytes);
}

std::byte* Arena::AllocateAlignedConcurrent(std::size_t bytes) {
    static_assert(__STDCPP_DEFAULT_NEW_ALIGNMENT__ >= Alignment);
    if (bytes > ConcurrentDedicatedThreshold) {
        return AllocateDedicatedConcurrent(bytes);
    }

    const std::size_t aligned = AlignUp(bytes);
    const std::size_t shard = ConcurrentShardIndex();
    ConcurrentBlock* block = concurrent_shards_[shard].block.load(std::memory_order_acquire);
    if (block != nullptr) {
        const std::size_t offset = block->offset.fetch_add(aligned, std::memory_order_relaxed);
        if (offset <= block->capacity - aligned) {
            return block->storage.get() + offset;
        }
    }
    return RefillConcurrentShard(shard, aligned);
}

std::size_t Arena::NextConcurrentBlockSize() const noexcept {
    const std::size_t usage = memory_usage_.load(std::memory_order_relaxed);
    if (usage >= std::size_t{512} << 10U) {
        return ConcurrentLargeBlockSize;
    }
    if (usage >= std::size_t{64} << 10U) {
        return ConcurrentMediumBlockSize;
    }
    return BlockSize;
}

std::byte* Arena::AllocateDedicatedConcurrent(std::size_t bytes) {
    auto block = std::make_unique<ConcurrentBlock>();
    block->storage = std::unique_ptr<std::byte[]>(new std::byte[bytes]);
    block->capacity = bytes;
    block->offset.store(bytes, std::memory_order_relaxed);
    std::byte* result = block->storage.get();
    {
        const std::lock_guard lock(concurrent_mutex_);
        concurrent_blocks_.push_back(std::move(block));
    }
    memory_usage_.fetch_add(bytes + sizeof(ConcurrentBlock*), std::memory_order_relaxed);
    return result;
}

std::byte* Arena::RefillConcurrentShard(std::size_t shard, std::size_t aligned_bytes) {
    const std::size_t block_size = NextConcurrentBlockSize();
    auto block = std::make_unique<ConcurrentBlock>();
    block->storage = std::unique_ptr<std::byte[]>(new std::byte[block_size]);
    block->capacity = block_size;
    block->offset.store(aligned_bytes, std::memory_order_relaxed);
    ConcurrentBlock* raw = block.get();
    std::byte* result = raw->storage.get();
    {
        const std::lock_guard lock(concurrent_mutex_);
        concurrent_blocks_.push_back(std::move(block));
        // Publish the fresh shard block before releasing the mutex so concurrent
        // callers immediately draw from it via lock-free fetch_add.
        concurrent_shards_[shard].block.store(raw, std::memory_order_release);
    }
    memory_usage_.fetch_add(block_size + sizeof(ConcurrentBlock*), std::memory_order_relaxed);
    return result;
}

}  // namespace modern_leveldb
