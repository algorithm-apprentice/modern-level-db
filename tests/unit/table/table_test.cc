#include "table/table.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "cache/sharded_lru_cache.h"
#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/crc32c.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "table/block.h"
#include "table/block_builder.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/full_filter.h"
#include "table/table_builder.h"

namespace modern_leveldb {
namespace {

template <typename T>
concept OpenableWith = requires(std::unique_ptr<RandomAccessFile> file, T&& comparator) {
    Table::Open(std::move(file), 0, std::forward<T>(comparator), TableOptions{});
};

static_assert(!std::is_copy_constructible_v<Table>);
static_assert(!std::is_move_constructible_v<Table>);
static_assert(!std::is_copy_constructible_v<Table::Iterator>);
static_assert(!std::is_move_constructible_v<Table::Iterator>);
static_assert(!std::is_constructible_v<Table::Iterator, Table&&>);
static_assert(OpenableWith<const InternalKeyComparator&>);
static_assert(!OpenableWith<InternalKeyComparator>);

// Independent table bytes shared with the writer tests; provenance is the pinned
// LevelDB writer, not this reader's own encoder.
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
// Unmodified Google LevelDB tables containing a=256*"x", b=256*"y".
constexpr std::string_view SnappyCompressedTable =
    "920414000180026178fe0100fe0100fe0100fa01002105046279fe0100fe0100fe0100fa01001c0000"
    "00000100000001810a0bb8000000000100000000c0f2a1b000010263002f000000000100000000d1"
    "dc2bbb3408410e000000000000000000000000000000000000000000000000000000000000000000"
    "00000057fb808b247547db";
constexpr std::string_view ZstdCompressedTable =
    "28b52ffd601201ed0000a0000180026178000180026279000000000100000002007c40153e058a025d"
    "85c3da000000000100000000c0f2a1b0000102630027000000000100000000246737712c08390e0000"
    "0000000000000000000000000000000000000000000000000000000000000000000057fb808b2475"
    "47db";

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

class CaseInsensitiveComparator final : public Comparator {
public:
    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        const std::size_t common = std::min(left.size(), right.size());
        for (std::size_t index = 0; index < common; ++index) {
            const unsigned int left_byte = Fold(left[index]);
            const unsigned int right_byte = Fold(right[index]);
            if (left_byte != right_byte) {
                return left_byte < right_byte ? -1 : 1;
            }
        }
        return left.size() == right.size() ? 0 : (left.size() < right.size() ? -1 : 1);
    }
    std::string_view Name() const noexcept override { return "test.CaseInsensitive"; }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}

private:
    static unsigned int Fold(std::byte value) noexcept {
        const auto byte = std::to_integer<unsigned int>(value);
        return byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte;
    }
};

struct ReadableState {
    std::vector<std::byte> data;
    std::atomic<int> read_calls = 0;
    std::optional<int> fail_read_call;
    std::size_t maximum_chunk = std::numeric_limits<std::size_t>::max();
    bool return_oversized_count = false;
    bool return_views = false;
    std::uint64_t forbidden_filter_offset = std::numeric_limits<std::uint64_t>::max();
    std::atomic<int> forbidden_filter_requests = 0;
};

class MemoryRandomAccessFile final : public RandomAccessFile {
public:
    explicit MemoryRandomAccessFile(std::shared_ptr<ReadableState> state)
        : state_(std::move(state)) {}

    Result<std::size_t> Read(std::uint64_t offset, MutableByteView output) const override {
        if (offset == state_->forbidden_filter_offset) {
            ++state_->forbidden_filter_requests;
        }
        const int call = ++state_->read_calls;
        if (state_->fail_read_call == call) {
            return std::unexpected(Error::Io("injected read failure"));
        }
        if (state_->return_oversized_count) {
            return output.size() + 1;
        }
        if (offset >= state_->data.size()) {
            return 0;
        }
        const std::size_t count =
            std::min({output.size(), state_->data.size() - static_cast<std::size_t>(offset),
                      state_->maximum_chunk});
        std::copy_n(state_->data.begin() + static_cast<std::ptrdiff_t>(offset), count,
                    output.begin());
        return count;
    }

    std::optional<ByteView> TryReadView(std::uint64_t offset,
                                        std::size_t size) const noexcept override {
        if (offset == state_->forbidden_filter_offset) {
            ++state_->forbidden_filter_requests;
        }
        if (!state_->return_views || offset > state_->data.size()) {
            return std::nullopt;
        }
        const std::size_t start = static_cast<std::size_t>(offset);
        if (size > state_->data.size() - start) {
            return std::nullopt;
        }
        return ByteView(state_->data).subspan(start, size);
    }

private:
    std::shared_ptr<ReadableState> state_;
};

class MemoryWritableFile final : public WritableFile {
public:
    explicit MemoryWritableFile(std::vector<std::byte>& data) : data_(data) {}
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

struct Entry {
    std::vector<std::byte> key;
    std::vector<std::byte> value;

    friend bool operator==(const Entry&, const Entry&) = default;
};

struct Lookup {
    ValueKind kind;
    std::vector<std::byte> value;
};

std::vector<std::byte> BuildTable(const std::vector<Entry>& entries,
                                  const TableBuilderOptions& options,
                                  const InternalKeyComparator& comparator) {
    std::vector<std::byte> data;
    TableBuilder builder(std::make_unique<MemoryWritableFile>(data), comparator, options);
    for (const Entry& entry : entries) {
        EXPECT_TRUE(builder.Add(entry.key, entry.value).has_value());
    }
    EXPECT_TRUE(builder.Finish().has_value());
    return data;
}

// Assembles tables block by block, so that tests can store blocks with valid
// checksums that no writer produces.
class TableAssembler {
public:
    BlockHandle AddBlock(ByteView contents, unsigned int type = 0) {
        const BlockHandle handle{.offset = data_.size(), .size = contents.size()};
        data_.insert(data_.end(), contents.begin(), contents.end());
        data_.push_back(static_cast<std::byte>(type));
        const ByteView typed = ByteView(data_).last(contents.size() + 1);
        AppendFixed32(data_, MaskCrc32c(Crc32c(typed)));
        return handle;
    }

    std::vector<std::byte> Finish(BlockHandle metaindex, BlockHandle index) {
        const auto footer = EncodeFooter({.metaindex = metaindex, .index = index});
        data_.insert(data_.end(), footer.begin(), footer.end());
        return std::move(data_);
    }

private:
    std::vector<std::byte> data_;
};

std::vector<std::byte> BlockOf(std::initializer_list<std::pair<ByteView, ByteView>> entries) {
    BlockBuilder builder(1);
    for (const auto& [key, value] : entries) {
        builder.Add(key, value);
    }
    return Materialize(builder.Finish());
}

void AppendEntry(std::vector<std::byte>& entries, std::uint32_t shared, ByteView key_delta,
                 ByteView value) {
    AppendVarint32(entries, shared);
    AppendVarint32(entries, static_cast<std::uint32_t>(key_delta.size()));
    AppendVarint32(entries, static_cast<std::uint32_t>(value.size()));
    entries.insert(entries.end(), key_delta.begin(), key_delta.end());
    entries.insert(entries.end(), value.begin(), value.end());
}

std::vector<std::byte> RawBlock(std::vector<std::byte> entries,
                                std::initializer_list<std::uint32_t> restarts) {
    for (const std::uint32_t restart : restarts) {
        AppendFixed32(entries, restart);
    }
    AppendFixed32(entries, static_cast<std::uint32_t>(restarts.size()));
    return entries;
}

std::vector<std::byte> HandleOf(BlockHandle handle) {
    std::vector<std::byte> encoded;
    AppendBlockHandle(encoded, handle);
    return encoded;
}

class TableTest : public testing::Test {
protected:
    Result<std::unique_ptr<Table>> TryOpen(std::vector<std::byte> data,
                                           const TableOptions& options = {},
                                           std::optional<std::uint64_t> reported_size = {}) {
        state_ = std::make_shared<ReadableState>();
        state_->data = std::move(data);
        return Table::Open(std::make_unique<MemoryRandomAccessFile>(state_),
                           reported_size.value_or(state_->data.size()), comparator_, options);
    }

    std::unique_ptr<Table> Open(std::vector<std::byte> data, const TableOptions& options = {}) {
        auto table = TryOpen(std::move(data), options);
        EXPECT_TRUE(table.has_value()) << table.error().ToString();
        return table.has_value() ? std::move(*table) : nullptr;
    }

    static TableOptions WithFilter(TableOptions options = {}) {
        options.filter_policy = BloomFilterPolicy(10);
        return options;
    }

    static TableOptions ArbitraryKeys(TableOptions options = {}) {
        options.block_key_format = BlockKeyFormat::Arbitrary;
        return options;
    }

    static Result<std::optional<Lookup>> TryGet(const Table& table, std::string_view user_key,
                                                SequenceNumber sequence,
                                                const TableReadOptions& options = {}) {
        auto key = LookupKey::Create(AsBytes(user_key), sequence);
        EXPECT_TRUE(key.has_value());
        std::vector<std::byte> value;
        const Result<TableLookupKind> kind = table.Get(*key, value, options);
        if (!kind.has_value()) {
            return std::unexpected(kind.error());
        }
        if (*kind == TableLookupKind::Missing) {
            return std::optional<Lookup>();
        }
        return std::optional<Lookup>(Lookup{
            .kind = *kind == TableLookupKind::Value ? ValueKind::Value : ValueKind::Deletion,
            .value = std::move(value),
        });
    }

    static std::optional<Lookup> Get(const Table& table, std::string_view user_key,
                                     SequenceNumber sequence,
                                     const TableReadOptions& options = {}) {
        auto lookup = TryGet(table, user_key, sequence, options);
        EXPECT_TRUE(lookup.has_value()) << lookup.error().ToString();
        return lookup.has_value() ? std::move(*lookup) : std::nullopt;
    }

    static void ExpectValue(const std::optional<Lookup>& lookup, std::string_view value) {
        ASSERT_TRUE(lookup.has_value());
        EXPECT_EQ(lookup->kind, ValueKind::Value);
        EXPECT_EQ(AsStringView(lookup->value), value);
    }

    template <typename T>
    static void ExpectError(const Result<T>& result, ErrorCode code) {
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), code) << result.error().ToString();
    }

    static std::vector<Entry> ScanForward(const Table& table) {
        std::vector<Entry> entries;
        Table::Iterator iterator(table);
        Status status = iterator.SeekToFirst();
        while (status.has_value() && iterator.valid()) {
            entries.push_back({Materialize(iterator.key()), Materialize(iterator.value())});
            status = iterator.Next();
        }
        EXPECT_TRUE(status.has_value());
        return entries;
    }

    static std::vector<Entry> ScanBackward(const Table& table) {
        std::vector<Entry> entries;
        Table::Iterator iterator(table);
        Status status = iterator.SeekToLast();
        while (status.has_value() && iterator.valid()) {
            entries.push_back({Materialize(iterator.key()), Materialize(iterator.value())});
            status = iterator.Prev();
        }
        EXPECT_TRUE(status.has_value());
        std::reverse(entries.begin(), entries.end());
        return entries;
    }

    // Entries with one version per block: k@30 = v30, k@20 deleted, k@10 = v10, m@5 = m5.
    std::vector<std::byte> VersionedTable() {
        TableBuilderOptions options;
        options.block_size = 1;
        return BuildTable({{Key("k", 30), Materialize(AsBytes("v30"))},
                           {Key("k", 20, ValueKind::Deletion), {}},
                           {Key("k", 10), Materialize(AsBytes("v10"))},
                           {Key("m", 5), Materialize(AsBytes("m5"))}},
                          options, comparator_);
    }

    InternalKeyComparator comparator_{BytewiseComparator()};
    std::shared_ptr<ReadableState> state_;
};

std::vector<std::byte> FullFilterFor(std::string_view key) {
    FullFilterBuilder builder{BloomFilterPolicy(10)};
    const auto added = builder.AddKey(AsBytes(key));
    if (!added.has_value()) {
        throw std::runtime_error(added.error().ToString());
    }
    return Materialize(builder.Finish());
}

class CountingBytewiseComparator final : public Comparator {
public:
    int Compare(const ByteView& left, const ByteView& right) const noexcept override {
        ++comparisons;
        return BytewiseComparator().Compare(left, right);
    }
    std::string_view Name() const noexcept override { return "test.CountingBytewise"; }
    void FindShortestSeparator(std::vector<std::byte>& start, ByteView limit) const override {
        BytewiseComparator().FindShortestSeparator(start, limit);
    }
    void FindShortSuccessor(std::vector<std::byte>& key) const override {
        BytewiseComparator().FindShortSuccessor(key);
    }
    mutable std::atomic<int> comparisons{0};
};

TEST_F(TableTest, FullFilterRejectsBeforeIndexComparisonOrDataReads) {
    TableAssembler encoded;
    const auto data = encoded.AddBlock(BlockOf({{Key("key", 1), AsBytes("value")}}));
    const auto payload = FullFilterFor("key");
    const auto full = encoded.AddBlock(payload);
    const auto meta = encoded.AddBlock(BlockOf({{AsBytes(FullFilterMetaKey), HandleOf(full)}}));
    const auto index = encoded.AddBlock(BlockOf({{Key("z", MaxSequenceNumber), HandleOf(data)}}));
    state_ = std::make_shared<ReadableState>();
    state_->data = encoded.Finish(meta, index);
    CountingBytewiseComparator user_comparator;
    InternalKeyComparator comparator(user_comparator);
    auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), state_->data.size(),
                              comparator, WithFilter());
    ASSERT_TRUE(opened.has_value());
    user_comparator.comparisons.store(0);
    const auto reads = state_->read_calls.load();
    EXPECT_FALSE(Get(**opened, "absent", MaxSequenceNumber).has_value());
    EXPECT_EQ(user_comparator.comparisons.load(), 0);
    EXPECT_EQ(state_->read_calls.load(), reads);
    ExpectValue(Get(**opened, "key", MaxSequenceNumber), "value");
}

TEST_F(TableTest, RecognizedFullFilterCorruptionDoesNotFallBackToLegacy) {
    TableAssembler encoded;
    const auto data = encoded.AddBlock(BlockOf({{Key("key", 1), AsBytes("value")}}));
    FilterBlockBuilder legacy{BloomFilterPolicy(10)};
    ASSERT_TRUE(legacy.StartBlock(0).has_value());
    ASSERT_TRUE(legacy.AddKey(AsBytes("key")).has_value());
    const auto old_filter = encoded.AddBlock(legacy.Finish());
    auto malformed = FullFilterFor("key");
    malformed[4] = std::byte{0};
    const auto full = encoded.AddBlock(malformed);
    const auto meta = encoded.AddBlock(BlockOf({
        {AsBytes("filter.leveldb.BuiltinBloomFilter2"), HandleOf(old_filter)},
        {AsBytes(FullFilterMetaKey), HandleOf(full)},
    }));
    const auto index = encoded.AddBlock(BlockOf({{Key("z", MaxSequenceNumber), HandleOf(data)}}));
    const auto bytes = encoded.Finish(meta, index);
    ExpectError(TryOpen(bytes, WithFilter()), ErrorCode::Corruption);
    const auto disabled = Open(bytes);
    ASSERT_NE(disabled, nullptr);
    ExpectValue(Get(*disabled, "key", MaxSequenceNumber), "value");
}

