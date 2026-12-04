#include "database_test_support.h"

namespace modern_leveldb {
namespace database_test {

TEST_F(DatabaseTest, SchedulesTheNextFlushWhenTheMemtableSwitchesDuringCleanup) {
    const auto database = Open();
    const std::uint64_t first_log = Numbers(FileType::Log).back();
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    Fill(*database, "c");
    // Cleanup after the first flush removes the first log with the mutex
    // released; hold it there.
    Gate gate;
    const std::string removal = "remove " + Numbered(first_log, ".log");
    gate.Close([&](std::string_view operation) { return operation == removal; });
    file_system_.SetOperationHook(std::ref(gate));
    std::optional<int> ran;
    std::thread runner([&] { ran = executor_.RunAll(); });
    gate.WaitUntilReached();

    // The memtable switches while the first task is still scheduled, so that
    // task schedules the next flush when it ends.
    ASSERT_TRUE(Put(*database, "d", "1").has_value());
    EXPECT_EQ(executor_.queued(), 0U);
    gate.Open();
    runner.join();
    file_system_.SetOperationHook({});

    EXPECT_EQ(ran, 2);
    EXPECT_EQ(Numbers(FileType::Table).size(), 2U);
    EXPECT_EQ(Get(*database, "c"), Large());
    EXPECT_EQ(Get(*database, "d"), "1");
}

TEST_F(DatabaseTest, FlushesTheMemtableIntoATable) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    ASSERT_TRUE(Put(*database, "b", "2").has_value());
    const std::uint64_t old_log = Numbers(FileType::Log).back();

    ASSERT_TRUE(Flush(*database).has_value());

    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);
    // The flushed memtable's log is obsolete and removed.
    EXPECT_FALSE(Exists(Numbered(old_log, ".log")));
    EXPECT_EQ(Numbers(FileType::Log).size(), 1U);
    EXPECT_EQ(Get(*database, "a"), "1");
    EXPECT_EQ(Scan(*database), (std::vector<std::string>{"a=1", "b=2"}));
    EXPECT_TRUE(database->WaitForBackgroundWork().has_value());

    // An empty memtable switches and flushes too, and writes no table.
    ASSERT_TRUE(Flush(*database).has_value());
    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);
}

TEST_F(DatabaseTest, OpenRetriesAnObsoleteFileRemovalFailure) {
    auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    const std::uint64_t old_log = Numbers(FileType::Log).back();
    const std::string removal = "remove " + Numbered(old_log, ".log");
    bool failed_once = false;
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (!failed_once && operation == removal) {
            failed_once = true;
            return std::unexpected(Error::Io("injected cleanup failure"));
        }
        return {};
    });

    ASSERT_TRUE(Flush(*database).has_value());
    ASSERT_TRUE(failed_once);
    EXPECT_TRUE(Exists(Numbered(old_log, ".log")));
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());
    EXPECT_FALSE(state->sticky_error.has_value());
    file_system_.SetOperationHook({});

    database.reset();
    EXPECT_TRUE(Exists(Numbered(old_log, ".log")));
    database = Open();

    EXPECT_FALSE(Exists(Numbered(old_log, ".log")));
}

TEST_F(DatabaseTest, StopsWritesAfterAFailedFlush) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    std::optional<Status> flushed;
    std::thread flusher([&] { flushed = database->FlushMemTable(); });
    executor_.WaitForTask();
    const std::size_t start = file_system_.operations().size();
    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (OpensATable(operation)) {
            return std::unexpected(Error::Io("injected failure"));
        }
        return {};
    });
    executor_.RunAll();
    flusher.join();
    file_system_.SetOperationHook({});

    ASSERT_FALSE(flushed->has_value());
    EXPECT_EQ(flushed->error().message(), "injected failure");
    EXPECT_FALSE(Put(*database, "b", "1").has_value());
    EXPECT_EQ(Get(*database, "a"), "1");
    EXPECT_FALSE(database->WaitForBackgroundWork().has_value());
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());
    EXPECT_TRUE(state->immutable_memtable_bytes.has_value());
    EXPECT_EQ(state->protected_output_count, 0U);
    EXPECT_FALSE(state->background_work_scheduled);
    ASSERT_TRUE(state->sticky_error.has_value());
    EXPECT_EQ(state->sticky_error->message(), "injected failure");
    for (const std::string& operation : OperationsSince(start)) {
        EXPECT_FALSE(operation.starts_with("append MANIFEST-")) << operation;
        EXPECT_FALSE(operation.starts_with("remove ")) << operation;
    }
}

TEST_F(DatabaseTest, LateTableCompletionFailuresKeepTheImmutableAndItsRecoveryLogs) {
    for (const std::string_view boundary : {"sync", "close", "sync_directory"}) {
        SCOPED_TRACE(boundary);
        auto database = Open();
        executor_.RunAll();
        Fill(*database, "a");
        const std::uint64_t old_log = Numbers(FileType::Log).back();
        ASSERT_TRUE(Put(*database, "b", "acknowledged").has_value());
        const auto before = database->GetState();
        ASSERT_TRUE(before.has_value());
        const std::size_t start = file_system_.operations().size();
        bool reached = false;
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            const bool matches = boundary == "sync_directory" ? operation == "sync_directory db"
                                                              : operation.starts_with(boundary) &&
                                                                    operation.ends_with(".ldb");
            if (matches) {
                reached = true;
                return std::unexpected(Error::Io("late table completion failed"));
            }
            return {};
        });

        ASSERT_TRUE(executor_.RunOne());
        file_system_.SetOperationHook({});

        ASSERT_TRUE(reached);
        const auto after = database->GetState();
        ASSERT_TRUE(after.has_value());
        ASSERT_TRUE(after->sticky_error.has_value());
        EXPECT_EQ(after->sticky_error->message(), "late table completion failed");
        EXPECT_TRUE(after->immutable_memtable_bytes.has_value());
        EXPECT_FALSE(after->background_work_scheduled);
        EXPECT_EQ(after->protected_output_count, 0U);
        for (std::size_t level = 0; level < NumLevels; ++level) {
            EXPECT_EQ(after->levels[level].file_count, before->levels[level].file_count);
        }
        for (const auto& operation : OperationsSince(start)) {
            EXPECT_FALSE(operation.starts_with("append MANIFEST-")) << operation;
        }
        EXPECT_TRUE(Exists(Numbered(old_log, ".log")));
        EXPECT_EQ(Get(*database, "a"), Large());
        EXPECT_EQ(Get(*database, "b"), "acknowledged");
        EXPECT_FALSE(Put(*database, "later", "rejected").has_value());
        database.reset();
        database = Open();
        EXPECT_EQ(Get(*database, "a"), Large());
        EXPECT_EQ(Get(*database, "b"), "acknowledged");
        executor_.RunAll();
    }
}

TEST_F(DatabaseTest, FinishesOnlyTheCleanupBatchSelectedBeforeAForegroundError) {
    const auto database = Open();
    Fill(*database, "a");
    // A failed replacement-name barrier leaves a safely unused WAL number.
    FailInOperations(1);
    ASSERT_FALSE(Put(*database, "b", "not committed").has_value());
    ASSERT_TRUE(Put(*database, "b", "acknowledged").has_value());
    const auto logs = Numbers(FileType::Log);
    ASSERT_EQ(logs.size(), 3U);
    Gate cleanup;
    const std::string first_removal = "remove " + Numbered(logs[0], ".log");
    cleanup.Close([&](std::string_view operation) { return operation == first_removal; });
    file_system_.SetOperationHook(std::ref(cleanup));
    std::thread runner([&] { executor_.RunOne(); });
    cleanup.WaitUntilReached();

    FailInOperations(0);
    const Status failed = Put(*database, "uncertain", "rejected");
    cleanup.Open();
    runner.join();
    file_system_.SetOperationHook({});

    ASSERT_FALSE(failed.has_value());
    EXPECT_FALSE(Exists(Numbered(logs[0], ".log")));
    EXPECT_FALSE(Exists(Numbered(logs[1], ".log")));
    EXPECT_TRUE(Exists(Numbered(logs[2], ".log")));
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Get(*database, "b"), "acknowledged");
    EXPECT_EQ(Get(*database, "uncertain"), "<none>");
    EXPECT_EQ(executor_.queued(), 0U);
    EXPECT_FALSE(database->WaitForBackgroundWork().has_value());
    const std::size_t operations = file_system_.operations().size();
    EXPECT_FALSE(Put(*database, "later", "rejected").has_value());
    EXPECT_EQ(file_system_.operations().size(), operations);
}

TEST_F(DatabaseTest, KeepsObsoleteFilesAfterABackgroundError) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    const std::uint64_t old_log = Numbers(FileType::Log).back();
    std::optional<Status> flushed;
    std::thread flusher([&] { flushed = database->FlushMemTable(); });
    executor_.WaitForTask();
    Gate gate;
    gate.Close(OpensATable);
    file_system_.SetOperationHook(std::ref(gate));
    std::thread runner([&] { executor_.RunAll(); });
    gate.WaitUntilReached();

    // A write fails while the flush writes its table with the mutex released.
    FailInOperations(0);
    const Status failed = Put(*database, "b", "1");
    gate.Open();
    runner.join();
    flusher.join();
    file_system_.SetOperationHook({});

    ASSERT_FALSE(failed.has_value());
    ASSERT_FALSE(flushed->has_value());
    EXPECT_EQ(flushed->error().message(), "injected failure");
    // The flush installed its table, but cleanup stopped, so the old log stays.
    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);
    EXPECT_TRUE(Exists(Numbered(old_log, ".log")));
    EXPECT_EQ(Get(*database, "a"), "1");
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());
    EXPECT_FALSE(state->immutable_memtable_bytes.has_value());
    EXPECT_EQ(state->protected_output_count, 0U);
    ASSERT_TRUE(state->sticky_error.has_value());
    EXPECT_EQ(state->sticky_error->message(), failed.error().message());
    std::size_t installed_files = 0;
    for (const DatabaseEngineLevelState& level : state->levels) {
        installed_files += level.file_count;
    }
    EXPECT_EQ(installed_files, 1U);
}

TEST_F(DatabaseTest, SkipsBackgroundWorkAfterAnError) {
    const auto database = Open();
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    ASSERT_EQ(executor_.queued(), 1U);
    FailInOperations(0);
    ASSERT_FALSE(Put(*database, "c", "1").has_value());

    EXPECT_EQ(executor_.RunAll(), 1);
    EXPECT_TRUE(Numbers(FileType::Table).empty());
    EXPECT_EQ(Get(*database, "a"), Large());
}

