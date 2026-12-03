#include "base/result_internal.h"

#include <expected>
#include <new>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>

namespace modern_leveldb {
namespace {

void CaptureFirstFailure(std::optional<Error>& first_error, Status& status) {
    if (!status.has_value() && !first_error.has_value()) {
        first_error = std::move(status).error();
    }
}

}  // namespace

void TerminalError::Record(const Error& error) noexcept {
    if (error_.has_value()) {
        return;
    }
    error_.emplace(error);
}

void TerminalError::RecordException(std::string_view context,
                                    std::source_location location) noexcept {
    if (error_.has_value()) {
        return;
    }
    error_.emplace(detail::MakeTerminalFallbackError());
    try {
        error_.emplace(Error::Aborted(std::string(context), location));
    } catch (const std::bad_alloc&) {  // GCOVR_EXCL_BR_WITHOUT_HIT: 1/2 bounded std context
        // Keep the terminal state even when constructing its context fails.
    }
}

Status RememberFirstError(std::optional<Error>& first_error, Status status) {
    CaptureFirstFailure(first_error, status);
    if (first_error.has_value()) {
        return std::unexpected(*first_error);
    }
    return {};
}

}  // namespace modern_leveldb
