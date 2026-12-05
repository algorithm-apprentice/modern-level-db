#include "stress/concurrent_stress.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/block_cache.h"
#include "modern_leveldb/db.h"
#include "modern_leveldb/write_batch.h"
#include "support/memory_file_system.h"
#include "support/temporary_directory.h"
#include "support/text_file.h"

namespace modern_leveldb::stress {
namespace {

std::size_t Count(std::string_view text, std::string_view pattern) {
    std::size_t count = 0;
    for (std::size_t offset = text.find(pattern); offset != std::string_view::npos;
         offset = text.find(pattern, offset + pattern.size())) {
        ++count;
    }
    return count;
}

ConcurrentStressArguments SmallConcurrentRun(const std::filesystem::path& root,
                                             std::string_view name) {
    ConcurrentStressArguments result;
    result.database = root / (std::string(name) + "-db");
    result.output = root / (std::string(name) + "-output");
    result.seed = 17;
    result.mode = ConcurrentStressMode::Checked;
    result.threads = 4;
    result.rounds = 24;
    result.compression = Compression::None;
    return result;
}

class ThrowAtRound final : public ConcurrentStressObserver {
public:
    explicit ThrowAtRound(std::size_t selected) : selected_(selected) {}

    void BeforeLinearizabilityRound(std::size_t round) override {
        if (round == selected_) {
            throw std::runtime_error("injected concurrent stress failure");
        }
    }

private:
    std::size_t selected_;
};

TEST(ConcurrentStressArgumentsTest, ParsesDefaultsOverridesAndBounds) {
    const std::vector<std::filesystem::path> defaults{
        "--db",
        "db",
        "--output",
        "out",
    };
    const ConcurrentStressArguments parsed_defaults = ParseConcurrentStressArguments(defaults);
    EXPECT_EQ(parsed_defaults.seed, 301U);
    EXPECT_EQ(parsed_defaults.mode, ConcurrentStressMode::Fanout);
    EXPECT_EQ(parsed_defaults.threads, 32U);
    EXPECT_EQ(parsed_defaults.rounds, 1000U);
    EXPECT_EQ(parsed_defaults.compression, Compression::None);

    const std::vector<std::filesystem::path> overrides{
        "--db",      "db",      "--output", "out", "--seed",        "18446744073709551615",
        "--threads", "8",       "--rounds", "42",  "--compression", "snappy",
        "--mode",    "checked",
    };
    const ConcurrentStressArguments parsed_overrides = ParseConcurrentStressArguments(overrides);
    EXPECT_EQ(parsed_overrides.seed, std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(parsed_overrides.mode, ConcurrentStressMode::Checked);
    EXPECT_EQ(parsed_overrides.threads, 8U);
    EXPECT_EQ(parsed_overrides.rounds, 42U);
    EXPECT_EQ(parsed_overrides.compression, Compression::Snappy);

    const std::vector<std::vector<std::filesystem::path>> invalid{
        {},
        {"--db", "db", "--output", "out", "--mode", "fanout", "--threads", "0"},
        {"--db", "db", "--output", "out", "--mode", "checked", "--threads", "1"},
        {"--db", "db", "--output", "out", "--mode", "checked", "--threads", "9"},
        {"--db", "db", "--output", "out", "--mode", "unknown"},
        {"--db", "db", "--output", "out", "--mode", "checked", "--mode", "fanout"},
        {"--db", "db", "--output", "out", "--rounds", "0"},
        {"--db", "db", "--output", "out", "--threads", "4", "--threads", "5"},
        {"--db", "db", "--output", "out", "--rounds", "1", "--rounds", "2"},
        {"--db", "db", "--output", "out", "--compression", "brotli"},
    };
    for (const auto& arguments : invalid) {
        EXPECT_THROW(static_cast<void>(ParseConcurrentStressArguments(arguments)),
                     std::invalid_argument);
    }

    const std::array<std::filesystem::path, 1> help_arguments{"--help"};
    EXPECT_TRUE(ParseConcurrentStressArguments(help_arguments).help);
}

TEST(ConcurrentStressArgumentsTest, FanoutAcceptsAnyPositiveRepresentableThreadCount) {
    for (const std::string_view threads : {"1", "32", "256", "1024"}) {
        const std::vector<std::filesystem::path> arguments{
            "--db", "db", "--output", "out", "--threads", threads, "--mode", "fanout",
        };

        const ConcurrentStressArguments parsed = ParseConcurrentStressArguments(arguments);

        EXPECT_EQ(parsed.mode, ConcurrentStressMode::Fanout);
        EXPECT_EQ(parsed.threads, static_cast<std::size_t>(std::stoull(std::string(threads))));
    }
}

TEST(ConcurrentStressRunTest, CompletesLinearizableAndSnapshotPhases) {
    test_support::TemporaryDirectory root;
    const StressBuildIdentity identity{"test-revision", false};
    const ConcurrentStressArguments arguments = SmallConcurrentRun(root.path(), "complete");

    const ConcurrentStressSummary summary = RunConcurrentStress(arguments, identity);

    EXPECT_EQ(summary.rounds, arguments.rounds);
    EXPECT_EQ(summary.threads, arguments.threads);
    EXPECT_EQ(summary.mode, ConcurrentStressMode::Checked);
    EXPECT_EQ(summary.linearized_worker_operations, arguments.rounds * arguments.threads);
    EXPECT_GT(summary.batch_writes, 0U);
    EXPECT_GT(summary.snapshot_checks, 0U);
    const std::string histories =
        test_support::ReadTextFile(arguments.output / "linearizability.log");
    EXPECT_EQ(Count(histories, "\nround="), arguments.rounds);
    EXPECT_NE(histories.find("\tsource="), std::string::npos);
    EXPECT_NE(histories.find("\tyields_before="), std::string::npos);
    EXPECT_NE(histories.find("\tsource=final-read"), std::string::npos);
    const std::string snapshots =
        test_support::ReadTextFile(arguments.output / "snapshot-summary.txt");
    EXPECT_NE(snapshots.find("batch_writes="), std::string::npos);
    EXPECT_NE(snapshots.find("snapshot_checks="), std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(arguments.output / "final-state.txt"));
    EXPECT_TRUE(std::filesystem::exists(arguments.output / "completion.txt"));
    EXPECT_FALSE(std::filesystem::exists(arguments.output / "failure.txt"));
}

TEST(ConcurrentStressRunTest, FanoutRunsOnlyScalableSnapshotAndReopenOracle) {
    test_support::TemporaryDirectory root;
    const StressBuildIdentity identity{"test-revision", false};
    ConcurrentStressArguments arguments = SmallConcurrentRun(root.path(), "fanout");
    arguments.mode = ConcurrentStressMode::Fanout;
    arguments.threads = 32;
    arguments.rounds = 2;

    const ConcurrentStressSummary summary = RunConcurrentStress(arguments, identity);

    EXPECT_EQ(summary.mode, ConcurrentStressMode::Fanout);
    EXPECT_EQ(summary.threads, 32U);
    EXPECT_EQ(summary.rounds, 2U);
    EXPECT_EQ(summary.linearized_worker_operations, 0U);
    EXPECT_EQ(summary.batch_writes, 32U);
    EXPECT_GE(summary.snapshot_checks, 16U);
    EXPECT_EQ(summary.entries, 32U);
    const std::string histories =
        test_support::ReadTextFile(arguments.output / "linearizability.log");
    EXPECT_EQ(Count(histories, "\nround="), 0U);
    EXPECT_NE(test_support::ReadTextFile(arguments.output / "run.txt").find("mode=fanout"),
              std::string::npos);
    EXPECT_NE(test_support::ReadTextFile(arguments.output / "completion.txt").find("mode=fanout"),
              std::string::npos);
}

TEST(ConcurrentStressRunTest, FailurePreservesCompletedHistoriesWithoutCompletion) {
    test_support::TemporaryDirectory root;
    const StressBuildIdentity identity{"test-revision", false};
    const ConcurrentStressArguments arguments = SmallConcurrentRun(root.path(), "failure");
    ThrowAtRound observer(3);

    EXPECT_THROW(static_cast<void>(RunConcurrentStress(arguments, identity, &observer)),
                 std::runtime_error);

    const std::string histories =
        test_support::ReadTextFile(arguments.output / "linearizability.log");
    EXPECT_EQ(Count(histories, "\nround="), 3U);
    EXPECT_NE(test_support::ReadTextFile(arguments.output / "failure.txt")
                  .find("injected concurrent stress failure"),
              std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(arguments.output / "completion.txt"));
    EXPECT_FALSE(std::filesystem::exists(arguments.output / "final-state.txt"));
}

TEST(ConcurrentStressRunTest, SupportsMinimumAndMaximumThreadBounds) {
    test_support::TemporaryDirectory root;
    const StressBuildIdentity identity{"test-revision", false};
    for (const std::size_t threads : {2U, 8U}) {
        ConcurrentStressArguments arguments =
            SmallConcurrentRun(root.path(), "threads-" + std::to_string(threads));
        arguments.threads = threads;
        arguments.rounds = 4;

        const ConcurrentStressSummary summary = RunConcurrentStress(arguments, identity);

        EXPECT_EQ(summary.threads, threads);
        EXPECT_EQ(summary.linearized_worker_operations, threads * arguments.rounds);
        EXPECT_GT(summary.snapshot_checks, 0U);
    }
}

TEST(ConcurrentStressRunTest, RejectsUnsafePathsBeforeStartingThreads) {
    test_support::TemporaryDirectory root;
    const StressBuildIdentity identity{"test-revision", false};
    ConcurrentStressArguments arguments = SmallConcurrentRun(root.path(), "existing");
    std::filesystem::create_directory(arguments.database);

    EXPECT_THROW(static_cast<void>(RunConcurrentStress(arguments, identity)),
                 std::invalid_argument);
    EXPECT_FALSE(std::filesystem::exists(arguments.output));
}

TEST(ConcurrentStressRunTest, UsageStatesBoundedLocalConcurrency) {
    const std::string usage = ConcurrentStressUsage();

    EXPECT_NE(usage.find("2..8"), std::string::npos);
    EXPECT_NE(usage.find("positive"), std::string::npos);
    EXPECT_NE(usage.find("--mode"), std::string::npos);
    EXPECT_NE(usage.find("--rounds"), std::string::npos);
    EXPECT_NE(usage.find("local"), std::string::npos);
}

TEST(ConcurrentStressRunTest, ConcurrentDeleteRangeRibbonReadaheadAndSubcompactionChaos) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("concurrent-rdel-ribbon-chaos");
    auto cache = CreateBlockCacheWithOptions(
        {.capacity = 256 * 1024, .policy = BlockCachePolicy::Clock});
    ASSERT_TRUE(cache.has_value());

    Options opts;
    opts.create_if_missing = true;
    opts.file_system = fs;
    opts.block_cache = std::move(*cache);
    opts.write_buffer_size = 64 * 1024;
    opts.block_size = 1024;
    opts.bloom_bits_per_key = 10;
    opts.bloom_filter_layout = BloomFilterLayout::Ribbon;
    opts.cache_index_and_filter_blocks = true;
    opts.max_write_buffer_number = 4;
    opts.max_subcompactions = 4;
    opts.level_compaction_dynamic_level_bytes = true;
    opts.prefix_extractor = NewFixedPrefixExtractor(4);

    auto opened = Database::Open(opts, dir);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    Database db = std::move(*opened);

    auto make_key = [](std::size_t idx) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "p%02u:k%03u", static_cast<unsigned>(idx / 16U),
                      static_cast<unsigned>(idx % 16U));
        return std::string(buf);
    };

    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;

