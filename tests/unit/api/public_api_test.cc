#include <gtest/gtest.h>

#include <array>
#include <string_view>
#include <type_traits>
#include <utility>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/db.h"

namespace modern_leveldb {
namespace {

static_assert(!std::is_copy_constructible_v<Database>);
static_assert(!std::is_copy_assignable_v<Database>);
static_assert(std::is_nothrow_move_constructible_v<Database>);
static_assert(std::is_nothrow_move_assignable_v<Database>);
static_assert(!std::is_copy_constructible_v<Iterator>);
static_assert(!std::is_copy_assignable_v<Iterator>);
static_assert(std::is_nothrow_move_constructible_v<Iterator>);
static_assert(std::is_nothrow_move_assignable_v<Iterator>);
static_assert(!std::is_copy_constructible_v<Snapshot>);
static_assert(!std::is_copy_assignable_v<Snapshot>);
static_assert(std::is_nothrow_move_constructible_v<Snapshot>);
static_assert(std::is_nothrow_move_assignable_v<Snapshot>);
static_assert(std::is_copy_constructible_v<WriteBatch>);
static_assert(std::is_copy_assignable_v<WriteBatch>);
static_assert(std::is_nothrow_move_constructible_v<WriteBatch>);
static_assert(std::is_nothrow_move_assignable_v<WriteBatch>);
static_assert(std::is_copy_constructible_v<DatabaseStateSnapshot>);
static_assert(std::is_copy_assignable_v<DatabaseStateSnapshot>);
static_assert(std::is_nothrow_move_constructible_v<DatabaseStateSnapshot>);
static_assert(std::is_nothrow_move_assignable_v<DatabaseStateSnapshot>);
static_assert(std::is_copy_constructible_v<DatabaseStats>);
static_assert(std::is_copy_assignable_v<DatabaseStats>);
static_assert(std::is_nothrow_move_constructible_v<DatabaseStats>);
static_assert(std::is_nothrow_move_assignable_v<DatabaseStats>);
static_assert(std::tuple_size_v<decltype(DatabaseStateSnapshot::levels)> == DatabaseLevelCount);
using DatabaseWrite = Status (Database::*)(const WriteBatch&, const WriteOptions&);
using DatabaseWriteExclusive = Status (Database::*)(WriteBatch&, const WriteOptions&);
using DatabaseGetState = Result<DatabaseStateSnapshot> (Database::*)();
using DatabaseGetStats = Result<DatabaseStats> (Database::*)();
static_assert(std::is_same_v<decltype(&Database::Write), DatabaseWrite>);
static_assert(std::is_same_v<decltype(&Database::WriteExclusive), DatabaseWriteExclusive>);
static_assert(std::is_same_v<decltype(&Database::GetState), DatabaseGetState>);
static_assert(std::is_same_v<decltype(&Database::GetStats), DatabaseGetStats>);
static_assert(static_cast<int>(Compression::None) == 0);
static_assert(static_cast<int>(Compression::Snappy) == 1);
static_assert(static_cast<int>(Compression::Zstd) == 2);

TEST(PublicOptionsTest, DefaultsToMmapReadsAndSnappyCompression) {
    const Options options;
    EXPECT_TRUE(options.sync_wal_creation);
    EXPECT_TRUE(options.allow_mmap_reads);
    EXPECT_EQ(options.compression, Compression::Snappy);
    EXPECT_EQ(options.zstd_compression_level, 1);
}

TEST(PublicOptionsTest, DefaultsToComparatorSafeAutomaticFullFiltering) {
    const Options options;
    EXPECT_EQ(options.bloom_bits_per_key, 10U);
    EXPECT_EQ(options.bloom_filter_layout, BloomFilterLayout::Automatic);
    Options disabled;
    disabled.bloom_bits_per_key.reset();
    EXPECT_FALSE(disabled.bloom_bits_per_key.has_value());
}

TEST(PublicOptionsTest, ReaderReuseHasAnExplicitCopyableControl) {
    Options options;
    EXPECT_FALSE(options.reuse_table_readers);
    EXPECT_EQ(options.max_write_buffer_number, 2U);
    EXPECT_FALSE(options.cache_index_and_filter_blocks);
    EXPECT_EQ(options.max_subcompactions, 1U);
    EXPECT_EQ(options.prefix_extractor, nullptr);
    EXPECT_FALSE(options.level_compaction_dynamic_level_bytes);
    EXPECT_EQ(options.max_bytes_for_level_base, std::uint64_t{10} << 20U);
    EXPECT_DOUBLE_EQ(options.max_bytes_for_level_multiplier, 10.0);
    EXPECT_EQ(options.background_write_rate_bytes_per_sec, 0U);
    const ReadOptions read_defaults;
    EXPECT_FALSE(read_defaults.prefix_same_as_start);
    options.reuse_table_readers = true;
    options.max_write_buffer_number = 4U;
    options.cache_index_and_filter_blocks = true;
    options.max_subcompactions = 4U;
    options.prefix_extractor = NewFixedPrefixExtractor(4);
    options.level_compaction_dynamic_level_bytes = true;
    options.max_bytes_for_level_base = std::uint64_t{32} << 20U;
    options.max_bytes_for_level_multiplier = 8.0;
    options.background_write_rate_bytes_per_sec = std::uint64_t{16} << 20U;
    const Options copied = options;
    EXPECT_TRUE(copied.reuse_table_readers);
    EXPECT_EQ(copied.max_write_buffer_number, 4U);
    EXPECT_TRUE(copied.cache_index_and_filter_blocks);
    EXPECT_EQ(copied.max_subcompactions, 4U);
    EXPECT_EQ(copied.prefix_extractor, options.prefix_extractor);
    EXPECT_TRUE(copied.level_compaction_dynamic_level_bytes);
    EXPECT_EQ(copied.max_bytes_for_level_base, std::uint64_t{32} << 20U);
    EXPECT_DOUBLE_EQ(copied.max_bytes_for_level_multiplier, 8.0);
    EXPECT_EQ(copied.background_write_rate_bytes_per_sec, std::uint64_t{16} << 20U);
}

TEST(PublicOptionsTest, RejectsEmptyPrefixExtractorNameBeforeBackendOpening) {
    class EmptyNameExtractor final : public PrefixExtractor {
    public:
        [[nodiscard]] std::string_view Name() const noexcept override { return ""; }
        [[nodiscard]] bool InDomain(const ByteView&) const noexcept override { return true; }
        [[nodiscard]] ByteView Transform(const ByteView& key) const noexcept override {
            return key;
        }
    };

    Options options;
    options.prefix_extractor = std::make_shared<EmptyNameExtractor>();
    const auto opened = Database::Open(options, {});
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::InvalidArgument);
    EXPECT_EQ(opened.error().message(), "prefix extractor name must not be empty");
}

TEST(PublicOptionsTest, InvalidFilterLayoutIsRejectedEvenWhenFiltersAreDisabled) {
    Options options;
    options.bloom_bits_per_key.reset();
    options.bloom_filter_layout = static_cast<BloomFilterLayout>(99);
    const auto opened = Database::Open(options, {});
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::InvalidArgument);
    EXPECT_EQ(opened.error().message(), "Bloom filter layout is invalid");
}

