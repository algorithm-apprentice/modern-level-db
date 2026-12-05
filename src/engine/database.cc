#include "engine/database.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <utility>

#include "engine/recovery.h"
#include "platform/file_system.h"

namespace modern_leveldb {
namespace {

// Reserve this many open-file budget slots
// for non-table files before sizing the table cache, not an actual file count.
constexpr std::size_t ReservedNonTableFileCount = 10;
// The block cache that a database owns when it is given none.
constexpr std::size_t DefaultBlockCacheSize = std::size_t{8} << 20U;

Result<Dependency<FileSystem>> PrepareFileSystem(const DatabaseEngineOptions& options,
                                                 std::filesystem::path& directory) {
    if (options.file_system != nullptr) {
        return BorrowDependency(options.file_system);
    }
    return CreateDefaultFileSystem(directory, options.allow_weak_namespace_durability,
                                   options.allow_mmap_reads)
        .transform([](std::unique_ptr<FileSystem> file_system) {
            return OwnDependency(std::move(file_system));
        });
}

Dependency<BlockCache> PrepareBlockCache(const DatabaseEngineOptions& options) {
    if (options.block_cache != nullptr) {
        return BorrowDependency(options.block_cache);
    }
    return OwnDependency(std::make_unique<BlockCache>(DefaultBlockCacheSize));
}

Dependency<BackgroundExecutor> PrepareExecutor(const DatabaseEngineOptions& options) {
    if (options.executor != nullptr) {
        return BorrowDependency(options.executor);
    }
    return OwnDependency<BackgroundExecutor>(std::make_unique<SerialExecutor>());
}

Dependency<Clock> PrepareClock(const DatabaseEngineOptions& options) {
    if (options.clock != nullptr) {
        return BorrowDependency(options.clock);
    }
    return OwnDependency<Clock>(std::make_unique<SystemClock>());
}

TableOptions ReadTableOptions(const DatabaseEngineOptions& options, BlockCache* block_cache) {
    TableOptions table_options{
        .filter_policy = options.table_options.filter_policy,
        .block_cache = block_cache,
        .cache_index_and_filter_blocks = options.cache_index_and_filter_blocks,
        .prefix_extractor = options.table_options.prefix_extractor,
        .load_range_deletions = true};
    return table_options;
}

}  // namespace

void DatabaseEngineOptions::Sanitize() noexcept {
    constexpr std::size_t MinTableCacheCapacity = 64;
    constexpr std::size_t MinOpenFiles = MinTableCacheCapacity + ReservedNonTableFileCount;
    constexpr std::size_t MaxOpenFiles = 50000;
    constexpr std::size_t MinMemTableSizeThreshold = std::size_t{64} << 10U;
    constexpr std::size_t MaxMemTableSizeThreshold = std::size_t{1} << 30U;
    constexpr std::uint64_t MinTargetFileSize = std::uint64_t{1} << 20U;
    constexpr std::uint64_t MaxTargetFileSize = std::uint64_t{1} << 30U;
    constexpr std::size_t MinTableBlockSize = std::size_t{1} << 10U;
    constexpr std::size_t MaxTableBlockSize = std::size_t{4} << 20U;
    constexpr std::size_t MinMetadataBlockSize = 256;
    constexpr std::size_t MaxMetadataBlockSize = std::size_t{4} << 20U;
    constexpr std::size_t MinWriteBufferNumber = 2;
    constexpr std::size_t MaxWriteBufferNumber = 64;
    constexpr std::size_t MinSubcompactions = 1;
    constexpr std::size_t MaxSubcompactions = 16;
    constexpr std::uint64_t MinLevelBaseBytes = std::uint64_t{1} << 20U;
    constexpr std::uint64_t MaxLevelBaseBytes = std::uint64_t{10} << 30U;
    constexpr double MinLevelMultiplier = 2.0;
    constexpr double MaxLevelMultiplier = 100.0;
    constexpr double DefaultLevelMultiplier = 10.0;

    max_open_files = std::clamp(max_open_files, MinOpenFiles, MaxOpenFiles);
    memtable_size_threshold =
        std::clamp(memtable_size_threshold, MinMemTableSizeThreshold, MaxMemTableSizeThreshold);
    max_file_size = std::clamp(max_file_size, MinTargetFileSize, MaxTargetFileSize);
    table_options.block_size =
        std::clamp(table_options.block_size, MinTableBlockSize, MaxTableBlockSize);
    table_options.metadata_block_size =
        std::clamp(table_options.metadata_block_size, MinMetadataBlockSize, MaxMetadataBlockSize);
    max_write_buffer_number =
        std::clamp(max_write_buffer_number, MinWriteBufferNumber, MaxWriteBufferNumber);
    max_subcompactions = std::clamp(max_subcompactions, MinSubcompactions, MaxSubcompactions);
    compaction_policy.max_bytes_for_level_base = std::clamp(
        compaction_policy.max_bytes_for_level_base, MinLevelBaseBytes, MaxLevelBaseBytes);
    if (!std::isfinite(compaction_policy.max_bytes_for_level_multiplier)) {
        compaction_policy.max_bytes_for_level_multiplier = DefaultLevelMultiplier;
    }
    compaction_policy.max_bytes_for_level_multiplier = std::clamp(
        compaction_policy.max_bytes_for_level_multiplier, MinLevelMultiplier, MaxLevelMultiplier);
}

Result<std::unique_ptr<DatabaseEngine>> DatabaseEngine::Open(DatabaseEngineOptions options,
                                                             std::filesystem::path directory) {
    if (options.table_options.prefix_extractor != nullptr &&
        options.table_options.prefix_extractor->Name().empty()) {
        return std::unexpected(Error::InvalidArgument("prefix extractor name must not be empty"));
    }
    return PrepareFileSystem(options, directory)
        .and_then(
            [&](Dependency<FileSystem> file_system) -> Result<std::unique_ptr<DatabaseEngine>> {
                options.Sanitize();
                auto database = std::make_unique<DatabaseEngine>(
                    PrivateTag(), options, std::move(directory), std::move(file_system));
                const Status recovered = database->Recover(options);
                if (!recovered.has_value()) {
                    return std::unexpected(recovered.error());
                }
                return database;
            });
}

DatabaseEngine::DatabaseEngine(PrivateTag, const DatabaseEngineOptions& options,
                               std::filesystem::path directory, Dependency<FileSystem> file_system)
    : file_system_(std::move(file_system)),
      block_cache_(PrepareBlockCache(options)),
      clock_(PrepareClock(options)),
      rate_limiter_(options.background_write_rate_bytes_per_sec > 0
                        ? std::make_unique<RateLimiter>(
                              *clock_.get(), options.background_write_rate_bytes_per_sec)
                        : nullptr),
      policy_{.memtable_size_threshold = options.memtable_size_threshold,
              .max_file_size = options.max_file_size,
              .max_manifest_file_size = options.max_manifest_file_size,
              .sync_wal_creation = options.sync_wal_creation,
              .max_subcompactions = options.max_subcompactions,
              .compaction_policy = options.compaction_policy,
              .table_options = options.table_options},  // GCOVR_EXCL_LINE: GCC constructor clone
      shared_executor_(options.executor != nullptr),
      directory_(std::move(directory)),
      comparator_(*options.comparator),
      table_cache_(*file_system_.get(), directory_, comparator_,
                   ReadTableOptions(options, block_cache_.get()),
                   options.max_open_files - ReservedNonTableFileCount, options.reuse_table_readers),
      write_buffers_(options.max_write_buffer_number),
      flush_executor_(PrepareExecutor(options)),
      compaction_executor_(PrepareExecutor(options)) {}

DatabaseEngine::~DatabaseEngine() {
    try {
        static_cast<void>(Close());
    } catch (...) {
        // Destructors cannot report close failures; continue releasing resources.
    }
    const std::lock_guard lock(mutex_);
    super_versions_.Shutdown();
}

Status DatabaseEngine::Close() {
    std::unique_lock lock(mutex_);
    closing_ = true;
    stop_compaction_.store(true, std::memory_order_release);
    background_stop_.request_stop();
    background_finished_.notify_all();
    Status close_status;
    write_queue_.WaitForPipelineDrain(lock);
    if (!log_closed_ && write_buffers_.has_log()) {
        log_closed_ = true;
        try {
            close_status = write_buffers_.log().Close();
        } catch (...) {
            background_finished_.wait(lock, [this] { return !HasScheduledBackgroundWork(); });
            super_versions_.SweepIdle();
            throw;
        }
    }
    background_finished_.wait(lock, [this] { return !HasScheduledBackgroundWork(); });
    super_versions_.SweepIdle();
    if (sticky_error_.has_value()) {
        return StickyError();
    }
    return close_status;
}

std::unique_ptr<SuperVersion> DatabaseEngine::AllocateSuperVersion() const {
    auto sv = std::make_unique<SuperVersion>();
    sv->ReserveImmutables(write_buffers_.max_immutables());
    return sv;
}

void DatabaseEngine::InstallSuperVersion(std::unique_ptr<SuperVersion> storage) noexcept {
    storage->mutable_memtable = write_buffers_.mutable_owner();
    const std::size_t count = write_buffers_.immutable_count();
    if (count <= SuperVersion::InlineImmutableCapacity) {
        storage->inline_immutable_count = count;
        std::size_t out = 0;
        for (std::size_t i = count; i-- > 0;) {
            const std::shared_ptr<const MemTable>& imm = write_buffers_.immutable_at(i).memtable;
            storage->inline_immutables[out] = imm;
            storage->inline_immutable_ptrs[out] = imm.get();
            ++out;
        }
    } else {
        for (std::size_t i = count; i-- > 0;) {
            const std::shared_ptr<const MemTable>& imm = write_buffers_.immutable_at(i).memtable;
            storage->overflow_immutables.push_back(imm);
            storage->overflow_immutable_ptrs.push_back(imm.get());
        }
    }
    storage->version = versions_->current();
    std::size_t live_files = 0;
    for (std::uint32_t level = 0; level < NumLevels; ++level) {
        live_files += storage->version->files(level).size();
    }
    storage->pinned_tables.Configure(live_files, table_cache_.capacity());
    super_versions_.Install(std::move(storage));
}

Status DatabaseEngine::Recover(const DatabaseEngineOptions& options) {
    RecoveryOptions recovery{.create_if_missing = options.create_if_missing,
                             .error_if_exists = options.error_if_exists,
                             .sync_wal_creation = options.sync_wal_creation,
                             .memtable_size_threshold = options.memtable_size_threshold,
                             .table_options = options.table_options};
    Result<RecoveredDatabase> recovered =
        RecoverDatabase(*file_system_.get(), directory_, comparator_, recovery, table_cache_);
    if (!recovered.has_value()) {
        return std::unexpected(std::move(recovered).error());
    }
    std::unique_lock lock(mutex_);
    lock_ = std::move(recovered->lock);
    versions_ = std::move(recovered->versions);
    allocated_sequence_ = versions_->last_sequence();
    versions_->SetMaxManifestFileSize(policy_.max_manifest_file_size);
    write_buffers_.InstallRecovered(std::move(recovered->log), recovered->log_number,
                                    std::make_shared<MemTable>(comparator_.user_comparator()));
    InstallSuperVersion(AllocateSuperVersion());
    RemoveObsoleteFiles(lock);
    // Only a task that cannot be scheduled records an error here.
    MaybeScheduleBackgroundWork();
    if (sticky_error_.has_value()) {
        return StickyError();
    }
    return {};
}

}  // namespace modern_leveldb
