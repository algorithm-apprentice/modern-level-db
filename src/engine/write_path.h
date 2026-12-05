#ifndef MODERN_LEVELDB_ENGINE_WRITE_PATH_H_
#define MODERN_LEVELDB_ENGINE_WRITE_PATH_H_

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <mutex>
#include <type_traits>

#include "format/internal_key.h"
#include "format/write_batch.h"
#include "memory/memtable.h"
#include "modern_leveldb/base/result.h"
#include "wal/wal_io.h"

namespace modern_leveldb {

// Adds the remaining entries of a validated batch whose sequence interval is
// reserved and whose internal keys are unique in the memtable.
void InsertBatch(WriteBatchReader& batch, MemTable& memtable);

// Thread-safe variant that inserts a validated batch concurrently into a
// shared memtable using an explicit starting sequence without mutating `batch`.
void InsertBatchConcurrent(const EncodedWriteBatch& batch, SequenceNumber first_sequence,
                           MemTable& memtable);

// Appends a prepared group to the log and syncs the log if asked.
[[nodiscard]] Status PersistGroup(const EncodedWriteBatch& group, bool sync, WalWriter& log);

// Appends a prepared group to the log, syncs the log if asked, and inserts the
// group into the memtable. Returns the current append or sync error; the engine
// makes commit failures sticky. Only one writer at a time may call it.
[[nodiscard]] Status CommitGroup(const EncodedWriteBatch& group, bool sync, WalWriter& log,
                                 MemTable& memtable);

// Lock-free MPSC writer admission with serialized WAL leaders and pipelined
// concurrent MemTable commits. Followers enqueue via a single atomic CAS
// without ever acquiring the database mutex, eliminating multi-core lock
// convoys under concurrent Put() workloads. Stack writer records stay alive
// until completion wakes them. See docs/learning/07-writes-and-compaction.md.
class WriteQueue final {
public:
    WriteQueue();

    WriteQueue(const WriteQueue&) = delete;
    WriteQueue& operator=(const WriteQueue&) = delete;
    WriteQueue(WriteQueue&&) = delete;
    WriteQueue& operator=(WriteQueue&&) = delete;
    ~WriteQueue() = default;

    // Requires the lock on the database mutex on entry and re-acquires it before
    // returning. Waits until the batch has been committed in a group or its
    // writer is at the front. At the front, it prepares, and if that succeeds,
    // commits a group of its batch and the batches of the writers queued behind
    // it, which return the same status. A failed prepare fails only this writer.
    // If a step throws, the writers of the group return Aborted and the
    // exception propagates. Commit may change only the batch's hidden sequence,
    // which the queue restores before completion.
    template <typename Prepare, typename Commit>
    [[nodiscard]] Status Write(std::unique_lock<std::mutex>& lock, EncodedWriteBatch& batch,
                               bool sync, Prepare&& prepare, Commit&& commit);

    // Requires the lock on entry and re-acquires it before returning. Queues a
    // writer without a batch that, at the front, calls prepare with force set
    // and completes alone. It is a rotation barrier: a write group ends before
    // it, so the log cannot switch during that commit.
    template <typename Prepare>
    [[nodiscard]] Status Force(std::unique_lock<std::mutex>& lock, Prepare&& prepare);

    // Minimum entry count in a multi-writer group before fanning out MemTable
    // insertions across follower threads. Below this threshold the leader inserts
    // the small group directly while Stage 1 WAL || Stage 2 MemTable overlaps
    // across groups, avoiding two cross-core wakeups per tiny single-entry Put().
    static constexpr std::uint32_t DefaultParallelInsertMinEntries = 4;

    // Pipelined multi-writer path: callers may pass a deferred (unlocked)
    // unique_lock so followers enqueue and complete with zero database-mutex
    // acquisitions. Ordered MemTable publication uses a dedicated
    // `pipeline_mutex_` separate from the database mutex so Stage 1 (WAL
    // prepare/group/reserve) never contends with Stage 3 (publish).
    // Verified under C++23 RC11 by formal/genmc/pipelined_write_check.cc.
    template <typename Prepare, typename CommitSingle, typename ReserveGroup, typename PersistWal,
              typename HasStickyError, typename GetStickyError, typename InsertConcurrent,
              typename OnInsertException, typename PublishGroup>
    [[nodiscard]] Status WritePipelined(
        std::unique_lock<std::mutex>& lock, EncodedWriteBatch& batch, bool sync, Prepare&& prepare,
        CommitSingle&& commit_single, ReserveGroup&& reserve_group, PersistWal&& persist_wal,
        HasStickyError&& has_sticky_error, GetStickyError&& get_sticky_error,
        InsertConcurrent&& insert_concurrent, OnInsertException&& on_insert_exception,
        PublishGroup&& publish_group,
        std::uint32_t parallel_insert_min_entries = DefaultParallelInsertMinEntries);

