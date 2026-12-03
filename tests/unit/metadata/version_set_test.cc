#include "metadata/version_set.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "format/internal_key.h"
#include "metadata/filenames.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "support/memory_file_system.h"
#include "wal/wal_io.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;

template <typename T>
concept CreatableWith = requires(FileSystem& file_system, T&& comparator) {
    VersionSet::Create(file_system, std::filesystem::path(), std::forward<T>(comparator));
};
template <typename T>
concept RecoverableWith = requires(FileSystem& file_system, T&& comparator) {
    VersionSet::Recover(file_system, std::filesystem::path(), std::forward<T>(comparator));
};

static_assert(!std::is_copy_constructible_v<VersionSet>);
static_assert(!std::is_move_constructible_v<VersionSet>);
static_assert(!std::is_copy_constructible_v<VersionSet::ReadPin>);
static_assert(std::is_nothrow_move_constructible_v<VersionSet::ReadPin>);
static_assert(CreatableWith<const InternalKeyComparator&>);
static_assert(!CreatableWith<InternalKeyComparator>);
static_assert(RecoverableWith<const InternalKeyComparator&>);
static_assert(!RecoverableWith<InternalKeyComparator>);

std::vector<std::byte> Materialize(ByteView bytes) {
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

InternalKey Key(std::string_view user_key, SequenceNumber sequence) {
    auto key = InternalKey::Create(AsBytes(user_key), sequence, ValueKind::Value);
    EXPECT_TRUE(key.has_value());
    return std::move(key).value();
}

FileMetadata File(std::uint64_t number, std::string_view smallest, std::string_view largest) {
    return {.number = number,
            .file_size = number * 1000,
            .smallest = Key(smallest, 100),
            .largest = Key(largest, 100)};
}

std::string Text(const std::optional<std::vector<std::byte>>& bytes) {
    return bytes.has_value() ? std::string(AsStringView(*bytes)) : std::string("<missing>");
}

// The operations of one WAL record small enough for one fragment.
std::vector<std::string> RecordWrite(const std::string& file) {
    return {"append " + file, "append " + file, "flush " + file};
}

std::vector<std::string> Concat(std::initializer_list<std::vector<std::string>> parts) {
    std::vector<std::string> all;
    for (const std::vector<std::string>& part : parts) {
        all.insert(all.end(), part.begin(), part.end());
    }
    return all;
}

class VectorWritableFile final : public WritableFile {
public:
    explicit VectorWritableFile(std::vector<std::byte>& data) : data_(data) {}
    Status Append(ByteView data) override {
        data_.insert(data_.end(), data.begin(), data.end());
        return {};
    }
    Status Flush() override { return {}; }
    Status Sync() override { return {}; }
    Status Close() override { return {}; }

private:
    std::vector<std::byte>& data_;
};

class VectorSequentialFile final : public SequentialFile {
public:
    explicit VectorSequentialFile(std::vector<std::byte> data) : data_(std::move(data)) {}
    Result<std::size_t> Read(MutableByteView output) override {
        const std::size_t count = std::min(output.size(), data_.size() - offset_);
        std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(offset_), count, output.begin());
        offset_ += count;
        return count;
    }

private:
    std::vector<std::byte> data_;
    std::size_t offset_ = 0;
};

class OperationGate {
public:
    explicit OperationGate(std::string operation) : operation_(std::move(operation)) {}

    Status operator()(std::string_view operation) {
        std::unique_lock lock(mutex_);
        if (operation != operation_ || reached_) {
            return {};
        }
        reached_ = true;
        changed_.notify_all();
        changed_.wait(lock, [this] { return open_; });
        return {};
    }

    void WaitUntilReached() {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return reached_; });
    }

    void Open() {
        const std::lock_guard lock(mutex_);
        open_ = true;
        changed_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::string operation_;
    bool reached_ = false;
    bool open_ = false;
};

std::vector<std::byte> Frame(const std::vector<std::vector<std::byte>>& records) {
    std::vector<std::byte> data;
    WalWriter writer(std::make_unique<VectorWritableFile>(data));
    for (const std::vector<std::byte>& record : records) {
        EXPECT_TRUE(writer.AddRecord(record).has_value());
    }
    return data;
}

struct FileSummary {
    std::uint64_t number;
    std::uint64_t file_size;
    std::vector<std::byte> smallest;
    std::vector<std::byte> largest;

    friend bool operator==(const FileSummary&, const FileSummary&) = default;
};

FileSummary Summarize(const FileMetadata& file) {
    return {.number = file.number,
            .file_size = file.file_size,
            .smallest = Materialize(file.smallest.encoded()),
            .largest = Materialize(file.largest.encoded())};
}

struct State {
    std::array<std::vector<FileSummary>, NumLevels> files;
    std::array<std::optional<std::vector<std::byte>>, NumLevels> compact_pointers;
    std::uint64_t log_number = 0;
    std::uint64_t prev_log_number = 0;
    SequenceNumber last_sequence = 0;

    friend bool operator==(const State&, const State&) = default;
};

State StateOf(const VersionSet& set) {
    State state;
    const std::shared_ptr<const Version> version = set.current();
    for (std::uint32_t level = 0; level < NumLevels; ++level) {
        for (const Version::File& file : version->files(level)) {
            state.files[level].push_back(Summarize(*file));
        }
        const std::optional<InternalKey>& pointer = set.compact_pointers()[level];
        if (pointer.has_value()) {
            state.compact_pointers[level] = Materialize(pointer->encoded());
        }
    }
    state.log_number = set.log_number();
    state.prev_log_number = set.prev_log_number();
    state.last_sequence = set.last_sequence();
    return state;
}

// Returns a file system that returns more bytes than asked from CURRENT.
class OversizedCurrentFileSystem final : public MemoryFileSystem {
public:
    Result<std::unique_ptr<SequentialFile>> OpenSequential(
        const std::filesystem::path& path) override {
        if (path.filename() != "CURRENT") {
            return MemoryFileSystem::OpenSequential(path);
        }
        class Oversized final : public SequentialFile {
        public:
            Result<std::size_t> Read(MutableByteView output) override { return output.size() + 1; }
        };
        return std::make_unique<Oversized>();
    }
};

struct CurrentReadState {
    std::size_t chunk_size = 3;
    std::optional<std::size_t> failed_call;
    std::optional<std::size_t> oversized_call;
    std::vector<std::size_t> requests;
    unsigned destructs = 0;
    bool selected_manifest_opened = false;
    bool closed_before_selected = false;
};

class ChunkedCurrentReader final : public SequentialFile {
public:
    ChunkedCurrentReader(std::unique_ptr<SequentialFile> file, CurrentReadState& state) noexcept
        : file_(std::move(file)), state_(state) {}
    ~ChunkedCurrentReader() override { ++state_.destructs; }

    Result<std::size_t> Read(MutableByteView output) override {
        const std::size_t call = state_.requests.size();
        state_.requests.push_back(output.size());
        if (state_.failed_call == call) {
            return std::unexpected(Error::Io("current chunk failure"));
        }
        if (state_.oversized_call == call) {
            return output.size() + 1;
        }
        return file_->Read(output.first(std::min(output.size(), state_.chunk_size)));
    }

private:
    std::unique_ptr<SequentialFile> file_;
    CurrentReadState& state_;
};

class ChunkedCurrentFileSystem final : public MemoryFileSystem {
public:
    CurrentReadState current;

    Result<std::unique_ptr<SequentialFile>> OpenSequential(
        const std::filesystem::path& path) override {
        if (path.filename() != "CURRENT") {
            current.selected_manifest_opened = true;
            current.closed_before_selected = current.destructs == 1;
            return MemoryFileSystem::OpenSequential(path);
        }
        auto file = MemoryFileSystem::OpenSequential(path);
        if (!file.has_value()) {
            return std::unexpected(std::move(file).error());
        }
        return std::make_unique<ChunkedCurrentReader>(std::move(*file), current);
    }
};

class NameCountingComparator final : public Comparator {
public:
    mutable std::atomic<unsigned> name_calls{0};

    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        return BytewiseComparator().Compare(left, right);
    }
    std::string_view Name() const noexcept override {
        name_calls.fetch_add(1, std::memory_order_relaxed);
        return BytewiseComparator().Name();
    }
    void FindShortestSeparator(std::vector<std::byte>& start, ByteView limit) const override {
        BytewiseComparator().FindShortestSeparator(start, limit);
    }
    void FindShortSuccessor(std::vector<std::byte>& key) const override {
        BytewiseComparator().FindShortSuccessor(key);
    }
};

class VersionSetTest : public testing::Test {
protected:
    std::unique_ptr<VersionSet> Create(FileSystem& file_system) {
        auto set = VersionSet::Create(file_system, directory_, comparator_);
        EXPECT_TRUE(set.has_value()) << set.error().ToString();
        return set.has_value() ? std::move(*set) : nullptr;
    }
    std::unique_ptr<VersionSet> Create() { return Create(file_system_); }

    Result<std::unique_ptr<VersionSet>> TryRecover(FileSystem& file_system) {
        return VersionSet::Recover(file_system, directory_, comparator_);
    }
    std::unique_ptr<VersionSet> Recover(FileSystem& file_system) {
        auto set = TryRecover(file_system);
        EXPECT_TRUE(set.has_value()) << set.error().ToString();
        return set.has_value() ? std::move(*set) : nullptr;
    }
    std::unique_ptr<VersionSet> Recover() { return Recover(file_system_); }

    void ExpectRecoveryError(ErrorCode code) {
        const auto set = TryRecover(file_system_);
        ASSERT_FALSE(set.has_value());
        EXPECT_EQ(set.error().code(), code) << set.error().ToString();
    }

    static void ExpectInvalid(VersionSet& set, const VersionEdit& edit) {
        const Status applied = set.LogAndApply(edit);
        ASSERT_FALSE(applied.has_value());
        EXPECT_EQ(applied.error().code(), ErrorCode::InvalidArgument) << applied.error().ToString();
    }

    void WriteManifest(std::uint64_t number, const std::vector<VersionEdit>& edits) {
        std::vector<std::vector<std::byte>> records;
        for (const VersionEdit& edit : edits) {
            records.push_back(edit.Encode());
        }
        file_system_.Write(DescriptorFileName(directory_, number), Frame(records));
    }

    void PointCurrentAt(std::uint64_t number) {
        file_system_.Write(CurrentFileName(directory_),
                           Materialize(AsBytes(CurrentFileContents(number))));
    }

