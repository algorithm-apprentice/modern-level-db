#include "engine/super_version.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <latch>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "engine/build_table.h"
#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "memory/memtable.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "support/memory_file_system.h"

namespace modern_leveldb {
namespace {

class CountingRandomAccessFile final : public RandomAccessFile {
public:
    CountingRandomAccessFile(std::unique_ptr<RandomAccessFile> inner,
                             std::shared_ptr<std::atomic<int>> live)
        : inner_(std::move(inner)), live_(std::move(live)) {
        live_->fetch_add(1, std::memory_order_relaxed);
    }

    ~CountingRandomAccessFile() override { live_->fetch_sub(1, std::memory_order_relaxed); }

    Result<std::size_t> Read(std::uint64_t offset, MutableByteView output) const override {
        return inner_->Read(offset, output);
    }

private:
    std::unique_ptr<RandomAccessFile> inner_;
    std::shared_ptr<std::atomic<int>> live_;
};

class TrackingFileSystem final : public test_support::MemoryFileSystem {
public:
    Result<std::unique_ptr<RandomAccessFile>> OpenRandomAccess(
        const std::filesystem::path& path,
        std::optional<std::uint64_t> expected_size = std::nullopt) override {
        auto opened = MemoryFileSystem::OpenRandomAccess(path, expected_size);
        if (!opened.has_value()) {
            return std::unexpected(std::move(opened).error());
        }
        return std::unique_ptr<RandomAccessFile>(
            std::make_unique<CountingRandomAccessFile>(std::move(*opened), live_files_));
    }

