#include "database_test_support.h"

namespace modern_leveldb {
namespace database_test {

TEST_F(DatabaseTest, WritesAndReadsValuesAndDeletions) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    ASSERT_TRUE(Put(*database, "b", "2").has_value());
    ASSERT_TRUE(Delete(*database, "a").has_value());
    ASSERT_TRUE(Put(*database, "b", "3").has_value());

    EXPECT_EQ(Get(*database, "a"), "<none>");
    EXPECT_EQ(Get(*database, "b"), "3");
    EXPECT_EQ(Get(*database, "c"), "<none>");
    EXPECT_EQ(Scan(*database), (std::vector<std::string>{"b=3"}));

    // An empty batch takes no sequence.
    auto* before = database->GetSnapshot();
    EncodedWriteBatch empty;
    ASSERT_TRUE(database->Write(empty, false).has_value());
    auto* after = database->GetSnapshot();
    EXPECT_EQ(after->sequence(), before->sequence());
    EXPECT_EQ(before->sequence(), 4U);
    database->ReleaseSnapshot(before);
    database->ReleaseSnapshot(after);
}

TEST_F(DatabaseTest, SyncsTheLogOnlyForSyncWrites) {
    const auto database = Open();
    const std::string log = Numbered(Numbers(FileType::Log).back(), ".log");

    std::size_t start = file_system_.operations().size();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    EXPECT_EQ(std::ranges::count(OperationsSince(start), "sync " + log), 0);
    start = file_system_.operations().size();
    ASSERT_TRUE(Put(*database, "b", "2", true).has_value());
    EXPECT_EQ(std::ranges::count(OperationsSince(start), "sync " + log), 1);
}

TEST_F(DatabaseTest, CommitsConcurrentWrites) {
    const auto database = Open();
    std::vector<std::thread> writers;
    for (int writer = 0; writer < 4; ++writer) {
        writers.emplace_back([&, writer] {
            for (int write = 0; write < 50; ++write) {
                const std::string key = std::to_string(writer) + ":" + std::to_string(write);
                EXPECT_TRUE(Put(*database, key, key).has_value());
            }
        });
    }
    for (std::thread& writer : writers) {
        writer.join();
    }

    for (int writer = 0; writer < 4; ++writer) {
        for (int write = 0; write < 50; ++write) {
            const std::string key = std::to_string(writer) + ":" + std::to_string(write);
            EXPECT_EQ(Get(*database, key), key);
        }
    }
    EXPECT_EQ(Scan(*database).size(), 200U);
}

TEST_F(DatabaseTest, SwitchesToASyncedNewLogWhenTheMemtableFills) {
    const auto database = Open();
    const std::uint64_t old_log = Numbers(FileType::Log).back();
    Fill(*database, "a");
    EXPECT_EQ(executor_.queued(), 0U);

    // The next write switches to a new log, whose directory entry is synced
    // before it takes the write.
    const std::size_t start = file_system_.operations().size();
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    const std::vector<std::string> operations = OperationsSince(start);
    ASSERT_GE(operations.size(), 4U);
    const std::string new_log = operations[0].substr(std::string("open_writable ").size());
    EXPECT_EQ(operations[0], "open_writable " + new_log);
    EXPECT_EQ(operations[1], "sync_directory db");
    EXPECT_EQ(operations[2], "close " + Numbered(old_log, ".log"));
    EXPECT_EQ(operations[3], "append " + new_log);
    EXPECT_EQ(executor_.queued(), 1U);

    // The immutable memtable is readable until its flush.
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Scan(*database).size(), 2U);
    EXPECT_EQ(executor_.RunAll(), 1);
    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(Get(*database, "b"), "1");
}

