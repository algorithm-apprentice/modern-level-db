#ifndef MODERN_LEVELDB_ENGINE_DATABASE_H_
#define MODERN_LEVELDB_ENGINE_DATABASE_H_

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <source_location>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

#include "base/result_internal.h"
#include "engine/compaction_picker.h"
#include "engine/db_iterator.h"
#include "engine/dependency.h"
#include "engine/engine_stats.h"
#include "engine/rate_limiter.h"
#include "engine/read_worker_pool.h"
#include "engine/seek_statistics.h"
#include "engine/snapshot_registry.h"
#include "engine/super_version.h"
#include "engine/table_cache.h"
#include "engine/write_buffer_state.h"
#include "engine/write_path.h"
#include "format/internal_key.h"
#include "format/write_batch.h"
#include "memory/memtable.h"
#include "metadata/version_edit.h"
#include "metadata/version_set.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"
#include "platform/background_executor.h"
#include "platform/clock.h"
#include "platform/file_system.h"
#include "table/table.h"
#include "table/table_builder.h"
#include "wal/wal_io.h"

namespace modern_leveldb {

struct CompactionHooks;

// Give compaction time before level-0 pressure becomes a hard stall: non-forced
// writes sleep a millisecond once when the current version reaches this count.
inline constexpr std::size_t WriteDelayLevel0FileCountThreshold = 8;
// At this level-0 count, a write that needs a new memtable waits for
// background work. Writes that still have room can proceed.
inline constexpr std::size_t WriteStallLevel0FileCountThreshold = 12;

struct DatabaseEngineOptions {
    // Must outlive the database.
    const Comparator* comparator = &BytewiseComparator();
    bool create_if_missing = false;
    bool error_if_exists = false;
    bool sync_wal_creation = true;
    // Soft threshold for memtable arena-reserved bytes; a write group can exceed it.
    std::size_t memtable_size_threshold = std::size_t{4} << 20U;
    // Compaction splits its outputs at this size.
    std::uint64_t max_file_size = std::uint64_t{2} << 20U;
    // Rotate the MANIFEST once it reaches this size.
    std::uint64_t max_manifest_file_size = DefaultMaxManifestFileSize;
    // Ten are kept for files other than tables.
    std::size_t max_open_files = 1000;
    bool allow_mmap_reads = true;
    TableBuilderOptions table_options{};
    // Without one, the database owns an 8 MiB block cache.
    BlockCache* block_cache = nullptr;
    // Without them, the database uses its admitted native file system, a serial
    // executor, and the system clock. Each must outlive the database. An executor must
    // queue tasks without running them in Schedule, and must eventually run
    // every task it accepts while the database is open.
    FileSystem* file_system = nullptr;
    BackgroundExecutor* executor = nullptr;
    Clock* clock = nullptr;
    // Applies only to the owned Windows backend, never to an injected filesystem.
    bool allow_weak_namespace_durability = false;
    bool reuse_table_readers = false;
    // Maximum number of write buffers (1 mutable + remaining queued immutables).
    std::size_t max_write_buffer_number = 2;
    // Places heap-allocated SSTable index and filter blocks in block_cache.
    bool cache_index_and_filter_blocks = false;
    // Maximum parallel subcompaction workers for a single rewrite compaction.
    std::size_t max_subcompactions = 1;
    // Level target byte policy (static geometric or dynamic backward-scaled).
    CompactionPolicy compaction_policy{};
    // Aggregate background SSTable write rate limit in bytes/sec (0 disables).
    std::uint64_t background_write_rate_bytes_per_sec = 0;

    // Clips resource policy to supported ranges: max_open_files to 74
    // through 50,000, memtable_size_threshold to 64 KiB through 1 GiB, max_file_size to
    // 1 MiB through 1 GiB, the block size to 1 KiB through 4 MiB,
    // max_write_buffer_number to 2 through 64, max_subcompactions to 1 through 16,
    // max_bytes_for_level_base to 1 MiB through 10 GiB, and
    // max_bytes_for_level_multiplier to 2.0 through 100.0 (non-finite -> 10.0).
    void Sanitize() noexcept;
};

struct DatabaseEngineReadOptions {
    // The sequence of a GetSnapshot registration that is not yet released;
    // without one, reads see the last sequence.
    std::optional<SequenceNumber> snapshot{};
    bool fill_cache = true;
    bool prefix_same_as_start = false;
    std::size_t readahead_size = 0;
};

struct ApproximateSizeRange {
    ByteView start{};
    ByteView limit{};
};

struct DatabaseEngineLevelState {
    std::size_t file_count = 0;
    std::uint64_t file_bytes = 0;
};

struct DatabaseEngineState {
    std::array<DatabaseEngineLevelState, NumLevels> levels{};

