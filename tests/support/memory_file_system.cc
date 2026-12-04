#include "support/memory_file_system.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace modern_leveldb::test_support {
namespace {

std::string Name(const std::filesystem::path& path) { return path.filename().string(); }

std::unexpected<Error> Unsupported(const char* operation) {
    return std::unexpected(Error::NotSupported(std::string(operation) + " is not supported"));
}

}  // namespace

class MemoryFileSystem::SequentialMemoryFile final : public SequentialFile {
public:
    SequentialMemoryFile(MemoryFileSystem& file_system, std::filesystem::path path)
        : file_system_(file_system), path_(std::move(path)) {}

    Result<std::size_t> Read(MutableByteView output) override {
        const Status recorded = file_system_.Record("read " + Name(path_));
        if (!recorded.has_value()) {
            return std::unexpected(recorded.error());
        }
        const std::lock_guard lock(file_system_.mutex_);
        const std::vector<std::byte>& contents = file_system_.files_[path_];
        const std::size_t start = std::min(offset_, contents.size());
        const std::size_t count = std::min(output.size(), contents.size() - start);
        std::copy_n(contents.begin() + static_cast<std::ptrdiff_t>(start), count, output.begin());
        offset_ = start + count;
        return count;
    }

private:
    MemoryFileSystem& file_system_;
    std::filesystem::path path_;
    std::size_t offset_ = 0;
};

class MemoryFileSystem::MemoryFileLock final : public FileLock {
public:
    MemoryFileLock(MemoryFileSystem& file_system, std::filesystem::path path)
        : file_system_(file_system), path_(std::move(path)) {}
    MemoryFileLock(const MemoryFileLock&) = delete;
    MemoryFileLock& operator=(const MemoryFileLock&) = delete;
    MemoryFileLock(MemoryFileLock&&) = delete;
    MemoryFileLock& operator=(MemoryFileLock&&) = delete;
    ~MemoryFileLock() override {
        const std::lock_guard lock(file_system_.mutex_);
        file_system_.locks_.erase(path_);
    }

private:
    MemoryFileSystem& file_system_;
    std::filesystem::path path_;
};

class MemoryFileSystem::RandomAccessMemoryFile final : public RandomAccessFile {
public:
    RandomAccessMemoryFile(MemoryFileSystem& file_system, std::filesystem::path path,
                           std::vector<std::byte> contents)
        : file_system_(file_system), path_(std::move(path)), contents_(std::move(contents)) {}

    Result<std::size_t> Read(std::uint64_t offset, MutableByteView output) const override {
        const Status recorded = file_system_.Record("read " + Name(path_));
        if (!recorded.has_value()) {
            return std::unexpected(recorded.error());
        }
        const std::size_t start =
            static_cast<std::size_t>(std::min<std::uint64_t>(offset, contents_.size()));
        const std::size_t count = std::min(output.size(), contents_.size() - start);
        std::copy_n(contents_.begin() + static_cast<std::ptrdiff_t>(start), count, output.begin());
        return count;
    }

private:
    MemoryFileSystem& file_system_;
    std::filesystem::path path_;
    std::vector<std::byte> contents_;
};

class MemoryFileSystem::WritableMemoryFile final : public WritableFile {
public:
    WritableMemoryFile(MemoryFileSystem& file_system, std::filesystem::path path)
        : file_system_(file_system), path_(std::move(path)) {}

    Status Append(ByteView data) override {
        const Status recorded = file_system_.Record("append " + Name(path_));
        if (recorded.has_value()) {
            const std::lock_guard lock(file_system_.mutex_);
            std::vector<std::byte>& contents = file_system_.files_[path_];
            contents.insert(contents.end(), data.begin(), data.end());
        }
        return recorded;
    }
    Status Flush() override { return file_system_.Record("flush " + Name(path_)); }
    Status Sync() override { return file_system_.Record("sync " + Name(path_)); }
    Status Close() override { return file_system_.Record("close " + Name(path_)); }

private:
    MemoryFileSystem& file_system_;
    std::filesystem::path path_;
};

void MemoryFileSystem::FailOperation(std::size_t index, Error error) {
    const std::lock_guard lock(mutex_);
    failures_.insert_or_assign(index, std::move(error));
}

void MemoryFileSystem::SetOperationHook(std::function<Status(std::string_view operation)> hook) {
    const std::lock_guard lock(mutex_);
    hook_ = std::move(hook);
}

std::optional<std::vector<std::byte>> MemoryFileSystem::Contents(
    const std::filesystem::path& path) const {
    const std::lock_guard lock(mutex_);
    const auto found = files_.find(path);
    if (found == files_.end()) {
        return std::nullopt;
    }
    return found->second;
}

void MemoryFileSystem::Write(const std::filesystem::path& path, std::vector<std::byte> contents) {
    const std::lock_guard lock(mutex_);
    files_.insert_or_assign(path, std::move(contents));
}

void MemoryFileSystem::Erase(const std::filesystem::path& path) {
    const std::lock_guard lock(mutex_);
    files_.erase(path);
}

void MemoryFileSystem::AddDirectory(const std::filesystem::path& path) {
    const std::lock_guard lock(mutex_);
    directories_.insert(path);
}

Status MemoryFileSystem::Record(std::string operation) const {
    std::function<Status(std::string_view)> hook;
    {
        const std::lock_guard lock(mutex_);
        hook = hook_;
    }
    Status hooked;
    if (hook) {
        hooked = hook(operation);
    }
    const std::lock_guard lock(mutex_);
    const std::size_t index = operations_.size();
    operations_.push_back(std::move(operation));
    if (!hooked.has_value()) {
        return hooked;
    }
    const auto failure = failures_.find(index);
    if (failure != failures_.end()) {
        return std::unexpected(failure->second);
    }
    return {};
}

