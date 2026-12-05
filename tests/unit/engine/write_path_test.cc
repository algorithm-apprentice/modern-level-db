#include "engine/write_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "format/internal_key.h"
#include "format/write_batch.h"
#include "memory/memtable.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"
#include "support/memory_file_system.h"
#include "wal/wal_io.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;

static_assert(!std::is_copy_constructible_v<WriteQueue>);
static_assert(!std::is_move_constructible_v<WriteQueue>);

EncodedWriteBatch Batch(std::initializer_list<std::pair<std::string_view, std::string_view>> puts) {
    EncodedWriteBatch batch;
    for (const auto& [key, value] : puts) {
        batch.Put(AsBytes(key), AsBytes(value));
    }
    return batch;
}

// The keys of a batch's entries, joined by commas.
std::string Keys(const EncodedWriteBatch& batch) {
    std::string keys;
    WriteBatchReader reader = WriteBatchReader::OpenTrusted(batch);
    while (const std::optional<WriteBatchEntry> entry = reader.Next()) {
        if (!keys.empty()) {
            keys += ",";
        }
        keys += std::string(AsStringView(entry->key));
    }
    return keys;
}

std::size_t ValueSizeForEncodedBatchSize(std::string_view key, std::size_t target_size) {
    std::size_t low = 0;
    std::size_t high = target_size;
    while (low <= high) {
        const std::size_t value_size = low + (high - low) / 2U;
        const EncodedWriteBatch batch = Batch({{key, std::string(value_size, 'v')}});
        const std::size_t encoded_size = batch.encoded().size();
        if (encoded_size == target_size) {
            return value_size;
        }
        if (encoded_size < target_size) {
            low = value_size + 1U;
        } else {
            if (value_size == 0) {
                break;
            }
            high = value_size - 1U;
        }
    }
    ADD_FAILURE() << "No one-record batch has encoded size " << target_size;
    return 0;
}

std::string Lookup(const MemTable& memtable, std::string_view key, SequenceNumber sequence) {
    const MemTableLookup found = memtable.Lookup(LookupKey::Create(AsBytes(key), sequence).value());
    if (found.kind == MemTableLookupKind::Missing) {
        return "<missing>";
    }
    if (found.kind == MemTableLookupKind::Deletion) {
        return "<deleted>";
    }
    return std::string(AsStringView(found.value));
}

TEST(InsertBatchTest, AddsEntriesWithTheirSequences) {
    EncodedWriteBatch batch;
    batch.Put(AsBytes("a"), AsBytes("alpha"));
    batch.Delete(AsBytes("b"));
    batch.Put(AsBytes("a"), AsBytes("again"));
    batch.SetSequence(10);
    MemTable memtable(BytewiseComparator());

    WriteBatchReader reader = WriteBatchReader::Open(batch.encoded()).value();
    InsertBatch(reader, memtable);

    EXPECT_EQ(Lookup(memtable, "a", 10), "alpha");
    EXPECT_EQ(Lookup(memtable, "a", 12), "again");
    EXPECT_EQ(Lookup(memtable, "b", 11), "<deleted>");
    EXPECT_EQ(Lookup(memtable, "b", 10), "<missing>");
}

TEST(InsertBatchTest, TrustedOwnedBatchAddsEntriesWithoutRevalidation) {
    EncodedWriteBatch batch;
    batch.Put(AsBytes("a"), AsBytes("alpha"));
    batch.Delete(AsBytes("b"));
    batch.SetSequence(20);
    MemTable memtable(BytewiseComparator());

    WriteBatchReader reader = WriteBatchReader::OpenTrusted(batch);
    InsertBatch(reader, memtable);

    EXPECT_EQ(Lookup(memtable, "a", 20), "alpha");
    EXPECT_EQ(Lookup(memtable, "b", 21), "<deleted>");
}

class CommitGroupTest : public testing::Test {
protected:
    std::unique_ptr<WalWriter> OpenLog() {
        auto file = file_system_.OpenWritable(std::filesystem::path("db") / "000005.log");
        EXPECT_TRUE(file.has_value());
        return std::make_unique<WalWriter>(std::move(file).value());
    }

    std::vector<std::string> Operations(std::size_t start) const {
        return std::vector<std::string>(
            file_system_.operations().begin() + static_cast<std::ptrdiff_t>(start),
            file_system_.operations().end());
    }

    MemoryFileSystem file_system_;
    MemTable memtable_{BytewiseComparator()};
};

