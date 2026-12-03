#ifndef MODERN_LEVELDB_PLATFORM_BUFFERED_WRITABLE_FILE_H_
#define MODERN_LEVELDB_PLATFORM_BUFFERED_WRITABLE_FILE_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <expected>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "base/result_internal.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"

namespace modern_leveldb {

inline constexpr std::size_t WritableFileBufferSize = 64U * 1'024U;

// Platform-neutral 64 KiB buffered WritableFile state machine shared by POSIX
// and Windows backends. Sink owns the OS handle and supplies raw WriteAll,
// SyncRaw, CloseRaw, and BestEffortFinish operations.
template <typename Sink>
class BufferedWritableFile final : public WritableFile {
    static_assert(std::is_nothrow_move_constructible_v<Sink>);

public:
    explicit BufferedWritableFile(Sink sink) noexcept : sink_(std::move(sink)) {}

    ~BufferedWritableFile() override {
        if (!close_attempted_) {
            close_attempted_ = true;
            const ByteView pending =
                (!first_error_.has_value() && buffer_size_ > 0)
                    ? ByteView(buffer_.data(), buffer_size_)
                    : ByteView{};
            buffer_size_ = 0;
            sink_.BestEffortFinish(pending);
        }
    }

    Status Append(ByteView data) override {
        if (close_attempted_) {
            return std::unexpected(Error::InvalidArgument("append called after file close"));
        }
        if (first_error_.has_value()) {
            return std::unexpected(*first_error_);
        }
        if (data.empty()) {
            return {};
        }

        const std::size_t copy_size = std::min(data.size(), buffer_.size() - buffer_size_);
        if (copy_size != 0) {
            std::memcpy(buffer_.data() + buffer_size_, data.data(), copy_size);
            buffer_size_ += copy_size;
            data = data.subspan(copy_size);
        }
        if (data.empty()) {
            return {};
        }

        Status status = FlushBuffer();
        if (!status.has_value()) {
            return status;
        }
        if (data.size() < buffer_.size()) {
            std::memcpy(buffer_.data(), data.data(), data.size());
            buffer_size_ = data.size();
            return {};
        }
        return RememberFirstError(first_error_, sink_.WriteAll(data));
    }

    Status Flush() override {
        if (close_attempted_) {
            return std::unexpected(Error::InvalidArgument("flush called after file close"));
        }
        return FlushBuffer();
    }

    Status Sync() override {
        if (close_attempted_) {
            return std::unexpected(Error::InvalidArgument("sync called after file close"));
        }
        Status status = FlushBuffer();
        if (!status.has_value()) {
            return status;
        }
        return RememberFirstError(first_error_, sink_.SyncRaw());
    }

    Status Close() override {
        if (close_attempted_) {
            if (first_error_.has_value()) {
                return std::unexpected(*first_error_);
            }
            return {};
        }
        close_attempted_ = true;

        Status status = FlushBuffer();
        Status close_status = sink_.CloseRaw();
        if (!status.has_value()) {
            return status;
        }
        return RememberFirstError(first_error_, std::move(close_status));
    }

private:
    Status FlushBuffer() {
        if (first_error_.has_value()) {
            return std::unexpected(*first_error_);
        }
        if (buffer_size_ == 0) {
            return {};
        }

        const ByteView data(buffer_.data(), buffer_size_);
        buffer_size_ = 0;
        return RememberFirstError(first_error_, sink_.WriteAll(data));
    }

    std::array<std::byte, WritableFileBufferSize> buffer_{};
    std::size_t buffer_size_ = 0;
    Sink sink_;
    std::optional<Error> first_error_;
    bool close_attempted_ = false;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_PLATFORM_BUFFERED_WRITABLE_FILE_H_
