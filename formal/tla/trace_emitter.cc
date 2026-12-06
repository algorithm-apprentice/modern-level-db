// Emits structured TLA+ filesystem event traces (`TraceData.tla` and optional
// `RepairTraceData.tla`) from end-to-end executions of the real Modern LevelDB
// `DatabaseEngine` and `RepairDatabaseEngine`:
//
// Trace 1 (Live Engine + DeleteRange + Parallel Subcompactions + Partitioned Ribbon):
//   Open(create=true, max_manifest_file_size=1, max_subcompactions=4,
//        partition_filters_and_index=true, Ribbon filter)
//     -> sync Put + Delete + DeleteRange batches across 8 key shards triggering
//        memtable rotations, partitioned Ribbon SSTable flushes with range
//        tombstones, MANIFEST rotations, atomic CURRENT installs, multi-worker
//        parallel subcompactions (automatic L0 + CompactRange), and GC
//     -> simulated power-loss crash (`CrashFileSystem::DurableImage()`)
//     -> DatabaseEngine::Open recovery & full Get + Iterator verification.
//
// Trace 2 (Disaster Recovery via RepairDatabaseEngine):
//   Start from a post-crash disk image with CURRENT unlinked and MANIFEST-*
//   truncated/corrupted (leaving raw partitioned Ribbon SSTables + WAL +
//   range tombstones) -> run RepairDatabaseEngine through TracingFileSystem
//   -> simulated power-loss crash -> reopen & verify 100% of live + deleted keys.
//
// TLC then validates BOTH emitted traces against `CrashRecoveryTrace.tla`.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "engine/database.h"
#include "engine/maintenance.h"
#include "format/write_batch.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/file_system.h"
#include "support/crash_file_system.h"
#include "support/manual_clock.h"
#include "support/manual_executor.h"
#include "table/bloom_filter.h"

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

    [[nodiscard]] test_support::CrashImage DurableImage() const {
        const std::lock_guard guard(mutex_);
        return inner_.DurableImage();
    }
    [[nodiscard]] std::vector<TraceEvent> events() const {
        const std::lock_guard guard(mutex_);
        return events_;
    }

    Result<std::unique_ptr<SequentialFile>> OpenSequential(
        const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        return inner_.OpenSequential(path);
    }

    Result<std::unique_ptr<RandomAccessFile>> OpenRandomAccess(
        const std::filesystem::path& path, std::optional<std::uint64_t> expected_size) override {
        const std::lock_guard guard(mutex_);
        return inner_.OpenRandomAccess(path, expected_size);
    }

    Result<std::unique_ptr<WritableFile>> OpenWritable(const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        auto opened = inner_.OpenWritable(path);
        if (!opened.has_value()) {
            return opened;
        }
        if (path.parent_path() == std::filesystem::path("db")) {
            const std::string name = path.filename().string();
            std::uint64_t num = 0;
            const std::string kind = FileKindString(path.filename(), num);
            events_.push_back({.op = "OPEN",
                               .path = name,
                               .kind = kind,
                               .num = num,
                               .man_target = 0,
                               .man_name = ""});
        }
        return std::make_unique<TracingWritableFile>(*this, path, std::move(*opened));
    }

    Result<std::unique_ptr<WritableFile>> OpenAppendable(
        const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        return inner_.OpenAppendable(path);
    }

    Result<bool> FileExists(const std::filesystem::path& path) const override {
        const std::lock_guard guard(mutex_);
        return inner_.FileExists(path);
    }

    Result<std::vector<std::filesystem::path>> ListDirectory(
        const std::filesystem::path& path) const override {
        const std::lock_guard guard(mutex_);
        return inner_.ListDirectory(path);
    }

    Result<std::uint64_t> FileSize(const std::filesystem::path& path) const override {
        const std::lock_guard guard(mutex_);
        return inner_.FileSize(path);
    }

    Status CreateDir(const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        return inner_.CreateDir(path);
    }

    Status RemoveFile(const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        const Status status = inner_.RemoveFile(path);
        if (status.has_value() && path.parent_path() == std::filesystem::path("db")) {
            const std::string name = path.filename().string();
            std::uint64_t num = 0;
            const std::string kind = FileKindString(path.filename(), num);
            events_.push_back({.op = "REMOVE",
                               .path = name,
                               .kind = kind,
                               .num = num,
                               .man_target = 0,
                               .man_name = ""});
        }
        return status;
    }

    Status RemoveDir(const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        return inner_.RemoveDir(path);
    }

    Status RenameFile(const std::filesystem::path& source,
                      const std::filesystem::path& destination) override {
        const std::lock_guard guard(mutex_);
        const std::string src_name = source.filename().string();
        const std::string dst_name = destination.filename().string();
        std::uint64_t man_target = 0;
        std::string man_name;
        if (dst_name == "CURRENT" && destination.parent_path() == std::filesystem::path("db")) {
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
        if (status.has_value() && source.parent_path() == std::filesystem::path("db")) {
            std::uint64_t num = 0;
            const std::string kind = FileKindString(source.filename(), num);
            if (dst_name == "CURRENT" && destination.parent_path() == std::filesystem::path("db")) {
                events_.push_back({.op = "RENAME_CURRENT",
                                   .path = src_name,
                                   .kind = kind,
                                   .num = num,
                                   .man_target = man_target,
                                   .man_name = man_name});
            } else if (destination.parent_path() != std::filesystem::path("db")) {
                // RepairDatabase archival out of `db/` into `db/lost/`.
                events_.push_back({.op = "ARCHIVE",
                                   .path = src_name,
                                   .kind = kind,
                                   .num = num,
                                   .man_target = 0,
                                   .man_name = ""});
            }
        }
        return status;
    }

    Status SyncDirectory(const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        const Status status = inner_.SyncDirectory(path);
        if (status.has_value() && path == std::filesystem::path("db")) {
            events_.push_back({.op = "SYNC_DIR",
                               .path = "db",
                               .kind = "DIR",
                               .num = 0,
                               .man_target = 0,
                               .man_name = ""});
        }
        return status;
    }

    Result<std::unique_ptr<FileLock>> LockFile(const std::filesystem::path& path) override {
        const std::lock_guard guard(mutex_);
        return inner_.LockFile(path);
    }

private:
    class TracingWritableFile final : public WritableFile {
    public:
        TracingWritableFile(TracingFileSystem& owner, std::filesystem::path path,
                            std::unique_ptr<WritableFile> file)
            : owner_(owner), path_(std::move(path)), file_(std::move(file)) {}

        Status Append(ByteView data) override {
            const std::lock_guard guard(owner_.mutex_);
            return file_->Append(data);
        }
        Status Flush() override {
            const std::lock_guard guard(owner_.mutex_);
            return file_->Flush();
        }
        Status Close() override {
            const std::lock_guard guard(owner_.mutex_);
            return file_->Close();
        }

        Status Sync() override {
            const std::lock_guard guard(owner_.mutex_);
            const Status status = file_->Sync();
            if (status.has_value() && path_.parent_path() == std::filesystem::path("db")) {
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
                owner_.events_.push_back({.op = "SYNC_FILE",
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

void VerifyDatabaseState(DatabaseEngine& db, const std::map<std::string, std::string>& expected,
                         const std::set<std::string>& deleted_keys, const char* phase) {
    for (const auto& [k, v] : expected) {
        std::vector<std::byte> actual;
        const auto got = db.Get(AsBytes(k), actual);
        if (!got.has_value() || !*got || AsStringView(actual) != v) {
            std::cerr << "ERROR [" << phase << "]: missing or mismatched live key " << k << "\n";
            std::exit(1);
        }
    }
    for (const std::string& k : deleted_keys) {
        if (expected.contains(k)) {
            continue;
        }
        std::vector<std::byte> actual;
        const auto got = db.Get(AsBytes(k), actual);
        if (!got.has_value() || *got) {
            std::cerr << "ERROR [" << phase << "]: deleted key still visible: " << k << "\n";
            std::exit(1);
        }
    }
    std::unique_ptr<DbIterator> it = db.NewIterator();
    RequireOk(it->SeekToFirst(), "VerifySeekToFirst");
    auto exp_it = expected.begin();
    while (it->valid()) {
        if (exp_it == expected.end() || AsStringView(it->key()) != exp_it->first ||
            AsStringView(it->value()) != exp_it->second) {
            std::cerr << "ERROR [" << phase << "]: iterator mismatch at key "
                      << AsStringView(it->key()) << "\n";
            std::exit(1);
        }
        ++exp_it;
        RequireOk(it->Next(), "VerifyNext");
    }
    if (exp_it != expected.end()) {
        std::cerr << "ERROR [" << phase << "]: iterator ended early before " << exp_it->first
                  << "\n";
        std::exit(1);
    }
}

void WriteTraceModule(const char* output_path, const std::vector<TraceEvent>& recorded,
                      const char* description) {
    std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "ERROR: could not open output file " << output_path << "\n";
        std::exit(1);
    }
    out << "---------------------------- MODULE TraceData ----------------------------\n";
    out << "(* " << description << " *)\n";
    out << "Trace == <<\n";
    for (std::size_t i = 0; i < recorded.size(); ++i) {
        const TraceEvent& ev = recorded[i];
        out << "    [op |-> \"" << ev.op << "\", path |-> \"" << ev.path << "\", kind |-> \""
            << ev.kind << "\", num |-> " << ev.num << ", manTarget |-> " << ev.man_target
            << ", manName |-> \"" << ev.man_name << "\"]"
            << (i + 1 < recorded.size() ? "," : "") << "\n";
    }
    out << ">>\n";
    out << "=============================================================================\n";
    out.close();
}

struct TraceSummary {
    std::size_t opens = 0;
    std::size_t sync_tbl = 0;
    std::size_t sync_man = 0;
    std::size_t renames = 0;
    std::size_t sync_dirs = 0;
    std::size_t removes = 0;
    std::size_t archives = 0;
    std::size_t max_concurrent_pending_tbl = 0;
};

TraceSummary SummarizeTrace(const std::vector<TraceEvent>& recorded) {
    TraceSummary s;
    std::set<std::string> pending;
    for (const TraceEvent& ev : recorded) {
        if (ev.op == "OPEN") {
            ++s.opens;
            if (ev.kind == "TBL") {
                pending.insert(ev.path);
                s.max_concurrent_pending_tbl =
                    std::max(s.max_concurrent_pending_tbl, pending.size());
            }
        } else if (ev.op == "SYNC_FILE") {
            if (ev.kind == "TBL") {
                ++s.sync_tbl;
            } else if (ev.kind == "MAN") {
                ++s.sync_man;
            }
        } else if (ev.op == "RENAME_CURRENT") {
            ++s.renames;
        } else if (ev.op == "SYNC_DIR") {
            ++s.sync_dirs;
            pending.clear();
        } else if (ev.op == "REMOVE") {
            ++s.removes;
            pending.erase(ev.path);
        } else if (ev.op == "ARCHIVE") {
            ++s.archives;
            pending.erase(ev.path);
        }
    }
    return s;
}

DatabaseEngineOptions MakeEngineOptions(FileSystem* fs, BackgroundExecutor* executor,
                                        Clock* clock) {
    DatabaseEngineOptions options;
    options.file_system = fs;
    options.executor = executor;
    options.clock = clock;
    options.memtable_size_threshold = 64 * 1024;
    // Force MANIFEST rotation on every flush/compaction edit so atomic CURRENT
    // replacement and obsolete MANIFEST GC are thoroughly exercised in the trace.
    options.max_manifest_file_size = 1;
    options.max_write_buffer_number = 2;
    options.max_subcompactions = 4;
    options.table_options.filter_policy = BloomFilterPolicy(10);
    options.table_options.filter_layout = FilterLayout::Ribbon;
    options.table_options.partition_filters_and_index = true;
    options.table_options.metadata_block_size = 512;
    return options;
}

}  // namespace
}  // namespace modern_leveldb

int main(int argc, char** argv) {
    using namespace modern_leveldb;

    if (argc < 2 || argc > 3) {
        std::cerr << "Usage: " << argv[0] << " <live_TraceData.tla> [repair_TraceData.tla]\n";
        return 2;
    }

    // =========================================================================
    // Scenario 1: Live DatabaseEngine with Put, Delete, DeleteRange, partitioned
    // Ribbon SSTables, parallel subcompactions (max_subcompactions=4), MANIFEST
    // rotation, obsolete-file GC, and sudden power-loss recovery.
    // =========================================================================
    TracingFileSystem fs;
    test_support::ManualExecutor executor;
    test_support::ManualClock clock;

    DatabaseEngineOptions options = MakeEngineOptions(&fs, &executor, &clock);
    options.create_if_missing = true;

    auto opened = DatabaseEngine::Open(options, "db");
    if (!opened.has_value()) {
        std::cerr << "ERROR [Open]: " << opened.error().message() << "\n";
        return 1;
    }
    std::unique_ptr<DatabaseEngine> db = std::move(*opened);

    std::map<std::string, std::string> expected;
    std::set<std::string> all_written_keys;
    const auto apply_put = [&](EncodedWriteBatch& batch, const std::string& k,
                               const std::string& v) {
        batch.Put(AsBytes(k), AsBytes(v));
        expected[k] = v;
        all_written_keys.insert(k);
    };
    const auto apply_delete_range = [&](EncodedWriteBatch& batch, const std::string& begin,
                                        const std::string& end) {
        batch.DeleteRange(AsBytes(begin), AsBytes(end));
        auto it = expected.lower_bound(begin);
        while (it != expected.end() && it->first < end) {
            it = expected.erase(it);
        }
    };

    // Write 8 disjoint key-shard batches (each > 64 KiB memtable threshold) to create
    // 8 distinct key-range SSTables, triggering multi-file L0 compaction with 4-way
    // parallel subcompactions.
    for (int shard = 0; shard < 8; ++shard) {
        const std::string prefix = "shard_0" + std::to_string(shard) + "_";
        const std::string k1 = prefix + "a";
        const std::string k2 = prefix + "m";
        const std::string k3 = prefix + "z";
        const std::string v1(28 * 1024, static_cast<char>('a' + shard));
        const std::string v2(28 * 1024, static_cast<char>('A' + shard));
        const std::string v3(20 * 1024, static_cast<char>('0' + shard));

        EncodedWriteBatch batch;
        apply_put(batch, k1, v1);
        apply_put(batch, k2, v2);
        apply_put(batch, k3, v3);
        RequireOk(db->Write(batch, /*sync=*/true), "WriteShard");

        executor.RunAll();
        RequireOk(db->WaitForBackgroundWork(), "WaitForBackgroundWork");
    }

    // Interleave DeleteRange across multiple shards + point Delete + key resurrection
    // inside a range-deleted span, then flush and force a full-range parallel subcompaction!
    {
        EncodedWriteBatch dr_batch;
        apply_delete_range(dr_batch, "shard_01_a", "shard_03_n");
        apply_delete_range(dr_batch, "shard_05_b", "shard_06_z");
        apply_put(dr_batch, "shard_00_overwritten", std::string(36 * 1024, 'X'));
        apply_put(dr_batch, "shard_07_overwritten", std::string(36 * 1024, 'Y'));
        RequireOk(db->Write(dr_batch, /*sync=*/true), "WriteDeleteRange");
        executor.RunAll();
        RequireOk(db->WaitForBackgroundWork(), "WaitAfterDeleteRange");

        EncodedWriteBatch res_batch;
        apply_put(res_batch, "shard_02_resurrected", std::string(36 * 1024, 'R'));
        res_batch.Delete(AsBytes("shard_04_m"));
        expected.erase("shard_04_m");
        apply_put(res_batch, "shard_04_tail", std::string(36 * 1024, 'T'));
        RequireOk(db->Write(res_batch, /*sync=*/true), "WriteResurrect");
        executor.RunAll();
        RequireOk(db->WaitForBackgroundWork(), "WaitAfterResurrect");
    }

    // Trigger explicit full-keyspace CompactRange so parallel subcompactions rewrite
    // all shards + range tombstones into multiple concurrent output SSTables!
    {
        auto compact_future = std::async(
            std::launch::async, [&] { return db->CompactRange(std::nullopt, std::nullopt); });
        while (compact_future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
            executor.RunAll();
        }
        RequireOk(compact_future.get(), "CompactRange");
        executor.RunAll();
        RequireOk(db->WaitForBackgroundWork(), "WaitAfterCompactRange");
    }

    // Leave one extra un-flushed synchronous batch in the active WAL (including a
    // DeleteRange) so both crash recovery AND RepairDatabase must salvage WAL + SSTables.
    {
        EncodedWriteBatch tail_batch;
        apply_delete_range(tail_batch, "shard_07_a", "shard_07_n");
        apply_put(tail_batch, "shard_07_live_wal", "wal_survived_value");
        RequireOk(db->Write(tail_batch, /*sync=*/true), "WriteWalTail");
    }

    // Simulate sudden power-loss crash WITHOUT clean Close() first!
    const test_support::CrashImage durable_image = fs.DurableImage();
    const std::vector<TraceEvent> live_recorded = fs.events();
    db.reset();

    // Verify recovery from ONLY the durable crash image preserves 100% of live keys
    // and keeps 100% of DeleteRange/Delete tombstones effective.
    {
        test_support::CrashFileSystem recovery_fs(durable_image);
        test_support::ManualExecutor recovery_executor;
        test_support::ManualClock recovery_clock;
        DatabaseEngineOptions recovery_opts =
            MakeEngineOptions(&recovery_fs, &recovery_executor, &recovery_clock);
        recovery_opts.create_if_missing = false;

        auto reopened = DatabaseEngine::Open(recovery_opts, "db");
        if (!reopened.has_value()) {
            std::cerr << "ERROR [Recover]: " << reopened.error().message() << "\n";
            return 1;
        }
        VerifyDatabaseState(**reopened, expected, all_written_keys, "CrashRecover");
        reopened->reset();
    }

    const TraceSummary live_summary = SummarizeTrace(live_recorded);
    if (live_summary.sync_tbl < 8 || live_summary.sync_man < 5 || live_summary.renames < 3 ||
        live_summary.sync_dirs < 6 || live_summary.removes < 4 ||
        live_summary.max_concurrent_pending_tbl < 2) {
        std::cerr << "ERROR [LiveCoverage]: trace too shallow (opens=" << live_summary.opens
                  << " sync_tbl=" << live_summary.sync_tbl << " sync_man=" << live_summary.sync_man
                  << " renames=" << live_summary.renames << " sync_dirs=" << live_summary.sync_dirs
                  << " removes=" << live_summary.removes
                  << " max_concurrent_pending_tbl=" << live_summary.max_concurrent_pending_tbl
                  << ")\n";
        return 1;
    }

    WriteTraceModule(
        argv[1], live_recorded,
        "Generated from real C++ DatabaseEngine (DeleteRange + parallel subcompactions + Ribbon)");

    std::cout << "Emitted " << live_recorded.size()
              << " live C++ DatabaseEngine events (sync_tbl=" << live_summary.sync_tbl
              << ", max_concurrent_tbl=" << live_summary.max_concurrent_pending_tbl
              << ", sync_man=" << live_summary.sync_man
              << ", current_renames=" << live_summary.renames
              << ", sync_dirs=" << live_summary.sync_dirs
              << ", gc_removes=" << live_summary.removes << ") and verified crash recovery.\n";

    // =========================================================================
    // Scenario 2: RepairDatabaseEngine disaster recovery after missing CURRENT
    // and corrupted MANIFEST-* (salvaging WAL + partitioned Ribbon SSTables +
    // DeleteRange tombstones) traced & validated against CrashRecoveryTrace.tla.
    // =========================================================================
    if (argc == 3) {
        // Prepare disaster image: remove CURRENT and truncate every MANIFEST-* to garbage.
        test_support::CrashFileSystem disaster_prep(durable_image);
        const auto listed = disaster_prep.ListDirectory("db");
        if (!listed.has_value()) {
            std::cerr << "ERROR [RepairPrepList]: " << listed.error().message() << "\n";
            return 1;
        }
        for (const std::filesystem::path& entry : *listed) {
            const auto parsed = ParseNativeFileName(entry);
            if (!parsed.has_value()) {
                continue;
            }
            const std::filesystem::path full = std::filesystem::path("db") / entry.filename();
            if (parsed->type == FileType::Current) {
                RequireOk(disaster_prep.RemoveFile(full), "RemoveCurrentForRepair");
            } else if (parsed->type == FileType::Descriptor) {
                auto wf = disaster_prep.OpenWritable(full);
                if (!wf.has_value()) {
                    std::cerr << "ERROR [CorruptManifest]: " << wf.error().message() << "\n";
                    return 1;
                }
                RequireOk((*wf)->Append(AsBytes("corrupt")), "AppendCorruptManifest");
                RequireOk((*wf)->Sync(), "SyncCorruptManifest");
                RequireOk((*wf)->Close(), "CloseCorruptManifest");
            }
        }
        RequireOk(disaster_prep.SyncDirectory("db"), "SyncDisasterDir");
        const test_support::CrashImage disaster_image = disaster_prep.DurableImage();

        TracingFileSystem repair_fs(disaster_image);
        test_support::ManualExecutor repair_executor;
        test_support::ManualClock repair_clock;
        DatabaseEngineOptions repair_opts =
            MakeEngineOptions(&repair_fs, &repair_executor, &repair_clock);
        repair_opts.create_if_missing = false;

        RequireOk(RepairDatabaseEngine(repair_opts, "db"), "RepairDatabaseEngine");

        const test_support::CrashImage post_repair_image = repair_fs.DurableImage();
        const std::vector<TraceEvent> repair_recorded = repair_fs.events();

        // Verify post-repair crash image opens cleanly and preserves 100% of live + deleted keys!
        {
            test_support::CrashFileSystem verify_fs(post_repair_image);
            test_support::ManualExecutor verify_executor;
            test_support::ManualClock verify_clock;
            DatabaseEngineOptions verify_opts =
                MakeEngineOptions(&verify_fs, &verify_executor, &verify_clock);
            verify_opts.create_if_missing = false;
            auto reopened = DatabaseEngine::Open(verify_opts, "db");
            if (!reopened.has_value()) {
                std::cerr << "ERROR [PostRepairOpen]: " << reopened.error().message() << "\n";
                return 1;
            }
            VerifyDatabaseState(**reopened, expected, all_written_keys, "PostRepairRecover");
            reopened->reset();
        }

        const TraceSummary repair_summary = SummarizeTrace(repair_recorded);
        if (repair_summary.sync_tbl < 1 || repair_summary.sync_man < 1 ||
            repair_summary.renames < 1 || repair_summary.sync_dirs < 2 ||
            repair_summary.archives < 1) {
            std::cerr << "ERROR [RepairCoverage]: trace too shallow (sync_tbl="
                      << repair_summary.sync_tbl << " sync_man=" << repair_summary.sync_man
                      << " renames=" << repair_summary.renames
                      << " sync_dirs=" << repair_summary.sync_dirs
                      << " archives=" << repair_summary.archives << ")\n";
            return 1;
        }

        WriteTraceModule(argv[2], repair_recorded,
                         "Generated from real C++ RepairDatabaseEngine disaster recovery");

        std::cout << "Emitted " << repair_recorded.size()
                  << " RepairDatabaseEngine events (sync_tbl=" << repair_summary.sync_tbl
                  << ", sync_man=" << repair_summary.sync_man
                  << ", current_renames=" << repair_summary.renames
                  << ", sync_dirs=" << repair_summary.sync_dirs
                  << ", archives=" << repair_summary.archives
                  << ", removes=" << repair_summary.removes << ") and verified recovery.\n";
    }

    return 0;
}