TEST_F(CommitGroupTest, LogsSyncsAndInserts) {
    const auto log = OpenLog();
    EncodedWriteBatch group = Batch({{"a", "1"}, {"b", "2"}});
    group.SetSequence(7);

    std::size_t start = file_system_.operations().size();
    ASSERT_TRUE(CommitGroup(group, false, *log, memtable_).has_value());
    EXPECT_EQ(Operations(start), (std::vector<std::string>{"append 000005.log", "append 000005.log",
                                                           "flush 000005.log"}));
    EXPECT_EQ(Lookup(memtable_, "a", 7), "1");
    EXPECT_EQ(Lookup(memtable_, "b", 8), "2");

    EncodedWriteBatch synced = Batch({{"c", "3"}});
    synced.SetSequence(9);
    start = file_system_.operations().size();
    ASSERT_TRUE(CommitGroup(synced, true, *log, memtable_).has_value());
    EXPECT_EQ(Operations(start).back(), "sync 000005.log");
    EXPECT_EQ(Lookup(memtable_, "c", 9), "3");

    // The log holds both groups, each with its sequence.
    auto file = file_system_.OpenSequential(std::filesystem::path("db") / "000005.log");
    ASSERT_TRUE(file.has_value());
    WalReader reader(std::move(file).value());
    std::vector<SequenceNumber> sequences;
    while (true) {
        auto event = reader.ReadNext();
        ASSERT_TRUE(event.has_value());
        if (!event->has_value()) {
            break;
        }
        const auto& record = std::get<WalLogicalRecord>(**event);
        sequences.push_back(WriteBatchReader::Open(record.data).value().sequence());
    }
    EXPECT_EQ(sequences, (std::vector<SequenceNumber>{7, 9}));
}

TEST_F(CommitGroupTest, InsertsNothingAfterALogFailure) {
    for (std::size_t failing = 0; failing < 4; ++failing) {
        SCOPED_TRACE(failing);
        MemTable memtable(BytewiseComparator());
        const auto log = OpenLog();
        EncodedWriteBatch group = Batch({{"a", "1"}});
        group.SetSequence(3);
        file_system_.FailOperation(file_system_.operations().size() + failing,
                                   Error::Io("injected failure"));

        const Status failed = CommitGroup(group, true, *log, memtable);

        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().message(), "injected failure");
        EXPECT_EQ(Lookup(memtable, "a", 3), "<missing>");
    }
}

// Scripts the prepare and commit functions of a queue. Each step can be told
// to wait, with the lock released, until the test opens its gate, and to fail
// or throw. Commits record their groups.
class QueueHarness {
public:
    struct Script {
        // Steps to run before this one fails, waits, or throws; zero means the next.
        std::optional<int> fail_at;
        std::optional<int> wait_at;
        std::optional<int> throw_at;
        // Whether the step releases the lock before it throws, as an interrupted
        // commit may.
        bool unlock_to_throw = false;
        int calls = 0;
        bool gate_open = false;
        bool waiting = false;
    };

    Script& prepare() { return prepare_; }
    Script& commit() { return commit_; }
    std::mutex& mutex() { return mutex_; }
    WriteQueue& queue() { return queue_; }

    std::vector<std::string> groups() {
        std::lock_guard lock(mutex_);
        return groups_;
    }

    // Whether each prepare call was forced, in order.
    std::vector<bool> forced() {
        std::lock_guard lock(mutex_);
        return forced_;
    }

    std::map<std::string, SequenceNumber> sequences() {
        std::lock_guard lock(mutex_);
        return sequences_;
    }

    // Starts a thread that queues a forced writer and records its status.
    void StartForce(std::string name) {
        threads_.emplace_back([this, name = std::move(name)] {
            std::unique_lock lock(mutex_);
            const Status status =
                queue_.Force(lock, [this](std::unique_lock<std::mutex>& owned_lock, bool force) {
                    forced_.push_back(force);
                    return Step(owned_lock, prepare_);
                });
            results_[name] = status.has_value() ? "ok" : std::string(status.error().message());
        });
    }

    // Starts a thread that writes the batch and records its status.
    void StartWriter(std::string key, bool sync, std::size_t value_size = 1,
                     SequenceNumber sequence = 0) {
        threads_.emplace_back([this, key = std::move(key), sync, value_size, sequence] {
            EncodedWriteBatch batch = Batch({{key, std::string(value_size, 'v')}});
            batch.SetSequence(sequence);
            std::string result;
            try {
                std::unique_lock lock(mutex_);
                const Status status = queue_.Write(
                    lock, batch, sync,
                    [this](std::unique_lock<std::mutex>& owned_lock, bool force) {
                        forced_.push_back(force);
                        return Step(owned_lock, prepare_);
                    },
                    [this](std::unique_lock<std::mutex>& owned_lock, EncodedWriteBatch& group,
                           bool group_sync) {
                        groups_.push_back(Keys(group) + (group_sync ? " (sync)" : ""));
                        return Step(owned_lock, commit_);
                    });
                result = status.has_value() ? "ok" : std::string(status.error().message());
            } catch (const std::runtime_error& error) {
                result = std::string("threw ") + error.what();
            }
            std::lock_guard lock(mutex_);
            results_[key] = result;
            sequences_[key] = batch.sequence();
        });
    }

    // Waits until the queue holds the writers.
    void WaitForQueue(std::size_t writers) {
        while (true) {
            std::unique_lock lock(mutex_);
            if (queue_.size() >= writers) {
                return;
            }
            lock.unlock();
            std::this_thread::yield();
        }
    }

    // Waits until a step waits at its gate.
    void WaitForGate(Script& script) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return script.waiting; });
    }

    void OpenGate(Script& script) {
        std::lock_guard lock(mutex_);
        script.gate_open = true;
        changed_.notify_all();
    }

    std::map<std::string, std::string> Join() {
        for (std::thread& thread : threads_) {
            thread.join();
        }
        threads_.clear();
        std::lock_guard lock(mutex_);
        return results_;
    }

