#include "engine/rate_limiter.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "platform/clock.h"
#include "platform/file_system.h"

namespace modern_leveldb {
namespace {

static_assert(!std::is_copy_constructible_v<RateLimiter>);
static_assert(!std::is_move_constructible_v<RateLimiter>);

class ScriptedClock final : public Clock {
public:
    [[nodiscard]] TimePoint Now() const noexcept override {
        const std::lock_guard lock(mutex_);
        return now_;
    }

    void Advance(Duration delta) {
        const std::lock_guard lock(mutex_);
        now_ += delta;
    }

    void SetCancelNextSleep(bool cancel, Duration advance_before_cancel = Duration::zero()) {
        const std::lock_guard lock(mutex_);
        cancel_next_sleep_ = cancel;
        advance_before_cancel_ = advance_before_cancel;
    }

    [[nodiscard]] bool SleepFor(Duration duration, std::stop_token stop_token) override {
        const std::lock_guard lock(mutex_);
        sleeps_.push_back(duration);
        if (cancel_next_sleep_ || stop_token.stop_requested()) {
            cancel_next_sleep_ = false;
            now_ += advance_before_cancel_;
            advance_before_cancel_ = Duration::zero();
            return false;
        }
        now_ += duration;
        return true;
    }

    [[nodiscard]] std::vector<Duration> sleeps() const {
        const std::lock_guard lock(mutex_);
        return sleeps_;
    }

private:
    mutable std::mutex mutex_;
    TimePoint now_{};
    bool cancel_next_sleep_ = false;
    Duration advance_before_cancel_{};
    std::vector<Duration> sleeps_;
};

class RecordingWritableFile final : public WritableFile {
public:
    struct State {
        std::string written;
        int flushes = 0;
        int syncs = 0;
        int closes = 0;
    };

    explicit RecordingWritableFile(std::shared_ptr<State> state) : state_(std::move(state)) {}