    // Requires the lock. Waits until all in-flight pipelined MemTable insertion
    // groups have published and cleared before a rotation or shutdown barrier.
    void WaitForPipelineDrain(std::unique_lock<std::mutex>& lock);

    [[nodiscard]] bool has_in_flight_pipeline() const noexcept {
        return pipeline_head_.load(std::memory_order_acquire) != nullptr;
    }

    // Returns the number of queued writers, including the front one.
    [[nodiscard]] std::size_t size() const noexcept {
        return queued_count_.load(std::memory_order_acquire);
    }

private:
    enum class WriterPhase : std::uint8_t {
        Queued = 0,
        Leader = 1,
        ParallelInsert = 2,
        Done = 3,
    };

    static constexpr std::uint8_t StateSleepingBit = 0x80U;
    static constexpr std::uint8_t PublishWaiting = 0U;
    static constexpr std::uint8_t PublishDone = 1U;
    static constexpr std::size_t RemainingSleepingBit = 1U;
    static constexpr std::size_t WaiterBucketCount = 64;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    struct alignas(64) WaiterBucket {
        std::mutex mu;
        std::condition_variable cv;
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    struct PipelineGroup {
        // Bits 1..63: remaining inserter count; bit 0: RemainingSleepingBit.
        std::atomic<std::size_t> remaining{0};
        std::atomic<bool> insert_failed{false};
        SequenceNumber last_sequence = 0;
        std::uint32_t total_count = 0;
        bool ready_to_publish = false;
        bool has_followers = false;
        // PublishWaiting / PublishDone (with optional StateSleepingBit).
        std::atomic<std::uint8_t> publish_state{PublishWaiting};
        Status* publish_result = nullptr;
        std::shared_ptr<const Status> shared_error{};
        PipelineGroup* next = nullptr;
    };

    struct Writer {
        EncodedWriteBatch* batch;
        bool sync;
        std::atomic<std::uint8_t> state{static_cast<std::uint8_t>(WriterPhase::Queued)};
        SequenceNumber sequence = 0;
        MemTable* memtable = nullptr;
        PipelineGroup* parallel_group = nullptr;
        // Linked on lock-free newest_writer_ stack (newest -> older).
        Writer* link_older = nullptr;
        // Wired in FIFO order (older -> newer) exclusively by the current leader.
        Writer* link_newer = nullptr;
        // Nullptr represents Status{} (OK) so successful groups avoid heap
        // allocations and shared_ptr atomic reference-count traffic.
        std::shared_ptr<const Status> result{};
    };

    struct Group {
        EncodedWriteBatch* batch;
        Writer* last;
        std::uint32_t total_count;
        std::size_t writer_count;
    };

    class LeaderGuard final {
    public:
        LeaderGuard(WriteQueue& queue, std::unique_lock<std::mutex>& lock, Writer& leader,
                    bool relock_on_unwind) noexcept
            : queue_(queue),
              lock_(lock),
              leader_(leader),
              last_(&leader),
              count_(1U),
              relock_on_unwind_(relock_on_unwind) {}
        LeaderGuard(const LeaderGuard&) = delete;
        LeaderGuard& operator=(const LeaderGuard&) = delete;
        LeaderGuard(LeaderGuard&&) = delete;
        LeaderGuard& operator=(LeaderGuard&&) = delete;
        ~LeaderGuard() {
            if (dismissed_) {
                return;
            }
            if (relock_on_unwind_ && !lock_.owns_lock()) {
                lock_.lock();
            }
            queue_.Complete(leader_, last_, count_, queue_.aborted_);
        }

        void TakeOn(Writer* last, std::size_t count) noexcept {
            last_ = last;
            count_ = count;
        }
        void Dismiss() noexcept { dismissed_ = true; }

    private:
        WriteQueue& queue_;
        std::unique_lock<std::mutex>& lock_;
        Writer& leader_;
        Writer* last_;
        std::size_t count_;
        bool relock_on_unwind_ = false;
        bool dismissed_ = false;
    };

    class SequenceGuard final {
    public:
        explicit SequenceGuard(EncodedWriteBatch& batch) noexcept
            : batch_(batch), sequence_(batch.sequence()) {}
        SequenceGuard(const SequenceGuard&) = delete;
        SequenceGuard& operator=(const SequenceGuard&) = delete;
        ~SequenceGuard() { batch_.SetSequence(sequence_); }

    private:
        EncodedWriteBatch& batch_;
        SequenceNumber sequence_;
    };

    [[nodiscard]] static std::size_t BucketFor(const void* ptr) noexcept;
    void NotifyBucket(std::size_t bucket) noexcept;
    void SignalState(std::atomic<std::uint8_t>& state, std::size_t bucket,
                     std::uint8_t next_state) noexcept;
    [[nodiscard]] std::uint8_t WaitUntilStateNot(std::atomic<std::uint8_t>& state,
                                                 std::uint8_t expected,
                                                 std::size_t bucket) noexcept;
    void WaitUntilRemainingZero(std::atomic<std::size_t>& remaining, std::size_t bucket) noexcept;

    void EnsureErrorSlot();
    [[nodiscard]] std::shared_ptr<const Status> StoreGroupError(const Status& err) noexcept;
    [[nodiscard]] std::shared_ptr<const Status> StoreGroupErrorLocked(const Status& err) noexcept;

    // Lock-free MPSC admission: links `writer` onto `newest_writer_` without
    // acquiring any mutex. Returns true iff `writer` became the sole Leader.
    [[nodiscard]] bool LinkOne(Writer& writer) noexcept;
    static void LinkNewerPointers(Writer* newest, Writer* stop_at) noexcept;
    // Detaches `leader..last` (`count` writers) from `newest_writer_`, clears
    // `last->link_newer`, and returns the next leader to wake (or nullptr).
    [[nodiscard]] Writer* DetachGroup(Writer* last, std::size_t count) noexcept;
    void WakeLeader(Writer* next_leader) noexcept;
    void DetachAndWakeNextLeader(Writer* last, std::size_t count) noexcept;

    template <typename Prepare, typename Commit>
    [[nodiscard]] Status Run(std::unique_lock<std::mutex>& lock, EncodedWriteBatch* batch,
                             bool sync, Prepare& prepare, Commit& commit);
    [[nodiscard]] WriterPhase EnterQueue(Writer& writer) noexcept;
    template <typename Commit>
    static void CommitRestoringSequence(Status& result, std::unique_lock<std::mutex>& lock,
                                        EncodedWriteBatch& batch, bool sync, Commit& commit);
    template <typename Commit>
    [[nodiscard]] Status CommitSingleWriter(std::unique_lock<std::mutex>& lock, Writer& leader,
                                            const Group& group, LeaderGuard& guard, Commit& commit);
    template <typename Commit>
    [[nodiscard]] Status CommitWriterGroup(std::unique_lock<std::mutex>& lock, Writer& leader,
                                           const Group& group, LeaderGuard& guard, Commit& commit);
    [[nodiscard]] static std::size_t GroupSizeLimit(std::size_t leader_size) noexcept;
    [[nodiscard]] static bool CompatibleFollower(const Writer& leader,
                                                 const Writer& follower) noexcept;
    [[nodiscard]] static bool TryAddFollowerSize(std::size_t& size, std::size_t follower_size,
                                                 std::size_t maximum_size) noexcept;
    void AppendFollowerBatch(EncodedWriteBatch*& group, EncodedWriteBatch& leader_batch,
                             const EncodedWriteBatch& follower_batch);
    // Walks lock-free newest_writer_ down to `leader`, links FIFO order, and
    // builds the compatible write group.
    [[nodiscard]] Group BuildGroup(Writer& leader);
    // Detaches `leader..last` (`count` writers), wakes the next leader, and
    // publishes `result` to all followers in `leader..last`.
    void Complete(Writer& leader, Writer* last, std::size_t count,
                  const std::shared_ptr<const Status>& result) noexcept;
    void PublishFollowerResult(Writer& writer,
                               const std::shared_ptr<const Status>& result) noexcept;
    void WakePipelineFollowers(Writer* first_follower,
                               const std::shared_ptr<const Status>& result) noexcept;
    void EnqueuePipelineLocked(PipelineGroup& group) noexcept;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    alignas(64) std::atomic<Writer*> newest_writer_{nullptr};
    alignas(64) std::atomic<std::size_t> queued_count_{0};
    alignas(64) std::mutex pipeline_mutex_;
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    std::atomic<PipelineGroup*> pipeline_head_{nullptr};
    PipelineGroup* pipeline_tail_ = nullptr;
    std::size_t pipeline_drain_waiters_ = 0;
    std::condition_variable pipeline_drained_cv_;
    std::array<WaiterBucket, WaiterBucketCount> waiter_buckets_{};
    EncodedWriteBatch group_;
    // Pre-allocated error slot (guarded by pipeline_mutex_) so follower error
    // publication never allocates after WAL bytes may have reached storage.
    std::shared_ptr<Status> error_slot_;
    std::atomic<bool> error_slot_in_use_{false};
    // The result of a group whose commit threw, allocated in advance.
    std::shared_ptr<const Status> aborted_;
};

// GCOVR_EXCL_START: identical queue driver repeats for each callback type
template <typename Prepare, typename Commit>
Status WriteQueue::Write(std::unique_lock<std::mutex>& lock, EncodedWriteBatch& batch, bool sync,
                         Prepare&& prepare, Commit&& commit) {
    return Run(lock, &batch, sync, prepare, commit);
}

template <typename Prepare>
Status WriteQueue::Force(std::unique_lock<std::mutex>& lock, Prepare&& prepare) {
    auto unreachable_commit = [](std::unique_lock<std::mutex>&, EncodedWriteBatch&,
                                 bool) -> Status {
        return std::unexpected(Error::Aborted("a forced writer unexpectedly reached commit"));
    };
    return Run(lock, nullptr, false, prepare, unreachable_commit);
}

template <typename Prepare, typename Commit>
Status WriteQueue::Run(std::unique_lock<std::mutex>& lock, EncodedWriteBatch* batch, bool sync,
                       Prepare& prepare, Commit& commit) {
    static_assert(std::is_nothrow_move_assignable_v<Status>);
    Writer writer{.batch = batch, .sync = sync};
    if (lock.owns_lock()) {
        lock.unlock();
    }
    const WriterPhase phase = EnterQueue(writer);
    lock.lock();
    if (phase == WriterPhase::Done) {
        return writer.result != nullptr ? *writer.result : Status{};
    }

    LeaderGuard guard(*this, lock, writer, /*relock_on_unwind=*/true);
    const Status prepared = prepare(lock, batch == nullptr);
    // A forced writer only prepares.
    if (!prepared.has_value() || batch == nullptr) {
        guard.Dismiss();
        Complete(writer, &writer, 1U, nullptr);
        return prepared;
    }

    const Group group = BuildGroup(writer);
    if (group.last == &writer) {
        return CommitSingleWriter(lock, writer, group, guard, commit);
    }
    return CommitWriterGroup(lock, writer, group, guard, commit);
}

template <typename Commit>
void WriteQueue::CommitRestoringSequence(Status& result, std::unique_lock<std::mutex>& lock,
                                         EncodedWriteBatch& batch, bool sync, Commit& commit) {
    SequenceGuard restore(batch);
    result = commit(lock, batch, sync);
}

template <typename Commit>
Status WriteQueue::CommitSingleWriter(std::unique_lock<std::mutex>& lock, Writer& leader,
                                      const Group& group, LeaderGuard& guard, Commit& commit) {
    guard.TakeOn(group.last, group.writer_count);
    Status result;
    CommitRestoringSequence(result, lock, *group.batch, leader.sync, commit);
    guard.Dismiss();
    Complete(leader, group.last, group.writer_count, nullptr);
    return result;
}

template <typename Commit>
Status WriteQueue::CommitWriterGroup(std::unique_lock<std::mutex>& lock, Writer& leader,
                                     const Group& group, LeaderGuard& guard, Commit& commit) {
    // Ensure the error slot exists before commit so follower failure reporting
    // never allocates after the group may have reached the WAL.
    EnsureErrorSlot();
    guard.TakeOn(group.last, group.writer_count);
    Status result;
    CommitRestoringSequence(result, lock, *group.batch, leader.sync, commit);
    std::shared_ptr<const Status> follower_error;
    if (!result.has_value()) {
        follower_error = StoreGroupError(result);
    }
    guard.Dismiss();
    Complete(leader, group.last, group.writer_count, follower_error);
    return result;
}

template <typename Prepare, typename CommitSingle, typename ReserveGroup, typename PersistWal,
          typename HasStickyError, typename GetStickyError, typename InsertConcurrent,
          typename OnInsertException, typename PublishGroup>
Status WriteQueue::WritePipelined(std::unique_lock<std::mutex>& lock, EncodedWriteBatch& batch,
                                  bool sync, Prepare&& prepare, CommitSingle&& commit_single,
                                  ReserveGroup&& reserve_group, PersistWal&& persist_wal,
                                  HasStickyError&& has_sticky_error,
                                  GetStickyError&& get_sticky_error,
                                  InsertConcurrent&& insert_concurrent,
                                  OnInsertException&& on_insert_exception,
                                  PublishGroup&& publish_group,
                                  std::uint32_t parallel_insert_min_entries) {
    static_assert(std::is_nothrow_move_assignable_v<Status>);
    if (lock.owns_lock()) {
        lock.unlock();
    }
    Writer writer{.batch = &batch, .sync = sync};
    const WriterPhase phase = EnterQueue(writer);
    if (phase == WriterPhase::Done) {
        return writer.result != nullptr ? *writer.result : Status{};
    }
    if (phase == WriterPhase::ParallelInsert) {
        PipelineGroup* const grp = writer.parallel_group;
        MemTable* const mt = writer.memtable;
        const SequenceNumber seq = writer.sequence;
        std::exception_ptr thrown;
        try {
            insert_concurrent(*writer.batch, seq, *mt);
        } catch (...) {
            thrown = std::current_exception();
            lock.lock();
            on_insert_exception();
            grp->insert_failed.store(true, std::memory_order_release);
            lock.unlock();
        }
        const std::size_t group_bucket = BucketFor(grp);
        const std::size_t prev = grp->remaining.fetch_sub(2U, std::memory_order_acq_rel);
        if (prev == (2U | RemainingSleepingBit)) {
            NotifyBucket(group_bucket);
        }
        static_cast<void>(WaitUntilStateNot(
            writer.state, static_cast<std::uint8_t>(WriterPhase::ParallelInsert),
            BucketFor(&writer)));
        if (thrown != nullptr) {
            std::rethrow_exception(thrown);
        }
        return writer.result != nullptr ? *writer.result : Status{};
    }

    // Only the elected Leader acquires the database mutex!
    LeaderGuard guard(*this, lock, writer, /*relock_on_unwind=*/false);
    lock.lock();
    const Status prepared = prepare(lock, false);
    if (!prepared.has_value()) {
        lock.unlock();
        guard.Dismiss();
        Complete(writer, &writer, 1U, nullptr);
        return prepared;
    }

    const Group group = BuildGroup(writer);
    const bool has_followers = group.last != &writer;
    if (has_followers) {
        // Ensure a pre-allocated error slot exists before WAL I/O so no heap
        // allocation occurs after WAL bytes may have reached storage.
        EnsureErrorSlot();
    }
    guard.TakeOn(group.last, group.writer_count);

    auto reservation = reserve_group(group.total_count);
    SequenceNumber assigned = reservation.first_sequence;
    for (Writer* cur = &writer;; cur = cur->link_newer) {
        cur->sequence = assigned;
        assigned += cur->batch->count();
        if (cur == group.last) {
            break;
        }
    }

    Status wal_status;
    {
        SequenceGuard restore(*group.batch);
        group.batch->SetSequence(reservation.first_sequence);
        wal_status = persist_wal(lock, *group.batch, writer.sync, *reservation.log);
    }
    if (!wal_status.has_value()) {
        if (!lock.owns_lock()) {
            lock.lock();
        }
        std::shared_ptr<const Status> err_ptr =
            has_followers ? StoreGroupError(wal_status) : nullptr;
        lock.unlock();
        guard.Dismiss();
        Complete(writer, group.last, group.writer_count, err_ptr);
        return wal_status;
    }
    if (has_sticky_error()) {
        if (!lock.owns_lock()) {
            lock.lock();
        }
        const Status sticky = get_sticky_error();
        std::shared_ptr<const Status> err_ptr = has_followers ? StoreGroupError(sticky) : nullptr;
        lock.unlock();
        guard.Dismiss();
        Complete(writer, group.last, group.writer_count, err_ptr);
        return sticky;
    }

    // True single-writer fast path: no followers, no other writer arrived
    // during WAL I/O, and the pipeline is idle -> insert via zero-atomic
    // `commit_single` without touching `pipeline_mutex_` or re-locking `mutex_`!
    if (!has_followers && newest_writer_.load(std::memory_order_acquire) == &writer &&
        !has_in_flight_pipeline()) {
        if (lock.owns_lock()) {
            lock.unlock();
        }
        std::exception_ptr thrown;
        try {
            commit_single(*writer.batch, writer.sequence, *reservation.memtable);
        } catch (...) {
            thrown = std::current_exception();
            lock.lock();
            on_insert_exception();
            lock.unlock();
            guard.Dismiss();
            Complete(writer, &writer, 1U, nullptr);
            std::rethrow_exception(thrown);
        }
        Status local_result;
        {
            const std::lock_guard plock(pipeline_mutex_);
            publish_group(local_result, reservation.last_sequence, group.total_count, false);
        }
        guard.Dismiss();
        Complete(writer, &writer, 1U, nullptr);
        return local_result;
    }

    if (lock.owns_lock()) {
        lock.unlock();
    }
    guard.Dismiss();
    Writer* const first_follower = has_followers ? writer.link_newer : nullptr;
    const bool fan_out = has_followers && group.total_count >= parallel_insert_min_entries;

    Status local_result;
    PipelineGroup pgroup;
    pgroup.remaining.store(fan_out ? (group.writer_count << 1U) : 0U, std::memory_order_relaxed);
    pgroup.last_sequence = reservation.last_sequence;
    pgroup.total_count = group.total_count;
    pgroup.has_followers = has_followers;
    pgroup.publish_result = &local_result;
    {
        const std::lock_guard plock(pipeline_mutex_);
        EnqueuePipelineLocked(pgroup);
    }

    // Hand off the lock-free WAL queue immediately so the next group starts WAL
    // I/O concurrently while this group inserts into MemTable.
    DetachAndWakeNextLeader(group.last, group.writer_count);

    if (fan_out) {
        for (Writer* follower = first_follower; follower != nullptr;) {
            Writer* next = follower->link_newer;
            follower->memtable = reservation.memtable;
            follower->parallel_group = &pgroup;
            SignalState(follower->state, BucketFor(follower),
                        static_cast<std::uint8_t>(WriterPhase::ParallelInsert));
            follower = next;
        }
    }

    std::exception_ptr thrown;
    try {
        insert_concurrent(*writer.batch, writer.sequence, *reservation.memtable);
        if (!fan_out) {
            for (Writer* follower = first_follower; follower != nullptr;
                 follower = follower->link_newer) {
                insert_concurrent(*follower->batch, follower->sequence, *reservation.memtable);
            }
        }
    } catch (...) {
        thrown = std::current_exception();
        lock.lock();
        on_insert_exception();
        pgroup.insert_failed.store(true, std::memory_order_release);
        lock.unlock();
    }

    if (fan_out) {
        const std::size_t prev = pgroup.remaining.fetch_sub(2U, std::memory_order_acq_rel);
        if ((prev >> 1U) > 1U) {
            WaitUntilRemainingZero(pgroup.remaining, BucketFor(&pgroup));
        }
    }

    bool self_published = false;
    {
        const std::lock_guard plock(pipeline_mutex_);
        pgroup.ready_to_publish = true;
        while (PipelineGroup* head = pipeline_head_.load(std::memory_order_relaxed)) {
            if (!head->ready_to_publish) {
                break;
            }
            publish_group(*head->publish_result, head->last_sequence, head->total_count,
                          head->insert_failed.load(std::memory_order_acquire));
            if (head->has_followers && !head->publish_result->has_value()) {
                head->shared_error = StoreGroupErrorLocked(*head->publish_result);
            }
            PipelineGroup* const next_group = head->next;
            if (next_group == nullptr) {
                pipeline_tail_ = nullptr;
            }
            // Publish removal AFTER `publish_group` finishes so `has_in_flight_pipeline()`
            // (acquire load) strictly orders `PublishMutableMemoryUsage()` before rotation.
            pipeline_head_.store(next_group, std::memory_order_release);
            if (head == &pgroup) {
                self_published = true;
            } else {
                SignalState(head->publish_state, BucketFor(head), PublishDone);
            }
        }
        if (pipeline_head_.load(std::memory_order_relaxed) == nullptr &&
            pipeline_drain_waiters_ > 0U) {
            pipeline_drained_cv_.notify_all();
        }
    }

    if (!self_published) {
        static_cast<void>(
            WaitUntilStateNot(pgroup.publish_state, PublishWaiting, BucketFor(&pgroup)));
    }
    WakePipelineFollowers(first_follower, pgroup.shared_error);
    if (thrown != nullptr) {
        std::rethrow_exception(thrown);
    }
    return local_result;
}
// GCOVR_EXCL_STOP

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_WRITE_PATH_H_
