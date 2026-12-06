#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/block_cache.h"
#include "modern_leveldb/db.h"
#include "modern_leveldb/file_system.h"
#include "modern_leveldb/options.h"
#include "modern_leveldb/write_batch.h"
#include "support/memory_file_system.h"

namespace modern_leveldb {
namespace {

std::string ShardKey(int shard, int idx) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "s%02d:%05d", shard, idx);
    return std::string(buf);
}

std::string MakePatternValue(std::mt19937_64& rng, std::uint64_t gen) {
    static constexpr std::size_t kSizes[] = {0, 1, 17, 64, 512, 2048};
    const std::size_t sz = kSizes[rng() % (sizeof(kSizes) / sizeof(kSizes[0]))];
    std::string v(sz, static_cast<char>('a' + (gen % 26U)));
    if (sz >= 8U) {
        char tag[16];
        std::snprintf(tag, sizeof(tag), "%08llx", static_cast<unsigned long long>(gen));
        for (std::size_t i = 0; i < 8U; ++i) {
            v[i] = tag[i];
        }
    }
    return v;
}

std::string BinKey(std::initializer_list<unsigned char> bytes) {
    std::string out;
    out.reserve(bytes.size());
    for (const unsigned char b : bytes) {
        out.push_back(static_cast<char>(b));
    }
    return out;
}

class ReverseComparator final : public Comparator {
public:
    int Compare(const ByteView& a, const ByteView& b) const noexcept override {
        return -BytewiseComparator().Compare(a, b);
    }
    std::string_view Name() const noexcept override { return "regression.ReverseBytewise"; }
    void FindShortestSeparator(std::vector<std::byte>&, ByteView) const override {}
    void FindShortSuccessor(std::vector<std::byte>&) const override {}
};

// Wraps MemoryFileSystem with a strict byte quota returning ENOSPC (with optional
// truncated partial write before failure) to test disk-full durability & recovery.
class EnospcMemoryFileSystem final : public FileSystem {
public:
    explicit EnospcMemoryFileSystem(std::shared_ptr<test_support::MemoryFileSystem> inner)
        : inner_(std::move(inner)) {}

    void SetQuotaBytes(std::uint64_t remaining, bool partial_write_on_full) {
        const std::lock_guard lk(mu_);
        quota_enabled_ = true;
        remaining_ = remaining;
        partial_on_full_ = partial_write_on_full;
        enospc_hits_ = 0;
    }

    void DisableQuota() {
        const std::lock_guard lk(mu_);
        quota_enabled_ = false;
    }

    std::uint64_t enospc_hits() const {
        const std::lock_guard lk(mu_);
        return enospc_hits_;
    }

    Result<std::unique_ptr<SequentialFile>> OpenSequential(
        const std::filesystem::path& path) override {
        return inner_->OpenSequential(path);
    }
    Result<std::unique_ptr<RandomAccessFile>> OpenRandomAccess(
        const std::filesystem::path& path, std::optional<std::uint64_t> expected_size) override {
        return inner_->OpenRandomAccess(path, expected_size);
    }
    Result<std::unique_ptr<WritableFile>> OpenWritable(const std::filesystem::path& path) override {
        auto opened = inner_->OpenWritable(path);
        if (!opened.has_value()) {
            return opened;
        }
        return std::make_unique<QuotaWritableFile>(*this, std::move(*opened));
    }
    Result<std::unique_ptr<WritableFile>> OpenAppendable(
        const std::filesystem::path& path) override {
        auto opened = inner_->OpenAppendable(path);
        if (!opened.has_value()) {
            return opened;
        }
        return std::make_unique<QuotaWritableFile>(*this, std::move(*opened));
    }
    Result<bool> FileExists(const std::filesystem::path& path) const override {
        return inner_->FileExists(path);
    }
    Result<std::vector<std::filesystem::path>> ListDirectory(
        const std::filesystem::path& path) const override {
        return inner_->ListDirectory(path);
    }
    Result<std::uint64_t> FileSize(const std::filesystem::path& path) const override {
        return inner_->FileSize(path);
    }
    Status CreateDir(const std::filesystem::path& path) override { return inner_->CreateDir(path); }
    Status RemoveFile(const std::filesystem::path& path) override {
        return inner_->RemoveFile(path);
    }
    Status RemoveDir(const std::filesystem::path& path) override { return inner_->RemoveDir(path); }
    Status RenameFile(const std::filesystem::path& src, const std::filesystem::path& dst) override {
        return inner_->RenameFile(src, dst);
    }
    Status SyncDirectory(const std::filesystem::path& path) override {
        return inner_->SyncDirectory(path);
    }
    Result<std::unique_ptr<FileLock>> LockFile(const std::filesystem::path& path) override {
        return inner_->LockFile(path);
    }

private:
    class QuotaWritableFile final : public WritableFile {
    public:
        QuotaWritableFile(EnospcMemoryFileSystem& owner, std::unique_ptr<WritableFile> file)
            : owner_(owner), file_(std::move(file)) {}

        Status Append(ByteView data) override {
            std::size_t prefix = data.size();
            bool fail = false;
            {
                const std::lock_guard lk(owner_.mu_);
                if (owner_.quota_enabled_) {
                    if (data.size() > owner_.remaining_) {
                        fail = true;
                        ++owner_.enospc_hits_;
                        prefix = owner_.partial_on_full_
                                     ? static_cast<std::size_t>(owner_.remaining_)
                                     : 0U;
                        owner_.remaining_ = 0;
                    } else {
                        owner_.remaining_ -= data.size();
                    }
                }
            }
            if (fail) {
                if (prefix > 0U) {
                    static_cast<void>(file_->Append(data.first(prefix)));
                    static_cast<void>(file_->Flush());
                }
                return std::unexpected(Error::Io("No space left on device (ENOSPC)"));
            }
            return file_->Append(data);
        }

        Status Flush() override { return file_->Flush(); }
        Status Sync() override { return file_->Sync(); }
        Status Close() override { return file_->Close(); }

    private:
        EnospcMemoryFileSystem& owner_;
        std::unique_ptr<WritableFile> file_;
    };

    std::shared_ptr<test_support::MemoryFileSystem> inner_;
    mutable std::mutex mu_;
    bool quota_enabled_ = false;
    bool partial_on_full_ = true;
    std::uint64_t remaining_ = 0;
    std::uint64_t enospc_hits_ = 0;
};