    SequenceNumber last_sequence = 0;
    std::size_t snapshot_count = 0;
    std::optional<SequenceNumber> oldest_snapshot_sequence;

    std::size_t write_queue_depth = 0;
    std::size_t mutable_memtable_bytes = 0;
    std::optional<std::size_t> immutable_memtable_bytes;

    std::size_t protected_output_count = 0;
    bool background_work_scheduled = false;
    std::optional<Error> sticky_error;
};

// Coordinates visibility, durability, and reclamation. The mutex protects
// topology, queues, snapshots, and publication; serialized memtable insertion
// and file I/O can run outside it with retained sources.
// Methods support concurrent calls, never races with destruction.
class DatabaseEngine final {
    struct PrivateTag {
        explicit PrivateTag() = default;
    };

    struct EnginePolicy {
        std::size_t memtable_size_threshold;
        std::uint64_t max_file_size;
        std::uint64_t max_manifest_file_size;
        bool sync_wal_creation;
        std::size_t max_subcompactions;
        CompactionPolicy compaction_policy;
        TableBuilderOptions table_options;
    };

public:
    using SnapshotRegistration = SnapshotRegistry::Registration;

    // Opens or creates the database in the directory, which it keeps locked.
    [[nodiscard]] static Result<std::unique_ptr<DatabaseEngine>> Open(
        DatabaseEngineOptions options, std::filesystem::path directory);

    DatabaseEngine(PrivateTag, const DatabaseEngineOptions& options,
                   std::filesystem::path directory, Dependency<FileSystem> file_system);
    DatabaseEngine(const DatabaseEngine&) = delete;
    DatabaseEngine& operator=(const DatabaseEngine&) = delete;
    DatabaseEngine(DatabaseEngine&&) = delete;
    DatabaseEngine& operator=(DatabaseEngine&&) = delete;
    // Marks the database as closing, closes the log, waits until no background
    // task is scheduled, and then releases the directory lock last. No other
    // call may be running.
    ~DatabaseEngine();

    // Commits the batch, syncing the log first if asked. After a sticky error,
    // every write returns it.
    [[nodiscard]] Status Write(EncodedWriteBatch& batch, bool sync);

    // Writes the key's value and returns true, or leaves it unchanged and
    // returns false if the key is missing or deleted.
    [[nodiscard]] Result<bool> Get(const ByteView& key, std::vector<std::byte>& value,
                                   const DatabaseEngineReadOptions& options = {});

    // Reads a batch of keys at one pinned SuperVersion snapshot in sorted user-key
    // order, using the caller plus bounded reusable read workers when
    // max_concurrency > 1. Results match the caller's input order.
    [[nodiscard]] std::vector<Result<std::optional<std::vector<std::byte>>>> MultiGet(
        std::span<const ByteView> keys, const DatabaseEngineReadOptions& options = {},
        std::size_t max_concurrency = 1);

    // Returns an iterator that must be destroyed before the database, since its
    // samples of what it reads charge the database's seek budgets.
    [[nodiscard]] std::unique_ptr<DbIterator> NewIterator(
        const DatabaseEngineReadOptions& options = {},
        std::optional<ByteView> lower_bound = std::nullopt,
        std::optional<ByteView> upper_bound = std::nullopt);

    // Registers the last sequence and keeps what it reads until the registration
    // is released. Each call returns a distinct registration.
    [[nodiscard]] SnapshotRegistration* GetSnapshot();
    void ReleaseSnapshot(SnapshotRegistration*& snapshot);

    // Returns an owning snapshot of the current topology and maintenance state.
    [[nodiscard]] Result<DatabaseEngineState> GetState();

    // Returns the configured prefix extractor, or nullptr if none is set.
    [[nodiscard]] const PrefixExtractor* prefix_extractor() const noexcept {
        return policy_.table_options.prefix_extractor;
    }

