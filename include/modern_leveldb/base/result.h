#ifndef MODERN_LEVELDB_BASE_RESULT_H_
#define MODERN_LEVELDB_BASE_RESULT_H_

#include <expected>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>

namespace modern_leveldb {

enum class ErrorCode {
    NotFound,
    Corruption,
    InvalidArgument,
    Io,
    NotSupported,
    Busy,
    Aborted,
};

[[nodiscard]] constexpr std::string_view ErrorCodeName(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::NotFound:
            return "not_found";
        case ErrorCode::Corruption:
            return "corruption";
        case ErrorCode::InvalidArgument:
            return "invalid_argument";
        case ErrorCode::Io:
            return "io";
        case ErrorCode::NotSupported:
            return "not_supported";
        case ErrorCode::Busy:
            return "busy";
        case ErrorCode::Aborted:
            return "aborted";
    }
    return "unknown";
}

class Error;

namespace detail {
[[nodiscard]] Error MakeTerminalFallbackError() noexcept;
}  // namespace detail

// Compact pointer-sized handle to an immutable diagnostic payload. Copying,
// moving, and destroying Error are noexcept and allocation-free.
class Error final {
public:
    [[nodiscard]] static Error NotFound(
        std::string message, std::source_location location = std::source_location::current()) {
        return Error(ErrorCode::NotFound, std::move(message), location);
    }

    [[nodiscard]] static Error Corruption(
        std::string message, std::source_location location = std::source_location::current()) {
        return Error(ErrorCode::Corruption, std::move(message), location);
    }

    [[nodiscard]] static Error InvalidArgument(
        std::string message, std::source_location location = std::source_location::current()) {
        return Error(ErrorCode::InvalidArgument, std::move(message), location);
    }

    [[nodiscard]] static Error Io(std::string message,
                                  std::source_location location = std::source_location::current()) {
        return Error(ErrorCode::Io, std::move(message), location);
    }

    [[nodiscard]] static Error NotSupported(
        std::string message, std::source_location location = std::source_location::current()) {
        return Error(ErrorCode::NotSupported, std::move(message), location);
    }

    [[nodiscard]] static Error Busy(
        std::string message, std::source_location location = std::source_location::current()) {
        return Error(ErrorCode::Busy, std::move(message), location);
    }

    [[nodiscard]] static Error Aborted(
        std::string message, std::source_location location = std::source_location::current()) {
        return Error(ErrorCode::Aborted, std::move(message), location);
    }

    Error(const Error& source) noexcept : detail_(source.detail_) { Retain(detail_); }

    Error& operator=(const Error& source) noexcept {
        if (this != &source) {
            Retain(source.detail_);
            Release(detail_);
            detail_ = source.detail_;
        }
        return *this;
    }

    Error(Error&& source) noexcept : detail_(std::exchange(source.detail_, MovedFromDetail())) {}

    Error& operator=(Error&& source) noexcept {
        if (this != &source) {
            Release(detail_);
            detail_ = std::exchange(source.detail_, MovedFromDetail());
        }
        return *this;
    }

    ~Error() noexcept { Release(detail_); }

    [[nodiscard]] ErrorCode code() const noexcept;
    [[nodiscard]] std::string_view message() const noexcept;
    [[nodiscard]] const std::source_location& location() const noexcept;
    [[nodiscard]] std::string ToString() const;

private:
    struct Detail;

    friend Error detail::MakeTerminalFallbackError() noexcept;

    [[nodiscard]] static const Detail* MovedFromDetail() noexcept;
    [[nodiscard]] static const Detail* AllocateDetail(ErrorCode code, std::string_view message,
                                                      std::source_location location);
    static void Retain(const Detail* detail) noexcept;
    static void Release(const Detail* detail) noexcept;

    explicit Error(const Detail* detail) noexcept : detail_(detail) {}
    Error(ErrorCode code, std::string message, std::source_location location)
        : detail_(AllocateDetail(code, message, location)) {}

    const Detail* detail_;
};

// Ordinary failures carry an Error; optional success payloads express absence.
// This type does not catch allocation or callback exceptions.
template <typename T>
using Result = std::expected<T, Error>;

using Status = Result<void>;

static_assert(sizeof(Error) == sizeof(void*));
static_assert(sizeof(Status) <= 2 * sizeof(void*));

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_BASE_RESULT_H_