void ExpectFullModelMatch(Database& db, const std::map<std::string, std::string>& truth,
                          int num_shards = 4) {
    auto it_res = db.NewIterator(ReadOptions{.fill_cache = true, .readahead_size = 0});
    ASSERT_TRUE(it_res.has_value()) << it_res.error().ToString();
    Iterator it = std::move(*it_res);

    ASSERT_TRUE(it.SeekToFirst().has_value());
    auto exp = truth.begin();
    while (it.valid()) {
        ASSERT_NE(exp, truth.end());
        EXPECT_EQ(AsStringView(it.key()), exp->first);
        EXPECT_EQ(AsStringView(it.value()), exp->second);
        ++exp;
        ASSERT_TRUE(it.Next().has_value());
    }
    EXPECT_EQ(exp, truth.end());

    ASSERT_TRUE(it.SeekToLast().has_value());
    auto rexp = truth.rbegin();
    while (it.valid()) {
        ASSERT_NE(rexp, truth.rend());
        EXPECT_EQ(AsStringView(it.key()), rexp->first);
        EXPECT_EQ(AsStringView(it.value()), rexp->second);
        ++rexp;
        ASSERT_TRUE(it.Prev().has_value());
    }
    EXPECT_EQ(rexp, truth.rend());

    std::vector<std::string> probes;
    probes.reserve(truth.size() + static_cast<std::size_t>(num_shards) * 16U);
    for (const auto& [k, _] : truth) {
        probes.push_back(k);
    }
    for (int s = 0; s < num_shards; ++s) {
        for (int i = 0; i < 16; ++i) {
            probes.push_back(ShardKey(s, i * 19) + "_absent");
        }
    }
    std::vector<ByteView> views;
    views.reserve(probes.size());
    for (const auto& k : probes) {
        views.push_back(AsBytes(k));
    }
    auto mg = db.MultiGet(views, MultiGetOptions{.max_concurrency = 4});
    ASSERT_TRUE(mg.has_value());
    ASSERT_EQ(mg->size(), probes.size());
    for (std::size_t i = 0; i < probes.size(); ++i) {
        ASSERT_TRUE((*mg)[i].has_value());
        const auto found = truth.find(probes[i]);
        if (found == truth.end()) {
            EXPECT_FALSE((*mg)[i]->has_value());
        } else {
            ASSERT_TRUE((*mg)[i]->has_value());
            EXPECT_EQ(AsStringView(**(*mg)[i]), found->second);
        }
    }
}

