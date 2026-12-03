#include "engine/compaction.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "base/result_internal.h"
#include "engine/iterators.h"
#include "metadata/filenames.h"
#include "metadata/version.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "table/table.h"

namespace modern_leveldb {
namespace {

// Bound the next rewrite's overlap relative to this output's target size.
constexpr std::uint64_t GrandparentOverlapFactor = 10;

// Tracks deeper files passed by the input range, not just emitted entries.
// This bounds future overlap even when current records are dropped.
class GrandparentOverlap {
public:
    GrandparentOverlap(const InternalKeyComparator& comparator,
                       std::span<const Version::File> grandparents, std::uint64_t limit) noexcept
        : comparator_(comparator), grandparents_(grandparents), limit_(limit) {}

    // Returns whether the output must end before the entry with this key. The
    // grandparents passed before the first entry do not count.
    bool ShouldStopBefore(ByteView key) noexcept {
        AdvancePast(key);
        if (overlapped_ > limit_) {
            overlapped_ = 0;
            return true;
        }
        return false;
    }

private:
    void AdvancePast(ByteView key) noexcept {
        while (next_ < grandparents_.size() &&
               comparator_.Compare(key, grandparents_[next_]->largest.encoded()) > 0) {
            if (seen_key_) {
                overlapped_ += grandparents_[next_]->file_size;
            }
            ++next_;
        }
        seen_key_ = true;
    }

    const InternalKeyComparator& comparator_;
    std::span<const Version::File> grandparents_;
    std::uint64_t limit_;
    std::size_t next_ = 0;
    bool seen_key_ = false;
    std::uint64_t overlapped_ = 0;
};

// Checks whether a tombstone could still hide a value below the output level.
// Monotonic user keys let each disjoint level be scanned once.
class BaseLevel {
public:
    BaseLevel(const Version& version, std::uint32_t level,
              const Comparator& user_comparator) noexcept
        : version_(version), first_level_(level + 2), user_comparator_(user_comparator) {}

    // Returns whether no file in the levels below the next one holds the key.
    bool IsBaseLevelForKey(ByteView user_key) noexcept {
        for (std::uint32_t level = first_level_; level < NumLevels; ++level) {
            if (LevelContains(level, user_key)) {
                return false;
            }
        }
        return true;
    }

private:
    bool LevelContains(std::uint32_t level, ByteView user_key) noexcept {
        const std::span<const Version::File> files = version_.files(level);
        std::size_t& next = next_[level];
        while (next < files.size()) {
            const FileMetadata& file = *files[next];
            if (user_comparator_.Compare(user_key, file.largest.user_key()) <= 0) {
                return user_comparator_.Compare(user_key, file.smallest.user_key()) >= 0;
            }
            ++next;
        }
        return false;
    }

    const Version& version_;
    std::uint32_t first_level_;
    const Comparator& user_comparator_;
    std::array<std::size_t, NumLevels> next_{};
};

// Writes the entries that a compaction keeps to verified output tables.
class Outputs {
public:
    Outputs(FileSystem& file_system, const std::filesystem::path& directory,
            const InternalKeyComparator& comparator, const CompactionOptions& options,
            TableCache& table_cache, const CompactionHooks& hooks) noexcept
        : file_system_(file_system),
          directory_(directory),
          comparator_(comparator),
          options_(options),
          table_cache_(table_cache),
          hooks_(hooks) {}

    [[nodiscard]] bool open() const noexcept { return builder_.has_value(); }
    [[nodiscard]] std::span<const FileMetadata> finished() const noexcept { return finished_; }

    // Adds the entry to the open output, opening one if there is none, and
    // finishes the output once it reaches the target file size.
    [[nodiscard]] Status Add(ByteView key, ByteView value) {
        if (!builder_.has_value()) {
            Status opened = Open(key);
            if (!opened.has_value()) {
                return opened;
            }
        }
        const Status added = Append(key, value);
        if (!added.has_value()) {
            return added;
        }
        if (builder_->file_size() >= options_.target_file_size) {
            return Finish();
        }
        return {};
    }

