#include "table/table_builder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "table/block.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/compression.h"
#include "table/filter_block.h"
#include "table/full_filter.h"

namespace modern_leveldb {
namespace {

static_assert(!std::is_copy_constructible_v<TableBuilder>);
static_assert(!std::is_move_constructible_v<TableBuilder>);
static_assert(!std::is_constructible_v<TableBuilder, std::unique_ptr<WritableFile>,
                                       InternalKeyComparator&&, const TableBuilderOptions&>);

// Independent uncompressed-table oracle from the pinned LevelDB writer, as hex;
// a self-generated round trip could preserve the same wrong format in both codecs.
constexpr std::string_view EmptyTable =
    "000000000100000000c0f2a1b0000000000100000000c0f2a1b000080d0800000000000000000000"
    "000000000000000000000000000000000000000000000000000057fb808b247547db";
constexpr std::string_view EmptyTableWithFilter =
    "000000000b008ae8dad100220266696c7465722e6c6576656c64622e4275696c74696e426c6f6f6d"
    "46696c74657232000500000000010000000065e85da8000000000100000000c0f2a1b00a2f3e0800"
    "000000000000000000000000000000000000000000000000000000000000000000000057fb808b24"
    "7547db";
constexpr std::string_view ThreeBlockTable =
    "000d016170706c65010300000000000061000000000100000000c8a13075000f0161707269636f74"
    "0102000000000000620000000001000000000deb78a0000e0062616e616e61000100000000000000"
    "0000000100000000170f8fee4245000ca002d00f0600000000090000000b0006536a940022026669"
    "6c7465722e6c6576656c64622e4275696c74696e426c6f6f6d46696c746572325c12000000000100"
    "00000007a37f07000b0261707101ffffffffffffff0019000f0261707269636f7401020000000000"
    "001e1b0009026301ffffffffffffff3e1900000000100000002400000003000000001fe95e41732f"
    "a70142000000000000000000000000000000000000000000000000000000000000000000000057fb"
    "808b247547db";

std::vector<std::byte> FromHex(std::string_view hex) {
    std::vector<std::byte> bytes;
    for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
        const auto digit = [](char c) {
            return static_cast<unsigned int>(c <= '9' ? c - '0' : c - 'a' + 10);
        };
        bytes.push_back(static_cast<std::byte>(digit(hex[index]) * 16 + digit(hex[index + 1])));
    }
    return bytes;
}

std::vector<std::byte> Materialize(ByteView value) {
    return std::vector<std::byte>(value.begin(), value.end());
}

std::vector<std::byte> Key(std::string_view user_key, SequenceNumber sequence,
                           ValueKind kind = ValueKind::Value) {
    auto key = InternalKey::Create(AsBytes(user_key), sequence, kind);
    EXPECT_TRUE(key.has_value());
    return Materialize(key->encoded());
}

struct WritableState {
    std::vector<std::byte> data;
    std::vector<std::size_t> append_sizes;
    std::vector<std::string> operations;
    int append_calls = 0;
    int flush_calls = 0;
    int sync_calls = 0;
    int close_calls = 0;
    std::optional<int> fail_append_call;
    bool fail_sync = false;
    bool fail_close = false;
};

class TrackingWritableFile final : public WritableFile {
public:
    explicit TrackingWritableFile(std::shared_ptr<WritableState> state)
        : state_(std::move(state)) {}

    Status Append(ByteView data) override {
        state_->operations.emplace_back("append");
        state_->append_sizes.push_back(data.size());
        ++state_->append_calls;
        if (state_->fail_append_call == state_->append_calls) {
            return std::unexpected(Error::Io("injected append failure"));
        }
        state_->data.insert(state_->data.end(), data.begin(), data.end());
        return {};
    }

    Status Flush() override {
        state_->operations.emplace_back("flush");
        ++state_->flush_calls;
        return {};
    }

    Status Sync() override {
        state_->operations.emplace_back("sync");
        ++state_->sync_calls;
        if (state_->fail_sync) {
            return std::unexpected(Error::Io("injected sync failure"));
        }
        return {};
    }

    Status Close() override {
        state_->operations.emplace_back("close");
        ++state_->close_calls;
        if (state_->fail_close) {
            return std::unexpected(Error::Io("injected close failure"));
        }
        return {};
    }

private:
    std::shared_ptr<WritableState> state_;
};

class TableBuilderTest : public testing::Test {
protected:
    std::unique_ptr<TableBuilder> MakeBuilder(const TableBuilderOptions& options = {}) {
        return std::make_unique<TableBuilder>(std::make_unique<TrackingWritableFile>(state_),
                                              comparator_, options);
    }

    static TableBuilderOptions WithFilter(TableBuilderOptions options = {}) {
        options.filter_policy = BloomFilterPolicy(10);
        return options;
    }

    static void ExpectError(const Status& status, ErrorCode code) {
        ASSERT_FALSE(status.has_value());
        EXPECT_EQ(status.error().code(), code) << status.error().ToString();
    }