TEST(ModernArchitectureRegressionTest,
     FullFeatureCartesianChaosUnderConcurrentReadsSnapshotsAndCompaction) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("cartesian-chaos");

    auto make_opts = [&](bool create) {
        Options o;
        o.create_if_missing = create;
        o.file_system = fs;
        o.write_buffer_size = 64 * 1024;
        o.max_file_size = 128 * 1024;
        o.max_open_files = 74;
        o.allow_mmap_reads = false;
        o.block_size = 1024;
        o.bloom_bits_per_key = 10;
        o.bloom_filter_layout = BloomFilterLayout::Ribbon;
        o.compression = Compression::Zstd;
        o.block_cache =
            CreateBlockCacheWithOptions({.capacity = 64 * 1024, .policy = BlockCachePolicy::Clock})
                .value();
        o.cache_index_and_filter_blocks = true;
        o.max_write_buffer_number = 4;
        o.max_subcompactions = 4;
        o.prefix_extractor = NewFixedPrefixExtractor(4);
        o.level_compaction_dynamic_level_bytes = true;
        o.max_bytes_for_level_base = 1024 * 1024;
        o.max_bytes_for_level_multiplier = 4.0;
        o.partition_filters_and_index = true;
        o.metadata_block_size = 256;
        return o;
    };

    auto opened = Database::Open(make_opts(true), dir);
    ASSERT_TRUE(opened.has_value()) << opened.error().ToString();
    Database db = std::move(*opened);

    struct ShardModel {
        std::mutex mu;
        std::map<std::string, std::string> kv;
    };
    constexpr int kShards = 4;
    constexpr int kKeySpace = 240;
    constexpr int kOpsPerWriter = 180;
    std::vector<std::unique_ptr<ShardModel>> models;
    models.reserve(kShards);
    for (int s = 0; s < kShards; ++s) {
        models.push_back(std::make_unique<ShardModel>());
    }

    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};

    std::vector<std::thread> writers;
    for (int s = 0; s < kShards; ++s) {
        writers.emplace_back([&, s] {
            std::mt19937_64 rng(std::uint64_t{0xC10000} +
                                static_cast<std::uint64_t>(s) * std::uint64_t{997});
            for (int op = 0; op < kOpsPerWriter; ++op) {
                const int roll = static_cast<int>(rng() % 100U);
                const WriteOptions wopts{.sync = (op % 25 == 0)};
                const std::lock_guard lk(models[static_cast<std::size_t>(s)]->mu);
                auto& kv = models[static_cast<std::size_t>(s)]->kv;
                if (roll < 52) {
                    const std::string k = ShardKey(s, static_cast<int>(rng() % kKeySpace));
                    const std::string v = MakePatternValue(rng, static_cast<std::uint64_t>(op));
                    if (!db.Put(AsBytes(k), AsBytes(v), wopts).has_value()) {
                        failed.store(true);
                        return;
                    }
                    kv[k] = v;
                } else if (roll < 72) {
                    const std::string k = ShardKey(s, static_cast<int>(rng() % kKeySpace));
                    if (!db.Delete(AsBytes(k), wopts).has_value()) {
                        failed.store(true);
                        return;
                    }
                    kv.erase(k);
                } else if (roll < 86) {
                    const int a = static_cast<int>(rng() % kKeySpace);
                    const int b = std::min(kKeySpace, a + 1 + static_cast<int>(rng() % 24U));
                    const std::string ka = ShardKey(s, a);
                    const std::string kb = ShardKey(s, b);
                    if (!db.DeleteRange(AsBytes(ka), AsBytes(kb), wopts).has_value()) {
                        failed.store(true);
                        return;
                    }
                    for (auto it = kv.lower_bound(ka); it != kv.end() && it->first < kb;) {
                        it = kv.erase(it);
                    }
                } else {
                    WriteBatch wb;
                    for (int j = 0; j < 3; ++j) {
                        const int sub = static_cast<int>(rng() % 3U);
                        if (sub == 0) {
                            const std::string k = ShardKey(s, static_cast<int>(rng() % kKeySpace));
                            const std::string v =
                                MakePatternValue(rng, static_cast<std::uint64_t>(op * 10 + j));
                            if (!wb.Put(AsBytes(k), AsBytes(v)).has_value()) {
                                failed.store(true);
                                return;
                            }
                            kv[k] = v;
                        } else if (sub == 1) {
                            const std::string k = ShardKey(s, static_cast<int>(rng() % kKeySpace));
                            if (!wb.Delete(AsBytes(k)).has_value()) {
                                failed.store(true);
                                return;
                            }
                            kv.erase(k);
                        } else {
                            const int a = static_cast<int>(rng() % kKeySpace);
                            const int b =
                                std::min(kKeySpace, a + 1 + static_cast<int>(rng() % 12U));
                            const std::string ka = ShardKey(s, a);
                            const std::string kb = ShardKey(s, b);
                            if (!wb.DeleteRange(AsBytes(ka), AsBytes(kb)).has_value()) {
                                failed.store(true);
                                return;
                            }
                            for (auto it = kv.lower_bound(ka); it != kv.end() && it->first < kb;) {
                                it = kv.erase(it);
                            }
                        }
                    }
                    const Status st = (op & 1) ? db.Write(wb, wopts) : db.WriteExclusive(wb, wopts);
                    if (!st.has_value()) {
                        failed.store(true);
                        return;
                    }
                }
            }
        });
    }

    std::vector<std::thread> readers;
    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&, r] {
            std::mt19937_64 rng(std::uint64_t{0xB20000} +
                                static_cast<std::uint64_t>(r) * std::uint64_t{313});
            std::vector<std::byte> buf;
            while (!stop.load(std::memory_order_relaxed)) {
                const int mode = static_cast<int>(rng() % 4U);
                if (mode == 0) {
                    const std::string k = ShardKey(static_cast<int>(rng() % kShards),
                                                   static_cast<int>(rng() % kKeySpace));
                    if (!db.Get(AsBytes(k), buf, ReadOptions{.fill_cache = (rng() & 1U) != 0U})
                             .has_value()) {
                        failed.store(true);
                        return;
                    }
                } else if (mode == 1) {
                    std::vector<std::string> ks;
                    std::vector<ByteView> vs;
                    for (int i = 0; i < 12; ++i) {
                        ks.push_back(ShardKey(static_cast<int>(rng() % kShards),
                                              static_cast<int>(rng() % kKeySpace)));
                    }
                    for (const auto& k : ks) {
                        vs.push_back(AsBytes(k));
                    }
                    auto mg = db.MultiGet(vs, MultiGetOptions{.max_concurrency = 4});
                    if (!mg.has_value()) {
                        failed.store(true);
                        return;
                    }
                    for (const auto& item : *mg) {
                        if (!item.has_value()) {
                            failed.store(true);
                            return;
                        }
                    }
                } else if (mode == 2) {
                    const int s = static_cast<int>(rng() % kShards);
                    const std::string pfx = ShardKey(s, 0);
                    ReadOptions ro;
                    ro.prefix_same_as_start = true;
                    ro.readahead_size = (rng() & 1U) ? 0U : 8192U;
                    auto it = db.NewIterator(ro);
                    if (!it.has_value() || !it->Seek(AsBytes(pfx)).has_value()) {
                        failed.store(true);
                        return;
                    }
                    std::string prev;
                    for (int step = 0; step < 25 && it->valid(); ++step) {
                        const std::string cur(AsStringView(it->key()));
                        if (cur.substr(0, 4) != pfx.substr(0, 4) ||
                            (!prev.empty() && !(prev < cur))) {
                            failed.store(true);
                            return;
                        }
                        prev = cur;
                        if (!it->Next().has_value()) {
                            failed.store(true);
                            return;
                        }
                    }
                } else {
                    const int s = static_cast<int>(rng() % kShards);
                    const int a = static_cast<int>(rng() % (kKeySpace / 2));
                    const int b = a + 10 + static_cast<int>(rng() % (kKeySpace / 2));
                    const std::string lo = ShardKey(s, a);
                    const std::string hi = ShardKey(s, b);
                    ReadOptions ro;
                    ro.iterate_lower_bound = AsBytes(lo);
                    ro.iterate_upper_bound = AsBytes(hi);
                    auto it = db.NewIterator(ro);
                    if (!it.has_value() || !it->SeekToFirst().has_value()) {
                        failed.store(true);
                        return;
                    }
                    std::vector<std::string> fwd;
                    while (it->valid()) {
                        const std::string k(AsStringView(it->key()));
                        if (k < lo || k >= hi) {
                            failed.store(true);
                            return;
                        }
                        fwd.push_back(k);
                        if (!it->Next().has_value()) {
                            failed.store(true);
                            return;
                        }
                    }
                    if (!it->SeekToLast().has_value()) {
                        failed.store(true);
                        return;
                    }
                    std::vector<std::string> rev;
                    while (it->valid()) {
                        rev.emplace_back(AsStringView(it->key()));
                        if (!it->Prev().has_value()) {
                            failed.store(true);
                            return;
                        }
                    }
                    std::reverse(rev.begin(), rev.end());
                    if (fwd != rev) {
                        failed.store(true);
                        return;
                    }
                }
            }
        });
    }

    std::thread snapshotter([&] {
        int s = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            std::optional<Snapshot> snap;
            std::map<std::string, std::string> frozen;
            {
                const std::lock_guard lk(models[static_cast<std::size_t>(s)]->mu);
                auto sr = db.GetSnapshot();
                if (!sr.has_value()) {
                    failed.store(true);
                    return;
                }
                snap.emplace(std::move(*sr));
                frozen = models[static_cast<std::size_t>(s)]->kv;
            }
            const std::string lo = ShardKey(s, 0);
            const std::string hi = ShardKey(s + 1, 0);
            ReadOptions ro;
            ro.snapshot = &*snap;
            ro.iterate_lower_bound = AsBytes(lo);
            ro.iterate_upper_bound = AsBytes(hi);
            auto it = db.NewIterator(ro);
            if (!it.has_value() || !it->SeekToFirst().has_value()) {
                failed.store(true);
                return;
            }
            auto exp = frozen.begin();
            while (it->valid()) {
                if (exp == frozen.end() || AsStringView(it->key()) != exp->first ||
                    AsStringView(it->value()) != exp->second) {
                    failed.store(true);
                    return;
                }
                ++exp;
                if (!it->Next().has_value()) {
                    failed.store(true);
                    return;
                }
            }
            if (exp != frozen.end()) {
                failed.store(true);
                return;
            }
            s = (s + 1) % kShards;
        }
    });

    std::thread maintainer([&] {
        int iter = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (iter % 3 == 0) {
                if (!db.Flush().has_value()) {
                    failed.store(true);
                    return;
                }
            } else if (iter % 3 == 1) {
                const std::string a = ShardKey(iter % kShards, 0);
                const std::string b = ShardKey((iter % kShards) + 1, 0);
                if (!db.CompactRange(AsBytes(a), AsBytes(b)).has_value()) {
                    failed.store(true);
                    return;
                }
            } else {
                const std::string a = ShardKey(0, 0);
                const std::string b = ShardKey(kShards, 0);
                const KeyRange kr{.start = AsBytes(a), .limit = AsBytes(b)};
                if (!db.GetApproximateSizes(std::span<const KeyRange>(&kr, 1)).has_value() ||
                    !db.GetStats().has_value()) {
                    failed.store(true);
                    return;
                }
            }
            ++iter;
        }
    });

    for (auto& w : writers) {
        w.join();
    }
    stop.store(true, std::memory_order_relaxed);
    for (auto& r : readers) {
        r.join();
    }
    snapshotter.join();
    maintainer.join();

    ASSERT_FALSE(failed.load());

    std::map<std::string, std::string> total_truth;
    for (int s = 0; s < kShards; ++s) {
        for (const auto& [k, v] : models[static_cast<std::size_t>(s)]->kv) {
            total_truth.emplace(k, v);
        }
    }

    ExpectFullModelMatch(db, total_truth, kShards);
    ASSERT_TRUE(db.Close().has_value());

    {
        auto reopened = Database::Open(make_opts(false), dir);
        ASSERT_TRUE(reopened.has_value());
        ExpectFullModelMatch(*reopened, total_truth, kShards);
        ASSERT_TRUE(reopened->Close().has_value());
    }

    {
        static_cast<void>(fs->RemoveFile(dir / "CURRENT"));
        ASSERT_TRUE(RepairDatabase(make_opts(false), dir).has_value());
        auto repaired = Database::Open(make_opts(false), dir);
        ASSERT_TRUE(repaired.has_value());
        ExpectFullModelMatch(*repaired, total_truth, kShards);
        ASSERT_TRUE(repaired->Close().has_value());
    }
}