TEST_F(DatabaseTest, CanSwitchLogsWithoutTheWalCreationBarrier) {
    options_.sync_wal_creation = false;
    const auto database = Open();
    const std::uint64_t old_log = Numbers(FileType::Log).back();
    Fill(*database, "a");

    const std::size_t start = file_system_.operations().size();
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    const std::vector<std::string> operations = OperationsSince(start);
    ASSERT_GE(operations.size(), 3U);
    const std::string new_log = operations[0].substr(std::string("open_writable ").size());
    EXPECT_EQ(operations[0], "open_writable " + new_log);
    EXPECT_EQ(operations[1], "close " + Numbered(old_log, ".log"));
    EXPECT_EQ(operations[2], "append " + new_log);
    EXPECT_EQ(std::ranges::count(operations, "sync_directory db"), 0);
    EXPECT_EQ(executor_.RunAll(), 1);
}

TEST_F(DatabaseTest, WritersWaitOnlyWhileAnImmutableMemtableExists) {
    const auto database = Open();
    const std::uint64_t first_log = Numbers(FileType::Log).back();
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    Fill(*database, "c");
    // Hold the flush while it writes its table, and then while its cleanup
    // removes the first log.
    Gate table;
    table.Close(OpensATable);
    Gate cleanup;
    const std::string removal = "remove " + Numbered(first_log, ".log");
    cleanup.Close([&](std::string_view operation) { return operation == removal; });
    file_system_.SetOperationHook([&](std::string_view operation) {
        static_cast<void>(table(operation));
        return cleanup(operation);
    });
    std::optional<int> ran;
    std::thread runner([&] { ran = executor_.RunAll(); });
    table.WaitUntilReached();

    // This write needs a new memtable, so it waits for the flush. The pause lets
    // it start waiting before the flush continues.
    std::promise<Status> promise;
    std::future<Status> written = promise.get_future();
    std::thread writer([&] { promise.set_value(Put(*database, "d", "1")); });
    EXPECT_EQ(written.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
    table.Open();
    // The write resumes once the flush installs its table, before the cleanup.
    EXPECT_EQ(written.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    cleanup.Open();
    writer.join();
    runner.join();
    file_system_.SetOperationHook({});

    EXPECT_TRUE(written.get().has_value());
    // The write switched while the first task was still scheduled, so that task
    // scheduled the next flush when it ended.
    EXPECT_EQ(ran, 2);
    EXPECT_EQ(executor_.RunAll(), 0);
    EXPECT_EQ(Numbers(FileType::Table).size(), 2U);
    EXPECT_EQ(Get(*database, "c"), Large());
}

TEST_F(DatabaseTest, ReturnsTheErrorOfANewLogThatCannotBeCreated) {
    const auto database = Open();
    Fill(*database, "a");
    const auto before = database->GetState();
    ASSERT_TRUE(before.has_value());
    // The new log fails to open, and then its directory entry fails to sync.
    for (const std::size_t failing : {std::size_t{0}, std::size_t{1}}) {
        SCOPED_TRACE(failing);
        const std::size_t start = file_system_.operations().size();
        FailInOperations(failing);
        const Status failed = Put(*database, "b", "1");
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::Io);
        EXPECT_EQ(failed.error().message(), "injected failure");
        const auto after = database->GetState();
        ASSERT_TRUE(after.has_value());
        EXPECT_EQ(after->last_sequence, before->last_sequence);
        EXPECT_EQ(after->mutable_memtable_bytes, before->mutable_memtable_bytes);
        EXPECT_FALSE(after->immutable_memtable_bytes.has_value());
        EXPECT_FALSE(after->sticky_error.has_value());
        EXPECT_FALSE(after->background_work_scheduled);
        for (const auto& operation : OperationsSince(start)) {
            EXPECT_FALSE(operation.starts_with("close ")) << operation;
            EXPECT_FALSE(operation.starts_with("append ")) << operation;
        }
    }

    // Nothing stops later writes, which switch the log.
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    EXPECT_EQ(Numbers(FileType::Log), (std::vector<std::uint64_t>{2U, 4U, 5U}));
    EXPECT_EQ(executor_.queued(), 1U);
    EXPECT_EQ(Get(*database, "b"), "1");
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(executor_.RunAll(), 1);
}

TEST_F(DatabaseTest, StopsWritesWhenTheOldLogCannotBeClosed) {
    const auto database = Open();
    Fill(*database, "a");
    const auto before = database->GetState();
    ASSERT_TRUE(before.has_value());
    const std::size_t start = file_system_.operations().size();
    FailInOperations(2);

    const Status failed = Put(*database, "b", "1");
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::Io);
    EXPECT_EQ(failed.error().message(), "injected failure");
    const auto after = database->GetState();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->last_sequence, before->last_sequence);
    ASSERT_TRUE(after->immutable_memtable_bytes.has_value());
    EXPECT_EQ(*after->immutable_memtable_bytes, before->mutable_memtable_bytes);
    EXPECT_LT(after->mutable_memtable_bytes, before->mutable_memtable_bytes);
    ASSERT_TRUE(after->sticky_error.has_value());
    EXPECT_EQ(after->sticky_error->code(), ErrorCode::Io);
    EXPECT_EQ(after->sticky_error->message(), "injected failure");
    for (const auto& operation : OperationsSince(start)) {
        EXPECT_FALSE(operation.starts_with("append ")) << operation;
    }
    const Status later = Put(*database, "c", "1");
    ASSERT_FALSE(later.has_value());
    EXPECT_EQ(later.error().code(), ErrorCode::Io);
    EXPECT_EQ(later.error().message(), "injected failure");
    EXPECT_EQ(Get(*database, "a"), Large());
    // The sticky error keeps the immutable memtable from being flushed.
    EXPECT_EQ(executor_.queued(), 0U);
    EXPECT_FALSE(database->WaitForBackgroundWork().has_value());
}

