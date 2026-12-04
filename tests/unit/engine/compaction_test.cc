#include "engine/compaction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "engine/build_table.h"
#include "engine/compaction_picker.h"
#include "engine/internal_iterator.h"
#include "engine/rate_limiter.h"
#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "memory/memtable.h"
#include "metadata/filenames.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"
#include "support/manual_clock.h"
#include "support/memory_file_system.h"
#include "support/scripted_iterator.h"
#include "support/table_file.h"
#include "table/table.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;
using test_support::MoveScript;
using test_support::ScriptedEntry;
using test_support::ScriptedIterator;

constexpr std::uint64_t MiB = std::uint64_t{1} << 20U;
constexpr ValueKind Deleted = ValueKind::Deletion;
constexpr ValueKind Put = ValueKind::Value;

class DeeperTrackingComparator final : public Comparator {
public:
    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        if (AsStringView(left) == "zz-deeper" || AsStringView(right) == "zz-deeper") {
            ++deeper_comparisons;
        }
        return BytewiseComparator().Compare(left, right);
    }
    std::string_view Name() const noexcept override { return "test.DeeperTracking"; }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}

    mutable int deeper_comparisons = 0;
};

struct Entry {
    std::string_view key;
    SequenceNumber sequence;
    ValueKind kind = Put;
    std::string value = "v";
};

using Outputs = std::vector<std::vector<std::string>>;

InternalKey Key(std::string_view user_key, SequenceNumber sequence, ValueKind kind = Put) {
    return InternalKey::Create(AsBytes(user_key), sequence, kind).value();
}

std::vector<std::byte> Encoded(const InternalKey& key) {
    return std::vector<std::byte>(key.encoded().begin(), key.encoded().end());
}

// Describes an entry as "key@sequence=value" or "key@sequence deleted".
std::string Describe(ByteView internal_key, ByteView value, bool with_value) {
    const Result<InternalKeyView> parsed = ParseInternalKey(internal_key);
    EXPECT_TRUE(parsed.has_value());
    std::string text =
        std::string(AsStringView(parsed->user_key)) + "@" + std::to_string(parsed->sequence);
    if (parsed->kind == Deleted) {
        return text + " deleted";
    }
    return with_value ? text + "=" + std::string(AsStringView(value)) : text;
}

// The metadata of a file that the compaction never reads.
FileMetadata Metadata(std::uint64_t number, std::string_view smallest, std::string_view largest,
                      std::uint64_t size = 100, SequenceNumber largest_sequence = 1) {
    return FileMetadata{.number = number,
                        .file_size = size,
                        .smallest = Key(smallest, 100),
                        .largest = Key(largest, largest_sequence)};
}

// A database directory in memory with a table cache, and hooks that number
// outputs from 100 and count entries.
class Harness {
public:
    Harness() { options.table_options.block_size = 1; }

    FileMetadata WriteTable(std::uint64_t number, std::span<const Entry> entries) {
        MemTable memtable(BytewiseComparator());
        for (const Entry& entry : entries) {
            memtable.Add(entry.sequence, entry.kind, AsBytes(entry.key), AsBytes(entry.value));
        }
        auto built = BuildTable(file_system, directory, comparator, options.table_options, cache,
                                memtable, number);
        EXPECT_TRUE(built.has_value() && built->has_value());
        return std::move(built).value().value();
    }

    FileMetadata WriteTable(std::uint64_t number, std::initializer_list<Entry> entries) {
        return WriteTable(number, std::span<const Entry>(entries.begin(), entries.size()));
    }

    FileMetadata WriteRawTable(std::uint64_t number, std::vector<std::byte> contents,
                               std::string_view smallest, std::string_view largest) {
        const std::uint64_t file_size = contents.size();
        file_system.Write(TableFileName(directory, number), std::move(contents));
        return FileMetadata{
            .number = number,
            .file_size = file_size,
            .smallest = Key(smallest, 1),
            .largest = Key(largest, 1),
        };
    }

    std::shared_ptr<const Version> MakeVersion(
        std::initializer_list<std::pair<std::uint32_t, FileMetadata>> files) const {
        VersionEdit edit;
        for (const auto& [level, file] : files) {
            EXPECT_TRUE(edit.AddFile(level, file).has_value());
        }
        VersionBuilder builder(comparator, Version());
        EXPECT_TRUE(builder.Apply(edit).has_value());
        Result<Version> version = builder.Build();
        EXPECT_TRUE(version.has_value());
        return std::make_shared<const Version>(version.has_value() ? std::move(*version)
                                                                   : Version());
    }

    // Compacts the version's files with the numbers at `level` and `level + 1`,
    // with every file of `level + 2` as a grandparent.
    static Compaction MakeCompaction(std::shared_ptr<const Version> version, std::uint32_t level,
                                     const std::vector<std::uint64_t>& inputs,
                                     const std::vector<std::uint64_t>& next_inputs) {
        const auto select = [&](std::uint32_t from, const std::vector<std::uint64_t>& numbers) {
            std::vector<Version::File> files;
            for (const Version::File& file : version->files(from)) {
                if (std::ranges::find(numbers, file->number) != numbers.end()) {
                    files.push_back(file);
                }
            }
            EXPECT_EQ(files.size(), numbers.size());
            return files;
        };
        std::vector<Version::File> level_inputs = select(level, inputs);
        std::vector<Version::File> next_level_inputs = select(level + 1, next_inputs);
        const std::span<const Version::File> below =
            level + 2 < NumLevels ? version->files(level + 2) : std::span<const Version::File>();
        std::vector<Version::File> grandparents(below.begin(), below.end());
        InternalKey pointer = level_inputs.back()->largest;
        return Compaction{.level = level,
                          .version = std::move(version),
                          .inputs = {std::move(level_inputs), std::move(next_level_inputs)},
                          .grandparents = std::move(grandparents),
                          .compact_pointer = std::move(pointer),
                          .output_level = level + 1};
    }

    Result<VersionEdit> Run(const Compaction& compaction, InternalIterator& input,
                            SequenceNumber smallest_snapshot = MaxSequenceNumber) {
        return RunCompaction(file_system, directory, comparator, options, cache, compaction, input,
                             smallest_snapshot, hooks);
    }

    Result<VersionEdit> RunOverTables(const Compaction& compaction,
                                      SequenceNumber smallest_snapshot = MaxSequenceNumber) {
        const std::unique_ptr<InternalIterator> input =
            NewCompactionIterator(compaction, cache, comparator);
        return Run(compaction, *input, smallest_snapshot);
    }

    // A scripted input, ordered by the comparator it is given.
    static std::unique_ptr<ScriptedIterator> Input(
        const Comparator& order, std::initializer_list<Entry> entries,
        std::shared_ptr<MoveScript> script = std::make_shared<MoveScript>()) {
        std::vector<ScriptedEntry> scripted;
        for (const Entry& entry : entries) {
            const ByteView value = AsBytes(entry.value);
            scripted.push_back(
                ScriptedEntry{.key = Encoded(Key(entry.key, entry.sequence, entry.kind)),
                              .value = std::vector<std::byte>(value.begin(), value.end())});
        }
        return std::make_unique<ScriptedIterator>(order, std::move(scripted), std::move(script));
    }

