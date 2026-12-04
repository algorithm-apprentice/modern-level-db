#include "engine/iterators.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "engine/build_table.h"
#include "engine/db_iterator.h"
#include "engine/internal_iterator.h"
#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "memory/memtable.h"
#include "metadata/filenames.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/base/result.h"
#include "support/memory_file_system.h"
#include "support/scripted_iterator.h"
#include "support/table_file.h"
#include "table/table.h"
#include "table/table_builder.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;
using test_support::MoveScript;
using test_support::ScriptedEntry;
using test_support::ScriptedIterator;

static_assert(!std::is_copy_constructible_v<InternalIterator>);
static_assert(!std::is_move_constructible_v<InternalIterator>);

template <typename T>
concept MergeableWith =
    requires(T&& comparator) { NewMergingIterator(std::forward<T>(comparator), {}); };
static_assert(MergeableWith<const InternalKeyComparator&>);
static_assert(!MergeableWith<InternalKeyComparator>);

template <typename T>
concept LevelWith =
    requires(std::shared_ptr<const Version> version, TableCache& cache, T&& comparator) {
        NewLevelIterator(version, version->files(1), cache, std::forward<T>(comparator),
                         TableReadOptions{});
    };
static_assert(LevelWith<const InternalKeyComparator&>);
static_assert(!LevelWith<InternalKeyComparator>);

template <typename T>
concept AppendableLevelWith =
    requires(std::shared_ptr<const Version> version, TableCache& cache, T&& comparator,
             std::vector<std::unique_ptr<InternalIterator>>& children) {
        AppendLevelIterators(version, 1, version->files(1), cache, std::forward<T>(comparator),
                             TableReadOptions{}, children);
    };
static_assert(AppendableLevelWith<const InternalKeyComparator&>);
static_assert(!AppendableLevelWith<InternalKeyComparator>);

template <typename T>
concept InternalWith =
    requires(std::shared_ptr<const MemTable> memtable, std::shared_ptr<const Version> version,
             TableCache& cache, T&& comparator) {
        NewInternalIterator(memtable, memtable, version, cache, std::forward<T>(comparator),
                            TableReadOptions{});
    };
static_assert(InternalWith<const InternalKeyComparator&>);
static_assert(!InternalWith<InternalKeyComparator>);

std::vector<std::byte> Bytes(std::string_view text) {
    return std::vector<std::byte>(AsBytes(text).begin(), AsBytes(text).end());
}

std::vector<std::byte> Key(std::string_view user_key, SequenceNumber sequence,
                           ValueKind kind = ValueKind::Value) {
    auto key = InternalKey::Create(AsBytes(user_key), sequence, kind);
    EXPECT_TRUE(key.has_value());
    return std::vector<std::byte>(key->encoded().begin(), key->encoded().end());
}

TableOptions InternalTableOptions() {
    TableOptions options;
    options.block_key_format = BlockKeyFormat::Internal;
    return options;
}

// "user@sequence=value" for the iterator's position, or "<end>".
std::string Describe(const InternalIterator& iterator) {
    if (!iterator.valid()) {
        return "<end>";
    }
    const InternalKeyView key = ParseInternalKey(iterator.key()).value();
    return std::string(AsStringView(key.user_key)) + "@" + std::to_string(key.sequence) + "=" +
           std::string(AsStringView(iterator.value()));
}

std::vector<std::string> ScanForward(InternalIterator& iterator) {
    std::vector<std::string> entries;
    Status status = iterator.SeekToFirst();
    while (status.has_value() && iterator.valid()) {
        entries.push_back(Describe(iterator));
        status = iterator.Next();
    }
    EXPECT_TRUE(status.has_value()) << status.error().ToString();
    return entries;
}

std::vector<std::string> ScanBackward(InternalIterator& iterator) {
    std::vector<std::string> entries;
    Status status = iterator.SeekToLast();
    while (status.has_value() && iterator.valid()) {
        entries.push_back(Describe(iterator));
        status = iterator.Prev();
    }
    EXPECT_TRUE(status.has_value()) << status.error().ToString();
    std::ranges::reverse(entries);
    return entries;
}

// Expects the move to succeed and describes the position after it.
std::string After(const Status& moved, const InternalIterator& iterator) {
    EXPECT_TRUE(moved.has_value()) << moved.error().ToString();
    return Describe(iterator);
}

ScriptedEntry Entry(std::string_view user_key, SequenceNumber sequence, std::string_view value) {
    return {.key = Key(user_key, sequence), .value = Bytes(value)};
}

class MergingIteratorTest : public testing::Test {
protected:
    std::unique_ptr<InternalIterator> Merge(
        std::initializer_list<std::vector<ScriptedEntry>> children,
        const std::shared_ptr<MoveScript>& script = std::make_shared<MoveScript>()) {
        std::vector<std::unique_ptr<InternalIterator>> iterators;
        for (const std::vector<ScriptedEntry>& entries : children) {
            iterators.push_back(std::make_unique<ScriptedIterator>(comparator_, entries, script));
        }
        return NewMergingIterator(comparator_, std::move(iterators));
    }

    InternalKeyComparator comparator_{BytewiseComparator()};
};

class RecordingIterator final : public InternalIterator {
public:
    RecordingIterator(const Comparator& comparator, std::vector<ScriptedEntry> entries,
                      std::shared_ptr<MoveScript> script, std::string name,
                      std::vector<std::string>& moves)
        : child_(comparator, std::move(entries), std::move(script)),
          name_(std::move(name)),
          moves_(&moves) {}

    bool valid() const noexcept override { return child_.valid(); }
    ByteView key() const noexcept override { return child_.key(); }
    ByteView value() const noexcept override { return child_.value(); }
    Status SeekToFirst() override {
        moves_->push_back(name_ + ":first");
        return child_.SeekToFirst();
    }
    Status SeekToLast() override {
        moves_->push_back(name_ + ":last");
        return child_.SeekToLast();
    }
    Status Seek(const ByteView& target) override {
        moves_->push_back(name_ + ":seek");
        return child_.Seek(target);
    }
    Status Next() override {
        moves_->push_back(name_ + ":next");
        return child_.Next();
    }
    Status Prev() override {
        moves_->push_back(name_ + ":prev");
        return child_.Prev();
    }

private:
    ScriptedIterator child_;
    std::string name_;
    std::vector<std::string>* moves_;
};

struct ChildReads {
    int valid = 0;
    int key = 0;

    friend bool operator==(const ChildReads&, const ChildReads&) = default;
};

class CountedIterator final : public InternalIterator {
public:
    CountedIterator(const Comparator& comparator, std::vector<ScriptedEntry> entries,
                    ChildReads& reads)
        : child_(comparator, std::move(entries)), reads_(&reads) {}

    bool valid() const noexcept override {
        ++reads_->valid;
        return child_.valid();
    }
    ByteView key() const noexcept override {
        ++reads_->key;
        return child_.key();
    }
    ByteView value() const noexcept override { return child_.value(); }
    Status SeekToFirst() override { return child_.SeekToFirst(); }
    Status SeekToLast() override { return child_.SeekToLast(); }
    Status Seek(const ByteView& target) override { return child_.Seek(target); }
    Status Next() override { return child_.Next(); }
    Status Prev() override { return child_.Prev(); }

private:
    ScriptedIterator child_;
    ChildReads* reads_;
};