    std::shared_ptr<WritableState> state_ = std::make_shared<WritableState>();
    InternalKeyComparator comparator_{BytewiseComparator()};
};

struct TableContents {
    std::vector<std::pair<std::vector<std::byte>, std::vector<std::byte>>> entries;
    // The index key and the handle of each data block, and the offset of the
    // data block that holds each entry.
    std::vector<std::vector<std::byte>> index_keys;
    std::vector<BlockHandle> data_handles;
    std::vector<std::uint64_t> entry_block_offsets;
    std::optional<BlockHandle> filter_handle;
    std::optional<FilterBlockReader> filter;
    std::optional<FullFilterReader> full_filter;
    std::string prefix_filter_key;
    std::optional<BlockHandle> prefix_filter_handle;
    std::optional<FullFilterReader> prefix_filter;
};

BlockCompression StoredCompression(ByteView file, BlockHandle handle) {
    EXPECT_LT(handle.offset + handle.size, file.size());
    return static_cast<BlockCompression>(file[handle.offset + handle.size]);
}

std::vector<std::byte> StoredContents(ByteView file, BlockHandle handle) {
    EXPECT_LE(handle.offset + handle.size + BlockTrailerSize, file.size());
    auto contents =
        DecodeStoredBlock(Materialize(file.subspan(handle.offset, handle.size + BlockTrailerSize)));
    EXPECT_TRUE(contents.has_value());
    return contents.has_value() ? Materialize(contents->data()) : std::vector<std::byte>{};
}

void ReadTable(ByteView file, const Comparator& comparator, TableContents& table) {
    ASSERT_GE(file.size(), FooterSize);
    const auto footer = DecodeFooter(file.last<FooterSize>());
    ASSERT_TRUE(footer.has_value());

    auto metaindex = Block::Create(StoredContents(file, footer->metaindex));
    ASSERT_TRUE(metaindex.has_value());
    Block::Iterator meta(*metaindex, BytewiseComparator());
    ASSERT_TRUE(meta.SeekToFirst().has_value());
    while (meta.valid()) {
        const auto name = AsStringView(meta.key());
        const bool is_prefix = name.starts_with(PrefixFilterMetaKeyPrefix);
        ASSERT_TRUE(name == "filter.leveldb.BuiltinBloomFilter2" || name == FullFilterMetaKey ||
                    is_prefix);
        ByteView value = meta.value();
        const auto handle = ConsumeBlockHandle(value);
        ASSERT_TRUE(handle.has_value());
        ASSERT_TRUE(value.empty());
        if (is_prefix) {
            table.prefix_filter_key = std::string(name);
            table.prefix_filter_handle = *handle;
            auto filter = FullFilterReader::Create(StoredContents(file, *handle));
            ASSERT_TRUE(filter.has_value());
            table.prefix_filter.emplace(std::move(*filter));
        } else {
            table.filter_handle = *handle;
            if (name == FullFilterMetaKey) {
                auto filter = FullFilterReader::Create(StoredContents(file, *handle));
                ASSERT_TRUE(filter.has_value());
                table.full_filter.emplace(std::move(*filter));
            } else {
                auto filter =
                    FilterBlockReader::Create(StoredContents(file, *handle), BloomFilterPolicy(10));
                ASSERT_TRUE(filter.has_value());
                table.filter.emplace(std::move(*filter));
            }
        }
        ASSERT_TRUE(meta.Next().has_value());
    }

    auto index = Block::Create(StoredContents(file, footer->index));
    ASSERT_TRUE(index.has_value());
    Block::Iterator index_iterator(*index, comparator);
    ASSERT_TRUE(index_iterator.SeekToFirst().has_value());
    while (index_iterator.valid()) {
        table.index_keys.push_back(Materialize(index_iterator.key()));
        ByteView value = index_iterator.value();
        const auto handle = ConsumeBlockHandle(value);
        ASSERT_TRUE(handle.has_value());
        ASSERT_TRUE(value.empty());
        table.data_handles.push_back(*handle);

        auto data = Block::Create(StoredContents(file, *handle));
        ASSERT_TRUE(data.has_value());
        Block::Iterator entry(*data, comparator);
        ASSERT_TRUE(entry.SeekToFirst().has_value());
        while (entry.valid()) {
            table.entries.emplace_back(Materialize(entry.key()), Materialize(entry.value()));
            table.entry_block_offsets.push_back(handle->offset);
            ASSERT_TRUE(entry.Next().has_value());
        }
        ASSERT_TRUE(index_iterator.Next().has_value());
    }
}

TEST_F(TableBuilderTest, WritesLevelDbEmptyTables) {
    auto builder = MakeBuilder();
    ASSERT_TRUE(builder->Finish().has_value());

    EXPECT_EQ(state_->data, FromHex(EmptyTable));
    EXPECT_EQ(builder->entry_count(), 0U);
    EXPECT_EQ(builder->file_size(), state_->data.size());

    state_ = std::make_shared<WritableState>();
    auto filtered = MakeBuilder(WithFilter());
    ASSERT_TRUE(filtered->Finish().has_value());

    EXPECT_EQ(state_->data, FromHex(EmptyTableWithFilter));
}

TEST_F(TableBuilderTest, FullFilterCoversEveryVersionAndDeletionAcrossDataBlocks) {
    auto options = WithFilter();
    options.filter_layout = FilterLayout::FullTable;
    options.block_size = 1;
    options.compression = BlockCompression::Snappy;
    auto builder = MakeBuilder(options);
    ASSERT_TRUE(builder->Add(Key("apple", 3), AsBytes("new")).has_value());
    ASSERT_TRUE(builder->Add(Key("apple", 2, ValueKind::Deletion), {}).has_value());
    ASSERT_TRUE(builder->Add(Key("apple", 1), AsBytes("old")).has_value());
    ASSERT_TRUE(builder->Add(Key("banana", 1), AsBytes("b")).has_value());
    ASSERT_TRUE(builder->Finish().has_value());
    TableContents decoded;
    ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, decoded));
    ASSERT_TRUE(decoded.full_filter.has_value());
    EXPECT_FALSE(decoded.filter.has_value());
    EXPECT_TRUE(decoded.full_filter->KeyMayMatch(AsBytes("apple")));
    EXPECT_TRUE(decoded.full_filter->KeyMayMatch(AsBytes("banana")));
    EXPECT_FALSE(decoded.full_filter->KeyMayMatch(AsBytes("absent")));
    ASSERT_TRUE(decoded.filter_handle.has_value());
    EXPECT_EQ(StoredCompression(state_->data, *decoded.filter_handle), BlockCompression::None);
    EXPECT_EQ(decoded.entries.size(), 4U);
    EXPECT_EQ(state_->sync_calls, 1);
    EXPECT_EQ(state_->close_calls, 1);
}