TEST_F(TableTest, MalformedSelectedFullHandleIsNotHiddenByAValidLegacyFilter) {
    TableAssembler encoded;
    FilterBlockBuilder legacy{BloomFilterPolicy(10)};
    const auto old_filter = encoded.AddBlock(legacy.Finish());
    const std::array invalid_full_handle{std::byte{0x80}};
    const auto meta = encoded.AddBlock(BlockOf({
        {AsBytes("filter.leveldb.BuiltinBloomFilter2"), HandleOf(old_filter)},
        {AsBytes(FullFilterMetaKey), invalid_full_handle},
    }));
    const auto index = encoded.AddBlock(BlockOf({}));
    const auto opened = TryOpen(encoded.Finish(meta, index), WithFilter());
    ExpectError(opened, ErrorCode::Corruption);
}

TEST_F(TableTest, SelectedFullFilterIgnoresMalformedUnselectedLegacyHandlesAndPayloads) {
    for (const bool malformed_handle : {false, true}) {
        TableAssembler encoded;
        const auto data = encoded.AddBlock(BlockOf({{Key("key", 1), AsBytes("value")}}));
        const std::array invalid_legacy{std::byte{0}};
        const auto legacy = encoded.AddBlock(invalid_legacy);
        const auto full = encoded.AddBlock(FullFilterFor("key"));
        const auto legacy_handle = malformed_handle ? std::vector{std::byte{0x80}} : HandleOf(legacy);
        const auto meta = encoded.AddBlock(BlockOf({
            {AsBytes("filter.leveldb.BuiltinBloomFilter2"), legacy_handle},
            {AsBytes(FullFilterMetaKey), HandleOf(full)},
        }));
        const auto index =
            encoded.AddBlock(BlockOf({{Key("z", MaxSequenceNumber), HandleOf(data)}}));
        const auto opened = Open(encoded.Finish(meta, index), WithFilter());
        ASSERT_NE(opened, nullptr);
        ExpectValue(Get(*opened, "key", MaxSequenceNumber), "value");
    }
}

TEST_F(TableTest, UnknownFullFilterVersionDoesNotSuppressRecognizedLegacyFiltering) {
    for (const bool legacy_valid : {false, true}) {
        TableAssembler encoded;
        const auto data = encoded.AddBlock(BlockOf({{Key("key", 1), AsBytes("value")}}));
        FilterBlockBuilder legacy{BloomFilterPolicy(10)};
        ASSERT_TRUE(legacy.StartBlock(0).has_value());
        ASSERT_TRUE(legacy.AddKey(AsBytes("key")).has_value());
        auto payload = Materialize(legacy.Finish());
        ASSERT_FALSE(payload.empty());
        if (!legacy_valid) {
            payload.back() = std::byte{10};
        }
        const auto old_filter = encoded.AddBlock(payload);
        const std::array invalid_unknown_handle{std::byte{0x80}};
        const auto meta = encoded.AddBlock(BlockOf({
            {AsBytes("filter.leveldb.BuiltinBloomFilter2"), HandleOf(old_filter)},
            {AsBytes("filter.modern_leveldb.FullBloom2"), invalid_unknown_handle},
        }));
        const auto index =
            encoded.AddBlock(BlockOf({{Key("z", MaxSequenceNumber), HandleOf(data)}}));
        const auto opened = TryOpen(encoded.Finish(meta, index), WithFilter());
        if (legacy_valid) {
            ASSERT_TRUE(opened.has_value());
            ExpectValue(Get(**opened, "key", MaxSequenceNumber), "value");
        } else {
            ExpectError(opened, ErrorCode::Corruption);
        }
    }
}

TEST_F(TableTest, FullFilterPayloadShapeIsRejectedBeforeRequestingPayloadBytes) {
    for (const bool views : {false, true}) {
        TableAssembler encoded;
        const auto full = encoded.AddBlock(std::vector<std::byte>(81));
        const auto meta = encoded.AddBlock(BlockOf({{AsBytes(FullFilterMetaKey), HandleOf(full)}}));
        const auto index = encoded.AddBlock(BlockOf({}));
        state_ = std::make_shared<ReadableState>();
        state_->data = encoded.Finish(meta, index);
        state_->return_views = views;
        state_->forbidden_filter_offset = full.offset;
        const auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_),
                                         state_->data.size(), comparator_, WithFilter());
        ExpectError(opened, ErrorCode::Corruption);
        EXPECT_EQ(state_->forbidden_filter_requests.load(), 0);
    }
}

TEST_F(TableTest, FullFilterUsesTheStoredBlockChecksumBeforeHeaderAdmission) {
    TableAssembler encoded;
    const auto full = encoded.AddBlock(FullFilterFor("key"));
    const auto meta = encoded.AddBlock(BlockOf({{AsBytes(FullFilterMetaKey), HandleOf(full)}}));
    const auto index = encoded.AddBlock(BlockOf({}));
    auto bytes = encoded.Finish(meta, index);
    bytes[static_cast<std::size_t>(full.offset)] ^= std::byte{1};
    const auto opened = TryOpen(bytes, WithFilter());
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::Corruption);
    EXPECT_NE(opened.error().message().find("checksum"), std::string_view::npos);
    EXPECT_TRUE(TryOpen(bytes).has_value());
}

TEST_F(TableTest, ReadsWrittenFullFiltersAcrossVersionsCompressionAndBorrowedBacking) {
    const std::vector<Entry> entries{
        {Key("k", 30), Materialize(AsBytes("new"))},
        {Key("k", 20, ValueKind::Deletion), {}},
        {Key("k", 10), Materialize(AsBytes("old"))},
        {Key("m", 5), Materialize(AsBytes("other"))},
    };
    for (const auto compression :
         {BlockCompression::None, BlockCompression::Snappy, BlockCompression::Zstd}) {
        TableBuilderOptions options;
        options.filter_policy = BloomFilterPolicy(10);
        options.filter_layout = FilterLayout::FullTable;
        options.block_size = 1;
        options.compression = compression;
        const auto bytes = BuildTable(entries, options, comparator_);
        for (const bool views : {false, true}) {
            state_ = std::make_shared<ReadableState>();
            state_->data = bytes;
            state_->return_views = views;
            auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_),
                                      bytes.size(), comparator_, WithFilter());
            ASSERT_TRUE(opened.has_value());
            ExpectValue(Get(**opened, "k", 30), "new");
            const auto deleted = Get(**opened, "k", 29);
            ASSERT_TRUE(deleted.has_value());
            EXPECT_EQ(deleted->kind, ValueKind::Deletion);
            ExpectValue(Get(**opened, "k", 19), "old");
            EXPECT_FALSE(Get(**opened, "k", 0).has_value());
            EXPECT_FALSE(Get(**opened, "absent", MaxSequenceNumber).has_value());
            EXPECT_EQ(ScanForward(**opened), entries);
            EXPECT_EQ(ScanBackward(**opened), entries);
        }
    }
}

TEST_F(TableTest, ReadsLevelDbTables) {
    const auto table = Open(FromHex(ThreeBlockTable), WithFilter());
    ASSERT_NE(table, nullptr);

    EXPECT_EQ(ScanForward(*table), (std::vector<Entry>{
                                       {Key("apple", 3), Materialize(AsBytes("a"))},
                                       {Key("apricot", 2), Materialize(AsBytes("b"))},
                                       {Key("banana", 1, ValueKind::Deletion), {}},
                                   }));
    ExpectValue(Get(*table, "apple", MaxSequenceNumber), "a");
    ExpectValue(Get(*table, "apricot", MaxSequenceNumber), "b");
    const auto banana = Get(*table, "banana", MaxSequenceNumber);
    ASSERT_TRUE(banana.has_value());
    EXPECT_EQ(banana->kind, ValueKind::Deletion);
    EXPECT_FALSE(Get(*table, "aardvark", MaxSequenceNumber).has_value());
    EXPECT_FALSE(Get(*table, "cherry", MaxSequenceNumber).has_value());

    const auto empty = Open(FromHex(EmptyTableWithFilter), WithFilter());
    ASSERT_NE(empty, nullptr);
    EXPECT_TRUE(ScanForward(*empty).empty());
    EXPECT_FALSE(Get(*empty, "apple", MaxSequenceNumber).has_value());
}

TEST_F(TableTest, ReadsLevelDbSnappyAndZstdGoldenTables) {
    for (const std::string_view encoded : {SnappyCompressedTable, ZstdCompressedTable}) {
        const auto table = Open(FromHex(encoded), ArbitraryKeys());
        ASSERT_NE(table, nullptr);
        const std::vector<Entry> entries = ScanForward(*table);
        ASSERT_EQ(entries.size(), 2U);
        EXPECT_EQ(entries[0].key, Materialize(AsBytes("a")));
        EXPECT_EQ(entries[0].value, std::vector<std::byte>(256, std::byte{'x'}));
        EXPECT_EQ(entries[1].key, Materialize(AsBytes("b")));
        EXPECT_EQ(entries[1].value, std::vector<std::byte>(256, std::byte{'y'}));
    }
}

TEST_F(TableTest, FindsTheVersionVisibleAtTheLookupSequence) {
    const auto table = Open(VersionedTable());
    ASSERT_NE(table, nullptr);

    ExpectValue(Get(*table, "k", 40), "v30");
    ExpectValue(Get(*table, "k", 30), "v30");
    const auto deleted = Get(*table, "k", 29);
    ASSERT_TRUE(deleted.has_value());
    EXPECT_EQ(deleted->kind, ValueKind::Deletion);
    EXPECT_TRUE(deleted->value.empty());
    ExpectValue(Get(*table, "k", 15), "v10");
    EXPECT_FALSE(Get(*table, "k", 9).has_value());
    EXPECT_FALSE(Get(*table, "l", MaxSequenceNumber).has_value());
    EXPECT_FALSE(Get(*table, "m", 4).has_value());
    EXPECT_FALSE(Get(*table, "z", MaxSequenceNumber).has_value());
}

TEST_F(TableTest, PreservesNonValueOutputAndCopiesValuesBeyondAllBackingOwners) {
    for (const bool views : {false, true}) {
        SCOPED_TRACE(views);
        auto cache = std::make_unique<BlockCache>(0);
        TableOptions options;
        options.block_cache = cache.get();
        state_ = std::make_shared<ReadableState>();
        state_->data = VersionedTable();
        state_->return_views = views;
        auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_),
                                  state_->data.size(), comparator_, options);
        ASSERT_TRUE(opened.has_value());
        auto table = std::move(*opened);
        const std::vector<std::byte> sentinel = Materialize(AsBytes("sentinel"));
        std::vector<std::byte> value = sentinel;
        for (const auto& [user_key, sequence, expected] :
             std::vector<std::tuple<std::string_view, SequenceNumber, TableLookupKind>>{
                 {"z", MaxSequenceNumber, TableLookupKind::Missing},
                 {"k", 9, TableLookupKind::Missing},
                 {"l", MaxSequenceNumber, TableLookupKind::Missing},
                 {"m", 4, TableLookupKind::Missing},
                 {"k", 29, TableLookupKind::Deletion}}) {
            SCOPED_TRACE(user_key);
            value = sentinel;
            auto key = LookupKey::Create(AsBytes(user_key), sequence);
            ASSERT_TRUE(key.has_value());
            const auto found = table->Get(*key, value);
            ASSERT_TRUE(found.has_value());
            EXPECT_EQ(*found, expected);
            EXPECT_EQ(value, sentinel);
        }
        auto key = LookupKey::Create(AsBytes("k"), 40);
        ASSERT_TRUE(key.has_value());
        const auto found = table->Get(*key, value);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(*found, TableLookupKind::Value);
        table.reset();
        cache.reset();
        state_.reset();
        EXPECT_EQ(AsStringView(value), "v30");
    }
}

TEST_F(TableTest, LookupDoesNotReadTheNextBlockAfterASelectedBlockMiss) {
    const auto table = Open(FromHex(ThreeBlockTable));
    ASSERT_NE(table, nullptr);
    const int before = state_->read_calls;
    state_->fail_read_call = before + 2;
    const std::vector<std::byte> sentinel = Materialize(AsBytes("sentinel"));
    std::vector<std::byte> value = sentinel;
    auto key = LookupKey::Create(AsBytes("apq"), MaxSequenceNumber);
    ASSERT_TRUE(key.has_value());

    const auto found = table->Get(*key, value);

    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, TableLookupKind::Missing);
    EXPECT_EQ(value, sentinel);
    EXPECT_EQ(state_->read_calls.load(), before + 1);
}

TEST_F(TableTest, ComparesUserKeysWithTheUserComparator) {
    const CaseInsensitiveComparator user_comparator;
    const InternalKeyComparator comparator(user_comparator);
    state_ = std::make_shared<ReadableState>();
    state_->data = BuildTable({{Key("Key", 3), Materialize(AsBytes("value"))}}, {}, comparator);

    auto table = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), state_->data.size(),
                             comparator, {});
    ASSERT_TRUE(table.has_value());

    ExpectValue(Get(**table, "KEY", MaxSequenceNumber), "value");
    ExpectValue(Get(**table, "key", MaxSequenceNumber), "value");
}