TEST_F(DatabaseTest, StopsWritesWhenClosingTheOldLogThrows) {
    const auto database = Open();
    Fill(*database, "a");
    const auto before = database->GetState();
    ASSERT_TRUE(before.has_value());
    const std::size_t start = file_system_.operations().size();
    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (operation.starts_with("close ") && operation.ends_with(".log")) {
            throw std::runtime_error("thrown");
        }
        return {};
    });

    EXPECT_THROW(static_cast<void>(Put(*database, "b", "1")), std::runtime_error);
    file_system_.SetOperationHook({});

    const auto after = database->GetState();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->last_sequence, before->last_sequence);
    EXPECT_EQ(after->mutable_memtable_bytes, before->mutable_memtable_bytes);
    EXPECT_FALSE(after->immutable_memtable_bytes.has_value());
    ASSERT_TRUE(after->sticky_error.has_value());
    EXPECT_EQ(after->sticky_error->code(), ErrorCode::Aborted);
    EXPECT_EQ(after->sticky_error->message(), "old WAL close threw during rotation");
    for (const auto& operation : OperationsSince(start)) {
        EXPECT_FALSE(operation.starts_with("append ")) << operation;
    }
    const Status later = Put(*database, "c", "1");
    ASSERT_FALSE(later.has_value());
    EXPECT_EQ(later.error().code(), ErrorCode::Aborted);
    EXPECT_EQ(later.error().message(), "old WAL close threw during rotation");
    EXPECT_EQ(Get(*database, "a"), Large());
    EXPECT_EQ(executor_.queued(), 0U);
}

