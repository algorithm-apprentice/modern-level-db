#include "engine/write_path.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>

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
constexpr int SpinIterations = 8192;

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
    : error_slot_(std::make_shared<Status>()),
      aborted_(std::make_shared<const Status>(std::unexpected(
          Error::Aborted("write aborted by an exception while its group committed")))) {}
// GCOVR_EXCL_STOP

void WriteQueue::EnsureErrorSlot() {
    if (error_slot_in_use_.load(std::memory_order_acquire)) {
        auto fresh = std::make_shared<Status>();
        const std::lock_guard plock(pipeline_mutex_);
        error_slot_ = std::move(fresh);
        error_slot_in_use_.store(false, std::memory_order_release);
    }
}

std::shared_ptr<const Status> WriteQueue::StoreGroupError(const Status& err) noexcept {
    const std::lock_guard plock(pipeline_mutex_);
    return StoreGroupErrorLocked(err);
}

std::shared_ptr<const Status> WriteQueue::StoreGroupErrorLocked(const Status& err) noexcept {
    if (!error_slot_in_use_.load(std::memory_order_relaxed)) {
        *error_slot_ = err;
        error_slot_in_use_.store(true, std::memory_order_release);
    }
    return error_slot_;
}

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
    for (int attempt = 0; attempt < SpinIterations; ++attempt) {
        const std::uint8_t cur = state.load(std::memory_order_acquire);
        if (cur != expected) {
            return cur;
        }
        CpuRelax();
    }
    WaiterBucket& slot = waiter_buckets_[bucket];
    std::unique_lock wlock(slot.mu);
    std::uint8_t cur = expected;
    if (!state.compare_exchange_strong(  // GCOVR_EXCL_BR_LINE: narrow spin-to-sleep race
            cur, static_cast<std::uint8_t>(expected | StateSleepingBit), std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        return cur;  // GCOVR_EXCL_LINE: narrow spin-to-sleep race
    }
    slot.cv.wait(wlock, [&] {
        cur = state.load(std::memory_order_acquire);
        return cur != static_cast<std::uint8_t>(expected | StateSleepingBit);
    });
    return cur;
}

void WriteQueue::WaitUntilRemainingZero(std::atomic<std::size_t>& remaining,
                                        std::size_t bucket) noexcept {
    for (int attempt = 0; attempt < SpinIterations; ++attempt) {
        if ((remaining.load(std::memory_order_acquire) >> 1U) == 0U) {
            return;
        }
        CpuRelax();
    }
    WaiterBucket& slot = waiter_buckets_[bucket];
    std::unique_lock wlock(slot.mu);
    const std::size_t prev = remaining.fetch_or(RemainingSleepingBit, std::memory_order_acq_rel);
    if ((prev >> 1U) == 0U) {  // GCOVR_EXCL_BR_LINE: narrow spin-to-sleep race
        return;                // GCOVR_EXCL_LINE: narrow spin-to-sleep race
    }
    slot.cv.wait(wlock, [&] { return (remaining.load(std::memory_order_acquire) >> 1U) == 0U; });
}