    [[nodiscard]] int live_random_access_files() const noexcept {
        return live_files_->load(std::memory_order_relaxed);
    }

private:
    std::shared_ptr<std::atomic<int>> live_files_ = std::make_shared<std::atomic<int>>(0);
};

FileMetadata BuildSingleKeyTable(FileSystem& fs, const std::filesystem::path& dir,
                                 const InternalKeyComparator& cmp, TableCache& builder_cache,
                                 std::uint64_t file_number, std::string_view key,
                                 std::string_view value) {
    MemTable mem(cmp.user_comparator());
    mem.Add(1, ValueKind::Value, AsBytes(key), AsBytes(value));
    auto built = BuildTable(fs, dir, cmp, {}, builder_cache, mem, file_number);
    EXPECT_TRUE(built.has_value() && built->has_value());
    return std::move(built).value().value();
}

// Finds `count` distinct valid file numbers mapping to the exact same primary slot.
std::vector<std::uint64_t> FindCollidingFileNumbers(std::size_t target_slot, std::size_t count) {
    std::vector<std::uint64_t> numbers;
    numbers.reserve(count);
    for (std::uint64_t n = 1; numbers.size() < count; ++n) {
        if (PinnedTableCache::SlotIndex(n) == target_slot) {
            numbers.push_back(n);
        }
    }
    return numbers;
}

TEST(PinnedTableCacheTest, EligibilityBoundariesRespectHalfCapacityAndSentinels) {
    TrackingFileSystem fs;
    const std::filesystem::path dir = "sv-bounds";
    const InternalKeyComparator cmp(BytewiseComparator());
    TableCache build_cache(fs, dir, cmp, {}, 16);
    const FileMetadata f1 = BuildSingleKeyTable(fs, dir, cmp, build_cache, 10, "k", "v");

    TableCache read_cache(fs, dir, cmp, {}, 64);
    PinnedTableCache pinned;

    // Default unconfigured cache is disabled.
    EXPECT_FALSE(pinned.enabled());
    auto disabled = pinned.FindOrPin(read_cache, f1.number, f1.file_size);
    ASSERT_TRUE(disabled.has_value());
    EXPECT_EQ(*disabled, nullptr);

    // Exhaustive Configure(live_files, capacity) boundary matrix.
    struct Case {
        std::size_t live_files;
        std::size_t capacity;
        bool expected;
    };
    const std::array<Case, 9> cases{{
        {.live_files = 0, .capacity = 0, .expected = false},
        {.live_files = 1, .capacity = 0, .expected = false},
        {.live_files = 1, .capacity = 1, .expected = false},
        {.live_files = 1, .capacity = 2, .expected = true},
        {.live_files = 2, .capacity = 2, .expected = false},
        {.live_files = 0, .capacity = 64, .expected = false},
        {.live_files = 1, .capacity = 64, .expected = true},
        {.live_files = 32, .capacity = 64, .expected = true},
        {.live_files = 33, .capacity = 64, .expected = false},
    }};
    for (const Case& c : cases) {
        pinned.Configure(c.live_files, c.capacity);
        EXPECT_EQ(pinned.enabled(), c.expected)
            << "live_files=" << c.live_files << " capacity=" << c.capacity;
    }

    // Sentinel file numbers (0 and UINT64_MAX) never claim or corrupt slots.
    pinned.Configure(1, 64);
    ASSERT_TRUE(pinned.enabled());
    auto zero = pinned.FindOrPin(read_cache, 0, f1.file_size);
    ASSERT_TRUE(zero.has_value());
    EXPECT_EQ(*zero, nullptr);

    auto max_num =
        pinned.FindOrPin(read_cache, std::numeric_limits<std::uint64_t>::max(), f1.file_size);
    ASSERT_TRUE(max_num.has_value());
    EXPECT_EQ(*max_num, nullptr);
}

TEST(PinnedTableCacheTest, PrimaryHitSecondaryCollisionProbeAndTripleCollisionFallback) {
    const std::size_t primary_slot = 17;
    const std::size_t secondary_slot = (primary_slot + 1) & PinnedTableCache::SlotMask;
    const auto colliding = FindCollidingFileNumbers(primary_slot, 3);
    const auto secondary_native = FindCollidingFileNumbers(secondary_slot, 1);

    for (const bool reuse_readers : {false, true}) {
        SCOPED_TRACE(reuse_readers);
        TrackingFileSystem fs;
        const std::filesystem::path dir = "sv-collide";
        const InternalKeyComparator cmp(BytewiseComparator());
        TableCache build_cache(fs, dir, cmp, {}, 16);

        const FileMetadata m1 =
            BuildSingleKeyTable(fs, dir, cmp, build_cache, colliding[0], "k1", "v1");
        const FileMetadata m2 =
            BuildSingleKeyTable(fs, dir, cmp, build_cache, colliding[1], "k2", "v2");
        const FileMetadata m3 =
            BuildSingleKeyTable(fs, dir, cmp, build_cache, colliding[2], "k3", "v3");
        const FileMetadata m4 =
            BuildSingleKeyTable(fs, dir, cmp, build_cache, secondary_native[0], "k4", "v4");

        TableCache read_cache(fs, dir, cmp, {}, 64, reuse_readers);
        EXPECT_EQ(read_cache.capacity(), 64U);
        PinnedTableCache pinned;
        pinned.Configure(4, read_cache.capacity());

        // 1. Primary miss -> pin -> primary fast hit (zero extra opens even after Evict).
        const auto p1_first = pinned.FindOrPin(read_cache, m1.number, m1.file_size);
        ASSERT_TRUE(p1_first.has_value() && *p1_first != nullptr);
        read_cache.Evict(m1.number);
        const std::size_t ops_before_hit = fs.operations().size();
        const auto p1_hit = pinned.FindOrPin(read_cache, m1.number, m1.file_size);
        ASSERT_TRUE(p1_hit.has_value());
        EXPECT_EQ(*p1_hit, *p1_first);
        EXPECT_EQ(fs.operations().size(), ops_before_hit);

        // 2. Colliding file f2 probes secondary slot -> pin -> secondary hit.
        const auto p2_first = pinned.FindOrPin(read_cache, m2.number, m2.file_size);
        ASSERT_TRUE(p2_first.has_value() && *p2_first != nullptr);
        EXPECT_NE(*p2_first, *p1_first);
        const auto p2_hit = pinned.FindOrPin(read_cache, m2.number, m2.file_size);
        ASSERT_TRUE(p2_hit.has_value());
        EXPECT_EQ(*p2_hit, *p2_first);

        // 3. Third colliding file f3 sees primary & secondary occupied -> graceful nullptr fallback.
        const auto p3_fallback = pinned.FindOrPin(read_cache, m3.number, m3.file_size);
        ASSERT_TRUE(p3_fallback.has_value());
        EXPECT_EQ(*p3_fallback, nullptr);

        // 4. File f4 whose primary is secondary_slot (occupied by f2) probes next slot & succeeds.
        const auto p4_first = pinned.FindOrPin(read_cache, m4.number, m4.file_size);
        ASSERT_TRUE(p4_first.has_value() && *p4_first != nullptr);
        const auto p4_hit = pinned.FindOrPin(read_cache, m4.number, m4.file_size);
        ASSERT_TRUE(p4_hit.has_value());
        EXPECT_EQ(*p4_hit, *p4_first);
    }
}

TEST(PinnedTableCacheTest, OpenErrorsAndExceptionsRollBackClaimSlotWithoutCaching) {
    const auto colliding = FindCollidingFileNumbers(42, 2);
    TrackingFileSystem fs;
    const std::filesystem::path dir = "sv-errors";
    const InternalKeyComparator cmp(BytewiseComparator());
    TableCache build_cache(fs, dir, cmp, {}, 16);
    const FileMetadata m1 = BuildSingleKeyTable(fs, dir, cmp, build_cache, colliding[0], "a", "A");
    const FileMetadata m2 = BuildSingleKeyTable(fs, dir, cmp, build_cache, colliding[1], "b", "B");

    TableCache read_cache(fs, dir, cmp, {}, 64);
    PinnedTableCache pinned;
    pinned.Configure(2, read_cache.capacity());

    // Error on primary slot rolls back Empty and does not cache the error.
    fs.SetOperationHook([](std::string_view op) -> Status {
        if (op.starts_with("open_random_access ") && op.ends_with(".ldb")) {
            return std::unexpected(Error::Io("injected open failure"));
        }
        return {};
    });
    const auto failed = pinned.FindOrPin(read_cache, m1.number, m1.file_size);
    fs.SetOperationHook({});
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::Io);

