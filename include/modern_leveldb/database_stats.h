#ifndef MODERN_LEVELDB_DATABASE_STATS_H_
#define MODERN_LEVELDB_DATABASE_STATS_H_

#include <cstdint>

namespace modern_leveldb {

// Owning snapshot of cumulative database maintenance, batch-read, and
// backpressure counters captured without locking or I/O. Counters start at zero
// when the engine is initialized (so recovery cleanup performed during Open may
// already be reflected), increase monotonically over its lifetime, and are
// sampled independently with relaxed atomics rather than as one cross-field
// atomic snapshot. `multiget_calls` counts non-empty MultiGet batches.
struct DatabaseStats {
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

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_DATABASE_STATS_H_
