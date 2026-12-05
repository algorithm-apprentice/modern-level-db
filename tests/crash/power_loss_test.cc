#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine/database.h"
#include "format/write_batch.h"
#include "support/crash_file_system.h"
#include "support/database_model.h"
#include "support/manual_clock.h"
#include "support/manual_executor.h"

namespace modern_leveldb {
namespace {

using test_support::Check;
using test_support::CrashFileSystem;
using test_support::CrashImage;
using test_support::Model;
using test_support::Take;

class CrashDatabase final {
public:
    explicit CrashDatabase(const CrashImage& image = {}) : file_system(image) {}
    ~CrashDatabase() { Close(); }

    Status Open(bool create, BlockCompression compression = BlockCompression::None,
                std::uint64_t max_manifest_file_size = DefaultMaxManifestFileSize,
                std::size_t max_write_buffer_number = 2,
                FilterLayout filter_layout = FilterLayout::BlockBased) {
        DatabaseEngineOptions options;
        options.file_system = &file_system;
        options.executor = &executor;
        options.clock = &clock;
        options.create_if_missing = create;
        options.memtable_size_threshold = 64 * 1024;
        options.max_manifest_file_size = max_manifest_file_size;
        options.max_write_buffer_number = max_write_buffer_number;
        options.table_options.compression = compression;
        if (filter_layout == FilterLayout::Ribbon) {
            options.table_options.filter_policy = BloomFilterPolicy(10);
            options.table_options.filter_layout = FilterLayout::Ribbon;
        }
        auto opened = DatabaseEngine::Open(options, "db");
        if (!opened.has_value()) {
            return std::unexpected(opened.error());
        }
        database = std::move(*opened);
        return {};
    }
    void Close() {
        executor.RunAll();
        database.reset();
    }

    Model ReadAll() {
        auto iterator = database->NewIterator();
        Check(iterator->SeekToFirst());
        Model model;
        while (iterator->valid()) {
            const bool inserted =
                model.emplace(AsStringView(iterator->key()), AsStringView(iterator->value()))
                    .second;
            if (!inserted || model.size() > 32) {
                throw std::runtime_error("recovered iterator repeats keys");
            }
            Check(iterator->Next());
        }
        return model;
    }