TEST_F(TableTest, IteratesAcrossBlocksInBothDirections) {
    const auto table = Open(FromHex(ThreeBlockTable));
    ASSERT_NE(table, nullptr);
    Table::Iterator iterator(*table);
    EXPECT_FALSE(iterator.valid());

    // "apq" separates the first two blocks, so the seek continues in the second.
    ASSERT_TRUE(iterator.Seek(Key("apq", MaxSequenceNumber)).has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(Materialize(iterator.key()), Key("apricot", 2));
    ASSERT_TRUE(iterator.Prev().has_value());
    EXPECT_EQ(Materialize(iterator.key()), Key("apple", 3));
    ASSERT_TRUE(iterator.Prev().has_value());
    EXPECT_FALSE(iterator.valid());

    ASSERT_TRUE(iterator.Seek(Key("apple", 3)).has_value());
    EXPECT_EQ(Materialize(iterator.key()), Key("apple", 3));
    ASSERT_TRUE(iterator.Seek(Key("zebra", 1)).has_value());
    EXPECT_FALSE(iterator.valid());
    ASSERT_TRUE(iterator.SeekToLast().has_value());
    EXPECT_EQ(Materialize(iterator.key()), Key("banana", 1, ValueKind::Deletion));
    EXPECT_TRUE(iterator.value().empty());
    ASSERT_TRUE(iterator.Next().has_value());
    EXPECT_FALSE(iterator.valid());

    // A lookup reads only the block that the index chooses. "applesauce" sorts
    // before the separator "apq" but after the block's only key, "apple".
    EXPECT_FALSE(Get(*table, "applesauce", MaxSequenceNumber).has_value());
}

TEST_F(TableTest, ReusesTheCurrentDataBlockAcrossPositioningWithoutACache) {
    TableBuilderOptions options;
    options.compression = BlockCompression::Snappy;
    const std::string value(256, 'v');
    const auto table = Open(BuildTable({{Key("a", 3), Materialize(AsBytes("new"))},
                                        {Key("a", 1), Materialize(AsBytes("old"))},
                                        {Key("b", 2), Materialize(AsBytes(value))},
                                        {Key("c", 1), Materialize(AsBytes("last"))}},
                                       options, comparator_));
    ASSERT_NE(table, nullptr);
    Table::Iterator iterator(*table);
    ASSERT_TRUE(iterator.SeekToFirst().has_value());
    ASSERT_TRUE(iterator.valid());
    const int reads = state_->read_calls;

    ASSERT_TRUE(iterator.Seek(Key("b", MaxSequenceNumber)).has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(Materialize(iterator.key()), Key("b", 2));
    EXPECT_EQ(AsStringView(iterator.value()), value);
    ASSERT_TRUE(iterator.Seek(Key("a", 1)).has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(AsStringView(iterator.value()), "old");
    ASSERT_TRUE(iterator.SeekToFirst().has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(AsStringView(iterator.value()), "new");
    ASSERT_TRUE(iterator.SeekToLast().has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(AsStringView(iterator.value()), "last");
    ASSERT_TRUE(iterator.Prev().has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(AsStringView(iterator.value()), value);
    ASSERT_TRUE(iterator.Next().has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(AsStringView(iterator.value()), "last");
    EXPECT_EQ(state_->read_calls.load(), reads);
}

TEST_F(TableTest, ReleasesTheRetainedBlockAtExhaustionAndAfterReadFailure) {
    const auto table = Open(FromHex(ThreeBlockTable));
    ASSERT_NE(table, nullptr);
    Table::Iterator iterator(*table);
    ASSERT_TRUE(iterator.SeekToFirst().has_value());
    const int reads = state_->read_calls;
    ASSERT_TRUE(iterator.SeekToFirst().has_value());
    EXPECT_EQ(state_->read_calls.load(), reads);

    ASSERT_TRUE(iterator.SeekToLast().has_value());
    EXPECT_EQ(state_->read_calls.load(), reads + 1);
    ASSERT_TRUE(iterator.SeekToLast().has_value());
    EXPECT_EQ(state_->read_calls.load(), reads + 1);
    ASSERT_TRUE(iterator.Next().has_value());
    EXPECT_FALSE(iterator.valid());
    ASSERT_TRUE(iterator.SeekToLast().has_value());
    EXPECT_EQ(state_->read_calls.load(), reads + 2);

    state_->fail_read_call = reads + 3;
    ExpectError(iterator.Prev(), ErrorCode::Io);
    EXPECT_FALSE(iterator.valid());
    state_->fail_read_call.reset();
    ASSERT_TRUE(iterator.SeekToLast().has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(Materialize(iterator.key()), Key("banana", 1, ValueKind::Deletion));
    EXPECT_EQ(state_->read_calls.load(), reads + 4);
}

TEST_F(TableTest, EmptyTablesHaveNoPositions) {
    const auto table = Open(BuildTable({}, {}, comparator_));
    ASSERT_NE(table, nullptr);
    Table::Iterator iterator(*table);

    ASSERT_TRUE(iterator.SeekToFirst().has_value());
    EXPECT_FALSE(iterator.valid());
    ASSERT_TRUE(iterator.SeekToLast().has_value());
    EXPECT_FALSE(iterator.valid());
    ASSERT_TRUE(iterator.Seek(Key("a", 1)).has_value());
    EXPECT_FALSE(iterator.valid());
}

TEST_F(TableTest, SkipsDataBlocksTheFilterRulesOut) {
    std::vector<Entry> entries;
    for (int index = 0; index < 100; ++index) {
        entries.push_back({Key("key" + std::to_string(1000 + index), 1), {}});
    }
    TableBuilderOptions options;
    options.filter_policy = BloomFilterPolicy(10);
    const std::vector<std::byte> data = BuildTable(entries, options, comparator_);

    const auto filtered = Open(data, WithFilter());
    ASSERT_NE(filtered, nullptr);
    const int reads_after_open = state_->read_calls;
    for (int index = 0; index < 100; ++index) {
        EXPECT_FALSE(Get(*filtered, "absent" + std::to_string(index), 1).has_value());
    }
    // A Bloom filter with ten bits per key has a false-positive rate near 1%.
    EXPECT_LT(state_->read_calls - reads_after_open, 10);
    EXPECT_TRUE(Get(*filtered, "key1050", 1).has_value());

    const auto unfiltered = Open(data);
    ASSERT_NE(unfiltered, nullptr);
    const int unfiltered_reads = state_->read_calls;
    EXPECT_FALSE(Get(*unfiltered, "absent", 1).has_value());
    EXPECT_EQ(state_->read_calls - unfiltered_reads, 1);

    const auto without_filter_block = Open(BuildTable(entries, {}, comparator_), WithFilter());
    ASSERT_NE(without_filter_block, nullptr);
    EXPECT_TRUE(Get(*without_filter_block, "key1050", 1).has_value());
}

TEST_F(TableTest, ServesRepeatedReadsFromTheBlockCache) {
    BlockCache cache(1 << 20);
    TableOptions options;
    options.block_cache = &cache;
    const auto table = Open(VersionedTable(), options);
    ASSERT_NE(table, nullptr);

    const int before = state_->read_calls;
    ExpectValue(Get(*table, "k", 40), "v30");
    EXPECT_EQ(state_->read_calls - before, 1);
    ExpectValue(Get(*table, "k", 40), "v30");
    EXPECT_EQ(state_->read_calls - before, 1);
    EXPECT_GT(cache.total_charge(), 0U);

    static_cast<void>(ScanForward(*table));
    const int after_scan = state_->read_calls;
    static_cast<void>(ScanForward(*table));
    EXPECT_EQ(state_->read_calls, after_scan);
}

TEST_F(TableTest, ChargesCompressedBlocksByTheirDecodedSize) {
    TableBuilderOptions builder_options;
    builder_options.block_size = 1 << 20;
    builder_options.compression = BlockCompression::Snappy;
    const std::vector<std::byte> value(64 * 1024, std::byte{'x'});
    const std::vector<std::byte> data =
        BuildTable({{Key("key", 1), value}}, builder_options, comparator_);

    const Result<Footer> footer = DecodeFooter(ByteView(data).last<FooterSize>());
    ASSERT_TRUE(footer.has_value());
    const auto stored_index =
        ByteView(data).subspan(footer->index.offset, footer->index.size + BlockTrailerSize);
    Result<BlockContents> index_contents = DecodeStoredBlock(Materialize(stored_index));
    ASSERT_TRUE(index_contents.has_value()) << index_contents.error().ToString();
    Result<Block> index = Block::Create(std::move(*index_contents));
    ASSERT_TRUE(index.has_value()) << index.error().ToString();
    Block::Iterator entry(*index, comparator_);
    ASSERT_TRUE(entry.SeekToFirst().has_value());
    ASSERT_TRUE(entry.valid());
    ByteView encoded_handle = entry.value();
    const Result<BlockHandle> handle = ConsumeBlockHandle(encoded_handle);
    ASSERT_TRUE(handle.has_value());
    ASSERT_TRUE(encoded_handle.empty());
    const auto stored_data =
        ByteView(data).subspan(handle->offset, handle->size + BlockTrailerSize);
    Result<BlockContents> decoded = DecodeStoredBlock(Materialize(stored_data));
    ASSERT_TRUE(decoded.has_value()) << decoded.error().ToString();
    ASSERT_LT(handle->size, decoded->data().size());

    BlockCache cache(1 << 20);
    TableOptions options;
    options.block_cache = &cache;
    const auto table = Open(data, options);
    ASSERT_NE(table, nullptr);
    const std::optional<Lookup> lookup = Get(*table, "key", 1);
    ASSERT_TRUE(lookup.has_value());
    EXPECT_EQ(lookup->value, value);
    EXPECT_EQ(cache.total_charge(), decoded->data().size());
}

TEST_F(TableTest, ReadsWithoutFillingTheCacheWhenAsked) {
    BlockCache cache(1 << 20);
    TableOptions options;
    options.block_cache = &cache;
    const auto table = Open(VersionedTable(), options);
    ASSERT_NE(table, nullptr);
    const TableReadOptions no_fill{.fill_cache = false};

    const int before = state_->read_calls;
    ExpectValue(Get(*table, "k", 40, no_fill), "v30");
    ExpectValue(Get(*table, "k", 40, no_fill), "v30");
    EXPECT_EQ(state_->read_calls - before, 2);
    EXPECT_EQ(cache.total_charge(), 0U);

    ExpectValue(Get(*table, "k", 40), "v30");
    ExpectValue(Get(*table, "k", 40, no_fill), "v30");
    EXPECT_EQ(state_->read_calls - before, 3);
}

TEST_F(TableTest, BorrowedMappedDataBlocksNeverEnterTheBlockCache) {
    BlockCache cache(1 << 20);
    TableOptions options;
    options.block_cache = &cache;
    state_ = std::make_shared<ReadableState>();
    state_->data = VersionedTable();
    state_->return_views = true;
    auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), state_->data.size(),
                              comparator_, options);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();

    ExpectValue(Get(**opened, "k", 40), "v30");
    EXPECT_EQ(cache.total_charge(), 0U);
    ExpectValue(Get(**opened, "k", 40), "v30");
    EXPECT_EQ(cache.total_charge(), 0U);

    Table::Iterator iterator(**opened);
    ASSERT_TRUE(iterator.SeekToFirst().has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(cache.total_charge(), 0U);
}

TEST_F(TableTest, KeepsTablesApartInASharedCache) {
    BlockCache cache(1 << 20);
    TableOptions options;
    options.block_cache = &cache;
    const auto first = Open(
        BuildTable({{Key("key", 1), Materialize(AsBytes("first"))}}, {}, comparator_), options);
    const auto second = Open(
        BuildTable({{Key("key", 1), Materialize(AsBytes("second"))}}, {}, comparator_), options);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    ExpectValue(Get(*first, "key", 1), "first");
    ExpectValue(Get(*second, "key", 1), "second");
    ExpectValue(Get(*first, "key", 1), "first");
}

TEST_F(TableTest, ReadsBlocksWhoseChargeTheCacheCannotAccount) {
    BlockCache cache(1 << 20);
    // Pinning the largest charge in every shard makes every further insertion
    // return an uncached handle because its charge cannot be accounted.
    std::vector<BlockCache::Handle> pins;
    for (int candidate = 0; candidate < 256; ++candidate) {
        const std::string key = "pin-" + std::to_string(candidate);
        auto placeholder = Block::Create(BlockOf({}));
        ASSERT_TRUE(placeholder.has_value());
        auto pin =
            cache.Insert(AsBytes(key), std::make_unique<const Block>(std::move(*placeholder)),
                         std::numeric_limits<std::size_t>::max());
        if (pin.has_value()) {
            pins.push_back(std::move(*pin));
        }
    }
    TableOptions options;
    options.block_cache = &cache;
    const auto table = Open(VersionedTable(), options);
    ASSERT_NE(table, nullptr);

    const int before = state_->read_calls;
    ExpectValue(Get(*table, "k", 40), "v30");
    ExpectValue(Get(*table, "k", 40), "v30");
    EXPECT_EQ(state_->read_calls - before, 2);
    EXPECT_EQ(ScanForward(*table).size(), 4U);
}

TEST_F(TableTest, KeepsBlocksAliveWithoutCacheCapacity) {
    BlockCache cache(0);
    TableOptions options;
    options.block_cache = &cache;
    const auto table = Open(VersionedTable(), options);
    ASSERT_NE(table, nullptr);

    EXPECT_EQ(ScanForward(*table).size(), 4U);
    EXPECT_EQ(ScanBackward(*table).size(), 4U);
    ExpectValue(Get(*table, "m", 5), "m5");
}

TEST_F(TableTest, KeepsThePositionedBlockWhenTheCacheEvictsIt) {
    BlockCache cache(1);
    TableOptions options;
    options.block_cache = &cache;
    const auto table = Open(VersionedTable(), options);
    const auto other = Open(VersionedTable(), options);
    ASSERT_NE(table, nullptr);
    ASSERT_NE(other, nullptr);
    Table::Iterator iterator(*table);
    ASSERT_TRUE(iterator.SeekToFirst().has_value());

    for (int round = 0; round < 3; ++round) {
        static_cast<void>(ScanForward(*other));
    }

    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(Materialize(iterator.key()), Key("k", 30));
    EXPECT_EQ(AsStringView(iterator.value()), "v30");
    ASSERT_TRUE(iterator.Next().has_value());
    EXPECT_EQ(Materialize(iterator.key()), Key("k", 20, ValueKind::Deletion));
}

TEST_F(TableTest, RejectsFilesThatAreNotTables) {
    ExpectError(TryOpen(std::vector<std::byte>(FooterSize - 1)), ErrorCode::Corruption);

    std::vector<std::byte> bad_magic = FromHex(ThreeBlockTable);
    bad_magic.back() ^= std::byte{0x01};
    ExpectError(TryOpen(std::move(bad_magic)), ErrorCode::Corruption);

    ExpectError(Table::Open(nullptr, 100, comparator_, {}), ErrorCode::InvalidArgument);
}

TEST_F(TableTest, RejectsDamagedIndexBlocks) {
    std::vector<std::byte> corrupt = FromHex(ThreeBlockTable);
    // The index block starts at offset 167 in this table.
    corrupt[172] ^= std::byte{0x01};
    ExpectError(TryOpen(std::move(corrupt)), ErrorCode::Corruption);

    // The single empty block with its trailer ends at offset 13, before the footer.
    for (const BlockHandle index :
         {BlockHandle{.offset = 14, .size = 0}, BlockHandle{.offset = 5, .size = 100},
          BlockHandle{.offset = 10, .size = 0}}) {
        SCOPED_TRACE(index.offset);
        TableAssembler outside;
        const BlockHandle empty = outside.AddBlock(BlockOf({}));
        ExpectError(TryOpen(outside.Finish(empty, index)), ErrorCode::Corruption);
    }

    TableAssembler compressed;
    const BlockHandle meta = compressed.AddBlock(BlockOf({}));
    ExpectError(TryOpen(compressed.Finish(meta, compressed.AddBlock(BlockOf({}), 1))),
                ErrorCode::Corruption);
}

TEST_F(TableTest, RejectsEveryMalformedIndexEntryAndRestartTopology) {
    const auto assemble = [&](auto make_index) {
        TableAssembler table;
        const BlockHandle first = table.AddBlock(BlockOf({{Key("a", 1), AsBytes("first")}}));
        const BlockHandle second = table.AddBlock(BlockOf({{Key("b", 1), AsBytes("second")}}));
        const BlockHandle index = table.AddBlock(make_index(first, second));
        return table.Finish(table.AddBlock(BlockOf({})), index);
    };
    const auto entries = [](BlockHandle first, BlockHandle second) {
        std::vector<std::byte> encoded;
        const std::vector<std::byte> first_key = Key("m", 1);
        const std::vector<std::byte> second_key = Key("z", 1);
        const std::vector<std::byte> first_handle = HandleOf(first);
        const std::vector<std::byte> second_handle = HandleOf(second);
        AppendEntry(encoded, 0, first_key, first_handle);
        const std::uint32_t second_offset = static_cast<std::uint32_t>(encoded.size());
        AppendEntry(encoded, 0, second_key, second_handle);
        return std::pair(std::move(encoded), second_offset);
    };

    ExpectError(TryOpen(assemble([&](BlockHandle first, BlockHandle second) {
                    auto [encoded, second_offset] = entries(first, second);
                    return RawBlock(std::move(encoded), {1, second_offset});
                })),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble([&](BlockHandle first, BlockHandle second) {
                    auto [encoded, second_offset] = entries(first, second);
                    return RawBlock(std::move(encoded), {0, 0, second_offset});
                })),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble([&](BlockHandle first, BlockHandle second) {
                    auto [encoded, second_offset] = entries(first, second);
                    return RawBlock(std::move(encoded), {0, 1, second_offset});
                })),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble([&](BlockHandle first, BlockHandle second) {
                    std::vector<std::byte> encoded;
                    const std::vector<std::byte> first_key = Key("m", 1);
                    const std::vector<std::byte> second_key = Key("z", 1);
                    const std::vector<std::byte> first_handle = HandleOf(first);
                    const std::vector<std::byte> second_handle = HandleOf(second);
                    AppendEntry(encoded, 0, first_key, first_handle);
                    const std::uint32_t second_offset = static_cast<std::uint32_t>(encoded.size());
                    AppendEntry(encoded, 1, ByteView(second_key).subspan(1), second_handle);
                    return RawBlock(std::move(encoded), {0, second_offset});
                })),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble([&](BlockHandle first, BlockHandle) {
                    std::vector<std::byte> encoded;
                    const std::vector<std::byte> key = Key("m", 1);
                    const std::vector<std::byte> handle = HandleOf(first);
                    AppendEntry(encoded, 0, key, handle);
                    encoded.push_back(std::byte{0x80});
                    return RawBlock(std::move(encoded), {0});
                })),
                ErrorCode::Corruption);
}

TEST_F(TableTest, OpenRejectsMalformedInternalIndexKeys) {
    const auto assemble = [&](ByteView index_key) {
        TableAssembler table;
        const BlockHandle data = table.AddBlock(BlockOf({{Key("a", 1), AsBytes("value")}}));
        const BlockHandle index = table.AddBlock(BlockOf({{index_key, HandleOf(data)}}));
        return table.Finish(table.AddBlock(BlockOf({})), index);
    };

    ExpectError(TryOpen(assemble(AsBytes("short"))), ErrorCode::Corruption);
    std::vector<std::byte> unknown = Key("z", 1);
    unknown[unknown.size() - InternalKeyTrailerSize] = std::byte{2};
    ExpectError(TryOpen(assemble(unknown)), ErrorCode::Corruption);
}

TEST_F(TableTest, RejectsIndexValuesThatAreNotBlockHandles) {
    const std::vector<std::byte> index_key = Key("z", 1);
    const auto assemble = [&](ByteView (*value)(BlockHandle, std::vector<std::byte>&)) {
        TableAssembler table;
        const BlockHandle data = table.AddBlock(BlockOf({{Key("a", 1), AsBytes("x")}}));
        std::vector<std::byte> storage;
        const BlockHandle index = table.AddBlock(BlockOf({{index_key, value(data, storage)}}));
        return table.Finish(table.AddBlock(BlockOf({})), index);
    };

    ExpectError(TryOpen(assemble([](BlockHandle, std::vector<std::byte>& storage) {
                    storage = {std::byte{0x80}};
                    return ByteView(storage);
                })),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble([](BlockHandle data, std::vector<std::byte>& storage) {
                    storage = HandleOf(data);
                    storage.push_back(std::byte{0x00});
                    return ByteView(storage);
                })),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble([](BlockHandle data, std::vector<std::byte>& storage) {
                    storage = HandleOf({.offset = data.offset, .size = 1000});
                    return ByteView(storage);
                })),
                ErrorCode::Corruption);
    EXPECT_TRUE(TryOpen(assemble([](BlockHandle data, std::vector<std::byte>& storage) {
                    storage = HandleOf(data);
                    return ByteView(storage);
                })).has_value());
}

TEST_F(TableTest, RejectsIndexedBlocksThatOverlapOrGoBackwards) {
    const auto assemble = [&](auto choose) {
        TableAssembler table;
        const BlockHandle first = table.AddBlock(BlockOf({{Key("a", 1), AsBytes("x")}}));
        const BlockHandle second = table.AddBlock(BlockOf({{Key("b", 1), AsBytes("y")}}));
        const auto [low, high] = choose(first, second);
        const BlockHandle index =
            table.AddBlock(BlockOf({{Key("m", 1), HandleOf(low)}, {Key("z", 1), HandleOf(high)}}));
        return table.Finish(table.AddBlock(BlockOf({})), index);
    };

    EXPECT_TRUE(TryOpen(assemble([](BlockHandle first, BlockHandle second) {
                    return std::pair(first, second);
                })).has_value());
    ExpectError(TryOpen(assemble([](BlockHandle first, BlockHandle second) {
                    return std::pair(second, first);
                })),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble([](BlockHandle first, BlockHandle) {
                    return std::pair(BlockHandle{.offset = first.offset, .size = 0}, first);
                })),
                ErrorCode::Corruption);
}

