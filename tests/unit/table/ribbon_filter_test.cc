#include "table/ribbon_filter.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/iterators.h"
#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/block_cache.h"
#include "modern_leveldb/db.h"
#include "modern_leveldb/options.h"
#include "support/memory_file_system.h"
#include "support/scripted_iterator.h"
#include "table/block_builder.h"
#include "table/block_cache.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/full_filter.h"
#include "table/table.h"
#include "table/table_builder.h"

namespace modern_leveldb {
namespace {

std::string BytesToString(ByteView bytes) {
    const std::string_view sv = AsStringView(bytes);
    return std::string(sv.begin(), sv.end());
}

std::vector<std::byte> CopyBytes(ByteView bytes) {
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

std::string MakeKey(const char* prefix, std::size_t index) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s%06zu", prefix, index);
    return std::string(buf);
}

// Counting & mutable RandomAccessFile wrapper for readahead and reload tests.
class InstrumentedRandomAccessFile final : public RandomAccessFile {
public:
    explicit InstrumentedRandomAccessFile(std::vector<std::byte> data, bool allow_view = false)
        : data_(std::move(data)), allow_view_(allow_view) {}

    [[nodiscard]] Result<std::size_t> Read(std::uint64_t offset,
                                           MutableByteView output) const override {
        read_calls_.fetch_add(1, std::memory_order_relaxed);
        if (fail_next_read_.load(std::memory_order_relaxed)) {
            return std::unexpected(Error::Io("injected read error"));
        }
        if (offset >= data_.size()) {
            return std::size_t{0};
        }
        const std::size_t avail = data_.size() - static_cast<std::size_t>(offset);
        const std::size_t n = std::min(avail, output.size());
        std::copy_n(data_.data() + offset, n, output.data());
        return n;
    }

    [[nodiscard]] std::optional<ByteView> TryReadView(std::uint64_t offset,
                                                      std::size_t size) const noexcept override {
        if (!allow_view_ || offset > data_.size() || size > data_.size() - offset) {
            return std::nullopt;
        }
        return ByteView(data_.data() + offset, size);
    }