TEST_F(DatabaseTest, StopsWritesWhenTheExecutorRejectsATask) {
    const auto database = Open();
    Fill(*database, "a");
    executor_.Reject(Error::Busy("rejected"));

    const Status failed = Put(*database, "b", "1");
    executor_.Reject(std::nullopt);

    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().message(), "rejected");
    EXPECT_FALSE(Put(*database, "c", "1").has_value());
    EXPECT_EQ(executor_.queued(), 0U);
    EXPECT_EQ(Get(*database, "a"), Large());
    const Status waited = database->WaitForBackgroundWork();
    ASSERT_FALSE(waited.has_value());
    EXPECT_EQ(waited.error().message(), "rejected");
}

TEST_F(DatabaseTest, StopsWritesWhenSchedulingThrows) {
    const auto database = Open();
    Fill(*database, "a");
    executor_.Throw(true);

    const Status failed = Put(*database, "b", "1");
    executor_.Throw(false);

    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::Aborted);
    EXPECT_EQ(executor_.queued(), 0U);
    EXPECT_EQ(Get(*database, "a"), Large());
    // No task stays marked as scheduled, so waiting and closing return.
    const Status waited = database->WaitForBackgroundWork();
    ASSERT_FALSE(waited.has_value());
    EXPECT_EQ(waited.error().code(), ErrorCode::Aborted);
}

TEST_F(DatabaseTest, StopsWritesWhenTheExecutorRejectsTheNextTask) {
    const auto database = Open();
    const std::uint64_t first_log = Numbers(FileType::Log).back();
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    Fill(*database, "c");
    Gate gate;
    const std::string removal = "remove " + Numbered(first_log, ".log");
    gate.Close([&](std::string_view operation) { return operation == removal; });
    file_system_.SetOperationHook(std::ref(gate));
    std::optional<int> ran;
    std::thread runner([&] { ran = executor_.RunAll(); });
    gate.WaitUntilReached();

    // The memtable switches during the first task's cleanup, and the executor
    // rejects the next flush that the task schedules when it ends.
    ASSERT_TRUE(Put(*database, "d", "1").has_value());
    executor_.Reject(Error::Busy("rejected"));
    gate.Open();
    runner.join();
    executor_.Reject(std::nullopt);
    file_system_.SetOperationHook({});

    EXPECT_EQ(ran, 1);
    EXPECT_EQ(executor_.queued(), 0U);
    const Status later = Put(*database, "e", "1");
    ASSERT_FALSE(later.has_value());
    EXPECT_EQ(later.error().message(), "rejected");
    EXPECT_EQ(Get(*database, "d"), "1");
    const Status waited = database->WaitForBackgroundWork();
    ASSERT_FALSE(waited.has_value());
    EXPECT_EQ(waited.error().message(), "rejected");
}

TEST_F(DatabaseTest, RecordsAnExceptionWhileTheFlushWritesItsTable) {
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
    EXPECT_EQ(flushed->error().code(), ErrorCode::Aborted);
    EXPECT_EQ(Get(*database, "a"), "1");
}

TEST_F(DatabaseTest, RecordsAnExceptionWhileTheFlushAppliesItsEdit) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    std::optional<Status> flushed;
    std::thread flusher([&] { flushed = database->FlushMemTable(); });
    executor_.WaitForTask();
    // The background call reacquires the mutex before it records the exception.
    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (operation.starts_with("append MANIFEST-")) {
            throw std::runtime_error("thrown");
        }
        return {};
    });
    executor_.RunAll();
    flusher.join();
    file_system_.SetOperationHook({});

    ASSERT_FALSE(flushed->has_value());
    EXPECT_EQ(flushed->error().code(), ErrorCode::Aborted);
}

TEST_F(DatabaseTest, WaitsForBackgroundWork) {
    const auto database = Open();
    EXPECT_TRUE(database->WaitForBackgroundWork().has_value());
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());

    std::optional<Status> waited;
    std::thread waiter([&] { waited = database->WaitForBackgroundWork(); });
    executor_.RunAll();
    waiter.join();
    EXPECT_TRUE(waited->has_value());
    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);
}

TEST_F(DatabaseTest, ClosesWhileATaskIsPendingAndRecoversAfterward) {
    {
        auto database = Open();
        Fill(*database, "a");
        ASSERT_TRUE(Put(*database, "b", "1").has_value());
        ASSERT_EQ(executor_.queued(), 1U);
        EXPECT_EQ(CloseWithQueuedTasks(database), 1);
    }
    EXPECT_TRUE(Numbers(FileType::Table).empty());

    // Recovery replays both logs.
    const auto database = Open();
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Get(*database, "b"), "1");
}

TEST_F(DatabaseTest, DiscardsAFlushThatFinishesWhileTheDatabaseCloses) {
    auto database = Open();
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    ASSERT_EQ(executor_.queued(), 1U);
    Gate synced;
    synced.Close([](std::string_view operation) { return operation == "sync_directory db"; });
    Gate closing;
    closing.Close(ClosesTheLog());
    file_system_.SetOperationHook([&](std::string_view operation) {
        static_cast<void>(synced(operation));
        return closing(operation);
    });
    std::thread runner([&] { executor_.RunOne(); });
    synced.WaitUntilReached();
    std::thread closer([&] { database.reset(); });
    closing.WaitUntilReached();
    const std::size_t start = file_system_.operations().size();
    closing.Open();
    synced.Open();
    closer.join();
    runner.join();
    file_system_.SetOperationHook({});

    for (const std::string& operation : OperationsSince(start)) {
        EXPECT_FALSE(operation.starts_with("append MANIFEST-")) << operation;
    }
    ASSERT_EQ(Numbers(FileType::Table).size(), 1U);

    database = Open();
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Get(*database, "b"), "1");
}

TEST_F(DatabaseTest, CompactsLevel0InTheBackground) {
    const auto database = Open();
    WarmUp(*database);
    for (std::uint32_t i = 1; i < Level0CompactionTrigger; ++i) {
        Cycle(*database);
        EXPECT_EQ(executor_.queued(), 0U);
    }
    // The flush that makes the fourth level-0 file schedules their compaction.
    Cycle(*database);
    ASSERT_EQ(Levels(), "4 1 1 0 0 0 0");
    ASSERT_EQ(executor_.queued(), 1U);
    const std::vector<std::vector<std::uint64_t>> before = Files();

    ASSERT_TRUE(executor_.RunOne());

    // The inputs of levels 0 and 1 become one new level-1 table and are removed.
    const std::vector<std::vector<std::uint64_t>> after = Files();
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    EXPECT_EQ(after[2], before[2]);
    for (const std::uint32_t level : {0U, 1U}) {
        for (const std::uint64_t number : before[level]) {
            EXPECT_FALSE(Exists(Numbered(number, ".ldb"))) << number;
            EXPECT_NE(after[1].front(), number);
        }
    }
    EXPECT_EQ(Numbers(FileType::Table).size(), 2U);
    EXPECT_EQ(executor_.queued(), 0U);
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Get(*database, "z"), "1");
    EXPECT_EQ(Scan(*database).size(), 2U);

    // A second compaction replaces the first one's level-1 output. Its file
    // number stopped being pending after the first edit was installed, so
    // cleanup removes it now.
    const std::uint64_t first_output = after[1].front();
    for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
        Cycle(*database);
    }
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    EXPECT_FALSE(Exists(Numbered(first_output, ".ldb")));
    EXPECT_EQ(Numbers(FileType::Table).size(), 2U);
}

TEST_F(DatabaseTest, IteratorPinDefersCompactionInputCleanupUntilOpen) {
    auto database = Open();
    WarmUp(*database);
    for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
        Cycle(*database);
    }
    ASSERT_EQ(Levels(), "4 1 1 0 0 0 0");
    ASSERT_EQ(executor_.queued(), 1U);
    const std::vector<std::vector<std::uint64_t>> before = Files();
    std::vector<std::uint64_t> inputs = before[0];
    inputs.insert(inputs.end(), before[1].begin(), before[1].end());
    auto iterator = database->NewIterator();
    ASSERT_TRUE(iterator->SeekToFirst().has_value());
    ASSERT_TRUE(iterator->valid());
    const std::size_t start = file_system_.operations().size();

    ASSERT_TRUE(executor_.RunOne());

    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    const std::vector<std::string> operations = OperationsSince(start);
    for (const std::uint64_t number : inputs) {
        EXPECT_TRUE(Exists(Numbered(number, ".ldb"))) << number;
        const std::string removal = "remove " + Numbered(number, ".ldb");
        EXPECT_EQ(std::ranges::find(operations, removal), operations.end()) << removal;
    }

    iterator.reset();
    for (const std::uint64_t number : inputs) {
        EXPECT_TRUE(Exists(Numbered(number, ".ldb"))) << number;
    }

    database.reset();
    for (const std::uint64_t number : inputs) {
        EXPECT_TRUE(Exists(Numbered(number, ".ldb"))) << number;
    }
    database = Open();

    for (const std::uint64_t number : inputs) {
        EXPECT_FALSE(Exists(Numbered(number, ".ldb"))) << number;
    }
}

TEST_F(DatabaseTest, MovesALoneFileToTheNextLevelWithoutRewritingIt) {
    {
        const auto database = Open();
    }
    // Four level-0 files that overlap nothing make a compaction that moves one.
    AddTables({{0, {"a"}}, {0, {"c"}}, {0, {"e"}}, {0, {"g"}}});
    const std::vector<std::uint64_t> tables = Numbers(FileType::Table);
    ASSERT_EQ(tables.size(), 4U);
    {
        // The first move cannot write the MANIFEST, which stops writes.
        const auto database = Open();
        ASSERT_EQ(executor_.queued(), 1U);
        file_system_.SetOperationHook([](std::string_view operation) -> Status {
            if (operation.starts_with("append MANIFEST-")) {
                return std::unexpected(Error::Io("injected failure"));
            }
            return {};
        });
        ASSERT_TRUE(executor_.RunOne());
        file_system_.SetOperationHook({});
        const Status failed = database->WaitForBackgroundWork();
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::Io);
        EXPECT_EQ(failed.error().message(), "injected failure");
        const auto state = database->GetState();
        ASSERT_TRUE(state.has_value());
        EXPECT_EQ(state->levels[0].file_count, 4U);
        EXPECT_EQ(state->levels[1].file_count, 0U);
        EXPECT_EQ(state->protected_output_count, 0U);
        EXPECT_FALSE(state->background_work_scheduled);
        ASSERT_TRUE(state->sticky_error.has_value());
        EXPECT_EQ(state->sticky_error->code(), ErrorCode::Io);
        EXPECT_EQ(state->sticky_error->message(), "injected failure");
    }
    EXPECT_EQ(Levels(), "4 0 0 0 0 0 0");

    const auto database = Open();
    ASSERT_EQ(executor_.queued(), 1U);
    const std::size_t start = file_system_.operations().size();
    ASSERT_TRUE(executor_.RunOne());
    // The move writes no table and removes nothing.
    for (const std::string& operation : OperationsSince(start)) {
        EXPECT_FALSE(operation.ends_with(".ldb")) << operation;
        EXPECT_FALSE(operation.starts_with("remove ")) << operation;
    }
    EXPECT_EQ(Levels(), "3 1 0 0 0 0 0");
    EXPECT_EQ(Numbers(FileType::Table), tables);
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->levels[0].file_count, 3U);
    EXPECT_EQ(state->levels[1].file_count, 1U);
    EXPECT_EQ(state->protected_output_count, 0U);
    EXPECT_FALSE(state->sticky_error.has_value());
    EXPECT_FALSE(state->background_work_scheduled);
    EXPECT_EQ(executor_.queued(), 0U);
    for (const std::string_view key : {"a", "c", "e", "g"}) {
        EXPECT_EQ(Get(*database, key), key);
    }
}

