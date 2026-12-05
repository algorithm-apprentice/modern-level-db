#include <cstdio>
#include <latch>

#include "database_test_support.h"

namespace modern_leveldb {
namespace database_test {

class DatabaseSeekTest : public DatabaseTest {
protected:
    void FillLevels1And2(DatabaseEngine& database) {
        ASSERT_TRUE(Put(database, "z", "1").has_value());
        for (int i = 0; i < 2; ++i) {
            Fill(database, "a");
            ASSERT_TRUE(Put(database, "z", "2").has_value());
            ASSERT_TRUE(executor_.RunOne());
        }
        ASSERT_EQ(Levels(), "0 1 1 0 0 0 0");
    }

    // A read of a missing key between them searches the level-1 table and then
    // the level-2 table, which charges the level-1 table a seek.
    static void ReadPastTheLevel1Table(DatabaseEngine& database, int times) {
        for (int i = 0; i < times; ++i) {
            ASSERT_EQ(Get(database, "m"), "<none>");
        }
    }
};

TEST_F(DatabaseTest, ReadPinsSurviveMemtableFlushAndVersionInstall) {
    auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    ASSERT_TRUE(Flush(*database).has_value());
    const std::uint64_t table = Numbers(FileType::Table).front();
    database.reset();
    database = Open();

    Gate read;
    const std::string blocked_read = "read " + Numbered(table, ".ldb");
    read.Close([&](std::string_view operation) { return operation == blocked_read; });
    file_system_.SetOperationHook(std::ref(read));
    std::future<std::string> value =
        std::async(std::launch::async, [&] { return Get(*database, "a"); });
    read.WaitUntilReached();

    Fill(*database, "b");
    ASSERT_TRUE(Flush(*database).has_value());
    read.Open();
    ASSERT_EQ(value.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const std::string result = value.get();
    file_system_.SetOperationHook({});

    EXPECT_EQ(result, "1");
}

TEST_F(DatabaseTest, ReadPinKeepsAnExistingImmutableAliveWhileItsFlushCompletes) {
    BlockingComparator comparator;
    options_.comparator = &comparator;
    auto database = Open();
    Fill(*database, "immutable");
    ASSERT_TRUE(Put(*database, "current", "1").has_value());
    ASSERT_EQ(executor_.queued(), 1U);

    comparator.Close("immutable");
    std::future<std::string> value =
        std::async(std::launch::async, [&] { return Get(*database, "immutable"); });
    comparator.WaitUntilReached();

    const bool flushed = executor_.RunOne();
    comparator.Open();
    ASSERT_TRUE(flushed);
    ASSERT_EQ(value.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(value.get(), Large());
}

TEST_F(DatabaseTest, ReadPinsReleaseWhenATableReadThrows) {
    auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    ASSERT_TRUE(Flush(*database).has_value());
    database.reset();
    database = Open();

    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (operation.starts_with("read ") && operation.ends_with(".ldb")) {
            throw std::runtime_error("thrown");
        }
        return {};
    });
    std::vector<std::byte> value;
    EXPECT_THROW(static_cast<void>(database->Get(AsBytes("a"), value)), std::runtime_error);
    file_system_.SetOperationHook({});

    EXPECT_EQ(Get(*database, "a"), "1");
}

TEST_F(DatabaseTest, IteratesAcrossTheTablesAndBothMemtables) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "table").has_value());
    ASSERT_TRUE(Put(*database, "b", "table").has_value());
    ASSERT_TRUE(Flush(*database).has_value());
    ASSERT_TRUE(Put(*database, "c", "immutable").has_value());

    // The switch makes "c" immutable while its flush waits.
    std::optional<Status> flushed;
    std::thread flusher([&] { flushed = database->FlushMemTable(); });
    executor_.WaitForTask();
    ASSERT_TRUE(Put(*database, "d", "memtable").has_value());
    ASSERT_TRUE(Delete(*database, "a").has_value());

    EXPECT_EQ(Scan(*database), (std::vector<std::string>{"b=table", "c=immutable", "d=memtable"}));
    EXPECT_EQ(Get(*database, "c"), "immutable");
    // The flush waits for its table.
    EXPECT_FALSE(flushed.has_value());
    executor_.RunAll();
    flusher.join();
    EXPECT_TRUE(flushed->has_value());
    EXPECT_EQ(Scan(*database), (std::vector<std::string>{"b=table", "c=immutable", "d=memtable"}));
}

TEST_F(DatabaseTest, ReadsAtSnapshots) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    auto* first = database->GetSnapshot();
    auto* again = database->GetSnapshot();
    ASSERT_TRUE(Put(*database, "a", "2").has_value());
    ASSERT_TRUE(Delete(*database, "b").has_value());
    ASSERT_TRUE(Flush(*database).has_value());

    EXPECT_EQ(first->sequence(), again->sequence());
    EXPECT_EQ(Get(*database, "a", first->sequence()), "1");
    EXPECT_EQ(Get(*database, "b", first->sequence()), "1");
    EXPECT_EQ(Scan(*database, first->sequence()), (std::vector<std::string>{"a=1", "b=1"}));
    EXPECT_EQ(Get(*database, "a"), "2");
    EXPECT_EQ(Scan(*database), (std::vector<std::string>{"a=2"}));
    // Each acquisition is released on its own.
    database->ReleaseSnapshot(first);
    EXPECT_EQ(Get(*database, "a", again->sequence()), "1");
    database->ReleaseSnapshot(again);
}

TEST_F(DatabaseTest, PassesReadOptionsToTables) {
    BlockCache blocks(1 << 20);
    options_.block_cache = &blocks;
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    ASSERT_TRUE(Flush(*database).has_value());

    DatabaseEngineReadOptions uncached;
    uncached.fill_cache = false;
    std::vector<std::byte> value;
    ASSERT_TRUE(database->Get(AsBytes("a"), value, uncached).has_value());
    const std::unique_ptr<DbIterator> iterator = database->NewIterator(uncached);
    ASSERT_TRUE(iterator->SeekToFirst().has_value());
    EXPECT_EQ(blocks.total_charge(), 0U);
    EXPECT_EQ(Get(*database, "a"), "1");
    EXPECT_GT(blocks.total_charge(), 0U);
}

