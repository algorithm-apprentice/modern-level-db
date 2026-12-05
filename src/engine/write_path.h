#ifndef MODERN_LEVELDB_ENGINE_WRITE_PATH_H_
#define MODERN_LEVELDB_ENGINE_WRITE_PATH_H_

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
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

// Serializes leaders under the database mutex and amortizes WAL work by grouping
// queued followers. Stack writer records stay alive until completion wakes them.
// See docs/learning/07-writes-and-compaction.md.
class WriteQueue final {
public:
    WriteQueue();

    WriteQueue(const WriteQueue&) = delete;
    WriteQueue& operator=(const WriteQueue&) = delete;
    WriteQueue(WriteQueue&&) = delete;
    WriteQueue& operator=(WriteQueue&&) = delete;
    ~WriteQueue() = default;

    // Requires the lock on the database mutex. Waits until the batch has been
    // committed in a group or its writer is at the front. At the front, it
    // prepares, and if that succeeds, commits a group of its batch and the
    // batches of the writers queued behind it, which return the same status. A
    // failed prepare fails only this writer. If a step throws, the writers of the
    // group return Aborted and the exception propagates. Commit may change only
    // the batch's hidden sequence, which the queue restores before completion.
    template <typename Prepare, typename Commit>
    [[nodiscard]] Status Write(std::unique_lock<std::mutex>& lock, EncodedWriteBatch& batch,
                               bool sync, Prepare&& prepare, Commit&& commit);

    // Requires the lock. Queues a writer without a batch that, at the front,
    // calls prepare with force set and completes alone. It is a rotation barrier:
    // a write group ends before it, so the log cannot switch during that commit.
    template <typename Prepare>
    [[nodiscard]] Status Force(std::unique_lock<std::mutex>& lock, Prepare&& prepare);

    // Minimum entry count in a multi-writer group before fanning out MemTable
    // insertions across follower threads. Below this threshold the leader inserts
    // the group directly while still pipelining Stage 1 WAL || Stage 2 MemTable
    // across groups, avoiding two OS condition-variable wakes per tiny Put().
    static constexpr std::uint32_t DefaultParallelInsertMinEntries = 16;

