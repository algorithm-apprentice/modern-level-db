#include <algorithm>
#include <array>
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
#include <string>
#include <utility>
#include <vector>

#include "engine/database.h"
#include "engine/iterators.h"
#include "engine/lookup.h"
#include "format/range_tombstone.h"
#include "metadata/version.h"

namespace modern_leveldb {
namespace {

TableReadOptions ReadOptionsFor(const DatabaseEngineReadOptions& options) {
    TableReadOptions read_options;
    read_options.fill_cache = options.fill_cache;
    read_options.readahead_size = options.readahead_size;
    return read_options;
}

RangeDeletionProbe MakeRangeDeletionProbe(
    const MemTable& mutable_memtable,
    std::span<const std::shared_ptr<const MemTable>> immutables,
    std::shared_ptr<const Version> version, TableCache& table_cache,
    const InternalKeyComparator& comparator, SequenceNumber sequence) {
    RangeDelAggregator memtable_rdels;
    memtable_rdels.AddTombstones(mutable_memtable.GetRangeTombstoneList());
    for (const auto& imm : immutables) {
        memtable_rdels.AddTombstones(imm->GetRangeTombstoneList());
    }
    bool has_files = false;
    for (std::uint32_t level = 0; level < NumLevels; ++level) {
        if (!version->files(level).empty()) {
            has_files = true;
            break;
        }
    }
    if (memtable_rdels.empty() && !has_files) {
        return {};
    }

    struct L0CacheEntry {
        bool loaded = false;
        std::shared_ptr<const FragmentedRangeTombstoneList> rdels;
    };
    struct LevelCacheEntry {
        const FileMetadata* file = nullptr;
        std::shared_ptr<const FragmentedRangeTombstoneList> rdels;
    };
    struct ProbeState {
        RangeDelAggregator memtable_rdels;
        std::shared_ptr<const Version> version;
        TableCache* table_cache;
        const InternalKeyComparator* comparator;
        SequenceNumber sequence;
        std::vector<L0CacheEntry> l0_cache;
        std::array<LevelCacheEntry, NumLevels> level_cache{};
    };
    auto state = std::make_shared<ProbeState>();
    state->memtable_rdels = std::move(memtable_rdels);
    state->version = std::move(version);
    state->table_cache = &table_cache;
    state->comparator = &comparator;
    state->sequence = sequence;
    state->l0_cache.resize(state->version->files(0).size());

    return [state = std::move(state)](const ByteView& user_key) -> Result<SequenceNumber> {
        const Comparator& user_cmp = state->comparator->user_comparator();
        SequenceNumber max_seq =
            state->memtable_rdels.MaxCoveringTombstoneSeq(user_key, state->sequence);

        const auto l0_files = state->version->files(0);
        for (std::size_t i = 0; i < l0_files.size(); ++i) {
            const FileMetadata& file = *l0_files[i];
            if (user_cmp.Compare(user_key, file.smallest.user_key()) < 0 ||
                user_cmp.Compare(user_key, file.largest.user_key()) > 0) {
                continue;
            }
            L0CacheEntry& cached = state->l0_cache[i];
            if (!cached.loaded) {
                Result<TableCache::Handle> opened =
                    state->table_cache->Find(file.number, file.file_size);
                if (!opened.has_value()) {
                    return std::unexpected(std::move(opened).error());
                }
                cached.rdels = (**opened).range_tombstones();
                cached.loaded = true;
            }
            if (cached.rdels != nullptr) {
                const SequenceNumber seq =
                    cached.rdels->MaxCoveringTombstoneSeq(user_key, state->sequence);
                if (seq > max_seq) {
                    max_seq = seq;
                }
            }
        }

        const LookupKey lookup = LookupKey::CreateTrusted(user_key, state->sequence);
        for (std::uint32_t level = 1; level < NumLevels; ++level) {
            const auto files = state->version->files(level);
            if (files.empty()) {
                continue;
            }
            const auto found = std::ranges::partition_point(files, [&](const Version::File& f) {
                return state->comparator->Compare(f->largest.encoded(), lookup.internal_key()) < 0;
            });
            if (found == files.end() ||
                user_cmp.Compare(user_key, (*found)->smallest.user_key()) < 0) {
                continue;
            }
            const FileMetadata* file = found->get();
            LevelCacheEntry& cached = state->level_cache[level];
            if (cached.file != file) {
                Result<TableCache::Handle> opened =
                    state->table_cache->Find(file->number, file->file_size);
                if (!opened.has_value()) {
                    return std::unexpected(std::move(opened).error());
                }
                cached.rdels = (**opened).range_tombstones();
                cached.file = file;
            }
            if (cached.rdels != nullptr) {
                const SequenceNumber seq =
                    cached.rdels->MaxCoveringTombstoneSeq(user_key, state->sequence);
                if (seq > max_seq) {
                    max_seq = seq;
                }
            }
        }
        return max_seq;
    };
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

Status AddApproximateBytes(std::uint64_t& total, std::uint64_t delta) {
    if (delta > std::numeric_limits<std::uint64_t>::max() - total) {
        return std::unexpected(Error::Aborted("approximate size total exceeds uint64"));
    }
    total += delta;
    return {};
}

Result<std::uint64_t> ApproximateOffsetInVersion(const Version& version, TableCache& table_cache,
                                                 const InternalKeyComparator& comparator,
                                                 const LookupKey& target) {
    const TableReadOptions no_cache_fill{.fill_cache = false};
    std::uint64_t result = 0;
    for (std::uint32_t level = 0; level < NumLevels; ++level) {
        for (const Version::File& file : version.files(level)) {
            if (comparator.Compare(file->largest.encoded(), target.internal_key()) <= 0) {
                if (const Status added = AddApproximateBytes(result, file->file_size);
                    !added.has_value()) {
                    return std::unexpected(added.error());
                }
            } else if (comparator.Compare(file->smallest.encoded(), target.internal_key()) > 0) {
                if (level > 0) {
                    break;
                }
            } else {
                const Result<TableCache::Handle> table =
                    table_cache.Find(file->number, file->file_size);
                if (!table.has_value()) {
                    return std::unexpected(table.error());
                }
                const Result<std::uint64_t> offset =
                    (*table)->ApproximateOffsetOf(target.internal_key(), no_cache_fill);
                if (!offset.has_value()) {
                    return std::unexpected(offset.error());
                }
                if (const Status added = AddApproximateBytes(result, *offset); !added.has_value()) {
                    return std::unexpected(added.error());
                }
            }
        }
    }
    return result;
}

// Waiter-bit atomic completion protocol: when all helpers finish before the
// caller enters Wait(), neither side locks mutex or touches cv; when the caller
// waits, the last helper sees WaitingBit and signals under mutex, preventing
// any stack use-after-return on destruction.
struct HelperCompletion final {
    static constexpr std::size_t WaitingBit = 1;
    static constexpr std::size_t Unit = 2;

    std::atomic<std::size_t> state;
    std::mutex mutex;
    std::condition_variable cv;
    bool signaled = false;
    bool waited = false;

    explicit HelperCompletion(std::size_t helpers) noexcept : state(helpers * Unit) {}

    void HelperDone() noexcept {
        const std::size_t prev = state.fetch_sub(Unit, std::memory_order_acq_rel);
        if (prev == (Unit | WaitingBit)) {
            const std::lock_guard lock(mutex);
            signaled = true;
            cv.notify_one();
        }
    }

    // GCOVR_EXCL_START: called only on OOM during helper submission
    void DropUnsubmitted(std::size_t unsubmitted) noexcept {
        state.fetch_sub(unsubmitted * Unit, std::memory_order_acq_rel);
    }
    // GCOVR_EXCL_STOP

    void Wait() noexcept {
        if (waited) {
            return;
        }
        waited = true;
        std::size_t cur = state.load(std::memory_order_acquire);
        while (cur >= Unit) {
            if (state.compare_exchange_weak(  // GCOVR_EXCL_BR_LINE: timing-dependent CAS retry
                    cur, cur | WaitingBit, std::memory_order_acq_rel, std::memory_order_acquire)) {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return signaled; });
                return;
            }
        }
    }
};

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
    return engine_->super_versions_.Acquire(engine_->mutex_);
}