TEST_F(DatabaseTest, ReportsPublishedStateAndExplicitSnapshots) {
    const auto database = Open();
    Result<DatabaseEngineState> initial = database->GetState();
    ASSERT_TRUE(initial.has_value()) << initial.error().ToString();
    EXPECT_EQ(initial->last_sequence, 0U);
    EXPECT_EQ(initial->snapshot_count, 0U);
    EXPECT_FALSE(initial->oldest_snapshot_sequence.has_value());
    EXPECT_EQ(initial->write_queue_depth, 0U);
    EXPECT_GT(initial->mutable_memtable_bytes, 0U);
    EXPECT_FALSE(initial->immutable_memtable_bytes.has_value());
    EXPECT_EQ(initial->protected_output_count, 0U);
    EXPECT_FALSE(initial->background_work_scheduled);
    EXPECT_FALSE(initial->sticky_error.has_value());
    for (const DatabaseEngineLevelState& level : initial->levels) {
        EXPECT_EQ(level.file_count, 0U);
        EXPECT_EQ(level.file_bytes, 0U);
    }

    ASSERT_TRUE(Put(*database, "small", "1").has_value());
    Result<DatabaseEngineState> small = database->GetState();
    ASSERT_TRUE(small.has_value()) << small.error().ToString();
    EXPECT_EQ(small->last_sequence, 1U);
    EXPECT_EQ(small->mutable_memtable_bytes, initial->mutable_memtable_bytes);

    EncodedWriteBatch empty;
    ASSERT_TRUE(database->Write(empty, false).has_value());
    Result<DatabaseEngineState> empty_written = database->GetState();
    ASSERT_TRUE(empty_written.has_value()) << empty_written.error().ToString();
    EXPECT_EQ(empty_written->last_sequence, small->last_sequence);
    EXPECT_EQ(empty_written->mutable_memtable_bytes, small->mutable_memtable_bytes);

    auto* oldest = database->GetSnapshot();
    const std::string large(5000, 'v');
    ASSERT_TRUE(Put(*database, "large", large).has_value());
    auto* newest = database->GetSnapshot();
    auto* duplicate = database->GetSnapshot();
    Result<DatabaseEngineState> snapshotted = database->GetState();
    ASSERT_TRUE(snapshotted.has_value()) << snapshotted.error().ToString();
    EXPECT_EQ(snapshotted->last_sequence, 2U);
    EXPECT_GT(snapshotted->mutable_memtable_bytes, small->mutable_memtable_bytes);
    EXPECT_EQ(snapshotted->snapshot_count, 3U);
    EXPECT_EQ(snapshotted->oldest_snapshot_sequence, oldest->sequence());

    database->ReleaseSnapshot(oldest);
    database->ReleaseSnapshot(newest);
    database->ReleaseSnapshot(duplicate);
    Result<DatabaseEngineState> released = database->GetState();
    ASSERT_TRUE(released.has_value()) << released.error().ToString();
    EXPECT_EQ(released->snapshot_count, 0U);
    EXPECT_FALSE(released->oldest_snapshot_sequence.has_value());
}

TEST_F(DatabaseTest, StateKeepsThePublishedPairWhileACommitInsertsUnlocked) {
    BlockingComparator comparator;
    options_.comparator = &comparator;
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    Result<DatabaseEngineState> before = database->GetState();
    ASSERT_TRUE(before.has_value()) << before.error().ToString();

    const std::string large = Large();
    comparator.Close("b");
    std::optional<Status> written;
    std::thread writer([&] { written = Put(*database, "b", large); });
    comparator.WaitUntilReached();

    Result<DatabaseEngineState> inserting = database->GetState();
    ASSERT_TRUE(inserting.has_value()) << inserting.error().ToString();
    EXPECT_EQ(inserting->last_sequence, before->last_sequence);
    EXPECT_EQ(inserting->mutable_memtable_bytes, before->mutable_memtable_bytes);
    EXPECT_EQ(inserting->write_queue_depth, 1U);
    EXPECT_FALSE(inserting->sticky_error.has_value());

    comparator.Open();
    writer.join();
    ASSERT_TRUE(written->has_value());
    Result<DatabaseEngineState> after = database->GetState();
    ASSERT_TRUE(after.has_value()) << after.error().ToString();
    EXPECT_EQ(after->last_sequence, before->last_sequence + 1U);
    EXPECT_GT(after->mutable_memtable_bytes, before->mutable_memtable_bytes);
    EXPECT_EQ(after->write_queue_depth, 0U);
}

TEST_F(DatabaseTest, ReadersCannotObserveAPartiallyInsertedBatch) {
    BlockingComparator comparator;
    options_.comparator = &comparator;
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "old").has_value());
    EncodedWriteBatch batch;
    batch.Put(AsBytes("a"), AsBytes("new"));
    batch.Put(AsBytes("z"), AsBytes("last"));
    batch.Put(AsBytes("m"), AsBytes("middle"));
    comparator.Close("z");
    std::optional<Status> written;
    std::thread writer([&] { written = database->Write(batch, false); });
    comparator.WaitUntilReached();

    // The first update is linked, but insertion of the second has not finished.
    auto* during = database->GetSnapshot();
    EXPECT_EQ(during->sequence(), 1U);
    EXPECT_EQ(Get(*database, "a"), "old");
    EXPECT_EQ(Get(*database, "z"), "<none>");
    EXPECT_EQ(Scan(*database), (std::vector<std::string>{"a=old"}));
    comparator.Open();
    writer.join();

    ASSERT_TRUE(written->has_value());
    EXPECT_EQ(Get(*database, "a"), "new");
    EXPECT_EQ(Get(*database, "z"), "last");
    EXPECT_EQ(Get(*database, "m"), "middle");
    EXPECT_EQ(Scan(*database, during->sequence()), (std::vector<std::string>{"a=old"}));
    database->ReleaseSnapshot(during);
}

TEST_F(DatabaseTest, ReportsImmutableAndProtectedFlushState) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    std::optional<Status> flushed;
    std::thread flusher([&] { flushed = database->FlushMemTable(); });
    executor_.WaitForTask();

    Result<DatabaseEngineState> rotated = database->GetState();
    ASSERT_TRUE(rotated.has_value()) << rotated.error().ToString();
    EXPECT_TRUE(rotated->immutable_memtable_bytes.has_value());
    EXPECT_TRUE(rotated->background_work_scheduled);
    EXPECT_EQ(rotated->protected_output_count, 0U);

    Gate output;
    output.Close(OpensATable);
    file_system_.SetOperationHook(std::ref(output));
    std::thread runner([&] { executor_.RunAll(); });
    output.WaitUntilReached();

    Result<DatabaseEngineState> building = database->GetState();
    ASSERT_TRUE(building.has_value()) << building.error().ToString();
    EXPECT_TRUE(building->immutable_memtable_bytes.has_value());
    EXPECT_TRUE(building->background_work_scheduled);
    EXPECT_EQ(building->protected_output_count, 1U);

    output.Open();
    runner.join();
    flusher.join();
    file_system_.SetOperationHook({});
    ASSERT_TRUE(flushed->has_value());

    Result<DatabaseEngineState> installed = database->GetState();
    ASSERT_TRUE(installed.has_value()) << installed.error().ToString();
    EXPECT_FALSE(installed->immutable_memtable_bytes.has_value());
    EXPECT_FALSE(installed->background_work_scheduled);
    EXPECT_EQ(installed->protected_output_count, 0U);
    std::size_t files = 0;
    for (const DatabaseEngineLevelState& level : installed->levels) {
        files += level.file_count;
    }
    EXPECT_EQ(files, 1U);
}

TEST_F(DatabaseTest, ReportsProtectedOutputAndStickyErrorAfterBackgroundException) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    std::optional<Status> flushed;
    std::thread flusher([&] { flushed = database->FlushMemTable(); });
    executor_.WaitForTask();
    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (OpensATable(operation)) {
            throw std::runtime_error("thrown");
        }
        return {};
    });
    executor_.RunAll();
    flusher.join();
    file_system_.SetOperationHook({});

    ASSERT_FALSE(flushed->has_value());
    Result<DatabaseEngineState> state = database->GetState();
    ASSERT_TRUE(state.has_value()) << state.error().ToString();
    EXPECT_EQ(state->protected_output_count, 1U);
    EXPECT_FALSE(state->background_work_scheduled);
    ASSERT_TRUE(state->sticky_error.has_value());
    EXPECT_EQ(state->sticky_error->code(), ErrorCode::Aborted);
}