    std::unique_ptr<ScriptedIterator> Input(std::initializer_list<Entry> entries) const {
        return Input(comparator, entries);
    }

    // The entries of each output that the edit adds.
    Outputs Contents(const VersionEdit& edit, bool with_values = true) {
        Outputs outputs;
        for (const NewFile& added : edit.new_files()) {
            auto table = cache.Find(added.file.number, added.file.file_size);
            EXPECT_TRUE(table.has_value());
            std::vector<std::string> entries;
            Table::Iterator entry(**table);
            Status moved = entry.SeekToFirst();
            while (moved.has_value() && entry.valid()) {
                entries.push_back(Describe(entry.key(), entry.value(), with_values));
                moved = entry.Next();
            }
            EXPECT_TRUE(moved.has_value());
            outputs.push_back(std::move(entries));
        }
        return outputs;
    }

    std::vector<std::string> OperationsSince(std::size_t start) const {
        return std::vector<std::string>(
            file_system.operations().begin() + static_cast<std::ptrdiff_t>(start),
            file_system.operations().end());
    }

    MemoryFileSystem file_system;
    const std::filesystem::path directory = std::filesystem::path("db");
    InternalKeyComparator comparator{BytewiseComparator()};
    BlockCache blocks{std::size_t{1} << 20U};
    TableOptions table_options{.filter_policy = std::nullopt,
                               .block_cache = &blocks,
                               .block_key_format = BlockKeyFormat::Internal};
    TableCache cache{file_system, directory, comparator, table_options, 100};
    CompactionOptions options;
    std::vector<std::uint64_t> numbers;
    int entries_seen = 0;
    std::optional<int> stop_at_entry;
    CompactionHooks hooks{.new_file_number =
                              [this] {
                                  numbers.push_back(100 + std::uint64_t{numbers.size()});
                                  return numbers.back();
                              },
                          .before_entry = [this]() -> Status {
                              if (++entries_seen == stop_at_entry) {
                                  return std::unexpected(Error::Aborted("stopped"));
                              }
                              return {};
                          }};
};

TEST(CompactionTest, MergesBothLevelsIntoAVerifiedOutput) {
    Harness harness;
    const FileMetadata upper = harness.WriteTable(10, {{"a", 5, Put, "a5"}, {"c", 6, Put, "c6"}});
    const FileMetadata lower = harness.WriteTable(20, {{"a", 2, Put, "a2"}, {"b", 3, Put, "b3"}});
    const FileMetadata last = harness.WriteTable(21, {{"d", 1, Put, "d1"}});
    const Compaction compaction = Harness::MakeCompaction(
        harness.MakeVersion({{1, upper}, {2, lower}, {2, last}}), 1, {10}, {20, 21});
    const std::size_t start = harness.file_system.operations().size();

    const Result<VersionEdit> edit = harness.RunOverTables(compaction);
    const std::vector<std::string> operations = harness.OperationsSince(start);

    ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
    // Compaction reads do not fill the block cache.
    EXPECT_EQ(harness.blocks.total_charge(), 0U);
    EXPECT_EQ(edit->deleted_files(), (std::set<DeletedFile>{{.level = 1, .number = 10},
                                                            {.level = 2, .number = 20},
                                                            {.level = 2, .number = 21}}));
    ASSERT_EQ(edit->compact_pointers().size(), 1U);
    EXPECT_EQ(edit->compact_pointers()[0].level, 1U);
    EXPECT_EQ(harness.comparator.Compare(edit->compact_pointers()[0].key, Key("c", 6)), 0);
    ASSERT_EQ(edit->new_files().size(), 1U);
    const NewFile& output = edit->new_files()[0];
    EXPECT_EQ(output.level, 2U);
    EXPECT_EQ(output.file.number, 100U);
    EXPECT_EQ(harness.comparator.Compare(output.file.smallest, Key("a", 5)), 0);
    EXPECT_EQ(harness.comparator.Compare(output.file.largest, Key("d", 1)), 0);
    const auto contents = harness.file_system.Contents(harness.directory / "000100.ldb");
    ASSERT_TRUE(contents.has_value());
    EXPECT_EQ(output.file.file_size, contents->size());
    // The older version of "a" is dropped.
    EXPECT_EQ(harness.Contents(*edit), (Outputs{{"a@5=a5", "b@3=b3", "c@6=c6", "d@1=d1"}}));
    EXPECT_EQ(harness.entries_seen, 5);
    EXPECT_EQ(harness.numbers, (std::vector<std::uint64_t>{100}));

    // The output is verified, and then the directory is synced once.
    ASSERT_FALSE(operations.empty());
    EXPECT_EQ(operations.back(), "sync_directory db");
    EXPECT_EQ(std::ranges::count(operations, "sync_directory db"), 1);
    EXPECT_NE(std::ranges::find(operations, "open_random_access 000100.ldb"), operations.end());
}

TEST(CompactionTest, MergesOverlappingLevelZeroInputs) {
    Harness harness;
    const FileMetadata first = harness.WriteTable(1, {{"a", 7, Put, "a7"}, {"c", 8, Put, "c8"}});
    const FileMetadata second = harness.WriteTable(2, {{"b", 9, Put, "b9"}, {"c", 3, Put, "c3"}});
    const FileMetadata below = harness.WriteTable(10, {{"d", 1, Put, "d1"}});
    const Compaction compaction = Harness::MakeCompaction(
        harness.MakeVersion({{0, first}, {0, second}, {1, below}}), 0, {1, 2}, {10});

    const Result<VersionEdit> edit = harness.RunOverTables(compaction);

    ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
    ASSERT_EQ(edit->new_files().size(), 1U);
    EXPECT_EQ(edit->new_files()[0].level, 1U);
    EXPECT_EQ(harness.Contents(*edit), (Outputs{{"a@7=a7", "b@9=b9", "c@8=c8", "d@1=d1"}}));

    // Without next-level inputs, the level-0 inputs merge alone.
    Harness alone;
    const FileMetadata upper = alone.WriteTable(1, {{"a", 7, Put, "a7"}});
    const FileMetadata lower = alone.WriteTable(2, {{"a", 3, Put, "a3"}, {"b", 2, Put, "b2"}});
    const Result<VersionEdit> merged = alone.RunOverTables(
        Harness::MakeCompaction(alone.MakeVersion({{0, upper}, {0, lower}}), 0, {1, 2}, {}));
    ASSERT_TRUE(merged.has_value()) << merged.error().ToString();
    EXPECT_EQ(alone.Contents(*merged), (Outputs{{"a@7=a7", "b@2=b2"}}));
}

