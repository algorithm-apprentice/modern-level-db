#include "engine/compaction_picker.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "format/internal_key.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {
namespace {

constexpr std::uint64_t MiB = std::uint64_t{1} << 20U;
// Expansions must stay below 25,000 bytes, and a trivial move allows 10,000
// grandparent bytes.
constexpr std::uint64_t TargetFileSize = 1000;

static_assert(Level0CompactionTrigger == 4);

class ReverseComparator final : public Comparator {
public:
    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        return BytewiseComparator().Compare(right, left);
    }
    std::string_view Name() const noexcept override { return "test.ReverseComparator"; }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}
};

class ExpansionTrackingComparator final : public Comparator {
public:
    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        if (AsStringView(left) == "f" && AsStringView(right) == "h") {
            ++expanded_next_comparisons;
        }
        return BytewiseComparator().Compare(left, right);
    }
    std::string_view Name() const noexcept override { return "test.ExpansionTracking"; }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}

    mutable int expanded_next_comparisons = 0;
};

InternalKey Key(std::string_view user_key, SequenceNumber sequence) {
    return InternalKey::Create(AsBytes(user_key), sequence, ValueKind::Value).value();
}

FileMetadata File(std::uint64_t number, InternalKey smallest, InternalKey largest,
                  std::uint64_t size = 100) {
    return FileMetadata{.number = number,
                        .file_size = size,
                        .smallest = std::move(smallest),
                        .largest = std::move(largest)};
}

// A file whose smallest key has sequence 100 and whose largest has sequence 1.
FileMetadata File(std::uint64_t number, std::string_view smallest, std::string_view largest,
                  std::uint64_t size = 100) {
    return File(number, Key(smallest, 100), Key(largest, 1), size);
}

std::shared_ptr<const Version> MakeVersion(
    const InternalKeyComparator& comparator,
    std::initializer_list<std::pair<std::uint32_t, FileMetadata>> files) {
    VersionEdit edit;
    for (const auto& [level, file] : files) {
        EXPECT_TRUE(edit.AddFile(level, file).has_value());
    }
    VersionBuilder builder(comparator, Version());
    EXPECT_TRUE(builder.Apply(edit).has_value());
    Result<Version> version = builder.Build();
    EXPECT_TRUE(version.has_value());
    return std::make_shared<const Version>(version.has_value() ? std::move(*version) : Version());
}

std::vector<std::uint64_t> Numbers(std::span<const Version::File> files) {
    std::vector<std::uint64_t> numbers;
    for (const Version::File& file : files) {
        numbers.push_back(file->number);
    }
    return numbers;
}

using Numbered = std::vector<std::uint64_t>;

class CompactionPickerTest : public testing::Test {
protected:
    std::shared_ptr<const Version> Make(
        std::initializer_list<std::pair<std::uint32_t, FileMetadata>> files) const {
        return MakeVersion(comparator_, files);
    }

    std::optional<Compaction> Pick(const std::shared_ptr<const Version>& version,
                                   const std::optional<SeekCompaction>& seek = std::nullopt) const {
        return PickCompaction(version, comparator_, pointers_, seek, TargetFileSize);
    }

    static std::pair<std::uint32_t, double> Score(const std::shared_ptr<const Version>& version) {
        const CompactionScore score = ScoreCompaction(*version);
        return {score.level, score.score};
    }

    // Expects the compaction's level, its inputs in both levels, and its
    // grandparents, by file number.
    static void ExpectCompaction(const std::optional<Compaction>& compaction, std::uint32_t level,
                                 const Numbered& inputs, const Numbered& next_inputs,
                                 const Numbered& grandparents = {}) {
        ASSERT_TRUE(compaction.has_value());
        EXPECT_EQ(compaction->level, level);
        EXPECT_EQ(Numbers(compaction->inputs[0]), inputs);
        EXPECT_EQ(Numbers(compaction->inputs[1]), next_inputs);
        EXPECT_EQ(Numbers(compaction->grandparents), grandparents);
    }