TEST_F(DatabaseTest, RejectsUnrepresentableLevelByteTotals) {
    {
        const auto database = Open();
    }
    const InternalKeyComparator comparator(BytewiseComparator());
    auto versions = VersionSet::Recover(file_system_, directory_, comparator);
    ASSERT_TRUE(versions.has_value());
    VersionEdit edit;
    for (const std::string_view key : {"a", "b"}) {
        const std::uint64_t number = (*versions)->NewFileNumber();
        Result<InternalKey> smallest = InternalKey::Create(AsBytes(key), 1, ValueKind::Value);
        Result<InternalKey> largest = InternalKey::Create(AsBytes(key), 1, ValueKind::Value);
        ASSERT_TRUE(smallest.has_value() && largest.has_value());
        FileMetadata file{.number = number,
                          .file_size = std::numeric_limits<std::uint64_t>::max(),
                          .smallest = std::move(*smallest),
                          .largest = std::move(*largest)};
        ASSERT_TRUE(edit.AddFile(0, std::move(file)).has_value());
        file_system_.Write(TableFileName(directory_, number), {});
    }
    ASSERT_TRUE((*versions)->LogAndApply(std::move(edit)).has_value());
    versions->reset();

    const auto database = Open();
    const Result<DatabaseEngineState> state = database->GetState();
    ASSERT_FALSE(state.has_value());
    EXPECT_EQ(state.error().code(), ErrorCode::Aborted);
}

TEST_F(DatabaseTest, ReturnsTheErrorsOfTableReads) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    ASSERT_TRUE(Flush(*database).has_value());
    const std::string read = "read " + Numbered(Numbers(FileType::Table).front(), ".ldb");
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (operation == read) {
            return std::unexpected(Error::Io("injected failure"));
        }
        return {};
    });

    std::vector<std::byte> output;
    const auto value = database->Get(AsBytes("a"), output);
    file_system_.SetOperationHook({});

    ASSERT_FALSE(value.has_value());
    EXPECT_EQ(value.error().message(), "injected failure");
    EXPECT_EQ(Get(*database, "a"), "1");
}

// Flushes two tables from "a" to "z", which land in levels 2 and 1.

TEST_F(DatabaseSeekTest, CompactsAFileThatReadsSeekPastTooOften) {
    const auto database = Open();
    FillLevels1And2(*database);
    // The table's budget of 100 seeks runs out at the hundredth read.
    ReadPastTheLevel1Table(*database, 99);
    EXPECT_EQ(executor_.queued(), 0U);
    ReadPastTheLevel1Table(*database, 1);
    ASSERT_EQ(executor_.queued(), 1U);

    // The compaction merges the level-1 table into level 2.
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 0 1 0 0 0 0");
    EXPECT_EQ(executor_.queued(), 0U);
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Get(*database, "z"), "2");
}

TEST_F(DatabaseSeekTest, ChargesTheFirstFileWhenTheSecondFileReadFails) {
    const auto database = Open();
    FillLevels1And2(*database);
    DatabaseEngineReadOptions uncached;
    uncached.fill_cache = false;
    std::vector<std::byte> output;
    for (int i = 0; i < 99; ++i) {
        const Result<bool> missing = database->Get(AsBytes("m"), output, uncached);
        ASSERT_TRUE(missing.has_value());
        EXPECT_FALSE(*missing);
    }
    ASSERT_EQ(executor_.queued(), 0U);

    const std::vector<std::vector<std::uint64_t>> files = Files();
    ASSERT_EQ(files[2].size(), 1U);
    const std::string second_read = "read " + Numbered(files[2].front(), ".ldb");
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (operation == second_read) {
            return std::unexpected(Error::Io("second file failed"));
        }
        return {};
    });
    const Result<bool> failed = database->Get(AsBytes("m"), output, uncached);
    file_system_.SetOperationHook({});

    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().message(), "second file failed");
    ASSERT_EQ(executor_.queued(), 1U);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 0 1 0 0 0 0");
}

TEST_F(DatabaseSeekTest, CompactsAFileThatIteratorSamplesSeekPastTooOften) {
    const auto database = Open();
    FillLevels1And2(*database);
    ReadPastTheLevel1Table(*database, 99);
    EXPECT_EQ(executor_.queued(), 0U);

    // Each pass reads at least the newest "a", so 64 passes read more than two
    // sampling periods, each below 2 MiB. Every key is in both tables, so each
    // sample charges the level-1 table, whose budget the first runs out.
    ScanRepeatedly(*database, 64);
    ASSERT_EQ(executor_.queued(), 1U);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 0 1 0 0 0 0");

    // Samples of keys in one table charge nothing.
    ScanRepeatedly(*database, 64);
    EXPECT_EQ(executor_.queued(), 0U);
}

TEST_F(DatabaseTest, KeepsWhatLiveSnapshotsReadThroughCompactions) {
    const auto database = Open();
    WarmUp(*database);
    ASSERT_TRUE(Put(*database, "k", "1").has_value());
    auto* first = database->GetSnapshot();
    const SequenceNumber first_sequence = first->sequence();
    ASSERT_TRUE(Put(*database, "k", "2").has_value());
    auto* second = database->GetSnapshot();
    const SequenceNumber second_sequence = second->sequence();
    auto* again = database->GetSnapshot();
    const SequenceNumber again_sequence = again->sequence();
    ASSERT_TRUE(Put(*database, "k", "3").has_value());

    // Every snapshot reads its value after a compaction.
    CompactLevel0(*database);
    EXPECT_EQ(Get(*database, "k", first_sequence), "1");
    EXPECT_EQ(Seek(*database, "k", first_sequence), "1");
    EXPECT_EQ(Get(*database, "k", second_sequence), "2");
    EXPECT_EQ(Seek(*database, "k", second_sequence), "2");
    EXPECT_EQ(Get(*database, "k"), "3");
    EXPECT_EQ(Seek(*database, "k"), "3");

    // Once the oldest is released, the next compaction drops what only it read,
    // as a read at its sequence shows.
    database->ReleaseSnapshot(first);
    CompactLevel0(*database);
    EXPECT_EQ(Get(*database, "k", first_sequence), "<none>");
    EXPECT_EQ(Get(*database, "k", second_sequence), "2");
    EXPECT_EQ(Seek(*database, "k", second_sequence), "2");

    // Of two snapshots at one sequence, the one still held keeps its value.
    database->ReleaseSnapshot(second);
    CompactLevel0(*database);
    EXPECT_EQ(Get(*database, "k", again_sequence), "2");
    EXPECT_EQ(Seek(*database, "k", again_sequence), "2");

    // Without snapshots, a compaction keeps only the newest value.
    database->ReleaseSnapshot(again);
    CompactLevel0(*database);
    EXPECT_EQ(Get(*database, "k", again_sequence), "<none>");
    EXPECT_EQ(Get(*database, "k"), "3");
    EXPECT_EQ(Seek(*database, "k"), "3");
}

