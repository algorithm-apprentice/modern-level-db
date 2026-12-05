#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <iomanip>
#include <iostream>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/block_cache.h"
#include "modern_leveldb/db.h"
#include "modern_leveldb/write_batch.h"
#include "support/temporary_directory.h"

namespace {

constexpr std::size_t MaxEntries = 10'000'000;
constexpr std::size_t MaxThreads = 256;
constexpr std::size_t MaxBatch = 65'536;
constexpr std::size_t MaxTrials = 100;
constexpr std::size_t PrefixLength = 11;  // 1-byte tag ('p'/'q') + 10 decimal digits

struct Record {
    std::string key;
    std::string value;
};

void Require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

void Check(const modern_leveldb::Status& status) {
    if (!status.has_value()) {
        throw std::runtime_error(status.error().ToString());
    }
}

template <typename T>
T Take(modern_leveldb::Result<T> result) {
    if (!result.has_value()) {
        throw std::runtime_error(result.error().ToString());
    }
    return std::move(*result);
}

std::size_t ParseBounded(std::string_view text, std::size_t max_value, std::string_view name) {
    std::size_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    Require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && value > 0 &&
                value <= max_value,
            "invalid numeric benchmark argument for " + std::string(name));
    return value;
}

std::string MakePrefix(char tag, std::size_t group) {
    std::string out(PrefixLength, '0');
    out[0] = tag;
    for (std::size_t digit = PrefixLength - 1; digit >= 1; --digit) {
        out[digit] = static_cast<char>('0' + (group % 10));
        group /= 10;
    }
    return out;
}

std::string MakeKey(std::size_t group, std::size_t member) {
    std::string key = MakePrefix('p', group);
    key.push_back(':');
    std::string suffix(6, '0');
    for (std::size_t i = 6; i-- > 0;) {
        suffix[i] = static_cast<char>('0' + (member % 10));
        member /= 10;
    }
    key += suffix;
    return key;
}

modern_leveldb::Options MulticoreOptions(std::size_t cache_bytes) {
    modern_leveldb::Options options;
    options.create_if_missing = true;
#if defined(_WIN32)
    options.allow_weak_namespace_durability = true;
    options.allow_mmap_reads = false;
#endif
    options.write_buffer_size = 64 * 1024;
    options.block_size = 4096;
    options.compression = modern_leveldb::Compression::Snappy;
    options.bloom_bits_per_key = 10;
    options.block_cache = Take(modern_leveldb::CreateBlockCacheWithOptions(
        {.capacity = cache_bytes, .policy = modern_leveldb::BlockCachePolicy::Clock}));
    options.cache_index_and_filter_blocks = true;
    options.prefix_extractor = modern_leveldb::NewFixedPrefixExtractor(PrefixLength);
    options.max_subcompactions = 4;
    options.level_compaction_dynamic_level_bytes = true;
    return options;
}

// Cancellable start/finish coordinator that records start strictly before
// releasing workers and end strictly before joining threads, avoiding start
// races, join-overhead bias, and unwind deadlocks if thread creation throws.
class RunCoordinator final {
public:
    explicit RunCoordinator(std::size_t thread_count) : target_(thread_count) {}

    bool WaitForStart() {
        std::unique_lock lock(mutex_);
        ++ready_;
        if (ready_ == target_) {
            cv_.notify_all();
        }
        cv_.wait(lock, [&] { return started_ || cancelled_; });
        return !cancelled_;
    }

    void SignalDone() {
        const std::lock_guard lock(mutex_);
        ++done_;
        if (done_ == target_) {
            cv_.notify_all();
        }
    }

    void WaitUntilAllReady() {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return ready_ == target_; });
    }

    void Start() {
        {
            const std::lock_guard lock(mutex_);
            started_ = true;
        }
        cv_.notify_all();
    }

    void WaitUntilAllDone() {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return done_ == target_; });
    }

    void Cancel() {
        {
            const std::lock_guard lock(mutex_);
            cancelled_ = true;
        }
        cv_.notify_all();
    }

private:
    std::size_t target_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::size_t ready_ = 0;
    std::size_t done_ = 0;
    bool started_ = false;
    bool cancelled_ = false;
};