    const auto recovered = pinned.FindOrPin(read_cache, m1.number, m1.file_size);
    ASSERT_TRUE(recovered.has_value() && *recovered != nullptr);

    // Exception on secondary slot rolls back Empty so retry succeeds.
    fs.SetOperationHook([](std::string_view op) -> Status {
        if (op.starts_with("open_random_access ") && op.ends_with(".ldb")) {
            throw std::runtime_error("injected open exception");
        }
        return {};
    });
    EXPECT_THROW(static_cast<void>(pinned.FindOrPin(read_cache, m2.number, m2.file_size)),
                 std::runtime_error);
    fs.SetOperationHook({});

    const auto recovered2 = pinned.FindOrPin(read_cache, m2.number, m2.file_size);
    ASSERT_TRUE(recovered2.has_value() && *recovered2 != nullptr);
}

TEST(PinnedTableCacheTest, ConcurrentClaimingIsWaitFreeAndNeverBlocksOtherReaders) {
    const auto colliding = FindCollidingFileNumbers(99, 2);
    TrackingFileSystem fs;
    const std::filesystem::path dir = "sv-claiming";
    const InternalKeyComparator cmp(BytewiseComparator());
    TableCache build_cache(fs, dir, cmp, {}, 16);
    const FileMetadata m1 = BuildSingleKeyTable(fs, dir, cmp, build_cache, colliding[0], "a", "A");
    const FileMetadata m2 = BuildSingleKeyTable(fs, dir, cmp, build_cache, colliding[1], "b", "B");

    TableCache read_cache(fs, dir, cmp, {}, 64);
    PinnedTableCache pinned;
    pinned.Configure(2, read_cache.capacity());

    struct LatchGuard {
        std::latch& latch;
        bool released = false;
        void Open() noexcept {
            if (!released) {
                released = true;
                latch.count_down();
            }
        }
        ~LatchGuard() { Open(); }
    };

    // 1. Primary slot Claiming contention.
    {
        std::latch entered(1);
        std::latch release(1);
        fs.SetOperationHook([&](std::string_view op) -> Status {
            if (op.starts_with("open_random_access ") && op.ends_with(".ldb")) {
                entered.count_down();
                release.wait();
            }
            return {};
        });
        std::future<Result<const Table*>> claimer;
        LatchGuard release_guard{release};
        claimer = std::async(std::launch::async, [&] {
            return pinned.FindOrPin(read_cache, m1.number, m1.file_size);
        });
        entered.wait();
        // Second reader sees Claiming and returns nullptr wait-free without opening.
        const auto contender = pinned.FindOrPin(read_cache, m1.number, m1.file_size);
        ASSERT_TRUE(contender.has_value());
        EXPECT_EQ(*contender, nullptr);
        release_guard.Open();
        const auto claimed = claimer.get();
        fs.SetOperationHook({});
        ASSERT_TRUE(claimed.has_value() && *claimed != nullptr);
        const auto after = pinned.FindOrPin(read_cache, m1.number, m1.file_size);
        ASSERT_TRUE(after.has_value());
        EXPECT_EQ(*after, *claimed);
    }

    // 2. Secondary slot Claiming contention (m1 occupies primary; m2 claims secondary).
    {
        std::latch entered(1);
        std::latch release(1);
        fs.SetOperationHook([&](std::string_view op) -> Status {
            if (op.starts_with("open_random_access ") && op.ends_with(".ldb")) {
                entered.count_down();
                release.wait();
            }
            return {};
        });
        std::future<Result<const Table*>> claimer;
        LatchGuard release_guard{release};
        claimer = std::async(std::launch::async, [&] {
            return pinned.FindOrPin(read_cache, m2.number, m2.file_size);
        });
        entered.wait();
        const auto contender = pinned.FindOrPin(read_cache, m2.number, m2.file_size);
        ASSERT_TRUE(contender.has_value());
        EXPECT_EQ(*contender, nullptr);
        release_guard.Open();
        const auto claimed = claimer.get();
        fs.SetOperationHook({});
        ASSERT_TRUE(claimed.has_value() && *claimed != nullptr);
        const auto after = pinned.FindOrPin(read_cache, m2.number, m2.file_size);
        ASSERT_TRUE(after.has_value());
        EXPECT_EQ(*after, *claimed);
    }
}

TEST(PinnedTableCacheTest, SuperVersionDestructionReleasesHandlesAndClosesEvictedFiles) {
    TrackingFileSystem fs;
    const std::filesystem::path dir = "sv-teardown";
    const InternalKeyComparator cmp(BytewiseComparator());
    std::optional<FileMetadata> meta;
    {
        TableCache build_cache(fs, dir, cmp, {}, 16);
        meta.emplace(BuildSingleKeyTable(fs, dir, cmp, build_cache, 7, "k", "v"));
    }
    ASSERT_EQ(fs.live_random_access_files(), 0);

    TableCache read_cache(fs, dir, cmp, {}, 64);
    auto* sv = new SuperVersion();
    sv->pinned_tables.Configure(1, read_cache.capacity());
    const auto pinned = sv->pinned_tables.FindOrPin(read_cache, meta->number, meta->file_size);
    ASSERT_TRUE(pinned.has_value() && *pinned != nullptr);
    EXPECT_EQ(fs.live_random_access_files(), 1);

    // Evicting from TableCache drops the cache's reference, leaving only sv's handle pin.
    read_cache.Evict(meta->number);
    EXPECT_EQ(fs.live_random_access_files(), 1);

    // Releasing the SuperVersion drops its TableCache::Handle and closes the file immediately.
    UnrefSuperVersion(sv);
    EXPECT_EQ(fs.live_random_access_files(), 0);
}

TEST(PinnedTableCacheTest, HighConcurrencyHammerAcrossCollidingFilesIsRaceFree) {
    TrackingFileSystem fs;
    const std::filesystem::path dir = "sv-hammer";
    const InternalKeyComparator cmp(BytewiseComparator());
    TableCache build_cache(fs, dir, cmp, {}, 64);

    // Build 32 tables including explicit collisions so primary, secondary, and fallback all run.
    std::vector<FileMetadata> tables;
    const auto colliding = FindCollidingFileNumbers(5, 4);
    for (const std::uint64_t n : colliding) {
        tables.push_back(BuildSingleKeyTable(fs, dir, cmp, build_cache, n,
                                             "k" + std::to_string(n), "v" + std::to_string(n)));
    }
    for (std::uint64_t n = 1000; tables.size() < 32; ++n) {
        tables.push_back(BuildSingleKeyTable(fs, dir, cmp, build_cache, n,
                                             "k" + std::to_string(n), "v" + std::to_string(n)));
    }

    TableCache read_cache(fs, dir, cmp, {}, 128);
    PinnedTableCache pinned;
    pinned.Configure(tables.size(), read_cache.capacity());
    ASSERT_TRUE(pinned.enabled());

    constexpr std::size_t ThreadCount = 8;
    std::barrier start(ThreadCount);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < ThreadCount; ++t) {
        threads.emplace_back([&, t] {
            start.arrive_and_wait();
            std::vector<std::byte> value;
            for (int round = 0; round < 30; ++round) {
                for (std::size_t i = 0; i < tables.size(); ++i) {
                    const FileMetadata& meta = tables[(i + t) % tables.size()];
                    const std::string key = "k" + std::to_string(meta.number);
                    const std::string expected = "v" + std::to_string(meta.number);
                    const LookupKey lk = LookupKey::CreateTrusted(AsBytes(key), 10);
                    const auto found = pinned.FindOrPin(read_cache, meta.number, meta.file_size);
                    if (!found.has_value()) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    Result<TableLookupKind> res =
                        *found != nullptr
                            ? (*found)->Get(lk, value)
                            : read_cache.Get(meta.number, meta.file_size, lk, value);
                    if (!res.has_value() || *res != TableLookupKind::Value ||
                        AsStringView(value) != expected) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(failures.load(), 0);
}

TEST(PinnedTableCacheTest,
     ConcurrentReaderThreadExitSynchronizesWithShutdownBeforeTableCacheDestroys) {
    TrackingFileSystem fs;
    const std::filesystem::path dir = "sv-shutdown-race";
    const InternalKeyComparator cmp(BytewiseComparator());
    std::optional<FileMetadata> meta;
    {
        TableCache build_cache(fs, dir, cmp, {}, 16);
        meta.emplace(BuildSingleKeyTable(fs, dir, cmp, build_cache, 11, "k", "v"));
    }

    // Repeatedly race exiting reader threads (running ~ThreadSlotRegistry()) against
    // SuperVersionCache::Shutdown() followed immediately by TableCache destruction.
    for (int round = 0; round < 64; ++round) {
        auto table_cache = std::make_unique<TableCache>(fs, dir, cmp, TableOptions{}, 64);
        SuperVersionCache sv_cache;
        std::mutex engine_mutex;
        {
            const std::lock_guard lock(engine_mutex);
            auto sv = std::make_unique<SuperVersion>();
            sv->pinned_tables.Configure(1, table_cache->capacity());
            const auto warmed =
                sv->pinned_tables.FindOrPin(*table_cache, meta->number, meta->file_size);
            ASSERT_TRUE(warmed.has_value() && *warmed != nullptr);
            sv_cache.Install(std::move(sv));
        }

        constexpr int Readers = 4;
        std::latch done_reading(Readers);
        std::latch exit_now(1);
        std::vector<std::thread> readers;
        readers.reserve(Readers);
        for (int r = 0; r < Readers; ++r) {
            readers.emplace_back([&] {
                const SuperVersionCache::Lease lease = sv_cache.Acquire(engine_mutex);
                const auto pinned =
                    lease.sv->pinned_tables.FindOrPin(*table_cache, meta->number, meta->file_size);
                EXPECT_TRUE(pinned.has_value() && *pinned != nullptr);
                sv_cache.Release(lease);
                // Reader call has completed; TLS slot still holds cached SV.
                done_reading.count_down();
                exit_now.wait();
                // Thread immediately exits, running ~ThreadSlotRegistry().
            });
        }

        done_reading.wait();
        exit_now.count_down();
        {
            const std::lock_guard lock(engine_mutex);
            sv_cache.Shutdown();
        }
        // Destroy TableCache immediately while reader threads may still be exiting.
        table_cache.reset();
        for (auto& reader : readers) {
            reader.join();
        }
        EXPECT_EQ(fs.live_random_access_files(), 0);
    }
}

}  // namespace
}  // namespace modern_leveldb
