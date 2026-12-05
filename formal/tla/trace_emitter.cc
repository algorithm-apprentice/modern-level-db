// Emits a structured TLA+ filesystem event trace (`TraceData.tla`) from an
// end-to-end execution of the real Modern LevelDB `DatabaseEngine`:
//   Open(create=true, max_manifest_file_size=1)
//     -> sync Put batches triggering memtable rotations, SSTable flushes,
//        MANIFEST rotations, atomic CURRENT installs, L0 compaction rewrite,
//        and RemoveObsoleteFiles GC
//     -> simulated power-loss crash (`CrashFileSystem::DurableImage()`)
//     -> DatabaseEngine::Open(create=false) recovery & readback verification.
//
// TLC then validates the emitted trace against `CrashRecoveryTrace.tla`.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/database.h"
#include "format/write_batch.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/file_system.h"
#include "support/crash_file_system.h"
#include "support/manual_clock.h"
#include "support/manual_executor.h"

namespace modern_leveldb {
namespace {

struct TraceEvent {
    std::string op;
    std::string path;
    std::string kind;
    std::uint64_t num = 0;
    std::uint64_t man_target = 0;
    std::string man_name;
};

std::string FileKindString(const std::filesystem::path& filename, std::uint64_t& number) {
    number = 0;
    const std::optional<ParsedFileName> parsed = ParseNativeFileName(filename);
    if (!parsed.has_value()) {
        return "OTHER";
    }
    number = parsed->number;
    switch (parsed->type) {
        case FileType::Log:
            return "WAL";
        case FileType::Table:
            return "TBL";
        case FileType::Descriptor:
            return "MAN";
        case FileType::Temp:
            return "TMP";
        case FileType::Current:
            return "CUR";
        case FileType::Lock:
            return "LOCK";
    }
    return "OTHER";
}

class TracingFileSystem final : public FileSystem {
public:
    explicit TracingFileSystem(const test_support::CrashImage& image = {}) : inner_(image) {}

    [[nodiscard]] test_support::CrashImage DurableImage() const { return inner_.DurableImage(); }
    [[nodiscard]] const std::vector<TraceEvent>& events() const { return events_; }

    Result<std::unique_ptr<SequentialFile>> OpenSequential(
        const std::filesystem::path& path) override {
        return inner_.OpenSequential(path);
    }

    Result<std::unique_ptr<RandomAccessFile>> OpenRandomAccess(
        const std::filesystem::path& path, std::optional<std::uint64_t> expected_size) override {
        return inner_.OpenRandomAccess(path, expected_size);
    }

    Result<std::unique_ptr<WritableFile>> OpenWritable(const std::filesystem::path& path) override {
        auto opened = inner_.OpenWritable(path);
        if (!opened.has_value()) {
            return opened;
        }
        const std::string name = path.filename().string();
        std::uint64_t num = 0;
        const std::string kind = FileKindString(path.filename(), num);
        Record({.op = "OPEN",
                .path = name,
                .kind = kind,
                .num = num,
                .man_target = 0,
                .man_name = ""});
        return std::make_unique<TracingWritableFile>(*this, path, std::move(*opened));
    }

    Result<std::unique_ptr<WritableFile>> OpenAppendable(
        const std::filesystem::path& path) override {
        return inner_.OpenAppendable(path);
    }

    Result<bool> FileExists(const std::filesystem::path& path) const override {
        return inner_.FileExists(path);
    }

    Result<std::vector<std::filesystem::path>> ListDirectory(
        const std::filesystem::path& path) const override {
        return inner_.ListDirectory(path);
    }

    Result<std::uint64_t> FileSize(const std::filesystem::path& path) const override {
        return inner_.FileSize(path);
    }

    Status CreateDir(const std::filesystem::path& path) override { return inner_.CreateDir(path); }

    Status RemoveFile(const std::filesystem::path& path) override {
        const Status status = inner_.RemoveFile(path);
        if (status.has_value()) {
            const std::string name = path.filename().string();
            std::uint64_t num = 0;
            const std::string kind = FileKindString(path.filename(), num);
            Record({.op = "REMOVE",
                    .path = name,
                    .kind = kind,
                    .num = num,
                    .man_target = 0,
                    .man_name = ""});
        }
        return status;
    }

    Status RemoveDir(const std::filesystem::path& path) override { return inner_.RemoveDir(path); }

