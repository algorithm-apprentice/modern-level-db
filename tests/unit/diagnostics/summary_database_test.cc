#include "diagnostics/summary_database.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/database.h"
#include "format/internal_key.h"
#include "format/write_batch.h"
#include "metadata/filenames.h"
#include "metadata/version_edit.h"
#include "metadata/version_set.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"
#include "support/memory_file_system.h"
#include "wal/wal_io.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;

class SummaryOutput final : public WritableFile {
public:
    explicit SummaryOutput(std::optional<std::size_t> fail_at = std::nullopt) : fail_at_(fail_at) {}

    Status Append(ByteView data) override {
        if (fail_at_ == appends_) {
            return std::unexpected(Error::Io("summary output failed"));
        }
        text_.append(AsStringView(data));
        ++appends_;
        return {};
    }
    Status Flush() override { return {}; }
    Status Sync() override { return {}; }
    Status Close() override { return {}; }

    [[nodiscard]] const std::string& text() const noexcept { return text_; }

private:
    std::optional<std::size_t> fail_at_;
    std::size_t appends_ = 0;
    std::string text_;
};

std::vector<std::byte> Bytes(std::string_view text) {
    const ByteView view = AsBytes(text);
    return {view.begin(), view.end()};
}

Status PutValue(DatabaseEngine& db, std::string_view key, std::string_view value) {
    EncodedWriteBatch batch;
    batch.Put(AsBytes(key), AsBytes(value));
    return db.Write(batch, false);
}

TEST(SummaryDatabaseTest, SummarizesMultiLevelDatabaseOrphansMissingAndCustomComparator) {
    class CustomComparator final : public Comparator {
    public:
        [[nodiscard]] std::string_view Name() const noexcept override {
            return "test.custom'cmp";
        }
        [[nodiscard]] int Compare(const ByteView& a, const ByteView& b) const noexcept override {
            return BytewiseComparator().Compare(a, b);
        }
        void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
        void FindShortSuccessor(std::vector<std::byte>&) const override {}
    };

    MemoryFileSystem fs;
    const std::filesystem::path dir = "summary-db";
    const CustomComparator custom;
    DatabaseEngineOptions opts;
    opts.create_if_missing = true;
    opts.file_system = &fs;
    opts.allow_mmap_reads = false;
    opts.comparator = &custom;

    auto opened = DatabaseEngine::Open(opts, dir);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    // Write overlapping keys across multiple flushes and compact so MANIFEST records real
    // deleted_files() edits AND spans multiple live levels (L0 + L1/L2).
    ASSERT_TRUE(PutValue(**opened, "a", "1").has_value());
    ASSERT_TRUE((*opened)->FlushMemTable().has_value());
    ASSERT_TRUE(PutValue(**opened, "a", "2").has_value());
    ASSERT_TRUE((*opened)->FlushMemTable().has_value());
    ASSERT_TRUE((*opened)->CompactRange(std::nullopt, std::nullopt).has_value());
    ASSERT_TRUE(PutValue(**opened, "a", "3").has_value());
    ASSERT_TRUE((*opened)->FlushMemTable().has_value());
    ASSERT_TRUE(PutValue(**opened, "a", "4").has_value());
    ASSERT_TRUE((*opened)->FlushMemTable().has_value());
    ASSERT_TRUE(PutValue(**opened, "c", "5").has_value());
    ASSERT_TRUE((*opened)->Close().has_value());
    opened->reset();

    // Add an orphan .ldb, a .dbtmp, an unrecognized file, and a lost/ subdirectory.
    fs.Write(TableFileName(dir, 900), Bytes("orphan-table"));
    fs.Write(TempFileName(dir, 901), Bytes("tmp"));
    fs.Write(dir / "notes.txt", Bytes("user"));
    ASSERT_TRUE(fs.CreateDir(dir / "lost").has_value());

    // Delete one live table to verify missing_tables detection.
    const auto listed = fs.ListDirectory(dir);
    ASSERT_TRUE(listed.has_value());
    std::uint64_t live_table_to_delete = 0;
    for (const auto& entry : *listed) {
        const auto parsed = ParseNativeFileName(entry);
        if (parsed.has_value() && parsed->type == FileType::Table && parsed->number != 900) {
            live_table_to_delete = parsed->number;
            break;
        }
    }
    ASSERT_NE(live_table_to_delete, 0U);
    ASSERT_TRUE(fs.RemoveFile(TableFileName(dir, live_table_to_delete)).has_value());

    SummaryOutput out;
    ASSERT_TRUE(SummarizeDatabase(fs, dir, out).has_value());
    EXPECT_NE(out.text().find("summary version=1 directory='summary-db' current='MANIFEST-"),
              std::string::npos);
    EXPECT_NE(out.text().find("comparator='test.custom\\'cmp'"), std::string::npos);
    EXPECT_NE(out.text().find("level=0 "), std::string::npos);
    EXPECT_NE(out.text().find("level=6 "), std::string::npos);
    EXPECT_NE(out.text().find("disk_temps=1 disk_other=2 missing_tables=1 orphan_tables=1"),
              std::string::npos);

    // Output write failures at header, level line, and totals line propagate cleanly.
    for (std::size_t fail_line : {std::size_t{0}, std::size_t{1}, std::size_t{8}}) {
        SCOPED_TRACE(fail_line);
        SummaryOutput failing(fail_line);
        const Status err = SummarizeDatabase(fs, dir, failing);
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().code(), ErrorCode::Io);
    }
}