// GCOVR_EXCL_START: narrow concurrent publish race between Acquire and last_sequence
void DatabaseEngine::SuperVersionGuard::Refresh() {
    engine_->super_versions_.Release(lease_);
    lease_ = {};
    lease_ = AcquireLease();
}
// GCOVR_EXCL_STOP

void DatabaseEngine::RecordDepletedSeek(const Version& version, const SeekCharge& seek) {
    const std::lock_guard lock(mutex_);
    if (seek_statistics_.RecordDepleted(version, *versions_->current_raw(), seek)) {
        MaybeScheduleBackgroundWork();
    }
}

void DatabaseEngine::ChargeSeekLockFree(const Version& version, const SeekCharge& seek) {
    if ((**seek.file).allowed_seeks.Decrement() > 0) {
        return;
    }
    if (seek_statistics_.HasRecordedHint()) {
        return;
    }
    RecordDepletedSeek(version, seek);
}

SequenceNumber DatabaseEngine::CaptureReadSequence(
    SuperVersionGuard& sources, const DatabaseEngineReadOptions& options) {
    if (options.snapshot.has_value()) {
        return *options.snapshot;
    }
    // GCOVR_EXCL_START: narrow concurrent SuperVersion publish race between Acquire and last_sequence
    while (true) {
        const SequenceNumber sequence = versions_->last_sequence();
        if (sources->version_number == super_versions_.current_version_number()) {
            return sequence;
        }
        sources.Refresh();
    }
    // GCOVR_EXCL_STOP
}

