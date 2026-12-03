#ifndef MODERN_LEVELDB_ENGINE_ENGINE_STATS_H_
#define MODERN_LEVELDB_ENGINE_ENGINE_STATS_H_

#include <atomic>
#include <cstdint>

namespace modern_leveldb {

struct DatabaseEngineStats {
    std::uint64_t flushes_completed = 0;
    std::uint64_t flush_bytes_written = 0;
    std::uint64_t compactions_completed = 0;
    std::uint64_t compaction_trivial_moves = 0;
    std::uint64_t compaction_bytes_read = 0;
    std::uint64_t compaction_bytes_written = 0;
    std::uint64_t manifest_rotations = 0;
    std::uint64_t write_delays = 0;
    std::uint64_t write_stalls = 0;
    std::uint64_t multiget_calls = 0;
    std::uint64_t multiget_keys = 0;
    std::uint64_t obsolete_files_removed = 0;
};

// Lock-free relaxed atomic maintenance and backpressure counters owned by
// DatabaseEngine. Updated only on maintenance, backpressure, or batch-read
// boundaries so hot point Get/Put paths pay zero shared cache-line contention.
class EngineStats final {
public:
    void RecordFlush(std::uint64_t bytes_written) noexcept {
        flushes_completed_.fetch_add(1, std::memory_order_relaxed);
        flush_bytes_written_.fetch_add(bytes_written, std::memory_order_relaxed);
    }

    void RecordTrivialCompaction() noexcept {
        compactions_completed_.fetch_add(1, std::memory_order_relaxed);
        compaction_trivial_moves_.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordRewriteCompaction(std::uint64_t bytes_read, std::uint64_t bytes_written) noexcept {
        compactions_completed_.fetch_add(1, std::memory_order_relaxed);
        compaction_bytes_read_.fetch_add(bytes_read, std::memory_order_relaxed);
        compaction_bytes_written_.fetch_add(bytes_written, std::memory_order_relaxed);
    }

    void RecordWriteDelay() noexcept { write_delays_.fetch_add(1, std::memory_order_relaxed); }

    void RecordWriteStall() noexcept { write_stalls_.fetch_add(1, std::memory_order_relaxed); }

    void RecordMultiGet(std::uint64_t key_count) noexcept {
        multiget_calls_.fetch_add(1, std::memory_order_relaxed);
        multiget_keys_.fetch_add(key_count, std::memory_order_relaxed);
    }

    void RecordObsoleteFilesRemoved(std::uint64_t count) noexcept {
        obsolete_files_removed_.fetch_add(count, std::memory_order_relaxed);
    }

    [[nodiscard]] DatabaseEngineStats Snapshot(std::uint64_t manifest_rotations) const noexcept {
        return DatabaseEngineStats{
            .flushes_completed = flushes_completed_.load(std::memory_order_relaxed),
            .flush_bytes_written = flush_bytes_written_.load(std::memory_order_relaxed),
            .compactions_completed = compactions_completed_.load(std::memory_order_relaxed),
            .compaction_trivial_moves = compaction_trivial_moves_.load(std::memory_order_relaxed),
            .compaction_bytes_read = compaction_bytes_read_.load(std::memory_order_relaxed),
            .compaction_bytes_written = compaction_bytes_written_.load(std::memory_order_relaxed),
            .manifest_rotations = manifest_rotations,
            .write_delays = write_delays_.load(std::memory_order_relaxed),
            .write_stalls = write_stalls_.load(std::memory_order_relaxed),
            .multiget_calls = multiget_calls_.load(std::memory_order_relaxed),
            .multiget_keys = multiget_keys_.load(std::memory_order_relaxed),
            .obsolete_files_removed = obsolete_files_removed_.load(std::memory_order_relaxed),
        };
    }

private:
    std::atomic<std::uint64_t> flushes_completed_{0};
    std::atomic<std::uint64_t> flush_bytes_written_{0};
    std::atomic<std::uint64_t> compactions_completed_{0};
    std::atomic<std::uint64_t> compaction_trivial_moves_{0};
    std::atomic<std::uint64_t> compaction_bytes_read_{0};
    std::atomic<std::uint64_t> compaction_bytes_written_{0};
    std::atomic<std::uint64_t> write_delays_{0};
    std::atomic<std::uint64_t> write_stalls_{0};
    std::atomic<std::uint64_t> multiget_calls_{0};
    std::atomic<std::uint64_t> multiget_keys_{0};
    std::atomic<std::uint64_t> obsolete_files_removed_{0};
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_ENGINE_STATS_H_