private:
    Status Step(std::unique_lock<std::mutex>& lock, Script& script) {
        const int call = script.calls++;
        if (script.wait_at == call) {
            script.waiting = true;
            changed_.notify_all();
            changed_.wait(lock, [&] { return script.gate_open; });
            script.waiting = false;
        }
        if (script.throw_at == call) {
            if (script.unlock_to_throw) {
                lock.unlock();
            }
            throw std::runtime_error("step failed");
        }
        if (script.fail_at == call) {
            return std::unexpected(Error::Io("step failed"));
        }
        return {};
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    Script prepare_;
    Script commit_;
    std::vector<std::string> groups_;
    std::vector<bool> forced_;
    std::map<std::string, std::string> results_;
    std::map<std::string, SequenceNumber> sequences_;
    std::vector<std::thread> threads_;
    WriteQueue queue_;
};

TEST(WriteQueueTest, CommitsASingleWriterAlone) {
    QueueHarness harness;
    harness.StartWriter("w1", true);
    EXPECT_EQ(harness.Join(), (std::map<std::string, std::string>{{"w1", "ok"}}));
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1 (sync)"}));
    std::unique_lock lock(harness.mutex());
    EXPECT_EQ(harness.queue().size(), 0U);
}

TEST(WriteQueueTest, UsesTheSingleLeaderDirectlyAndRestoresItsSequence) {
    WriteQueue queue;
    std::mutex mutex;
    EncodedWriteBatch batch = Batch({{"w1", "v"}});
    batch.SetSequence(41);
    const std::byte* const storage = batch.encoded().data();
    bool committed = false;
    std::unique_lock lock(mutex);

    const Status status = queue.Write(
        lock, batch, false, [](std::unique_lock<std::mutex>&, bool) -> Status { return {}; },
        [&](std::unique_lock<std::mutex>&, EncodedWriteBatch& group, bool) -> Status {
            EXPECT_EQ(group.encoded().data(), storage);
            group.SetSequence(7);
            committed = true;
            return {};
        });

    EXPECT_TRUE(status.has_value());
    EXPECT_TRUE(committed);
    EXPECT_EQ(batch.sequence(), 41U);
}

TEST(WriteQueueTest, RestoresTheSingleLeaderSequenceAfterACommitError) {
    WriteQueue queue;
    std::mutex mutex;
    EncodedWriteBatch batch = Batch({{"w1", "v"}});
    batch.SetSequence(42);
    std::unique_lock lock(mutex);

    const Status status = queue.Write(
        lock, batch, false, [](std::unique_lock<std::mutex>&, bool) -> Status { return {}; },
        [](std::unique_lock<std::mutex>&, EncodedWriteBatch& group, bool) -> Status {
            group.SetSequence(8);
            return std::unexpected(Error::Io("commit failed"));
        });

    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error().message(), "commit failed");
    EXPECT_EQ(batch.sequence(), 42U);
}

TEST(WriteQueueTest, RestoresTheSingleLeaderSequenceAndLockAfterAnException) {
    WriteQueue queue;
    std::mutex mutex;
    EncodedWriteBatch batch = Batch({{"w1", "v"}});
    batch.SetSequence(43);
    std::unique_lock lock(mutex);

    EXPECT_THROW(
        static_cast<void>(queue.Write(
            lock, batch, false, [](std::unique_lock<std::mutex>&, bool) -> Status { return {}; },
            [](std::unique_lock<std::mutex>& owned_lock, EncodedWriteBatch& group, bool) -> Status {
                group.SetSequence(9);
                owned_lock.unlock();
                throw std::runtime_error("commit threw");
            })),
        std::runtime_error);

    EXPECT_TRUE(lock.owns_lock());
    EXPECT_EQ(batch.sequence(), 43U);
    EXPECT_EQ(queue.size(), 0U);
}

TEST(WriteQueueTest, GroupsWritersThatQueueWhileTheFrontPrepares) {
    QueueHarness harness;
    harness.prepare().wait_at = 0;
    harness.StartWriter("w1", false);
    harness.WaitForGate(harness.prepare());
    harness.StartWriter("w2", false);
    harness.WaitForQueue(2);
    harness.StartWriter("w3", false);
    harness.WaitForQueue(3);

    harness.OpenGate(harness.prepare());

    EXPECT_EQ(harness.Join(),
              (std::map<std::string, std::string>{{"w1", "ok"}, {"w2", "ok"}, {"w3", "ok"}}));
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1,w2,w3"}));
}

TEST(WriteQueueTest, FailsOnlyTheFrontWriterWhenPreparingFails) {
    QueueHarness harness;
    harness.prepare().wait_at = 0;
    harness.prepare().fail_at = 0;
    harness.StartWriter("w1", false);
    harness.WaitForGate(harness.prepare());
    harness.StartWriter("w2", false);
    harness.WaitForQueue(2);
    harness.StartWriter("w3", false);
    harness.WaitForQueue(3);

    harness.OpenGate(harness.prepare());

    EXPECT_EQ(harness.Join(), (std::map<std::string, std::string>{
                                  {"w1", "step failed"}, {"w2", "ok"}, {"w3", "ok"}}));
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w2,w3"}));
}