TEST(CompactionTest, IteratorUsesOnlySelectedInputsWithoutEagerIoOrCacheFilling) {
    for (const std::uint32_t level : {0U, 1U}) {
        SCOPED_TRACE(level);
        Harness harness;
        const FileMetadata selected = harness.WriteTable(1, {{"a", 7, Put, "a7"}});
        const FileMetadata excluded = harness.WriteTable(2, {{"b", 8, Put, "b8"}});
        const FileMetadata next = harness.WriteTable(10, {{"c", 3, Put, "c3"}});
        const FileMetadata excluded_next = harness.WriteTable(11, {{"d", 4, Put, "d4"}});
        const Compaction compaction =
            Harness::MakeCompaction(harness.MakeVersion({{level, selected},
                                                         {level, excluded},
                                                         {level + 1, next},
                                                         {level + 1, excluded_next}}),
                                    level, {1}, {10});
        const std::size_t start = harness.file_system.operations().size();

        const auto input = NewCompactionIterator(compaction, harness.cache, harness.comparator);

        EXPECT_EQ(harness.file_system.operations().size(), start);
        EXPECT_FALSE(input->valid());
        std::vector<std::string> forward;
        ASSERT_TRUE(input->SeekToFirst().has_value());
        while (input->valid()) {
            forward.push_back(Describe(input->key(), input->value(), true));
            ASSERT_TRUE(input->Next().has_value());
        }
        EXPECT_EQ(forward, (std::vector<std::string>{"a@7=a7", "c@3=c3"}));
        std::vector<std::string> backward;
        ASSERT_TRUE(input->SeekToLast().has_value());
        while (input->valid()) {
            backward.push_back(Describe(input->key(), input->value(), true));
            ASSERT_TRUE(input->Prev().has_value());
        }
        EXPECT_EQ(backward, (std::vector<std::string>{"c@3=c3", "a@7=a7"}));
        EXPECT_EQ(harness.blocks.total_charge(), 0U);
    }
}

TEST(CompactionTest, DropsOnlyEntriesThatNoSnapshotReads) {
    Harness harness;
    // Levels 3 and 4 hold "k4", "k7" to "k8", and "k9", so deletions of those
    // keys still hide older entries there.
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "k1", "k9")},
                                                     {2, Metadata(20, "k1", "k9")},
                                                     {3, Metadata(30, "k4", "k4")},
                                                     {3, Metadata(31, "k7", "k8")},
                                                     {4, Metadata(40, "k9", "k9")}}),
                                1, {10}, {20});
    // "k0" at 10 is visible at the snapshot, so it hides "k0" at 8.
    const auto input = harness.Input({{"k0", 12},
                                      {"k0", 10},
                                      {"k0", 8},
                                      {"k1", 20},
                                      {"k1", 15},
                                      {"k1", 9},
                                      {"k1", 8},
                                      {"k2", 12, Deleted},
                                      {"k2", 5},
                                      {"k3", 7, Deleted},
                                      {"k3", 4},
                                      {"k4", 6, Deleted},
                                      {"k4", 2},
                                      {"k5", 10, Deleted},
                                      {"k6", 9, Deleted},
                                      {"k7", 3, Deleted},
                                      {"k9", 2, Deleted}});

    const Result<VersionEdit> edit = harness.Run(compaction, *input, 10);

    ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
    EXPECT_EQ(harness.Contents(*edit),
              (Outputs{{"k0@12=v", "k0@10=v", "k1@20=v", "k1@15=v", "k1@9=v", "k2@12 deleted",
                        "k2@5=v", "k4@6 deleted", "k7@3 deleted", "k9@2 deleted"}}));
}

TEST(CompactionTest, WritesNothingWhenEveryEntryIsDropped) {
    Harness harness;
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
    const auto input = harness.Input({{"a", 7, Deleted}, {"a", 4}});

    const Result<VersionEdit> edit = harness.Run(compaction, *input);

    ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
    EXPECT_TRUE(edit->new_files().empty());
    EXPECT_EQ(edit->deleted_files(), (std::set<DeletedFile>{{.level = 1, .number = 10}}));
    EXPECT_TRUE(harness.numbers.empty());
    EXPECT_TRUE(harness.file_system.operations().empty());
}

TEST(CompactionTest, SkipsDeeperCoverageForShadowedAndSnapshotInvisibleDeletions) {
    Harness harness;
    DeeperTrackingComparator user_comparator;
    const InternalKeyComparator comparator(user_comparator);
    TableCache cache(harness.file_system, harness.directory, comparator, harness.table_options,
                     100);
    const Compaction compaction = Harness::MakeCompaction(
        harness.MakeVersion({{1, Metadata(10, "a", "z")}, {4, Metadata(40, "a", "zz-deeper")}}), 1,
        {10}, {});
    const auto input =
        Harness::Input(comparator, {{"k", 10}, {"k", 9, Deleted}, {"k", 8}, {"m", 11, Deleted}});
    user_comparator.deeper_comparisons = 0;
    const auto edit = RunCompaction(harness.file_system, harness.directory, comparator,
                                    harness.options, cache, compaction, *input, 10, harness.hooks);
    ASSERT_TRUE(edit.has_value());
    EXPECT_EQ(user_comparator.deeper_comparisons, 0);
    EXPECT_EQ(harness.Contents(*edit), (Outputs{{"k@10=v", "m@11 deleted"}}));
}

