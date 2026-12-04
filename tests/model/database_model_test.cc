#include "support/database_model.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/block_cache.h"
#include "support/temporary_directory.h"

namespace modern_leveldb {
namespace {

TEST(DatabaseModelTest, MatchesSeededBinarySnapshotTraces) {
    for (const Compression compression :
         {Compression::None, Compression::Snappy, Compression::Zstd}) {
        for (const std::uint64_t seed : {1U, 17U, 301U}) {
            SCOPED_TRACE(testing::Message() << "compression=" << static_cast<int>(compression));
            test_support::TemporaryDirectory directory;
            Options options;
            options.create_if_missing = true;
#if defined(_WIN32)
            options.allow_weak_namespace_durability = true;
#endif
            options.write_buffer_size = 64 * 1024;
            options.compression = compression;
            options.bloom_bits_per_key = 10;
            test_support::ModernClient database(directory.path(), options);
            const test_support::Model expected = test_support::RunModel(seed, 250, database);
            database.Reopen();
            EXPECT_EQ(database.Scan(false), test_support::ExpectedEntries(expected, false));
        }
    }
}

TEST(DatabaseModelTest, MatchesModelWithPhase5FeaturesAndRepair) {
    for (const bool dynamic_levels : {false, true}) {
        SCOPED_TRACE(dynamic_levels ? "dynamic-levels" : "static-levels");
        test_support::TemporaryDirectory directory;
        auto cache = CreateBlockCacheWithOptions(
            {.capacity = 256 * 1024, .policy = BlockCachePolicy::Clock});
        ASSERT_TRUE(cache.has_value());

        Options options;
        options.create_if_missing = true;
#if defined(_WIN32)
        options.allow_weak_namespace_durability = true;
#endif
        options.write_buffer_size = 64 * 1024;
        options.compression = Compression::Snappy;
        options.bloom_bits_per_key = 10;
        options.block_cache = std::move(*cache);
        options.cache_index_and_filter_blocks = true;
        options.max_subcompactions = 4;
        options.prefix_extractor = NewFixedPrefixExtractor(4);
        options.level_compaction_dynamic_level_bytes = dynamic_levels;
        options.background_write_rate_bytes_per_sec = 64ULL << 20U;

        test_support::Model expected;
        {
            test_support::ModernClient client(directory.path(), options);
            expected = test_support::RunModel(dynamic_levels ? 701U : 509U, 200, client);
            client.Reopen();
            EXPECT_EQ(client.Scan(false), test_support::ExpectedEntries(expected, false));
        }

        // Verify MultiGet, prefix-pruned + bounded iterators, GetApproximateSizes, and CompactRange
        // against the model on the native database.
        options.create_if_missing = false;
        {
            auto opened = Database::Open(options, directory.path());
            ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
            Database db = std::move(*opened);

            std::vector<std::string> probe_keys;
            probe_keys.reserve(34);
            for (std::uint64_t k = 0; k < 32; ++k) {
                probe_keys.push_back(test_support::ModelKey(k));
            }
            probe_keys.push_back("miss_prefix_1");
            probe_keys.push_back("zzzz_missing");
            std::vector<ByteView> views;
            views.reserve(probe_keys.size());
            for (const std::string& key : probe_keys) {
                views.push_back(AsBytes(key));
            }
            const auto batch = db.MultiGet(views, {.max_concurrency = 4});
            ASSERT_TRUE(batch.has_value()) << batch.error().ToString();
            ASSERT_EQ(batch->size(), probe_keys.size());
            for (std::size_t i = 0; i < probe_keys.size(); ++i) {
                ASSERT_TRUE((*batch)[i].has_value());
                const auto found = expected.find(probe_keys[i]);
                if (found == expected.end()) {
                    EXPECT_FALSE((*batch)[i]->has_value());
                } else {
                    ASSERT_TRUE((*batch)[i]->has_value());
                    EXPECT_EQ(AsStringView(**(*batch)[i]), found->second);
                }
            }

            // Prefix-pruned scan on "key\0" matches all model entries; missing prefix yields empty.
            {
                const std::string model_prefix("key\0", 4);
                ReadOptions pref_opts;
                pref_opts.prefix_same_as_start = true;
                auto it = db.NewIterator(pref_opts);
                ASSERT_TRUE(it.has_value());
                ASSERT_TRUE(it->Seek(AsBytes(model_prefix)).has_value());
                test_support::Entries scanned;
                while (it->valid()) {
                    scanned.emplace_back(std::string(AsStringView(it->key())),
                                         std::string(AsStringView(it->value())));
                    ASSERT_TRUE(it->Next().has_value());
                }
                EXPECT_EQ(scanned, test_support::ExpectedEntries(expected, false));

                ASSERT_TRUE(it->Seek(AsBytes("miss_prefix_1")).has_value());
                EXPECT_FALSE(it->valid());
            }

            // Bounded range scan [key\0\x05, key\0\x12) matches exact subset of model.
            {
                const std::string lo = test_support::ModelKey(5);
                const std::string hi = test_support::ModelKey(18);
                ReadOptions bound_opts;
                bound_opts.iterate_lower_bound = AsBytes(lo);
                bound_opts.iterate_upper_bound = AsBytes(hi);
                auto it = db.NewIterator(bound_opts);
                ASSERT_TRUE(it.has_value());
                ASSERT_TRUE(it->SeekToFirst().has_value());
                test_support::Entries actual_sub;
                while (it->valid()) {
                    actual_sub.emplace_back(std::string(AsStringView(it->key())),
                                            std::string(AsStringView(it->value())));
                    ASSERT_TRUE(it->Next().has_value());
                }
                test_support::Entries expected_sub;
                for (const auto& [k, v] : expected) {
                    if (k >= lo && k < hi) {
                        expected_sub.emplace_back(k, v);
                    }
                }
                EXPECT_EQ(actual_sub, expected_sub);
            }

            // CompactRange + monotonic GetApproximateSizes.
            ASSERT_TRUE(db.CompactRange(std::nullopt, std::nullopt).has_value());
            const std::string lo = test_support::ModelKey(0);
            const std::string mid = test_support::ModelKey(16);
            const std::string hi = "zzzz";
            const std::array<KeyRange, 3> ranges{{
                {.start = AsBytes(hi), .limit = AsBytes(lo)},
                {.start = AsBytes(lo), .limit = AsBytes(mid)},
                {.start = AsBytes(lo), .limit = AsBytes(hi)},
            }};
            const auto sizes = db.GetApproximateSizes(ranges);
            ASSERT_TRUE(sizes.has_value()) << sizes.error().ToString();
            ASSERT_EQ(sizes->size(), 3U);
            EXPECT_EQ((*sizes)[0], 0U);
            EXPECT_GE((*sizes)[2], (*sizes)[1]);
            ASSERT_TRUE(db.Close().has_value());
        }

        // Simulate metadata loss (remove CURRENT), repair offline, reopen, and verify full model.
        ASSERT_TRUE(std::filesystem::remove(directory.path() / "CURRENT"));
        ASSERT_TRUE(RepairDatabase(options, directory.path()).has_value());
        test_support::ModernClient repaired(directory.path(), options);
        EXPECT_EQ(repaired.Scan(false), test_support::ExpectedEntries(expected, false));
    }
}

}  // namespace
}  // namespace modern_leveldb