TEST(WriteQueueTest, GivesEveryWriterOfAGroupItsStatus) {
    QueueHarness harness;
    harness.prepare().wait_at = 0;
    harness.commit().fail_at = 0;
    harness.StartWriter("w1", false);
    harness.WaitForGate(harness.prepare());
    harness.StartWriter("w2", false);
    harness.WaitForQueue(2);

    harness.OpenGate(harness.prepare());

    EXPECT_EQ(harness.Join(),
              (std::map<std::string, std::string>{{"w1", "step failed"}, {"w2", "step failed"}}));
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1,w2"}));
}

TEST(WriteQueueTest, KeepsSyncWritersOutOfGroupsThatDoNotSync) {
    QueueHarness harness;
    harness.prepare().wait_at = 0;
    harness.StartWriter("w1", false);
    harness.WaitForGate(harness.prepare());
    harness.StartWriter("w2", false);
    harness.WaitForQueue(2);
    harness.StartWriter("w3", true);
    harness.WaitForQueue(3);
    harness.StartWriter("w4", false);
    harness.WaitForQueue(4);
    harness.StartWriter("w5", true);
    harness.WaitForQueue(5);

    harness.OpenGate(harness.prepare());

    harness.Join();
    // A group that syncs takes writers whether or not they ask for a sync.
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1,w2", "w3,w4,w5 (sync)"}));
}

TEST(WriteQueueTest, LimitsTheSizeOfAGroup) {
    constexpr std::size_t KiB = 1024;
    for (const auto& [sizes, expected] :
         std::vector<std::pair<std::vector<std::size_t>, std::vector<std::string>>>{
             // A small front batch lets the group grow by 128 KiB.
             {{10, 100 * KiB, 40 * KiB}, {"w1,w2", "w3"}},
             // A large one lets it grow to 1 MiB.
             {{200 * KiB, 500 * KiB, 400 * KiB}, {"w1,w2", "w3"}},
             {{200 * KiB, 500 * KiB, 300 * KiB}, {"w1,w2,w3"}}}) {
        SCOPED_TRACE(sizes[1]);
        QueueHarness harness;
        harness.prepare().wait_at = 0;
        harness.StartWriter("w1", false, sizes[0]);
        harness.WaitForGate(harness.prepare());
        harness.StartWriter("w2", false, sizes[1]);
        harness.WaitForQueue(2);
        harness.StartWriter("w3", false, sizes[2]);
        harness.WaitForQueue(3);

        harness.OpenGate(harness.prepare());

        harness.Join();
        EXPECT_EQ(harness.groups(), expected);
    }
}

TEST(WriteQueueTest, AdmitsExactSmallAndLargeGroupLimitsButNotOneByteMore) {
    constexpr std::size_t KiB = 1'024;
    constexpr std::size_t MiB = 1'024 * KiB;
    struct Boundary {
        std::size_t leader_size;
        std::size_t follower_size;
    };
    constexpr std::array boundaries{
        Boundary{64, 128 * KiB},
        Boundary{200 * KiB, MiB - 200 * KiB},
    };
    for (const Boundary& boundary : boundaries) {
        SCOPED_TRACE(boundary.leader_size);
        const std::size_t leader_value = ValueSizeForEncodedBatchSize("w1", boundary.leader_size);
        const std::size_t exact_value = ValueSizeForEncodedBatchSize("w2", boundary.follower_size);
        const std::size_t over_value =
            ValueSizeForEncodedBatchSize("w2", boundary.follower_size + 1U);
        const std::array cases{
            std::pair{exact_value, std::vector<std::string>{"w1,w2"}},
            std::pair{over_value, std::vector<std::string>{"w1", "w2"}},
        };
        for (const auto& [follower_value, expected] : cases) {
            QueueHarness harness;
            harness.prepare().wait_at = 0;
            harness.StartWriter("w1", false, leader_value);
            harness.WaitForGate(harness.prepare());
            harness.StartWriter("w2", false, follower_value);
            harness.WaitForQueue(2);

            harness.OpenGate(harness.prepare());

            EXPECT_EQ(harness.Join(),
                      (std::map<std::string, std::string>{{"w1", "ok"}, {"w2", "ok"}}));
            EXPECT_EQ(harness.groups(), expected);
        }
    }
}

TEST(WriteQueueTest, GroupsBatchesWhateverSequencesTheyHold) {
    QueueHarness harness;
    harness.prepare().wait_at = 0;
    // The front batch's own sequence leaves no room for more entries.
    harness.StartWriter("w1", false, 1, MaxSequenceNumber);
    harness.WaitForGate(harness.prepare());
    harness.StartWriter("w2", false, 1, MaxSequenceNumber);
    harness.WaitForQueue(2);

    harness.OpenGate(harness.prepare());

    EXPECT_EQ(harness.Join(), (std::map<std::string, std::string>{{"w1", "ok"}, {"w2", "ok"}}));
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1,w2"}));
    EXPECT_EQ(harness.sequences(), (std::map<std::string, SequenceNumber>{
                                       {"w1", MaxSequenceNumber}, {"w2", MaxSequenceNumber}}));
}