    // Writes MANIFEST-000001 with the edits and points CURRENT at it.
    void WriteDatabase(const std::vector<VersionEdit>& edits) {
        WriteManifest(1, edits);
        PointCurrentAt(1);
    }

    std::vector<VersionEdit> ManifestRecords(std::uint64_t number) {
        const auto contents = file_system_.Contents(DescriptorFileName(directory_, number));
        EXPECT_TRUE(contents.has_value());
        WalReader reader(
            std::make_unique<VectorSequentialFile>(contents.value_or(std::vector<std::byte>())));
        std::vector<VersionEdit> edits;
        while (true) {
            auto event = reader.ReadNext();
            EXPECT_TRUE(event.has_value());
            if (!event.has_value() || !event->has_value()) {
                return edits;
            }
            const auto* record = std::get_if<WalLogicalRecord>(&**event);
            EXPECT_NE(record, nullptr);
            if (record == nullptr) {
                return edits;
            }
            auto edit = VersionEdit::Decode(record->data);
            EXPECT_TRUE(edit.has_value());
            edits.push_back(edit.value_or(VersionEdit()));
        }
    }

    // An edit with the counters that recovery requires.
    static VersionEdit Counters(std::uint64_t next_file, std::uint64_t log_number = 0,
                                SequenceNumber last_sequence = 0) {
        VersionEdit edit;
        edit.SetLogNumber(log_number);
        EXPECT_TRUE(edit.SetNextFileNumber(next_file).has_value());
        EXPECT_TRUE(edit.SetLastSequence(last_sequence).has_value());
        return edit;
    }

    // Creates a database with table 2 in level 1 and a compact pointer for level 1.
    void Populate(FileSystem& file_system) {
        auto set = Create(file_system);
        ASSERT_NE(set, nullptr);
        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(1, File(set->NewFileNumber(), "a", "c")).has_value());
        ASSERT_TRUE(edit.AddCompactPointer(1, Key("b", 5)).has_value());
        ASSERT_TRUE(set->LogAndApply(edit).has_value());
    }

    // An edit that the recovered populated database accepts.
    static VersionEdit Growth(VersionSet& set) {
        VersionEdit edit;
        EXPECT_TRUE(edit.AddFile(0, File(set.NewFileNumber(), "d", "f")).has_value());
        EXPECT_TRUE(edit.AddCompactPointer(2, Key("e", 6)).has_value());
        set.SetLastSequence(set.last_sequence() + 10);
        return edit;
    }

    MemoryFileSystem file_system_;
    const std::filesystem::path directory_ = std::filesystem::path("db");
    InternalKeyComparator comparator_{BytewiseComparator()};
};

TEST_F(VersionSetTest, CreatesANewDatabase) {
    const auto set = Create();
    ASSERT_NE(set, nullptr);

    EXPECT_EQ(file_system_.operations(),
              Concat({{"open_writable MANIFEST-000001"},
                      RecordWrite("MANIFEST-000001"),
                      RecordWrite("MANIFEST-000001"),
                      {"sync MANIFEST-000001", "sync_directory db", "open_writable 000001.dbtmp",
                       "append 000001.dbtmp", "sync 000001.dbtmp", "close 000001.dbtmp",
                       "rename 000001.dbtmp CURRENT", "sync_directory db"}}));
    EXPECT_EQ(Text(file_system_.Contents(directory_ / "CURRENT")), "MANIFEST-000001\n");
    EXPECT_FALSE(file_system_.Contents(directory_ / "000001.dbtmp").has_value());

    EXPECT_EQ(set->manifest_file_number(), 1U);
    EXPECT_EQ(StateOf(*set), State());
    EXPECT_TRUE(set->LiveFiles().empty());
    EXPECT_EQ(set->NewFileNumber(), 2U);

    const std::vector<VersionEdit> records = ManifestRecords(1);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].comparator_name(), "leveldb.BytewiseComparator");
    EXPECT_EQ(records[1].log_number(), 0U);
    EXPECT_EQ(records[1].prev_log_number(), 0U);
    EXPECT_EQ(records[1].next_file_number(), 2U);
    EXPECT_EQ(records[1].last_sequence(), 0U);
}

TEST_F(VersionSetTest, ReportsFailuresWhileCreating) {
    file_system_.FailOperation(0, Error::Io("injected failure"));

    const auto set = VersionSet::Create(file_system_, directory_, comparator_);

    ASSERT_FALSE(set.has_value());
    EXPECT_EQ(set.error().message(), "injected failure");
    EXPECT_FALSE(file_system_.Contents(directory_ / "CURRENT").has_value());
}

TEST_F(VersionSetTest, RecordsEditsAndRecoversThem) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    const std::uint64_t log = set->NewFileNumber();
    const std::uint64_t table = set->NewFileNumber();
    VersionEdit edit;
    edit.SetLogNumber(log);
    edit.SetPrevLogNumber(1);
    ASSERT_TRUE(edit.AddFile(0, File(table, "a", "m")).has_value());
    ASSERT_TRUE(edit.AddCompactPointer(3, Key("k", 7)).has_value());
    set->SetLastSequence(42);
    const std::size_t start = file_system_.operations().size();

    ASSERT_TRUE(set->LogAndApply(edit).has_value());

    EXPECT_EQ(std::vector<std::string>(
                  file_system_.operations().begin() + static_cast<std::ptrdiff_t>(start),
                  file_system_.operations().end()),
              Concat({RecordWrite("MANIFEST-000001"), {"sync MANIFEST-000001"}}));
    State expected;
    expected.files[0].push_back(Summarize(File(table, "a", "m")));
    expected.compact_pointers[3] = Materialize(Key("k", 7).encoded());
    expected.log_number = log;
    expected.prev_log_number = 1;
    expected.last_sequence = 42;
    EXPECT_EQ(StateOf(*set), expected);
    EXPECT_EQ(set->LiveFiles(), (std::set<std::uint64_t>{table}));

    set.reset();
    const auto recovered = Recover();
    ASSERT_NE(recovered, nullptr);
    EXPECT_EQ(StateOf(*recovered), expected);
    EXPECT_EQ(recovered->manifest_file_number(), 4U);
    EXPECT_EQ(recovered->NewFileNumber(), 5U);
}

TEST_F(VersionSetTest, RuntimeApplyUnlocksIoAndPreservesConcurrentCounters) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    VersionEdit edit;
    ASSERT_TRUE(edit.AddFile(0, File(set->NewFileNumber(), "a", "b")).has_value());
    set->SetLastSequence(7);
    OperationGate synced("sync MANIFEST-000001");
    file_system_.SetOperationHook(std::ref(synced));
    std::mutex mutex;
    std::optional<Status> applied;
    bool returned_locked = false;

    std::thread manifest([&] {
        std::unique_lock lock(mutex);
        applied = set->LogAndApply(edit, lock);
        returned_locked = lock.owns_lock();
    });
    synced.WaitUntilReached();
    {
        const std::unique_lock lock(mutex);
        EXPECT_EQ(set->NewFileNumber(), 3U);
        set->SetLastSequence(8);
    }
    synced.Open();
    manifest.join();
    file_system_.SetOperationHook({});

    ASSERT_TRUE(applied.has_value());
    EXPECT_TRUE(applied->has_value());
    EXPECT_TRUE(returned_locked);
    EXPECT_EQ(set->last_sequence(), 8U);
    EXPECT_EQ(set->NewFileNumber(), 4U);
    ASSERT_EQ(set->current()->files(0).size(), 1U);
    EXPECT_EQ(set->current()->files(0).front()->number, 2U);
    const std::vector<VersionEdit> records = ManifestRecords(1);
    ASSERT_FALSE(records.empty());
    EXPECT_EQ(records.back().next_file_number(), 3U);
    EXPECT_EQ(records.back().last_sequence(), 7U);
}

TEST_F(VersionSetTest, RuntimeApplyReacquiresTheLockAfterFailureAndException) {
    {
        auto set = Create();
        ASSERT_NE(set, nullptr);
        file_system_.SetOperationHook([](std::string_view operation) -> Status {
            if (operation == "sync MANIFEST-000001") {
                return std::unexpected(Error::Io("injected failure"));
            }
            return {};
        });
        std::mutex mutex;
        std::unique_lock lock(mutex);

        const Status failed = set->LogAndApply(VersionEdit(), lock);

        EXPECT_TRUE(lock.owns_lock());
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().message(), "injected failure");
        file_system_.SetOperationHook({});
        const Status rejected = set->LogAndApply(VersionEdit(), lock);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().message(), "injected failure");
    }

    {
        auto set = Create();
        ASSERT_NE(set, nullptr);
        VersionEdit invalid;
        invalid.SetComparatorName("other");
        std::mutex mutex;
        std::unique_lock lock(mutex);

        const Status rejected = set->LogAndApply(std::move(invalid), lock);

        EXPECT_TRUE(lock.owns_lock());
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().code(), ErrorCode::InvalidArgument);
    }

    MemoryFileSystem throwing_file_system;
    auto throwing_set = Create(throwing_file_system);
    ASSERT_NE(throwing_set, nullptr);
    throwing_file_system.SetOperationHook([](std::string_view operation) -> Status {
        if (operation.starts_with("append MANIFEST-")) {
            throw std::runtime_error("thrown");
        }
        return {};
    });
    std::mutex mutex;
    std::unique_lock lock(mutex);

    EXPECT_THROW(static_cast<void>(throwing_set->LogAndApply(VersionEdit(), lock)),
                 std::runtime_error);
    EXPECT_TRUE(lock.owns_lock());
    throwing_file_system.SetOperationHook({});
}

TEST_F(VersionSetTest, RuntimeApplyUnlocksRequiredCurrentInstallation) {
    Populate(file_system_);
    auto set = Recover();
    ASSERT_NE(set, nullptr);
    OperationGate current("sync 000003.dbtmp");
    file_system_.SetOperationHook(std::ref(current));
    std::mutex mutex;
    std::optional<Status> applied;
    bool returned_locked = false;
    std::thread manifest([&] {
        std::unique_lock lock(mutex);
        applied = set->LogAndApply(VersionEdit(), lock);
        returned_locked = lock.owns_lock();
    });
    current.WaitUntilReached();

    const bool acquired = mutex.try_lock();
    if (acquired) {
        mutex.unlock();
    }
    current.Open();
    manifest.join();
    file_system_.SetOperationHook({});

    EXPECT_TRUE(acquired);
    ASSERT_TRUE(applied.has_value());
    EXPECT_TRUE(applied->has_value());
    EXPECT_TRUE(returned_locked);
    EXPECT_EQ(Text(file_system_.Contents(directory_ / "CURRENT")), "MANIFEST-000003\n");
}