    Status RenameFile(const std::filesystem::path& source,
                      const std::filesystem::path& destination) override {
        const std::string src_name = source.filename().string();
        const std::string dst_name = destination.filename().string();
        std::uint64_t man_target = 0;
        std::string man_name;
        if (dst_name == "CURRENT") {
            const auto contents = inner_.Contents(source);
            if (contents.has_value()) {
                const std::string text(AsStringView(*contents));
                const Result<std::uint64_t> parsed = ParseCurrentFileContents(text);
                if (parsed.has_value()) {
                    man_target = *parsed;
                    man_name = DescriptorFileName("", *parsed).filename().string();
                }
            }
        }
        const Status status = inner_.RenameFile(source, destination);
        if (status.has_value() && dst_name == "CURRENT") {
            std::uint64_t num = 0;
            const std::string kind = FileKindString(source.filename(), num);
            Record({.op = "RENAME_CURRENT",
                    .path = src_name,
                    .kind = kind,
                    .num = num,
                    .man_target = man_target,
                    .man_name = man_name});
        }
        return status;
    }

    Status SyncDirectory(const std::filesystem::path& path) override {
        const Status status = inner_.SyncDirectory(path);
        if (status.has_value() && path == std::filesystem::path("db")) {
            Record({.op = "SYNC_DIR",
                    .path = "db",
                    .kind = "DIR",
                    .num = 0,
                    .man_target = 0,
                    .man_name = ""});
        }
        return status;
    }

    Result<std::unique_ptr<FileLock>> LockFile(const std::filesystem::path& path) override {
        return inner_.LockFile(path);
    }

private:
    class TracingWritableFile final : public WritableFile {
    public:
        TracingWritableFile(TracingFileSystem& owner, std::filesystem::path path,
                            std::unique_ptr<WritableFile> file)
            : owner_(owner), path_(std::move(path)), file_(std::move(file)) {}

        Status Append(ByteView data) override { return file_->Append(data); }
        Status Flush() override { return file_->Flush(); }
        Status Close() override { return file_->Close(); }

        Status Sync() override {
            const Status status = file_->Sync();
            if (status.has_value()) {
                const std::string name = path_.filename().string();
                std::uint64_t num = 0;
                const std::string kind = FileKindString(path_.filename(), num);
                std::uint64_t man_target = 0;
                std::string man_name;
                if (kind == "TMP") {
                    const auto contents = owner_.inner_.Contents(path_);
                    if (contents.has_value()) {
                        const Result<std::uint64_t> parsed =
                            ParseCurrentFileContents(AsStringView(*contents));
                        if (parsed.has_value()) {
                            man_target = *parsed;
                            man_name = DescriptorFileName("", *parsed).filename().string();
                        }
                    }
                }
                owner_.Record({.op = "SYNC_FILE",
                               .path = name,
                               .kind = kind,
                               .num = num,
                               .man_target = man_target,
                               .man_name = man_name});
            }
            return status;
        }

    private:
        TracingFileSystem& owner_;
        std::filesystem::path path_;
        std::unique_ptr<WritableFile> file_;
    };

    void Record(TraceEvent event) {
        const std::lock_guard guard(mutex_);
        events_.push_back(std::move(event));
    }

    test_support::CrashFileSystem inner_;
    mutable std::mutex mutex_;
    std::vector<TraceEvent> events_;
};

void RequireOk(const Status& status, const char* context) {
    if (!status.has_value()) {
        std::cerr << "ERROR [" << context << "]: " << status.error().message() << "\n";
        std::exit(1);
    }
}

}  // namespace
}  // namespace modern_leveldb

