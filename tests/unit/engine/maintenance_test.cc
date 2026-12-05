#include "engine/maintenance.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/database.h"
#include "format/internal_key.h"
#include "format/wal_format.h"
#include "format/write_batch.h"
#include "metadata/filenames.h"
#include "metadata/version_set.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/base/result.h"
#include "support/memory_file_system.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/full_filter.h"
#include "table/table_builder.h"
#include "wal/wal_io.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;

std::vector<std::byte> Materialize(ByteView view) {
    return std::vector<std::byte>(view.begin(), view.end());
}

std::string GetValue(DatabaseEngine& db, std::string_view key) {
    std::vector<std::byte> out;
    const Result<bool> found = db.Get(AsBytes(key), out);
    EXPECT_TRUE(found.has_value()) << found.error().ToString();
    if (!found.has_value() || !*found) {
        return "<none>";
    }
    return std::string(AsStringView(out));
}

std::vector<std::pair<std::string, std::string>> ScanAll(DatabaseEngine& db) {
    auto it = db.NewIterator();
    EXPECT_TRUE(it->SeekToFirst().has_value());
    std::vector<std::pair<std::string, std::string>> rows;
    while (it->valid()) {
        rows.emplace_back(std::string(AsStringView(it->key())),
                          std::string(AsStringView(it->value())));
        EXPECT_TRUE(it->Next().has_value());
    }
    return rows;
}

Status PutValue(DatabaseEngine& db, std::string_view key, std::string_view value) {
    EncodedWriteBatch batch;
    batch.Put(AsBytes(key), AsBytes(value));
    return db.Write(batch, false);
}

Status DeleteValue(DatabaseEngine& db, std::string_view key) {
    EncodedWriteBatch batch;
    batch.Delete(AsBytes(key));
    return db.Write(batch, false);
}

bool Exists(const MemoryFileSystem& fs, const std::filesystem::path& path) {
    const Result<bool> result = fs.FileExists(path);
    EXPECT_TRUE(result.has_value());
    return result.value_or(false);
}

void CorruptMetaFilterBlock(MemoryFileSystem& fs, const std::filesystem::path& path,
                            std::string_view meta_key) {
    std::vector<std::byte> bytes = fs.Contents(path).value();
    const auto footer = DecodeFooter(ByteView(bytes).last<FooterSize>());
    ASSERT_TRUE(footer.has_value());
    auto meta_contents = DecodeStoredBlock(ByteView(bytes).subspan(
        static_cast<std::size_t>(footer->metaindex.offset),
        static_cast<std::size_t>(footer->metaindex.size) + BlockTrailerSize));
    ASSERT_TRUE(meta_contents.has_value());
    const auto meta = Block::Create(std::move(*meta_contents));
    ASSERT_TRUE(meta.has_value());
    Block::Iterator mi(*meta, BytewiseComparator());
    ASSERT_TRUE(mi.Seek(AsBytes(meta_key)).has_value());
    ASSERT_TRUE(mi.valid());
    ASSERT_EQ(AsStringView(mi.key()), meta_key);
    ByteView h = mi.value();
    const auto fh = ConsumeBlockHandle(h);
    ASSERT_TRUE(fh.has_value());
    bytes[static_cast<std::size_t>(fh->offset)] ^= std::byte{0xff};
    fs.Write(path, std::move(bytes));
}

std::vector<std::byte> CraftSingleDataBlockTable(
    std::span<const std::pair<std::vector<std::byte>, std::string>> entries,
    ByteView index_separator) {
    BlockBuilder data(16);
    for (const auto& [k, v] : entries) {
        data.Add(k, AsBytes(v));
    }
    const ByteView data_bytes = data.Finish();
    const auto data_trailer = EncodeBlockTrailer(data_bytes, BlockCompression::None);
    std::vector<std::byte> raw(data_bytes.begin(), data_bytes.end());
    raw.insert(raw.end(), data_trailer.begin(), data_trailer.end());
    const BlockHandle data_handle{.offset = 0, .size = data_bytes.size()};

    BlockBuilder meta(16);
    const ByteView meta_bytes = meta.Finish();
    const auto meta_trailer = EncodeBlockTrailer(meta_bytes, BlockCompression::None);
    const BlockHandle meta_handle{.offset = raw.size(), .size = meta_bytes.size()};
    raw.insert(raw.end(), meta_bytes.begin(), meta_bytes.end());
    raw.insert(raw.end(), meta_trailer.begin(), meta_trailer.end());

    BlockBuilder idx(1);
    std::vector<std::byte> encoded_dh;
    AppendBlockHandle(encoded_dh, data_handle);
    idx.Add(index_separator, encoded_dh);
    const ByteView idx_bytes = idx.Finish();
    const auto idx_trailer = EncodeBlockTrailer(idx_bytes, BlockCompression::None);
    const BlockHandle idx_handle{.offset = raw.size(), .size = idx_bytes.size()};
    raw.insert(raw.end(), idx_bytes.begin(), idx_bytes.end());
    raw.insert(raw.end(), idx_trailer.begin(), idx_trailer.end());

    const auto footer = EncodeFooter({.metaindex = meta_handle, .index = idx_handle});
    raw.insert(raw.end(), footer.begin(), footer.end());
    return raw;
}

std::set<std::string> ListFileNames(const MemoryFileSystem& fs,
                                    const std::filesystem::path& dir) {
    const auto listed = fs.ListDirectory(dir);
    EXPECT_TRUE(listed.has_value());
    std::set<std::string> names;
    if (listed.has_value()) {
        for (const auto& name : *listed) {
            names.insert(name.filename().string());
        }
    }
    return names;
}

class ReverseComparator final : public Comparator {
public:
    [[nodiscard]] std::string_view Name() const noexcept override { return "test.reverse"; }
    [[nodiscard]] int Compare(const ByteView& a, const ByteView& b) const noexcept override {
        return -BytewiseComparator().Compare(a, b);
    }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}
};