TEST_F(VersionSetTest, PreparedCurrentPublicationKeepsLatePinsAndCapturedEditState) {
    for (const bool fail_current_sync : {false, true}) {
        SCOPED_TRACE(fail_current_sync);
        VersionEdit original = Counters(3);
        ASSERT_TRUE(original.AddFile(1, File(2, "a", "b")).has_value());
        ASSERT_TRUE(original.AddCompactPointer(2, Key("a", 5)).has_value());
        WriteDatabase({original});
        auto set = Recover();
        ASSERT_NE(set, nullptr);
        EXPECT_EQ(set->NewFileNumber(), 4U);
        set->SetLastSequence(7);
        const State before = StateOf(*set);
        const std::weak_ptr<const Version> previous = set->current();
        VersionEdit requested;
        requested.SetLogNumber(4);
        requested.SetPrevLogNumber(2);
        ASSERT_TRUE(requested.RemoveFile(1, 2).has_value());
        ASSERT_TRUE(requested.AddFile(1, File(4, "d", "e")).has_value());
        ASSERT_TRUE(requested.AddCompactPointer(2, Key("c", 6)).has_value());
        ASSERT_TRUE(requested.AddCompactPointer(2, Key("d", 7)).has_value());
        OperationGate current("sync 000003.dbtmp");
        file_system_.SetOperationHook([&](std::string_view operation) -> Status {
            const Status gated = current(operation);
            if (operation == "sync 000003.dbtmp" && fail_current_sync) {
                return std::unexpected(Error::Io("CURRENT publication sync failed"));
            }
            return gated;
        });
        std::mutex mutex;
        std::optional<Status> applied;
        std::optional<VersionSet::ReadPin> pinned;
        bool returned_locked = false;
        std::thread manifest([&] {
            std::unique_lock lock(mutex);
            applied = set->LogAndApply(requested, lock);
            returned_locked = lock.owns_lock();
        });
        current.WaitUntilReached();
        {
            const std::unique_lock lock(mutex);
            EXPECT_EQ(StateOf(*set), before);
            EXPECT_EQ(set->LiveFiles(), (std::set<std::uint64_t>{2}));
            pinned.emplace(set->PinCurrent());
            EXPECT_EQ(set->NewFileNumber(), 5U);
            set->SetLastSequence(8);
        }
        current.Open();
        manifest.join();
        file_system_.SetOperationHook({});

        {
            const std::unique_lock lock(mutex);
            EXPECT_FALSE(previous.expired());
            EXPECT_EQ(pinned->value().files(1).size(), 1U);
            if (!pinned->value().files(1).empty()) {
                EXPECT_EQ(pinned->value().files(1).front()->number, 2U);
            }
            EXPECT_EQ(set->LiveFiles(), fail_current_sync ? (std::set<std::uint64_t>{2})
                                                          : (std::set<std::uint64_t>{2, 4}));
            pinned.reset();
            EXPECT_EQ(previous.expired(), !fail_current_sync);
            EXPECT_EQ(set->LiveFiles(), fail_current_sync ? (std::set<std::uint64_t>{2})
                                                          : (std::set<std::uint64_t>{4}));
        }
        ASSERT_TRUE(applied.has_value());
        EXPECT_TRUE(returned_locked);
        EXPECT_EQ(applied->has_value(), !fail_current_sync);
        State expected = before;
        expected.last_sequence = 8;
        if (fail_current_sync) {
            ASSERT_FALSE(applied->has_value());
            EXPECT_EQ(applied->error().code(), ErrorCode::Io);
            EXPECT_EQ(applied->error().message(), "CURRENT publication sync failed");
            const std::size_t operations_before_retry = file_system_.operations().size();
            const Status rejected = set->LogAndApply(VersionEdit());
            ASSERT_FALSE(rejected.has_value());
            EXPECT_EQ(rejected.error().code(), applied->error().code());
            EXPECT_EQ(rejected.error().message(), applied->error().message());
            EXPECT_EQ(file_system_.operations().size(), operations_before_retry);
        } else {
            expected.files[1] = {Summarize(File(4, "d", "e"))};
            expected.compact_pointers[2] = Materialize(Key("d", 7).encoded());
            expected.log_number = 4;
            expected.prev_log_number = 2;
        }
        EXPECT_EQ(StateOf(*set), expected);
        EXPECT_EQ(set->NewFileNumber(), 6U);
        EXPECT_EQ(Text(file_system_.Contents(directory_ / "CURRENT")),
                  fail_current_sync ? "MANIFEST-000001\n" : "MANIFEST-000003\n");
        const std::vector<VersionEdit> records = ManifestRecords(3);
        ASSERT_EQ(records.size(), 2U);
        VersionEdit snapshot;
        snapshot.SetComparatorName("leveldb.BytewiseComparator");
        ASSERT_TRUE(snapshot.AddCompactPointer(2, Key("a", 5)).has_value());
        ASSERT_TRUE(snapshot.AddFile(1, File(2, "a", "b")).has_value());
        EXPECT_EQ(records[0].Encode(), snapshot.Encode());
        VersionEdit captured = requested;
        ASSERT_TRUE(captured.SetNextFileNumber(5).has_value());
        ASSERT_TRUE(captured.SetLastSequence(7).has_value());
        EXPECT_EQ(records[1].Encode(), captured.Encode());
    }
}

TEST_F(VersionSetTest, AppendExceptionPreservesPreparedStateButRejectsLaterEdits) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    VersionEdit edit;
    ASSERT_TRUE(edit.AddFile(0, File(set->NewFileNumber(), "a", "b")).has_value());
    ASSERT_TRUE(edit.AddCompactPointer(2, Key("c", 7)).has_value());
    edit.SetLogNumber(2);
    edit.SetPrevLogNumber(1);
    const State before = StateOf(*set);
    const auto manifest_before = file_system_.Contents(directory_ / "MANIFEST-000001");
    const std::size_t operations_before = file_system_.operations().size();
    file_system_.SetOperationHook([](std::string_view operation) -> Status {
        if (operation.starts_with("append MANIFEST-")) {
            throw std::runtime_error("pre-append");
        }
        return {};
    });
    std::mutex mutex;
    std::unique_lock lock(mutex);

    EXPECT_THROW(static_cast<void>(set->LogAndApply(edit, lock)), std::runtime_error);

    EXPECT_TRUE(lock.owns_lock());
    EXPECT_EQ(StateOf(*set), before);
    EXPECT_EQ(file_system_.Contents(directory_ / "MANIFEST-000001"), manifest_before);
    EXPECT_EQ(file_system_.operations().size(), operations_before);
    file_system_.SetOperationHook({});
    const auto rejected = set->LogAndApply(edit, lock);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ErrorCode::Aborted);
    EXPECT_TRUE(lock.owns_lock());
    EXPECT_EQ(file_system_.operations().size(), operations_before);
    EXPECT_EQ(StateOf(*set), before);
}

TEST_F(VersionSetTest, RuntimeApplyStagesTheNewManifestSnapshotBeforeUnlocking) {
    Populate(file_system_);
    auto set = Recover();
    ASSERT_NE(set, nullptr);
    OperationGate opened("open_writable MANIFEST-000003");
    OperationGate appended("append MANIFEST-000003");
    file_system_.SetOperationHook([&](std::string_view operation) {
        static_cast<void>(opened(operation));
        return appended(operation);
    });
    std::mutex mutex;
    std::optional<Status> applied;
    std::thread manifest([&] {
        std::unique_lock lock(mutex);
        applied = set->LogAndApply(VersionEdit(), lock);
    });
    opened.WaitUntilReached();

    Version::File file;
    {
        const std::unique_lock lock(mutex);
        file = set->current()->files(1).front();
    }
    const std::int64_t allowed_seeks = file->allowed_seeks;
    std::atomic<bool> mutating = false;
    std::atomic<bool> stop = false;
    std::thread foreground([&] {
        const std::unique_lock lock(mutex);
        mutating.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire)) {
            file->allowed_seeks = allowed_seeks;
            file->allowed_seeks = allowed_seeks - 1;
        }
        file->allowed_seeks = allowed_seeks - 1;
    });
    while (!mutating.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    opened.Open();
    appended.WaitUntilReached();
    stop.store(true, std::memory_order_release);
    foreground.join();
    appended.Open();
    manifest.join();
    file_system_.SetOperationHook({});

    ASSERT_TRUE(applied.has_value());
    EXPECT_TRUE(applied->has_value());
    ASSERT_EQ(set->current()->files(1).size(), 1U);
    EXPECT_EQ(set->current()->files(1).front()->allowed_seeks, allowed_seeks - 1);
}

TEST_F(VersionSetTest, WritesANewManifestAfterRecovery) {
    Populate(file_system_);
    const auto first_manifest = file_system_.Contents(directory_ / "MANIFEST-000001");
    auto set = Recover();
    ASSERT_NE(set, nullptr);
    const State recovered = StateOf(*set);
    ASSERT_EQ(set->manifest_file_number(), 3U);
    const std::size_t start = file_system_.operations().size();

    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());

    EXPECT_EQ(std::vector<std::string>(
                  file_system_.operations().begin() + static_cast<std::ptrdiff_t>(start),
                  file_system_.operations().end()),
              Concat({{"open_writable MANIFEST-000003"},
                      RecordWrite("MANIFEST-000003"),
                      RecordWrite("MANIFEST-000003"),
                      {"sync MANIFEST-000003", "sync_directory db", "open_writable 000003.dbtmp",
                       "append 000003.dbtmp", "sync 000003.dbtmp", "close 000003.dbtmp",
                       "rename 000003.dbtmp CURRENT", "sync_directory db"}}));
    EXPECT_EQ(Text(file_system_.Contents(directory_ / "CURRENT")), "MANIFEST-000003\n");
    EXPECT_EQ(file_system_.Contents(directory_ / "MANIFEST-000001"), first_manifest);
    EXPECT_EQ(StateOf(*set), recovered);

    // The snapshot records the comparator, the compact pointers, and the files.
    const std::vector<VersionEdit> records = ManifestRecords(3);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].comparator_name(), "leveldb.BytewiseComparator");
    ASSERT_EQ(records[0].compact_pointers().size(), 1U);
    EXPECT_EQ(records[0].compact_pointers()[0].level, 1U);
    ASSERT_EQ(records[0].new_files().size(), 1U);
    EXPECT_EQ(records[0].new_files()[0].level, 1U);
    EXPECT_EQ(Summarize(records[0].new_files()[0].file), Summarize(File(2, "a", "c")));
    EXPECT_FALSE(records[0].next_file_number().has_value());
    EXPECT_EQ(records[1].next_file_number(), 4U);

    const std::size_t later = file_system_.operations().size();
    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());
    EXPECT_EQ(file_system_.operations().size(), later + 4);
    set.reset();
    const auto reopened = Recover();
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(StateOf(*reopened), recovered);
    EXPECT_EQ(reopened->manifest_file_number(), 4U);
}