TEST_F(DatabaseTest, SchedulesACompactionWhenItOpens) {
    {
        auto database = Open();
        WarmUp(*database);
        for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
            Cycle(*database);
        }
        EXPECT_EQ(CloseWithQueuedTasks(database), 1);
    }
    ASSERT_EQ(Levels(), "4 1 1 0 0 0 0");

    // A rejected task fails the open.
    executor_.Reject(Error::Busy("rejected"));
    const Result<std::unique_ptr<DatabaseEngine>> rejected = TryOpen();
    executor_.Reject(std::nullopt);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().message(), "rejected");

    const auto database = Open();
    ASSERT_EQ(executor_.queued(), 1U);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    EXPECT_EQ(Get(*database, "a"), Large());
}

TEST_F(DatabaseTest, StopsWritesAfterACompactionFails) {
    {
        auto database = Open();
        WarmUp(*database);
        for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
            Cycle(*database);
        }
        EXPECT_EQ(CloseWithQueuedTasks(database), 1);
    }
    const std::vector<std::uint64_t> tables = Numbers(FileType::Table);
    // The compaction cannot open its output, sync the directory after its
    // outputs, or write the MANIFEST.
    for (const std::string_view failing :
         {"open_writable ", "sync_directory ", "append MANIFEST-"}) {
        SCOPED_TRACE(failing);
        const auto database = Open();
        ASSERT_EQ(executor_.queued(), 1U);
        const std::size_t start = file_system_.operations().size();
        file_system_.SetOperationHook([failing](std::string_view operation) -> Status {
            if (operation.starts_with(failing)) {
                return std::unexpected(Error::Io("injected failure"));
            }
            return {};
        });
        ASSERT_TRUE(executor_.RunOne());
        file_system_.SetOperationHook({});
        const Status later = Put(*database, "b", "1");
        ASSERT_FALSE(later.has_value());
        EXPECT_EQ(later.error().message(), "injected failure");
        EXPECT_EQ(Levels(), "4 1 1 0 0 0 0");
        EXPECT_EQ(Get(*database, "a"), Large());
        const auto state = database->GetState();
        ASSERT_TRUE(state.has_value());
        EXPECT_EQ(state->protected_output_count, 0U);
        EXPECT_FALSE(state->background_work_scheduled);
        ASSERT_TRUE(state->sticky_error.has_value());
        EXPECT_EQ(state->sticky_error->message(), "injected failure");
        for (const std::string& operation : OperationsSince(start)) {
            EXPECT_FALSE(operation.starts_with("remove ")) << operation;
            if (failing != "append MANIFEST-") {
                EXPECT_FALSE(operation.starts_with("append MANIFEST-")) << operation;
            }
        }
    }

    // Opening removes the failed outputs, and the compaction runs again.
    const auto database = Open();
    EXPECT_EQ(Numbers(FileType::Table), tables);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    EXPECT_EQ(Get(*database, "a"), Large());
}

TEST_F(DatabaseTest, AbortsACompactionWhenTheDatabaseCloses) {
    auto database = Open();
    WarmUp(*database);
    for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
        Cycle(*database);
    }
    ASSERT_EQ(executor_.queued(), 1U);
    const std::vector<std::uint64_t> tables = Numbers(FileType::Table);
    // Hold the compaction at its output's open, which follows the check before
    // its first entry, and then the destructor once it marks the database as
    // closing.
    Gate output;
    output.Close(OpensATable);
    Gate closing;
    closing.Close(ClosesTheLog());
    file_system_.SetOperationHook([&](std::string_view operation) {
        static_cast<void>(output(operation));
        return closing(operation);
    });
    std::thread runner([&] { executor_.RunOne(); });
    output.WaitUntilReached();
    std::thread closer([&] { database.reset(); });
    closing.WaitUntilReached();
    // Both threads wait in the hook, before their operations are logged.
    const std::size_t start = file_system_.operations().size();
    closing.Open();
    output.Open();
    closer.join();
    runner.join();
    file_system_.SetOperationHook({});

    // The compaction stopped before its next entry, so it never finished its
    // output, and the next open removes the output and compacts again.
    for (const std::string& operation : OperationsSince(start)) {
        EXPECT_FALSE(operation.starts_with("sync_directory ")) << operation;
    }
    EXPECT_EQ(Levels(), "4 1 1 0 0 0 0");
    database = Open();
    EXPECT_EQ(Numbers(FileType::Table), tables);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    EXPECT_EQ(Get(*database, "a"), Large());
}

TEST_F(DatabaseTest, DiscardsACompactionThatFinishesWhileTheDatabaseCloses) {
    auto database = Open();
    WarmUp(*database);
    for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
        Cycle(*database);
    }
    ASSERT_EQ(executor_.queued(), 1U);
    const std::vector<std::uint64_t> tables = Numbers(FileType::Table);
    // Hold the compaction at its directory sync after its last entry, and then
    // the destructor once it marks the database as closing.
    Gate synced;
    synced.Close(
        [](std::string_view operation) { return operation.starts_with("sync_directory "); });
    Gate closing;
    closing.Close(ClosesTheLog());
    file_system_.SetOperationHook([&](std::string_view operation) {
        static_cast<void>(synced(operation));
        return closing(operation);
    });
    std::thread runner([&] { executor_.RunOne(); });
    synced.WaitUntilReached();
    std::thread closer([&] { database.reset(); });
    closing.WaitUntilReached();
    closing.Open();
    synced.Open();
    closer.join();
    runner.join();
    file_system_.SetOperationHook({});

    // The finished compaction was not applied, so the next open removes its
    // output and compacts again.
    EXPECT_EQ(Levels(), "4 1 1 0 0 0 0");
    database = Open();
    EXPECT_EQ(Numbers(FileType::Table), tables);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    EXPECT_EQ(Get(*database, "a"), Large());
}

TEST_F(DatabaseTest, FlushesDuringACompactionSoThatWritersProceed) {
    const auto database = Open();
    WarmUp(*database);
    for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
        Cycle(*database);
    }
    ASSERT_EQ(executor_.queued(), 1U);
    // Hold ONLY the first table open (the compaction's output) while letting
    // concurrent flush table opens proceed unimpeded.
    Gate output;
    std::atomic<int> table_opens = 0;
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (OpensATable(operation) && ++table_opens == 1) {
            return output(operation);
        }
        return {};
    });
    output.Close([](std::string_view) { return true; });
    std::optional<bool> compaction_ran;
    std::thread compaction_runner([&] { compaction_ran = executor_.RunOne(); });
    output.WaitUntilReached();

    // A switch makes an immutable memtable and schedules a concurrent flush task,
    // and a write that needs another switch waits for the immutable slot.
    Fill(*database, "b");
    ASSERT_TRUE(Put(*database, "c", "1").has_value());
    EXPECT_EQ(executor_.queued(), 1U);
    Fill(*database, "d");
    std::future<Status> written =
        std::async(std::launch::async, [&] { return Put(*database, "e", "1"); });
    EXPECT_EQ(written.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);

    // Run the queued flush while compaction remains paused at its output open:
    // the writer unblocks immediately without waiting on compaction.
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(written.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_TRUE(written.get().has_value());
    ASSERT_TRUE(executor_.RunOne());

    output.Open();
    compaction_runner.join();
    file_system_.SetOperationHook({});

    EXPECT_EQ(compaction_ran, true);
    EXPECT_EQ(Levels(), "2 1 1 0 0 0 0");
    EXPECT_EQ(executor_.queued(), 0U);
    EXPECT_EQ(Get(*database, "b"), Large());
    EXPECT_EQ(Get(*database, "d"), Large());
    EXPECT_EQ(Get(*database, "e"), "1");
}

TEST_F(DatabaseTest, ConcurrentFlushCompletesAndUnblocksWritersWhileCompactionIsPaused) {
    // Declare hook state before database so teardown cannot destroy locals while
    // default background threads are still running.
    std::atomic<bool> compaction_paused = false;
    Gate compaction_gate;
    std::atomic<int> table_opens = 0;
    struct HookCleanup {
        MemoryFileSystem& fs;
        Gate& gate;
        ~HookCleanup() {
            gate.Open();
            fs.SetOperationHook({});
        }
    } cleanup{file_system_, compaction_gate};

    // Use default dual SerialExecutor lanes (no injected executor).
    DatabaseEngineOptions options = options_;
    options.executor = nullptr;
    auto opened = DatabaseEngine::Open(options, directory_);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    const auto database = std::move(*opened);

    // Warm up levels 2 and 1, then trigger L0 compaction by writing 4 L0 tables.
    auto flush_cycle = [&] {
        ASSERT_TRUE(Put(*database, "z", "1").has_value());
        Fill(*database, "a");
        ASSERT_TRUE(database->FlushMemTable().has_value());
    };
    flush_cycle();
    flush_cycle();
    ASSERT_EQ(Levels(), "0 1 1 0 0 0 0");

    // Pause the FIRST compaction table open (which starts once L0 hits 4).
    compaction_gate.Close([](std::string_view) { return true; });
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        // Hold only the 5th table open (after 4 L0 flushes, that is compaction's output).
        if (OpensATable(operation) && ++table_opens == 5) {
            compaction_paused.store(true, std::memory_order_release);
            return compaction_gate(operation);
        }
        return {};
    });

    for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
        flush_cycle();
    }
    compaction_gate.WaitUntilReached();
    ASSERT_TRUE(compaction_paused.load(std::memory_order_acquire));

    // While compaction is completely blocked at its table open, writers switch
    // memtables and the dedicated flush lane completes BOTH flushes and unblocks
    // the writer WITHOUT resuming compaction!
    Fill(*database, "b");
    ASSERT_TRUE(Put(*database, "c", "1").has_value());
    Fill(*database, "d");
    ASSERT_TRUE(Put(*database, "e", "1").has_value());
    ASSERT_TRUE(database->FlushMemTable().has_value());

    // Compaction is STILL paused, yet both flushes landed in L0 and reads see all keys.
    EXPECT_EQ(Get(*database, "b"), Large());
    EXPECT_EQ(Get(*database, "d"), Large());
    EXPECT_EQ(Get(*database, "e"), "1");

    compaction_gate.Open();
    ASSERT_TRUE(database->WaitForBackgroundWork().has_value());
    file_system_.SetOperationHook({});
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Get(*database, "b"), Large());
    EXPECT_EQ(Get(*database, "d"), Large());
    EXPECT_EQ(Get(*database, "e"), "1");
}

