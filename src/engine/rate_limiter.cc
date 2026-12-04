#include "engine/rate_limiter.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <stop_token>
#include <utility>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"

namespace modern_leveldb {
namespace {

constexpr double MaxWaitSeconds = 3600.0;

class RateLimitedWritableFile final : public WritableFile {
public:
    RateLimitedWritableFile(std::unique_ptr<WritableFile> inner, RateLimiter& limiter,
                            std::stop_token stop_token) noexcept
        : inner_(std::move(inner)), limiter_(&limiter), stop_token_(std::move(stop_token)) {}

    [[nodiscard]] Status Append(ByteView data) override {
        if (!limiter_->Request(data.size(), stop_token_)) {
            return std::unexpected(Error::Aborted("background write cancelled"));
        }
        return inner_->Append(data);
    }

    [[nodiscard]] Status Flush() override { return inner_->Flush(); }
    [[nodiscard]] Status Sync() override { return inner_->Sync(); }
    [[nodiscard]] Status Close() override { return inner_->Close(); }

private:
    std::unique_ptr<WritableFile> inner_;
    RateLimiter* limiter_;
    std::stop_token stop_token_;
};

}  // namespace

RateLimiter::RateLimiter(Clock& clock, std::uint64_t bytes_per_sec,
                         Clock::Duration burst_period) noexcept
    : clock_(&clock),
      bytes_per_sec_(std::max<std::uint64_t>(1, bytes_per_sec)),
      burst_bytes_(std::max(
          1.0,
          static_cast<double>(bytes_per_sec_) *
              std::chrono::duration<double>(
                  std::max<Clock::Duration>(burst_period, std::chrono::milliseconds(1)))
                  .count())),
      last_refill_(clock_->Now()),
      available_bytes_(burst_bytes_) {}

void RateLimiter::RefillLocked(Clock::TimePoint now) noexcept {
    if (now > last_refill_) {
        const double elapsed = std::chrono::duration<double>(now - last_refill_).count();
        available_bytes_ = std::min(
            burst_bytes_, available_bytes_ + elapsed * static_cast<double>(bytes_per_sec_));
        last_refill_ = now;
    }
}

bool RateLimiter::Request(std::size_t bytes, std::stop_token stop_token) {
    if (stop_token.stop_requested()) {
        return false;
    }
    if (bytes == 0) {
        return true;
    }
    Clock::Duration wait = Clock::Duration::zero();
    Clock::TimePoint reserved_at{};
    {
        const std::lock_guard lock(mutex_);
        reserved_at = clock_->Now();
        RefillLocked(reserved_at);
        available_bytes_ -= static_cast<double>(bytes);
        if (available_bytes_ < 0.0) {
            const double wait_seconds =
                std::min((-available_bytes_) / static_cast<double>(bytes_per_sec_), MaxWaitSeconds);
            wait = std::chrono::ceil<Clock::Duration>(std::chrono::duration<double>(wait_seconds));
        }
    }
    if (wait == Clock::Duration::zero()) {
        return true;
    }
    if (!clock_->SleepFor(wait, stop_token)) {
        const std::lock_guard lock(mutex_);
        const Clock::TimePoint cancel_now = clock_->Now();
        RefillLocked(cancel_now);
        const double elapsed_since_reserve =
            cancel_now > reserved_at
                ? std::chrono::duration<double>(cancel_now - reserved_at).count()
                : 0.0;
        const double refund =
            std::max(0.0, static_cast<double>(bytes) -
                              elapsed_since_reserve * static_cast<double>(bytes_per_sec_));
        available_bytes_ = std::min(burst_bytes_, available_bytes_ + refund);
        return false;
    }
    return true;
}

std::unique_ptr<WritableFile> NewRateLimitedWritableFile(std::unique_ptr<WritableFile> inner,
                                                         RateLimiter& limiter,
                                                         std::stop_token stop_token) {
    if (inner == nullptr) {
        return nullptr;
    }
    return std::make_unique<RateLimitedWritableFile>(std::move(inner), limiter,
                                                     std::move(stop_token));
}

}  // namespace modern_leveldb
