#include "engine/lookup.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/build_table.h"
#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "memory/memtable.h"
#include "metadata/filenames.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/hash.h"
#include "modern_leveldb/base/result.h"
#include "support/memory_file_system.h"
#include "table/table.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;

template <typename T>
concept LookupWith = requires(const MemTable& memtable, const Version& version, TableCache& cache,
                              T&& comparator, const LookupKey& key, std::vector<std::byte>& value,
                              std::optional<SeekCharge>& seek) {
    LookupValue(memtable, nullptr, version, cache, std::forward<T>(comparator), key, value, seek);
};
static_assert(LookupWith<const InternalKeyComparator&>);
static_assert(!LookupWith<InternalKeyComparator>);

// Orders keys by their bytes in reverse.
class ReverseComparator final : public Comparator {
public:
    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        return BytewiseComparator().Compare(right, left);
    }
    std::string_view Name() const noexcept override { return "test.Reverse"; }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}
};

class BoundaryTrackingComparator final : public Comparator {
public:
    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        const auto tracked = [](ByteView key) {
            return AsStringView(key).starts_with("zz-later-");
        };
        if (tracked(left) || tracked(right)) {
            ++later_comparisons_;
        }
        return BytewiseComparator().Compare(left, right);
    }
    std::string_view Name() const noexcept override { return "test.BoundaryTracking"; }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}

    void Reset() const noexcept { later_comparisons_ = 0; }
    [[nodiscard]] std::size_t later_comparisons() const noexcept { return later_comparisons_; }

private:
    mutable std::size_t later_comparisons_ = 0;
};

struct Entry {
    std::string_view key;
    SequenceNumber sequence;
    std::string_view value;
    ValueKind kind = ValueKind::Value;
};

Entry Deleted(std::string_view key, SequenceNumber sequence) {
    return {.key = key, .sequence = sequence, .value = {}, .kind = ValueKind::Deletion};
}

void Fill(MemTable& memtable, std::initializer_list<Entry> entries) {
    for (const Entry& entry : entries) {
        memtable.Add(entry.sequence, entry.kind, AsBytes(entry.key),
                     entry.kind == ValueKind::Value ? AsBytes(entry.value) : ByteView());
    }
}

// Looks up keys in tables that it writes through one file system, reporting
// which tables each lookup searches. Lookups use a table cache that caches
// nothing, so every table a lookup searches is opened.
class DatabaseEngine {
public:
    explicit DatabaseEngine(const Comparator& user_comparator, TableOptions table_options = {},
                            std::size_t lookup_capacity = 0, bool reuse_readers = false)
        : user_comparator_(user_comparator),
          comparator_(user_comparator),
          table_options_(table_options),
          cache_(file_system_, directory_, comparator_, table_options_, 100),
          lookup_cache_(file_system_, directory_, comparator_, table_options_, lookup_capacity,
                        reuse_readers) {}

    FileMetadata WriteTable(std::uint64_t number, std::initializer_list<Entry> entries) {
        MemTable memtable(user_comparator_);
        Fill(memtable, entries);
        auto built =
            BuildTable(file_system_, directory_, comparator_, {}, cache_, memtable, number);
        EXPECT_TRUE(built.has_value() && built->has_value());
        return std::move(built).value().value();
    }

    Version MakeVersion(std::span<const std::pair<std::uint32_t, FileMetadata>> files) {
        VersionEdit edit;
        for (const auto& [level, file] : files) {
            EXPECT_TRUE(edit.AddFile(level, file).has_value());
        }
        VersionBuilder builder(comparator_, Version());
        EXPECT_TRUE(builder.Apply(edit).has_value());
        auto version = builder.Build();
        EXPECT_TRUE(version.has_value());
        return version.has_value() ? std::move(*version) : Version();
    }

    Version MakeVersion(std::initializer_list<std::pair<std::uint32_t, FileMetadata>> files) {
        return MakeVersion(std::span<const std::pair<std::uint32_t, FileMetadata>>(files));
    }

    Result<bool> Read(std::string_view user_key, SequenceNumber sequence, const Version& version,
                      std::vector<std::byte>& value, const MemTable* memtable = nullptr,
                      const MemTable* immutable = nullptr, const TableReadOptions& options = {},
                      std::optional<SeekCharge>* charged = nullptr) {
        const MemTable empty(user_comparator_);
        auto key = LookupKey::Create(AsBytes(user_key), sequence);
        EXPECT_TRUE(key.has_value());
        read_start_ = file_system_.operations().size();
        std::optional<SeekCharge> seek;
        Result<bool> read = LookupValue(memtable != nullptr ? *memtable : empty, immutable, version,
                                        lookup_cache_, comparator_, *key, value, seek, options);
        if (charged != nullptr) {
            *charged = seek;
        }
        return read;
    }