TEST_F(TableBuilderTest, FullLayoutWithoutAPolicyDoesNotWriteFilterMetadata) {
    TableBuilderOptions options;
    options.filter_layout = FilterLayout::FullTable;
    auto builder = MakeBuilder(options);
    ASSERT_TRUE(builder->Finish().has_value());
    EXPECT_EQ(state_->data, FromHex(EmptyTable));
}

TEST_F(TableBuilderTest, EmptyFullFilterIsPersistedAsOneEmptyRegion) {
    auto options = WithFilter();
    options.filter_layout = FilterLayout::FullTable;
    auto builder = MakeBuilder(options);
    ASSERT_TRUE(builder->Finish().has_value());
    TableContents decoded;
    ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, decoded));
    ASSERT_TRUE(decoded.full_filter.has_value());
    EXPECT_FALSE(decoded.full_filter->KeyMayMatch({}));
    EXPECT_FALSE(decoded.full_filter->KeyMayMatch(AsBytes("absent")));
    EXPECT_TRUE(decoded.entries.empty());
}

TEST_F(TableBuilderTest, InvalidFilterLayoutIsAnExplicitErrorEvenWithoutAPolicy) {
    TableBuilderOptions options;
    options.filter_layout = static_cast<FilterLayout>(99);
    auto builder = MakeBuilder(options);
    ExpectError(builder->Finish(), ErrorCode::InvalidArgument);
    EXPECT_TRUE(state_->data.empty());
    EXPECT_EQ(state_->close_calls, 1);
}

TEST_F(TableBuilderTest, FullFilterOverflowLatchesBeforeAcceptingTheNextEntry) {
    TableBuilderOptions options;
    options.filter_policy = BloomFilterPolicy(std::numeric_limits<std::uint32_t>::max());
    options.filter_layout = FilterLayout::FullTable;
    options.block_size = 1;
    auto builder = MakeBuilder(options);
    for (unsigned key = 0; key < 7; ++key) {
        ASSERT_TRUE(builder->Add(Key(std::to_string(key), 1), {}).has_value());
    }
    const auto appended = state_->append_calls;
    ExpectError(builder->Add(Key("7", 1), {}), ErrorCode::InvalidArgument);
    EXPECT_EQ(builder->entry_count(), 7U);
    ExpectError(builder->Finish(), ErrorCode::InvalidArgument);
    EXPECT_EQ(state_->append_calls, appended);
    EXPECT_EQ(state_->sync_calls, 0);
    EXPECT_EQ(state_->close_calls, 1);
}

TEST_F(TableBuilderTest, EveryFullFilterAppendFailureClosesAndPreservesTheFirstError) {
    auto options = WithFilter();
    options.filter_layout = FilterLayout::FullTable;
    options.block_size = 1;
    auto build = [&](TableBuilder& builder) {
        for (const auto name : {"apple", "banana"}) {
            const auto added = builder.Add(Key(name, 1), AsBytes("value"));
            if (!added.has_value()) {
                break;
            }
        }
        return builder.Finish();
    };
    auto success = MakeBuilder(options);
    ASSERT_TRUE(build(*success).has_value());
    const auto calls = state_->append_calls;
    for (int failure = 1; failure <= calls; ++failure) {
        state_ = std::make_shared<WritableState>();
        state_->fail_append_call = failure;
        auto builder = MakeBuilder(options);
        ExpectError(build(*builder), ErrorCode::Io);
        EXPECT_EQ(state_->append_calls, failure);
        EXPECT_EQ(state_->close_calls, 1);
        EXPECT_EQ(state_->sync_calls, 0);
    }
}

TEST_F(TableBuilderTest, WritesLevelDbTablesWithShortenedIndexKeys) {
    TableBuilderOptions options = WithFilter();
    options.block_size = 1;
    auto builder = MakeBuilder(options);

    ASSERT_TRUE(builder->Add(Key("apple", 3), AsBytes("a")).has_value());
    ASSERT_TRUE(builder->Add(Key("apricot", 2), AsBytes("b")).has_value());
    ASSERT_TRUE(builder->Add(Key("banana", 1, ValueKind::Deletion), {}).has_value());
    ASSERT_TRUE(builder->Finish().has_value());

    EXPECT_EQ(state_->data, FromHex(ThreeBlockTable));
    EXPECT_EQ(builder->entry_count(), 3U);
    EXPECT_EQ(builder->file_size(), state_->data.size());

    TableContents table;
    ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, table));
    ASSERT_EQ(table.index_keys.size(), 3U);
    EXPECT_EQ(table.index_keys[0], Key("apq", MaxSequenceNumber));
    EXPECT_EQ(table.index_keys[1], Key("apricot", 2));
    EXPECT_EQ(table.index_keys[2], Key("c", MaxSequenceNumber));
}

