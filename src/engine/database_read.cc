#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "engine/database.h"
#include "engine/iterators.h"
#include "engine/lookup.h"
#include "metadata/version.h"

namespace modern_leveldb {
namespace {

TableReadOptions ReadOptionsFor(const DatabaseEngineReadOptions& options) {
    TableReadOptions read_options;
    read_options.fill_cache = options.fill_cache;
    return read_options;
}

Result<std::uint64_t> LevelFileBytes(std::span<const Version::File> files, std::uint32_t level) {
    std::uint64_t total = 0;
    for (const Version::File& file : files) {
        if (file->file_size > std::numeric_limits<std::uint64_t>::max() - total) {
            return std::unexpected(
                Error::Aborted("level " + std::to_string(level) + " file bytes exceed uint64"));
        }
        total += file->file_size;
    }
    return total;
}

}  // namespace

// GCOVR_EXCL_START: GCC emits duplicate constructor/destructor ABI clones
DatabaseEngine::SuperVersionGuard::SuperVersionGuard(DatabaseEngine& engine)
    : engine_(&engine), lease_(AcquireLease()) {}

DatabaseEngine::SuperVersionGuard::~SuperVersionGuard() {
    if (lease_.sv != nullptr) {
        engine_->super_versions_.Release(lease_);
    }
}
// GCOVR_EXCL_STOP

SuperVersionCache::Lease DatabaseEngine::SuperVersionGuard::AcquireLease() {
    return engine_->super_versions_.Acquire([this] {
        const std::lock_guard lock(engine_->mutex_);
        return engine_->super_versions_.AcquireCurrentLocked();
    });
}

// GCOVR_EXCL_START: narrow concurrent publish race between Acquire and last_sequence
void DatabaseEngine::SuperVersionGuard::Refresh() {
    engine_->super_versions_.Release(lease_);
    lease_ = {};
    lease_ = AcquireLease();
}
// GCOVR_EXCL_STOP

void DatabaseEngine::ChargeSeekLockFree(const Version& version, const SeekCharge& seek) {
    if ((**seek.file).allowed_seeks.Decrement() > 0) {
        return;
    }
    if (seek_statistics_.HasRecordedHint()) {
        return;
    }
    const std::lock_guard lock(mutex_);
    if (seek_statistics_.RecordDepleted(version, *versions_->current_raw(), seek)) {
        MaybeScheduleBackgroundWork();
    }
}

Result<bool> DatabaseEngine::Get(const ByteView& key, std::vector<std::byte>& value,
                                 const DatabaseEngineReadOptions& options) {
    SuperVersionGuard sources(*this);
    SequenceNumber sequence = 0;
    if (options.snapshot.has_value()) {
        sequence = *options.snapshot;
    } else {
        while (true) {
            sequence = versions_->last_sequence();
            if (sources->version_number == super_versions_.current_version_number()) {  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 narrow concurrent SuperVersion publish race
                break;
            }
            sources.Refresh();  // GCOVR_EXCL_LINE: narrow concurrent SuperVersion publish race
        }
    }
    std::optional<SeekCharge> seek;
    const LookupKey lookup_key = LookupKey::CreateTrusted(key, sequence);
    Result<bool> read =
        LookupValue(*sources->mutable_memtable, sources->immutable_ptrs(), *sources->version,
                    table_cache_, comparator_, lookup_key, value, seek, ReadOptionsFor(options));
    if (seek.has_value()) {
        ChargeSeekLockFree(*sources->version, *seek);
    }
    if (!read.has_value()) {
        return std::unexpected(std::move(read).error());
    }
    return read;
}

DatabaseEngine::ReadWorkerPool::~ReadWorkerPool() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        queue_.clear();
    }
    for (auto& worker : workers_) {
        worker.request_stop();
    }
    available_.notify_all();
    workers_.clear();
}

void DatabaseEngine::ReadWorkerPool::EnsureWorkers(std::size_t desired) {
    const std::size_t target = std::min(desired, MaxWorkers);
    const std::lock_guard lock(mutex_);
    if (workers_.size() >= target) {
        return;
    }
    workers_.reserve(target);
    while (workers_.size() < target) {
        workers_.emplace_back([this](std::stop_token stop_token) { Run(stop_token); });
    }
}

void DatabaseEngine::ReadWorkerPool::Submit(std::function<void()> task) {
    {
        const std::lock_guard lock(mutex_);
        queue_.push_back(std::move(task));
    }
    available_.notify_one();
}

void DatabaseEngine::ReadWorkerPool::Run(std::stop_token stop_token) {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            available_.wait(lock, stop_token, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) {
                return;
            }
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        task();
    }
}