TEST(ModernArchitectureRegressionTest,
     BinaryEmbeddedNullEmptyKeysAndValuesAcrossPartitionedRibbonDeleteRangeAndRepair) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("binary-empty");

    Options o;
    o.create_if_missing = true;
    o.file_system = fs;
    o.write_buffer_size = 64 * 1024;
    o.block_size = 1024;
    o.bloom_bits_per_key = 10;
    o.bloom_filter_layout = BloomFilterLayout::Ribbon;
    o.partition_filters_and_index = true;
    o.metadata_block_size = 256;
    o.cache_index_and_filter_blocks = true;
    o.block_cache = CreateBlockCache(64 * 1024);

    std::map<std::string, std::string> truth;
    {
        auto db = Database::Open(o, dir).value();
        const std::vector<std::pair<std::string, std::string>> entries = {
            {"", ""},
            {BinKey({0x00}), ""},
            {BinKey({0x00, 0x00}), BinKey({0x00, 0xff, 0x00})},
            {BinKey({0x00, 0xff}), "mid_nul_ff"},
            {BinKey({0x01, 0x00, 0x01}), "one_nul_one"},
            {BinKey({0xfe, 0xff, 0xff}), "almost_max"},
            {BinKey({0xff}), "single_ff"},
            {BinKey({0xff, 0x00}), "ff_nul"},
            {BinKey({0xff, 0xff, 0xff, 0xff}), "all_ff"},
        };
        for (const auto& [k, v] : entries) {
            ASSERT_TRUE(db.Put(AsBytes(k), AsBytes(v), WriteOptions{.sync = true}).has_value());
            truth[k] = v;
        }
        for (int i = 0; i < 200; ++i) {
            const std::string k = BinKey({0x10, 0x00, static_cast<unsigned char>(i >> 8),
                                          static_cast<unsigned char>(i & 0xff), 0xff, 0x00});
            const std::string v = (i % 5 == 0) ? "" : std::string(96, static_cast<char>(i & 0xff));
            ASSERT_TRUE(db.Put(AsBytes(k), AsBytes(v)).has_value());
            truth[k] = v;
        }
        ASSERT_TRUE(db.Flush().has_value());

        const std::string dr_lo = BinKey({0x00, 0x00});
        const std::string dr_hi = BinKey({0x10, 0x00, 0x00, 0x40});
        ASSERT_TRUE(
            db.DeleteRange(AsBytes(dr_lo), AsBytes(dr_hi), WriteOptions{.sync = true}).has_value());
        for (auto it = truth.lower_bound(dr_lo); it != truth.end() && it->first < dr_hi;) {
            it = truth.erase(it);
        }
        ASSERT_TRUE(db.Put(AsBytes(""), AsBytes("temp")).has_value());
        ASSERT_TRUE(db.Put(AsBytes(""), AsBytes("")).has_value());
        truth[""] = "";
        ASSERT_TRUE(db.CompactRange(std::nullopt, std::nullopt).has_value());
        ASSERT_TRUE(db.Close().has_value());
    }

    o.create_if_missing = false;
    auto verify = [&] {
        auto db = Database::Open(o, dir).value();
        ExpectFullModelMatch(db, truth, 1);
        auto it = db.NewIterator().value();
        ASSERT_TRUE(it.Seek(AsBytes("")).has_value());
        ASSERT_TRUE(it.valid());
        EXPECT_TRUE(it.key().empty());
        EXPECT_TRUE(it.value().empty());
        std::vector<std::byte> got;
        ASSERT_TRUE(db.Get(AsBytes(""), got).value());
        EXPECT_TRUE(got.empty());
        EXPECT_FALSE(db.Get(AsBytes(BinKey({0x00, 0x00})), got).value());
        ASSERT_TRUE(db.Close().has_value());
    };
    verify();
    ASSERT_TRUE(RepairDatabase(o, dir).has_value());
    verify();
}