    void ExpectPointer(const std::optional<Compaction>& compaction, const InternalKey& key) const {
        ASSERT_TRUE(compaction.has_value());
        EXPECT_EQ(comparator_.Compare(compaction->compact_pointer, key), 0);
    }

    InternalKeyComparator comparator_{BytewiseComparator()};
    std::array<std::optional<InternalKey>, NumLevels> pointers_{};
};

TEST_F(CompactionPickerTest, ScoresLevelZeroByFileCountAndDeeperLevelsBySize) {
    EXPECT_EQ(Score(Make({})), (std::pair<std::uint32_t, double>{0, 0.0}));
    EXPECT_EQ(Score(Make({{0, File(1, "a", "b")}, {0, File(2, "a", "b")}, {0, File(3, "a", "b")}})),
              (std::pair<std::uint32_t, double>{0, 0.75}));
    EXPECT_EQ(Score(Make({{0, File(1, "a", "b")}, {1, File(2, "a", "b", 5 * MiB)}})),
              (std::pair<std::uint32_t, double>{1, 0.5}));
    EXPECT_EQ(Score(Make({{2, File(1, "a", "b", 150 * MiB)}})),
              (std::pair<std::uint32_t, double>{2, 1.5}));
    EXPECT_EQ(Score(Make({{5, File(1, "a", "b", 100000 * MiB)}})),
              (std::pair<std::uint32_t, double>{5, 1.0}));
    // The last level never scores.
    EXPECT_EQ(Score(Make({{6, File(1, "a", "b", 1000000 * MiB)}})),
              (std::pair<std::uint32_t, double>{0, 0.0}));
}

TEST_F(CompactionPickerTest, ScoresTiesForTheFirstLevel) {
    EXPECT_EQ(Score(Make({{0, File(1, "a", "b")},
                          {0, File(2, "a", "b")},
                          {0, File(3, "a", "b")},
                          {0, File(4, "a", "b")},
                          {1, File(5, "a", "b", 10 * MiB)}})),
              (std::pair<std::uint32_t, double>{0, 1.0}));
    EXPECT_EQ(Score(Make({{1, File(5, "a", "b", 10 * MiB)}, {2, File(6, "a", "b", 100 * MiB)}})),
              (std::pair<std::uint32_t, double>{1, 1.0}));
}

TEST_F(CompactionPickerTest, PicksNothingWithoutAFullLevelOrASeekCompaction) {
    EXPECT_FALSE(Pick(Make({})).has_value());
    EXPECT_FALSE(Pick(Make({{0, File(1, "a", "b")}, {1, File(2, "c", "d", 9 * MiB)}})).has_value());
}

TEST_F(CompactionPickerTest, StartsASizeCompactionAfterTheCompactPointer) {
    const auto version = Make({{1, File(10, "a", "c", 4 * MiB)},
                               {1, File(11, "d", "f", 4 * MiB)},
                               {1, File(12, "g", "i", 4 * MiB)},
                               {2, File(20, "b", "e")},
                               {2, File(21, "x", "z")}});

    const std::optional<Compaction> first = Pick(version);
    // Expanding to file 11 would exceed 25 times the target file size.
    ExpectCompaction(first, 1, {10}, {20});
    ExpectPointer(first, Key("c", 1));
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->version, version);

    pointers_[1] = Key("c", 1);
    ExpectCompaction(Pick(version), 1, {11}, {20});
    ExpectPointer(Pick(version), Key("f", 1));
    // The pointer compares internal keys: c@50 comes before c@1.
    pointers_[1] = Key("c", 50);
    ExpectCompaction(Pick(version), 1, {10}, {20});
    pointers_[1] = Key("f", 1);
    ExpectCompaction(Pick(version), 1, {12}, {});
    // Past the last file, the level starts over.
    pointers_[1] = Key("i", 1);
    ExpectCompaction(Pick(version), 1, {10}, {20});
    // Other levels' pointers do not matter.
    pointers_ = {};
    pointers_[2] = Key("z", 1);
    ExpectCompaction(Pick(version), 1, {10}, {20});
}