TEST_F(TableBuilderTest, TrustedAddsMatchCheckedAdds) {
    TableBuilderOptions options = WithFilter();
    options.block_size = 1;
    const std::vector<std::pair<std::vector<std::byte>, std::string_view>> entries{
        {Key("apple", 3), "a"},
        {Key("apricot", 2), "b"},
        {Key("banana", 1, ValueKind::Deletion), ""},
    };

    auto checked = MakeBuilder(options);
    for (const auto& [key, value] : entries) {
        ASSERT_TRUE(checked->Add(key, AsBytes(value)).has_value());
    }
    ASSERT_TRUE(checked->Finish().has_value());
    const std::vector<std::byte> checked_table = state_->data;

    state_ = std::make_shared<WritableState>();
    auto trusted = MakeBuilder(options);
    for (const auto& [key, value] : entries) {
        ASSERT_TRUE(trusted->AddTrusted(key, AsBytes(value)).has_value());
    }
    ASSERT_TRUE(trusted->Finish().has_value());

    EXPECT_EQ(state_->data, checked_table);
}

TEST_F(TableBuilderTest, FinishSyncsAndClosesTheFileOnce) {
    auto builder = MakeBuilder();
    ASSERT_TRUE(builder->Add(Key("key", 1), AsBytes("value")).has_value());

    ASSERT_TRUE(builder->Finish().has_value());

    EXPECT_EQ(state_->sync_calls, 1);
    EXPECT_EQ(state_->close_calls, 1);
    EXPECT_EQ(state_->flush_calls, 0);
}

TEST_F(TableBuilderTest, CountsBytesAsBlocksAreWritten) {
    TableBuilderOptions options;
    options.block_size = 64;
    auto builder = MakeBuilder(options);

    EXPECT_EQ(builder->file_size(), 0U);
    for (int index = 0; index < 20; ++index) {
        const std::string user_key = "key" + std::to_string(100 + index);
        ASSERT_TRUE(builder->Add(Key(user_key, 1), AsBytes("value")).has_value());
        EXPECT_EQ(builder->file_size(), state_->data.size());
    }
    EXPECT_GT(builder->file_size(), 0U);
    EXPECT_EQ(builder->entry_count(), 20U);

    ASSERT_TRUE(builder->Finish().has_value());
    EXPECT_EQ(builder->file_size(), state_->data.size());
}

TEST_F(TableBuilderTest, CompressesDataBlocksWithSnappyAndZstd) {
    const std::vector<std::byte> value(16 * 1024, std::byte{'x'});
    for (const BlockCompression compression : {BlockCompression::Snappy, BlockCompression::Zstd}) {
        SCOPED_TRACE(static_cast<int>(compression));
        state_ = std::make_shared<WritableState>();
        TableBuilderOptions options = WithFilter();
        options.block_size = 1 << 20;
        options.compression = compression;
        auto builder = MakeBuilder(options);
        ASSERT_TRUE(builder->Add(Key("key", 1), value).has_value());
        ASSERT_TRUE(builder->Finish().has_value());

        TableContents table;
        ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, table));
        ASSERT_EQ(table.data_handles.size(), 1U);
        EXPECT_EQ(StoredCompression(state_->data, table.data_handles.front()), compression);
        ASSERT_EQ(table.entries.size(), 1U);
        EXPECT_EQ(table.entries.front().second, value);
    }
}

TEST_F(TableBuilderTest, LeavesFilterBlocksUncompressed) {
    std::mt19937_64 random(20260926);
    std::vector<std::byte> value(128 * 1024);
    for (std::byte& byte : value) {
        byte = static_cast<std::byte>(random());
    }
    TableBuilderOptions options = WithFilter();
    options.block_size = 64 * 1024;
    options.compression = BlockCompression::Snappy;
    auto builder = MakeBuilder(options);
    ASSERT_TRUE(builder->Add(Key("a", 1), value).has_value());
    ASSERT_TRUE(builder->Add(Key("b", 1), {}).has_value());
    ASSERT_TRUE(builder->Finish().has_value());

    TableContents table;
    ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, table));
    ASSERT_TRUE(table.filter_handle.has_value());
    EXPECT_EQ(StoredCompression(state_->data, *table.filter_handle), BlockCompression::None);
}

TEST_F(TableBuilderTest, CompressesLargeIndexBlocks) {
    TableBuilderOptions options;
    options.block_size = 1;
    options.compression = BlockCompression::Snappy;
    auto builder = MakeBuilder(options);
    for (int index = 0; index < 500; ++index) {
        ASSERT_TRUE(builder->Add(Key("key" + std::to_string(1000 + index), 1), {}).has_value());
    }
    ASSERT_TRUE(builder->Finish().has_value());

    const auto footer = DecodeFooter(ByteView(state_->data).last<FooterSize>());
    ASSERT_TRUE(footer.has_value());
    EXPECT_EQ(StoredCompression(state_->data, footer->index), BlockCompression::Snappy);
}

TEST_F(TableBuilderTest, RejectsInvalidCompressionBeforeWriting) {
    for (const BlockCompression compression :
         {static_cast<BlockCompression>(0xff), static_cast<BlockCompression>(3)}) {
        SCOPED_TRACE(static_cast<int>(compression));
        state_ = std::make_shared<WritableState>();
        TableBuilderOptions options;
        options.compression = compression;
        auto builder = MakeBuilder(options);
        ExpectError(builder->Add(Key("a", 1), {}), ErrorCode::InvalidArgument);
        ExpectError(builder->Finish(), ErrorCode::InvalidArgument);
        EXPECT_TRUE(state_->data.empty());
        EXPECT_EQ(state_->close_calls, 1);
    }

    for (const int level : {-6, 23}) {
        SCOPED_TRACE(level);
        state_ = std::make_shared<WritableState>();
        TableBuilderOptions options;
        options.compression = BlockCompression::Zstd;
        options.zstd_compression_level = level;
        auto builder = MakeBuilder(options);
        ExpectError(builder->Add(Key("a", 1), {}), ErrorCode::InvalidArgument);
        ExpectError(builder->Finish(), ErrorCode::InvalidArgument);
        EXPECT_TRUE(state_->data.empty());
        EXPECT_EQ(state_->close_calls, 1);
    }
}

