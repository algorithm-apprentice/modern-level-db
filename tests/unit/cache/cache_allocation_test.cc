#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <latch>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <malloc.h>
#endif

#include "cache/sharded_lru_cache.h"
#include "engine/super_version.h"
#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/hash.h"
#include "support/memory_file_system.h"
#include "table/block.h"
#include "table/block_builder.h"
#include "table/block_cache.h"
#include "table/clock_block_cache.h"
#include "table/table.h"
#include "table/table_builder.h"

namespace {

struct AllocationSnapshot {
    std::size_t calls = 0;
    std::size_t bytes = 0;
    std::size_t successes_before_failure = std::numeric_limits<std::size_t>::max();
    void* last_allocation = nullptr;
    std::array<void*, 128> addresses{};
    std::array<std::size_t, 128> sizes{};
};

struct DeallocationSnapshot {
    void* target = nullptr;
    std::size_t target_unsized_calls = 0;
    std::size_t target_sized_calls = 0;
    void (*callback)(void*) noexcept = nullptr;
    void* context = nullptr;
    const AllocationSnapshot* allocations = nullptr;
    std::array<std::size_t, 128> freed{};
};

thread_local AllocationSnapshot* active_allocations = nullptr;
thread_local DeallocationSnapshot* active_deallocations = nullptr;

void RecordAllocation(std::size_t bytes) noexcept {
    if (active_allocations != nullptr) {
        if (active_allocations->calls < active_allocations->addresses.size()) {
            active_allocations->addresses[active_allocations->calls] =
                active_allocations->last_allocation;
            active_allocations->sizes[active_allocations->calls] = bytes;
        }
        ++active_allocations->calls;
        active_allocations->bytes += bytes;
    }
}

void* Allocate(std::size_t bytes) {
    if (active_allocations != nullptr &&
        active_allocations->successes_before_failure != std::numeric_limits<std::size_t>::max()) {
        if (active_allocations->successes_before_failure == 0) {
            throw std::bad_alloc();
        }
        --active_allocations->successes_before_failure;
    }
    void* memory = std::malloc(bytes == 0 ? 1 : bytes);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    if (active_allocations != nullptr) {
        active_allocations->last_allocation = memory;
    }
    RecordAllocation(bytes);
    return memory;
}

void* AllocateAligned(std::size_t bytes, std::size_t alignment) {
    if (active_allocations != nullptr &&
        active_allocations->successes_before_failure != std::numeric_limits<std::size_t>::max()) {
        if (active_allocations->successes_before_failure == 0) {
            throw std::bad_alloc();
        }
        --active_allocations->successes_before_failure;
    }
#if defined(_WIN32)
    void* memory = _aligned_malloc(bytes == 0 ? alignment : bytes, alignment);
    if (memory == nullptr) {
#else
    const std::size_t posix_alignment =
        alignment < sizeof(void*) ? sizeof(void*) : alignment;
    void* memory = nullptr;
    if (posix_memalign(&memory, posix_alignment,
                       bytes == 0 ? posix_alignment : bytes) != 0) {
#endif
        throw std::bad_alloc();
    }
    if (active_allocations != nullptr) {
        active_allocations->last_allocation = memory;
    }
    RecordAllocation(bytes);
    return memory;
}

void FreeAligned(void* memory) noexcept {
#if defined(_WIN32)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

class AllocationSession final {
public:
    explicit AllocationSession(
        AllocationSnapshot& snapshot,
        std::size_t successes_before_failure = std::numeric_limits<std::size_t>::max()) {
        EXPECT_EQ(active_allocations, nullptr);
        snapshot = {};
        snapshot.successes_before_failure = successes_before_failure;
        active_allocations = &snapshot;
    }

    ~AllocationSession() { active_allocations = nullptr; }
};

class DeallocationSession final {
public:
    DeallocationSession(DeallocationSnapshot& snapshot, void* target) {
        snapshot = {.target = target};
        active_deallocations = &snapshot;
    }

    ~DeallocationSession() { active_deallocations = nullptr; }
};

void RecordTrackedDelete(void* memory) noexcept {
    if (active_deallocations != nullptr && active_deallocations->allocations != nullptr) {
        const auto& recorded = *active_deallocations->allocations;
        for (auto index = std::min(recorded.calls, recorded.addresses.size()); index != 0;) {
            --index;
            if (recorded.addresses[index] == memory && active_deallocations->freed[index] == 0) {
                ++active_deallocations->freed[index];
                break;
            }
        }
    }
}

void RecordUnsizedDelete(void* memory) noexcept {
    RecordTrackedDelete(memory);
    if (active_deallocations != nullptr && memory == active_deallocations->target) {
        ++active_deallocations->target_unsized_calls;
        if (active_deallocations->callback != nullptr) {
            active_deallocations->callback(active_deallocations->context);
        }
    }
}

void RecordSizedDelete(void* memory) noexcept {
    RecordTrackedDelete(memory);
    if (active_deallocations != nullptr && memory == active_deallocations->target) {
        ++active_deallocations->target_sized_calls;
        if (active_deallocations->callback != nullptr) {
            active_deallocations->callback(active_deallocations->context);
        }
    }
}

}  // namespace

void* operator new(std::size_t bytes) { return Allocate(bytes); }
void* operator new[](std::size_t bytes) { return Allocate(bytes); }
void* operator new(std::size_t bytes, std::align_val_t alignment) {
    return AllocateAligned(bytes, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t bytes, std::align_val_t alignment) {
    return AllocateAligned(bytes, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    try {
        return Allocate(bytes);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t bytes, const std::nothrow_t&) noexcept {
    try {
        return Allocate(bytes);
    } catch (...) {
        return nullptr;
    }
}
void* operator new(std::size_t bytes, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return AllocateAligned(bytes, static_cast<std::size_t>(alignment));
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t bytes, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
    try {
        return AllocateAligned(bytes, static_cast<std::size_t>(alignment));
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* memory) noexcept {
    RecordUnsizedDelete(memory);
    std::free(memory);
}
void operator delete[](void* memory) noexcept {
    RecordUnsizedDelete(memory);
    std::free(memory);
}
void operator delete(void* memory, std::size_t) noexcept {
    RecordSizedDelete(memory);
    std::free(memory);
}
void operator delete[](void* memory, std::size_t) noexcept {
    RecordSizedDelete(memory);
    std::free(memory);
}
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept {
    RecordTrackedDelete(memory);
    FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t) noexcept {
    RecordTrackedDelete(memory);
    FreeAligned(memory);
}
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
    RecordTrackedDelete(memory);
    FreeAligned(memory);
}
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
    RecordTrackedDelete(memory);
    FreeAligned(memory);
}
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
    RecordTrackedDelete(memory);
    FreeAligned(memory);
}
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
    RecordTrackedDelete(memory);
    FreeAligned(memory);
}

namespace modern_leveldb {
namespace {

struct TrackedValue {
    explicit TrackedValue(bool& destroyed) : destroyed_(&destroyed) {}
    ~TrackedValue() { *destroyed_ = true; }

private:
    bool* destroyed_;
};

std::vector<std::string> KeysForShard(std::size_t shard, std::size_t count) {
    std::vector<std::string> keys;
    for (std::uint64_t candidate = 0; keys.size() < count; ++candidate) {
        const std::string key = "allocation-key-" + std::to_string(candidate);
        if ((Hash32(AsBytes(key), 0U) >> 28U) == shard) {
            keys.push_back(key);
        }
    }
    return keys;
}

class ReleaseLatch {
public:
    explicit ReleaseLatch(std::latch& latch) : latch_(latch) {}
    ~ReleaseLatch() { Open(); }

    void Open() {
        if (std::exchange(active_, false)) {
            latch_.count_down();
        }
    }

private:
    std::latch& latch_;
    bool active_ = true;
};

std::vector<std::uint64_t> TableFilesForOneShard() {
    std::vector<std::uint64_t> files;
    for (std::uint64_t number = 1; files.size() < 3; ++number) {
        std::array<std::byte, 8> key{};
        EncodeFixed64(key, number);
        if ((Hash32(key, 0) >> 28U) == 0) {
            files.push_back(number);
        }
    }
    return files;
}

std::uint64_t WriteAllocationTable(test_support::MemoryFileSystem& file_system,
                                   const InternalKeyComparator& comparator, std::uint64_t number) {
    auto file = file_system.OpenWritable(TableFileName("db", number)).value();
    TableBuilder builder(std::move(file), comparator, {});
    const auto key = InternalKey::Create(AsBytes("key"), 1, ValueKind::Value).value();
    builder.Add(key.encoded(), AsBytes("value")).value();
    builder.Finish().value();
    return builder.file_size();
}

Result<TableLookupKind> AllocationPointRead(TableCache& cache, std::uint64_t number,
                                            std::uint64_t size, std::vector<std::byte>& output) {
    const auto key = LookupKey::CreateTrusted(AsBytes("key"), 100);
    return cache.Get(number, size, key, output);
}

std::unique_ptr<const Block> AllocationBlock(std::string_view value) {
    BlockBuilder builder(16);
    builder.Add(AsBytes("key"), AsBytes(value));
    const auto encoded = builder.Finish();
    auto block = Block::Create(std::vector<std::byte>(encoded.begin(), encoded.end())).value();
    return std::make_unique<const Block>(std::move(block));
}

std::string ClockText(const ClockBlockCache::Handle& lease) {
    Block::Iterator cursor(lease.value(), BytewiseComparator());
    cursor.SeekToFirst().value();
    return std::string(AsStringView(cursor.value()));
}

std::vector<std::array<std::byte, 16>> ClockKeysForOneShard(std::size_t count) {
    std::vector<std::array<std::byte, 16>> keys;
    for (std::uint64_t candidate = 1; keys.size() < count; ++candidate) {
        std::array<std::byte, 16> key{};
        EncodeFixed64(MutableByteView(key).first<8>(), candidate);
        if ((Hash32(key, 0) >> 28U) == 0) {
            keys.push_back(key);
        }
    }
    return keys;
}

TEST(CacheAllocationTest, ClockLookupAndOrdinaryReleaseAllocateNothing) {
    ClockBlockCache cache(16 * 4096);
    const auto key = ClockKeysForOneShard(1).front();
    static_cast<void>(cache.Insert(key, AllocationBlock("value"), 4096).value());
    AllocationSnapshot lookup;
    std::optional<ClockBlockCache::Handle> found;
    {
        AllocationSession record(lookup);
        found = cache.Lookup(key);
    }
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(lookup.calls, 0U);
    EXPECT_EQ(ClockText(*found), "value");
    AllocationSnapshot release;
    {
        AllocationSession record(release);
        found.reset();
    }
    EXPECT_EQ(release.calls, 0U);
}

TEST(CacheAllocationTest, BothFacadePoliciesLookupAndReleaseWithoutAllocating) {
    const auto key = ClockKeysForOneShard(1).front();
    for (const auto policy : {BlockCachePolicy::Lru, BlockCachePolicy::Clock}) {
        SCOPED_TRACE(static_cast<int>(policy));
        BlockCache cache(16 * 4096, policy);
        auto value = AllocationBlock("facade");
        const auto* expected = value.get();
        static_cast<void>(cache.Insert(key, std::move(value), 4096).value());
        std::optional<BlockCache::Handle> found;
        AllocationSnapshot lookup;
        {
            AllocationSession record(lookup);
            found = cache.Lookup(key);
        }
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(&found->value(), expected);
        EXPECT_EQ(lookup.calls, 0U);
        AllocationSnapshot release;
        {
            AllocationSession record(release);
            found.reset();
        }
        EXPECT_EQ(release.calls, 0U);
    }
}

TEST(CacheAllocationTest, EveryPolicyFactoryConstructorFailureReleasesAllSuccessfulAllocations) {
    for (const auto policy : {BlockCachePolicy::Lru, BlockCachePolicy::Clock}) {
        SCOPED_TRACE(static_cast<int>(policy));
        const BlockCacheOptions options{.capacity = 16 * 4096, .policy = policy};
        AllocationSnapshot complete;
        std::shared_ptr<BlockCache> cache;
        {
            AllocationSession record(complete);
            cache = CreateBlockCacheWithOptions(options).value();
        }
        cache.reset();
        ASSERT_GT(complete.calls, 1U);
        ASSERT_LE(complete.calls, complete.addresses.size());
        for (std::size_t failure = 0; failure < complete.calls; ++failure) {
            SCOPED_TRACE(failure);
            AllocationSnapshot attempted;
            DeallocationSnapshot released;
            bool threw = false;
            {
                DeallocationSession track(released, nullptr);
                released.allocations = &attempted;
                AllocationSession fail(attempted, failure);
                try {
                    static_cast<void>(CreateBlockCacheWithOptions(options));
                } catch (const std::bad_alloc&) {
                    threw = true;
                }
            }
            EXPECT_TRUE(threw);
            EXPECT_EQ(attempted.calls, failure);
            for (std::size_t allocation = 0; allocation < attempted.calls; ++allocation) {
                EXPECT_EQ(released.freed[allocation], 1U) << allocation;
            }
        }
    }
}

TEST(CacheAllocationTest,
     EveryClockConstructorAllocationIsReleasedIfALaterConstructionStageThrows) {
    AllocationSnapshot complete;
    std::optional<ClockBlockCache> cache;
    {
        AllocationSession record(complete);
        cache.emplace(16 * 4096);
    }
    cache.reset();
    ASSERT_GT(complete.calls, 1U);
    ASSERT_LE(complete.calls, complete.addresses.size());
    for (std::size_t failure = 0; failure < complete.calls; ++failure) {
        SCOPED_TRACE(failure);
        AllocationSnapshot attempted;
        DeallocationSnapshot released;
        bool threw = false;
        {
            DeallocationSession track(released, nullptr);
            released.allocations = &attempted;
            AllocationSession fail(attempted, failure);
            try {
                ClockBlockCache incomplete(16 * 4096);
            } catch (const std::bad_alloc&) {
                threw = true;
            }
        }
        EXPECT_TRUE(threw);
        EXPECT_EQ(attempted.calls, failure);
        for (std::size_t allocation = 0; allocation < attempted.calls; ++allocation) {
            EXPECT_EQ(released.freed[allocation], 1U) << allocation;
        }
    }
}

TEST(CacheAllocationTest, ClockPreparationFailureNeverInvalidatesPreviouslyRetainedKeys) {
    const auto keys = ClockKeysForOneShard(9);
    const auto fill = [&](ClockBlockCache& cache) {
        for (std::size_t index = 0; index < 8; ++index) {
            static_cast<void>(
                cache.Insert(keys[index], AllocationBlock(std::to_string(index)), 512).value());
        }
    };
    AllocationSnapshot complete;
    {
        ClockBlockCache cache(16 * 4096 * 16);
        fill(cache);
        auto value = AllocationBlock("ninth");
        std::optional<ClockBlockCache::Handle> inserted;
        {
            AllocationSession record(complete);
            inserted.emplace(std::move(cache.Insert(keys[8], std::move(value), 512)).value());
        }
        ASSERT_TRUE(inserted.has_value());
        ASSERT_TRUE(cache.Lookup(keys[8]).has_value());
    }
    ASSERT_GT(complete.calls, 3U);
    for (std::size_t failure = 0; failure < complete.calls; ++failure) {
        SCOPED_TRACE(failure);
        ClockBlockCache cache(16 * 4096 * 16);
        fill(cache);
        auto value = AllocationBlock("ninth");
        AllocationSnapshot attempted;
        bool threw = false;
        {
            AllocationSession fail(attempted, failure);
            try {
                static_cast<void>(cache.Insert(keys[8], std::move(value), 512));
            } catch (const std::bad_alloc&) {
                threw = true;
            }
        }
        EXPECT_TRUE(threw);
        EXPECT_EQ(attempted.calls, failure);
        EXPECT_FALSE(cache.Lookup(keys[8]).has_value());
        EXPECT_EQ(cache.total_charge(), 8U * 512U);
        for (std::size_t index = 0; index < 8; ++index) {
            const auto found = cache.Lookup(keys[index]);
            ASSERT_TRUE(found.has_value());
            EXPECT_EQ(ClockText(*found), std::to_string(index));
        }
        EXPECT_LE(cache.GetStats().metadata_bytes, cache.GetStats().metadata_allowance);
    }
}

TEST(CacheAllocationTest, ClockInsertResultIsPinnedBeforeReentrantRetirementErasesItsMapping) {
    ClockBlockCache cache(16 * 4096);
    const auto key = ClockKeysForOneShard(1).front();
    AllocationSnapshot first;
    std::optional<ClockBlockCache::Handle> old;
    auto value = AllocationBlock("old");
    {
        AllocationSession record(first);
        old.emplace(std::move(cache.Insert(key, std::move(value), 4096)).value());
    }
    ASSERT_GT(first.calls, 0U);
    void* old_owner = first.addresses[0];
    old.reset();
    struct Reentry {
        ClockBlockCache& cache;
        const std::array<std::byte, 16>& key;
        bool called = false;
    } reentry{cache, key};
    std::optional<ClockBlockCache::Handle> inserted;
    DeallocationSnapshot retired;
    {
        DeallocationSession watch(retired, old_owner);
        retired.callback = [](void* context) noexcept {
            auto& state = *static_cast<Reentry*>(context);
            state.called = true;
            state.cache.Erase(state.key);
        };
        retired.context = &reentry;
        inserted.emplace(std::move(cache.Insert(key, AllocationBlock("new"), 4096)).value());
    }
    ASSERT_TRUE(reentry.called);
    EXPECT_EQ(retired.target_unsized_calls + retired.target_sized_calls, 1U);
    ASSERT_TRUE(inserted.has_value());
    EXPECT_EQ(ClockText(*inserted), "new");
    EXPECT_FALSE(cache.Lookup(key).has_value());
    EXPECT_EQ(cache.total_charge(), 0U);
    inserted.reset();
    EXPECT_EQ(cache.GetStats().erased_bytes, 0U);
}

TEST(CacheAllocationTest, ClockRetiredPeakIncludesOverlappingDestructionBatches) {
    ClockBlockCache cache(16 * 4096 * 2);
    const auto keys = ClockKeysForOneShard(2);
    AllocationSnapshot recorded;
    std::optional<ClockBlockCache::Handle> first;
    auto block = AllocationBlock("same");
    {
        AllocationSession allocations(recorded);
        first.emplace(std::move(cache.Insert(keys[0], std::move(block), 4096)).value());
    }
    ASSERT_GT(recorded.calls, 0U);
    void* first_owner = recorded.addresses[0];
    first.reset();
    static_cast<void>(cache.Insert(keys[1], AllocationBlock("same"), 4096).value());
    std::latch retiring(1);
    std::latch finish(1);
    struct Pause {
        std::latch& retiring;
        std::latch& finish;
    } pause{retiring, finish};
    std::jthread destroyer;
    ReleaseLatch finish_guard(finish);
    destroyer = std::jthread([&] {
        DeallocationSnapshot snapshot;
        DeallocationSession watching(snapshot, first_owner);
        snapshot.context = &pause;
        snapshot.callback = [](void* context) noexcept {
            auto& state = *static_cast<Pause*>(context);
            state.retiring.count_down();
            state.finish.wait();
        };
        cache.Erase(keys[0]);
    });
    retiring.wait();
    const auto pending = cache.GetStats().retired_bytes;
    ASSERT_GT(pending, 0U);
    cache.Erase(keys[1]);
    EXPECT_GE(cache.GetStats().peak_retired_bytes, pending * 2);
    finish_guard.Open();
    destroyer.join();
    EXPECT_EQ(cache.GetStats().retired_bytes, 0U);
}

TEST(CacheAllocationTest, DisabledReaderReuseAvoidsSharedControlHolderAndIdentityAllocations) {
    const InternalKeyComparator comparator(BytewiseComparator());
    std::array<std::size_t, 2> constructor_calls{};
    std::array<std::size_t, 2> opening_calls{};
    for (std::size_t mode = 0; mode < 2; ++mode) {
        test_support::MemoryFileSystem file_system;
        const auto size = WriteAllocationTable(file_system, comparator, 7);
        std::optional<TableCache> cache;
        AllocationSnapshot constructed;
        {
            AllocationSession record(constructed);
            cache.emplace(file_system, "db", comparator, TableOptions{}, 16, mode != 0);
        }
        constructor_calls[mode] = constructed.calls;
        AllocationSnapshot opened;
        std::optional<TableCache::Handle> retained;
        {
            AllocationSession record(opened);
            retained.emplace(std::move(cache->Find(7, size)).value());
        }
        opening_calls[mode] = opened.calls;
        std::vector<std::byte> value;
        const auto key = LookupKey::CreateTrusted(AsBytes("key"), 1);
        EXPECT_EQ(retained->value().Get(key, value), TableLookupKind::Value);
        EXPECT_EQ(AsStringView(value), "value");
    }
    EXPECT_EQ(constructor_calls[1], constructor_calls[0] + 1);
    EXPECT_EQ(opening_calls[1], opening_calls[0] + 2);
}

TEST(CacheAllocationTest, ReaderConstructionClosesHintsBeforeEveryLaterOwnershipAllocation) {
    const InternalKeyComparator comparator(BytewiseComparator());
    const auto files = TableFilesForOneShard();
    std::array<std::uint64_t, 3> sizes{};
    const auto prepare = [&](test_support::MemoryFileSystem& file_system) {
        for (std::size_t index = 0; index < files.size(); ++index) {
            sizes[index] = WriteAllocationTable(file_system, comparator, files[index]);
        }
    };
    AllocationSnapshot profiled;
    std::size_t table_allocation = 0;
    {
        test_support::MemoryFileSystem file_system;
        prepare(file_system);
        TableCache cache(file_system, "db", comparator, {}, 16, true);
        std::vector<std::byte> output;
        ASSERT_EQ(AllocationPointRead(cache, files[0], sizes[0], output), TableLookupKind::Value);
        std::optional<TableCache::Handle> retained;
        {
            AllocationSession record(profiled);
            retained.emplace(std::move(cache.Find(files[1], sizes[1])).value());
        }
        ASSERT_LE(profiled.calls, profiled.addresses.size());
        const void* table = &retained->value();
        bool found = false;
        for (std::size_t index = 0; index < profiled.calls; ++index) {
            if (profiled.addresses[index] == table) {
                found = true;
                table_allocation = index;
            }
        }
        ASSERT_TRUE(found);
        ASSERT_GE(profiled.calls, table_allocation + 4);
        EXPECT_EQ(profiled.sizes[table_allocation], sizeof(Table));
        EXPECT_EQ(profiled.sizes[profiled.calls - 2], sizeof(std::shared_ptr<const Table>));
    }

    for (std::size_t later = 1; later <= 3; ++later) {
        SCOPED_TRACE(later);
        test_support::MemoryFileSystem file_system;
        prepare(file_system);
        TableCache cache(file_system, "db", comparator, {}, 16, true);
        std::optional<Result<TableLookupKind>> read;
        std::exception_ptr error;
        std::vector<std::byte> output;
        const auto operation = "read " + TableFileName("db", files[0]).filename().string();
        std::thread::id reader_id;
        std::latch primed(1);
        std::latch continue_read(1);
        std::latch entered(1);
        std::latch finish_read(1);
        std::jthread reader;
        ReleaseLatch continue_guard(continue_read);
        ReleaseLatch finish_guard(finish_read);
        reader = std::jthread([&] {
            ReleaseLatch primed_guard(primed);
            try {
                read.emplace(AllocationPointRead(cache, files[0], sizes[0], output));
                primed_guard.Open();
                continue_read.wait();
                read.emplace(AllocationPointRead(cache, files[0], sizes[0], output));
            } catch (...) {
                error = std::current_exception();
            }
        });
        primed.wait();
        ASSERT_FALSE(error);
        ASSERT_TRUE(read.has_value());
        ASSERT_EQ(*read, TableLookupKind::Value);
        AllocationSnapshot failed;
        bool threw = false;
        {
            // Table construction can allocate debug-library bookkeeping.
            // The final stages are its control block, holder, and cache entry.
            AllocationSession fail(failed, profiled.calls - 3 + later - 1);
            try {
                static_cast<void>(cache.Find(files[1], sizes[1]));
            } catch (const std::bad_alloc&) {
                threw = true;
            }
        }
        EXPECT_TRUE(threw);
        EXPECT_EQ(failed.calls, profiled.calls - 3 + later - 1);

        reader_id = reader.get_id();
        file_system.SetOperationHook([&](std::string_view current) -> Status {
            if (current == operation && std::this_thread::get_id() == reader_id) {
                entered.count_down();
                finish_read.wait();
            }
            return {};
        });
        continue_guard.Open();
        entered.wait();
        std::vector<std::byte> other;
        ASSERT_EQ(AllocationPointRead(cache, files[2], sizes[2], other), TableLookupKind::Value);
        const auto retained = cache.Find(files[0], sizes[0] + 1);
        EXPECT_TRUE(retained.has_value());
        finish_guard.Open();
        reader.join();
        file_system.SetOperationHook({});
        ASSERT_FALSE(error);
        ASSERT_TRUE(read.has_value());
        EXPECT_EQ(*read, TableLookupKind::Value);
        EXPECT_EQ(AsStringView(output), "value");
    }
}

TEST(CacheAllocationTest, InsertUsesOneEntryAllocationAndLookupUsesNone) {
    ShardedLruCache<int> cache(16);
    std::optional<ShardedLruCache<int>::Handle> inserted;
    AllocationSnapshot insert_allocations;
    {
        auto value = std::make_unique<const int>(42);
        AllocationSession session(insert_allocations);
        Result<ShardedLruCache<int>::Handle> result =
            cache.Insert(AsBytes("inline-key"), std::move(value), 1);
        if (result.has_value()) {
            inserted.emplace(std::move(*result));
        }
    }

    ASSERT_TRUE(inserted.has_value());
    EXPECT_EQ(insert_allocations.calls, 1U);
    EXPECT_GT(insert_allocations.bytes, sizeof(int));

    std::optional<ShardedLruCache<int>::Handle> found;
    AllocationSnapshot lookup_allocations;
    {
        AllocationSession session(lookup_allocations);
        found = cache.Lookup(AsBytes("inline-key"));
    }

    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(lookup_allocations.calls, 0U);
    EXPECT_EQ(lookup_allocations.bytes, 0U);
    EXPECT_EQ(**found, 42);
}

TEST(CacheAllocationTest, FailedBucketGrowthLeavesMappingsAndChargeUnchanged) {
    ShardedLruCache<int> cache(16 * 16);
    const std::vector<std::string> keys = KeysForShard(0, 5);
    for (std::size_t index = 0; index < 4; ++index) {
        ASSERT_TRUE(cache
                        .Insert(AsBytes(keys[index]),
                                std::make_unique<const int>(static_cast<int>(index)), 1)
                        .has_value());
    }
    ASSERT_EQ(cache.total_charge(), 4U);

    bool allocation_failed = false;
    AllocationSnapshot failed_insert;
    {
        auto value = std::make_unique<const int>(4);
        AllocationSession session(failed_insert, 1);
        try {
            static_cast<void>(cache.Insert(AsBytes(keys[4]), std::move(value), 1));
        } catch (const std::bad_alloc&) {
            allocation_failed = true;
        }
    }

    EXPECT_TRUE(allocation_failed);
    EXPECT_EQ(failed_insert.calls, 1U);
    EXPECT_EQ(cache.total_charge(), 4U);
    EXPECT_FALSE(cache.Lookup(AsBytes(keys[4])).has_value());
    for (std::size_t index = 0; index < 4; ++index) {
        auto found = cache.Lookup(AsBytes(keys[index]));
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(**found, static_cast<int>(index));
    }
}

TEST(CacheAllocationTest, FailedEntryAllocationDestroysTransferredValue) {
    ShardedLruCache<TrackedValue> cache(16);
    bool destroyed = false;
    bool allocation_failed = false;
    AllocationSnapshot failed_insert;
    {
        auto value = std::make_unique<const TrackedValue>(destroyed);
        AllocationSession session(failed_insert, 0);
        try {
            static_cast<void>(cache.Insert(AsBytes("failed-entry"), std::move(value), 1));
        } catch (const std::bad_alloc&) {
            allocation_failed = true;
        }
    }

    EXPECT_TRUE(allocation_failed);
    EXPECT_TRUE(destroyed);
    EXPECT_EQ(failed_insert.calls, 0U);
    EXPECT_EQ(cache.total_charge(), 0U);
    EXPECT_FALSE(cache.Lookup(AsBytes("failed-entry")).has_value());
}

TEST(CacheAllocationTest, OverflowRejectionDoesNotAllocatePreparedBucketGrowth) {
    constexpr std::size_t Maximum = std::numeric_limits<std::size_t>::max();
    ShardedLruCache<int> cache(Maximum);
    const auto keys = KeysForShard(0, 5);
    std::vector<ShardedLruCache<int>::Handle> originals;
    originals.reserve(4);
    for (std::size_t index = 0; index < 4; ++index) {
        auto inserted =
            cache.Insert(AsBytes(keys[index]), std::make_unique<const int>(static_cast<int>(index)),
                         index == 0 ? Maximum - 3 : 1);
        ASSERT_TRUE(inserted.has_value());
        originals.push_back(std::move(*inserted));
    }
    ASSERT_EQ(cache.total_charge(), Maximum);

    bool allocation_failed = false;
    std::optional<ShardedLruCache<int>::Handle> rejected;
    AllocationSnapshot allocations;
    {
        auto value = std::make_unique<const int>(4);
        AllocationSession session(allocations, 1);
        try {
            auto inserted = cache.Insert(AsBytes(keys[4]), std::move(value), 1);
            if (inserted.has_value()) {
                rejected.emplace(std::move(*inserted));
            }
        } catch (const std::bad_alloc&) {
            allocation_failed = true;
        }
    }

    EXPECT_FALSE(allocation_failed);
    EXPECT_EQ(allocations.calls, 1U);
    ASSERT_TRUE(rejected.has_value());
    EXPECT_EQ(**rejected, 4);
    EXPECT_FALSE(cache.Lookup(AsBytes(keys[4])).has_value());
    EXPECT_EQ(cache.total_charge(), Maximum);
    for (std::size_t index = 0; index < originals.size(); ++index) {
        auto found = cache.Lookup(AsBytes(keys[index]));
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(**found, static_cast<int>(index));
        EXPECT_EQ(*originals[index], static_cast<int>(index));
    }
    cache.Erase(AsBytes(keys[0]));
    EXPECT_EQ(cache.total_charge(), 3U);
}

TEST(CacheAllocationTest, ReplacementKeepsTheNextDistinctInsertAtTheGrowthBoundary) {
    ShardedLruCache<int> cache(16 * 16);
    const auto keys = KeysForShard(0, 5);
    std::vector<ShardedLruCache<int>::Handle> originals;
    originals.reserve(4);
    for (std::size_t index = 0; index < 4; ++index) {
        auto inserted = cache.Insert(
            AsBytes(keys[index]), std::make_unique<const int>(static_cast<int>(index)), index + 1);
        ASSERT_TRUE(inserted.has_value());
        originals.push_back(std::move(*inserted));
    }
    ASSERT_EQ(cache.total_charge(), 10U);

    std::optional<ShardedLruCache<int>::Handle> replacement;
    AllocationSnapshot replacement_allocations;
    {
        auto value = std::make_unique<const int>(20);
        AllocationSession session(replacement_allocations);
        auto inserted = cache.Insert(AsBytes(keys[1]), std::move(value), 5);
        if (inserted.has_value()) {
            replacement.emplace(std::move(*inserted));
        }
    }

    ASSERT_TRUE(replacement.has_value());
    EXPECT_EQ(replacement_allocations.calls, 1U);
    EXPECT_EQ(*originals[1], 1);
    EXPECT_EQ(**replacement, 20);
    EXPECT_EQ(cache.total_charge(), 13U);

    bool growth_failed = false;
    AllocationSnapshot growth_allocations;
    {
        auto value = std::make_unique<const int>(4);
        AllocationSession session(growth_allocations, 1);
        try {
            static_cast<void>(cache.Insert(AsBytes(keys[4]), std::move(value), 6));
        } catch (const std::bad_alloc&) {
            growth_failed = true;
        }
    }

    EXPECT_TRUE(growth_failed);
    EXPECT_EQ(growth_allocations.calls, 1U);
    EXPECT_FALSE(cache.Lookup(AsBytes(keys[4])).has_value());
    EXPECT_EQ(cache.total_charge(), 13U);
    for (std::size_t index = 0; index < originals.size(); ++index) {
        auto found = cache.Lookup(AsBytes(keys[index]));
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(**found, index == 1 ? 20 : static_cast<int>(index));
        EXPECT_EQ(*originals[index], static_cast<int>(index));
    }

    auto fifth = cache.Insert(AsBytes(keys[4]), std::make_unique<const int>(4), 6);

    ASSERT_TRUE(fifth.has_value());
    EXPECT_EQ(**fifth, 4);
    EXPECT_EQ(cache.total_charge(), 19U);
}

TEST(CacheAllocationTest, VariableSizeEntryUsesUnsizedDeallocation) {
    ShardedLruCache<int> cache(16);
    std::optional<ShardedLruCache<int>::Handle> inserted;
    AllocationSnapshot allocation;
    {
        auto value = std::make_unique<const int>(42);
        AllocationSession session(allocation);
        Result<ShardedLruCache<int>::Handle> result =
            cache.Insert(AsBytes("variable-size-entry"), std::move(value), 1);
        if (result.has_value()) {
            inserted.emplace(std::move(*result));
        }
    }
    ASSERT_TRUE(inserted.has_value());
    ASSERT_NE(allocation.last_allocation, nullptr);
    cache.Erase(AsBytes("variable-size-entry"));

    DeallocationSnapshot deallocation;
    {
        DeallocationSession session(deallocation, allocation.last_allocation);
        inserted.reset();
    }

    EXPECT_EQ(deallocation.target_unsized_calls, 1U);
    EXPECT_EQ(deallocation.target_sized_calls, 0U);
}

TEST(CacheAllocationTest, UncompressedMappedTablePointReadAllocatesNoBlockOnHeap) {
    class MappedBufferFile final : public RandomAccessFile {
    public:
        explicit MappedBufferFile(std::vector<std::byte> bytes) : bytes_(std::move(bytes)) {}

        Result<std::size_t> Read(std::uint64_t offset, MutableByteView scratch) const override {
            if (offset >= bytes_.size()) {
                return std::size_t{0};
            }
            const std::size_t available = bytes_.size() - static_cast<std::size_t>(offset);
            const std::size_t count = std::min(scratch.size(), available);
            std::copy_n(bytes_.data() + offset, count, scratch.data());
            return count;
        }

        std::optional<ByteView> TryReadView(std::uint64_t offset,
                                            std::size_t size) const noexcept override {
            if (offset > bytes_.size() || size > bytes_.size() - static_cast<std::size_t>(offset)) {
                return std::nullopt;
            }
            return ByteView(bytes_.data() + static_cast<std::size_t>(offset), size);
        }

    private:
        std::vector<std::byte> bytes_;
    };

    test_support::MemoryFileSystem file_system;
    const std::filesystem::path dir("mapped-zero-alloc");
    ASSERT_TRUE(file_system.CreateDir(dir).has_value());
    const std::filesystem::path path = TableFileName(dir, 1);
    auto writable = file_system.OpenWritable(path);
    ASSERT_TRUE(writable.has_value());

    const InternalKeyComparator comparator(BytewiseComparator());
    TableBuilderOptions builder_options;
    builder_options.compression = BlockCompression::None;
    TableBuilder builder(std::move(*writable), comparator, builder_options);
    const auto key_a = InternalKey::Create(AsBytes("alpha"), 1, ValueKind::Value).value();
    const auto key_b = InternalKey::Create(AsBytes("beta"), 2, ValueKind::Value).value();
    ASSERT_TRUE(builder.Add(key_a.encoded(), AsBytes("v1")).has_value());
    ASSERT_TRUE(builder.Add(key_b.encoded(), AsBytes("v2")).has_value());
    ASSERT_TRUE(builder.Finish().has_value());

    const auto contents = file_system.Contents(path);
    ASSERT_TRUE(contents.has_value());

    BlockCache cache(64 * 1024);
    for (BlockCache* active_cache : {static_cast<BlockCache*>(nullptr), &cache}) {
        TableOptions read_table_options;
        read_table_options.block_cache = active_cache;
        auto opened = Table::Open(std::make_unique<MappedBufferFile>(*contents), contents->size(),
                                  comparator, read_table_options);
        ASSERT_TRUE(opened.has_value());
        const auto& table = *opened;

        const LookupKey lookup = LookupKey::CreateTrusted(AsBytes("beta"), 10);
        std::vector<std::byte> value;
        value.reserve(64);
        AllocationSnapshot read_allocations;
        Result<TableLookupKind> kind = TableLookupKind::Missing;
        {
            AllocationSession record(read_allocations);
            kind = table->Get(lookup, value, TableReadOptions{});
        }
        ASSERT_TRUE(kind.has_value());
        EXPECT_EQ(*kind, TableLookupKind::Value);
        EXPECT_EQ(AsStringView(value), "v2");
        if (active_cache != nullptr) {
            EXPECT_EQ(active_cache->total_charge(), 0U);
        }
        // Uncompressed mapped reads construct Block inline inside BlockReference
        // without heap-allocating Block.
        for (std::size_t i = 0; i < std::min(read_allocations.calls, read_allocations.sizes.size());
             ++i) {
            EXPECT_LT(read_allocations.sizes[i], sizeof(Block));
        }
#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0
        EXPECT_EQ(read_allocations.calls, 0U);
#endif
    }
}

TEST(CacheAllocationTest, BlockIteratorInlineKeysAllocateNothingAndOverflowOomPreservesCurrentKey) {
    const auto build_block = [](std::uint32_t restart_interval,
                                const std::vector<std::pair<std::string, std::string>>& entries) {
        BlockBuilder builder(restart_interval);
        for (const auto& [k, v] : entries) {
            builder.Add(AsBytes(k), AsBytes(v));
        }
        const ByteView finished = builder.Finish();
        return Block::Create(std::vector<std::byte>(finished.begin(), finished.end())).value();
    };

    // Part A: <= 64-byte prefix-compressed keys (including exact 64B boundary) perform zero heap
    // allocations across SeekToFirst, Next, Seek, Detach, and Reset.
    const std::string p50(50, 'a');
    const std::string p63(63, 'b');
    const std::vector<std::pair<std::string, std::string>> inline_a = {
        {p50 + "01", "va0"},
        {p50 + "02", "va1"},
        {p50 + "03_12345678901", "va2"},  // 64B
        {p63 + "0", "va3"},               // 64B
        {p63 + "1", "va4"},               // 64B, shared=63
    };
    const std::vector<std::pair<std::string, std::string>> inline_b = {
        {"k000000000000000000001", "vb0"},
        {"k000000000000000000002", "vb1"},
        {"k000000000000000000003", "vb2"},
    };
    const Block block_a = build_block(16, inline_a);
    const Block block_b = build_block(16, inline_b);

    Block::Iterator inline_iter(block_a, BytewiseComparator());
    {
        AllocationSnapshot inline_allocs;
        AllocationSession record(inline_allocs);
        ASSERT_TRUE(inline_iter.SeekToFirst().has_value());
        for (const auto& [k, v] : inline_a) {
            ASSERT_TRUE(inline_iter.valid());
            EXPECT_EQ(AsStringView(inline_iter.key()), k);
            EXPECT_EQ(AsStringView(inline_iter.value()), v);
            ASSERT_TRUE(inline_iter.Next().has_value());
        }
        EXPECT_FALSE(inline_iter.valid());
        ASSERT_TRUE(inline_iter.Seek(AsBytes(inline_a[3].first)).has_value());
        ASSERT_TRUE(inline_iter.valid());
        EXPECT_EQ(AsStringView(inline_iter.key()), inline_a[3].first);
        inline_iter.Detach();
        inline_iter.Reset(block_b);
        ASSERT_TRUE(inline_iter.SeekToFirst().has_value());
        for (const auto& [k, v] : inline_b) {
            ASSERT_TRUE(inline_iter.valid());
            EXPECT_EQ(AsStringView(inline_iter.key()), k);
            EXPECT_EQ(AsStringView(inline_iter.value()), v);
            ASSERT_TRUE(inline_iter.Next().has_value());
        }
        EXPECT_FALSE(inline_iter.valid());
        EXPECT_EQ(inline_allocs.calls, 0U);
    }

    // Part B: Deterministic OOM during overflow_key_ allocation/growth preserves valid(),
    // current_key_, and value_ unmodified (strong exception guarantee).
    const std::string shared50(50, 'm');
    const std::string k0 = shared50 + std::string(20, '0');   // 70B restart (borrowed)
    const std::string k1 = shared50 + std::string(20, '1');   // 70B (borrowed -> overflow)
    const std::string k2 = shared50 + std::string(350, '2');  // 400B (overflow -> reallocated overflow)
    const Block overflow_block = build_block(16, {{k0, "v0"}, {k1, "v1"}, {k2, "v2"}});

    Block::Iterator oom_iter(overflow_block, BytewiseComparator());
    ASSERT_TRUE(oom_iter.SeekToFirst().has_value());
    ASSERT_TRUE(oom_iter.valid());
    ASSERT_EQ(AsStringView(oom_iter.key()), k0);

    // Fail allocation when transitioning borrowed -> overflow (k0 -> k1).
    {
        AllocationSnapshot failed;
        bool threw = false;
        {
            AllocationSession fail_first(failed, 0);
            try {
                static_cast<void>(oom_iter.Next());
            } catch (const std::bad_alloc&) {
                threw = true;
            }
        }
        ASSERT_TRUE(threw);
        ASSERT_TRUE(oom_iter.valid());
        EXPECT_EQ(AsStringView(oom_iter.key()), k0);
        EXPECT_EQ(AsStringView(oom_iter.value()), "v0");
    }

    // Advance cleanly onto k1 (stored inside overflow_key_).
    ASSERT_TRUE(oom_iter.Next().has_value());
    ASSERT_TRUE(oom_iter.valid());
    ASSERT_EQ(AsStringView(oom_iter.key()), k1);

    // Fail allocation when growing overflow_key_ in-place (k1 70B -> k2 400B).
    {
        AllocationSnapshot failed;
        bool threw = false;
        {
            AllocationSession fail_growth(failed, 0);
            try {
                static_cast<void>(oom_iter.Next());
            } catch (const std::bad_alloc&) {
                threw = true;
            }
        }
        ASSERT_TRUE(threw);
        ASSERT_TRUE(oom_iter.valid());
        EXPECT_EQ(AsStringView(oom_iter.key()), k1);
        EXPECT_EQ(AsStringView(oom_iter.value()), "v1");
    }

    // Subsequent retry without OOM lands cleanly on k2.
    ASSERT_TRUE(oom_iter.Next().has_value());
    ASSERT_TRUE(oom_iter.valid());
    EXPECT_EQ(AsStringView(oom_iter.key()), k2);
    EXPECT_EQ(AsStringView(oom_iter.value()), "v2");

    // Part C: Deterministic k-th OOM loop across ReverseCache allocation/growth in Prev().
    std::size_t reverse_failures = 0;
    for (std::size_t fail_at = 0; fail_at < 32; ++fail_at) {
        Block::Iterator rev_iter(overflow_block, BytewiseComparator());
        ASSERT_TRUE(rev_iter.SeekToLast().has_value());
        ASSERT_TRUE(rev_iter.valid());
        ASSERT_EQ(AsStringView(rev_iter.key()), k2);
        AllocationSnapshot shot;
        bool threw = false;
        Status prev1;
        Status prev2;
        {
            AllocationSession fail_k(shot, fail_at);
            try {
                prev1 = rev_iter.Prev();
                if (prev1.has_value()) {
                    prev2 = rev_iter.Prev();
                }
            } catch (const std::bad_alloc&) {
                threw = true;
            }
        }
        if (!threw) {
            ASSERT_TRUE(prev1.has_value());
            ASSERT_TRUE(prev2.has_value());
            EXPECT_TRUE(rev_iter.valid());
            EXPECT_EQ(AsStringView(rev_iter.key()), k0);
            break;
        }
        ++reverse_failures;
        // Positioning cleanly recovers after any OOM during reverse replay.
        ASSERT_TRUE(rev_iter.SeekToFirst().has_value());
        ASSERT_TRUE(rev_iter.valid());
        EXPECT_EQ(AsStringView(rev_iter.key()), k0);
    }
    EXPECT_GT(reverse_failures, 0U);
}

TEST(CacheAllocationTest, TableIteratorReusesBlockIteratorWithoutHeapAllocationsAcrossBlockSwitches) {
    class MappedBufferFile final : public RandomAccessFile {
    public:
        explicit MappedBufferFile(std::vector<std::byte> bytes) : bytes_(std::move(bytes)) {}

        Result<std::size_t> Read(std::uint64_t offset, MutableByteView scratch) const override {
            if (offset >= bytes_.size()) {
                return std::size_t{0};
            }
            const std::size_t available = bytes_.size() - static_cast<std::size_t>(offset);
            const std::size_t count = std::min(scratch.size(), available);
            std::copy_n(bytes_.data() + offset, count, scratch.data());
            return count;
        }

        std::optional<ByteView> TryReadView(std::uint64_t offset,
                                            std::size_t size) const noexcept override {
            if (offset > bytes_.size() || size > bytes_.size() - static_cast<std::size_t>(offset)) {
                return std::nullopt;
            }
            return ByteView(bytes_.data() + static_cast<std::size_t>(offset), size);
        }

    private:
        std::vector<std::byte> bytes_;
    };

    test_support::MemoryFileSystem file_system;
    const std::filesystem::path dir("table-iter-zero-alloc");
    ASSERT_TRUE(file_system.CreateDir(dir).has_value());
    const std::filesystem::path path = TableFileName(dir, 1);
    auto writable = file_system.OpenWritable(path);
    ASSERT_TRUE(writable.has_value());

    const InternalKeyComparator comparator(BytewiseComparator());
    TableBuilderOptions builder_options;
    builder_options.compression = BlockCompression::None;
    builder_options.block_size = 128;  // Force multiple data blocks.
    TableBuilder builder(std::move(*writable), comparator, builder_options);
    std::vector<InternalKey> keys;
    for (int i = 0; i < 40; ++i) {
        std::string user_key = "user_key_prefix_0000" + std::to_string(100 + i);  // 23B (+8B = 31B)
        keys.push_back(InternalKey::Create(AsBytes(user_key), 10, ValueKind::Value).value());
        ASSERT_TRUE(builder.Add(keys.back().encoded(), AsBytes("payload_value_0123456789")).has_value());
    }
    ASSERT_TRUE(builder.Finish().has_value());

    const auto contents = file_system.Contents(path);
    ASSERT_TRUE(contents.has_value());
    auto opened = Table::Open(std::make_unique<MappedBufferFile>(*contents), contents->size(),
                              comparator, TableOptions{});
    ASSERT_TRUE(opened.has_value());

    Table::Iterator iter(**opened);
    // Warm the first block so optional<Block::Iterator> is emplaced once.
    ASSERT_TRUE(iter.SeekToFirst().has_value());
    ASSERT_TRUE(iter.valid());

    AllocationSnapshot switch_allocs;
    {
        AllocationSession record(switch_allocs);
        // Walk across every data block and jump across blocks with Seek().
        while (iter.valid()) {
            ASSERT_TRUE(iter.Next().has_value());
        }
        for (int idx : {35, 2, 28, 5, 39, 0, 19}) {
            ASSERT_TRUE(iter.Seek(keys[static_cast<std::size_t>(idx)].encoded()).has_value());
            ASSERT_TRUE(iter.valid());
            EXPECT_EQ(iter.key().size(), keys[static_cast<std::size_t>(idx)].encoded().size());
        }
    }
    EXPECT_EQ(switch_allocs.calls, 0U);
}

TEST(CacheAllocationTest, PinnedTableCacheSteadyHitAllocatesNothingAndOpenOomRollsBackCleanly) {
    const InternalKeyComparator comparator(BytewiseComparator());
    const std::filesystem::path dir("pinned-oom");

    // Pick 2 colliding file numbers mapping to the same primary slot so we test
    // deterministic OOM rollback and zero-alloc steady hits on both primary & secondary slots.
    std::vector<std::uint64_t> colliding;
    for (std::uint64_t n = 1; colliding.size() < 2; ++n) {
        if (PinnedTableCache::SlotIndex(n) == 23U) {
            colliding.push_back(n);
        }
    }

    const auto build_fixture = [&](test_support::MemoryFileSystem& fs) {
        std::array<std::uint64_t, 2> sizes{};
        EXPECT_TRUE(fs.CreateDir(dir).has_value());
        for (std::size_t idx = 0; idx < 2; ++idx) {
            const std::filesystem::path path = TableFileName(dir, colliding[idx]);
            auto writable = fs.OpenWritable(path);
            EXPECT_TRUE(writable.has_value());
            TableBuilderOptions opts;
            opts.compression = BlockCompression::None;
            TableBuilder builder(std::move(*writable), comparator, opts);
            const auto key =
                InternalKey::Create(AsBytes("k" + std::to_string(idx)), 1, ValueKind::Value).value();
            EXPECT_TRUE(builder.Add(key.encoded(), AsBytes("v" + std::to_string(idx))).has_value());
            EXPECT_TRUE(builder.Finish().has_value());
            sizes[idx] = fs.Contents(path).value().size();
        }
        return sizes;
    };

    // Profile cold FindOrPin allocation count on a fresh TableCache.
    AllocationSnapshot cold_profile;
    {
        test_support::MemoryFileSystem fs;
        const auto sizes = build_fixture(fs);
        TableCache cache(fs, dir, comparator, {}, 64);
        PinnedTableCache pinned;
        pinned.Configure(2, cache.capacity());
        Result<const Table*> res = nullptr;
        {
            AllocationSession profile(cold_profile);
            res = pinned.FindOrPin(cache, colliding[0], sizes[0]);
        }
        ASSERT_TRUE(res.has_value() && *res != nullptr);
    }
    ASSERT_GT(cold_profile.calls, 0U);

    // Exhaustively fail every allocation during ClaimAndPin and prove
    // ClaimRollback restores Empty so immediate retry succeeds.
    for (std::size_t fail_at = 0; fail_at < cold_profile.calls; ++fail_at) {
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
        // Leave MSVC Debug 16-byte _Container_proxy bookkeeping inside noexcept
        // STL move constructors available.
        if (fail_at < cold_profile.sizes.size() && cold_profile.sizes[fail_at] <= 16U) {
            continue;
        }
#endif
        SCOPED_TRACE(fail_at);
        test_support::MemoryFileSystem fs;
        const auto sizes = build_fixture(fs);
        TableCache cache(fs, dir, comparator, {}, 64);
        PinnedTableCache pinned;
        pinned.Configure(2, cache.capacity());

        AllocationSnapshot failed;
        bool threw = false;
        {
            AllocationSession inject(failed, fail_at);
            try {
                static_cast<void>(pinned.FindOrPin(cache, colliding[0], sizes[0]));
            } catch (const std::bad_alloc&) {
                threw = true;
            }
        }
        ASSERT_TRUE(threw);

        // Retry with allocation restored: must claim primary slot cleanly and succeed.
        const auto retried = pinned.FindOrPin(cache, colliding[0], sizes[0]);
        ASSERT_TRUE(retried.has_value() && *retried != nullptr);

        // Pin colliding secondary file as well.
        const auto secondary = pinned.FindOrPin(cache, colliding[1], sizes[1]);
        ASSERT_TRUE(secondary.has_value() && *secondary != nullptr);

        // Steady-state primary AND secondary hits must perform strictly 0 allocations.
        AllocationSnapshot hit_allocs;
        Result<const Table*> hit0 = nullptr;
        Result<const Table*> hit1 = nullptr;
        {
            AllocationSession record(hit_allocs);
            hit0 = pinned.FindOrPin(cache, colliding[0], sizes[0]);
            hit1 = pinned.FindOrPin(cache, colliding[1], sizes[1]);
        }
        ASSERT_TRUE(hit0.has_value() && *hit0 == *retried);
        ASSERT_TRUE(hit1.has_value() && *hit1 == *secondary);
        EXPECT_EQ(hit_allocs.calls, 0U);
        EXPECT_EQ(hit_allocs.bytes, 0U);
    }
}

}  // namespace
}  // namespace modern_leveldb