TEST_F(CompactionPickerTest, StartsASeekCompactionWhenNoLevelIsFull) {
    const auto version =
        Make({{1, File(10, "a", "c", MiB)}, {1, File(11, "d", "f", MiB)}, {2, File(20, "e", "e")}});
    const SeekCompaction seek{.level = 1, .file = version->files(1)[1]};

    const std::optional<Compaction> compaction = Pick(version, seek);

    ExpectCompaction(compaction, 1, {11}, {20});
    ExpectPointer(compaction, Key("f", 1));

    // A full level comes first.
    const auto full = Make({{0, File(1, "a", "b")},
                            {0, File(2, "a", "b")},
                            {0, File(3, "a", "b")},
                            {0, File(4, "a", "b")},
                            {1, File(10, "x", "z")}});
    ExpectCompaction(Pick(full, SeekCompaction{.level = 1, .file = full->files(1)[0]}), 0,
                     {1, 2, 3, 4}, {});
}

TEST_F(CompactionPickerTest, ExpandsLevelZeroInputsUntilTheirRangeStopsGrowing) {
    const auto version = Make({{0, File(1, "a", "c")},
                               {0, File(2, "c", "e")},
                               {0, File(3, "e", "g")},
                               {0, File(4, "x", "z")}});

    // File 1 reaches file 2, which reaches file 3.
    const std::optional<Compaction> first = Pick(version);
    ExpectCompaction(first, 0, {1, 2, 3}, {});
    ExpectPointer(first, Key("g", 1));
    // File 2 reaches back to file 1.
    pointers_[0] = Key("c", 1);
    ExpectCompaction(Pick(version), 0, {1, 2, 3}, {});
    // File 3 reaches file 1 only through file 2.
    pointers_[0] = Key("e", 1);
    ExpectCompaction(Pick(version), 0, {1, 2, 3}, {});
    pointers_[0] = Key("g", 1);
    ExpectCompaction(Pick(version), 0, {4}, {});

    // A seek compaction at level 0 expands too.
    const auto two = Make({{0, File(1, "a", "c")}, {0, File(2, "b", "d")}});
    ExpectCompaction(Pick(two, SeekCompaction{.level = 0, .file = two->files(0)[1]}), 0, {1, 2},
                     {});
}

TEST_F(CompactionPickerTest, AddsBoundaryFilesThatShareAUserKey) {
    // Files 21, 24, and 25 split descending history of "k". Moving k@5 without
    // k@3/k@1 would let the shallower older records decide a stale point read.
    const auto level = Make({{1, File(21, Key("a", 9), Key("k", 5), 4 * MiB)},
                             {1, File(24, Key("k", 3), Key("k", 2), 4 * MiB)},
                             {1, File(25, Key("k", 1), Key("m", 1), 4 * MiB)},
                             {1, File(26, "n", "p")}});
    const std::optional<Compaction> compaction = Pick(level);
    ExpectCompaction(compaction, 1, {21, 24, 25}, {});
    ExpectPointer(compaction, Key("m", 1));

    // The next level's inputs get their boundary files too.
    const auto next = Make({{1, File(30, "a", "c", 11 * MiB)},
                            {2, File(40, Key("b", 9), Key("d", 5))},
                            {2, File(41, Key("d", 3), Key("f", 1))},
                            {2, File(42, "g", "h")}});
    ExpectCompaction(Pick(next), 1, {30}, {40, 41});
}