TEST_F(TableTest, RejectsDamagedMetaindexAndFilterBlocksWhenFiltering) {
    std::vector<std::byte> corrupt_meta = FromHex(ThreeBlockTable);
    // The metaindex block starts at offset 115 in this table.
    corrupt_meta[120] ^= std::byte{0x01};
    ExpectError(TryOpen(corrupt_meta, WithFilter()), ErrorCode::Corruption);
    EXPECT_TRUE(TryOpen(corrupt_meta).has_value());
    EXPECT_EQ(state_->read_calls.load(), 2);

    const auto assemble = [&](ByteView filter_contents, bool trailing_byte) {
        TableAssembler table;
        const BlockHandle filter = table.AddBlock(filter_contents);
        std::vector<std::byte> handle = HandleOf(filter);
        if (trailing_byte) {
            handle.push_back(std::byte{0x00});
        }
        const BlockHandle meta =
            table.AddBlock(BlockOf({{AsBytes("filter.leveldb.BuiltinBloomFilter2"), handle}}));
        return table.Finish(meta, table.AddBlock(BlockOf({})));
    };
    const std::vector<std::byte> valid_filter = {std::byte{0}, std::byte{0}, std::byte{0},
                                                 std::byte{0}, std::byte{11}};
    const std::vector<std::byte> invalid_filter = {std::byte{0}, std::byte{0}, std::byte{0},
                                                   std::byte{0}, std::byte{10}};

    EXPECT_TRUE(TryOpen(assemble(valid_filter, false), WithFilter()).has_value());
    ExpectError(TryOpen(assemble(valid_filter, true), WithFilter()), ErrorCode::Corruption);
    ExpectError(TryOpen(assemble(invalid_filter, false), WithFilter()), ErrorCode::Corruption);
    EXPECT_TRUE(TryOpen(assemble(invalid_filter, false)).has_value());

    TableAssembler outside;
    const BlockHandle meta = outside.AddBlock(BlockOf(
        {{AsBytes("filter.leveldb.BuiltinBloomFilter2"), HandleOf({.offset = 0, .size = 999})}}));
    ExpectError(TryOpen(outside.Finish(meta, outside.AddBlock(BlockOf({}))), WithFilter()),
                ErrorCode::Corruption);

    TableAssembler malformed;
    const std::vector<std::byte> not_a_handle = {std::byte{0x80}};
    const BlockHandle malformed_meta = malformed.AddBlock(
        BlockOf({{AsBytes("filter.leveldb.BuiltinBloomFilter2"), not_a_handle}}));
    ExpectError(
        TryOpen(malformed.Finish(malformed_meta, malformed.AddBlock(BlockOf({}))), WithFilter()),
        ErrorCode::Corruption);
}

TEST_F(TableTest, RejectsEveryMalformedMetaindexEntryAndRestartTopology) {
    const auto assemble = [&](std::vector<std::byte> meta_contents) {
        TableAssembler table;
        const BlockHandle meta = table.AddBlock(meta_contents);
        return table.Finish(meta, table.AddBlock(BlockOf({})));
    };
    const auto three_entries = [] {
        std::vector<std::byte> encoded;
        AppendEntry(encoded, 0, AsBytes("a"), {});
        const std::uint32_t second = static_cast<std::uint32_t>(encoded.size());
        AppendEntry(encoded, 0, AsBytes("b"), {});
        const std::uint32_t third = static_cast<std::uint32_t>(encoded.size());
        AppendEntry(encoded, 0, AsBytes("c"), {});
        return std::tuple(std::move(encoded), second, third);
    };

    ExpectError(TryOpen(assemble(RawBlock(
                            [] {
                                std::vector<std::byte> encoded;
                                AppendEntry(encoded, 0, AsBytes("a"), {});
                                return encoded;
                            }(),
                            {1})),
                        WithFilter()),
                ErrorCode::Corruption);
    ExpectError(TryOpen(assemble(RawBlock(
                            [] {
                                std::vector<std::byte> encoded;
                                AppendEntry(encoded, 0, AsBytes("a"), {});
                                return encoded;
                            }(),
                            {0, 0})),
                        WithFilter()),
                ErrorCode::Corruption);
    {
        auto [encoded, second, third] = three_entries();
        ExpectError(
            TryOpen(assemble(RawBlock(std::move(encoded), {0, third, second})), WithFilter()),
            ErrorCode::Corruption);
    }
    {
        auto [encoded, second, third] = three_entries();
        ExpectError(
            TryOpen(assemble(RawBlock(std::move(encoded), {0, 1, second, third})), WithFilter()),
            ErrorCode::Corruption);
    }
    {
        std::vector<std::byte> encoded;
        AppendEntry(encoded, 0, AsBytes("a"), {});
        const std::uint32_t second = static_cast<std::uint32_t>(encoded.size());
        AppendEntry(encoded, 1, AsBytes("b"), {});
        ExpectError(TryOpen(assemble(RawBlock(std::move(encoded), {0, second})), WithFilter()),
                    ErrorCode::Corruption);
    }
    ExpectError(TryOpen(assemble(RawBlock(
                            [] {
                                std::vector<std::byte> encoded;
                                AppendEntry(encoded, 0, AsBytes("a"), {});
                                encoded.push_back(std::byte{0x80});
                                return encoded;
                            }(),
                            {0})),
                        WithFilter()),
                ErrorCode::Corruption);
}

TEST_F(TableTest, IgnoresFiltersOfOtherPolicies) {
    TableAssembler assembler;
    const BlockHandle data = assembler.AddBlock(BlockOf({{Key("a", 1), AsBytes("x")}}));
    const BlockHandle index = assembler.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
    const BlockHandle meta =
        assembler.AddBlock(BlockOf({{AsBytes("filter.other"), HandleOf(data)}}));
    const auto table = Open(assembler.Finish(meta, index), WithFilter());
    ASSERT_NE(table, nullptr);

    ExpectValue(Get(*table, "a", 1), "x");
}

TEST_F(TableTest, DistinguishesAbsentFiltersFromSelectedMalformedHandlesAndPayloads) {
    for (const int scenario : {0, 1, 2, 3}) {
        SCOPED_TRACE(scenario);
        TableAssembler assembler;
        const std::vector<std::byte> invalid_filter{std::byte{0}, std::byte{0}, std::byte{0},
                                                    std::byte{0}, std::byte{10}};
        const BlockHandle filter = assembler.AddBlock(invalid_filter);
        std::vector<std::byte> handle = HandleOf(filter);
        if (scenario == 2) {
            handle.push_back(std::byte{0});
        }
        const auto meta_bytes =
            scenario == 0 ? BlockOf({})
                          : BlockOf({{AsBytes(scenario == 1 ? "filter.other"
                                                            : "filter.leveldb.BuiltinBloomFilter2"),
                                      handle}});
        const BlockHandle meta = assembler.AddBlock(meta_bytes);
        const BlockHandle index = assembler.AddBlock(BlockOf({}));
        const auto opened = TryOpen(assembler.Finish(meta, index), WithFilter());
        if (scenario < 2) {
            ASSERT_TRUE(opened.has_value());
        } else {
            ASSERT_FALSE(opened.has_value());
            EXPECT_EQ(opened.error().code(), ErrorCode::Corruption);
            EXPECT_EQ(opened.error().message(), scenario == 2
                                                    ? "table filter handle is malformed"
                                                    : "filter block has an unsupported range size");
        }
        EXPECT_EQ(state_->read_calls.load(), scenario == 3 ? 4 : 3);
    }
}

TEST_F(TableTest, RejectsIndexCorruptionBeforeAnyLaterFilterReadFailure) {
    state_ = std::make_shared<ReadableState>();
    state_->data = FromHex(ThreeBlockTable);
    const auto footer = DecodeFooter(ByteView(state_->data).last<FooterSize>());
    ASSERT_TRUE(footer.has_value());
    state_->data[static_cast<std::size_t>(footer->index.offset)] ^= std::byte{1};
    state_->fail_read_call = 3;

    const auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_),
                                    state_->data.size(), comparator_, WithFilter());

    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::Corruption);
    EXPECT_EQ(state_->read_calls.load(), 2);
}

TEST_F(TableTest, CompletesShortReadsAndReportsTruncatedFiles) {
    const std::vector<std::byte> data = FromHex(ThreeBlockTable);
    state_ = std::make_shared<ReadableState>();
    state_->data = data;
    state_->maximum_chunk = 1;
    auto table =
        Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), data.size(), comparator_, {});
    ASSERT_TRUE(table.has_value());
    ExpectValue(Get(**table, "apple", MaxSequenceNumber), "a");

    ExpectError(TryOpen(data, {}, data.size() + 10), ErrorCode::Corruption);
}

TEST_F(TableTest, ReadsStoredBlocksThroughStableFileViews) {
    state_ = std::make_shared<ReadableState>();
    state_->data = VersionedTable();
    state_->return_views = true;
    state_->fail_read_call = 2;
    auto table = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), state_->data.size(),
                             comparator_, {});
    ASSERT_TRUE(table.has_value()) << table.error().ToString();

    ExpectValue(Get(**table, "k", 30), "v30");
    EXPECT_EQ(state_->read_calls.load(), 1);
}

