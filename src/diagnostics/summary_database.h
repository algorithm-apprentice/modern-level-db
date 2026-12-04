#ifndef MODERN_LEVELDB_DIAGNOSTICS_SUMMARY_DATABASE_H_
#define MODERN_LEVELDB_DIAGNOSTICS_SUMMARY_DATABASE_H_

#include <filesystem>

#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"

namespace modern_leveldb {

// Emits a read-only offline LSM and disk-file summary for a closed database
// directory or stable offline copy without acquiring LOCK or mutating files.
// The output must not alias any database file. Works with any comparator name
// recorded in MANIFEST. See docs/reference/storage-diagnostics.md.
[[nodiscard]] Status SummarizeDatabase(FileSystem& file_system,
                                       const std::filesystem::path& directory,
                                       WritableFile& output);

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_DIAGNOSTICS_SUMMARY_DATABASE_H_