template <typename WorkerFn>
double MeasureParallelOpsPerSec(std::size_t thread_count, std::size_t total_ops,
                                WorkerFn&& worker) {
    RunCoordinator coordinator(thread_count);
    std::vector<std::exception_ptr> errors(thread_count);
    std::vector<std::jthread> workers;
    workers.reserve(thread_count);
    try {
        for (std::size_t t = 0; t < thread_count; ++t) {
            workers.emplace_back([&, t] {
                if (!coordinator.WaitForStart()) {
                    return;
                }
                try {
                    worker(t);
                } catch (...) {
                    errors[t] = std::current_exception();
                }
                coordinator.SignalDone();
            });
        }
    } catch (...) {
        coordinator.Cancel();
        workers.clear();
        throw;
    }

    coordinator.WaitUntilAllReady();
    const auto start = std::chrono::steady_clock::now();
    coordinator.Start();
    coordinator.WaitUntilAllDone();
    const auto end = std::chrono::steady_clock::now();
    workers.clear();

    for (const std::exception_ptr& err : errors) {
        if (err != nullptr) {
            std::rethrow_exception(err);
        }
    }
    const double seconds = std::max(std::chrono::duration<double>(end - start).count(), 1e-9);
    return static_cast<double>(total_ops) / seconds;
}

struct TrialMetrics {
    double get_1t_ops_per_sec = 0.0;
    double get_nt_ops_per_sec = 0.0;
    double get_scaling = 0.0;
    double multiget_nt_ops_per_sec = 0.0;
    double prefix_scan_hit_ops_per_sec = 0.0;
    double prefix_scan_miss_ops_per_sec = 0.0;
    double put_1t_ops_per_sec = 0.0;
    double put_nt_ops_per_sec = 0.0;
    double put_scaling = 0.0;
    double batch_put_1t_ops_per_sec = 0.0;
    double batch_put_nt_ops_per_sec = 0.0;
    double batch_put_scaling = 0.0;
    double mixed_rw_subcompaction_ops_per_sec = 0.0;
};