TEST_F(DatabaseTest, StopsACompactionWhoseFlushFails) {
    const auto database = Open();
    WarmUp(*database);
    for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
        Cycle(*database);
    }
    ASSERT_EQ(executor_.queued(), 1U);
    // Hold the compaction at its first table open, and fail the concurrent flush's
    // table open so the compaction stops via its lock-free stop flag.
    Gate output;
    std::atomic<int> opened = 0;
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (OpensATable(operation)) {
            const int which = ++opened;
            if (which == 1) {
                return output(operation);
            }
            if (which == 2) {
                return std::unexpected(Error::Io("injected failure"));
            }
        }
        return {};
    });
    output.Close([](std::string_view) { return true; });

    std::thread compaction_runner([&] { executor_.RunOne(); });
    output.WaitUntilReached();

    Fill(*database, "b");
    ASSERT_TRUE(Put(*database, "c", "1").has_value());
    // Run the queued concurrent flush on another thread while compaction is paused.
    ASSERT_TRUE(executor_.RunOne());

    output.Open();
    compaction_runner.join();
    file_system_.SetOperationHook({});

    // The failed flush sets the sticky error and stops the compaction; neither is applied.
    const Status failed = database->WaitForBackgroundWork();
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().message(), "injected failure");
    EXPECT_EQ(Levels(), "4 1 1 0 0 0 0");
    EXPECT_FALSE(Put(*database, "d", "1").has_value());
    EXPECT_EQ(Get(*database, "b"), Large());
    EXPECT_EQ(Get(*database, "c"), "1");
}

TEST_F(DatabaseTest, QueuesMultipleImmutablesAndFlushesFifoPreservingRecoveryLogs) {
    DatabaseEngineOptions options = options_;
    options.max_write_buffer_number = 4;  // 1 mutable + 3 queued immutables

    auto opened = DatabaseEngine::Open(options, directory_);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    // Queue 3 immutables without running any flush, overwriting key "shared"
    // across generations to verify newest-to-oldest read precedence.
    const std::uint64_t log1 = Numbers(FileType::Log).back();
    ASSERT_TRUE(Put(*database, "shared", "from-m1").has_value());
    ASSERT_TRUE(Put(*database, "k1", "v1").has_value());
    Fill(*database, "pad1");
    ASSERT_TRUE(Put(*database, "shared", "from-m2").has_value());
    const std::uint64_t log2 = Numbers(FileType::Log).back();
    ASSERT_TRUE(Put(*database, "k2", "v2").has_value());
    Fill(*database, "pad2");
    ASSERT_TRUE(Put(*database, "shared", "from-m3").has_value());
    const std::uint64_t log3 = Numbers(FileType::Log).back();
    ASSERT_TRUE(Put(*database, "k3", "v3").has_value());
    Fill(*database, "pad3");
    ASSERT_TRUE(Put(*database, "k4", "v4").has_value());
    const std::uint64_t log4 = Numbers(FileType::Log).back();

    ASSERT_EQ(Numbers(FileType::Log).size(), 4U);
    EXPECT_EQ(Get(*database, "shared"), "from-m3");
    EXPECT_EQ(Get(*database, "k1"), "v1");
    EXPECT_EQ(Get(*database, "k2"), "v2");
    EXPECT_EQ(Get(*database, "k3"), "v3");
    EXPECT_EQ(Get(*database, "k4"), "v4");

    // Flush ONLY the oldest immutable (m1): only log1 may be removed; logs 2, 3, 4
    // must remain for crash recovery of m2, m3, m4.
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_FALSE(Exists(Numbered(log1, ".log")));
    EXPECT_TRUE(Exists(Numbered(log2, ".log")));
    EXPECT_TRUE(Exists(Numbered(log3, ".log")));
    EXPECT_TRUE(Exists(Numbered(log4, ".log")));
    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);

    // Close with remaining queued tasks skipped, simulating a crash before m2/m3 flush.
    static_cast<void>(CloseWithQueuedTasks(database));
    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);

    // Reopen and verify every key across the flushed SSTable + replayed logs 2, 3, 4.
    opened = DatabaseEngine::Open(options, directory_);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    database = std::move(*opened);
    EXPECT_EQ(Get(*database, "k1"), "v1");
    EXPECT_EQ(Get(*database, "k2"), "v2");
    EXPECT_EQ(Get(*database, "k3"), "v3");
    EXPECT_EQ(Get(*database, "k4"), "v4");
    EXPECT_EQ(Get(*database, "shared"), "from-m3");
}

TEST_F(DatabaseTest, ReadsAndWritesProceedDuringObsoleteFileListingAndErrorAbortsSelection) {
    const auto database = Open();
    const std::uint64_t old_log = Numbers(FileType::Log).back();
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());

    Gate list_gate;
    list_gate.Close([](std::string_view operation) { return operation == "list db"; });
    std::atomic<bool> fail_next_log_append = false;
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (fail_next_log_append.load(std::memory_order_acquire) &&
            operation.starts_with("append ") && operation.ends_with(".log")) {
            return std::unexpected(Error::Io("foreground write failed during list"));
        }
        return list_gate(operation);
    });

    std::thread runner([&] { executor_.RunOne(); });
    list_gate.WaitUntilReached();

    // Reads, state inspection, and writes proceed without blocking on ListDirectory.
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_TRUE(Put(*database, "c", "2").has_value());
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());

    // A sticky error recorded while listing is unlocked must prevent selecting
    // and deleting obsolete files once the mutex is reacquired.
    fail_next_log_append.store(true, std::memory_order_release);
    const Status failed = Put(*database, "d", "3");
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().message(), "foreground write failed during list");

    list_gate.Open();
    runner.join();
    file_system_.SetOperationHook({});

    EXPECT_TRUE(Exists(Numbered(old_log, ".log")));
}

TEST_F(DatabaseTest, ExplicitCloseSurfacesWalCloseFailure) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (operation.starts_with("close ") && operation.ends_with(".log")) {
            return std::unexpected(Error::Io("wal close failed"));
        }
        return {};
    });

    const Status closed = database->Close();
    file_system_.SetOperationHook({});
    ASSERT_FALSE(closed.has_value());
    EXPECT_EQ(closed.error().code(), ErrorCode::Io);
    EXPECT_EQ(closed.error().message(), "wal close failed");
}

TEST_F(DatabaseTest, CompactRangeHandlesBoundedRangesLevelSixChunkingAndErrors) {
    {
        const auto seeded = Open();
    }
    // Seed disjoint tables across L1 (for multi-file range chunking) and L6.
    AddTables({{1, {"a", "b"}}, {1, {"d", "e"}}, {1, {"g", "h"}}, {1, {"j", "k"}},
               {6, {"d", "g"}}});

    DatabaseEngineOptions options = options_;
    options.executor = nullptr;
    auto opened = DatabaseEngine::Open(options, directory_);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    // Delete a key that currently lives at Level 6, then run a bounded CompactRange
    // covering [c, i] so tables before "c" and after "i" stay skipped while "d" is
    // compacted down to Level 6.
    ASSERT_TRUE(Delete(*database, "d").has_value());
    ASSERT_TRUE(database->CompactRange(AsBytes("c"), AsBytes("i")).has_value());
    EXPECT_EQ(Get(*database, "a"), "a");
    EXPECT_EQ(Get(*database, "d"), "<none>");
    EXPECT_EQ(Get(*database, "g"), "g");
    EXPECT_EQ(Get(*database, "j"), "j");
    EXPECT_GE(database->GetStats().compaction_trivial_moves, 1U);

    // PickRangeCompaction rejects level + 1 >= NumLevels and respects target_file_size chunking.
    const InternalKeyComparator internal_cmp(BytewiseComparator());
    const auto empty_version = std::make_shared<const Version>();
    EXPECT_FALSE(PickRangeCompaction(empty_version, internal_cmp, NumLevels - 1, std::nullopt,
                                     std::nullopt, std::uint64_t{1} << 20U)
                     .has_value());
    {
        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(1, FileMetadata{.number = 100,
                                                 .file_size = 600,
                                                 .smallest = InternalKey::Create(AsBytes("a"), 1,
                                                                                 ValueKind::Value)
                                                                 .value(),
                                                 .largest = InternalKey::Create(AsBytes("b"), 1,
                                                                                ValueKind::Value)
                                                                .value()})
                        .has_value());
        ASSERT_TRUE(edit.AddFile(1, FileMetadata{.number = 101,
                                                 .file_size = 600,
                                                 .smallest = InternalKey::Create(AsBytes("c"), 1,
                                                                                 ValueKind::Value)
                                                                 .value(),
                                                 .largest = InternalKey::Create(AsBytes("d"), 1,
                                                                                ValueKind::Value)
                                                                .value()})
                        .has_value());
        VersionBuilder builder(internal_cmp, *empty_version);
        ASSERT_TRUE(builder.Apply(edit).has_value());
        auto built = builder.Build();
        ASSERT_TRUE(built.has_value());
        const auto chunked_version = std::make_shared<const Version>(std::move(*built));
        const auto picked = PickRangeCompaction(chunked_version, internal_cmp, 1, std::nullopt,
                                                std::nullopt, /*target_file_size=*/1000);
        ASSERT_TRUE(picked.has_value());
        EXPECT_EQ(picked->inputs[0].size(), 1U);
    }

    // Half-open ranges, out-of-range skip (before_end == false), and end == last_user break.
    ASSERT_TRUE(database->CompactRange(AsBytes("a"), std::nullopt).has_value());
    ASSERT_TRUE(database->CompactRange(std::nullopt, AsBytes("g")).has_value());
    {
        auto boundary_dir = directory_ / "range-boundaries";
        {
            auto tmp = DatabaseEngine::Open(options_, boundary_dir);
            ASSERT_TRUE(tmp.has_value());
        }
        // Add disjoint L1 files [d, e] and [j, k] plus L2 [a, z] to test both
        // before_end == false ([a, c] before [d, e]) and last_user == *end ([d, e]).
        const InternalKeyComparator cmp(BytewiseComparator());
        auto vs = VersionSet::Recover(file_system_, boundary_dir, cmp);
        ASSERT_TRUE(vs.has_value());
        TableCache cache(file_system_, boundary_dir, cmp, TableOptions(), 16);
        VersionEdit edit;
        SequenceNumber seq = (*vs)->last_sequence();
        for (const auto& [lvl, ks] : std::vector<std::pair<std::uint32_t, std::vector<std::string>>>{
                 {1, {"d", "e"}}, {1, {"j", "k"}}, {2, {"a", "z"}}}) {
            MemTable mt(BytewiseComparator());
            for (const auto& k : ks) {
                mt.Add(++seq, ValueKind::Value, AsBytes(k), AsBytes(k));
            }
            auto built = BuildTable(file_system_, boundary_dir, cmp, TableBuilderOptions(), cache,
                                    mt, (*vs)->NewFileNumber());
            ASSERT_TRUE(built.has_value() && built->has_value());
            ASSERT_TRUE(edit.AddFile(lvl, std::move(built).value().value()).has_value());
        }
        (*vs)->SetLastSequence(seq);
        ASSERT_TRUE((*vs)->LogAndApply(std::move(edit)).has_value());
        vs->reset();

        DatabaseEngineOptions dual = options_;
        dual.executor = nullptr;
        auto opened_b = DatabaseEngine::Open(dual, boundary_dir);
        ASSERT_TRUE(opened_b.has_value());
        ASSERT_TRUE((*opened_b)->CompactRange(AsBytes("a"), AsBytes("c")).has_value());
        ASSERT_TRUE((*opened_b)->CompactRange(AsBytes("d"), AsBytes("e")).has_value());
    }

    // CompactRange returns Aborted after Close().
    ASSERT_TRUE(database->Close().has_value());
    const Status after_close = database->CompactRange(std::nullopt, std::nullopt);
    ASSERT_FALSE(after_close.has_value());
    EXPECT_EQ(after_close.error().code(), ErrorCode::Aborted);
}

