#ifndef MODERN_LEVELDB_ENGINE_RATE_LIMITER_H_
#define MODERN_LEVELDB_ENGINE_RATE_LIMITER_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>

#include "platform/clock.h"
#include "platform/file_system.h"

namespace modern_leveldb {

// Token-bucket background I/O rate limiter paced via Clock::Now() and
// interruptible Clock::SleepFor(). Safe for concurrent calls across flush and
// parallel subcompaction threads.
class RateLimiter final {
public:
    static constexpr Clock::Duration DefaultBurstPeriod = std::chrono::milliseconds(100);

    // `clock` must outlive the limiter. Non-positive rates or burst periods are
    // defensively clamped to 1 byte/sec and 1 ms.
    RateLimiter(Clock& clock, std::uint64_t bytes_per_sec,
                Clock::Duration burst_period = DefaultBurstPeriod) noexcept;
    RateLimiter(const RateLimiter&) = delete;
    RateLimiter& operator=(const RateLimiter&) = delete;
    RateLimiter(RateLimiter&&) = delete;
    RateLimiter& operator=(RateLimiter&&) = delete;
    ~RateLimiter() = default;

    [[nodiscard]] std::uint64_t bytes_per_sec() const noexcept { return bytes_per_sec_; }

    // Reserves `bytes` against the rate budget, sleeping via `clock_` when the
    // bucket goes into debt. Returns true on completion, or false if cancelled
    // via `stop_token` (refunding the cancelled debt).
    [[nodiscard]] bool Request(std::size_t bytes, std::stop_token stop_token = {});

private:
    void RefillLocked(Clock::TimePoint now) noexcept;

    Clock* clock_;
    std::uint64_t bytes_per_sec_;
    double burst_bytes_;
    std::mutex mutex_;
    Clock::TimePoint last_refill_;
    double available_bytes_;
};

// Wraps `inner` so every Append() paces its payload bytes through `limiter`.
// Flush, Sync, and Close forward directly. `limiter` must outlive the file.
[[nodiscard]] std::unique_ptr<WritableFile> NewRateLimitedWritableFile(
    std::unique_ptr<WritableFile> inner, RateLimiter& limiter, std::stop_token stop_token = {});

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_RATE_LIMITER_H_