TEST(CompactionTest, OutputMetadataOwnsBoundsAfterAllSourceOwnersAreReleased) {
    std::optional<VersionEdit> result;
    std::uint64_t stored_size = 0;
    {
        Harness harness;
        const Compaction compaction = Harness::MakeCompaction(
            harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
        const auto input = harness.Input({{"a", 3}, {"z", 2}});
        auto edit = harness.Run(compaction, *input);
        ASSERT_TRUE(edit.has_value());
        const auto contents = harness.file_system.Contents(harness.directory / "000100.ldb");
        ASSERT_TRUE(contents.has_value());
        stored_size = contents->size();
        result.emplace(std::move(*edit));
    }
    ASSERT_EQ(result->new_files().size(), 1U);
    const FileMetadata& file = result->new_files()[0].file;
    EXPECT_EQ(file.number, 100U);
    EXPECT_EQ(file.file_size, stored_size);
    EXPECT_EQ(AsStringView(file.smallest.user_key()), "a");
    EXPECT_EQ(AsStringView(file.largest.user_key()), "z");
    const auto smallest = ParseInternalKey(file.smallest.encoded());
    const auto largest = ParseInternalKey(file.largest.encoded());
    ASSERT_TRUE(smallest.has_value());
    ASSERT_TRUE(largest.has_value());
    EXPECT_EQ(smallest->sequence, 3U);
    EXPECT_EQ(largest->sequence, 2U);
}

TEST(CompactionTest, EndsOutputsAtTheTargetSize) {
    Harness harness;
    // Each 1,000-byte value fills a block of about 1,026 bytes.
    harness.options.target_file_size = 2500;
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
    const std::string value(1000, 'x');
    const auto input = harness.Input({{"a", 1, Put, value},
                                      {"b", 1, Put, value},
                                      {"c", 1, Put, value},
                                      {"d", 1, Put, value},
                                      {"e", 1, Put, value},
                                      {"f", 1, Put, value},
                                      {"g", 1, Put, value}});

    const Result<VersionEdit> edit = harness.Run(compaction, *input);

    ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
    EXPECT_EQ(harness.Contents(*edit, false),
              (Outputs{{"a@1", "b@1", "c@1"}, {"d@1", "e@1", "f@1"}, {"g@1"}}));
    EXPECT_EQ(harness.numbers, (std::vector<std::uint64_t>{100, 101, 102}));
    std::vector<std::uint64_t> numbers;
    for (const NewFile& output : edit->new_files()) {
        EXPECT_EQ(output.level, 2U);
        numbers.push_back(output.file.number);
    }
    EXPECT_EQ(numbers, harness.numbers);
    EXPECT_EQ(harness.comparator.Compare(edit->new_files()[1].file.smallest, Key("d", 1)), 0);
    EXPECT_EQ(harness.comparator.Compare(edit->new_files()[1].file.largest, Key("f", 1)), 0);
}

// Runs a level-1 compaction of the entries whose grandparents in level 3 have
// the given user keys, largest sequences, and sizes in MiB, with a target file
// size of 1 MiB, and returns the user keys of each output.
Outputs SplitForGrandparents(
    std::initializer_list<std::tuple<std::string_view, SequenceNumber, std::uint64_t>> grandparents,
    std::initializer_list<Entry> entries) {
    Harness harness;
    harness.options.target_file_size = MiB;
    VersionEdit edit;
    EXPECT_TRUE(edit.AddFile(1, Metadata(10, "0", "z")).has_value());
    std::uint64_t number = 30;
    for (const auto& [key, sequence, size] : grandparents) {
        EXPECT_TRUE(
            edit.AddFile(3, Metadata(number++, key, key, size * MiB, sequence)).has_value());
    }
    VersionBuilder builder(harness.comparator, Version());
    EXPECT_TRUE(builder.Apply(edit).has_value());
    auto version = builder.Build();
    EXPECT_TRUE(version.has_value());
    const Compaction compaction =
        Harness::MakeCompaction(std::make_shared<const Version>(std::move(*version)), 1, {10}, {});
    const auto input = harness.Input(entries);
    const Result<VersionEdit> result = harness.Run(compaction, *input);
    EXPECT_TRUE(result.has_value());
    Outputs outputs;
    for (std::vector<std::string>& output : harness.Contents(*result, false)) {
        for (std::string& key : output) {
            key = key.substr(0, key.find('@'));
        }
        outputs.push_back(std::move(output));
    }
    return outputs;
}

TEST(CompactionTest, EndsOutputsEarlyForTheirGrandparents) {
    // Passing both grandparents adds 12 MiB, over ten times the target size.
    EXPECT_EQ(
        SplitForGrandparents({{"a", 1, 6}, {"b", 1, 6}}, {{"a", 9}, {"b", 9}, {"c", 9}, {"d", 9}}),
        (Outputs{{"a", "b"}, {"c", "d"}}));
    // A total at the limit does not end the output.
    EXPECT_EQ(
        SplitForGrandparents({{"a", 1, 5}, {"b", 1, 5}}, {{"a", 9}, {"b", 9}, {"c", 9}, {"d", 9}}),
        (Outputs{{"a", "b", "c", "d"}}));
    // Grandparents passed before the first entry do not count.
    EXPECT_EQ(SplitForGrandparents({{"0", 1, 5}, {"b", 1, 6}}, {{"a", 9}, {"c", 9}}),
              (Outputs{{"a", "c"}}));
    // An entry passes a grandparent only after its largest key.
    EXPECT_EQ(SplitForGrandparents({{"b", 5, 11}}, {{"a", 9}, {"b", 5}, {"c", 9}}),
              (Outputs{{"a", "b"}, {"c"}}));
}

TEST(CompactionTest, PassesGrandparentsForDroppedEntries) {
    // The shadowed "b" at sequence 4 passes the second grandparent, which ends
    // at "b" sequence 5, and so ends the open output.
    EXPECT_EQ(
        SplitForGrandparents({{"a", 1, 6}, {"b", 5, 6}}, {{"a", 9}, {"b", 9}, {"b", 4}, {"c", 9}}),
        (Outputs{{"a", "b"}, {"c"}}));
    // Dropped deletions pass both grandparents before any output opens, which
    // restarts the sum, so later entries share one output.
    EXPECT_EQ(SplitForGrandparents(
                  {{"b", 1, 6}, {"d", 1, 6}},
                  {{"a", 9, Deleted}, {"c", 9, Deleted}, {"e", 9, Deleted}, {"f", 9}, {"g", 9}}),
              (Outputs{{"f", "g"}}));
    // Bytes passed while no output is open still count.
    EXPECT_EQ(SplitForGrandparents({{"b", 1, 6}, {"e", 1, 6}},
                                   {{"a", 9, Deleted}, {"c", 9, Deleted}, {"d", 9}, {"f", 9}}),
              (Outputs{{"d"}, {"f"}}));
}

TEST(CompactionTest, CallsTheHooksAndStopsAtAnError) {
    Harness harness;
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
    harness.stop_at_entry = 3;
    const auto input = harness.Input({{"a", 1}, {"b", 1}, {"c", 1}, {"d", 1}});

    const Result<VersionEdit> edit = harness.Run(compaction, *input);

    ASSERT_FALSE(edit.has_value());
    EXPECT_EQ(edit.error().code(), ErrorCode::Aborted);
    EXPECT_EQ(edit.error().message(), "stopped");
    EXPECT_EQ(harness.entries_seen, 3);
    EXPECT_EQ(harness.numbers, (std::vector<std::uint64_t>{100}));
    EXPECT_EQ(std::ranges::find(harness.file_system.operations(), "sync_directory db"),
              harness.file_system.operations().end());
}

TEST(CompactionTest, HookFailureWinsOverAnInvalidKey) {
    Harness harness;
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
    harness.stop_at_entry = 1;
    ScriptedIterator input(BytewiseComparator(),
                           {{.key = std::vector<std::byte>(3, std::byte{'b'}), .value = {}}});
    const auto edit = harness.Run(compaction, input);
    ASSERT_FALSE(edit.has_value());
    EXPECT_EQ(edit.error().code(), ErrorCode::Aborted);
    EXPECT_EQ(edit.error().message(), "stopped");
    EXPECT_EQ(harness.entries_seen, 1);
    EXPECT_TRUE(harness.numbers.empty());
    EXPECT_TRUE(harness.file_system.operations().empty());
}

TEST(CompactionTest, GrandparentBoundaryFinishingPrecedesInvalidKeyParsing) {
    for (const bool fail_finish : {false, true}) {
        SCOPED_TRACE(fail_finish);
        Harness harness;
        harness.options.target_file_size = MiB;
        const Compaction compaction =
            Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "a", "z")},
                                                         {3, Metadata(30, "a", "a", 11 * MiB)}}),
                                    1, {10}, {});
        std::vector<std::byte> invalid = Encoded(Key("b", 1));
        invalid[invalid.size() - InternalKeyTrailerSize] = std::byte{0x7f};
        ScriptedIterator input(harness.comparator, {{.key = Encoded(Key("a", 9)), .value = {}},
                                                    {.key = std::move(invalid), .value = {}}});
        if (fail_finish) {
            harness.file_system.SetOperationHook([](std::string_view operation) -> Status {
                if (operation == "sync 000100.ldb") {
                    return std::unexpected(Error::Io("boundary finish failed"));
                }
                return {};
            });
        }
        const auto edit = harness.Run(compaction, input);
        ASSERT_FALSE(edit.has_value());
        EXPECT_EQ(edit.error().code(), fail_finish ? ErrorCode::Io : ErrorCode::Corruption);
        if (fail_finish) {
            EXPECT_EQ(edit.error().message(), "boundary finish failed");
        }
        const auto& operations = harness.file_system.operations();
        EXPECT_NE(std::ranges::find(operations, "sync 000100.ldb"), operations.end());
        EXPECT_NE(std::ranges::find(operations, "close 000100.ldb"), operations.end());
        EXPECT_EQ(std::ranges::find(operations, "sync_directory db"), operations.end());
        EXPECT_EQ(
            std::ranges::find(operations, "open_random_access 000100.ldb") == operations.end(),
            fail_finish);
    }
}