TEST_F(TableBuilderTest, RejectsKeysThatAreNotInternalKeys) {
    auto builder = MakeBuilder();
    ASSERT_TRUE(builder->Add(Key("a", 1), {}).has_value());

    ExpectError(builder->Add(AsBytes("short"), {}), ErrorCode::InvalidArgument);
    std::vector<std::byte> unknown_kind = Key("b", 1);
    unknown_kind[unknown_kind.size() - 8] = std::byte{0x02};
    ExpectError(builder->Add(unknown_kind, {}), ErrorCode::InvalidArgument);
}

TEST_F(TableBuilderTest, RejectsKeysThatDoNotIncrease) {
    auto builder = MakeBuilder();
    ASSERT_TRUE(builder->Add(Key("b", 5), {}).has_value());
    ASSERT_TRUE(builder->Add(Key("b", 4), {}).has_value());

    ExpectError(builder->Add(Key("b", 4), {}), ErrorCode::InvalidArgument);

    auto other = MakeBuilder();
    ASSERT_TRUE(other->Add(Key("b", 5), {}).has_value());
    ExpectError(other->Add(Key("a", 9), {}), ErrorCode::InvalidArgument);
}

TEST_F(TableBuilderTest, KeepsTheFirstErrorAndClosesWithoutWriting) {
    auto builder = MakeBuilder(WithFilter());
    ASSERT_TRUE(builder->Add(Key("b", 1), {}).has_value());
    ExpectError(builder->Add(Key("a", 1), {}), ErrorCode::InvalidArgument);

    ExpectError(builder->Add(Key("c", 1), {}), ErrorCode::InvalidArgument);
    ExpectError(builder->AddTrusted(Key("c", 1), {}), ErrorCode::InvalidArgument);
    ExpectError(builder->Finish(), ErrorCode::InvalidArgument);

    EXPECT_TRUE(state_->data.empty());
    EXPECT_EQ(state_->sync_calls, 0);
    EXPECT_EQ(state_->close_calls, 1);
}

TEST_F(TableBuilderTest, RejectsFilterBlocksLargerThan4GiB) {
    // At this density the eighth key would need a filter larger than 4 GiB. The
    // builder must fail before generating any filter.
    TableBuilderOptions options;
    options.filter_policy = BloomFilterPolicy(std::numeric_limits<std::uint32_t>::max());
    auto builder = MakeBuilder(options);
    for (int index = 0; index < 7; ++index) {
        ASSERT_TRUE(builder->Add(Key("key" + std::to_string(index), 1), {}).has_value());
    }

    const std::uint64_t entry_count = builder->entry_count();
    const std::uint64_t file_size = builder->file_size();
    const std::vector<std::byte> output = state_->data;
    const Status failed = builder->Add(Key("key7", 1), {});
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error().code(), ErrorCode::InvalidArgument);
    EXPECT_EQ(failed.error().message(), "filter block would exceed uint32 size");
    const std::string_view file = failed.error().location().file_name();
    const std::string_view function = failed.error().location().function_name();
    EXPECT_EQ(builder->entry_count(), entry_count);
    EXPECT_EQ(builder->file_size(), file_size);
    EXPECT_EQ(state_->data, output);

    const Status later = builder->AddTrusted(Key("key8", 1), {});
    ASSERT_FALSE(later.has_value());
    EXPECT_EQ(later.error().code(), failed.error().code());
    EXPECT_EQ(later.error().message(), failed.error().message());
    EXPECT_EQ(std::string_view(later.error().location().file_name()), file);
    EXPECT_EQ(std::string_view(later.error().location().function_name()), function);
    EXPECT_EQ(builder->entry_count(), entry_count);
    EXPECT_EQ(builder->file_size(), file_size);
    EXPECT_EQ(state_->data, output);

    const Status finished = builder->Finish();
    ASSERT_FALSE(finished.has_value());
    EXPECT_EQ(finished.error().code(), failed.error().code());
    EXPECT_EQ(finished.error().message(), failed.error().message());
    EXPECT_EQ(std::string_view(finished.error().location().file_name()), file);
    EXPECT_EQ(std::string_view(finished.error().location().function_name()), function);
    EXPECT_EQ(builder->entry_count(), entry_count);
    EXPECT_EQ(builder->file_size(), file_size);
    EXPECT_EQ(state_->data, output);
    EXPECT_EQ(state_->close_calls, 1);
}

TEST_F(TableBuilderTest, ReportsEveryAppendFailure) {
    TableBuilderOptions options = WithFilter();
    options.block_size = 32;
    const auto add_entries = [&](TableBuilder& builder) {
        std::optional<ErrorCode> first_error;
        for (int index = 0; index < 6; ++index) {
            const Status added =
                builder.Add(Key("key" + std::to_string(index), 1), AsBytes("value"));
            if (first_error.has_value()) {
                ExpectError(added, *first_error);
            } else if (!added.has_value()) {
                first_error = added.error().code();
            }
        }
        return first_error;
    };

    auto reference = MakeBuilder(options);
    ASSERT_FALSE(add_entries(*reference).has_value());
    ASSERT_TRUE(reference->Finish().has_value());
    const int total_appends = state_->append_calls;
    ASSERT_GT(total_appends, 8);

    for (int failing_append = 1; failing_append <= total_appends; ++failing_append) {
        SCOPED_TRACE(failing_append);
        state_ = std::make_shared<WritableState>();
        state_->fail_append_call = failing_append;
        auto builder = MakeBuilder(options);

        const std::optional<ErrorCode> add_error = add_entries(*builder);
        if (add_error.has_value()) {
            EXPECT_EQ(*add_error, ErrorCode::Io);
        }
        ExpectError(builder->Finish(), ErrorCode::Io);
        ExpectError(builder->Add(Key("zzz", 1), {}), ErrorCode::InvalidArgument);
        EXPECT_EQ(state_->append_calls, failing_append);
        EXPECT_EQ(state_->sync_calls, 0);
        EXPECT_EQ(state_->close_calls, 1);
    }
}

