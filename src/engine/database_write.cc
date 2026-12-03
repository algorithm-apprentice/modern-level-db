#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <utility>

#include "engine/database.h"
#include "metadata/filenames.h"
#include "platform/file_system.h"
#include "wal/wal_io.h"

namespace modern_leveldb {

Status DatabaseEngine::Write(EncodedWriteBatch& batch, bool sync) {
    std::unique_lock lock(mutex_);
    return write_queue_.Write(
        lock, batch, sync,
        [this](std::unique_lock<std::mutex>& owned_lock, bool force) {
            return MakeRoomForWrite(owned_lock, force);
        },
        [this](std::unique_lock<std::mutex>& owned_lock, EncodedWriteBatch& group,
               bool group_sync) { return CommitWrite(owned_lock, group, group_sync); });
}

Status DatabaseEngine::MakeRoomForWrite(std::unique_lock<std::mutex>& lock, bool force) {
    bool allow_delay = !force;
    while (true) {
        const std::size_t level0_files = versions_->current_raw()->files(0).size();
        if (closing_) {
            return std::unexpected(Error::Aborted("the database is closing"));
        }
        if (sticky_error_.has_value()) {
            return StickyError();
        }
        if (allow_delay && level0_files >= WriteDelayLevel0FileCountThreshold) {
            // Near the stop, each write waits a little once rather than a few
            // writes waiting long, and the compaction gets the time.
            stats_.RecordWriteDelay();
            lock.unlock();
            static_cast<void>(clock_.get()->SleepFor(std::chrono::milliseconds(1)));
            lock.lock();
            allow_delay = false;
            continue;
        }
        if (!force &&
            write_buffers_.mutable_table().memory_usage() <= policy_.memtable_size_threshold) {
            return {};
        }
        if (write_buffers_.is_immutable_queue_full() ||
            level0_files >= WriteStallLevel0FileCountThreshold) {
            stats_.RecordWriteStall();
            background_finished_.wait(lock);
            continue;
        }
        const Status switched = SwitchMemTable(lock);
        if (!switched.has_value()) {
            return switched;
        }
        force = false;
    }
}

Status DatabaseEngine::SwitchMemTable(std::unique_lock<std::mutex>& lock) {
    const std::uint64_t number = versions_->NewFileNumber();
    const std::filesystem::path path = LogFileName(directory_, number);
    lock.unlock();
    Result<PreparedRotation> prepared;
    try {
        prepared = PrepareRotation(number, path);
    } catch (...) {
        lock.lock();
        throw;
    }
    lock.lock();
    if (!prepared.has_value()) {
        return std::unexpected(std::move(prepared).error());
    }
    if (sticky_error_.has_value()) {
        return StickyError();
    }
    CloseOldLogForRotation(lock);
    write_buffers_.InstallRotation(std::move(prepared->log), prepared->log_number,
                                   std::move(prepared->memtable));
    InstallSuperVersion(std::move(prepared->super_version));
    MaybeScheduleBackgroundWork();
    return {};
}

Result<DatabaseEngine::PreparedRotation> DatabaseEngine::PrepareRotation(
    std::uint64_t number, const std::filesystem::path& path) {
    Result<std::unique_ptr<WritableFile>> file = file_system_.get()->OpenWritable(path);
    if (!file.has_value()) {
        return std::unexpected(std::move(file).error());
    }
    // Allocate replacement owners before swapping live log/memtable state.
    // The file number and on-disk name may already have been reserved/created.
    auto new_log = std::make_unique<WalWriter>(std::move(*file));
    auto new_memtable = std::make_shared<MemTable>(comparator_.user_comparator());
    auto next_super_version = AllocateSuperVersion();
    if (policy_.sync_wal_creation) {
        // The flush of the old memtable makes this the oldest log that recovery
        // replays, so its directory entry is durable before it takes writes.
        const Status synced = file_system_.get()->SyncDirectory(directory_);
        if (!synced.has_value()) {
            return std::unexpected(synced.error());
        }
    }
    PreparedRotation prepared{.log = std::move(new_log),
                              .memtable = std::move(new_memtable),
                              .super_version = std::move(next_super_version),
                              .log_number = number};
    return prepared;
}

void DatabaseEngine::CloseOldLogForRotation(std::unique_lock<std::mutex>& lock) {
    // Only the queue leader rotates or writes the active log, so it stays alive
    // while unlocked.
    WalWriter& old_log = write_buffers_.log();
    lock.unlock();
    Status closed;
    try {
        closed = old_log.Close();
    } catch (...) {
        lock.lock();
        RecordException("old WAL close threw during rotation");
        throw;
    }
    lock.lock();
    if (!closed.has_value()) {
        RecordStickyError(closed.error());
    }
}

Status DatabaseEngine::CommitWrite(std::unique_lock<std::mutex>& lock, EncodedWriteBatch& group,
                                   bool sync) {
    const SequenceNumber first = versions_->last_sequence() + 1;
    group.SetSequence(first);
    const std::uint32_t count = group.count();
    // Only the front writer switches the log and the memtable, so they stay.
    WalWriter& log = write_buffers_.log();
    MemTable& memtable = write_buffers_.mutable_table();
    lock.unlock();
    Status committed;
    try {
        committed = CommitGroup(group, sync, log, memtable);
    } catch (...) {
        lock.lock();
        RecordException("a write stopped with an exception while it committed");
        throw;
    }
    lock.lock();
    if (!committed.has_value()) {
        RecordStickyError(committed.error());
        return committed;
    }
    write_buffers_.PublishMutableMemoryUsage();
    // Publish only after the complete group is in the memtable. Concurrent
    // readers use the previous sequence and therefore hide partially inserted
    // newer entries. An empty group leaves the sequence unchanged.
    versions_->SetLastSequence(first + count - 1);
    return {};
}

Status DatabaseEngine::FlushMemTable() {
    std::unique_lock lock(mutex_);
    if (closing_) {
        return std::unexpected(Error::Aborted("the database is closing"));
    }
    auto prepare = [this](std::unique_lock<std::mutex>& owned_lock, bool force) {
        return MakeRoomForWrite(owned_lock, force);
    };
    const Status forced = write_queue_.Force(lock, prepare);
    if (!forced.has_value()) {
        return forced;
    }
    // The forced switch pushed the old mutable to the back of the FIFO queue.
    const std::shared_ptr<const MemTable> flushing = write_buffers_.newest_immutable_owner();
    background_finished_.wait(lock, [&] {
        return !write_buffers_.ContainsImmutable(flushing) || closing_ || sticky_error_.has_value();
    });
    if (sticky_error_.has_value()) {
        return StickyError();
    }
    if (write_buffers_.ContainsImmutable(flushing)) {
        return std::unexpected(Error::Aborted("the database is closing"));
    }
    return {};
}

}  // namespace modern_leveldb
