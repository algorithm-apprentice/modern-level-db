#include "engine/compaction.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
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
    BaseLevel(const Version& version, std::uint32_t output_level,
              const Comparator& user_comparator) noexcept
        : version_(version), first_level_(output_level + 1), user_comparator_(user_comparator) {}

    // Returns whether no file in the levels below output_level holds the key.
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
            TableCache& table_cache, const CompactionHooks& hooks, std::stop_token stop_token,
            const FragmentedRangeTombstoneList* surviving_rdels = nullptr,
            std::optional<ByteView> stream_lower = std::nullopt) noexcept
        : file_system_(file_system),
          directory_(directory),
          comparator_(comparator),
          options_(options),
          table_cache_(table_cache),
          hooks_(hooks),
          stop_token_(std::move(stop_token)),
          surviving_rdels_(surviving_rdels) {
        if (stream_lower.has_value()) {
            next_rdel_lower_.emplace(stream_lower->begin(), stream_lower->end());
        }
    }

    [[nodiscard]] bool open() const noexcept { return builder_.has_value(); }
    [[nodiscard]] bool has_surviving_rdels() const noexcept { return surviving_rdels_ != nullptr; }
    [[nodiscard]] std::vector<FileMetadata> TakeFinished() noexcept { return std::move(finished_); }

    // Adds the entry to the open output, opening one if there is none, and
    // finishes the output once it reaches the target file size.
    [[nodiscard]] Status Add(ByteView key, ByteView value, ByteView user_key) {
        const bool same_user_key =
            has_last_user_key_ &&
            comparator_.user_comparator().Compare(user_key, last_user_key_) == 0;
        if (pending_rotate_ && !same_user_key) {
            const Status finished = FinishWithRangeDelCut(user_key);
            if (!finished.has_value()) {
                return finished;
            }
        }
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
        last_user_key_.assign(user_key.begin(), user_key.end());
        has_last_user_key_ = true;
        if (builder_->file_size() >= options_.target_file_size) {
            if (has_surviving_rdels()) {
                pending_rotate_ = true;
                return {};
            }
            return Finish();
        }
        return {};
    }

    // Finishes the open output at a grandparent boundary before `next_user_key`.
    [[nodiscard]] Status FinishBeforeBoundary(ByteView next_user_key) {
        if (comparator_.user_comparator().Compare(next_user_key, last_user_key_) == 0) {
            pending_rotate_ = true;
            return {};
        }
        return FinishWithRangeDelCut(next_user_key);
    }

    // Flushes any open output and any remaining surviving range tombstones up to
    // `stream_upper` (or unbounded when nullopt).
    [[nodiscard]] Status FinishStream(std::optional<ByteView> stream_upper) {
        if (has_surviving_rdels()) {
            const std::optional<ByteView> lower =
                next_rdel_lower_.has_value() ? std::optional<ByteView>(*next_rdel_lower_)
                                             : std::nullopt;
            const std::vector<RangeTombstone> remaining =
                surviving_rdels_->ClipToRange(lower, stream_upper, 0, true);
            if (!remaining.empty()) {
                if (!builder_.has_value()) {
                    const Status opened = Open(std::nullopt);
                    if (!opened.has_value()) {
                        return opened;
                    }
                }
                AppendRangeDeletions(remaining);
            }
        }
        if (builder_.has_value()) {
            return Finish();
        }
        return {};
    }

    // Finishes the open output and checks that its table opens.
    [[nodiscard]] Status Finish() {
        pending_rotate_ = false;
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
    [[nodiscard]] Status FinishWithRangeDelCut(ByteView cut_user_key) {
        const std::optional<ByteView> lower =
            next_rdel_lower_.has_value() ? std::optional<ByteView>(*next_rdel_lower_) : std::nullopt;
        const std::vector<RangeTombstone> slice =
            surviving_rdels_->ClipToRange(lower, cut_user_key, 0, true);
        next_rdel_lower_.emplace(cut_user_key.begin(), cut_user_key.end());
        AppendRangeDeletions(slice);
        return Finish();
    }

    [[nodiscard]] Status Open(std::optional<ByteView> key) {
        number_ = hooks_.new_file_number();
        const std::filesystem::path path = TableFileName(directory_, number_);
        Result<std::unique_ptr<WritableFile>> file = file_system_.OpenWritable(path);
        if (!file.has_value()) {
            return std::unexpected(std::move(file).error());
        }
        std::unique_ptr<WritableFile> writable = std::move(*file);
        if (options_.rate_limiter != nullptr) {
            writable = NewRateLimitedWritableFile(std::move(writable), *options_.rate_limiter,
                                                  stop_token_);
        }
        builder_.emplace(std::move(writable), comparator_, options_.table_options);
        if (key.has_value()) {
            smallest_.assign(key->begin(), key->end());
        } else {
            smallest_.clear();
        }
        largest_.clear();
        return {};
    }

    [[nodiscard]] Status Append(ByteView key, ByteView value) {
        largest_.assign(key.begin(), key.end());
        return builder_->AddTrusted(key, value);
    }

    void AppendRangeDeletions(std::span<const RangeTombstone> tombstones) {
        for (const RangeTombstone& t : tombstones) {
            static_cast<void>(builder_->AddRangeDeletion(t.start, t.end, t.sequence));
            const InternalKey start_bound = TakeTrusted(
                InternalKey::Create(t.start, MaxSequenceNumber, SeekValueKind));
            const InternalKey end_bound = TakeTrusted(
                InternalKey::Create(t.end, MaxSequenceNumber, ValueKind::RangeDeletion));
            if (smallest_.empty() || comparator_.Compare(start_bound.encoded(), smallest_) < 0) {
                const ByteView enc = start_bound.encoded();
                smallest_.assign(enc.begin(), enc.end());
            }
            if (largest_.empty() || comparator_.Compare(end_bound.encoded(), largest_) > 0) {
                const ByteView enc = end_bound.encoded();
                largest_.assign(enc.begin(), enc.end());
            }
        }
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
    std::stop_token stop_token_;
    const FragmentedRangeTombstoneList* surviving_rdels_;
    std::optional<std::vector<std::byte>> next_rdel_lower_;
    std::optional<TableBuilder> builder_;
    std::uint64_t number_ = 0;
    std::vector<std::byte> smallest_;
    std::vector<std::byte> largest_;
    std::vector<std::byte> last_user_key_;
    bool has_last_user_key_ = false;
    bool pending_rotate_ = false;
    std::vector<FileMetadata> finished_;
};

class VisibleHistory {
public:
    explicit VisibleHistory(const Comparator& comparator,
                            const FragmentedRangeTombstoneList* range_tombstones = nullptr) noexcept
        : comparator_(comparator), range_tombstones_(range_tombstones) {}

    bool ShouldDrop(const InternalKeyView& entry, SequenceNumber smallest_snapshot,
                    BaseLevel& base_level) {
        StartUserKey(entry.user_key);
        // A visible preceding entry shadows either kind. An unshadowed deletion
        // needs its own snapshot visibility and no deeper value to hide.
        bool drop =
            (last_sequence_.has_value() && *last_sequence_ <= smallest_snapshot) ||
            (entry.kind == ValueKind::Deletion && entry.sequence <= smallest_snapshot &&
             base_level.IsBaseLevelForKey(entry.user_key));
        if (!drop && range_tombstones_ != nullptr && entry.sequence <= smallest_snapshot) {
            if (range_tombstones_->MaxCoveringTombstoneSeq(entry.user_key, smallest_snapshot) >
                entry.sequence) {
                drop = true;
            }
        }
        last_sequence_ = entry.sequence;
        return drop;
    }

private:
    void StartUserKey(ByteView key) {
        if (!has_user_key_ || comparator_.Compare(key, user_key_) != 0) {
            user_key_.assign(key.begin(), key.end());
            has_user_key_ = true;
            last_sequence_.reset();
        }
    }

    const Comparator& comparator_;
    const FragmentedRangeTombstoneList* range_tombstones_;
    std::vector<std::byte> user_key_;
    bool has_user_key_ = false;
    std::optional<SequenceNumber> last_sequence_;
};

bool HasDeeperOverlap(const Version& version, std::uint32_t output_level,
                      const Comparator& user_comparator, std::optional<ByteView> lower,
                      std::optional<ByteView> upper) noexcept {
    for (std::uint32_t level = output_level + 1; level < NumLevels; ++level) {
        for (const Version::File& file : version.files(level)) {
            if (lower.has_value() &&
                user_comparator.Compare(file->largest.user_key(), *lower) < 0) {
                continue;
            }
            if (upper.has_value() &&
                user_comparator.Compare(file->smallest.user_key(), *upper) >= 0) {
                continue;
            }
            return true;
        }
    }
    return false;
}

Result<std::optional<FragmentedRangeTombstoneList>> CollectRangeDeletionsForSubrange(
    const Compaction& compaction, TableCache& table_cache, const Comparator& user_comparator,
    std::optional<ByteView> lower_bound, std::optional<ByteView> upper_bound) {
    std::vector<RangeTombstone> raw;
    for (const auto& level_inputs : compaction.inputs) {
        for (const Version::File& file : level_inputs) {
            if (lower_bound.has_value() &&
                user_comparator.Compare(file->largest.user_key(), *lower_bound) < 0) {
                continue;
            }
            if (upper_bound.has_value() &&
                user_comparator.Compare(file->smallest.user_key(), *upper_bound) >= 0) {
                continue;
            }
            Result<TableCache::Handle> opened = table_cache.Find(file->number, file->file_size);
            if (!opened.has_value()) {
                return std::unexpected(std::move(opened).error());
            }
            const auto rdels = (**opened).range_tombstones();
            if (rdels == nullptr) {
                continue;
            }
            for (std::size_t i = 0; i < rdels->fragment_count(); ++i) {
                const ByteView start = rdels->fragment_start(i);
                const ByteView end = rdels->fragment_end(i);
                for (const SequenceNumber seq : rdels->fragment_sequences(i)) {
                    raw.push_back({.start = std::vector<std::byte>(start.begin(), start.end()),
                                   .end = std::vector<std::byte>(end.begin(), end.end()),
                                   .sequence = seq});
                }
            }
        }
    }
    if (raw.empty()) {
        return std::optional<FragmentedRangeTombstoneList>();
    }
    return std::optional<FragmentedRangeTombstoneList>(std::in_place, raw, user_comparator);
}

Status ProcessEntry(InternalIterator& input, SequenceNumber smallest_snapshot,
                    const CompactionHooks& hooks, const std::atomic<bool>* local_stop,
                    bool* sibling_cancelled, GrandparentOverlap& grandparents,
                    BaseLevel& base_level, VisibleHistory& history, Outputs& outputs) {
    if (hooks.stop_flag != nullptr && hooks.stop_flag->load(std::memory_order_relaxed)) {
        return std::unexpected(Error::Aborted("compaction stopped"));
    }
    // GCOVR_EXCL_START: timing-dependent sibling cancellation on parallel subcompaction failure
    if (local_stop != nullptr && local_stop->load(std::memory_order_acquire)) {
        if (sibling_cancelled != nullptr) {
            *sibling_cancelled = true;
        }
        return std::unexpected(Error::Aborted("subcompaction sibling stopped"));
    }
    // GCOVR_EXCL_STOP
    if (hooks.before_entry) {
        const Status before = hooks.before_entry();
        if (!before.has_value()) {
            return std::unexpected(before.error());
        }
    }
    const ByteView key = input.key();
    const bool grandparent_stop = grandparents.ShouldStopBefore(key);
    // Overlap advances for every entry, including records history drops.
    if (grandparent_stop && outputs.open() && !outputs.has_surviving_rdels()) {
        const Status finished = outputs.Finish();
        if (!finished.has_value()) {
            return std::unexpected(finished.error());
        }
    }
    const Result<InternalKeyView> parsed = ParseInternalKey(key);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    if (grandparent_stop && outputs.open()) {
        const Status finished = outputs.FinishBeforeBoundary(parsed->user_key);
        if (!finished.has_value()) {
            return std::unexpected(finished.error());
        }
    }
    if (!history.ShouldDrop(*parsed, smallest_snapshot, base_level)) {
        const Status added = outputs.Add(key, input.value(), parsed->user_key);
        if (!added.has_value()) {
            return std::unexpected(added.error());
        }
    }
    return {};
}

void AppendCompactionInputs(const Compaction& compaction, TableCache& table_cache,
                            const InternalKeyComparator& comparator,
                            std::vector<std::unique_ptr<InternalIterator>>& children,
                            std::optional<ByteView> lower_bound,
                            std::optional<ByteView> upper_bound) {
    TableReadOptions options;
    options.fill_cache = false;
    for (std::uint32_t which = 0; which < compaction.inputs.size(); ++which) {
        const std::uint32_t input_level = which == 0 ? compaction.level : compaction.output_level;
        AppendLevelIterators(compaction.version, input_level, compaction.inputs[which],
                             table_cache, comparator, options, children, lower_bound, upper_bound);
    }
}

Status RunInputEntries(InternalIterator& input, const InternalKeyComparator& comparator,
                       SequenceNumber smallest_snapshot, const CompactionHooks& hooks,
                       const std::atomic<bool>* local_stop, bool* sibling_cancelled,
                       std::optional<ByteView> lower_bound, std::optional<ByteView> upper_bound,
                       GrandparentOverlap& grandparents, BaseLevel& base_level,
                       VisibleHistory& history, Outputs& outputs) {
    Status moved;
    if (lower_bound.has_value()) {
        const LookupKey start = LookupKey::CreateTrusted(*lower_bound, MaxSequenceNumber);
        moved = input.Seek(start.internal_key());
    } else {
        moved = input.SeekToFirst();
    }
    std::optional<LookupKey> upper_limit;
    if (upper_bound.has_value()) {
        upper_limit.emplace(LookupKey::CreateTrusted(*upper_bound, MaxSequenceNumber));
    }
    while (moved.has_value() && input.valid()) {
        if (upper_limit.has_value() &&
            comparator.Compare(input.key(), upper_limit->internal_key()) >= 0) {
            break;
        }
        Status processed =
            ProcessEntry(input, smallest_snapshot, hooks, local_stop, sibling_cancelled,
                         grandparents, base_level, history, outputs);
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

Result<std::vector<FileMetadata>> RunSubcompactionStream(
    FileSystem& file_system, const std::filesystem::path& directory,
    const InternalKeyComparator& comparator, const CompactionOptions& options,
    TableCache& table_cache, const Compaction& compaction, InternalIterator& input,
    SequenceNumber smallest_snapshot, const CompactionHooks& hooks, std::stop_token stop_token,
    const std::atomic<bool>* local_stop, bool* sibling_cancelled,
    std::optional<ByteView> lower_bound, std::optional<ByteView> upper_bound,
    const FragmentedRangeTombstoneList* input_rdels) {
    const Comparator& user_comparator = comparator.user_comparator();
    std::optional<FragmentedRangeTombstoneList> surviving_rdels;
    if (input_rdels != nullptr) {
        const bool keep_below_snapshot = HasDeeperOverlap(
            *compaction.version, compaction.output_level, user_comparator, lower_bound,
            upper_bound);
        const std::vector<RangeTombstone> clipped = input_rdels->ClipToRange(
            lower_bound, upper_bound, smallest_snapshot, keep_below_snapshot);
        if (!clipped.empty()) {
            surviving_rdels.emplace(clipped, user_comparator);
        }
    }
    GrandparentOverlap grandparents(comparator, compaction.grandparents,
                                    GrandparentOverlapFactor * options.target_file_size);
    BaseLevel base_level(*compaction.version, compaction.output_level, user_comparator);
    Outputs outputs(file_system, directory, comparator, options, table_cache, hooks,
                    std::move(stop_token), surviving_rdels ? &*surviving_rdels : nullptr,
                    lower_bound);
    VisibleHistory history(user_comparator, input_rdels);

    Status processed =
        RunInputEntries(input, comparator, smallest_snapshot, hooks, local_stop, sibling_cancelled,
                        lower_bound, upper_bound, grandparents, base_level, history, outputs);
    if (!processed.has_value()) {
        return std::unexpected(std::move(processed).error());
    }
    const Status finished = outputs.FinishStream(upper_bound);
    if (!finished.has_value()) {
        return std::unexpected(finished.error());
    }
    return outputs.TakeFinished();
}

Result<VersionEdit> BuildCompactionEdit(FileSystem& file_system,
                                        const std::filesystem::path& directory,
                                        const Compaction& compaction,
                                        std::span<const FileMetadata> finished) {
    VersionEdit edit = CompactionEdit(compaction);
    if (finished.empty()) {
        return edit;
    }
    const Status synced = file_system.SyncDirectory(directory);
    if (!synced.has_value()) {
        return std::unexpected(synced.error());
    }
    for (const FileMetadata& output : finished) {
        static_cast<void>(edit.AddFile(compaction.output_level, output));
    }
    return edit;
}

}  // namespace

std::vector<SubcompactionRange> PlanSubcompactions(const Compaction& compaction,
                                                   const Comparator& user_comparator,
                                                   std::size_t max_subcompactions) {
    if (max_subcompactions <= 1) {
        return {{.lower = std::nullopt, .upper = std::nullopt}};
    }
    std::vector<ByteView> endpoints;
    const auto collect = [&](std::span<const Version::File> files) {
        for (const Version::File& file : files) {
            endpoints.push_back(file->smallest.user_key());
            endpoints.push_back(file->largest.user_key());
        }
    };
    collect(compaction.inputs[0]);
    collect(compaction.inputs[1]);
    collect(compaction.grandparents);
    std::ranges::sort(endpoints, [&](ByteView left, ByteView right) {
        return user_comparator.Compare(left, right) < 0;
    });
    const auto duplicates = std::ranges::unique(endpoints, [&](ByteView left, ByteView right) {
        return user_comparator.Compare(left, right) == 0;
    });
    endpoints.erase(duplicates.begin(), duplicates.end());
    if (endpoints.size() < 3) {
        return {{.lower = std::nullopt, .upper = std::nullopt}};
    }

    const std::size_t interval_count = endpoints.size() - 1;
    std::vector<double> weights(interval_count, 0.0);
    const auto add_weights = [&](std::span<const Version::File> files) {
        for (const Version::File& file : files) {
            const auto lo = static_cast<std::size_t>(
                std::ranges::lower_bound(endpoints, file->smallest.user_key(),
                                         [&](ByteView left, ByteView right) {
                                             return user_comparator.Compare(left, right) < 0;
                                         }) -
                endpoints.begin());
            const auto hi = static_cast<std::size_t>(
                std::ranges::lower_bound(endpoints, file->largest.user_key(),
                                         [&](ByteView left, ByteView right) {
                                             return user_comparator.Compare(left, right) < 0;
                                         }) -
                endpoints.begin());
            const std::size_t start = std::min(lo, interval_count - 1);
            const std::size_t end = std::max(hi, start + 1);
            const double per_interval = std::max(
                1.0, static_cast<double>(file->file_size) / static_cast<double>(end - start));
            for (std::size_t j = start; j < end; ++j) {
                weights[j] += per_interval;
            }
        }
    };
    add_weights(compaction.inputs[0]);
    add_weights(compaction.inputs[1]);

    double total_weight = 0.0;
    for (const double weight : weights) {
        total_weight += weight;
    }

    const double target = std::max(1.0, total_weight / static_cast<double>(max_subcompactions));
    std::vector<ByteView> splits;
    splits.reserve(std::min(max_subcompactions - 1, interval_count - 1));
    double acc = 0.0;
    for (std::size_t j = 0; j + 1 < interval_count; ++j) {
        if (weights[j] <= 0.0) {
            continue;
        }
        acc += weights[j];
        if (splits.size() + 1 < max_subcompactions &&
            acc >= static_cast<double>(splits.size() + 1) * target) {
            splits.push_back(endpoints[j + 1]);
        }
    }

    std::vector<SubcompactionRange> ranges;
    ranges.reserve(splits.size() + 1);
    std::optional<ByteView> lower;
    for (const ByteView split : splits) {
        ranges.push_back({.lower = lower, .upper = split});
        lower = split;
    }
    ranges.push_back({.lower = lower, .upper = std::nullopt});
    return ranges;
}

std::unique_ptr<InternalIterator> NewCompactionIterator(const Compaction& compaction,
                                                        TableCache& table_cache,
                                                        const InternalKeyComparator& comparator,
                                                        std::optional<ByteView> lower_bound,
                                                        std::optional<ByteView> upper_bound) {
    std::vector<std::unique_ptr<InternalIterator>> children;
    AppendCompactionInputs(compaction, table_cache, comparator, children, lower_bound, upper_bound);
    return NewMergingIterator(comparator, std::move(children));
}

Result<VersionEdit> RunCompaction(FileSystem& file_system, const std::filesystem::path& directory,
                                  const InternalKeyComparator& comparator,
                                  const CompactionOptions& options, TableCache& table_cache,
                                  const Compaction& compaction, InternalIterator& input,
                                  SequenceNumber smallest_snapshot, const CompactionHooks& hooks,
                                  const FragmentedRangeTombstoneList* range_tombstones) {
    Result<std::vector<FileMetadata>> finished = RunSubcompactionStream(
        file_system, directory, comparator, options, table_cache, compaction, input,
        smallest_snapshot, hooks, hooks.stop_token, nullptr, nullptr, std::nullopt, std::nullopt,
        range_tombstones);
    if (!finished.has_value()) {
        return std::unexpected(std::move(finished).error());
    }
    return BuildCompactionEdit(file_system, directory, compaction, *finished);
}

Result<VersionEdit> RunParallelCompaction(FileSystem& file_system,
                                          const std::filesystem::path& directory,
                                          const InternalKeyComparator& comparator,
                                          const CompactionOptions& options, TableCache& table_cache,
                                          const Compaction& compaction,
                                          SequenceNumber smallest_snapshot,
                                          const CompactionHooks& hooks) {
    const std::vector<SubcompactionRange> ranges =
        PlanSubcompactions(compaction, comparator.user_comparator(), options.max_subcompactions);
    if (ranges.size() == 1) {
        Result<std::optional<FragmentedRangeTombstoneList>> input_rdels =
            CollectRangeDeletionsForSubrange(compaction, table_cache, comparator.user_comparator(),
                                             std::nullopt, std::nullopt);
        if (!input_rdels.has_value()) {
            return std::unexpected(std::move(input_rdels).error());
        }
        const std::unique_ptr<InternalIterator> input =
            NewCompactionIterator(compaction, table_cache, comparator);
        return RunCompaction(file_system, directory, comparator, options, table_cache, compaction,
                             *input, smallest_snapshot, hooks,
                             input_rdels->has_value() ? &**input_rdels : nullptr);
    }

    const std::size_t count = ranges.size();
    std::vector<std::vector<FileMetadata>> worker_outputs(count);
    std::vector<Status> worker_status(count);
    std::vector<std::exception_ptr> worker_exceptions(count);
    std::atomic<bool> local_stop{false};
    std::stop_source worker_stop;
    const std::stop_callback forward_stop(
        hooks.stop_token, [&worker_stop] { worker_stop.request_stop(); });

    const auto run_worker = [&](std::size_t slot) noexcept {
        try {
            bool sibling_cancelled = false;
            Result<std::optional<FragmentedRangeTombstoneList>> input_rdels =
                CollectRangeDeletionsForSubrange(compaction, table_cache,
                                                 comparator.user_comparator(), ranges[slot].lower,
                                                 ranges[slot].upper);
            Result<std::vector<FileMetadata>> produced;
            if (!input_rdels.has_value()) {
                produced = std::unexpected(std::move(input_rdels).error());
            } else {
                const std::unique_ptr<InternalIterator> input = NewCompactionIterator(
                    compaction, table_cache, comparator, ranges[slot].lower, ranges[slot].upper);
                produced = RunSubcompactionStream(
                    file_system, directory, comparator, options, table_cache, compaction, *input,
                    smallest_snapshot, hooks, worker_stop.get_token(), &local_stop,
                    &sibling_cancelled, ranges[slot].lower, ranges[slot].upper,
                    input_rdels->has_value() ? &**input_rdels : nullptr);
            }
            if (!produced.has_value()) {
                // GCOVR_EXCL_START: sibling cancellation timing depends on thread scheduling
                const bool cancelled_by_sibling =
                    sibling_cancelled ||
                    (local_stop.load(std::memory_order_acquire) &&
                     !hooks.stop_token.stop_requested() &&
                     produced.error().code() == ErrorCode::Aborted);
                if (!cancelled_by_sibling) {
                    worker_status[slot] = std::unexpected(std::move(produced).error());
                    local_stop.store(true, std::memory_order_release);
                    worker_stop.request_stop();
                }
                // GCOVR_EXCL_STOP
                return;
            }
            worker_outputs[slot] = std::move(*produced);
        } catch (...) {
            worker_exceptions[slot] = std::current_exception();
            local_stop.store(true, std::memory_order_release);
            worker_stop.request_stop();
        }
    };

    struct HelperJoiner {
        std::vector<std::jthread>& workers;
        std::atomic<bool>& stop;
        std::stop_source& stop_source;
        bool active = true;
        // GCOVR_EXCL_START: active==true only on OS thread creation failure unwind
        ~HelperJoiner() {
            if (active) {
                stop.store(true, std::memory_order_release);
                stop_source.request_stop();
                workers.clear();
            }
        }
        // GCOVR_EXCL_STOP
    };

    std::vector<std::jthread> helpers;
    helpers.reserve(count - 1);
    {
        HelperJoiner joiner{helpers, local_stop, worker_stop};
        for (std::size_t slot = 1; slot < count; ++slot) {
            helpers.emplace_back([&, slot] { run_worker(slot); });
        }
        run_worker(0);
        helpers.clear();
        joiner.active = false;
    }

    for (const std::exception_ptr& exception : worker_exceptions) {
        if (exception != nullptr) {
            std::rethrow_exception(exception);
        }
    }

    std::optional<std::size_t> aborted_slot;
    for (std::size_t slot = 0; slot < count; ++slot) {
        if (!worker_status[slot].has_value()) {
            if (worker_status[slot].error().code() != ErrorCode::Aborted) {
                return std::unexpected(std::move(worker_status[slot]).error());
            }
            aborted_slot = slot;
        }
    }
    if (aborted_slot.has_value()) {
        return std::unexpected(std::move(worker_status[*aborted_slot]).error());
    }

    std::vector<FileMetadata> all_outputs;
    for (auto& chunk : worker_outputs) {
        for (FileMetadata& file : chunk) {
            all_outputs.push_back(std::move(file));
        }
    }
    return BuildCompactionEdit(file_system, directory, compaction, all_outputs);
}

}  // namespace modern_leveldb