    // Returns cumulative maintenance, batch-read, and backpressure counters
    // without locking or I/O.
    [[nodiscard]] DatabaseEngineStats GetStats() const noexcept;

    // Estimates approximate on-disk SSTable bytes spanning each [start, limit)
    // user-key range in the current version without acquiring mutex_ or filling
    // the block cache. Inverted or empty ranges yield 0.
    [[nodiscard]] Result<std::vector<std::uint64_t>> GetApproximateSizes(
        std::span<const ApproximateSizeRange> ranges);

    // Switches to a new memtable, even an empty one, and waits until the old one
    // is flushed. Returns the sticky error if there is one.
    [[nodiscard]] Status FlushMemTable();

    // Compacts files overlapping [begin, end] (unbounded when absent) across
    // levels, flushing the current memtable first.
    [[nodiscard]] Status CompactRange(std::optional<ByteView> begin, std::optional<ByteView> end);

    // Explicitly closes the active WAL and waits for background work, returning
    // any sticky error or WAL close error. Safe to call before destruction.
    [[nodiscard]] Status Close();

    // Waits until no background task is scheduled, and returns the sticky error
    // if there is one.
    [[nodiscard]] Status WaitForBackgroundWork();

private:
    // RAII lease over a thread-local cached SuperVersion for lock-free point reads.
    class SuperVersionGuard final {
    public:
        explicit SuperVersionGuard(DatabaseEngine& engine);
        SuperVersionGuard(const SuperVersionGuard&) = delete;
        SuperVersionGuard& operator=(const SuperVersionGuard&) = delete;
        ~SuperVersionGuard();

        void Refresh();
        [[nodiscard]] const SuperVersion* operator->() const noexcept { return lease_.sv; }
        [[nodiscard]] const SuperVersion& operator*() const noexcept { return *lease_.sv; }

    private:
        [[nodiscard]] SuperVersionCache::Lease AcquireLease();

        DatabaseEngine* engine_;
        SuperVersionCache::Lease lease_;
    };

    [[nodiscard]] std::unique_ptr<SuperVersion> AllocateSuperVersion() const;
    void InstallSuperVersion(std::unique_ptr<SuperVersion> storage) noexcept;
    [[nodiscard]] SequenceNumber CaptureReadSequence(SuperVersionGuard& sources,
                                                     const DatabaseEngineReadOptions& options);
    void RecordDepletedSeek(const Version& version, const SeekCharge& seek);
    void ChargeSeekLockFree(const Version& version, const SeekCharge& seek);