TEST_F(MergingIteratorTest, CachesChildValidityAndKeyUntilThatChildMoves) {
    const std::string long_key(128, 'c');
    const std::vector<std::vector<ScriptedEntry>> entries{
        {Entry("a", 1, "a"), Entry(long_key, 1, "long")},
        {Entry("b", 1, "b"), Entry("d", 1, "d")},
        {}};
    std::vector<ChildReads> reads(entries.size());
    std::vector<std::unique_ptr<InternalIterator>> children;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        children.push_back(
            std::make_unique<CountedIterator>(comparator_, entries[index], reads[index]));
    }
    const auto merged = NewMergingIterator(comparator_, std::move(children));
    std::ranges::fill(reads, ChildReads{});
    ASSERT_TRUE(merged->SeekToFirst().has_value());
    EXPECT_EQ(reads, (std::vector<ChildReads>{{1, 1}, {1, 1}, {1, 0}}));
    const auto before = reads;
    for (int query = 0; query < 4; ++query) {
        EXPECT_EQ(Describe(*merged), "a@1=a");
    }
    EXPECT_EQ(reads, before);

    EXPECT_EQ(After(merged->Next(), *merged), "b@1=b");
    EXPECT_EQ(reads, (std::vector<ChildReads>{{2, 2}, {1, 1}, {1, 0}}));
    EXPECT_EQ(After(merged->Next(), *merged), long_key + "@1=long");
    EXPECT_EQ(reads, (std::vector<ChildReads>{{2, 2}, {2, 2}, {1, 0}}));
    EXPECT_EQ(After(merged->Prev(), *merged), "b@1=b");
}

TEST_F(MergingIteratorTest, ReturnsASingleChildWithoutAnotherIteratorLayer) {
    auto child = std::make_unique<ScriptedIterator>(
        comparator_, std::vector<ScriptedEntry>{Entry("a", 1, "value")});
    ASSERT_TRUE(child->SeekToFirst().has_value());
    const InternalIterator* original = child.get();
    std::vector<std::unique_ptr<InternalIterator>> children;
    children.push_back(std::move(child));

    const auto merged = NewMergingIterator(comparator_, std::move(children));

    EXPECT_EQ(merged.get(), original);
    EXPECT_EQ(Describe(*merged), "a@1=value");
    EXPECT_EQ(After(merged->SeekToFirst(), *merged), "a@1=value");
}

std::unique_ptr<InternalIterator> RecordedMerge(const InternalKeyComparator& comparator,
                                                const std::shared_ptr<MoveScript>& script,
                                                std::vector<std::string>& moves) {
    const std::vector<std::vector<ScriptedEntry>> entries{
        {Entry("a", 1, "first"), Entry("b", 1, "first"), Entry("d", 1, "first")},
        {Entry("b", 1, "second"), Entry("c", 1, "second"), Entry("e", 1, "second")},
        {},
    };
    std::vector<std::unique_ptr<InternalIterator>> children;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        children.push_back(std::make_unique<RecordingIterator>(comparator, entries[index], script,
                                                               std::to_string(index), moves));
    }
    return NewMergingIterator(comparator, std::move(children));
}

TEST_F(MergingIteratorTest, DirectionTransitionsPreserveExactChildMoveOrder) {
    auto script = std::make_shared<MoveScript>();
    std::vector<std::string> moves;
    auto merged = RecordedMerge(comparator_, script, moves);
    EXPECT_EQ(After(merged->SeekToLast(), *merged), "e@1=second");
    EXPECT_EQ(After(merged->Prev(), *merged), "d@1=first");
    EXPECT_EQ(After(merged->Prev(), *merged), "c@1=second");
    EXPECT_EQ(After(merged->Prev(), *merged), "b@1=second");
    moves.clear();

    EXPECT_EQ(After(merged->Next(), *merged), "c@1=second");
    EXPECT_EQ(moves, (std::vector<std::string>{"0:seek", "0:next", "2:seek", "1:next"}));
    moves.clear();
    EXPECT_EQ(After(merged->Prev(), *merged), "b@1=second");
    EXPECT_EQ(moves, (std::vector<std::string>{"0:seek", "0:prev", "2:seek", "2:last", "1:prev"}));
}

TEST_F(MergingIteratorTest, FailedDirectionTransitionStopsBeforeEveryLaterChildMove) {
    for (bool forward : {false, true}) {
        const std::vector<std::string> expected =
            forward ? std::vector<std::string>{"0:seek", "0:next", "2:seek", "1:next"}
                    : std::vector<std::string>{"0:seek", "0:prev", "2:seek", "2:last", "1:prev"};
        for (std::size_t failing = 0; failing < expected.size(); ++failing) {
            SCOPED_TRACE(forward);
            SCOPED_TRACE(failing);
            auto script = std::make_shared<MoveScript>();
            std::vector<std::string> moves;
            auto merged = RecordedMerge(comparator_, script, moves);
            if (forward) {
                ASSERT_TRUE(merged->SeekToLast().has_value());
                ASSERT_TRUE(merged->Prev().has_value());
                ASSERT_TRUE(merged->Prev().has_value());
                ASSERT_TRUE(merged->Prev().has_value());
            } else {
                ASSERT_TRUE(merged->Seek(Key("c", 1)).has_value());
            }
            moves.clear();
            script->fail_at = script->moves + static_cast<int>(failing) + 1;

            const Status failed = forward ? merged->Next() : merged->Prev();

            ASSERT_FALSE(failed.has_value());
            EXPECT_EQ(failed.error().code(), ErrorCode::Io);
            EXPECT_EQ(failed.error().message(), "injected failure");
            EXPECT_FALSE(merged->valid());
            EXPECT_EQ(moves, std::vector<std::string>(
                                 expected.begin(),
                                 expected.begin() + static_cast<std::ptrdiff_t>(failing + 1)));
            EXPECT_EQ(After(merged->SeekToFirst(), *merged), "a@1=first");
        }
    }
}

TEST_F(MergingIteratorTest, MergesChildrenInOrder) {
    const auto merged = Merge({{Entry("a", 1, "a"), Entry("d", 1, "d"), Entry("g", 1, "g")},
                               {Entry("b", 1, "b"), Entry("e", 1, "e")},
                               {},
                               {Entry("c", 2, "c2"), Entry("c", 1, "c1"), Entry("f", 1, "f")}});
    const std::vector<std::string> expected{"a@1=a", "b@1=b", "c@2=c2", "c@1=c1",
                                            "d@1=d", "e@1=e", "f@1=f",  "g@1=g"};

    EXPECT_EQ(ScanForward(*merged), expected);
    EXPECT_EQ(ScanBackward(*merged), expected);
    EXPECT_EQ(After(merged->Seek(Key("c", 1)), *merged), "c@1=c1");
    EXPECT_EQ(After(merged->Seek(Key("c", 5)), *merged), "c@2=c2");
    EXPECT_EQ(After(merged->Seek(Key("dd", 5)), *merged), "e@1=e");
    EXPECT_EQ(After(merged->Seek(Key("h", 5)), *merged), "<end>");
}