TEST(ModernArchitectureRegressionTest,
     OversizedKeysAndValuesExceedingWriteBufferAndMultipleWalBlocks) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("oversized-kv");

    Options o;
    o.create_if_missing = true;
    o.file_system = fs;
    o.write_buffer_size = 128 * 1024;
    o.max_file_size = 1024 * 1024;
    o.bloom_bits_per_key = 10;
    o.bloom_filter_layout = BloomFilterLayout::Ribbon;
    o.partition_filters_and_index = true;
    o.metadata_block_size = 4096;
    o.compression = Compression::Zstd;

    const std::string huge_key_1 = "hk1:" + std::string(32'768, 'K');
    const std::string huge_key_2 = "hk2:" + std::string(32'768, 'L');
    std::string huge_val(512 * 1024, '\0');
    for (std::size_t i = 0; i < huge_val.size(); ++i) {
        huge_val[i] = static_cast<char>((i * 131U + 7U) & 0xffU);
    }

    {
        auto db = Database::Open(o, dir).value();
        ASSERT_TRUE(
            db.Put(AsBytes(huge_key_1), AsBytes(huge_val), WriteOptions{.sync = true}).has_value());
        ASSERT_TRUE(db.Put(AsBytes(huge_key_2), AsBytes("tiny"), WriteOptions{.sync = true})
                        .has_value());
        ASSERT_TRUE(
            db.Put(AsBytes("small_key"), AsBytes(huge_val), WriteOptions{.sync = true}).has_value());
        ASSERT_TRUE(db.Flush().has_value());
        ASSERT_TRUE(db.CompactRange(std::nullopt, std::nullopt).has_value());
        ASSERT_TRUE(db.Close().has_value());
    }

    o.create_if_missing = false;
    {
        auto db = Database::Open(o, dir).value();
        std::vector<std::byte> got;
        ASSERT_TRUE(db.Get(AsBytes(huge_key_1), got).value());
        EXPECT_EQ(AsStringView(got), huge_val);
        ASSERT_TRUE(db.Get(AsBytes(huge_key_2), got).value());
        EXPECT_EQ(AsStringView(got), "tiny");
        ASSERT_TRUE(db.Get(AsBytes("small_key"), got).value());
        EXPECT_EQ(AsStringView(got), huge_val);
        ASSERT_TRUE(db.Close().has_value());
    }
}

TEST(ModernArchitectureRegressionTest,
     HundredStaggeredSnapshotsWithInterleavedDeleteRangeAndCompactionRetention) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("hundred-snaps");

    Options o;
    o.create_if_missing = true;
    o.file_system = fs;
    o.write_buffer_size = 64 * 1024;
    o.max_file_size = 128 * 1024;
    o.bloom_filter_layout = BloomFilterLayout::Ribbon;
    o.partition_filters_and_index = true;
    o.metadata_block_size = 512;
    o.max_subcompactions = 4;

    auto db = Database::Open(o, dir).value();
    std::map<std::string, std::string> cur;
    std::vector<Snapshot> snaps;
    std::vector<std::map<std::string, std::string>> snap_models;
    std::mt19937_64 rng(std::uint64_t{0xC6100});

    for (int round = 0; round < 100; ++round) {
        for (int m = 0; m < 10; ++m) {
            const int roll = static_cast<int>(rng() % 10U);
            if (roll < 5) {
                char k[32];
                std::snprintf(k, sizeof(k), "k:%04d", static_cast<int>(rng() % 100U));
                const std::string v = "r" + std::to_string(round) + "_m" + std::to_string(m);
                ASSERT_TRUE(db.Put(AsBytes(k), AsBytes(v)).has_value());
                cur[k] = v;
            } else if (roll < 7) {
                char k[32];
                std::snprintf(k, sizeof(k), "k:%04d", static_cast<int>(rng() % 100U));
                ASSERT_TRUE(db.Delete(AsBytes(k)).has_value());
                cur.erase(k);
            } else {
                const int a = static_cast<int>(rng() % 85U);
                const int b = a + 1 + static_cast<int>(rng() % 15U);
                char ka[32], kb[32];
                std::snprintf(ka, sizeof(ka), "k:%04d", a);
                std::snprintf(kb, sizeof(kb), "k:%04d", b);
                ASSERT_TRUE(db.DeleteRange(AsBytes(ka), AsBytes(kb)).has_value());
                for (auto it = cur.lower_bound(ka); it != cur.end() && it->first < kb;) {
                    it = cur.erase(it);
                }
            }
        }
        snaps.push_back(db.GetSnapshot().value());
        snap_models.push_back(cur);
        if (round % 20 == 19) {
            ASSERT_TRUE(db.Flush().has_value());
        }
        if (round % 50 == 49) {
            ASSERT_TRUE(db.CompactRange(std::nullopt, std::nullopt).has_value());
        }
    }

    ASSERT_TRUE(db.Flush().has_value());
    ASSERT_TRUE(db.CompactRange(std::nullopt, std::nullopt).has_value());

    for (std::size_t s = 0; s < snaps.size(); ++s) {
        const auto& exp = snap_models[s];
        auto it = db.NewIterator(ReadOptions{.snapshot = &snaps[s]}).value();
        ASSERT_TRUE(it.SeekToFirst().has_value());
        auto eit = exp.begin();
        while (it.valid()) {
            ASSERT_NE(eit, exp.end()) << "snapshot=" << s;
            EXPECT_EQ(AsStringView(it.key()), eit->first) << "snapshot=" << s;
            EXPECT_EQ(AsStringView(it.value()), eit->second) << "snapshot=" << s;
            ++eit;
            ASSERT_TRUE(it.Next().has_value());
        }
        EXPECT_EQ(eit, exp.end()) << "snapshot=" << s;

        for (int i = 0; i < 100; i += 5) {
            char k[32];
            std::snprintf(k, sizeof(k), "k:%04d", i);
            std::vector<std::byte> got;
            const auto res = db.Get(AsBytes(k), got, ReadOptions{.snapshot = &snaps[s]});
            ASSERT_TRUE(res.has_value());
            const auto found = exp.find(k);
            if (found == exp.end()) {
                EXPECT_FALSE(*res) << "snapshot=" << s << " key=" << k;
            } else {
                ASSERT_TRUE(*res) << "snapshot=" << s << " key=" << k;
                EXPECT_EQ(AsStringView(got), found->second);
            }
        }
    }
    snaps.clear();
    ASSERT_TRUE(db.Close().has_value());
}