TEST(WriteQueueTest, LeavesAWriterThatArrivesDuringACommitForTheNextGroup) {
    QueueHarness harness;
    harness.commit().wait_at = 0;
    harness.commit().fail_at = 0;
    harness.StartWriter("w1", false);
    harness.WaitForGate(harness.commit());
    harness.StartWriter("w2", false);
    harness.WaitForQueue(2);

    harness.OpenGate(harness.commit());

    EXPECT_EQ(harness.Join(),
              (std::map<std::string, std::string>{{"w1", "step failed"}, {"w2", "ok"}}));
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1", "w2"}));
}

TEST(WriteQueueTest, ReleasesTheQueueWhenAStepThrows) {
    {
        // Only the front writer is affected when preparing throws, here with the
        // lock held.
        QueueHarness harness;
        harness.prepare().wait_at = 0;
        harness.prepare().throw_at = 0;
        harness.StartWriter("w1", false);
        harness.WaitForGate(harness.prepare());
        harness.StartWriter("w2", false);
        harness.WaitForQueue(2);
        harness.OpenGate(harness.prepare());
        EXPECT_EQ(harness.Join(),
                  (std::map<std::string, std::string>{{"w1", "threw step failed"}, {"w2", "ok"}}));
        EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w2"}));
    }
    {
        // The writers of a group whose commit throws are aborted, and a writer
        // that arrived during the commit leads the next group.
        QueueHarness harness;
        harness.prepare().wait_at = 0;
        harness.commit().wait_at = 0;
        harness.commit().throw_at = 0;
        harness.commit().unlock_to_throw = true;
        harness.StartWriter("w1", false);
        harness.WaitForGate(harness.prepare());
        harness.StartWriter("w2", false);
        harness.WaitForQueue(2);
        harness.OpenGate(harness.prepare());
        harness.WaitForGate(harness.commit());
        harness.StartWriter("w3", false);
        harness.WaitForQueue(3);
        harness.OpenGate(harness.commit());
        const std::map<std::string, std::string> results = harness.Join();
        EXPECT_EQ(results.at("w1"), "threw step failed");
        EXPECT_NE(results.at("w2").find("aborted"), std::string::npos) << results.at("w2");
        EXPECT_EQ(results.at("w3"), "ok");
        EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1,w2", "w3"}));
    }
}

TEST(WriteQueueTest, ReacquiresAfterPrepareUnlocksAndThrowsBeforeWakingTheFollower) {
    QueueHarness harness;
    harness.prepare().wait_at = 0;
    harness.prepare().throw_at = 0;
    harness.prepare().unlock_to_throw = true;
    harness.StartWriter("w1", false);
    harness.WaitForGate(harness.prepare());
    harness.StartWriter("w2", false);
    harness.WaitForQueue(2);

    harness.OpenGate(harness.prepare());

    EXPECT_EQ(harness.Join(),
              (std::map<std::string, std::string>{{"w1", "threw step failed"}, {"w2", "ok"}}));
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w2"}));
    std::unique_lock lock(harness.mutex());
    EXPECT_EQ(harness.queue().size(), 0U);
}

TEST(WriteQueueTest, RunsAForcedWriterAloneBetweenGroups) {
    QueueHarness harness;
    harness.prepare().wait_at = 0;
    harness.StartWriter("w1", false);
    harness.WaitForGate(harness.prepare());
    harness.StartForce("f");
    harness.WaitForQueue(2);
    harness.StartWriter("w2", false);
    harness.WaitForQueue(3);

    harness.OpenGate(harness.prepare());

    EXPECT_EQ(harness.Join(),
              (std::map<std::string, std::string>{{"f", "ok"}, {"w1", "ok"}, {"w2", "ok"}}));
    // The forced writer ends the first group and commits nothing.
    EXPECT_EQ(harness.groups(), (std::vector<std::string>{"w1", "w2"}));
    EXPECT_EQ(harness.forced(), (std::vector<bool>{false, true, false}));
}

TEST(WriteQueueTest, ReturnsTheErrorOfAForcedPreparation) {
    QueueHarness harness;
    harness.prepare().fail_at = 0;
    harness.StartForce("f");

    EXPECT_EQ(harness.Join(), (std::map<std::string, std::string>{{"f", "step failed"}}));
    EXPECT_TRUE(harness.groups().empty());
    EXPECT_EQ(harness.forced(), (std::vector<bool>{true}));
}