TEST_F(MergingIteratorTest, HasNoEntriesWithoutChildrenOrEntries) {
    const auto none = NewMergingIterator(comparator_, {});
    EXPECT_EQ(After(none->SeekToFirst(), *none), "<end>");
    EXPECT_EQ(After(none->SeekToLast(), *none), "<end>");
    EXPECT_EQ(After(none->Seek(Key("a", 1)), *none), "<end>");

    const auto empty = Merge({{}, {}});
    EXPECT_TRUE(ScanForward(*empty).empty());
    EXPECT_TRUE(ScanBackward(*empty).empty());
}

TEST_F(MergingIteratorTest, OrdersEqualKeysByChild) {
    const auto merged = Merge({{Entry("a", 1, "first"), Entry("b", 1, "first")},
                               {Entry("b", 1, "second"), Entry("c", 1, "second")}});

    EXPECT_EQ(ScanForward(*merged),
              (std::vector<std::string>{"a@1=first", "b@1=first", "b@1=second", "c@1=second"}));
    // Moving backward yields the last child's entry first, so it retraces the
    // forward order.
    EXPECT_EQ(ScanBackward(*merged),
              (std::vector<std::string>{"a@1=first", "b@1=first", "b@1=second", "c@1=second"}));

    // Changing direction moves the other children past the current key, so
    // their equal entries are passed over instead of being replayed.
    EXPECT_EQ(After(merged->SeekToLast(), *merged), "c@1=second");
    EXPECT_EQ(After(merged->Prev(), *merged), "b@1=second");
    EXPECT_EQ(After(merged->Prev(), *merged), "b@1=first");
    EXPECT_EQ(After(merged->Next(), *merged), "c@1=second");
    EXPECT_EQ(After(merged->Seek(Key("b", 1)), *merged), "b@1=first");
    EXPECT_EQ(After(merged->Next(), *merged), "b@1=second");
    EXPECT_EQ(After(merged->Prev(), *merged), "a@1=first");
}

TEST_F(MergingIteratorTest, ChangesDirectionAtEveryPosition) {
    std::mt19937_64 random(0x4e7'2026);
    const auto below = [&](std::uint64_t bound) {
        return std::uniform_int_distribution<std::uint64_t>(0, bound - 1)(random);
    };
    for (int round = 0; round < 20; ++round) {
        SCOPED_TRACE(round);
        // Unique keys spread over the children.
        std::vector<std::vector<ScriptedEntry>> children(1 + below(5));
        // Compares numbers rather than encoded keys, whose comparison GCC's
        // -Wstringop-overread misreads at -O3.
        std::set<std::pair<std::uint64_t, SequenceNumber>> unique;
        std::vector<std::vector<std::byte>> keys;
        for (std::uint64_t count = below(40); count > 0; --count) {
            const std::uint64_t key_number = below(30);
            const SequenceNumber sequence = 1 + below(20);
            if (!unique.emplace(key_number, sequence).second) {
                continue;
            }
            const std::string user_key = "k" + std::to_string(key_number);
            keys.push_back(Key(user_key, sequence));
            children[below(children.size())].push_back(Entry(user_key, sequence, user_key));
        }
        const auto less = [this](const auto& left, const auto& right) {
            return comparator_.Compare(left, right) < 0;
        };
        std::ranges::sort(keys, less);
        std::vector<std::unique_ptr<InternalIterator>> iterators;
        for (const std::vector<ScriptedEntry>& entries : children) {
            iterators.push_back(std::make_unique<ScriptedIterator>(comparator_, entries));
        }
        const auto merged = NewMergingIterator(comparator_, std::move(iterators));
        const std::vector<std::string> model = ScanForward(*merged);
        ASSERT_EQ(model.size(), keys.size());
        ASSERT_EQ(ScanBackward(*merged), model);

        // A random walk that changes direction often.
        std::optional<std::size_t> position;
        for (int step = 0; step < 300; ++step) {
            const std::uint64_t operation = below(position.has_value() ? 5 : 3);
            Status moved;
            if (operation == 0) {
                moved = merged->SeekToFirst();
                position = model.empty() ? std::nullopt : std::optional<std::size_t>(0);
            } else if (operation == 1) {
                moved = merged->SeekToLast();
                position = model.empty() ? std::nullopt : std::optional(model.size() - 1);
            } else if (operation == 2) {
                const std::string user_key = "k" + std::to_string(below(32));
                const std::vector<std::byte> target = Key(user_key, 1 + below(22));
                moved = merged->Seek(target);
                const auto found = std::ranges::lower_bound(keys, target, less);
                position = found == keys.end()
                               ? std::nullopt
                               : std::optional<std::size_t>(std::distance(keys.begin(), found));
            } else if (operation == 3) {
                moved = merged->Next();
                position =
                    *position + 1 == model.size() ? std::nullopt : std::optional(*position + 1);
            } else {
                moved = merged->Prev();
                position = *position == 0 ? std::nullopt : std::optional(*position - 1);
            }
            ASSERT_TRUE(moved.has_value());
            ASSERT_EQ(Describe(*merged), position.has_value() ? model[*position] : "<end>");
        }
    }
}

TEST_F(MergingIteratorTest, FailsWhilePassingAnEqualKey) {
    const auto script = std::make_shared<MoveScript>();
    const auto merged = Merge({{Entry("b", 1, "first")}, {Entry("b", 1, "second")}}, script);
    EXPECT_EQ(After(merged->SeekToLast(), *merged), "b@1=second");
    EXPECT_EQ(After(merged->Prev(), *merged), "b@1=first");
    // Changing direction seeks the other child to the key and then moves it past
    // its equal entry, which fails.
    script->fail_at = script->moves + 2;

    const Status failed = merged->Next();

    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().message(), "injected failure");
    EXPECT_FALSE(merged->valid());
}

TEST_F(MergingIteratorTest, FailsWithAnyChildMove) {
    const auto run = [&](const std::shared_ptr<MoveScript>& script) {
        const auto merged = Merge({{Entry("a", 1, "a"), Entry("c", 1, "c"), Entry("e", 1, "e")},
                                   {Entry("b", 1, "b"), Entry("d", 1, "d")}},
                                  script);
        // Moves in both directions and direction changes, with seeks.
        std::vector<std::string> positions;
        for (const auto& move : std::vector<Status (*)(InternalIterator&)>{
                 [](InternalIterator& it) { return it.SeekToFirst(); },
                 [](InternalIterator& it) { return it.Next(); },
                 [](InternalIterator& it) { return it.Prev(); },
                 [](InternalIterator& it) { return it.SeekToLast(); },
                 [](InternalIterator& it) { return it.Prev(); },
                 [](InternalIterator& it) { return it.Next(); },
                 [](InternalIterator& it) { return it.Seek(Key("c", 1)); }}) {
            Status moved;
            try {
                moved = move(*merged);
            } catch (const std::runtime_error& error) {
                EXPECT_STREQ(error.what(), "injected exception");
                EXPECT_FALSE(merged->valid());
                script->throw_at.reset();
                EXPECT_EQ(After(merged->SeekToFirst(), *merged), "a@1=a");
                return positions;
            }
            if (!moved.has_value()) {
                EXPECT_EQ(moved.error().message(), "injected failure");
                EXPECT_FALSE(merged->valid());
                // The next seek starts over.
                EXPECT_EQ(After(merged->SeekToFirst(), *merged), "a@1=a");
                return positions;
            }
            positions.push_back(Describe(*merged));
        }
        return positions;
    };

    const auto reference = std::make_shared<MoveScript>();
    EXPECT_EQ(run(reference), (std::vector<std::string>{"a@1=a", "b@1=b", "a@1=a", "e@1=e", "d@1=d",
                                                        "e@1=e", "c@1=c"}));
    for (int failing = 1; failing <= reference->moves; ++failing) {
        SCOPED_TRACE(failing);
        for (const bool throwing : {false, true}) {
            SCOPED_TRACE(throwing);
            const auto script = std::make_shared<MoveScript>();
            if (throwing) {
                script->throw_at = failing;
            } else {
                script->fail_at = failing;
            }
            EXPECT_LT(run(script).size(), 7U);
        }
    }
}