Result<bool> DatabaseEngine::Get(const ByteView& key, std::vector<std::byte>& value,
                                 const DatabaseEngineReadOptions& options) {
    SuperVersionGuard sources(*this);
    const SequenceNumber sequence = CaptureReadSequence(sources, options);
    std::optional<SeekCharge> seek;
    const LookupKey lookup_key = LookupKey::CreateTrusted(key, sequence);
    Result<bool> read =
        LookupValue(*sources->mutable_memtable, sources->immutable_ptrs(), *sources->version,
                    table_cache_, comparator_, lookup_key, value, seek, ReadOptionsFor(options),
                    &sources->pinned_tables);
    if (seek.has_value()) {
        ChargeSeekLockFree(*sources->version, *seek);
    }
    if (!read.has_value()) {
        return std::unexpected(std::move(read).error());
    }
    return read;
}

std::vector<Result<std::optional<std::vector<std::byte>>>> DatabaseEngine::MultiGet(
    std::span<const ByteView> keys, const DatabaseEngineReadOptions& options,
    std::size_t max_concurrency) {
    using BatchEntry = Result<std::optional<std::vector<std::byte>>>;
    std::vector<BatchEntry> results(keys.size());
    if (keys.empty()) {
        return results;
    }
    stats_.RecordMultiGet(keys.size());

    // Sort batches by user key (breaking ties by original index to preserve
    // stable duplicate order without std::stable_sort's heap allocation) so each
    // worker slice preserves SSTable and data-block locality.
    constexpr std::size_t InlineOrderCapacity = 64;
    std::array<std::size_t, InlineOrderCapacity> inline_order{};
    std::vector<std::size_t> overflow_order;
    std::span<std::size_t> order;
    if (keys.size() <= InlineOrderCapacity) {
        order = std::span<std::size_t>(inline_order.data(), keys.size());
    } else {
        overflow_order.resize(keys.size());
        order = overflow_order;
    }
    std::iota(order.begin(), order.end(), std::size_t{0});
    if (keys.size() > 1) {
        const Comparator& user_comparator = comparator_.user_comparator();
        std::ranges::sort(order, [&](std::size_t left, std::size_t right) {
            const int cmp = user_comparator.Compare(keys[left], keys[right]);
            return cmp != 0 ? cmp < 0 : left < right;
        });
    }

    const TableReadOptions table_options = ReadOptionsFor(options);
    const std::size_t concurrency = std::min(keys.size(), std::max<std::size_t>(1, max_concurrency));

    SuperVersionGuard sources(*this);
    const SequenceNumber sequence = CaptureReadSequence(sources, options);

    const MemTable& mutable_memtable = *sources->mutable_memtable;
    const std::span<const MemTable* const> immutable_memtables = sources->immutable_ptrs();
    const Version& version = *sources->version;
    const PinnedTableCache* const pinned_tables = &sources->pinned_tables;

    constexpr std::size_t InlineWorkerCapacity = ReadWorkerPool::MaxWorkers + 1;
    std::array<std::optional<SeekCharge>, InlineWorkerCapacity> inline_worker_seeks{};
    std::array<std::exception_ptr, InlineWorkerCapacity> inline_worker_exceptions{};
    std::vector<std::optional<SeekCharge>> overflow_worker_seeks;
    std::vector<std::exception_ptr> overflow_worker_exceptions;
    std::span<std::optional<SeekCharge>> worker_seeks;
    std::span<std::exception_ptr> worker_exceptions;
    if (concurrency <= InlineWorkerCapacity) {
        worker_seeks = std::span(inline_worker_seeks.data(), concurrency);
        worker_exceptions = std::span(inline_worker_exceptions.data(), concurrency);
    } else {
        overflow_worker_seeks.resize(concurrency);
        overflow_worker_exceptions.resize(concurrency);
        worker_seeks = overflow_worker_seeks;
        worker_exceptions = overflow_worker_exceptions;
    }
    std::atomic<bool> stopped{false};

    auto record_result = [&](std::size_t slot, std::size_t key_index, Result<bool> found,
                             std::vector<std::byte>& value,
                             const std::optional<SeekCharge>& seek) {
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
            // GCOVR_EXCL_START: timing-dependent sibling cancellation on worker exception
            if (stopped.load(std::memory_order_acquire)) {
                return;
            }
            // GCOVR_EXCL_STOP
            const std::size_t count = end - begin;
            if (count == 1) {
                const std::size_t key_index = order[begin];
                std::vector<std::byte> value;
                std::optional<SeekCharge> seek;
                const LookupKey lookup_key = LookupKey::CreateTrusted(keys[key_index], sequence);
                Result<bool> found =
                    LookupValue(mutable_memtable, immutable_memtables, version, table_cache_,
                                comparator_, lookup_key, value, seek, table_options, pinned_tables);
                record_result(slot, key_index, std::move(found), value, seek);
                return;
            }
            constexpr std::size_t InlineSliceCapacity = 32;
            std::array<std::optional<LookupKey>, InlineSliceCapacity> inline_lookup_keys;
            std::array<std::vector<std::byte>, InlineSliceCapacity> inline_values;
            std::array<BatchLookupRequest, InlineSliceCapacity> inline_requests;
            std::vector<std::optional<LookupKey>> overflow_lookup_keys;
            std::vector<std::vector<std::byte>> overflow_values;
            std::vector<BatchLookupRequest> overflow_requests;
            std::span<std::optional<LookupKey>> lookup_keys;
            std::span<std::vector<std::byte>> values;
            std::span<BatchLookupRequest> requests;
            if (count <= InlineSliceCapacity) {
                lookup_keys = std::span(inline_lookup_keys.data(), count);
                values = std::span(inline_values.data(), count);
                requests = std::span(inline_requests.data(), count);
            } else {
                overflow_lookup_keys.resize(count);
                overflow_values.resize(count);
                overflow_requests.resize(count);
                lookup_keys = overflow_lookup_keys;
                values = overflow_values;
                requests = overflow_requests;
            }
            for (std::size_t i = 0; i < count; ++i) {
                lookup_keys[i].emplace(LookupKey::CreateTrusted(keys[order[begin + i]], sequence));
                requests[i].key = &*lookup_keys[i];
                requests[i].value = &values[i];
            }
            LookupValues(mutable_memtable, immutable_memtables, version, table_cache_, comparator_,
                         requests, table_options, &stopped, pinned_tables);
            // GCOVR_EXCL_START: timing-dependent sibling cancellation on worker exception
            if (stopped.load(std::memory_order_acquire)) {
                return;
            }
            // GCOVR_EXCL_STOP
            for (std::size_t i = 0; i < count; ++i) {
                record_result(slot, order[begin + i], std::move(requests[i].result), values[i],
                              requests[i].seek);
            }
        } catch (...) {
            worker_exceptions[slot] = std::current_exception();
            stopped.store(true, std::memory_order_release);
        }
    };

    if (concurrency == 1) {
        run_slice(0, 0, keys.size());
    } else {
        const std::size_t helper_count = concurrency - 1;
        read_pool_.EnsureWorkers(helper_count);

        struct HelperWaiter {
            HelperCompletion& completion;
            std::atomic<bool>& stopped_flag;
            ~HelperWaiter() {
                stopped_flag.store(true, std::memory_order_release);
                completion.Wait();
            }
        };

        struct SliceTask {
            decltype(run_slice)* runner = nullptr;
            HelperCompletion* completion = nullptr;
            std::size_t slot = 0;
            std::size_t begin = 0;
            std::size_t end = 0;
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

        HelperCompletion completion(helper_count);
        std::array<SliceTask, ReadWorkerPool::MaxWorkers> inline_tasks{};
        std::vector<SliceTask> overflow_tasks;
        std::span<SliceTask> tasks;
        if (helper_count <= ReadWorkerPool::MaxWorkers) {
            tasks = std::span(inline_tasks.data(), helper_count);
        } else {
            overflow_tasks.resize(helper_count);
            tasks = overflow_tasks;
        }

        // Declared after `completion` and `tasks` so all helpers join before either destroys.
        HelperWaiter waiter{completion, stopped};
        std::size_t submitted = 0;
        try {
            for (std::size_t helper = 0; helper < helper_count; ++helper) {
                const std::size_t slot = helper + 1;
                const auto [begin, end] = slice_bounds(slot);
                tasks[helper] = SliceTask{
                    .runner = &run_slice,
                    .completion = &completion,
                    .slot = slot,
                    .begin = begin,
                    .end = end,
                };
                // Single-pointer capture fits std::function SBO on MSVC, GCC, and Clang.
                read_pool_.Submit([task = &tasks[helper]] {
                    (*task->runner)(task->slot, task->begin, task->end);
                    task->completion->HelperDone();
                });
                ++submitted;
            }
        } catch (...) {  // GCOVR_EXCL_START: OOM during helper submission
            completion.DropUnsubmitted(helper_count - submitted);
            throw;
        }  // GCOVR_EXCL_STOP

        const auto [caller_begin, caller_end] = slice_bounds(0);
        run_slice(0, caller_begin, caller_end);

        // Wait for all submitted helpers before releasing SuperVersionGuard.
        completion.Wait();
    }

    for (const auto& seek : worker_seeks) {
        if (seek.has_value() && !seek_statistics_.HasRecordedHint()) {
            RecordDepletedSeek(version, *seek);
        }
    }
    for (const auto& exception : worker_exceptions) {
        if (exception != nullptr) {
            std::rethrow_exception(exception);
        }
    }
    return results;
}