    [[nodiscard]] Status Recover(const DatabaseEngineOptions& options);
    [[nodiscard]] Status MakeRoomForWrite(std::unique_lock<std::mutex>& lock, bool force);
    [[nodiscard]] Status SwitchMemTable(std::unique_lock<std::mutex>& lock);
    struct PreparedRotation {
        std::unique_ptr<WalWriter> log;
        std::shared_ptr<MemTable> memtable;
        std::unique_ptr<SuperVersion> super_version;
        std::uint64_t log_number;
    };
    [[nodiscard]] Result<PreparedRotation> PrepareRotation(std::uint64_t number,
                                                           const std::filesystem::path& path);
    void CloseOldLogForRotation(std::unique_lock<std::mutex>& lock);
    struct PipelinedReservation {
        SequenceNumber first_sequence;
        SequenceNumber last_sequence;
        WalWriter* log;
        MemTable* memtable;
    };
    [[nodiscard]] PipelinedReservation ReservePipelinedGroup(std::uint32_t total_count) noexcept;
    [[nodiscard]] Status PersistWalUnlocked(std::unique_lock<std::mutex>& lock,
                                            const EncodedWriteBatch& group, bool sync,
                                            WalWriter& log);
    void PublishPipelinedGroup(Status& out_status, SequenceNumber last_sequence,
                               std::uint32_t total_count, bool insert_failed) noexcept;
    [[nodiscard]] Status CheckManualCompactionState() const;
    [[nodiscard]] bool NeedsCompaction() const;
    [[nodiscard]] bool CanScheduleCompaction() const;
    [[nodiscard]] bool CanRunBackgroundWork() const noexcept;
    [[nodiscard]] bool HasScheduledBackgroundWork() const noexcept;
    [[nodiscard]] bool HasActiveCompaction() const noexcept;
    void WaitForDeeperLevelFlush(std::unique_lock<std::mutex>& lock);
    void MaybeScheduleBackgroundWork();
    void RunDualLaneTask(bool& scheduled,
                         void (DatabaseEngine::*work)(std::unique_lock<std::mutex>&),
                         const char* exception_message);
    void SharedBackgroundCall();
    void FlushImmutable(std::unique_lock<std::mutex>& lock);
    void BackgroundCompaction(std::unique_lock<std::mutex>& lock);
    // Runs the compaction that the current version needs, recording each output
    // number. Returns whether it ran one rather than moving a file.
    [[nodiscard]] bool Compact(std::unique_lock<std::mutex>& lock,
                               std::vector<std::uint64_t>& outputs);
    void InstallTrivialCompaction(const Compaction& compaction, std::unique_lock<std::mutex>& lock);
    [[nodiscard]] CompactionHooks MakeCompactionHooks(std::vector<std::uint64_t>& outputs);
    void RewriteCompaction(const Compaction& compaction, std::unique_lock<std::mutex>& lock,
                           std::vector<std::uint64_t>& outputs);
    // Records the error of applying a compaction's edit, or updates compaction
    // stats, installs the new SuperVersion, and forgets obsolete seek budgets.
    void FinishCompaction(const Status& applied, std::unique_ptr<SuperVersion> next_sv,
                          std::uint64_t bytes_read, std::uint64_t bytes_written,
                          bool trivial) noexcept;
    void RecordReadSample(ByteView internal_key);
    void RemoveObsoleteFiles(std::unique_lock<std::mutex>& lock);
    // Selects and evicts obsolete tables from a directory listing with mutex_ held.
    [[nodiscard]] std::vector<std::filesystem::path> CollectObsoleteFiles(
        std::span<const std::filesystem::path> children);
    void RecordStickyError(const Error& error) noexcept;
    void RecordException(std::string_view context,
                         std::source_location location = std::source_location::current()) noexcept;
    [[nodiscard]] std::unexpected<Error> StickyError() const;

    // Dependencies outlive their users; injected objects remain borrowed.
    Dependency<FileSystem> file_system_;
    Dependency<BlockCache> block_cache_;
    Dependency<Clock> clock_;
    std::unique_ptr<RateLimiter> rate_limiter_;
    std::unique_ptr<FileLock> lock_;

    const EnginePolicy policy_;
    const bool shared_executor_;
    std::filesystem::path directory_;
    InternalKeyComparator comparator_;
    TableCache table_cache_;

    std::mutex mutex_;
    std::condition_variable background_finished_;
    std::unique_ptr<VersionSet> versions_;
    SequenceNumber allocated_sequence_ = 0;
    bool pipeline_insert_failed_ = false;
    WriteBufferState write_buffers_;
    SuperVersionCache super_versions_;
    WriteQueue write_queue_;
    SnapshotRegistry snapshots_;
    std::set<std::uint64_t> pending_outputs_;
    SeekStatistics seek_statistics_;
    EngineStats stats_;
    // The last seed of an iterator's read sampling (updated lock-free by NewIterator).
    std::atomic<std::uint32_t> seed_{0};
    TerminalError sticky_error_;
    std::atomic<bool> has_sticky_error_{false};
    bool flush_scheduled_ = false;
    bool compaction_scheduled_ = false;
    bool flush_running_ = false;
    bool compaction_running_ = false;
    std::size_t shared_pending_tasks_ = 0;
    std::size_t manual_compactions_waiting_ = 0;
    bool manual_compaction_active_ = false;
    bool flush_committing_deeper_level_ = false;
    bool log_closed_ = false;
    // Mirror state that a compaction checks without the mutex.
    std::atomic<bool> closing_ = false;
    std::atomic<bool> stop_compaction_ = false;
    std::stop_source background_stop_;

    // Destroyed first, so that workers stop before anything that their tasks use.
    ReadWorkerPool read_pool_;
    Dependency<BackgroundExecutor> flush_executor_;
    Dependency<BackgroundExecutor> compaction_executor_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_DATABASE_H_