    Result<std::optional<std::vector<std::byte>>> TryLookup(std::string_view user_key,
                                                            SequenceNumber sequence,
                                                            const Version& version,
                                                            const MemTable* memtable = nullptr,
                                                            const MemTable* immutable = nullptr,
                                                            const TableReadOptions& options = {}) {
        std::vector<std::byte> value;
        Result<bool> read = Read(user_key, sequence, version, value, memtable, immutable, options);
        if (!read.has_value()) {
            return std::unexpected(std::move(read).error());
        }
        if (!*read) {
            return std::optional<std::vector<std::byte>>();
        }
        return std::optional<std::vector<std::byte>>(std::move(value));
    }

    // Returns the value, or "<none>" for an absent key.
    std::string Lookup(std::string_view user_key, SequenceNumber sequence, const Version& version,
                       const MemTable* memtable = nullptr, const MemTable* immutable = nullptr,
                       const TableReadOptions& options = {}) {
        auto value = TryLookup(user_key, sequence, version, memtable, immutable, options);
        EXPECT_TRUE(value.has_value()) << value.error().ToString();
        if (!value.has_value() || !value->has_value()) {
            return "<none>";
        }
        return std::string(AsStringView(**value));
    }

    // The tables that the last lookup searched, by number.
    std::set<std::uint64_t> SearchedTables() const {
        const std::vector<std::uint64_t> numbers = SearchedTableOrder();
        return {numbers.begin(), numbers.end()};
    }

    std::vector<std::uint64_t> SearchedTableOrder() const {
        std::vector<std::uint64_t> numbers;
        const std::vector<std::string>& operations = file_system_.operations();
        for (std::size_t index = read_start_; index < operations.size(); ++index) {
            constexpr std::string_view Opened = "open_random_access ";
            if (operations[index].starts_with(Opened)) {
                const auto parsed = ParseFileName(operations[index].substr(Opened.size()));
                EXPECT_TRUE(parsed.has_value() && parsed->type == FileType::Table);
                numbers.push_back(parsed.has_value() ? parsed->number : 0);
            }
        }
        return numbers;
    }

    const Comparator& user_comparator() const noexcept { return user_comparator_; }
    MemoryFileSystem& file_system() noexcept { return file_system_; }
    TableCache& lookup_cache() noexcept { return lookup_cache_; }
    const std::filesystem::path& directory() const noexcept { return directory_; }

private:
    const Comparator& user_comparator_;
    InternalKeyComparator comparator_;
    TableOptions table_options_;
    MemoryFileSystem file_system_;
    const std::filesystem::path directory_ = std::filesystem::path("db");
    TableCache cache_;
    TableCache lookup_cache_;
    std::size_t read_start_ = 0;
};

using Tables = std::set<std::uint64_t>;

TEST(LookupTest, PointLookupRoutesThroughTheWeakReaderOperationRatherThanAlwaysPromotingFind) {
    std::array<std::uint64_t, 3> numbers{};
    std::array<bool, 64> hint_positions{};
    std::size_t count = 0;
    for (std::uint64_t candidate = 1; count < numbers.size(); ++candidate) {
        std::array<std::byte, 8> key{};
        EncodeFixed64(key, candidate);
        const auto hash = Hash32(key, 0);
        if ((hash >> 28U) == 0 && !hint_positions[hash & 63U]) {
            numbers[count++] = candidate;
            hint_positions[hash & 63U] = true;
        }
    }
    DatabaseEngine database(BytewiseComparator(), {}, 32, true);
    const Version version = database.MakeVersion({
        {1, database.WriteTable(numbers[0], {{"a", 1, "A"}})},
        {1, database.WriteTable(numbers[1], {{"b", 1, "B"}})},
        {1, database.WriteTable(numbers[2], {{"c", 1, "C"}})},
    });
    EXPECT_EQ(database.Lookup("a", 100, version), "A");
    EXPECT_EQ(database.Lookup("b", 100, version), "B");
    EXPECT_EQ(database.Lookup("a", 100, version), "A");
    EXPECT_EQ(database.Lookup("c", 100, version), "C");
    EXPECT_EQ(database.Lookup("a", 100, version), "A");
    EXPECT_EQ(database.SearchedTables(), Tables{numbers[0]});
}

