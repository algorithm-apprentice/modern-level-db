#include "modern_leveldb/base/result.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <source_location>
#include <string>
#include <string_view>

namespace modern_leveldb {

struct Error::Detail final {
    constexpr Detail(std::uint32_t initial_refs, ErrorCode error_code,
                     std::source_location error_location, const char* immortal_message,
                     std::size_t size) noexcept
        : refs(initial_refs),
          code(error_code),
          location(error_location),
          static_message(immortal_message),
          message_size(size) {}

    // Non-null static_message marks an immortal static detail that is never
    // ref-counted or deleted; refs is unused in that mode.
    mutable std::atomic<std::uint32_t> refs;
    ErrorCode code;
    std::source_location location;
    const char* static_message;
    std::size_t message_size;

    [[nodiscard]] std::string_view message() const noexcept {
        const char* const data =
            static_message != nullptr ? static_message
                                      : reinterpret_cast<const char*>(this) + sizeof(Detail);
        return {data, message_size};
    }

#if defined(__GNUC__) && !defined(__clang__)
    [[gnu::noinline]]
#endif
    static void DestroyHeap(const Detail* detail) noexcept {
        detail->~Detail();
        ::operator delete(const_cast<Detail*>(detail));
    }
};

namespace detail {

Error MakeTerminalFallbackError() noexcept {
    static constexpr std::string_view FallbackMessage =
        "operation aborted; detailed error unavailable during allocation failure";
    static constinit const Error::Detail Fallback(0U, ErrorCode::Aborted,
                                                  std::source_location::current(),
                                                  FallbackMessage.data(), FallbackMessage.size());
    return Error(&Fallback);
}

}  // namespace detail

const Error::Detail* Error::MovedFromDetail() noexcept {
    static constinit const Detail MovedFrom(0U, ErrorCode::Aborted, std::source_location::current(),
                                            "", 0U);
    return &MovedFrom;
}

const Error::Detail* Error::AllocateDetail(ErrorCode code, std::string_view message,
                                           std::source_location location) {
    static_assert(alignof(Detail) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    void* const storage = ::operator new(sizeof(Detail) + message.size());
    auto* const detail = static_cast<Detail*>(storage);
    std::construct_at(detail, 1U, code, location, nullptr, message.size());
    if (!message.empty()) {
        std::memcpy(reinterpret_cast<char*>(detail) + sizeof(Detail), message.data(),
                    message.size());
    }
    return detail;
}

void Error::Retain(const Detail* detail) noexcept {
    if (detail->static_message != nullptr) {
        return;
    }
    detail->refs.fetch_add(1U, std::memory_order_relaxed);
}

void Error::Release(const Detail* detail) noexcept {
    if (detail->static_message != nullptr) {
        return;
    }
    if (detail->refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        Detail::DestroyHeap(detail);
    }
}

ErrorCode Error::code() const noexcept { return detail_->code; }

std::string_view Error::message() const noexcept { return detail_->message(); }

const std::source_location& Error::location() const noexcept { return detail_->location; }

std::string Error::ToString() const {
    std::string text(ErrorCodeName(detail_->code));
    const std::string_view msg = detail_->message();
    if (!msg.empty()) {
        text.append(": ");
        text.append(msg);
    }
    return text;
}

}  // namespace modern_leveldb