std::unique_ptr<DbIterator> DatabaseEngine::NewIterator(const DatabaseEngineReadOptions& options,
                                                        std::optional<ByteView> lower_bound,
                                                        std::optional<ByteView> upper_bound) {
    std::optional<std::vector<std::byte>> owned_lower;
    if (lower_bound.has_value()) {
        owned_lower.emplace(lower_bound->begin(), lower_bound->end());
    }
    std::optional<std::vector<std::byte>> owned_upper;
    if (upper_bound.has_value()) {
        owned_upper.emplace(upper_bound->begin(), upper_bound->end());
    }
    SuperVersionGuard sources(*this);
    const SequenceNumber sequence = CaptureReadSequence(sources, options);
    std::unique_ptr<InternalIterator> internal =
        NewInternalIterator(sources->mutable_memtable, sources->immutable_owners(),
                            sources->version, table_cache_, comparator_, ReadOptionsFor(options),
                            lower_bound, upper_bound);
    ReadSampling sampling;
    sampling.next_period = ReadSamplingPeriods(seed_.fetch_add(1, std::memory_order_relaxed) + 1);
    sampling.sample = [this](ByteView internal_key) { RecordReadSample(internal_key); };
    const PrefixExtractor* const active_prefix_extractor =
        options.prefix_same_as_start ? policy_.table_options.prefix_extractor : nullptr;
    RangeDeletionProbe range_del_probe = MakeRangeDeletionProbe(
        *sources->mutable_memtable, sources->immutable_owners(), sources->version, table_cache_,
        comparator_, sequence);
    return std::make_unique<DbIterator>(
        std::move(internal), comparator_.user_comparator(), sequence, std::move(sampling),
        std::move(owned_lower), std::move(owned_upper), active_prefix_extractor,
        std::move(range_del_probe));
}