TEST_F(VersionSetTest, NewManifestSnapshotPreservesExplicitPerLevelBytesAndOrder) {
    VersionEdit recovered = Counters(20, 1, 42);
    recovered.SetComparatorName("leveldb.BytewiseComparator");
    ASSERT_TRUE(recovered.AddFile(6, File(8, "y", "z")).has_value());
    ASSERT_TRUE(recovered.AddFile(0, File(4, "m", "q")).has_value());
    ASSERT_TRUE(recovered.AddFile(3, File(7, "e", "f")).has_value());
    ASSERT_TRUE(recovered.AddFile(0, File(2, "a", "c")).has_value());
    ASSERT_TRUE(recovered.AddFile(3, File(6, "b", "c")).has_value());
    ASSERT_TRUE(recovered.AddCompactPointer(6, Key("zz", 10)).has_value());
    ASSERT_TRUE(recovered.AddCompactPointer(1, Key("pointer-only", 8)).has_value());
    ASSERT_TRUE(recovered.AddCompactPointer(3, Key("old", 1)).has_value());
    ASSERT_TRUE(recovered.AddCompactPointer(3, Key("new", 4)).has_value());
    WriteDatabase({recovered});
    auto set = Recover();
    ASSERT_NE(set, nullptr);
    const State before = StateOf(*set);

    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());

    EXPECT_EQ(StateOf(*set), before);
    VersionEdit expected;
    expected.SetComparatorName("leveldb.BytewiseComparator");
    ASSERT_TRUE(expected.AddCompactPointer(1, Key("pointer-only", 8)).has_value());
    ASSERT_TRUE(expected.AddCompactPointer(3, Key("new", 4)).has_value());
    ASSERT_TRUE(expected.AddCompactPointer(6, Key("zz", 10)).has_value());
    ASSERT_TRUE(expected.AddFile(0, File(2, "a", "c")).has_value());
    ASSERT_TRUE(expected.AddFile(0, File(4, "m", "q")).has_value());
    ASSERT_TRUE(expected.AddFile(3, File(6, "b", "c")).has_value());
    ASSERT_TRUE(expected.AddFile(3, File(7, "e", "f")).has_value());
    ASSERT_TRUE(expected.AddFile(6, File(8, "y", "z")).has_value());
    const auto contents = file_system_.Contents(directory_ / "MANIFEST-000020");
    ASSERT_TRUE(contents.has_value());
    WalReader reader(std::make_unique<VectorSequentialFile>(*contents));
    const WalReadResult snapshot = reader.ReadNext();
    ASSERT_TRUE(snapshot.has_value());
    ASSERT_TRUE(snapshot->has_value());
    const auto* record = std::get_if<WalLogicalRecord>(&**snapshot);
    ASSERT_NE(record, nullptr);
    EXPECT_EQ(Materialize(record->data), expected.Encode());
    const auto decoded = VersionEdit::Decode(record->data);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->comparator_name(), "leveldb.BytewiseComparator");
    ASSERT_EQ(decoded->compact_pointers().size(), expected.compact_pointers().size());
    for (std::size_t index = 0; index < expected.compact_pointers().size(); ++index) {
        EXPECT_EQ(decoded->compact_pointers()[index].level,
                  expected.compact_pointers()[index].level);
        EXPECT_EQ(Materialize(decoded->compact_pointers()[index].key.encoded()),
                  Materialize(expected.compact_pointers()[index].key.encoded()));
    }
    ASSERT_EQ(decoded->new_files().size(), expected.new_files().size());
    for (std::size_t index = 0; index < expected.new_files().size(); ++index) {
        EXPECT_EQ(decoded->new_files()[index].level, expected.new_files()[index].level);
        EXPECT_EQ(Summarize(decoded->new_files()[index].file),
                  Summarize(expected.new_files()[index].file));
    }
    VersionEdit runtime = Counters(21, 1, 42);
    runtime.SetPrevLogNumber(0);
    const WalReadResult applied = reader.ReadNext();
    ASSERT_TRUE(applied.has_value());
    ASSERT_TRUE(applied->has_value());
    const auto* applied_record = std::get_if<WalLogicalRecord>(&**applied);
    ASSERT_NE(applied_record, nullptr);
    EXPECT_EQ(Materialize(applied_record->data), runtime.Encode());
    const WalReadResult end = reader.ReadNext();
    ASSERT_TRUE(end.has_value());
    EXPECT_FALSE(end->has_value());
}

TEST_F(VersionSetTest, KeepsOrFillsLogNumbers) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    const std::uint64_t log = set->NewFileNumber();
    VersionEdit first;
    first.SetLogNumber(log);
    first.SetPrevLogNumber(log - 1);
    ASSERT_TRUE(set->LogAndApply(first).has_value());

    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());

    EXPECT_EQ(set->log_number(), log);
    EXPECT_EQ(set->prev_log_number(), log - 1);
    const std::vector<VersionEdit> records = ManifestRecords(1);
    ASSERT_EQ(records.size(), 4U);
    EXPECT_EQ(records[3].log_number(), log);
    EXPECT_EQ(records[3].prev_log_number(), log - 1);
}

TEST_F(VersionSetTest, RejectsInvalidEditsWithoutWriting) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    const std::uint64_t log = set->NewFileNumber();
    const std::uint64_t table = set->NewFileNumber();
    VersionEdit setup = Counters(1, log);
    ASSERT_TRUE(setup.AddFile(1, File(table, "a", "c")).has_value());
    ASSERT_TRUE(set->LogAndApply(setup).has_value());
    const State before = StateOf(*set);
    const std::size_t operations = file_system_.operations().size();
    const std::uint64_t next = set->NewFileNumber() + 1;

    VersionEdit other_comparator;
    other_comparator.SetComparatorName("other");
    ExpectInvalid(*set, other_comparator);
    VersionEdit older_log;
    older_log.SetLogNumber(log - 1);
    ExpectInvalid(*set, older_log);
    VersionEdit unallocated_log;
    unallocated_log.SetLogNumber(next);
    ExpectInvalid(*set, unallocated_log);
    VersionEdit unallocated_prev_log;
    unallocated_prev_log.SetPrevLogNumber(next);
    ExpectInvalid(*set, unallocated_prev_log);
    ExpectInvalid(*set, [&] {
        VersionEdit edit;
        EXPECT_TRUE(edit.AddFile(0, File(next, "x", "y")).has_value());
        return edit;
    }());
    ExpectInvalid(*set, [&] {
        VersionEdit edit;
        EXPECT_TRUE(edit.RemoveFile(0, table).has_value());
        return edit;
    }());
    ExpectInvalid(*set, [&] {
        VersionEdit edit;
        EXPECT_TRUE(edit.AddFile(1, File(next - 1, "b", "d")).has_value());
        return edit;
    }());

    EXPECT_EQ(file_system_.operations().size(), operations);
    EXPECT_EQ(StateOf(*set), before);
    VersionEdit same_comparator;
    same_comparator.SetComparatorName("leveldb.BytewiseComparator");
    EXPECT_TRUE(set->LogAndApply(same_comparator).has_value());
}

TEST_F(VersionSetTest, MovesRecoveredFilesBetweenLevels) {
    Populate(file_system_);
    auto set = Recover();
    ASSERT_NE(set, nullptr);
    VersionEdit move;
    ASSERT_TRUE(move.RemoveFile(1, 2).has_value());
    ASSERT_TRUE(move.AddFile(2, File(2, "a", "c")).has_value());

    ASSERT_TRUE(set->LogAndApply(move).has_value());

    EXPECT_TRUE(set->current()->files(1).empty());
    ASSERT_EQ(set->current()->files(2).size(), 1U);
    EXPECT_EQ(set->current()->files(2)[0]->number, 2U);
}

TEST_F(VersionSetTest, StopsEditsAfterAFailedManifestCreation) {
    MemoryFileSystem reference;
    Populate(reference);
    auto reference_set = Recover(reference);
    ASSERT_NE(reference_set, nullptr);
    const State before = StateOf(*reference_set);
    const std::size_t start = reference.operations().size();
    ASSERT_TRUE(reference_set->LogAndApply(Growth(*reference_set)).has_value());
    const State after = StateOf(*reference_set);
    const std::vector<std::string> written(
        reference.operations().begin() + static_cast<std::ptrdiff_t>(start),
        reference.operations().end());
    const auto rename = std::ranges::find(written, "rename 000003.dbtmp CURRENT");
    ASSERT_NE(rename, written.end());
    const auto rename_index = static_cast<std::size_t>(rename - written.begin());

    for (std::size_t failing = 0; failing < written.size(); ++failing) {
        SCOPED_TRACE(written[failing]);
        MemoryFileSystem file_system;
        Populate(file_system);
        auto set = Recover(file_system);
        ASSERT_NE(set, nullptr);
        const VersionEdit edit = Growth(*set);
        file_system.FailOperation(file_system.operations().size() + failing,
                                  Error::Io("injected failure"));

        const Status failed = set->LogAndApply(edit);

        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().message(), "injected failure");
        State unchanged = before;
        unchanged.last_sequence = after.last_sequence;
        EXPECT_EQ(StateOf(*set), unchanged);
        const std::size_t operations = file_system.operations().size();
        const Status rejected = set->LogAndApply(VersionEdit());
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().message(), "injected failure");
        EXPECT_EQ(file_system.operations().size(), operations);
        for (const std::string& operation : file_system.operations()) {
            EXPECT_FALSE(operation.starts_with("remove")) << operation;
        }

        set.reset();
        const auto reopened = Recover(file_system);
        ASSERT_NE(reopened, nullptr);
        State expected = failing > rename_index ? after : before;
        EXPECT_EQ(StateOf(*reopened), expected);
    }
}

