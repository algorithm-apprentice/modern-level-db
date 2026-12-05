#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/block_cache.h"
#include "modern_leveldb/db.h"
#include "modern_leveldb/options.h"
#include "support/memory_file_system.h"
#include "table/block_builder.h"
#include "table/block_cache.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/full_filter.h"
#include "table/ribbon_filter.h"
#include "table/table.h"
#include "table/table_builder.h"

namespace modern_leveldb {
namespace {

std::string MakeKey(const char* prefix, std::size_t index) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s%06zu", prefix, index);
    return std::string(buf);
}

class CountingRandomAccessFile final : public RandomAccessFile {
public:
    explicit CountingRandomAccessFile(std::vector<std::byte> data, bool allow_view = false)
        : data_(std::move(data)), allow_view_(allow_view) {}

    [[nodiscard]] Result<std::size_t> Read(std::uint64_t offset,
                                           MutableByteView output) const override {
        const std::size_t idx = read_calls_.fetch_add(1, std::memory_order_relaxed);
        if (fail_all_.load(std::memory_order_relaxed) ||
            (fail_at_.load(std::memory_order_relaxed) == static_cast<std::int64_t>(idx))) {
            return std::unexpected(Error::Io("injected partitioned read error"));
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
    void SetFailAll(bool fail) noexcept { fail_all_.store(fail, std::memory_order_relaxed); }
    void SetFailAt(std::int64_t index) noexcept { fail_at_.store(index, std::memory_order_relaxed); }
    std::vector<std::byte>& mutable_data() noexcept { return data_; }

private:
    std::vector<std::byte> data_;
    bool allow_view_;
    mutable std::atomic<std::size_t> read_calls_{0};
    std::atomic<bool> fail_all_{false};
    std::atomic<std::int64_t> fail_at_{-1};
};

struct RawTableAssembly {
    std::vector<std::byte> data;

    BlockHandle AddBlock(ByteView payload, BlockCompression comp = BlockCompression::None) {
        const BlockHandle h{.offset = data.size(), .size = payload.size()};
        data.insert(data.end(), payload.begin(), payload.end());
        const auto tr = EncodeBlockTrailer(payload, comp);
        data.insert(data.end(), tr.begin(), tr.end());
        return h;
    }

    std::vector<std::byte> Finish(BlockHandle metaindex, BlockHandle index) {
        const auto footer = EncodeFooter({.metaindex = metaindex, .index = index});
        data.insert(data.end(), footer.begin(), footer.end());
        return std::move(data);
    }
};

std::vector<std::byte> EncodeHandle(BlockHandle h) {
    std::vector<std::byte> out;
    AppendBlockHandle(out, h);
    return out;
}

std::vector<std::byte> BuildPartitionedTable(const InternalKeyComparator& icmp,
                                             std::size_t num_keys,
                                             std::optional<BloomFilterPolicy> policy,
                                             FilterLayout layout, std::size_t metadata_block_size,
                                             bool include_duplicates = true) {
    test_support::MemoryFileSystem fs;
    const std::filesystem::path path("part.ldb");
    auto wf = fs.OpenWritable(path);
    EXPECT_TRUE(wf.has_value());

    TableBuilderOptions bopts;
    bopts.block_size = 256;
    bopts.restart_interval = 4;
    bopts.filter_policy = policy;
    bopts.filter_layout = layout;
    bopts.partition_filters_and_index = true;
    bopts.metadata_block_size = metadata_block_size;

    TableBuilder builder(std::move(*wf), icmp, bopts);
    for (std::size_t i = 0; i < num_keys; ++i) {
        const std::string key = MakeKey("k:", i * 2U);
        const std::string val = "v:" + std::to_string(i) + ":" + std::string(40, 'p');
        const auto ik = InternalKey::Create(AsBytes(key), 1000U + i * 2U, ValueKind::Value).value();
        EXPECT_TRUE(builder.Add(ik.encoded(), AsBytes(val)).has_value());
        if (include_duplicates && (i % 13U == 0U)) {
            const auto old_ik =
                InternalKey::Create(AsBytes(key), 500U + i, ValueKind::Value).value();
            EXPECT_TRUE(builder.Add(old_ik.encoded(), AsBytes("old")).has_value());
        }
    }
    EXPECT_TRUE(builder.Finish().has_value());
    return *fs.Contents(path);
}

void FloodBlockCache(BlockCache& cache, std::uint64_t flood_id, std::uint64_t begin,
                     std::uint64_t end) {
    for (std::uint64_t k = begin; k < end; ++k) {
        std::array<std::byte, 16> fk{};
        EncodeFixed64(std::span(fk).first<8>(), flood_id);
        EncodeFixed64(std::span(fk).last<8>(), k);
        auto dummy = std::make_unique<const Block>(
            Block::CreateRaw(BlockContents::Owned(std::vector<std::byte>(4096, std::byte{0}))));
        static_cast<void>(cache.InsertFixed(BlockCache::FixedKey(fk), std::move(dummy), 4096));
    }
}

TEST(PartitionedTableTest, RoundTripsTwoLevelIndexAndPartitionedFiltersAcrossLayoutsAndCacheModes) {
    const InternalKeyComparator icmp(BytewiseComparator());
    constexpr std::size_t kNumKeys = 600;

    struct Case {
        std::optional<BloomFilterPolicy> policy;
        FilterLayout layout;
        bool expect_part_filter;
    };
    const std::array<Case, 4> cases{{
        {BloomFilterPolicy(10), FilterLayout::Ribbon, true},
        {BloomFilterPolicy(10), FilterLayout::FullTable, true},
        {BloomFilterPolicy(10), FilterLayout::BlockBased, false},
        {std::nullopt, FilterLayout::FullTable, false},
    }};

    for (std::size_t ci = 0; ci < cases.size(); ++ci) {
        const Case& tc = cases[ci];
        SCOPED_TRACE(ci);
        const std::vector<std::byte> raw =
            BuildPartitionedTable(icmp, kNumKeys, tc.policy, tc.layout, /*metadata_block_size=*/256);

        for (const int mode : {0, 1, 2, 3}) {
            SCOPED_TRACE(mode);
            // mode 0: BlockCache + inline top/filter index
            // mode 1: BlockCache + cache_index_and_filter_blocks=true (with eviction reload)
            // mode 2: block_cache=nullptr (uncached demand reads)
            // mode 3: allow_view=true (mmap zero-copy borrowed blocks)
            BlockCache cache(64 * 1024);
            auto file = std::make_unique<CountingRandomAccessFile>(raw, /*allow_view=*/mode == 3);
            const auto* raw_file = file.get();

            TableOptions topts;
            topts.filter_policy = tc.policy;
            topts.block_cache = (mode == 2) ? nullptr : &cache;
            topts.cache_index_and_filter_blocks = (mode == 1);
            topts.load_partitioned_index = true;

            auto opened = Table::Open(std::move(file), raw.size(), icmp, topts);
            ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
            const Table& tbl = **opened;
            EXPECT_TRUE(tbl.has_two_level_index());
            EXPECT_EQ(tbl.has_partitioned_filter(), tc.expect_part_filter);

            // O(1) Table::Open read bound: reads ONLY footer + top index + metaindex
            // (+ filter index when filtered) — NEVER loads any leaf index or leaf filter partition!
            if (mode != 3) {
                EXPECT_LE(raw_file->read_calls(), tc.policy.has_value() ? 4U : 3U);
            }

            // 1. Get() across present keys, missing gap keys, and past-end key.
            std::vector<std::byte> val;
            for (std::size_t i = 0; i < kNumKeys; i += 7) {
                const std::string k = MakeKey("k:", i * 2U);
                const std::string expected = "v:" + std::to_string(i) + ":" + std::string(40, 'p');
                const LookupKey lk = LookupKey::Create(AsBytes(k), 5000U).value();
                auto res = tbl.Get(lk, val);
                ASSERT_TRUE(res.has_value()) << res.error().ToString();
                EXPECT_EQ(*res, TableLookupKind::Value);
                EXPECT_EQ(AsStringView(val), expected);
            }
            // Absent key between existing keys and strictly past max key.
            {
                const LookupKey gap = LookupKey::Create(AsBytes(MakeKey("k:", 3U)), 5000U).value();
                EXPECT_EQ(tbl.Get(gap, val).value(), TableLookupKind::Missing);
                const LookupKey past = LookupKey::Create(AsBytes("z:999999"), 5000U).value();
                EXPECT_EQ(tbl.Get(past, val).value(), TableLookupKind::Missing);
            }

            // 2. Sorted MultiGet spanning multiple filter partitions, leaf index partitions,
            //    and data blocks (including duplicates, gaps, and past-end keys).
            {
                std::vector<LookupKey> lkeys;
                std::vector<std::vector<std::byte>> values;
                std::vector<TableLookupKind> expected_kinds;
                for (std::size_t i = 0; i < kNumKeys; i += 5) {
                    lkeys.push_back(LookupKey::Create(AsBytes(MakeKey("k:", i * 2U)), 5000U).value());
                    expected_kinds.push_back(TableLookupKind::Value);
                    lkeys.push_back(
                        LookupKey::Create(AsBytes(MakeKey("k:", i * 2U + 1U)), 5000U).value());
                    expected_kinds.push_back(TableLookupKind::Missing);
                }
                lkeys.push_back(LookupKey::Create(AsBytes("z:000001"), 5000U).value());
                expected_kinds.push_back(TableLookupKind::Missing);
                lkeys.push_back(LookupKey::Create(AsBytes("z:000002"), 5000U).value());
                expected_kinds.push_back(TableLookupKind::Missing);

                values.resize(lkeys.size());
                std::vector<TableMultiGetItem> items(lkeys.size());
                for (std::size_t i = 0; i < lkeys.size(); ++i) {
                    items[i] = {.key = &lkeys[i], .value = &values[i]};
                }
                tbl.MultiGet(items);
                for (std::size_t i = 0; i < items.size(); ++i) {
                    ASSERT_TRUE(items[i].result.has_value()) << items[i].result.error().ToString();
                    EXPECT_EQ(*items[i].result, expected_kinds[i]) << "item=" << i;
                }
            }

            // 3. ApproximateOffsetOf across partitions is monotonic and returns blocks_end past end.
            {
                std::uint64_t prev_off = 0;
                for (std::size_t i = 0; i < kNumKeys; i += 25) {
                    const auto ik =
                        InternalKey::Create(AsBytes(MakeKey("k:", i * 2U)), 5000U, ValueKind::Value)
                            .value();
                    auto off = tbl.ApproximateOffsetOf(ik.encoded());
                    ASSERT_TRUE(off.has_value());
                    EXPECT_GE(*off, prev_off);
                    prev_off = *off;
                }
                const auto past_ik =
                    InternalKey::Create(AsBytes("z:999999"), 5000U, ValueKind::Value).value();
                auto end_off = tbl.ApproximateOffsetOf(past_ik.encoded());
                ASSERT_TRUE(end_off.has_value());
                EXPECT_EQ(*end_off, raw.size() - FooterSize);
            }

            // 4. Table::Iterator full forward scan, full reverse scan, and Seek across partitions.
            {
                Table::Iterator it(tbl);
                ASSERT_TRUE(it.SeekToFirst().has_value());
                std::vector<std::string> forward_keys;
                while (it.valid()) {
                    const auto parsed = ParseInternalKey(it.key()).value();
                    forward_keys.emplace_back(AsStringView(parsed.user_key));
                    ASSERT_TRUE(it.Next().has_value());
                }
                EXPECT_GT(forward_keys.size(), kNumKeys);  // includes duplicates

                ASSERT_TRUE(it.SeekToLast().has_value());
                std::vector<std::string> reverse_keys;
                while (it.valid()) {
                    const auto parsed = ParseInternalKey(it.key()).value();
                    reverse_keys.emplace_back(AsStringView(parsed.user_key));
                    ASSERT_TRUE(it.Prev().has_value());
                }
                std::ranges::reverse(reverse_keys);
                EXPECT_EQ(reverse_keys, forward_keys);

                // Seek to start, middle, gap (crossing data/leaf boundary), same leaf, and past end.
                for (std::size_t probe : {0ULL, 1ULL, 100ULL, 101ULL, 599ULL}) {
                    const auto target =
                        InternalKey::Create(AsBytes(MakeKey("k:", probe * 2U + (probe % 2U))),
                                            5000U, ValueKind::Value)
                            .value();
                    ASSERT_TRUE(it.Seek(target.encoded()).has_value());
                    if (probe == 599ULL) {
                        EXPECT_FALSE(it.valid());
                    } else {
                        ASSERT_TRUE(it.valid());
                    }
                }
                const auto past_target =
                    InternalKey::Create(AsBytes("z:999999"), 5000U, ValueKind::Value).value();
                ASSERT_TRUE(it.Seek(past_target.encoded()).has_value());
                EXPECT_FALSE(it.valid());
            }

            // 5. Mode 1 (cache_index_and_filter_blocks=true): evict cached top index & filter
            //    index and reload with both fill_cache=false and fill_cache=true.
            if (mode == 1) {
                const std::uint64_t flood_id = cache.NewId();
                FloodBlockCache(cache, flood_id, 0, 64);
                TableReadOptions no_fill;
                no_fill.fill_cache = false;
                const LookupKey lk = LookupKey::Create(AsBytes(MakeKey("k:", 20U)), 5000U).value();
                EXPECT_EQ(tbl.Get(lk, val, no_fill).value(), TableLookupKind::Value);
                EXPECT_EQ(tbl.Get(lk, val).value(), TableLookupKind::Value);
            }
        }
    }
}

TEST(PartitionedTableTest, CoversEmptyTableBuilderErrorsCorruptMetadataAndDemandReloadErrors) {
    const InternalKeyComparator icmp(BytewiseComparator());

    // 1. Empty table with partition_filters_and_index=true (Ribbon & FullTable) stays valid.
    for (const FilterLayout layout : {FilterLayout::Ribbon, FilterLayout::FullTable}) {
        const std::vector<std::byte> raw = BuildPartitionedTable(
            icmp, /*num_keys=*/0, BloomFilterPolicy(10), layout, /*metadata_block_size=*/256);
        TableOptions topts;
        topts.filter_policy = BloomFilterPolicy(10);
        topts.load_partitioned_index = true;
        auto opened = Table::Open(std::make_unique<CountingRandomAccessFile>(raw), raw.size(), icmp,
                                  topts);
        ASSERT_TRUE(opened.has_value());
        EXPECT_FALSE((*opened)->has_two_level_index());
        EXPECT_TRUE((*opened)->has_partitioned_filter());
        std::vector<std::byte> val;
        const LookupKey lk = LookupKey::Create(AsBytes("k:000000"), 100U).value();
        EXPECT_EQ((*opened)->Get(lk, val).value(), TableLookupKind::Missing);
        Table::Iterator it(**opened);
        ASSERT_TRUE(it.SeekToFirst().has_value());
        EXPECT_FALSE(it.valid());
    }

    // 2. TableBuilder append failure at EVERY block boundary across Ribbon and FullTable
    //    (covers FlushIndexPartition, FlushFilterPartition, and AddFilterIndexEntry errors)
    //    plus exact final-entry index partition boundary (covering empty-flush guard).
    for (const FilterLayout layout : {FilterLayout::Ribbon, FilterLayout::FullTable}) {
        // Count exact appends on a compact 120-key build with bits_per_key=30 so
        // partition_filter_key_limit_ <= 95 and multiple filter+index partitions flush!
        auto run_failing_build = [&](std::size_t fail_after, std::size_t& out_appends) -> bool {
            class CountingFailingWritable final : public WritableFile {
            public:
                CountingFailingWritable(std::size_t limit, std::size_t& count)
                    : limit_(limit), count_(count) {}
                Status Append(ByteView) override {
                    if (count_++ >= limit_) {
                        return std::unexpected(Error::Io("injected append failure"));
                    }
                    return {};
                }
                Status Flush() override { return {}; }
                Status Sync() override { return {}; }
                Status Close() override { return {}; }

            private:
                std::size_t limit_;
                std::size_t& count_;
            };

            out_appends = 0;
            TableBuilderOptions bopts;
            bopts.block_size = 64;
            bopts.filter_policy = BloomFilterPolicy(30);
            bopts.filter_layout = layout;
            bopts.partition_filters_and_index = true;
            bopts.metadata_block_size = 256;
            TableBuilder builder(std::make_unique<CountingFailingWritable>(fail_after, out_appends),
                                 icmp, bopts);
            for (std::size_t i = 0; i < 120; ++i) {
                const auto ik =
                    InternalKey::Create(AsBytes(MakeKey("e:", i)), 100U + i, ValueKind::Value)
                        .value();
                if (!builder.Add(ik.encoded(), AsBytes(std::string(24, 'x'))).has_value()) {
                    static_cast<void>(builder.Finish());
                    return false;
                }
            }
            return builder.Finish().has_value();
        };

        std::size_t total_appends = 0;
        ASSERT_TRUE(run_failing_build(100'000U, total_appends));
        for (std::size_t fail_at = 0; fail_at < total_appends; fail_at += 2U) {
            std::size_t used = 0;
            EXPECT_FALSE(run_failing_build(fail_at, used)) << "fail_at=" << fail_at;
        }
    }
    // Sweep key counts so AddFinalIndexEntry() flushes index_block_ directly, causing
    // WriteIndex()'s trailing FlushIndexPartition() to observe index_block_.empty() == true.
    for (std::size_t n = 1; n <= 40; ++n) {
        const std::vector<std::byte> raw = BuildPartitionedTable(
            icmp, n, std::nullopt, FilterLayout::FullTable, /*metadata_block_size=*/256,
            /*include_duplicates=*/false);
        TableOptions topts;
        topts.load_partitioned_index = true;
        ASSERT_TRUE(Table::Open(std::make_unique<CountingRandomAccessFile>(raw), raw.size(), icmp,
                                topts)
                        .has_value());
    }

    // 3. Handcrafted Table::Open corruption cases for TwoLevelIndexMetaKey and
    //    PartRibbon1 / PartBloom1 filter-index validation.
    {
        auto open_crafted = [&](std::vector<std::pair<std::string, std::vector<std::byte>>> meta_kvs,
                                std::optional<BloomFilterPolicy> policy,
                                BlockHandle custom_index = {}, bool has_custom_index = false,
                                RawTableAssembly* prebuilt = nullptr) {
            RawTableAssembly local;
            RawTableAssembly& asm_ref = prebuilt != nullptr ? *prebuilt : local;
            BlockBuilder meta(1);
            for (const auto& [k, v] : meta_kvs) {
                meta.Add(AsBytes(k), v);
            }
            const BlockHandle meta_h = asm_ref.AddBlock(meta.Finish());
            BlockHandle idx_h = custom_index;
            if (!has_custom_index) {
                BlockBuilder idx(1);
                idx_h = asm_ref.AddBlock(idx.Finish());
            }
            std::vector<std::byte> bytes = asm_ref.Finish(meta_h, idx_h);
            TableOptions topts;
            topts.filter_policy = policy;
            topts.load_partitioned_index = true;
            return Table::Open(std::make_unique<CountingRandomAccessFile>(std::move(bytes)),
                               bytes.size(), icmp, topts);
        };

        // Bad modern_leveldb.index_type value.
        EXPECT_FALSE(open_crafted({{std::string(TwoLevelIndexMetaKey),
                                    {std::byte{'b'}, std::byte{'a'}, std::byte{'d'}}}},
                                  std::nullopt)
                         .has_value());

        // Malformed PartRibbon1 / PartBloom1 handle varint in metaindex.
        EXPECT_FALSE(open_crafted({{std::string(PartitionedRibbonMetaKey), {std::byte{0x80}}}},
                                  BloomFilterPolicy(10))
                         .has_value());
        EXPECT_FALSE(open_crafted({{std::string(PartitionedFullFilterMetaKey), {std::byte{0x80}}}},
                                  BloomFilterPolicy(10))
                         .has_value());

        // Out-of-bounds filter index block handle.
        EXPECT_FALSE(
            open_crafted({{std::string(PartitionedRibbonMetaKey),
                           EncodeHandle({.offset = 9999, .size = 16})}},
                         BloomFilterPolicy(10))
                .has_value());

        // Corrupt filter_index entries: non-handle, trailing byte, out-of-bounds, overlapping, bad Ribbon/Bloom size.
        {
            RawTableAssembly a;
            BlockBuilder fi(1);
            fi.Add(AsBytes("a"), std::array<std::byte, 1>{std::byte{0x80}});
            const BlockHandle fih = a.AddBlock(fi.Finish());
            EXPECT_FALSE(open_crafted({{std::string(PartitionedRibbonMetaKey), EncodeHandle(fih)}},
                                      BloomFilterPolicy(10), {}, false, &a)
                             .has_value());
        }
        {
            RawTableAssembly a;
            const BlockHandle p0 = a.AddBlock(std::vector<std::byte>(24, std::byte{0}));
            auto with_trailing = EncodeHandle(p0);
            with_trailing.push_back(std::byte{0x00});
            BlockBuilder fi(1);
            fi.Add(AsBytes("a"), with_trailing);
            const BlockHandle fih = a.AddBlock(fi.Finish());
            EXPECT_FALSE(open_crafted({{std::string(PartitionedRibbonMetaKey), EncodeHandle(fih)}},
                                      BloomFilterPolicy(10), {}, false, &a)
                             .has_value());
        }
        {
            RawTableAssembly a;
            BlockBuilder fi(1);
            fi.Add(AsBytes("a"), EncodeHandle({.offset = 99999, .size = 24}));
            const BlockHandle fih = a.AddBlock(fi.Finish());
            EXPECT_FALSE(open_crafted({{std::string(PartitionedRibbonMetaKey), EncodeHandle(fih)}},
                                      BloomFilterPolicy(10), {}, false, &a)
                             .has_value());
        }
        {
            RawTableAssembly a;
            const BlockHandle p0 = a.AddBlock(std::vector<std::byte>(24, std::byte{0}));
            BlockBuilder fi(1);
            fi.Add(AsBytes("a"), EncodeHandle(p0));
            fi.Add(AsBytes("b"), EncodeHandle(p0));  // overlapping offset!
            const BlockHandle fih = a.AddBlock(fi.Finish());
            EXPECT_FALSE(open_crafted({{std::string(PartitionedRibbonMetaKey), EncodeHandle(fih)}},
                                      BloomFilterPolicy(10), {}, false, &a)
                             .has_value());
        }
        {
            RawTableAssembly a;
            const BlockHandle bad_sz = a.AddBlock(std::vector<std::byte>(12, std::byte{0}));
            BlockBuilder fi(1);
            fi.Add(AsBytes("a"), EncodeHandle(bad_sz));
            const BlockHandle fih = a.AddBlock(fi.Finish());
            EXPECT_FALSE(open_crafted({{std::string(PartitionedRibbonMetaKey), EncodeHandle(fih)}},
                                      BloomFilterPolicy(10), {}, false, &a)
                             .has_value());
        }
        {
            RawTableAssembly a;
            const BlockHandle bad_sz = a.AddBlock(std::vector<std::byte>(24, std::byte{0}));
            BlockBuilder fi(1);
            fi.Add(AsBytes("a"), EncodeHandle(bad_sz));
            const BlockHandle fih = a.AddBlock(fi.Finish());
            EXPECT_FALSE(
                open_crafted({{std::string(PartitionedFullFilterMetaKey), EncodeHandle(fih)}},
                             BloomFilterPolicy(10), {}, false, &a)
                    .has_value());
        }
    }

    // 4. Demand-load corruption & I/O error paths on leaf filter partitions, cached filter index,
    //    and leaf index partitions (empty leaf, corrupt leaf, I/O error, top separator > leaf last).
    {
        // 4a. Corrupt leaf Ribbon filter block (valid size=24, bad magic) & leaf FullFilter (size=80, bad magic).
        for (const bool is_ribbon : {true, false}) {
            RawTableAssembly a;
            const std::size_t sz = is_ribbon ? 24U : 80U;
            const BlockHandle bad_leaf_filter = a.AddBlock(std::vector<std::byte>(sz, std::byte{0x55}));
            BlockBuilder fi(1);
            fi.Add(AsBytes("z"), EncodeHandle(bad_leaf_filter));
            const BlockHandle fih = a.AddBlock(fi.Finish());
            BlockBuilder meta(1);
            meta.Add(AsBytes(is_ribbon ? PartitionedRibbonMetaKey : PartitionedFullFilterMetaKey),
                     EncodeHandle(fih));
            const BlockHandle meta_h = a.AddBlock(meta.Finish());
            BlockBuilder idx(1);
            const BlockHandle idx_h = a.AddBlock(idx.Finish());
            std::vector<std::byte> bytes = a.Finish(meta_h, idx_h);

            TableOptions topts;
            topts.filter_policy = BloomFilterPolicy(10);
            auto tbl = Table::Open(std::make_unique<CountingRandomAccessFile>(bytes), bytes.size(),
                                   icmp, topts);
            ASSERT_TRUE(tbl.has_value());
            std::vector<std::byte> val;
            const LookupKey lk = LookupKey::Create(AsBytes("a"), 10U).value();
            EXPECT_FALSE((*tbl)->Get(lk, val).has_value());
            std::array<TableMultiGetItem, 1> m_items{{{.key = &lk, .value = &val}}};
            (*tbl)->MultiGet(m_items);
            EXPECT_FALSE(m_items[0].result.has_value());
        }

        // 4b. Empty leaf index block + crafted two-level table where top separator > leaf last key.
        {
            RawTableAssembly a;

            BlockBuilder data_blk(1);
            const auto ik_a = InternalKey::Create(AsBytes("a"), 10, ValueKind::Value).value();
            data_blk.Add(ik_a.encoded(), AsBytes("va"));
            const BlockHandle data_h = a.AddBlock(data_blk.Finish());

            BlockBuilder leaf1(1);
            leaf1.Add(ik_a.encoded(), EncodeHandle(data_h));
            const BlockHandle leaf1_h = a.AddBlock(leaf1.Finish());

            BlockBuilder data_blk2(1);
            const auto ik_m = InternalKey::Create(AsBytes("m"), 10, ValueKind::Value).value();
            data_blk2.Add(ik_m.encoded(), AsBytes("vm"));
            const BlockHandle data2_h = a.AddBlock(data_blk2.Finish());

            BlockBuilder leaf2(1);
            leaf2.Add(ik_m.encoded(), EncodeHandle(data2_h));
            const BlockHandle leaf2_h = a.AddBlock(leaf2.Finish());

            // Top index: "d" -> leaf1 (whose last key is "a" < "c" < "d"!), "z" -> leaf2!
            BlockBuilder top(1);
            const auto ik_d = InternalKey::Create(AsBytes("d"), 10, ValueKind::Value).value();
            const auto ik_z = InternalKey::Create(AsBytes("z"), 10, ValueKind::Value).value();
            top.Add(ik_d.encoded(), EncodeHandle(leaf1_h));
            top.Add(ik_z.encoded(), EncodeHandle(leaf2_h));
            const BlockHandle top_h = a.AddBlock(top.Finish());

            BlockBuilder meta(1);
            meta.Add(AsBytes(TwoLevelIndexMetaKey), AsBytes(TwoLevelIndexMetaValue));
            const BlockHandle meta_h = a.AddBlock(meta.Finish());
            std::vector<std::byte> bytes = a.Finish(meta_h, top_h);

            TableOptions topts;
            topts.load_partitioned_index = true;
            auto tbl = Table::Open(std::make_unique<CountingRandomAccessFile>(bytes), bytes.size(),
                                   icmp, topts);
            ASSERT_TRUE(tbl.has_value());
            // Lookup "c" -> top lands on leaf1 ("d"), leaf1.Seek("c") is !valid!
            const LookupKey lk_c = LookupKey::Create(AsBytes("c"), 10U).value();
            std::vector<std::byte> val;
            EXPECT_EQ((*tbl)->Get(lk_c, val).value(), TableLookupKind::Missing);
            std::array<TableMultiGetItem, 1> m_items{{{.key = &lk_c, .value = &val}}};
            (*tbl)->MultiGet(m_items);
            EXPECT_EQ(m_items[0].result.value(), TableLookupKind::Missing);
            const auto off = (*tbl)->ApproximateOffsetOf(lk_c.internal_key());
            ASSERT_TRUE(off.has_value());
            EXPECT_EQ(*off, bytes.size() - FooterSize);
            // Iterator::Seek("c") advances across leaf1 (!valid) to leaf2 ("m")!
            Table::Iterator it(**tbl);
            ASSERT_TRUE(it.Seek(lk_c.internal_key()).has_value());
            ASSERT_TRUE(it.valid());
            EXPECT_EQ(AsStringView(ParseInternalKey(it.key()).value().user_key), "m");

            // Empty leaf index block returns Corruption.
            RawTableAssembly a2;
            const BlockHandle elh = a2.AddBlock(BlockBuilder(1).Finish());
            BlockBuilder top2(1);
            top2.Add(ik_d.encoded(), EncodeHandle(elh));
            const BlockHandle top2_h = a2.AddBlock(top2.Finish());
            BlockBuilder meta2(1);
            meta2.Add(AsBytes(TwoLevelIndexMetaKey), AsBytes(TwoLevelIndexMetaValue));
            const BlockHandle meta2_h = a2.AddBlock(meta2.Finish());
            std::vector<std::byte> bytes2 = a2.Finish(meta2_h, top2_h);
            auto tbl2 = Table::Open(std::make_unique<CountingRandomAccessFile>(bytes2),
                                    bytes2.size(), icmp, topts);
            ASSERT_TRUE(tbl2.has_value());
            EXPECT_FALSE((*tbl2)->Get(lk_c, val).has_value());
            EXPECT_FALSE((*tbl2)->ApproximateOffsetOf(lk_c.internal_key()).has_value());
            Table::Iterator it2(**tbl2);
            EXPECT_FALSE(it2.SeekToFirst().has_value());
            EXPECT_FALSE(it2.SeekToLast().has_value());
            EXPECT_FALSE(it2.Seek(lk_c.internal_key()).has_value());
        }

        // 4c. Eviction + I/O error on cached partitioned filter index, leaf filter, and leaf index!
        {
            const std::vector<std::byte> raw = BuildPartitionedTable(
                icmp, /*num_keys=*/300, BloomFilterPolicy(10), FilterLayout::Ribbon, 256);
            BlockCache cache(32 * 1024);
            auto file = std::make_unique<CountingRandomAccessFile>(raw);
            auto* raw_file = file.get();

            TableOptions topts;
            topts.filter_policy = BloomFilterPolicy(10);
            topts.block_cache = &cache;
            topts.cache_index_and_filter_blocks = true;
            topts.load_partitioned_index = true;
            auto tbl = Table::Open(std::move(file), raw.size(), icmp, topts);
            ASSERT_TRUE(tbl.has_value());

            // Evict cached filter index & top index -> fail all reads -> AcquirePartitionedFilterIndex fails.
            const std::uint64_t flood_id = cache.NewId();
            FloodBlockCache(cache, flood_id, 0, 64);
            raw_file->SetFailAll(true);
            std::vector<std::byte> val;
            const LookupKey lk = LookupKey::Create(AsBytes(MakeKey("k:", 20U)), 5000U).value();
            EXPECT_FALSE((*tbl)->Get(lk, val).has_value());
            raw_file->SetFailAll(false);

            // Reload filter index into cache, then fail leaf filter read!
            raw_file->ResetCalls();
            raw_file->SetFailAt(1);  // call 0 reloads filter index, call 1 fails leaf filter!
            EXPECT_FALSE((*tbl)->Get(lk, val).has_value());
            raw_file->SetFailAt(-1);

            // Now warm filter + top index, then fail leaf index read on Get, MultiGet,
            // ApproximateOffsetOf, Iterator::Next, Iterator::Prev, Iterator::Seek!
            FloodBlockCache(cache, flood_id, 64, 128);
            const LookupKey lk0 = LookupKey::Create(AsBytes(MakeKey("k:", 0U)), 5000U).value();
            EXPECT_EQ((*tbl)->Get(lk0, val).value(), TableLookupKind::Value);

            // Fail leaf index read for a key in a different cold partition on Get / MultiGet / ApproxOffset.
            const LookupKey lk_far = LookupKey::Create(AsBytes(MakeKey("k:", 500U)), 5000U).value();
            // Warm leaf filter for lk_far first via non-cached or fail right on leaf index:
            raw_file->ResetCalls();
            raw_file->SetFailAt(1);  // call 0 reads leaf filter, call 1 fails leaf index!
            EXPECT_FALSE((*tbl)->Get(lk_far, val).has_value());
            raw_file->SetFailAt(-1);

            // Same on MultiGet (leaf filter cached now, fail call 0 = leaf index!).
            raw_file->ResetCalls();
            raw_file->SetFailAt(0);
            std::array<TableMultiGetItem, 1> m_items{{{.key = &lk_far, .value = &val}}};
            (*tbl)->MultiGet(m_items);
            EXPECT_FALSE(m_items[0].result.has_value());
            raw_file->SetFailAt(-1);

            // Fail Next() & Prev() crossing into an uncached leaf index partition!
            Table::Iterator it(**tbl);
            ASSERT_TRUE(it.SeekToFirst().has_value());
            // Step forward while all reads fail once we cross to the second leaf index partition.
            raw_file->SetFailAll(true);
            bool saw_next_err = false;
            while (it.valid()) {
                if (!it.Next().has_value()) {
                    saw_next_err = true;
                    break;
                }
            }
            EXPECT_TRUE(saw_next_err);
            raw_file->SetFailAll(false);

            ASSERT_TRUE(it.SeekToLast().has_value());
            raw_file->SetFailAll(true);
            bool saw_prev_err = false;
            while (it.valid()) {
                if (!it.Prev().has_value()) {
                    saw_prev_err = true;
                    break;
                }
            }
            EXPECT_TRUE(saw_prev_err);
            raw_file->SetFailAll(false);
        }

        // 4d. Crafted table with top separator > leaf last key where next leaf fails to load on Seek().
        {
            RawTableAssembly a;
            BlockBuilder data_blk(1);
            const auto ik_a = InternalKey::Create(AsBytes("a"), 10, ValueKind::Value).value();
            data_blk.Add(ik_a.encoded(), AsBytes("va"));
            const BlockHandle data_h = a.AddBlock(data_blk.Finish());
            BlockBuilder leaf1(1);
            leaf1.Add(ik_a.encoded(), EncodeHandle(data_h));
            const BlockHandle leaf1_h = a.AddBlock(leaf1.Finish());
            const BlockHandle bad_leaf2_h = a.AddBlock(BlockBuilder(1).Finish());  // empty -> error!

            BlockBuilder top(1);
            const auto ik_d = InternalKey::Create(AsBytes("d"), 10, ValueKind::Value).value();
            const auto ik_z = InternalKey::Create(AsBytes("z"), 10, ValueKind::Value).value();
            top.Add(ik_d.encoded(), EncodeHandle(leaf1_h));
            top.Add(ik_z.encoded(), EncodeHandle(bad_leaf2_h));
            const BlockHandle top_h = a.AddBlock(top.Finish());

            BlockBuilder meta(1);
            meta.Add(AsBytes(TwoLevelIndexMetaKey), AsBytes(TwoLevelIndexMetaValue));
            const BlockHandle meta_h = a.AddBlock(meta.Finish());
            std::vector<std::byte> bytes = a.Finish(meta_h, top_h);

            TableOptions topts;
            topts.load_partitioned_index = true;
            auto tbl = Table::Open(std::make_unique<CountingRandomAccessFile>(bytes), bytes.size(),
                                   icmp, topts);
            ASSERT_TRUE(tbl.has_value());
            const LookupKey lk_c = LookupKey::Create(AsBytes("c"), 10U).value();
            Table::Iterator it(**tbl);
            EXPECT_FALSE(it.Seek(lk_c.internal_key()).has_value());
        }

        // 4e. Mapped (non-cacheable) partitioned filter with cache_index_and_filter_blocks=true
        //     stays inline, plus deterministic uncached leaf-index I/O failures on MultiGet,
        //     ReadLeafIndexBlock, Iterator::Seek spillover, Next(), and Prev().
        {
            const std::vector<std::byte> raw_ribbon = BuildPartitionedTable(
                icmp, /*num_keys=*/300, BloomFilterPolicy(10), FilterLayout::Ribbon, 256);
            BlockCache cache(64 * 1024);
            TableOptions mopts;
            mopts.filter_policy = BloomFilterPolicy(10);
            mopts.block_cache = &cache;
            mopts.cache_index_and_filter_blocks = true;
            mopts.load_partitioned_index = true;
            auto mapped = Table::Open(
                std::make_unique<CountingRandomAccessFile>(raw_ribbon, /*allow_view=*/true),
                raw_ribbon.size(), icmp, mopts);
            ASSERT_TRUE(mapped.has_value());
            EXPECT_TRUE((*mapped)->has_partitioned_filter());
            std::vector<std::byte> val;
            EXPECT_EQ((*mapped)
                          ->Get(LookupKey::Create(AsBytes(MakeKey("k:", 0U)), 5000U).value(), val)
                          .value(),
                      TableLookupKind::Value);

            // Uncached filterless two-level table with spaced keys so every data-block
            // separator strictly shortens (guaranteeing Seek() spillover across leaf boundaries),
            // deterministically failing ReadLeafIndexBlock across MultiGet, Next(), Prev(), and Seek().
            auto make_spaced_key = [](std::size_t idx) {
                std::string k = "s:";
                k.push_back(static_cast<char>('a' + 2U * ((idx / 64U) % 8U)));
                k.push_back(static_cast<char>('a' + 2U * ((idx / 8U) % 8U)));
                k.push_back(static_cast<char>('a' + 2U * (idx % 8U)));
                k += "_tail";
                return k;
            };
            std::vector<std::byte> raw_idx;
            {
                test_support::MemoryFileSystem fs;
                const std::filesystem::path p("spill.ldb");
                auto wf = fs.OpenWritable(p);
                ASSERT_TRUE(wf.has_value());
                TableBuilderOptions bopts;
                bopts.block_size = 256;
                bopts.restart_interval = 4;
                bopts.partition_filters_and_index = true;
                bopts.metadata_block_size = 256;
                TableBuilder builder(std::move(*wf), icmp, bopts);
                const std::string val_pad(40, 'p');
                for (std::size_t i = 0; i < 250; ++i) {
                    const auto ik = InternalKey::Create(AsBytes(make_spaced_key(i)), 1000U + i,
                                                        ValueKind::Value)
                                        .value();
                    ASSERT_TRUE(builder.Add(ik.encoded(), AsBytes(val_pad)).has_value());
                }
                ASSERT_TRUE(builder.Finish().has_value());
                raw_idx = *fs.Contents(p);
            }
            auto file = std::make_unique<CountingRandomAccessFile>(raw_idx);
            auto* raw_file = file.get();
            TableOptions topts;
            topts.load_partitioned_index = true;
            auto tbl = Table::Open(std::move(file), raw_idx.size(), icmp, topts);
            ASSERT_TRUE(tbl.has_value());

            // MultiGet leaf-index I/O failure.
            raw_file->SetFailAll(true);
            const LookupKey lk0 = LookupKey::Create(AsBytes(make_spaced_key(0U)), 5000U).value();
            std::array<TableMultiGetItem, 1> m_items{{{.key = &lk0, .value = &val}}};
            (*tbl)->MultiGet(m_items);
            EXPECT_FALSE(m_items[0].result.has_value());
            raw_file->SetFailAll(false);

            {
                Table::Iterator it(**tbl);
                ASSERT_TRUE(it.SeekToFirst().has_value());
                std::size_t advance_failures = 0;
                for (std::size_t step = 0; step < 249; ++step) {
                    const auto target =
                        InternalKey::Create(AsBytes(make_spaced_key(step)), 5000U,
                                            ValueKind::Value)
                            .value();
                    ASSERT_TRUE(it.Seek(target.encoded()).has_value());
                    ASSERT_TRUE(it.valid());
                    raw_file->SetFailAll(true);
                    if (!it.Next().has_value()) {
                        ++advance_failures;
                    }
                    raw_file->SetFailAll(false);
                }
                EXPECT_GT(advance_failures, 0U);

                std::size_t retreat_failures = 0;
                for (std::size_t step = 1; step < 250; ++step) {
                    const auto target =
                        InternalKey::Create(AsBytes(make_spaced_key(step)), 5000U,
                                            ValueKind::Value)
                            .value();
                    ASSERT_TRUE(it.Seek(target.encoded()).has_value());
                    ASSERT_TRUE(it.valid());
                    raw_file->SetFailAll(true);
                    if (!it.Prev().has_value()) {
                        ++retreat_failures;
                    }
                    raw_file->SetFailAll(false);
                }
                EXPECT_GT(retreat_failures, 0U);

                // Seek() spillover across leaf-index partition boundary: seek to the same user
                // key with seq=1 (strictly greater in InternalKey order than the stored entry
                // at seq>=1000, yet strictly less than the shortened separator key), failing
                // read #2 (read 0 = leaf 0, read 1 = data block, read 2 = leaf 1 in AdvanceIndex).
                std::size_t seek_spillover_failures = 0;
                for (std::size_t step = 0; step < 249; ++step) {
                    const auto gap_target =
                        InternalKey::Create(AsBytes(make_spaced_key(step)), 1U,
                                            ValueKind::Value)
                            .value();
                    Table::Iterator fresh(**tbl);
                    raw_file->ResetCalls();
                    raw_file->SetFailAt(2);
                    if (!fresh.Seek(gap_target.encoded()).has_value()) {
                        ++seek_spillover_failures;
                    }
                    raw_file->SetFailAt(-1);
                }
                EXPECT_GT(seek_spillover_failures, 0U);
            }
        }
    }
}

TEST(PartitionedTableTest, EndToEndDatabaseWithPartitionedIndexFilterReopenAndRepair) {
    for (const BloomFilterLayout layout :
         {BloomFilterLayout::Ribbon, BloomFilterLayout::FullTable}) {
        auto fs = std::make_shared<test_support::MemoryFileSystem>();
        const std::filesystem::path dir =
            layout == BloomFilterLayout::Ribbon ? "db-part-ribbon" : "db-part-bloom";
        Options opts;
        opts.create_if_missing = true;
        opts.file_system = fs;
        opts.block_size = 256;
        opts.bloom_bits_per_key = 10;
        opts.bloom_filter_layout = layout;
        opts.block_cache = CreateBlockCacheWithOptions(
                               {.capacity = 64 * 1024, .policy = BlockCachePolicy::Clock})
                               .value();
        opts.cache_index_and_filter_blocks = true;
        opts.partition_filters_and_index = true;
        opts.metadata_block_size = 256;
        opts.prefix_extractor = NewFixedPrefixExtractor(4);

        constexpr std::size_t kEntries = 400;
        {
            auto db_res = Database::Open(opts, dir);
            ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
            Database db = std::move(*db_res);
            for (std::size_t i = 0; i < kEntries; ++i) {
                ASSERT_TRUE(db.Put(AsBytes(MakeKey("p:", i)), AsBytes(std::string(48, 'q')))
                                .has_value());
            }
            ASSERT_TRUE(db.DeleteRange(AsBytes(MakeKey("p:", 100)), AsBytes(MakeKey("p:", 150)))
                            .has_value());
            ASSERT_TRUE(db.Flush().has_value());
            ASSERT_TRUE(db.CompactRange().has_value());

            // Verify Get, MultiGet, Iterator forward+reverse, and ApproximateSizes.
            for (std::size_t i = 0; i < kEntries; i += 11) {
                auto v = db.Get(AsBytes(MakeKey("p:", i)));
                ASSERT_TRUE(v.has_value());
                const bool deleted = (i >= 100 && i < 150);
                EXPECT_EQ(v->has_value(), !deleted) << "i=" << i;
            }
            EXPECT_FALSE(db.Get(AsBytes("p:999999")).value().has_value());

            ReadOptions ropts;
            ropts.readahead_size = 8 * 1024;
            auto it = db.NewIterator(ropts);
            ASSERT_TRUE(it.has_value());
            ASSERT_TRUE(it->SeekToFirst().has_value());
            std::size_t live = 0;
            while (it->valid()) {
                ++live;
                ASSERT_TRUE(it->Next().has_value());
            }
            EXPECT_EQ(live, kEntries - 50U);

            const std::string r_start = MakeKey("p:", 0);
            const std::string r_limit = MakeKey("p:", kEntries);
            const std::array<KeyRange, 1> ranges{
                {{.start = AsBytes(r_start), .limit = AsBytes(r_limit)}}};
            auto sizes = db.GetApproximateSizes(ranges);
            ASSERT_TRUE(sizes.has_value());
            EXPECT_GT((*sizes)[0], 0U);
            ASSERT_TRUE(db.Close().has_value());
        }

        // Reopen with partition_filters_and_index=false: readers auto-detect partitioned tables!
        opts.partition_filters_and_index = false;
        {
            auto db_res = Database::Open(opts, dir);
            ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
            Database db = std::move(*db_res);
            EXPECT_TRUE(db.Get(AsBytes(MakeKey("p:", 42))).value().has_value());
            EXPECT_FALSE(db.Get(AsBytes(MakeKey("p:", 125))).value().has_value());
            EXPECT_FALSE(db.Get(AsBytes("z:absent")).value().has_value());
            ASSERT_TRUE(db.Close().has_value());
        }

        // Offline RepairDatabase also reads and preserves partitioned SSTables cleanly!
        ASSERT_TRUE(RepairDatabase(opts, dir).has_value());
        {
            auto db_res = Database::Open(opts, dir);
            ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
            Database db = std::move(*db_res);
            EXPECT_TRUE(db.Get(AsBytes(MakeKey("p:", 42))).value().has_value());
            EXPECT_FALSE(db.Get(AsBytes(MakeKey("p:", 125))).value().has_value());
            ASSERT_TRUE(db.Close().has_value());
        }
    }
}

}  // namespace
}  // namespace modern_leveldb