TEST_F(CompactionPickerTest, ExpandsLevelInputsThatKeepTheNextLevelInputs) {
    // File 59 fills the level without overlapping the others.
    const auto grow = [&](std::uint64_t size, std::uint64_t next_size) {
        return Make({{1, File(50, "a", "b", size)},
                     {1, File(51, "c", "d", size)},
                     {1, File(59, "x", "z", 10 * MiB)},
                     {2, File(60, "b", "c", next_size)}});
    };

    const std::optional<Compaction> expanded = Pick(grow(5000, 5000));
    ExpectCompaction(expanded, 1, {50, 51}, {60});
    ExpectPointer(expanded, Key("d", 1));
    ExpectCompaction(Pick(grow(10000, 4999)), 1, {50, 51}, {60});
    // The expanded inputs must total less than 25 times the target file size.
    const std::optional<Compaction> at_limit = Pick(grow(10000, 5000));
    ExpectCompaction(at_limit, 1, {50}, {60});
    ExpectPointer(at_limit, Key("b", 1));

    // Expanding must not add next-level inputs.
    ExpectCompaction(Pick(Make({{1, File(50, "a", "b")},
                                {1, File(51, "c", "d")},
                                {1, File(59, "x", "z", 10 * MiB)},
                                {2, File(60, "b", "c")},
                                {2, File(61, "d", "e")}})),
                     1, {50}, {60});
}

TEST_F(CompactionPickerTest, CollectsTheGrandparentsOfTheWholeRange) {
    ExpectCompaction(Pick(Make({{1, File(70, "c", "e", 11 * MiB)},
                                {2, File(71, "d", "g")},
                                {3, File(80, "a", "b")},
                                {3, File(81, "d", "d")},
                                {3, File(82, "f", "h")},
                                {3, File(83, "x", "y")}})),
                     1, {70}, {71}, {81, 82});

    // Level 4's grandparents are in level 6, and level 5 has none.
    const auto deep = Make({{4, File(90, "a", "b")},
                            {5, File(91, "a", "c")},
                            {6, File(95, "a", "a")},
                            {6, File(96, "z", "z")}});
    ExpectCompaction(Pick(deep, SeekCompaction{.level = 4, .file = deep->files(4)[0]}), 4, {90},
                     {91}, {95});
    ExpectCompaction(Pick(deep, SeekCompaction{.level = 5, .file = deep->files(5)[0]}), 5, {91},
                     {95}, {});
}

TEST_F(CompactionPickerTest, ExpansionUpdatesGrandparentsAndRetainsOriginalFileOwners) {
    for (const std::uint64_t next_size : {4999U, 5000U}) {
        SCOPED_TRACE(next_size);
        auto version = Make({{1, File(50, "a", "b", 10000)},
                             {1, File(51, "c", "h", 10000)},
                             {1, File(59, "x", "z", 10 * MiB)},
                             {2, File(60, "b", "c", next_size)},
                             {3, File(70, "b", "b")},
                             {3, File(71, "f", "g")}});
        const bool admitted = next_size == 4999;
        std::weak_ptr<const Version> owner = version;
        const auto compaction = Pick(version);
        ExpectCompaction(compaction, 1, admitted ? Numbered{50, 51} : Numbered{50}, {60},
                         admitted ? Numbered{70, 71} : Numbered{70});
        ExpectPointer(compaction, Key(admitted ? "h" : "b", 1));
        ASSERT_TRUE(compaction.has_value());
        EXPECT_EQ(compaction->inputs[0][0].get(), version->files(1)[0].get());
        EXPECT_EQ(compaction->inputs[1][0].get(), version->files(2)[0].get());
        if (admitted) {
            EXPECT_EQ(compaction->inputs[0][1].get(), version->files(1)[1].get());
            EXPECT_EQ(compaction->grandparents[1].get(), version->files(3)[1].get());
        }
        version.reset();
        EXPECT_FALSE(owner.expired());
        EXPECT_EQ(AsStringView(compaction->compact_pointer.user_key()), admitted ? "h" : "b");
        EXPECT_EQ(AsStringView(compaction->inputs[1][0]->largest.user_key()), "c");
        EXPECT_EQ(AsStringView(compaction->grandparents.back()->largest.user_key()),
                  admitted ? "g" : "b");
    }
}

TEST_F(CompactionPickerTest, ExpandedNextInputsKeepTheirBoundaryChain) {
    const auto version = Make({{1, File(50, "a", "b")},
                               {1, File(51, "c", "d")},
                               {1, File(59, "x", "z", 10 * MiB)},
                               {2, File(60, Key("b", 9), Key("k", 5))},
                               {2, File(61, Key("k", 3), Key("m", 1))},
                               {3, File(70, "l", "m")}});
    const auto compaction = Pick(version);
    ExpectCompaction(compaction, 1, {50, 51}, {60, 61}, {70});
    ExpectPointer(compaction, Key("d", 1));
}