TEST_F(VersionSetTest, StopsEditsAfterAFailedAppend) {
    for (std::size_t failing = 0; failing < 4; ++failing) {
        SCOPED_TRACE(failing);
        MemoryFileSystem file_system;
        auto set = Create(file_system);
        ASSERT_NE(set, nullptr);
        const State before = StateOf(*set);
        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(0, File(set->NewFileNumber(), "a", "b")).has_value());
        file_system.FailOperation(file_system.operations().size() + failing,
                                  Error::Io("injected failure"));

        ASSERT_FALSE(set->LogAndApply(edit).has_value());
        EXPECT_EQ(StateOf(*set), before);
        EXPECT_FALSE(set->LogAndApply(VersionEdit()).has_value());

        set.reset();
        const auto reopened = Recover(file_system);
        ASSERT_NE(reopened, nullptr);
        // A failed header or payload append leaves no complete record.
        EXPECT_EQ(reopened->current()->files(0).size(), failing < 2 ? 0U : 1U);
    }
}

TEST_F(VersionSetTest, ReportsMissingDatabases) { ExpectRecoveryError(ErrorCode::NotFound); }

TEST_F(VersionSetTest, RejectsInvalidCurrentFiles) {
    file_system_.Write(CurrentFileName(directory_), Materialize(AsBytes("MANIFEST-1\n")));
    ExpectRecoveryError(ErrorCode::Corruption);
    PointCurrentAt(9);
    ExpectRecoveryError(ErrorCode::Corruption);
}

TEST_F(VersionSetTest, ReturnsFileErrorsWhileRecovering) {
    Populate(file_system_);
    const std::size_t start = file_system_.operations().size();
    ASSERT_NE(Recover(), nullptr);
    const std::size_t count = file_system_.operations().size() - start;

    for (std::size_t failing = 0; failing < count; ++failing) {
        SCOPED_TRACE(failing);
        file_system_.FailOperation(file_system_.operations().size() + failing,
                                   Error::Io("injected failure"));
        const auto set = TryRecover(file_system_);
        ASSERT_FALSE(set.has_value());
        EXPECT_EQ(set.error().message(), "injected failure");
    }

    OversizedCurrentFileSystem oversized;
    const auto set = TryRecover(oversized);
    ASSERT_FALSE(set.has_value());
    EXPECT_EQ(set.error().code(), ErrorCode::Io);
}

TEST_F(VersionSetTest, CurrentShortChunksReachEofBeforeSelectionOrParsing) {
    for (bool malformed : {false, true}) {
        SCOPED_TRACE(malformed);
        ChunkedCurrentFileSystem file_system;
        Populate(file_system);
        const std::string contents =
            malformed ? std::string(70, 'x') + "\n" : CurrentFileContents(1);
        file_system.Write(CurrentFileName(directory_), Materialize(AsBytes(contents)));
        const auto recovered = TryRecover(file_system);
        const std::size_t calls = (contents.size() + file_system.current.chunk_size - 1) /
                                      file_system.current.chunk_size +
                                  1;
        EXPECT_EQ(file_system.current.requests, std::vector<std::size_t>(calls, 64));
        EXPECT_EQ(file_system.current.destructs, 1U);
        if (malformed) {
            ASSERT_FALSE(recovered.has_value());
            EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
            EXPECT_FALSE(file_system.current.selected_manifest_opened);
        } else {
            ASSERT_TRUE(recovered.has_value());
            EXPECT_TRUE(file_system.current.selected_manifest_opened);
            EXPECT_TRUE(file_system.current.closed_before_selected);
            ASSERT_EQ((*recovered)->current()->files(1).size(), 1U);
            EXPECT_EQ((*recovered)->current()->files(1).front()->number, 2U);
        }
    }
}

TEST_F(VersionSetTest, CurrentPartialReadErrorsPrecedeParsingAndCloseItsOwner) {
    for (bool oversized : {false, true}) {
        SCOPED_TRACE(oversized);
        ChunkedCurrentFileSystem file_system;
        Populate(file_system);
        file_system.Write(CurrentFileName(directory_), Materialize(AsBytes("malformed CURRENT")));
        if (oversized) {
            file_system.current.oversized_call = 2;
        } else {
            file_system.current.failed_call = 2;
        }
        const auto recovered = TryRecover(file_system);
        ASSERT_FALSE(recovered.has_value());
        EXPECT_EQ(recovered.error().code(), ErrorCode::Io);
        EXPECT_EQ(recovered.error().message(),
                  oversized ? "CURRENT returned an oversized read" : "current chunk failure");
        EXPECT_EQ(file_system.current.requests, (std::vector<std::size_t>{64, 64, 64}));
        EXPECT_EQ(file_system.current.destructs, 1U);
        EXPECT_FALSE(file_system.current.selected_manifest_opened);
    }
}

TEST_F(VersionSetTest, TemporaryCurrentStagesPreserveBytesNameAndFailurePrefix) {
    MemoryFileSystem reference;
    Populate(reference);
    auto reference_set = Recover(reference);
    ASSERT_NE(reference_set, nullptr);
    const std::size_t start = reference.operations().size();
    ASSERT_TRUE(reference_set->LogAndApply(Growth(*reference_set)).has_value());
    const State after = StateOf(*reference_set);
    const std::vector<std::string> written(
        reference.operations().begin() + static_cast<std::ptrdiff_t>(start),
        reference.operations().end());
    const auto temporary_open = std::ranges::find(written, "open_writable 000003.dbtmp");
    ASSERT_NE(temporary_open, written.end());
    const auto temporary_index = static_cast<std::size_t>(temporary_open - written.begin());
    const std::vector<std::string> stages{"open_writable 000003.dbtmp",  "append 000003.dbtmp",
                                          "sync 000003.dbtmp",           "close 000003.dbtmp",
                                          "rename 000003.dbtmp CURRENT", "sync_directory db"};
    EXPECT_EQ(std::vector<std::string>(temporary_open, written.end()), stages);

    for (std::size_t failing = 0; failing <= stages.size(); ++failing) {
        SCOPED_TRACE(failing);
        MemoryFileSystem file_system;
        Populate(file_system);
        auto set = Recover(file_system);
        ASSERT_NE(set, nullptr);
        const auto edit = Growth(*set);
        const State before = StateOf(*set);
        const auto old_current = set->current();
        const std::size_t first = file_system.operations().size();
        if (failing != stages.size()) {
            file_system.FailOperation(first + temporary_index + failing,
                                      Error::Io("temporary stage failure"));
        }
        const Status applied = set->LogAndApply(edit);
        if (failing == stages.size()) {
            ASSERT_TRUE(applied.has_value());
            EXPECT_EQ(StateOf(*set), after);
        } else {
            ASSERT_FALSE(applied.has_value());
            EXPECT_EQ(applied.error().message(), "temporary stage failure");
            EXPECT_EQ(StateOf(*set), before);
            EXPECT_EQ(set->current(), old_current);
            const std::size_t operations = file_system.operations().size();
            const Status retry = set->LogAndApply(VersionEdit());
            ASSERT_FALSE(retry.has_value());
            EXPECT_EQ(retry.error().message(), "temporary stage failure");
            EXPECT_EQ(file_system.operations().size(), operations);
        }
        std::vector<std::string> observed;
        bool started = false;
        for (std::size_t index = first; index != file_system.operations().size(); ++index) {
            const auto& operation = file_system.operations()[index];
            EXPECT_FALSE(operation.starts_with("remove"));
            started = started || operation == stages.front();
            if (started && (operation.find(".dbtmp") != std::string::npos ||
                            operation == "sync_directory db")) {
                observed.push_back(operation);
            }
        }
        const std::size_t count = std::min(failing + 1, stages.size());
        EXPECT_EQ(observed,
                  std::vector<std::string>(stages.begin(),
                                           stages.begin() + static_cast<std::ptrdiff_t>(count)));
        EXPECT_EQ(Text(file_system.Contents(CurrentFileName(directory_))),
                  CurrentFileContents(failing >= 5 ? 3 : 1));
        const auto temporary = file_system.Contents(TempFileName(directory_, 3));
        if (failing == 0 || failing >= 5) {
            EXPECT_FALSE(temporary.has_value());
        } else {
            EXPECT_EQ(Text(temporary), failing == 1 ? "" : CurrentFileContents(3));
        }
    }
}

TEST_F(VersionSetTest, RuntimeProofPriorityIsLazyOrderedAndDoesNotLatch) {
    for (unsigned scenario = 0; scenario != 6; ++scenario) {
        SCOPED_TRACE(scenario);
        MemoryFileSystem file_system;
        NameCountingComparator names;
        InternalKeyComparator comparator(names);
        auto created = VersionSet::Create(file_system, directory_, comparator);
        ASSERT_TRUE(created.has_value());
        auto set = std::move(*created);
        const std::uint64_t log = set->NewFileNumber();
        VersionEdit setup;
        setup.SetLogNumber(log);
        setup.SetPrevLogNumber(log);
        ASSERT_TRUE(set->LogAndApply(setup).has_value());
        const std::uint64_t next = set->NewFileNumber() + 1;
        if (scenario == 0) {
            ASSERT_TRUE(set->MarkFileNumberUsed(FileNumberLimit - 1).has_value());
            EXPECT_EQ(set->NewFileNumber(), FileNumberLimit);
        }
        const State before = StateOf(*set);
        const auto old_current = set->current();
        const std::size_t operations = file_system.operations().size();
        names.name_calls.store(0, std::memory_order_relaxed);
        VersionEdit edit;
        if (scenario <= 1) {
            edit.SetComparatorName("other");
        }
        if (scenario <= 2) {
            edit.SetLogNumber(log - 1);
        } else if (scenario == 3) {
            edit.SetLogNumber(next);
        }
        edit.SetPrevLogNumber(next);
        ASSERT_TRUE(edit.AddFile(0, File(next + 1, "a", "b")).has_value());
        ASSERT_TRUE(edit.AddFile(1, File(next, "c", "d")).has_value());
        if (scenario == 5) {
            edit.SetPrevLogNumber(next - 1);
        }
        const Status rejected = set->LogAndApply(edit);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().code(), ErrorCode::InvalidArgument);
        const std::array<std::string, 6> errors{
            "file numbers are exhausted",
            "edit names comparator other",
            "edit's log number " + std::to_string(log - 1) +
                " is below the current one or not below the next file number",
            "edit's log number " + std::to_string(next) +
                " is below the current one or not below the next file number",
            "edit's previous log number is not below the next file number",
            "edit adds file " + std::to_string(next + 1) +
                ", which is not below the next file number"};
        EXPECT_EQ(rejected.error().message(), errors[scenario]);
        EXPECT_EQ(names.name_calls.load(std::memory_order_relaxed), scenario == 1 ? 1U : 0U);
        EXPECT_EQ(file_system.operations().size(), operations);
        EXPECT_EQ(StateOf(*set), before);
        EXPECT_EQ(set->current(), old_current);
        if (scenario != 0) {
            VersionEdit valid;
            valid.SetLogNumber(log);
            valid.SetPrevLogNumber(next - 1);
            ASSERT_TRUE(set->LogAndApply(valid).has_value());
            EXPECT_EQ(set->prev_log_number(), next - 1);
            ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());
            EXPECT_EQ(set->prev_log_number(), next - 1);
            EXPECT_EQ(names.name_calls.load(std::memory_order_relaxed), scenario == 1 ? 1U : 0U);
        }
    }
}

