#ifndef MODERN_LEVELDB_ENGINE_WRITE_BUFFER_STATE_H_
#define MODERN_LEVELDB_ENGINE_WRITE_BUFFER_STATE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "memory/memtable.h"
#include "wal/wal_io.h"

namespace modern_leveldb {

// One frozen memtable awaiting FIFO flush together with the WAL number of the
// generation immediately following it.
struct ImmutableWriteBuffer {
    std::shared_ptr<const MemTable> memtable;
    std::uint64_t next_log_number = 0;
};

// Owns the active WAL/mutable MemTable generation and a bounded FIFO ring of
// immutable generations awaiting flush. All methods require the database mutex.
class WriteBufferState final {
public:
    explicit WriteBufferState(std::size_t max_write_buffer_number = 2);

    WriteBufferState(const WriteBufferState&) = delete;
    WriteBufferState& operator=(const WriteBufferState&) = delete;
    WriteBufferState(WriteBufferState&&) = delete;
    WriteBufferState& operator=(WriteBufferState&&) = delete;
    ~WriteBufferState() = default;

    void InstallRecovered(std::unique_ptr<WalWriter> log, std::uint64_t log_number,
                          std::shared_ptr<MemTable> mutable_table) noexcept;
    // Requires the current WAL Close to have returned and !is_immutable_queue_full().
    // Pre-sized ring storage keeps rotation allocation-free and noexcept.
    void InstallRotation(std::unique_ptr<WalWriter> log, std::uint64_t log_number,
                         std::shared_ptr<MemTable> mutable_table) noexcept;

    [[nodiscard]] bool has_log() const noexcept { return log_ != nullptr; }
    [[nodiscard]] WalWriter& log() noexcept { return *log_; }
    [[nodiscard]] std::uint64_t log_number() const noexcept { return log_number_; }
    [[nodiscard]] MemTable& mutable_table() noexcept { return *mutable_; }
    [[nodiscard]] const std::shared_ptr<MemTable>& mutable_owner() const noexcept {
        return mutable_;
    }

    [[nodiscard]] bool has_immutable() const noexcept { return immutable_count_ > 0; }
    [[nodiscard]] std::size_t immutable_count() const noexcept { return immutable_count_; }
    [[nodiscard]] std::size_t max_immutables() const noexcept { return immutables_.size(); }
    [[nodiscard]] bool is_immutable_queue_full() const noexcept {
        return immutable_count_ >= immutables_.size();
    }
    // Index 0 is the oldest immutable (next to flush); index immutable_count()-1
    // is the newest immutable.
    [[nodiscard]] const ImmutableWriteBuffer& immutable_at(std::size_t index) const noexcept {
        return immutables_[(immutable_head_ + index) % immutables_.size()];
    }
    [[nodiscard]] const ImmutableWriteBuffer& oldest_immutable() const noexcept {
        return immutables_[immutable_head_];
    }
    [[nodiscard]] std::shared_ptr<const MemTable> oldest_immutable_owner() const noexcept {
        return immutable_count_ == 0 ? nullptr : immutables_[immutable_head_].memtable;
    }
    [[nodiscard]] std::shared_ptr<const MemTable> newest_immutable_owner() const noexcept {
        return immutable_count_ == 0 ? nullptr : immutable_at(immutable_count_ - 1).memtable;
    }
    [[nodiscard]] bool ContainsImmutable(
        const std::shared_ptr<const MemTable>& table) const noexcept;
    [[nodiscard]] std::size_t immutable_memory_usage() const noexcept;

    [[nodiscard]] std::size_t published_mutable_bytes() const noexcept {
        return published_mutable_bytes_.load(std::memory_order_relaxed);
    }
    void PublishMutableMemoryUsage() noexcept {
        published_mutable_bytes_.store(mutable_table().memory_usage(), std::memory_order_relaxed);
    }

    // Requires a non-empty immutable queue whose front VersionEdit was committed.
    void PopOldestImmutable();
    void ReleaseReadPinnedMemtables();

private:
    void InstallLogGeneration(std::unique_ptr<WalWriter> log, std::uint64_t log_number) noexcept;
    void InstallMutableGeneration(std::shared_ptr<MemTable> mutable_table) noexcept;

    std::unique_ptr<WalWriter> log_;
    std::uint64_t log_number_ = 0;
    std::shared_ptr<MemTable> mutable_;
    std::atomic<std::size_t> published_mutable_bytes_{0};
    std::vector<ImmutableWriteBuffer> immutables_;
    std::size_t immutable_head_ = 0;
    std::size_t immutable_count_ = 0;
    std::vector<std::shared_ptr<const MemTable>> read_pinned_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_WRITE_BUFFER_STATE_H_