TEST(LookupTest, ReadsTheMemtablesBeforeTheVersion) {
    DatabaseEngine database(BytewiseComparator());
    const Version version =
        database.MakeVersion({{0, database.WriteTable(5, {{"a", 1, "table"},
                                                          {"b", 2, "table"},
                                                          {"c", 3, "table"},
                                                          {"d", 4, "table"},
                                                          {"e", 5, "table"}})}});
    MemTable memtable(database.user_comparator());
    Fill(memtable, {{"a", 20, "memtable"}, Deleted("b", 21)});
    MemTable immutable(database.user_comparator());
    Fill(immutable, {{"a", 10, "immutable"}, {"c", 11, "immutable"}, Deleted("d", 12)});

    EXPECT_EQ(database.Lookup("a", 100, version, &memtable, &immutable), "memtable");
    EXPECT_EQ(database.Lookup("b", 100, version, &memtable, &immutable), "<none>");
    EXPECT_EQ(database.Lookup("c", 100, version, &memtable, &immutable), "immutable");
    EXPECT_EQ(database.Lookup("d", 100, version, &memtable, &immutable), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{});
    EXPECT_EQ(database.Lookup("e", 100, version, &memtable, &immutable), "table");
    EXPECT_EQ(database.SearchedTables(), Tables{5});
    EXPECT_EQ(database.Lookup("f", 100, version, &memtable, &immutable), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{});

    // Without an immutable memtable, the version decides.
    EXPECT_EQ(database.Lookup("c", 100, version, &memtable), "table");
    EXPECT_EQ(database.Lookup("d", 100, version, &memtable), "table");
}

TEST(LookupTest, SeesOnlyEntriesAtOrBeforeTheSequence) {
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion(
        {{0, database.WriteTable(5, {{"deleted", 10, "table"}, {"key", 10, "table"}})}});
    MemTable memtable(database.user_comparator());
    Fill(memtable, {{"key", 30, "memtable"}, Deleted("deleted", 30)});
    MemTable immutable(database.user_comparator());
    Fill(immutable, {{"key", 20, "immutable"}});

    EXPECT_EQ(database.Lookup("key", 40, version, &memtable, &immutable), "memtable");
    EXPECT_EQ(database.Lookup("key", 30, version, &memtable, &immutable), "memtable");
    EXPECT_EQ(database.Lookup("key", 25, version, &memtable, &immutable), "immutable");
    EXPECT_EQ(database.Lookup("key", 15, version, &memtable, &immutable), "table");
    EXPECT_EQ(database.Lookup("key", 5, version, &memtable, &immutable), "<none>");
    EXPECT_EQ(database.Lookup("deleted", 40, version, &memtable, &immutable), "<none>");
    EXPECT_EQ(database.Lookup("deleted", 20, version, &memtable, &immutable), "table");
}

TEST(LookupTest, MemoryDecisionsResetSeekAndOwnValuesAfterSourceRelease) {
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion({{0, database.WriteTable(5, {{"k", 1, "old"}})}});
    const InternalKeyComparator comparator(database.user_comparator());
    const auto key = LookupKey::Create(AsBytes("k"), 100);
    ASSERT_TRUE(key.has_value());
    const ByteView sentinel = AsBytes("sentinel");
    for (const bool from_immutable : {false, true}) {
        for (const Entry entry : {Entry{"k", 30, "owned"}, Entry{"k", 30, ""}, Deleted("k", 30)}) {
            SCOPED_TRACE(from_immutable);
            SCOPED_TRACE(entry.value);
            SCOPED_TRACE(static_cast<int>(entry.kind));
            std::vector<std::byte> value(sentinel.begin(), sentinel.end());
            std::optional<SeekCharge> seek = SeekCharge{.level = 0, .file = &version.files(0)[0]};
            const std::size_t before = database.file_system().operations().size();
            {
                MemTable mutable_source(database.user_comparator());
                MemTable immutable_source(database.user_comparator());
                Fill(immutable_source, {{"k", 20, "older immutable"}});
                Fill(from_immutable ? immutable_source : mutable_source, {entry});
                const auto read =
                    LookupValue(mutable_source, &immutable_source, version, database.lookup_cache(),
                                comparator, *key, value, seek);
                ASSERT_TRUE(read.has_value());
                EXPECT_EQ(*read, entry.kind == ValueKind::Value);
                EXPECT_FALSE(seek.has_value());
                EXPECT_EQ(database.file_system().operations().size(), before);
            }
            EXPECT_EQ(AsStringView(value),
                      entry.kind == ValueKind::Value ? entry.value : "sentinel");
        }
    }
}