TEST(CompactionPickerTrackingTest, RejectedBudgetSuppressesExpandedNextSelection) {
    for (const std::uint64_t next_size : {4999U, 5000U}) {
        ExpansionTrackingComparator user_comparator;
        const InternalKeyComparator comparator(user_comparator);
        const auto version = MakeVersion(comparator, {{1, File(50, "a", "b", 10000)},
                                                      {1, File(51, "c", "h", 10000)},
                                                      {1, File(59, "x", "z", 10 * MiB)},
                                                      {2, File(60, "b", "c", next_size)},
                                                      {2, File(61, "f", "g")}});
        std::array<std::optional<InternalKey>, NumLevels> pointers{};
        user_comparator.expanded_next_comparisons = 0;
        const auto compaction =
            PickCompaction(version, comparator, pointers, std::nullopt, TargetFileSize);
        ASSERT_TRUE(compaction.has_value());
        EXPECT_EQ(Numbers(compaction->inputs[0]), (Numbered{50}));
        EXPECT_EQ(Numbers(compaction->inputs[1]), (Numbered{60}));
        EXPECT_EQ(user_comparator.expanded_next_comparisons, next_size == 4999 ? 1 : 0);
    }
}

TEST_F(CompactionPickerTest, MovesOneFileWithFewGrandparentBytes) {
    const auto move = [&](std::uint64_t grandparent_size) {
        return Pick(
            Make({{1, File(70, "c", "e", 11 * MiB)}, {3, File(80, "d", "d", grandparent_size)}}));
    };

    const std::optional<Compaction> at_limit = move(10000);
    ASSERT_TRUE(at_limit.has_value());
    EXPECT_TRUE(IsTrivialMove(*at_limit, TargetFileSize));
    EXPECT_FALSE(IsTrivialMove(*at_limit, TargetFileSize - 1));
    const std::optional<Compaction> over = move(10001);
    ASSERT_TRUE(over.has_value());
    EXPECT_FALSE(IsTrivialMove(*over, TargetFileSize));

    // More than one input, or a next-level input, needs merging.
    const std::optional<Compaction> expanded = Pick(Make({{1, File(50, "a", "b")},
                                                          {1, File(51, "c", "d")},
                                                          {1, File(59, "x", "z", 10 * MiB)},
                                                          {2, File(60, "b", "c")}}));
    ASSERT_TRUE(expanded.has_value());
    EXPECT_FALSE(IsTrivialMove(*expanded, TargetFileSize));
    const std::optional<Compaction> merged =
        Pick(Make({{1, File(70, "c", "e", 11 * MiB)}, {2, File(71, "d", "g")}}));
    ASSERT_TRUE(merged.has_value());
    EXPECT_FALSE(IsTrivialMove(*merged, TargetFileSize));
}

TEST_F(CompactionPickerTest, EditsRemoveTheInputsAndRecordThePointer) {
    const std::optional<Compaction> compaction = Pick(Make({{1, File(50, "a", "b")},
                                                            {1, File(51, "c", "d")},
                                                            {1, File(59, "x", "z", 10 * MiB)},
                                                            {2, File(60, "b", "c")}}));
    ASSERT_TRUE(compaction.has_value());

    const VersionEdit edit = CompactionEdit(*compaction);

    EXPECT_EQ(edit.deleted_files(), (std::set<DeletedFile>{{.level = 1, .number = 50},
                                                           {.level = 1, .number = 51},
                                                           {.level = 2, .number = 60}}));
    ASSERT_EQ(edit.compact_pointers().size(), 1U);
    EXPECT_EQ(edit.compact_pointers()[0].level, 1U);
    EXPECT_EQ(comparator_.Compare(edit.compact_pointers()[0].key, Key("d", 1)), 0);
    EXPECT_TRUE(edit.new_files().empty());
    EXPECT_FALSE(edit.log_number().has_value());
    EXPECT_FALSE(edit.next_file_number().has_value());
}