TEST_F(DatabaseTest, FlushWaitsForACommitThatReleasedTheMutex) {
    const auto database = Open();
    const std::string log = "append " + Numbered(Numbers(FileType::Log).back(), ".log");
    Gate gate;
    gate.Close([&](std::string_view operation) { return operation == log; });
    file_system_.SetOperationHook(std::ref(gate));
    std::optional<Status> written;
    std::thread writer([&] { written = Put(*database, "a", "1"); });
    gate.WaitUntilReached();

    // The writer commits with the mutex released; a flush may not switch the log
    // and the memtable under it. The pause gives the flush a chance to try.
    std::optional<Status> flushed;
    std::thread flusher([&] { flushed = database->FlushMemTable(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(executor_.queued(), 0U);
    gate.Open();
    writer.join();
    executor_.WaitForTask();
    executor_.RunAll();
    flusher.join();
    file_system_.SetOperationHook({});

    EXPECT_TRUE(written->has_value());
    EXPECT_TRUE(flushed->has_value());
    // The switch came after the write, so the flushed table holds it.
    EXPECT_EQ(Numbers(FileType::Table).size(), 1U);
    EXPECT_EQ(Get(*database, "a"), "1");
}

TEST_F(DatabaseTest, StopsWritesAfterAFailedCommit) {
    const auto database = Open();
    auto* before = database->GetSnapshot();
    FailInOperations(0);

    const Status failed = Put(*database, "a", "1");
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().message(), "injected failure");
    const Status later = Put(*database, "b", "1");
    ASSERT_FALSE(later.has_value());
    EXPECT_EQ(later.error().message(), "injected failure");
    EXPECT_EQ(Get(*database, "a"), "<none>");
    auto* after = database->GetSnapshot();
    EXPECT_EQ(after->sequence(), before->sequence());
    database->ReleaseSnapshot(before);
    database->ReleaseSnapshot(after);
    EXPECT_FALSE(database->FlushMemTable().has_value());
}

TEST_F(DatabaseTest, StopsWritesAfterAFailedSync) {
    const auto database = Open();
    ASSERT_TRUE(Put(*database, "a", "1").has_value());
    auto* before = database->GetSnapshot();
    // A write appends its record twice and flushes it before it syncs.
    FailInOperations(3);

    const Status failed = Put(*database, "b", "1", true);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().message(), "injected failure");
    EXPECT_FALSE(Put(*database, "c", "1").has_value());
    EXPECT_EQ(Get(*database, "a"), "1");
    auto* after = database->GetSnapshot();
    EXPECT_EQ(after->sequence(), before->sequence());
    database->ReleaseSnapshot(before);
    database->ReleaseSnapshot(after);
}

TEST_F(DatabaseTest, StopsWritesAfterACommitThrows) {
    const auto database = Open();
    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (operation.starts_with("append ") && operation.ends_with(".log")) {
            throw std::runtime_error("thrown");
        }
        return {};
    });
    EXPECT_THROW(static_cast<void>(Put(*database, "a", "1")), std::runtime_error);
    file_system_.SetOperationHook({});

    const Status later = Put(*database, "b", "1");
    ASSERT_FALSE(later.has_value());
    EXPECT_EQ(later.error().code(), ErrorCode::Aborted);
}

TEST_F(DatabaseTest, WritesProceedWhileManifestSyncIsBlocked) {
    const auto database = Open();
    Fill(*database, "a");
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    Gate manifest;
    manifest.Close([](std::string_view operation) { return operation == "sync MANIFEST-000001"; });
    file_system_.SetOperationHook(std::ref(manifest));
    std::thread runner([&] { EXPECT_TRUE(executor_.RunOne()); });
    manifest.WaitUntilReached();

    std::future<Status> written =
        std::async(std::launch::async, [&] { return Put(*database, "c", "1"); });
    const std::future_status progress = written.wait_for(std::chrono::seconds(10));
    DatabaseEngine::SnapshotRegistration* snapshot = nullptr;
    if (progress == std::future_status::ready) {
        snapshot = database->GetSnapshot();
    }
    manifest.Open();
    runner.join();
    file_system_.SetOperationHook({});

    ASSERT_EQ(progress, std::future_status::ready);
    EXPECT_TRUE(written.get().has_value());
    ASSERT_NE(snapshot, nullptr);
    EXPECT_EQ(snapshot->sequence(), 3U);
    database->ReleaseSnapshot(snapshot);
    EXPECT_EQ(Get(*database, "c"), "1");
}