// Writes tables through an in-memory file system and reads them through a
// table cache that caches nothing, so that every table a read reaches is
// opened.
class TablesTest : public testing::Test {
protected:
    FileMetadata WriteTable(std::uint64_t number,
                            std::initializer_list<std::pair<std::string_view, SequenceNumber>> keys,
                            ValueKind kind = ValueKind::Value) {
        MemTable memtable(BytewiseComparator());
        for (const auto& [user_key, sequence] : keys) {
            memtable.Add(sequence, kind, AsBytes(user_key), AsBytes(user_key));
        }
        TableCache cache(file_system_, directory_, comparator_, InternalTableOptions(), 0);
        TableBuilderOptions options;
        options.block_size = 1;
        auto built =
            BuildTable(file_system_, directory_, comparator_, options, cache, memtable, number);
        EXPECT_TRUE(built.has_value() && built->has_value());
        return std::move(built).value().value();
    }

    FileMetadata WriteRawTable(std::uint64_t number, std::vector<std::byte> contents,
                               std::string_view smallest, std::string_view largest) {
        const std::uint64_t file_size = contents.size();
        file_system_.Write(TableFileName(directory_, number), std::move(contents));
        return FileMetadata{
            .number = number,
            .file_size = file_size,
            .smallest = InternalKey::Create(AsBytes(smallest), 1, ValueKind::Value).value(),
            .largest = InternalKey::Create(AsBytes(largest), 1, ValueKind::Value).value(),
        };
    }

    std::shared_ptr<const Version> MakeVersion(
        std::initializer_list<std::pair<std::uint32_t, FileMetadata>> files) {
        VersionEdit edit;
        for (const auto& [level, file] : files) {
            EXPECT_TRUE(edit.AddFile(level, file).has_value());
        }
        VersionBuilder builder(comparator_, Version());
        EXPECT_TRUE(builder.Apply(edit).has_value());
        return std::make_shared<const Version>(builder.Build().value());
    }

    std::unique_ptr<InternalIterator> Level(const std::shared_ptr<const Version>& version,
                                            std::uint32_t level) {
        return NewLevelIterator(version, version->files(level), cache_, comparator_, {});
    }

    // The table files that were opened since `start`, in order.
    std::vector<std::uint64_t> OpenedSince(std::size_t start) const {
        std::vector<std::uint64_t> numbers;
        const std::vector<std::string>& operations = file_system_.operations();
        for (std::size_t index = start; index < operations.size(); ++index) {
            constexpr std::string_view Opened = "open_random_access ";
            if (operations[index].starts_with(Opened)) {
                numbers.push_back(
                    ParseFileName(operations[index].substr(Opened.size())).value().number);
            }
        }
        return numbers;
    }

    std::size_t Now() const { return file_system_.operations().size(); }

    MemoryFileSystem file_system_;
    const std::filesystem::path directory_ = std::filesystem::path("db");
    InternalKeyComparator comparator_{BytewiseComparator()};
    TableCache cache_{file_system_, directory_, comparator_, InternalTableOptions(), 0};
};

using LevelIteratorTest = TablesTest;

TEST_F(LevelIteratorTest, ReadsFilesInBothDirections) {
    const auto version = MakeVersion({{1, WriteTable(10, {{"a", 1}, {"b", 1}})},
                                      {1, WriteTable(11, {{"c", 1}})},
                                      {1, WriteTable(12, {{"d", 2}, {"d", 1}, {"e", 1}})}});
    const auto level = Level(version, 1);
    const std::vector<std::string> expected{"a@1=a", "b@1=b", "c@1=c", "d@2=d", "d@1=d", "e@1=e"};

    std::size_t start = Now();
    EXPECT_EQ(ScanForward(*level), expected);
    EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{10, 11, 12}));
    start = Now();
    EXPECT_EQ(ScanBackward(*level), expected);
    EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{12, 11, 10}));

    const auto none = NewLevelIterator(version, version->files(2), cache_, comparator_, {});
    EXPECT_EQ(After(none->SeekToFirst(), *none), "<end>");
    EXPECT_EQ(After(none->SeekToLast(), *none), "<end>");
    EXPECT_EQ(After(none->Seek(Key("a", 1)), *none), "<end>");
}

TEST_F(LevelIteratorTest, SeeksInTheFileThatMayHoldTheTarget) {
    const auto version = MakeVersion(
        {{1, WriteTable(10, {{"b", 1}, {"d", 1}})}, {1, WriteTable(11, {{"f", 2}, {"h", 1}})}});
    const auto level = Level(version, 1);

    // A seek into the file that is already open does not look it up again.
    for (const auto& [target, expected, opened] :
         std::vector<std::tuple<std::vector<std::byte>, std::string, std::vector<std::uint64_t>>>{
             {Key("a", 1), "b@1=b", {10}},
             {Key("c", 1), "d@1=d", {}},
             {Key("d", 1), "d@1=d", {}},
             {Key("e", 1), "f@2=f", {11}},
             {Key("f", 1), "h@1=h", {}},
             {Key("h", 1), "h@1=h", {}},
             {Key("i", 1), "<end>", {}}}) {
        SCOPED_TRACE(expected);
        const std::size_t start = Now();
        EXPECT_EQ(After(level->Seek(target), *level), expected);
        EXPECT_EQ(OpenedSince(start), opened);
    }

    // Seeks within the open file reuse it, and moving between files opens them.
    std::size_t start = Now();
    EXPECT_EQ(After(level->Seek(Key("b", 1)), *level), "b@1=b");
    EXPECT_EQ(After(level->Seek(Key("c", 1)), *level), "d@1=d");
    EXPECT_EQ(After(level->SeekToFirst(), *level), "b@1=b");
    EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{10}));
    start = Now();
    EXPECT_EQ(After(level->Next(), *level), "d@1=d");
    EXPECT_EQ(After(level->Next(), *level), "f@2=f");
    EXPECT_EQ(After(level->Prev(), *level), "d@1=d");
    EXPECT_EQ(After(level->Prev(), *level), "b@1=b");
    EXPECT_EQ(After(level->Prev(), *level), "<end>");
    EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{11, 10}));
}

TEST_F(LevelIteratorTest, ContinuesAfterATablesLastEntry) {
    // The recorded largest keys follow the tables' last entries.
    FileMetadata first = WriteTable(10, {{"b", 1}});
    first.largest = InternalKey::Create(AsBytes("e"), 1, ValueKind::Value).value();
    FileMetadata second = WriteTable(11, {{"f", 1}});
    second.largest = InternalKey::Create(AsBytes("x"), 1, ValueKind::Value).value();
    const auto version = MakeVersion({{1, first}, {1, second}});
    const auto level = Level(version, 1);

    const std::size_t start = Now();
    EXPECT_EQ(After(level->Seek(Key("c", 1)), *level), "f@1=f");
    EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{10, 11}));
    EXPECT_EQ(After(level->Seek(Key("g", 1)), *level), "<end>");
}