TEST(ModernArchitectureRegressionTest,
     FiveLayoutMixedFormatDatabaseInteroperatesAcrossAllMetadataVersions) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("five-layouts");

    struct Phase {
        BloomFilterLayout layout;
        bool partitioned;
        Compression comp;
    };
    const Phase phases[] = {
        {BloomFilterLayout::BlockBased, false, Compression::None},
        {BloomFilterLayout::FullTable, false, Compression::Snappy},
        {BloomFilterLayout::Ribbon, false, Compression::Zstd},
        {BloomFilterLayout::FullTable, true, Compression::Snappy},
        {BloomFilterLayout::Ribbon, true, Compression::Zstd},
    };

    std::map<std::string, std::string> truth;
    for (int p = 0; p < 5; ++p) {
        Options o;
        o.create_if_missing = (p == 0);
        o.file_system = fs;
        o.write_buffer_size = 64 * 1024;
        o.block_size = 1024;
        o.bloom_bits_per_key = 10;
        o.bloom_filter_layout = phases[p].layout;
        o.partition_filters_and_index = phases[p].partitioned;
        o.metadata_block_size = 256;
        o.compression = phases[p].comp;
        o.cache_index_and_filter_blocks = true;
        o.block_cache = CreateBlockCache(128 * 1024);

        auto db = Database::Open(o, dir).value();
        for (int i = 0; i < 120; ++i) {
            char k[32];
            std::snprintf(k, sizeof(k), "p%d:k%04d", p, i);
            const std::string v = "phase_" + std::to_string(p) + "_" + std::string(80, 'X');
            ASSERT_TRUE(db.Put(AsBytes(k), AsBytes(v)).has_value());
            truth[k] = v;
        }
        if (p > 0) {
            char lo[32], hi[32];
            std::snprintf(lo, sizeof(lo), "p%d:k0030", p - 1);
            std::snprintf(hi, sizeof(hi), "p%d:k0070", p - 1);
            ASSERT_TRUE(db.DeleteRange(AsBytes(lo), AsBytes(hi)).has_value());
            for (auto it = truth.lower_bound(lo); it != truth.end() && it->first < hi;) {
                it = truth.erase(it);
            }
        }
        ASSERT_TRUE(db.Flush().has_value());
        ASSERT_TRUE(db.Close().has_value());
    }

    Options final_o;
    final_o.create_if_missing = false;
    final_o.file_system = fs;
    final_o.bloom_bits_per_key = 10;
    final_o.bloom_filter_layout = BloomFilterLayout::Ribbon;
    final_o.partition_filters_and_index = true;
    final_o.cache_index_and_filter_blocks = true;
    final_o.block_cache = CreateBlockCache(64 * 1024);
    {
        auto db = Database::Open(final_o, dir).value();
        ExpectFullModelMatch(db, truth, 1);
        ASSERT_TRUE(db.CompactRange(std::nullopt, std::nullopt).has_value());
        ASSERT_TRUE(db.Close().has_value());
    }
    ASSERT_TRUE(RepairDatabase(final_o, dir).has_value());
    {
        auto db = Database::Open(final_o, dir).value();
        ExpectFullModelMatch(db, truth, 1);
        ASSERT_TRUE(db.Close().has_value());
    }
}

TEST(ModernArchitectureRegressionTest,
     CustomReverseComparatorWorksWithDeleteRangeAndTwoLevelPartitionedIndex) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("reverse-cmp");
    auto rev_cmp = std::make_shared<ReverseComparator>();

    Options o;
    o.comparator = rev_cmp;
    o.create_if_missing = true;
    o.file_system = fs;
    o.write_buffer_size = 64 * 1024;
    o.block_size = 512;
    o.bloom_bits_per_key = 10;
    o.bloom_filter_layout = BloomFilterLayout::Automatic;
    o.partition_filters_and_index = true;
    o.metadata_block_size = 256;
    o.cache_index_and_filter_blocks = true;
    o.block_cache = CreateBlockCache(64 * 1024);

    auto rev_less = [](const std::string& a, const std::string& b) { return a > b; };
    std::map<std::string, std::string, decltype(rev_less)> truth(rev_less);

    {
        auto db = Database::Open(o, dir).value();
        for (int i = 0; i < 400; ++i) {
            char k[32];
            std::snprintf(k, sizeof(k), "k:%04d", i);
            const std::string v = "rv_" + std::to_string(i) + "_" + std::string(48, 'r');
            ASSERT_TRUE(db.Put(AsBytes(k), AsBytes(v)).has_value());
            truth[k] = v;
        }
        ASSERT_TRUE(db.Flush().has_value());
        // Under ReverseComparator, "k:0300" < "k:0150", so this deletes [151..300].
        ASSERT_TRUE(db.DeleteRange(AsBytes("k:0300"), AsBytes("k:0150"), WriteOptions{.sync = true})
                        .has_value());
        for (auto it = truth.lower_bound("k:0300");
             it != truth.end() && rev_less(it->first, "k:0150");) {
            it = truth.erase(it);
        }
        // Inverted range under reverse comparator is a no-op.
        ASSERT_TRUE(db.DeleteRange(AsBytes("k:0100"), AsBytes("k:0350")).has_value());
        ASSERT_TRUE(db.CompactRange(std::nullopt, std::nullopt).has_value());
        ASSERT_TRUE(db.Close().has_value());
    }

    o.create_if_missing = false;
    auto verify_rev = [&] {
        auto db = Database::Open(o, dir).value();
        auto it = db.NewIterator().value();
        ASSERT_TRUE(it.SeekToFirst().has_value());
        auto exp = truth.begin();
        while (it.valid()) {
            ASSERT_NE(exp, truth.end());
            EXPECT_EQ(AsStringView(it.key()), exp->first);
            EXPECT_EQ(AsStringView(it.value()), exp->second);
            ++exp;
            ASSERT_TRUE(it.Next().has_value());
        }
        EXPECT_EQ(exp, truth.end());

        ASSERT_TRUE(it.SeekToLast().has_value());
        auto rexp = truth.rbegin();
        while (it.valid()) {
            ASSERT_NE(rexp, truth.rend());
            EXPECT_EQ(AsStringView(it.key()), rexp->first);
            EXPECT_EQ(AsStringView(it.value()), rexp->second);
            ++rexp;
            ASSERT_TRUE(it.Prev().has_value());
        }
        EXPECT_EQ(rexp, truth.rend());

        std::vector<std::byte> got;
        EXPECT_FALSE(db.Get(AsBytes("k:0250"), got).value());
        EXPECT_TRUE(db.Get(AsBytes("k:0150"), got).value());
        EXPECT_TRUE(db.Get(AsBytes("k:0301"), got).value());
        ASSERT_TRUE(db.Close().has_value());
    };
    verify_rev();
    ASSERT_TRUE(RepairDatabase(o, dir).has_value());
    verify_rev();
}