TEST(LookupTest, MemoryMissResetsSeekAndPreservesOutput) {
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion({{0, database.WriteTable(5, {{"k", 1, "old"}})}});
    const InternalKeyComparator comparator(database.user_comparator());
    const MemTable empty(database.user_comparator());
    const auto key = LookupKey::Create(AsBytes("zz"), 100);
    ASSERT_TRUE(key.has_value());
    const ByteView sentinel = AsBytes("sentinel");
    for (const MemTable* immutable : {static_cast<const MemTable*>(nullptr), &empty}) {
        std::vector<std::byte> value(sentinel.begin(), sentinel.end());
        std::optional<SeekCharge> seek = SeekCharge{.level = 0, .file = &version.files(0)[0]};
        const std::size_t before = database.file_system().operations().size();
        const auto read = LookupValue(empty, immutable, version, database.lookup_cache(),
                                      comparator, *key, value, seek);
        ASSERT_TRUE(read.has_value());
        EXPECT_FALSE(*read);
        EXPECT_FALSE(seek.has_value());
        EXPECT_EQ(AsStringView(value), "sentinel");
        EXPECT_EQ(database.file_system().operations().size(), before);
    }
}

TEST(LookupTest, VisitsMissingLevelZeroFilesInOrderBeforeADeeperDecision) {
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion(
        {{0, database.WriteTable(9, {{"a", 50, "a9"}, {"z", 50, "z9"}})},
         {0, database.WriteTable(7, {{"b", 40, "b7"}, {"y", 40, "y7"}})},
         {0, database.WriteTable(5, {{"c", 30, "c5"}, Deleted("k", 30), {"x", 30, "x5"}})},
         {2, database.WriteTable(10, {{"k", 1, "deeper"}})}});
    std::vector<std::byte> value;
    std::optional<SeekCharge> seek;
    const auto read = database.Read("k", 20, version, value, nullptr, nullptr, {}, &seek);
    ASSERT_TRUE(read.has_value());
    EXPECT_TRUE(*read);
    EXPECT_EQ(AsStringView(value), "deeper");
    EXPECT_EQ(database.SearchedTableOrder(), (std::vector<std::uint64_t>{9, 7, 5, 10}));
    ASSERT_TRUE(seek.has_value());
    EXPECT_EQ(seek->level, 0U);
    EXPECT_EQ(seek->file, &version.files(0)[0]);

    const ByteView sentinel = AsBytes("sentinel");
    value.assign(sentinel.begin(), sentinel.end());
    const auto deleted = database.Read("k", 100, version, value, nullptr, nullptr, {}, &seek);
    ASSERT_TRUE(deleted.has_value());
    EXPECT_FALSE(*deleted);
    EXPECT_EQ(AsStringView(value), "sentinel");
    EXPECT_EQ(database.SearchedTableOrder(), (std::vector<std::uint64_t>{9, 7, 5}));
    ASSERT_TRUE(seek.has_value());
    EXPECT_EQ(seek->file, &version.files(0)[0]);
}