    for (std::size_t w = 0; w < 4; ++w) {
        writers.emplace_back([&, w] {
            std::mt19937_64 rng(0x1000ULL + w * 97ULL);
            for (std::size_t step = 0; step < 80 && !failed.load(std::memory_order_relaxed); ++step) {
                const std::string k1 = make_key(rng() % 64U);
                const std::string k2 = make_key(rng() % 64U);
                const std::uint64_t kind = rng() % 5U;
                Status s;
                if (kind <= 1) {
                    s = db.Put(AsBytes(k1), AsBytes(std::string(128, static_cast<char>('a' + (w + step) % 26))));
                } else if (kind == 2) {
                    s = db.Delete(AsBytes(k1));
                } else if (kind == 3) {
                    s = db.DeleteRange(AsBytes(k1), AsBytes(k2));
                } else {
                    WriteBatch wb;
                    s = wb.DeleteRange(AsBytes(k1), AsBytes(k2));
                    if (s.has_value()) {
                        s = wb.Put(AsBytes(k1), AsBytes("batch_v_" + std::to_string(step)));
                    }
                    if (s.has_value()) {
                        s = db.WriteExclusive(wb);
                    }
                }
                if (!s.has_value()) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                if (w == 0 && step % 25U == 24U) {
                    if (!db.Flush().has_value()) {
                        failed.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
                if (w == 1 && step % 40U == 39U) {
                    if (!db.CompactRange(std::nullopt, std::nullopt).has_value()) {
                        failed.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
            }
        });
    }

    for (std::size_t r = 0; r < 4; ++r) {
        readers.emplace_back([&, r] {
            std::mt19937_64 rng(0x9000ULL + r * 131ULL);
            while (!stop.load(std::memory_order_acquire) && !failed.load(std::memory_order_relaxed)) {
                auto snap = db.GetSnapshot();
                if (!snap.has_value()) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                ReadOptions ro;
                ro.snapshot = &*snap;
                ro.fill_cache = (r % 2U == 0U);
                ro.readahead_size = (r % 2U == 0U) ? 0U : 8192U;

                auto it = db.NewIterator(ro);
                if (!it.has_value() || !it->SeekToFirst().has_value()) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                std::vector<std::pair<std::string, std::string>> fwd;
                while (it->valid()) {
                    fwd.emplace_back(std::string(AsStringView(it->key())),
                                     std::string(AsStringView(it->value())));
                    if (!it->Next().has_value()) {
                        failed.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
                if (failed.load(std::memory_order_relaxed) || !it->SeekToLast().has_value()) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                std::vector<std::pair<std::string, std::string>> rev;
                while (it->valid()) {
                    rev.emplace_back(std::string(AsStringView(it->key())),
                                     std::string(AsStringView(it->value())));
                    if (!it->Prev().has_value()) {
                        failed.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
                std::ranges::reverse(rev);
                if (fwd != rev) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                // Spot-check MultiGet at the exact same snapshot against the snapshot scan!
                const std::string probe_k = make_key(rng() % 64U);
                const std::array<ByteView, 1> probe{AsBytes(probe_k)};
                const auto mg = db.MultiGet(probe, {.read_options = ro, .max_concurrency = 2});
                if (!mg.has_value() || mg->size() != 1U || !(*mg)[0].has_value()) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                const auto found = std::ranges::find_if(
                    fwd, [&](const auto& kv) { return kv.first == probe_k; });
                if (((*mg)[0]->has_value()) != (found != fwd.end()) ||
                    (found != fwd.end() && AsStringView(**(*mg)[0]) != found->second)) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
            }
        });
    }

    for (auto& t : writers) {
        t.join();
    }
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) {
        t.join();
    }
    EXPECT_FALSE(failed.load());
    ASSERT_TRUE(db.Close().has_value());
}

}  // namespace
}  // namespace modern_leveldb::stress
