#include "engine/write_path.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

#include "modern_leveldb/base/bytes.h"

namespace modern_leveldb {
namespace {

// A group may grow to this size, or by this much when its first batch is at
// most this large, amortizing small writes without an unbounded group.
constexpr std::size_t MaximumGroupSize = std::size_t{1} << 20U;
constexpr std::size_t SmallBatchGrowth = std::size_t{128} << 10U;
constexpr int SpinIterations = 64;
constexpr int YieldIterations = 128;

inline void CpuRelax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

}  // namespace

Status PersistGroup(const EncodedWriteBatch& group, bool sync, WalWriter& log) {
    const Status appended = log.AddRecord(group.encoded());
    if (!appended.has_value()) {
        return appended;
    }
    if (sync) {
        const Status synced = log.Sync();
        if (!synced.has_value()) {
            return synced;
        }
    }
    return {};
}

void InsertBatch(WriteBatchReader& batch, MemTable& memtable) {
    batch.ForEachRemaining([&memtable](const WriteBatchEntry& entry) {
        memtable.Add(entry.sequence, entry.kind, entry.key, entry.value);
    });
}

void InsertBatchConcurrent(const EncodedWriteBatch& batch, SequenceNumber first_sequence,
                           MemTable& memtable) {
    WriteBatchReader entries = WriteBatchReader::OpenTrusted(batch, first_sequence);
    entries.ForEachRemaining([&memtable](const WriteBatchEntry& entry) {
        memtable.AddConcurrent(entry.sequence, entry.kind, entry.key, entry.value);
    });
}

Status CommitGroup(const EncodedWriteBatch& group, bool sync, WalWriter& log, MemTable& memtable) {
    Status persisted = PersistGroup(group, sync, log);
    if (!persisted.has_value()) {
        return persisted;
    }
    // A prepared group's keys fit the memtable, and its sequences are unused.
    WriteBatchReader entries = WriteBatchReader::OpenTrusted(group);
    InsertBatch(entries, memtable);
    return {};
}

// GCOVR_EXCL_START: GCC emits duplicate constructor ABI clones
WriteQueue::WriteQueue()
    : aborted_(std::make_shared<const Status>(std::unexpected(
          Error::Aborted("write aborted by an exception while its group committed")))) {}
// GCOVR_EXCL_STOP

std::size_t WriteQueue::BucketFor(const void* ptr) noexcept {
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    return ((addr >> 6U) ^ (addr >> 13U)) & (WaiterBucketCount - 1U);
}

void WriteQueue::NotifyBucket(std::size_t bucket) noexcept {
    WaiterBucket& slot = waiter_buckets_[bucket];
    {
        const std::lock_guard wlock(slot.mu);
    }
    slot.cv.notify_all();
}

void WriteQueue::SignalState(std::atomic<std::uint8_t>& state, std::size_t bucket,
                             std::uint8_t next_state) noexcept {
    const std::uint8_t prev = state.exchange(next_state, std::memory_order_acq_rel);
    if ((prev & StateSleepingBit) != 0U) {
        NotifyBucket(bucket);
    }
}

std::uint8_t WriteQueue::WaitUntilStateNot(std::atomic<std::uint8_t>& state, std::uint8_t expected,
                                           std::size_t bucket) noexcept {
    for (int attempt = 0; attempt < SpinIterations + YieldIterations; ++attempt) {
        const std::uint8_t cur = state.load(std::memory_order_acquire);
        if (cur != expected) {
            return cur;
        }
        if (attempt < SpinIterations) {
            CpuRelax();
        } else {
            std::this_thread::yield();
        }
    }
    WaiterBucket& slot = waiter_buckets_[bucket];
    std::unique_lock wlock(slot.mu);
    std::uint8_t cur = expected;
    const auto sleeping = static_cast<std::uint8_t>(expected | StateSleepingBit);
    const bool marked = state.compare_exchange_strong(cur, sleeping, std::memory_order_acq_rel,
                                                      std::memory_order_acquire);
    if (!marked) {   // GCOVR_EXCL_BR_LINE: narrow spin-to-sleep race
        return cur;  // GCOVR_EXCL_LINE: narrow spin-to-sleep race
    }
    slot.cv.wait(wlock, [&] { return state.load(std::memory_order_acquire) != sleeping; });
    return state.load(std::memory_order_acquire);
}

void WriteQueue::WaitUntilRemainingZero(std::atomic<std::size_t>& remaining,
                                        std::size_t bucket) noexcept {
    for (int attempt = 0; attempt < SpinIterations + YieldIterations; ++attempt) {
        if ((remaining.load(std::memory_order_acquire) >> 1U) == 0U) {
            return;
        }
        if (attempt < SpinIterations) {
            CpuRelax();
        } else {
            std::this_thread::yield();
        }
    }
    WaiterBucket& slot = waiter_buckets_[bucket];
    std::unique_lock wlock(slot.mu);
    const std::size_t prev = remaining.fetch_or(RemainingSleepingBit, std::memory_order_acq_rel);
    if ((prev >> 1U) == 0U) {  // GCOVR_EXCL_BR_LINE: narrow spin-to-sleep race
        return;                // GCOVR_EXCL_LINE: narrow spin-to-sleep race
    }
    slot.cv.wait(wlock, [&] { return (remaining.load(std::memory_order_acquire) >> 1U) == 0U; });
}

WriteQueue::WriterPhase WriteQueue::WaitForTurn(std::unique_lock<std::mutex>& lock,
                                                Writer& writer) {
    writers_.push_back(&writer);
    if (writers_.front() == &writer) {
        writer.state.store(static_cast<std::uint8_t>(WriterPhase::Leader),
                           std::memory_order_relaxed);
        return WriterPhase::Leader;
    }
    lock.unlock();
    const auto phase = static_cast<WriterPhase>(WaitUntilStateNot(
        writer.state, static_cast<std::uint8_t>(WriterPhase::Queued), BucketFor(&writer)));
    if (phase == WriterPhase::Leader) {
        lock.lock();
    }
    return phase;
}

void WriteQueue::WaitForPipelineDrain(std::unique_lock<std::mutex>& lock) {
    pipeline_drained_cv_.wait(lock, [this] { return memtable_pipeline_.empty(); });
}

std::size_t WriteQueue::GroupSizeLimit(std::size_t leader_size) noexcept {
    return leader_size <= SmallBatchGrowth ? leader_size + SmallBatchGrowth : MaximumGroupSize;
}

bool WriteQueue::CompatibleFollower(const Writer& leader, const Writer& follower) noexcept {
    if (follower.batch == nullptr) {
        return false;
    }
    return !follower.sync || leader.sync;
}

bool WriteQueue::TryAddFollowerSize(std::size_t& size, std::size_t follower_size,
                                    std::size_t maximum_size) noexcept {
    size += follower_size;
    return size <= maximum_size;
}

void WriteQueue::AppendFollowerBatch(EncodedWriteBatch*& group, EncodedWriteBatch& leader_batch,
                                     const EncodedWriteBatch& follower_batch) {
    if (group == &leader_batch) {
        // Whatever sequence the leader holds, scratch starts from zero.
        group_.Clear();
        group_.Append(leader_batch);
        group = &group_;
    }
    group->Append(follower_batch);
}

WriteQueue::Group WriteQueue::BuildGroup(Writer& leader) {
    EncodedWriteBatch* group = leader.batch;
    std::size_t size = leader.batch->encoded().size();
    const std::size_t maximum_size = GroupSizeLimit(size);
    Writer* last = &leader;
    for (auto next = std::next(writers_.begin()); next != writers_.end(); ++next) {
        Writer* follower = *next;
        // A forced writer prepares on its own, and a group that does not sync must
        // not take a write that asks for a sync.
        if (!CompatibleFollower(leader, *follower)) {
            break;
        }
        if (!TryAddFollowerSize(size, follower->batch->encoded().size(), maximum_size)) {
            break;
        }
        AppendFollowerBatch(group, *leader.batch, *follower->batch);
        last = follower;
    }
    return {.batch = group, .last = last};
}

void WriteQueue::Complete(const Writer& leader, const Writer* last,
                          const std::shared_ptr<const Status>& result) noexcept {
    while (true) {
        Writer* ready = writers_.front();
        writers_.pop_front();
        const bool is_last = ready == last;
        if (ready != &leader) {
            PublishFollowerResult(*ready, result);
        }
        if (is_last) {
            break;
        }
    }
    WakeNextWriter();
}

void WriteQueue::PublishFollowerResult(Writer& writer,
                                       const std::shared_ptr<const Status>& result) noexcept {
    const std::size_t bucket = BucketFor(&writer);
    writer.result = result;
    SignalState(writer.state, bucket, static_cast<std::uint8_t>(WriterPhase::Done));
}

void WriteQueue::WakeNextWriter() noexcept {
    if (!writers_.empty()) {
        Writer* next = writers_.front();
        const std::size_t bucket = BucketFor(next);
        SignalState(next->state, bucket, static_cast<std::uint8_t>(WriterPhase::Leader));
    }
}

std::pair<WriteQueue::Writer*, std::size_t> WriteQueue::PopGroupForPipeline(
    const Writer& leader, const Writer* last) noexcept {
    Writer* first_follower = nullptr;
    Writer* tail_follower = nullptr;
    std::size_t count = 0;
    while (true) {
        Writer* ready = writers_.front();
        writers_.pop_front();
        ++count;
        if (ready != &leader) {
            ready->next_in_group = nullptr;
            if (first_follower == nullptr) {
                first_follower = ready;
            } else {
                tail_follower->next_in_group = ready;
            }
            tail_follower = ready;
        }
        if (ready == last) {
            break;
        }
    }
    return {first_follower, count};
}

void WriteQueue::WakePipelineFollowers(Writer* first_follower,
                                       const std::shared_ptr<const Status>& result) noexcept {
    Writer* current = first_follower;
    while (current != nullptr) {
        Writer* next = current->next_in_group;
        PublishFollowerResult(*current, result);
        current = next;
    }
}

}  // namespace modern_leveldb