TEST_F(DatabaseTest, SlowsEachWriteOnceWhileLevel0HasEightFiles) {
    const auto database = Open();
    WarmUp(*database);
    for (std::size_t i = 0; i < WriteDelayLevel0FileCountThreshold; ++i) {
        Cycle(*database);
    }
    ASSERT_EQ(Levels(), "8 1 1 0 0 0 0");
    EXPECT_EQ(Sleeps(), 0U);

    // Each write sleeps once, even one that then switches the memtable.
    ASSERT_TRUE(Put(*database, "b", "1").has_value());
    EXPECT_EQ(Sleeps(), 1U);
    Fill(*database, "c");
    ASSERT_TRUE(Put(*database, "d", "1").has_value());
    EXPECT_EQ(Sleeps(), 3U);
    ASSERT_TRUE(executor_.RunOne());
    ASSERT_EQ(Levels(), "9 1 1 0 0 0 0");

    // A forced flush does not sleep. The queued task flushes the memtable that
    // the flush switches once the switch closes the old log.
    Gate switched;
    switched.Close(ClosesTheLog());
    file_system_.SetOperationHook(std::ref(switched));
    std::future<Status> flushed =
        std::async(std::launch::async, [&] { return database->FlushMemTable(); });
    switched.WaitUntilReached();
    switched.Open();
    while (true) {
        const auto state = database->GetState();
        ASSERT_TRUE(state.has_value());
        if (state->immutable_memtable_bytes.has_value()) {
            break;
        }
        std::this_thread::yield();
    }
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_TRUE(flushed.get().has_value());
    file_system_.SetOperationHook({});
    EXPECT_EQ(Sleeps(), 3U);
    EXPECT_EQ(Levels(), "10 1 1 0 0 0 0");

    EXPECT_EQ(executor_.RunAll(), 1);
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");
    EXPECT_EQ(database->GetStats().write_delays, 3U);
}