std::vector<Result<std::optional<std::vector<std::byte>>>> DatabaseEngine::MultiGet(
    std::span<const ByteView> keys, const DatabaseEngineReadOptions& options,
    std::size_t max_concurrency) {
    using BatchEntry = Result<std::optional<std::vector<std::byte>>>;
    std::vector<BatchEntry> results(keys.size());
    if (keys.empty()) {
        return results;
    }

    // Sort larger batches by user key for SSTable/block locality; small batches
    // skip the permutation allocation and scan in input order.
    constexpr std::size_t SortThreshold = 8;
    std::vector<std::size_t> order;
    const bool sorted = keys.size() > SortThreshold;
    if (sorted) {
        order.resize(keys.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        const Comparator& user_comparator = comparator_.user_comparator();
        std::ranges::stable_sort(order, [&](std::size_t left, std::size_t right) {
            return user_comparator.Compare(keys[left], keys[right]) < 0;
        });
    }
    const auto index_at = [&](std::size_t pos) noexcept -> std::size_t {
        return sorted ? order[pos] : pos;
    };

    const TableReadOptions table_options = ReadOptionsFor(options);
    const std::size_t concurrency = std::min(keys.size(), std::max<std::size_t>(1, max_concurrency));

    SuperVersionGuard sources(*this);
    SequenceNumber sequence = 0;
    if (options.snapshot.has_value()) {
        sequence = *options.snapshot;
    } else {
        while (true) {
            sequence = versions_->last_sequence();
            if (sources->version_number == super_versions_.current_version_number()) {  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 narrow concurrent SuperVersion publish race
                break;
            }
            sources.Refresh();  // GCOVR_EXCL_LINE: narrow concurrent SuperVersion publish race
        }
    }

    const MemTable& mutable_memtable = *sources->mutable_memtable;
    const std::span<const MemTable* const> immutable_memtables = sources->immutable_ptrs();
    const Version& version = *sources->version;

    std::vector<std::optional<SeekCharge>> worker_seeks(concurrency);
    std::vector<std::exception_ptr> worker_exceptions(concurrency);
    std::atomic<bool> stopped{false};

    auto lookup_position = [&](std::size_t slot, std::size_t pos) {
        const std::size_t key_index = index_at(pos);
        std::vector<std::byte> value;
        std::optional<SeekCharge> seek;
        const LookupKey lookup_key = LookupKey::CreateTrusted(keys[key_index], sequence);
        Result<bool> found =
            LookupValue(mutable_memtable, immutable_memtables, version, table_cache_, comparator_,
                        lookup_key, value, seek, table_options);
        if (seek.has_value() && (**seek->file).allowed_seeks.Decrement() <= 0 &&
            !seek_statistics_.HasRecordedHint() && !worker_seeks[slot].has_value()) {
            worker_seeks[slot] = seek;
        }
        if (!found.has_value()) {
            results[key_index] = std::unexpected(std::move(found).error());
        } else if (*found) {
            results[key_index] = std::optional<std::vector<std::byte>>(std::move(value));
        } else {
            results[key_index] = std::optional<std::vector<std::byte>>();
        }
    };

    auto run_slice = [&](std::size_t slot, std::size_t begin, std::size_t end) noexcept {
        try {
            for (std::size_t pos = begin; pos < end; ++pos) {
                if (stopped.load(std::memory_order_acquire)) {
                    return;
                }
                lookup_position(slot, pos);
            }
        } catch (...) {
            worker_exceptions[slot] = std::current_exception();
            stopped.store(true, std::memory_order_release);
        }
    };

    if (concurrency == 1) {
        for (std::size_t pos = 0; pos < keys.size(); ++pos) {
            lookup_position(0, pos);
        }
    } else {
        const std::size_t helper_count = concurrency - 1;
        read_pool_.EnsureWorkers(helper_count);

        std::mutex completion_mutex;
        std::condition_variable completion_cv;
        std::size_t remaining_helpers = helper_count;

        struct HelperWaiter {
            std::mutex& mutex;
            std::condition_variable& cv;
            std::size_t& remaining;
            std::atomic<bool>& stopped_flag;
            ~HelperWaiter() {
                stopped_flag.store(true, std::memory_order_release);
                std::unique_lock wait_lock(mutex);
                cv.wait(wait_lock, [&] { return remaining == 0; });
            }
        };

        // Partition into contiguous slices so each worker preserves sorted
        // SSTable/block locality with zero shared counter contention.
        const auto slice_bounds = [&](std::size_t slot) noexcept {
            const std::size_t base = keys.size() / concurrency;
            const std::size_t extra = keys.size() % concurrency;
            const std::size_t begin = slot * base + std::min(slot, extra);
            const std::size_t end = begin + base + (slot < extra ? 1U : 0U);
            return std::pair<std::size_t, std::size_t>{begin, end};
        };

        HelperWaiter waiter{completion_mutex, completion_cv, remaining_helpers, stopped};
        std::size_t submitted = 0;
        try {
            for (std::size_t helper = 0; helper < helper_count; ++helper) {
                const std::size_t slot = helper + 1;
                const auto [begin, end] = slice_bounds(slot);
                read_pool_.Submit([&, slot, begin, end] {
                    run_slice(slot, begin, end);
                    const std::lock_guard done_lock(completion_mutex);
                    if (--remaining_helpers == 0) {
                        completion_cv.notify_one();
                    }
                });
                ++submitted;
            }
        } catch (...) {  // GCOVR_EXCL_START: OOM during helper submission
            const std::lock_guard done_lock(completion_mutex);
            remaining_helpers -= (helper_count - submitted);
            if (remaining_helpers == 0) {
                completion_cv.notify_one();
            }
            throw;
        }  // GCOVR_EXCL_STOP

        const auto [caller_begin, caller_end] = slice_bounds(0);
        run_slice(0, caller_begin, caller_end);

        // Wait for all submitted helpers before releasing SuperVersionGuard.
        {
            std::unique_lock wait_lock(completion_mutex);
            completion_cv.wait(wait_lock, [&] { return remaining_helpers == 0; });
        }
    }

    for (const auto& seek : worker_seeks) {
        if (seek.has_value() && !seek_statistics_.HasRecordedHint()) {
            const std::lock_guard lock(mutex_);
            if (seek_statistics_.RecordDepleted(version, *versions_->current_raw(), *seek)) {
                MaybeScheduleBackgroundWork();
            }
        }
    }
    for (const auto& exception : worker_exceptions) {
        if (exception != nullptr) {
            std::rethrow_exception(exception);
        }
    }
    return results;
}

std::unique_ptr<DbIterator> DatabaseEngine::NewIterator(const DatabaseEngineReadOptions& options) {
    std::unique_lock lock(mutex_);
    const SequenceNumber sequence =
        options.snapshot.has_value() ? *options.snapshot : versions_->last_sequence();
    std::vector<std::shared_ptr<const MemTable>> immutables;
    const std::size_t immutable_count = write_buffers_.immutable_count();
    immutables.reserve(immutable_count);
    for (std::size_t i = immutable_count; i-- > 0;) {
        immutables.push_back(write_buffers_.immutable_at(i).memtable);
    }
    std::unique_ptr<InternalIterator> internal = NewInternalIterator(
        write_buffers_.mutable_owner(), immutables, versions_->current(), table_cache_, comparator_,
        ReadOptionsFor(options));
    ReadSampling sampling;
    sampling.next_period = ReadSamplingPeriods(++seed_);
    sampling.sample = [this](ByteView internal_key) { RecordReadSample(internal_key); };
    lock.unlock();
    return std::make_unique<DbIterator>(std::move(internal), comparator_.user_comparator(),
                                        sequence, std::move(sampling));
}

void DatabaseEngine::RecordReadSample(ByteView internal_key) {
    const std::lock_guard lock(mutex_);
    const Version& current = *versions_->current_raw();
    const std::optional<SeekCharge> charge = SampleCharge(current, comparator_, internal_key);
    if (charge.has_value() && seek_statistics_.Charge(current, current, *charge)) {
        MaybeScheduleBackgroundWork();
    }
}

DatabaseEngine::SnapshotRegistration* DatabaseEngine::GetSnapshot() {
    const std::lock_guard lock(mutex_);
    return snapshots_.Register(versions_->last_sequence());
}

void DatabaseEngine::ReleaseSnapshot(SnapshotRegistration*& snapshot) {
    const std::lock_guard lock(mutex_);
    snapshots_.Release(snapshot);
}

Result<DatabaseEngineState> DatabaseEngine::GetState() {
    const std::lock_guard lock(mutex_);
    DatabaseEngineState state;
    const Version& current = *versions_->current_raw();
    for (std::uint32_t level = 0; level < NumLevels; ++level) {
        const std::span<const Version::File> files = current.files(level);
        Result<std::uint64_t> bytes = LevelFileBytes(files, level);
        if (!bytes.has_value()) {
            return std::unexpected(std::move(bytes).error());
        }
        state.levels[level] = {
            .file_count = files.size(),
            .file_bytes = *bytes,
        };
    }

    state.last_sequence = versions_->last_sequence();
    state.snapshot_count = snapshots_.size();
    state.oldest_snapshot_sequence = snapshots_.oldest();
    state.write_queue_depth = write_queue_.size();
    state.mutable_memtable_bytes = write_buffers_.published_mutable_bytes();
    if (write_buffers_.has_immutable()) {
        state.immutable_memtable_bytes = write_buffers_.immutable_memory_usage();
    }
    state.protected_output_count = pending_outputs_.size();
    state.background_work_scheduled = HasScheduledBackgroundWork();
    state.sticky_error = sticky_error_.Snapshot();
    return state;
}

}  // namespace modern_leveldb