TEST_F(DatabaseTest, CompactRangeAndBackgroundPathsHandleExceptionsAndStickyErrors) {
    // 1. Exception during manual CompactRange RewriteCompaction cleans outputs and records sticky error.
    {
        DatabaseEngineOptions opts = options_;
        opts.executor = nullptr;
        auto opened = DatabaseEngine::Open(opts, directory_ / "manual-ex");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "a", "1").has_value());
        ASSERT_TRUE(Put(*database, "z", "1").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());
        ASSERT_TRUE(Put(*database, "a", "2").has_value());
        ASSERT_TRUE(Put(*database, "z", "2").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());
        ASSERT_TRUE(Put(*database, "a", "3").has_value());
        std::atomic<int> table_opens = 0;
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            // 1st table open is CompactRange's initial FlushMemTable(); 2nd is RewriteCompaction.
            if (OpensATable(operation) && ++table_opens == 2) {
                throw std::runtime_error("manual compaction boom");
            }
            return {};
        });
        EXPECT_THROW(static_cast<void>(database->CompactRange(std::nullopt, std::nullopt)),
                     std::runtime_error);
        file_system_.SetOperationHook({});
        const Status after_ex = database->CompactRange(std::nullopt, std::nullopt);
        ASSERT_FALSE(after_ex.has_value());
        EXPECT_EQ(after_ex.error().code(), ErrorCode::Aborted);
    }

    // 2. Exception during shared-executor BackgroundCompaction.
    {
        const auto database = Open();
        WarmUp(*database);
        for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
            Cycle(*database);
        }
        ASSERT_EQ(executor_.queued(), 1U);
        file_system_.SetOperationHook([](std::string_view operation) -> Status {
            if (OpensATable(operation)) {
                throw std::runtime_error("bg compaction boom");
            }
            return {};
        });
        ASSERT_TRUE(executor_.RunOne());
        file_system_.SetOperationHook({});
        const Status waited = database->WaitForBackgroundWork();
        ASSERT_FALSE(waited.has_value());
        EXPECT_EQ(waited.error().code(), ErrorCode::Aborted);
    }

    // 3. Exception during dual-lane FlushCall.
    {
        DatabaseEngineOptions dual = options_;
        dual.executor = nullptr;
        auto opened = DatabaseEngine::Open(dual, directory_ / "dual-ex");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        file_system_.SetOperationHook([](std::string_view operation) -> Status {
            if (OpensATable(operation)) {
                throw std::runtime_error("dual flush boom");
            }
            return {};
        });
        ASSERT_TRUE(Put(*database, "x", "1").has_value());
        const Status flushed = database->FlushMemTable();
        file_system_.SetOperationHook({});
        ASSERT_FALSE(flushed.has_value());
        EXPECT_EQ(flushed.error().code(), ErrorCode::Aborted);
    }

    // 4. Exception during RemoveObsoleteFiles ListDirectory and RemoveFile.
    {
        auto opened = DatabaseEngine::Open(options_, directory_ / "list-ex");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "k", "v").has_value());
        file_system_.SetOperationHook([](std::string_view operation) -> Status {
            if (operation.starts_with("list ")) {
                throw std::runtime_error("list boom");
            }
            return {};
        });
        static_cast<void>(Flush(*database));
        file_system_.SetOperationHook({});
        const Status list_failed = database->WaitForBackgroundWork();
        ASSERT_FALSE(list_failed.has_value());
        EXPECT_EQ(list_failed.error().code(), ErrorCode::Aborted);
    }
    {
        auto opened = DatabaseEngine::Open(options_, directory_ / "remove-ex");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "k", "v").has_value());
        file_system_.SetOperationHook([](std::string_view operation) -> Status {
            if (operation.starts_with("remove ") && operation.ends_with(".log")) {
                throw std::runtime_error("remove boom");
            }
            return {};
        });
        static_cast<void>(Flush(*database));
        file_system_.SetOperationHook({});
        const Status remove_failed = database->WaitForBackgroundWork();
        ASSERT_FALSE(remove_failed.has_value());
        EXPECT_EQ(remove_failed.error().code(), ErrorCode::Aborted);
    }

    // 5. Dual-lane CompactionCall exception, CompactRange I/O error & Close() abort,
    //    manual_compaction_active_ / manual_compactions_waiting_ overlap, and
    //    pending_manifest_number_ protection during concurrent RemoveObsoleteFiles.
    {
        DatabaseEngineOptions dual = options_;
        dual.executor = nullptr;
        auto opened = DatabaseEngine::Open(dual, directory_ / "dual-compact-ex");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        for (int i = 0; i < 2; ++i) {
            ASSERT_TRUE(Put(*database, "z", "1").has_value());
            Fill(*database, "a");
            ASSERT_TRUE(database->FlushMemTable().has_value());
        }
        std::atomic<int> table_opens = 0;
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            if (OpensATable(operation) && ++table_opens == 5) {
                throw std::runtime_error("dual compaction boom");
            }
            return {};
        });
        for (std::uint32_t i = 0; i < Level0CompactionTrigger; ++i) {
            ASSERT_TRUE(Put(*database, "z", "1").has_value());
            Fill(*database, "a");
            const Status flushed = database->FlushMemTable();
            if (i + 1 < Level0CompactionTrigger) {
                ASSERT_TRUE(flushed.has_value()) << flushed.error().ToString();
            } else if (!flushed.has_value()) {
                EXPECT_EQ(flushed.error().code(), ErrorCode::Aborted);
            }
        }
        const Status waited = database->WaitForBackgroundWork();
        file_system_.SetOperationHook({});
        ASSERT_FALSE(waited.has_value());
        EXPECT_EQ(waited.error().code(), ErrorCode::Aborted);
    }

    // CompactRange returning StickyError on I/O failure during RewriteCompaction.
    {
        DatabaseEngineOptions dual = options_;
        dual.executor = nullptr;
        auto opened = DatabaseEngine::Open(dual, directory_ / "manual-io-err");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "a", "1").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());
        ASSERT_TRUE(Put(*database, "a", "2").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());
        ASSERT_TRUE(Put(*database, "a", "3").has_value());
        std::atomic<int> table_opens = 0;
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            if (OpensATable(operation) && ++table_opens == 2) {
                return std::unexpected(Error::Io("manual compaction io failed"));
            }
            return {};
        });
        const Status manual_err = database->CompactRange(std::nullopt, std::nullopt);
        file_system_.SetOperationHook({});
        ASSERT_FALSE(manual_err.has_value());
        EXPECT_EQ(manual_err.error().code(), ErrorCode::Io);
    }

    // CompactRange aborted by Close() + RewriteCompaction non-Aborted I/O error during closing_.
    {
        Gate compact_gate;
        std::atomic<int> table_opens = 0;
        struct HookReset {
            MemoryFileSystem& fs;
            Gate& gate;
            ~HookReset() {
                gate.Open();
                fs.SetOperationHook({});
            }
        } reset{file_system_, compact_gate};

        DatabaseEngineOptions dual = options_;
        dual.executor = nullptr;
        auto opened = DatabaseEngine::Open(dual, directory_ / "manual-close-io");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "a", "1").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());
        ASSERT_TRUE(Put(*database, "a", "2").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());
        ASSERT_TRUE(Put(*database, "a", "3").has_value());

        compact_gate.Close([](std::string_view) { return true; });
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            if (OpensATable(operation) && ++table_opens == 2) {
                static_cast<void>(compact_gate(operation));
                return std::unexpected(Error::Io("io error during closing"));
            }
            return {};
        });
        std::future<Status> manual = std::async(
            std::launch::async, [&] { return database->CompactRange(std::nullopt, std::nullopt); });
        compact_gate.WaitUntilReached();

        // While manual_compaction_active_ == true, inspect GetState() and trigger a concurrent flush.
        const auto mid_state = database->GetState();
        ASSERT_TRUE(mid_state.has_value());
        EXPECT_TRUE(mid_state->background_work_scheduled);
        ASSERT_TRUE(Put(*database, "b", "while-manual").has_value());
        ASSERT_TRUE(database->FlushMemTable().has_value());

        // Start Close() while manual compaction is paused, then release manual compaction to hit
        // closing_ + non-Aborted I/O error.
        Gate close_log;
        close_log.Close([](std::string_view op) {
            return op.starts_with("close ") && op.ends_with(".log");
        });
        file_system_.SetOperationHook([&](std::string_view op) -> Status { return close_log(op); });
        std::future<Status> closing =
            std::async(std::launch::async, [&] { return database->Close(); });
        close_log.WaitUntilReached();
        close_log.Open();
        compact_gate.Open();
        const Status manual_status = manual.get();
        const Status close_status = closing.get();
        EXPECT_FALSE(manual_status.has_value());
        EXPECT_FALSE(close_status.has_value());
        EXPECT_EQ(close_status.error().code(), ErrorCode::Io);
    }

    // CollectObsoleteFiles preserves pending_manifest_number_ while MANIFEST rotation is unlocked,
    // and CompactRange waits while an active compaction holds the compaction slot.
    {
        auto dir = directory_ / "pending-manifest-cleanup";
        Gate compact_open_gate;
        Gate list_gate;
        Gate dbtmp_gate;
        Gate flush8_open_gate;
        struct HookReset {
            MemoryFileSystem& fs;
            Gate& g1;
            Gate& g2;
            Gate& g3;
            Gate& g4;
            ~HookReset() {
                g1.Open();
                g2.Open();
                g3.Open();
                g4.Open();
                fs.SetOperationHook({});
            }
        } reset{file_system_, compact_open_gate, list_gate, dbtmp_gate, flush8_open_gate};

        DatabaseEngineOptions dual = options_;
        dual.executor = nullptr;
        dual.max_manifest_file_size = 1;  // Rotate MANIFEST on every edit after the first.
        auto opened = DatabaseEngine::Open(dual, dir);
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);

        // Warm up 2 tables (L2, L1) + 3 L0 tables.
        for (int i = 0; i < 5; ++i) {
            ASSERT_TRUE(Put(*database, "z", "1").has_value());
            Fill(*database, "a");
            ASSERT_TRUE(database->FlushMemTable().has_value());
        }

        // Next flush (table #1 under hook) triggers L0 compaction (table #2 under hook).
        // Pause compaction at OpensATable #2 so flush #3 can run and pause at list_gate.
        std::atomic<int> hooked_table_opens = 0;
        std::atomic<bool> arm_list = false;
        std::atomic<bool> arm_dbtmp = false;
        std::atomic<bool> arm_flush8 = false;
        compact_open_gate.Close([](std::string_view) { return true; });
        list_gate.Close([](std::string_view) { return true; });
        dbtmp_gate.Close([](std::string_view) { return true; });
        flush8_open_gate.Close([](std::string_view) { return true; });
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (OpensATable(op)) {
                const int n = ++hooked_table_opens;
                if (n == 2) {
                    return compact_open_gate(op);
                }
                if (arm_flush8.exchange(false, std::memory_order_acq_rel)) {
                    return flush8_open_gate(op);
                }
            }
            if (op.starts_with("list ") && arm_list.exchange(false, std::memory_order_acq_rel)) {
                return list_gate(op);
            }
            if (op.starts_with("sync ") && op.ends_with(".dbtmp") &&
                arm_dbtmp.exchange(false, std::memory_order_acq_rel)) {
                return dbtmp_gate(op);
            }
            return {};
        });

        // Flush #6 (4th L0 table) triggers L0 compaction, which pauses at compact_open_gate.
        ASSERT_TRUE(Put(*database, "z", "1").has_value());
        Fill(*database, "a");
        ASSERT_TRUE(database->FlushMemTable().has_value());
        compact_open_gate.WaitUntilReached();

        // Start Flush #7 while compaction is paused; Flush #7 pauses inside RemoveObsoleteFiles's ListDirectory.
        arm_list.store(true, std::memory_order_release);
        ASSERT_TRUE(Put(*database, "k7", "v7").has_value());
        std::future<Status> flush7 =
            std::async(std::launch::async, [&] { return database->FlushMemTable(); });
        list_gate.WaitUntilReached();
        ASSERT_TRUE(flush7.get().has_value());

        // Release compaction so it finishes its table and pauses at sync *.dbtmp with pending_manifest_number_ set.
        arm_dbtmp.store(true, std::memory_order_release);
        compact_open_gate.Open();
        dbtmp_gate.WaitUntilReached();

        // Resume Flush #7's RemoveObsoleteFiles while compaction holds pending_manifest_number_!
        // Start CompactRange (whose Flush #8 starts on flush_executor_ ONLY after Flush #7 finished CollectObsoleteFiles!).
        arm_flush8.store(true, std::memory_order_release);
        list_gate.Open();
        ASSERT_TRUE(Put(*database, "k8", "v8").has_value());
        std::future<Status> manual = std::async(
            std::launch::async, [&] { return database->CompactRange(std::nullopt, std::nullopt); });
        flush8_open_gate.WaitUntilReached();

        // Flush #7 has definitely completed CollectObsoleteFiles while dbtmp_gate was closed.
        // Release both gates: compaction MUST succeed (proving *.dbtmp was NOT deleted!).
        flush8_open_gate.Open();
        dbtmp_gate.Open();
        ASSERT_TRUE(manual.get().has_value());
        ASSERT_TRUE(database->WaitForBackgroundWork().has_value());
        EXPECT_EQ(Get(*database, "k7"), "v7");
        EXPECT_EQ(Get(*database, "k8"), "v8");
    }

    // 6. PickCompaction returning nullopt when a flush clears a queued seek compaction,
    //    shared-executor CompactRange concurrency (manual_compaction_active_,
    //    manual_compactions_waiting_, flush_running_ == true, compaction_running_ == true),
    //    CompactRange waking to sticky_error_ after waiting on active compaction, and
    //    CompactRange waiting on flush_committing_deeper_level_.
    {
        auto dir = directory_ / "seek-cleared-by-flush";
        auto opened = DatabaseEngine::Open(options_, dir);
        ASSERT_TRUE(opened.has_value());
        const auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "z", "1").has_value());
        for (int i = 0; i < 2; ++i) {
            Fill(*database, "a");
            ASSERT_TRUE(Put(*database, "z", "2").has_value());
            ASSERT_TRUE(executor_.RunOne());
        }
        for (int i = 0; i < 105; ++i) {
            ASSERT_EQ(Get(*database, "m"), "<none>");
        }
        // Seek compaction queued 1 task. Switching memtable queues a 2nd task; the first
        // RunOne prioritizes Flush (installing a new Version that clears seek_statistics_),
        // and the second RunOne enters Compact() where PickCompaction returns nullopt.
        ASSERT_EQ(executor_.queued(), 1U);
        Fill(*database, "b");
        ASSERT_TRUE(Put(*database, "c", "1").has_value());
        ASSERT_EQ(executor_.queued(), 2U);
        ASSERT_TRUE(executor_.RunOne());
        ASSERT_TRUE(executor_.RunOne());
    }

    // Shared-executor: concurrent Flush + Compaction (hits flush_running_ == true on 2nd worker),
    // CompactRange waking to sticky_error_ after waiting behind failing compaction, and
    // SharedBackgroundCall seeing manual_compaction_active_ == true.
    {
        auto dir = directory_ / "shared-overlap";
        auto opened = DatabaseEngine::Open(options_, dir);
        ASSERT_TRUE(opened.has_value());
        const auto database = std::move(*opened);
        // Warm up L2, L1, and 4 L0 tables.
        for (int i = 0; i < 6; ++i) {
            ASSERT_TRUE(Put(*database, "z", "1").has_value());
            Fill(*database, "a");
            EncodedWriteBatch empty;
            ASSERT_TRUE(database->Write(empty, false).has_value());
            ASSERT_TRUE(executor_.RunOne());
        }
        // 1 compaction task is queued. Switch memtable -> 2nd task queued.
        // Hold Flush on OpensATable so worker 2 enters SharedBackgroundCall while flush_running_ == true
        // and starts Compaction (which then fails with IO while CompactRange waits behind it!).
        ASSERT_EQ(executor_.queued(), 1U);
        Fill(*database, "b");
        ASSERT_TRUE(Put(*database, "c", "1").has_value());
        ASSERT_EQ(executor_.queued(), 2U);

        Gate flush_gate;
        Gate compact_gate;
        struct HookReset {
            MemoryFileSystem& fs;
            Gate& g1;
            Gate& g2;
            ~HookReset() {
                g1.Open();
                g2.Open();
                fs.SetOperationHook({});
            }
        } reset{file_system_, flush_gate, compact_gate};
        std::atomic<int> opens = 0;
        flush_gate.Close([](std::string_view) { return true; });
        compact_gate.Close([](std::string_view) { return true; });
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (OpensATable(op)) {
                const int n = ++opens;
                if (n == 1) {
                    return flush_gate(op);
                }
                if (n == 2) {
                    static_cast<void>(compact_gate(op));
                    return std::unexpected(Error::Io("shared compaction io failed"));
                }
            }
            return {};
        });

        std::thread flush_worker([&] { ASSERT_TRUE(executor_.RunOne()); });
        flush_gate.WaitUntilReached();
        std::thread compact_worker([&] { ASSERT_TRUE(executor_.RunOne()); });
        compact_gate.WaitUntilReached();

        // Now compaction_running_ == true and flush_running_ == true. Release flush so
        // CompactRange's FlushMemTable finishes and CompactRange enters wait behind compaction_running_.
        flush_gate.Open();
        flush_worker.join();
        std::future<Status> manual = std::async(
            std::launch::async, [&] { return database->CompactRange(std::nullopt, std::nullopt); });
        executor_.WaitForTask();
        ASSERT_TRUE(executor_.RunOne());  // Completes CompactRange's FlushMemTable.
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        // Release compact_gate -> compaction fails with IO -> CompactRange wakes and returns StickyError.
        compact_gate.Open();
        compact_worker.join();
        const Status manual_status = manual.get();
        ASSERT_FALSE(manual_status.has_value());
        EXPECT_EQ(manual_status.error().code(), ErrorCode::Io);
    }

    // Shared-executor: manual_compactions_waiting_ > 0 prevents re-scheduling background compaction
    // when an active compaction finishes while CompactRange is waiting for the compaction slot.
    {
        auto dir = directory_ / "shared-waiting-manual";
        auto opened = DatabaseEngine::Open(options_, dir);
        ASSERT_TRUE(opened.has_value());
        const auto database = std::move(*opened);
        for (int i = 0; i < 6; ++i) {
            ASSERT_TRUE(Put(*database, "z", "1").has_value());
            Fill(*database, "a");
            EncodedWriteBatch empty;
            ASSERT_TRUE(database->Write(empty, false).has_value());
            ASSERT_TRUE(executor_.RunOne());
        }
        ASSERT_EQ(executor_.queued(), 1U);

        Gate compact_gate;
        struct HookReset {
            MemoryFileSystem& fs;
            Gate& g;
            ~HookReset() {
                g.Open();
                fs.SetOperationHook({});
            }
        } reset{file_system_, compact_gate};
        std::atomic<bool> hold_compact = true;
        compact_gate.Close([](std::string_view) { return true; });
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (OpensATable(op) && hold_compact.exchange(false, std::memory_order_acq_rel)) {
                return compact_gate(op);
            }
            return {};
        });

        std::thread compact_worker([&] { ASSERT_TRUE(executor_.RunOne()); });
        compact_gate.WaitUntilReached();

        ASSERT_TRUE(Put(*database, "q", "1").has_value());
        std::future<Status> manual = std::async(
            std::launch::async, [&] { return database->CompactRange(std::nullopt, std::nullopt); });
        executor_.WaitForTask();
        ASSERT_TRUE(executor_.RunOne());  // Completes CompactRange's FlushMemTable.
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        // Now CompactRange is parked in wait with manual_compactions_waiting_ == 1.
        compact_gate.Open();
        compact_worker.join();
        ASSERT_TRUE(manual.get().has_value());
    }

    // Shared-executor: manual_compaction_active_ == true seen by SharedBackgroundCall &
    // MaybeScheduleBackgroundWork.
    {
        auto dir = directory_ / "shared-manual-active";
        auto opened = DatabaseEngine::Open(options_, dir);
        ASSERT_TRUE(opened.has_value());
        const auto database = std::move(*opened);
        // Seed L2, L1, and 4 L0 tables so 1 background compaction task is queued.
        for (int i = 0; i < 6; ++i) {
            ASSERT_TRUE(Put(*database, "z", "1").has_value());
            Fill(*database, "a");
            EncodedWriteBatch empty;
            ASSERT_TRUE(database->Write(empty, false).has_value());
            ASSERT_TRUE(executor_.RunOne());
        }
        ASSERT_EQ(executor_.queued(), 1U);

        ASSERT_TRUE(Put(*database, "p", "1").has_value());
        Gate manual_gate;
        struct HookReset {
            MemoryFileSystem& fs;
            Gate& g;
            ~HookReset() {
                g.Open();
                fs.SetOperationHook({});
            }
        } reset{file_system_, manual_gate};
        std::atomic<int> opens = 0;
        manual_gate.Close([](std::string_view) { return true; });
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            // Open #1 is CompactRange's FlushMemTable(); open #2 is RewriteCompaction.
            if (OpensATable(op) && ++opens == 2) {
                return manual_gate(op);
            }
            return {};
        });
        std::future<Status> manual = std::async(
            std::launch::async, [&] { return database->CompactRange(std::nullopt, std::nullopt); });
        while (executor_.queued() < 2U) {
            std::this_thread::yield();
        }
        // Run CompactRange's flush; CompactRange then enters RewriteCompaction and blocks on manual_gate.
        ASSERT_TRUE(executor_.RunOne());
        manual_gate.WaitUntilReached();

        // Now manual_compaction_active_ == true and 1 background task is still queued in executor_.
        // Running it hits !manual_compaction_active_ == false in SharedBackgroundCall, and
        // MaybeScheduleBackgroundWork sees !manual_compaction_active_ == false.
        ASSERT_TRUE(executor_.RunOne());
        manual_gate.Open();
        ASSERT_TRUE(manual.get().has_value());
    }
}

