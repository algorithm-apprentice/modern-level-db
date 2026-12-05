#include "engine/write_buffer_state.h"

#include <algorithm>
#include <utility>

namespace modern_leveldb {

WriteBufferState::WriteBufferState(std::size_t max_write_buffer_number)
    : immutables_(max_write_buffer_number > 1 ? max_write_buffer_number - 1 : 1) {}

void WriteBufferState::InstallRecovered(std::unique_ptr<WalWriter> log, std::uint64_t log_number,
                                        std::shared_ptr<MemTable> mutable_table) noexcept {
    InstallLogGeneration(std::move(log), log_number);
    InstallMutableGeneration(std::move(mutable_table));
}

void WriteBufferState::InstallLogGeneration(std::unique_ptr<WalWriter> log,
                                            std::uint64_t log_number) noexcept {
    log_ = std::move(log);
    log_number_ = log_number;
}

void WriteBufferState::InstallMutableGeneration(std::shared_ptr<MemTable> mutable_table) noexcept {
    mutable_ = std::move(mutable_table);
    published_mutable_bytes_.store(mutable_->memory_usage(), std::memory_order_relaxed);
}

void WriteBufferState::InstallRotation(std::unique_ptr<WalWriter> log, std::uint64_t log_number,
                                       std::shared_ptr<MemTable> mutable_table) noexcept {
    const std::size_t tail = (immutable_head_ + immutable_count_) % immutables_.size();
    immutables_[tail].memtable = std::move(mutable_);
    immutables_[tail].next_log_number = log_number;
    ++immutable_count_;
    InstallLogGeneration(std::move(log), log_number);
    InstallMutableGeneration(std::move(mutable_table));
}

bool WriteBufferState::ContainsImmutable(
    const std::shared_ptr<const MemTable>& table) const noexcept {
    for (std::size_t i = 0; i < immutable_count_; ++i) {
        if (immutable_at(i).memtable == table) {
            return true;
        }
    }
    return false;
}

std::size_t WriteBufferState::immutable_memory_usage() const noexcept {
    std::size_t total = 0;
    for (std::size_t i = 0; i < immutable_count_; ++i) {
        total += immutable_at(i).memtable->memory_usage();
    }
    return total;
}

void WriteBufferState::PopOldestImmutable() {
    ImmutableWriteBuffer& front = immutables_[immutable_head_];
    std::shared_ptr<const MemTable> retired = std::move(front.memtable);
    front.next_log_number = 0;
    immutable_head_ = (immutable_head_ + 1) % immutables_.size();
    --immutable_count_;
    if (retired->has_read_pins()) {
        read_pinned_.push_back(std::move(retired));
    }
}

void WriteBufferState::ReleaseReadPinnedMemtables() {
    std::erase_if(read_pinned_, [](const std::shared_ptr<const MemTable>& table) {
        return !table->has_read_pins();
    });
}

}  // namespace modern_leveldb
