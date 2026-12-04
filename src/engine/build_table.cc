#include "engine/build_table.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <utility>

#include "base/result_internal.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/bytes.h"

namespace modern_leveldb {
namespace {

// Adds the entries from the iterator's position to a table in the file and
// finishes the table, which closes the file. Returns the table's size and
// leaves the last added key in `largest`.
Result<std::uint64_t> WriteTable(std::unique_ptr<WritableFile> file,
                                 const InternalKeyComparator& comparator,
                                 const TableBuilderOptions& options, MemTable::Iterator& entry,
                                 ByteView& largest) {
    TableBuilder builder(std::move(file), comparator, options);
    for (; entry.valid(); entry.Next()) {
        largest = entry.key();
        if (!builder.AddTrusted(largest, entry.value()).has_value()) {
            break;
        }
    }
    // After an error from Add, Finish only closes the file and returns that error.
    const Status finished = builder.Finish();
    if (!finished.has_value()) {
        return std::unexpected(finished.error());
    }
    return builder.file_size();
}

Status VerifyWrittenTable(TableCache& table_cache, std::uint64_t number, std::uint64_t size) {
    const Result<TableCache::Handle> table = table_cache.Find(number, size);
    if (!table.has_value()) {
        return std::unexpected(table.error());
    }
    return {};
}

FileMetadata MakeTableMetadata(std::uint64_t number, std::uint64_t size, ByteView smallest,
                               ByteView largest) {
    InternalKey smallest_key = TakeTrusted(InternalKey::Decode(smallest));
    InternalKey largest_key = TakeTrusted(InternalKey::Decode(largest));
    FileMetadata metadata{
        .number = number,
        .file_size = size,
        .smallest = std::move(smallest_key),
        .largest = std::move(largest_key),
    };
    return metadata;
}

}  // namespace

Result<std::optional<FileMetadata>> BuildTable(FileSystem& file_system,
                                               const std::filesystem::path& directory,
                                               const InternalKeyComparator& comparator,
                                               const TableBuilderOptions& options,
                                               TableCache& table_cache, const MemTable& memtable,
                                               std::uint64_t number, RateLimiter* rate_limiter,
                                               std::stop_token stop_token) {
    MemTable::Iterator entry(memtable);
    entry.SeekToFirst();
    if (!entry.valid()) {
        return std::optional<FileMetadata>();
    }
    const std::filesystem::path path = TableFileName(directory, number);
    Result<std::unique_ptr<WritableFile>> file = file_system.OpenWritable(path);
    if (!file.has_value()) {
        return std::unexpected(std::move(file).error());
    }
    std::unique_ptr<WritableFile> writable = std::move(*file);
    if (rate_limiter != nullptr) {
        writable =
            NewRateLimitedWritableFile(std::move(writable), *rate_limiter, std::move(stop_token));
    }

    const ByteView smallest = entry.key();
    ByteView largest;
    Result<std::uint64_t> size =
        WriteTable(std::move(writable), comparator, options, entry, largest);
    if (size.has_value()) {
        Status verified = VerifyWrittenTable(table_cache, number, *size);
        if (!verified.has_value()) {
            size = std::unexpected(std::move(verified).error());
        }
    }
    if (!size.has_value()) {
        static_cast<void>(file_system.RemoveFile(path));
        return std::unexpected(std::move(size).error());
    }
    FileMetadata metadata = MakeTableMetadata(number, *size, smallest, largest);
    return std::optional<FileMetadata>(std::move(metadata));
}

}  // namespace modern_leveldb