TEST_F(VersionSetTest, RejectsCorruptManifests) {
    Populate(file_system_);
    std::vector<std::byte> damaged = file_system_.Contents(directory_ / "MANIFEST-000001").value();
    damaged[10] ^= std::byte{0x01};
    file_system_.Write(directory_ / "MANIFEST-000001", damaged);
    ExpectRecoveryError(ErrorCode::Corruption);

    file_system_.Write(DescriptorFileName(directory_, 1), Frame({{std::byte{0xff}}}));
    ExpectRecoveryError(ErrorCode::Corruption);

    VersionEdit other_comparator = Counters(2);
    other_comparator.SetComparatorName("other");
    WriteDatabase({other_comparator});
    ExpectRecoveryError(ErrorCode::InvalidArgument);

    VersionEdit missing_file = Counters(9);
    ASSERT_TRUE(missing_file.RemoveFile(1, 5).has_value());
    WriteDatabase({missing_file});
    ExpectRecoveryError(ErrorCode::Corruption);

    VersionEdit first = Counters(9);
    VersionEdit second;
    ASSERT_TRUE(first.AddFile(1, File(2, "a", "m")).has_value());
    ASSERT_TRUE(second.AddFile(1, File(3, "k", "z")).has_value());
    WriteDatabase({first, second});
    ExpectRecoveryError(ErrorCode::Corruption);
}

TEST_F(VersionSetTest, RequiresConsistentCounters) {
    VersionEdit no_next_file;
    no_next_file.SetLogNumber(0);
    ASSERT_TRUE(no_next_file.SetLastSequence(0).has_value());
    VersionEdit no_log_number;
    ASSERT_TRUE(no_log_number.SetNextFileNumber(2).has_value());
    ASSERT_TRUE(no_log_number.SetLastSequence(0).has_value());
    VersionEdit no_last_sequence;
    no_last_sequence.SetLogNumber(0);
    ASSERT_TRUE(no_last_sequence.SetNextFileNumber(2).has_value());
    VersionEdit prev_log_at_next = Counters(5, 1);
    prev_log_at_next.SetPrevLogNumber(5);
    VersionEdit file_at_next = Counters(5);
    ASSERT_TRUE(file_at_next.AddFile(0, File(5, "a", "b")).has_value());

    VersionEdit log_decreases;
    log_decreases.SetLogNumber(4);
    VersionEdit deleted_file_at_next = Counters(3);
    ASSERT_TRUE(deleted_file_at_next.AddFile(0, File(5, "a", "b")).has_value());
    VersionEdit deletion;
    ASSERT_TRUE(deletion.RemoveFile(0, 5).has_value());

    for (const std::vector<VersionEdit>& edits :
         std::vector<std::vector<VersionEdit>>{{no_next_file},
                                               {no_log_number},
                                               {no_last_sequence},
                                               {Counters(5, 5)},
                                               {prev_log_at_next},
                                               {file_at_next},
                                               {Counters(9, 5), log_decreases},
                                               {deleted_file_at_next, deletion},
                                               {Counters(FileNumberLimit + 1)}}) {
        SCOPED_TRACE(file_system_.operations().size());
        WriteDatabase(edits);
        ExpectRecoveryError(ErrorCode::Corruption);
    }

    WriteManifest(FileNumberLimit, {Counters(2)});
    PointCurrentAt(FileNumberLimit);
    ExpectRecoveryError(ErrorCode::Corruption);

    WriteDatabase({Counters(5, 4)});
    EXPECT_NE(Recover(), nullptr);
}

TEST_F(VersionSetTest, RecoveryRejectsRecordFaultsInOriginalPriorityWithoutReadingLaterBlocks) {
    const auto first = Counters(9, 5).Encode();
    VersionEdit invalid;
    invalid.SetLogNumber(4);
    ASSERT_TRUE(invalid.RemoveFile(1, 55).has_value());
    VersionEdit incompatible = invalid;
    incompatible.SetComparatorName("other");
    auto malformed = incompatible.Encode();
    malformed.push_back(std::byte{0xff});
    const std::string envelope =
        "MANIFEST record at offset " + std::to_string(WalHeaderSize + first.size()) + ": ";
    struct Case {
        std::vector<std::byte> encoded;
        ErrorCode code;
        std::string message;
    };
    const std::vector<Case> cases{
        {malformed, ErrorCode::Corruption, envelope + "malformed version edit tag"},
        {incompatible.Encode(), ErrorCode::InvalidArgument,
         "MANIFEST comparator other does not match leveldb.BytewiseComparator"},
        {invalid.Encode(), ErrorCode::Corruption,
         envelope + "edit deletes file 55, which is not live in level 1"},
    };
    for (const Case& fault : cases) {
        SCOPED_TRACE(fault.message);
        auto data = Frame({first, fault.encoded});
        data.resize(2 * WalBlockSize, std::byte{0});
        file_system_.Write(DescriptorFileName(directory_, 1), std::move(data));
        PointCurrentAt(1);
        const std::size_t start = file_system_.operations().size();

        const auto recovered = TryRecover(file_system_);

        ASSERT_FALSE(recovered.has_value());
        EXPECT_EQ(recovered.error().code(), fault.code);
        EXPECT_EQ(recovered.error().message(), fault.message);
        const auto operations = std::span(file_system_.operations()).subspan(start);
        EXPECT_EQ(std::ranges::count(operations, "read MANIFEST-000001"), 1);
        for (const auto& operation : operations) {
            EXPECT_TRUE(operation.starts_with("open_sequential ") ||
                        operation.starts_with("read "));
        }
    }
}

TEST_F(VersionSetTest, RequiredCountersAreCheckedBeforeFinalOverlappingTopology) {
    VersionEdit overlap;
    overlap.SetLogNumber(0);
    ASSERT_TRUE(overlap.SetLastSequence(0).has_value());
    ASSERT_TRUE(overlap.AddFile(1, File(2, "a", "m")).has_value());
    ASSERT_TRUE(overlap.AddFile(1, File(3, "k", "z")).has_value());
    WriteDatabase({overlap});

    auto recovered = TryRecover(file_system_);

    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
    EXPECT_EQ(recovered.error().message(), "MANIFEST has no next file number");
    ASSERT_TRUE(overlap.SetNextFileNumber(9).has_value());
    WriteDatabase({overlap});
    recovered = TryRecover(file_system_);
    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
    EXPECT_EQ(recovered.error().message(), "MANIFEST: files 2 and 3 overlap in level 1");
}

TEST_F(VersionSetTest, RequiredPresencePrecedesNumericBoundsAndOverlappingTopology) {
    struct CounterCase {
        std::optional<std::uint64_t> next;
        bool log;
        bool sequence;
        std::string_view message;
    };
    const std::array cases{
        CounterCase{std::nullopt, false, false, "MANIFEST has no next file number"},
        CounterCase{FileNumberLimit + 1, false, false, "MANIFEST has no log number"},
        CounterCase{FileNumberLimit + 1, true, false, "MANIFEST has no last sequence"},
        CounterCase{FileNumberLimit + 1, true, true,
                    "MANIFEST's next file number is beyond the file number limit"},
        CounterCase{3, true, true,
                    "MANIFEST names file or log number 3, which is not below its next file number"},
        CounterCase{4, true, true, "MANIFEST: files 2 and 3 overlap in level 1"},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.message);
        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(1, File(2, "a", "m")).has_value());
        ASSERT_TRUE(edit.AddFile(1, File(3, "k", "z")).has_value());
        if (test.next.has_value()) {
            ASSERT_TRUE(edit.SetNextFileNumber(*test.next).has_value());
        }
        if (test.log) {
            edit.SetLogNumber(0);
        }
        if (test.sequence) {
            ASSERT_TRUE(edit.SetLastSequence(0).has_value());
        }
        WriteDatabase({edit});
        const auto recovered = TryRecover(file_system_);
        ASSERT_FALSE(recovered.has_value());
        EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
        EXPECT_EQ(recovered.error().message(), test.message);
    }
}

TEST_F(VersionSetTest, SparseRecordsCarryCountersAndKeepLastPresentPointerValues) {
    VersionEdit first = Counters(20, 8, 42);
    first.SetPrevLogNumber(7);
    ASSERT_TRUE(first.AddCompactPointer(3, Key("k", 7)).has_value());
    ASSERT_TRUE(first.AddFile(1, File(2, "a", "c")).has_value());
    VersionEdit second;
    ASSERT_TRUE(second.SetNextFileNumber(15).has_value());
    ASSERT_TRUE(second.SetLastSequence(10).has_value());
    ASSERT_TRUE(second.AddCompactPointer(3, Key("m", 5)).has_value());
    VersionEdit third;
    ASSERT_TRUE(third.AddCompactPointer(2, Key("x", 4)).has_value());
    WriteDatabase({first, second, third});
    const std::size_t start = file_system_.operations().size();

    const auto recovered = Recover();

    ASSERT_NE(recovered, nullptr);
    State expected;
    expected.files[1].push_back(Summarize(File(2, "a", "c")));
    expected.compact_pointers[3] = Materialize(Key("m", 5).encoded());
    expected.compact_pointers[2] = Materialize(Key("x", 4).encoded());
    expected.log_number = 8;
    expected.prev_log_number = 7;
    expected.last_sequence = 10;
    EXPECT_EQ(StateOf(*recovered), expected);
    EXPECT_EQ(recovered->manifest_file_number(), 15U);
    EXPECT_EQ(recovered->NewFileNumber(), 16U);
    for (const auto& operation : std::span(file_system_.operations()).subspan(start)) {
        EXPECT_TRUE(operation.starts_with("open_sequential ") || operation.starts_with("read "));
    }
}

