#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/database.h"
#include "engine/maintenance.h"
#include "format/write_batch.h"
#include "fuzz_support.h"
#include "metadata/filenames.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "support/manual_clock.h"
#include "support/manual_executor.h"
#include "support/memory_file_system.h"
#include "table/block_cache.h"
#include "table/bloom_filter.h"

namespace modern_leveldb {
namespace {

using fuzz_support::Require;
using Model = std::map<std::string, std::string>;

void FuzzDatabase(ByteView input) {
    // A bounded command stream compares latest/snapshot/bounded/prefix reads,
    // MultiGet, GetApproximateSizes, Reopen, and RepairDatabaseEngine against
    // reference maps. This is an in-memory model, not evidence of native
    // filesystem power-loss durability or concurrent writers.
    if (input.size() < 2 || input.size() > 4096) {
        return;
    }
    const unsigned config0 = std::to_integer<unsigned>(input[0]);
    const unsigned config1 = std::to_integer<unsigned>(input[1]);
    input = input.subspan(2);

    test_support::MemoryFileSystem fs;
    test_support::ManualExecutor executor;
    test_support::ManualClock clock;
    BlockCache block_cache(
        64 * 1024, (config1 & 1U) != 0 ? BlockCachePolicy::Clock : BlockCachePolicy::Lru);
    const std::shared_ptr<const PrefixExtractor> prefix_extractor =
        (config1 & 2U) != 0 ? NewFixedPrefixExtractor(1) : nullptr;

    DatabaseEngineOptions options;
    options.file_system = &fs;
    options.executor = &executor;
    options.clock = &clock;
    options.block_cache = &block_cache;
    options.create_if_missing = true;
    options.memtable_size_threshold = 64 * 1024;
    options.cache_index_and_filter_blocks = (config1 & 4U) != 0;
    options.compaction_policy.dynamic_level_bytes = (config1 & 8U) != 0;
    options.max_subcompactions = (config1 & 16U) != 0 ? 2U : 1U;
    options.table_options.compression = static_cast<BlockCompression>(config0 % 3);
    if ((config0 & 4U) != 0 || prefix_extractor != nullptr) {
        options.table_options.filter_policy = BloomFilterPolicy(10);
        options.table_options.filter_layout =
            (config1 & 32U) != 0 ? FilterLayout::Ribbon : FilterLayout::FullTable;
    }
    options.table_options.prefix_extractor = prefix_extractor.get();

    auto opened = DatabaseEngine::Open(options, "db");
    Require(opened.has_value());
    std::unique_ptr<DatabaseEngine> database = std::move(*opened);
    DatabaseEngine::SnapshotRegistration* snapshot = nullptr;
    Model model;
    Model frozen;
    std::vector<std::byte> read_value;

    const auto verify_scan = [&](bool at_snapshot) {
        DatabaseEngineReadOptions read;
        if (at_snapshot && snapshot != nullptr) {
            read.snapshot = snapshot->sequence();
        }
        read.readahead_size = (config1 & 64U) != 0 ? 8192U : 0U;
        const Model& expected = read.snapshot.has_value() ? frozen : model;
        auto iterator = database->NewIterator(read);
        Require(iterator->SeekToFirst().has_value());
        auto entry = expected.begin();
        while (iterator->valid()) {
            Require(entry != expected.end());
            Require(AsStringView(iterator->key()) == entry->first);
            Require(AsStringView(iterator->value()) == entry->second);
            ++entry;
            Require(iterator->Next().has_value());
        }
        Require(entry == expected.end());

        // Also verify reverse scan matches exact reversed model.
        Require(iterator->SeekToLast().has_value());
        auto rev = expected.rbegin();
        while (iterator->valid()) {
            Require(rev != expected.rend());
            Require(AsStringView(iterator->key()) == rev->first);
            Require(AsStringView(iterator->value()) == rev->second);
            ++rev;
            Require(iterator->Prev().has_value());
        }
        Require(rev == expected.rend());
    };

    const auto verify_bounded_or_prefix_scan = [&](bool at_snapshot, bool prefix_mode,
                                                   unsigned low_bucket, unsigned high_bucket) {
        DatabaseEngineReadOptions read;
        if (at_snapshot && snapshot != nullptr) {
            read.snapshot = snapshot->sequence();
        }
        const Model& expected = read.snapshot.has_value() ? frozen : model;
        const std::string lower_key(1, static_cast<char>(low_bucket));
        const std::string upper_key(1, static_cast<char>(high_bucket));
        if (prefix_mode && prefix_extractor != nullptr) {
            read.prefix_same_as_start = true;
            auto iterator = database->NewIterator(read);
            const std::string seek_key(1, static_cast<char>(low_bucket));
            Require(iterator->Seek(AsBytes(seek_key)).has_value());
            auto entry = expected.lower_bound(seek_key);
            while (iterator->valid()) {
                Require(entry != expected.end());
                Require(!entry->first.empty() && entry->first[0] == seek_key[0]);
                Require(AsStringView(iterator->key()) == entry->first);
                Require(AsStringView(iterator->value()) == entry->second);
                ++entry;
                Require(iterator->Next().has_value());
            }
            if (entry != expected.end()) {
                Require(entry->first.empty() || entry->first[0] != seek_key[0]);
            }
            return;
        }
        auto iterator = database->NewIterator(read, AsBytes(lower_key), AsBytes(upper_key));
        Require(iterator->SeekToFirst().has_value());
        if (lower_key >= upper_key) {
            Require(!iterator->valid());
            return;
        }
        auto entry = expected.lower_bound(lower_key);
        while (iterator->valid()) {
            Require(entry != expected.end() && entry->first < upper_key);
            Require(AsStringView(iterator->key()) == entry->first);
            Require(AsStringView(iterator->value()) == entry->second);
            ++entry;
            Require(iterator->Next().has_value());
        }
        Require(entry == expected.end() || entry->first >= upper_key);
    };

    // Each three-byte command selects operation, key, and value pattern; large
    // values force maintenance without allowing unbounded work per fuzz input.
    for (unsigned step = 0; step < 32 && input.size() >= 3; ++step) {
        const unsigned command = std::to_integer<unsigned>(input[0]);
        const unsigned key_byte = std::to_integer<unsigned>(input[1]);
        const unsigned prefix_id = key_byte % 4;
        const unsigned suffix_id = (key_byte >> 2U) % 4;
        const std::string key{static_cast<char>(prefix_id), static_cast<char>(suffix_id)};
        const std::string value(((command >> 4U) % 8) * 4096,
                                static_cast<char>(std::to_integer<unsigned>(input[2])));
        input = input.subspan(3);
        switch (command % 14) {
            case 0:
            case 1: {
                EncodedWriteBatch batch;
                batch.Put(AsBytes(key), AsBytes(value));
                Require(database->Write(batch, (command & 8U) != 0).has_value());
                model[key] = value;
                break;
            }
            case 2: {
                EncodedWriteBatch batch;
                batch.Delete(AsBytes(key));
                Require(database->Write(batch, false).has_value());
                model.erase(key);
                break;
            }
            case 3: {
                const std::string other{static_cast<char>((prefix_id + 1) % 4),
                                        static_cast<char>((suffix_id + 1) % 4)};
                EncodedWriteBatch batch;
                batch.Delete(AsBytes(other));
                batch.Put(AsBytes(key), AsBytes(value));
                Require(database->Write(batch, true).has_value());
                model.erase(other);
                model[key] = value;
                break;
            }
            case 4: {
                DatabaseEngineReadOptions read;
                if ((command & 8U) != 0 && snapshot != nullptr) {
                    read.snapshot = snapshot->sequence();
                }
                const std::vector<std::byte> previous = read_value;
                const Result<bool> actual = database->Get(AsBytes(key), read_value, read);
                Require(actual.has_value());
                const Model& expected = read.snapshot.has_value() ? frozen : model;
                const auto entry = expected.find(key);
                Require(*actual == (entry != expected.end()));
                if (entry != expected.end()) {
                    Require(AsStringView(read_value) == entry->second);
                } else {
                    Require(read_value == previous);
                }
                break;
            }
            case 5:
                if (snapshot != nullptr) {
                    database->ReleaseSnapshot(snapshot);
                }
                snapshot = database->GetSnapshot();
                frozen = model;
                break;
            case 6:
                verify_scan((command & 8U) != 0);
                break;
            case 7: {
                if (snapshot != nullptr) {
                    database->ReleaseSnapshot(snapshot);
                    snapshot = nullptr;
                }
                executor.RunAll();
                Require(database->Close().has_value());
                database.reset();
                opened = DatabaseEngine::Open(options, "db");
                Require(opened.has_value());
                database = std::move(*opened);
                verify_scan(false);
                break;
            }
            case 8:
                verify_bounded_or_prefix_scan((command & 8U) != 0, (command & 16U) != 0, prefix_id,
                                              suffix_id);
                break;
            case 9: {
                const std::string low{static_cast<char>(std::min(prefix_id, suffix_id))};
                const std::string high{static_cast<char>(std::max(prefix_id, suffix_id) + 1)};
                const std::array<ApproximateSizeRange, 3> ranges{{
                    {.start = AsBytes(high), .limit = AsBytes(low)},
                    {.start = AsBytes(low), .limit = AsBytes(high)},
                    {.start = AsBytes(low), .limit = AsBytes("\x7f")},
                }};
                const auto sizes = database->GetApproximateSizes(ranges);
                Require(sizes.has_value() && sizes->size() == 3U);
                Require((*sizes)[0] == 0U);
                Require((*sizes)[2] >= (*sizes)[1]);
                break;
            }
            case 10: {
                DatabaseEngineReadOptions read;
                if ((command & 8U) != 0 && snapshot != nullptr) {
                    read.snapshot = snapshot->sequence();
                }
                const Model& expected = read.snapshot.has_value() ? frozen : model;
                const std::string other{static_cast<char>((prefix_id + 1) % 4),
                                        static_cast<char>((suffix_id + 1) % 4)};
                const std::array<ByteView, 3> probe{AsBytes(key), AsBytes(other), AsBytes(key)};
                const auto results = database->MultiGet(probe, read, /*max_concurrency=*/1);
                Require(results.size() == 3U);
                for (std::size_t idx = 0; idx < 3U; ++idx) {
                    Require(results[idx].has_value());
                    const auto found = expected.find(std::string(AsStringView(probe[idx])));
                    Require(results[idx]->has_value() == (found != expected.end()));
                    if (found != expected.end()) {
                        Require(AsStringView(**results[idx]) == found->second);
                    }
                }
                break;
            }
            case 11: {
                if (snapshot != nullptr) {
                    database->ReleaseSnapshot(snapshot);
                    snapshot = nullptr;
                }
                executor.RunAll();
                Require(database->Close().has_value());
                database.reset();
                if (const auto has_cur = fs.FileExists(CurrentFileName("db"));
                    has_cur.has_value() && *has_cur) {
                    Require(fs.RemoveFile(CurrentFileName("db")).has_value());
                }
                Require(RepairDatabaseEngine(options, "db").has_value());
                opened = DatabaseEngine::Open(options, "db");
                Require(opened.has_value());
                database = std::move(*opened);
                verify_scan(false);
                break;
            }
            case 12: {
                // Half-open DeleteRange [lo, hi) (including inverted no-op ranges).
                const std::string other{static_cast<char>((prefix_id + 1 + (command % 3)) % 4),
                                        static_cast<char>((suffix_id + 2) % 4)};
                EncodedWriteBatch batch;
                batch.DeleteRange(AsBytes(key), AsBytes(other));
                Require(database->Write(batch, (command & 8U) != 0).has_value());
                if (key < other) {
                    model.erase(model.lower_bound(key), model.lower_bound(other));
                }
                break;
            }
            case 13: {
                // Mixed atomic WriteBatch combining DeleteRange + Put resurrection + Delete.
                const std::string end_key{static_cast<char>((prefix_id + 2) % 4),
                                          static_cast<char>(suffix_id)};
                EncodedWriteBatch batch;
                batch.DeleteRange(AsBytes(key), AsBytes(end_key));
                batch.Put(AsBytes(key), AsBytes(value));
                Require(database->Write(batch, true).has_value());
                if (key < end_key) {
                    model.erase(model.lower_bound(key), model.lower_bound(end_key));
                }
                model[key] = value;
                break;
            }
        }
        executor.RunAll();
        Require(database->WaitForBackgroundWork().has_value());
    }
    verify_scan(false);
    if (snapshot != nullptr) {
        verify_scan(true);
        database->ReleaseSnapshot(snapshot);
    }
    executor.RunAll();
}

}  // namespace
}  // namespace modern_leveldb

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    modern_leveldb::FuzzDatabase({reinterpret_cast<const std::byte*>(data), size});
    return 0;
}