    [[nodiscard]] Status Append(ByteView data) override {
        state_->written.append(AsStringView(data));
        return {};
    }
    [[nodiscard]] Status Flush() override {
        ++state_->flushes;
        return {};
    }
    [[nodiscard]] Status Sync() override {
        ++state_->syncs;
        return {};
    }
    [[nodiscard]] Status Close() override {
        ++state_->closes;
        return {};
    }

private:
    std::shared_ptr<State> state_;
};

TEST(RateLimiterTest, EnforcesBurstRefillCapPacingClampingAndCancellationRefund) {
    // 1. Burst allowance, exact pacing rate, and idle refill cap.
    {
        ScriptedClock clock;
        // 10,000 B/s with 100ms burst -> 1,000 B initial burst.
        RateLimiter limiter(clock, 10000, std::chrono::milliseconds(100));
        EXPECT_EQ(limiter.bytes_per_sec(), 10000U);

        // Zero-byte requests never sleep or consume budget.
        EXPECT_TRUE(limiter.Request(0));
        EXPECT_TRUE(clock.sleeps().empty());

        // Within initial burst: no sleep.
        EXPECT_TRUE(limiter.Request(500));
        EXPECT_TRUE(limiter.Request(500));
        EXPECT_TRUE(clock.sleeps().empty());

        // Exhausting burst by 1,000 B sleeps 100 ms.
        EXPECT_TRUE(limiter.Request(1000));
        ASSERT_EQ(clock.sleeps().size(), 1U);
        EXPECT_EQ(clock.sleeps()[0], std::chrono::milliseconds(100));

        // Long idle time caps refilled burst at 1,000 B (never accumulates unbounded credit).
        clock.Advance(std::chrono::seconds(60));
        EXPECT_TRUE(limiter.Request(1000));
        EXPECT_EQ(clock.sleeps().size(), 1U);
        EXPECT_TRUE(limiter.Request(500));
        ASSERT_EQ(clock.sleeps().size(), 2U);
        EXPECT_EQ(clock.sleeps()[1], std::chrono::milliseconds(50));
    }

    // 2. Defensive clamping of 0 rate / non-positive burst and huge-wait cap.
    {
        ScriptedClock clock;
        RateLimiter limiter(clock, 0, std::chrono::milliseconds(0));
        EXPECT_EQ(limiter.bytes_per_sec(), 1U);
        EXPECT_TRUE(limiter.Request(1));
        EXPECT_TRUE(clock.sleeps().empty());
        // Requesting 100,000 B at 1 B/s caps the single wait at 3600s.
        EXPECT_TRUE(limiter.Request(100000));
        ASSERT_EQ(clock.sleeps().size(), 1U);
        EXPECT_EQ(clock.sleeps()[0], std::chrono::seconds(3600));
    }

    // 3. Pre-stopped token (including 0-byte requests) and mid-sleep cancellation refund
    //    only the unelapsed remainder of the cancelled reservation (zero phantom credit leak).
    {
        ScriptedClock clock;
        RateLimiter limiter(clock, 10000, std::chrono::milliseconds(100));  // 1000 B burst
        std::stop_source stopped;
        stopped.request_stop();
        EXPECT_FALSE(limiter.Request(0, stopped.get_token()));
        EXPECT_FALSE(limiter.Request(500, stopped.get_token()));
        EXPECT_TRUE(clock.sleeps().empty());

        // Immediate cancellation (0 elapsed) refunds full unspent reservation up to burst.
        clock.SetCancelNextSleep(true);
        EXPECT_FALSE(limiter.Request(2000));
        ASSERT_EQ(clock.sleeps().size(), 1U);
        EXPECT_TRUE(limiter.Request(1000));
        EXPECT_EQ(clock.sleeps().size(), 1U);

        // Partial elapsed time before cancellation: 10000 B/s, burst exhausted (avail=0);
        // requesting 2000 B and cancelling after 100ms (1000 B elapsed) refunds only 1000 B
        // back to avail=0 (so the next 500 B request must sleep 50ms, no phantom burst credit).
        clock.SetCancelNextSleep(true, std::chrono::milliseconds(100));
        EXPECT_FALSE(limiter.Request(2000));
        ASSERT_EQ(clock.sleeps().size(), 2U);
        EXPECT_TRUE(limiter.Request(500));
        ASSERT_EQ(clock.sleeps().size(), 3U);
        EXPECT_EQ(clock.sleeps()[2], std::chrono::milliseconds(50));

        // Non-monotonic clock guard (now < last_refill_): safely produces 0 refill.
        clock.Advance(std::chrono::milliseconds(-50));
        EXPECT_TRUE(limiter.Request(500));
        ASSERT_EQ(clock.sleeps().size(), 4U);
    }

    // 4. Concurrent multi-thread reservations serialize debt cleanly without races.
    {
        ScriptedClock clock;
        RateLimiter limiter(clock, 10000, std::chrono::milliseconds(100));  // 1000 B burst
        std::vector<std::jthread> workers;
        for (int i = 0; i < 4; ++i) {
            workers.emplace_back([&] {
                for (int r = 0; r < 5; ++r) {
                    EXPECT_TRUE(limiter.Request(500));
                }
            });
        }
        workers.clear();
        // 4 * 5 * 500 = 10,000 B minus 1,000 B burst -> >= 900 ms total paced sleep.
        Clock::Duration total_sleep = Clock::Duration::zero();
        for (const Clock::Duration d : clock.sleeps()) {
            total_sleep += d;
        }
        EXPECT_GE(total_sleep, std::chrono::milliseconds(900));
    }
}

TEST(RateLimiterTest, RateLimitedWritableFilePacesAppendForwardsLifecycleAndHonorsCancel) {
    ScriptedClock clock;
    RateLimiter limiter(clock, 1000, std::chrono::milliseconds(100));  // 100 B burst
    EXPECT_EQ(NewRateLimitedWritableFile(nullptr, limiter), nullptr);
    auto state = std::make_shared<RecordingWritableFile::State>();
    std::stop_source stop_source;
    auto file = NewRateLimitedWritableFile(std::make_unique<RecordingWritableFile>(state), limiter,
                                           stop_source.get_token());

    const std::string payload(150, 'x');
    ASSERT_TRUE(file->Append(AsBytes(payload)).has_value());
    EXPECT_EQ(state->written, payload);
    ASSERT_EQ(clock.sleeps().size(), 1U);
    EXPECT_EQ(clock.sleeps()[0], std::chrono::milliseconds(50));

    ASSERT_TRUE(file->Flush().has_value());
    ASSERT_TRUE(file->Sync().has_value());
    ASSERT_TRUE(file->Close().has_value());
    EXPECT_EQ(state->flushes, 1);
    EXPECT_EQ(state->syncs, 1);
    EXPECT_EQ(state->closes, 1);

    stop_source.request_stop();
    const Status cancelled = file->Append(AsBytes("more"));
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(cancelled.error().code(), ErrorCode::Aborted);
    EXPECT_EQ(state->written, payload);
}

}  // namespace
}  // namespace modern_leveldb