TEST(WriteQueueTest, CommitsEveryWriteOnceInOrder) {
    std::mutex mutex;
    std::vector<std::string> committed;
    WriteQueue queue;
    auto prepare = [](std::unique_lock<std::mutex>&, bool) -> Status { return {}; };
    auto commit = [&](std::unique_lock<std::mutex>& lock, EncodedWriteBatch& group,
                      bool) -> Status {
        const std::string keys = Keys(group);
        // Let writers queue while the lock is released.
        lock.unlock();
        std::this_thread::yield();
        lock.lock();
        std::size_t start = 0;
        while (start <= keys.size()) {
            const std::size_t end = std::min(keys.find(',', start), keys.size());
            committed.push_back(keys.substr(start, end - start));
            start = end + 1;
        }
        return {};
    };
    constexpr int Threads = 8;
    constexpr int Writes = 200;
    std::vector<std::thread> threads;
    for (int thread = 0; thread < Threads; ++thread) {
        threads.emplace_back([&, thread] {
            for (int write = 0; write < Writes; ++write) {
                const std::string key = std::to_string(thread) + ":" + std::to_string(write);
                EncodedWriteBatch batch = Batch({{key, "v"}});
                std::unique_lock lock(mutex);
                EXPECT_TRUE(queue.Write(lock, batch, write % 10 == 0, prepare, commit).has_value());
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    ASSERT_EQ(committed.size(), static_cast<std::size_t>(Threads * Writes));
    std::map<int, int> next;
    for (const std::string& key : committed) {
        const int thread = std::stoi(key.substr(0, key.find(':')));
        const int write = std::stoi(key.substr(key.find(':') + 1));
        EXPECT_EQ(write, next[thread]) << key;
        next[thread] = write + 1;
    }
}

TEST(WriteQueueTest, PipelinedWritesOverlapWalWithParallelInsertAndPublishInOrder) {
    struct FakeReservation {
        SequenceNumber first_sequence;
        SequenceNumber last_sequence;
        WalWriter* log;
        MemTable* memtable;
    };

    MemoryFileSystem fs;
    auto log_file = fs.OpenWritable(std::filesystem::path("db") / "000001.log");
    ASSERT_TRUE(log_file.has_value());
    WalWriter log(std::move(*log_file));
    MemTable memtable(BytewiseComparator());

    std::mutex mutex;
    std::condition_variable cv;
    WriteQueue queue;
    SequenceNumber allocated_seq = 0;
    SequenceNumber published_seq = 0;
    std::vector<SequenceNumber> published_order;

    // Gate Group 1's parallel inserts so Group 2 runs WAL + MemTable insert
    // concurrently and finishes BEFORE Group 1, proving ordered sequence publication.
    bool allow_g1_insert = false;
    bool allow_g1_last_follower = false;
    bool g1_wal_entered = false;
    bool allow_g1_wal = false;
    bool g2_insert_finished = false;
    int g1_inserting = 0;

    auto run_pipelined = [&](EncodedWriteBatch& batch, bool is_g1) -> Status {
        std::unique_lock lock(mutex);
        return queue.WritePipelined(
            lock, batch, false,
            [&](std::unique_lock<std::mutex>& owned, bool) -> Status {
                if (is_g1) {
                    g1_wal_entered = true;
                    cv.notify_all();
                    cv.wait(owned, [&] { return allow_g1_wal; });
                }
                return {};
            },
            [&](const EncodedWriteBatch&, SequenceNumber, MemTable&) {
                ADD_FAILURE() << "expected pipelined path rather than single-writer fast path";
            },
            [&](std::uint32_t count) noexcept -> FakeReservation {
                const SequenceNumber first = allocated_seq + 1;
                const SequenceNumber last = count > 0 ? first + count - 1 : allocated_seq;
                allocated_seq = last;
                return {first, last, &log, &memtable};
            },
            [&](std::unique_lock<std::mutex>& owned, const EncodedWriteBatch& grp, bool sync,
                WalWriter& w) -> Status {
                owned.unlock();
                const Status s = PersistGroup(grp, sync, w);
                owned.lock();
                return s;
            },
            []() noexcept { return false; },
            []() -> Status { return std::unexpected(Error::Io("unreachable")); },
            [&](const EncodedWriteBatch& b, SequenceNumber seq, MemTable& mt) {
                if (is_g1) {
                    {
                        std::unique_lock g(mutex);
                        ++g1_inserting;
                        cv.notify_all();
                        cv.wait(g, [&] { return allow_g1_insert; });
                        if (seq == 3U) {
                            cv.wait(g, [&] { return allow_g1_last_follower; });
                        }
                    }
                    InsertBatchConcurrent(b, seq, mt);
                } else {
                    InsertBatchConcurrent(b, seq, mt);
                    std::lock_guard g(mutex);
                    g2_insert_finished = true;
                    cv.notify_all();
                }
            },
            []() noexcept {},
            [&](Status& out, SequenceNumber last_seq, std::uint32_t count, bool) noexcept {
                if (count > 0) {
                    published_seq = last_seq;
                    published_order.push_back(last_seq);
                }
                out = {};
            },
            /*parallel_insert_min_entries=*/2U);
    };

    EncodedWriteBatch b1 = Batch({{"k1", "v1"}});
    EncodedWriteBatch b2 = Batch({{"k2", "v2"}});
    EncodedWriteBatch b3 = Batch({{"k3", "v3"}});
    EncodedWriteBatch b4 = Batch({{"k4", "v4"}});

    Status s1, s2, s3, s4;
    std::thread t1([&] { s1 = run_pipelined(b1, true); });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return g1_wal_entered; });
    }
    std::thread t2([&] { s2 = run_pipelined(b2, true); });
    std::thread t3([&] { s3 = run_pipelined(b3, true); });
    while (true) {
        std::lock_guard lock(mutex);
        if (queue.size() == 3U) {
            break;
        }
        std::this_thread::yield();
    }

    // Release Group 1 (b1, b2, b3) through WAL into parallel MemTable insert.
    {
        std::lock_guard lock(mutex);
        allow_g1_wal = true;
    }
    cv.notify_all();
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return g1_inserting == 3; });
        EXPECT_TRUE(queue.has_in_flight_pipeline());
    }

    // Launch Group 2 (b4) while Group 1 is still inserting: Group 2 runs WAL +
    // MemTable insert concurrently and finishes inserting BEFORE Group 1!
    std::thread t4([&] { s4 = run_pipelined(b4, false); });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return g2_insert_finished; });
        // Group 2 MUST NOT have published ahead of Group 1!
        EXPECT_EQ(published_seq, 0U);
    }

    // Also verify WaitForPipelineDrain waits until BOTH groups finish.
    bool drained = false;
    std::thread drainer([&] {
        std::unique_lock lock(mutex);
        queue.WaitForPipelineDrain(lock);
        drained = true;
    });

    {
        std::lock_guard lock(mutex);
        allow_g1_insert = true;
    }
    cv.notify_all();
    // Hold the last follower briefly so Leader1 exhausts spin+yield and enters
    // WaitUntilRemainingZero's WaiterBucket sleep fallback before being woken.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    {
        std::lock_guard lock(mutex);
        allow_g1_last_follower = true;
    }
    cv.notify_all();

    t1.join();
    t2.join();
    t3.join();
    t4.join();
    drainer.join();

    // Exercise fast un-gated parallel fan-out so WaitUntilRemainingZero also
    // covers its immediate spin-completion path.
    std::vector<std::thread> fast_writers;
    for (int w = 0; w < 4; ++w) {
        fast_writers.emplace_back([&, w] {
            for (int iter = 0; iter < 25; ++iter) {
                EncodedWriteBatch fb = Batch({{"f" + std::to_string(w) + "_" + std::to_string(iter), "v"}});
                std::unique_lock lock(mutex);
                Status st = queue.WritePipelined(
                    lock, fb, false,
                    [](std::unique_lock<std::mutex>&, bool) -> Status { return {}; },
                    [](const EncodedWriteBatch& item, SequenceNumber first_seq, MemTable& mt) {
                        WriteBatchReader r = WriteBatchReader::OpenTrusted(item, first_seq);
                        InsertBatch(r, mt);
                    },
                    [&](std::uint32_t count) noexcept -> FakeReservation {
                        const SequenceNumber first = allocated_seq + 1;
                        const SequenceNumber last = count > 0 ? first + count - 1 : allocated_seq;
                        allocated_seq = last;
                        return {first, last, &log, &memtable};
                    },
                    [](std::unique_lock<std::mutex>& owned, const EncodedWriteBatch& grp, bool sync,
                       WalWriter& wr) -> Status {
                        owned.unlock();
                        const Status s = PersistGroup(grp, sync, wr);
                        owned.lock();
                        return s;
                    },
                    []() noexcept { return false; },
                    []() -> Status { return std::unexpected(Error::Io("unreachable")); },
                    [](const EncodedWriteBatch& item, SequenceNumber first_seq, MemTable& mt) {
                        InsertBatchConcurrent(item, first_seq, mt);
                    },
                    []() noexcept {},
                    [&](Status& out, SequenceNumber last_seq, std::uint32_t count, bool) noexcept {
                        if (count > 0) {
                            published_seq = last_seq;
                        }
                        out = {};
                    },
                    /*parallel_insert_min_entries=*/2U);
                EXPECT_TRUE(st.has_value());
            }
        });
    }
    for (std::thread& t : fast_writers) {
        t.join();
    }

    EXPECT_TRUE(s1.has_value());
    EXPECT_TRUE(s2.has_value());
    EXPECT_TRUE(s3.has_value());
    EXPECT_TRUE(s4.has_value());
    EXPECT_TRUE(drained);
    EXPECT_EQ(published_order, (std::vector<SequenceNumber>{3U, 4U}));
    EXPECT_EQ(Lookup(memtable, "k1", 4), "v1");
    EXPECT_EQ(Lookup(memtable, "k2", 4), "v2");
    EXPECT_EQ(Lookup(memtable, "k3", 4), "v3");
    EXPECT_EQ(Lookup(memtable, "k4", 4), "v4");
}