TEST_F(DatabaseTest, SuperVersionReadsRemainLinearizableUnderConcurrentWritesFlushesAndThreadExit) {
    DatabaseEngineOptions options = options_;
    options.executor = nullptr;  // Real concurrent flush + compaction threads.
    options.max_write_buffer_number = 4;
    auto opened = DatabaseEngine::Open(options, directory_);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    constexpr int KeyCount = 16;
    for (int k = 0; k < KeyCount; ++k) {
        ASSERT_TRUE(Put(*database, "k" + std::to_string(k), "0").has_value());
    }

    std::atomic<bool> stop = false;
    std::atomic<int> monotonic_violations = 0;

    // 4 long-lived concurrent readers checking monotonicity across rotations,
    // flushes, and compactions.
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&, r] {
            std::array<int, KeyCount> last_seen{};
            int iter = 0;
            while (!stop.load(std::memory_order_acquire)) {
                const int k = (r + iter++) % KeyCount;
                const std::string val = Get(*database, "k" + std::to_string(k));
                if (val == "<none>" || val == "<error>") {
                    monotonic_violations.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const int version = std::stoi(val);
                if (version < last_seen[static_cast<std::size_t>(k)]) {
                    monotonic_violations.fetch_add(1, std::memory_order_relaxed);
                }
                last_seen[static_cast<std::size_t>(k)] = version;
                std::this_thread::yield();
            }
        });
    }

    // Writer updates keys monotonically while forcing memtable rotations & flushes.
    for (int round = 1; round <= 16; ++round) {
        for (int k = 0; k < KeyCount; ++k) {
            ASSERT_TRUE(Put(*database, "k" + std::to_string(k), std::to_string(round)).has_value());
        }
        if (round % 4 == 0) {
            Fill(*database, "pad-" + std::to_string(round));
        }
        // Spawn and join a short-lived reader thread to exercise TLS slot exit cleanup.
        std::thread ephemeral([&] {
            const std::string val = Get(*database, "k0");
            EXPECT_NE(val, "<none>");
            EXPECT_NE(val, "<error>");
        });
        ephemeral.join();
    }

    stop.store(true, std::memory_order_release);
    for (auto& reader : readers) {
        reader.join();
    }
    EXPECT_EQ(monotonic_violations.load(), 0);
    ASSERT_TRUE(database->WaitForBackgroundWork().has_value());
    for (int k = 0; k < KeyCount; ++k) {
        EXPECT_EQ(Get(*database, "k" + std::to_string(k)), "16");
    }
}

TEST_F(DatabaseTest, ReentrantGetOnSameThreadDoesNotCorruptTlsSuperVersion) {
    class ReentrantComparator final : public Comparator {
    public:
        std::string_view Name() const noexcept override { return "leveldb.BytewiseComparator"; }
        int Compare(const ByteView& left, const ByteView& right) const noexcept override {
            if (target_db != nullptr && !in_nested &&
                Text(left) == "trigger" && Text(right) == "trigger") {
                in_nested = true;
                std::vector<std::byte> nested_value;
                const auto found = target_db->Get(AsBytes("inner"), nested_value);
                if (found.has_value() && *found) {
                    nested_observed = Text(nested_value);
                }
                in_nested = false;
            }
            return BytewiseComparator().Compare(left, right);
        }
        void FindShortestSeparator(std::vector<std::byte>& start,
                                   ByteView limit) const override {
            BytewiseComparator().FindShortestSeparator(start, limit);
        }
        void FindShortSuccessor(std::vector<std::byte>& key) const override {
            BytewiseComparator().FindShortSuccessor(key);
        }

        mutable DatabaseEngine* target_db = nullptr;
        mutable bool in_nested = false;
        mutable std::string nested_observed;
    };

    ReentrantComparator comparator;
    options_.comparator = &comparator;
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "inner", "nested-ok").has_value());
    ASSERT_TRUE(Put(*database, "trigger", "outer-ok").has_value());
    comparator.target_db = database.get();

    EXPECT_EQ(Get(*database, "trigger"), "outer-ok");
    EXPECT_EQ(comparator.nested_observed, "nested-ok");
    // Subsequent reads on the same thread keep working cleanly.
    comparator.target_db = nullptr;
    EXPECT_EQ(Get(*database, "trigger"), "outer-ok");
    EXPECT_EQ(Get(*database, "inner"), "nested-ok");
}

TEST_F(DatabaseSeekTest, ConcurrentReadersDepleteSeekBudgetAtomicallyAndScheduleOnce) {
    const auto database = Open();
    FillLevels1And2(*database);

    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&] { ReadPastTheLevel1Table(*database, 50); });
    }
    for (auto& reader : readers) {
        reader.join();
    }
    ASSERT_EQ(executor_.queued(), 1U);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 0 1 0 0 0 0");
}

TEST_F(DatabaseSeekTest, EngineMultiGetHandlesEmptyImplicitSnapshotSeekChargingAndExceptions) {
    const auto database = Open();
    FillLevels1And2(*database);

    // Empty batch returns immediately without error.
    EXPECT_TRUE(database->MultiGet({}, {}, 4).empty());

    // Batch without explicit snapshot reads at implicit last_sequence and charges seeks per key.
    std::vector<ByteView> missing_keys(120, AsBytes("m"));
    const auto single_charged = database->MultiGet(missing_keys, {}, 1);
    ASSERT_EQ(single_charged.size(), missing_keys.size());
    for (const auto& entry : single_charged) {
        ASSERT_TRUE(entry.has_value());
        EXPECT_FALSE(entry->has_value());
    }
    // Second MultiGet while seek compaction is already recorded observes HasRecordedHint() == true.
    EXPECT_EQ(database->MultiGet(missing_keys, {}, 1).size(), missing_keys.size());
    ASSERT_EQ(executor_.queued(), 1U);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 0 1 0 0 0 0");

    // Stale-version reader finishing after compaction returns RecordDepleted() == false.
    {
        auto stale_opened = DatabaseEngine::Open(options_, directory_ / "stale-seek");
        ASSERT_TRUE(stale_opened.has_value()) << stale_opened.error().ToString();
        const auto stale_db = std::move(*stale_opened);
        ASSERT_TRUE(Put(*stale_db, "z", "1").has_value());
        for (int i = 0; i < 2; ++i) {
            Fill(*stale_db, "a");
            ASSERT_TRUE(Put(*stale_db, "z", "2").has_value());
            ASSERT_TRUE(executor_.RunOne());
        }
        Gate first_read;
        std::atomic<bool> gate_armed = true;
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            if (operation.starts_with("read ") && operation.ends_with(".ldb") &&
                gate_armed.exchange(false, std::memory_order_acq_rel)) {
                return first_read(operation);
            }
            return {};
        });
        first_read.Close([](std::string_view) { return true; });
        std::future<std::string> stale_reader =
            std::async(std::launch::async, [&] { return Get(*stale_db, "m"); });
        first_read.WaitUntilReached();
        // Deplete seek budget and run compaction to advance current Version while reader holds old V1.
        ReadPastTheLevel1Table(*stale_db, 105);
        ASSERT_EQ(executor_.queued(), 1U);
        ASSERT_TRUE(executor_.RunOne());
        first_read.Open();
        EXPECT_EQ(stale_reader.get(), "<none>");
        file_system_.SetOperationHook({});
    }

    // Repeat with concurrent workers over a fresh database with L1+L2 tables.
    // Give each of the 4 workers >100 seeks so multiple slices observe budget depletion
    // and exercise the post-join HasRecordedHint() short-circuit deterministically.
    auto second_opened = DatabaseEngine::Open(options_, directory_ / "concurrent-seek");
    ASSERT_TRUE(second_opened.has_value()) << second_opened.error().ToString();
    const auto second = std::move(*second_opened);
    ASSERT_TRUE(Put(*second, "z", "1").has_value());
    for (int i = 0; i < 2; ++i) {
        Fill(*second, "a");
        ASSERT_TRUE(Put(*second, "z", "2").has_value());
        ASSERT_TRUE(executor_.RunOne());
    }
    std::vector<ByteView> concurrent_missing_keys(500, AsBytes("m"));
    const auto charged = second->MultiGet(concurrent_missing_keys, {}, 4);
    ASSERT_EQ(charged.size(), concurrent_missing_keys.size());
    for (const auto& entry : charged) {
        ASSERT_TRUE(entry.has_value());
        EXPECT_FALSE(entry->has_value());
    }
    ASSERT_EQ(executor_.queued(), 1U);
    ASSERT_TRUE(executor_.RunOne());

    // Worker exception during concurrent MultiGet stops sibling slices cleanly and rethrows.
    std::atomic<int> table_reads = 0;
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (operation.starts_with("read ") && operation.ends_with(".ldb") &&
            ++table_reads == 1) {
            throw std::runtime_error("multiget worker boom");
        }
        return {};
    });
    std::vector<ByteView> probe_keys(32, AsBytes("m"));
    EXPECT_THROW(static_cast<void>(second->MultiGet(probe_keys, {}, 4)), std::runtime_error);
    file_system_.SetOperationHook({});
}