TEST(MaintenanceTest, DestroyDatabaseHandlesMissingLockedCleanUnrecognizedAndIoErrors) {
    MemoryFileSystem fs;
    const std::filesystem::path dir = "db";

    // 1. Missing directory succeeds idempotently.
    EXPECT_TRUE(DestroyDatabaseEngine(&fs, false, dir).has_value());

    // 2. Open database returns Busy without deleting any files.
    DatabaseEngineOptions opts;
    opts.create_if_missing = true;
    opts.file_system = &fs;
    opts.allow_mmap_reads = false;
    auto opened = DatabaseEngine::Open(opts, dir);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    ASSERT_TRUE(PutValue(**opened, "k1", "v1").has_value());
    ASSERT_TRUE((*opened)->FlushMemTable().has_value());

    const Status busy = DestroyDatabaseEngine(&fs, false, dir);
    ASSERT_FALSE(busy.has_value());
    EXPECT_EQ(busy.error().code(), ErrorCode::Busy);
    EXPECT_EQ(GetValue(**opened, "k1"), "v1");
    ASSERT_TRUE((*opened)->Close().has_value());
    opened->reset();

    // 3. Unrecognized user file is preserved alongside the directory while DB files are removed.
    fs.Write(dir / "user_notes.txt", Materialize(AsBytes("keep-me")));
    fs.Write(TempFileName(dir, 99), Materialize(AsBytes("temp")));
    ASSERT_TRUE(DestroyDatabaseEngine(&fs, false, dir).has_value());
    EXPECT_TRUE(Exists(fs, dir));
    EXPECT_TRUE(Exists(fs, dir / "user_notes.txt"));
    EXPECT_FALSE(Exists(fs, CurrentFileName(dir)));
    EXPECT_FALSE(Exists(fs, LockFileName(dir)));

    // 4. Clean DB directory (no unrecognized files) is completely removed.
    ASSERT_TRUE(fs.RemoveFile(dir / "user_notes.txt").has_value());
    opened = DatabaseEngine::Open(opts, dir);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    ASSERT_TRUE(PutValue(**opened, "k2", "v2").has_value());
    ASSERT_TRUE((*opened)->Close().has_value());
    opened->reset();
    ASSERT_TRUE(DestroyDatabaseEngine(&fs, false, dir).has_value());
    EXPECT_FALSE(Exists(fs, dir));

    // 5. Fault injection at every single filesystem operation in DestroyDatabaseEngine.
    opened = DatabaseEngine::Open(opts, dir);
    ASSERT_TRUE(opened.has_value());
    ASSERT_TRUE(PutValue(**opened, "k3", "v3").has_value());
    ASSERT_TRUE((*opened)->FlushMemTable().has_value());
    ASSERT_TRUE((*opened)->Close().has_value());
    opened->reset();

    const std::size_t baseline_start = fs.operations().size();
    ASSERT_TRUE(DestroyDatabaseEngine(&fs, false, dir).has_value());
    const std::size_t step_count = fs.operations().size() - baseline_start;
    ASSERT_GT(step_count, 0U);
    for (std::size_t step = 0; step < step_count; ++step) {
        SCOPED_TRACE(step);
        MemoryFileSystem step_fs;
        DatabaseEngineOptions step_opts = opts;
        step_opts.file_system = &step_fs;
        auto db = DatabaseEngine::Open(step_opts, dir);
        ASSERT_TRUE(db.has_value());
        ASSERT_TRUE(PutValue(**db, "k3", "v3").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        ASSERT_TRUE((*db)->Close().has_value());
        db->reset();

        step_fs.FailOperation(step_fs.operations().size() + step, Error::Io("destroy io error"));
        const Status failed = DestroyDatabaseEngine(&step_fs, false, dir);
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::Io);
    }
}

TEST(MaintenanceTest, RepairDatabaseResolvesOverlapsPreservingRecencyTombstonesAndDisjointTables) {
    // 1. Damaged older table rewritten to higher number + newer intact table with overwrite &
    //    tombstone + disjoint intact table kept untouched in place at Level 1.
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "overlap-rewrite";
        DatabaseEngineOptions opts;
        opts.create_if_missing = true;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        opts.table_options.filter_policy = BloomFilterPolicy(10);
        opts.table_options.filter_layout = FilterLayout::FullTable;

        auto db = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(db.has_value()) << db.error().ToString();
        // Table 1 (older): k1=old, k2=keep, k3=del_me
        ASSERT_TRUE(PutValue(**db, "k1", "old").has_value());
        ASSERT_TRUE(PutValue(**db, "k2", "keep").has_value());
        ASSERT_TRUE(PutValue(**db, "k3", "del_me").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        // Table 2 (newer, overlapping): k1=new, k3=Deletion
        ASSERT_TRUE(PutValue(**db, "k1", "new").has_value());
        ASSERT_TRUE(DeleteValue(**db, "k3").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        // Table 3 (disjoint): z1=untouched
        ASSERT_TRUE(PutValue(**db, "z1", "untouched").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        ASSERT_TRUE((*db)->Close().has_value());
        db->reset();

        const auto listed = fs.ListDirectory(dir);
        ASSERT_TRUE(listed.has_value());
        std::vector<std::uint64_t> tables;
        for (const auto& name : *listed) {
            const auto parsed = ParseNativeFileName(name);
            if (parsed.has_value() && parsed->type == FileType::Table) {
                tables.push_back(parsed->number);
            }
        }
        std::ranges::sort(tables);
        ASSERT_EQ(tables.size(), 3U);
        const std::uint64_t older_table = tables[0];
        const std::uint64_t disjoint_table = tables[2];

        // Corrupt the filter of the older table so it is rewritten to a HIGHER file number (> tables[1]).
        ASSERT_NO_FATAL_FAILURE(
            CorruptMetaFilterBlock(fs, TableFileName(dir, older_table), FullFilterMetaKey));
        ASSERT_TRUE(fs.RemoveFile(CurrentFileName(dir)).has_value());

        opts.create_if_missing = false;
        ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());

        // Disjoint table must remain untouched at its original file number (not archived in lost/).
        EXPECT_TRUE(Exists(fs, TableFileName(dir, disjoint_table)));
        EXPECT_FALSE(Exists(fs, dir / "lost" / TableFileName(dir, disjoint_table).filename()));

        auto reopened = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        // Get() and NewIterator() MUST agree on the newer value and tombstone!
        EXPECT_EQ(GetValue(**reopened, "k1"), "new");
        EXPECT_EQ(GetValue(**reopened, "k2"), "keep");
        EXPECT_EQ(GetValue(**reopened, "k3"), "<none>");
        EXPECT_EQ(GetValue(**reopened, "z1"), "untouched");
        const std::vector<std::pair<std::string, std::string>> expected_rows{
            {"k1", "new"}, {"k2", "keep"}, {"z1", "untouched"}};
        EXPECT_EQ(ScanAll(**reopened), expected_rows);

        // Post-repair write gets sequence > max_sequence and overrides repaired values.
        ASSERT_TRUE(PutValue(**reopened, "k1", "post_repair").has_value());
        EXPECT_EQ(GetValue(**reopened, "k1"), "post_repair");
        ASSERT_TRUE((*reopened)->Close().has_value());
    }

    // 2. Older table with HIGHER file number (as produced by L1->L2 compaction) + newer L0 table
    //    with LOWER file number + duplicate (user_key, sequence) across tables + multi-file split.
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "overlap-compacted";
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        const InternalKeyComparator icmp(BytewiseComparator());
        TableBuilderOptions bopts;
        bopts.compression = BlockCompression::None;

        // Table 5 (newer sequence 20..50, lower file number 5) with ~600 KiB uncompressed.
        {
            auto wf = fs.OpenWritable(TableFileName(dir, 5));
            ASSERT_TRUE(wf.has_value());
            TableBuilder builder(std::move(*wf), icmp, bopts);
            for (std::uint64_t i = 0; i < 20; ++i) {
                const std::string key = "k" + std::to_string(100 + i);
                const auto ik = InternalKey::Create(AsBytes(key), 20 + i, ValueKind::Value).value();
                ASSERT_TRUE(
                    builder.Add(ik.encoded(), AsBytes(std::string(30 * 1024, 'N'))).has_value());
            }
            ASSERT_TRUE(builder.Finish().has_value());
        }
        // Table 12 (older sequence 1..20 PLUS duplicate ("k100", seq=20), HIGHER file number 12).
        {
            auto wf = fs.OpenWritable(TableFileName(dir, 12));
            ASSERT_TRUE(wf.has_value());
            TableBuilder builder(std::move(*wf), icmp, bopts);
            const auto dup = InternalKey::Create(AsBytes("k100"), 20, ValueKind::Value).value();
            ASSERT_TRUE(
                builder.Add(dup.encoded(), AsBytes(std::string(30 * 1024, 'N'))).has_value());
            for (std::uint64_t i = 0; i < 20; ++i) {
                const std::string key = "k" + std::to_string(100 + i);
                const auto ik = InternalKey::Create(AsBytes(key), 1 + i, ValueKind::Value).value();
                ASSERT_TRUE(
                    builder.Add(ik.encoded(), AsBytes(std::string(30 * 1024, 'O'))).has_value());
            }
            // Extra key beyond Table 5's largest to exercise component_largest extension.
            const auto tail = InternalKey::Create(AsBytes("k999"), 1, ValueKind::Value).value();
            ASSERT_TRUE(
                builder.Add(tail.encoded(), AsBytes(std::string(30 * 1024, 'T'))).has_value());
            ASSERT_TRUE(builder.Finish().has_value());
        }

        DatabaseEngineOptions opts;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        opts.max_file_size = 1 << 20;
        opts.table_options.compression = BlockCompression::None;

        // First test mid-merge split failure (verification failure on the first rolled output
        // table 13 cleans up partial outputs and propagates the I/O error).
        fs.SetOperationHook([](std::string_view op) -> Status {
            if (op == "open_random_access 000013.ldb") {
                return std::unexpected(Error::Io("split output verify failed"));
            }
            return {};
        });
        const Status split_err = RepairDatabaseEngine(opts, dir);
        fs.SetOperationHook({});
        ASSERT_FALSE(split_err.has_value());
        EXPECT_EQ(split_err.error().code(), ErrorCode::Io);
        EXPECT_FALSE(Exists(fs, TableFileName(dir, 13)));

        ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());

        auto reopened = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        const auto st = (*reopened)->GetState();
        ASSERT_TRUE(st.has_value());
        EXPECT_EQ(st->levels[0].file_count, 0U);
        EXPECT_GE(st->levels[1].file_count, 2U);  // split across multiple disjoint L1 files!
        EXPECT_EQ(GetValue(**reopened, "k100"), std::string(30 * 1024, 'N'));
        EXPECT_EQ(GetValue(**reopened, "k119"), std::string(30 * 1024, 'N'));
        EXPECT_EQ(GetValue(**reopened, "k999"), std::string(30 * 1024, 'T'));
        ASSERT_TRUE((*reopened)->Close().has_value());
    }

    // 3. Custom comparator repair.
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "custom-cmp";
        const ReverseComparator reverse_cmp;
        DatabaseEngineOptions opts;
        opts.create_if_missing = true;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        opts.comparator = &reverse_cmp;

        auto db = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(db.has_value()) << db.error().ToString();
        ASSERT_TRUE(PutValue(**db, "a", "1").has_value());
        ASSERT_TRUE(PutValue(**db, "b", "2").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        ASSERT_TRUE(PutValue(**db, "b", "2-new").has_value());
        ASSERT_TRUE(PutValue(**db, "c", "3").has_value());
        ASSERT_TRUE((*db)->Close().has_value());
        db->reset();

        ASSERT_TRUE(fs.RemoveFile(CurrentFileName(dir)).has_value());
        opts.create_if_missing = false;
        ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());

        auto reopened = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        EXPECT_EQ(GetValue(**reopened, "a"), "1");
        EXPECT_EQ(GetValue(**reopened, "b"), "2-new");
        EXPECT_EQ(GetValue(**reopened, "c"), "3");
        const std::vector<std::pair<std::string, std::string>> rev_rows{
            {"c", "3"}, {"b", "2-new"}, {"a", "1"}};
        EXPECT_EQ(ScanAll(**reopened), rev_rows);
        ASSERT_TRUE((*reopened)->Close().has_value());
    }
}