TEST_F(CompactionPickerTest, AppliesATrivialMoveThroughItsEdit) {
    const auto version = Make({{1, File(70, "c", "e", 11 * MiB)}, {3, File(80, "a", "z")}});
    const std::optional<Compaction> compaction = Pick(version);
    ASSERT_TRUE(compaction.has_value());
    ASSERT_TRUE(IsTrivialMove(*compaction, TargetFileSize));

    VersionEdit edit = CompactionEdit(*compaction);
    ASSERT_TRUE(edit.AddFile(compaction->level + 1, *compaction->inputs[0][0]).has_value());
    VersionBuilder builder(comparator_, *version);
    ASSERT_TRUE(builder.Apply(edit).has_value());
    const Result<Version> moved = builder.Build();

    ASSERT_TRUE(moved.has_value());
    EXPECT_TRUE(moved->files(1).empty());
    EXPECT_EQ(Numbers(moved->files(2)), (Numbered{70}));
    EXPECT_EQ(Numbers(moved->files(3)), (Numbered{80}));
}

TEST(CompactionPickerReverseTest, OrdersKeysWithTheVersionsComparator) {
    const ReverseComparator reverse;
    const InternalKeyComparator comparator(reverse);
    // In reverse order, "z" comes first.
    const auto version = MakeVersion(comparator, {{0, File(1, "g", "e")},
                                                  {0, File(2, "e", "c")},
                                                  {0, File(3, "c", "a")},
                                                  {0, File(4, "z", "x")}});
    std::array<std::optional<InternalKey>, NumLevels> pointers{};
    pointers[0] = Key("x", 1);

    const std::optional<Compaction> compaction =
        PickCompaction(version, comparator, pointers, std::nullopt, TargetFileSize);

    ASSERT_TRUE(compaction.has_value());
    EXPECT_EQ(Numbers(compaction->inputs[0]), (Numbered{1, 2, 3}));
    EXPECT_EQ(comparator.Compare(compaction->compact_pointer, Key("a", 1)), 0);
}