TEST(CompactionTest, RejectsAKeyThatIsNotAnInternalKey) {
    Harness harness;
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
    // Ordered by bytes, the malformed key follows "a".
    std::vector<ScriptedEntry> entries{
        {.key = Encoded(Key("a", 1)), .value = {}},
        {.key = std::vector<std::byte>(3, std::byte{'b'}), .value = {}}};
    ScriptedIterator input(BytewiseComparator(), std::move(entries));

    const Result<VersionEdit> edit = harness.Run(compaction, input);

    ASSERT_FALSE(edit.has_value());
    EXPECT_EQ(edit.error().code(), ErrorCode::Corruption);
    // The output that the compaction began stays for obsolete-file cleanup.
    EXPECT_TRUE(harness.file_system.Contents(harness.directory / "000100.ldb").has_value());
    const auto& operations = harness.file_system.operations();
    EXPECT_EQ(std::ranges::find(operations, "sync 000100.ldb"), operations.end());
    EXPECT_EQ(std::ranges::find(operations, "open_random_access 000100.ldb"), operations.end());
    EXPECT_EQ(std::ranges::find(operations, "sync_directory db"), operations.end());
}

TEST(CompactionTest, StopsBeforeWritingARealCorruptTableEntry) {
    Harness harness;
    std::vector<std::byte> entries;
    const std::vector<std::byte> first_key = Encoded(Key("a", 1));
    test_support::AppendBlockEntry(entries, 0, first_key, AsBytes("first"));
    entries.push_back(std::byte{0x80});
    const std::vector<std::byte> data = test_support::AddRestarts(std::move(entries), {0});
    const FileMetadata corrupt = harness.WriteRawTable(
        10, test_support::AssembleSingleDataBlockTable(data, Encoded(Key("z", 1))), "a", "z");
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, corrupt}}), 1, {10}, {});

    const Result<VersionEdit> edit = harness.RunOverTables(compaction);

    ASSERT_FALSE(edit.has_value());
    EXPECT_EQ(edit.error().code(), ErrorCode::Corruption) << edit.error().ToString();
    EXPECT_EQ(harness.entries_seen, 1);
    EXPECT_EQ(harness.numbers, (std::vector<std::uint64_t>{100}));
}