    // Finishes the open output and checks that its table opens.
    [[nodiscard]] Status Finish() {
        const Result<std::uint64_t> finished = FinishBuilder();
        if (!finished.has_value()) {
            return std::unexpected(finished.error());
        }
        const std::uint64_t size = *finished;
        const Result<TableCache::Handle> table = table_cache_.Find(number_, size);
        if (!table.has_value()) {
            return std::unexpected(table.error());
        }
        FileMetadata output = MakeMetadata(size);
        finished_.push_back(std::move(output));
        return {};
    }

private:
    [[nodiscard]] Status Open(ByteView key) {
        number_ = hooks_.new_file_number();
        const std::filesystem::path path = TableFileName(directory_, number_);
        Result<std::unique_ptr<WritableFile>> file = file_system_.OpenWritable(path);
        if (!file.has_value()) {
            return std::unexpected(std::move(file).error());
        }
        builder_.emplace(std::move(*file), comparator_, options_.table_options);
        smallest_.assign(key.begin(), key.end());
        return {};
    }

    [[nodiscard]] Status Append(ByteView key, ByteView value) {
        largest_.assign(key.begin(), key.end());
        return builder_->AddTrusted(key, value);
    }

    [[nodiscard]] Result<std::uint64_t> FinishBuilder() {
        Status finished = builder_->Finish();
        const std::uint64_t size = builder_->file_size();
        builder_.reset();
        if (!finished.has_value()) {
            return std::unexpected(std::move(finished).error());
        }
        return size;
    }

    [[nodiscard]] FileMetadata MakeMetadata(std::uint64_t size) const {
        InternalKey smallest = TakeTrusted(InternalKey::Decode(smallest_));
        InternalKey largest = TakeTrusted(InternalKey::Decode(largest_));
        FileMetadata output{.number = number_,
                            .file_size = size,
                            .smallest = std::move(smallest),
                            .largest = std::move(largest)};
        return output;
    }

    FileSystem& file_system_;
    const std::filesystem::path& directory_;
    const InternalKeyComparator& comparator_;
    const CompactionOptions& options_;
    TableCache& table_cache_;
    const CompactionHooks& hooks_;
    std::optional<TableBuilder> builder_;
    std::uint64_t number_ = 0;
    std::vector<std::byte> smallest_;
    std::vector<std::byte> largest_;
    std::vector<FileMetadata> finished_;
};

class VisibleHistory {
public:
    explicit VisibleHistory(const Comparator& comparator) noexcept : comparator_(comparator) {}

    bool ShouldDrop(const InternalKeyView& entry, SequenceNumber smallest_snapshot,
                    BaseLevel& base_level) {
        StartUserKey(entry.user_key);
        // A visible preceding entry shadows either kind. An unshadowed deletion
        // needs its own snapshot visibility and no deeper value to hide.
        const bool drop =
            (last_sequence_.has_value() && *last_sequence_ <= smallest_snapshot) ||
            (entry.kind == ValueKind::Deletion && entry.sequence <= smallest_snapshot &&
             base_level.IsBaseLevelForKey(entry.user_key));
        last_sequence_ = entry.sequence;
        return drop;
    }

private:
    void StartUserKey(ByteView key) {
        if (!user_key_.has_value() || comparator_.Compare(key, *user_key_) != 0) {
            user_key_.emplace(key.begin(), key.end());
            last_sequence_.reset();
        }
    }