TEST_F(LevelIteratorTest, RejectsEmptyTables) {
    std::vector<std::byte> empty_table;
    {
        class VectorFile final : public WritableFile {
        public:
            explicit VectorFile(std::vector<std::byte>& data) : data_(data) {}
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
        TableBuilder builder(std::make_unique<VectorFile>(empty_table), comparator_, {});
        ASSERT_TRUE(builder.Finish().has_value());
    }
    file_system_.Write(TableFileName(directory_, 11), empty_table);
    const FileMetadata before = WriteTable(10, {{"a", 1}});
    FileMetadata empty = WriteTable(99, {{"c", 1}});
    empty.number = 11;
    empty.file_size = empty_table.size();
    const FileMetadata after = WriteTable(12, {{"e", 1}});
    const auto version = MakeVersion({{1, before}, {1, empty}, {1, after}});
    const auto level = Level(version, 1);

    const auto expect_corruption = [&](const Status& moved) {
        ASSERT_FALSE(moved.has_value());
        EXPECT_EQ(moved.error().code(), ErrorCode::Corruption) << moved.error().ToString();
        EXPECT_FALSE(level->valid());
    };
    expect_corruption(level->Seek(Key("c", 1)));
    ASSERT_EQ(After(level->SeekToFirst(), *level), "a@1=a");
    expect_corruption(level->Next());
    ASSERT_EQ(After(level->SeekToLast(), *level), "e@1=e");
    expect_corruption(level->Prev());

    const auto only =
        NewLevelIterator(version, version->files(1).subspan(1, 1), cache_, comparator_, {});
    const auto expect_only_corruption = [&](const Status& moved) {
        ASSERT_FALSE(moved.has_value());
        EXPECT_EQ(moved.error().code(), ErrorCode::Corruption);
    };
    expect_only_corruption(only->SeekToFirst());
    expect_only_corruption(only->SeekToLast());
}

TEST_F(LevelIteratorTest, PropagatesLazyTableCorruptionThroughEveryIteratorLayer) {
    std::vector<std::byte> entries;
    const std::vector<std::byte> corrupt_key = Key("b", 1);
    test_support::AppendBlockEntry(entries, 0, corrupt_key, AsBytes("b"));
    entries.push_back(std::byte{0x80});
    const std::vector<std::byte> data = test_support::AddRestarts(std::move(entries), {0});
    const FileMetadata corrupt =
        WriteRawTable(11, test_support::AssembleSingleDataBlockTable(data, Key("c", 1)), "b", "c");
    const auto version = MakeVersion(
        {{1, WriteTable(10, {{"a", 1}})}, {1, corrupt}, {1, WriteTable(12, {{"d", 1}})}});
    const auto expect_corruption = [](const Status& status, const auto& iterator) {
        ASSERT_FALSE(status.has_value());
        EXPECT_EQ(status.error().code(), ErrorCode::Corruption) << status.error().ToString();
        EXPECT_FALSE(iterator.valid());
    };

    const auto level = Level(version, 1);
    EXPECT_EQ(After(level->Seek(Key("b", MaxSequenceNumber)), *level), "b@1=b");
    expect_corruption(level->Next(), *level);
    EXPECT_EQ(After(level->SeekToFirst(), *level), "a@1=a");
    expect_corruption(level->Seek(Key("c", 1)), *level);
    EXPECT_EQ(After(level->Seek(Key("d", MaxSequenceNumber)), *level), "d@1=d");

    std::vector<std::unique_ptr<InternalIterator>> children;
    children.push_back(Level(version, 1));
    children.push_back(
        std::make_unique<ScriptedIterator>(comparator_, std::vector{Entry("x", 1, "x")}));
    const auto merged = NewMergingIterator(comparator_, std::move(children));
    EXPECT_EQ(After(merged->Seek(Key("b", MaxSequenceNumber)), *merged), "b@1=b");
    expect_corruption(merged->Next(), *merged);
    EXPECT_EQ(After(merged->SeekToFirst(), *merged), "a@1=a");

    DbIterator database(Level(version, 1), BytewiseComparator(), MaxSequenceNumber);
    EXPECT_TRUE(database.Seek(AsBytes("b")).has_value());
    ASSERT_TRUE(database.valid());
    EXPECT_EQ(AsStringView(database.key()), "b");
    expect_corruption(database.Next(), database);
    EXPECT_TRUE(database.Seek(AsBytes("d")).has_value());
    ASSERT_TRUE(database.valid());
    EXPECT_EQ(AsStringView(database.key()), "d");
}

TEST_F(LevelIteratorTest, ReportsTableErrors) {
    FileMetadata missing = WriteTable(10, {{"a", 1}});
    missing.number = 13;
    const auto with_missing =
        MakeVersion({{1, missing}, {1, WriteTable(11, {{"c", 1}, {"d", 1}})}});
    const auto level = Level(with_missing, 1);
    const Status not_found = level->SeekToFirst();
    ASSERT_FALSE(not_found.has_value());
    EXPECT_EQ(not_found.error().code(), ErrorCode::NotFound);
    EXPECT_FALSE(level->valid());
    EXPECT_EQ(After(level->SeekToLast(), *level), "d@1=d");
}

TEST_F(LevelIteratorTest, FailsWithAnyFileOperation) {
    FileMetadata middle = WriteTable(21, {{"o", 1}, {"p", 1}});
    // The recorded largest key follows the last entry, so a seek for q@9 passes
    // that entry and probes the table's first entry.
    middle.largest = InternalKey::Create(AsBytes("q"), 5, ValueKind::Value).value();
    const auto version = MakeVersion(
        {{1, WriteTable(20, {{"m", 1}, {"n", 1}})}, {1, middle}, {1, WriteTable(22, {{"s", 1}})}});
    const auto level = Level(version, 1);
    struct Case {
        std::string name;
        // Positions the iterator before the move; nothing if it starts fresh.
        std::optional<std::vector<std::byte>> start;
        Status (*move)(InternalIterator&);
        std::string expected;
    };
    const std::vector<Case> cases{
        {"first", std::nullopt, [](InternalIterator& it) { return it.SeekToFirst(); }, "m@1=m"},
        {"last", std::nullopt, [](InternalIterator& it) { return it.SeekToLast(); }, "s@1=s"},
        {"seek", std::nullopt, [](InternalIterator& it) { return it.Seek(Key("p", 1)); }, "p@1=p"},
        {"next in a file", Key("m", 1), [](InternalIterator& it) { return it.Next(); }, "n@1=n"},
        {"next to a file", Key("n", 1), [](InternalIterator& it) { return it.Next(); }, "o@1=o"},
        {"prev in a file", Key("p", 1), [](InternalIterator& it) { return it.Prev(); }, "o@1=o"},
        {"prev to a file", Key("o", 1), [](InternalIterator& it) { return it.Prev(); }, "n@1=n"},
        {"seek in the open file", Key("o", 1),
         [](InternalIterator& it) { return it.Seek(Key("p", 1)); }, "p@1=p"},
        {"seek past a table", Key("o", 1),
         [](InternalIterator& it) { return it.Seek(Key("q", 9)); }, "s@1=s"},
    };
    for (const Case& test : cases) {
        SCOPED_TRACE(test.name);
        const auto prepare = [&] {
            if (test.start.has_value()) {
                ASSERT_TRUE(level->Seek(*test.start).has_value());
                ASSERT_TRUE(level->valid());
            } else {
                // Leaves the iterator without an open table.
                ASSERT_TRUE(level->Seek(Key("zz", 1)).has_value());
            }
        };
        prepare();
        const std::size_t start = Now();
        ASSERT_EQ(After(test.move(*level), *level), test.expected);
        const std::size_t count = Now() - start;
        ASSERT_GT(count, 0U);
        for (std::size_t failing = 0; failing < count; ++failing) {
            SCOPED_TRACE(failing);
            prepare();
            file_system_.FailOperation(Now() + failing, Error::Io("injected failure"));
            const Status failed = test.move(*level);
            ASSERT_FALSE(failed.has_value());
            EXPECT_EQ(failed.error().message(), "injected failure");
            EXPECT_FALSE(level->valid());
        }
    }
}

TEST_F(LevelIteratorTest, HoldsItsVersion) {
    auto version = MakeVersion({{1, WriteTable(10, {{"a", 1}})}});
    const std::weak_ptr<const Version> held = version;
    const auto level = NewLevelIterator(version, version->files(1), cache_, comparator_, {});
    version.reset();

    EXPECT_FALSE(held.expired());
    EXPECT_EQ(After(level->SeekToFirst(), *level), "a@1=a");
}

TEST(MemTableIteratorTest, ReadsAndHoldsTheMemtable) {
    auto memtable = std::make_shared<MemTable>(BytewiseComparator());
    memtable->Add(2, ValueKind::Value, AsBytes("b"), AsBytes("b"));
    memtable->Add(1, ValueKind::Value, AsBytes("a"), AsBytes("a"));
    memtable->Add(3, ValueKind::Deletion, AsBytes("c"), {});
    const std::weak_ptr<const MemTable> held = memtable;
    const auto iterator = NewMemTableIterator(std::move(memtable));

    EXPECT_FALSE(held.expired());
    EXPECT_EQ(ScanForward(*iterator), (std::vector<std::string>{"a@1=a", "b@2=b", "c@3="}));
    EXPECT_EQ(ScanBackward(*iterator), (std::vector<std::string>{"a@1=a", "b@2=b", "c@3="}));
    EXPECT_EQ(After(iterator->Seek(Key("b", 5)), *iterator), "b@2=b");
    EXPECT_EQ(After(iterator->Seek(Key("b", 1)), *iterator), "c@3=");
}

using InternalIteratorTest = TablesTest;

TEST_F(InternalIteratorTest, AppendingEmptyLevelsPreservesExistingChildren) {
    const auto version = MakeVersion({});
    auto memtable = std::make_shared<MemTable>(BytewiseComparator());
    memtable->Add(1, ValueKind::Value, AsBytes("a"), AsBytes("a"));
    std::vector<std::unique_ptr<InternalIterator>> children;
    children.push_back(NewMemTableIterator(std::move(memtable)));
    const InternalIterator* const first = children.front().get();
    const std::size_t start = Now();

    AppendLevelIterators(version, 0, version->files(0), cache_, comparator_, {}, children);
    AppendLevelIterators(version, 1, version->files(1), cache_, comparator_, {}, children);

    EXPECT_EQ(Now(), start);
    ASSERT_EQ(children.size(), 1U);
    EXPECT_EQ(children.front().get(), first);
    EXPECT_EQ(ScanForward(*children.front()), (std::vector<std::string>{"a@1=a"}));
}

TEST_F(InternalIteratorTest, AppendsL0FilesIndividuallyAndDeeperFilesAsOneRun) {
    const auto version = MakeVersion({{0, WriteTable(12, {{"b", 11}, {"z", 12}})},
                                      {0, WriteTable(13, {{"c", 13}})},
                                      {1, WriteTable(10, {{"a", 5}, {"c", 6}})},
                                      {1, WriteTable(11, {{"d", 7}})}});
    auto memtable = std::make_shared<MemTable>(BytewiseComparator());
    memtable->Add(20, ValueKind::Value, AsBytes("m"), AsBytes("m"));
    std::vector<std::unique_ptr<InternalIterator>> children;
    children.push_back(NewMemTableIterator(std::move(memtable)));
    const InternalIterator* const first = children.front().get();
    const std::size_t start = Now();

    AppendLevelIterators(version, 0, version->files(0), cache_, comparator_, {}, children);
    ASSERT_EQ(children.size(), 3U);
    AppendLevelIterators(version, 1, version->files(1), cache_, comparator_, {}, children);

    EXPECT_EQ(Now(), start);
    ASSERT_EQ(children.size(), 4U);
    EXPECT_EQ(children.front().get(), first);
    for (std::size_t index = 0; index < version->files(0).size(); ++index) {
        ASSERT_TRUE(children[index + 1]->SeekToFirst().has_value());
        ASSERT_TRUE(children[index + 1]->valid());
        EXPECT_EQ(comparator_.Compare(children[index + 1]->key(),
                                      version->files(0)[index]->smallest.encoded()),
                  0);
    }
    EXPECT_EQ(ScanForward(*children.back()), (std::vector<std::string>{"a@5=a", "c@6=c", "d@7=d"}));
    const auto merged = NewMergingIterator(comparator_, std::move(children));
    const std::vector<std::string> expected{"a@5=a", "b@11=b", "c@13=c", "c@6=c",
                                            "d@7=d", "m@20=m", "z@12=z"};
    EXPECT_EQ(ScanForward(*merged), expected);
    EXPECT_EQ(ScanBackward(*merged), expected);
}

TEST_F(InternalIteratorTest, AppendedRunRetainsItsVersionWithABorrowedInputList) {
    auto version = MakeVersion({{1, WriteTable(10, {{"a", 5}})}, {1, WriteTable(11, {{"c", 6}})}});
    const std::weak_ptr<const Version> held = version;
    const std::vector<Version::File> selected{version->files(1).back()};
    std::vector<std::unique_ptr<InternalIterator>> children;

    AppendLevelIterators(version, 1, selected, cache_, comparator_, {}, children);
    version.reset();

    EXPECT_FALSE(held.expired());
    ASSERT_EQ(children.size(), 1U);
    EXPECT_EQ(ScanForward(*children.front()), (std::vector<std::string>{"c@6=c"}));
    children.clear();
    EXPECT_TRUE(held.expired());
}

TEST_F(InternalIteratorTest, MergesEverySource) {
    auto memtable = std::make_shared<MemTable>(BytewiseComparator());
    memtable->Add(30, ValueKind::Value, AsBytes("m"), AsBytes("m"));
    memtable->Add(31, ValueKind::Value, AsBytes("c"), AsBytes("c"));
    auto immutable = std::make_shared<MemTable>(BytewiseComparator());
    immutable->Add(20, ValueKind::Value, AsBytes("c"), AsBytes("c"));
    const auto version = MakeVersion({{0, WriteTable(12, {{"b", 11}, {"z", 12}})},
                                      {0, WriteTable(13, {{"c", 13}})},
                                      {1, WriteTable(10, {{"a", 5}, {"c", 6}})},
                                      {1, WriteTable(11, {{"d", 7}})},
                                      {3, WriteTable(14, {{"c", 1}, {"y", 1}})}});

    const auto merged = NewInternalIterator(memtable, immutable, version, cache_, comparator_, {});
    const std::vector<std::string> expected{"a@5=a",  "b@11=b", "c@31=c", "c@20=c",
                                            "c@13=c", "c@6=c",  "c@1=c",  "d@7=d",
                                            "m@30=m", "y@1=y",  "z@12=z"};
    EXPECT_EQ(ScanForward(*merged), expected);
    EXPECT_EQ(ScanBackward(*merged), expected);
    EXPECT_EQ(After(merged->Seek(Key("c", 15)), *merged), "c@13=c");

    const auto without_immutable =
        NewInternalIterator(memtable, nullptr, version, cache_, comparator_, {});
    std::vector<std::string> fewer = expected;
    std::erase(fewer, "c@20=c");
    EXPECT_EQ(ScanForward(*without_immutable), fewer);
}

TEST_F(InternalIteratorTest, OpensNoTableWhenCreated) {
    const auto version =
        MakeVersion({{0, WriteTable(12, {{"b", 11}})}, {1, WriteTable(10, {{"a", 5}})}});
    const std::size_t start = Now();

    const auto merged = NewInternalIterator(std::make_shared<MemTable>(BytewiseComparator()),
                                            nullptr, version, cache_, comparator_, {});

    EXPECT_EQ(Now(), start);
    EXPECT_FALSE(merged->valid());
}

TEST_F(InternalIteratorTest, RangeBoundsPruneNonOverlappingL0AndSortedLevelFiles) {
    const auto version = MakeVersion({
        {0, WriteTable(10, {{"a", 1}, {"b", 1}})},
        {0, WriteTable(11, {{"d", 2}, {"f", 2}})},
        {0, WriteTable(12, {{"h", 3}, {"i", 3}})},
        {1, WriteTable(20, {{"a", 1}, {"c", 1}})},
        {1, WriteTable(21, {{"d", 1}, {"f", 1}})},
        {1, WriteTable(22, {{"g", 1}, {"i", 1}})},
    });
    auto mem = std::make_shared<MemTable>(BytewiseComparator());
    const std::span<const std::shared_ptr<const MemTable>> no_immutables;

    // [d, g): keeps L0#11 and L1#21 only; files 10, 12, 20, 22 are never opened.
    {
        const std::size_t start = Now();
        const auto it = NewInternalIterator(mem, no_immutables, version, cache_, comparator_, {},
                                            AsBytes("d"), AsBytes("g"));
        const std::vector<std::string> forward = ScanForward(*it);
        EXPECT_EQ(forward, (std::vector<std::string>{"d@2=d", "d@1=d", "f@2=f", "f@1=f"}));
        EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{11, 21}));
    }

    // Exact boundary behavior: lower=="c" includes L1#20 (largest=="c");
    // upper=="d" excludes L0#11 and L1#21 (smallest=="d").
    {
        const std::size_t start = Now();
        const auto it = NewInternalIterator(mem, no_immutables, version, cache_, comparator_, {},
                                            AsBytes("c"), AsBytes("d"));
        const std::vector<std::string> forward = ScanForward(*it);
        EXPECT_EQ(forward, (std::vector<std::string>{"a@1=a", "c@1=c"}));
        EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{20}));
    }

    // Lower bound only [g, inf) prunes lower files while keeping every upper file.
    {
        const std::size_t start = Now();
        const auto it = NewInternalIterator(mem, no_immutables, version, cache_, comparator_, {},
                                            AsBytes("g"), std::nullopt);
        const std::vector<std::string> forward = ScanForward(*it);
        EXPECT_EQ(forward, (std::vector<std::string>{"g@1=g", "h@3=h", "i@3=i", "i@1=i"}));
        EXPECT_EQ(OpenedSince(start), (std::vector<std::uint64_t>{12, 22}));
    }

    // Range past all files opens zero tables.
    {
        const std::size_t start = Now();
        const auto it = NewInternalIterator(mem, no_immutables, version, cache_, comparator_, {},
                                            AsBytes("x"), AsBytes("z"));
        EXPECT_TRUE(ScanForward(*it).empty());
        EXPECT_TRUE(OpenedSince(start).empty());
    }

    // Inverted/empty range [g, d) and [e, e) skip memtables and open zero tables.
    {
        mem->Add(9, ValueKind::Value, AsBytes("e"), AsBytes("mem-e"));
        const std::size_t start = Now();
        const auto it = NewInternalIterator(mem, no_immutables, version, cache_, comparator_, {},
                                            AsBytes("g"), AsBytes("d"));
        EXPECT_TRUE(ScanForward(*it).empty());
        EXPECT_TRUE(OpenedSince(start).empty());
        // Direct AppendLevelIterators also prunes inverted/empty ranges falling inside a file.
        std::vector<std::unique_ptr<InternalIterator>> direct_children;
        AppendLevelIterators(version, 0, version->files(0), cache_, comparator_, {},
                             direct_children, AsBytes("e"), AsBytes("e"));
        AppendLevelIterators(version, 1, version->files(1), cache_, comparator_, {},
                             direct_children, AsBytes("f"), AsBytes("e"));
        EXPECT_TRUE(direct_children.empty());
    }

    // Engaged empty ByteView{} upper bound excludes every non-empty key, while empty lower bound
    // includes all keys >= "".
    {
        const std::size_t start = Now();
        const auto empty_upper =
            NewInternalIterator(std::make_shared<MemTable>(BytewiseComparator()), no_immutables,
                                version, cache_, comparator_, {}, std::nullopt, ByteView{});
        EXPECT_TRUE(ScanForward(*empty_upper).empty());
        EXPECT_TRUE(OpenedSince(start).empty());

        const auto empty_lower =
            NewInternalIterator(std::make_shared<MemTable>(BytewiseComparator()), no_immutables,
                                version, cache_, comparator_, {}, ByteView{}, AsBytes("b"));
        EXPECT_EQ(ScanForward(*empty_lower),
                  (std::vector<std::string>{"a@1=a", "a@1=a", "b@1=b", "c@1=c"}));
    }
}

