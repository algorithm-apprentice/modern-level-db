#include "format/range_tombstone.h"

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
#include <tuple>
#include <utility>
#include <vector>

#include "diagnostics/dump_file.h"
#include "engine/build_table.h"
#include "engine/compaction.h"
#include "engine/database.h"
#include "engine/db_iterator.h"
#include "engine/iterators.h"
#include "engine/table_cache.h"
#include "format/internal_key.h"
#include "format/write_batch.h"
#include "memory/memtable.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/db.h"
#include "modern_leveldb/write_batch.h"
#include "support/memory_file_system.h"
#include "table/block_builder.h"
#include "table/block_format.h"
#include "table/table.h"
#include "table/table_builder.h"
#include "wal/wal_io.h"

namespace modern_leveldb {
namespace {

RangeTombstone MakeTomb(std::string_view start, std::string_view end, SequenceNumber seq) {
    const ByteView s = AsBytes(start);
    const ByteView e = AsBytes(end);
    return {.start = std::vector<std::byte>(s.begin(), s.end()),
            .end = std::vector<std::byte>(e.begin(), e.end()),
            .sequence = seq};
}

std::string BytesToString(ByteView view) { return std::string(AsStringView(view)); }

std::vector<std::pair<std::string, std::string>> ScanAllForward(Database& db,
                                                                const ReadOptions& opts = {}) {
    auto it = db.NewIterator(opts);
    EXPECT_TRUE(it.has_value());
    std::vector<std::pair<std::string, std::string>> out;
    if (!it.has_value()) {
        return out;
    }
    EXPECT_TRUE(it->SeekToFirst().has_value());
    while (it->valid()) {
        out.emplace_back(BytesToString(it->key()), BytesToString(it->value()));
        EXPECT_TRUE(it->Next().has_value());
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> ScanAllReverse(Database& db,
                                                                const ReadOptions& opts = {}) {
    auto it = db.NewIterator(opts);
    EXPECT_TRUE(it.has_value());
    std::vector<std::pair<std::string, std::string>> out;
    if (!it.has_value()) {
        return out;
    }
    EXPECT_TRUE(it->SeekToLast().has_value());
    while (it->valid()) {
        out.emplace_back(BytesToString(it->key()), BytesToString(it->value()));
        EXPECT_TRUE(it->Prev().has_value());
    }
    return out;
}

TEST(RangeTombstoneTest, FragmentationMatchesOracleAcrossOverlappingNestedAndInvertedRanges) {
    const Comparator& cmp = BytewiseComparator();
    // Empty and inverted inputs yield an empty list.
    {
        const std::vector<RangeTombstone> invalid = {MakeTomb("z", "a", 10),
                                                     MakeTomb("m", "m", 20)};
        FragmentedRangeTombstoneList empty_list(invalid, cmp);
        EXPECT_TRUE(empty_list.empty());
        EXPECT_EQ(empty_list.fragment_count(), 0U);
        EXPECT_EQ(empty_list.MaxCoveringTombstoneSeq(AsBytes("m"), 100), 0U);
    }

    // Overlapping, nested, abutting-with-same-seq, and duplicate-seq tombstones.
    const std::vector<RangeTombstone> raw = {
        MakeTomb("", "b", 5),    MakeTomb("a", "f", 10), MakeTomb("c", "e", 20),
        MakeTomb("c", "e", 20),  MakeTomb("f", "h", 10), MakeTomb("j", "k", 30),
        MakeTomb("k", "m", 30),  MakeTomb("z", "a", 99),
    };
    FragmentedRangeTombstoneList list(raw, cmp);
    ASSERT_FALSE(list.empty());
    EXPECT_EQ(BytesToString(list.smallest_user_key()), "");
    EXPECT_EQ(BytesToString(list.largest_user_key()), "m");

    // Verify pairwise disjointness and descending sequences.
    for (std::size_t i = 0; i < list.fragment_count(); ++i) {
        EXPECT_LT(cmp.Compare(list.fragment_start(i), list.fragment_end(i)), 0);
        if (i > 0) {
            EXPECT_LE(cmp.Compare(list.fragment_end(i - 1), list.fragment_start(i)), 0);
        }
        const auto seqs = list.fragment_sequences(i);
        ASSERT_FALSE(seqs.empty());
        for (std::size_t s = 1; s < seqs.size(); ++s) {
            EXPECT_GT(seqs[s - 1], seqs[s]);
        }
    }

    // Verify exact agreement with brute-force oracle for every key & snapshot.
    const std::vector<std::string> probe_keys = {"",  "0", "a", "b", "c", "d", "e",
                                                 "f", "g", "h", "i", "j", "k", "l", "m", "n"};
    for (const std::string& key : probe_keys) {
        for (const SequenceNumber snap : {0U, 4U, 5U, 9U, 10U, 19U, 20U, 29U, 30U, 100U}) {
            SequenceNumber oracle = 0;
            for (const RangeTombstone& t : raw) {
                if (cmp.Compare(t.start, t.end) < 0 && cmp.Compare(t.start, AsBytes(key)) <= 0 &&
                    cmp.Compare(AsBytes(key), t.end) < 0 && t.sequence <= snap) {
                    oracle = std::max(oracle, t.sequence);
                }
            }
            EXPECT_EQ(list.MaxCoveringTombstoneSeq(AsBytes(key), snap), oracle)
                << "key=" << key << " snap=" << snap;
        }
    }

    // ClipToRange keeps > snapshot and optionally newest <= snapshot.
    const auto clipped_keep = list.ClipToRange(AsBytes("b"), AsBytes("g"), 15, true);
    ASSERT_FALSE(clipped_keep.empty());
    FragmentedRangeTombstoneList clipped_keep_list(clipped_keep, cmp);
    EXPECT_EQ(clipped_keep_list.MaxCoveringTombstoneSeq(AsBytes("a"), 100), 0U);
    EXPECT_EQ(clipped_keep_list.MaxCoveringTombstoneSeq(AsBytes("b"), 100), 10U);
    EXPECT_EQ(clipped_keep_list.MaxCoveringTombstoneSeq(AsBytes("c"), 100), 20U);
    EXPECT_EQ(clipped_keep_list.MaxCoveringTombstoneSeq(AsBytes("c"), 15), 10U);
    EXPECT_EQ(clipped_keep_list.MaxCoveringTombstoneSeq(AsBytes("g"), 100), 0U);

    const auto clipped_drop = list.ClipToRange(AsBytes("b"), AsBytes("g"), 15, false);
    FragmentedRangeTombstoneList clipped_drop_list(clipped_drop, cmp);
    EXPECT_EQ(clipped_drop_list.MaxCoveringTombstoneSeq(AsBytes("b"), 100), 0U);
    EXPECT_EQ(clipped_drop_list.MaxCoveringTombstoneSeq(AsBytes("c"), 100), 20U);
    EXPECT_EQ(clipped_drop_list.MaxCoveringTombstoneSeq(AsBytes("c"), 15), 0U);

    // RangeDelAggregator combines multiple lists and ignores empty/null lists.
    RangeDelAggregator agg;
    EXPECT_TRUE(agg.empty());
    agg.AddTombstones(nullptr);
    agg.AddTombstones(std::make_shared<FragmentedRangeTombstoneList>(
        std::vector<RangeTombstone>{}, cmp));
    EXPECT_TRUE(agg.empty());
    agg.AddTombstones(std::make_shared<FragmentedRangeTombstoneList>(
        std::vector<RangeTombstone>{MakeTomb("a", "d", 10)}, cmp));
    agg.AddTombstones(std::make_shared<FragmentedRangeTombstoneList>(
        std::vector<RangeTombstone>{MakeTomb("c", "f", 25)}, cmp));
    EXPECT_FALSE(agg.empty());
    EXPECT_EQ(agg.MaxCoveringTombstoneSeq(AsBytes("b"), 100), 10U);
    EXPECT_EQ(agg.MaxCoveringTombstoneSeq(AsBytes("c"), 100), 25U);
    EXPECT_TRUE(agg.IsCovered(AsBytes("c"), 20, 100));
    EXPECT_FALSE(agg.IsCovered(AsBytes("c"), 30, 100));
}

TEST(RangeTombstoneTest, WriteBatchMemTableTableAndDumpRoundTripRangeDeletions) {
    EncodedWriteBatch batch;
    batch.Put(AsBytes("a"), AsBytes("1"));
    batch.DeleteRange(AsBytes("b"), AsBytes("e"));
    batch.DeleteRange(AsBytes("z"), AsBytes("a"));  // inverted -> ignored in MemTable
    batch.SetSequence(10);

    auto reader = WriteBatchReader::Open(batch.encoded());
    ASSERT_TRUE(reader.has_value());
    EXPECT_EQ(reader->count(), 3U);

    MemTable memtable(BytewiseComparator());
    const auto e1 = reader->Next();
    const auto e2 = reader->Next();
    const auto e3 = reader->Next();
    ASSERT_TRUE(e1.has_value() && e2.has_value() && e3.has_value());
    EXPECT_EQ(e2->kind, ValueKind::RangeDeletion);
    EXPECT_EQ(BytesToString(e2->key), "b");
    EXPECT_EQ(BytesToString(e2->value), "e");

    memtable.Add(e1->sequence, e1->kind, e1->key, e1->value);
    memtable.Add(e2->sequence, e2->kind, e2->key, e2->value);
    memtable.AddConcurrent(e3->sequence, e3->kind, e3->key, e3->value);
    memtable.AddConcurrent(15, ValueKind::RangeDeletion, AsBytes("c"), AsBytes("f"));
    memtable.Add(14, ValueKind::Value, AsBytes("d"), AsBytes("old"));
    memtable.Add(16, ValueKind::Value, AsBytes("c"), AsBytes("newer"));

    EXPECT_TRUE(memtable.has_range_deletions());
    EXPECT_EQ(memtable.Lookup(LookupKey::CreateTrusted(AsBytes("d"), 20)).kind,
              MemTableLookupKind::Deletion);
    EXPECT_EQ(memtable.Lookup(LookupKey::CreateTrusted(AsBytes("d"), 14)).kind,
              MemTableLookupKind::Value);
    EXPECT_EQ(memtable.Lookup(LookupKey::CreateTrusted(AsBytes("c"), 20)).kind,
              MemTableLookupKind::Value);
    EXPECT_EQ(memtable.Lookup(LookupKey::CreateTrusted(AsBytes("b"), 20)).kind,
              MemTableLookupKind::Deletion);
    EXPECT_EQ(memtable.Lookup(LookupKey::CreateTrusted(AsBytes("z"), 20)).kind,
              MemTableLookupKind::Missing);

    // TableBuilder + Table roundtrip (including range-tombstone-only table,
    // Bloom filter + cached filter + MultiGet + corruption checks).
    test_support::MemoryFileSystem fs;
    const InternalKeyComparator icmp(BytewiseComparator());
    const std::filesystem::path dir("rdel-table");
    ASSERT_TRUE(fs.CreateDir(dir).has_value());

    // 1. Table with point entries + range deletions + FullBloom filter.
    {
        TableBuilderOptions bopts;
        bopts.filter_policy = BloomFilterPolicy(10);
        bopts.filter_layout = FilterLayout::FullTable;
        auto wf = fs.OpenWritable(dir / "000001.ldb");
        ASSERT_TRUE(wf.has_value());
        TableBuilder builder(std::move(*wf), icmp, bopts);
        EXPECT_FALSE(
            builder.AddRangeDeletion(AsBytes("a"), AsBytes("b"), MaxSequenceNumber + 1).has_value());
        ASSERT_TRUE(builder.AddRangeDeletion(AsBytes("z"), AsBytes("a"), 1).has_value());
        EXPECT_EQ(builder.range_deletion_count(), 0U);
        ASSERT_TRUE(builder
                        .Add(TakeTrusted(InternalKey::Create(AsBytes("a"), 10, ValueKind::Value))
                                 .encoded(),
                             AsBytes("va"))
                        .has_value());
        ASSERT_TRUE(builder
                        .Add(TakeTrusted(InternalKey::Create(AsBytes("c"), 10, ValueKind::Value))
                                 .encoded(),
                             AsBytes("vc_old"))
                        .has_value());
        ASSERT_TRUE(builder
                        .Add(TakeTrusted(InternalKey::Create(AsBytes("d"), 25, ValueKind::Value))
                                 .encoded(),
                             AsBytes("vd_new"))
                        .has_value());
        ASSERT_TRUE(builder.AddRangeDeletion(AsBytes("b"), AsBytes("e"), 20).has_value());
        ASSERT_TRUE(builder.AddRangeDeletion(AsBytes("b"), AsBytes("e"), 15).has_value());
        ASSERT_TRUE(builder.Finish().has_value());
        EXPECT_FALSE(builder.AddRangeDeletion(AsBytes("a"), AsBytes("b"), 1).has_value());

        const auto fsize = fs.FileSize(dir / "000001.ldb");
        ASSERT_TRUE(fsize.has_value());
        auto rf = fs.OpenRandomAccess(dir / "000001.ldb", *fsize);
        ASSERT_TRUE(rf.has_value());
        TableOptions topts;
        topts.filter_policy = BloomFilterPolicy(10);
        topts.load_range_deletions = true;
        auto table = Table::Open(std::move(*rf), *fsize, icmp, topts);
        ASSERT_TRUE(table.has_value());
        EXPECT_TRUE((*table)->has_range_deletions());

        std::vector<std::byte> val;
        // Covered by [b, e)@20 even though "b" misses Bloom filter!
        EXPECT_EQ(*(*table)->Get(LookupKey::CreateTrusted(AsBytes("b"), 30), val),
                  TableLookupKind::Deletion);
        // Covered point entry "c"@10 < 20.
        EXPECT_EQ(*(*table)->Get(LookupKey::CreateTrusted(AsBytes("c"), 30), val),
                  TableLookupKind::Deletion);
        // Snapshot 12 sees "c"@10 because 15 > 12!
        EXPECT_EQ(*(*table)->Get(LookupKey::CreateTrusted(AsBytes("c"), 12), val),
                  TableLookupKind::Value);
        EXPECT_EQ(BytesToString(val), "vc_old");
        // Newer point entry "d"@25 > 20 stays visible!
        EXPECT_EQ(*(*table)->Get(LookupKey::CreateTrusted(AsBytes("d"), 30), val),
                  TableLookupKind::Value);
        EXPECT_EQ(BytesToString(val), "vd_new");
        // Exclusive upper bound "e" is uncovered.
        EXPECT_EQ(*(*table)->Get(LookupKey::CreateTrusted(AsBytes("e"), 30), val),
                  TableLookupKind::Missing);

        // MultiGet over the same keys.
        const LookupKey k_b = LookupKey::CreateTrusted(AsBytes("b"), 30);
        const LookupKey k_c = LookupKey::CreateTrusted(AsBytes("c"), 30);
        const LookupKey k_d = LookupKey::CreateTrusted(AsBytes("d"), 30);
        const LookupKey k_e = LookupKey::CreateTrusted(AsBytes("e"), 30);
        std::vector<std::byte> vb, vc, vd, ve;
        std::array<TableMultiGetItem, 4> items = {{
            {.key = &k_b, .value = &vb},
            {.key = &k_c, .value = &vc},
            {.key = &k_d, .value = &vd},
            {.key = &k_e, .value = &ve},
        }};
        (*table)->MultiGet(items);
        EXPECT_EQ(*items[0].result, TableLookupKind::Deletion);
        EXPECT_EQ(*items[1].result, TableLookupKind::Deletion);
        EXPECT_EQ(*items[2].result, TableLookupKind::Value);
        EXPECT_EQ(*items[3].result, TableLookupKind::Missing);
    }

    // 2. Corrupt range_del block entries (non-RangeDeletion kind, malformed key, empty block).
    {
        auto write_custom_rdel = [&](const std::filesystem::path& path, ByteView rdel_key,
                                     ByteView rdel_val, bool add_entry) {
            auto wf = fs.OpenWritable(path);
            ASSERT_TRUE(wf.has_value());
            BlockBuilder rdel_block(1);
            if (add_entry) {
                rdel_block.Add(rdel_key, rdel_val);
            }
            const ByteView rdel_bytes = rdel_block.Finish();
            const BlockHandle rdel_handle{.offset = 0, .size = rdel_bytes.size()};
            ASSERT_TRUE((*wf)->Append(rdel_bytes).has_value());
            ASSERT_TRUE((*wf)->Append(EncodeBlockTrailer(rdel_bytes, BlockCompression::None)).has_value());

            BlockBuilder meta(1);
            std::vector<std::byte> enc_h;
            AppendBlockHandle(enc_h, rdel_handle);
            meta.Add(AsBytes(RangeDelMetaKey), enc_h);
            const ByteView meta_bytes = meta.Finish();
            const std::uint64_t meta_off = rdel_bytes.size() + BlockTrailerSize;
            const BlockHandle meta_handle{.offset = meta_off, .size = meta_bytes.size()};
            ASSERT_TRUE((*wf)->Append(meta_bytes).has_value());
            ASSERT_TRUE((*wf)->Append(EncodeBlockTrailer(meta_bytes, BlockCompression::None)).has_value());

            BlockBuilder idx(1);
            const ByteView idx_bytes = idx.Finish();
            const std::uint64_t idx_off = meta_off + meta_bytes.size() + BlockTrailerSize;
            const BlockHandle idx_handle{.offset = idx_off, .size = idx_bytes.size()};
            ASSERT_TRUE((*wf)->Append(idx_bytes).has_value());
            ASSERT_TRUE((*wf)->Append(EncodeBlockTrailer(idx_bytes, BlockCompression::None)).has_value());

            const auto footer = EncodeFooter({.metaindex = meta_handle, .index = idx_handle});
            ASSERT_TRUE((*wf)->Append(footer).has_value());
            ASSERT_TRUE((*wf)->Close().has_value());
        };

        // Bad kind (Value instead of RangeDeletion) -> Corruption.
        write_custom_rdel(dir / "bad_kind.ldb",
                          TakeTrusted(InternalKey::Create(AsBytes("a"), 1, ValueKind::Value))
                              .encoded(),
                          AsBytes("z"), true);
        {
            const auto sz = fs.FileSize(dir / "bad_kind.ldb");
            auto rf = fs.OpenRandomAccess(dir / "bad_kind.ldb", *sz);
            TableOptions topts;
            topts.load_range_deletions = true;
            auto res = Table::Open(std::move(*rf), *sz, icmp, topts);
            ASSERT_FALSE(res.has_value());
            EXPECT_EQ(res.error().code(), ErrorCode::Corruption);
        }

        // Short malformed internal key -> Corruption.
        write_custom_rdel(dir / "bad_key.ldb", AsBytes("short"), AsBytes("z"), true);
        {
            const auto sz = fs.FileSize(dir / "bad_key.ldb");
            auto rf = fs.OpenRandomAccess(dir / "bad_key.ldb", *sz);
            TableOptions topts;
            topts.load_range_deletions = true;
            auto res = Table::Open(std::move(*rf), *sz, icmp, topts);
            ASSERT_FALSE(res.has_value());
            EXPECT_EQ(res.error().code(), ErrorCode::Corruption);
        }

        // Empty range_del block -> opens cleanly with no range deletions.
        write_custom_rdel(dir / "empty_rdel.ldb", {}, {}, false);
        {
            const auto sz = fs.FileSize(dir / "empty_rdel.ldb");
            auto rf = fs.OpenRandomAccess(dir / "empty_rdel.ldb", *sz);
            TableOptions topts;
            topts.load_range_deletions = true;
            auto res = Table::Open(std::move(*rf), *sz, icmp, topts);
            ASSERT_TRUE(res.has_value());
            EXPECT_FALSE((*res)->has_range_deletions());
        }
    }

    // 3. DumpFile formats DeleteRange WAL records cleanly.
    {
        const std::filesystem::path wal_path = dir / "000005.log";
        auto wf = fs.OpenWritable(wal_path);
        ASSERT_TRUE(wf.has_value());
        WalWriter wal(std::move(*wf));
        ASSERT_TRUE(wal.AddRecord(batch.encoded()).has_value());
        ASSERT_TRUE(wal.Close().has_value());

        const std::filesystem::path dump_out = dir / "dump.txt";
        auto out_file = fs.OpenWritable(dump_out);
        ASSERT_TRUE(out_file.has_value());
        ASSERT_TRUE(DumpFile(fs, wal_path, **out_file).has_value());
        ASSERT_TRUE((*out_file)->Close().has_value());

        const auto dump_size = fs.FileSize(dump_out);
        ASSERT_TRUE(dump_size.has_value());
        auto dump_reader = fs.OpenSequential(dump_out);
        ASSERT_TRUE(dump_reader.has_value());
        std::vector<std::byte> text(*dump_size);
        const auto n = (*dump_reader)->Read(text);
        ASSERT_TRUE(n.has_value());
        const std::string dumped(AsStringView(ByteView(text).first(*n)));
        EXPECT_NE(dumped.find("delete_range"), std::string::npos);
    }
}

TEST(RangeTombstoneTest, EndToEndDatabaseDeleteRangeSnapshotsFlushCompactionPrefixAndReopen) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path db_dir("rdel-e2e");
    Options opts;
    opts.create_if_missing = true;
    opts.file_system = fs;
    opts.write_buffer_size = 64 * 1024;
    opts.bloom_bits_per_key = 10;
    opts.prefix_extractor = NewFixedPrefixExtractor(4);
    opts.max_subcompactions = 4;

    {
        auto db_res = Database::Open(opts, db_dir);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
        Database db = std::move(*db_res);

        // Seed 60 keys across prefixes p000..p005 and flush to L0/L1.
        for (int p = 0; p < 6; ++p) {
            for (int i = 0; i < 10; ++i) {
                const std::string key = "p00" + std::to_string(p) + ":k" + std::to_string(i);
                const std::string val = "v1_" + key;
                ASSERT_TRUE(db.Put(AsBytes(key), AsBytes(val)).has_value());
            }
        }
        ASSERT_TRUE(db.Flush().has_value());

        // Capture snapshot BEFORE DeleteRange.
        auto snap_res = db.GetSnapshot();
        ASSERT_TRUE(snap_res.has_value());
        std::optional<Snapshot> snap_before(std::move(*snap_res));

        // DeleteRange [p001:k2, p004:k5) via Database::DeleteRange, plus no-op inverted range.
        ASSERT_TRUE(db.DeleteRange(AsBytes("p001:k2"), AsBytes("p004:k5")).has_value());
        ASSERT_TRUE(db.DeleteRange(AsBytes("p005:k0"), AsBytes("p001:k0")).has_value());

        // Overwrite one key inside the deleted range AFTER DeleteRange via WriteBatch.
        WriteBatch wb;
        ASSERT_TRUE(wb.Put(AsBytes("p002:k5"), AsBytes("resurrected")).has_value());
        ASSERT_TRUE(wb.DeleteRange(AsBytes("p004:k8"), AsBytes("p005:k3")).has_value());
        ASSERT_TRUE(db.Write(wb).has_value());

        // Helper verifying Get, MultiGet, forward scan, reverse scan, direction reversal,
        // and prefix_same_as_start scan at BOTH current view and snap_before.
        auto verify_views = [&]() {
            // Current view checks:
            std::vector<std::pair<std::string, std::string>> expected_cur;
            for (int p = 0; p < 6; ++p) {
                for (int i = 0; i < 10; ++i) {
                    const std::string key = "p00" + std::to_string(p) + ":k" + std::to_string(i);
                    const bool in_r1 = key >= "p001:k2" && key < "p004:k5";
                    const bool in_r2 = key >= "p004:k8" && key < "p005:k3";
                    if (key == "p002:k5") {
                        expected_cur.emplace_back(key, "resurrected");
                    } else if (!in_r1 && !in_r2) {
                        expected_cur.emplace_back(key, "v1_" + key);
                    }
                }
            }

            // Point Get & MultiGet check.
            std::vector<std::string> probe_strings;
            std::vector<ByteView> probe_views;
            for (int p = 0; p < 6; ++p) {
                for (int i = 0; i < 10; ++i) {
                    probe_strings.push_back("p00" + std::to_string(p) + ":k" + std::to_string(i));
                }
            }
            for (const std::string& s : probe_strings) {
                probe_views.push_back(AsBytes(s));
            }
            const auto mg = db.MultiGet(probe_views);
            ASSERT_TRUE(mg.has_value());
            ASSERT_EQ(mg->size(), probe_strings.size());
            for (std::size_t idx = 0; idx < probe_strings.size(); ++idx) {
                const std::string& key = probe_strings[idx];
                const auto got = db.Get(AsBytes(key));
                ASSERT_TRUE(got.has_value());
                const auto it_exp =
                    std::ranges::find_if(expected_cur, [&](const auto& kv) { return kv.first == key; });
                if (it_exp == expected_cur.end()) {
                    EXPECT_FALSE(got->has_value()) << "expected deleted key " << key;
                    EXPECT_FALSE((*mg)[idx]->has_value()) << "MultiGet expected deleted " << key;
                } else {
                    ASSERT_TRUE(got->has_value()) << "missing live key " << key;
                    EXPECT_EQ(BytesToString(**got), it_exp->second);
                    ASSERT_TRUE((*mg)[idx].has_value() && (*mg)[idx]->has_value());
                    EXPECT_EQ(BytesToString((*mg)[idx]->value()), it_exp->second);
                }
            }

            // Forward and reverse full scans.
            EXPECT_EQ(ScanAllForward(db), expected_cur);
            auto expected_rev = expected_cur;
            std::ranges::reverse(expected_rev);
            EXPECT_EQ(ScanAllReverse(db), expected_rev);

            // Prefix scan across a partially deleted prefix ("p002").
            ReadOptions prefix_opts;
            prefix_opts.prefix_same_as_start = true;
            auto pit = db.NewIterator(prefix_opts);
            ASSERT_TRUE(pit.has_value());
            ASSERT_TRUE(pit->Seek(AsBytes("p002:k0")).has_value());
            ASSERT_TRUE(pit->valid());
            EXPECT_EQ(BytesToString(pit->key()), "p002:k5");
            EXPECT_EQ(BytesToString(pit->value()), "resurrected");
            ASSERT_TRUE(pit->Next().has_value());
            EXPECT_FALSE(pit->valid());

            // Direction reversal across a deleted hole ("p001:k1" -> Next -> "p002:k5" -> Prev -> "p001:k1").
            auto dit = db.NewIterator();
            ASSERT_TRUE(dit.has_value());
            ASSERT_TRUE(dit->Seek(AsBytes("p001:k1")).has_value());
            ASSERT_TRUE(dit->valid());
            EXPECT_EQ(BytesToString(dit->key()), "p001:k1");
            ASSERT_TRUE(dit->Next().has_value());
            ASSERT_TRUE(dit->valid());
            EXPECT_EQ(BytesToString(dit->key()), "p002:k5");
            ASSERT_TRUE(dit->Prev().has_value());
            ASSERT_TRUE(dit->valid());
            EXPECT_EQ(BytesToString(dit->key()), "p001:k1");

            // Snapshot BEFORE DeleteRange STILL sees all 60 original keys!
            ReadOptions snap_opts;
            snap_opts.snapshot = &*snap_before;
            const auto snap_scan = ScanAllForward(db, snap_opts);
            EXPECT_EQ(snap_scan.size(), 60U);
            const auto snap_get = db.Get(AsBytes("p002:k5"), snap_opts);
            ASSERT_TRUE(snap_get.has_value() && snap_get->has_value());
            EXPECT_EQ(BytesToString(**snap_get), "v1_p002:k5");
        };

        // 1. Verify while DeleteRange is still in MemTable.
        verify_views();

        // 2. Flush MemTable (creating SSTable with range_del block) and verify again!
        ASSERT_TRUE(db.Flush().has_value());
        verify_views();

        // 3. Add a range-tombstone-only flush (`DeleteRange("p005:k6", "p005:k9")` with 0 point keys)
        //    and verify LevelIterator handles range-tombstone-only tables cleanly!
        ASSERT_TRUE(db.DeleteRange(AsBytes("p005:k6"), AsBytes("p005:k9")).has_value());
        ASSERT_TRUE(db.Flush().has_value());
        for (int i = 6; i < 9; ++i) {
            const std::string key = "p005:k" + std::to_string(i);
            const auto got = db.Get(AsBytes(key));
            ASSERT_TRUE(got.has_value());
            EXPECT_FALSE(got->has_value());
        }
        EXPECT_TRUE(db.Get(AsBytes("p005:k9")).value().has_value());

        // 4. CompactRange WITH snapshot held -> snapshot still sees all 60 keys!
        ASSERT_TRUE(db.CompactRange().has_value());
        {
            ReadOptions snap_opts;
            snap_opts.snapshot = &*snap_before;
            EXPECT_EQ(ScanAllForward(db, snap_opts).size(), 60U);
        }

        // 5. Release snapshot and CompactRange -> bottommost compaction drops shadowed keys & tombstones!
        snap_before.reset();
        ASSERT_TRUE(db.CompactRange().has_value());
        EXPECT_FALSE(db.Get(AsBytes("p001:k5")).value().has_value());
        EXPECT_FALSE(db.Get(AsBytes("p005:k7")).value().has_value());
        EXPECT_EQ(BytesToString(*db.Get(AsBytes("p002:k5")).value()), "resurrected");

        // 6. Write one more un-flushed DeleteRange in WAL, then Close & reopen to verify WAL recovery!
        ASSERT_TRUE(db.DeleteRange(AsBytes("p000:k2"), AsBytes("p000:k8")).has_value());
        ASSERT_TRUE(db.Close().has_value());
    }

    // Reopen from disk (replaying WAL + reading SSTables with range_del blocks) and verify!
    {
        auto db_res = Database::Open(opts, db_dir);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
        Database db = std::move(*db_res);
        EXPECT_TRUE(db.Get(AsBytes("p000:k1")).value().has_value());
        EXPECT_FALSE(db.Get(AsBytes("p000:k5")).value().has_value());
        EXPECT_TRUE(db.Get(AsBytes("p000:k8")).value().has_value());
        EXPECT_FALSE(db.Get(AsBytes("p001:k5")).value().has_value());
        EXPECT_EQ(BytesToString(*db.Get(AsBytes("p002:k5")).value()), "resurrected");
        ASSERT_TRUE(db.Close().has_value());
    }

    // Reopen after a WAL containing ONLY a no-op inverted DeleteRange (exercises RecoverDatabase
    // flushing an empty replayed MemTable without crashing!).
    {
        auto db_res = Database::Open(opts, db_dir);
        ASSERT_TRUE(db_res.has_value());
        Database db = std::move(*db_res);
        ASSERT_TRUE(db.DeleteRange(AsBytes("zzz"), AsBytes("aaa")).has_value());
        ASSERT_TRUE(db.Close().has_value());
    }
    {
        auto db_res = Database::Open(opts, db_dir);
        ASSERT_TRUE(db_res.has_value()) << db_res.error().ToString();
        Database db = std::move(*db_res);
        EXPECT_EQ(BytesToString(*db.Get(AsBytes("p002:k5")).value()), "resurrected");
        ASSERT_TRUE(db.Close().has_value());
    }

    // Also test moved-from WriteBatch::DeleteRange & Database::DeleteRange error handling.
    {
        WriteBatch wb1;
        WriteBatch wb2 = std::move(wb1);
        EXPECT_FALSE(wb1.DeleteRange(AsBytes("a"), AsBytes("b")).has_value());

        auto db_res = Database::Open(opts, db_dir);
        ASSERT_TRUE(db_res.has_value());
        Database db1 = std::move(*db_res);
        Database db2 = std::move(db1);
        EXPECT_FALSE(db1.DeleteRange(AsBytes("a"), AsBytes("b")).has_value());
        ASSERT_TRUE(db2.Close().has_value());
    }
}

TEST(RangeTombstoneTest, CompactionSplitsAndPreservesRangeTombstonesAboveDeeperLevels) {
    test_support::MemoryFileSystem fs;
    const std::filesystem::path dir("compaction-rdel");
    ASSERT_TRUE(fs.CreateDir(dir).has_value());
    const InternalKeyComparator icmp(BytewiseComparator());
    TableOptions topts;
    topts.load_range_deletions = true;
    TableCache cache(fs, dir, icmp, topts, 64, false);
    std::atomic<std::uint64_t> next_file{100};

    auto write_sst = [&](std::uint64_t number,
                         const std::vector<std::tuple<std::string, SequenceNumber, std::string>>& kvs,
                         const std::vector<RangeTombstone>& rdels) -> FileMetadata {
        MemTable mt(BytewiseComparator());
        for (const auto& [k, seq, v] : kvs) {
            mt.Add(seq, ValueKind::Value, AsBytes(k), AsBytes(v));
        }
        for (const RangeTombstone& t : rdels) {
            mt.Add(t.sequence, ValueKind::RangeDeletion, t.start, t.end);
        }
        TableBuilderOptions bopts;
        bopts.block_size = 256;
        auto built = BuildTable(fs, dir, icmp, bopts, cache, mt, number);
        EXPECT_TRUE(built.has_value() && built->has_value());
        return **built;
    };

    // Level 2 holds older keys a0..z9 @ seq 5.
    std::vector<std::tuple<std::string, SequenceNumber, std::string>> l2_kvs;
    for (char c = 'a'; c <= 'z'; ++c) {
        l2_kvs.emplace_back(std::string(1, c) + "5", 5, std::string(128, 'o'));
    }
    const FileMetadata l2_file = write_sst(1, l2_kvs, {});

    // Level 0 holds a large set of keys + a broad range tombstone ["b", "y") @ seq 50
    // so L0->L1 compaction splits output across multiple L1 files AND keeps the range
    // tombstone because L2 overlaps!
    std::vector<std::tuple<std::string, SequenceNumber, std::string>> l0_kvs;
    for (char c = 'a'; c <= 'z'; ++c) {
        for (int i = 0; i < 4; ++i) {
            l0_kvs.emplace_back(std::string(1, c) + std::to_string(i), 60, std::string(512, 'n'));
        }
    }
    const FileMetadata l0_file = write_sst(2, l0_kvs, {MakeTomb("b", "y", 50)});

    // Also test a range-tombstone-only L0 file whose point keys are ALL dropped,
    // forcing OpenEmptyForRangeDeletions in L0->L1!
    const FileMetadata l0_only_rdel = write_sst(3, {}, {MakeTomb("c", "x", 55)});

    VersionEdit init_edit;
    ASSERT_TRUE(init_edit.AddFile(0, l0_file).has_value());
    ASSERT_TRUE(init_edit.AddFile(0, l0_only_rdel).has_value());
    ASSERT_TRUE(init_edit.AddFile(2, l2_file).has_value());
    const Version empty_base;
    auto version =
        std::make_shared<const Version>(VersionBuilder::BuildTrusted(icmp, empty_base, init_edit));

    // Compact L0 file #2 into L1 with tiny target_file_size to force output file splits!
    {
        Compaction compaction{
            .level = 0,
            .version = version,
            .inputs = {{{version->files(0)[0]}, {}}},
            .grandparents = {version->files(2).begin(), version->files(2).end()},
            .compact_pointer = l0_file.largest,
            .output_level = 1,
        };
        CompactionOptions copts;
        copts.target_file_size = 4096;
        copts.max_subcompactions = 2;
        CompactionHooks hooks;
        hooks.new_file_number = [&] { return next_file.fetch_add(1, std::memory_order_relaxed); };

        const auto edit =
            RunParallelCompaction(fs, dir, icmp, copts, cache, compaction, 100, hooks);
        ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
        EXPECT_GT(edit->new_files().size(), 1U);

        // Resulting L1 files MUST be strictly non-overlapping under InternalKeyComparator!
        VersionBuilder vb(icmp, *version);
        ASSERT_TRUE(vb.Apply(*edit).has_value());
        const auto next_ver = vb.Build();
        ASSERT_TRUE(next_ver.has_value()) << next_ver.error().ToString();

        // Every L2 key in ["b", "y") MUST still be covered by some L1 output's range tombstones!
        RangeDelAggregator l1_rdels;
        for (const auto& f : next_ver->files(1)) {
            auto tbl = cache.Find(f->number, f->file_size);
            ASSERT_TRUE(tbl.has_value());
            l1_rdels.AddTombstones((**tbl).range_tombstones());
        }
        for (char c = 'b'; c < 'y'; ++c) {
            const std::string key = std::string(1, c) + "5";
            EXPECT_EQ(l1_rdels.MaxCoveringTombstoneSeq(AsBytes(key), 100), 50U) << key;
        }
        EXPECT_EQ(l1_rdels.MaxCoveringTombstoneSeq(AsBytes("a5"), 100), 0U);
        EXPECT_EQ(l1_rdels.MaxCoveringTombstoneSeq(AsBytes("y5"), 100), 0U);
    }

    // Compact range-tombstone-only L0 file #3 into L1 (OpenEmptyForRangeDeletions path!).
    {
        Compaction compaction{
            .level = 0,
            .version = version,
            .inputs = {{{version->files(0)[1]}, {}}},
            .grandparents = {version->files(2).begin(), version->files(2).end()},
            .compact_pointer = l0_only_rdel.largest,
            .output_level = 1,
        };
        CompactionOptions copts;
        copts.max_subcompactions = 1;
        CompactionHooks hooks;
        hooks.new_file_number = [&] { return next_file.fetch_add(1, std::memory_order_relaxed); };
        const auto edit =
            RunParallelCompaction(fs, dir, icmp, copts, cache, compaction, 100, hooks);
        ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
        ASSERT_EQ(edit->new_files().size(), 1U);
        auto tbl = cache.Find(edit->new_files()[0].file.number, edit->new_files()[0].file.file_size);
        ASSERT_TRUE(tbl.has_value());
        EXPECT_TRUE((**tbl).has_range_deletions());
        EXPECT_EQ((**tbl).range_tombstones()->MaxCoveringTombstoneSeq(AsBytes("m"), 100), 55U);
    }
}

TEST(RangeTombstoneTest, CoversEdgeErrorBoundaryAndIteratorPaths) {
    const Comparator& cmp = BytewiseComparator();
    const InternalKeyComparator icmp(cmp);

    // 1. Span<RangeTombstoneView> constructor, multiple seqs <= snapshot in ClipToRange,
    //    and empty RangeDelAggregator::IsCovered.
    {
        const std::array<RangeTombstoneView, 2> views = {{
            {.start = AsBytes("a"), .end = AsBytes("d"), .sequence = 10},
            {.start = AsBytes("a"), .end = AsBytes("d"), .sequence = 5},
        }};
        FragmentedRangeTombstoneList list(views, cmp);
        const auto kept = list.ClipToRange(std::nullopt, std::nullopt, 15, true);
        ASSERT_EQ(kept.size(), 1U);
        EXPECT_EQ(kept[0].sequence, 10U);

        RangeDelAggregator empty_agg;
        EXPECT_FALSE(empty_agg.IsCovered(AsBytes("a"), 1, 10));
    }

    // 2. TableBuilder error paths with AddRangeDeletion + BuildTable failure with range_del.
    {
        test_support::MemoryFileSystem fs;
        const std::filesystem::path dir("rdel-err");
        ASSERT_TRUE(fs.CreateDir(dir).has_value());

        // Fail Append immediately -> AddTrusted fails -> AddRangeDeletion hits first_error_!
        fs.SetOperationHook([](std::string_view op) -> Status {
            if (op.starts_with("append ")) {
                return std::unexpected(Error::Io("append fail"));
            }
            return {};
        });
        {
            TableBuilderOptions bopts;
            bopts.block_size = 16;
            auto wf = fs.OpenWritable(dir / "000001.ldb");
            ASSERT_TRUE(wf.has_value());
            TableBuilder builder(std::move(*wf), icmp, bopts);
            const std::string big(64, 'x');
            EXPECT_FALSE(builder
                             .AddTrusted(
                                 TakeTrusted(InternalKey::Create(AsBytes("a"), 1, ValueKind::Value))
                                     .encoded(),
                                 AsBytes(big))
                             .has_value());
            EXPECT_FALSE(builder.AddRangeDeletion(AsBytes("a"), AsBytes("b"), 2).has_value());
            EXPECT_FALSE(builder.Finish().has_value());
        }
        // BuildTable with failing Append on MemTable containing point keys + range tombstones.
        {
            MemTable mt(cmp);
            mt.Add(1, ValueKind::Value, AsBytes("a"), AsBytes(std::string(64, 'x')));
            mt.Add(2, ValueKind::RangeDeletion, AsBytes("b"), AsBytes("c"));
            TableBuilderOptions bopts;
            bopts.block_size = 16;
            TableOptions topts;
            topts.load_range_deletions = true;
            TableCache cache(fs, dir, icmp, topts, 16, false);
            EXPECT_FALSE(BuildTable(fs, dir, icmp, bopts, cache, mt, 2).has_value());
        }
        // Fail Append ONLY when writing range_del block inside Finish().
        {
            int appends = 0;
            fs.SetOperationHook([&](std::string_view op) -> Status {
                if (op.starts_with("append ") && ++appends == 3) {
                    return std::unexpected(Error::Io("rdel write fail"));
                }
                return {};
            });
            auto wf = fs.OpenWritable(dir / "000003.ldb");
            ASSERT_TRUE(wf.has_value());
            TableBuilder builder(std::move(*wf), icmp, TableBuilderOptions{});
            ASSERT_TRUE(builder
                            .AddTrusted(
                                TakeTrusted(InternalKey::Create(AsBytes("a"), 1, ValueKind::Value))
                                    .encoded(),
                                AsBytes("v"))
                            .has_value());
            ASSERT_TRUE(builder.AddRangeDeletion(AsBytes("b"), AsBytes("c"), 2).has_value());
            EXPECT_FALSE(builder.Finish().has_value());
        }
        fs.SetOperationHook({});

        // 3. Table::Open with malformed range_del handle & out-of-bounds range_del block handle.
        auto write_meta_table = [&](const std::filesystem::path& path, ByteView meta_val) {
            auto wf = fs.OpenWritable(path);
            ASSERT_TRUE(wf.has_value());
            BlockBuilder meta(1);
            meta.Add(AsBytes(RangeDelMetaKey), meta_val);
            const ByteView meta_bytes = meta.Finish();
            const BlockHandle meta_handle{.offset = 0, .size = meta_bytes.size()};
            ASSERT_TRUE((*wf)->Append(meta_bytes).has_value());
            ASSERT_TRUE(
                (*wf)->Append(EncodeBlockTrailer(meta_bytes, BlockCompression::None)).has_value());
            BlockBuilder idx(1);
            const ByteView idx_bytes = idx.Finish();
            const BlockHandle idx_handle{.offset = meta_bytes.size() + BlockTrailerSize,
                                         .size = idx_bytes.size()};
            ASSERT_TRUE((*wf)->Append(idx_bytes).has_value());
            ASSERT_TRUE(
                (*wf)->Append(EncodeBlockTrailer(idx_bytes, BlockCompression::None)).has_value());
            ASSERT_TRUE((*wf)->Append(EncodeFooter({.metaindex = meta_handle, .index = idx_handle}))
                            .has_value());
            ASSERT_TRUE((*wf)->Close().has_value());
        };
        TableOptions rdel_opts;
        rdel_opts.load_range_deletions = true;
        // Malformed varint handle.
        const std::array<std::byte, 1> bad_handle = {std::byte{0x80}};
        write_meta_table(dir / "bad_rdel_handle.ldb", bad_handle);
        {
            const auto sz = fs.FileSize(dir / "bad_rdel_handle.ldb");
            auto rf = fs.OpenRandomAccess(dir / "bad_rdel_handle.ldb", *sz);
            EXPECT_FALSE(Table::Open(std::move(*rf), *sz, icmp, rdel_opts).has_value());
        }
        // Out-of-bounds block handle.
        std::vector<std::byte> oob_handle;
        AppendBlockHandle(oob_handle, {.offset = 9999, .size = 10});
        write_meta_table(dir / "oob_rdel_block.ldb", oob_handle);
        {
            const auto sz = fs.FileSize(dir / "oob_rdel_block.ldb");
            auto rf = fs.OpenRandomAccess(dir / "oob_rdel_block.ldb", *sz);
            EXPECT_FALSE(Table::Open(std::move(*rf), *sz, icmp, rdel_opts).has_value());
        }
    }

    // 4. LevelIterator skipping range-tombstone-only tables (SeekToFirst, SeekToLast,
    //    Seek, SeekPrefix both continuing to next file and exhausting) + DumpFile MANIFEST kind.
    {
        test_support::MemoryFileSystem fs;
        const std::filesystem::path dir("level-iter-rdel");
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        const auto pfx = NewFixedPrefixExtractor(3);
        TableBuilderOptions bopts;
        bopts.filter_policy = BloomFilterPolicy(10);
        bopts.filter_layout = FilterLayout::FullTable;
        bopts.prefix_extractor = pfx.get();
        TableOptions topts;
        topts.filter_policy = BloomFilterPolicy(10);
        topts.prefix_extractor = pfx.get();
        topts.load_range_deletions = true;
        TableCache cache(fs, dir, icmp, topts, 64, false);

        MemTable mt_rdel1(cmp);
        mt_rdel1.Add(10, ValueKind::RangeDeletion, AsBytes("aaa:1"), AsBytes("bbb:0"));
        const auto f1 = BuildTable(fs, dir, icmp, bopts, cache, mt_rdel1, 1);
        ASSERT_TRUE(f1.has_value() && f1->has_value());

        MemTable mt_data(cmp);
        mt_data.Add(10, ValueKind::Value, AsBytes("bbb:1"), AsBytes("val"));
        const auto f2 = BuildTable(fs, dir, icmp, bopts, cache, mt_data, 2);
        ASSERT_TRUE(f2.has_value() && f2->has_value());

        MemTable mt_rdel2(cmp);
        mt_rdel2.Add(10, ValueKind::RangeDeletion, AsBytes("ccc:1"), AsBytes("ddd:0"));
        const auto f3 = BuildTable(fs, dir, icmp, bopts, cache, mt_rdel2, 3);
        ASSERT_TRUE(f3.has_value() && f3->has_value());

        VersionEdit edit;
        ASSERT_TRUE(edit.AddFile(1, **f1).has_value());
        ASSERT_TRUE(edit.AddFile(1, **f2).has_value());
        ASSERT_TRUE(edit.AddFile(1, **f3).has_value());
        const Version base;
        auto ver = std::make_shared<const Version>(VersionBuilder::BuildTrusted(icmp, base, edit));

        // Dump MANIFEST containing f1 (whose largest has kind == RangeDeletion) -> KindText coverage!
        {
            const std::filesystem::path manifest = dir / "MANIFEST-000001";
            auto wf = fs.OpenWritable(manifest);
            ASSERT_TRUE(wf.has_value());
            WalWriter wal(std::move(*wf));
            ASSERT_TRUE(wal.AddRecord(edit.Encode()).has_value());
            ASSERT_TRUE(wal.Close().has_value());
            auto out = fs.OpenWritable(dir / "manifest_dump.txt");
            ASSERT_TRUE(out.has_value());
            ASSERT_TRUE(DumpFile(fs, manifest, **out).has_value());
            ASSERT_TRUE((*out)->Close().has_value());
        }

        auto lit = NewLevelIterator(ver, ver->files(1), cache, icmp, {});
        // SeekToFirst skips f1 (rdel-only) and lands on f2!
        ASSERT_TRUE(lit->SeekToFirst().has_value());
        ASSERT_TRUE(lit->valid());
        EXPECT_EQ(BytesToString(TakeTrusted(ParseInternalKey(lit->key())).user_key), "bbb:1");
        // Next skips f3 (rdel-only) and exhausts!
        ASSERT_TRUE(lit->Next().has_value());
        EXPECT_FALSE(lit->valid());
        // SeekToLast skips f3 (rdel-only) and lands on f2!
        ASSERT_TRUE(lit->SeekToLast().has_value());
        ASSERT_TRUE(lit->valid());
        EXPECT_EQ(BytesToString(TakeTrusted(ParseInternalKey(lit->key())).user_key), "bbb:1");
        // Prev skips f1 (rdel-only) and exhausts!
        ASSERT_TRUE(lit->Prev().has_value());
        EXPECT_FALSE(lit->valid());
        // Seek into f1 skips f1 and lands on f2!
        ASSERT_TRUE(lit->Seek(LookupKey::CreateTrusted(AsBytes("aaa:5"), 20).internal_key()).has_value());
        ASSERT_TRUE(lit->valid());
        EXPECT_EQ(BytesToString(TakeTrusted(ParseInternalKey(lit->key())).user_key), "bbb:1");
        // SeekPrefix into f1 skips f1 (has_range_deletions) and lands on f2!
        ASSERT_TRUE(
            lit->SeekPrefix(LookupKey::CreateTrusted(AsBytes("aaa:5"), 20).internal_key(),
                            AsBytes("bbb"))
                .has_value());
        ASSERT_TRUE(lit->valid());
        // SeekPrefix into f3 skips f3 and exhausts loop cleanly!
        ASSERT_TRUE(
            lit->SeekPrefix(LookupKey::CreateTrusted(AsBytes("ccc:5"), 20).internal_key(),
                            AsBytes("zzz"))
                .has_value());
        EXPECT_FALSE(lit->valid());

        // Single-file rdel-only LevelIterator for SeekToFirst and SeekToLast exhaustion!
        VersionEdit edit_only;
        ASSERT_TRUE(edit_only.AddFile(1, **f1).has_value());
        auto ver_only =
            std::make_shared<const Version>(VersionBuilder::BuildTrusted(icmp, base, edit_only));
        auto lit_only = NewLevelIterator(ver_only, ver_only->files(1), cache, icmp, {});
        ASSERT_TRUE(lit_only->SeekToFirst().has_value());
        EXPECT_FALSE(lit_only->valid());
        ASSERT_TRUE(lit_only->SeekToLast().has_value());
        EXPECT_FALSE(lit_only->valid());
    }

    // 5. DbIterator error propagation when RangeDeletionProbe returns an error (forward & reverse).
    {
        auto mt = std::make_shared<MemTable>(cmp);
        mt->Add(10, ValueKind::Value, AsBytes("a"), AsBytes("1"));
        mt->Add(10, ValueKind::Value, AsBytes("b"), AsBytes("2"));
        RangeDeletionProbe failing_probe = [](const ByteView&) -> Result<SequenceNumber> {
            return std::unexpected(Error::Io("probe io error"));
        };
        DbIterator it(NewMemTableIterator(mt), cmp, 20, {}, std::nullopt, std::nullopt, nullptr,
                      failing_probe);
        EXPECT_FALSE(it.SeekToFirst().has_value());
        EXPECT_FALSE(it.SeekToLast().has_value());
    }

    // 6. DatabaseEngine::NewIterator MakeRangeDeletionProbe covering L0 range deletions
    //    AND L0/L1 TableCache::Find I/O failures.
    {
        test_support::MemoryFileSystem fs;
        DatabaseEngineOptions dopts;
        dopts.create_if_missing = true;
        dopts.file_system = &fs;
        dopts.max_open_files = 74;  // MinTableCacheCapacity (64) + ReservedNonTableFileCount (10)
        dopts.reuse_table_readers = false;
        const std::filesystem::path dir("probe-l0-l1");
        auto opened = DatabaseEngine::Open(dopts, dir);
        ASSERT_TRUE(opened.has_value());
        auto db = std::move(*opened);

        // Flush 3 overlapping tables so Flush 1 -> L2, Flush 2 -> L1, Flush 3 -> L0 (with range_del),
        // and Flush 4 -> L0 (overlapping L0 with higher seq for snapshot-skipped probe failure!).
        EncodedWriteBatch b1;
        b1.Put(AsBytes("a"), AsBytes("1"));
        b1.Put(AsBytes("k"), AsBytes("old_k"));
        b1.Put(AsBytes("m"), AsBytes("2"));
        b1.Put(AsBytes("z"), AsBytes("3"));
        ASSERT_TRUE(db->Write(b1, false).has_value());  // seq 1..4
        ASSERT_TRUE(db->FlushMemTable().has_value());   // -> L2

        EncodedWriteBatch b2;
        b2.Put(AsBytes("a"), AsBytes("1b"));
        ASSERT_TRUE(db->Write(b2, false).has_value());  // seq 5
        ASSERT_TRUE(db->FlushMemTable().has_value());   // -> L1

        EncodedWriteBatch b3;
        b3.Put(AsBytes("a"), AsBytes("1c"));
        b3.DeleteRange(AsBytes("b"), AsBytes("y"));
        ASSERT_TRUE(db->Write(b3, false).has_value());  // seq 6..7
        ASSERT_TRUE(db->FlushMemTable().has_value());   // -> L0 (with range_del!)

        // MemTable has a newer DeleteRange covering ["b", "d") so L0 probe hits BOTH
        // `seq > max_seq` true (for "k", "m") AND false (for "c", where MemTable seq > L0 seq)!
        EncodedWriteBatch b_mem;
        b_mem.DeleteRange(AsBytes("b"), AsBytes("d"));
        b_mem.Put(AsBytes("c"), AsBytes("c_old_check"));
        ASSERT_TRUE(db->Write(b_mem, false).has_value());  // seq 8..9

        {
            auto it = db->NewIterator({});
            ASSERT_TRUE(it->SeekToFirst().has_value());
            std::vector<std::string> keys;
            while (it->valid()) {
                keys.push_back(BytesToString(it->key()));
                ASSERT_TRUE(it->Next().has_value());
            }
            EXPECT_EQ(keys, (std::vector<std::string>{"a", "c", "z"}));
        }

        // Add Flush 4 with ["k", "k"] at seq 10 -> stays at L0 (overlaps L0 ["a", "y"]).
        // Reopen cold, fail open_random_access ONLY for Flush 4's .ldb, and Seek("k")
        // at snapshot = 5: LevelIterator skips Flush 4 (largest ("k",10) < ("k",5)),
        // L2 yields ("k",2), and MakeRangeDeletionProbe opens Flush 4 -> hits L0 error path!
        ASSERT_TRUE(db->FlushMemTable().has_value());
        EncodedWriteBatch b4;
        b4.Put(AsBytes("k"), AsBytes("newer_k"));
        ASSERT_TRUE(db->Write(b4, false).has_value());
        ASSERT_TRUE(db->FlushMemTable().has_value());
        ASSERT_TRUE(db->Close().has_value());
        db.reset();

        const auto listing = fs.ListDirectory(dir);
        ASSERT_TRUE(listing.has_value());
        std::string newest_ldb;
        for (const std::filesystem::path& entry : *listing) {
            const std::string name = entry.filename().string();
            if (name.ends_with(".ldb") && name > newest_ldb) {
                newest_ldb = name;
            }
        }
        ASSERT_FALSE(newest_ldb.empty());

        auto reopened = DatabaseEngine::Open(dopts, dir);
        ASSERT_TRUE(reopened.has_value());
        db = std::move(*reopened);
        {
            fs.SetOperationHook([&](std::string_view op) -> Status {
                if (op.starts_with("open_random_access ") && op.ends_with(newest_ldb)) {
                    return std::unexpected(Error::Io("l0 probe open fail"));
                }
                return {};
            });
            DatabaseEngineReadOptions snap_opts;
            snap_opts.snapshot = 5;
            auto fail_l0_it = db->NewIterator(snap_opts);
            EXPECT_FALSE(fail_l0_it->Seek(AsBytes("k")).has_value());
            fs.SetOperationHook({});
        }
        ASSERT_TRUE(db->Close().has_value());
        db.reset();

        // L1 probe TableCache::Find failure:
        // L2 has ["a0", "z0"]; L1 has F0=["a0","a0"], F1=["b0","b9"] (range-del-only), F2=["z0","z0"].
        // SeekToFirst() -> Next() advances LevelIterator(L1) past F0, opens+closes F1 (unpinned!),
        // opens F2, and yields MemTable key "a1" (probe skips F1 since "a1" < "b0").
        // Flushing 128 tiny non-overlapping L1 tables evicts unpinned F1 from the 64-slot TableCache;
        // then failing open_random_access on Next() makes probe("b1") miss cache and fail on L1!
        const std::filesystem::path dir_l1("probe-l1-evict");
        auto opened_l1 = DatabaseEngine::Open(dopts, dir_l1);
        ASSERT_TRUE(opened_l1.has_value());
        auto db_l1 = std::move(*opened_l1);

        EncodedWriteBatch l2_seed;
        l2_seed.Put(AsBytes("a0"), AsBytes("1"));
        l2_seed.Put(AsBytes("b5"), AsBytes("1"));
        l2_seed.Put(AsBytes("z0"), AsBytes("1"));
        ASSERT_TRUE(db_l1->Write(l2_seed, false).has_value());
        ASSERT_TRUE(db_l1->FlushMemTable().has_value());  // -> L2

        EncodedWriteBatch f0_b;
        f0_b.Put(AsBytes("a0"), AsBytes("2"));
        ASSERT_TRUE(db_l1->Write(f0_b, false).has_value());
        ASSERT_TRUE(db_l1->FlushMemTable().has_value());  // -> L1 F0

        EncodedWriteBatch f1_b;
        f1_b.DeleteRange(AsBytes("b0"), AsBytes("b9"));
        ASSERT_TRUE(db_l1->Write(f1_b, false).has_value());
        ASSERT_TRUE(db_l1->FlushMemTable().has_value());  // -> L1 F1 (rdel-only!)

        EncodedWriteBatch f2_b;
        f2_b.Put(AsBytes("z0"), AsBytes("2"));
        ASSERT_TRUE(db_l1->Write(f2_b, false).has_value());
        ASSERT_TRUE(db_l1->FlushMemTable().has_value());  // -> L1 F2

        EncodedWriteBatch mem_b;
        mem_b.Put(AsBytes("a1"), AsBytes("mem1"));
        mem_b.Put(AsBytes("b1"), AsBytes("mem2"));
        ASSERT_TRUE(db_l1->Write(mem_b, false).has_value());

        {
            auto fail_l1_it = db_l1->NewIterator({});
            ASSERT_TRUE(fail_l1_it->SeekToFirst().has_value());
            ASSERT_TRUE(fail_l1_it->valid());
            EXPECT_EQ(BytesToString(fail_l1_it->key()), "a0");
            ASSERT_TRUE(fail_l1_it->Next().has_value());
            ASSERT_TRUE(fail_l1_it->valid());
            EXPECT_EQ(BytesToString(fail_l1_it->key()), "a1");

            // Flush 128 tiny non-overlapping tables into L1 to evict unpinned F1 from TableCache!
            for (int i = 0; i < 128; ++i) {
                EncodedWriteBatch evict_b;
                char kbuf[16];
                std::snprintf(kbuf, sizeof(kbuf), "d%03d", i);
                evict_b.Put(AsBytes(kbuf), AsBytes("e"));
                ASSERT_TRUE(db_l1->Write(evict_b, false).has_value());
                ASSERT_TRUE(db_l1->FlushMemTable().has_value());
            }

            fs.SetOperationHook([](std::string_view op) -> Status {
                if (op.starts_with("open_random_access ") && op.ends_with(".ldb")) {
                    return std::unexpected(Error::Io("l1 probe open fail"));
                }
                return {};
            });
            EXPECT_FALSE(fail_l1_it->Next().has_value());
            fs.SetOperationHook({});
        }
        ASSERT_TRUE(db_l1->Close().has_value());
    }

    // 7. Compaction: ShouldDrop shadowed keys, HasDeeperOverlap skipping non-overlapping L2 files,
    //    FinishBeforeBoundary (grandparent cut + same_user_key), FinishWithRangeDelCut error,
    //    OpenEmptyForRangeDeletions OpenWritable error, and single-stream CollectRangeDeletions error.
    {
        test_support::MemoryFileSystem fs;
        const std::filesystem::path dir("compaction-rdel-edges");
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        TableOptions topts;
        topts.load_range_deletions = true;
        TableCache cache(fs, dir, icmp, topts, 64, false);
        std::atomic<std::uint64_t> next_file{100};

        auto make_sst = [&](std::uint64_t number,
                            const std::vector<std::tuple<std::string, SequenceNumber, std::string>>& kvs,
                            const std::vector<RangeTombstone>& rdels) -> FileMetadata {
            MemTable mt(cmp);
            for (const auto& [k, seq, v] : kvs) {
                mt.Add(seq, ValueKind::Value, AsBytes(k), AsBytes(v));
            }
            for (const RangeTombstone& t : rdels) {
                mt.Add(t.sequence, ValueKind::RangeDeletion, t.start, t.end);
            }
            TableBuilderOptions bopts;
            bopts.block_size = 128;
            auto built = BuildTable(fs, dir, icmp, bopts, cache, mt, number);
            EXPECT_TRUE(built.has_value() && built->has_value());
            return **built;
        };

        // L2 has 3 disjoint files: ["a0", "a9"], ["m0", "m1"@58], ["z0", "z9"] so
        // HasDeeperOverlap hits both `largest < lower` and `smallest >= upper`, AND
        // GrandparentOverlap crosses l2_m.largest ("m1"@58) between "m1"@60 and "m1"@55!
        const FileMetadata l2_a = make_sst(1, {{"a0", 5, std::string(600, 'a')}, {"a9", 5, "a"}}, {});
        const FileMetadata l2_m =
            make_sst(2, {{"m0", 58, std::string(600, 'm')}, {"m1", 58, "m"}}, {});
        const FileMetadata l2_z = make_sst(3, {{"z0", 5, std::string(600, 'z')}, {"z9", 5, "z"}}, {});

        // L0 file with shadowed keys (seq 40 < tomb 50 -> dropped!), live keys with
        // duplicate user keys straddling l2_m.largest ("m1"@58), and range tombstone ["b0", "y0")@50!
        std::vector<std::tuple<std::string, SequenceNumber, std::string>> l0_kvs = {
            {"a1", 60, std::string(200, 'v')},  {"b1", 40, "shadowed"},
            {"c1", 40, "shadowed"},             {"m1", 60, std::string(200, 'v')},
            {"m1", 55, std::string(200, 'v')},  {"n1", 60, std::string(200, 'v')},
            {"n1", 55, std::string(200, 'v')},  {"y5", 60, std::string(200, 'v')},
            {"z1", 60, std::string(200, 'v')},
        };
        const FileMetadata l0_main = make_sst(4, l0_kvs, {MakeTomb("b0", "y0", 50)});
        const FileMetadata l0_rdel_only = make_sst(5, {}, {MakeTomb("c0", "x0", 55)});

        VersionEdit init;
        ASSERT_TRUE(init.AddFile(0, l0_main).has_value());
        ASSERT_TRUE(init.AddFile(0, l0_rdel_only).has_value());
        ASSERT_TRUE(init.AddFile(2, l2_a).has_value());
        ASSERT_TRUE(init.AddFile(2, l2_m).has_value());
        ASSERT_TRUE(init.AddFile(2, l2_z).has_value());
        const Version base;
        auto ver = std::make_shared<const Version>(VersionBuilder::BuildTrusted(icmp, base, init));

        // 7a. Trigger grandparent boundary FinishBeforeBoundary (with tiny target_file_size = 50
        //     so GrandparentOverlapFactor * 50 = 500 < l2_a.file_size -> stops at grandparent boundary
        //     both on same_user_key ("m1"@60 -> "m1"@55 crossing l2_m.largest "m1"@58) and new user_key!)
        //     + parallel subcompactions hitting HasDeeperOverlap!
        {
            Compaction compaction{
                .level = 0,
                .version = ver,
                .inputs = {{{ver->files(0)[0]}, {}}},
                .grandparents = {ver->files(2).begin(), ver->files(2).end()},
                .compact_pointer = l0_main.largest,
                .output_level = 1,
            };
            CompactionOptions copts;
            copts.target_file_size = 50;
            copts.max_subcompactions = 3;
            CompactionHooks hooks;
            hooks.new_file_number = [&] { return next_file.fetch_add(1, std::memory_order_relaxed); };
            const auto edit =
                RunParallelCompaction(fs, dir, icmp, copts, cache, compaction, 52, hooks);
            ASSERT_TRUE(edit.has_value()) << edit.error().ToString();
            EXPECT_GT(edit->new_files().size(), 1U);
        }

        // 7b. Single-stream CollectRangeDeletionsForSubrange returning I/O error!
        {
            cache.Evict(l0_main.number);
            fs.SetOperationHook([](std::string_view op) -> Status {
                if (op.starts_with("open_random_access ")) {
                    return std::unexpected(Error::Io("collect rdel io error"));
                }
                return {};
            });
            Compaction compaction{
                .level = 0,
                .version = ver,
                .inputs = {{{ver->files(0)[0]}, {}}},
                .grandparents = {},
                .compact_pointer = l0_main.largest,
                .output_level = 1,
            };
            CompactionOptions copts;
            copts.max_subcompactions = 1;
            CompactionHooks hooks;
            hooks.new_file_number = [&] { return next_file.fetch_add(1, std::memory_order_relaxed); };
            EXPECT_FALSE(
                RunParallelCompaction(fs, dir, icmp, copts, cache, compaction, 100, hooks)
                    .has_value());
            fs.SetOperationHook({});
        }

        // 7c. OpenEmptyForRangeDeletions OpenWritable failure + FinishWithRangeDelCut failure.
        {
            Compaction compaction_only{
                .level = 0,
                .version = ver,
                .inputs = {{{ver->files(0)[1]}, {}}},
                .grandparents = {ver->files(2).begin(), ver->files(2).end()},
                .compact_pointer = l0_rdel_only.largest,
                .output_level = 1,
            };
            fs.SetOperationHook([](std::string_view op) -> Status {
                if (op.starts_with("open_writable ")) {
                    return std::unexpected(Error::Io("empty rdel open fail"));
                }
                return {};
            });
            CompactionOptions copts;
            copts.max_subcompactions = 1;
            CompactionHooks hooks;
            hooks.new_file_number = [&] { return next_file.fetch_add(1, std::memory_order_relaxed); };
            EXPECT_FALSE(
                RunParallelCompaction(fs, dir, icmp, copts, cache, compaction_only, 100, hooks)
                    .has_value());
            fs.SetOperationHook({});
        }

        // 7d. FinishWithRangeDelCut failing on Finish() BOTH during grandparent cut AND
        //     during pending_rotate_ inside Outputs::Add (with empty grandparents)!
        for (const bool with_grandparents : {true, false}) {
            Compaction compaction{
                .level = 0,
                .version = ver,
                .inputs = {{{ver->files(0)[0]}, {}}},
                .grandparents = with_grandparents
                                    ? std::vector<Version::File>(ver->files(2).begin(),
                                                                 ver->files(2).end())
                                    : std::vector<Version::File>{},
                .compact_pointer = l0_main.largest,
                .output_level = 1,
            };
            fs.SetOperationHook([](std::string_view op) -> Status {
                if (op.starts_with("sync ") && op.ends_with(".ldb")) {
                    return std::unexpected(Error::Io("cut finish sync fail"));
                }
                return {};
            });
            CompactionOptions copts;
            copts.target_file_size = 50;
            copts.table_options.block_size = 128;
            copts.max_subcompactions = 1;
            CompactionHooks hooks;
            hooks.new_file_number = [&] { return next_file.fetch_add(1, std::memory_order_relaxed); };
            EXPECT_FALSE(
                RunParallelCompaction(fs, dir, icmp, copts, cache, compaction, 52, hooks)
                    .has_value());
            fs.SetOperationHook({});
        }
    }
}

}  // namespace
}  // namespace modern_leveldb
