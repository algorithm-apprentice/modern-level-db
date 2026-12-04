#include "diagnostics/summary_database.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "diagnostics/dump_file.h"
#include "format/internal_key.h"
#include "metadata/filenames.h"
#include "metadata/version_edit.h"
#include "metadata/version_set.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "wal/wal_io.h"

namespace modern_leveldb {
namespace {

constexpr std::size_t MaxCurrentBytes = 4096;

struct DiskInventory {
    std::set<std::uint64_t> present_tables;
    std::uint64_t table_count = 0;
    std::uint64_t table_bytes = 0;
    std::uint64_t log_count = 0;
    std::uint64_t log_bytes = 0;
    std::uint64_t manifest_count = 0;
    std::uint64_t temp_count = 0;
    std::uint64_t other_count = 0;
};

struct ManifestSummary {
    std::string comparator_name;
    std::uint64_t log_number = 0;
    std::uint64_t prev_log_number = 0;
    std::uint64_t next_file_number = 0;
    SequenceNumber last_sequence = 0;
    std::uint64_t record_count = 0;
    std::array<std::map<std::uint64_t, std::uint64_t>, NumLevels> live_files;
};

Status AddCheckedBytes(std::uint64_t& total, std::uint64_t delta, std::string_view label) {
    if (delta > std::numeric_limits<std::uint64_t>::max() - total) {
        return std::unexpected(Error::Corruption(std::string(label) + " exceed uint64"));
    }
    total += delta;
    return {};
}

Result<DiskInventory> ScanDirectoryInventory(FileSystem& file_system,
                                             const std::filesystem::path& directory) {
    const Result<std::vector<std::filesystem::path>> entries = file_system.ListDirectory(directory);
    if (!entries.has_value()) {
        return std::unexpected(entries.error());
    }
    DiskInventory inventory;
    for (const std::filesystem::path& entry : *entries) {
        const std::optional<ParsedFileName> parsed = ParseNativeFileName(entry);
        if (!parsed.has_value()) {
            ++inventory.other_count;
            continue;
        }
        const std::filesystem::path full_path = directory / entry.filename();
        if (parsed->type == FileType::Table) {
            const Result<std::uint64_t> size = file_system.FileSize(full_path);
            if (!size.has_value()) {
                return std::unexpected(size.error());
            }
            if (const Status added =
                    AddCheckedBytes(inventory.table_bytes, *size, "disk table bytes");
                !added.has_value()) {
                return std::unexpected(added.error());
            }
            inventory.present_tables.insert(parsed->number);
            ++inventory.table_count;
        } else if (parsed->type == FileType::Log) {
            const Result<std::uint64_t> size = file_system.FileSize(full_path);
            if (!size.has_value()) {
                return std::unexpected(size.error());
            }
            if (const Status added = AddCheckedBytes(inventory.log_bytes, *size, "disk log bytes");
                !added.has_value()) {
                return std::unexpected(added.error());
            }
            ++inventory.log_count;
        } else if (parsed->type == FileType::Descriptor) {
            ++inventory.manifest_count;
        } else if (parsed->type == FileType::Temp) {
            ++inventory.temp_count;
        }
    }
    return inventory;
}

Result<std::uint64_t> ReadCurrentManifestNumber(FileSystem& file_system,
                                                const std::filesystem::path& directory) {
    Result<std::unique_ptr<SequentialFile>> file =
        file_system.OpenSequential(CurrentFileName(directory));
    if (!file.has_value()) {
        return std::unexpected(std::move(file).error());
    }
    std::string contents;
    std::array<std::byte, 64> buffer{};
    while (true) {
        const Result<std::size_t> read = (*file)->Read(buffer);
        if (!read.has_value()) {
            return std::unexpected(read.error());
        }
        if (*read > buffer.size()) {
            return std::unexpected(Error::Io("CURRENT returned an oversized read"));
        }
        if (*read == 0) {
            break;
        }
        if (*read > MaxCurrentBytes - contents.size()) {
            return std::unexpected(Error::Corruption("CURRENT file exceeds maximum size"));
        }
        contents.append(AsStringView(ByteView(buffer).first(*read)));
    }
    return ParseCurrentFileContents(contents);
}

Result<ManifestSummary> ReplayManifestSummary(FileSystem& file_system,
                                              const std::filesystem::path& directory,
                                              std::uint64_t manifest_number) {
    if (manifest_number >= FileNumberLimit) {
        return std::unexpected(
            Error::Corruption("CURRENT manifest number exceeds the file number limit"));
    }
    Result<std::unique_ptr<SequentialFile>> file =
        file_system.OpenSequential(DescriptorFileName(directory, manifest_number));
    if (!file.has_value()) {
        return std::unexpected(std::move(file).error());
    }
    WalReader reader(std::move(*file));
    std::optional<std::string> comparator_name;
    std::optional<std::uint64_t> log_number;
    std::uint64_t prev_log_number = 0;
    std::optional<std::uint64_t> next_file_number;
    std::optional<SequenceNumber> last_sequence;
    std::uint64_t largest_number = 0;
    std::set<std::uint64_t> live_numbers;
    ManifestSummary summary;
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
            const auto& corruption = std::get<WalCorruption>(**event);
            return std::unexpected(Error::Corruption(
                "MANIFEST record at offset " + std::to_string(corruption.offset) + ": " +
                std::string(corruption.error.message())));
        }
        Result<VersionEdit> edit = VersionEdit::Decode(record->data);
        if (!edit.has_value()) {
            return std::unexpected(std::move(edit).error());
        }
        ++summary.record_count;
        if (edit->comparator_name().has_value()) {
            if (comparator_name.has_value() && *comparator_name != *edit->comparator_name()) {
                return std::unexpected(Error::Corruption("MANIFEST changes comparator name"));
            }
            comparator_name = *edit->comparator_name();
        }
        if (edit->log_number().has_value()) {
            if (log_number.has_value() && *edit->log_number() < *log_number) {
                return std::unexpected(Error::Corruption("MANIFEST log number decreases"));
            }
            log_number = *edit->log_number();
        }
        if (edit->prev_log_number().has_value()) {
            prev_log_number = *edit->prev_log_number();
        }
        if (edit->next_file_number().has_value()) {
            next_file_number = *edit->next_file_number();
        }
        if (edit->last_sequence().has_value()) {
            last_sequence = *edit->last_sequence();
        }
        largest_number = std::max({largest_number, log_number.value_or(0), prev_log_number});
        for (const DeletedFile& deleted : edit->deleted_files()) {
            if (summary.live_files[deleted.level].erase(deleted.number) == 0) {
                return std::unexpected(Error::Corruption(
                    "MANIFEST deletes file " + std::to_string(deleted.number) +
                    ", which is not live in level " + std::to_string(deleted.level)));
            }
            live_numbers.erase(deleted.number);
        }
        for (const NewFile& added : edit->new_files()) {
            if (!live_numbers.insert(added.file.number).second) {
                return std::unexpected(Error::Corruption(
                    "MANIFEST adds file " + std::to_string(added.file.number) +
                    ", which is already live"));
            }
            summary.live_files[added.level][added.file.number] = added.file.file_size;
            largest_number = std::max(largest_number, added.file.number);
        }
    }
    if (!comparator_name.has_value() || !log_number.has_value() ||
        !next_file_number.has_value() || !last_sequence.has_value()) {
        return std::unexpected(
            Error::Corruption("MANIFEST is missing required counter or comparator metadata"));
    }
    if (*next_file_number > FileNumberLimit) {
        return std::unexpected(
            Error::Corruption("MANIFEST's next file number is beyond the file number limit"));
    }
    if (largest_number >= *next_file_number) {
        return std::unexpected(Error::Corruption(
            "MANIFEST names file or log number " + std::to_string(largest_number) +
            ", which is not below its next file number"));
    }
    summary.comparator_name = std::move(*comparator_name);
    summary.log_number = *log_number;
    summary.prev_log_number = prev_log_number;
    summary.next_file_number = *next_file_number;
    summary.last_sequence = *last_sequence;
    return summary;
}

}  // namespace