TEST_F(TableBuilderTest, ReportsSyncAndCloseFailures) {
    state_->fail_sync = true;
    auto sync_failure = MakeBuilder();
    ExpectError(sync_failure->Finish(), ErrorCode::Io);
    EXPECT_EQ(state_->close_calls, 1);

    state_ = std::make_shared<WritableState>();
    state_->fail_close = true;
    auto close_failure = MakeBuilder();
    ExpectError(close_failure->Finish(), ErrorCode::Io);

    state_ = std::make_shared<WritableState>();
    state_->fail_sync = true;
    state_->fail_close = true;
    auto both = MakeBuilder();
    const Status finished = both->Finish();
    ASSERT_FALSE(finished.has_value());
    EXPECT_EQ(finished.error().message(), "injected sync failure");
    EXPECT_EQ(state_->data, FromHex(EmptyTable));
    EXPECT_EQ(both->file_size(), state_->data.size());
    EXPECT_EQ(state_->sync_calls, 1);
    EXPECT_EQ(state_->close_calls, 1);
    EXPECT_EQ(state_->flush_calls, 0);
    ASSERT_GE(state_->operations.size(), 2U);
    EXPECT_EQ(state_->operations[state_->operations.size() - 2], "sync");
    EXPECT_EQ(state_->operations.back(), "close");
}

TEST_F(TableBuilderTest, PreservesTailAppendPrefixesAndCompleteBlockSizeOnFailure) {
    for (const bool filtered : {false, true}) {
        for (const bool has_entries : {false, true}) {
            SCOPED_TRACE(testing::Message() << filtered << "/" << has_entries);
            TableBuilderOptions options;
            if (filtered) {
                options = WithFilter(options);
            }
            const auto add_entries = [&](TableBuilder& builder) {
                if (has_entries) {
                    ASSERT_TRUE(builder.Add(Key("apple", 3), AsBytes("a")).has_value());
                    ASSERT_TRUE(builder.Add(Key("apricot", 2), AsBytes("b")).has_value());
                }
            };

            state_ = std::make_shared<WritableState>();
            auto reference = MakeBuilder(options);
            ASSERT_NO_FATAL_FAILURE(add_entries(*reference));
            EXPECT_EQ(state_->append_calls, 0);
            ASSERT_TRUE(reference->Finish().has_value());
            const auto reference_bytes = state_->data;
            const auto append_sizes = state_->append_sizes;
            ASSERT_FALSE(append_sizes.empty());
            ASSERT_EQ(append_sizes.size() % 2, 1U);
            EXPECT_EQ(append_sizes.back(), FooterSize);
            EXPECT_EQ(reference->file_size(), reference_bytes.size());
            EXPECT_EQ(state_->sync_calls, 1);
            EXPECT_EQ(state_->close_calls, 1);
            EXPECT_EQ(state_->flush_calls, 0);
            std::vector<std::string> complete_operations(append_sizes.size(), "append");
            complete_operations.emplace_back("sync");
            complete_operations.emplace_back("close");
            EXPECT_EQ(state_->operations, complete_operations);

            std::size_t prefix_size = 0;
            std::size_t complete_block_size = 0;
            for (std::size_t failing = 0; failing < append_sizes.size(); ++failing) {
                SCOPED_TRACE(failing);
                state_ = std::make_shared<WritableState>();
                state_->fail_append_call = static_cast<int>(failing + 1);
                state_->fail_close = true;
                auto builder = MakeBuilder(options);
                ASSERT_NO_FATAL_FAILURE(add_entries(*builder));

                const Status finished = builder->Finish();
                ASSERT_FALSE(finished.has_value());
                EXPECT_EQ(finished.error().message(), "injected append failure");
                EXPECT_EQ(builder->file_size(), complete_block_size);
                EXPECT_EQ(state_->data,
                          std::vector<std::byte>(
                              reference_bytes.begin(),
                              reference_bytes.begin() + static_cast<std::ptrdiff_t>(prefix_size)));
                std::vector<std::string> failed_operations(failing + 1, "append");
                failed_operations.emplace_back("close");
                EXPECT_EQ(state_->operations, failed_operations);
                EXPECT_EQ(state_->sync_calls, 0);
                EXPECT_EQ(state_->close_calls, 1);
                EXPECT_EQ(state_->flush_calls, 0);
                ExpectError(builder->Add(Key("z", 1), {}), ErrorCode::InvalidArgument);
                ExpectError(builder->AddTrusted(Key("z", 1), {}), ErrorCode::InvalidArgument);
                ExpectError(builder->Finish(), ErrorCode::InvalidArgument);
                EXPECT_EQ(state_->operations, failed_operations);

                prefix_size += append_sizes[failing];
                if (failing % 2 == 1) {
                    complete_block_size = prefix_size;
                }
            }
        }
    }
}