TEST_F(DatabaseTest, LockFreeIteratorsBoundedScansAndEngineStatsTrackMaintenanceActivity) {
    DatabaseEngineOptions opts = options_;
    opts.executor = nullptr;
    opts.max_manifest_file_size = 1;  // Exercise manifest_rotations counter.
    opts.max_write_buffer_number = 2;
    auto opened = DatabaseEngine::Open(opts, directory_ / "stats-and-iterators");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    // 1. Flush + MANIFEST rotation + rewrite compaction + obsolete file cleanup.
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(Put(*database, "k" + std::to_string(i), std::string(120, 'v')).has_value());
        Fill(*database, "p" + std::to_string(i));
        ASSERT_TRUE(database->FlushMemTable().has_value());
    }
    ASSERT_TRUE(database->WaitForBackgroundWork().has_value());

    // 2. Manual CompactRange over the whole database.
    ASSERT_TRUE(Put(*database, "zzz", "lone").has_value());
    ASSERT_TRUE(database->FlushMemTable().has_value());
    ASSERT_TRUE(database->CompactRange(std::nullopt, std::nullopt).has_value());

    // 3. MultiGet counters (empty batch is a no-op; non-empty batch records call + keys).
    EXPECT_TRUE(database->MultiGet({}, {}, 2).empty());
    const std::vector<ByteView> query{AsBytes("k0"), AsBytes("k1"), AsBytes("zzz")};
    const auto batch = database->MultiGet(query, {}, 2);
    ASSERT_EQ(batch.size(), 3U);

    // 4. Bounded iterator via lock-free NewIterator + concurrent iterator creation, scanning,
    //    and read sampling while writes & flushes run (exercises lock-free SuperVersionGuard,
    //    atomic seed_, and lock-free RecordReadSample).
    {
        const auto iter = database->NewIterator({}, AsBytes("k1"), AsBytes("k4"));
        std::vector<std::string> seen;
        ASSERT_TRUE(iter->SeekToFirst().has_value());
        while (iter->valid()) {
            seen.emplace_back(AsStringView(iter->key()));
            ASSERT_TRUE(iter->Next().has_value());
        }
        EXPECT_EQ(seen, (std::vector<std::string>{"k1", "k2", "k3"}));
    }

    std::atomic<bool> stop{false};
    std::atomic<bool> scanner_failed{false};
    std::vector<std::jthread> scanners;
    for (int t = 0; t < 4; ++t) {
        scanners.emplace_back([&] {
            while (!stop.load(std::memory_order_acquire)) {
                const auto iter = database->NewIterator();
                if (!iter->SeekToFirst().has_value()) {
                    scanner_failed.store(true, std::memory_order_release);
                    return;
                }
                while (iter->valid()) {
                    if (!iter->Next().has_value()) {
                        scanner_failed.store(true, std::memory_order_release);
                        return;
                    }
                }
            }
        });
    }
    for (int w = 0; w < 4; ++w) {
        ASSERT_TRUE(Put(*database, "u" + std::to_string(w), "val").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());
    }
    stop.store(true, std::memory_order_release);
    scanners.clear();
    EXPECT_FALSE(scanner_failed.load(std::memory_order_acquire));

    const DatabaseEngineStats stats = database->GetStats();
    EXPECT_GE(stats.flushes_completed, 11U);
    EXPECT_GT(stats.flush_bytes_written, 0U);
    EXPECT_GE(stats.compactions_completed, 1U);
    EXPECT_GT(stats.compaction_bytes_read, 0U);
    EXPECT_GT(stats.compaction_bytes_written, 0U);
    EXPECT_GT(stats.manifest_rotations, 0U);
    EXPECT_EQ(stats.multiget_calls, 1U);
    EXPECT_EQ(stats.multiget_keys, 3U);
    EXPECT_GT(stats.obsolete_files_removed, 0U);
}

TEST_F(DatabaseTest, MultiGetCoalescesLargeBatchesAndSupportsCachedIndexAndFilterBlocks) {
    BlockCache cache(1 << 20);
    DatabaseEngineOptions opts = options_;
    opts.executor = nullptr;
    opts.block_cache = &cache;
    opts.cache_index_and_filter_blocks = true;
    opts.table_options.filter_policy = BloomFilterPolicy(10);
    opts.table_options.block_size = 256;
    auto opened = DatabaseEngine::Open(opts, directory_ / "cached-meta-multiget");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(Put(*database, "key-" + std::to_string(100 + i),
                        "value-" + std::to_string(i))
                        .has_value());
    }
    ASSERT_TRUE(database->FlushMemTable().has_value());

    // Single-key MultiGet exercises the fast single-key path (no sort, no batch vector).
    {
        const std::array<ByteView, 1> one{AsBytes("key-100")};
        const auto single = database->MultiGet(one, {}, 1);
        ASSERT_EQ(single.size(), 1U);
        ASSERT_TRUE(single[0].has_value() && single[0]->has_value());
        EXPECT_EQ(AsStringView(**single[0]), "value-0");
    }

    // Batch > 16 keys exercises overflow_order + LookupValues + cached index/filter hits.
    std::vector<std::string> storage;
    for (int i = 39; i >= 0; --i) {
        storage.push_back("key-" + std::to_string(100 + i));
    }
    storage.push_back("key-999-missing");
    std::vector<ByteView> query;
    query.reserve(storage.size());
    for (const auto& s : storage) {
        query.push_back(AsBytes(s));
    }

    for (const std::size_t concurrency : {std::size_t{1}, std::size_t{4}}) {
        const auto results = database->MultiGet(query, {}, concurrency);
        ASSERT_EQ(results.size(), query.size());
        for (int i = 0; i < 40; ++i) {
            ASSERT_TRUE(results[static_cast<std::size_t>(i)].has_value());
            ASSERT_TRUE(results[static_cast<std::size_t>(i)]->has_value());
            EXPECT_EQ(AsStringView(**results[static_cast<std::size_t>(i)]),
                      "value-" + std::to_string(39 - i));
        }
        ASSERT_TRUE(results[40].has_value());
        EXPECT_FALSE(results[40]->has_value());
    }
    EXPECT_GT(cache.total_charge(), 0U);
}

