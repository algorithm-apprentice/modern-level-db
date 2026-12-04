#ifndef MODERN_LEVELDB_ENGINE_MAINTENANCE_H_
#define MODERN_LEVELDB_ENGINE_MAINTENANCE_H_

#include <filesystem>

#include "engine/database.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"

namespace modern_leveldb {

// Destroys recognized database files inside `directory` after acquiring its
// exclusive LOCK file, removing `directory` when no unrecognized files remain.
// Returns OK if `directory` does not exist.
[[nodiscard]] Status DestroyDatabaseEngine(FileSystem* file_system,
                                           bool allow_weak_namespace_durability,
                                           std::filesystem::path directory);

// Recovers surviving logs and SSTables inside `directory`, resolving overlapping
// key ranges into disjoint SSTables at Level 1, writes a fresh MANIFEST +
// CURRENT, and archives replaced or damaged files under `directory / "lost"`.
// Requires exclusive LOCK access.
[[nodiscard]] Status RepairDatabaseEngine(DatabaseEngineOptions options,
                                          std::filesystem::path directory);

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_MAINTENANCE_H_
