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

TEST(DatabaseModelTest, MatchesModelWithDeleteRangeRibbonReadaheadAndRepair) {
    for (const bool dynamic_levels : {false, true}) {
        for (const BloomFilterLayout layout :
             {BloomFilterLayout::Ribbon, BloomFilterLayout::FullTable}) {
            SCOPED_TRACE(testing::Message()
                         << (dynamic_levels ? "dynamic" : "static") << "/"
                         << (layout == BloomFilterLayout::Ribbon ? "ribbon" : "full"));
            test_support::TemporaryDirectory directory;
            auto cache = CreateBlockCacheWithOptions(
                {.capacity = 256 * 1024, .policy = BlockCachePolicy::Clock});
            ASSERT_TRUE(cache.has_value());

            Options options;
            options.create_if_missing = true;
#if defined(_WIN32)
            options.allow_weak_namespace_durability = true;
#endif
            options.allow_mmap_reads = false;
            options.write_buffer_size = 64 * 1024;
            options.block_size = 1024;
            options.compression = Compression::Snappy;
            options.bloom_bits_per_key = 10;
            options.bloom_filter_layout = layout;
            options.block_cache = std::move(*cache);
            options.cache_index_and_filter_blocks = true;
            options.max_subcompactions = 4;
            options.max_write_buffer_number = 4;
            options.prefix_extractor = NewFixedPrefixExtractor(4);
            options.level_compaction_dynamic_level_bytes = dynamic_levels;

            auto opened = Database::Open(options, directory.path());
            ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
            std::optional<Database> db(std::move(*opened));

            test_support::Model model;
            std::array<std::optional<Snapshot>, 2> snaps;
            std::array<test_support::Model, 2> snap_models;
            std::mt19937_64 rng(dynamic_levels ? 0x91a7ULL : 0x42c3ULL);

            auto make_key = [](std::uint64_t idx) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "p%02u:k%03u", static_cast<unsigned>(idx / 16U),
                              static_cast<unsigned>(idx % 16U));
                return std::string(buf);
            };
            auto verify_view = [&](const Snapshot* snap, const test_support::Model& expected,
                                   std::size_t readahead_size) {
                ReadOptions ro;
                ro.snapshot = snap;
                ro.fill_cache = false;
                ro.readahead_size = readahead_size;

                // Forward & reverse full scans must match exact model.
                auto it = db->NewIterator(ro);
                ASSERT_TRUE(it.has_value());
                ASSERT_TRUE(it->SeekToFirst().has_value());
                test_support::Entries fwd;
                while (it->valid()) {
                    fwd.emplace_back(std::string(AsStringView(it->key())),
                                     std::string(AsStringView(it->value())));
                    ASSERT_TRUE(it->Next().has_value());
                }
                EXPECT_EQ(fwd, test_support::ExpectedEntries(expected, false));

                ASSERT_TRUE(it->SeekToLast().has_value());
                test_support::Entries rev;
                while (it->valid()) {
                    rev.emplace_back(std::string(AsStringView(it->key())),
                                     std::string(AsStringView(it->value())));
                    ASSERT_TRUE(it->Prev().has_value());
                }
                EXPECT_EQ(rev, test_support::ExpectedEntries(expected, true));
            };

            for (std::size_t step = 0; step < 260; ++step) {
                const std::uint64_t op = rng() % 12U;
                const std::string k1 = make_key(rng() % 64U);
                const std::string k2 = make_key(rng() % 64U);
                if (op <= 3) {
                    const std::string val(static_cast<std::size_t>((rng() % 512U) + 16U),
                                          static_cast<char>('a' + (step % 26U)));
                    ASSERT_TRUE(db->Put(AsBytes(k1), AsBytes(val)).has_value());
                    model[k1] = val;
                } else if (op == 4) {
                    ASSERT_TRUE(db->Delete(AsBytes(k1)).has_value());
                    model.erase(k1);
                } else if (op == 5 || op == 6) {
                    // Half-open DeleteRange (including inverted/empty no-ops).
                    ASSERT_TRUE(db->DeleteRange(AsBytes(k1), AsBytes(k2)).has_value());
                    if (k1 < k2) {
                        model.erase(model.lower_bound(k1), model.lower_bound(k2));
                    }
                } else if (op == 7) {
                    // Atomic WriteBatch mixing DeleteRange + Put resurrection + Delete.
                    WriteBatch wb;
                    const std::string val = "res_" + std::to_string(step);
                    ASSERT_TRUE(wb.DeleteRange(AsBytes(k1), AsBytes(k2)).has_value());
                    ASSERT_TRUE(wb.Put(AsBytes(k1), AsBytes(val)).has_value());
                    ASSERT_TRUE(wb.Delete(AsBytes(k2)).has_value());
                    ASSERT_TRUE(db->Write(wb, {.sync = (step % 11U == 0U)}).has_value());
                    if (k1 < k2) {
                        model.erase(model.lower_bound(k1), model.lower_bound(k2));
                    }
                    model[k1] = val;
                    model.erase(k2);
                } else if (op == 8) {
                    const std::size_t slot = step % 2U;
                    snaps[slot].reset();
                    auto s = db->GetSnapshot();
                    ASSERT_TRUE(s.has_value());
                    snaps[slot].emplace(std::move(*s));
                    snap_models[slot] = model;
                } else if (op == 9) {
                    if (step % 2U == 0U) {
                        ASSERT_TRUE(db->Flush().has_value());
                    } else {
                        ASSERT_TRUE(db->CompactRange(std::nullopt, std::nullopt).has_value());
                    }
                } else if (op == 10) {
                    // Point Get + MultiGet + bounded/prefix scan + full scan with readahead.
                    std::vector<std::string> probe_strs{k1, k2, make_key(0), make_key(63)};
                    std::vector<ByteView> probe_views;
                    for (const auto& s : probe_strs) {
                        probe_views.push_back(AsBytes(s));
                    }
                    const auto mg = db->MultiGet(probe_views, {.max_concurrency = 4});
                    ASSERT_TRUE(mg.has_value());
                    for (std::size_t i = 0; i < probe_strs.size(); ++i) {
                        ASSERT_TRUE((*mg)[i].has_value());
                        const auto it_m = model.find(probe_strs[i]);
                        EXPECT_EQ((*mg)[i]->has_value(), it_m != model.end());
                        if (it_m != model.end()) {
                            EXPECT_EQ(AsStringView(**(*mg)[i]), it_m->second);
                        }
                    }
                    verify_view(nullptr, model, (step % 2U == 0U) ? 0U : 8192U);
                    for (std::size_t slot = 0; slot < 2; ++slot) {
                        if (snaps[slot].has_value()) {
                            verify_view(&*snaps[slot], snap_models[slot], 0U);
                        }
                    }
                } else {
                    // Close & reopen mid-workload!
                    snaps[0].reset();
                    snaps[1].reset();
                    ASSERT_TRUE(db->Close().has_value());
                    db.reset();
                    Options reopen_opts = options;
                    reopen_opts.create_if_missing = false;
                    auto reopened = Database::Open(reopen_opts, directory.path());
                    ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
                    db.emplace(std::move(*reopened));
                    verify_view(nullptr, model, 8192U);
                }
            }

            snaps[0].reset();
            snaps[1].reset();
            verify_view(nullptr, model, 0U);
            ASSERT_TRUE(db->Close().has_value());
            db.reset();

            // Simulate metadata loss (remove CURRENT), repair offline, and verify DeleteRange
            // tombstones + Ribbon SSTables survived RepairDatabase with zero resurrection!
            ASSERT_TRUE(std::filesystem::remove(directory.path() / "CURRENT"));
            Options repair_opts = options;
            repair_opts.create_if_missing = false;
            ASSERT_TRUE(RepairDatabase(repair_opts, directory.path()).has_value());
            auto after_repair = Database::Open(repair_opts, directory.path());
            ASSERT_TRUE(after_repair.has_value()) << after_repair.error().ToString();
            db.emplace(std::move(*after_repair));
            verify_view(nullptr, model, 8192U);
            ASSERT_TRUE(db->Close().has_value());
        }
    }
}

}  // namespace
}  // namespace modern_leveldb