Result<std::unique_ptr<SequentialFile>> MemoryFileSystem::OpenSequential(
    const std::filesystem::path& path) {
    const Status recorded = Record("open_sequential " + Name(path));
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }
    const std::lock_guard lock(mutex_);
    if (!files_.contains(path)) {
        return std::unexpected(Error::NotFound(path.string()));
    }
    return std::make_unique<SequentialMemoryFile>(*this, path);
}

Result<std::unique_ptr<RandomAccessFile>> MemoryFileSystem::OpenRandomAccess(
    const std::filesystem::path& path, std::optional<std::uint64_t> expected_size) {
    (void)expected_size;
    const Status recorded = Record("open_random_access " + Name(path));
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }
    const std::lock_guard lock(mutex_);
    const auto found = files_.find(path);
    if (found == files_.end()) {
        return std::unexpected(Error::NotFound(path.string()));
    }
    return std::make_unique<RandomAccessMemoryFile>(*this, path, found->second);
}

Result<std::unique_ptr<WritableFile>> MemoryFileSystem::OpenWritable(
    const std::filesystem::path& path) {
    const Status recorded = Record("open_writable " + Name(path));
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }
    const std::lock_guard lock(mutex_);
    files_.insert_or_assign(path, std::vector<std::byte>());
    return std::make_unique<WritableMemoryFile>(*this, path);
}

Result<std::unique_ptr<WritableFile>> MemoryFileSystem::OpenAppendable(
    const std::filesystem::path&) {
    return Unsupported("OpenAppendable");
}

Result<bool> MemoryFileSystem::FileExists(const std::filesystem::path& path) const {
    const Status recorded = Record("exists " + Name(path));
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }
    const std::lock_guard lock(mutex_);
    return files_.contains(path) || directories_.contains(path);
}

Result<std::vector<std::filesystem::path>> MemoryFileSystem::ListDirectory(
    const std::filesystem::path& path) const {
    const Status recorded = Record("list " + path.string());
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }
    const std::lock_guard lock(mutex_);
    if (!directories_.contains(path)) {
        return std::unexpected(Error::NotFound(path.string()));
    }
    std::vector<std::filesystem::path> names;
    for (const auto& entry : files_) {
        if (entry.first.parent_path() == path) {
            names.push_back(entry.first.filename());
        }
    }
    for (const auto& dir : directories_) {
        if (dir != path && dir.parent_path() == path) {
            names.push_back(dir.filename());
        }
    }
    return names;
}

Result<std::uint64_t> MemoryFileSystem::FileSize(const std::filesystem::path& path) const {
    const Status recorded = Record("size " + Name(path));
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }
    const std::lock_guard lock(mutex_);
    const auto found = files_.find(path);
    if (found == files_.end()) {
        return std::unexpected(Error::NotFound(path.string()));
    }
    return found->second.size();
}

Status MemoryFileSystem::CreateDir(const std::filesystem::path& path) {
    const Status recorded = Record("create_directory " + path.string());
    if (!recorded.has_value()) {
        return recorded;
    }
    const std::lock_guard lock(mutex_);
    if (files_.contains(path)) {
        return std::unexpected(Error::InvalidArgument("path is not a directory: " + path.string()));
    }
    directories_.insert(path);
    return {};
}

Status MemoryFileSystem::RemoveFile(const std::filesystem::path& path) {
    const Status recorded = Record("remove " + Name(path));
    if (!recorded.has_value()) {
        return recorded;
    }
    const std::lock_guard lock(mutex_);
    if (files_.erase(path) == 0) {
        return std::unexpected(Error::NotFound(path.string()));
    }
    return {};
}

Status MemoryFileSystem::RemoveDir(const std::filesystem::path& path) {
    const Status recorded = Record("remove_directory " + path.string());
    if (!recorded.has_value()) {
        return recorded;
    }
    const std::lock_guard lock(mutex_);
    if (!directories_.contains(path)) {
        return std::unexpected(Error::NotFound(path.string()));
    }
    for (const auto& [file_path, _] : files_) {
        if (file_path.parent_path() == path) {
            return std::unexpected(Error::Io("directory is not empty: " + path.string()));
        }
    }
    for (const auto& dir_path : directories_) {
        if (dir_path != path && dir_path.parent_path() == path) {
            return std::unexpected(Error::Io("directory is not empty: " + path.string()));
        }
    }
    directories_.erase(path);
    return {};
}

Status MemoryFileSystem::RenameFile(const std::filesystem::path& source,
                                    const std::filesystem::path& destination) {
    const Status recorded = Record("rename " + Name(source) + " " + Name(destination));
    if (!recorded.has_value()) {
        return recorded;
    }
    const std::lock_guard lock(mutex_);
    const auto found = files_.find(source);
    if (found == files_.end()) {
        return std::unexpected(Error::NotFound(source.string()));
    }
    std::vector<std::byte> contents = std::move(found->second);
    files_.erase(found);
    files_.insert_or_assign(destination, std::move(contents));
    return {};
}

Status MemoryFileSystem::SyncDirectory(const std::filesystem::path& path) {
    return Record("sync_directory " + path.string());
}

Result<std::unique_ptr<FileLock>> MemoryFileSystem::LockFile(const std::filesystem::path& path) {
    const Status recorded = Record("lock " + Name(path));
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }
    const std::lock_guard lock(mutex_);
    if (!locks_.insert(path).second) {
        return std::unexpected(Error::Busy("lock already held: " + path.string()));
    }
    files_.try_emplace(path);
    return std::make_unique<MemoryFileLock>(*this, path);
}

}  // namespace modern_leveldb::test_support
