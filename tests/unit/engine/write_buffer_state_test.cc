#include "engine/write_buffer_state.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "modern_leveldb/base/comparator.h"
#include "support/memory_file_system.h"

namespace modern_leveldb {
namespace {

using test_support::MemoryFileSystem;

std::unique_ptr<WalWriter> NewLog(MemoryFileSystem& file_system,
                                  const std::filesystem::path& path) {
    return std::make_unique<WalWriter>(file_system.OpenWritable(path).value());
}

TEST(WriteBufferStateTest, InstallsAndPublishesTheActiveGeneration) {
    MemoryFileSystem file_system;
    WriteBufferState state;
    state.InstallRecovered(NewLog(file_system, "1.log"), 1,
                           std::make_shared<MemTable>(BytewiseComparator()));

    EXPECT_TRUE(state.has_log());
    EXPECT_EQ(state.log_number(), 1U);
    EXPECT_FALSE(state.has_immutable());
    EXPECT_FALSE(state.is_immutable_queue_full());
    EXPECT_EQ(state.max_immutables(), 1U);

    const std::size_t before = state.published_mutable_bytes();
    const std::vector<std::byte> value(66000);
    state.mutable_table().Add(1, ValueKind::Value, {}, value);
    EXPECT_EQ(state.published_mutable_bytes(), before);

    state.PublishMutableMemoryUsage();
    EXPECT_EQ(state.published_mutable_bytes(), state.mutable_table().memory_usage());
    EXPECT_GT(state.published_mutable_bytes(), before);
    EXPECT_TRUE(state.log().Close().has_value());
}

TEST(WriteBufferStateTest, RotatesAndRetainsAReadPinnedImmutableTable) {
    MemoryFileSystem file_system;
    WriteBufferState state;
    auto first = std::make_shared<MemTable>(BytewiseComparator());
    const std::weak_ptr<const MemTable> retained = first;
    state.InstallRecovered(NewLog(file_system, "1.log"), 1, std::move(first));

    {
        MemTable::ReadPin pin = state.mutable_table().PinRead();
        EXPECT_TRUE(state.log().Close().has_value());
        state.InstallRotation(NewLog(file_system, "2.log"), 2,
                              std::make_shared<MemTable>(BytewiseComparator()));

        EXPECT_EQ(state.log_number(), 2U);
        EXPECT_TRUE(state.has_immutable());
        EXPECT_TRUE(state.is_immutable_queue_full());
        ASSERT_NE(state.oldest_immutable_owner(), nullptr);
        EXPECT_EQ(&pin.value(), state.oldest_immutable_owner().get());
        EXPECT_EQ(state.oldest_immutable().next_log_number, 2U);

        state.PopOldestImmutable();
        EXPECT_FALSE(state.has_immutable());
        EXPECT_FALSE(state.is_immutable_queue_full());
        EXPECT_FALSE(retained.expired());
    }

    state.ReleaseReadPinnedMemtables();
    EXPECT_TRUE(retained.expired());
    EXPECT_TRUE(state.log().Close().has_value());
}

TEST(WriteBufferStateTest, ReleasesOnlyUnpinnedRetiredGenerations) {
    MemoryFileSystem file_system;
    WriteBufferState state;
    auto first = std::make_shared<MemTable>(BytewiseComparator());
    const std::weak_ptr<const MemTable> first_probe = first;
    state.InstallRecovered(NewLog(file_system, "1.log"), 1, std::move(first));

    EXPECT_TRUE(state.log().Close().has_value());
    state.InstallRotation(NewLog(file_system, "2.log"), 2,
                          std::make_shared<MemTable>(BytewiseComparator()));
    state.PopOldestImmutable();
    EXPECT_TRUE(first_probe.expired());

    std::optional<MemTable::ReadPin> second_pin(state.mutable_table().PinRead());
    const std::weak_ptr<const MemTable> second_probe = state.mutable_owner();
    EXPECT_TRUE(state.log().Close().has_value());
    state.InstallRotation(NewLog(file_system, "3.log"), 3,
                          std::make_shared<MemTable>(BytewiseComparator()));
    state.PopOldestImmutable();
    EXPECT_FALSE(second_probe.expired());

    std::optional<MemTable::ReadPin> third_pin(state.mutable_table().PinRead());
    const std::weak_ptr<const MemTable> third_probe = state.mutable_owner();
    EXPECT_TRUE(state.log().Close().has_value());
    state.InstallRotation(NewLog(file_system, "4.log"), 4,
                          std::make_shared<MemTable>(BytewiseComparator()));
    state.PopOldestImmutable();
    const std::weak_ptr<const MemTable> current_probe = state.mutable_owner();
    const MemTable* const current = state.mutable_owner().get();
    EXPECT_FALSE(third_probe.expired());
    EXPECT_FALSE(current_probe.expired());
    EXPECT_FALSE(state.has_immutable());

    state.ReleaseReadPinnedMemtables();
    EXPECT_FALSE(second_probe.expired());
    EXPECT_FALSE(third_probe.expired());
    EXPECT_FALSE(current_probe.expired());
    EXPECT_EQ(&state.mutable_table(), current);

    second_pin.reset();
    state.ReleaseReadPinnedMemtables();
    EXPECT_TRUE(second_probe.expired());
    EXPECT_FALSE(third_probe.expired());
    EXPECT_FALSE(current_probe.expired());
    EXPECT_EQ(&state.mutable_table(), current);

    third_pin.reset();
    state.ReleaseReadPinnedMemtables();
    EXPECT_TRUE(third_probe.expired());
    EXPECT_FALSE(current_probe.expired());
    EXPECT_EQ(&state.mutable_table(), current);
    EXPECT_EQ(state.log_number(), 4U);
    EXPECT_TRUE(state.log().Close().has_value());
}

TEST(WriteBufferStateTest, QueuesMultipleImmutablesInFifoOrderWithNextLogNumbers) {
    MemoryFileSystem file_system;
    WriteBufferState minimum_clamped(/*max_write_buffer_number=*/1);
    EXPECT_EQ(minimum_clamped.max_immutables(), 1U);

    WriteBufferState state(/*max_write_buffer_number=*/4);
    EXPECT_EQ(state.max_immutables(), 3U);

    auto m1 = std::make_shared<MemTable>(BytewiseComparator());
    auto m2 = std::make_shared<MemTable>(BytewiseComparator());
    auto m3 = std::make_shared<MemTable>(BytewiseComparator());
    auto m4 = std::make_shared<MemTable>(BytewiseComparator());
    const MemTable* const p1 = m1.get();
    const MemTable* const p2 = m2.get();
    const MemTable* const p3 = m3.get();

    state.InstallRecovered(NewLog(file_system, "10.log"), 10, std::move(m1));
    EXPECT_EQ(state.oldest_immutable_owner(), nullptr);
    EXPECT_EQ(state.newest_immutable_owner(), nullptr);
    EXPECT_TRUE(state.log().Close().has_value());
    state.InstallRotation(NewLog(file_system, "11.log"), 11, std::move(m2));
    EXPECT_EQ(state.immutable_count(), 1U);
    EXPECT_FALSE(state.is_immutable_queue_full());
    EXPECT_FALSE(state.ContainsImmutable(std::make_shared<MemTable>(BytewiseComparator())));

    EXPECT_TRUE(state.log().Close().has_value());
    state.InstallRotation(NewLog(file_system, "12.log"), 12, std::move(m3));
    EXPECT_EQ(state.immutable_count(), 2U);
    EXPECT_FALSE(state.is_immutable_queue_full());

    EXPECT_TRUE(state.log().Close().has_value());
    state.InstallRotation(NewLog(file_system, "13.log"), 13, std::move(m4));
    EXPECT_EQ(state.immutable_count(), 3U);
    EXPECT_TRUE(state.is_immutable_queue_full());

    EXPECT_EQ(state.immutable_at(0).memtable.get(), p1);
    EXPECT_EQ(state.immutable_at(0).next_log_number, 11U);
    EXPECT_EQ(state.immutable_at(1).memtable.get(), p2);
    EXPECT_EQ(state.immutable_at(1).next_log_number, 12U);
    EXPECT_EQ(state.immutable_at(2).memtable.get(), p3);
    EXPECT_EQ(state.immutable_at(2).next_log_number, 13U);

    state.PopOldestImmutable();
    EXPECT_EQ(state.immutable_count(), 2U);
    EXPECT_FALSE(state.is_immutable_queue_full());
    EXPECT_EQ(state.oldest_immutable().memtable.get(), p2);
    EXPECT_EQ(state.oldest_immutable().next_log_number, 12U);

    // Rotate again to exercise ring-buffer wrap-around.
    EXPECT_TRUE(state.log().Close().has_value());
    state.InstallRotation(NewLog(file_system, "14.log"), 14,
                          std::make_shared<MemTable>(BytewiseComparator()));
    EXPECT_EQ(state.immutable_count(), 3U);
    EXPECT_TRUE(state.is_immutable_queue_full());
    EXPECT_EQ(state.oldest_immutable().memtable.get(), p2);
    EXPECT_EQ(state.newest_immutable_owner().get(), state.immutable_at(2).memtable.get());
    EXPECT_EQ(state.immutable_at(2).next_log_number, 14U);

    state.PopOldestImmutable();
    state.PopOldestImmutable();
    state.PopOldestImmutable();
    EXPECT_FALSE(state.has_immutable());
    EXPECT_TRUE(state.log().Close().has_value());
}

}  // namespace
}  // namespace modern_leveldb