TEST(SummaryDatabaseTest, RejectsCorruptAndMalformedCurrentManifestAndIoFailures) {
    // 1. Missing directory.
    {
        MemoryFileSystem fs;
        SummaryOutput out;
        const Status err = SummarizeDatabase(fs, "missing", out);
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().code(), ErrorCode::NotFound);
    }

    // 2. Missing CURRENT, invalid CURRENT, oversized CURRENT, oversized Read().
    {
        MemoryFileSystem fs;
        const std::filesystem::path dir = "bad-current";
        ASSERT_TRUE(fs.CreateDir(dir).has_value());
        SummaryOutput out;
        EXPECT_EQ(SummarizeDatabase(fs, dir, out).error().code(), ErrorCode::NotFound);

        fs.Write(CurrentFileName(dir), Bytes("NOT-A-MANIFEST\n"));
        EXPECT_EQ(SummarizeDatabase(fs, dir, out).error().code(), ErrorCode::Corruption);

        fs.Write(CurrentFileName(dir), Bytes(std::string(5000, 'A')));
        EXPECT_EQ(SummarizeDatabase(fs, dir, out).error().code(), ErrorCode::Corruption);

        // Oversized SequentialFile::Read return value triggers ErrorCode::Io.
        class OversizedReadFile final : public SequentialFile {
        public:
            Result<std::size_t> Read(MutableByteView output) override { return output.size() + 1; }
        };
        class OversizedFs final : public FileSystem {
        public:
            explicit OversizedFs(MemoryFileSystem& inner) : inner_(inner) {}
            Result<std::unique_ptr<SequentialFile>> OpenSequential(
                const std::filesystem::path&) override {
                return std::make_unique<OversizedReadFile>();
            }
            Result<std::unique_ptr<RandomAccessFile>> OpenRandomAccess(
                const std::filesystem::path& p, std::optional<std::uint64_t> s) override {
                return inner_.OpenRandomAccess(p, s);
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
        };
        OversizedFs oversized(fs);
        EXPECT_EQ(SummarizeDatabase(oversized, dir, out).error().code(), ErrorCode::Io);
    }

    // 3. Corrupt MANIFEST variants: missing file, bad WAL frame, bad VersionEdit, comparator
    //    mismatch, missing required fields (comparator, log_number, next_file, last_sequence),
    //    and uint64 byte total overflow (both within a level and across levels).
    {
        const auto setup_manifest = [](MemoryFileSystem& fs, const std::filesystem::path& dir,
                                       const std::vector<VersionEdit>& edits) {
            ASSERT_TRUE(fs.CreateDir(dir).has_value());
            fs.Write(CurrentFileName(dir), Bytes(CurrentFileContents(1)));
            auto wf = fs.OpenWritable(DescriptorFileName(dir, 1));
            ASSERT_TRUE(wf.has_value());
            WalWriter w(std::move(*wf));
            for (const VersionEdit& edit : edits) {
                ASSERT_TRUE(w.AddRecord(edit.Encode()).has_value());
            }
            ASSERT_TRUE(w.Close().has_value());
        };

        // Missing MANIFEST file.
        {
            MemoryFileSystem fs;
            ASSERT_TRUE(fs.CreateDir("d").has_value());
            fs.Write(CurrentFileName("d"), Bytes(CurrentFileContents(1)));
            SummaryOutput out;
            EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::NotFound);
        }
        // Corrupt WAL frame inside MANIFEST (valid length=4, bad CRC) preserves offset context.
        {
            MemoryFileSystem fs;
            ASSERT_TRUE(fs.CreateDir("d").has_value());
            fs.Write(CurrentFileName("d"), Bytes(CurrentFileContents(1)));
            std::vector<std::byte> bad_wal(11, std::byte{0});
            bad_wal[4] = std::byte{4};
            bad_wal[6] = std::byte{1};
            fs.Write(DescriptorFileName("d", 1), std::move(bad_wal));
            SummaryOutput out;
            const Status err = SummarizeDatabase(fs, "d", out);
            ASSERT_FALSE(err.has_value());
            EXPECT_EQ(err.error().code(), ErrorCode::Corruption);
            EXPECT_NE(err.error().ToString().find("offset 0"), std::string::npos);
        }
        // CURRENT naming manifest_number >= FileNumberLimit is rejected.
        {
            MemoryFileSystem fs;
            ASSERT_TRUE(fs.CreateDir("d").has_value());
            fs.Write(CurrentFileName("d"), Bytes(CurrentFileContents(FileNumberLimit)));
            SummaryOutput out;
            EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
        }
        // Malformed VersionEdit bytes inside valid WAL record.
        {
            MemoryFileSystem fs;
            ASSERT_TRUE(fs.CreateDir("d").has_value());
            fs.Write(CurrentFileName("d"), Bytes(CurrentFileContents(1)));
            auto wf = fs.OpenWritable(DescriptorFileName("d", 1));
            ASSERT_TRUE(wf.has_value());
            WalWriter w(std::move(*wf));
            ASSERT_TRUE(w.AddRecord(Bytes("\xff\xff\xff\xff\xff")).has_value());
            ASSERT_TRUE(w.Close().has_value());
            SummaryOutput out;
            EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
        }
        // Comparator name mismatch across records.
        {
            MemoryFileSystem fs;
            VersionEdit e1;
            e1.SetComparatorName("cmp-a");
            e1.SetLogNumber(1);
            ASSERT_TRUE(e1.SetNextFileNumber(2).has_value());
            ASSERT_TRUE(e1.SetLastSequence(0).has_value());
            VersionEdit e2;
            e2.SetComparatorName("cmp-b");
            ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e1, e2}));
            SummaryOutput out;
            EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
        }
        // Decreasing log_number, deleting a non-live file, adding an already-live file,
        // next_file_number > FileNumberLimit, and largest_number >= next_file_number.
        {
            const auto k = InternalKey::Create(AsBytes("a"), 1, ValueKind::Value).value();
            const FileMetadata fm2{.number = 2, .file_size = 10, .smallest = k, .largest = k};

            // Decreasing log_number.
            {
                MemoryFileSystem fs;
                VersionEdit e1;
                e1.SetComparatorName("cmp");
                e1.SetLogNumber(5);
                ASSERT_TRUE(e1.SetNextFileNumber(10).has_value());
                ASSERT_TRUE(e1.SetLastSequence(0).has_value());
                VersionEdit e2;
                e2.SetLogNumber(4);
                ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e1, e2}));
                SummaryOutput out;
                EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
            }
            // Deleting a non-live file.
            {
                MemoryFileSystem fs;
                VersionEdit e;
                e.SetComparatorName("cmp");
                e.SetLogNumber(1);
                ASSERT_TRUE(e.SetNextFileNumber(5).has_value());
                ASSERT_TRUE(e.SetLastSequence(0).has_value());
                ASSERT_TRUE(e.RemoveFile(0, 2).has_value());
                ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e}));
                SummaryOutput out;
                EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
            }
            // Adding a file number already live across levels.
            {
                MemoryFileSystem fs;
                VersionEdit e;
                e.SetComparatorName("cmp");
                e.SetLogNumber(1);
                ASSERT_TRUE(e.SetNextFileNumber(5).has_value());
                ASSERT_TRUE(e.SetLastSequence(0).has_value());
                ASSERT_TRUE(e.AddFile(0, fm2).has_value());
                ASSERT_TRUE(e.AddFile(1, fm2).has_value());
                ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e}));
                SummaryOutput out;
                EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
            }
            // next_file_number > FileNumberLimit.
            {
                MemoryFileSystem fs;
                VersionEdit e;
                e.SetComparatorName("cmp");
                e.SetLogNumber(1);
                ASSERT_TRUE(e.SetNextFileNumber(FileNumberLimit + 1).has_value());
                ASSERT_TRUE(e.SetLastSequence(0).has_value());
                ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e}));
                SummaryOutput out;
                EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
            }
            // largest_number >= next_file_number.
            {
                MemoryFileSystem fs;
                VersionEdit e;
                e.SetComparatorName("cmp");
                e.SetLogNumber(5);
                ASSERT_TRUE(e.SetNextFileNumber(5).has_value());
                ASSERT_TRUE(e.SetLastSequence(0).has_value());
                ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e}));
                SummaryOutput out;
                EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
            }
        }
        // Same comparator repeated across records + prev_log_number + valid RemoveFile succeeds.
        {
            MemoryFileSystem fs;
            const auto k = InternalKey::Create(AsBytes("a"), 1, ValueKind::Value).value();
            VersionEdit e1;
            e1.SetComparatorName("cmp-a");
            e1.SetLogNumber(1);
            e1.SetPrevLogNumber(0);
            ASSERT_TRUE(e1.SetNextFileNumber(5).has_value());
            ASSERT_TRUE(e1.SetLastSequence(5).has_value());
            ASSERT_TRUE(
                e1.AddFile(0, FileMetadata{.number = 2, .file_size = 64, .smallest = k, .largest = k})
                    .has_value());
            VersionEdit e2;
            e2.SetComparatorName("cmp-a");
            e2.SetLogNumber(2);
            ASSERT_TRUE(e2.RemoveFile(0, 2).has_value());
            ASSERT_TRUE(
                e2.AddFile(1, FileMetadata{.number = 2, .file_size = 64, .smallest = k, .largest = k})
                    .has_value());
            ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e1, e2}));
            SummaryOutput out;
            ASSERT_TRUE(SummarizeDatabase(fs, "d", out).has_value());
            EXPECT_NE(out.text().find("records=2"), std::string::npos);
            EXPECT_NE(out.text().find("level=0 files=0 bytes=0"), std::string::npos);
            EXPECT_NE(out.text().find("level=1 files=1 bytes=64"), std::string::npos);
        }
        // Missing each required field one at a time.
        for (int omit = 0; omit < 4; ++omit) {
            SCOPED_TRACE(omit);
            MemoryFileSystem fs;
            VersionEdit e;
            if (omit != 0) {
                e.SetComparatorName("cmp");
            }
            if (omit != 1) {
                e.SetLogNumber(1);
            }
            if (omit != 2) {
                ASSERT_TRUE(e.SetNextFileNumber(2).has_value());
            }
            if (omit != 3) {
                ASSERT_TRUE(e.SetLastSequence(0).has_value());
            }
            ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e}));
            SummaryOutput out;
            EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
        }
        // Overflow within one level and across two levels emits ZERO partial stdout lines.
        for (const bool same_level : {true, false}) {
            SCOPED_TRACE(same_level);
            MemoryFileSystem fs;
            VersionEdit e;
            e.SetComparatorName("cmp");
            e.SetLogNumber(1);
            ASSERT_TRUE(e.SetNextFileNumber(5).has_value());
            ASSERT_TRUE(e.SetLastSequence(1).has_value());
            const auto k = InternalKey::Create(AsBytes("a"), 1, ValueKind::Value).value();
            ASSERT_TRUE(e.AddFile(0, FileMetadata{.number = 2,
                                                  .file_size = std::numeric_limits<std::uint64_t>::max(),
                                                  .smallest = k,
                                                  .largest = k})
                            .has_value());
            ASSERT_TRUE(e.AddFile(same_level ? 0 : 1,
                                  FileMetadata{.number = 3,
                                               .file_size = 1,
                                               .smallest = k,
                                               .largest = k})
                            .has_value());
            ASSERT_NO_FATAL_FAILURE(setup_manifest(fs, "d", {e}));
            SummaryOutput out;
            EXPECT_EQ(SummarizeDatabase(fs, "d", out).error().code(), ErrorCode::Corruption);
            EXPECT_TRUE(out.text().empty());
        }
        // Disk inventory table_bytes and log_bytes overflow.
        {
            class HugeSizeFs final : public FileSystem {
            public:
                explicit HugeSizeFs(MemoryFileSystem& inner) : inner_(inner) {}
                Result<std::unique_ptr<SequentialFile>> OpenSequential(
                    const std::filesystem::path& p) override {
                    return inner_.OpenSequential(p);
                }
                Result<std::unique_ptr<RandomAccessFile>> OpenRandomAccess(
                    const std::filesystem::path& p, std::optional<std::uint64_t> s) override {
                    return inner_.OpenRandomAccess(p, s);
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
                Result<std::uint64_t> FileSize(const std::filesystem::path&) const override {
                    return std::numeric_limits<std::uint64_t>::max();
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
                Result<std::unique_ptr<FileLock>> LockFile(
                    const std::filesystem::path& p) override {
                    return inner_.LockFile(p);
                }

            private:
                MemoryFileSystem& inner_;
            };
            for (const bool logs : {false, true}) {
                SCOPED_TRACE(logs);
                MemoryFileSystem inner;
                ASSERT_TRUE(inner.CreateDir("huge").has_value());
                if (logs) {
                    inner.Write(LogFileName("huge", 1), {});
                    inner.Write(LogFileName("huge", 2), {});
                } else {
                    inner.Write(TableFileName("huge", 1), {});
                    inner.Write(TableFileName("huge", 2), {});
                }
                HugeSizeFs huge(inner);
                SummaryOutput out;
                EXPECT_EQ(SummarizeDatabase(huge, "huge", out).error().code(),
                          ErrorCode::Corruption);
            }
        }
    }

    // 4. Exhaustive I/O fault injection across every filesystem call in SummarizeDatabase.
    {
        MemoryFileSystem baseline;
        DatabaseEngineOptions opts;
        opts.create_if_missing = true;
        opts.file_system = &baseline;
        opts.allow_mmap_reads = false;
        auto db = DatabaseEngine::Open(opts, "io-db");
        ASSERT_TRUE(db.has_value());
        ASSERT_TRUE(PutValue(**db, "k", "v").has_value());
        ASSERT_TRUE((*db)->FlushMemTable().has_value());
        ASSERT_TRUE((*db)->Close().has_value());
        db->reset();

        const std::size_t start = baseline.operations().size();
        SummaryOutput ok_out;
        ASSERT_TRUE(SummarizeDatabase(baseline, "io-db", ok_out).has_value());
        const std::size_t steps = baseline.operations().size() - start;
        ASSERT_GT(steps, 0U);
        for (std::size_t step = 0; step < steps; ++step) {
            SCOPED_TRACE(step);
            MemoryFileSystem step_fs;
            DatabaseEngineOptions step_opts = opts;
            step_opts.file_system = &step_fs;
            auto sdb = DatabaseEngine::Open(step_opts, "io-db");
            ASSERT_TRUE(sdb.has_value());
            ASSERT_TRUE(PutValue(**sdb, "k", "v").has_value());
            ASSERT_TRUE((*sdb)->FlushMemTable().has_value());
            ASSERT_TRUE((*sdb)->Close().has_value());
            sdb->reset();

            step_fs.FailOperation(step_fs.operations().size() + step, Error::Io("summary io"));
            SummaryOutput out;
            const Status err = SummarizeDatabase(step_fs, "io-db", out);
            ASSERT_FALSE(err.has_value());
            EXPECT_EQ(err.error().code(), ErrorCode::Io);
        }
    }
}

}  // namespace
}  // namespace modern_leveldb