void DatabaseEngine::RecordReadSample(ByteView internal_key) {
    SuperVersionGuard sources(*this);
    const Version& current = *sources->version;
    const std::optional<SeekCharge> charge = SampleCharge(current, comparator_, internal_key);
    if (charge.has_value()) {
        ChargeSeekLockFree(current, *charge);
    }
}

DatabaseEngineStats DatabaseEngine::GetStats() const noexcept {
    return stats_.Snapshot(versions_->manifest_rotations());
}

Result<std::vector<std::uint64_t>> DatabaseEngine::GetApproximateSizes(
    std::span<const ApproximateSizeRange> ranges) {
    std::vector<std::uint64_t> sizes(ranges.size(), 0);
    if (ranges.empty()) {
        return sizes;
    }
    SuperVersionGuard sources(*this);
    const Version& version = *sources->version;
    const Comparator& user_comparator = comparator_.user_comparator();
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        if (user_comparator.Compare(ranges[i].start, ranges[i].limit) >= 0) {
            continue;
        }
        const LookupKey start_key = LookupKey::CreateTrusted(ranges[i].start, MaxSequenceNumber);
        const Result<std::uint64_t> start_offset =
            ApproximateOffsetInVersion(version, table_cache_, comparator_, start_key);
        if (!start_offset.has_value()) {
            return std::unexpected(start_offset.error());
        }
        const LookupKey limit_key = LookupKey::CreateTrusted(ranges[i].limit, MaxSequenceNumber);
        const Result<std::uint64_t> limit_offset =
            ApproximateOffsetInVersion(version, table_cache_, comparator_, limit_key);
        if (!limit_offset.has_value()) {
            return std::unexpected(limit_offset.error());
        }
        sizes[i] = *limit_offset > *start_offset ? (*limit_offset - *start_offset) : 0;
    }
    return sizes;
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