bool WriteQueue::LinkOne(Writer& writer) noexcept {
    queued_count_.fetch_add(1U, std::memory_order_release);
    Writer* prev = newest_writer_.load(std::memory_order_relaxed);
    while (true) {
        writer.link_older = prev;
        if (newest_writer_.compare_exchange_weak(  // GCOVR_EXCL_BR_LINE: lock-free CAS retry
                prev, &writer, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return prev == nullptr;
        }
    }
}

void WriteQueue::LinkNewerPointers(Writer* newest, Writer* stop_at) noexcept {
    Writer* cur = newest;
    while (cur != stop_at) {
        Writer* older = cur->link_older;
        older->link_newer = cur;
        cur = older;
    }
}

WriteQueue::Writer* WriteQueue::DetachGroup(Writer* last, std::size_t count) noexcept {
    queued_count_.fetch_sub(count, std::memory_order_release);
    Writer* expected = last;
    if (newest_writer_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
        last->link_newer = nullptr;
        return nullptr;
    }
    LinkNewerPointers(expected, last);
    Writer* const next_leader = last->link_newer;
    last->link_newer = nullptr;
    return next_leader;
}

void WriteQueue::WakeLeader(Writer* next_leader) noexcept {
    if (next_leader != nullptr) {
        SignalState(next_leader->state, BucketFor(next_leader),
                    static_cast<std::uint8_t>(WriterPhase::Leader));
    }
}

void WriteQueue::DetachAndWakeNextLeader(Writer* last, std::size_t count) noexcept {
    WakeLeader(DetachGroup(last, count));
}

WriteQueue::WriterPhase WriteQueue::EnterQueue(Writer& writer) noexcept {
    if (LinkOne(writer)) {
        writer.state.store(static_cast<std::uint8_t>(WriterPhase::Leader),
                           std::memory_order_relaxed);
        return WriterPhase::Leader;
    }
    return static_cast<WriterPhase>(WaitUntilStateNot(
        writer.state, static_cast<std::uint8_t>(WriterPhase::Queued), BucketFor(&writer)));
}

void WriteQueue::WaitForPipelineDrain(std::unique_lock<std::mutex>& lock) {
    lock.unlock();
    {
        std::unique_lock plock(pipeline_mutex_);
        ++pipeline_drain_waiters_;
        pipeline_drained_cv_.wait(
            plock, [this] { return pipeline_head_.load(std::memory_order_relaxed) == nullptr; });
        --pipeline_drain_waiters_;
    }
    lock.lock();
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
    Writer* const newest = newest_writer_.load(std::memory_order_acquire);
    newest->link_newer = nullptr;
    LinkNewerPointers(newest, &leader);

    EncodedWriteBatch* group = leader.batch;
    std::size_t size = leader.batch->encoded().size();
    const std::size_t maximum_size = GroupSizeLimit(size);
    Writer* last = &leader;
    std::uint32_t total_count = leader.batch->count();
    std::size_t writer_count = 1U;
    for (Writer* follower = leader.link_newer; follower != nullptr;
         follower = follower->link_newer) {
        // A forced writer prepares on its own, and a group that does not sync must
        // not take a write that asks for a sync.
        if (!CompatibleFollower(leader, *follower)) {
            break;
        }
        if (!TryAddFollowerSize(size, follower->batch->encoded().size(), maximum_size)) {
            break;
        }
        AppendFollowerBatch(group, *leader.batch, *follower->batch);
        total_count += follower->batch->count();
        ++writer_count;
        last = follower;
    }
    return {.batch = group, .last = last, .total_count = total_count, .writer_count = writer_count};
}

void WriteQueue::Complete(Writer& leader, Writer* last, std::size_t count,
                          const std::shared_ptr<const Status>& result) noexcept {
    Writer* const first_follower = last == &leader ? nullptr : leader.link_newer;
    DetachAndWakeNextLeader(last, count);
    WakePipelineFollowers(first_follower, result);
}

void WriteQueue::PublishFollowerResult(Writer& writer,
                                       const std::shared_ptr<const Status>& result) noexcept {
    const std::size_t bucket = BucketFor(&writer);
    if (result != nullptr) {
        writer.result = result;
    }
    SignalState(writer.state, bucket, static_cast<std::uint8_t>(WriterPhase::Done));
}

void WriteQueue::WakePipelineFollowers(Writer* first_follower,
                                       const std::shared_ptr<const Status>& result) noexcept {
    Writer* current = first_follower;
    while (current != nullptr) {
        Writer* next = current->link_newer;
        PublishFollowerResult(*current, result);
        current = next;
    }
}

void WriteQueue::EnqueuePipelineLocked(PipelineGroup& group) noexcept {
    group.next = nullptr;
    if (pipeline_tail_ == nullptr) {
        pipeline_head_.store(&group, std::memory_order_release);
        pipeline_tail_ = &group;
    } else {
        pipeline_tail_->next = &group;
        pipeline_tail_ = &group;
    }
}

}  // namespace modern_leveldb