TEST_F(TableBuilderTest, RejectsCallsAfterFinish) {
    auto builder = MakeBuilder();
    ASSERT_TRUE(builder->Finish().has_value());

    ExpectError(builder->Add(Key("a", 1), {}), ErrorCode::InvalidArgument);
    ExpectError(builder->AddTrusted(Key("a", 1), {}), ErrorCode::InvalidArgument);
    ExpectError(builder->Finish(), ErrorCode::InvalidArgument);
    EXPECT_EQ(state_->close_calls, 1);

    state_ = std::make_shared<WritableState>();
    state_->fail_sync = true;
    auto failed = MakeBuilder();
    ExpectError(failed->Finish(), ErrorCode::Io);
    ExpectError(failed->Finish(), ErrorCode::InvalidArgument);
}

TEST_F(TableBuilderTest, RejectsANullFile) {
    TableBuilder builder(nullptr, comparator_, {});

    ExpectError(builder.Add(Key("a", 1), {}), ErrorCode::InvalidArgument);
    ExpectError(builder.Finish(), ErrorCode::InvalidArgument);
}

TEST_F(TableBuilderTest, ReadsBackEveryEntryWithMatchingFiltersAndIndexKeys) {
    std::mt19937_64 random(20260924);
    const auto below = [&](std::size_t bound) {
        return std::uniform_int_distribution<std::size_t>(0, bound - 1)(random);
    };
    for (const std::size_t block_size : {std::size_t{1}, std::size_t{64}, std::size_t{4096}}) {
        for (const std::uint32_t restart_interval : {1U, 2U, 16U}) {
            SCOPED_TRACE(testing::Message() << block_size << "/" << restart_interval);
            std::vector<std::vector<std::byte>> keys;
            for (std::size_t index = below(300); index > 0; --index) {
                std::string user_key;
                for (std::size_t length = below(8); length > 0; --length) {
                    user_key.push_back("abc"[below(3)]);
                }
                keys.push_back(Key(user_key, below(1000),
                                   below(2) == 0 ? ValueKind::Value : ValueKind::Deletion));
            }
            std::ranges::sort(keys, [&](ByteView left, ByteView right) {
                return comparator_.Compare(left, right) < 0;
            });
            const auto duplicates = std::ranges::unique(keys, [&](ByteView left, ByteView right) {
                return comparator_.Compare(left, right) == 0;
            });
            keys.erase(duplicates.begin(), duplicates.end());

            state_ = std::make_shared<WritableState>();
            TableBuilderOptions options = WithFilter();
            options.block_size = block_size;
            options.restart_interval = restart_interval;
            auto builder = MakeBuilder(options);
            std::vector<std::pair<std::vector<std::byte>, std::vector<std::byte>>> expected;
            for (const std::vector<std::byte>& key : keys) {
                const std::vector<std::byte> value(below(20), std::byte{'v'});
                ASSERT_TRUE(builder->Add(key, value).has_value());
                expected.emplace_back(key, value);
            }
            ASSERT_TRUE(builder->Finish().has_value());

            TableContents table;
            ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, table));
            EXPECT_EQ(table.entries, expected);
            ASSERT_TRUE(table.filter.has_value());
            for (std::size_t index = 0; index < table.entries.size(); ++index) {
                const ByteView key = table.entries[index].first;
                EXPECT_TRUE(
                    table.filter->KeyMayMatch(table.entry_block_offsets[index],
                                              key.first(key.size() - InternalKeyTrailerSize)));
            }
            // Each index key separates its block from the next one.
            std::size_t entry = 0;
            for (std::size_t block = 0; block < table.data_handles.size(); ++block) {
                while (entry + 1 < table.entries.size() &&
                       table.entry_block_offsets[entry + 1] == table.data_handles[block].offset) {
                    ++entry;
                }
                EXPECT_GE(comparator_.Compare(table.index_keys[block], table.entries[entry].first),
                          0);
                if (entry + 1 < table.entries.size()) {
                    EXPECT_LT(comparator_.Compare(table.index_keys[block],
                                                  table.entries[entry + 1].first),
                              0);
                }
                ++entry;
            }
        }
    }
}

TEST_F(TableBuilderTest, DeduplicatesAdjacentUserKeysInFullTableFilter) {
    TableBuilderOptions options;
    options.filter_policy = BloomFilterPolicy(10);
    options.filter_layout = FilterLayout::FullTable;
    auto builder = MakeBuilder(options);
    // 100 MVCC versions of one user key plus one distinct key: deduplicated to 2
    // distinct user keys (1 region = 80 bytes) instead of 101 keys (2 regions = 144 bytes).
    for (SequenceNumber seq = 100; seq >= 1; --seq) {
        const ValueKind kind = (seq % 2 == 0) ? ValueKind::Value : ValueKind::Deletion;
        ASSERT_TRUE(builder->Add(Key("dup", seq, kind), AsBytes("v")).has_value());
    }
    ASSERT_TRUE(builder->Add(Key("other", 1), AsBytes("w")).has_value());
    ASSERT_TRUE(builder->Finish().has_value());

    TableContents table;
    ReadTable(state_->data, comparator_, table);
    ASSERT_TRUE(table.filter_handle.has_value());
    EXPECT_EQ(table.filter_handle->size, 80U);
    ASSERT_TRUE(table.full_filter.has_value());
    EXPECT_TRUE(table.full_filter->KeyMayMatch(AsBytes("dup")));
    EXPECT_TRUE(table.full_filter->KeyMayMatch(AsBytes("other")));
}