TEST_F(DatabaseTest, RejectsEmptyPrefixExtractorNameAndSupportsPrefixScans) {
    class EmptyNameExtractor final : public PrefixExtractor {
    public:
        [[nodiscard]] std::string_view Name() const noexcept override { return ""; }
        [[nodiscard]] bool InDomain(const ByteView&) const noexcept override { return true; }
        [[nodiscard]] ByteView Transform(const ByteView& key) const noexcept override {
            return key;
        }
    };

    const EmptyNameExtractor empty_name;
    DatabaseEngineOptions bad_opts = options_;
    bad_opts.table_options.prefix_extractor = &empty_name;
    const auto rejected = DatabaseEngine::Open(bad_opts, directory_ / "bad-prefix");
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ErrorCode::InvalidArgument);

    const auto fixed4 = NewFixedPrefixExtractor(4);
    DatabaseEngineOptions opts = options_;
    opts.executor = nullptr;
    opts.table_options.filter_policy = BloomFilterPolicy(10);
    opts.table_options.filter_layout = FilterLayout::FullTable;
    opts.table_options.prefix_extractor = fixed4.get();
    auto opened = DatabaseEngine::Open(opts, directory_ / "prefix-engine");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);
    EXPECT_EQ(database->prefix_extractor(), fixed4.get());

    ASSERT_TRUE(Put(*database, "p001_a", "1a").has_value());
    ASSERT_TRUE(Put(*database, "p009_a", "9a").has_value());
    ASSERT_TRUE(database->FlushMemTable().has_value());
    ASSERT_TRUE(Put(*database, "p002_a", "2a").has_value());
    ASSERT_TRUE(Put(*database, "p002_b", "2b").has_value());
    ASSERT_TRUE(database->FlushMemTable().has_value());
    ASSERT_TRUE(Put(*database, "p002_c", "2c").has_value());

    DatabaseEngineReadOptions prefix_read;
    prefix_read.prefix_same_as_start = true;
    const auto it = database->NewIterator(prefix_read);
    ASSERT_TRUE(it->Seek(AsBytes("p002_a")).has_value());
    std::vector<std::string> seen;
    while (it->valid()) {
        seen.emplace_back(AsStringView(it->key()));
        ASSERT_TRUE(it->Next().has_value());
    }
    EXPECT_EQ(seen, (std::vector<std::string>{"p002_a", "p002_b", "p002_c"}));

    ASSERT_TRUE(it->Seek(AsBytes("p005_a")).has_value());
    EXPECT_FALSE(it->valid());

    // CompactRange preserves PrefixBloom1 in the compacted SSTable: after warming the
    // compacted table handle, a prefix seek for absent "p005_a" performs zero file reads.
    ASSERT_TRUE(database->CompactRange(std::nullopt, std::nullopt).has_value());
    ASSERT_TRUE(database->WaitForBackgroundWork().has_value());
    EXPECT_EQ(Get(*database, "p001_a"), "1a");
    const std::size_t ops_before = file_system_.operations().size();
    const auto compacted_it = database->NewIterator(prefix_read);
    ASSERT_TRUE(compacted_it->Seek(AsBytes("p005_a")).has_value());
    EXPECT_FALSE(compacted_it->valid());
    EXPECT_EQ(file_system_.operations().size(), ops_before);
}