    std::size_t read_calls() const noexcept { return read_calls_.load(std::memory_order_relaxed); }
    void ResetCalls() noexcept { read_calls_.store(0, std::memory_order_relaxed); }
    void SetFailReads(bool fail) noexcept { fail_next_read_.store(fail, std::memory_order_relaxed); }
    std::vector<std::byte>& mutable_data() noexcept { return data_; }

private:
    std::vector<std::byte> data_;
    bool allow_view_;
    mutable std::atomic<std::size_t> read_calls_{0};
    std::atomic<bool> fail_next_read_{false};
};

TEST(RibbonFilterTest, ZeroFalseNegativesLowFprAndMemorySavingsVsFullBloom) {
    for (const std::uint32_t bits_per_key : {10U, 15U}) {
        const BloomFilterPolicy policy(bits_per_key);
        RibbonFilterBuilder ribbon_builder(policy);
        FullFilterBuilder full_builder(policy);

        constexpr std::size_t kNumKeys = 10'000;
        for (std::size_t i = 0; i < kNumKeys; ++i) {
            const std::string key = MakeKey("k:", i);
            ribbon_builder.AddKey(AsBytes(key));
            ASSERT_TRUE(full_builder.AddKey(AsBytes(key)).has_value());
        }
        // Adjacent duplicate keys are deduplicated in O(1); non-adjacent duplicates
        // still solve cleanly with zero false negatives.
        ribbon_builder.AddKey(AsBytes(MakeKey("k:", kNumKeys - 1)));
        ribbon_builder.AddKey(AsBytes(MakeKey("k:", 0)));
        ribbon_builder.AddKey(AsBytes(MakeKey("k:", 1)));

        const ByteView ribbon_bytes = ribbon_builder.Finish();
        const ByteView full_bytes = full_builder.Finish();
        EXPECT_LT(ribbon_bytes.size() * 100U, full_bytes.size() * 76U)
            << "expected >24% filter size savings at bits_per_key=" << bits_per_key;

        Result<RibbonFilterReader> reader = RibbonFilterReader::Create(CopyBytes(ribbon_bytes));
        ASSERT_TRUE(reader.has_value()) << reader.error().ToString();

        // Mathematically zero false negatives across all inserted keys.
        for (std::size_t i = 0; i < kNumKeys; ++i) {
            EXPECT_TRUE(reader->KeyMayMatch(AsBytes(MakeKey("k:", i)))) << "FN at i=" << i;
        }

        // Empirical false-positive rate matches 2^-r closely.
        constexpr std::size_t kAbsentProbes = 20'000;
        std::size_t false_positives = 0;
        for (std::size_t i = 0; i < kAbsentProbes; ++i) {
            if (reader->KeyMayMatch(AsBytes(MakeKey("z:", i)))) {
                ++false_positives;
            }
        }
        const double fpr = static_cast<double>(false_positives) / kAbsentProbes;
        if (bits_per_key == 10U) {
            EXPECT_LT(fpr, 0.012);
        } else {
            EXPECT_LT(fpr, 0.0025);
        }
    }
}

TEST(RibbonFilterTest, EmptyZeroPolicyRedundantContradictionAndHeaderValidation) {
    // 1. Empty filter returns false for all keys.
    {
        RibbonFilterBuilder builder(BloomFilterPolicy(10));
        const ByteView bytes = builder.Finish();
        auto reader = RibbonFilterReader::Create(CopyBytes(bytes));
        ASSERT_TRUE(reader.has_value());
        EXPECT_FALSE(reader->KeyMayMatch(AsBytes("anything")));
    }

    // 2. Policy with 0 bits_per_key uses 1 result bit cleanly.
    {
        RibbonFilterBuilder builder(BloomFilterPolicy(0));
        builder.AddKey(AsBytes("alpha"));
        auto reader = RibbonFilterReader::Create(CopyBytes(builder.Finish()));
        ASSERT_TRUE(reader.has_value());
        EXPECT_EQ(reader->metadata().result_bits, 1U);
        EXPECT_TRUE(reader->KeyMayMatch(AsBytes("alpha")));
    }

    // 3. Direct TryBuildRibbonBlock: consistent redundant equation (c == 0 && r == 0)
    //    AND pigeonhole contradiction (65 distinct keys into 64 slots -> returns false).
    {
        std::vector<std::byte> out;
        const std::uint64_t dup = RibbonKeyPreHash(AsBytes("same_key"));
        const std::array<std::uint64_t, 2> redundant = {dup, dup};
        EXPECT_TRUE(TryBuildRibbonBlock(redundant, 1, 0, 7, out));

        std::vector<std::uint64_t> overconstrained;
        overconstrained.reserve(80);
        for (std::size_t i = 0; i < 80; ++i) {
            overconstrained.push_back(RibbonKeyPreHash(AsBytes(MakeKey("p:", i))));
        }
        EXPECT_FALSE(TryBuildRibbonBlock(overconstrained, 1, 0, 7, out));
    }

    // 4. Reader header validation across every corruption case + always-match sentinel.
    auto make_header = [](std::uint32_t magic, std::uint32_t seed, std::uint32_t num_starts,
                          std::uint32_t num_blocks, std::uint8_t result_bits,
                          std::size_t extra_bytes = 0) {
        std::vector<std::byte> buf(24 + extra_bytes, std::byte{0});
        EncodeFixed32(MutableByteView(buf).subspan<0, 4>(), magic);
        EncodeFixed32(MutableByteView(buf).subspan<4, 4>(), seed);
        EncodeFixed32(MutableByteView(buf).subspan<8, 4>(), num_starts);
        EncodeFixed32(MutableByteView(buf).subspan<12, 4>(), num_blocks);
        buf[16] = static_cast<std::byte>(result_bits);
        return buf;
    };
    constexpr std::uint32_t kMagic = 0x3142524DU;

    // Too short / unaligned / oversized.
    EXPECT_FALSE(IsRibbonFilterBlockSize(std::numeric_limits<std::uint64_t>::max()));
    EXPECT_FALSE(RibbonFilterReader::Create(std::vector<std::byte>(16, std::byte{0})).has_value());
    EXPECT_FALSE(RibbonFilterReader::Create(std::vector<std::byte>(25, std::byte{0})).has_value());

    // Metadata SameLayout field-by-field comparison.
    {
        const RibbonFilterMetadata base{
            .seed = 1, .num_starts = 10, .num_blocks = 2, .result_bits = 7};
        EXPECT_TRUE(base.SameLayout(base));
        EXPECT_FALSE(base.SameLayout({.seed = 2, .num_starts = 10, .num_blocks = 2, .result_bits = 7}));
        EXPECT_FALSE(base.SameLayout({.seed = 1, .num_starts = 11, .num_blocks = 2, .result_bits = 7}));
        EXPECT_FALSE(base.SameLayout({.seed = 1, .num_starts = 10, .num_blocks = 3, .result_bits = 7}));
        EXPECT_FALSE(base.SameLayout({.seed = 1, .num_starts = 10, .num_blocks = 2, .result_bits = 8}));
    }
    // Bad magic.
    EXPECT_FALSE(RibbonFilterReader::Create(make_header(0x12345678U, 0, 0, 0, 7)).has_value());
    // Non-zero reserved byte.
    {
        auto bad_res = make_header(kMagic, 0, 0, 0, 7);
        bad_res[20] = std::byte{1};
        EXPECT_FALSE(RibbonFilterReader::Create(std::move(bad_res)).has_value());
    }
    // result_bits > 16.
    EXPECT_FALSE(RibbonFilterReader::Create(make_header(kMagic, 0, 0, 0, 17)).has_value());
    // Always-match sentinel (result_bits == 0): valid & invalid payloads.
    {
        auto sentinel = RibbonFilterReader::Create(make_header(kMagic, 0, 1, 0, 0));
        ASSERT_TRUE(sentinel.has_value());
        EXPECT_TRUE(sentinel->KeyMayMatch(AsBytes("any_key")));
        EXPECT_FALSE(RibbonFilterReader::Create(make_header(kMagic, 0, 1, 1, 0)).has_value());
        EXPECT_FALSE(RibbonFilterReader::Create(make_header(kMagic, 0, 1, 0, 0, 8)).has_value());
    }
    // Empty filter (num_starts == 0, result_bits > 0) with invalid blocks / extra payload.
    EXPECT_FALSE(RibbonFilterReader::Create(make_header(kMagic, 0, 0, 1, 7)).has_value());
    EXPECT_FALSE(RibbonFilterReader::Create(make_header(kMagic, 0, 0, 0, 7, 8)).has_value());
    // Non-empty filter with too few blocks or mismatched byte length.
    EXPECT_FALSE(RibbonFilterReader::Create(make_header(kMagic, 0, 65, 1, 7, 56)).has_value());
    EXPECT_FALSE(RibbonFilterReader::Create(make_header(kMagic, 0, 1, 1, 7, 48)).has_value());
}

TEST(RibbonFilterTest, TableAndDatabaseIntegrationInlineCachedPrefixAndCorruption) {
    const InternalKeyComparator icmp(BytewiseComparator());
    const auto pfx = NewFixedPrefixExtractor(4);

    // 1. TableBuilder + Table::Open with FilterLayout::Ribbon + PrefixExtractor,
    //    covering inline Ribbon, BlockCache-cached Ribbon (hit, eviction reload,
    //    fill_cache=false, reload I/O error, reload corruption), and duplicate user keys.
    {
        test_support::MemoryFileSystem fs;
        const std::filesystem::path dir("ribbon-tbl");
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        const std::filesystem::path path = dir / "000001.ldb";

        {
            auto wf = fs.OpenWritable(path);
            ASSERT_TRUE(wf.has_value());
            TableBuilderOptions bopts;
            bopts.block_size = 256;
            bopts.filter_policy = BloomFilterPolicy(10);
            bopts.filter_layout = FilterLayout::Ribbon;
            bopts.prefix_extractor = pfx.get();
            TableBuilder builder(std::move(*wf), icmp, bopts);
            for (std::size_t i = 0; i < 60; ++i) {
                const std::string key = MakeKey("p001", i);
                const std::string val = "val_" + key;
                const auto ik1 = InternalKey::Create(AsBytes(key), 20, ValueKind::Value);
                ASSERT_TRUE(ik1.has_value());
                ASSERT_TRUE(builder.AddTrusted(ik1->encoded(), AsBytes(val)).has_value());
                // Older version of same user key exercises !same_user_key skip in TableBuilder.
                const auto ik2 = InternalKey::Create(AsBytes(key), 10, ValueKind::Value);
                ASSERT_TRUE(ik2.has_value());
                ASSERT_TRUE(builder.AddTrusted(ik2->encoded(), AsBytes("old")).has_value());
            }
            ASSERT_TRUE(builder.Finish().has_value());
        }

        const auto file_size = fs.FileSize(path);
        ASSERT_TRUE(file_size.has_value());
        auto rf = fs.OpenRandomAccess(path, *file_size);
        ASSERT_TRUE(rf.has_value());
        std::vector<std::byte> raw_table(*file_size);
        std::size_t got = 0;
        while (got < *file_size) {
            auto r = (*rf)->Read(got, MutableByteView(raw_table).subspan(got));
            ASSERT_TRUE(r.has_value() && *r > 0);
            got += *r;
        }

        // 1a. Inline Ribbon filter + Prefix filter: Get, MultiGet, PrefixMayMatch.
        {
            TableOptions topts;
            topts.filter_policy = BloomFilterPolicy(10);
            topts.prefix_extractor = pfx.get();
            auto tbl = Table::Open(std::make_unique<InstrumentedRandomAccessFile>(raw_table),
                                   raw_table.size(), icmp, topts);
            ASSERT_TRUE(tbl.has_value()) << tbl.error().ToString();
            EXPECT_TRUE((*tbl)->has_prefix_filter());
            EXPECT_TRUE((*tbl)->PrefixMayMatch(AsBytes("p001")).value());
            EXPECT_FALSE((*tbl)->PrefixMayMatch(AsBytes("zzzz")).value());

            std::vector<std::byte> val;
            for (std::size_t i = 0; i < 60; ++i) {
                const std::string key = MakeKey("p001", i);
                const auto res = (*tbl)->Get(LookupKey::CreateTrusted(AsBytes(key), 30), val);
                ASSERT_TRUE(res.has_value());
                EXPECT_EQ(*res, TableLookupKind::Value);
                EXPECT_EQ(BytesToString(val), "val_" + key);
            }
            EXPECT_EQ((*tbl)->Get(LookupKey::CreateTrusted(AsBytes("miss_key"), 30), val).value(),
                      TableLookupKind::Missing);

            // MultiGet with hits and misses.
            const LookupKey lk0 = LookupKey::CreateTrusted(AsBytes(MakeKey("p001", 5)), 30);
            const LookupKey lk1 = LookupKey::CreateTrusted(AsBytes("p001999999"), 30);
            std::vector<std::byte> v0, v1;
            std::array<TableMultiGetItem, 2> items{{
                {.key = &lk0, .value = &v0},
                {.key = &lk1, .value = &v1},
            }};
            (*tbl)->MultiGet(items);
            ASSERT_TRUE(items[0].result.has_value());
            EXPECT_EQ(*items[0].result, TableLookupKind::Value);
            ASSERT_TRUE(items[1].result.has_value());
            EXPECT_EQ(*items[1].result, TableLookupKind::Missing);
        }

        // 1b. BlockCache-cached Ribbon filter: cache hit, eviction reload (fill_cache true & false),
        //     reload I/O error, and reload corruption!
        {
            BlockCache cache(128 * 1024);
            TableOptions topts;
            topts.filter_policy = BloomFilterPolicy(10);
            topts.block_cache = &cache;
            topts.cache_index_and_filter_blocks = true;

            auto file_ptr = std::make_unique<InstrumentedRandomAccessFile>(raw_table);
            auto* raw_file = file_ptr.get();
            auto tbl = Table::Open(std::move(file_ptr), raw_table.size(), icmp, topts);
            ASSERT_TRUE(tbl.has_value()) << tbl.error().ToString();

            std::vector<std::byte> val;
            const LookupKey hit_key = LookupKey::CreateTrusted(AsBytes(MakeKey("p001", 10)), 30);
            const LookupKey miss_key = LookupKey::CreateTrusted(AsBytes("absent_ribbon_key"), 30);
            EXPECT_EQ((*tbl)->Get(hit_key, val).value(), TableLookupKind::Value);
            EXPECT_EQ((*tbl)->Get(miss_key, val).value(), TableLookupKind::Missing);

            // Evict cached Ribbon filter by flooding BlockCache with dummy blocks.
            const std::uint64_t flood_id = cache.NewId();
            for (std::uint64_t k = 0; k < 256; ++k) {
                std::array<std::byte, 16> fk{};
                EncodeFixed64(std::span(fk).first<8>(), flood_id);
                EncodeFixed64(std::span(fk).last<8>(), k);
                auto dummy = std::make_unique<const Block>(
                    Block::CreateRaw(BlockContents::Owned(std::vector<std::byte>(4096, std::byte{0}))));
                static_cast<void>(cache.InsertFixed(BlockCache::FixedKey(fk), std::move(dummy), 4096));
            }

            // Reload with fill_cache = false -> returns uncached BlockReference.
            TableReadOptions no_fill;
            no_fill.fill_cache = false;
            EXPECT_EQ((*tbl)->Get(hit_key, val, no_fill).value(), TableLookupKind::Value);

            // Reload with fill_cache = true -> re-inserts into BlockCache.
            EXPECT_EQ((*tbl)->Get(hit_key, val).value(), TableLookupKind::Value);

            // Evict again and inject I/O error -> Get & MultiGet return Io error.
            for (std::uint64_t k = 256; k < 512; ++k) {
                std::array<std::byte, 16> fk{};
                EncodeFixed64(std::span(fk).first<8>(), flood_id);
                EncodeFixed64(std::span(fk).last<8>(), k);
                auto dummy = std::make_unique<const Block>(
                    Block::CreateRaw(BlockContents::Owned(std::vector<std::byte>(4096, std::byte{0}))));
                static_cast<void>(cache.InsertFixed(BlockCache::FixedKey(fk), std::move(dummy), 4096));
            }
            raw_file->SetFailReads(true);
            EXPECT_FALSE((*tbl)->Get(hit_key, val).has_value());
            std::vector<std::byte> mv;
            std::array<TableMultiGetItem, 1> m_items{{{.key = &hit_key, .value = &mv}}};
            (*tbl)->MultiGet(m_items);
            EXPECT_FALSE(m_items[0].result.has_value());
            raw_file->SetFailReads(false);

            // Corrupt the Ribbon block bytes in-place (recomputing CRC) to trigger reload mismatch!
            const auto footer = DecodeFooter(std::span<const std::byte, FooterSize>(
                raw_file->mutable_data().data() + raw_file->mutable_data().size() - FooterSize,
                FooterSize));
            ASSERT_TRUE(footer.has_value());
            // Find FullRibbon1 handle in metaindex, replace with valid-CRC empty sentinel!
            auto meta_dec = DecodeStoredBlock(ByteView(raw_file->mutable_data())
                                                  .subspan(footer->metaindex.offset,
                                                           footer->metaindex.size + BlockTrailerSize));
            ASSERT_TRUE(meta_dec.has_value());
            auto meta_blk = Block::Create(std::move(*meta_dec));
            ASSERT_TRUE(meta_blk.has_value());
            Block::Iterator mit(*meta_blk, BytewiseComparator());
            ASSERT_TRUE(mit.Seek(AsBytes(FullRibbonMetaKey)).has_value() && mit.valid());
            ByteView hv = mit.value();
            const auto rhandle = ConsumeBlockHandle(hv);
            ASSERT_TRUE(rhandle.has_value());
            // Flip seed byte + recompute trailer CRC so ReadStoredBlock succeeds but SameLayout fails!
            auto& bytes = raw_file->mutable_data();
            bytes[rhandle->offset + 4] ^= std::byte{0x01};
            const auto trailer = EncodeBlockTrailer(
                ByteView(bytes).subspan(rhandle->offset, rhandle->size), BlockCompression::None);
            std::copy(trailer.begin(), trailer.end(),
                      bytes.begin() + static_cast<std::ptrdiff_t>(rhandle->offset + rhandle->size));
            EXPECT_FALSE((*tbl)->Get(hit_key, val).has_value());

            // Also corrupt the magic byte (recomputing CRC) so Create() itself fails on reload!
            bytes[rhandle->offset] ^= std::byte{0xff};
            const auto trailer2 = EncodeBlockTrailer(
                ByteView(bytes).subspan(rhandle->offset, rhandle->size), BlockCompression::None);
            std::copy(trailer2.begin(), trailer2.end(),
                      bytes.begin() + static_cast<std::ptrdiff_t>(rhandle->offset + rhandle->size));
            EXPECT_FALSE((*tbl)->Get(hit_key, val).has_value());

            // Mapped Ribbon table with cache_index_and_filter_blocks=true stays inline (!cacheable).
            auto mapped_tbl = Table::Open(
                std::make_unique<InstrumentedRandomAccessFile>(raw_table, /*allow_view=*/true),
                raw_table.size(), icmp, topts);
            ASSERT_TRUE(mapped_tbl.has_value());
            EXPECT_EQ((*mapped_tbl)->Get(hit_key, val).value(), TableLookupKind::Value);
        }

        // 1c. Table::Open error paths for corrupt FullRibbon1 handle/size/block/header.
        auto open_meta_with = [&](ByteView meta_val, std::vector<std::byte> extra_block = {}) {
            std::vector<std::byte> buf;
            if (!extra_block.empty()) {
                buf.insert(buf.end(), extra_block.begin(), extra_block.end());
                const auto tr = EncodeBlockTrailer(extra_block, BlockCompression::None);
                buf.insert(buf.end(), tr.begin(), tr.end());
            }
            const std::uint64_t meta_off = buf.size();
            BlockBuilder meta(1);
            meta.Add(AsBytes(FullRibbonMetaKey), meta_val);
            const ByteView mb = meta.Finish();
            buf.insert(buf.end(), mb.begin(), mb.end());
            const auto mtr = EncodeBlockTrailer(mb, BlockCompression::None);
            buf.insert(buf.end(), mtr.begin(), mtr.end());

            const std::uint64_t idx_off = buf.size();
            BlockBuilder idx(1);
            const ByteView ib = idx.Finish();
            buf.insert(buf.end(), ib.begin(), ib.end());
            const auto itr = EncodeBlockTrailer(ib, BlockCompression::None);
            buf.insert(buf.end(), itr.begin(), itr.end());

            const auto foot = EncodeFooter({.metaindex = {.offset = meta_off, .size = mb.size()},
                                            .index = {.offset = idx_off, .size = ib.size()}});
            buf.insert(buf.end(), foot.begin(), foot.end());

            TableOptions topts;
            topts.filter_policy = BloomFilterPolicy(10);
            return Table::Open(std::make_unique<InstrumentedRandomAccessFile>(std::move(buf)),
                               buf.size(), icmp, topts);
        };
        // Malformed varint handle.
        const std::array<std::byte, 1> bad_varint{std::byte{0x80}};
        EXPECT_FALSE(open_meta_with(bad_varint).has_value());
        // Invalid Ribbon size (12 bytes < 24).
        {
            std::vector<std::byte> h;
            AppendBlockHandle(h, {.offset = 0, .size = 12});
            EXPECT_FALSE(open_meta_with(h).has_value());
        }
        // Out-of-bounds Ribbon block handle.
        {
            std::vector<std::byte> h;
            AppendBlockHandle(h, {.offset = 9999, .size = 24});
            EXPECT_FALSE(open_meta_with(h).has_value());
        }
        // Valid-size block with invalid Ribbon magic header.
        {
            std::vector<std::byte> bad_blk(24, std::byte{0x55});
            std::vector<std::byte> h;
            AppendBlockHandle(h, {.offset = 0, .size = bad_blk.size()});
            EXPECT_FALSE(open_meta_with(h, std::move(bad_blk)).has_value());
        }
    }

    // 2. End-to-end Database with BloomFilterLayout::Ribbon + ReadOptions::readahead_size,
    //    then reopen with BloomFilterLayout::Automatic (readers auto-detect Ribbon!).
    {
        auto fs = std::make_shared<test_support::MemoryFileSystem>();
        const std::filesystem::path dir("db-ribbon-e2e");
        Options opts;
        opts.create_if_missing = true;
        opts.file_system = fs;
        opts.bloom_bits_per_key = 10;
        opts.bloom_filter_layout = BloomFilterLayout::Ribbon;
        opts.cache_index_and_filter_blocks = true;
        opts.block_size = 512;

        {
            auto db_res = Database::Open(opts, dir);
            ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
            Database db = std::move(*db_res);
            for (std::size_t i = 0; i < 300; ++i) {
                ASSERT_TRUE(db.Put(AsBytes(MakeKey("r:", i)), AsBytes(std::string(80, 'x')))
                                .has_value());
            }
            ASSERT_TRUE(db.Flush().has_value());
            ASSERT_TRUE(db.CompactRange().has_value());

            for (std::size_t i = 0; i < 300; i += 17) {
                auto v = db.Get(AsBytes(MakeKey("r:", i)));
                ASSERT_TRUE(v.has_value() && v->has_value());
            }
            EXPECT_FALSE(db.Get(AsBytes("r:999999")).value().has_value());

            // Scan with explicit readahead_size > 0!
            ReadOptions ropts;
            ropts.fill_cache = false;
            ropts.readahead_size = 16 * 1024;
            auto it = db.NewIterator(ropts);
            ASSERT_TRUE(it.has_value());
            ASSERT_TRUE(it->SeekToFirst().has_value());
            std::size_t count = 0;
            while (it->valid()) {
                ++count;
                ASSERT_TRUE(it->Next().has_value());
            }
            EXPECT_EQ(count, 300U);
            ASSERT_TRUE(db.Close().has_value());
        }

        // Reopen with BloomFilterLayout::Automatic and verify Ribbon SSTables read seamlessly.
        opts.bloom_filter_layout = BloomFilterLayout::Automatic;
        auto db_res = Database::Open(opts, dir);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
        Database db = std::move(*db_res);
        EXPECT_TRUE(db.Get(AsBytes(MakeKey("r:", 42))).value().has_value());
        EXPECT_FALSE(db.Get(AsBytes("r:888888")).value().has_value());
        ASSERT_TRUE(db.Close().has_value());
    }
}

namespace {

std::atomic<std::size_t> RibbonDetectorCalls{0};

ribbon_filter_detail::Probe CountingRibbonScalarDetector() noexcept {
    RibbonDetectorCalls.fetch_add(1, std::memory_order_relaxed);
    return &ribbon_filter_detail::ScalarMayMatch;
}

}  // namespace

TEST(RibbonFilterTest, AdaptiveSlackTiersAndSimdProbeDispatchParity) {
    using namespace ribbon_filter_detail;

    // 1. Cover all 4 adaptive initial-slack size tiers and all 4 retry-widening tiers.
    EXPECT_EQ(InitialSlackPercent(1'000U), 5U);
    EXPECT_EQ(InitialSlackPercent(32'768U), 5U);
    EXPECT_EQ(InitialSlackPercent(32'769U), 8U);
    EXPECT_EQ(InitialSlackPercent(131'072U), 8U);
    EXPECT_EQ(InitialSlackPercent(131'073U), 10U);
    EXPECT_EQ(InitialSlackPercent(524'288U), 10U);
    EXPECT_EQ(InitialSlackPercent(524'289U), 12U);

    const std::uint32_t s0 = NumStartsForAttempt(50'000U, 0U);
    const std::uint32_t s4 = NumStartsForAttempt(50'000U, 4U);
    const std::uint32_t s8 = NumStartsForAttempt(50'000U, 8U);
    const std::uint32_t s12 = NumStartsForAttempt(50'000U, 12U);
    EXPECT_LT(s0, s4);
    EXPECT_LT(s4, s8);
    EXPECT_LT(s8, s12);

    // 2. Dispatch selection & cached one-time detection.
    EXPECT_EQ(SelectProbe(false), &ScalarMayMatch);
    const Probe runtime = RuntimeProbe();
    EXPECT_TRUE(runtime == &ScalarMayMatch || runtime == SelectProbe(true));
    EXPECT_EQ(runtime, RuntimeProbe());

    RibbonDetectorCalls.store(0, std::memory_order_relaxed);
    std::atomic<Probe> cache{nullptr};
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(CachedProbe(cache, &CountingRibbonScalarDetector), &ScalarMayMatch);
    }
    EXPECT_EQ(RibbonDetectorCalls.load(std::memory_order_relaxed), 1U);

    // 3. Exhaustive bit-level parity between ScalarMayMatch and RuntimeProbe (AVX2)
    //    across EVERY result_bits in 1..16, both hi_mask==0 and hi_mask!=0,
    //    unaligned offsets 0..31, exact matches, and single-plane mismatches in
    //    EVERY individual plane 0..result_bits-1.
    const Probe scalar = SelectProbe(false);
    for (std::uint8_t r = 1; r <= 16; ++r) {
        const std::size_t stride = std::size_t{r} * sizeof(std::uint64_t);
        for (std::size_t align : {0ULL, 1ULL, 7ULL, 15ULL, 24ULL, 31ULL}) {
            std::vector<std::byte> storage(align + 2U * stride);
            for (std::size_t i = 0; i < 2U * stride; ++i) {
                storage[align + i] = static_cast<std::byte>((i * 73U + r * 19U + align) & 0xFFU);
            }
            const std::byte* const base0 = storage.data() + align;
            const std::byte* const base1 = base0 + stride;

            for (const bool with_hi : {false, true}) {
                const std::uint64_t lo_mask = 0xD5A3'71C9'4B2E'8F01ULL;
                const std::uint64_t hi_mask = with_hi ? 0x6E1B'C492'A0F5'387DULL : 0ULL;

                // Compute ground-truth expected parity nibble-by-bit across all `r` planes.
                std::uint16_t expected = 0;
                for (std::uint8_t b = 0; b < r; ++b) {
                    const std::size_t off = std::size_t{b} * sizeof(std::uint64_t);
                    std::uint64_t bits =
                        DecodeFixed64(std::span<const std::byte, 8>(base0 + off, 8)) & lo_mask;
                    if (with_hi) {
                        bits ^=
                            DecodeFixed64(std::span<const std::byte, 8>(base1 + off, 8)) & hi_mask;
                    }
                    if ((std::popcount(bits) & 1) != 0) {
                        expected = static_cast<std::uint16_t>(expected | (1U << b));
                    }
                }
                ASSERT_TRUE(scalar(base0, base1, lo_mask, hi_mask, expected, r));
                EXPECT_TRUE(runtime(base0, base1, lo_mask, hi_mask, expected, r))
                    << "r=" << unsigned(r) << " align=" << align << " with_hi=" << with_hi;

                // Flipping EVERY individual expected bit `b` MUST reject on both scalar & AVX2!
                for (std::uint8_t b = 0; b < r; ++b) {
                    const auto flipped = static_cast<std::uint16_t>(expected ^ (1U << b));
                    ASSERT_FALSE(scalar(base0, base1, lo_mask, hi_mask, flipped, r));
                    EXPECT_FALSE(runtime(base0, base1, lo_mask, hi_mask, flipped, r))
                        << "missed bit plane b=" << unsigned(b) << " r=" << unsigned(r)
                        << " with_hi=" << with_hi;
                }
            }
        }
    }
}

TEST(TableReadaheadTest, AdaptiveAndExplicitReadaheadCoalescesReadsAndVerifiesCrc) {
    const InternalKeyComparator icmp(BytewiseComparator());

    auto build_raw_table = [&](BlockCompression comp) -> std::vector<std::byte> {
        test_support::MemoryFileSystem fs;
        const std::filesystem::path path("ra.ldb");
        auto wf = fs.OpenWritable(path);
        EXPECT_TRUE(wf.has_value());
        TableBuilderOptions bopts;
        bopts.block_size = 512;
        bopts.compression = comp;
        TableBuilder builder(std::move(*wf), icmp, bopts);
        for (std::size_t i = 0; i < 400; ++i) {
            const std::string key = MakeKey("ra:", i);
            const std::string val = std::string(120, static_cast<char>('a' + (i % 26)));
            const auto ik = InternalKey::Create(AsBytes(key), 10, ValueKind::Value);
            EXPECT_TRUE(ik.has_value());
            EXPECT_TRUE(builder.AddTrusted(ik->encoded(), AsBytes(val)).has_value());
        }
        EXPECT_TRUE(builder.Finish().has_value());
        const auto sz = fs.FileSize(path);
        EXPECT_TRUE(sz.has_value());
        auto rf = fs.OpenRandomAccess(path, *sz);
        EXPECT_TRUE(rf.has_value());
        std::vector<std::byte> raw(*sz);
        std::size_t off = 0;
        while (off < *sz) {
            auto r = (*rf)->Read(off, MutableByteView(raw).subspan(off));
            EXPECT_TRUE(r.has_value() && *r > 0);
            off += *r;
        }
        return raw;
    };

    for (const BlockCompression comp : {BlockCompression::None, BlockCompression::Snappy}) {
        const std::vector<std::byte> raw = build_raw_table(comp);

        auto file_ptr = std::make_unique<InstrumentedRandomAccessFile>(raw, /*allow_view=*/false);
        auto* raw_file = file_ptr.get();
        auto tbl = Table::Open(std::move(file_ptr), raw.size(), icmp, TableOptions{});
        ASSERT_TRUE(tbl.has_value()) << tbl.error().ToString();

        // 1. Baseline with auto_readahead = false: 1 read per data block.
        raw_file->ResetCalls();
        TableReadOptions no_ra;
        no_ra.fill_cache = false;
        no_ra.auto_readahead = false;
        {
            Table::Iterator it(**tbl, no_ra);
            ASSERT_TRUE(it.SeekToFirst().has_value());
            std::size_t n = 0;
            while (it.valid()) {
                ++n;
                ASSERT_TRUE(it.Next().has_value());
            }
            EXPECT_EQ(n, 400U);
        }
        const std::size_t unbuffered_reads = raw_file->read_calls();
        ASSERT_GT(unbuffered_reads, 30U);

        // 2. Default adaptive auto_readahead = true: drastically fewer OS reads!
        raw_file->ResetCalls();
        TableReadOptions auto_ra;
        auto_ra.fill_cache = false;
        {
            Table::Iterator it(**tbl, auto_ra);
            ASSERT_TRUE(it.SeekToFirst().has_value());
            std::size_t n = 0;
            while (it.valid()) {
                const auto parsed = ParseInternalKey(it.key());
                ASSERT_TRUE(parsed.has_value());
                EXPECT_EQ(BytesToString(parsed->user_key), MakeKey("ra:", n));
                ++n;
                ASSERT_TRUE(it.Next().has_value());
            }
            EXPECT_EQ(n, 400U);

            // Reverse scan via SeekToLast + Prev resets sequence cleanly and reads all 400 keys!
            ASSERT_TRUE(it.SeekToLast().has_value());
            std::size_t rev = 0;
            while (it.valid()) {
                ++rev;
                ASSERT_TRUE(it.Prev().has_value());
            }
            EXPECT_EQ(rev, 400U);
        }
        const std::size_t auto_reads = raw_file->read_calls();
        // Forward scan alone uses <= 8 reads vs >30 unbuffered; even including reverse, check forward separately.
        raw_file->ResetCalls();
        {
            Table::Iterator it(**tbl, auto_ra);
            ASSERT_TRUE(it.SeekToFirst().has_value());
            while (it.valid()) {
                ASSERT_TRUE(it.Next().has_value());
            }
        }
        const std::size_t forward_auto_reads = raw_file->read_calls();
        EXPECT_LT(forward_auto_reads * 4U, unbuffered_reads)
            << "auto_reads=" << forward_auto_reads << " vs unbuffered=" << unbuffered_reads;
        (void)auto_reads;

        // 3. Explicit readahead_size = 64 KiB activates immediately from block 0.
        raw_file->ResetCalls();
        TableReadOptions explicit_ra;
        explicit_ra.fill_cache = false;
        explicit_ra.readahead_size = 64 * 1024;
        {
            Table::Iterator it(**tbl, explicit_ra);
            ASSERT_TRUE(it.SeekToFirst().has_value());
            std::size_t n = 0;
            while (it.valid()) {
                ++n;
                ASSERT_TRUE(it.Next().has_value());
            }
            EXPECT_EQ(n, 400U);
        }
        EXPECT_LE(raw_file->read_calls(), 3U);

        // 4. Readahead I/O failure clears buffer and returns Io error.
        {
            Table::Iterator it(**tbl, explicit_ra);
            raw_file->SetFailReads(true);
            EXPECT_FALSE(it.SeekToFirst().has_value());
            raw_file->SetFailReads(false);
        }

        // 5. Corrupt byte inside readahead window is caught by always-verify CRC32C!
        {
            std::vector<std::byte> corrupt = raw;
            corrupt[10] ^= std::byte{0xff};
            auto ctbl = Table::Open(std::make_unique<InstrumentedRandomAccessFile>(corrupt, false),
                                    corrupt.size(), icmp, TableOptions{});
            ASSERT_TRUE(ctbl.has_value());
            Table::Iterator it(**ctbl, explicit_ra);
            EXPECT_FALSE(it.SeekToFirst().has_value());
        }

        // 6. Mapped file (TryReadView succeeds) bypasses readahead & catches corrupt CRC cleanly.
        {
            std::vector<std::byte> corrupt = raw;
            corrupt[10] ^= std::byte{0xff};
            auto mtbl = Table::Open(std::make_unique<InstrumentedRandomAccessFile>(corrupt, true),
                                    corrupt.size(), icmp, TableOptions{});
            ASSERT_TRUE(mtbl.has_value());
            Table::Iterator it(**mtbl, auto_ra);
            EXPECT_FALSE(it.SeekToFirst().has_value());
        }
    }
}

TEST(MergingIteratorHeapTest, ThirtyTwoChildrenForwardReverseTurnsAndTieBreaking) {
    const InternalKeyComparator icmp(BytewiseComparator());
    constexpr std::size_t kChildren = 32;
    constexpr std::size_t kPerChild = 25;

    std::vector<std::unique_ptr<InternalIterator>> children;
    std::vector<std::pair<std::string, std::string>> expected;
    children.reserve(kChildren);

    for (std::size_t c = 0; c < kChildren; ++c) {
        std::vector<test_support::ScriptedEntry> entries;
        for (std::size_t j = 0; j < kPerChild; ++j) {
            const std::size_t logical = j * kChildren + ((c * 7) % kChildren);
            const std::string uk = MakeKey("h:", logical);
            const SequenceNumber seq = 1000 - c;
            const auto ik = InternalKey::Create(AsBytes(uk), seq, ValueKind::Value);
            ASSERT_TRUE(ik.has_value());
            const std::string val = "c" + std::to_string(c) + "_j" + std::to_string(j);
            entries.push_back({.key = CopyBytes(ik->encoded()), .value = CopyBytes(AsBytes(val))});
            expected.emplace_back(BytesToString(ik->encoded()), val);
        }
        // Also add an identical internal key shared by children 0 and 15 to test tie-breaking!
        if (c == 0 || c == 15) {
            const auto shared_ik = InternalKey::Create(AsBytes("h:999999"), 500, ValueKind::Value);
            ASSERT_TRUE(shared_ik.has_value());
            const std::string val = c == 0 ? "first_child" : "later_child";
            entries.push_back(
                {.key = CopyBytes(shared_ik->encoded()), .value = CopyBytes(AsBytes(val))});
            expected.emplace_back(BytesToString(shared_ik->encoded()), val);
        }
        std::ranges::sort(entries, [&](const auto& a, const auto& b) {
            return icmp.Compare(a.key, b.key) < 0;
        });
        children.push_back(std::make_unique<test_support::ScriptedIterator>(
            icmp, std::move(entries), std::make_shared<test_support::MoveScript>()));
    }

    std::ranges::stable_sort(expected, [&](const auto& a, const auto& b) {
        return icmp.Compare(AsBytes(a.first), AsBytes(b.first)) < 0;
    });

    auto merged = NewMergingIterator(icmp, std::move(children));

    // Full forward scan matches exact sorted order (with lower-index tie-breaking).
    ASSERT_TRUE(merged->SeekToFirst().has_value());
    std::vector<std::pair<std::string, std::string>> forward_actual;
    while (merged->valid()) {
        forward_actual.emplace_back(BytesToString(merged->key()), BytesToString(merged->value()));
        ASSERT_TRUE(merged->Next().has_value());
    }
    EXPECT_EQ(forward_actual, expected);

    // Full reverse scan matches exact reverse sorted order (higher-index wins ties first).
    ASSERT_TRUE(merged->SeekToLast().has_value());
    std::vector<std::pair<std::string, std::string>> reverse_actual;
    while (merged->valid()) {
        reverse_actual.emplace_back(BytesToString(merged->key()), BytesToString(merged->value()));
        ASSERT_TRUE(merged->Prev().has_value());
    }
    std::ranges::reverse(reverse_actual);
    EXPECT_EQ(reverse_actual, expected);

    // Mid-stream Seek + direction reversals (Next -> Prev -> Prev -> Next).
    const std::size_t mid = expected.size() / 2;
    ASSERT_TRUE(merged->Seek(AsBytes(expected[mid].first)).has_value());
    ASSERT_TRUE(merged->valid());
    EXPECT_EQ(BytesToString(merged->key()), expected[mid].first);
    ASSERT_TRUE(merged->Next().has_value());
    EXPECT_EQ(BytesToString(merged->key()), expected[mid + 1].first);
    ASSERT_TRUE(merged->Prev().has_value());
    EXPECT_EQ(BytesToString(merged->key()), expected[mid].first);
    ASSERT_TRUE(merged->Prev().has_value());
    EXPECT_EQ(BytesToString(merged->key()), expected[mid - 1].first);
    ASSERT_TRUE(merged->Next().has_value());
    EXPECT_EQ(BytesToString(merged->key()), expected[mid].first);
}

}  // namespace
}  // namespace modern_leveldb