    CrashFileSystem file_system;
    test_support::ManualExecutor executor;
    test_support::ManualClock clock;
    std::unique_ptr<DatabaseEngine> database;
};

TEST(CrashFileSystemTest, SyncingNamesDoesNotSyncBytesAndFlushDoesNotPersist) {
    CrashFileSystem fs;
    Check(fs.CreateDir("db"));
    Check(fs.SyncDirectory("."));
    auto file = Take(fs.OpenWritable("db/data"));
    Check(file->Append(AsBytes("first")));
    Check(fs.SyncDirectory("db"));
    EXPECT_TRUE(fs.DurableImage().files.at("db/data").empty());
    Check(file->Sync());
    Check(file->Append(AsBytes("second")));
    Check(file->Flush());
    Check(file->Close());
    EXPECT_EQ(AsStringView(fs.DurableImage().files.at("db/data")), "first");
}

TEST(CrashFileSystemTest, UnsyncedReplacementAndRemovalPreserveDurableNames) {
    CrashFileSystem fs;
    Check(fs.CreateDir("db"));
    Check(fs.SyncDirectory("."));
    auto original = Take(fs.OpenWritable("db/CURRENT"));
    Check(original->Append(AsBytes("old")));
    Check(original->Sync());
    Check(original->Close());
    Check(fs.SyncDirectory("db"));

    auto replacement = Take(fs.OpenWritable("db/new"));
    Check(replacement->Append(AsBytes("new")));
    Check(replacement->Sync());
    Check(replacement->Close());
    Check(fs.RenameFile("db/new", "db/CURRENT"));
    EXPECT_EQ(AsStringView(fs.DurableImage().files.at("db/CURRENT")), "old");
    Check(fs.SyncDirectory("db"));
    EXPECT_EQ(AsStringView(fs.DurableImage().files.at("db/CURRENT")), "new");
    Check(fs.RemoveFile("db/CURRENT"));
    EXPECT_TRUE(fs.DurableImage().files.contains("db/CURRENT"));
    Check(fs.SyncDirectory("db"));
    EXPECT_FALSE(fs.DurableImage().files.contains("db/CURRENT"));
}

TEST(CrashFileSystemTest, PowerLossFreezesLaterSyncAndCleanup) {
    CrashFileSystem fs;
    Check(fs.CreateDir("db"));
    Check(fs.SyncDirectory("."));
    auto file = Take(fs.OpenWritable("db/data"));
    Check(file->Append(AsBytes("unsynced")));
    fs.CrashAt(fs.mutation_count());
    EXPECT_FALSE(file->Sync().has_value());
    EXPECT_TRUE(fs.crashed());
    EXPECT_FALSE(fs.SyncDirectory("db").has_value());
    EXPECT_FALSE(file->Close().has_value());
    EXPECT_TRUE(fs.DurableImage().files.empty());
}

CrashImage Baseline() {
    CrashDatabase base;
    Check(base.Open(true));
    EncodedWriteBatch batch;
    batch.Put(AsBytes("baseline"), AsBytes("durable"));
    Check(base.database->Write(batch, true));
    base.Close();
    return base.file_system.DurableImage();
}

struct Outcome {
    // Durable acknowledged prefix is mandatory; an in-flight or unsynced batch
    // may also survive, but only as a whole model state, never a partial batch.
    CrashImage image;
    std::vector<Model> possible{{{"baseline", "durable"}}};
    std::size_t acknowledged = 0;
    std::size_t mutations = 0;
    bool crashed = false;
};

Outcome RunCrashTrace(const CrashImage& base, BlockCompression compression,
                      std::optional<std::size_t> cut) {
    CrashDatabase run(base);
    run.file_system.CrashAt(cut);
    Outcome outcome;
    const Status opened = run.Open(false, compression);
    if (opened.has_value()) {
        for (unsigned batch_index = 0; batch_index < 8; ++batch_index) {
            const std::string value(40 * 1024, static_cast<char>('a' + batch_index));
            EncodedWriteBatch batch;
            batch.Put(AsBytes("a"), AsBytes(value));
            batch.Put(AsBytes("b"), AsBytes(value));
            const std::string marker = "batch/" + std::to_string(batch_index);
            batch.Put(AsBytes(marker), AsBytes("committed"));
            Model next = outcome.possible.back();
            next["a"] = value;
            next["b"] = value;
            next[marker] = "committed";
            if (batch_index % 2 == 0) {
                batch.Delete(AsBytes("baseline"));
                next.erase("baseline");
            } else {
                batch.Put(AsBytes("baseline"), AsBytes("durable"));
                next["baseline"] = "durable";
            }
            outcome.possible.push_back(std::move(next));
            const bool sync = batch_index != 7;
            const Status written = run.database->Write(batch, sync);
            if (!written.has_value()) {
                if (!run.file_system.crashed()) {
                    Check(written);
                }
                break;
            }
            if (sync) {
                outcome.acknowledged = outcome.possible.size() - 1;
            }
            run.executor.RunAll();
            if (run.file_system.crashed()) {
                break;
            }
            Check(run.database->WaitForBackgroundWork());
        }
    } else if (!run.file_system.crashed()) {
        Check(opened);
    }
    run.Close();
    outcome.image = run.file_system.DurableImage();
    outcome.mutations = run.file_system.mutation_count();
    outcome.crashed = run.file_system.crashed();
    return outcome;
}

TEST(PowerLossTest, PreservesAcknowledgedBatchesAtEveryMutationBoundary) {
    const CrashImage base = Baseline();
    for (const BlockCompression compression :
         {BlockCompression::None, BlockCompression::Snappy, BlockCompression::Zstd}) {
        const Outcome complete = RunCrashTrace(base, compression, std::nullopt);
        ASSERT_FALSE(complete.crashed);
        ASSERT_EQ(complete.possible.size(), 9U);
        ASSERT_EQ(complete.acknowledged, 7U);
        ASSERT_GT(complete.mutations, 100U);
        for (std::size_t cut = 0; cut <= complete.mutations; ++cut) {
            SCOPED_TRACE(testing::Message()
                         << "compression=" << static_cast<int>(compression) << " mutation=" << cut);
            const Outcome stopped = RunCrashTrace(base, compression, cut);
            EXPECT_EQ(stopped.crashed, cut < complete.mutations);
            CrashDatabase recovered(stopped.image);
            Check(recovered.Open(false));
            const Model actual = recovered.ReadAll();
            bool matched = false;
            // Compare against every allowed whole-batch prefix, not only the
            // acknowledged one: lost acknowledgment does not imply lost WAL bytes.
            for (std::size_t state = stopped.acknowledged; state < stopped.possible.size();
                 ++state) {
                matched = matched || actual == stopped.possible[state];
            }
            EXPECT_TRUE(matched)
                << "recovery lost an acknowledged batch or exposed a partial batch";
        }
    }
}

TEST(PowerLossTest, RecoversEveryPrefixOfAnUnsyncedFinalWalBatchAtomically) {
    CrashDatabase writer;
    Check(writer.Open(true));
    EncodedWriteBatch baseline;
    baseline.Put(AsBytes("baseline"), AsBytes("durable"));
    Check(writer.database->Write(baseline, true));
    const CrashImage durable = writer.file_system.DurableImage();
    std::optional<std::filesystem::path> log;
    for (const auto& [path, bytes] : durable.files) {
        static_cast<void>(bytes);
        if (path.extension() == ".log") {
            ASSERT_FALSE(log.has_value());
            log = path;
        }
    }
    ASSERT_TRUE(log.has_value());
    const std::size_t prefix = durable.files.at(*log).size();
    EncodedWriteBatch pending;
    pending.Put(AsBytes("a"), AsBytes("pending"));
    pending.Put(AsBytes("b"), AsBytes("pending"));
    Check(writer.database->Write(pending, false));
    const auto complete = writer.file_system.Contents(*log).value();
    writer.Close();
    ASSERT_GT(complete.size(), prefix);

    for (std::size_t length = prefix; length <= complete.size(); ++length) {
        SCOPED_TRACE(length - prefix);
        CrashImage image = durable;
        image.files[*log].assign(complete.begin(),
                                 complete.begin() + static_cast<std::ptrdiff_t>(length));
        CrashDatabase recovered(image);
        Check(recovered.Open(false));
        Model expected{{"baseline", "durable"}};
        if (length == complete.size()) {
            expected["a"] = "pending";
            expected["b"] = "pending";
        }
        EXPECT_EQ(recovered.ReadAll(), expected);
    }
}

Outcome RunRotatedMultiBufferCrashTrace(const CrashImage& base, std::optional<std::size_t> cut) {
    CrashDatabase run(base);
    run.file_system.CrashAt(cut);
    Outcome outcome;
    // Rotate MANIFEST on every edit after the first and allow 3 queued immutables
    // before draining them FIFO so power-loss cuts test both MANIFEST CURRENT swaps
    // and multi-WAL log_number advancement.
    const Status opened = run.Open(false, BlockCompression::None, 1, 4);
    if (opened.has_value()) {
        for (unsigned batch_index = 0; batch_index < 6; ++batch_index) {
            const std::string value(40 * 1024, static_cast<char>('m' + batch_index));
            EncodedWriteBatch batch;
            batch.Put(AsBytes("a"), AsBytes(value));
            batch.Put(AsBytes("b"), AsBytes(value));
            const std::string marker = "rot/" + std::to_string(batch_index);
            batch.Put(AsBytes(marker), AsBytes("committed"));
            Model next = outcome.possible.back();
            next["a"] = value;
            next["b"] = value;
            next[marker] = "committed";
            outcome.possible.push_back(std::move(next));
            const Status written = run.database->Write(batch, true);
            if (!written.has_value()) {
                if (!run.file_system.crashed()) {
                    Check(written);
                }
                break;
            }
            outcome.acknowledged = outcome.possible.size() - 1;
            // Let immutables accumulate across batches 0..2, then drain FIFO on 3..5.
            if (batch_index >= 3) {
                run.executor.RunAll();
                if (run.file_system.crashed()) {
                    break;
                }
                Check(run.database->WaitForBackgroundWork());
            }
        }
        if (!run.file_system.crashed()) {
            run.executor.RunAll();
            if (!run.file_system.crashed()) {
                Check(run.database->WaitForBackgroundWork());
            }
        }
    } else if (!run.file_system.crashed()) {
        Check(opened);
    }
    run.Close();
    outcome.image = run.file_system.DurableImage();
    outcome.mutations = run.file_system.mutation_count();
    outcome.crashed = run.file_system.crashed();
    return outcome;
}

std::optional<std::uint64_t> LatestManifestNumber(const CrashImage& image) {
    std::optional<std::uint64_t> latest;
    for (const auto& [path, bytes] : image.files) {
        static_cast<void>(bytes);
        const std::string name = path.filename().string();
        if (name.starts_with("MANIFEST-")) {
            const std::uint64_t number = std::stoull(name.substr(9));
            if (!latest.has_value() || number > *latest) {
                latest = number;
            }
        }
    }
    return latest;
}

TEST(PowerLossTest, ManifestRotationAndQueuedImmutablesPreserveAcknowledgedBatchesAtEveryCut) {
    const CrashImage base = Baseline();
    CrashDatabase post_open_check(base);
    Check(post_open_check.Open(false, BlockCompression::None, 1, 4));
    const auto post_open_manifest = LatestManifestNumber(post_open_check.file_system.DurableImage());
    ASSERT_TRUE(post_open_manifest.has_value());
    post_open_check.Close();

    const Outcome complete = RunRotatedMultiBufferCrashTrace(base, std::nullopt);
    ASSERT_FALSE(complete.crashed);
    ASSERT_EQ(complete.possible.size(), 7U);
    ASSERT_EQ(complete.acknowledged, 6U);
    ASSERT_GT(complete.mutations, 50U);

    // Verify runtime size-triggered MANIFEST rotation advanced strictly past the
    // manifest installed by Open()/recovery.
    const auto final_manifest = LatestManifestNumber(complete.image);
    ASSERT_TRUE(final_manifest.has_value());
    EXPECT_GT(*final_manifest, *post_open_manifest);

    for (std::size_t cut = 0; cut <= complete.mutations; ++cut) {
        SCOPED_TRACE(testing::Message() << "mutation=" << cut);
        const Outcome stopped = RunRotatedMultiBufferCrashTrace(base, cut);
        EXPECT_EQ(stopped.crashed, cut < complete.mutations);
        CrashDatabase recovered(stopped.image);
        Check(recovered.Open(false));
        const Model actual = recovered.ReadAll();
        bool matched = false;
        for (std::size_t state = stopped.acknowledged; state < stopped.possible.size(); ++state) {
            matched = matched || actual == stopped.possible[state];
        }
        EXPECT_TRUE(matched)
            << "recovery across MANIFEST rotation / FIFO immutable flush lost an acknowledged batch";
    }
}

Outcome RunDeleteRangeRibbonCrashTrace(const CrashImage& base, std::optional<std::size_t> cut) {
    CrashDatabase run(base);
    run.file_system.CrashAt(cut);
    Outcome outcome;
    const Status opened =
        run.Open(false, BlockCompression::Snappy, DefaultMaxManifestFileSize, 4, FilterLayout::Ribbon);
    if (opened.has_value()) {
        // Step 0: Seed keys k0..k9 with large values to trigger Ribbon SSTable flush.
        {
            EncodedWriteBatch b;
            Model next = outcome.possible.back();
            for (int i = 0; i < 10; ++i) {
                const std::string key = "k" + std::to_string(i);
                const std::string val(8 * 1024, static_cast<char>('a' + i));
                b.Put(AsBytes(key), AsBytes(val));
                next[key] = val;
            }
            outcome.possible.push_back(std::move(next));
            const Status written = run.database->Write(b, true);
            if (!written.has_value()) {
                if (!run.file_system.crashed()) {
                    Check(written);
                }
                goto finish;
            }
            outcome.acknowledged = outcome.possible.size() - 1;
            run.executor.RunAll();
            if (run.file_system.crashed()) {
                goto finish;
            }
            Check(run.database->WaitForBackgroundWork());
        }

        // Step 1: Atomic DeleteRange [k2, k8) + Put k5 resurrection (padded >64 KiB to rotate
        // MemTable and flush into a Ribbon SSTable with `"modern_leveldb.range_del"`!).
        {
            const std::string res_val(66 * 1024, 'r');
            EncodedWriteBatch b;
            b.DeleteRange(AsBytes("k2"), AsBytes("k8"));
            b.Put(AsBytes("k5"), AsBytes(res_val));
            Model next = outcome.possible.back();
            next.erase(next.lower_bound("k2"), next.lower_bound("k8"));
            next["k5"] = res_val;
            outcome.possible.push_back(std::move(next));
            const Status written = run.database->Write(b, true);
            if (!written.has_value()) {
                if (!run.file_system.crashed()) {
                    Check(written);
                }
                goto finish;
            }
            outcome.acknowledged = outcome.possible.size() - 1;
            run.executor.RunAll();
            if (run.file_system.crashed()) {
                goto finish;
            }
            Check(run.database->WaitForBackgroundWork());
        }

        // Step 2: Range-tombstone-only DeleteRange [k6, k9) in WAL, followed by additional
        // overlapping flushes to trigger L0 -> L1 compaction across Ribbon + range_del tables!
        {
            EncodedWriteBatch b;
            b.DeleteRange(AsBytes("k6"), AsBytes("k9"));
            Model next = outcome.possible.back();
            next.erase(next.lower_bound("k6"), next.lower_bound("k9"));
            outcome.possible.push_back(std::move(next));
            const Status written = run.database->Write(b, true);
            if (!written.has_value()) {
                if (!run.file_system.crashed()) {
                    Check(written);
                }
                goto finish;
            }
            outcome.acknowledged = outcome.possible.size() - 1;
            // Write enough overlapping updates to rotate & trigger L0 compaction on ManualExecutor.
            for (int round = 0; round < 3; ++round) {
                const std::string pad(66 * 1024, static_cast<char>('x' + round));
                EncodedWriteBatch rot;
                rot.Put(AsBytes("k0"), AsBytes(pad));
                Model m2 = outcome.possible.back();
                m2["k0"] = pad;
                outcome.possible.push_back(std::move(m2));
                const Status rw = run.database->Write(rot, true);
                if (!rw.has_value()) {
                    if (!run.file_system.crashed()) {
                        Check(rw);
                    }
                    goto finish;
                }
                outcome.acknowledged = outcome.possible.size() - 1;
                run.executor.RunAll();
                if (run.file_system.crashed()) {
                    goto finish;
                }
                Check(run.database->WaitForBackgroundWork());
            }
        }
    } else if (!run.file_system.crashed()) {
        Check(opened);
    }
finish:
    run.Close();
    outcome.image = run.file_system.DurableImage();
    outcome.mutations = run.file_system.mutation_count();
    outcome.crashed = run.file_system.crashed();
    return outcome;
}

TEST(PowerLossTest, DeleteRangeAndRibbonTablesPreserveAcknowledgedBatchesAtEveryCut) {
    const CrashImage base = Baseline();
    const Outcome complete = RunDeleteRangeRibbonCrashTrace(base, std::nullopt);
    ASSERT_FALSE(complete.crashed);
    ASSERT_EQ(complete.possible.size(), 7U);
    ASSERT_EQ(complete.acknowledged, 6U);
    ASSERT_GT(complete.mutations, 20U);

    for (std::size_t cut = 0; cut <= complete.mutations; ++cut) {
        SCOPED_TRACE(testing::Message() << "mutation=" << cut);
        const Outcome stopped = RunDeleteRangeRibbonCrashTrace(base, cut);
        EXPECT_EQ(stopped.crashed, cut < complete.mutations);
        CrashDatabase recovered(stopped.image);
        Check(recovered.Open(false, BlockCompression::Snappy, DefaultMaxManifestFileSize, 4,
                             FilterLayout::Ribbon));
        const Model actual = recovered.ReadAll();
        bool matched = false;
        for (std::size_t state = stopped.acknowledged; state < stopped.possible.size(); ++state) {
            if (actual == stopped.possible[state]) {
                matched = true;
                // Also confirm Ribbon-filtered point Get agrees with the recovered scan!
                std::vector<std::byte> val;
                for (int i = 0; i < 10; ++i) {
                    const std::string key = "k" + std::to_string(i);
                    const auto got = recovered.database->Get(AsBytes(key), val);
                    ASSERT_TRUE(got.has_value());
                    const auto it = actual.find(key);
                    EXPECT_EQ(*got, it != actual.end());
                    if (it != actual.end()) {
                        EXPECT_EQ(AsStringView(val), it->second);
                    }
                }
                break;
            }
        }
        EXPECT_TRUE(matched)
            << "power-loss recovery across DeleteRange + Ribbon SSTable lost or resurrected data";
    }
}

}  // namespace
}  // namespace modern_leveldb