TEST_F(DatabaseTest, GetApproximateSizesEstimatesRangesAcrossLevelsAndPropagatesErrors) {
    BlockCache cache(1 << 20);
    DatabaseEngineOptions opts = options_;
    opts.executor = nullptr;
    opts.block_cache = &cache;
    opts.cache_index_and_filter_blocks = true;
    opts.max_file_size = 64 * 1024;
    opts.table_options.compression = BlockCompression::None;
    opts.table_options.block_size = 1024;
    auto opened = DatabaseEngine::Open(opts, directory_ / "approx-sizes");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    // Empty input returns empty result immediately; memtable-only DB yields 0.
    const auto empty_res = database->GetApproximateSizes({});
    ASSERT_TRUE(empty_res.has_value());
    EXPECT_TRUE(empty_res->empty());
    ASSERT_TRUE(Put(*database, "mem_only", "val").has_value());
    const std::array<ApproximateSizeRange, 1> mem_range{
        {{.start = AsBytes("a"), .limit = AsBytes("z")}}};
    const auto mem_sizes = database->GetApproximateSizes(mem_range);
    ASSERT_TRUE(mem_sizes.has_value());
    EXPECT_EQ((*mem_sizes)[0], 0U);

    // Write >160 KiB uncompressed and compact into multiple L1/L2 SSTables (>1 file at level > 0).
    for (int i = 0; i < 60; ++i) {
        const std::string key = "k" + std::to_string(100 + i);
        const std::string val(3000, static_cast<char>('a' + (i % 26)));
        ASSERT_TRUE(Put(*database, key, val).has_value());
    }
    ASSERT_TRUE(database->CompactRange(std::nullopt, std::nullopt).has_value());

    // Flush two overlapping memtables so the second is forced to stay in Level 0
    // (exercising both level == 0 non-break and level > 0 break branches!).
    for (int round = 0; round < 2; ++round) {
        for (int i = 20; i < 30; ++i) {
            const std::string key = "k" + std::to_string(100 + i);
            const std::string val(200, static_cast<char>('x' + round));
            ASSERT_TRUE(Put(*database, key, val).has_value());
        }
        ASSERT_TRUE(database->FlushMemTable().has_value());
    }
    const auto st = database->GetState();
    ASSERT_TRUE(st.has_value());
    ASSERT_GT(st->levels[0].file_count, 0U);

    const std::array<ApproximateSizeRange, 6> ranges{{
        {.start = AsBytes("k120"), .limit = AsBytes("k110")},  // inverted -> 0
        {.start = AsBytes("k120"), .limit = AsBytes("k120")},  // equal -> 0
        {.start = AsBytes("a"), .limit = AsBytes("b")},        // before all keys -> 0 (level==0 & >0)
        {.start = AsBytes("k100"), .limit = AsBytes("k120")},  // partial range
        {.start = AsBytes("k100"), .limit = AsBytes("k145")},  // spans multiple files
        {.start = AsBytes("k100"), .limit = AsBytes("z999")},  // full dataset
    }};
    const auto sizes = database->GetApproximateSizes(ranges);
    ASSERT_TRUE(sizes.has_value()) << sizes.error().ToString();
    ASSERT_EQ(sizes->size(), 6U);
    EXPECT_EQ((*sizes)[0], 0U);
    EXPECT_EQ((*sizes)[1], 0U);
    EXPECT_EQ((*sizes)[2], 0U);
    EXPECT_GT((*sizes)[3], 0U);
    EXPECT_GT((*sizes)[4], (*sizes)[3]);
    EXPECT_GT((*sizes)[5], (*sizes)[4]);

    // Subsequent estimation on already-open tables does not populate BlockCache with data blocks.
    const std::size_t usage_after_warm = cache.total_charge();
    const auto sizes_again = database->GetApproximateSizes(ranges);
    ASSERT_TRUE(sizes_again.has_value());
    EXPECT_EQ(*sizes_again, *sizes);
    EXPECT_EQ(cache.total_charge(), usage_after_warm);

    // Error propagation on missing table open and on evicted index block read failure.
    {
        BlockCache zero_cache(0);
        DatabaseEngineOptions zero_opts = opts;
        zero_opts.create_if_missing = false;
        zero_opts.block_cache = &zero_cache;
        ASSERT_TRUE(database->Close().has_value());
        database.reset();
        auto reopened = DatabaseEngine::Open(zero_opts, directory_ / "approx-sizes");
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        database = std::move(*reopened);

        // Fail table open on start_offset lookup.
        file_system_.SetOperationHook([](std::string_view op) -> Status {
            if (op.starts_with("open_random_access ") && op.ends_with(".ldb")) {
                return std::unexpected(Error::Io("table open failed"));
            }
            return {};
        });
        const std::array<ApproximateSizeRange, 1> span{
            {{.start = AsBytes("k110"), .limit = AsBytes("k130")}}};
        const auto open_err = database->GetApproximateSizes(span);
        file_system_.SetOperationHook({});
        ASSERT_FALSE(open_err.has_value());
        EXPECT_EQ(open_err.error().code(), ErrorCode::Io);

        // Warm table handles, then fail the index reload during ApproximateOffsetOf on start_offset
        // and separately on limit_offset (where start is before all keys so start_offset opens nothing).
        ASSERT_TRUE(database->GetApproximateSizes(span).has_value());
        file_system_.SetOperationHook([](std::string_view op) -> Status {
            if (op.starts_with("read ") && op.ends_with(".ldb")) {
                return std::unexpected(Error::Io("index reload failed"));
            }
            return {};
        });
        const auto start_err = database->GetApproximateSizes(span);
        ASSERT_FALSE(start_err.has_value());
        EXPECT_EQ(start_err.error().code(), ErrorCode::Io);

        const std::array<ApproximateSizeRange, 1> limit_span{
            {{.start = AsBytes("a"), .limit = AsBytes("k120")}}};
        const auto limit_err = database->GetApproximateSizes(limit_span);
        file_system_.SetOperationHook({});
        ASSERT_FALSE(limit_err.has_value());
        EXPECT_EQ(limit_err.error().code(), ErrorCode::Io);
        ASSERT_TRUE(database->Close().has_value());
    }

    // Overflow checks for both full-file size addition and in-file offset addition.
    {
        const std::filesystem::path ov_dir = directory_ / "approx-overflow";
        DatabaseEngineOptions ov_opts = opts;
        ov_opts.create_if_missing = true;
        auto ov_db = DatabaseEngine::Open(ov_opts, ov_dir);
        ASSERT_TRUE(ov_db.has_value());
        for (int i = 0; i < 10; ++i) {
            ASSERT_TRUE(Put(**ov_db, "m" + std::to_string(10 + i), std::string(300, 'v')).has_value());
        }
        ASSERT_TRUE((*ov_db)->FlushMemTable().has_value());
        ASSERT_TRUE((*ov_db)->Close().has_value());
        ov_db->reset();

        const InternalKeyComparator icmp(BytewiseComparator());
        auto vs = VersionSet::Recover(file_system_, ov_dir, icmp);
        ASSERT_TRUE(vs.has_value());
        VersionEdit edit;
        for (const std::string_view key : {"a", "b"}) {
            const std::uint64_t num = (*vs)->NewFileNumber();
            FileMetadata fm{.number = num,
                            .file_size = std::numeric_limits<std::uint64_t>::max(),
                            .smallest = InternalKey::Create(AsBytes(key), 1, ValueKind::Value).value(),
                            .largest = InternalKey::Create(AsBytes(key), 1, ValueKind::Value).value()};
            ASSERT_TRUE(edit.AddFile(0, std::move(fm)).has_value());
            file_system_.Write(TableFileName(ov_dir, num), {});
        }
        ASSERT_TRUE((*vs)->LogAndApply(std::move(edit)).has_value());
        vs->reset();

        ov_opts.create_if_missing = false;
        auto reopened = DatabaseEngine::Open(ov_opts, ov_dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        // Overflow adding two full-file sizes ("a" and "b" are both <= "c").
        const std::array<ApproximateSizeRange, 1> full_ov{
            {{.start = AsBytes("0"), .limit = AsBytes("c")}}};
        const auto full_err = (*reopened)->GetApproximateSizes(full_ov);
        ASSERT_FALSE(full_err.has_value());
        EXPECT_EQ(full_err.error().code(), ErrorCode::Aborted);

        // Overflow adding a real table's mid-file offset onto a UINT64_MAX preceding file.
        // Delete "b" so only "a" (UINT64_MAX) precedes the real table "m10..m19".
        ASSERT_TRUE((*reopened)->Close().has_value());
        reopened->reset();
        auto vs2 = VersionSet::Recover(file_system_, ov_dir, icmp);
        ASSERT_TRUE(vs2.has_value());
        VersionEdit del;
        for (const Version::File& f : (*vs2)->current()->files(0)) {
            if (AsStringView(f->smallest.user_key()) == "b") {
                ASSERT_TRUE(del.RemoveFile(0, f->number).has_value());
            }
        }
        ASSERT_TRUE((*vs2)->LogAndApply(std::move(del)).has_value());
        vs2->reset();
        reopened = DatabaseEngine::Open(ov_opts, ov_dir);
        ASSERT_TRUE(reopened.has_value());
        const std::array<ApproximateSizeRange, 1> off_ov{
            {{.start = AsBytes("0"), .limit = AsBytes("m15")}}};
        const auto off_err = (*reopened)->GetApproximateSizes(off_ov);
        ASSERT_FALSE(off_err.has_value());
        EXPECT_EQ(off_err.error().code(), ErrorCode::Aborted);
    }
}

TEST_F(DatabaseTest, MultiGetExercisesInlineAndOverflowBuffersHighConcurrencyAndCompletionPaths) {
    DatabaseEngineOptions opts = options_;
    opts.executor = nullptr;
    auto opened = DatabaseEngine::Open(opts, directory_ / "multiget-buffers");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    // Populate 80 keys and flush to SSTable so both inline (<=64/<=32) and
    // overflow (>64 order, >32 slice, >16 worker slots) buffers are exercised.
    std::vector<std::string> key_storage;
    key_storage.reserve(80);
    for (int i = 0; i < 80; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "k%03d", i);
        const std::string key(buf);
        ASSERT_TRUE(Put(*database, key, "v" + std::to_string(i)).has_value());
        key_storage.push_back(key);
    }
    ASSERT_TRUE(database->FlushMemTable().has_value());

    // Reverse input order with duplicates to verify zero-alloc stable sort tie-breaking.
    std::vector<ByteView> all_80;
    all_80.reserve(80);
    for (int i = 79; i >= 0; --i) {
        all_80.push_back(AsBytes(key_storage[static_cast<std::size_t>(i)]));
    }

    // 1. Exact inline order boundary (64 keys) at concurrency 1 and 4.
    for (const std::size_t conc : {std::size_t{1}, std::size_t{4}}) {
        const auto res = database->MultiGet(std::span<const ByteView>(all_80).first(64), {}, conc);
        ASSERT_EQ(res.size(), 64U);
        for (std::size_t i = 0; i < 64; ++i) {
            ASSERT_TRUE(res[i].has_value() && res[i]->has_value());
            EXPECT_EQ(AsStringView(**res[i]), "v" + std::to_string(79 - i));
        }
    }

    // 2. Overflow order (>64) + overflow slice (>32) + overflow LookupValues (>32) at conc 1.
    {
        const auto res = database->MultiGet(all_80, {}, 1);
        ASSERT_EQ(res.size(), 80U);
        for (std::size_t i = 0; i < 80; ++i) {
            ASSERT_TRUE(res[i].has_value() && res[i]->has_value());
            EXPECT_EQ(AsStringView(**res[i]), "v" + std::to_string(79 - i));
        }
    }

    // 3. Overflow worker slots and tasks (concurrency = 20 > ReadWorkerPool::MaxWorkers + 1 = 16).
    {
        const auto res = database->MultiGet(std::span<const ByteView>(all_80).first(20), {}, 20);
        ASSERT_EQ(res.size(), 20U);
        for (std::size_t i = 0; i < 20; ++i) {
            ASSERT_TRUE(res[i].has_value() && res[i]->has_value());
            EXPECT_EQ(AsStringView(**res[i]), "v" + std::to_string(79 - i));
        }
    }

    // 4. Deterministic HelperCompletion both paths:
    //    (a) Caller finishes first and waits on WaitingBit/cv (slow path).
    //    (b) Helper finishes first while caller is still reading (fast zero-lock path).
    BlockCache zero_cache(0);
    DatabaseEngineOptions hook_opts = options_;
    hook_opts.block_cache = &zero_cache;
    auto hooked_open = DatabaseEngine::Open(hook_opts, directory_ / "multiget-completion");
    ASSERT_TRUE(hooked_open.has_value());
    auto hooked_db = std::move(*hooked_open);
    ASSERT_TRUE(Put(*hooked_db, "a_sst", "A").has_value());
    ASSERT_TRUE(Put(*hooked_db, "z_sst", "Z").has_value());
    ASSERT_TRUE(Flush(*hooked_db).has_value());
    ASSERT_TRUE(Put(*hooked_db, "a_mem", "AM").has_value());
    // Warm table handles into PinnedTableCache so subsequent hooks observe only data reads.
    EXPECT_EQ(Get(*hooked_db, "a_sst"), "A");

    // (a) Slow path: caller reads "a_mem" (memtable -> immediate), helper pauses on "z_sst" read.
    {
        std::atomic<std::thread::id> caller_id{};
        std::latch helper_paused(1);
        std::latch release_helper(1);
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (op.starts_with("read ") && op.ends_with(".ldb") &&
                std::this_thread::get_id() != caller_id.load(std::memory_order_acquire)) {
                helper_paused.count_down();
                release_helper.wait();
            }
            return {};
        });
        const std::array<ByteView, 2> pair{AsBytes("a_mem"), AsBytes("z_sst")};
        auto fut = std::async(std::launch::async, [&] {
            caller_id.store(std::this_thread::get_id(), std::memory_order_release);
            return hooked_db->MultiGet(pair, {}, 2);
        });
        helper_paused.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        release_helper.count_down();
        const auto res = fut.get();
        file_system_.SetOperationHook({});
        ASSERT_EQ(res.size(), 2U);
        EXPECT_EQ(AsStringView(**res[0]), "AM");
        EXPECT_EQ(AsStringView(**res[1]), "Z");
    }

    // (b) Fast path: caller pauses on "a_sst" read while helper finishes "z_mem" in memtable.
    ASSERT_TRUE(Put(*hooked_db, "z_mem", "ZM").has_value());
    {
        std::atomic<std::thread::id> caller_id{};
        std::latch caller_paused(1);
        std::latch release_caller(1);
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (op.starts_with("read ") && op.ends_with(".ldb") &&
                std::this_thread::get_id() == caller_id.load(std::memory_order_acquire)) {
                caller_paused.count_down();
                release_caller.wait();
            }
            return {};
        });
        const std::array<ByteView, 2> pair{AsBytes("a_sst"), AsBytes("z_mem")};
        auto fut = std::async(std::launch::async, [&] {
            caller_id.store(std::this_thread::get_id(), std::memory_order_release);
            return hooked_db->MultiGet(pair, {}, 2);
        });
        caller_paused.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        release_caller.count_down();
        const auto res = fut.get();
        file_system_.SetOperationHook({});
        ASSERT_EQ(res.size(), 2U);
        EXPECT_EQ(AsStringView(**res[0]), "A");
        EXPECT_EQ(AsStringView(**res[1]), "ZM");
    }
}