TEST(ModernArchitectureRegressionTest,
     SurvivingIteratorsAndSnapshotsRetainLockAndReadEvictedPartitionsAfterCloseAndDestroy) {
    auto fs = std::make_shared<test_support::MemoryFileSystem>();
    const std::filesystem::path dir("surviving-handles");
    auto cache = CreateBlockCache(32 * 1024);

    auto make_opts = [&](bool create) {
        Options o;
        o.create_if_missing = create;
        o.file_system = fs;
        o.write_buffer_size = 64 * 1024;
        o.max_file_size = 64 * 1024;
        o.max_open_files = 74;
        o.allow_mmap_reads = false;
        o.block_size = 512;
        o.bloom_bits_per_key = 10;
        o.bloom_filter_layout = BloomFilterLayout::Ribbon;
        o.partition_filters_and_index = true;
        o.metadata_block_size = 256;
        o.cache_index_and_filter_blocks = true;
        o.block_cache = cache;
        return o;
    };

    std::map<std::string, std::string> truth;
    std::optional<Iterator> surviving_it1;
    std::optional<Iterator> surviving_it2;
    std::optional<Snapshot> surviving_snap;
    {
        auto db = Database::Open(make_opts(true), dir).value();
        for (int i = 0; i < 400; ++i) {
            char k[32];
            std::snprintf(k, sizeof(k), "life:%05d", i);
            const std::string v = "val_" + std::to_string(i) + "_" + std::string(100, 'L');
            ASSERT_TRUE(db.Put(AsBytes(k), AsBytes(v)).has_value());
            truth[k] = v;
        }
        ASSERT_TRUE(db.DeleteRange(AsBytes("life:00100"), AsBytes("life:00160")).has_value());
        for (int i = 100; i < 160; ++i) {
            char k[32];
            std::snprintf(k, sizeof(k), "life:%05d", i);
            truth.erase(k);
        }
        ASSERT_TRUE(db.Flush().has_value());

        surviving_snap.emplace(db.GetSnapshot().value());
        surviving_it1.emplace(db.NewIterator(ReadOptions{.snapshot = &*surviving_snap}).value());
        surviving_it2.emplace(
            db.NewIterator(ReadOptions{.fill_cache = false, .readahead_size = 4096}).value());
        ASSERT_TRUE(surviving_it1->SeekToFirst().has_value());
        ASSERT_TRUE(db.Close().has_value());
    }

    {
        auto second = Database::Open(make_opts(false), dir);
        ASSERT_FALSE(second.has_value());
        EXPECT_EQ(second.error().code(), ErrorCode::Busy);
    }

    auto exp = truth.begin();
    while (surviving_it1->valid()) {
        ASSERT_NE(exp, truth.end());
        EXPECT_EQ(AsStringView(surviving_it1->key()), exp->first);
        EXPECT_EQ(AsStringView(surviving_it1->value()), exp->second);
        ++exp;
        ASSERT_TRUE(surviving_it1->Next().has_value());
    }
    EXPECT_EQ(exp, truth.end());

    ASSERT_TRUE(surviving_it2->SeekToLast().has_value());
    auto rexp = truth.rbegin();
    while (surviving_it2->valid()) {
        ASSERT_NE(rexp, truth.rend());
        EXPECT_EQ(AsStringView(surviving_it2->key()), rexp->first);
        EXPECT_EQ(AsStringView(surviving_it2->value()), rexp->second);
        ++rexp;
        ASSERT_TRUE(surviving_it2->Prev().has_value());
    }
    EXPECT_EQ(rexp, truth.rend());

    surviving_it1.reset();
    surviving_it2.reset();
    surviving_snap.reset();

    auto reopened = Database::Open(make_opts(false), dir);
    ASSERT_TRUE(reopened.has_value());
    ASSERT_TRUE(reopened->Close().has_value());
}

TEST(ModernArchitectureRegressionTest,
     ExhaustiveBitFlipsAndTruncationsOnPartitionedSstablesAreAlwaysDetected) {
    std::size_t total_mutations = 0;
    std::size_t detected_errors = 0;

    for (const BloomFilterLayout layout :
         {BloomFilterLayout::Ribbon, BloomFilterLayout::FullTable}) {
        auto seed_fs = std::make_shared<test_support::MemoryFileSystem>();
        const std::filesystem::path dir("corrupt-part");

        Options o;
        o.create_if_missing = true;
        o.file_system = seed_fs;
        o.write_buffer_size = 64 * 1024;
        o.block_size = 512;
        o.allow_mmap_reads = false;
        o.bloom_bits_per_key = 10;
        o.bloom_filter_layout = layout;
        o.partition_filters_and_index = true;
        o.metadata_block_size = 256;
        o.compression = Compression::Zstd;
        o.cache_index_and_filter_blocks = true;
        o.block_cache = CreateBlockCache(64 * 1024);

        {
            auto db = Database::Open(o, dir).value();
            for (int i = 0; i < 200; ++i) {
                char k[32];
                std::snprintf(k, sizeof(k), "cor:%05d", i);
                ASSERT_TRUE(
                    db.Put(AsBytes(k), AsBytes(std::string(64, static_cast<char>('a' + i % 26))))
                        .has_value());
            }
            ASSERT_TRUE(db.DeleteRange(AsBytes("cor:00050"), AsBytes("cor:00080")).has_value());
            ASSERT_TRUE(db.Flush().has_value());
            ASSERT_TRUE(db.Close().has_value());
        }

        const auto files = seed_fs->ListDirectory(dir).value();
        std::filesystem::path ldb_path;
        std::vector<std::byte> orig_bytes;
        for (const auto& name : files) {
            if (name.extension() == ".ldb") {
                ldb_path = dir / name;
                orig_bytes = seed_fs->Contents(ldb_path).value();
                break;
            }
        }
        ASSERT_FALSE(orig_bytes.empty());

        const auto run_mutated = [&](const std::vector<std::byte>& mutated) {
            ++total_mutations;
            auto mut_fs = std::make_shared<test_support::MemoryFileSystem>();
            ASSERT_TRUE(mut_fs->CreateDir(dir).has_value());
            for (const auto& name : files) {
                const std::filesystem::path p = dir / name;
                if (p == ldb_path) {
                    mut_fs->Write(p, mutated);
                } else {
                    const auto contents = seed_fs->Contents(p);
                    if (contents.has_value()) {
                        mut_fs->Write(p, *contents);
                    }
                }
            }
            Options mo = o;
            mo.create_if_missing = false;
            mo.file_system = mut_fs;
            mo.block_cache = CreateBlockCache(64 * 1024);

            bool saw_error = false;
            auto db = Database::Open(mo, dir);
            if (!db.has_value()) {
                saw_error = true;
            } else {
                std::vector<std::byte> val;
                for (int i = 0; i < 200; i += 20) {
                    char k[32];
                    std::snprintf(k, sizeof(k), "cor:%05d", i);
                    if (!db->Get(AsBytes(k), val).has_value()) {
                        saw_error = true;
                    }
                }
                auto it = db->NewIterator();
                if (!it.has_value()) {
                    saw_error = true;
                } else {
                    if (!it->SeekToFirst().has_value()) {
                        saw_error = true;
                    } else {
                        while (it->valid()) {
                            if (!it->Next().has_value()) {
                                saw_error = true;
                                break;
                            }
                        }
                    }
                }
                static_cast<void>(db->Close());
            }
            if (saw_error) {
                ++detected_errors;
            }
            static_cast<void>(RepairDatabase(mo, dir));
        };

        const std::size_t step = std::max<std::size_t>(1U, orig_bytes.size() / 48U);
        for (std::size_t pos = 0; pos < orig_bytes.size(); pos += step) {
            auto mut = orig_bytes;
            mut[pos] ^= std::byte{0x5A};
            run_mutated(mut);
        }
        for (std::size_t pos = orig_bytes.size() - std::min<std::size_t>(52U, orig_bytes.size());
             pos < orig_bytes.size(); pos += 4U) {
            auto mut = orig_bytes;
            mut[pos] ^= std::byte{0xFF};
            run_mutated(mut);
        }
        for (std::size_t k = 0; k < 12U; ++k) {
            const std::size_t sz = (orig_bytes.size() * k) / 12U;
            run_mutated(std::vector<std::byte>(orig_bytes.begin(),
                                               orig_bytes.begin() + static_cast<std::ptrdiff_t>(sz)));
        }
    }

    EXPECT_EQ(detected_errors, total_mutations);
}

