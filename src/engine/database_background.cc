#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <source_location>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/result_internal.h"
#include "engine/compaction.h"
#include "engine/compaction_picker.h"
#include "engine/database.h"
#include "engine/flush.h"
#include "metadata/filenames.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"
#include "platform/file_system.h"

namespace modern_leveldb {
namespace {

bool KeepFile(const ParsedFileName& file, const std::set<std::uint64_t>& live,
              std::uint64_t log_number, std::uint64_t manifest_number) {
    switch (file.type) {  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/5 default of an exhaustive switch
        case FileType::Log:
            return file.number >= log_number;
        case FileType::Descriptor:
            return file.number >= manifest_number;
        case FileType::Table:
        case FileType::Temp:
            return live.contains(file.number);
        case FileType::Lock:
        case FileType::Current:
            return true;
    }
    // GCOVR_EXCL_START: ParseNativeFileName returns an exhaustive FileType
    return true;
    // GCOVR_EXCL_STOP
}

}  // namespace

Status DatabaseEngine::WaitForBackgroundWork() {
    std::unique_lock lock(mutex_);
    background_finished_.wait(lock, [this] { return !HasScheduledBackgroundWork(); });
    if (sticky_error_.has_value()) {
        return StickyError();
    }
    return {};
}

Status DatabaseEngine::CompactRange(std::optional<ByteView> begin, std::optional<ByteView> end) {
    if (begin.has_value() && end.has_value() &&
        comparator_.user_comparator().Compare(*begin, *end) > 0) {
        return std::unexpected(Error::InvalidArgument("compaction range begin exceeds end"));
    }
    const Status flushed = FlushMemTable();
    if (!flushed.has_value()) {
        return flushed;
    }

    std::uint32_t max_level_with_files = 1;
    {
        std::unique_lock lock(mutex_);
        if (closing_) {
            return std::unexpected(Error::Aborted("the database is closing"));
        }
        if (sticky_error_.has_value()) {
            return StickyError();
        }
        const Version& current = *versions_->current_raw();
        for (std::uint32_t level = 1; level < NumLevels; ++level) {
            for (const Version::File& file : current.files(level)) {
                const bool after_begin =
                    !begin.has_value() ||
                    comparator_.user_comparator().Compare(file->largest.user_key(), *begin) >= 0;
                const bool before_end =
                    !end.has_value() ||
                    comparator_.user_comparator().Compare(file->smallest.user_key(), *end) <= 0;
                if (after_begin && before_end) {
                    max_level_with_files = level;
                    break;
                }
            }
        }
    }

    for (std::uint32_t level = 0; level < max_level_with_files; ++level) {
        std::optional<std::vector<std::byte>> cursor_storage;
        std::optional<ByteView> current_begin = begin;
        bool begin_exclusive = false;
        while (true) {
            std::unique_lock lock(mutex_);
            struct ManualWaitGuard {
                std::size_t& waiting;
                bool active = true;
                void Release() noexcept {
                    if (active) {
                        --waiting;
                        active = false;
                    }
                }
                ~ManualWaitGuard() { Release(); }
            };
            ++manual_compactions_waiting_;
            ManualWaitGuard wait_guard{manual_compactions_waiting_};
            background_finished_.wait(lock, [this] {
                return !compaction_scheduled_ && !compaction_running_ &&
                       !manual_compaction_active_ &&
                       (!flush_committing_deeper_level_ || closing_ || sticky_error_.has_value());
            });
            wait_guard.Release();
            if (closing_) {
                return std::unexpected(Error::Aborted("the database is closing"));
            }
            if (sticky_error_.has_value()) {
                return StickyError();
            }
            const std::shared_ptr<const Version> current = versions_->current();
            const std::optional<Compaction> compaction =
                PickRangeCompaction(current, comparator_, level, current_begin, end,
                                    policy_.max_file_size, begin_exclusive);
            if (!compaction.has_value()) {
                MaybeScheduleBackgroundWork();
                break;
            }
            const InternalKey last_key = compaction->compact_pointer;
            manual_compaction_active_ = true;
            std::vector<std::uint64_t> outputs;
            bool compacted = false;
            try {
                if (IsTrivialMove(*compaction, policy_.max_file_size)) {
                    InstallTrivialCompaction(*compaction, lock);
                } else {
                    RewriteCompaction(*compaction, lock, outputs);
                    compacted = true;
                }
            } catch (...) {
                if (!lock.owns_lock()) {
                    lock.lock();
                }
                for (const std::uint64_t number : outputs) {
                    pending_outputs_.erase(number);
                }
                RecordException("manual compaction stopped with an exception");
                manual_compaction_active_ = false;
                background_finished_.notify_all();
                throw;
            }
            for (const std::uint64_t number : outputs) {
                pending_outputs_.erase(number);
            }
            if (compacted) {
                RemoveObsoleteFiles(lock);
            }
            manual_compaction_active_ = false;
            MaybeScheduleBackgroundWork();
            background_finished_.notify_all();
            if (closing_) {
                return std::unexpected(Error::Aborted("the database is closing"));
            }
            if (sticky_error_.has_value()) {
                return StickyError();
            }
            // Level 0 inputs close transitively over the full range in one step.
            if (level == 0) {
                break;
            }
            // Advance strictly past the compacted files' largest user key without
            // assuming bytewise key ordering.
            const ByteView last_user = last_key.user_key();
            if (end.has_value() && comparator_.user_comparator().Compare(last_user, *end) >= 0) {
                break;
            }
            cursor_storage.emplace(last_user.begin(), last_user.end());
            current_begin = ByteView(*cursor_storage);
            begin_exclusive = true;
        }
    }
    return {};
}

bool DatabaseEngine::NeedsCompaction() const {
    const Version& current = *versions_->current_raw();
    if (ScoreCompaction(current).score >= 1) {
        return true;
    }
    return seek_statistics_.HasFileToCompact(current);
}

bool DatabaseEngine::HasScheduledBackgroundWork() const noexcept {
    return flush_scheduled_ || compaction_scheduled_ || flush_running_ || compaction_running_ ||
           shared_pending_tasks_ > 0 || manual_compaction_active_;
}

bool DatabaseEngine::HasActiveCompaction() const noexcept {
    return compaction_scheduled_ || compaction_running_ || manual_compaction_active_;
}

void DatabaseEngine::MaybeScheduleBackgroundWork() {
    if (closing_ || sticky_error_.has_value()) {
        return;
    }
    if (!shared_executor_) {
        if (!flush_scheduled_ && write_buffers_.has_immutable()) {
            flush_scheduled_ = true;
            Status scheduled;
            try {
                scheduled =
                    flush_executor_.get()->Schedule([this](std::stop_token) { FlushCall(); });
            } catch (...) {  // GCOVR_EXCL_START: owned SerialExecutor only fails on OOM
                flush_scheduled_ = false;
                RecordException("scheduling background flush threw an exception");
                return;
            }  // GCOVR_EXCL_STOP
            if (!scheduled.has_value()) {  // GCOVR_EXCL_START: owned SerialExecutor stays open
                flush_scheduled_ = false;
                RecordStickyError(scheduled.error());
                return;
            }  // GCOVR_EXCL_STOP
        }
        if (!compaction_scheduled_ && !manual_compaction_active_ &&
            manual_compactions_waiting_ == 0 && NeedsCompaction()) {
            compaction_scheduled_ = true;
            Status scheduled;
            try {
                scheduled = compaction_executor_.get()->Schedule(
                    [this](std::stop_token) { CompactionCall(); });
            } catch (...) {  // GCOVR_EXCL_START: owned SerialExecutor only fails on OOM
                compaction_scheduled_ = false;
                RecordException("scheduling background compaction threw an exception");
                return;
            }  // GCOVR_EXCL_STOP
            if (!scheduled.has_value()) {  // GCOVR_EXCL_START: owned SerialExecutor stays open
                compaction_scheduled_ = false;
                RecordStickyError(scheduled.error());
            }  // GCOVR_EXCL_STOP
        }
        return;
    }

    std::size_t needed = 0;
    if (!flush_running_ && write_buffers_.has_immutable()) {
        ++needed;
    }
    if (!compaction_running_ && !manual_compaction_active_ && manual_compactions_waiting_ == 0 &&
        NeedsCompaction()) {
        ++needed;
    }
    while (shared_pending_tasks_ < needed) {
        ++shared_pending_tasks_;
        Status scheduled;
        try {
            scheduled = flush_executor_.get()->Schedule(
                [this](std::stop_token) { SharedBackgroundCall(); });
        } catch (...) {
            --shared_pending_tasks_;
            RecordException("scheduling background work threw an exception");
            return;
        }
        if (!scheduled.has_value()) {
            --shared_pending_tasks_;
            RecordStickyError(scheduled.error());
            return;
        }
    }
}

void DatabaseEngine::FlushCall() {
    std::unique_lock lock(mutex_);
    if (!closing_ && !sticky_error_.has_value() && write_buffers_.has_immutable()) {
        try {
            FlushImmutable(lock);
        } catch (...) {
            if (!lock.owns_lock()) {
                lock.lock();
            }
            RecordException("background flush stopped with an exception");
        }
    }
    flush_scheduled_ = false;
    MaybeScheduleBackgroundWork();
    background_finished_.notify_all();
}

void DatabaseEngine::CompactionCall() {
    std::unique_lock lock(mutex_);
    if (!closing_ && !sticky_error_.has_value() && !manual_compaction_active_ &&
        NeedsCompaction()) {
        try {
            BackgroundCompaction(lock);
        } catch (...) {
            if (!lock.owns_lock()) {
                lock.lock();
            }
            RecordException("background compaction stopped with an exception");
        }
    }
    compaction_scheduled_ = false;
    MaybeScheduleBackgroundWork();
    background_finished_.notify_all();
}

void DatabaseEngine::SharedBackgroundCall() {
    std::unique_lock lock(mutex_);
    --shared_pending_tasks_;
    if (!closing_ && !sticky_error_.has_value()) {
        if (!flush_running_ && write_buffers_.has_immutable()) {
            flush_running_ = true;
            try {
                FlushImmutable(lock);
            } catch (...) {
                if (!lock.owns_lock()) {
                    lock.lock();
                }
                RecordException("background flush stopped with an exception");
            }
            flush_running_ = false;
        } else if (!compaction_running_ && !manual_compaction_active_ && NeedsCompaction()) {
            compaction_running_ = true;
            try {
                BackgroundCompaction(lock);
            } catch (...) {
                if (!lock.owns_lock()) {
                    lock.lock();
                }
                RecordException("background compaction stopped with an exception");
            }
            compaction_running_ = false;
        }
    }
    MaybeScheduleBackgroundWork();
    background_finished_.notify_all();
}

void DatabaseEngine::FlushImmutable(std::unique_lock<std::mutex>& lock) {
    const std::uint64_t number = versions_->NewFileNumber();
    // Retain the output number before unlocked I/O: cleanup must not mistake
    // an unfinished/uninstalled table for an obsolete file.
    pending_outputs_.insert(number);
    const ImmutableWriteBuffer& oldest = write_buffers_.oldest_immutable();
    const std::shared_ptr<const MemTable> immutable = oldest.memtable;
    const std::uint64_t next_log_number = oldest.next_log_number;
    lock.unlock();

    FlushOptions options;
    options.table_options = policy_.table_options;
    options.target_file_size = policy_.max_file_size;
    Result<std::optional<FileMetadata>> built = BuildFlushedTable(
        *file_system_.get(), directory_, comparator_, options, table_cache_, *immutable, number);
    lock.lock();
    if (!built.has_value()) {
        // Recorded first, so that no cleanup removes a table that an edit may
        // still reference.
        RecordStickyError(built.error());
        pending_outputs_.erase(number);
        return;
    }
    if (closing_) {
        pending_outputs_.erase(number);
        return;
    }

    auto next_sv = AllocateSuperVersion();
    VersionEdit edit;
    edit.SetLogNumber(next_log_number);
    edit.SetPrevLogNumber(0);
    bool deeper_level = false;
    if (built->has_value()) {
        FileMetadata file = std::move(*built).value();
        std::uint32_t level = 0;
        // Place flushed tables into Level 0 while any compaction is active so
        // concurrent L1+ compaction outputs cannot overlap a flush placement.
        if (!HasActiveCompaction()) {
            level = PickLevelForMemTableOutput(*versions_->current_raw(),
                                               comparator_.user_comparator(),
                                               file.smallest.user_key(), file.largest.user_key(),
                                               policy_.max_file_size);
            deeper_level = level > 0;
        }
        static_cast<void>(edit.AddFile(level, std::move(file)));
    }

    struct DeeperLevelGuard {
        bool& flag;
        std::condition_variable& cv;
        bool active;
        void Release() noexcept {
            if (active) {
                flag = false;
                active = false;
                cv.notify_all();
            }
        }
        ~DeeperLevelGuard() { Release(); }
    };
    if (deeper_level) {
        flush_committing_deeper_level_ = true;
    }
    DeeperLevelGuard deeper_guard{flush_committing_deeper_level_, background_finished_,
                                  deeper_level};

    Status applied;
    try {
        applied = versions_->LogAndApply(std::move(edit), lock);
    } catch (...) {
        deeper_guard.Release();
        throw;
    }
    deeper_guard.Release();
    if (!applied.has_value()) {
        RecordStickyError(applied.error());
        pending_outputs_.erase(number);
        return;
    }
    pending_outputs_.erase(number);
    write_buffers_.PopOldestImmutable();
    seek_statistics_.Retain(*versions_->current());
    InstallSuperVersion(std::move(next_sv));
    background_finished_.notify_all();
    RemoveObsoleteFiles(lock);
}

void DatabaseEngine::BackgroundCompaction(std::unique_lock<std::mutex>& lock) {
    std::vector<std::uint64_t> outputs;
    bool compacted = false;
    try {
        compacted = Compact(lock, outputs);
    } catch (...) {
        if (!lock.owns_lock()) {
            lock.lock();
        }
        for (const std::uint64_t number : outputs) {
            pending_outputs_.erase(number);
        }
        throw;
    }
    for (const std::uint64_t number : outputs) {
        pending_outputs_.erase(number);
    }
    if (compacted) {
        RemoveObsoleteFiles(lock);
    }
}

bool DatabaseEngine::Compact(std::unique_lock<std::mutex>& lock,
                             std::vector<std::uint64_t>& outputs) {
    background_finished_.wait(lock, [this] {
        return !flush_committing_deeper_level_ || closing_ || sticky_error_.has_value();
    });
    if (closing_ || sticky_error_.has_value()) {
        return false;
    }
    const std::shared_ptr<const Version> current = versions_->current();
    const std::optional<Compaction> compaction =
        PickCompaction(current, comparator_, versions_->compact_pointers(),
                       seek_statistics_.FileToCompact(*current), policy_.max_file_size);
    if (!compaction.has_value()) {
        return false;
    }
    if (IsTrivialMove(*compaction, policy_.max_file_size)) {
        InstallTrivialCompaction(*compaction, lock);
        return false;
    }
    RewriteCompaction(*compaction, lock, outputs);
    return true;
}

CompactionHooks DatabaseEngine::MakeCompactionHooks(std::vector<std::uint64_t>& outputs) {
    CompactionHooks hooks;
    hooks.new_file_number = [this, &outputs] {
        const std::lock_guard guard(mutex_);
        const std::uint64_t number = versions_->NewFileNumber();
        pending_outputs_.insert(number);
        outputs.push_back(number);
        return number;
    };
    hooks.stop_flag = &stop_compaction_;
    return hooks;
}

void DatabaseEngine::RewriteCompaction(const Compaction& compaction,
                                       std::unique_lock<std::mutex>& lock,
                                       std::vector<std::uint64_t>& outputs) {
    const SequenceNumber smallest_snapshot = snapshots_.OldestOr(versions_->last_sequence());
    const std::unique_ptr<InternalIterator> input =
        NewCompactionIterator(compaction, table_cache_, comparator_);
    CompactionOptions options;
    options.table_options = policy_.table_options;
    options.target_file_size = policy_.max_file_size;
    CompactionHooks hooks = MakeCompactionHooks(outputs);
    lock.unlock();
    Result<VersionEdit> edit =
        RunCompaction(*file_system_.get(), directory_, comparator_, options, table_cache_,
                      compaction, *input, smallest_snapshot, hooks);
    lock.lock();
    if (closing_) {
        if (!edit.has_value() && edit.error().code() != ErrorCode::Aborted) {
            RecordStickyError(edit.error());
        }
        return;
    }
    if (sticky_error_.has_value()) {
        return;
    }
    if (!edit.has_value()) {
        RecordStickyError(edit.error());
        return;
    }
    auto next_sv = AllocateSuperVersion();
    FinishCompaction(versions_->LogAndApply(std::move(*edit), lock), std::move(next_sv));
}

void DatabaseEngine::InstallTrivialCompaction(const Compaction& compaction,
                                              std::unique_lock<std::mutex>& lock) {
    VersionEdit edit = CompactionEdit(compaction);
    // The file is valid at the next level, which nothing there overlaps.
    static_cast<void>(edit.AddFile(compaction.level + 1, *compaction.inputs[0].front()));
    auto next_sv = AllocateSuperVersion();
    FinishCompaction(versions_->LogAndApply(std::move(edit), lock), std::move(next_sv));
}

void DatabaseEngine::FinishCompaction(const Status& applied,
                                      std::unique_ptr<SuperVersion> next_sv) noexcept {
    if (!applied.has_value()) {
        RecordStickyError(applied.error());
        return;
    }
    seek_statistics_.Retain(*versions_->current());
    InstallSuperVersion(std::move(next_sv));
}

void DatabaseEngine::RemoveObsoleteFiles(std::unique_lock<std::mutex>& lock) {
    // Uncertain metadata failure forbids reclamation: either durable topology
    // may still need the files. Otherwise retain all pinned Versions and outputs.
    if (sticky_error_.has_value()) {
        return;
    }
    lock.unlock();
    Result<std::vector<std::filesystem::path>> children;
    try {
        children = file_system_.get()->ListDirectory(directory_);
    } catch (...) {
        lock.lock();
        throw;
    }
    lock.lock();
    if (sticky_error_.has_value() || !children.has_value()) {
        return;
    }
    const std::vector<std::filesystem::path> obsolete = CollectObsoleteFiles(*children);
    lock.unlock();
    try {
        for (const std::filesystem::path& path : obsolete) {
            static_cast<void>(file_system_.get()->RemoveFile(path));
        }
    } catch (...) {
        lock.lock();
        throw;
    }
    lock.lock();
}

std::vector<std::filesystem::path> DatabaseEngine::CollectObsoleteFiles(
    std::span<const std::filesystem::path> children) {
    // Recovery and every flush set the previous log number to zero.
    std::set<std::uint64_t> live = versions_->LiveFiles();
    live.insert(pending_outputs_.begin(), pending_outputs_.end());
    if (const auto pending_manifest = versions_->pending_manifest_number();
        pending_manifest.has_value()) {
        live.insert(*pending_manifest);
    }
    std::vector<std::filesystem::path> obsolete;
    for (const std::filesystem::path& child : children) {
        const std::optional<ParsedFileName> parsed = ParseNativeFileName(child);
        if (!parsed.has_value()) {
            continue;
        }
        if (KeepFile(*parsed, live, versions_->log_number(), versions_->manifest_file_number())) {
            continue;
        }
        if (parsed->type == FileType::Table) {
            table_cache_.Evict(parsed->number);
        }
        obsolete.push_back(directory_ / child.filename());
    }
    return obsolete;
}

void DatabaseEngine::RecordStickyError(const Error& error) noexcept {
    sticky_error_.Record(error);
    stop_compaction_.store(true, std::memory_order_release);
    background_finished_.notify_all();
}

void DatabaseEngine::RecordException(std::string_view context,
                                     std::source_location location) noexcept {
    sticky_error_.RecordException(context, location);
    stop_compaction_.store(true, std::memory_order_release);
    background_finished_.notify_all();
}

std::unexpected<Error> DatabaseEngine::StickyError() const {
    return std::unexpected(*sticky_error_);
}

}  // namespace modern_leveldb