TEST(WriteQueueTest, RefillsErrorSlotAcrossConsecutiveGroupFailures) {
    // Exercises EnsureErrorSlot() refill after error_slot_in_use_ == true so
    // consecutive multi-writer group failures each report their own Error cleanly.
    std::mutex mutex;
    std::condition_variable cv;
    WriteQueue queue;

    for (int round = 0; round < 2; ++round) {
        const std::string expected_msg = round == 0 ? "first wal failure" : "second wal failure";
        bool leader_entered = false;
        bool release_leader = false;
        EncodedWriteBatch b1 = Batch({{"a", "1"}});
        EncodedWriteBatch b2 = Batch({{"b", "2"}});
        Status s1, s2;

        auto run = [&](EncodedWriteBatch& b) -> Status {
            std::unique_lock lock(mutex);
            return queue.Write(
                lock, b, false,
                [&](std::unique_lock<std::mutex>& owned, bool) -> Status {
                    leader_entered = true;
                    cv.notify_all();
                    cv.wait(owned, [&] { return release_leader; });
                    return {};
                },
                [&](std::unique_lock<std::mutex>&, EncodedWriteBatch&, bool) -> Status {
                    return std::unexpected(Error::Io(expected_msg));
                });
        };

        std::thread t1([&] { s1 = run(b1); });
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return leader_entered; });
        }
        std::thread t2([&] { s2 = run(b2); });
        while (queue.size() < 2U) {
            std::this_thread::yield();
        }
        {
            std::lock_guard lock(mutex);
            release_leader = true;
        }
        cv.notify_all();
        t1.join();
        t2.join();

        ASSERT_FALSE(s1.has_value());
        ASSERT_FALSE(s2.has_value());
        EXPECT_EQ(s1.error().message(), expected_msg);
        EXPECT_EQ(s2.error().message(), expected_msg);
    }

    // Also verify two simultaneously in-flight pipelined multi-writer groups
    // that both fail during publication share the pre-allocated sticky error slot
    // without allocating after WAL.
    {
        struct FakeRes {
            SequenceNumber first_sequence;
            SequenceNumber last_sequence;
            WalWriter* log;
            MemTable* memtable;
        };
        MemoryFileSystem fs;
        auto wf = fs.OpenWritable(std::filesystem::path("db") / "pipe_err.log");
        ASSERT_TRUE(wf.has_value());
        WalWriter log(std::move(*wf));
        MemTable mt(BytewiseComparator());
        WriteQueue pqueue;
        SequenceNumber seq = 0;
        bool g1_in_wal = false;
        bool allow_g1_wal = false;
        bool g1_in_mt = false;
        bool allow_g1_mt = false;
        bool g2_in_wal = false;
        bool allow_g2_wal = false;
        bool g2_in_mt = false;

        auto run_p = [&](EncodedWriteBatch& b, int grp) -> Status {
            std::unique_lock lock(mutex, std::defer_lock);
            return pqueue.WritePipelined(
                lock, b, false,
                [&](std::unique_lock<std::mutex>& owned, bool) -> Status {
                    if (grp == 1) {
                        g1_in_wal = true;
                        cv.notify_all();
                        cv.wait(owned, [&] { return allow_g1_wal; });
                    } else if (grp == 2) {
                        g2_in_wal = true;
                        cv.notify_all();
                        cv.wait(owned, [&] { return allow_g2_wal; });
                    }
                    return {};
                },
                [](const EncodedWriteBatch&, SequenceNumber, MemTable&) {},
                [&](std::uint32_t c) noexcept -> FakeRes {
                    SequenceNumber f = seq + 1;
                    seq += c;
                    return {f, seq, &log, &mt};
                },
                [](std::unique_lock<std::mutex>& owned, const EncodedWriteBatch& g, bool s,
                   WalWriter& w) -> Status {
                    owned.unlock();
                    return PersistGroup(g, s, w);
                },
                []() noexcept { return false; },
                []() -> Status { return std::unexpected(Error::Io("sticky")); },
                [&](const EncodedWriteBatch&, SequenceNumber, MemTable&) {
                    if (grp == 1) {
                        std::unique_lock g(mutex);
                        g1_in_mt = true;
                        cv.notify_all();
                        cv.wait(g, [&] { return allow_g1_mt; });
                    } else {
                        std::lock_guard g(mutex);
                        g2_in_mt = true;
                        cv.notify_all();
                    }
                },
                []() noexcept {},
                [](Status& out, SequenceNumber, std::uint32_t, bool) noexcept {
                    out = std::unexpected(Error::Io("shared sticky publish failure"));
                },
                /*parallel_insert_min_entries=*/16U);
        };

        EncodedWriteBatch a1 = Batch({{"a1", "1"}}), a2 = Batch({{"a2", "2"}});
        EncodedWriteBatch c1 = Batch({{"c1", "1"}}), c2 = Batch({{"c2", "2"}});
        Status sa1, sa2, sc1, sc2;
        std::thread ta1([&] { sa1 = run_p(a1, 1); });
        {
            std::unique_lock lk(mutex);
            cv.wait(lk, [&] { return g1_in_wal; });
        }
        std::thread ta2([&] { sa2 = run_p(a2, 1); });
        while (pqueue.size() < 2U) {
            std::this_thread::yield();
        }
        {
            std::lock_guard lk(mutex);
            allow_g1_wal = true;
        }
        cv.notify_all();
        {
            std::unique_lock lk(mutex);
            cv.wait(lk, [&] { return g1_in_mt; });
        }
        std::thread tc1([&] { sc1 = run_p(c1, 2); });
        {
            std::unique_lock lk(mutex);
            cv.wait(lk, [&] { return g2_in_wal; });
        }
        std::thread tc2([&] { sc2 = run_p(c2, 2); });
        while (pqueue.size() < 2U) {
            std::this_thread::yield();
        }
        {
            std::lock_guard lk(mutex);
            allow_g2_wal = true;
        }
        cv.notify_all();
        {
            std::unique_lock lk(mutex);
            cv.wait(lk, [&] { return g2_in_mt; });
        }
        {
            std::lock_guard lk(mutex);
            allow_g1_mt = true;
        }
        cv.notify_all();
        ta1.join();
        ta2.join();
        tc1.join();
        tc2.join();
        EXPECT_FALSE(sa1.has_value());
        EXPECT_FALSE(sa2.has_value());
        EXPECT_FALSE(sc1.has_value());
        EXPECT_FALSE(sc2.has_value());
    }
}

}  // namespace
}  // namespace modern_leveldb