TEST(CompactionTest, ReturnsTheErrorOfEveryFailedInputMove) {
    const auto run = [](std::optional<int> fail_at) {
        Harness harness;
        const Compaction compaction = Harness::MakeCompaction(
            harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
        auto script = std::make_shared<MoveScript>();
        script->fail_at = fail_at;
        const auto input =
            Harness::Input(harness.comparator, {{"a", 1}, {"b", 1}, {"c", 1}}, script);
        Result<VersionEdit> edit = harness.Run(compaction, *input);
        return std::pair(std::move(edit), script->moves);
    };
    const auto [reference, moves] = run(std::nullopt);
    ASSERT_TRUE(reference.has_value());
    ASSERT_EQ(moves, 4);

    for (int failing = 1; failing <= moves; ++failing) {
        SCOPED_TRACE(failing);
        const auto [edit, ignored] = run(failing);
        ASSERT_FALSE(edit.has_value());
        EXPECT_EQ(edit.error().code(), ErrorCode::Io);
        EXPECT_EQ(edit.error().message(), "injected failure");
    }
}

TEST(CompactionTest, ReturnsTheErrorOfEveryFailedFileOperation) {
    // Returns the compaction's result, failing its file operation `failing` if
    // given, and the number of file operations it performed. Split by size,
    // every entry ends its own output inside the loop; otherwise a grandparent
    // ends the first output, and the last one ends after the loop.
    const auto run = [](bool split_by_size, std::optional<std::size_t> failing) {
        Harness harness;
        harness.options.target_file_size = split_by_size ? 1 : MiB;
        const FileMetadata upper = harness.WriteTable(10, {{"a", 5}, {"c", 6}});
        const FileMetadata lower = harness.WriteTable(20, {{"b", 3}});
        const Compaction compaction = Harness::MakeCompaction(
            harness.MakeVersion({{1, upper}, {2, lower}, {3, Metadata(30, "a", "a", 11 * MiB)}}), 1,
            {10}, {20});
        const std::size_t start = harness.file_system.operations().size();
        if (failing.has_value()) {
            harness.file_system.FailOperation(start + *failing, Error::Io("injected failure"));
        }
        Result<VersionEdit> edit = harness.RunOverTables(compaction);
        return std::pair(std::move(edit), harness.file_system.operations().size() - start);
    };

    for (const bool split_by_size : {true, false}) {
        SCOPED_TRACE(split_by_size);
        const auto [reference, operations] = run(split_by_size, std::nullopt);
        ASSERT_TRUE(reference.has_value()) << reference.error().ToString();
        ASSERT_EQ(reference->new_files().size(), split_by_size ? 3U : 2U);

        for (std::size_t failing = 0; failing < operations; ++failing) {
            SCOPED_TRACE(failing);
            const auto [edit, ignored] = run(split_by_size, failing);
            ASSERT_FALSE(edit.has_value());
            EXPECT_EQ(edit.error().code(), ErrorCode::Io);
            EXPECT_EQ(edit.error().message(), "injected failure");
        }
    }
}

TEST(CompactionTest, FinalInputFailureSuppressesOutputCompletion) {
    Harness harness;
    const Compaction compaction =
        Harness::MakeCompaction(harness.MakeVersion({{1, Metadata(10, "a", "z")}}), 1, {10}, {});
    auto script = std::make_shared<MoveScript>();
    script->fail_at = 3;
    const auto input = Harness::Input(harness.comparator, {{"a", 2}, {"b", 1}}, script);
    const auto edit = harness.Run(compaction, *input);
    ASSERT_FALSE(edit.has_value());
    EXPECT_EQ(edit.error().code(), ErrorCode::Io);
    EXPECT_EQ(edit.error().message(), "injected failure");
    const auto& operations = harness.file_system.operations();
    EXPECT_EQ(std::ranges::find(operations, "sync 000100.ldb"), operations.end());
    EXPECT_EQ(std::ranges::find(operations, "open_random_access 000100.ldb"), operations.end());
    EXPECT_EQ(std::ranges::find(operations, "sync_directory db"), operations.end());
    EXPECT_TRUE(harness.file_system.Contents(harness.directory / "000100.ldb").has_value());
}

TEST(CompactionTest, PlansBalancedDisjointSubcompactionsFromInputsAndGrandparents) {
    Harness harness;
    const auto version = harness.MakeVersion({
        {0, Metadata(10, "a", "d", 4 * MiB)},
        {0, Metadata(11, "e", "h", 4 * MiB)},
        {1, Metadata(20, "i", "l", 4 * MiB)},
        {1, Metadata(21, "m", "m", 4 * MiB)},  // single-key file
        {2, Metadata(30, "a", "f", 2 * MiB)},
        {2, Metadata(31, "g", "z", 2 * MiB)},
    });
    const Compaction multi = Harness::MakeCompaction(version, 0, {10, 11}, {20, 21});

    // max_subcompactions <= 1 always yields a single unbounded range.
    const auto seq = PlanSubcompactions(multi, BytewiseComparator(), 1);
    ASSERT_EQ(seq.size(), 1U);
    EXPECT_FALSE(seq[0].lower.has_value());
    EXPECT_FALSE(seq[0].upper.has_value());

    // Fewer than 3 unique endpoints cannot split without data I/O.
    const auto single_v = harness.MakeVersion({{1, Metadata(10, "a", "z", 4 * MiB)}});
    const Compaction single_c = Harness::MakeCompaction(single_v, 1, {10}, {});
    const auto unsplit = PlanSubcompactions(single_c, BytewiseComparator(), 4);
    ASSERT_EQ(unsplit.size(), 1U);
    EXPECT_FALSE(unsplit[0].lower.has_value());
    EXPECT_FALSE(unsplit[0].upper.has_value());

    // Multi-file compaction splits into <= 4 strictly increasing contiguous ranges.
    const auto planned = PlanSubcompactions(multi, BytewiseComparator(), 4);
    ASSERT_GE(planned.size(), 2U);
    ASSERT_LE(planned.size(), 4U);
    EXPECT_FALSE(planned.front().lower.has_value());
    EXPECT_FALSE(planned.back().upper.has_value());
    for (std::size_t i = 0; i + 1 < planned.size(); ++i) {
        ASSERT_TRUE(planned[i].upper.has_value());
        ASSERT_TRUE(planned[i + 1].lower.has_value());
        EXPECT_EQ(AsStringView(*planned[i].upper), AsStringView(*planned[i + 1].lower));
        if (planned[i].lower.has_value()) {
            EXPECT_LT(BytewiseComparator().Compare(*planned[i].lower, *planned[i].upper), 0);
        }
    }

    // Huge max_subcompactions and huge uint64_t file sizes neither OOM nor overflow,
    // and zero-weight gaps between disjoint inputs do not emit empty subranges.
    const auto huge_v = harness.MakeVersion({
        {0, Metadata(10, "a", "b", std::numeric_limits<std::uint64_t>::max() / 2)},
        {0, Metadata(11, "x", "z", std::numeric_limits<std::uint64_t>::max() / 2)},
        {2, Metadata(30, "m", "n", 1)},
    });
    const Compaction huge_c = Harness::MakeCompaction(huge_v, 0, {10, 11}, {});
    const auto huge_planned =
        PlanSubcompactions(huge_c, BytewiseComparator(), std::numeric_limits<std::size_t>::max());
    ASSERT_EQ(huge_planned.size(), 2U);
    ASSERT_TRUE(huge_planned[0].upper.has_value());
    EXPECT_EQ(AsStringView(*huge_planned[0].upper), "b");

    // Single large L0 file with multiple disjoint grandparents splits along grandparent boundaries.
    const auto gp_v = harness.MakeVersion({
        {0, Metadata(10, "a", "z", 12 * MiB)},
        {2, Metadata(30, "a", "h", 2 * MiB)},
        {2, Metadata(31, "i", "p", 2 * MiB)},
        {2, Metadata(32, "q", "z", 2 * MiB)},
    });
    const Compaction gp_c = Harness::MakeCompaction(gp_v, 0, {10}, {});
    const auto gp_planned = PlanSubcompactions(gp_c, BytewiseComparator(), 3);
    EXPECT_GE(gp_planned.size(), 2U);
    EXPECT_LE(gp_planned.size(), 3U);
}

TEST(CompactionTest, RunParallelCompactionMatchesSequentialAndHandlesErrorsExceptionsAndStop) {
    // 1. Multi-file L0 + L1 + L2 compaction with snapshots, overwrites, and tombstones.
    auto run_and_dump = [](std::size_t max_subcompactions) {
        Harness harness;
        harness.options.target_file_size = 512;
        harness.options.max_subcompactions = max_subcompactions;
        std::vector<std::string> key_names;
        key_names.reserve(40);
        for (int i = 0; i < 40; ++i) {
            key_names.push_back("k" + std::to_string(100 + i));
        }
        std::vector<Entry> f10;
        std::vector<Entry> f11;
        std::vector<Entry> f20;
        std::vector<Entry> f21;
        std::vector<Entry> f30;
        for (int i = 0; i < 40; ++i) {
            const std::string_view k = key_names[static_cast<std::size_t>(i)];
            if (i < 20) {
                f10.push_back({k, 30, i % 5 == 0 ? Deleted : Put, "v30-" + std::to_string(i)});
                f20.push_back({k, 20, Put, "v20-" + std::to_string(i)});
                f20.push_back({k, 10, Put, "v10-" + std::to_string(i)});
            } else {
                f11.push_back({k, 30, i % 5 == 0 ? Deleted : Put, "v30-" + std::to_string(i)});
                f21.push_back({k, 20, Put, "v20-" + std::to_string(i)});
                f21.push_back({k, 10, Put, "v10-" + std::to_string(i)});
            }
            if (i % 10 == 0) {
                f30.push_back({k, 5, Put, "deep-" + std::to_string(i)});
            }
        }
        const auto version = harness.MakeVersion({
            {0, harness.WriteTable(10, f10)},
            {0, harness.WriteTable(11, f11)},
            {1, harness.WriteTable(20, f20)},
            {1, harness.WriteTable(21, f21)},
            {2, harness.WriteTable(30, f30)},
        });
        const Compaction compaction = Harness::MakeCompaction(version, 0, {10, 11}, {20, 21});
        std::mutex hook_mutex;
        std::uint64_t next_num = 100;
        CompactionHooks hooks;
        hooks.new_file_number = [&] {
            const std::lock_guard guard(hook_mutex);
            return next_num++;
        };
        Result<VersionEdit> edit =
            RunParallelCompaction(harness.file_system, harness.directory, harness.comparator,
                                  harness.options, harness.cache, compaction,
                                  /*smallest_snapshot=*/15, hooks);
        EXPECT_TRUE(edit.has_value()) << edit.error().ToString();

        // Verify all output SSTables are strictly disjoint and ordered in global key order.
        std::vector<std::string> dumped;
        const auto& added = edit->new_files();
        EXPECT_GT(added.size(), 1U);
        for (std::size_t i = 0; i < added.size(); ++i) {
            if (i > 0) {
                EXPECT_LT(harness.comparator.Compare(added[i - 1].file.largest,
                                                     added[i].file.smallest),
                          0);
            }
            auto handle = harness.cache.Find(added[i].file.number, added[i].file.file_size);
            EXPECT_TRUE(handle.has_value());
            Table::Iterator it(**handle);
            EXPECT_TRUE(it.SeekToFirst().has_value());
            while (it.valid()) {
                const auto parsed = ParseInternalKey(it.key());
                EXPECT_TRUE(parsed.has_value());
                dumped.push_back(std::string(AsStringView(parsed->user_key)) + "@" +
                                 std::to_string(parsed->sequence) + ":" +
                                 (parsed->kind == ValueKind::Deletion
                                      ? "<del>"
                                      : std::string(AsStringView(it.value()))));
                EXPECT_TRUE(it.Next().has_value());
            }
        }
        return dumped;
    };

    const std::vector<std::string> sequential = run_and_dump(1);
    const std::vector<std::string> parallel = run_and_dump(4);
    EXPECT_EQ(parallel, sequential);

    // 2. Parallel compaction with all-dropped tombstones produces 0 outputs and skips dir sync.
    {
        Harness harness;
        harness.options.max_subcompactions = 4;
        const auto version = harness.MakeVersion({
            {0, harness.WriteTable(10, {{"a", 10, Deleted}, {"b", 10, Deleted}})},
            {0, harness.WriteTable(11, {{"c", 10, Deleted}, {"d", 10, Deleted}})},
            {1, harness.WriteTable(20, {{"a", 5, Put, "va"}, {"d", 5, Put, "vd"}})},
        });
        const Compaction compaction = Harness::MakeCompaction(version, 0, {10, 11}, {20});
        std::mutex hook_mutex;
        std::uint64_t next_num = 100;
        CompactionHooks hooks;
        hooks.new_file_number = [&] {
            const std::lock_guard guard(hook_mutex);
            return next_num++;
        };
        const auto edit =
            RunParallelCompaction(harness.file_system, harness.directory, harness.comparator,
                                  harness.options, harness.cache, compaction, 20, hooks);
        ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
        EXPECT_TRUE(edit->new_files().empty());
        EXPECT_EQ(std::ranges::find(harness.file_system.operations(), "sync_directory db"),
                  harness.file_system.operations().end());
    }

    // 3. Error priority (root-cause Io error overrides sibling Aborted), stop_flag Aborted,
    //    and worker exception propagation.
    {
        Harness harness;
        harness.options.max_subcompactions = 4;
        const auto version = harness.MakeVersion({
            {0, harness.WriteTable(10, {{"a", 10, Put, "va"}, {"b", 10, Put, "vb"}})},
            {0, harness.WriteTable(11, {{"c", 10, Put, "vc"}, {"d", 10, Put, "vd"}})},
            {1, harness.WriteTable(20, {{"e", 10, Put, "ve"}, {"f", 10, Put, "vf"}})},
            {1, harness.WriteTable(21, {{"g", 10, Put, "vg"}, {"h", 10, Put, "vh"}})},
        });
        const Compaction compaction = Harness::MakeCompaction(version, 0, {10, 11}, {20, 21});
        std::atomic<std::uint64_t> next_num{200};
        CompactionHooks hooks;
        hooks.new_file_number = [&] { return next_num.fetch_add(1); };

        // Deterministic root-cause error priority: evict cached inputs, fail file 21
        // (owned by a later slot) with Io while slot 0 (opening file 10) waits until that
        // failure sets local_stop, guaranteeing slot 0 sees Aborted and Io overrides it.
        for (const std::uint64_t num : {10U, 11U, 20U, 21U}) {
            harness.cache.Evict(num);
        }
        std::atomic<bool> failed_later_slot{false};
        harness.file_system.SetOperationHook([&](std::string_view op) -> Status {
            if (op == "open_random_access 000021.ldb") {
                failed_later_slot.store(true, std::memory_order_release);
                return std::unexpected(Error::Io("subcompaction io error"));
            }
            if (op == "open_random_access 000010.ldb") {
                while (!failed_later_slot.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
            }
            return {};
        });
        const auto failed =
            RunParallelCompaction(harness.file_system, harness.directory, harness.comparator,
                                  harness.options, harness.cache, compaction, 20, hooks);
        harness.file_system.SetOperationHook({});
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::Io);

        // Also verify failure on slot 0 directly returns Io (not overridden by sibling Aborted).
        for (const std::uint64_t num : {10U, 11U, 20U, 21U}) {
            harness.cache.Evict(num);
        }
        harness.file_system.SetOperationHook([&](std::string_view op) -> Status {
            if (op == "open_random_access 000010.ldb") {
                return std::unexpected(Error::Io("slot 0 io error"));
            }
            return {};
        });
        const auto failed_slot0 =
            RunParallelCompaction(harness.file_system, harness.directory, harness.comparator,
                                  harness.options, harness.cache, compaction, 20, hooks);
        harness.file_system.SetOperationHook({});
        ASSERT_FALSE(failed_slot0.has_value());
        EXPECT_EQ(failed_slot0.error().code(), ErrorCode::Io);

        // External stop_flag stops all subcompactions with Aborted.
        std::atomic<bool> stop{true};
        hooks.stop_flag = &stop;
        const auto stopped =
            RunParallelCompaction(harness.file_system, harness.directory, harness.comparator,
                                  harness.options, harness.cache, compaction, 20, hooks);
        ASSERT_FALSE(stopped.has_value());
        EXPECT_EQ(stopped.error().code(), ErrorCode::Aborted);
        hooks.stop_flag = nullptr;

        // Escaping worker exception joins all siblings and propagates cleanly.
        std::atomic<int> calls{0};
        hooks.before_entry = [&]() -> Status {
            if (++calls == 2) {
                throw std::runtime_error("worker boom");
            }
            return {};
        };
        EXPECT_THROW(static_cast<void>(RunParallelCompaction(
                         harness.file_system, harness.directory, harness.comparator,
                         harness.options, harness.cache, compaction, 20, hooks)),
                     std::runtime_error);
    }
}

TEST(CompactionTest, SupportsDynamicOutputLevelAndRateLimitedSubcompactionsWithStopToken) {
    Harness harness;
    test_support::ManualClock clock;
    RateLimiter limiter(clock, 1000, std::chrono::milliseconds(10));

    // L0 files + L6 file (L1..L5 empty) compact directly to output_level = 6, dropping
    // tombstones immediately because no deeper level exists below L6.
    const auto version = harness.MakeVersion({
        {0, harness.WriteTable(
                10, {Entry{"a", 10, Put, "a10"}, Entry{"b", 10, Deleted, ""},
                     Entry{"d", 10, Put, "d10"}})},
        {0, harness.WriteTable(11, {Entry{"c", 11, Put, "c11"}, Entry{"e", 11, Put, "e11"}})},
        {6, harness.WriteTable(
                20, {Entry{"a", 1, Put, "old_a"}, Entry{"b", 1, Put, "old_b"},
                     Entry{"f", 1, Put, "f1"}})},
    });
    Compaction dynamic_compaction{
        .level = 0,
        .version = version,
        .inputs = {{{version->files(0)[0], version->files(0)[1]}, {version->files(6)[0]}}},
        .grandparents = {},
        .compact_pointer = version->files(0)[1]->largest,
        .output_level = 6,
    };

    harness.options.max_subcompactions = 4;
    harness.options.rate_limiter = &limiter;
    std::atomic<std::uint64_t> next_num{300};
    CompactionHooks hooks;
    hooks.new_file_number = [&] { return next_num.fetch_add(1); };

    const auto edit = RunParallelCompaction(harness.file_system, harness.directory,
                                            harness.comparator, harness.options, harness.cache,
                                            dynamic_compaction, MaxSequenceNumber, hooks);
    ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
    EXPECT_FALSE(clock.sleeps().empty());
    EXPECT_EQ(edit->deleted_files(), (std::set<DeletedFile>{{.level = 0, .number = 10},
                                                            {.level = 0, .number = 11},
                                                            {.level = 6, .number = 20}}));
    ASSERT_FALSE(edit->new_files().empty());
    for (const NewFile& added : edit->new_files()) {
        EXPECT_EQ(added.level, 6U);
    }
    std::vector<std::string> emitted;
    for (const auto& table_entries : harness.Contents(*edit)) {
        emitted.insert(emitted.end(), table_entries.begin(), table_entries.end());
    }
    // "b" deletion was dropped because output_level == 6 is the bottommost level.
    EXPECT_EQ(emitted, (std::vector<std::string>{"a@10=a10", "c@11=c11", "d@10=d10", "e@11=e11",
                                                 "f@1=f1"}));

    // Pre-stopped hooks.stop_token cancels rate-limited parallel compaction cleanly with Aborted.
    std::stop_source stopped;
    stopped.request_stop();
    hooks.stop_token = stopped.get_token();
    const auto cancelled = RunParallelCompaction(harness.file_system, harness.directory,
                                                 harness.comparator, harness.options, harness.cache,
                                                 dynamic_compaction, MaxSequenceNumber, hooks);
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(cancelled.error().code(), ErrorCode::Aborted);

    // Intermediate dynamic output_level = 5 preserves tombstones whose user keys exist in L6
    // (proving BaseLevel starts at output_level + 1 = 6) while dropping tombstones absent from L6.
    {
        const auto v5 = harness.MakeVersion({
            {0, harness.WriteTable(30, {Entry{"b", 10, Deleted, ""}, Entry{"d", 10, Deleted, ""},
                                        Entry{"e", 10, Put, "e10"}})},
            {5, harness.WriteTable(31, {Entry{"a", 5, Put, "a5"}})},
            {6, harness.WriteTable(32, {Entry{"b", 1, Put, "old_b"}})},
        });
        Compaction to_l5{
            .level = 0,
            .version = v5,
            .inputs = {{{v5->files(0)[0]}, {v5->files(5)[0]}}},
            .grandparents = {v5->files(6)[0]},
            .compact_pointer = v5->files(0)[0]->largest,
            .output_level = 5,
        };
        CompactionOptions opts;
        opts.table_options.block_size = 1;
        CompactionHooks l5_hooks;
        l5_hooks.new_file_number = [&] { return next_num.fetch_add(1); };
        const auto edit5 =
            RunParallelCompaction(harness.file_system, harness.directory, harness.comparator, opts,
                                  harness.cache, to_l5, MaxSequenceNumber, l5_hooks);
        ASSERT_TRUE(edit5.has_value()) << edit5.error().ToString();
        std::vector<std::string> out5;
        for (const auto& table_entries : harness.Contents(*edit5)) {
            out5.insert(out5.end(), table_entries.begin(), table_entries.end());
        }
        EXPECT_EQ(out5, (std::vector<std::string>{"a@5=a5", "b@10 deleted", "e@10=e10"}));
    }

    // Non-Aborted worker error in a later slot takes precedence over an earlier slot's Aborted
    // even when hooks.stop_token is simultaneously requested (e.g., Close() racing with Io).
    {
        for (const std::uint64_t num : {10U, 11U, 20U}) {
            harness.cache.Evict(num);
        }
        std::stop_source concurrent_close;
        CompactionHooks race_hooks;
        race_hooks.new_file_number = [&] { return next_num.fetch_add(1); };
        race_hooks.stop_token = concurrent_close.get_token();
        CompactionOptions race_opts = harness.options;
        race_opts.rate_limiter = &limiter;
        std::atomic<bool> failed_slot{false};
        harness.file_system.SetOperationHook([&](std::string_view op) -> Status {
            if (op == "open_random_access 000011.ldb") {
                concurrent_close.request_stop();
                failed_slot.store(true, std::memory_order_release);
                return std::unexpected(Error::Io("real io error racing close"));
            }
            if (op == "open_random_access 000010.ldb") {
                while (!failed_slot.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
            }
            return {};
        });
        const auto raced = RunParallelCompaction(harness.file_system, harness.directory,
                                                 harness.comparator, race_opts, harness.cache,
                                                 dynamic_compaction, MaxSequenceNumber, race_hooks);
        harness.file_system.SetOperationHook({});
        ASSERT_FALSE(raced.has_value());
        EXPECT_EQ(raced.error().code(), ErrorCode::Io);
    }
}

}  // namespace
}  // namespace modern_leveldb
