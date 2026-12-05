#include "engine/maintenance.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "base/result_internal.h"
#include "engine/build_table.h"
#include "engine/dependency.h"
#include "engine/iterators.h"
#include "engine/table_cache.h"
#include "engine/write_path.h"
#include "format/internal_key.h"
#include "format/range_tombstone.h"
#include "format/write_batch.h"
#include "memory/memtable.h"
#include "metadata/filenames.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"
#include "metadata/version_set.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "platform/file_system.h"
#include "platform/path.h"
#include "table/block_cache.h"
#include "table/table.h"
#include "table/table_builder.h"
#include "wal/wal_io.h"

namespace modern_leveldb {
namespace {

// Reserve two file numbers below FileNumberLimit so the next Database::Open()
// can allocate both its active MANIFEST number and its initial recovery log.
constexpr std::uint64_t RepairFileNumberLimit = FileNumberLimit - 2;

struct SalvagedTable {
    FileMetadata metadata;
    bool newly_created = false;
};

Result<Dependency<FileSystem>> PrepareMaintenanceFileSystem(FileSystem* supplied,
                                                            std::filesystem::path& directory,
                                                            bool allow_weak_namespace_durability) {
    if (supplied != nullptr) {
        return BorrowDependency(supplied);
    }
    return CreateDefaultFileSystem(directory, allow_weak_namespace_durability,
                                   /*allow_mmap_reads=*/false)
        .transform([](std::unique_ptr<FileSystem> file_system) {
            return OwnDependency(std::move(file_system));
        });
}

Result<std::uint64_t> AllocateFileNumber(std::uint64_t& max_file_number) {
    if (max_file_number >= RepairFileNumberLimit) {
        return std::unexpected(Error::Corruption("file numbers exceed the file number limit"));
    }
    return ++max_file_number;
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

Status WriteAndCloseFile(WritableFile& file, ByteView contents) {
    Status status = file.Append(contents);
    if (status.has_value()) {
        status = file.Sync();
    }
    const Status closed = file.Close();
    if (!status.has_value()) {
        return status;
    }
    return closed;
}

void RemoveBestEffort(FileSystem& file_system, std::span<const std::filesystem::path> paths) {
    for (const std::filesystem::path& path : paths) {
        static_cast<void>(file_system.RemoveFile(path));
    }
}

Status FlushRepairMemTable(FileSystem& file_system, const std::filesystem::path& directory,
                           const InternalKeyComparator& comparator,
                           const TableBuilderOptions& table_options, TableCache& table_cache,
                           const MemTable& memtable, std::uint64_t& max_file_number,
                           std::vector<SalvagedTable>& salvaged,
                           std::vector<std::filesystem::path>& created_files) {
    const Result<std::uint64_t> number = AllocateFileNumber(max_file_number);
    if (!number.has_value()) {
        return std::unexpected(number.error());
    }
    Result<std::optional<FileMetadata>> built =
        BuildTable(file_system, directory, comparator, table_options, table_cache, memtable,
                   *number);
    if (!built.has_value()) {
        return std::unexpected(std::move(built).error());
    }
    // GCOVR_EXCL_START: callers only flush non-empty memtables
    if (built->has_value()) {
        created_files.push_back(TableFileName(directory, *number));
        salvaged.push_back(SalvagedTable{.metadata = std::move(**built), .newly_created = true});
    }
    // GCOVR_EXCL_STOP
    return {};
}

Status ConvertLogToTables(FileSystem& file_system, const std::filesystem::path& directory,
                          const InternalKeyComparator& comparator,
                          const TableBuilderOptions& table_options,
                          std::size_t memtable_size_threshold, TableCache& table_cache,
                          std::uint64_t log_number, std::uint64_t& max_file_number,
                          SequenceNumber& max_sequence, std::vector<SalvagedTable>& salvaged,
                          std::vector<std::filesystem::path>& created_files) {
    Result<std::unique_ptr<SequentialFile>> file =
        file_system.OpenSequential(LogFileName(directory, log_number));
    if (!file.has_value()) {
        return std::unexpected(std::move(file).error());
    }
    WalReader reader(std::move(*file));
    auto memtable = std::make_unique<MemTable>(comparator.user_comparator());
    bool has_entries = false;
    bool has_log_sequence = false;
    SequenceNumber log_max_sequence = 0;
    while (true) {
        const WalReadResult event = reader.ReadNext();
        if (!event.has_value()) {
            return std::unexpected(event.error());
        }
        if (!event->has_value()) {
            break;
        }
        const auto* record = std::get_if<WalLogicalRecord>(&**event);
        if (record == nullptr) {
            continue;
        }
        Result<WriteBatchReader> batch = WriteBatchReader::Open(record->data);
        if (!batch.has_value()) {
            continue;
        }
        if (batch->count() > 0) {
            if (batch->sequence() > MaxSequenceNumber ||
                static_cast<std::uint64_t>(batch->count() - 1) >
                    MaxSequenceNumber - batch->sequence()) {
                continue;
            }
            if (has_log_sequence && batch->sequence() <= log_max_sequence) {
                continue;
            }
            const SequenceNumber batch_last = batch->sequence() + batch->count() - 1;
            InsertBatch(*batch, *memtable);
            log_max_sequence = batch_last;
            has_log_sequence = true;
            max_sequence = std::max(max_sequence, batch_last);
            has_entries = true;
            if (memtable->memory_usage() >= memtable_size_threshold) {
                const Status flushed = FlushRepairMemTable(
                    file_system, directory, comparator, table_options, table_cache, *memtable,
                    max_file_number, salvaged, created_files);
                if (!flushed.has_value()) {
                    return flushed;
                }
                memtable = std::make_unique<MemTable>(comparator.user_comparator());
                has_entries = false;
            }
        } else if (batch->sequence() > 0 && batch->sequence() <= MaxSequenceNumber + 1) {
            max_sequence = std::max(max_sequence, batch->sequence() - 1);
        }
    }
    if (!has_entries) {
        return {};
    }
    return FlushRepairMemTable(file_system, directory, comparator, table_options, table_cache,
                               *memtable, max_file_number, salvaged, created_files);
}

struct TableScanSummary {
    bool clean = true;
    std::size_t valid_count = 0;
    SequenceNumber max_sequence = 0;
    std::vector<std::byte> smallest;
    std::vector<std::byte> largest;
};

void ExtendBoundsWithRangeTombstones(const FragmentedRangeTombstoneList* rdels,
                                     const InternalKeyComparator& comparator,
                                     std::vector<std::byte>& smallest,
                                     std::vector<std::byte>& largest,
                                     SequenceNumber& max_sequence) {
    if (rdels == nullptr) {
        return;
    }
    const InternalKey rdel_smallest = TakeTrusted(
        InternalKey::Create(rdels->smallest_user_key(), MaxSequenceNumber, SeekValueKind));
    const InternalKey rdel_largest = TakeTrusted(InternalKey::Create(
        rdels->largest_user_key(), MaxSequenceNumber, ValueKind::RangeDeletion));
    if (smallest.empty() || comparator.Compare(rdel_smallest.encoded(), smallest) < 0) {
        const ByteView enc = rdel_smallest.encoded();
        smallest.assign(enc.begin(), enc.end());
    }
    if (largest.empty() || comparator.Compare(rdel_largest.encoded(), largest) > 0) {
        const ByteView enc = rdel_largest.encoded();
        largest.assign(enc.begin(), enc.end());
    }
    for (std::size_t i = 0; i < rdels->fragment_count(); ++i) {
        max_sequence = std::max(max_sequence, rdels->fragment_sequences(i).front());
    }
}

Result<TableScanSummary> ScanTableEntries(const Table& table,
                                          const InternalKeyComparator& comparator) {
    TableScanSummary summary;
    Table::Iterator it(table, {.fill_cache = false});
    Status moved = it.SeekToFirst();
    while (moved.has_value() && it.valid()) {
        const ByteView key = it.key();
        const Result<InternalKeyView> parsed = ParseInternalKey(key);
        if (!parsed.has_value() ||
            (summary.valid_count > 0 && comparator.Compare(summary.largest, key) >= 0)) {
            summary.clean = false;
            return summary;
        }
        if (summary.valid_count == 0) {
            summary.smallest.assign(key.begin(), key.end());
        }
        summary.largest.assign(key.begin(), key.end());
        summary.max_sequence = std::max(summary.max_sequence, parsed->sequence);
        ++summary.valid_count;
        moved = it.Next();
    }
    if (!moved.has_value()) {
        if (moved.error().code() != ErrorCode::Corruption) {
            return std::unexpected(moved.error());
        }
        summary.clean = false;
    }
    ExtendBoundsWithRangeTombstones(table.range_tombstones().get(), comparator, summary.smallest,
                                    summary.largest, summary.max_sequence);
    return summary;
}

Result<FileMetadata> RewriteSalvagedPrefix(FileSystem& file_system,
                                           const std::filesystem::path& directory,
                                           const InternalKeyComparator& comparator,
                                           const TableBuilderOptions& table_options,
                                           TableCache& table_cache, const Table& source,
                                           std::size_t entry_count, std::uint64_t output_number) {
    const std::filesystem::path out_path = TableFileName(directory, output_number);
    Result<std::unique_ptr<WritableFile>> writable = file_system.OpenWritable(out_path);
    if (!writable.has_value()) {
        return std::unexpected(std::move(writable).error());
    }
    std::vector<std::byte> smallest;
    std::vector<std::byte> largest;
    std::uint64_t size = 0;
    Status write_status;
    {
        TableBuilder builder(std::move(*writable), comparator, table_options);
        Table::Iterator it(source, {.fill_cache = false});
        Status moved = it.SeekToFirst();
        for (std::size_t i = 0; i < entry_count && moved.has_value(); ++i) {
            if (!it.valid()) {
                moved = std::unexpected(Error::Corruption("salvaged table ended early"));
                break;
            }
            const ByteView key = it.key();
            if (i == 0) {
                smallest.assign(key.begin(), key.end());
            }
            largest.assign(key.begin(), key.end());
            write_status = builder.AddTrusted(key, it.value());
            if (!write_status.has_value()) {
                break;
            }
            if (i + 1 < entry_count) {
                moved = it.Next();
            }
        }
        if (!moved.has_value()) {
            write_status = std::move(moved);
        } else if (write_status.has_value()) {
            if (const auto rdels = source.range_tombstones(); rdels != nullptr) {
                for (std::size_t i = 0; i < rdels->fragment_count(); ++i) {
                    const ByteView start = rdels->fragment_start(i);
                    const ByteView end = rdels->fragment_end(i);
                    for (const SequenceNumber seq : rdels->fragment_sequences(i)) {
                        static_cast<void>(builder.AddRangeDeletion(start, end, seq));
                    }
                }
                SequenceNumber ignored_seq = 0;
                ExtendBoundsWithRangeTombstones(rdels.get(), comparator, smallest, largest,
                                                ignored_seq);
            }
            write_status = builder.Finish();
            size = builder.file_size();
        }
    }
    if (!write_status.has_value()) {
        static_cast<void>(file_system.RemoveFile(out_path));
        return std::unexpected(std::move(write_status).error());
    }
    const Result<TableCache::Handle> verified = table_cache.Find(output_number, size);
    if (!verified.has_value()) {
        static_cast<void>(file_system.RemoveFile(out_path));
        return std::unexpected(verified.error());
    }
    return MakeTableMetadata(output_number, size, smallest, largest);
}

Status SalvageTable(FileSystem& file_system, const std::filesystem::path& directory,
                    const InternalKeyComparator& comparator,
                    const TableBuilderOptions& builder_options, const TableOptions& read_options,
                    TableCache& table_cache, std::uint64_t table_number,
                    std::uint64_t& max_file_number, SequenceNumber& max_sequence,
                    std::vector<SalvagedTable>& salvaged,
                    std::vector<std::filesystem::path>& created_files,
                    std::vector<std::filesystem::path>& files_to_archive) {
    const std::filesystem::path path = TableFileName(directory, table_number);
    const Result<std::uint64_t> size = file_system.FileSize(path);
    if (!size.has_value()) {
        return std::unexpected(size.error());
    }
    Result<std::unique_ptr<RandomAccessFile>> file = file_system.OpenRandomAccess(path, *size);
    if (!file.has_value()) {
        return std::unexpected(std::move(file).error());
    }
    Result<std::unique_ptr<Table>> table =
        Table::Open(std::move(*file), *size, comparator, read_options);
    bool filters_intact = true;
    if (!table.has_value()) {
        if (table.error().code() != ErrorCode::Corruption) {
            return std::unexpected(table.error());
        }
        if (read_options.filter_policy.has_value()) {
            Result<std::unique_ptr<RandomAccessFile>> retry_file =
                file_system.OpenRandomAccess(path, *size);
            if (!retry_file.has_value()) {
                return std::unexpected(std::move(retry_file).error());
            }
            TableOptions no_filter = read_options;
            no_filter.filter_policy.reset();
            no_filter.prefix_extractor = nullptr;
            table = Table::Open(std::move(*retry_file), *size, comparator, no_filter);
            filters_intact = false;
        }
        if (!table.has_value()) {
            if (table.error().code() != ErrorCode::Corruption) {
                return std::unexpected(table.error());
            }
            files_to_archive.push_back(path);
            return {};
        }
    }
    Result<TableScanSummary> summary = ScanTableEntries(**table, comparator);
    if (!summary.has_value()) {
        return std::unexpected(std::move(summary).error());
    }
    const bool has_data = summary->valid_count > 0 || (**table).has_range_deletions();
    if (filters_intact && summary->clean && has_data) {
        max_sequence = std::max(max_sequence, summary->max_sequence);
        SalvagedTable entry{
            .metadata = MakeTableMetadata(table_number, *size, summary->smallest, summary->largest),
            .newly_created = false};
        salvaged.push_back(std::move(entry));
        return {};
    }
    files_to_archive.push_back(path);
    if (!has_data) {
        return {};
    }
    const Result<std::uint64_t> output_number = AllocateFileNumber(max_file_number);
    if (!output_number.has_value()) {
        return std::unexpected(output_number.error());
    }
    Result<FileMetadata> rewritten =
        RewriteSalvagedPrefix(file_system, directory, comparator, builder_options, table_cache,
                              **table, summary->valid_count, *output_number);
    if (!rewritten.has_value()) {
        return std::unexpected(std::move(rewritten).error());
    }
    created_files.push_back(TableFileName(directory, *output_number));
    max_sequence = std::max(max_sequence, summary->max_sequence);
    SalvagedTable entry{.metadata = std::move(*rewritten), .newly_created = true};
    salvaged.push_back(std::move(entry));
    return {};
}

// Stream-merges an overlapping group of salvaged tables in strict
// (user_key ASC, sequence DESC, kind DESC) order, deduplicating identical
// (user_key, sequence) entries and emitting non-overlapping SSTables.
Status MergeOverlappingComponent(FileSystem& file_system, const std::filesystem::path& directory,
                                 const InternalKeyComparator& comparator,
                                 const TableBuilderOptions& table_options,
                                 std::uint64_t max_file_size, TableCache& table_cache,
                                 std::span<const SalvagedTable> component,
                                 std::uint64_t& max_file_number,
                                 std::vector<FileMetadata>& resolved,
                                 std::vector<std::filesystem::path>& created_files,
                                 std::vector<std::filesystem::path>& intermediate_files,
                                 std::vector<std::filesystem::path>& files_to_archive) {
    RangeDelAggregator rdel_agg;
    for (const SalvagedTable& table : component) {
        Result<TableCache::Handle> opened =
            table_cache.Find(table.metadata.number, table.metadata.file_size);
        if (!opened.has_value()) {
            return std::unexpected(std::move(opened).error());
        }
        rdel_agg.AddTombstones((**opened).range_tombstones());
    }

    VersionEdit edit;
    for (const SalvagedTable& table : component) {
        static_cast<void>(edit.AddFile(0, table.metadata));
    }
    const Version empty_base;
    auto version = std::make_shared<const Version>(
        VersionBuilder::BuildTrusted(comparator, empty_base, edit));
    std::vector<std::unique_ptr<InternalIterator>> children;
    AppendLevelIterators(version, 0, version->files(0), table_cache, comparator,
                         {.fill_cache = false}, children);
    std::unique_ptr<InternalIterator> merged = NewMergingIterator(comparator, std::move(children));

    std::unique_ptr<TableBuilder> builder;
    std::uint64_t out_number = 0;
    std::filesystem::path out_path;
    std::vector<std::byte> smallest;
    std::vector<std::byte> largest;

    const auto abort_open_output = [&]() {
        if (builder != nullptr) {
            builder.reset();
            static_cast<void>(file_system.RemoveFile(out_path));
        }
    };
    const auto finish_open_output = [&]() -> Status {
        const Status finished = builder->Finish();
        const std::uint64_t size = builder->file_size();
        builder.reset();
        if (!finished.has_value()) {
            static_cast<void>(file_system.RemoveFile(out_path));
            return finished;
        }
        const Result<TableCache::Handle> verified = table_cache.Find(out_number, size);
        if (!verified.has_value()) {
            static_cast<void>(file_system.RemoveFile(out_path));
            return std::unexpected(verified.error());
        }
        created_files.push_back(out_path);
        resolved.push_back(MakeTableMetadata(out_number, size, smallest, largest));
        return {};
    };

    std::optional<std::vector<std::byte>> last_user_key;
    SequenceNumber last_sequence = 0;
    Status moved = merged->SeekToFirst();
    while (moved.has_value() && merged->valid()) {
        const ByteView key = merged->key();
        const InternalKeyView parsed = TakeTrusted(ParseInternalKey(key));
        if (rdel_agg.IsCovered(parsed.user_key, parsed.sequence, MaxSequenceNumber)) {
            moved = merged->Next();
            continue;
        }
        const bool same_user_key =
            last_user_key.has_value() &&
            comparator.user_comparator().Compare(*last_user_key, parsed.user_key) == 0;
        if (same_user_key && parsed.sequence == last_sequence) {
            moved = merged->Next();
            continue;
        }
        if (builder != nullptr && !same_user_key && builder->file_size() >= max_file_size) {
            if (const Status finished = finish_open_output(); !finished.has_value()) {
                return finished;
            }
        }
        if (builder == nullptr) {
            const Result<std::uint64_t> number = AllocateFileNumber(max_file_number);
            if (!number.has_value()) {
                return std::unexpected(number.error());
            }
            out_number = *number;
            out_path = TableFileName(directory, out_number);
            Result<std::unique_ptr<WritableFile>> writable = file_system.OpenWritable(out_path);
            if (!writable.has_value()) {
                return std::unexpected(std::move(writable).error());
            }
            builder = std::make_unique<TableBuilder>(std::move(*writable), comparator,
                                                     table_options);
            smallest.assign(key.begin(), key.end());
        }
        largest.assign(key.begin(), key.end());
        const Status added = builder->AddTrusted(key, merged->value());
        if (!added.has_value()) {
            abort_open_output();
            return added;
        }
        last_user_key.emplace(parsed.user_key.begin(), parsed.user_key.end());
        last_sequence = parsed.sequence;
        moved = merged->Next();
    }
    if (!moved.has_value()) {
        abort_open_output();
        return moved;
    }
    if (builder != nullptr) {
        if (const Status finished = finish_open_output(); !finished.has_value()) {
            return finished;
        }
    }

    for (const SalvagedTable& table : component) {
        const std::filesystem::path path = TableFileName(directory, table.metadata.number);
        if (table.newly_created) {
            intermediate_files.push_back(path);
        } else {
            files_to_archive.push_back(path);
        }
    }
    return {};
}

Status ResolveOverlappingTables(FileSystem& file_system, const std::filesystem::path& directory,
                                const InternalKeyComparator& comparator,
                                const TableBuilderOptions& table_options,
                                std::uint64_t max_file_size, TableCache& table_cache,
                                std::vector<SalvagedTable>& salvaged,
                                std::uint64_t& max_file_number,
                                std::vector<FileMetadata>& resolved,
                                std::vector<std::filesystem::path>& created_files,
                                std::vector<std::filesystem::path>& intermediate_files,
                                std::vector<std::filesystem::path>& files_to_archive) {
    const Comparator& user_comparator = comparator.user_comparator();
    std::ranges::sort(salvaged, [&](const SalvagedTable& left, const SalvagedTable& right) {
        const int order =
            user_comparator.Compare(left.metadata.smallest.user_key(),
                                    right.metadata.smallest.user_key());
        if (order != 0) {
            return order < 0;
        }
        return left.metadata.number < right.metadata.number;
    });

    std::size_t index = 0;
    while (index < salvaged.size()) {
        std::size_t end = index + 1;
        ByteView component_largest = salvaged[index].metadata.largest.user_key();
        while (end < salvaged.size() &&
               user_comparator.Compare(salvaged[end].metadata.smallest.user_key(),
                                       component_largest) <= 0) {
            if (user_comparator.Compare(salvaged[end].metadata.largest.user_key(),
                                        component_largest) > 0) {
                component_largest = salvaged[end].metadata.largest.user_key();
            }
            ++end;
        }
        if (end == index + 1) {
            resolved.push_back(std::move(salvaged[index].metadata));
        } else {
            const Status merged = MergeOverlappingComponent(
                file_system, directory, comparator, table_options, max_file_size, table_cache,
                std::span<const SalvagedTable>(salvaged).subspan(index, end - index),
                max_file_number, resolved, created_files, intermediate_files, files_to_archive);
            if (!merged.has_value()) {
                return merged;
            }
        }
        index = end;
    }
    return {};
}

Status WriteRepairedManifestAndCurrent(FileSystem& file_system,
                                       const std::filesystem::path& directory,
                                       const Comparator& user_comparator,
                                       std::span<const FileMetadata> resolved,
                                       std::uint64_t manifest_number,
                                       std::uint64_t next_file_number,
                                       SequenceNumber max_sequence) {
    VersionEdit edit;
    edit.SetComparatorName(user_comparator.Name());
    // Set log_number to manifest_number (> every pre-repair .log and < next_file_number)
    // so a crash or archival error after CURRENT swap never replays old .log files.
    edit.SetLogNumber(manifest_number);
    edit.SetPrevLogNumber(0);
    // GCOVR_EXCL_START: repair bounds guarantee valid next_file_number, sequence, and metadata
    if (const Status s = edit.SetNextFileNumber(next_file_number); !s.has_value()) {
        return s;
    }
    if (const Status s = edit.SetLastSequence(max_sequence); !s.has_value()) {
        return s;
    }
    for (const FileMetadata& file : resolved) {
        if (const Status s = edit.AddFile(1, file); !s.has_value()) {
            return s;
        }
    }
    // GCOVR_EXCL_STOP

    const std::filesystem::path manifest_path = DescriptorFileName(directory, manifest_number);
    Result<std::unique_ptr<WritableFile>> manifest_file = file_system.OpenWritable(manifest_path);
    if (!manifest_file.has_value()) {
        return std::unexpected(std::move(manifest_file).error());
    }
    Status manifest_status;
    {
        WalWriter writer(std::move(*manifest_file));
        manifest_status = writer.AddRecord(edit.Encode());
        if (manifest_status.has_value()) {
            manifest_status = writer.Sync();
        }
        const Status manifest_closed = writer.Close();
        if (manifest_status.has_value()) {
            manifest_status = manifest_closed;
        }
    }
    if (!manifest_status.has_value()) {
        static_cast<void>(file_system.RemoveFile(manifest_path));
        return manifest_status;
    }
    if (const Status synced = file_system.SyncDirectory(directory); !synced.has_value()) {
        static_cast<void>(file_system.RemoveFile(manifest_path));
        return synced;
    }

    const std::filesystem::path temp_current = TempFileName(directory, manifest_number);
    Result<std::unique_ptr<WritableFile>> current_file = file_system.OpenWritable(temp_current);
    if (!current_file.has_value()) {
        static_cast<void>(file_system.RemoveFile(manifest_path));
        return std::unexpected(std::move(current_file).error());
    }
    const std::string contents = CurrentFileContents(manifest_number);
    Status written;
    {
        std::unique_ptr<WritableFile> file = std::move(*current_file);
        written = WriteAndCloseFile(*file, AsBytes(contents));
    }
    if (!written.has_value()) {
        static_cast<void>(file_system.RemoveFile(temp_current));
        static_cast<void>(file_system.RemoveFile(manifest_path));
        return written;
    }
    const Status renamed = file_system.RenameFile(temp_current, CurrentFileName(directory));
    if (!renamed.has_value()) {
        static_cast<void>(file_system.RemoveFile(temp_current));
        static_cast<void>(file_system.RemoveFile(manifest_path));
        return renamed;
    }
    return {};
}

Result<std::filesystem::path> UniqueArchivePath(FileSystem& file_system,
                                                const std::filesystem::path& lost_dir,
                                                const std::filesystem::path& filename) {
    std::filesystem::path candidate = lost_dir / filename;
    for (std::uint64_t suffix = 1;; ++suffix) {
        const Result<bool> exists = file_system.FileExists(candidate);
        if (!exists.has_value()) {
            return std::unexpected(exists.error());
        }
        if (!*exists) {
            return candidate;
        }
        std::filesystem::path next = filename;
        next += "." + std::to_string(suffix);
        candidate = lost_dir / next;
    }
}

Status FinalizeReplacedFiles(FileSystem& file_system, const std::filesystem::path& directory,
                             std::span<const std::filesystem::path> intermediate_files,
                             std::span<const std::filesystem::path> files_to_archive,
                             std::optional<Error> first_error) {
    for (const std::filesystem::path& intermediate : intermediate_files) {
        static_cast<void>(RememberFirstError(first_error, file_system.RemoveFile(intermediate)));
    }
    if (!files_to_archive.empty()) {
        const std::filesystem::path lost_dir = directory / "lost";
        for (const std::filesystem::path& source : files_to_archive) {
            const Result<std::filesystem::path> dest =
                UniqueArchivePath(file_system, lost_dir, source.filename());
            if (!dest.has_value()) {
                static_cast<void>(
                    RememberFirstError(first_error, std::unexpected(dest.error())));
                continue;
            }
            static_cast<void>(
                RememberFirstError(first_error, file_system.RenameFile(source, *dest)));
        }
        static_cast<void>(RememberFirstError(first_error, file_system.SyncDirectory(lost_dir)));
    }
    if (!intermediate_files.empty() || !files_to_archive.empty()) {
        static_cast<void>(RememberFirstError(first_error, file_system.SyncDirectory(directory)));
    }
    if (first_error.has_value()) {
        return std::unexpected(std::move(*first_error));
    }
    return {};
}

Status RunDestroy(FileSystem& file_system, const std::filesystem::path& directory) {
    const Result<bool> exists = file_system.FileExists(directory);
    if (!exists.has_value()) {
        return std::unexpected(exists.error());
    }
    if (!*exists) {
        return {};
    }
    Result<std::unique_ptr<FileLock>> lock = file_system.LockFile(LockFileName(directory));
    if (!lock.has_value()) {
        return std::unexpected(std::move(lock).error());
    }
    const Result<std::vector<std::filesystem::path>> entries = file_system.ListDirectory(directory);
    if (!entries.has_value()) {
        return std::unexpected(entries.error());
    }

    std::optional<Error> first_error;
    bool has_unrecognized = false;
    for (const std::filesystem::path& entry : *entries) {
        const std::optional<ParsedFileName> parsed = ParseNativeFileName(entry);
        if (!parsed.has_value()) {
            has_unrecognized = true;
            continue;
        }
        if (parsed->type == FileType::Lock) {
            continue;
        }
        static_cast<void>(
            RememberFirstError(first_error, file_system.RemoveFile(directory / entry.filename())));
    }
#if defined(_WIN32)
    // Windows opens LOCK without FILE_SHARE_DELETE, so the handle must close before DeleteFileW.
    lock->reset();
    static_cast<void>(
        RememberFirstError(first_error, file_system.RemoveFile(LockFileName(directory))));
#else
    // On POSIX, unlink LOCK while still holding fcntl/process lock so a concurrent opener cannot
    // observe an unlocked file whose directory entry we subsequently unlink.
    static_cast<void>(
        RememberFirstError(first_error, file_system.RemoveFile(LockFileName(directory))));
    lock->reset();
#endif
    if (!first_error.has_value() && !has_unrecognized) {
        static_cast<void>(RememberFirstError(first_error, file_system.RemoveDir(directory)));
    }
    if (first_error.has_value()) {
        return std::unexpected(std::move(*first_error));
    }
    return {};
}

Status RunRepair(FileSystem& file_system, const DatabaseEngineOptions& options,
                 const std::filesystem::path& directory) {
    const Result<bool> exists = file_system.FileExists(directory);
    if (!exists.has_value()) {
        return std::unexpected(exists.error());
    }
    if (!*exists) {
        return std::unexpected(
            Error::NotFound("database directory does not exist: " +
                            PathUtf8(directory).value_or("<unrepresentable>")));
    }

    Result<std::unique_ptr<FileLock>> lock = file_system.LockFile(LockFileName(directory));
    if (!lock.has_value()) {
        return std::unexpected(std::move(lock).error());
    }

    const Result<std::vector<std::filesystem::path>> entries = file_system.ListDirectory(directory);
    if (!entries.has_value()) {
        return std::unexpected(entries.error());
    }

    std::vector<std::uint64_t> log_numbers;
    std::vector<std::uint64_t> table_numbers;
    std::vector<std::filesystem::path> files_to_archive;
    std::uint64_t max_file_number = 0;
    for (const std::filesystem::path& entry : *entries) {
        const std::optional<ParsedFileName> parsed = ParseNativeFileName(entry);
        if (!parsed.has_value()) {
            continue;
        }
        max_file_number = std::max(max_file_number, parsed->number);
        if (parsed->type == FileType::Log) {
            log_numbers.push_back(parsed->number);
        } else if (parsed->type == FileType::Table) {
            table_numbers.push_back(parsed->number);
        } else if (parsed->type == FileType::Descriptor || parsed->type == FileType::Temp) {
            files_to_archive.push_back(directory / entry.filename());
        }
    }
    std::ranges::sort(log_numbers);
    std::ranges::sort(table_numbers);

    const InternalKeyComparator comparator(*options.comparator);
    SequenceNumber max_sequence = 0;
    std::vector<FileMetadata> resolved;
    std::vector<std::filesystem::path> created_files;
    std::vector<std::filesystem::path> intermediate_files;

    // Scope TableCache + BlockCache before cleanup or archival so Windows releases
    // every open table handle prior to deleting or renaming SSTables.
    Status salvage_status;
    {
        BlockCache block_cache(std::size_t{1} << 20U);
        TableOptions read_options{
            .filter_policy = options.table_options.filter_policy,
            .block_cache = &block_cache,
            .cache_index_and_filter_blocks = false,
            .prefix_extractor = options.table_options.prefix_extractor,
            .load_range_deletions = true};
        TableCache table_cache(file_system, directory, comparator, read_options, 64, false);
        std::vector<SalvagedTable> salvaged;

        for (const std::uint64_t log_number : log_numbers) {
            salvage_status = ConvertLogToTables(
                file_system, directory, comparator, options.table_options,
                options.memtable_size_threshold, table_cache, log_number, max_file_number,
                max_sequence, salvaged, created_files);
            if (!salvage_status.has_value()) {
                break;
            }
            files_to_archive.push_back(LogFileName(directory, log_number));
        }

        if (salvage_status.has_value()) {
            for (const std::uint64_t table_number : table_numbers) {
                salvage_status = SalvageTable(
                    file_system, directory, comparator, options.table_options, read_options,
                    table_cache, table_number, max_file_number, max_sequence, salvaged,
                    created_files, files_to_archive);
                if (!salvage_status.has_value()) {
                    break;
                }
            }
        }

        if (salvage_status.has_value()) {
            salvage_status = ResolveOverlappingTables(
                file_system, directory, comparator, options.table_options, options.max_file_size,
                table_cache, salvaged, max_file_number, resolved, created_files,
                intermediate_files, files_to_archive);
        }
    }

    if (!salvage_status.has_value()) {
        RemoveBestEffort(file_system, created_files);
        return salvage_status;
    }

    const Result<std::uint64_t> manifest_number = AllocateFileNumber(max_file_number);
    if (!manifest_number.has_value()) {
        RemoveBestEffort(file_system, created_files);
        return std::unexpected(manifest_number.error());
    }
    const Result<std::uint64_t> next_file_number = AllocateFileNumber(max_file_number);
    if (!next_file_number.has_value()) {
        RemoveBestEffort(file_system, created_files);
        return std::unexpected(next_file_number.error());
    }

    if (!files_to_archive.empty()) {
        // Validate/create lost/ before installing CURRENT so a conflicting regular
        // file named "lost" fails cleanly without mutating CURRENT.
        if (const Status created = file_system.CreateDir(directory / "lost");
            !created.has_value()) {
            RemoveBestEffort(file_system, created_files);
            return created;
        }
    }

    const Status installed = WriteRepairedManifestAndCurrent(
        file_system, directory, *options.comparator, resolved, *manifest_number, *next_file_number,
        max_sequence);
    if (!installed.has_value()) {
        RemoveBestEffort(file_system, created_files);
        return installed;
    }

    // CURRENT is now installed; sync directory before archiving replaced files,
    // never removing already-installed outputs if post-install sync/archival fails.
    std::optional<Error> post_install_error;
    static_cast<void>(RememberFirstError(post_install_error, file_system.SyncDirectory(directory)));
    return FinalizeReplacedFiles(file_system, directory, intermediate_files, files_to_archive,
                                 std::move(post_install_error));
}

}  // namespace

Status DestroyDatabaseEngine(FileSystem* file_system_arg, bool allow_weak_namespace_durability,
                             std::filesystem::path directory) {
    Result<Dependency<FileSystem>> fs_result =
        PrepareMaintenanceFileSystem(file_system_arg, directory, allow_weak_namespace_durability);
#if defined(MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    // On Windows, PrepareDatabaseDirectory returns NotFound only when directory
    // and its parent directory do not exist; DestroyDatabase is idempotent on
    // non-existent directories.
    if (file_system_arg == nullptr && !fs_result.has_value() &&
        fs_result.error().code() == ErrorCode::NotFound) {
        return {};
    }
#endif
    return std::move(fs_result).and_then([&](Dependency<FileSystem> file_system) -> Status {
        return RunDestroy(*file_system.get(), directory);
    });
}

Status RepairDatabaseEngine(DatabaseEngineOptions options, std::filesystem::path directory) {
    if (options.table_options.prefix_extractor != nullptr &&
        options.table_options.prefix_extractor->Name().empty()) {
        return std::unexpected(Error::InvalidArgument("prefix extractor name must not be empty"));
    }
    options.Sanitize();

    return PrepareMaintenanceFileSystem(options.file_system, directory,
                                        options.allow_weak_namespace_durability)
        .and_then([&](Dependency<FileSystem> file_system) -> Status {
            return RunRepair(*file_system.get(), options, directory);
        });
}

}  // namespace modern_leveldb