TEST(PublicOptionsTest, PreservesTheLegacyAggregateMemberOrder) {
    const Options options{nullptr,           true, false, 123U, 456U, 789U, false, 1024U, 8U, 12U,
                          Compression::Zstd, -3};

    EXPECT_EQ(options.write_buffer_size, 123U);
    EXPECT_EQ(options.max_file_size, 456U);
    EXPECT_EQ(options.max_open_files, 789U);
    EXPECT_FALSE(options.allow_mmap_reads);
    EXPECT_EQ(options.block_size, 1024U);
    EXPECT_EQ(options.block_restart_interval, 8U);
    EXPECT_EQ(options.bloom_bits_per_key, 12U);
    EXPECT_EQ(options.compression, Compression::Zstd);
    EXPECT_EQ(options.zstd_compression_level, -3);
    EXPECT_TRUE(options.sync_wal_creation);
    EXPECT_EQ(options.bloom_filter_layout, BloomFilterLayout::Automatic);
}

TEST(PublicOptionsTest, PreservesAdmissionFailurePriorityBeforeBackendOpening) {
    Options options;
    options.block_restart_interval = 0;
    options.compression = static_cast<Compression>(3);
    options.zstd_compression_level = 23;
    const auto expect_error = [&](std::string_view message) {
        const auto rejected = Database::Open(options, {});
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().code(), ErrorCode::InvalidArgument);
        EXPECT_EQ(rejected.error().message(), message);
    };

    expect_error("block_restart_interval must be at least one");
    options.block_restart_interval = 16;
    expect_error("compression type is invalid");
    options.compression = Compression::Zstd;
    expect_error("Zstd compression level is outside [-5, 22]");
}

TEST(PublicWriteBatchTest, OwnsCopiesAppendsAndClearsOperations) {
    WriteBatch batch;
    EXPECT_EQ(batch.ApproximateSize(), 12U);
    ASSERT_TRUE(batch.Put(AsBytes("a"), AsBytes("1")).has_value());
    ASSERT_TRUE(batch.Delete(AsBytes("b")).has_value());
    const std::size_t original_size = batch.ApproximateSize();
    EXPECT_GT(original_size, 12U);

    WriteBatch copy = batch;
    ASSERT_TRUE(copy.Append(batch).has_value());
    EXPECT_EQ(copy.ApproximateSize(), original_size * 2U - 12U);
    EXPECT_EQ(batch.ApproximateSize(), original_size);

    copy.Clear();
    EXPECT_EQ(copy.ApproximateSize(), 12U);
}

TEST(PublicWriteBatchTest, SupportsCopyMoveAndMovedFromStates) {
    WriteBatch original;
    ASSERT_TRUE(original.Put(AsBytes("a"), AsBytes("1")).has_value());

    WriteBatch copied;
    copied = original;
    const WriteBatch* same = &copied;
    copied = *same;
    EXPECT_EQ(copied.ApproximateSize(), original.ApproximateSize());

    WriteBatch moved = std::move(original);
    EXPECT_EQ(original.ApproximateSize(), 0U);
    EXPECT_FALSE(original.Put(AsBytes("b"), AsBytes("2")).has_value());
    EXPECT_FALSE(original.Delete(AsBytes("b")).has_value());
    EXPECT_FALSE(original.Append(moved).has_value());
    EXPECT_FALSE(moved.Append(original).has_value());
    original.Clear();

    WriteBatch copied_moved_from = original;
    EXPECT_EQ(copied_moved_from.ApproximateSize(), 0U);
    copied = original;
    EXPECT_EQ(copied.ApproximateSize(), 0U);

    WriteBatch assigned;
    assigned = std::move(moved);
    EXPECT_GT(assigned.ApproximateSize(), 12U);
}

}  // namespace
}  // namespace modern_leveldb