TEST_F(CompactionPickerTest, DynamicLevelBytesScalesTargetsBackwardPreventsJumpOverAndDrainsUpperLevels) {
    CompactionPolicy dynamic;
    dynamic.dynamic_level_bytes = true;
    dynamic.max_bytes_for_level_base = 10 * MiB;
    dynamic.max_bytes_for_level_multiplier = 10.0;

    // 1. Empty DB: L0 compacts directly to L6 (base_level == 6), and L6 target is base_bytes.
    {
        const auto empty = Make({});
        const LevelTargets targets = ComputeLevelTargets(*empty, dynamic);
        EXPECT_EQ(targets.base_level, 6U);
        EXPECT_DOUBLE_EQ(targets.max_bytes[6], static_cast<double>(10 * MiB));
        for (std::uint32_t lvl = 1; lvl < 6; ++lvl) {
            EXPECT_DOUBLE_EQ(targets.max_bytes[lvl], 0.0);
        }

        const auto four_l0 =
            Make({{0, File(1, "a", "b")}, {0, File(2, "c", "d")}, {0, File(3, "e", "f")},
                  {0, File(4, "g", "h")}});
        const auto picked =
            PickCompaction(four_l0, comparator_, pointers_, std::nullopt, TargetFileSize, dynamic);
        ASSERT_TRUE(picked.has_value());
        EXPECT_EQ(picked->level, 0U);
        EXPECT_EQ(picked->output_level, 6U);
        EXPECT_TRUE(picked->grandparents.empty());
        EXPECT_TRUE(IsTrivialMove(*picked, TargetFileSize));

        // Manual PickRangeCompaction from L0 also targets L6 directly in dynamic mode.
        const auto manual = PickRangeCompaction(four_l0, comparator_, 0, std::nullopt,
                                                std::nullopt, TargetFileSize, false, dynamic);
        ASSERT_TRUE(manual.has_value());
        EXPECT_EQ(manual->output_level, 6U);
    }

    // 2. L6 = 50 MiB -> base_level = L5 with target 5 MiB (10% of L6); L6 = 500 MiB -> base_level = L4.
    {
        const auto medium = Make({{0, File(1, "a", "c")},
                                  {0, File(2, "d", "e")},
                                  {0, File(3, "f", "g")},
                                  {0, File(4, "h", "i")},
                                  {5, File(50, "a", "b", 2 * MiB)},
                                  {6, File(60, "a", "z", 50 * MiB)}});
        const LevelTargets targets = ComputeLevelTargets(*medium, dynamic);
        EXPECT_EQ(targets.base_level, 5U);
        EXPECT_DOUBLE_EQ(targets.max_bytes[6], static_cast<double>(50 * MiB));
        EXPECT_DOUBLE_EQ(targets.max_bytes[5], static_cast<double>(5 * MiB));
        EXPECT_DOUBLE_EQ(targets.max_bytes[4], 0.0);

        const auto picked =
            PickCompaction(medium, comparator_, pointers_, std::nullopt, TargetFileSize, dynamic);
        ASSERT_TRUE(picked.has_value());
        EXPECT_EQ(picked->level, 0U);
        EXPECT_EQ(picked->output_level, 5U);
        EXPECT_EQ(Numbers(picked->inputs[1]), (Numbered{50}));
        EXPECT_EQ(Numbers(picked->grandparents), (Numbered{60}));

        // CompactionEdit deletes inputs[0] from level 0 and inputs[1] from output_level (5).
        const VersionEdit edit = CompactionEdit(*picked);
        EXPECT_EQ(edit.deleted_files(),
                  (std::set<DeletedFile>{{.level = 0, .number = 1}, {.level = 5, .number = 50}}));
    }
    {
        const auto large = Make({{6, File(60, "a", "z", 500 * MiB)}});
        const LevelTargets targets = ComputeLevelTargets(*large, dynamic);
        EXPECT_EQ(targets.base_level, 4U);
        EXPECT_DOUBLE_EQ(targets.max_bytes[6], static_cast<double>(500 * MiB));
        EXPECT_DOUBLE_EQ(targets.max_bytes[5], static_cast<double>(50 * MiB));
        EXPECT_DOUBLE_EQ(targets.max_bytes[4], static_cast<double>(5 * MiB));
    }
    // Huge L6 (> base * mult^5) pushes target_base all the way up to L1 (loop stops at target_base == 1).
    {
        CompactionPolicy small_mult = dynamic;
        small_mult.max_bytes_for_level_base = 1 * MiB;
        small_mult.max_bytes_for_level_multiplier = 2.0;
        const auto huge = Make({{6, File(60, "a", "z", 128 * MiB)}});
        const LevelTargets targets = ComputeLevelTargets(*huge, small_mult);
        EXPECT_EQ(targets.base_level, 1U);
        EXPECT_DOUBLE_EQ(targets.max_bytes[1], static_cast<double>(4 * MiB));
        EXPECT_DOUBLE_EQ(targets.max_bytes[6], static_cast<double>(128 * MiB));
    }

    // 3. Existing non-empty shallower level prevents L0 from jumping over it (both when the
    //    shallower level wins score to drain down AND when L0 wins score or seek compaction).
    {
        const auto legacy = Make({{0, File(1, "a", "b")},
                                  {0, File(2, "c", "d")},
                                  {0, File(3, "e", "f")},
                                  {0, File(4, "g", "h")},
                                  {1, File(10, "a", "z", 20 * MiB)}});
        const LevelTargets targets = ComputeLevelTargets(*legacy, dynamic);
        EXPECT_EQ(targets.base_level, 1U);
        EXPECT_DOUBLE_EQ(targets.max_bytes[1], 0.0);

        const CompactionScore score = ScoreCompaction(*legacy, dynamic);
        EXPECT_EQ(score.level, 1U);
        EXPECT_DOUBLE_EQ(score.score, 3.0);

        const auto picked =
            PickCompaction(legacy, comparator_, pointers_, std::nullopt, TargetFileSize, dynamic);
        ASSERT_TRUE(picked.has_value());
        EXPECT_EQ(picked->level, 1U);
        EXPECT_EQ(picked->output_level, 2U);
    }
    // L0 wins score (8 files -> score 2.0 > L2 drain score 1.1) with L1 empty, L2 non-empty,
    // L6 = 50 MiB (target_base = 5): L0 MUST compact into L2 (base_level == 2), never L5!
    {
        const auto l0_wins = Make({{0, File(1, "a", "b")},
                                   {0, File(2, "c", "d")},
                                   {0, File(3, "e", "f")},
                                   {0, File(4, "g", "h")},
                                   {0, File(5, "i", "j")},
                                   {0, File(6, "k", "l")},
                                   {0, File(7, "m", "n")},
                                   {0, File(8, "o", "p")},
                                   {2, File(20, "a", "c", 1 * MiB)},
                                   {6, File(60, "a", "z", 50 * MiB)}});
        const auto picked =
            PickCompaction(l0_wins, comparator_, pointers_, std::nullopt, TargetFileSize, dynamic);
        ASSERT_TRUE(picked.has_value());
        EXPECT_EQ(picked->level, 0U);
        EXPECT_EQ(picked->output_level, 2U);
        EXPECT_EQ(Numbers(picked->inputs[1]), (Numbered{20}));
        // Also verify L0 seek compaction in dynamic mode targets base_level (6 when L1..L5 empty).
        const auto seek_v = Make({{0, File(1, "a", "b")}, {6, File(60, "a", "c")}});
        const auto seek_picked =
            PickCompaction(seek_v, comparator_, pointers_,
                           SeekCompaction{.level = 0, .file = seek_v->files(0)[0]}, TargetFileSize,
                           dynamic);
        ASSERT_TRUE(seek_picked.has_value());
        EXPECT_EQ(seek_picked->level, 0U);
        EXPECT_EQ(seek_picked->output_level, 6U);
        EXPECT_EQ(Numbers(seek_picked->inputs[1]), (Numbered{60}));
    }
    // Dataset shrink: L6 shrinks below base_bytes while L4 still holds data -> L4 drains.
    {
        const auto shrunk = Make({{4, File(40, "a", "b", 2 * MiB)}, {6, File(60, "c", "d", 1 * MiB)}});
        const CompactionScore score = ScoreCompaction(*shrunk, dynamic);
        EXPECT_EQ(score.level, 4U);
        EXPECT_GT(score.score, 1.0);
    }

    // 4. Static custom policy and defensive handling of non-finite (±Inf/NaN) / negative multipliers.
    {
        CompactionPolicy custom;
        custom.dynamic_level_bytes = false;
        custom.max_bytes_for_level_base = 2 * MiB;
        custom.max_bytes_for_level_multiplier = 4.0;
        const auto empty = Make({});
        const LevelTargets targets = ComputeLevelTargets(*empty, custom);
        EXPECT_EQ(targets.base_level, 1U);
        EXPECT_DOUBLE_EQ(targets.max_bytes[1], static_cast<double>(2 * MiB));
        EXPECT_DOUBLE_EQ(targets.max_bytes[2], static_cast<double>(8 * MiB));

        for (const double bad_mult : {std::numeric_limits<double>::quiet_NaN(),
                                      std::numeric_limits<double>::infinity(),
                                      -std::numeric_limits<double>::infinity(), -5.0}) {
            CompactionPolicy malformed;
            malformed.dynamic_level_bytes = true;
            malformed.max_bytes_for_level_base = 0;
            malformed.max_bytes_for_level_multiplier = bad_mult;
            const LevelTargets safe = ComputeLevelTargets(*empty, malformed);
            EXPECT_EQ(safe.base_level, 6U);
            EXPECT_DOUBLE_EQ(safe.max_bytes[6], 1.0);
        }
    }
}

}  // namespace
}  // namespace modern_leveldb