Status SummarizeDatabase(FileSystem& file_system, const std::filesystem::path& directory,
                         WritableFile& output) {
    const Result<std::string> escaped_dir = EscapeDiagnosticPath(directory);
    if (!escaped_dir.has_value()) {  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 path conversion failure
        return std::unexpected(escaped_dir.error());  // GCOVR_EXCL_LINE: see PathUtf8
    }
    const Result<DiskInventory> inventory = ScanDirectoryInventory(file_system, directory);
    if (!inventory.has_value()) {
        return std::unexpected(inventory.error());
    }
    const Result<std::uint64_t> manifest_number = ReadCurrentManifestNumber(file_system, directory);
    if (!manifest_number.has_value()) {
        return std::unexpected(manifest_number.error());
    }
    const Result<ManifestSummary> manifest =
        ReplayManifestSummary(file_system, directory, *manifest_number);
    if (!manifest.has_value()) {
        return std::unexpected(manifest.error());
    }

    // Precompute and validate all level and total byte counts before emitting
    // any stdout lines so corrupt overflows never emit partial output.
    std::array<std::uint64_t, NumLevels> level_bytes{};
    std::uint64_t total_live_files = 0;
    std::uint64_t total_live_bytes = 0;
    std::set<std::uint64_t> live_table_numbers;
    for (std::uint32_t level = 0; level < NumLevels; ++level) {
        for (const auto& [number, file_size] : manifest->live_files[level]) {
            live_table_numbers.insert(number);
            if (const Status added =
                    AddCheckedBytes(level_bytes[level], file_size, "MANIFEST live file bytes");
                !added.has_value()) {
                return added;
            }
        }
        total_live_files += manifest->live_files[level].size();
        if (const Status added =
                AddCheckedBytes(total_live_bytes, level_bytes[level], "MANIFEST live file bytes");
            !added.has_value()) {
            return added;
        }
    }

    const std::string manifest_name =
        DescriptorFileName({}, *manifest_number).filename().string();
    std::string header = "summary version=1 directory='" + *escaped_dir + "' current='" +
                         manifest_name + "' comparator='" +
                         EscapeDiagnosticBytes(AsBytes(manifest->comparator_name)) +
                         "' records=" + std::to_string(manifest->record_count) +
                         " next_file=" + std::to_string(manifest->next_file_number) +
                         " log_number=" + std::to_string(manifest->log_number) +
                         " prev_log_number=" + std::to_string(manifest->prev_log_number) +
                         " last_sequence=" + std::to_string(manifest->last_sequence);
    if (const Status written = AppendDiagnosticLine(output, std::move(header));
        !written.has_value()) {
        return written;
    }

    for (std::uint32_t level = 0; level < NumLevels; ++level) {
        std::string level_line = "level=" + std::to_string(level) +
                                 " files=" + std::to_string(manifest->live_files[level].size()) +
                                 " bytes=" + std::to_string(level_bytes[level]);
        if (const Status written = AppendDiagnosticLine(output, std::move(level_line));
            !written.has_value()) {
            return written;
        }
    }

    std::uint64_t missing_tables = 0;
    for (const std::uint64_t number : live_table_numbers) {
        if (!inventory->present_tables.contains(number)) {
            ++missing_tables;
        }
    }
    std::uint64_t orphan_tables = 0;
    for (const std::uint64_t number : inventory->present_tables) {
        if (!live_table_numbers.contains(number)) {
            ++orphan_tables;
        }
    }

    std::string totals = "totals live_files=" + std::to_string(total_live_files) +
                         " live_bytes=" + std::to_string(total_live_bytes) +
                         " disk_tables=" + std::to_string(inventory->table_count) +
                         " disk_table_bytes=" + std::to_string(inventory->table_bytes) +
                         " disk_logs=" + std::to_string(inventory->log_count) +
                         " disk_log_bytes=" + std::to_string(inventory->log_bytes) +
                         " disk_manifests=" + std::to_string(inventory->manifest_count) +
                         " disk_temps=" + std::to_string(inventory->temp_count) +
                         " disk_other=" + std::to_string(inventory->other_count) +
                         " missing_tables=" + std::to_string(missing_tables) +
                         " orphan_tables=" + std::to_string(orphan_tables);
    return AppendDiagnosticLine(output, std::move(totals));
}

}  // namespace modern_leveldb