TEST_F(TableTest, BorrowsMappedIndexMetaFilterAndDataBlocks) {
    TableBuilderOptions builder_options;
    builder_options.compression = BlockCompression::None;
    builder_options.filter_policy = BloomFilterPolicy(10);
    state_ = std::make_shared<ReadableState>();
    state_->data =
        BuildTable({{Key("key", 1), Materialize(AsBytes("value"))}}, builder_options, comparator_);
    state_->return_views = true;
    state_->fail_read_call = 2;

    auto table = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), state_->data.size(),
                             comparator_, WithFilter());
    ASSERT_TRUE(table.has_value()) << table.error().ToString();
    ExpectValue(Get(**table, "key", 1), "value");
    EXPECT_EQ(state_->read_calls.load(), 1);
}

TEST_F(TableTest, ReportsReadFailuresWhileOpening) {
    for (const int failing_read : {1, 2, 3, 4}) {
        SCOPED_TRACE(failing_read);
        state_ = std::make_shared<ReadableState>();
        state_->data = FromHex(ThreeBlockTable);
        state_->fail_read_call = failing_read;
        const auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_),
                                        state_->data.size(), comparator_, WithFilter());
        ASSERT_FALSE(opened.has_value());
        EXPECT_EQ(opened.error().code(), ErrorCode::Io);
        EXPECT_EQ(opened.error().message(), "injected read failure");
        EXPECT_EQ(state_->read_calls.load(), failing_read);
    }

    state_ = std::make_shared<ReadableState>();
    state_->data = FromHex(ThreeBlockTable);
    state_->return_oversized_count = true;
    ExpectError(Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), state_->data.size(),
                            comparator_, {}),
                ErrorCode::Io);
}

TEST_F(TableTest, ReportsDamagedDataBlocks) {
    std::vector<std::byte> corrupt = FromHex(ThreeBlockTable);
    corrupt[3] ^= std::byte{0x01};
    const auto table = Open(corrupt);
    ASSERT_NE(table, nullptr);

    ExpectError(TryGet(*table, "apple", MaxSequenceNumber), ErrorCode::Corruption);
    Table::Iterator iterator(*table);
    ExpectError(iterator.SeekToFirst(), ErrorCode::Corruption);
    EXPECT_FALSE(iterator.valid());
    ExpectValue(Get(*table, "apricot", MaxSequenceNumber), "b");

    TableAssembler empty_data;
    const BlockHandle data = empty_data.AddBlock(BlockOf({}));
    const BlockHandle index = empty_data.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
    const auto empty = Open(empty_data.Finish(empty_data.AddBlock(BlockOf({})), index));
    ASSERT_NE(empty, nullptr);
    ExpectError(TryGet(*empty, "a", 1), ErrorCode::Corruption);
    Table::Iterator empty_iterator(*empty);
    ExpectError(empty_iterator.SeekToLast(), ErrorCode::Corruption);

    for (const bool zero_restarts : {true, false}) {
        SCOPED_TRACE(zero_restarts);
        TableAssembler unreachable;
        std::vector<std::byte> unreachable_entries;
        AppendEntry(unreachable_entries, 0, Key("a", 1), AsBytes("value"));
        const std::uint32_t end = static_cast<std::uint32_t>(unreachable_entries.size());
        const BlockHandle unreachable_data =
            unreachable.AddBlock(zero_restarts ? RawBlock(std::move(unreachable_entries), {})
                                               : RawBlock(std::move(unreachable_entries), {end}));
        const BlockHandle unreachable_index =
            unreachable.AddBlock(BlockOf({{Key("z", 1), HandleOf(unreachable_data)}}));
        const auto no_positions_table =
            Open(unreachable.Finish(unreachable.AddBlock(BlockOf({})), unreachable_index));
        ASSERT_NE(no_positions_table, nullptr);
        ExpectError(TryGet(*no_positions_table, "a", 1), ErrorCode::Corruption);
    }

    TableAssembler unreachable_last;
    std::vector<std::byte> entries;
    AppendEntry(entries, 0, Key("a", 1), AsBytes("value"));
    const std::uint32_t entries_end = static_cast<std::uint32_t>(entries.size());
    const BlockHandle unreachable_data =
        unreachable_last.AddBlock(RawBlock(std::move(entries), {0, entries_end}));
    const BlockHandle unreachable_index =
        unreachable_last.AddBlock(BlockOf({{Key("z", 1), HandleOf(unreachable_data)}}));
    const auto unreachable =
        Open(unreachable_last.Finish(unreachable_last.AddBlock(BlockOf({})), unreachable_index));
    ASSERT_NE(unreachable, nullptr);
    Table::Iterator unreachable_iterator(*unreachable);
    ExpectError(unreachable_iterator.SeekToLast(), ErrorCode::Corruption);
    EXPECT_FALSE(unreachable_iterator.valid());
}

TEST_F(TableTest, InternalKeyIteratorsRejectInvalidSeekTargetsAndRecover) {
    const auto table =
        Open(BuildTable({{Key("a", 1), Materialize(AsBytes("value"))}}, {}, comparator_));
    ASSERT_NE(table, nullptr);
    Table::Iterator iterator(*table);

    ExpectError(iterator.Seek(AsBytes("short")), ErrorCode::Corruption);
    EXPECT_FALSE(iterator.valid());
    std::vector<std::byte> unknown = Key("a", 1);
    unknown[unknown.size() - InternalKeyTrailerSize] = std::byte{2};
    ExpectError(iterator.Seek(unknown), ErrorCode::Corruption);
    EXPECT_FALSE(iterator.valid());

    ASSERT_TRUE(iterator.Seek(Key("a", MaxSequenceNumber)).has_value());
    ASSERT_TRUE(iterator.valid());
    EXPECT_EQ(Materialize(iterator.key()), Key("a", 1));
}

TEST_F(TableTest, InternalKeyReadsRejectInvalidDataKeysAndIterationDefersUnknownKinds) {
    const auto assemble = [&](ByteView data_key) {
        TableAssembler table;
        const BlockHandle data = table.AddBlock(BlockOf({{data_key, AsBytes("value")}}));
        const BlockHandle index = table.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
        return table.Finish(table.AddBlock(BlockOf({})), index);
    };

    const auto short_table = Open(assemble(AsBytes("short")));
    ASSERT_NE(short_table, nullptr);
    ExpectError(TryGet(*short_table, "short", MaxSequenceNumber), ErrorCode::Corruption);
    const std::vector<std::byte> sentinel = Materialize(AsBytes("sentinel"));
    std::vector<std::byte> value = sentinel;
    auto short_key = LookupKey::Create(AsBytes("short"), MaxSequenceNumber);
    ASSERT_TRUE(short_key.has_value());
    ExpectError(short_table->Get(*short_key, value), ErrorCode::Corruption);
    EXPECT_EQ(value, sentinel);
    Table::Iterator short_iterator(*short_table);
    ExpectError(short_iterator.SeekToFirst(), ErrorCode::Corruption);
    EXPECT_FALSE(short_iterator.valid());

    std::vector<std::byte> unknown = Key("a", 1);
    unknown[unknown.size() - InternalKeyTrailerSize] = std::byte{2};
    const auto unknown_table = Open(assemble(unknown));
    ASSERT_NE(unknown_table, nullptr);
    ExpectError(TryGet(*unknown_table, "a", MaxSequenceNumber), ErrorCode::Corruption);
    auto unknown_key = LookupKey::Create(AsBytes("a"), MaxSequenceNumber);
    ASSERT_TRUE(unknown_key.has_value());
    ExpectError(unknown_table->Get(*unknown_key, value), ErrorCode::Corruption);
    EXPECT_EQ(value, sentinel);
    Table::Iterator unknown_iterator(*unknown_table);
    ASSERT_TRUE(unknown_iterator.SeekToLast().has_value());
    ASSERT_TRUE(unknown_iterator.valid());
    EXPECT_EQ(Materialize(unknown_iterator.key()), unknown);
}

TEST_F(TableTest, LazyDataCorruptionPropagatesAndPositioningRecovers) {
    const auto assemble = [&](std::vector<std::byte> data_contents) {
        TableAssembler table;
        const BlockHandle data = table.AddBlock(data_contents);
        const BlockHandle index = table.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
        return table.Finish(table.AddBlock(BlockOf({})), index);
    };

    std::vector<std::byte> forward_entries;
    const std::vector<std::byte> first_key = Key("a", 1);
    AppendEntry(forward_entries, 0, first_key, AsBytes("first"));
    forward_entries.push_back(std::byte{0x80});
    const auto forward_table = Open(assemble(RawBlock(std::move(forward_entries), {0})));
    ASSERT_NE(forward_table, nullptr);

    ExpectError(TryGet(*forward_table, "b", MaxSequenceNumber), ErrorCode::Corruption);
    Table::Iterator forward(*forward_table);
    ASSERT_TRUE(forward.SeekToFirst().has_value());
    ASSERT_TRUE(forward.valid());
    EXPECT_EQ(Materialize(forward.key()), first_key);
    ExpectError(forward.Next(), ErrorCode::Corruption);
    EXPECT_FALSE(forward.valid());
    ASSERT_TRUE(forward.SeekToFirst().has_value());
    EXPECT_EQ(Materialize(forward.key()), first_key);
    ExpectError(forward.SeekToLast(), ErrorCode::Corruption);
    EXPECT_FALSE(forward.valid());

    std::vector<std::byte> backward_entries;
    const std::vector<std::byte> last_key = Key("c", 1);
    AppendEntry(backward_entries, 0, first_key, AsBytes("first"));
    AppendEntry(backward_entries, 100, {}, {});
    const std::uint32_t last_offset = static_cast<std::uint32_t>(backward_entries.size());
    AppendEntry(backward_entries, 0, last_key, AsBytes("last"));
    const auto backward_table =
        Open(assemble(RawBlock(std::move(backward_entries), {0, last_offset})));
    ASSERT_NE(backward_table, nullptr);

    Table::Iterator backward(*backward_table);
    ASSERT_TRUE(backward.SeekToLast().has_value());
    ASSERT_TRUE(backward.valid());
    EXPECT_EQ(Materialize(backward.key()), last_key);
    ExpectError(backward.Prev(), ErrorCode::Corruption);
    EXPECT_FALSE(backward.valid());
    ASSERT_TRUE(backward.SeekToLast().has_value());
    EXPECT_EQ(Materialize(backward.key()), last_key);
}

TEST_F(TableTest, ReportsReadFailuresWhileIterating) {
    const auto table = Open(VersionedTable());
    ASSERT_NE(table, nullptr);
    const int reads = state_->read_calls;

    SCOPED_TRACE("forward");
    Table::Iterator forward(*table);
    ASSERT_TRUE(forward.SeekToFirst().has_value());
    state_->fail_read_call = reads + 2;
    ExpectError(forward.Next(), ErrorCode::Io);
    EXPECT_FALSE(forward.valid());

    SCOPED_TRACE("backward");
    Table::Iterator backward(*table);
    state_->fail_read_call.reset();
    ASSERT_TRUE(backward.SeekToLast().has_value());
    state_->fail_read_call = state_->read_calls + 1;
    ExpectError(backward.Prev(), ErrorCode::Io);
    EXPECT_FALSE(backward.valid());

    SCOPED_TRACE("seeking");
    Table::Iterator seeking(*table);
    state_->fail_read_call = state_->read_calls + 1;
    ExpectError(seeking.Seek(Key("k", 25)), ErrorCode::Io);
    state_->fail_read_call.reset();
    ASSERT_TRUE(seeking.Seek(Key("k", 29)).has_value());
    EXPECT_EQ(Materialize(seeking.key()), Key("k", 20, ValueKind::Deletion));

    SCOPED_TRACE("lookup");
    state_->fail_read_call = state_->read_calls + 1;
    ExpectError(TryGet(*table, "m", 5), ErrorCode::Io);

    SCOPED_TRACE("seeking into the next block");
    const auto shortened = Open(FromHex(ThreeBlockTable));
    ASSERT_NE(shortened, nullptr);
    Table::Iterator next_block(*shortened);
    // "apq" separates the first two blocks, so this seek reads both.
    state_->fail_read_call = state_->read_calls + 2;
    ExpectError(next_block.Seek(Key("apq", MaxSequenceNumber)), ErrorCode::Io);
    EXPECT_FALSE(next_block.valid());
}