    // Pipelined multi-writer path: single writers on an idle pipeline take the
    // zero-overhead `commit_single` fast path. Multi-writer groups (or writers
    // arriving while an earlier group is inserting into MemTable) persist WAL
    // in strict leader order, then immediately hand off the WAL queue so the
    // next group can write WAL while current group threads insert into MemTable
    // concurrently (fanning out across follower cores when
    // total_count >= parallel_insert_min_entries). Sequence publication occurs
    // strictly in WAL order via `publish_group`.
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
        return !memtable_pipeline_.empty();
    }

    // Returns the number of queued writers, including the front one. Requires the
    // lock.
    [[nodiscard]] std::size_t size() const noexcept { return writers_.size(); }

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
        // PublishWaiting / PublishDone (with optional StateSleepingBit).
        std::atomic<std::uint8_t> publish_state{PublishWaiting};
        Status* publish_result = nullptr;
    };

    struct Writer {
        EncodedWriteBatch* batch;
        bool sync;
        std::atomic<std::uint8_t> state{static_cast<std::uint8_t>(WriterPhase::Queued)};
        SequenceNumber sequence = 0;
        MemTable* memtable = nullptr;
        PipelineGroup* parallel_group = nullptr;
        Writer* next_in_group = nullptr;
        std::shared_ptr<const Status> result{};
    };

    struct Group {
        EncodedWriteBatch* batch;
        Writer* last;
    };

    class LeaderGuard final {
    public:
        LeaderGuard(WriteQueue& queue, std::unique_lock<std::mutex>& lock,
                    const Writer& leader) noexcept
            : queue_(queue), lock_(lock), leader_(leader), last_(&leader) {}
        LeaderGuard(const LeaderGuard&) = delete;
        LeaderGuard& operator=(const LeaderGuard&) = delete;
        LeaderGuard(LeaderGuard&&) = delete;
        LeaderGuard& operator=(LeaderGuard&&) = delete;
        ~LeaderGuard() {
            if (dismissed_) {
                return;
            }
            if (!lock_.owns_lock()) {
                lock_.lock();
            }
            queue_.Complete(leader_, last_, queue_.aborted_);
        }

        void TakeOn(const Writer* last) noexcept { last_ = last; }
        void Dismiss() noexcept { dismissed_ = true; }

    private:
        WriteQueue& queue_;
        std::unique_lock<std::mutex>& lock_;
        const Writer& leader_;
        const Writer* last_;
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

    template <typename Prepare, typename Commit>
    [[nodiscard]] Status Run(std::unique_lock<std::mutex>& lock, EncodedWriteBatch* batch,
                             bool sync, Prepare& prepare, Commit& commit);
    [[nodiscard]] WriterPhase WaitForTurn(std::unique_lock<std::mutex>& lock, Writer& writer);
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
    // Uses the leader directly until the first admitted follower requires group_
    // and returns the selected batch with the group's last writer.
    [[nodiscard]] Group BuildGroup(Writer& leader);
    // Removes the writers from the front through `last`, gives them the result,
    // and wakes the next writer.
    void Complete(const Writer& leader, const Writer* last,
                  const std::shared_ptr<const Status>& result) noexcept;
    void PublishFollowerResult(Writer& writer,
                               const std::shared_ptr<const Status>& result) noexcept;
    void WakeNextWriter() noexcept;
    // Pops `leader..last` from `writers_` and links followers via `next_in_group`.
    // Returns `{first_follower, total_writers}`.
    [[nodiscard]] std::pair<Writer*, std::size_t> PopGroupForPipeline(const Writer& leader,
                                                                      const Writer* last) noexcept;
    void WakePipelineFollowers(Writer* first_follower,
                               const std::shared_ptr<const Status>& result) noexcept;

    std::deque<Writer*> writers_;
    std::deque<PipelineGroup*> memtable_pipeline_;
    std::condition_variable pipeline_drained_cv_;
    std::array<WaiterBucket, WaiterBucketCount> waiter_buckets_{};
    EncodedWriteBatch group_;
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
    if (WaitForTurn(lock, writer) == WriterPhase::Done) {
        lock.lock();
        return *writer.result;
    }

    LeaderGuard guard(*this, lock, writer);
    const Status prepared = prepare(lock, batch == nullptr);
    // A forced writer only prepares.
    if (!prepared.has_value() || batch == nullptr) {
        guard.Dismiss();
        Complete(writer, &writer, nullptr);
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
    guard.TakeOn(group.last);
    Status result;
    CommitRestoringSequence(result, lock, *group.batch, leader.sync, commit);
    guard.Dismiss();
    Complete(leader, group.last, nullptr);
    return result;
}

template <typename Commit>
Status WriteQueue::CommitWriterGroup(std::unique_lock<std::mutex>& lock, Writer& leader,
                                     const Group& group, LeaderGuard& guard, Commit& commit) {
    // Allocate before commit so every taken-on writer receives a status without
    // an allocation after the group may have reached the WAL.
    const auto result = std::make_shared<Status>();
    guard.TakeOn(group.last);
    CommitRestoringSequence(*result, lock, *group.batch, leader.sync, commit);
    guard.Dismiss();
    Complete(leader, group.last, result);
    return *result;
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
    Writer writer{.batch = &batch, .sync = sync};
    const WriterPhase phase = WaitForTurn(lock, writer);
    if (phase == WriterPhase::Done) {
        return *writer.result;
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
        return *writer.result;
    }

    LeaderGuard guard(*this, lock, writer);
    const Status prepared = prepare(lock, false);
    if (!prepared.has_value()) {
        guard.Dismiss();
        Complete(writer, &writer, nullptr);
        return prepared;
    }

    const Group group = BuildGroup(writer);
    // Allocate shared status before WAL I/O only when followers exist, so no
    // allocation occurs after WAL bytes may have reached storage.
    std::shared_ptr<Status> shared_result;
    Status local_result;
    Status* const group_result =
        group.last != &writer ? (shared_result = std::make_shared<Status>()).get() : &local_result;
    guard.TakeOn(group.last);

    std::uint32_t total_count = 0;
    for (auto it = writers_.begin(); it != writers_.end(); ++it) {
        total_count += (*it)->batch->count();
        if (*it == group.last) {
            break;
        }
    }

    auto reservation = reserve_group(total_count);
    SequenceNumber assigned = reservation.first_sequence;
    for (auto it = writers_.begin(); it != writers_.end(); ++it) {
        (*it)->sequence = assigned;
        assigned += (*it)->batch->count();
        if (*it == group.last) {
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
        *group_result = wal_status;
        guard.Dismiss();
        Complete(writer, group.last, shared_result);
        return wal_status;
    }
    if (has_sticky_error()) {
        *group_result = get_sticky_error();
        guard.Dismiss();
        Complete(writer, group.last, shared_result);
        return *group_result;
    }

    // True single-writer fast path: if we had no followers AND no other writer
    // arrived while persisting WAL AND the pipeline is idle, insert using the
    // non-concurrent single-writer MemTable path with zero atomic overhead.
    if (group.last == &writer && writers_.size() == 1U && memtable_pipeline_.empty()) {
        lock.unlock();
        std::exception_ptr thrown;
        try {
            commit_single(*writer.batch, writer.sequence, *reservation.memtable);
        } catch (...) {
            thrown = std::current_exception();
            lock.lock();
            on_insert_exception();
            guard.Dismiss();
            Complete(writer, &writer, nullptr);
            std::rethrow_exception(thrown);
        }
        lock.lock();
        publish_group(*group_result, reservation.last_sequence, total_count, false);
        guard.Dismiss();
        Complete(writer, &writer, nullptr);
        return *group_result;
    }

    guard.Dismiss();
    const auto [first_follower, group_writers] = PopGroupForPipeline(writer, group.last);

    PipelineGroup pgroup;
    const bool fan_out = first_follower != nullptr && total_count >= parallel_insert_min_entries;
    pgroup.remaining.store(fan_out ? (group_writers << 1U) : 0U, std::memory_order_relaxed);
    pgroup.last_sequence = reservation.last_sequence;
    pgroup.total_count = total_count;
    pgroup.publish_result = group_result;
    memtable_pipeline_.push_back(&pgroup);

    // Hand off the WAL queue immediately so the next group can persist its WAL
    // concurrently while this group inserts into the MemTable.
    WakeNextWriter();
    lock.unlock();

    if (fan_out) {
        for (Writer* follower = first_follower; follower != nullptr;) {
            Writer* next = follower->next_in_group;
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
                 follower = follower->next_in_group) {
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

    lock.lock();
    pgroup.ready_to_publish = true;
    while (!memtable_pipeline_.empty() && memtable_pipeline_.front()->ready_to_publish) {
        PipelineGroup* head = memtable_pipeline_.front();
        memtable_pipeline_.pop_front();
        publish_group(*head->publish_result, head->last_sequence, head->total_count,
                      head->insert_failed.load(std::memory_order_acquire));
        SignalState(head->publish_state, BucketFor(head), PublishDone);
    }
    if (memtable_pipeline_.empty()) {
        pipeline_drained_cv_.notify_all();
    }
    lock.unlock();

    static_cast<void>(WaitUntilStateNot(pgroup.publish_state, PublishWaiting, BucketFor(&pgroup)));
    WakePipelineFollowers(first_follower, shared_result);
    if (thrown != nullptr) {
        std::rethrow_exception(thrown);
    }
    return *group_result;
}
// GCOVR_EXCL_STOP

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_WRITE_PATH_H_