TEST(LookupTest, SearchesLevel0FilesFromNewestToOldest) {
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion(
        {{0,
          database.WriteTable(5, {{"a", 1, "a5"}, {"k", 2, "k5"}, {"m", 4, "m5"}, {"z", 3, "z5"}})},
         {0, database.WriteTable(6, {{"x", 5, "x6"}})},
         {0, database.WriteTable(7, {{"k", 10, "k7"}, Deleted("m", 11)})}});

    EXPECT_EQ(database.Lookup("k", 100, version), "k7");
    EXPECT_EQ(database.SearchedTables(), Tables{7});
    EXPECT_EQ(database.Lookup("k", 5, version), "k5");
    EXPECT_EQ(database.SearchedTables(), (Tables{5, 7}));
    EXPECT_EQ(database.Lookup("m", 100, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{7});
    EXPECT_EQ(database.Lookup("m", 10, version), "m5");
    // File 6 is newer than file 5, although file 5 sorts first by key.
    EXPECT_EQ(database.Lookup("x", 100, version), "x6");
    EXPECT_EQ(database.SearchedTables(), Tables{6});
    EXPECT_EQ(database.Lookup("b", 100, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{5});
    EXPECT_EQ(database.Lookup("0", 100, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{});
}

TEST(LookupTest, SearchesOneFilePerDeeperLevel) {
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion(
        {{0, database.WriteTable(13, {{"c", 50, "c13"}})},
         {1, database.WriteTable(10, {{"b", 1, "b10"}, {"c", 1, "c10"}, {"d", 1, "d10"}})},
         {1, database.WriteTable(11, {{"f", 2, "f11"}, Deleted("g", 2), {"h", 2, "h11"}})},
         {2, database.WriteTable(
                 12, {{"c", 3, "c12"}, {"e", 3, "e12"}, {"g", 1, "g12"}, {"i", 3, "i12"}})}});

    EXPECT_EQ(database.Lookup("c", 100, version), "c13");
    EXPECT_EQ(database.SearchedTables(), Tables{13});
    EXPECT_EQ(database.Lookup("c", 40, version), "c10");
    EXPECT_EQ(database.SearchedTables(), (Tables{10, 13}));
    // Between two files, before the first, and after the last.
    EXPECT_EQ(database.Lookup("e", 100, version), "e12");
    EXPECT_EQ(database.SearchedTables(), Tables{12});
    EXPECT_EQ(database.Lookup("a", 100, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{});
    EXPECT_EQ(database.Lookup("i", 100, version), "i12");
    EXPECT_EQ(database.SearchedTables(), Tables{12});
    // A deletion hides a deeper value.
    EXPECT_EQ(database.Lookup("g", 100, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{11});
    EXPECT_EQ(database.Lookup("g", 1, version), "g12");
}

TEST(LookupTest, FindsAUserKeyWhoseVersionsSpanTwoFiles) {
    DatabaseEngine database(BytewiseComparator());
    const Version version =
        database.MakeVersion({{1, database.WriteTable(20, {{"a", 1, "a20"}, {"u", 100, "u100"}})},
                              {1, database.WriteTable(21, {{"u", 50, "u50"}, {"z", 1, "z21"}})}});

    EXPECT_EQ(database.Lookup("u", 150, version), "u100");
    EXPECT_EQ(database.SearchedTables(), Tables{20});
    EXPECT_EQ(database.Lookup("u", 60, version), "u50");
    EXPECT_EQ(database.SearchedTables(), Tables{21});
    EXPECT_EQ(database.Lookup("u", 40, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{21});
}

TEST(LookupTest, UsesTheComparatorsOrder) {
    // In this order, z < y < u < t < s < q < c.
    const ReverseComparator reverse;
    DatabaseEngine database(reverse);
    const Version version = database.MakeVersion(
        {{0, database.WriteTable(30, {{"z", 1, "z30"}, {"t", 2, "t30"}, {"s", 3, "s30"}})},
         {0, database.WriteTable(31, {{"t", 10, "t31"}})},
         {1, database.WriteTable(32, {{"y", 1, "y32"}, {"q", 100, "q100"}})},
         {1, database.WriteTable(33, {{"q", 50, "q50"}, {"c", 1, "c33"}})}});

    EXPECT_EQ(database.Lookup("t", 100, version), "t31");
    EXPECT_EQ(database.SearchedTables(), Tables{31});
    EXPECT_EQ(database.Lookup("z", 100, version), "z30");
    EXPECT_EQ(database.SearchedTables(), Tables{30});
    EXPECT_EQ(database.Lookup("u", 100, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), (Tables{30, 32}));
    EXPECT_EQ(database.Lookup("b", 100, version), "<none>");
    EXPECT_EQ(database.SearchedTables(), Tables{});
    EXPECT_EQ(database.Lookup("q", 150, version), "q100");
    EXPECT_EQ(database.SearchedTables(), Tables{32});
    EXPECT_EQ(database.Lookup("q", 60, version), "q50");
    EXPECT_EQ(database.SearchedTables(), Tables{33});
    EXPECT_EQ(database.Lookup("c", 100, version), "c33");
    EXPECT_EQ(database.SearchedTables(), Tables{33});
}

TEST(LookupTest, ReturnsTableErrors) {
    DatabaseEngine database(BytewiseComparator());
    const FileMetadata level0 = database.WriteTable(40, {{"k", 5, "k40"}});
    const FileMetadata level1 = database.WriteTable(41, {{"a", 1, "a41"}, {"z", 1, "z41"}});
    FileMetadata missing = database.WriteTable(42, {{"a", 1, "a42"}, {"z", 1, "z42"}});
    missing.number = 43;
    database.file_system().Write(TableFileName(database.directory(), 44),
                                 std::vector<std::byte>(100));
    FileMetadata damaged = missing;
    damaged.number = 44;
    damaged.file_size = 100;

    const Version with_missing = database.MakeVersion({{0, level0}, {1, level1}, {2, missing}});
    std::optional<SeekCharge> failed_seek;
    std::vector<std::byte> value;
    const Result<bool> not_found =
        database.Read("m", 100, with_missing, value, nullptr, nullptr, {}, &failed_seek);
    ASSERT_FALSE(not_found.has_value());
    EXPECT_EQ(not_found.error().code(), ErrorCode::NotFound);
    ASSERT_TRUE(failed_seek.has_value());
    EXPECT_EQ(failed_seek->level, 1U);
    EXPECT_EQ((**failed_seek->file).number, 41U);

    const Version with_missing_level0 = database.MakeVersion({{0, missing}});
    failed_seek.reset();
    const Result<bool> level0_not_found =
        database.Read("m", 100, with_missing_level0, value, nullptr, nullptr, {}, &failed_seek);
    ASSERT_FALSE(level0_not_found.has_value());
    EXPECT_EQ(level0_not_found.error().code(), ErrorCode::NotFound);
    EXPECT_FALSE(failed_seek.has_value());

    const Version with_damaged = database.MakeVersion({{2, damaged}});
    const auto corrupt = database.TryLookup("m", 100, with_damaged);
    ASSERT_FALSE(corrupt.has_value());
    EXPECT_EQ(corrupt.error().code(), ErrorCode::Corruption);

    // A failure to open table 41, and a failure to read its data block, which is
    // the last operation of a lookup in it.
    const std::size_t start = database.file_system().operations().size();
    EXPECT_EQ(database.Lookup("a", 100, with_missing), "a41");
    const std::size_t count = database.file_system().operations().size() - start;
    for (const std::size_t failing : {std::size_t{0}, count - 1}) {
        SCOPED_TRACE(failing);
        database.file_system().FailOperation(database.file_system().operations().size() + failing,
                                             Error::Io("injected failure"));
        const auto failed = database.TryLookup("a", 100, with_missing);
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().message(), "injected failure");
    }

    // Tables after the deciding source are never opened.
    EXPECT_EQ(database.Lookup("k", 100, with_missing), "k40");
    EXPECT_EQ(database.Lookup("a", 100, with_missing), "a41");
    MemTable memtable(database.user_comparator());
    Fill(memtable, {{"m", 50, "memtable"}});
    EXPECT_EQ(database.Lookup("m", 100, with_missing, &memtable), "memtable");
}

TEST(LookupTest, PassesReadOptionsToTables) {
    BlockCache blocks(1 << 20);
    TableOptions table_options;
    table_options.block_cache = &blocks;
    DatabaseEngine database(BytewiseComparator(), table_options);
    const Version version = database.MakeVersion({{0, database.WriteTable(5, {{"k", 1, "v"}})}});

    EXPECT_EQ(database.Lookup("k", 10, version, nullptr, nullptr, {.fill_cache = false}), "v");
    EXPECT_EQ(blocks.total_charge(), 0U);
    EXPECT_EQ(database.Lookup("k", 10, version), "v");
    EXPECT_GT(blocks.total_charge(), 0U);
}

// "number@level" for a charged file, or "none".
std::string Charged(const std::optional<SeekCharge>& charge) {
    return charge.has_value()
               ? std::to_string((**charge->file).number) + "@" + std::to_string(charge->level)
               : "none";
}

InternalKey Internal(std::string_view user_key, SequenceNumber sequence) {
    return InternalKey::Create(AsBytes(user_key), sequence, ValueKind::Value).value();
}

// A file's metadata; sampling only compares keys.
FileMetadata Range(std::uint64_t number, InternalKey smallest, InternalKey largest) {
    return FileMetadata{.number = number,
                        .file_size = 100,
                        .smallest = std::move(smallest),
                        .largest = std::move(largest)};
}

FileMetadata Range(std::uint64_t number, std::string_view smallest, std::string_view largest) {
    return Range(number, Internal(smallest, 100), Internal(largest, 1));
}

TEST(LookupTest, StopsSelectingDeeperLevelsAfterAFileDecides) {
    BoundaryTrackingComparator user_comparator;
    DatabaseEngine database(user_comparator);
    const Version version = database.MakeVersion({{0, database.WriteTable(6, {{"k", 20, "value"}})},
                                                  {1, Range(10, "zz-later-a", "zz-later-z")}});

    user_comparator.Reset();
    EXPECT_EQ(database.Lookup("k", 100, version), "value");
    EXPECT_EQ(user_comparator.later_comparisons(), 0U);
}

TEST(LookupTest, StopsSelectingAfterDeletionOrSecondFileError) {
    BoundaryTrackingComparator user_comparator;
    DatabaseEngine database(user_comparator);
    FileMetadata missing = database.WriteTable(5, {{"a", 1, "a"}, {"z", 1, "z"}});
    missing.number = 50;
    const Version deleted = database.MakeVersion({{0, database.WriteTable(6, {Deleted("k", 20)})},
                                                  {1, Range(10, "zz-later-a", "zz-later-z")}});
    const Version failed =
        database.MakeVersion({{0, database.WriteTable(7, {{"a", 20, "a"}, {"z", 20, "z"}})},
                              {1, missing},
                              {2, Range(10, "zz-later-a", "zz-later-z")}});
    const ByteView sentinel = AsBytes("sentinel");
    std::vector<std::byte> value(sentinel.begin(), sentinel.end());
    std::optional<SeekCharge> seek;
    user_comparator.Reset();
    const auto deletion = database.Read("k", 100, deleted, value, nullptr, nullptr, {}, &seek);
    ASSERT_TRUE(deletion.has_value());
    EXPECT_FALSE(*deletion);
    EXPECT_FALSE(seek.has_value());
    EXPECT_EQ(AsStringView(value), "sentinel");
    EXPECT_EQ(user_comparator.later_comparisons(), 0U);

    user_comparator.Reset();
    const auto error = database.Read("k", 100, failed, value, nullptr, nullptr, {}, &seek);
    ASSERT_FALSE(error.has_value());
    EXPECT_EQ(error.error().code(), ErrorCode::NotFound);
    EXPECT_EQ(AsStringView(value), "sentinel");
    EXPECT_EQ(database.SearchedTableOrder(), (std::vector<std::uint64_t>{7, 50}));
    EXPECT_EQ(user_comparator.later_comparisons(), 0U);
    ASSERT_TRUE(seek.has_value());
    EXPECT_EQ(seek->level, 0U);
    EXPECT_EQ(seek->file, &failed.files(0)[0]);
}

TEST(LookupTest, ChargesTheFirstFileOfAReadThatSearchesAnother) {
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion(
        {{0, database.WriteTable(6, {{"a", 20, "a6"}, {"m", 20, "m6"}})},
         {0, database.WriteTable(5, {{"a", 10, "a5"}, {"c", 10, "c5"}, {"e", 10, "e5"}})},
         {1, database.WriteTable(10, {{"b", 1, "b10"}, {"k", 1, "k10"}, {"y", 1, "y10"}})},
         {2, database.WriteTable(20, {{"a", 1, "a20"}, {"x", 1, "x20"}})}});
    const auto charged = [&](std::string_view key, const MemTable* memtable = nullptr) {
        std::optional<SeekCharge> seek;
        std::vector<std::byte> value;
        Result<bool> read = database.Read(key, 100, version, value, memtable, nullptr, {}, &seek);
        EXPECT_TRUE(read.has_value());
        return read.has_value() ? Charged(seek) : "error";
    };

    // The first file searched decides.
    EXPECT_EQ(charged("a"), "none");
    EXPECT_EQ(charged("y"), "none");
    // The newest level-0 file is searched first.
    EXPECT_EQ(charged("c"), "6@0");
    EXPECT_EQ(charged("d"), "6@0");
    EXPECT_EQ(charged("k"), "6@0");
    EXPECT_EQ(charged("x"), "10@1");
    // A read that finds nothing charges the first file it searched, unless it
    // searched only one.
    EXPECT_EQ(charged("n"), "10@1");
    EXPECT_EQ(charged("xa"), "none");
    // A read that searches no file, or that a memtable decides, charges nothing.
    EXPECT_EQ(charged("zz"), "none");
    MemTable memtable(database.user_comparator());
    Fill(memtable, {{"c", 50, "memtable"}});
    EXPECT_EQ(charged("c", &memtable), "none");
}

TEST(SampleChargeTest, StopsSelectingAfterTheSecondOverlap) {
    BoundaryTrackingComparator user_comparator;
    const InternalKeyComparator comparator(user_comparator);
    DatabaseEngine database(user_comparator);
    const Version version = database.MakeVersion({{0, Range(5, "a", "z")},
                                                  {0, Range(6, "a", "z")},
                                                  {1, Range(10, "zz-later-a", "zz-later-z")}});

    user_comparator.Reset();
    const std::optional<SeekCharge> charge =
        SampleCharge(version, comparator, Internal("k", 1).encoded());
    ASSERT_TRUE(charge.has_value());
    EXPECT_EQ((**charge->file).number, 6U);
    EXPECT_EQ(charge->file, &version.files(0)[1]);
    EXPECT_EQ(user_comparator.later_comparisons(), 0U);
}

TEST(SampleChargeTest, StopsAfterADeeperSecondOverlapAndBorrowsTheOriginalSlot) {
    BoundaryTrackingComparator user_comparator;
    const InternalKeyComparator comparator(user_comparator);
    DatabaseEngine database(user_comparator);
    const Version version = database.MakeVersion({{1, Range(5, "a", "z")},
                                                  {3, Range(6, "a", "z")},
                                                  {4, Range(10, "zz-later-a", "zz-later-z")}});
    const std::size_t before = database.file_system().operations().size();
    user_comparator.Reset();
    const auto charge = SampleCharge(version, comparator, Internal("k", 1).encoded());
    ASSERT_TRUE(charge.has_value());
    EXPECT_EQ(charge->level, 1U);
    EXPECT_EQ(charge->file, &version.files(1)[0]);
    EXPECT_EQ(user_comparator.later_comparisons(), 0U);
    EXPECT_EQ(database.file_system().operations().size(), before);
}

TEST(SampleChargeTest, ChargesTheFirstOfSeveralFilesThatHoldTheKey) {
    const InternalKeyComparator comparator(BytewiseComparator());
    DatabaseEngine database(BytewiseComparator());
    const Version version = database.MakeVersion({{0, Range(5, "a", "m")},
                                                  {0, Range(6, "c", "z")},
                                                  {1, Range(10, "a", "d")},
                                                  {1, Range(11, "e", "k")},
                                                  {2, Range(20, "a", "z")}});
    const auto sampled = [&](const Version& in, std::string_view key, SequenceNumber sequence) {
        return Charged(SampleCharge(in, comparator, Internal(key, sequence).encoded()));
    };

    EXPECT_EQ(sampled(version, "b", 1), "5@0");
    // Level-0 files are searched newest first.
    EXPECT_EQ(sampled(version, "d", 1), "6@0");
    EXPECT_EQ(sampled(version, "y", 1), "6@0");
    EXPECT_EQ(sampled(version, "zz", 1), "none");
    // One file that holds the key is not enough.
    EXPECT_EQ(sampled(database.MakeVersion({{2, Range(20, "a", "z")}}), "b", 1), "none");
}

TEST(SampleChargeTest, ComparesInternalKeysAtALevelsFileBoundary) {
    const InternalKeyComparator comparator(BytewiseComparator());
    DatabaseEngine database(BytewiseComparator());
    // Files 20 and 21 split the entries of user key "k".
    const Version version =
        database.MakeVersion({{1, Range(20, Internal("a", 9), Internal("k", 5))},
                              {1, Range(21, Internal("k", 3), Internal("p", 1))},
                              {2, Range(30, "a", "z")}});
    const auto sampled = [&](SequenceNumber sequence) {
        return Charged(SampleCharge(version, comparator, Internal("k", sequence).encoded()));
    };

    EXPECT_EQ(sampled(7), "20@1");
    EXPECT_EQ(sampled(5), "20@1");
    EXPECT_EQ(sampled(4), "21@1");
}

TEST(LookupTest, SearchesMoreThanSixteenOverlappingLevelZeroFilesNewestFirst) {
    DatabaseEngine database(BytewiseComparator());
    std::vector<std::pair<std::uint32_t, FileMetadata>> entries;
    // Build 20 overlapping L0 files so the inline 16-file stack buffer overflows.
    for (std::uint64_t number = 10; number < 30; ++number) {
        const std::string tag = "v" + std::to_string(number);
        if (number == 25) {
            entries.emplace_back(
                0, database.WriteTable(number, {{"a", number, "a"}, {"k", number, tag},
                                                {"z", number, "z"}}));
        } else {
            entries.emplace_back(0, database.WriteTable(number, {{"a", number, "a"},
                                                                 {"z", number, "z"}}));
        }
    }
    const Version version = database.MakeVersion(entries);
    std::vector<std::byte> value;
    std::optional<SeekCharge> seek;
    const auto read = database.Read("k", 100, version, value, nullptr, nullptr, {}, &seek);
    ASSERT_TRUE(read.has_value());
    EXPECT_TRUE(*read);
    EXPECT_EQ(AsStringView(value), "v25");
    EXPECT_EQ(database.SearchedTableOrder(), (std::vector<std::uint64_t>{29, 28, 27, 26, 25}));
    ASSERT_TRUE(seek.has_value());
    EXPECT_EQ(seek->level, 0U);
    EXPECT_EQ((**seek->file).number, 29U);
}

}  // namespace
}  // namespace modern_leveldb