TEST_F(DatabaseTest, StopsWritesThatNeedAMemtableWhileLevel0HasTwelveFiles) {
    const auto database = Open();
    WarmUp(*database);
    for (std::size_t i = 0; i < WriteStallLevel0FileCountThreshold; ++i) {
        Cycle(*database);
    }
    ASSERT_EQ(Levels(), "12 1 1 0 0 0 0");

    // This write has room, but the next one needs a new memtable, so it waits
    // until the queued compaction empties level 0.
    Fill(*database, "b");
    std::future<Status> written =
        std::async(std::launch::async, [&] { return Put(*database, "c", "1"); });
    EXPECT_EQ(written.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
    ASSERT_TRUE(executor_.RunOne());
    EXPECT_EQ(written.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_TRUE(written.get().has_value());
    EXPECT_EQ(Levels(), "0 1 1 0 0 0 0");

    EXPECT_EQ(executor_.RunAll(), 1);
    EXPECT_EQ(Get(*database, "b"), Large());
    EXPECT_EQ(Get(*database, "c"), "1");
    EXPECT_GE(database->GetStats().write_stalls, 1U);
}

TEST_F(DatabaseTest, ReadsAndStateProceedWhileWalRotationSyncsDirectory) {
    const auto database = Open();
    Fill(*database, "a");
    Gate sync_gate;
    sync_gate.Close([](std::string_view operation) { return operation == "sync_directory db"; });
    file_system_.SetOperationHook(std::ref(sync_gate));

    std::future<Status> rotating =
        std::async(std::launch::async, [&] { return Put(*database, "b", "1"); });
    sync_gate.WaitUntilReached();

    // Reads, snapshots, and state inspection do not block on rotation I/O.
    EXPECT_EQ(Get(*database, "a"), Large());
    auto* snapshot = database->GetSnapshot();
    ASSERT_NE(snapshot, nullptr);
    database->ReleaseSnapshot(snapshot);
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());
    EXPECT_FALSE(state->immutable_memtable_bytes.has_value());

    sync_gate.Open();
    ASSERT_TRUE(rotating.get().has_value());
    file_system_.SetOperationHook({});
    EXPECT_EQ(Get(*database, "b"), "1");
    EXPECT_EQ(executor_.RunAll(), 1);
}

TEST_F(DatabaseTest, ReadsAndStateProceedWhileWalRotationClosesOldLog) {
    const auto database = Open();
    Fill(*database, "a");
    Gate close_gate;
    close_gate.Close(ClosesTheLog());
    file_system_.SetOperationHook(std::ref(close_gate));

    std::future<Status> rotating =
        std::async(std::launch::async, [&] { return Put(*database, "b", "1"); });
    close_gate.WaitUntilReached();

    EXPECT_EQ(Get(*database, "a"), Large());
    const auto state = database->GetState();
    ASSERT_TRUE(state.has_value());

    close_gate.Open();
    ASSERT_TRUE(rotating.get().has_value());
    file_system_.SetOperationHook({});
    EXPECT_EQ(Get(*database, "b"), "1");
    EXPECT_EQ(executor_.RunAll(), 1);
}

TEST_F(DatabaseTest, WriteAndFlushReturnAbortedAfterCloseAndRotationHandlesUnlockedErrors) {
    {
        const auto database = Open();
        ASSERT_TRUE(Put(*database, "a", "1").has_value());
        ASSERT_TRUE(database->Close().has_value());
        const Status write_after_close = Put(*database, "b", "2");
        ASSERT_FALSE(write_after_close.has_value());
        EXPECT_EQ(write_after_close.error().code(), ErrorCode::Aborted);
        const Status flush_after_close = database->FlushMemTable();
        ASSERT_FALSE(flush_after_close.has_value());
        EXPECT_EQ(flush_after_close.error().code(), ErrorCode::Aborted);
    }

    // Exception during unlocked PrepareRotation restores mutex cleanly.
    {
        const auto database = Open();
        Fill(*database, "a");
        file_system_.SetOperationHook([](std::string_view operation) -> Status {
            if (operation.starts_with("open_writable ") && operation.ends_with(".log")) {
                throw std::runtime_error("prepare rotation boom");
            }
            return {};
        });
        EXPECT_THROW(static_cast<void>(Put(*database, "b", "1")), std::runtime_error);
        file_system_.SetOperationHook({});
        EXPECT_EQ(Get(*database, "a"), Large());
    }

    // FlushMemTable waiting on a queued immutable wakes and returns Aborted when Close() runs.
    {
        auto opened = DatabaseEngine::Open(options_, directory_ / "close-flush");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        const auto database = std::move(*opened);
        ASSERT_TRUE(Put(*database, "a", "1").has_value());
        std::future<Status> flushing =
            std::async(std::launch::async, [&] { return database->FlushMemTable(); });
        executor_.WaitForTask();
        Gate close_log;
        close_log.Close([](std::string_view op) {
            return op.starts_with("close ") && op.ends_with(".log");
        });
        file_system_.SetOperationHook(std::ref(close_log));
        std::future<Status> closing =
            std::async(std::launch::async, [&] { return database->Close(); });
        close_log.WaitUntilReached();
        close_log.Open();
        // Close() already set closing_ = true; running the queued task now skips the flush.
        ASSERT_EQ(executor_.RunAll(), 1);
        file_system_.SetOperationHook({});
        EXPECT_TRUE(closing.get().has_value());
        const Status flush_status = flushing.get();
        ASSERT_FALSE(flush_status.has_value());
        EXPECT_EQ(flush_status.error().code(), ErrorCode::Aborted);
    }

    // Sticky error latched while PrepareRotation is unlocked is surfaced cleanly on lock reacquire.
    {
        DatabaseEngineOptions multi_options = options_;
        multi_options.max_write_buffer_number = 3;
        auto opened = DatabaseEngine::Open(multi_options, directory_ / "rot-sticky");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        const auto database = std::move(*opened);
        Fill(*database, "a");
        ASSERT_TRUE(Put(*database, "b", "1").has_value());  // queues 1st immutable + flush task
        Fill(*database, "c");

        Gate rotation_gate;
        rotation_gate.Close([](std::string_view operation) {
            return operation.starts_with("open_writable ") && operation.ends_with(".log");
        });
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            if (OpensATable(operation)) {
                return std::unexpected(Error::Io("background flush failed during rotation"));
            }
            return rotation_gate(operation);
        });
        std::future<Status> rotating =
            std::async(std::launch::async, [&] { return Put(*database, "d", "1"); });
        rotation_gate.WaitUntilReached();
        // Run the pending flush so it records sticky_error_ while PrepareRotation is unlocked.
        ASSERT_TRUE(executor_.RunOne());
        rotation_gate.Open();
        const Status rot_status = rotating.get();
        file_system_.SetOperationHook({});
        ASSERT_FALSE(rot_status.has_value());
        EXPECT_EQ(rot_status.error().message(), "background flush failed during rotation");
    }
}