    const Comparator& comparator_;
    std::optional<std::vector<std::byte>> user_key_;
    std::optional<SequenceNumber> last_sequence_;
};

Status ProcessEntry(InternalIterator& input, SequenceNumber smallest_snapshot,
                    const CompactionHooks& hooks, GrandparentOverlap& grandparents,
                    BaseLevel& base_level, VisibleHistory& history, Outputs& outputs) {
    if (hooks.stop_flag != nullptr && hooks.stop_flag->load(std::memory_order_relaxed)) {
        return std::unexpected(Error::Aborted("compaction stopped"));
    }
    if (hooks.before_entry) {
        const Status before = hooks.before_entry();
        if (!before.has_value()) {
            return std::unexpected(before.error());
        }
    }
    const ByteView key = input.key();
    // Overlap advances for every entry, including records history drops.
    if (grandparents.ShouldStopBefore(key) && outputs.open()) {
        const Status finished = outputs.Finish();
        if (!finished.has_value()) {
            return std::unexpected(finished.error());
        }
    }
    const Result<InternalKeyView> parsed = ParseInternalKey(key);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    if (!history.ShouldDrop(*parsed, smallest_snapshot, base_level)) {
        const Status added = outputs.Add(key, input.value());
        if (!added.has_value()) {
            return std::unexpected(added.error());
        }
    }
    return {};
}

void AppendCompactionInputs(const Compaction& compaction, TableCache& table_cache,
                            const InternalKeyComparator& comparator,
                            std::vector<std::unique_ptr<InternalIterator>>& children) {
    TableReadOptions options;
    options.fill_cache = false;
    for (std::uint32_t which = 0; which < compaction.inputs.size(); ++which) {
        AppendLevelIterators(compaction.version, compaction.level + which, compaction.inputs[which],
                             table_cache, comparator, options, children);
    }
}

Status RunInputEntries(InternalIterator& input, SequenceNumber smallest_snapshot,
                       const CompactionHooks& hooks, GrandparentOverlap& grandparents,
                       BaseLevel& base_level, VisibleHistory& history, Outputs& outputs) {
    Status moved = input.SeekToFirst();
    while (moved.has_value() && input.valid()) {
        Status processed = ProcessEntry(input, smallest_snapshot, hooks, grandparents, base_level,
                                        history, outputs);
        if (!processed.has_value()) {
            return processed;
        }
        moved = input.Next();
    }
    if (!moved.has_value()) {
        return std::unexpected(moved.error());
    }
    return {};
}

Result<VersionEdit> FinishCompaction(FileSystem& file_system,
                                     const std::filesystem::path& directory,
                                     const Compaction& compaction, Outputs& outputs) {
    if (outputs.open()) {
        const Status finished = outputs.Finish();
        if (!finished.has_value()) {
            return std::unexpected(finished.error());
        }
    }
    VersionEdit edit = CompactionEdit(compaction);
    if (outputs.finished().empty()) {
        return edit;
    }
    const Status synced = file_system.SyncDirectory(directory);
    if (!synced.has_value()) {
        return std::unexpected(synced.error());
    }
    for (const FileMetadata& output : outputs.finished()) {
        static_cast<void>(edit.AddFile(compaction.level + 1, output));
    }
    return edit;
}

}  // namespace

std::unique_ptr<InternalIterator> NewCompactionIterator(const Compaction& compaction,
                                                        TableCache& table_cache,
                                                        const InternalKeyComparator& comparator) {
    std::vector<std::unique_ptr<InternalIterator>> children;
    AppendCompactionInputs(compaction, table_cache, comparator, children);
    return NewMergingIterator(comparator, std::move(children));
}

Result<VersionEdit> RunCompaction(FileSystem& file_system, const std::filesystem::path& directory,
                                  const InternalKeyComparator& comparator,
                                  const CompactionOptions& options, TableCache& table_cache,
                                  const Compaction& compaction, InternalIterator& input,
                                  SequenceNumber smallest_snapshot, const CompactionHooks& hooks) {
    const Comparator& user_comparator = comparator.user_comparator();
    GrandparentOverlap grandparents(comparator, compaction.grandparents,
                                    GrandparentOverlapFactor * options.target_file_size);
    BaseLevel base_level(*compaction.version, compaction.level, user_comparator);
    Outputs outputs(file_system, directory, comparator, options, table_cache, hooks);
    VisibleHistory history(user_comparator);

    Status processed = RunInputEntries(input, smallest_snapshot, hooks, grandparents, base_level,
                                       history, outputs);
    if (!processed.has_value()) {
        return std::unexpected(std::move(processed).error());
    }
    return FinishCompaction(file_system, directory, compaction, outputs);
}

}  // namespace modern_leveldb