TEST_F(DatabaseTest, QueuesMoreThanFourImmutablesThroughSuperVersionOverflowPath) {
    DatabaseEngineOptions options = options_;
    options.max_write_buffer_number = 6;  // 1 mutable + 5 queued immutables (> inline 4)
    auto opened = DatabaseEngine::Open(options, directory_);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    const auto database = std::move(*opened);

    for (int gen = 1; gen <= 5; ++gen) {
        ASSERT_TRUE(Put(*database, "shared", "gen-" + std::to_string(gen)).has_value());
        ASSERT_TRUE(Put(*database, "k" + std::to_string(gen), "v" + std::to_string(gen)).has_value());
        Fill(*database, "pad-" + std::to_string(gen));
        ASSERT_TRUE(Put(*database, "trigger-" + std::to_string(gen), "1").has_value());
    }

    // All 5 immutables are queued and served through SuperVersion's overflow vector.
    EXPECT_EQ(Get(*database, "shared"), "gen-5");
    for (int gen = 1; gen <= 5; ++gen) {
        EXPECT_EQ(Get(*database, "k" + std::to_string(gen)), "v" + std::to_string(gen));
    }
    // Lock-free NewIterator also observes all 5 overflow immutables via immutable_owners().
    {
        const auto iter = database->NewIterator({}, AsBytes("k1"), AsBytes("k6"));
        ASSERT_TRUE(iter->SeekToFirst().has_value());
        std::vector<std::string> seen;
        while (iter->valid()) {
            seen.push_back(std::string(AsStringView(iter->key())) + "=" +
                           std::string(AsStringView(iter->value())));
            ASSERT_TRUE(iter->Next().has_value());
        }
        EXPECT_EQ(seen, (std::vector<std::string>{"k1=v1", "k2=v2", "k3=v3", "k4=v4", "k5=v5"}));
    }

    // Drain all 5 flushes and verify values persist.
    ASSERT_GE(executor_.RunAll(), 5);
    EXPECT_EQ(Get(*database, "shared"), "gen-5");
    for (int gen = 1; gen <= 5; ++gen) {
        EXPECT_EQ(Get(*database, "k" + std::to_string(gen)), "v" + std::to_string(gen));
    }
}