TEST_F(InternalIteratorTest, SeekPrefixPrunesNonMatchingTablesWithoutReadingBlocksAndPropagatesErrors) {
    const auto fixed4 = NewFixedPrefixExtractor(4);
    TableBuilderOptions builder_options;
    builder_options.filter_policy = BloomFilterPolicy(10);
    builder_options.filter_layout = FilterLayout::FullTable;
    builder_options.prefix_extractor = fixed4.get();

    const auto write_prefixed = [&](std::uint64_t number,
                                    std::initializer_list<std::pair<std::string_view, SequenceNumber>>
                                        entries) {
        MemTable memtable(BytewiseComparator());
        for (const auto& [user_key, seq] : entries) {
            memtable.Add(seq, ValueKind::Value, AsBytes(user_key), AsBytes(user_key));
        }
        TableCache build_cache(file_system_, directory_, comparator_,
                               {.filter_policy = BloomFilterPolicy(10),
                                .prefix_extractor = fixed4.get()},
                               16);
        auto built = BuildTable(file_system_, directory_, comparator_, builder_options, build_cache,
                                memtable, number);
        EXPECT_TRUE(built.has_value());
        EXPECT_TRUE(built->has_value());
        return std::move(**built);
    };

    // L0#30 has p001 + p009 (spans p005 but does NOT contain p005!).
    // L1#31 has p001 + p009 (also spans p005 without containing p005!).
    // L1#32 has p020 + p021.
    const auto version = MakeVersion({
        {0, write_prefixed(30, {{"p001_a", 5}, {"p009_a", 5}})},
        {1, write_prefixed(31, {{"p001_b", 2}, {"p009_b", 2}})},
        {1, write_prefixed(32, {{"p020_a", 2}, {"p021_a", 2}})},
    });

    BlockCache block_cache(1 << 20);
    TableOptions read_options;
    read_options.filter_policy = BloomFilterPolicy(10);
    read_options.block_cache = &block_cache;
    read_options.cache_index_and_filter_blocks = true;
    read_options.prefix_extractor = fixed4.get();
    TableCache prefix_cache(file_system_, directory_, comparator_, read_options, 16);

    // Pre-open tables so Table::Open reads are excluded from the SeekPrefix measurement.
    ASSERT_TRUE(prefix_cache.Find(30, version->files(0)[0]->file_size).has_value());
    ASSERT_TRUE(prefix_cache.Find(31, version->files(1)[0]->file_size).has_value());
    ASSERT_TRUE(prefix_cache.Find(32, version->files(1)[1]->file_size).has_value());

    auto mem = std::make_shared<MemTable>(BytewiseComparator());
    mem->Add(10, ValueKind::Value, AsBytes("p001_m"), AsBytes("mem"));
    const auto merged = NewInternalIterator(mem, nullptr, version, prefix_cache, comparator_, {});

    // 1. SeekPrefix for absent "p005" prunes BOTH L0#30 and L1#31 with ZERO file I/O
    //    (index and data blocks are never read!).
    {
        const std::size_t ops_before = Now();
        ASSERT_TRUE(merged->SeekPrefix(Key("p005_a", MaxSequenceNumber), AsBytes("p005")).has_value());
        EXPECT_FALSE(merged->valid());
        EXPECT_EQ(Now(), ops_before);
    }

    // 2. SeekPrefix past all files in LevelIterator closes cleanly.
    {
        const auto l1 = NewLevelIterator(version, version->files(1), prefix_cache, comparator_, {});
        ASSERT_TRUE(l1->SeekPrefix(Key("p999_a", MaxSequenceNumber), AsBytes("p999")).has_value());
        EXPECT_FALSE(l1->valid());
    }

    // 3. SeekPrefix for present "p001" finds memtable + L0#30 + L1#31 entries.
    {
        ASSERT_TRUE(merged->SeekPrefix(Key("p001_a", MaxSequenceNumber), AsBytes("p001")).has_value());
        ASSERT_TRUE(merged->valid());
        EXPECT_EQ(AsStringView(merged->key().first(6)), "p001_a");
    }

    // 4. Evicted index + evicted prefix filter (BlockCache(0)): SeekPrefix performs ONLY
    //    one prefix-filter read per candidate table and ZERO index-block or data-block reads,
    //    and propagates PrefixMayMatch reload failures cleanly.
    {
        FileMetadata missing = *version->files(1)[0];
        missing.number = 99;
        const auto bad_version = MakeVersion({{1, missing}});
        const auto l1 =
            NewLevelIterator(bad_version, bad_version->files(1), prefix_cache, comparator_, {});
        const Status failed = l1->SeekPrefix(Key("p001_a", MaxSequenceNumber), AsBytes("p001"));
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::NotFound);
    }
    {
        BlockCache zero_cache(0);
        TableOptions zero_opts = read_options;
        zero_opts.block_cache = &zero_cache;
        TableCache cold_cache(file_system_, directory_, comparator_, zero_opts, 16);
        ASSERT_TRUE(cold_cache.Find(30, version->files(0)[0]->file_size).has_value());
        ASSERT_TRUE(cold_cache.Find(31, version->files(1)[0]->file_size).has_value());
        const auto cold_merged =
            NewInternalIterator(mem, nullptr, version, cold_cache, comparator_, {});

        const std::size_t ops_before = Now();
        ASSERT_TRUE(
            cold_merged->SeekPrefix(Key("p005_a", MaxSequenceNumber), AsBytes("p005")).has_value());
        EXPECT_FALSE(cold_merged->valid());
        const std::vector<std::string> performed(
            file_system_.operations().begin() + static_cast<std::ptrdiff_t>(ops_before),
            file_system_.operations().end());
        EXPECT_EQ(performed, (std::vector<std::string>{"read 000030.ldb", "read 000031.ldb"}));

        // Inject I/O failure on the evicted prefix filter read of L0#30 inside PrefixMayMatch.
        file_system_.FailOperation(Now(), Error::Io("prefix filter reload failed"));
        const Status failed =
            cold_merged->SeekPrefix(Key("p005_a", MaxSequenceNumber), AsBytes("p005"));
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().message(), "prefix filter reload failed");
        EXPECT_FALSE(cold_merged->valid());
        EXPECT_EQ(file_system_.operations().back(), "read 000030.ldb");
    }

    // 5. Multi-SSTable SeekPrefix -> Next (crossing L1 file boundary) -> Prev (reviving a
    //    pruned L0 SSTable via TurnBackward) -> Next (TurnForward with total-order Seek).
    {
        const auto span_version = MakeVersion({
            {0, write_prefixed(40, {{"p001_a", 5}, {"p009_a", 5}})},
            {1, write_prefixed(41, {{"p001_b", 2}, {"p002_a", 2}})},
            {1, write_prefixed(42, {{"p002_b", 2}, {"p009_b", 2}})},
        });
        auto empty_mem = std::make_shared<MemTable>(BytewiseComparator());
        DbIterator db_it(
            NewInternalIterator(empty_mem, nullptr, span_version, prefix_cache, comparator_, {}),
            BytewiseComparator(), MaxSequenceNumber, ReadSampling{}, std::nullopt, std::nullopt,
            fixed4.get());
        ASSERT_TRUE(db_it.Seek(AsBytes("p002_a")).has_value());
        ASSERT_TRUE(db_it.valid());
        EXPECT_EQ(AsStringView(db_it.key()), "p002_a");
        ASSERT_TRUE(db_it.Next().has_value());
        ASSERT_TRUE(db_it.valid());
        EXPECT_EQ(AsStringView(db_it.key()), "p002_b");
        ASSERT_TRUE(db_it.Prev().has_value());
        ASSERT_TRUE(db_it.valid());
        EXPECT_EQ(AsStringView(db_it.key()), "p002_a");
        ASSERT_TRUE(db_it.Next().has_value());
        ASSERT_TRUE(db_it.valid());
        EXPECT_EQ(AsStringView(db_it.key()), "p002_b");
        ASSERT_TRUE(db_it.Next().has_value());
        EXPECT_FALSE(db_it.valid());
        ASSERT_TRUE(db_it.Seek(AsBytes("p002_a")).has_value());
        ASSERT_TRUE(db_it.Prev().has_value());
        EXPECT_FALSE(db_it.valid());
    }
}

}  // namespace
}  // namespace modern_leveldb
