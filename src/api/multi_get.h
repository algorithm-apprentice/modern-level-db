#ifndef MODERN_LEVELDB_API_MULTI_GET_H_
#define MODERN_LEVELDB_API_MULTI_GET_H_

#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <thread>
#include <vector>

#include "engine/database.h"
#include "modern_leveldb/db.h"

namespace modern_leveldb::detail {

class DatabaseState;
class SnapshotRegistration;

[[nodiscard]] OwningReadResult ReadBatchKey(DatabaseEngine& engine, ByteView key,
                                            const DatabaseEngineReadOptions& options);
[[nodiscard]] std::jthread StartBatchWorker(std::function<void()> task);

// Concrete batch dependencies, separate from the serial maintenance executor.
// Leaving both callbacks empty uses DatabaseEngine::MultiGet (single pinned
// ReadSources, sorted-key locality, and bounded reusable read worker pool).
// Tests may inject custom read/start hooks to exercise deterministic interleavings.
struct MultiGetRuntime {
    std::function<OwningReadResult(DatabaseEngine&, ByteView, const DatabaseEngineReadOptions&)>
        read{};
    std::function<std::jthread(std::function<void()>)> start{};
};

// The facade validates state, concurrency and snapshot identity before entry.
// Production batches (empty runtime hooks) retain one lock-free SuperVersion
// for all keys without creating a SnapshotRegistry entry; custom test hooks
// retain one implicit SnapshotRegistration across separate engine Gets.
[[nodiscard]] std::vector<OwningReadResult> ReadBatch(
    std::shared_ptr<DatabaseState> state, std::span<const ByteView> keys,
    DatabaseEngineReadOptions options, std::shared_ptr<SnapshotRegistration> snapshot,
    std::size_t max_concurrency, const MultiGetRuntime& runtime = {});

}  // namespace modern_leveldb::detail

#endif  // MODERN_LEVELDB_API_MULTI_GET_H_