TrialMetrics RunTrial(std::size_t entries, std::size_t threads, std::size_t batch_size,
                      std::uint64_t seed) {
    modern_leveldb::test_support::TemporaryDirectory temp;
    constexpr std::size_t KeysPerPrefix = 8;
    const std::size_t prefix_count = std::max<std::size_t>(1, entries / KeysPerPrefix);
    std::vector<Record> records;
    records.reserve(entries);
    for (std::size_t i = 0; i < entries; ++i) {
        const std::size_t group = i / KeysPerPrefix;
        const std::size_t member = i % KeysPerPrefix;
        std::string val(96, static_cast<char>('a' + (i % 26)));
        val += std::to_string(i);
        records.push_back({.key = MakeKey(group, member), .value = std::move(val)});
    }

    std::vector<std::size_t> order(entries);
    for (std::size_t i = 0; i < entries; ++i) {
        order[i] = i;
    }
    std::mt19937_64 rng(seed);
    std::ranges::shuffle(order, rng);

    modern_leveldb::Options opts = MulticoreOptions(std::size_t{32} << 20U);
    modern_leveldb::Database db = Take(modern_leveldb::Database::Open(opts, temp.path()));
    for (std::size_t offset = 0; offset < entries; offset += 32) {
        modern_leveldb::WriteBatch batch;
        const std::size_t end = std::min(entries, offset + 32);
        for (std::size_t i = offset; i < end; ++i) {
            const Record& r = records[order[i]];
            Check(batch.Put(modern_leveldb::AsBytes(r.key), modern_leveldb::AsBytes(r.value)));
        }
        Check(db.Write(batch));
    }
    Check(db.CompactRange(std::nullopt, std::nullopt));

    // Warm caches with one sequential pass.
    {
        std::vector<std::byte> scratch;
        for (const Record& r : records) {
            const bool found = Take(db.Get(modern_leveldb::AsBytes(r.key), scratch));
            Require(found && modern_leveldb::AsStringView(scratch) == r.value,
                    "warmup read mismatch");
        }
    }

    TrialMetrics metrics;

    // 1. Single-threaded vs N-threaded random point Get().
    const auto get_worker = [&](std::size_t tid, std::size_t active_threads) {
        std::vector<std::byte> value;
        const std::size_t stride = std::max<std::size_t>(1, entries / active_threads);
        const std::size_t start_idx = (tid * stride) % entries;
        for (std::size_t i = 0; i < entries; ++i) {
            const Record& r = records[order[(start_idx + i) % entries]];
            const bool found = Take(db.Get(modern_leveldb::AsBytes(r.key), value));
            Require(found && modern_leveldb::AsStringView(value) == r.value,
                    "concurrent Get value mismatch");
        }
    };
    metrics.get_1t_ops_per_sec =
        MeasureParallelOpsPerSec(1, entries, [&](std::size_t tid) { get_worker(tid, 1); });
    metrics.get_nt_ops_per_sec = MeasureParallelOpsPerSec(
        threads, entries * threads, [&](std::size_t tid) { get_worker(tid, threads); });
    metrics.get_scaling = metrics.get_nt_ops_per_sec / metrics.get_1t_ops_per_sec;

    // 2. Concurrent batched MultiGet across N threads.
    const std::size_t batches_per_thread = std::max<std::size_t>(1, entries / (batch_size * 2));
    metrics.multiget_nt_ops_per_sec = MeasureParallelOpsPerSec(
        threads, threads * batches_per_thread * batch_size, [&](std::size_t tid) {
            std::vector<modern_leveldb::ByteView> keys;
            keys.reserve(batch_size);
            modern_leveldb::MultiGetOptions mopts;
            mopts.max_concurrency = 2;
            for (std::size_t b = 0; b < batches_per_thread; ++b) {
                keys.clear();
                const std::size_t base = ((tid * batches_per_thread + b) * batch_size) % entries;
                for (std::size_t k = 0; k < batch_size; ++k) {
                    keys.push_back(modern_leveldb::AsBytes(records[order[(base + k) % entries]].key));
                }
                auto res = Take(db.MultiGet(keys, mopts));
                Require(res.size() == batch_size, "MultiGet size mismatch");
                for (std::size_t k = 0; k < batch_size; ++k) {
                    const auto val = Take(std::move(res[k]));
                    Require(val.has_value() &&
                                modern_leveldb::AsStringView(*val) ==
                                    records[order[(base + k) % entries]].value,
                            "concurrent MultiGet value mismatch");
                }
            }
        });

    // 3. Concurrent prefix-pruned scans (present 'p' prefixes vs disjoint missing 'q' prefixes).
    const std::size_t scans_per_thread = std::max<std::size_t>(1, prefix_count);
    metrics.prefix_scan_hit_ops_per_sec =
        MeasureParallelOpsPerSec(threads, threads * scans_per_thread, [&](std::size_t tid) {
            modern_leveldb::ReadOptions ropts;
            ropts.prefix_same_as_start = true;
            auto it = Take(db.NewIterator(ropts));
            for (std::size_t s = 0; s < scans_per_thread; ++s) {
                const std::string target = MakePrefix('p', (tid * 31 + s) % prefix_count);
                Check(it.Seek(modern_leveldb::AsBytes(target)));
                std::size_t count = 0;
                while (it.valid()) {
                    Require(modern_leveldb::AsStringView(it.key()).starts_with(target),
                            "prefix scan escaped prefix");
                    ++count;
                    Check(it.Next());
                }
                Require(count > 0, "expected hit prefix to yield entries");
            }
        });

    metrics.prefix_scan_miss_ops_per_sec =
        MeasureParallelOpsPerSec(threads, threads * scans_per_thread, [&](std::size_t tid) {
            modern_leveldb::ReadOptions ropts;
            ropts.prefix_same_as_start = true;
            auto it = Take(db.NewIterator(ropts));
            for (std::size_t s = 0; s < scans_per_thread; ++s) {
                const std::string missing = MakePrefix('q', tid * 997 + s);
                Check(it.Seek(modern_leveldb::AsBytes(missing)));
                Require(!it.valid(), "missing prefix unexpectedly matched");
            }
        });

    // 4. Single-threaded vs N-threaded pipelined concurrent Put() (large memtable, no flush stall).
    {
        const std::size_t write_ops = std::max<std::size_t>(256, entries);
        auto run_put_bench = [&](std::size_t active_threads) {
            modern_leveldb::test_support::TemporaryDirectory wtemp;
            modern_leveldb::Options wopts = MulticoreOptions(std::size_t{8} << 20U);
            wopts.write_buffer_size = std::size_t{64} << 20U;
            wopts.max_write_buffer_number = 4;
            wopts.sync_wal_creation = false;
            modern_leveldb::Database wdb =
                Take(modern_leveldb::Database::Open(wopts, wtemp.path()));
            const std::size_t per_thread = std::max<std::size_t>(64, write_ops / active_threads);
            const double rate = MeasureParallelOpsPerSec(
                active_threads, active_threads * per_thread, [&](std::size_t tid) {
                    const std::string val(100, static_cast<char>('a' + (tid % 26)));
                    for (std::size_t i = 0; i < per_thread; ++i) {
                        const std::string key =
                            "w" + std::to_string(tid) + ":" + std::to_string(i + 1'000'000U);
                        Check(wdb.Put(modern_leveldb::AsBytes(key), modern_leveldb::AsBytes(val)));
                    }
                });
            Check(wdb.Close());
            return rate;
        };
        metrics.put_1t_ops_per_sec = run_put_bench(1);
        metrics.put_nt_ops_per_sec = run_put_bench(threads);
        metrics.put_scaling = metrics.put_nt_ops_per_sec / metrics.put_1t_ops_per_sec;

        // Batched WriteBatch commits (batch_size random keys per Write) exercise
        // parallel intra-group follower MemTable insertion across all cores.
        auto run_batch_put_bench = [&](std::size_t active_threads) {
            modern_leveldb::test_support::TemporaryDirectory btemp;
            modern_leveldb::Options bopts = MulticoreOptions(std::size_t{8} << 20U);
            bopts.write_buffer_size = std::size_t{64} << 20U;
            bopts.max_write_buffer_number = 4;
            bopts.sync_wal_creation = false;
            modern_leveldb::Database bdb =
                Take(modern_leveldb::Database::Open(bopts, btemp.path()));
            const std::size_t keys_per_batch = std::max<std::size_t>(16, batch_size);
            const std::size_t total_keys = std::max<std::size_t>(write_ops * 8U, 16'384U);
            const std::size_t write_batches_per_thread =
                std::max<std::size_t>(8, total_keys / (active_threads * keys_per_batch));
            const std::size_t actual_keys =
                active_threads * write_batches_per_thread * keys_per_batch;
            std::vector<std::vector<modern_leveldb::WriteBatch>> per_thread_batches(active_threads);
            const std::string val(100, 'v');
            for (std::size_t tid = 0; tid < active_threads; ++tid) {
                per_thread_batches[tid].resize(write_batches_per_thread);
                std::mt19937_64 batch_rng(0x517cc1b727220a95ULL ^ (tid * 0x9e3779b97f4a7c15ULL));
                for (std::size_t b = 0; b < write_batches_per_thread; ++b) {
                    for (std::size_t k = 0; k < keys_per_batch; ++k) {
                        const std::uint64_t r = batch_rng();
                        char key_buf[24];
                        std::snprintf(key_buf, sizeof(key_buf), "r%016llx",
                                      static_cast<unsigned long long>(r));
                        Check(per_thread_batches[tid][b].Put(
                            modern_leveldb::AsBytes(std::string_view(key_buf, 17)),
                            modern_leveldb::AsBytes(val)));
                    }
                }
            }
            const double rate = MeasureParallelOpsPerSec(
                active_threads, actual_keys, [&](std::size_t tid) {
                    for (auto& wb : per_thread_batches[tid]) {
                        Check(bdb.WriteExclusive(wb));
                    }
                });
            Check(bdb.Close());
            return rate;
        };
        metrics.batch_put_1t_ops_per_sec = run_batch_put_bench(1);
        metrics.batch_put_nt_ops_per_sec = run_batch_put_bench(threads);
        metrics.batch_put_scaling =
            metrics.batch_put_nt_ops_per_sec / metrics.batch_put_1t_ops_per_sec;
    }

    // 5. Mixed concurrent readers + writers + parallel subcompactions.
    const std::size_t ops_per_thread = std::max<std::size_t>(64, entries / 4);
    const std::size_t writer_threads = std::max<std::size_t>(1, threads / 2);
    metrics.mixed_rw_subcompaction_ops_per_sec =
        MeasureParallelOpsPerSec(threads, threads * ops_per_thread, [&](std::size_t tid) {
            if (tid < writer_threads) {
                for (std::size_t op = 0; op < ops_per_thread; ++op) {
                    const std::string key =
                        "m" + std::to_string(tid) + ":" + std::to_string(op + 100000);
                    const std::string val(128, static_cast<char>('A' + (op % 26)));
                    Check(db.Put(modern_leveldb::AsBytes(key), modern_leveldb::AsBytes(val)));
                    if (op + 1 == ops_per_thread / 2 && tid == 0) {
                        Check(db.CompactRange(std::nullopt, std::nullopt));
                    }
                }
            } else {
                std::vector<std::byte> value;
                for (std::size_t op = 0; op < ops_per_thread; ++op) {
                    const Record& r = records[order[(tid * 131 + op) % entries]];
                    const bool found = Take(db.Get(modern_leveldb::AsBytes(r.key), value));
                    Require(found && modern_leveldb::AsStringView(value) == r.value,
                            "mixed workload reader value mismatch");
                }
            }
        });

    Check(db.Close());
    return metrics;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::size_t entries = 8192;
        std::size_t threads = 4;
        std::size_t batch_size = 32;
        std::size_t trials = 1;
        for (int arg = 1; arg < argc; arg += 2) {
            Require(arg + 1 < argc, "benchmark options require a value");
            const std::string_view option = argv[arg];
            if (option == "--entries") {
                entries = ParseBounded(argv[arg + 1], MaxEntries, option);
            } else if (option == "--threads") {
                threads = ParseBounded(argv[arg + 1], MaxThreads, option);
            } else if (option == "--batch") {
                batch_size = ParseBounded(argv[arg + 1], MaxBatch, option);
            } else if (option == "--trials") {
                trials = ParseBounded(argv[arg + 1], MaxTrials, option);
            } else {
                throw std::runtime_error("unknown benchmark option: " + std::string(option));
            }
        }

        std::vector<TrialMetrics> results;
        results.reserve(trials);
        for (std::size_t t = 0; t < trials; ++t) {
            results.push_back(RunTrial(entries, threads, batch_size, 301ULL + t));
        }

        std::cout.imbue(std::locale::classic());
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "{\"schema_version\":1,\"entries\":" << entries << ",\"threads\":" << threads
                  << ",\"batch\":" << batch_size << ",\"trials\":[";
        for (std::size_t i = 0; i < results.size(); ++i) {
            if (i != 0) {
                std::cout << ',';
            }
            const TrialMetrics& m = results[i];
            std::cout << "{\"get_1t_ops_per_sec\":" << m.get_1t_ops_per_sec
                      << ",\"get_nt_ops_per_sec\":" << m.get_nt_ops_per_sec
                      << ",\"get_scaling\":" << m.get_scaling
                      << ",\"multiget_nt_ops_per_sec\":" << m.multiget_nt_ops_per_sec
                      << ",\"prefix_scan_hit_ops_per_sec\":" << m.prefix_scan_hit_ops_per_sec
                      << ",\"prefix_scan_miss_ops_per_sec\":" << m.prefix_scan_miss_ops_per_sec
                      << ",\"put_1t_ops_per_sec\":" << m.put_1t_ops_per_sec
                      << ",\"put_nt_ops_per_sec\":" << m.put_nt_ops_per_sec
                      << ",\"put_scaling\":" << m.put_scaling
                      << ",\"batch_put_1t_ops_per_sec\":" << m.batch_put_1t_ops_per_sec
                      << ",\"batch_put_nt_ops_per_sec\":" << m.batch_put_nt_ops_per_sec
                      << ",\"batch_put_scaling\":" << m.batch_put_scaling
                      << ",\"mixed_rw_subcompaction_ops_per_sec\":"
                      << m.mixed_rw_subcompaction_ops_per_sec << '}';
        }
        std::cout << "]}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