TEST_F(DatabaseTest, RunsParallelSubcompactionsAcrossOverlappingFlushesAndManualCompactRange) {
    // Verify Sanitize() clamps out-of-range max_subcompactions to [1, 16].
    {
        DatabaseEngineOptions low = options_;
        low.max_subcompactions = 0;
        low.Sanitize();
        EXPECT_EQ(low.max_subcompactions, 1U);

        DatabaseEngineOptions high = options_;
        high.max_subcompactions = 99;
        high.Sanitize();
        EXPECT_EQ(high.max_subcompactions, 16U);
    }

    DatabaseEngineOptions options = options_;
    options.executor = nullptr;
    options.max_subcompactions = 4;
    auto opened = DatabaseEngine::Open(options, directory_ / "subcompact");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    auto database = std::move(*opened);

    // Flush staggered overlapping key ranges so L0 files expose >= 8 distinct endpoints,
    // causing PlanSubcompactions() to execute multiple parallel subcompaction workers
    // end-to-end through DatabaseEngine::RewriteCompaction and produce >= 2 output files.
    const std::vector<std::pair<int, int>> windows{
        {0, 20}, {10, 30}, {20, 40}, {5, 25}, {15, 35}, {0, 40},
    };
    for (std::size_t round = 0; round < windows.size(); ++round) {
        for (int i = windows[round].first; i < windows[round].second; ++i) {
            const std::string key = "k" + std::to_string(100 + i);
            const std::string val = "round-" + std::to_string(round) + "-" +
                                    std::string(120, static_cast<char>('a' + (i % 26)));
            ASSERT_TRUE(Put(*database, key, val).has_value());
        }
        ASSERT_TRUE(database->FlushMemTable().has_value());
    }
    ASSERT_TRUE(database->WaitForBackgroundWork().has_value());
    ASSERT_TRUE(database->CompactRange(std::nullopt, std::nullopt).has_value());

    // Parallel subcompactions over staggered overlapping ranges produce multiple disjoint outputs.
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());
    std::size_t total_deeper_files = 0;
    for (std::size_t lvl = 1; lvl < state->levels.size(); ++lvl) {
        total_deeper_files += state->levels[lvl].file_count;
    }
    EXPECT_GE(total_deeper_files, 2U);

    for (int i = 0; i < 40; ++i) {
        const std::string key = "k" + std::to_string(100 + i);
        const std::string expected =
            "round-5-" + std::string(120, static_cast<char>('a' + (i % 26)));
        EXPECT_EQ(Get(*database, key), expected);
    }
    EXPECT_GE(database->GetStats().compactions_completed, 1U);

    ASSERT_TRUE(database->Close().has_value());
    database.reset();

    // Reopen with clamped out-of-range max_subcompactions (99 -> 16) and verify persisted data.
    options.create_if_missing = false;
    options.max_subcompactions = 99;
    auto reopened = DatabaseEngine::Open(options, directory_ / "subcompact");
    ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
    for (int i = 0; i < 40; ++i) {
        const std::string key = "k" + std::to_string(100 + i);
        const std::string expected =
            "round-5-" + std::string(120, static_cast<char>('a' + (i % 26)));
        EXPECT_EQ(Get(**reopened, key), expected);
    }
}