TEST(MaintenanceTest, RepairDatabaseRecoversLogsIntactPartialFilterDamagedAndCorruptTables) {
    class EmptyNameExtractor final : public PrefixExtractor {
    public:
        [[nodiscard]] std::string_view Name() const noexcept override { return ""; }
        [[nodiscard]] bool InDomain(const ByteView&) const noexcept override { return true; }
        [[nodiscard]] ByteView Transform(const ByteView& key) const noexcept override {
            return key;
        }
    };

    // 1. Validation & precondition errors (empty extractor name, missing dir, locked dir, empty dir).
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "db";
        const EmptyNameExtractor empty_name;
        DatabaseEngineOptions bad;
        bad.file_system = &fs;
        bad.table_options.prefix_extractor = &empty_name;
        const Status bad_name = RepairDatabaseEngine(bad, dir);
        ASSERT_FALSE(bad_name.has_value());
        EXPECT_EQ(bad_name.error().code(), ErrorCode::InvalidArgument);

        DatabaseEngineOptions opts;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        const Status missing = RepairDatabaseEngine(opts, dir);
        ASSERT_FALSE(missing.has_value());
        EXPECT_EQ(missing.error().code(), ErrorCode::NotFound);

        // Empty existing directory -> writes valid empty MANIFEST + CURRENT.
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());
        auto reopened = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        const Status busy = RepairDatabaseEngine(opts, dir);
        ASSERT_FALSE(busy.has_value());
        EXPECT_EQ(busy.error().code(), ErrorCode::Busy);
        ASSERT_TRUE((*reopened)->Close().has_value());
    }

    // 2. Comprehensive salvage: WAL corruption/bounds/dedup/mid-log flush, partial table,
    //    corrupt FullBloom1 & PrefixBloom1 filters, unreadable/empty/invalid-kind/out-of-order
    //    tables, external shrink during rewrite, lost/ collisions, regular file named lost,
    //    and crash/error after CURRENT swap.
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "salvage";
        const auto prefix_extractor = NewFixedPrefixExtractor(2);
        DatabaseEngineOptions opts;
        opts.create_if_missing = true;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        opts.memtable_size_threshold = 64 * 1024;
        opts.table_options.compression = BlockCompression::None;
        opts.table_options.filter_policy = BloomFilterPolicy(10);
        opts.table_options.filter_layout = FilterLayout::FullTable;
        opts.table_options.prefix_extractor = prefix_extractor.get();
        opts.table_options.block_size = 1024;

        auto opened = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
        // Table 1 (intact): k01..k05.
        for (int i = 1; i <= 5; ++i) {
            ASSERT_TRUE(PutValue(**opened, "k0" + std::to_string(i), "intact-" + std::to_string(i))
                            .has_value());
        }
        ASSERT_TRUE((*opened)->FlushMemTable().has_value());

        // Table 2 (2nd data block CRC corrupted): m100..m115.
        for (int i = 0; i < 16; ++i) {
            const std::string key = "m" + std::to_string(100 + i);
            ASSERT_TRUE(PutValue(**opened, key, std::string(150, static_cast<char>('a' + i)))
                            .has_value());
        }
        ASSERT_TRUE((*opened)->FlushMemTable().has_value());

        // Table 3 (FullBloom1 filter block corrupted).
        for (int i = 1; i <= 4; ++i) {
            ASSERT_TRUE(PutValue(**opened, "f0" + std::to_string(i), "filter-" + std::to_string(i))
                            .has_value());
        }
        ASSERT_TRUE((*opened)->FlushMemTable().has_value());

        // Table 4 (PrefixBloom1 filter block corrupted).
        for (int i = 1; i <= 4; ++i) {
            ASSERT_TRUE(PutValue(**opened, "p0" + std::to_string(i), "prefix-" + std::to_string(i))
                            .has_value());
        }
        ASSERT_TRUE((*opened)->FlushMemTable().has_value());

        // Unflushed WAL record.
        ASSERT_TRUE(PutValue(**opened, "wal_k", "from_wal").has_value());
        ASSERT_TRUE((*opened)->Close().has_value());
        opened->reset();

        const auto listed = fs.ListDirectory(dir);
        ASSERT_TRUE(listed.has_value());
        std::vector<std::uint64_t> tables;
        for (const auto& name : *listed) {
            const auto parsed = ParseNativeFileName(name);
            if (parsed.has_value() && parsed->type == FileType::Table) {
                tables.push_back(parsed->number);
            }
        }
        std::ranges::sort(tables);
        ASSERT_EQ(tables.size(), 4U);

        // Corrupt 2nd data block of tables[1].
        {
            const std::filesystem::path p = TableFileName(dir, tables[1]);
            std::vector<std::byte> bytes = fs.Contents(p).value();
            ASSERT_GT(bytes.size(), 1500U);
            bytes[1200] ^= std::byte{0xff};
            fs.Write(p, std::move(bytes));
        }
        // Corrupt FullBloom1 of tables[2] and PrefixBloom1 of tables[3].
        ASSERT_NO_FATAL_FAILURE(
            CorruptMetaFilterBlock(fs, TableFileName(dir, tables[2]), FullFilterMetaKey));
        ASSERT_NO_FATAL_FAILURE(CorruptMetaFilterBlock(
            fs, TableFileName(dir, tables[3]), PrefixFilterMetaKey(prefix_extractor->Name())));

        // Add an extra WAL exercising every WAL edge case:
        // - empty batches (seq=0, seq=500, seq=MaxSequenceNumber+2 out-of-range)
        // - malformed write batch
        // - out-of-range 56-bit batch sequences (MaxSequenceNumber+1, MaxSequenceNumber w/ count=2,
        //   UINT64_MAX w/ count=2)
        // - valid batch (seq=600) + duplicate/overlapping sequence batch (seq=600) skipped!
        // - large batch > 64 KiB triggering mid-log FlushRepairMemTable!
        // - physically corrupt WAL chunk with valid length header and bad CRC (WalCorruption!).
        {
            const std::uint64_t extra_log = 80;
            auto wf = fs.OpenWritable(LogFileName(dir, extra_log));
            ASSERT_TRUE(wf.has_value());
            WalWriter writer(std::move(*wf));

            EncodedWriteBatch empty_zero;
            empty_zero.SetSequence(0);
            ASSERT_TRUE(writer.AddRecord(empty_zero.encoded()).has_value());

            EncodedWriteBatch empty_valid;
            empty_valid.SetSequence(500);
            ASSERT_TRUE(writer.AddRecord(empty_valid.encoded()).has_value());

            EncodedWriteBatch empty_overflow;
            empty_overflow.SetSequence(MaxSequenceNumber + 2);
            ASSERT_TRUE(writer.AddRecord(empty_overflow.encoded()).has_value());

            ASSERT_TRUE(writer.AddRecord(AsBytes("not-a-write-batch")).has_value());

            EncodedWriteBatch seq_too_high;
            seq_too_high.SetSequence(MaxSequenceNumber + 1);
            seq_too_high.Put(AsBytes("bad1"), AsBytes("x"));
            ASSERT_TRUE(writer.AddRecord(seq_too_high.encoded()).has_value());

            EncodedWriteBatch seq_span_overflow;
            seq_span_overflow.SetSequence(MaxSequenceNumber);
            seq_span_overflow.Put(AsBytes("bad2a"), AsBytes("x"));
            seq_span_overflow.Put(AsBytes("bad2b"), AsBytes("y"));
            ASSERT_TRUE(writer.AddRecord(seq_span_overflow.encoded()).has_value());

            EncodedWriteBatch seq_wrap;
            seq_wrap.SetSequence(std::numeric_limits<std::uint64_t>::max());
            seq_wrap.Put(AsBytes("bad3a"), AsBytes("x"));
            seq_wrap.Put(AsBytes("bad3b"), AsBytes("y"));
            ASSERT_TRUE(writer.AddRecord(seq_wrap.encoded()).has_value());

            EncodedWriteBatch valid_batch;
            valid_batch.SetSequence(600);
            valid_batch.Put(AsBytes("extra_wal"), AsBytes("recovered"));
            ASSERT_TRUE(writer.AddRecord(valid_batch.encoded()).has_value());

            // Overlapping/duplicate sequence in same log must be skipped cleanly.
            EncodedWriteBatch dup_batch;
            dup_batch.SetSequence(600);
            dup_batch.Put(AsBytes("extra_wal"), AsBytes("duplicate-ignored"));
            ASSERT_TRUE(writer.AddRecord(dup_batch.encoded()).has_value());

            // >64 KiB batch forces mid-log memtable flush during repair.
            EncodedWriteBatch large_batch;
            large_batch.SetSequence(700);
            large_batch.Put(AsBytes("big_wal_1"), AsBytes(std::string(70 * 1024, 'L')));
            ASSERT_TRUE(writer.AddRecord(large_batch.encoded()).has_value());

            EncodedWriteBatch after_large;
            after_large.SetSequence(701);
            after_large.Put(AsBytes("big_wal_2"), AsBytes("after-flush"));
            ASSERT_TRUE(writer.AddRecord(after_large.encoded()).has_value());
            ASSERT_TRUE(writer.Close().has_value());

            // Append a valid-length, bad-CRC WAL Full record (header=7 bytes + 4-byte payload)
            // so WalReader emits WalCorruption (record == nullptr).
            std::vector<std::byte> raw = fs.Contents(LogFileName(dir, extra_log)).value();
            std::array<std::byte, 11> bad_chunk{};
            // Masked CRC = 0 (invalid), length = 4 (little-endian), type = 1 (Full).
            bad_chunk[4] = std::byte{4};
            bad_chunk[5] = std::byte{0};
            bad_chunk[6] = std::byte{1};
            bad_chunk[7] = std::byte{'A'};
            raw.insert(raw.end(), bad_chunk.begin(), bad_chunk.end());
            fs.Write(LogFileName(dir, extra_log), std::move(raw));
        }

        // Empty 0-entry log, unreadable corrupt table, empty 0-entry table,
        // table with invalid ValueKind (9-byte key -> fails ParseInternalKey),
        // and table with descending internal keys (salvages first valid entry!).
        fs.Write(LogFileName(dir, 81), {});
        fs.Write(TableFileName(dir, 82), Materialize(AsBytes("not-an-sstable")));
        {
            const InternalKeyComparator internal_cmp(BytewiseComparator());
            auto wf = fs.OpenWritable(TableFileName(dir, 83));
            ASSERT_TRUE(wf.has_value());
            TableBuilder empty_builder(std::move(*wf), internal_cmp, TableBuilderOptions{});
            ASSERT_TRUE(empty_builder.Finish().has_value());
        }
        {
            // Table 84: 9-byte key with invalid ValueKind byte (0x05) -> hits !parsed.has_value().
            std::vector<std::byte> bad_kind_key(9, std::byte{0});
            bad_kind_key[0] = std::byte{'q'};
            bad_kind_key[1] = std::byte{5};
            const std::array<std::pair<std::vector<std::byte>, std::string>, 1> bad_entries{
                {{bad_kind_key, "val"}}};
            const auto sep = InternalKey::Create(AsBytes("z"), 1, ValueKind::Value).value();
            fs.Write(TableFileName(dir, 84), CraftSingleDataBlockTable(bad_entries, sep.encoded()));
        }
        {
            // Table 85: two valid internal keys in descending order ("oz"@1, "oa"@1) ->
            // hits comparator.Compare(summary.largest, key) >= 0 and salvages "oz" = "first-ok".
            const auto k1 = InternalKey::Create(AsBytes("oz"), 10, ValueKind::Value).value();
            const auto k2 = InternalKey::Create(AsBytes("oa"), 10, ValueKind::Value).value();
            const std::array<std::pair<std::vector<std::byte>, std::string>, 2> unordered{{
                {Materialize(k1.encoded()), "first-ok"},
                {Materialize(k2.encoded()), "second-bad"},
            }};
            const auto sep = InternalKey::Create(AsBytes("z"), 1, ValueKind::Value).value();
            fs.Write(TableFileName(dir, 85), CraftSingleDataBlockTable(unordered, sep.encoded()));
        }
        fs.Write(TempFileName(dir, 86), Materialize(AsBytes("stale-tmp")));
        fs.Write(dir / "keep.txt", Materialize(AsBytes("untouched")));

        // Delete CURRENT so normal DatabaseEngine::Open fails.
        ASSERT_TRUE(fs.RemoveFile(CurrentFileName(dir)).has_value());
        opts.create_if_missing = false;
        EXPECT_FALSE(DatabaseEngine::Open(opts, dir).has_value());

        // If a regular file named "lost" exists, RepairDatabaseEngine fails cleanly BEFORE
        // creating CURRENT and cleans up every newly created .ldb file!
        fs.Write(dir / "lost", Materialize(AsBytes("blocker-file")));
        const std::set<std::string> before_blocked = ListFileNames(fs, dir);
        const Status blocked = RepairDatabaseEngine(opts, dir);
        ASSERT_FALSE(blocked.has_value());
        EXPECT_EQ(blocked.error().code(), ErrorCode::InvalidArgument);
        EXPECT_FALSE(Exists(fs, CurrentFileName(dir)));
        EXPECT_EQ(ListFileNames(fs, dir), before_blocked);
        ASSERT_TRUE(fs.RemoveFile(dir / "lost").has_value());

        // Now RepairDatabase recovers everything salvageable!
        ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());

        auto repaired = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(repaired.has_value()) << repaired.error().ToString();
        EXPECT_EQ(GetValue(**repaired, "k01"), "intact-1");
        EXPECT_EQ(GetValue(**repaired, "k05"), "intact-5");
        EXPECT_EQ(GetValue(**repaired, "m100"), std::string(150, 'a'));
        EXPECT_EQ(GetValue(**repaired, "f01"), "filter-1");
        EXPECT_EQ(GetValue(**repaired, "f04"), "filter-4");
        EXPECT_EQ(GetValue(**repaired, "p01"), "prefix-1");
        EXPECT_EQ(GetValue(**repaired, "p04"), "prefix-4");
        EXPECT_EQ(GetValue(**repaired, "wal_k"), "from_wal");
        EXPECT_EQ(GetValue(**repaired, "extra_wal"), "recovered");
        EXPECT_EQ(GetValue(**repaired, "big_wal_1"), std::string(70 * 1024, 'L'));
        EXPECT_EQ(GetValue(**repaired, "big_wal_2"), "after-flush");
        EXPECT_EQ(GetValue(**repaired, "oz"), "first-ok");
        EXPECT_EQ(GetValue(**repaired, "oa"), "<none>");
        EXPECT_EQ(GetValue(**repaired, "bad1"), "<none>");
        EXPECT_EQ(GetValue(**repaired, "bad2a"), "<none>");
        EXPECT_EQ(GetValue(**repaired, "bad3a"), "<none>");
        EXPECT_TRUE(Exists(fs, dir / "keep.txt"));
        EXPECT_TRUE(Exists(fs, dir / "lost" / TableFileName(dir, 82).filename()));
        EXPECT_TRUE(Exists(fs, dir / "lost" / TableFileName(dir, 83).filename()));
        EXPECT_TRUE(Exists(fs, dir / "lost" / TableFileName(dir, 84).filename()));
        EXPECT_TRUE(Exists(fs, dir / "lost" / TableFileName(dir, 85).filename()));
        ASSERT_TRUE((*repaired)->Close().has_value());
        repaired->reset();

        // Repeated repair collision in lost/: re-create a file with the same name as an already
        // archived file in lost/ and repair again; both copies must be preserved!
        fs.Write(TableFileName(dir, 82), Materialize(AsBytes("second-corrupt")));
        ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());
        EXPECT_TRUE(Exists(fs, dir / "lost" / "000082.ldb"));
        EXPECT_TRUE(Exists(fs, dir / "lost" / "000082.ldb.1"));
    }

    // 3. External table shrink between pass 1 (ScanTableEntries) and pass 2 (RewriteSalvagedPrefix)
    //    hits the !it.valid() guard cleanly and cleans up the partial rewrite.
    {
        class ShrinkingReadFile final : public RandomAccessFile {
        public:
            ShrinkingReadFile(std::vector<std::byte> first, std::vector<std::byte> second)
                : first_(std::move(first)), second_(std::move(second)) {}

            Result<std::size_t> Read(std::uint64_t offset, MutableByteView scratch) const override {
                const std::vector<std::byte>& src =
                    (offset == 0 && zero_reads_++ > 0) ? second_ : first_;
                const std::size_t n = std::min<std::size_t>(
                    scratch.size(), src.size() - static_cast<std::size_t>(offset));
                std::copy_n(src.data() + static_cast<std::ptrdiff_t>(offset), n, scratch.data());
                return n;
            }

        private:
            std::vector<std::byte> first_;
            std::vector<std::byte> second_;
            mutable int zero_reads_ = 0;
        };

        class ShrinkingFileSystem final : public FileSystem {
        public:
            ShrinkingFileSystem(MemoryFileSystem& inner, std::filesystem::path target,
                                std::vector<std::byte> first, std::vector<std::byte> second)
                : inner_(inner),
                  target_(std::move(target)),
                  first_(std::move(first)),
                  second_(std::move(second)) {}

            Result<std::unique_ptr<SequentialFile>> OpenSequential(
                const std::filesystem::path& p) override {
                return inner_.OpenSequential(p);
            }
            Result<std::unique_ptr<RandomAccessFile>> OpenRandomAccess(
                const std::filesystem::path& p, std::optional<std::uint64_t> sz) override {
                if (p == target_) {
                    return std::make_unique<ShrinkingReadFile>(first_, second_);
                }
                return inner_.OpenRandomAccess(p, sz);
            }
            Result<std::unique_ptr<WritableFile>> OpenWritable(
                const std::filesystem::path& p) override {
                return inner_.OpenWritable(p);
            }
            Result<std::unique_ptr<WritableFile>> OpenAppendable(
                const std::filesystem::path& p) override {
                return inner_.OpenAppendable(p);
            }
            Result<bool> FileExists(const std::filesystem::path& p) const override {
                return inner_.FileExists(p);
            }
            Result<std::vector<std::filesystem::path>> ListDirectory(
                const std::filesystem::path& p) const override {
                return inner_.ListDirectory(p);
            }
            Result<std::uint64_t> FileSize(const std::filesystem::path& p) const override {
                return inner_.FileSize(p);
            }
            Status CreateDir(const std::filesystem::path& p) override {
                return inner_.CreateDir(p);
            }
            Status RemoveFile(const std::filesystem::path& p) override {
                return inner_.RemoveFile(p);
            }
            Status RemoveDir(const std::filesystem::path& p) override {
                return inner_.RemoveDir(p);
            }
            Status RenameFile(const std::filesystem::path& s,
                              const std::filesystem::path& d) override {
                return inner_.RenameFile(s, d);
            }
            Status SyncDirectory(const std::filesystem::path& p) override {
                return inner_.SyncDirectory(p);
            }
            Result<std::unique_ptr<FileLock>> LockFile(const std::filesystem::path& p) override {
                return inner_.LockFile(p);
            }

        private:
            MemoryFileSystem& inner_;
            std::filesystem::path target_;
            std::vector<std::byte> first_;
            std::vector<std::byte> second_;
        };

        MemoryFileSystem fs;
        const std::filesystem::path dir = "shrink-mid-rewrite";
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        const auto sep = InternalKey::Create(AsBytes("z"), 1, ValueKind::Value).value();
        const auto a1 = InternalKey::Create(AsBytes("a1"), 1, ValueKind::Value).value();
        const auto a2 = InternalKey::Create(AsBytes("a2"), 1, ValueKind::Value).value();
        const auto a0 = InternalKey::Create(AsBytes("a0"), 1, ValueKind::Value).value();
        const std::array<std::pair<std::vector<std::byte>, std::string>, 3> three_entries{{
            {Materialize(a1.encoded()), "vvvv"},
            {Materialize(a2.encoded()), "wwww"},
            {Materialize(a0.encoded()), "xxxx"},
        }};
        std::vector<std::byte> orig_table = CraftSingleDataBlockTable(three_entries, sep.encoded());
        const auto orig_footer = DecodeFooter(ByteView(orig_table).last<FooterSize>()).value();
        auto orig_idx_raw =
            DecodeStoredBlock(ByteView(orig_table)
                                  .subspan(static_cast<std::size_t>(orig_footer.index.offset),
                                           static_cast<std::size_t>(orig_footer.index.size) +
                                               BlockTrailerSize))
                .value();
        const auto orig_idx = Block::Create(std::move(orig_idx_raw)).value();
        const InternalKeyComparator orig_icmp(BytewiseComparator());
        Block::Iterator ii(orig_idx, orig_icmp, BlockKeyFormat::Internal);
        ASSERT_TRUE(ii.SeekToFirst().has_value());
        ByteView hv = ii.value();
        const BlockHandle data_handle = ConsumeBlockHandle(hv).value();

        // Craft a 1-entry data block whose finished size equals data_handle.size exactly.
        BlockBuilder probe(16);
        probe.Add(a1.encoded(), AsBytes(""));
        const std::size_t base_size = probe.Finish().size();
        ASSERT_GE(data_handle.size, base_size);
        const std::string padded_val(static_cast<std::size_t>(data_handle.size) - base_size, 'p');
        BlockBuilder shrunk_block(16);
        shrunk_block.Add(a1.encoded(), AsBytes(padded_val));
        const ByteView shrunk_bytes = shrunk_block.Finish();
        ASSERT_EQ(shrunk_bytes.size(), data_handle.size);
        const auto shrunk_trailer = EncodeBlockTrailer(shrunk_bytes, BlockCompression::None);

        std::vector<std::byte> mutated = orig_table;
        std::ranges::copy(shrunk_bytes, mutated.begin());
        std::ranges::copy(shrunk_trailer,
                          mutated.begin() + static_cast<std::ptrdiff_t>(shrunk_bytes.size()));

        const std::filesystem::path tbl_path = TableFileName(dir, 1);
        fs.Write(tbl_path, orig_table);
        ShrinkingFileSystem shrink_fs(fs, tbl_path, orig_table, mutated);

        DatabaseEngineOptions opts;
        opts.file_system = &shrink_fs;
        opts.allow_mmap_reads = false;
        const Status shrunk_err = RepairDatabaseEngine(opts, dir);
        ASSERT_FALSE(shrunk_err.has_value());
        EXPECT_EQ(shrunk_err.error().code(), ErrorCode::Corruption);
        EXPECT_FALSE(Exists(fs, TableFileName(dir, 2)));
    }

    // 4. Crash / archival failure AFTER CURRENT swap must leave the database openable without
    //    replaying old corrupt .log files (because log_number = manifest_number!).
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "post-current-crash";
        DatabaseEngineOptions opts;
        opts.create_if_missing = true;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        auto db = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(db.has_value());
        ASSERT_TRUE(PutValue(**db, "a", "1").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        ASSERT_TRUE(PutValue(**db, "b", "2").has_value());
        ASSERT_TRUE((*db)->Close().has_value());
        db->reset();

        // Add a malformed record to the old WAL that normal Open() would reject if replayed.
        const auto listed_logs = fs.ListDirectory(dir);
        ASSERT_TRUE(listed_logs.has_value());
        for (const auto& name : *listed_logs) {
            const auto parsed = ParseNativeFileName(name);
            if (parsed.has_value() && parsed->type == FileType::Log) {
                std::vector<std::byte> raw = fs.Contents(dir / name).value();
                auto wf = fs.OpenWritable(dir / name);
                ASSERT_TRUE(wf.has_value());
                ASSERT_TRUE((*wf)->Append(raw).has_value());
                WalWriter w(std::move(*wf));
                ASSERT_TRUE(w.AddRecord(AsBytes("corrupt-batch-not-for-open")).has_value());
                ASSERT_TRUE(w.Close().has_value());
            }
        }
        ASSERT_TRUE(fs.RemoveFile(CurrentFileName(dir)).has_value());

        // Fail every archival rename into lost/ (after CURRENT swap succeeded!) so the old
        // corrupt .log file remains in directory.
        fs.SetOperationHook([](std::string_view op) -> Status {
            if (op.starts_with("rename ") && !op.ends_with(" CURRENT")) {
                return std::unexpected(Error::Io("archival rename failed after CURRENT swap"));
            }
            return {};
        });
        opts.create_if_missing = false;
        const Status err = RepairDatabaseEngine(opts, dir);
        fs.SetOperationHook({});
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().code(), ErrorCode::Io);

        // Database MUST STILL OPEN cleanly and return both flushed and salvaged WAL data!
        auto reopened = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        EXPECT_EQ(GetValue(**reopened, "a"), "1");
        EXPECT_EQ(GetValue(**reopened, "b"), "2");
        ASSERT_TRUE((*reopened)->Close().has_value());
    }

    // 5. FileNumberLimit exact boundary: FileNumberLimit - 4 repairs cleanly and opens cleanly;
    //    overflows during log flush, rewrite, merge, manifest, and next-file return Corruption
    //    with zero leaked files.
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "limit-ok";
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        fs.Write(TempFileName(dir, FileNumberLimit - 4), Materialize(AsBytes("high")));
        DatabaseEngineOptions opts;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());
        auto reopened = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        ASSERT_TRUE((*reopened)->Close().has_value());
    }
    for (const std::uint64_t high_num :
         {FileNumberLimit - 2, FileNumberLimit - 3, FileNumberLimit - 4}) {
        SCOPED_TRACE(high_num);
        MemoryFileSystem fs;
        const std::filesystem::path dir = "limit-log";
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        fs.Write(TableFileName(dir, high_num), Materialize(AsBytes("bad")));
        auto wf = fs.OpenWritable(LogFileName(dir, 1));
        ASSERT_TRUE(wf.has_value());
        WalWriter writer(std::move(*wf));
        EncodedWriteBatch batch;
        batch.SetSequence(1);
        batch.Put(AsBytes("k"), AsBytes("v"));
        ASSERT_TRUE(writer.AddRecord(batch.encoded()).has_value());
        ASSERT_TRUE(writer.Close().has_value());

        std::set<std::string> before = ListFileNames(fs, dir);
        before.insert("LOCK");
        DatabaseEngineOptions opts;
        opts.file_system = &fs;
        const Status err = RepairDatabaseEngine(opts, dir);
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().code(), ErrorCode::Corruption);
        EXPECT_EQ(ListFileNames(fs, dir), before);
    }
    // Hit AllocateFileNumber overflow during SalvageTable rewrite and during MergeOverlappingComponent.
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "limit-rewrite";
        DatabaseEngineOptions opts;
        opts.create_if_missing = true;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        opts.table_options.filter_policy = BloomFilterPolicy(10);
        opts.table_options.filter_layout = FilterLayout::FullTable;
        auto db = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(db.has_value());
        ASSERT_TRUE(PutValue(**db, "a", "1").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        ASSERT_TRUE((*db)->Close().has_value());
        db->reset();
        const auto listed_rewrite = fs.ListDirectory(dir);
        ASSERT_TRUE(listed_rewrite.has_value());
        for (const auto& name : *listed_rewrite) {
            const auto parsed = ParseNativeFileName(name);
            if (parsed.has_value() && parsed->type == FileType::Table) {
                ASSERT_NO_FATAL_FAILURE(
                    CorruptMetaFilterBlock(fs, dir / name, FullFilterMetaKey));
            } else if (parsed.has_value() && parsed->type == FileType::Log) {
                ASSERT_TRUE(fs.RemoveFile(dir / name).has_value());
            }
        }
        fs.Write(DescriptorFileName(dir, FileNumberLimit - 2), {});
        const Status err = RepairDatabaseEngine(opts, dir);
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().code(), ErrorCode::Corruption);
    }
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "limit-merge";
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        const InternalKeyComparator icmp(BytewiseComparator());
        for (const std::uint64_t num : {std::uint64_t{1}, std::uint64_t{2}}) {
            auto wf = fs.OpenWritable(TableFileName(dir, num));
            ASSERT_TRUE(wf.has_value());
            TableBuilder builder(std::move(*wf), icmp, TableBuilderOptions{});
            const auto ik = InternalKey::Create(AsBytes("k"), num, ValueKind::Value).value();
            ASSERT_TRUE(builder.Add(ik.encoded(), AsBytes("v")).has_value());
            ASSERT_TRUE(builder.Finish().has_value());
        }
        fs.Write(DescriptorFileName(dir, FileNumberLimit - 2), {});
        DatabaseEngineOptions opts;
        opts.file_system = &fs;
        const Status err = RepairDatabaseEngine(opts, dir);
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().code(), ErrorCode::Corruption);
    }

    // 6. Mid-log flush failure path.
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "mid-log-fail";
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        auto wf = fs.OpenWritable(LogFileName(dir, 1));
        ASSERT_TRUE(wf.has_value());
        WalWriter w(std::move(*wf));
        EncodedWriteBatch big;
        big.SetSequence(1);
        big.Put(AsBytes("w1"), AsBytes(std::string(66 * 1024, 'W')));
        ASSERT_TRUE(w.AddRecord(big.encoded()).has_value());
        ASSERT_TRUE(w.Close().has_value());
        fs.SetOperationHook([](std::string_view op) -> Status {
            if (op.starts_with("open_writable ") && op.ends_with(".ldb")) {
                return std::unexpected(Error::Io("mid-log flush open failed"));
            }
            return {};
        });
        DatabaseEngineOptions opts;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        opts.memtable_size_threshold = 64 * 1024;
        const Status err = RepairDatabaseEngine(opts, dir);
        fs.SetOperationHook({});
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().code(), ErrorCode::Io);
    }
}