TEST_F(TableBuilderTest, BuildsPrefixFilterWithDeduplicationOutOfDomainAndValidation) {
    class EmptyNameExtractor final : public PrefixExtractor {
    public:
        [[nodiscard]] std::string_view Name() const noexcept override { return ""; }
        [[nodiscard]] bool InDomain(const ByteView&) const noexcept override { return true; }
        [[nodiscard]] ByteView Transform(const ByteView& key) const noexcept override {
            return key;
        }
    };

    // Empty extractor name is rejected before any writes.
    {
        const EmptyNameExtractor empty_name;
        TableBuilderOptions options;
        options.filter_policy = BloomFilterPolicy(10);
        options.prefix_extractor = &empty_name;
        auto builder = MakeBuilder(options);
        const Status added = builder->Add(Key("aaaa1", 1), AsBytes("v"));
        ASSERT_FALSE(added.has_value());
        EXPECT_EQ(added.error().code(), ErrorCode::InvalidArgument);
        EXPECT_FALSE(builder->Finish().has_value());
    }

    // Both FullTable and BlockBased layouts emit PrefixBloom1 alongside the whole-key filter,
    // deduplicating repeated user keys and consecutive identical prefixes while skipping
    // out-of-domain keys.
    const auto fixed4 = NewFixedPrefixExtractor(4);
    for (const FilterLayout layout : {FilterLayout::FullTable, FilterLayout::BlockBased}) {
        state_ = std::make_shared<WritableState>();
        TableBuilderOptions options;
        options.filter_policy = BloomFilterPolicy(10);
        options.filter_layout = layout;
        options.prefix_extractor = fixed4.get();
        auto builder = MakeBuilder(options);
        ASSERT_TRUE(builder->Add(Key("aa", 1), AsBytes("short")).has_value());
        ASSERT_TRUE(builder->Add(Key("p001_a", 2), AsBytes("v1")).has_value());
        ASSERT_TRUE(builder->Add(Key("p001_a", 1), AsBytes("v0")).has_value());
        ASSERT_TRUE(builder->Add(Key("p001_b", 1), AsBytes("v2")).has_value());
        ASSERT_TRUE(builder->Add(Key("p002_a", 1), AsBytes("v3")).has_value());
        ASSERT_TRUE(builder->Finish().has_value());

        TableContents table;
        ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, table));
        EXPECT_EQ(table.prefix_filter_key, PrefixFilterMetaKey(fixed4->Name()));
        ASSERT_TRUE(table.prefix_filter_handle.has_value());
        // 2 distinct prefixes fit in 1 region (16 + 64 = 80 bytes).
        EXPECT_EQ(table.prefix_filter_handle->size, 80U);
        ASSERT_TRUE(table.prefix_filter.has_value());
        EXPECT_TRUE(table.prefix_filter->KeyMayMatch(AsBytes("p001")));
        EXPECT_TRUE(table.prefix_filter->KeyMayMatch(AsBytes("p002")));
        EXPECT_FALSE(table.prefix_filter->KeyMayMatch(AsBytes("p999")));
    }

    // Prefix filter size overflow is surfaced when FilterBlockBuilder still admits the 9th key
    // (3817748688 bits/key fits 9 keys in legacy FilterBlockBuilder but caps FullFilterBuilder at 8).
    {
        state_ = std::make_shared<WritableState>();
        TableBuilderOptions options;
        options.filter_policy = BloomFilterPolicy(3817748688U);
        options.filter_layout = FilterLayout::BlockBased;
        options.prefix_extractor = fixed4.get();
        auto builder = MakeBuilder(options);
        for (int i = 0; i < 8; ++i) {
            ASSERT_TRUE(
                builder->Add(Key("p00" + std::to_string(i) + "_k", 1), AsBytes("v")).has_value());
        }
        const Status overflowed = builder->Add(Key("p008_k", 1), AsBytes("v"));
        ASSERT_FALSE(overflowed.has_value());
        EXPECT_EQ(overflowed.error().code(), ErrorCode::InvalidArgument);
        EXPECT_FALSE(builder->Finish().has_value());
    }

    // 0-length prefix (FixedPrefix(0)) deduplicates to the empty prefix cleanly.
    {
        const auto fixed0 = NewFixedPrefixExtractor(0);
        state_ = std::make_shared<WritableState>();
        TableBuilderOptions options;
        options.filter_policy = BloomFilterPolicy(10);
        options.filter_layout = FilterLayout::FullTable;
        options.prefix_extractor = fixed0.get();
        auto builder = MakeBuilder(options);
        ASSERT_TRUE(builder->Add(Key("a", 1), AsBytes("v1")).has_value());
        ASSERT_TRUE(builder->Add(Key("b", 1), AsBytes("v2")).has_value());
        ASSERT_TRUE(builder->Finish().has_value());

        TableContents table;
        ASSERT_NO_FATAL_FAILURE(ReadTable(state_->data, comparator_, table));
        EXPECT_EQ(table.prefix_filter_key, PrefixFilterMetaKey(fixed0->Name()));
        ASSERT_TRUE(table.prefix_filter.has_value());
        EXPECT_TRUE(table.prefix_filter->KeyMayMatch(AsBytes("")));
    }

    // Whole-key filter write failure in Finish skips building/writing the prefix filter.
    {
        state_ = std::make_shared<WritableState>();
        TableBuilderOptions options;
        options.filter_policy = BloomFilterPolicy(10);
        options.filter_layout = FilterLayout::FullTable;
        options.prefix_extractor = fixed4.get();
        auto builder = MakeBuilder(options);
        ASSERT_TRUE(builder->Add(Key("p001_a", 1), AsBytes("v1")).has_value());
        // Calls 1 & 2 write the data block + trailer; call 3 writes the whole-key filter.
        state_->fail_append_call = 3;
        const Status finished = builder->Finish();
        ASSERT_FALSE(finished.has_value());
        EXPECT_EQ(finished.error().code(), ErrorCode::Io);
    }
}

}  // namespace
}  // namespace modern_leveldb