TEST_F(DatabaseTest, ConcurrentGetMultiGetFlushAndCompactionAcrossPinThresholdBoundary) {
    DatabaseEngineOptions opts = options_;
    opts.executor = nullptr;
    // Clamped to MinOpenFiles = 74 -> TableCache capacity = 64 -> pin threshold = 32 live files.
    opts.max_open_files = 74;
    opts.memtable_size_threshold = 64U * 1024U;
    opts.max_write_buffer_number = 4;
    auto opened = DatabaseEngine::Open(opts, directory_ / "pin-threshold-stress");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    constexpr int SeedKeys = 32;
    for (int i = 0; i < SeedKeys; ++i) {
        ASSERT_TRUE(Put(*database, "seed-" + std::to_string(i), "v0").has_value());
    }
    ASSERT_TRUE(database->FlushMemTable().has_value());

    std::atomic<bool> stop{false};
    std::atomic<int> mismatches{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 6; ++r) {
        readers.emplace_back([&, r] {
            std::vector<std::byte> val;
            std::vector<std::string> batch_storage;
            std::vector<ByteView> batch_keys;
            for (int k = 0; k < 8; ++k) {
                batch_storage.push_back("seed-" + std::to_string((r * 5 + k) % SeedKeys));
            }
            for (const auto& s : batch_storage) {
                batch_keys.push_back(AsBytes(s));
            }
            int iter = 0;
            while (!stop.load(std::memory_order_acquire)) {
                if ((iter++ & 1) == 0) {
                    const auto found =
                        database->Get(batch_keys[static_cast<std::size_t>(iter % 8)], val);
                    if (!found.has_value() || !*found || AsStringView(val) != "v0") {
                        mismatches.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    const auto res = database->MultiGet(batch_keys, {}, (r % 2 == 0) ? 2U : 4U);
                    for (const auto& entry : res) {
                        if (!entry.has_value() || !entry->has_value() ||
                            AsStringView(**entry) != "v0") {
                            mismatches.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        });
    }

    // Drive flushes & compactions to create many small tables and cross live_files <= 32 <-> > 32.
    const std::string payload(512, 'p');
    for (int round = 0; round < 36; ++round) {
        const std::string prefix = "w" + std::to_string(round) + "-";
        for (int j = 0; j < 4; ++j) {
            ASSERT_TRUE(Put(*database, prefix + std::to_string(j), payload).has_value());
        }
        ASSERT_TRUE(database->FlushMemTable().has_value());
    }
    ASSERT_TRUE(database->CompactRange(std::nullopt, std::nullopt).has_value());

    stop.store(true, std::memory_order_release);
    for (auto& reader : readers) {
        reader.join();
    }
    EXPECT_EQ(mismatches.load(), 0);
    ASSERT_TRUE(database->Close().has_value());
}

}  // namespace database_test
}  // namespace modern_leveldb