TEST_F(TableTest, SupportsConcurrentLookups) {
    std::vector<Entry> entries;
    for (int index = 0; index < 200; ++index) {
        entries.push_back({Key("key" + std::to_string(1000 + index), 1),
                           Materialize(AsBytes("value" + std::to_string(index)))});
    }
    TableBuilderOptions builder_options;
    builder_options.block_size = 128;
    builder_options.filter_policy = BloomFilterPolicy(10);
    BlockCache cache(4096);
    TableOptions options = WithFilter();
    options.block_cache = &cache;
    const auto table = Open(BuildTable(entries, builder_options, comparator_), options);
    ASSERT_NE(table, nullptr);

    std::atomic<int> mismatches = 0;
    std::vector<std::thread> threads;
    for (int thread = 0; thread < 4; ++thread) {
        threads.emplace_back([&, thread] {
            std::vector<std::byte> value;
            for (int round = 0; round < 200; ++round) {
                const int index = (round * 7 + thread * 13) % 200;
                auto key = LookupKey::Create(AsBytes("key" + std::to_string(1000 + index)), 1);
                const auto lookup = table->Get(*key, value);
                if (!lookup.has_value() || *lookup != TableLookupKind::Value ||
                    AsStringView(value) != "value" + std::to_string(index)) {
                    ++mismatches;
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(mismatches, 0);
}

TEST_F(TableTest, MatchesAnOrderedModel) {
    std::mt19937_64 random(20260924);
    const auto below = [&](std::size_t bound) {
        return std::uniform_int_distribution<std::size_t>(0, bound - 1)(random);
    };
    const auto user_key = [&] {
        std::string key;
        for (std::size_t length = below(6); length > 0; --length) {
            key.push_back("abc"[below(3)]);
        }
        return key;
    };
    for (int round = 0; round < 8; ++round) {
        SCOPED_TRACE(round);
        std::vector<Entry> entries;
        for (std::size_t count = below(200); count > 0; --count) {
            entries.push_back(
                {Key(user_key(), below(50), below(3) == 0 ? ValueKind::Deletion : ValueKind::Value),
                 std::vector<std::byte>(below(12), std::byte{'v'})});
        }
        std::ranges::sort(entries, [&](const Entry& left, const Entry& right) {
            return comparator_.Compare(left.key, right.key) < 0;
        });
        const auto duplicates =
            std::ranges::unique(entries, [&](const Entry& left, const Entry& right) {
                return comparator_.Compare(left.key, right.key) == 0;
            });
        entries.erase(duplicates.begin(), duplicates.end());

        TableBuilderOptions builder_options;
        builder_options.block_size = std::array<std::size_t, 3>{1, 64, 4096}[below(3)];
        builder_options.restart_interval = below(2) == 0 ? 1 : 16;
        builder_options.filter_policy = BloomFilterPolicy(10);
        BlockCache cache(1024);
        TableOptions options = WithFilter();
        options.block_cache = below(2) == 0 ? &cache : nullptr;
        const auto table = Open(BuildTable(entries, builder_options, comparator_), options);
        ASSERT_NE(table, nullptr);

        EXPECT_EQ(ScanForward(*table), entries);
        EXPECT_EQ(ScanBackward(*table), entries);

        Table::Iterator iterator(*table);
        for (int seek = 0; seek < 30; ++seek) {
            const std::string user = user_key();
            const SequenceNumber sequence = below(60);
            const std::vector<std::byte> target = Key(user, sequence);
            const auto lower = std::ranges::lower_bound(
                entries, ByteView(target),
                [&](ByteView left, ByteView right) { return comparator_.Compare(left, right) < 0; },
                [](const Entry& entry) { return ByteView(entry.key); });
            const auto first = static_cast<std::size_t>(lower - entries.begin());
            std::size_t index = first;
            ASSERT_TRUE(iterator.Seek(target).has_value());
            for (int step = 0; step < 4; ++step) {
                ASSERT_EQ(iterator.valid(), index < entries.size());
                if (!iterator.valid()) {
                    break;
                }
                EXPECT_EQ(Materialize(iterator.key()), entries[index].key);
                if (below(2) == 0) {
                    ASSERT_TRUE(iterator.Next().has_value());
                    ++index;
                } else if (index > 0) {
                    ASSERT_TRUE(iterator.Prev().has_value());
                    --index;
                }
            }

            // The lookup finds the first entry at or after the target if it has the
            // target's user key.
            const auto lookup = Get(*table, user, sequence);
            const auto parsed = first < entries.size()
                                    ? ParseInternalKey(entries[first].key)
                                    : Result<InternalKeyView>(std::unexpected(Error::NotFound("")));
            if (parsed.has_value() && AsStringView(parsed->user_key) == user) {
                ASSERT_TRUE(lookup.has_value()) << user << "@" << sequence;
                EXPECT_EQ(lookup->kind, parsed->kind);
                if (parsed->kind == ValueKind::Value) {
                    EXPECT_EQ(lookup->value, entries[first].value);
                } else {
                    EXPECT_TRUE(lookup->value.empty());
                }
            } else {
                EXPECT_FALSE(lookup.has_value()) << user << "@" << sequence;
            }
        }
    }
}

TEST_F(TableTest, MultiGetCoalescesDataBlocksAndMatchesSingleKeyGet) {
    // 30 keys across multiple 256-byte data blocks with values and a deletion.
    std::vector<Entry> entries;
    for (int i = 0; i < 30; ++i) {
        const std::string name = "k" + std::to_string(100 + i);
        if (i == 7) {
            entries.push_back({Key(name, 5, ValueKind::Deletion), {}});
        } else {
            entries.push_back(
                {Key(name, 5), Materialize(AsBytes("val-" + std::to_string(i) + "-padding"))});
        }
    }
    const auto run_case = [&](std::optional<FilterLayout> filter_layout) {
        TableBuilderOptions bopts;
        bopts.block_size = 256;
        TableOptions topts;
        if (filter_layout.has_value()) {
            bopts.filter_policy = BloomFilterPolicy(10);
            bopts.filter_layout = *filter_layout;
            topts.filter_policy = BloomFilterPolicy(10);
        }
        const auto table = Open(BuildTable(entries, bopts, comparator_), topts);
        ASSERT_NE(table, nullptr);

        // Empty batch is a no-op.
        table->MultiGet({});

        // Sorted batch hitting block 0 repeatedly (including duplicate & deletion),
        // an absent key inside range (filtered), block 2 repeatedly, and two keys past EOF.
        const std::vector<std::string> query_keys{
            "k100", "k100", "k101", "k102", "k107", "k107_absent",
            "k125", "k126", "k127", "zzz1", "zzz2",
        };
        std::vector<LookupKey> lookup_keys;
        lookup_keys.reserve(query_keys.size());
        std::vector<std::vector<std::byte>> values(query_keys.size());
        std::vector<TableMultiGetItem> items(query_keys.size());
        for (std::size_t i = 0; i < query_keys.size(); ++i) {
            lookup_keys.push_back(LookupKey::CreateTrusted(AsBytes(query_keys[i]), 10));
            items[i].key = &lookup_keys.back();
            items[i].value = &values[i];
        }
        const int before = state_->read_calls.load();
        table->MultiGet(items);
        const int disk_reads = state_->read_calls.load() - before;
        // Multiple keys share the same data block, so reads are strictly fewer than keys hit.
        EXPECT_LT(disk_reads, 6);

        for (std::size_t i = 0; i < query_keys.size(); ++i) {
            std::vector<std::byte> single_value;
            const auto expected = table->Get(lookup_keys[i], single_value);
            ASSERT_TRUE(expected.has_value());
            ASSERT_TRUE(items[i].result.has_value());
            EXPECT_EQ(*items[i].result, *expected) << query_keys[i];
            if (*expected == TableLookupKind::Value) {
                EXPECT_EQ(values[i], single_value) << query_keys[i];
            }
        }

        // Transient data-block read error affects only the failing lookup, not later lookups.
        std::vector<LookupKey> err_keys;
        err_keys.push_back(LookupKey::CreateTrusted(AsBytes("k100"), 10));
        err_keys.push_back(LookupKey::CreateTrusted(AsBytes("k101"), 10));
        std::vector<std::vector<std::byte>> err_values(2);
        std::vector<TableMultiGetItem> err_items{
            {.key = &err_keys[0], .value = &err_values[0]},
            {.key = &err_keys[1], .value = &err_values[1]},
        };
        state_->fail_read_call = state_->read_calls.load() + 1;
        table->MultiGet(err_items);
        state_->fail_read_call.reset();
        ASSERT_FALSE(err_items[0].result.has_value());
        EXPECT_EQ(err_items[0].result.error().code(), ErrorCode::Io);
        ASSERT_TRUE(err_items[1].result.has_value());
        EXPECT_EQ(*err_items[1].result, TableLookupKind::Value);
        EXPECT_EQ(AsStringView(err_values[1]), "val-1-padding");
    };

    run_case(std::nullopt);
    run_case(FilterLayout::FullTable);
    run_case(FilterLayout::BlockBased);

    // Edge cases: empty table, key before first block, Snappy-compressed blocks with
    // fill_cache=false, and corrupt data block error propagation.
    {
        const auto empty_table = Open(BuildTable({}, {}, comparator_));
        ASSERT_NE(empty_table, nullptr);
        const LookupKey k = LookupKey::CreateTrusted(AsBytes("a"), 1);
        std::vector<std::byte> val;
        std::array<TableMultiGetItem, 1> items{{{.key = &k, .value = &val}}};
        empty_table->MultiGet(items);
        ASSERT_TRUE(items[0].result.has_value());
        EXPECT_EQ(*items[0].result, TableLookupKind::Missing);
    }
    {
        TableBuilderOptions snappy_opts;
        snappy_opts.block_size = 256;
        snappy_opts.compression = BlockCompression::Snappy;
        BlockCache cache(1 << 20);
        TableOptions topts;
        topts.block_cache = &cache;
        const auto table = Open(BuildTable(entries, snappy_opts, comparator_), topts);
        ASSERT_NE(table, nullptr);
        const LookupKey before_first = LookupKey::CreateTrusted(AsBytes("000"), 10);
        const LookupKey k1 = LookupKey::CreateTrusted(AsBytes("k100"), 10);
        const LookupKey k2 = LookupKey::CreateTrusted(AsBytes("k101"), 10);
        std::vector<std::byte> v0;
        std::vector<std::byte> v1;
        std::vector<std::byte> v2;
        std::array<TableMultiGetItem, 3> items{{
            {.key = &before_first, .value = &v0},
            {.key = &k1, .value = &v1},
            {.key = &k2, .value = &v2},
        }};
        const int reads_before = state_->read_calls.load();
        table->MultiGet(items, {.fill_cache = false});
        EXPECT_EQ(state_->read_calls.load() - reads_before, 1);
        EXPECT_EQ(cache.total_charge(), 0U);
        EXPECT_EQ(*items[0].result, TableLookupKind::Missing);
        EXPECT_EQ(*items[1].result, TableLookupKind::Value);
        EXPECT_EQ(AsStringView(v1), "val-0-padding");
        EXPECT_EQ(*items[2].result, TableLookupKind::Value);
        EXPECT_EQ(AsStringView(v2), "val-1-padding");
    }
    {
        // Corrupt data block returns Corruption from Table::MultiGet without caching the error.
        TableAssembler broken;
        const BlockHandle bad_data = broken.AddBlock(BlockOf({}));  // empty data block -> Corrupt
        const BlockHandle index = broken.AddBlock(BlockOf({{Key("z", 1), HandleOf(bad_data)}}));
        const auto table = Open(broken.Finish(broken.AddBlock(BlockOf({})), index));
        ASSERT_NE(table, nullptr);
        const LookupKey k = LookupKey::CreateTrusted(AsBytes("a"), 1);
        std::vector<std::byte> v;
        std::array<TableMultiGetItem, 1> items{{{.key = &k, .value = &v}}};
        table->MultiGet(items);
        ASSERT_FALSE(items[0].result.has_value());
        EXPECT_EQ(items[0].result.error().code(), ErrorCode::Corruption);
    }
}

TEST_F(TableTest, CachesIndexAndFilterBlocksInBlockCacheAndReloadsAfterEviction) {
    std::vector<Entry> entries;
    for (int i = 0; i < 40; ++i) {
        entries.push_back({Key("k" + std::to_string(100 + i), 1),
                           Materialize(AsBytes("payload-" + std::to_string(i)))});
    }

    const auto verify_cached = [&](BlockCachePolicy policy, std::optional<FilterLayout> layout) {
        SCOPED_TRACE(static_cast<int>(policy));
        TableBuilderOptions bopts;
        bopts.block_size = 256;
        bopts.compression = BlockCompression::None;
        TableOptions topts;
        topts.cache_index_and_filter_blocks = true;
        if (layout.has_value()) {
            bopts.filter_policy = BloomFilterPolicy(10);
            bopts.filter_layout = *layout;
            topts.filter_policy = BloomFilterPolicy(10);
        }
        const std::vector<std::byte> bytes = BuildTable(entries, bopts, comparator_);

        // 1. Large BlockCache: Open warms index & filter in BlockCache; reads hit cache.
        BlockCache large_cache(1 << 20, policy);
        topts.block_cache = &large_cache;
        const auto table = Open(bytes, topts);
        ASSERT_NE(table, nullptr);
        EXPECT_GT(large_cache.total_charge(), 0U);

        // Cached Get, MultiGet, and Table::Iterator (SeekToFirst/SeekToLast/Seek/Next/Prev).
        const auto got = Get(*table, "k105", 5);
        ASSERT_TRUE(got.has_value());
        EXPECT_EQ(AsStringView(got->value), "payload-5");
        EXPECT_FALSE(Get(*table, "absent-key", 5).has_value());

        std::vector<LookupKey> mkeys;
        mkeys.push_back(LookupKey::CreateTrusted(AsBytes("absent-a"), 5));
        mkeys.push_back(LookupKey::CreateTrusted(AsBytes("k105"), 5));
        mkeys.push_back(LookupKey::CreateTrusted(AsBytes("k106"), 5));
        mkeys.push_back(LookupKey::CreateTrusted(AsBytes("zzz"), 5));
        std::vector<std::vector<std::byte>> mvals(mkeys.size());
        std::vector<TableMultiGetItem> mitems(mkeys.size());
        for (std::size_t i = 0; i < mkeys.size(); ++i) {
            mitems[i].key = &mkeys[i];
            mitems[i].value = &mvals[i];
        }
        table->MultiGet(mitems);
        EXPECT_EQ(*mitems[0].result, TableLookupKind::Missing);
        EXPECT_EQ(*mitems[1].result, TableLookupKind::Value);
        EXPECT_EQ(AsStringView(mvals[1]), "payload-5");
        EXPECT_EQ(*mitems[2].result, TableLookupKind::Value);
        EXPECT_EQ(AsStringView(mvals[2]), "payload-6");
        EXPECT_EQ(*mitems[3].result, TableLookupKind::Missing);

        Table::Iterator iter(*table);
        ASSERT_TRUE(iter.SeekToFirst().has_value());
        ASSERT_TRUE(iter.valid());
        EXPECT_EQ(AsStringView(iter.value()), "payload-0");
        ASSERT_TRUE(iter.Next().has_value());
        ASSERT_TRUE(iter.valid());
        EXPECT_EQ(AsStringView(iter.value()), "payload-1");
        ASSERT_TRUE(iter.SeekToLast().has_value());
        ASSERT_TRUE(iter.valid());
        EXPECT_EQ(AsStringView(iter.value()), "payload-39");
        ASSERT_TRUE(iter.Prev().has_value());
        ASSERT_TRUE(iter.valid());
        EXPECT_EQ(AsStringView(iter.value()), "payload-38");
        ASSERT_TRUE(iter.Seek(Key("k120", 5)).has_value());
        ASSERT_TRUE(iter.valid());
        EXPECT_EQ(AsStringView(iter.value()), "payload-20");

        // 2. Zero-capacity BlockCache forces reload on every read (fill_cache=true and false)
        //    and lets us test I/O error propagation on index & filter reload.
        BlockCache zero_cache(0, policy);
        topts.block_cache = &zero_cache;
        const auto evicted_table = Open(bytes, topts);
        ASSERT_NE(evicted_table, nullptr);
        EXPECT_EQ(zero_cache.total_charge(), 0U);

        // Reload with fill_cache=false (bypass cache insertion) and fill_cache=true.
        for (bool fill : {false, true}) {
            const auto found = Get(*evicted_table, "k110", 5, {.fill_cache = fill});
            ASSERT_TRUE(found.has_value());
            EXPECT_EQ(AsStringView(found->value), "payload-10");
            EXPECT_FALSE(Get(*evicted_table, "absent-b", 5, {.fill_cache = fill}).has_value());
        }

        // Reload I/O failure on Get, MultiGet, and Table::Iterator (SeekToFirst/Last/Seek).
        state_->fail_read_call = state_->read_calls.load() + 1;
        ExpectError(TryGet(*evicted_table, "k110", 5), ErrorCode::Io);
        state_->fail_read_call.reset();

        if (layout == FilterLayout::BlockBased) {
            // 1st read loads index, 2nd read loads legacy filter -> fail 2nd read!
            state_->fail_read_call = state_->read_calls.load() + 2;
            ExpectError(TryGet(*evicted_table, "k110", 5), ErrorCode::Io);
            state_->fail_read_call.reset();
        }

        // Fail first reload inside MultiGet (full filter / index / legacy filter).
        {
            const LookupKey fk = LookupKey::CreateTrusted(AsBytes("k110"), 5);
            std::vector<std::byte> fv;
            std::array<TableMultiGetItem, 1> fi{{{.key = &fk, .value = &fv}}};
            state_->fail_read_call = state_->read_calls.load() + 1;
            evicted_table->MultiGet(fi);
            state_->fail_read_call.reset();
            ASSERT_FALSE(fi[0].result.has_value());
            EXPECT_EQ(fi[0].result.error().code(), ErrorCode::Io);

            if (layout == FilterLayout::BlockBased) {
                state_->fail_read_call = state_->read_calls.load() + 2;
                evicted_table->MultiGet(fi);
                state_->fail_read_call.reset();
                ASSERT_FALSE(fi[0].result.has_value());
                EXPECT_EQ(fi[0].result.error().code(), ErrorCode::Io);
            }
        }

        // Fail EnsureIndex() on fresh Table::Iterator for SeekToFirst, SeekToLast, and Seek.
        {
            Table::Iterator it1(*evicted_table);
            state_->fail_read_call = state_->read_calls.load() + 1;
            ExpectError(it1.SeekToFirst(), ErrorCode::Io);
            state_->fail_read_call.reset();

            Table::Iterator it2(*evicted_table);
            state_->fail_read_call = state_->read_calls.load() + 1;
            ExpectError(it2.SeekToLast(), ErrorCode::Io);
            state_->fail_read_call.reset();

            Table::Iterator it3(*evicted_table);
            state_->fail_read_call = state_->read_calls.load() + 1;
            ExpectError(it3.Seek(Key("k110", 5)), ErrorCode::Io);
            state_->fail_read_call.reset();
        }

        // 3. Uncompressed zero-copy mmap-borrowed table keeps index & filter inline (0 charge).
        BlockCache mmap_cache(1 << 20, policy);
        topts.block_cache = &mmap_cache;
        state_ = std::make_shared<ReadableState>();
        state_->data = bytes;
        state_->return_views = true;
        auto mmap_table =
            Table::Open(std::make_unique<MemoryRandomAccessFile>(state_), bytes.size(),
                        comparator_, topts);
        ASSERT_TRUE(mmap_table.has_value()) << mmap_table.error().ToString();
        EXPECT_EQ(mmap_cache.total_charge(), 0U);
        const auto mmap_got = Get(**mmap_table, "k115", 5);
        ASSERT_TRUE(mmap_got.has_value());
        EXPECT_EQ(AsStringView(mmap_got->value), "payload-15");

        // 4. cache_index_and_filter_blocks=true with block_cache=nullptr falls back inline.
        topts.block_cache = nullptr;
        const auto uncached_table = Open(bytes, topts);
        ASSERT_NE(uncached_table, nullptr);
        const auto uncached_got = Get(*uncached_table, "k115", 5);
        ASSERT_TRUE(uncached_got.has_value());
        EXPECT_EQ(AsStringView(uncached_got->value), "payload-15");
    };

    for (BlockCachePolicy policy : {BlockCachePolicy::Lru, BlockCachePolicy::Clock}) {
        verify_cached(policy, std::nullopt);
        verify_cached(policy, FilterLayout::FullTable);
        verify_cached(policy, FilterLayout::BlockBased);

        // Genuine non-zero BlockCache eviction pressure: small cache admits index+filter,
        // data block reads evict them, then reload with fill_cache=false leaves charge unchanged
        // and reload with fill_cache=true re-admits cleanly.
        {
            TableBuilderOptions bopts;
            bopts.block_size = 256;
            bopts.compression = BlockCompression::None;
            bopts.filter_policy = BloomFilterPolicy(10);
            bopts.filter_layout = FilterLayout::FullTable;
            const std::vector<std::byte> bytes = BuildTable(entries, bopts, comparator_);
            BlockCache tight_cache(16 * 512, policy);
            TableOptions topts;
            topts.filter_policy = BloomFilterPolicy(10);
            topts.block_cache = &tight_cache;
            topts.cache_index_and_filter_blocks = true;
            const auto table = Open(bytes, topts);
            ASSERT_NE(table, nullptr);
            EXPECT_GT(tight_cache.total_charge(), 0U);
            // Read all keys to churn the tight cache and evict earlier entries.
            for (int i = 0; i < 40; ++i) {
                const auto got = Get(*table, "k" + std::to_string(100 + i), 5);
                ASSERT_TRUE(got.has_value());
                EXPECT_EQ(AsStringView(got->value), "payload-" + std::to_string(i));
            }
            EXPECT_LE(tight_cache.total_charge(), 16U * 512U);
            // Evict by inserting larger dummy blocks into every shard, then verify reload.
            const std::uint64_t churn_id = tight_cache.NewId();
            for (std::uint64_t slot = 0; slot < 64; ++slot) {
                std::array<std::byte, 16> raw_key{};
                EncodeFixed64(std::span(raw_key).first<8>(), churn_id);
                EncodeFixed64(std::span(raw_key).last<8>(), slot);
                auto dummy = Block::CreateRaw(
                    BlockContents::Owned(std::vector<std::byte>(512, std::byte{0x11})));
                auto owned = std::make_unique<const Block>(std::move(dummy));
                static_cast<void>(tight_cache.InsertFixed(BlockCache::FixedKey(raw_key),
                                                          std::move(owned), 512));
            }
            const std::size_t charge_before = tight_cache.total_charge();
            const auto reloaded_no_fill = Get(*table, "k105", 5, {.fill_cache = false});
            ASSERT_TRUE(reloaded_no_fill.has_value());
            EXPECT_EQ(AsStringView(reloaded_no_fill->value), "payload-5");
            EXPECT_EQ(tight_cache.total_charge(), charge_before);
            const auto reloaded_fill = Get(*table, "k105", 5, {.fill_cache = true});
            ASSERT_TRUE(reloaded_fill.has_value());
            EXPECT_EQ(AsStringView(reloaded_fill->value), "payload-5");
        }
    }

    // Structural validation on cold reload after eviction rejects post-Open filter mutations
    // even when CRC32C trailers are valid (defense against external mutation / CRC collision).
    {
        const FullFilterMetadata fm1{.regions = 2, .probes = 7, .probe = nullptr};
        const FullFilterMetadata fm2{.regions = 3, .probes = 7, .probe = nullptr};
        const FullFilterMetadata fm3{.regions = 2, .probes = 6, .probe = nullptr};
        EXPECT_TRUE(fm1.SameLayout(fm1));
        EXPECT_FALSE(fm1.SameLayout(fm2));
        EXPECT_FALSE(fm1.SameLayout(fm3));
        const FilterBlockMetadata lm1{
            .policy = BloomFilterPolicy(10), .array_offset = 16, .filter_count = 2};
        const FilterBlockMetadata lm2{
            .policy = BloomFilterPolicy(10), .array_offset = 20, .filter_count = 2};
        const FilterBlockMetadata lm3{
            .policy = BloomFilterPolicy(10), .array_offset = 16, .filter_count = 3};
        EXPECT_TRUE(lm1.SameLayout(lm1));
        EXPECT_FALSE(lm1.SameLayout(lm2));
        EXPECT_FALSE(lm1.SameLayout(lm3));

        const auto rewrite_block_crc = [&](BlockHandle handle) {
            const ByteView payload =
                ByteView(state_->data).subspan(static_cast<std::size_t>(handle.offset),
                                               static_cast<std::size_t>(handle.size));
            const auto trailer = EncodeBlockTrailer(payload, BlockCompression::None);
            std::copy(trailer.begin(), trailer.end(),
                      state_->data.begin() +
                          static_cast<std::ptrdiff_t>(handle.offset + handle.size));
        };

        // Full filter reload: invalid header vs mutated probes.
        {
            TableAssembler raw;
            const BlockHandle data = raw.AddBlock(BlockOf({{Key("a", 1), AsBytes("v")}}));
            FullFilterBuilder fb(BloomFilterPolicy(10));
            ASSERT_TRUE(fb.AddKey(AsBytes("a")).has_value());
            const BlockHandle filter = raw.AddBlock(fb.Finish());
            const BlockHandle meta =
                raw.AddBlock(BlockOf({{AsBytes(FullFilterMetaKey), HandleOf(filter)}}));
            const BlockHandle index = raw.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
            BlockCache zero(0);
            TableOptions topts = WithFilter();
            topts.block_cache = &zero;
            topts.cache_index_and_filter_blocks = true;
            const auto table = Open(raw.Finish(meta, index), topts);
            ASSERT_NE(table, nullptr);
            // Mutate probes byte (valid full filter header, mismatched metadata).
            state_->data[static_cast<std::size_t>(filter.offset) + 4] = std::byte{1};
            rewrite_block_crc(filter);
            ExpectError(TryGet(*table, "a", 5), ErrorCode::Corruption);
            // Mutate magic byte (fails FullFilterReader::Create).
            state_->data[static_cast<std::size_t>(filter.offset)] ^= std::byte{0xff};
            rewrite_block_crc(filter);
            ExpectError(TryGet(*table, "a", 5), ErrorCode::Corruption);
        }

        // Legacy filter reload: mismatched layout vs invalid header.
        {
            TableAssembler raw;
            const BlockHandle data = raw.AddBlock(BlockOf({{Key("a", 1), AsBytes("v")}}));
            FilterBlockBuilder fb(BloomFilterPolicy(10));
            ASSERT_TRUE(fb.StartBlock(0).has_value());
            ASSERT_TRUE(fb.AddKey(AsBytes("a")).has_value());
            ASSERT_TRUE(fb.StartBlock(2048).has_value());
            ASSERT_TRUE(fb.AddKey(AsBytes("b")).has_value());
            const BlockHandle filter = raw.AddBlock(fb.Finish());
            const BlockHandle meta = raw.AddBlock(
                BlockOf({{AsBytes("filter.leveldb.BuiltinBloomFilter2"), HandleOf(filter)}}));
            const BlockHandle index = raw.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
            BlockCache zero(0);
            TableOptions topts = WithFilter();
            topts.block_cache = &zero;
            topts.cache_index_and_filter_blocks = true;
            const auto table = Open(raw.Finish(meta, index), topts);
            ASSERT_NE(table, nullptr);
            // Rewrite into a valid 1-filter block (changed array_offset & filter_count)
            // so FilterBlockReader::Create succeeds and SameLayout rejects the mutation.
            const auto offsets_end = static_cast<std::uint32_t>(filter.size - 5);
            const std::uint32_t new_array_offset = offsets_end - 4;
            EncodeFixed32(
                MutableByteView(state_->data)
                    .subspan(static_cast<std::size_t>(filter.offset) + new_array_offset)
                    .first<4>(),
                0U);
            EncodeFixed32(MutableByteView(state_->data)
                              .subspan(static_cast<std::size_t>(filter.offset) + offsets_end)
                              .first<4>(),
                          new_array_offset);
            rewrite_block_crc(filter);
            ExpectError(TryGet(*table, "a", 5), ErrorCode::Corruption);
            // Corrupt range shift byte (fails FilterBlockReader::Create).
            state_->data[static_cast<std::size_t>(filter.offset + filter.size - 1)] = std::byte{9};
            rewrite_block_crc(filter);
            ExpectError(TryGet(*table, "a", 5), ErrorCode::Corruption);
        }
    }
}

TEST_F(TableTest, PrefixFilterSupportsInlineMappedCachedFallbackAndCorruptionChecks) {
    class EmptyNameExtractor final : public PrefixExtractor {
    public:
        [[nodiscard]] std::string_view Name() const noexcept override { return ""; }
        [[nodiscard]] bool InDomain(const ByteView&) const noexcept override { return true; }
        [[nodiscard]] ByteView Transform(const ByteView& key) const noexcept override {
            return key;
        }
    };

    const auto fixed4 = NewFixedPrefixExtractor(4);
    const auto fixed6 = NewFixedPrefixExtractor(6);

    TableBuilderOptions bopts;
    bopts.filter_policy = BloomFilterPolicy(10);
    bopts.filter_layout = FilterLayout::FullTable;
    bopts.prefix_extractor = fixed4.get();
    const std::vector<std::byte> bytes =
        BuildTable({{.key = Key("p001_a", 1), .value = Materialize(AsBytes("v1"))},
                    {.key = Key("p002_b", 1), .value = Materialize(AsBytes("v2"))}},
                   bopts, comparator_);

    // 1. Empty extractor name is rejected by Table::Open.
    {
        const EmptyNameExtractor empty_name;
        TableOptions topts = WithFilter();
        topts.prefix_extractor = &empty_name;
        const auto opened = TryOpen(bytes, topts);
        ASSERT_FALSE(opened.has_value());
        EXPECT_EQ(opened.error().code(), ErrorCode::InvalidArgument);
    }

    // 2. Inline prefix filter (both heap-read and zero-copy mmap borrowed).
    for (const bool mmap_view : {false, true}) {
        TableOptions topts = WithFilter();
        topts.prefix_extractor = fixed4.get();
        BlockCache cache(1 << 20);
        topts.block_cache = &cache;
        topts.cache_index_and_filter_blocks = mmap_view;  // borrowed stays inline
        state_ = std::make_shared<ReadableState>();
        state_->data = bytes;
        state_->return_views = mmap_view;
        auto opened = Table::Open(std::make_unique<MemoryRandomAccessFile>(state_),
                                  state_->data.size(), comparator_, topts);
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        const auto table = std::move(*opened);
        EXPECT_TRUE(table->has_prefix_filter());
        const int reads_before = state_->read_calls.load();
        const auto hit1 = table->PrefixMayMatch(AsBytes("p001"));
        ASSERT_TRUE(hit1.has_value());
        EXPECT_TRUE(*hit1);
        const auto hit2 = table->PrefixMayMatch(AsBytes("p002"));
        ASSERT_TRUE(hit2.has_value());
        EXPECT_TRUE(*hit2);
        const auto miss = table->PrefixMayMatch(AsBytes("p999"));
        ASSERT_TRUE(miss.has_value());
        EXPECT_FALSE(*miss);
        EXPECT_EQ(state_->read_calls.load(), reads_before);
    }

    // 3. Cached prefix filter: cache hit, eviction reload (fill_cache=true and false),
    //    I/O error on reload, and post-Open mutation detection on reload.
    {
        BlockCache cache(1 << 20);
        TableOptions topts = WithFilter();
        topts.block_cache = &cache;
        topts.cache_index_and_filter_blocks = true;
        topts.prefix_extractor = fixed4.get();
        const auto table = Open(bytes, topts);
        ASSERT_NE(table, nullptr);
        EXPECT_TRUE(table->has_prefix_filter());
        const int reads_after_open = state_->read_calls.load();
        const auto cached_hit = table->PrefixMayMatch(AsBytes("p001"));
        ASSERT_TRUE(cached_hit.has_value());
        EXPECT_TRUE(*cached_hit);
        const auto cached_miss = table->PrefixMayMatch(AsBytes("p999"));
        ASSERT_TRUE(cached_miss.has_value());
        EXPECT_FALSE(*cached_miss);
        EXPECT_EQ(state_->read_calls.load(), reads_after_open);
    }
    // Bounded cache eviction + fill_cache=true re-caches the reloaded prefix filter.
    {
        // 16 shards -> 256 B per shard; inserting 8 KiB dummy entries evicts the cached prefix.
        BlockCache small_cache(4096);
        TableOptions topts = WithFilter();
        topts.block_cache = &small_cache;
        topts.cache_index_and_filter_blocks = true;
        topts.prefix_extractor = fixed4.get();
        const auto table = Open(bytes, topts);
        ASSERT_NE(table, nullptr);
        for (int i = 0; i < 64; ++i) {
            const std::string key = "evict-" + std::to_string(i);
            std::vector<std::byte> pad(128, std::byte{0x1});
            auto blk = std::make_unique<const Block>(Block::CreateRaw(BlockContents::Owned(std::move(pad))));
            static_cast<void>(small_cache.Insert(AsBytes(key), std::move(blk), 256));
        }
        const int reads_before_reload = state_->read_calls.load();
        const auto reloaded = table->PrefixMayMatch(AsBytes("p001"), {.fill_cache = true});
        ASSERT_TRUE(reloaded.has_value());
        EXPECT_TRUE(*reloaded);
        const int reads_after_reload = state_->read_calls.load();
        EXPECT_GT(reads_after_reload, reads_before_reload);
        const auto hit_again = table->PrefixMayMatch(AsBytes("p002"), {.fill_cache = true});
        ASSERT_TRUE(hit_again.has_value());
        EXPECT_TRUE(*hit_again);
        EXPECT_EQ(state_->read_calls.load(), reads_after_reload);
    }
    {
        BlockCache zero(0);
        TableOptions topts = WithFilter();
        topts.block_cache = &zero;
        topts.cache_index_and_filter_blocks = true;
        topts.prefix_extractor = fixed4.get();
        const auto table = Open(bytes, topts);
        ASSERT_NE(table, nullptr);
        EXPECT_TRUE(table->has_prefix_filter());
        const int reads_after_open = state_->read_calls.load();
        // Evicted from zero-capacity cache: reloads from file without caching.
        const auto reloaded = table->PrefixMayMatch(AsBytes("p002"), {.fill_cache = false});
        ASSERT_TRUE(reloaded.has_value());
        EXPECT_TRUE(*reloaded);
        EXPECT_GT(state_->read_calls.load(), reads_after_open);

        // I/O failure during cold prefix filter reload propagates cleanly.
        state_->fail_read_call = state_->read_calls.load() + 1;
        const auto failed = table->PrefixMayMatch(AsBytes("p001"));
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::Io);
        state_->fail_read_call.reset();
    }
    // Post-Open prefix-filter mutation with recomputed CRC is rejected on eviction reload.
    {
        TableAssembler raw;
        const BlockHandle data = raw.AddBlock(BlockOf({{Key("p001_a", 1), AsBytes("v")}}));
        FullFilterBuilder pfb(BloomFilterPolicy(10));
        ASSERT_TRUE(pfb.AddKey(AsBytes("p001")).has_value());
        const BlockHandle prefix_handle = raw.AddBlock(pfb.Finish());
        const BlockHandle meta = raw.AddBlock(
            BlockOf({{AsBytes(PrefixFilterMetaKey(fixed4->Name())), HandleOf(prefix_handle)}}));
        const BlockHandle index = raw.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
        BlockCache zero(0);
        TableOptions topts = WithFilter();
        topts.block_cache = &zero;
        topts.cache_index_and_filter_blocks = true;
        topts.prefix_extractor = fixed4.get();
        const auto table = Open(raw.Finish(meta, index), topts);
        ASSERT_NE(table, nullptr);
        const auto rewrite_crc = [&] {
            const ByteView payload =
                ByteView(state_->data).subspan(static_cast<std::size_t>(prefix_handle.offset),
                                               static_cast<std::size_t>(prefix_handle.size));
            const auto trailer = EncodeBlockTrailer(payload, BlockCompression::None);
            std::copy(trailer.begin(), trailer.end(),
                      state_->data.begin() +
                          static_cast<std::ptrdiff_t>(prefix_handle.offset + prefix_handle.size));
        };
        // Mutate probes byte (valid full-filter header, mismatched SameLayout).
        state_->data[static_cast<std::size_t>(prefix_handle.offset) + 4] = std::byte{1};
        rewrite_crc();
        ExpectError(table->PrefixMayMatch(AsBytes("p001")), ErrorCode::Corruption);
        // Mutate magic byte (fails FullFilterReader::Create).
        state_->data[static_cast<std::size_t>(prefix_handle.offset)] ^= std::byte{0xff};
        rewrite_crc();
        ExpectError(table->PrefixMayMatch(AsBytes("p001")), ErrorCode::Corruption);
    }

    // 4. Missing prefix filter (no extractor, mismatched extractor name, or no filter_policy)
    //    conservatively returns true with has_prefix_filter() == false.
    {
        TableOptions no_extractor = WithFilter();
        const auto t1 = Open(bytes, no_extractor);
        ASSERT_NE(t1, nullptr);
        EXPECT_FALSE(t1->has_prefix_filter());
        const auto r1 = t1->PrefixMayMatch(AsBytes("p999"));
        ASSERT_TRUE(r1.has_value());
        EXPECT_TRUE(*r1);

        TableOptions mismatched = WithFilter();
        mismatched.prefix_extractor = fixed6.get();
        const auto t2 = Open(bytes, mismatched);
        ASSERT_NE(t2, nullptr);
        EXPECT_FALSE(t2->has_prefix_filter());
        const auto r2 = t2->PrefixMayMatch(AsBytes("p99999"));
        ASSERT_TRUE(r2.has_value());
        EXPECT_TRUE(*r2);

        TableOptions no_policy;
        no_policy.prefix_extractor = fixed4.get();
        const auto t3 = Open(bytes, no_policy);
        ASSERT_NE(t3, nullptr);
        EXPECT_FALSE(t3->has_prefix_filter());
        const auto r3 = t3->PrefixMayMatch(AsBytes("p999"));
        ASSERT_TRUE(r3.has_value());
        EXPECT_TRUE(*r3);
    }

    // 4b. Table with 0 in-domain keys emits an empty all-zero PrefixBloom1 (rejects every
    //     prefix while whole-key Get still finds out-of-domain keys), and BlockBased +
    //     PrefixBloom1 coexist across inline and cached metadata slots (offsets 1 and 2).
    {
        TableBuilderOptions ood_bopts;
        ood_bopts.filter_policy = BloomFilterPolicy(10);
        ood_bopts.filter_layout = FilterLayout::FullTable;
        ood_bopts.prefix_extractor = fixed4.get();
        const std::vector<std::byte> ood_bytes =
            BuildTable({{.key = Key("ab", 1), .value = Materialize(AsBytes("short"))}}, ood_bopts,
                       comparator_);
        TableOptions topts = WithFilter();
        topts.prefix_extractor = fixed4.get();
        const auto table = Open(ood_bytes, topts);
        ASSERT_NE(table, nullptr);
        EXPECT_TRUE(table->has_prefix_filter());
        const auto pruned = table->PrefixMayMatch(AsBytes("p001"));
        ASSERT_TRUE(pruned.has_value());
        EXPECT_FALSE(*pruned);
        const auto found = TryGet(*table, "ab", 5);
        ASSERT_TRUE(found.has_value() && found->has_value());
        EXPECT_EQ(AsStringView((*found)->value), "short");
    }
    for (const bool cache_meta : {false, true}) {
        TableBuilderOptions bb_bopts;
        bb_bopts.filter_policy = BloomFilterPolicy(10);
        bb_bopts.filter_layout = FilterLayout::BlockBased;
        bb_bopts.prefix_extractor = fixed4.get();
        const std::vector<std::byte> bb_bytes =
            BuildTable({{.key = Key("p001_a", 1), .value = Materialize(AsBytes("v1"))},
                        {.key = Key("p002_b", 1), .value = Materialize(AsBytes("v2"))}},
                       bb_bopts, comparator_);
        BlockCache cache(1 << 20);
        TableOptions topts = WithFilter();
        topts.block_cache = &cache;
        topts.cache_index_and_filter_blocks = cache_meta;
        topts.prefix_extractor = fixed4.get();
        const auto table = Open(bb_bytes, topts);
        ASSERT_NE(table, nullptr);
        EXPECT_TRUE(table->has_prefix_filter());
        const auto hit = TryGet(*table, "p001_a", 5);
        ASSERT_TRUE(hit.has_value() && hit->has_value());
        EXPECT_EQ(AsStringView((*hit)->value), "v1");
        const auto pmatch = table->PrefixMayMatch(AsBytes("p002"));
        ASSERT_TRUE(pmatch.has_value());
        EXPECT_TRUE(*pmatch);
        const auto pmiss = table->PrefixMayMatch(AsBytes("p999"));
        ASSERT_TRUE(pmiss.has_value());
        EXPECT_FALSE(*pmiss);
    }

    // 5. Corrupt prefix filter metadata on Open (malformed handle, bad block size, corrupt header).
    {
        TableAssembler raw;
        const BlockHandle data = raw.AddBlock(BlockOf({{Key("p001_a", 1), AsBytes("v")}}));
        const BlockHandle meta = raw.AddBlock(
            BlockOf({{AsBytes(PrefixFilterMetaKey(fixed4->Name())), AsBytes("\xff")}}));
        const BlockHandle index = raw.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
        TableOptions topts = WithFilter();
        topts.prefix_extractor = fixed4.get();
        ExpectError(TryOpen(raw.Finish(meta, index), topts), ErrorCode::Corruption);
    }
    {
        TableAssembler raw;
        const BlockHandle data = raw.AddBlock(BlockOf({{Key("p001_a", 1), AsBytes("v")}}));
        const BlockHandle bad_filter = raw.AddBlock(AsBytes("too-short"));
        const BlockHandle meta = raw.AddBlock(
            BlockOf({{AsBytes(PrefixFilterMetaKey(fixed4->Name())), HandleOf(bad_filter)}}));
        const BlockHandle index = raw.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
        TableOptions topts = WithFilter();
        topts.prefix_extractor = fixed4.get();
        ExpectError(TryOpen(raw.Finish(meta, index), topts), ErrorCode::Corruption);
    }
    {
        TableAssembler raw;
        const BlockHandle data = raw.AddBlock(BlockOf({{Key("p001_a", 1), AsBytes("v")}}));
        const std::vector<std::byte> bogus(80, std::byte{0xaa});
        const BlockHandle bad_filter = raw.AddBlock(bogus);
        const BlockHandle meta = raw.AddBlock(
            BlockOf({{AsBytes(PrefixFilterMetaKey(fixed4->Name())), HandleOf(bad_filter)}}));
        const BlockHandle index = raw.AddBlock(BlockOf({{Key("z", 1), HandleOf(data)}}));
        TableOptions topts = WithFilter();
        topts.prefix_extractor = fixed4.get();
        ExpectError(TryOpen(raw.Finish(meta, index), topts), ErrorCode::Corruption);
    }
}

TEST_F(TableTest, ApproximateOffsetOfTracksBlockOffsetsEndAndCachedIndexErrors) {
    TableBuilderOptions bopts;
    bopts.block_size = 128;
    bopts.restart_interval = 4;
    std::vector<Entry> entries;
    for (int i = 0; i < 30; ++i) {
        const std::string key = "k" + std::to_string(100 + i);
        const std::string val(40, static_cast<char>('a' + (i % 26)));
        entries.push_back({.key = Key(key, 1), .value = Materialize(AsBytes(val))});
    }
    const std::vector<std::byte> bytes = BuildTable(entries, bopts, comparator_);

    // Inline index: monotonically non-decreasing offsets across blocks, ending at blocks_end.
    {
        const auto table = Open(bytes);
        ASSERT_NE(table, nullptr);
        const auto first = table->ApproximateOffsetOf(Key("k000", 1));
        const auto mid = table->ApproximateOffsetOf(Key("k115", 1));
        const auto late = table->ApproximateOffsetOf(Key("k129", 1));
        const auto past = table->ApproximateOffsetOf(Key("z999", 1));
        ASSERT_TRUE(first.has_value() && mid.has_value() && late.has_value() && past.has_value());
        EXPECT_EQ(*first, 0U);
        EXPECT_GT(*mid, *first);
        EXPECT_GE(*late, *mid);
        EXPECT_EQ(*past, bytes.size() - FooterSize);
        EXPECT_GT(*past, *late);

        // Short / malformed internal keys are rejected on Internal-format tables.
        ExpectError(table->ApproximateOffsetOf(AsBytes("short")), ErrorCode::Corruption);
        std::vector<std::byte> bad_kind(9, std::byte{0});
        bad_kind[1] = std::byte{5};
        ExpectError(table->ApproximateOffsetOf(bad_kind), ErrorCode::Corruption);
    }

    // Arbitrary-key table accepts arbitrary keys directly without internal-key validation.
    {
        TableOptions arbitrary_opts;
        arbitrary_opts.block_key_format = BlockKeyFormat::Arbitrary;
        const auto arbitrary_table = Open(bytes, arbitrary_opts);
        ASSERT_NE(arbitrary_table, nullptr);
        const auto off = arbitrary_table->ApproximateOffsetOf(AsBytes("k115"));
        ASSERT_TRUE(off.has_value());
        EXPECT_GT(*off, 0U);
    }

    // Empty (0-entry) table returns blocks_end_ for any valid internal key.
    {
        const std::vector<std::byte> empty_bytes = BuildTable({}, bopts, comparator_);
        const auto empty_table = Open(empty_bytes);
        ASSERT_NE(empty_table, nullptr);
        const auto off = empty_table->ApproximateOffsetOf(Key("k100", 1));
        ASSERT_TRUE(off.has_value());
        EXPECT_EQ(*off, empty_bytes.size() - FooterSize);
    }

    // Cached index block: fill_cache = false does not populate cache on reload and propagates I/O error.
    {
        BlockCache cache(1 << 20);
        TableOptions topts;
        topts.block_cache = &cache;
        topts.cache_index_and_filter_blocks = true;
        const auto table = Open(bytes, topts);
        ASSERT_NE(table, nullptr);
        const std::size_t usage_after_open = cache.total_charge();
        const auto cached_mid = table->ApproximateOffsetOf(Key("k115", 1), {.fill_cache = false});
        ASSERT_TRUE(cached_mid.has_value());
        EXPECT_GT(*cached_mid, 0U);
        EXPECT_EQ(cache.total_charge(), usage_after_open);

        BlockCache zero(0);
        topts.block_cache = &zero;
        const auto uncached_table = Open(bytes, topts);
        ASSERT_NE(uncached_table, nullptr);
        const auto mid = uncached_table->ApproximateOffsetOf(Key("k115", 1), {.fill_cache = false});
        ASSERT_TRUE(mid.has_value());
        EXPECT_GT(*mid, 0U);
        EXPECT_EQ(zero.total_charge(), 0U);

        state_->fail_read_call = state_->read_calls.load() + 1;
        ExpectError(uncached_table->ApproximateOffsetOf(Key("k115", 1)), ErrorCode::Io);
        state_->fail_read_call.reset();
    }
}

}  // namespace
}  // namespace modern_leveldb
