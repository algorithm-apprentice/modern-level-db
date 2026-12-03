#ifndef MODERN_LEVELDB_METADATA_VERSION_EDIT_H_
#define MODERN_LEVELDB_METADATA_VERSION_EDIT_H_

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {

inline constexpr std::uint32_t NumLevels = 7;

// Copyable atomic wrapper so FileMetadata stays a C++20 aggregate while allowing
// lock-free concurrent seek-budget decrements across reader threads.
struct SeekBudget {
    std::atomic<std::int64_t> value{0};

    SeekBudget() noexcept = default;
    // Implicit conversion preserves existing literal/int64 initializations and tests.
    SeekBudget(std::int64_t initial) noexcept : value(initial) {}
    SeekBudget(const SeekBudget& other) noexcept
        : value(other.value.load(std::memory_order_relaxed)) {}
    SeekBudget& operator=(const SeekBudget& other) noexcept {
        value.store(other.value.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    SeekBudget& operator=(std::int64_t next) noexcept {
        value.store(next, std::memory_order_relaxed);
        return *this;
    }

    [[nodiscard]] std::int64_t Load() const noexcept {
        return value.load(std::memory_order_relaxed);
    }
    // Atomically decrements by 1 and returns the post-decrement remaining budget.
    [[nodiscard]] std::int64_t Decrement() noexcept {
        return value.fetch_sub(1, std::memory_order_relaxed) - 1;
    }
    operator std::int64_t() const noexcept { return Load(); }
};

struct FileMetadata {
    std::uint64_t number;
    std::uint64_t file_size;
    InternalKey smallest;
    InternalKey largest;
    // Runtime seek budget; not encoded in the MANIFEST.
    mutable SeekBudget allowed_seeks{};
};

struct CompactPointer {
    std::uint32_t level;
    InternalKey key;
};

struct DeletedFile {
    std::uint32_t level;
    std::uint64_t number;

    friend auto operator<=>(const DeletedFile&, const DeletedFile&) = default;
};

struct NewFile {
    std::uint32_t level;
    FileMetadata file;
};

// One MANIFEST record: changes to the live table files and database counters.
// Callers provide uint32-representable field lengths; mutators validate semantic
// constraints, so every accepted edit is encodable.
class VersionEdit final {
public:
    void SetComparatorName(std::string_view name);
    void SetLogNumber(std::uint64_t number) noexcept { log_number_ = number; }
    void SetPrevLogNumber(std::uint64_t number) noexcept { prev_log_number_ = number; }
    [[nodiscard]] Status SetNextFileNumber(std::uint64_t number);
    [[nodiscard]] Status SetLastSequence(SequenceNumber sequence);
    [[nodiscard]] Status AddCompactPointer(std::uint32_t level, InternalKey key);
    [[nodiscard]] Status AddFile(std::uint32_t level, FileMetadata file);
    [[nodiscard]] Status RemoveFile(std::uint32_t level, std::uint64_t number);

    [[nodiscard]] const std::optional<std::string>& comparator_name() const noexcept {
        return comparator_name_;
    }
    [[nodiscard]] std::optional<std::uint64_t> log_number() const noexcept { return log_number_; }
    [[nodiscard]] std::optional<std::uint64_t> prev_log_number() const noexcept {
        return prev_log_number_;
    }
    [[nodiscard]] std::optional<std::uint64_t> next_file_number() const noexcept {
        return next_file_number_;
    }
    [[nodiscard]] std::optional<SequenceNumber> last_sequence() const noexcept {
        return last_sequence_;
    }
    [[nodiscard]] std::span<const CompactPointer> compact_pointers() const noexcept {
        return compact_pointers_;
    }
    [[nodiscard]] const std::set<DeletedFile>& deleted_files() const noexcept {
        return deleted_files_;
    }
    [[nodiscard]] std::span<const NewFile> new_files() const noexcept { return new_files_; }

    // Encodes tagged MANIFEST fields in a deterministic canonical order.
    [[nodiscard]] std::vector<std::byte> Encode() const;
    // Accepts fields in any order. A repeated scalar field keeps its last value.
    [[nodiscard]] static Result<VersionEdit> Decode(ByteView encoded);

private:
    [[nodiscard]] Status DecodeField(std::uint32_t tag, ByteView& input);
    [[nodiscard]] Status DecodeCompactPointer(ByteView& input);
    [[nodiscard]] Status DecodeDeletedFile(ByteView& input);
    [[nodiscard]] Status DecodeNewFile(ByteView& input);

    std::optional<std::string> comparator_name_;
    std::optional<std::uint64_t> log_number_;
    std::optional<std::uint64_t> prev_log_number_;
    std::optional<std::uint64_t> next_file_number_;
    std::optional<SequenceNumber> last_sequence_;
    std::vector<CompactPointer> compact_pointers_;
    std::set<DeletedFile> deleted_files_;
    std::vector<NewFile> new_files_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_METADATA_VERSION_EDIT_H_