TEST_F(DatabaseTest, PipelinedConcurrentWritesAndMixedReadsRemainLinearizableThroughRotations) {
    DatabaseEngineOptions opts = options_;
    opts.executor = nullptr;  // real background flush + compaction threads
    opts.max_write_buffer_number = 4;
    opts.memtable_size_threshold = 64 * 1024;
    auto opened = DatabaseEngine::Open(opts, directory_ / "pipelined-rw");
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    const auto database = std::move(*opened);

    constexpr int WriterCount = 8;
    constexpr int WritesPerThread = 40;
    constexpr int ReaderCount = 4;
    std::atomic<bool> writers_done{false};
    std::atomic<int> read_errors{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < ReaderCount; ++r) {
        readers.emplace_back([&, r] {
            while (!writers_done.load(std::memory_order_acquire)) {
                for (int w = 0; w < WriterCount; ++w) {
                    const std::string key =
                        "pw_" + std::to_string(w) + "_" + std::to_string((r * 7) % WritesPerThread);
                    std::vector<std::byte> val;
                    const auto res = database->Get(AsBytes(key), val);
                    if (!res.has_value()) {
                        read_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    std::vector<std::thread> writers;
    for (int w = 0; w < WriterCount; ++w) {
        writers.emplace_back([&, w] {
            for (int i = 0; i < WritesPerThread; ++i) {
                EncodedWriteBatch batch;
                if (i % 10 == 0) {
                    // Exercise empty batch inside concurrent pipelined groups.
                    EXPECT_TRUE(database->Write(batch, false).has_value());
                }
                const std::string key = "pw_" + std::to_string(w) + "_" + std::to_string(i);
                const std::string val(1024, static_cast<char>('a' + ((w + i) % 26)));
                batch.Put(AsBytes(key), AsBytes(val));
                EXPECT_TRUE(database->Write(batch, i % 8 == 0).has_value());
            }
        });
    }

    for (std::thread& t : writers) {
        t.join();
    }
    writers_done.store(true, std::memory_order_release);
    for (std::thread& t : readers) {
        t.join();
    }

    EXPECT_EQ(read_errors.load(std::memory_order_relaxed), 0);
    ASSERT_TRUE(database->WaitForBackgroundWork().has_value());
    for (int w = 0; w < WriterCount; ++w) {
        for (int i = 0; i < WritesPerThread; ++i) {
            const std::string key = "pw_" + std::to_string(w) + "_" + std::to_string(i);
            const std::string expected(1024, static_cast<char>('a' + ((w + i) % 26)));
            EXPECT_EQ(Get(*database, key), expected);
        }
    }
    EXPECT_TRUE(database->Close().has_value());
}

TEST_F(DatabaseTest, PipelinedGroupWalFailureAndExceptionsLatchStickyErrorAndWakeFollowers) {
    // 1. WAL I/O failure on a multi-writer group wakes all followers with the WAL error.
    {
        auto opened = DatabaseEngine::Open(options_, directory_ / "pipe-wal-fail");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        const auto database = std::move(*opened);

        Gate first_write;
        first_write.Close([](std::string_view op) {
            return op.starts_with("append ") && op.ends_with(".log");
        });
        file_system_.SetOperationHook(std::ref(first_write));

        std::thread t0([&] { EXPECT_TRUE(Put(*database, "seed", "0").has_value()); });
        first_write.WaitUntilReached();

        Status s1, s2;
        std::thread t1([&] { s1 = Put(*database, "g1", "1"); });
        std::thread t2([&] { s2 = Put(*database, "g2", "2"); });
        while (database->GetState()->write_queue_depth < 3U) {
            std::this_thread::yield();
        }

        bool t0_flushed = false;
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (!t0_flushed && op.starts_with("flush ") && op.ends_with(".log")) {
                t0_flushed = true;
                return {};
            }
            if (t0_flushed && op.starts_with("append ") && op.ends_with(".log")) {
                return std::unexpected(Error::Io("injected group wal failure"));
            }
            return {};
        });
        first_write.Open();

        t0.join();
        t1.join();
        t2.join();
        file_system_.SetOperationHook({});

        ASSERT_FALSE(s1.has_value());
        ASSERT_FALSE(s2.has_value());
        EXPECT_EQ(s1.error().message(), "injected group wal failure");
        EXPECT_EQ(s2.error().message(), "injected group wal failure");
    }

    // 2. WAL exception on a multi-writer group latches sticky error and wakes followers.
    {
        auto opened = DatabaseEngine::Open(options_, directory_ / "pipe-wal-throw");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        const auto database = std::move(*opened);

        Gate first_write;
        first_write.Close([](std::string_view op) {
            return op.starts_with("append ") && op.ends_with(".log");
        });
        file_system_.SetOperationHook(std::ref(first_write));

        std::thread t0([&] { EXPECT_TRUE(Put(*database, "seed", "0").has_value()); });
        first_write.WaitUntilReached();

        bool threw = false;
        Status follower_status;
        std::thread t1([&] {
            try {
                static_cast<void>(Put(*database, "g1", "1"));
            } catch (const std::runtime_error&) {
                threw = true;
            }
        });
        std::thread t2([&] {
            try {
                follower_status = Put(*database, "g2", "2");
            } catch (const std::runtime_error&) {
                threw = true;
            }
        });
        while (database->GetState()->write_queue_depth < 3U) {
            std::this_thread::yield();
        }

        bool t0_flushed = false;
        file_system_.SetOperationHook([&](std::string_view op) -> Status {
            if (!t0_flushed && op.starts_with("flush ") && op.ends_with(".log")) {
                t0_flushed = true;
                return {};
            }
            if (t0_flushed && op.starts_with("append ") && op.ends_with(".log")) {
                throw std::runtime_error("injected group wal throw");
            }
            return {};
        });
        first_write.Open();

        t0.join();
        t1.join();
        t2.join();
        file_system_.SetOperationHook({});

        EXPECT_TRUE(threw);
        EXPECT_FALSE(Put(*database, "after", "x").has_value());
    }

    // 3. Empty-batch multi-writer group exercises total_count == 0 path cleanly.
    {
        auto opened = DatabaseEngine::Open(options_, directory_ / "pipe-empty-group");
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        const auto database = std::move(*opened);

        Gate first_write;
        first_write.Close([](std::string_view op) {
            return op.starts_with("append ") && op.ends_with(".log");
        });
        file_system_.SetOperationHook(std::ref(first_write));

        std::thread t0([&] { EXPECT_TRUE(Put(*database, "seed", "0").has_value()); });
        first_write.WaitUntilReached();

        Status s1, s2;
        std::thread t1([&] {
            EncodedWriteBatch empty;
            s1 = database->Write(empty, false);
        });
        std::thread t2([&] {
            EncodedWriteBatch empty;
            s2 = database->Write(empty, false);
        });
        while (database->GetState()->write_queue_depth < 3U) {
            std::this_thread::yield();
        }
        first_write.Open();

        t0.join();
        t1.join();
        t2.join();
        file_system_.SetOperationHook({});

        EXPECT_TRUE(s1.has_value());
        EXPECT_TRUE(s2.has_value());
        EXPECT_EQ(database->GetState()->last_sequence, 1U);
    }
}

}  // namespace database_test
}  // namespace modern_leveldb