int main(int argc, char** argv) {
    using namespace modern_leveldb;

    if (argc != 2) {
        std::cerr << "Usage: " << argv[0] << " <output_TraceData.tla>\n";
        return 2;
    }

    TracingFileSystem fs;
    test_support::ManualExecutor executor;
    test_support::ManualClock clock;

    DatabaseEngineOptions options;
    options.file_system = &fs;
    options.executor = &executor;
    options.clock = &clock;
    options.create_if_missing = true;
    options.memtable_size_threshold = 64 * 1024;
    // Force MANIFEST rotation on every flush/compaction edit so atomic CURRENT
    // replacement and obsolete MANIFEST GC are thoroughly exercised in the trace.
    options.max_manifest_file_size = 1;
    options.max_write_buffer_number = 2;

    auto opened = DatabaseEngine::Open(options, "db");
    if (!opened.has_value()) {
        std::cerr << "ERROR [Open]: " << opened.error().message() << "\n";
        return 1;
    }
    std::unique_ptr<DatabaseEngine> db = std::move(*opened);

    // Execute 8 large synchronous batches: triggers 7+ memtable rotations,
    // 7+ SSTable flushes, multiple MANIFEST rotations + CURRENT renames,
    // automatic L0->L1 compaction rewrite (>= 4 L0 files), and obsolete-file GC
    // (obsolete WALs, obsolete MANIFESTs, and compacted SSTables).
    std::map<std::string, std::string> expected;
    for (int i = 0; i < 8; ++i) {
        const std::string k1 = "key_" + std::to_string(i);
        const std::string v1(40 * 1024, static_cast<char>('a' + i));
        const std::string k2 = "shared_key";
        const std::string v2(30 * 1024, static_cast<char>('A' + i));

        EncodedWriteBatch batch;
        batch.Put(AsBytes(k1), AsBytes(v1));
        batch.Put(AsBytes(k2), AsBytes(v2));
        RequireOk(db->Write(batch, /*sync=*/true), "Write");

        expected[k1] = v1;
        expected[k2] = v2;

        executor.RunAll();
        RequireOk(db->WaitForBackgroundWork(), "WaitForBackgroundWork");
    }

    // Simulate sudden power-loss crash WITHOUT clean Close() first!
    const test_support::CrashImage durable_image = fs.DurableImage();
    const std::vector<TraceEvent> recorded = fs.events();

    db.reset();

    // Verify recovery from ONLY the durable crash image preserves 100% of acked writes.
    test_support::CrashFileSystem recovery_fs(durable_image);
    test_support::ManualExecutor recovery_executor;
    test_support::ManualClock recovery_clock;
    DatabaseEngineOptions recovery_opts;
    recovery_opts.file_system = &recovery_fs;
    recovery_opts.executor = &recovery_executor;
    recovery_opts.clock = &recovery_clock;
    recovery_opts.create_if_missing = false;

    auto reopened = DatabaseEngine::Open(recovery_opts, "db");
    if (!reopened.has_value()) {
        std::cerr << "ERROR [Recover]: " << reopened.error().message() << "\n";
        return 1;
    }
    for (const auto& [k, v] : expected) {
        std::vector<std::byte> actual;
        const auto got = (*reopened)->Get(AsBytes(k), actual);
        if (!got.has_value() || !*got || AsStringView(actual) != v) {
            std::cerr << "ERROR [Verify]: missing or mismatched key " << k << "\n";
            return 1;
        }
    }
    reopened->reset();

    // Verify the trace actually exercised all key durability event classes.
    std::size_t opens = 0, sync_tbl = 0, sync_man = 0, renames = 0, sync_dirs = 0, removes = 0;
    for (const TraceEvent& ev : recorded) {
        if (ev.op == "OPEN") ++opens;
        if (ev.op == "SYNC_FILE" && ev.kind == "TBL") ++sync_tbl;
        if (ev.op == "SYNC_FILE" && ev.kind == "MAN") ++sync_man;
        if (ev.op == "RENAME_CURRENT") ++renames;
        if (ev.op == "SYNC_DIR") ++sync_dirs;
        if (ev.op == "REMOVE") ++removes;
    }
    if (sync_tbl < 4 || sync_man < 4 || renames < 3 || sync_dirs < 4 || removes < 3) {
        std::cerr << "ERROR [Coverage]: trace too shallow (opens=" << opens
                  << " sync_tbl=" << sync_tbl << " sync_man=" << sync_man
                  << " renames=" << renames << " sync_dirs=" << sync_dirs
                  << " removes=" << removes << ")\n";
        return 1;
    }

    std::ofstream out(argv[1], std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "ERROR: could not open output file " << argv[1] << "\n";
        return 1;
    }
    out << "---------------------------- MODULE TraceData ----------------------------\n";
    out << "(* Generated directly from Modern LevelDB C++ DatabaseEngine execution *)\n";
    out << "Trace == <<\n";
    for (std::size_t i = 0; i < recorded.size(); ++i) {
        const TraceEvent& ev = recorded[i];
        out << "    [op |-> \"" << ev.op << "\", path |-> \"" << ev.path
            << "\", kind |-> \"" << ev.kind << "\", num |-> " << ev.num
            << ", manTarget |-> " << ev.man_target << ", manName |-> \"" << ev.man_name
            << "\"]" << (i + 1 < recorded.size() ? "," : "") << "\n";
    }
    out << ">>\n";
    out << "=============================================================================\n";
    out.close();

    std::cout << "Emitted " << recorded.size() << " real C++ DatabaseEngine filesystem events"
              << " (sync_tbl=" << sync_tbl << ", sync_man=" << sync_man
              << ", current_renames=" << renames << ", sync_dirs=" << sync_dirs
              << ", gc_removes=" << removes << ") and verified crash recovery.\n";
    return 0;
}