TEST(MaintenanceTest, RepairDatabaseHandlesIoFaultsAtEveryStepWithoutLeakingOutputs) {
    const auto build_fixture = [](MemoryFileSystem& fs, const std::filesystem::path& dir,
                                  DatabaseEngineOptions& opts) {
        opts = DatabaseEngineOptions{};
        opts.create_if_missing = true;
        opts.file_system = &fs;
        opts.allow_mmap_reads = false;
        opts.table_options.compression = BlockCompression::None;
        opts.table_options.filter_policy = BloomFilterPolicy(10);
        opts.table_options.filter_layout = FilterLayout::FullTable;
        opts.table_options.block_size = 1024;
        auto db = DatabaseEngine::Open(opts, dir);
        ASSERT_TRUE(db.has_value());
        // Disjoint intact table: a1.
        ASSERT_TRUE(PutValue(**db, "a1", "1").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        // Overlapping table 1 (3 x 600B > MinBlockSize=1024 -> 2 blocks so AddTrusted flushes;
        // filter corrupted -> fallback + rewrite + merge!).
        ASSERT_TRUE(PutValue(**db, "m10", std::string(600, 'x')).has_value());
        ASSERT_TRUE(PutValue(**db, "m11", std::string(600, 'x')).has_value());
        ASSERT_TRUE(PutValue(**db, "m12", std::string(600, 'x')).has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        // Overlapping table 2 (pre-repair intact, overlaps m10..m12 -> merge with newly_created!).
        ASSERT_TRUE(PutValue(**db, "m10", std::string(600, 'y')).has_value());
        ASSERT_TRUE(PutValue(**db, "m11", std::string(600, 'y')).has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        // Unflushed WAL record.
        ASSERT_TRUE(PutValue(**db, "w0", "tail").has_value());
        ASSERT_TRUE((*db)->Close().has_value());
        db->reset();

        const auto listed_tables = fs.ListDirectory(dir);
        ASSERT_TRUE(listed_tables.has_value());
        std::vector<std::uint64_t> tables;
        for (const auto& name : *listed_tables) {
            const auto parsed = ParseNativeFileName(name);
            if (parsed.has_value() && parsed->type == FileType::Table) {
                tables.push_back(parsed->number);
            }
        }
        std::ranges::sort(tables);
        ASSERT_EQ(tables.size(), 3U);
        ASSERT_NO_FATAL_FAILURE(
            CorruptMetaFilterBlock(fs, TableFileName(dir, tables[1]), FullFilterMetaKey));
    };

    MemoryFileSystem baseline_fs;
    DatabaseEngineOptions baseline_opts;
    const std::filesystem::path dir = "fault-repair";
    ASSERT_NO_FATAL_FAILURE(build_fixture(baseline_fs, dir, baseline_opts));
    const std::size_t start_op = baseline_fs.operations().size();
    ASSERT_TRUE(RepairDatabaseEngine(baseline_opts, dir).has_value());
    const std::size_t total_ops = baseline_fs.operations().size() - start_op;
    ASSERT_GT(total_ops, 0U);

    const std::size_t current_swap_step = [&]() {
        for (std::size_t k = 0; k < total_ops; ++k) {
            const std::string& op = baseline_fs.operations()[start_op + k];
            if (op.starts_with("rename ") && op.ends_with(" CURRENT")) {
                return k;
            }
        }
        return total_ops;
    }();

    for (std::size_t step = 0; step < total_ops; ++step) {
        SCOPED_TRACE(step);
        MemoryFileSystem step_fs;
        DatabaseEngineOptions step_opts;
        ASSERT_NO_FATAL_FAILURE(build_fixture(step_fs, dir, step_opts));
        const std::set<std::string> before = ListFileNames(step_fs, dir);
        const std::string target_op = baseline_fs.operations()[start_op + step];
        step_fs.FailOperation(step_fs.operations().size() + step, Error::Io("repair io fail"));
        const Status failed = RepairDatabaseEngine(step_opts, dir);
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::Io);

        // Before CURRENT swap (rename *.dbtmp -> CURRENT), zero newly created .ldb or MANIFEST
        // files may remain leaked in the directory!
        if (step <= current_swap_step) {
            for (const std::string& name : ListFileNames(step_fs, dir)) {
                if (name == "lost") {
                    continue;
                }
                EXPECT_TRUE(before.contains(name))
                    << "leaked file " << name << " after failing op: " << target_op;
            }
        }
    }
}

TEST(MaintenanceTest, RepairPreservesRangeTombstonesAcrossOverlapAndCorruptedFilters) {
    MemoryFileSystem fs;
    const std::filesystem::path dir = "repair-rdel-ribbon";
    ASSERT_TRUE(fs.CreateDir(dir).has_value());
    const InternalKeyComparator icmp(BytewiseComparator());

    // Table 1: point keys a..z @ seq 10.
    {
        auto wf = fs.OpenWritable(TableFileName(dir, 1));
        ASSERT_TRUE(wf.has_value());
        TableBuilderOptions bopts;
        bopts.filter_policy = BloomFilterPolicy(10);
        bopts.filter_layout = FilterLayout::Ribbon;
        TableBuilder builder(std::move(*wf), icmp, bopts);
        for (char c = 'a'; c <= 'z'; ++c) {
            const std::string k(1, c);
            const auto ik = InternalKey::Create(AsBytes(k), 10, ValueKind::Value).value();
            ASSERT_TRUE(builder.Add(ik.encoded(), AsBytes("old_" + k)).has_value());
        }
        {
            const auto ik_end = InternalKey::Create(AsBytes("z9"), 10, ValueKind::Value).value();
            ASSERT_TRUE(builder.Add(ik_end.encoded(), AsBytes("old_z9")).has_value());
        }
        // Narrower tombstone strictly inside ["a", "z9"] covers non-extending bounds path!
        ASSERT_TRUE(builder.AddRangeDeletion(AsBytes("d"), AsBytes("f"), 12).has_value());
        ASSERT_TRUE(builder.Finish().has_value());
    }

    // Table 2: range-tombstone-only ["b", "y") @ seq 20 (exercises empty smallest/largest +
    // has_data via has_range_deletions() + overlap bridging!).
    {
        auto wf = fs.OpenWritable(TableFileName(dir, 2));
        ASSERT_TRUE(wf.has_value());
        TableBuilderOptions bopts;
        bopts.filter_policy = BloomFilterPolicy(10);
        bopts.filter_layout = FilterLayout::Ribbon;
        TableBuilder builder(std::move(*wf), icmp, bopts);
        ASSERT_TRUE(builder.AddRangeDeletion(AsBytes("b"), AsBytes("y"), 20).has_value());
        ASSERT_TRUE(builder.Finish().has_value());
    }

    // Table 3: point key "m"@30 + wider range tombstone ["a5", "z5")@15 (extends BOTH smallest
    // and largest beyond point key "m") with a corrupted Ribbon filter (exercises
    // RewriteSalvagedPrefix preserving range_tombstones()!).
    {
        const std::filesystem::path p3 = TableFileName(dir, 3);
        auto wf = fs.OpenWritable(p3);
        ASSERT_TRUE(wf.has_value());
        TableBuilderOptions bopts;
        bopts.filter_policy = BloomFilterPolicy(10);
        bopts.filter_layout = FilterLayout::Ribbon;
        TableBuilder builder(std::move(*wf), icmp, bopts);
        const auto ik = InternalKey::Create(AsBytes("m"), 30, ValueKind::Value).value();
        ASSERT_TRUE(builder.Add(ik.encoded(), AsBytes("resurrected_m")).has_value());
        ASSERT_TRUE(builder.AddRangeDeletion(AsBytes("a5"), AsBytes("z5"), 15).has_value());
        ASSERT_TRUE(builder.Finish().has_value());

        // Corrupt the Ribbon filter payload byte in Table 3 so Table::Open falls back to no_filter
        // and triggers RewriteSalvagedPrefix!
        std::vector<std::byte> raw = fs.Contents(p3).value();
        const auto footer = DecodeFooter(ByteView(raw).last<FooterSize>()).value();
        auto meta_raw = DecodeStoredBlock(
            ByteView(raw).subspan(static_cast<std::size_t>(footer.metaindex.offset),
                                  static_cast<std::size_t>(footer.metaindex.size) +
                                      BlockTrailerSize)).value();
        const auto meta_blk = Block::Create(std::move(meta_raw)).value();
        Block::Iterator mit(meta_blk, BytewiseComparator());
        ASSERT_TRUE(mit.Seek(AsBytes("filter.modern_leveldb.FullRibbon1")).has_value() && mit.valid());
        ByteView hv = mit.value();
        const BlockHandle fhandle = ConsumeBlockHandle(hv).value();
        raw[static_cast<std::size_t>(fhandle.offset)] ^= std::byte{0xff};
        fs.Write(p3, raw);
    }

    DatabaseEngineOptions opts;
    opts.file_system = &fs;
    opts.allow_mmap_reads = false;
    opts.table_options.filter_policy = BloomFilterPolicy(10);
    opts.table_options.filter_layout = FilterLayout::Ribbon;
    ASSERT_TRUE(RepairDatabaseEngine(opts, dir).has_value());

    opts.create_if_missing = false;
    auto db = DatabaseEngine::Open(opts, dir);
    ASSERT_TRUE(db.has_value()) << db.error().ToString();
    EXPECT_EQ(GetValue(**db, "a"), "old_a");
    std::vector<std::byte> missing_val;
    EXPECT_FALSE((*db)->Get(AsBytes("b"), missing_val).value());
    EXPECT_EQ(GetValue(**db, "m"), "resurrected_m");
    EXPECT_FALSE((*db)->Get(AsBytes("x"), missing_val).value());
    EXPECT_FALSE((*db)->Get(AsBytes("y"), missing_val).value());  // covered by Table 3 ["a5", "z5")@15!
    EXPECT_FALSE((*db)->Get(AsBytes("z"), missing_val).value());  // "z" < "z5", also covered!
    EXPECT_EQ(GetValue(**db, "z9"), "old_z9");
    ASSERT_TRUE((*db)->Close().has_value());

    // Also verify RepairDatabase when a range tombstone covers 100% of an overlapping
    // component (all keys dropped -> builder remains nullptr at end of merge!).
    {
        MemoryFileSystem fs_all;
        const std::filesystem::path dir_all = "repair-rdel-all-dropped";
        ASSERT_TRUE(fs_all.CreateDir(dir_all).has_value());
        {
            auto wf = fs_all.OpenWritable(TableFileName(dir_all, 1));
            ASSERT_TRUE(wf.has_value());
            TableBuilder b(std::move(*wf), icmp, TableBuilderOptions{});
            const auto ik = InternalKey::Create(AsBytes("k1"), 5, ValueKind::Value).value();
            ASSERT_TRUE(b.Add(ik.encoded(), AsBytes("v1")).has_value());
            ASSERT_TRUE(b.Finish().has_value());
        }
        {
            auto wf = fs_all.OpenWritable(TableFileName(dir_all, 2));
            ASSERT_TRUE(wf.has_value());
            TableBuilder b(std::move(*wf), icmp, TableBuilderOptions{});
            ASSERT_TRUE(b.AddRangeDeletion(AsBytes("a"), AsBytes("z"), 10).has_value());
            ASSERT_TRUE(b.Finish().has_value());
        }
        DatabaseEngineOptions all_opts;
        all_opts.file_system = &fs_all;
        all_opts.allow_mmap_reads = false;
        ASSERT_TRUE(RepairDatabaseEngine(all_opts, dir_all).has_value());
        auto reopened = DatabaseEngine::Open(all_opts, dir_all);
        ASSERT_TRUE(reopened.has_value()) << reopened.error().ToString();
        EXPECT_FALSE((*reopened)->Get(AsBytes("k1"), missing_val).value());
        ASSERT_TRUE((*reopened)->Close().has_value());
    }
}

}  // namespace
}  // namespace modern_leveldb