TEST_F(DatabaseTest, DynamicLevelBytesAndClockDrivenRateLimiterSanitizePaceAndInterruptCleanly) {
    // 1. Sanitize() clamps max_bytes_for_level_base to [1 MiB, 10 GiB] and
    //    max_bytes_for_level_multiplier to [2.0, 100.0] (non-finite -> 10.0).
    {
        DatabaseEngineOptions low = options_;
        low.compaction_policy.max_bytes_for_level_base = 123;
        low.compaction_policy.max_bytes_for_level_multiplier = 0.5;
        low.Sanitize();
        EXPECT_EQ(low.compaction_policy.max_bytes_for_level_base, std::uint64_t{1} << 20U);
        EXPECT_DOUBLE_EQ(low.compaction_policy.max_bytes_for_level_multiplier, 2.0);

        DatabaseEngineOptions high = options_;
        high.compaction_policy.max_bytes_for_level_base = std::uint64_t{100} << 30U;
        high.compaction_policy.max_bytes_for_level_multiplier = 500.0;
        high.Sanitize();
        EXPECT_EQ(high.compaction_policy.max_bytes_for_level_base, std::uint64_t{10} << 30U);
        EXPECT_DOUBLE_EQ(high.compaction_policy.max_bytes_for_level_multiplier, 100.0);

        DatabaseEngineOptions nan_opt = options_;
        nan_opt.compaction_policy.max_bytes_for_level_multiplier =
            std::numeric_limits<double>::quiet_NaN();
        nan_opt.Sanitize();
        EXPECT_DOUBLE_EQ(nan_opt.compaction_policy.max_bytes_for_level_multiplier, 10.0);
    }

    // 2. End-to-end dynamic level bytes + Clock-driven background write rate limiter:
    //    - Foreground WAL Put() does not trigger rate-limiter sleeps.
    //    - Flushes stay in L0 (never skipping into L1/L2 above base_level).
    //    - Background compaction and CompactRange move L0 directly into L6 (base_level == 6)
    //      while pacing SSTable writes via ManualClock.
    {
        ManualClock rate_clock;
        DatabaseEngineOptions opts = options_;
        opts.executor = nullptr;
        opts.clock = &rate_clock;
        opts.compaction_policy.dynamic_level_bytes = true;
        opts.background_write_rate_bytes_per_sec = 4096;  // 4 KiB/s -> ~409 B burst

        auto opened = DatabaseEngine::Open(opts, directory_ / "dynamic-rate");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);

        // Foreground WAL writes never consult the background rate limiter.
        const std::string payload(512, 'v');
        ASSERT_TRUE(Put(*database, "k1", payload).has_value());
        ASSERT_TRUE(Put(*database, "k2", payload).has_value());
        EXPECT_TRUE(rate_clock.sleeps().empty());

        // Flush stays at L0 in dynamic mode and paces SSTable writes through rate_clock.
        ASSERT_TRUE(database->FlushMemTable().has_value());
        const auto after_flush = database->GetState();
        ASSERT_TRUE(after_flush.has_value());
        EXPECT_EQ(after_flush->levels[0].file_count, 1U);
        for (std::size_t lvl = 1; lvl < after_flush->levels.size(); ++lvl) {
            EXPECT_EQ(after_flush->levels[lvl].file_count, 0U);
        }
        EXPECT_FALSE(rate_clock.sleeps().empty());
        const std::size_t sleeps_after_first_flush = rate_clock.sleeps().size();

        // Write 3 more overlapping L0 tables -> triggers L0 rewrite compaction straight into L6!
        for (int round = 0; round < 3; ++round) {
            ASSERT_TRUE(Put(*database, "k1", payload).has_value());
            ASSERT_TRUE(Put(*database, "k" + std::to_string(round + 3), payload).has_value());
            ASSERT_TRUE(database->FlushMemTable().has_value());
        }
        ASSERT_TRUE(database->WaitForBackgroundWork().has_value());
        const auto after_bg = database->GetState();
        ASSERT_TRUE(after_bg.has_value());
        EXPECT_EQ(after_bg->levels[0].file_count, 0U);
        for (std::size_t lvl = 1; lvl < 6; ++lvl) {
            EXPECT_EQ(after_bg->levels[lvl].file_count, 0U);
        }
        EXPECT_GE(after_bg->levels[6].file_count, 1U);
        EXPECT_GT(rate_clock.sleeps().size(), sleeps_after_first_flush);

        // Manual CompactRange with a new L0 write merges directly into L6 cleanly.
        ASSERT_TRUE(Put(*database, "k9", payload).has_value());
        ASSERT_TRUE(database->CompactRange(std::nullopt, std::nullopt).has_value());
        EXPECT_EQ(Get(*database, "k1"), payload);
        EXPECT_EQ(Get(*database, "k9"), payload);
        ASSERT_TRUE(database->Close().has_value());
    }

    // 3. Close() cancels an in-flight rate-limited flush sleep via background_stop_ without
    //    recording a false sticky error, while a non-Aborted flush I/O error during Close()
    //    still surfaces as a sticky error.
    {
        class BlockingClock final : public Clock {
        public:
            [[nodiscard]] TimePoint Now() const noexcept override { return now_; }
            [[nodiscard]] bool SleepFor(Duration, std::stop_token stop_token) override {
                std::unique_lock lock(mutex_);
                entered_ = true;
                cv_.notify_all();
                cv_.wait(lock, stop_token, [] { return false; });
                return false;
            }
            void WaitUntilSleeping() {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return entered_; });
            }

        private:
            TimePoint now_{};
            std::mutex mutex_;
            std::condition_variable_any cv_;
            bool entered_ = false;
        };

        BlockingClock blocking_clock;
        DatabaseEngineOptions opts = options_;
        opts.executor = nullptr;
        opts.clock = &blocking_clock;
        opts.background_write_rate_bytes_per_sec = 100;  // 10 B burst -> blocks on first table block
        auto opened = DatabaseEngine::Open(opts, directory_ / "close-cancel-flush");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);

        ASSERT_TRUE(Put(*database, "k", std::string(200, 'x')).has_value());
        std::future<Status> flushing =
            std::async(std::launch::async, [&] { return database->FlushMemTable(); });
        blocking_clock.WaitUntilSleeping();
        // Close() cancels background_stop_, waking BlockingClock immediately with Aborted -> clean close.
        EXPECT_TRUE(database->Close().has_value());
        const Status flush_status = flushing.get();
        ASSERT_FALSE(flush_status.has_value());
        EXPECT_EQ(flush_status.error().code(), ErrorCode::Aborted);
    }
    // Fatal sticky error (e.g., WAL write failure) wakes a sleeping rate-limited flush promptly.
    {
        class WakeableClock final : public Clock {
        public:
            [[nodiscard]] TimePoint Now() const noexcept override { return now_; }
            [[nodiscard]] bool SleepFor(Duration, std::stop_token stop_token) override {
                std::unique_lock lock(mutex_);
                entered_ = true;
                cv_.notify_all();
                cv_.wait(lock, stop_token, [] { return false; });
                return false;
            }
            void WaitUntilSleeping() {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return entered_; });
            }

        private:
            TimePoint now_{};
            std::mutex mutex_;
            std::condition_variable_any cv_;
            bool entered_ = false;
        };

        WakeableClock wake_clock;
        DatabaseEngineOptions opts = options_;
        opts.executor = nullptr;
        opts.clock = &wake_clock;
        opts.background_write_rate_bytes_per_sec = 100;
        auto opened = DatabaseEngine::Open(opts, directory_ / "sticky-wakes-limiter");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);

        ASSERT_TRUE(Put(*database, "k", std::string(200, 'x')).has_value());
        std::future<Status> flushing =
            std::async(std::launch::async, [&] { return database->FlushMemTable(); });
        wake_clock.WaitUntilSleeping();

        file_system_.SetOperationHook([](std::string_view op) -> Status {
            if (op.starts_with("append ") && op.ends_with(".log")) {
                return std::unexpected(Error::Io("fatal wal write error"));
            }
            return {};
        });
        const Status wal_failed = Put(*database, "k2", "v2");
        file_system_.SetOperationHook({});
        ASSERT_FALSE(wal_failed.has_value());
        EXPECT_EQ(wal_failed.error().code(), ErrorCode::Io);

        // RecordStickyError cancelled background_stop_, so FlushMemTable and WaitForBackgroundWork
        // unblock immediately instead of waiting on WakeableClock.
        const Status flushed = flushing.get();
        ASSERT_FALSE(flushed.has_value());
        EXPECT_EQ(flushed.error().code(), ErrorCode::Io);
    }
    // Non-Aborted flush I/O error during Close() still surfaces as a sticky error.
    {
        Gate flush_open_gate;
        std::atomic<bool> hold_first = true;
        std::atomic<bool> arm_close_log = false;
        std::mutex log_close_mutex;
        std::condition_variable log_close_cv;
        bool log_closed = false;
        struct HookReset {
            MemoryFileSystem& fs;
            Gate& g;
            ~HookReset() {
                g.Open();
                fs.SetOperationHook({});
            }
        } reset{file_system_, flush_open_gate};
        flush_open_gate.Close([](std::string_view) { return true; });
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (arm_close_log.load(std::memory_order_acquire) && op.starts_with("close ") &&
                op.ends_with(".log")) {
                {
                    const std::lock_guard lock(log_close_mutex);
                    log_closed = true;
                }
                log_close_cv.notify_all();
                return {};
            }
            if (OpensATable(op) && hold_first.exchange(false, std::memory_order_acq_rel)) {
                static_cast<void>(flush_open_gate(op));
                return std::unexpected(Error::Io("flush io failure during close"));
            }
            return {};
        });

        DatabaseEngineOptions opts = options_;
        opts.executor = nullptr;
        auto opened = DatabaseEngine::Open(opts, directory_ / "close-io-flush");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "k", "v").has_value());
        std::future<Status> flushing =
            std::async(std::launch::async, [&] { return database->FlushMemTable(); });
        flush_open_gate.WaitUntilReached();

        arm_close_log.store(true, std::memory_order_release);
        std::future<Status> closing =
            std::async(std::launch::async, [&] { return database->Close(); });
        {
            std::unique_lock lock(log_close_mutex);
            log_close_cv.wait(lock, [&] { return log_closed; });
        }
        flush_open_gate.Open();
        const Status close_status = closing.get();
        static_cast<void>(flushing.get());
        ASSERT_FALSE(close_status.has_value());
        EXPECT_EQ(close_status.error().code(), ErrorCode::Io);
    }

    // 4. Legacy static-mode DB (files in L1/L2, empty L6) reopened in dynamic mode preserves
    //    MVCC visibility across L0 overwrites and drains into L6, and recovery WAL replay is
    //    exempt from background_write_rate_bytes_per_sec.
    {
        const std::filesystem::path legacy_dir = directory_ / "legacy-to-dynamic";
        {
            DatabaseEngineOptions static_opts = options_;
            static_opts.executor = nullptr;
            auto opened = DatabaseEngine::Open(static_opts, legacy_dir);
            ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
            auto db = std::move(*opened);
            ASSERT_TRUE(Put(*db, "k1", "old-from-static").has_value());
            ASSERT_TRUE(db->FlushMemTable().has_value());
            // Leave an unflushed WAL entry to exercise recovery WAL replay exemption.
            ASSERT_TRUE(Put(*db, "wal_key", std::string(512, 'w')).has_value());
        }

        ManualClock reopen_clock;
        DatabaseEngineOptions dyn_opts = options_;
        dyn_opts.executor = nullptr;
        dyn_opts.create_if_missing = false;
        dyn_opts.clock = &reopen_clock;
        dyn_opts.compaction_policy.dynamic_level_bytes = true;
        dyn_opts.background_write_rate_bytes_per_sec = 512;
        auto reopened = DatabaseEngine::Open(dyn_opts, legacy_dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        auto db = std::move(*reopened);
        // Recovery WAL replay never consults the background write rate limiter.
        EXPECT_TRUE(reopen_clock.sleeps().empty());
        EXPECT_EQ(Get(*db, "k1"), "old-from-static");
        EXPECT_EQ(Get(*db, "wal_key"), std::string(512, 'w'));

        // Overwrite k1 in L0 and trigger L0 compaction: MVCC must still return "new-value".
        for (int round = 0; round < 4; ++round) {
            ASSERT_TRUE(Put(*db, "k1", "new-value-" + std::to_string(round)).has_value());
            ASSERT_TRUE(db->FlushMemTable().has_value());
        }
        ASSERT_TRUE(db->WaitForBackgroundWork().has_value());
        EXPECT_EQ(Get(*db, "k1"), "new-value-3");
        ASSERT_TRUE(db->CompactRange(std::nullopt, std::nullopt).has_value());
        EXPECT_EQ(Get(*db, "k1"), "new-value-3");
        ASSERT_TRUE(db->Close().has_value());
    }
}

}  // namespace database_test
}  // namespace modern_leveldb