TEST_F(VersionSetTest, ResetPreviousLogKeepsHistoricalBoundAndLatestSparseCounters) {
    for (const std::uint64_t next : {80U, 81U}) {
        SCOPED_TRACE(next);
        VersionEdit first = Counters(100, 9, 42);
        first.SetPrevLogNumber(80);
        VersionEdit second = Counters(next, 10, 7);
        second.SetPrevLogNumber(0);
        WriteDatabase({first, second, VersionEdit()});
        const std::size_t start = file_system_.operations().size();
        const auto input = file_system_.Contents(DescriptorFileName(directory_, 1));

        auto recovered = TryRecover(file_system_);

        if (next == 80) {
            ASSERT_FALSE(recovered.has_value());
            EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
            EXPECT_EQ(
                recovered.error().message(),
                "MANIFEST names file or log number 80, which is not below its next file number");
        } else {
            ASSERT_TRUE(recovered.has_value());
            State expected;
            expected.log_number = 10;
            expected.prev_log_number = 0;
            expected.last_sequence = 7;
            EXPECT_EQ(StateOf(**recovered), expected);
            EXPECT_EQ((*recovered)->manifest_file_number(), 81U);
            EXPECT_EQ((*recovered)->NewFileNumber(), 82U);
        }
        EXPECT_EQ(file_system_.Contents(DescriptorFileName(directory_, 1)), input);
        for (const auto& operation : std::span(file_system_.operations()).subspan(start)) {
            EXPECT_TRUE(operation.starts_with("open_sequential ") ||
                        operation.starts_with("read "));
        }
    }
}

TEST_F(VersionSetTest, DecreasingLogPrecedesMissingCounterOverlapAndLaterReadFailure) {
    VersionEdit first;
    first.SetLogNumber(9);
    ASSERT_TRUE(first.SetLastSequence(42).has_value());
    ASSERT_TRUE(first.AddFile(1, File(2, "a", "m")).has_value());
    VersionEdit second;
    second.SetLogNumber(8);
    ASSERT_TRUE(second.AddFile(1, File(3, "k", "z")).has_value());
    const std::vector<std::byte> encoded_first = first.Encode();
    std::vector<std::byte> contents = Frame({encoded_first, second.Encode()});
    contents.resize(2 * WalBlockSize, std::byte{0});
    const auto manifest = DescriptorFileName(directory_, 1);
    file_system_.Write(manifest, std::move(contents));
    PointCurrentAt(1);
    const auto input = file_system_.Contents(manifest);
    const std::size_t start = file_system_.operations().size();
    unsigned reads = 0;
    file_system_.SetOperationHook([&](std::string_view operation) -> Status {
        if (operation == "read MANIFEST-000001" && ++reads == 2) {
            return std::unexpected(Error::Io("later MANIFEST read failed"));
        }
        return {};
    });

    const auto recovered = TryRecover(file_system_);
    file_system_.SetOperationHook({});

    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
    EXPECT_EQ(recovered.error().message(),
              "MANIFEST record at offset " + std::to_string(WalHeaderSize + encoded_first.size()) +
                  ": log number decreases");
    EXPECT_EQ(reads, 1U);
    EXPECT_EQ(file_system_.Contents(manifest), input);
    for (const auto& operation : std::span(file_system_.operations()).subspan(start)) {
        EXPECT_TRUE(operation.starts_with("open_sequential ") || operation.starts_with("read "));
    }
}

TEST_F(VersionSetTest, DeletedHistoricalFileStillConstrainsRecoveredNextNumber) {
    VersionEdit first = Counters(9);
    ASSERT_TRUE(first.AddFile(0, File(7, "a", "b")).has_value());
    VersionEdit second;
    ASSERT_TRUE(second.RemoveFile(0, 7).has_value());
    ASSERT_TRUE(second.SetNextFileNumber(5).has_value());
    WriteDatabase({first, second});

    const auto recovered = TryRecover(file_system_);

    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
    EXPECT_EQ(recovered.error().message(),
              "MANIFEST names file or log number 7, which is not below its next file number");
}

TEST_F(VersionSetTest, SelectedManifestLimitAndMissingTranslationPrecedeReplay) {
    PointCurrentAt(FileNumberLimit);
    auto recovered = TryRecover(file_system_);
    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
    EXPECT_EQ(recovered.error().message(), "CURRENT names a MANIFEST beyond the file number limit");
    EXPECT_EQ(std::ranges::count(file_system_.operations(),
                                 "open_sequential MANIFEST-" + std::to_string(FileNumberLimit)),
              0);

    PointCurrentAt(9);
    recovered = TryRecover(file_system_);
    ASSERT_FALSE(recovered.has_value());
    EXPECT_EQ(recovered.error().code(), ErrorCode::Corruption);
    EXPECT_EQ(recovered.error().message(),
              "CURRENT names a missing MANIFEST: " + DescriptorFileName(directory_, 9).string());
}

TEST_F(VersionSetTest, IgnoresALastRecordThatACrashCutShort) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    VersionEdit edit;
    ASSERT_TRUE(edit.AddFile(0, File(set->NewFileNumber(), "a", "b")).has_value());
    ASSERT_TRUE(set->LogAndApply(edit).has_value());
    set.reset();
    std::vector<std::byte> manifest = file_system_.Contents(directory_ / "MANIFEST-000001").value();
    manifest.resize(manifest.size() - 3);
    file_system_.Write(directory_ / "MANIFEST-000001", manifest);

    const auto recovered = Recover();

    ASSERT_NE(recovered, nullptr);
    EXPECT_TRUE(recovered->current()->files(0).empty());
}

TEST_F(VersionSetTest, NumbersTheNextManifestAboveTheRecoveredOne) {
    // Repairing an empty LevelDB database writes this MANIFEST.
    WriteDatabase({Counters(1)});
    const auto repaired = file_system_.Contents(directory_ / "MANIFEST-000001");
    auto set = Recover();
    ASSERT_NE(set, nullptr);

    EXPECT_EQ(set->manifest_file_number(), 2U);
    EXPECT_EQ(set->NewFileNumber(), 3U);
    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());
    EXPECT_EQ(Text(file_system_.Contents(directory_ / "CURRENT")), "MANIFEST-000002\n");
    EXPECT_EQ(file_system_.Contents(directory_ / "MANIFEST-000001"), repaired);
}

TEST_F(VersionSetTest, ReportsTheFilesOfHeldVersions) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    VersionEdit first;
    ASSERT_TRUE(first.AddFile(0, File(set->NewFileNumber(), "a", "b")).has_value());
    ASSERT_TRUE(first.AddFile(0, File(set->NewFileNumber(), "c", "d")).has_value());
    ASSERT_TRUE(set->LogAndApply(first).has_value());
    std::shared_ptr<const Version> held = set->current();
    VersionEdit second;
    ASSERT_TRUE(second.RemoveFile(0, 2).has_value());
    ASSERT_TRUE(second.AddFile(1, File(set->NewFileNumber(), "e", "f")).has_value());
    ASSERT_TRUE(set->LogAndApply(second).has_value());

    EXPECT_EQ(set->LiveFiles(), (std::set<std::uint64_t>{2, 3, 4}));
    held.reset();
    EXPECT_EQ(set->LiveFiles(), (std::set<std::uint64_t>{3, 4}));
    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());
    EXPECT_EQ(set->LiveFiles(), (std::set<std::uint64_t>{3, 4}));
}

TEST_F(VersionSetTest, ReadPinKeepsAnOldVersionLiveWithoutSharedOwnership) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    const std::uint64_t old_number = set->NewFileNumber();
    VersionEdit first;
    ASSERT_TRUE(first.AddFile(1, File(old_number, "a", "b")).has_value());
    ASSERT_TRUE(set->LogAndApply(first).has_value());

    std::uint64_t new_number = 0;
    {
        const std::shared_ptr<const Version> current = set->current();
        const long owners = current.use_count();
        VersionSet::ReadPin pin = set->PinCurrent();
        EXPECT_EQ(current.use_count(), owners);
        EXPECT_EQ(pin.value().files(1).front()->number, old_number);

        new_number = set->NewFileNumber();
        VersionEdit second;
        ASSERT_TRUE(second.RemoveFile(1, old_number).has_value());
        ASSERT_TRUE(second.AddFile(1, File(new_number, "c", "d")).has_value());
        ASSERT_TRUE(set->LogAndApply(second).has_value());
        EXPECT_EQ(set->LiveFiles(), (std::set<std::uint64_t>{old_number, new_number}));
    }

    EXPECT_EQ(set->LiveFiles(), (std::set<std::uint64_t>{new_number}));
}

TEST_F(VersionSetTest, ReadPinsReleaseIndependently) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    VersionSet::ReadPin first = set->PinCurrent();
    {
        VersionSet::ReadPin second = set->PinCurrent();
        EXPECT_EQ(&first.value(), &second.value());
    }
    EXPECT_EQ(&first.value(), set->current_raw());
}

TEST_F(VersionSetTest, LiveFilesUnionsMixedOwnersPinsAndExpiredVersionsWithoutIo) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    const std::weak_ptr<const Version> empty = set->current();
    const std::uint64_t first_number = set->NewFileNumber();
    const std::uint64_t shared_number = set->NewFileNumber();
    VersionEdit first;
    ASSERT_TRUE(first.AddFile(0, File(first_number, "a", "b")).has_value());
    ASSERT_TRUE(first.AddFile(NumLevels - 1, File(shared_number, "u", "v")).has_value());
    ASSERT_TRUE(set->LogAndApply(first).has_value());
    EXPECT_TRUE(empty.expired());
    std::shared_ptr<const Version> held_first = set->current();
    const std::weak_ptr<const Version> weak_first = held_first;
    std::optional<VersionSet::ReadPin> first_pin;
    first_pin.emplace(set->PinCurrent());
    std::optional<VersionSet::ReadPin> moved_pin;
    {
        VersionSet::ReadPin original = set->PinCurrent();
        moved_pin.emplace(std::move(original));
    }
    const std::uint64_t second_number = set->NewFileNumber();
    VersionEdit second;
    ASSERT_TRUE(second.RemoveFile(0, first_number).has_value());
    ASSERT_TRUE(second.AddFile(3, File(second_number, "d", "e")).has_value());
    ASSERT_TRUE(set->LogAndApply(second).has_value());
    std::shared_ptr<const Version> held_second = set->current();
    const std::weak_ptr<const Version> weak_second = held_second;
    std::optional<VersionSet::ReadPin> second_pin;
    second_pin.emplace(set->PinCurrent());
    const std::uint64_t third_number = set->NewFileNumber();
    VersionEdit third;
    ASSERT_TRUE(third.RemoveFile(NumLevels - 1, shared_number).has_value());
    ASSERT_TRUE(third.AddFile(1, File(third_number, "f", "g")).has_value());
    ASSERT_TRUE(set->LogAndApply(third).has_value());
    const auto expect_live = [&](std::initializer_list<std::uint64_t> numbers) {
        const std::size_t operations = file_system_.operations().size();
        EXPECT_EQ(set->LiveFiles(), std::set<std::uint64_t>(numbers));
        EXPECT_EQ(file_system_.operations().size(), operations);
    };

    expect_live({first_number, shared_number, second_number, third_number});
    held_first.reset();
    EXPECT_FALSE(weak_first.expired());
    held_second.reset();
    EXPECT_FALSE(weak_second.expired());
    expect_live({first_number, shared_number, second_number, third_number});
    first_pin.reset();
    EXPECT_FALSE(weak_first.expired());
    expect_live({first_number, shared_number, second_number, third_number});
    moved_pin.reset();
    EXPECT_TRUE(weak_first.expired());
    expect_live({shared_number, second_number, third_number});
    second_pin.reset();
    EXPECT_TRUE(weak_second.expired());
    expect_live({second_number, third_number});
    const std::weak_ptr<const Version> previous = set->current();
    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());
    EXPECT_TRUE(previous.expired());
    expect_live({second_number, third_number});
}