TEST(ModernArchitectureRegressionTest,
     DeterministicEnospcAndPartialWritesPreserveDurableStateThroughRecoveryAndRepair) {
    constexpr std::uint64_t kQuotas[] = {0U, 17U, 128U, 1024U, 4096U, 16'384U, 65'536U};

    for (const bool partial : {false, true}) {
        for (const std::uint64_t quota : kQuotas) {
            SCOPED_TRACE(partial);
            SCOPED_TRACE(quota);

            auto raw_fs = std::make_shared<test_support::MemoryFileSystem>();
            auto qfs = std::make_shared<EnospcMemoryFileSystem>(raw_fs);
            const std::filesystem::path dir("enospc-db");

            auto make_opts = [&](std::shared_ptr<FileSystem> fs, bool create) {
                Options o;
                o.create_if_missing = create;
                o.file_system = std::move(fs);
                o.write_buffer_size = 64 * 1024;
                o.max_file_size = 128 * 1024;
                o.block_size = 1024;
                o.bloom_bits_per_key = 10;
                o.bloom_filter_layout = BloomFilterLayout::Ribbon;
                o.compression = Compression::Snappy;
                o.cache_index_and_filter_blocks = true;
                o.max_subcompactions = 4;
                o.level_compaction_dynamic_level_bytes = true;
                o.partition_filters_and_index = true;
                o.metadata_block_size = 512;
                return o;
            };

            std::map<std::string, std::string> base_truth;
            {
                auto db = Database::Open(make_opts(qfs, true), dir).value();
                for (int i = 0; i < 200; ++i) {
                    char k[32];
                    std::snprintf(k, sizeof(k), "k:%05d", i);
                    const std::string v =
                        "BASE_" + std::string(200, static_cast<char>('a' + (i % 26)));
                    ASSERT_TRUE(db.Put(AsBytes(k), AsBytes(v), WriteOptions{.sync = true}).has_value());
                    base_truth[k] = v;
                }
                ASSERT_TRUE(
                    db.DeleteRange(AsBytes("k:00050"), AsBytes("k:00100"), WriteOptions{.sync = true})
                        .has_value());
                for (int i = 50; i < 100; ++i) {
                    char k[32];
                    std::snprintf(k, sizeof(k), "k:%05d", i);
                    base_truth.erase(k);
                }
                ASSERT_TRUE(db.Flush().has_value());
                ASSERT_TRUE(db.Close().has_value());
            }

            std::map<std::string, std::string> extra_acked;
            {
                qfs->SetQuotaBytes(quota, partial);
                auto opened = Database::Open(make_opts(qfs, false), dir);
                if (opened.has_value()) {
                    Database db = std::move(*opened);
                    bool saw_err = false;
                    for (int i = 0; i < 200; ++i) {
                        char k[32];
                        std::snprintf(k, sizeof(k), "new:%05d", i);
                        const std::string v = "NEW_" + std::string(1024, 'N');
                        const Status st = db.Put(AsBytes(k), AsBytes(v), WriteOptions{.sync = true});
                        if (st.has_value()) {
                            extra_acked[k] = v;
                        } else {
                            saw_err = true;
                            EXPECT_FALSE(db.Put(AsBytes("after:fail"), AsBytes("x"),
                                                WriteOptions{.sync = true})
                                             .has_value());
                            break;
                        }
                        if (i % 40 == 39 && !db.Flush().has_value()) {
                            saw_err = true;
                            break;
                        }
                    }
                    if (!saw_err) {
                        static_cast<void>(db.CompactRange(std::nullopt, std::nullopt));
                    }
                    std::vector<std::byte> got;
                    static_cast<void>(db.Get(AsBytes("k:00001"), got));
                    static_cast<void>(db.Close());
                }
                EXPECT_GT(qfs->enospc_hits(), 0U);
            }

            auto verify_durable = [&] {
                qfs->DisableQuota();
                auto db = Database::Open(make_opts(qfs, false), dir);
                ASSERT_TRUE(db.has_value()) << db.error().ToString();
                for (const auto& [k, v] : base_truth) {
                    std::vector<std::byte> got;
                    const auto res = db->Get(AsBytes(k), got);
                    ASSERT_TRUE(res.has_value() && *res);
                    EXPECT_EQ(AsStringView(got), v);
                }
                for (const auto& [k, v] : extra_acked) {
                    std::vector<std::byte> got;
                    const auto res = db->Get(AsBytes(k), got);
                    ASSERT_TRUE(res.has_value() && *res);
                    EXPECT_EQ(AsStringView(got), v);
                }
                for (int i = 50; i < 100; ++i) {
                    char k[32];
                    std::snprintf(k, sizeof(k), "k:%05d", i);
                    std::vector<std::byte> got;
                    const auto res = db->Get(AsBytes(k), got);
                    ASSERT_TRUE(res.has_value());
                    EXPECT_FALSE(*res);
                }
                ASSERT_TRUE(db->Close().has_value());
            };

            verify_durable();

            // Also inject ENOSPC mid-RepairDatabase, then free space and re-run RepairDatabase.
            qfs->SetQuotaBytes(quota, partial);
            static_cast<void>(RepairDatabase(make_opts(qfs, false), dir));
            qfs->DisableQuota();
            ASSERT_TRUE(RepairDatabase(make_opts(qfs, false), dir).has_value());
            verify_durable();
        }
    }
}

}  // namespace
}  // namespace modern_leveldb