TEST_F(VersionSetTest, AllocatesFileNumbersWithinTheLimit) {
    auto set = Create();
    ASSERT_NE(set, nullptr);

    ASSERT_TRUE(set->MarkFileNumberUsed(10).has_value());
    EXPECT_EQ(set->NewFileNumber(), 11U);
    ASSERT_TRUE(set->MarkFileNumberUsed(5).has_value());
    EXPECT_EQ(set->NewFileNumber(), 12U);
    const Status beyond = set->MarkFileNumberUsed(FileNumberLimit);
    ASSERT_FALSE(beyond.has_value());
    EXPECT_EQ(beyond.error().code(), ErrorCode::InvalidArgument);
    ASSERT_TRUE(set->MarkFileNumberUsed(FileNumberLimit - 1).has_value());

    // A MANIFEST may record the limit as its next file number, but no number
    // beyond it, so every MANIFEST that the version set writes is recoverable.
    ASSERT_TRUE(set->LogAndApply(VersionEdit()).has_value());
    EXPECT_EQ(set->NewFileNumber(), FileNumberLimit);
    ExpectInvalid(*set, VersionEdit());
    set.reset();
    const auto recovered = Recover();
    ASSERT_NE(recovered, nullptr);
    EXPECT_EQ(recovered->manifest_file_number(), FileNumberLimit);
    ExpectInvalid(*recovered, VersionEdit());
}

TEST_F(VersionSetTest, MatchesAnOrderedModel) {
    std::mt19937_64 random(0x5e7'2026);
    const auto below = [&](std::uint64_t bound) {
        return std::uniform_int_distribution<std::uint64_t>(0, bound - 1)(random);
    };
    auto set = Create();
    ASSERT_NE(set, nullptr);
    std::map<std::uint64_t, std::pair<std::uint32_t, FileMetadata>> live;
    State model;
    std::uint64_t slot = 0;

    for (int round = 0; round < 6; ++round) {
        for (int step = 0; step < 25; ++step) {
            VersionEdit edit;
            // Deletions and moves pick distinct files that were live before the edit.
            std::vector<std::uint64_t> candidates;
            for (const auto& entry : live) {
                candidates.push_back(entry.first);
            }
            for (std::uint64_t change = below(4); change > 0; --change) {
                const std::uint64_t kind = below(3);
                if (kind == 0 || candidates.empty()) {
                    // Every file covers its own slot, so no two files overlap.
                    const std::string prefix = "slot" + std::to_string(1000 + slot++);
                    FileMetadata file = File(set->NewFileNumber(), prefix + "a", prefix + "z");
                    const auto level = static_cast<std::uint32_t>(below(NumLevels));
                    ASSERT_TRUE(edit.AddFile(level, file).has_value());
                    live.emplace(file.number, std::pair(level, file));
                } else {
                    const auto index = static_cast<std::ptrdiff_t>(below(candidates.size()));
                    const std::uint64_t number = candidates[static_cast<std::size_t>(index)];
                    candidates.erase(candidates.begin() + index);
                    auto& entry = live.at(number);
                    ASSERT_TRUE(edit.RemoveFile(entry.first, number).has_value());
                    if (kind == 2) {
                        const auto level = static_cast<std::uint32_t>(below(NumLevels));
                        ASSERT_TRUE(edit.AddFile(level, entry.second).has_value());
                        entry.first = level;
                    } else {
                        live.erase(number);
                    }
                }
            }
            if (below(3) == 0) {
                const auto level = static_cast<std::uint32_t>(below(NumLevels));
                const InternalKey pointer = Key("pointer" + std::to_string(below(100)), below(50));
                ASSERT_TRUE(edit.AddCompactPointer(level, pointer).has_value());
                model.compact_pointers[level] = Materialize(pointer.encoded());
            }
            if (below(4) == 0) {
                model.log_number = set->NewFileNumber();
                edit.SetLogNumber(model.log_number);
            }
            model.last_sequence += below(100);
            set->SetLastSequence(model.last_sequence);

            ASSERT_TRUE(set->LogAndApply(edit).has_value());

            for (auto& files : model.files) {
                files.clear();
            }
            for (const auto& [number, entry] : live) {
                model.files[entry.first].push_back(Summarize(entry.second));
            }
            for (auto& files : model.files) {
                std::ranges::sort(files, [this](const FileSummary& left, const FileSummary& right) {
                    return comparator_.Compare(ByteView(left.smallest), ByteView(right.smallest)) <
                           0;
                });
            }
            ASSERT_EQ(StateOf(*set), model);
        }
        set.reset();
        set = Recover();
        ASSERT_NE(set, nullptr);
        ASSERT_EQ(StateOf(*set), model);
    }
}

TEST_F(VersionSetTest, RotatesManifestOnceItReachesTheConfiguredSizeLimit) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    ASSERT_EQ(set->manifest_file_number(), 1U);
    EXPECT_GT(set->manifest_file_size(), 0U);

    // Force rotation on the next edit after adding a live file and compact pointer.
    const std::uint64_t first_table = set->NewFileNumber();
    VersionEdit first;
    ASSERT_TRUE(first.AddFile(1, File(first_table, "a", "c")).has_value());
    ASSERT_TRUE(first.AddCompactPointer(1, Key("c", 10)).has_value());
    ASSERT_TRUE(set->LogAndApply(first).has_value());
    EXPECT_EQ(set->manifest_file_number(), 1U);

    set->SetMaxManifestFileSize(set->manifest_file_size());
    const std::uint64_t second_table = set->NewFileNumber();
    VersionEdit second;
    ASSERT_TRUE(second.AddFile(1, File(second_table, "d", "f")).has_value());
    ASSERT_TRUE(set->LogAndApply(second).has_value());

    const std::uint64_t rotated_manifest = set->manifest_file_number();
    EXPECT_GT(rotated_manifest, 1U);
    EXPECT_EQ(Text(file_system_.Contents(CurrentFileName(directory_))),
              CurrentFileContents(rotated_manifest));
    const State expected = StateOf(*set);

    // Recovery from the rotated MANIFEST reconstructs the complete topology.
    set.reset();
    const auto reopened = Recover();
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(StateOf(*reopened), expected);
    ASSERT_EQ(reopened->current()->files(1).size(), 2U);
}

TEST_F(VersionSetTest, SerializesConcurrentLockAwareLogAndApplyWithoutLosingEdits) {
    auto set = Create();
    ASSERT_NE(set, nullptr);
    const std::uint64_t first_number = set->NewFileNumber();
    const std::uint64_t second_number = set->NewFileNumber();

    OperationGate sync_gate("sync MANIFEST-000001");
    file_system_.SetOperationHook(std::ref(sync_gate));

    std::mutex mutex;
    Status first_status;
    Status second_status;
    std::thread first_writer([&] {
        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(0, File(first_number, "a", "b")).has_value());
        std::unique_lock lock(mutex);
        first_status = set->LogAndApply(std::move(edit), lock);
    });
    sync_gate.WaitUntilReached();

    // Launch a second concurrent LogAndApply while the first is in unlocked MANIFEST Sync.
    std::atomic<bool> second_started = false;
    std::thread second_writer([&] {
        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(1, File(second_number, "c", "d")).has_value());
        std::unique_lock lock(mutex);
        second_started.store(true, std::memory_order_release);
        second_status = set->LogAndApply(std::move(edit), lock);
    });
    while (!second_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // Re-acquiring mutex succeeds only after second_writer entered manifest_written_.wait(lock).
    {
        const std::lock_guard<std::mutex> waited(mutex);
    }

    sync_gate.Open();
    first_writer.join();
    second_writer.join();
    file_system_.SetOperationHook({});

    ASSERT_TRUE(first_status.has_value());
    ASSERT_TRUE(second_status.has_value());
    ASSERT_EQ(set->current()->files(0).size(), 1U);
    EXPECT_EQ(set->current()->files(0).front()->number, first_number);
    ASSERT_EQ(set->current()->files(1).size(), 1U);
    EXPECT_EQ(set->current()->files(1).front()->number, second_number);

    // Zero size limit disables MANIFEST rotation even after further edits.
    set->SetMaxManifestFileSize(0);
    const std::uint64_t manifest_before = set->manifest_file_number();
    {
        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(2, File(set->NewFileNumber(), "e", "f")).has_value());
        ASSERT_TRUE(set->LogAndApply(std::move(edit)).has_value());
    }
    EXPECT_EQ(set->manifest_file_number(), manifest_before);

    // Both edits survive recovery.
    const State expected = StateOf(*set);
    set.reset();
    const auto reopened = Recover();
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(StateOf(*reopened), expected);

    // Rotation is also suppressed when next_file_number_ has reached FileNumberLimit.
    auto at_limit = Create();
    ASSERT_NE(at_limit, nullptr);
    at_limit->SetMaxManifestFileSize(1);
    ASSERT_TRUE(at_limit->MarkFileNumberUsed(FileNumberLimit - 1).has_value());
    const std::uint64_t limit_manifest = at_limit->manifest_file_number();
    VersionEdit empty_edit;
    ASSERT_TRUE(at_limit->LogAndApply(std::move(empty_edit)).has_value());
    EXPECT_EQ(at_limit->manifest_file_number(), limit_manifest);
}

}  // namespace
}  // namespace modern_leveldb
