#include "platform/posix_file_system.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"
#include "platform/mapped_read_limiter.h"

namespace modern_leveldb {
namespace {

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "modern-leveldb-fs-XXXXXX").string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        char* created = ::mkdtemp(writable.data());
        if (created == nullptr) {
            throw std::runtime_error("mkdtemp failed");
        }
        path_ = created;
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

TEST(PosixFileSystemTest, DefaultFactoryLeavesDirectoryUnchangedWithoutRequiringConsent) {
    for (const bool allow_mmap_reads : {false, true}) {
        std::filesystem::path directory("relative-db");
        auto created = CreateDefaultFileSystem(directory, false, allow_mmap_reads);
        ASSERT_TRUE(created.has_value()) << created.error().ToString();
        EXPECT_NE(created->get(), nullptr);
        EXPECT_EQ(directory, std::filesystem::path("relative-db"));
    }
}

void WriteFixture(const std::filesystem::path& path, ByteView data) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(output.is_open());
    output.write(reinterpret_cast<const char*>(data.data()),
                 static_cast<std::streamsize>(data.size()));
    ASSERT_TRUE(output.good());
}

std::vector<std::byte> ReadFixture(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    EXPECT_TRUE(input.is_open());
    const std::vector<char> chars{std::istreambuf_iterator<char>(input),
                                  std::istreambuf_iterator<char>()};
    std::vector<std::byte> bytes;
    bytes.reserve(chars.size());
    for (const char value : chars) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    }
    return bytes;
}

std::vector<std::byte> Pattern(std::size_t size) {
    std::vector<std::byte> result(size);
    for (std::size_t index = 0; index < size; ++index) {
        result[index] = static_cast<std::byte>((index * 37U + 11U) & 0xffU);
    }
    return result;
}

bool ChildSeesKernelLock(const std::filesystem::path& path) {
    const pid_t child = ::fork();
    if (child == -1) {
        return false;
    }
    if (child == 0) {
        const int fd = ::open(path.c_str(), O_RDWR);
        if (fd < 0) {
            ::_exit(2);
        }
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        lock.l_start = 0;
        lock.l_len = 0;
        const int result = ::fcntl(fd, F_SETLK, &lock);
        const int lock_error = errno;
        ::close(fd);
        ::_exit(result == -1 && (lock_error == EACCES || lock_error == EAGAIN) ? 0 : 3);
    }

    int status = 0;
    if (::waitpid(child, &status, 0) != child) {
        return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool ChildCanAcquireKernelLock(const std::filesystem::path& path) {
    const pid_t child = ::fork();
    if (child == -1) {
        return false;
    }
    if (child == 0) {
        const int fd = ::open(path.c_str(), O_RDWR);
        if (fd < 0) {
            ::_exit(2);
        }
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        const int result = ::fcntl(fd, F_SETLK, &lock);
        ::close(fd);
        ::_exit(result == 0 ? 0 : 3);
    }
    int status = 0;
    return ::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

#if defined(__linux__)
std::size_t OpenDescriptorCount() {
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        static_cast<void>(entry);
        ++count;
    }
    return count;
}
#endif

TEST(PosixFileSystemTest, RejectsEmptyAndEmbeddedNullPaths) {
    PosixFileSystem file_system;
    const std::filesystem::path embedded_null(std::string("bad\0path", 8));
    const auto expect_invalid = [](const auto& result) {
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), ErrorCode::InvalidArgument);
    };

    const auto empty = file_system.OpenSequential({});
    expect_invalid(empty);
    expect_invalid(file_system.OpenWritable(embedded_null));
    expect_invalid(file_system.OpenAppendable(embedded_null));
    expect_invalid(file_system.FileExists(embedded_null));
    expect_invalid(file_system.ListDirectory(embedded_null));
    expect_invalid(file_system.FileSize(embedded_null));
    expect_invalid(file_system.CreateDir(embedded_null));
    expect_invalid(file_system.RemoveFile(embedded_null));
    expect_invalid(file_system.RemoveDir(embedded_null));
    expect_invalid(file_system.RenameFile(embedded_null, "destination"));
    expect_invalid(file_system.RenameFile("source", embedded_null));
    expect_invalid(file_system.SyncDirectory(embedded_null));
    expect_invalid(file_system.LockFile(embedded_null));
}

TEST(PosixFileSystemTest, ReadsSequentiallyAndReportsEof) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto path = directory.path() / "sequential";
    WriteFixture(path, AsBytes("abcdef"));

    auto opened = file_system.OpenSequential(path);
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<SequentialFile> file = std::move(*opened);

    std::array<std::byte, 3> first{};
    const auto first_size = file->Read(first);
    ASSERT_TRUE(first_size.has_value());
    EXPECT_EQ(*first_size, 3U);
    EXPECT_EQ(AsStringView(first), "abc");

    std::array<std::byte, 4> last{};
    const auto last_size = file->Read(last);
    ASSERT_TRUE(last_size.has_value());
    EXPECT_EQ(*last_size, 3U);
    EXPECT_EQ(AsStringView(ByteView(last).first(*last_size)), "def");

    const auto eof = file->Read(last);
    ASSERT_TRUE(eof.has_value());
    EXPECT_EQ(*eof, 0U);
    const auto empty = file->Read({});
    ASSERT_TRUE(empty.has_value());
    EXPECT_EQ(*empty, 0U);
}

TEST(PosixFileSystemTest, SequentialReaderOutlivesFilesystemAndUnlinkedPath) {
    TemporaryDirectory directory;
    const auto path = directory.path() / "retained-sequential";
    WriteFixture(path, AsBytes("retained"));
#if defined(__linux__)
    const std::size_t descriptors_before = OpenDescriptorCount();
#endif
    std::unique_ptr<SequentialFile> reader;
    {
        PosixFileSystem file_system(false);
        auto opened = file_system.OpenSequential(path);
        ASSERT_TRUE(opened.has_value());
        reader = std::move(*opened);
    }

    ASSERT_TRUE(std::filesystem::remove(path));
    std::array<std::byte, 8> output{};
    const auto read = reader->Read(output);
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(*read, output.size());
    EXPECT_EQ(AsStringView(output), "retained");

    reader.reset();
#if defined(__linux__)
    EXPECT_EQ(OpenDescriptorCount(), descriptors_before);
#endif
}

TEST(PosixFileSystemTest, PerformsConcurrentPositionedReads) {
    TemporaryDirectory directory;
    const auto path = directory.path() / "random";
    const std::vector<std::byte> expected = Pattern(8'192);
    WriteFixture(path, expected);

    for (const bool mmap : {false, true}) {
        SCOPED_TRACE(mmap);
        PosixFileSystem file_system(mmap);
        auto opened = file_system.OpenRandomAccess(path, expected.size());
        ASSERT_TRUE(opened.has_value());
        RandomAccessFile* file = opened->get();
        std::atomic<int> failures = 0;
        std::vector<std::jthread> readers;

        for (std::size_t reader = 0; reader < 4; ++reader) {
            readers.emplace_back([&, reader] {
                for (std::size_t iteration = 0; iteration < 100; ++iteration) {
                    const std::size_t offset = (reader * 997U + iteration * 53U) % 8'000U;
                    std::array<std::byte, 65> storage{};
                    MutableByteView output = MutableByteView(storage).subspan(1, 64);
                    const auto size = file->Read(offset, output);
                    if (!size.has_value() || *size != output.size() ||
                        !std::ranges::equal(ByteView(output),
                                            ByteView(expected).subspan(offset, 64))) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        readers.clear();

        EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
    }
}

TEST(PosixFileSystemTest, RandomReadReturnsShortReadAndRejectsHugeOffset) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto path = directory.path() / "short-random";
    WriteFixture(path, AsBytes("abc"));
    auto opened = file_system.OpenRandomAccess(path);
    ASSERT_TRUE(opened.has_value());

    const auto empty = (*opened)->Read(0, {});
    ASSERT_TRUE(empty.has_value());
    EXPECT_EQ(*empty, 0U);

    std::array<std::byte, 8> output{};
    const auto short_read = (*opened)->Read(2, output);
    ASSERT_TRUE(short_read.has_value());
    EXPECT_EQ(*short_read, 1U);
    EXPECT_EQ(output[0], std::byte{'c'});

    const auto eof = (*opened)->Read(100, output);
    ASSERT_TRUE(eof.has_value());
    EXPECT_EQ(*eof, 0U);

    const auto invalid = (*opened)->Read(std::numeric_limits<std::uint64_t>::max(), output);
    ASSERT_FALSE(invalid.has_value());
    EXPECT_EQ(invalid.error().code(), ErrorCode::InvalidArgument);
}

#if defined(__linux__)
TEST(PosixFileSystemTest, ReportsDirectoryReadErrors) {
    TemporaryDirectory directory;
    PosixFileSystem file_system(false);
    std::array<std::byte, 1> output{};

    auto sequential = file_system.OpenSequential(directory.path());
    ASSERT_TRUE(sequential.has_value());
    const auto sequential_read = (*sequential)->Read(output);
    ASSERT_FALSE(sequential_read.has_value());
    EXPECT_EQ(sequential_read.error().code(), ErrorCode::Io);

    auto random = file_system.OpenRandomAccess(directory.path());
    ASSERT_TRUE(random.has_value());
    const auto random_read = (*random)->Read(0, output);
    ASSERT_FALSE(random_read.has_value());
    EXPECT_EQ(random_read.error().code(), ErrorCode::Io);
}
#endif

TEST(PosixFileSystemTest, MappedRandomReadsExposeStableExactViews) {
    TemporaryDirectory directory;
    const auto path = directory.path() / "mapped";
    const std::vector<std::byte> expected = Pattern(8'192);
    WriteFixture(path, expected);

    PosixFileSystem copied(false);
    auto copied_file = copied.OpenRandomAccess(path, expected.size());
    ASSERT_TRUE(copied_file.has_value());
    EXPECT_FALSE((*copied_file)->TryReadView(10, 64).has_value());

    PosixFileSystem mapped(std::make_shared<MappedReadLimiter>(4));
    auto mapped_file = mapped.OpenRandomAccess(path, expected.size());
    ASSERT_TRUE(mapped_file.has_value());
    const std::optional<ByteView> view = (*mapped_file)->TryReadView(10, 64);
    ASSERT_TRUE(view.has_value());
    EXPECT_TRUE(std::ranges::equal(*view, ByteView(expected).subspan(10, 64)));
    EXPECT_FALSE((*mapped_file)->TryReadView(expected.size() - 10, 11).has_value());
    EXPECT_FALSE((*mapped_file)->TryReadView(expected.size() + 1, 0).has_value());

    std::array<std::byte, 32> output{};
    const Result<std::size_t> read = (*mapped_file)->Read(20, output);
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(*read, output.size());
    EXPECT_TRUE(std::ranges::equal(output, ByteView(expected).subspan(20, output.size())));
    const Result<std::size_t> short_read = (*mapped_file)->Read(expected.size() - 1, output);
    ASSERT_TRUE(short_read.has_value());
    EXPECT_EQ(*short_read, 1U);
    const Result<std::size_t> eof = (*mapped_file)->Read(expected.size(), output);
    ASSERT_TRUE(eof.has_value());
    EXPECT_EQ(*eof, 0U);
    const Result<std::size_t> empty = (*mapped_file)->Read(0, {});
    ASSERT_TRUE(empty.has_value());
    EXPECT_EQ(*empty, 0U);
    const Result<std::size_t> invalid =
        (*mapped_file)->Read(std::numeric_limits<std::uint64_t>::max(), output);
    ASSERT_FALSE(invalid.has_value());
    EXPECT_EQ(invalid.error().code(), ErrorCode::InvalidArgument);

    PosixFileSystem production_budget;
    auto production_mapped = production_budget.OpenRandomAccess(path, expected.size());
    ASSERT_TRUE(production_mapped.has_value());
    EXPECT_TRUE((*production_mapped)->TryReadView(0, 1).has_value());
}

TEST(PosixFileSystemTest, MmapCountBudgetIsSharedAndReleased) {
    TemporaryDirectory directory;
    const auto first_path = directory.path() / "first";
    const auto second_path = directory.path() / "second";
    WriteFixture(first_path, AsBytes("abc"));
    WriteFixture(second_path, AsBytes("def"));

    const auto count_budget = std::make_shared<MappedReadLimiter>(1);
    PosixFileSystem first_file_system(count_budget);
    PosixFileSystem second_file_system(count_budget);
    auto first = first_file_system.OpenRandomAccess(first_path, 3);
    ASSERT_TRUE(first.has_value());
    EXPECT_TRUE((*first)->TryReadView(0, 3).has_value());
    auto count_fallback = second_file_system.OpenRandomAccess(second_path, 3);
    ASSERT_TRUE(count_fallback.has_value());
    EXPECT_FALSE((*count_fallback)->TryReadView(0, 3).has_value());
    first->reset();
    auto after_count_release = second_file_system.OpenRandomAccess(second_path, 3);
    ASSERT_TRUE(after_count_release.has_value());
    EXPECT_TRUE((*after_count_release)->TryReadView(0, 3).has_value());

    EXPECT_THROW(static_cast<void>(
                     std::make_shared<MappedReadLimiter>(std::numeric_limits<std::size_t>::max())),
                 std::bad_array_new_length);
}

TEST(PosixFileSystemTest, MmapFallsBackForEmptyAndMismatchedFiles) {
    TemporaryDirectory directory;
    PosixFileSystem file_system(std::make_shared<MappedReadLimiter>(4));
    const auto empty_path = directory.path() / "empty";
    const auto changed_path = directory.path() / "changed";
    WriteFixture(empty_path, {});
    WriteFixture(changed_path, AsBytes("abcdef"));

    auto empty = file_system.OpenRandomAccess(empty_path, 0);
    ASSERT_TRUE(empty.has_value());
    EXPECT_FALSE((*empty)->TryReadView(0, 0).has_value());

    for (const std::uint64_t expected_size : {5U, 7U}) {
        auto changed = file_system.OpenRandomAccess(changed_path, expected_size);
        ASSERT_TRUE(changed.has_value());
        EXPECT_FALSE((*changed)->TryReadView(0, 1).has_value());
    }
    auto missing_hint = file_system.OpenRandomAccess(changed_path);
    ASSERT_TRUE(missing_hint.has_value());
    EXPECT_FALSE((*missing_hint)->TryReadView(0, 1).has_value());
}

TEST(PosixFileSystemTest, MappedFileRemainsReadableAfterUnlink) {
    TemporaryDirectory directory;
    PosixFileSystem file_system(std::make_shared<MappedReadLimiter>(1));
    const auto path = directory.path() / "unlinked";
    WriteFixture(path, AsBytes("mapped contents"));
    auto opened = file_system.OpenRandomAccess(path, 15);
    ASSERT_TRUE(opened.has_value());
    ASSERT_TRUE((*opened)->TryReadView(0, 15).has_value());

    ASSERT_TRUE(file_system.RemoveFile(path).has_value());
    const std::optional<ByteView> view = (*opened)->TryReadView(0, 15);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(AsStringView(*view), "mapped contents");
}

TEST(PosixFileSystemTest, MappingGuardsKeepCopiedReadersAliveWithoutConsumingTheOnlySlot) {
    TemporaryDirectory directory;
    const auto path = directory.path() / "guarded";
    WriteFixture(path, AsBytes("abcdef"));
    const auto budget = std::make_shared<MappedReadLimiter>(1);
    PosixFileSystem file_system(budget);
    const std::array<std::optional<std::uint64_t>, 4> hints{std::nullopt, 0, 5, 7};
    std::vector<std::unique_ptr<RandomAccessFile>> copies;
    for (const auto hint : hints) {
        auto opened = file_system.OpenRandomAccess(path, hint);
        ASSERT_TRUE(opened.has_value());
        EXPECT_FALSE((*opened)->TryReadView(0, 6).has_value());
        std::array<std::byte, 6> bytes{};
        const auto read = (*opened)->Read(0, bytes);
        ASSERT_TRUE(read.has_value());
        EXPECT_EQ(*read, bytes.size());
        EXPECT_EQ(AsStringView(bytes), "abcdef");
        copies.push_back(std::move(*opened));
    }
    auto occupying = file_system.OpenRandomAccess(path, 6);
    ASSERT_TRUE(occupying.has_value());
    ASSERT_TRUE((*occupying)->TryReadView(0, 6).has_value());
    auto exhausted = file_system.OpenRandomAccess(path, 6);
    ASSERT_TRUE(exhausted.has_value());
    EXPECT_FALSE((*exhausted)->TryReadView(0, 6).has_value());
    occupying->reset();
    std::array<std::byte, 6> bytes{};
    const auto read = (*exhausted)->Read(0, bytes);
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(*read, bytes.size());
    EXPECT_EQ(AsStringView(bytes), "abcdef");
    EXPECT_FALSE((*exhausted)->TryReadView(0, 6).has_value());
    auto reused = file_system.OpenRandomAccess(path, 6);
    ASSERT_TRUE(reused.has_value());
    const auto view = (*reused)->TryReadView(0, 6);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(AsStringView(*view), "abcdef");
    EXPECT_EQ(copies.size(), hints.size());
}

TEST(PosixFileSystemTest, CopiedAndMappedOwnersOutliveTheirOriginatingFilesystem) {
    TemporaryDirectory directory;
    const auto path = directory.path() / "retained";
    WriteFixture(path, AsBytes("retained bytes"));
    const auto budget = std::make_shared<MappedReadLimiter>(1);
    std::unique_ptr<RandomAccessFile> mapped;
    std::unique_ptr<RandomAccessFile> copied;
    {
        PosixFileSystem file_system(budget);
        auto first = file_system.OpenRandomAccess(path, 14);
        ASSERT_TRUE(first.has_value());
        mapped = std::move(*first);
        auto fallback = file_system.OpenRandomAccess(path, 14);
        ASSERT_TRUE(fallback.has_value());
        copied = std::move(*fallback);
        EXPECT_FALSE(copied->TryReadView(0, 14).has_value());
    }
    const auto view = mapped->TryReadView(0, 14);
    ASSERT_TRUE(view.has_value());
    ASSERT_TRUE(std::filesystem::remove(path));
    EXPECT_EQ(AsStringView(*view), "retained bytes");
    std::array<std::byte, 14> output{};
    const auto read = copied->Read(0, output);
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(*read, output.size());
    EXPECT_EQ(AsStringView(output), "retained bytes");

    WriteFixture(path, AsBytes("replacement"));
    PosixFileSystem later(budget);
    auto while_retained = later.OpenRandomAccess(path, 11);
    ASSERT_TRUE(while_retained.has_value());
    EXPECT_FALSE((*while_retained)->TryReadView(0, 11).has_value());
    mapped.reset();
    auto reused = later.OpenRandomAccess(path, 11);
    ASSERT_TRUE(reused.has_value());
    const auto replacement = (*reused)->TryReadView(0, 11);
    ASSERT_TRUE(replacement.has_value());
    EXPECT_EQ(AsStringView(*replacement), "replacement");
}

TEST(PosixFileSystemTest, BuffersFlushesSyncsAndAppendsWrites) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto path = directory.path() / "writable";
    WriteFixture(path, AsBytes("old contents"));
    auto writable = file_system.OpenWritable(path);
    ASSERT_TRUE(writable.has_value());
    EXPECT_TRUE(ReadFixture(path).empty());

    ASSERT_TRUE((*writable)->Append({}));
    ASSERT_TRUE((*writable)->Append(AsBytes("abc")));
    EXPECT_TRUE(ReadFixture(path).empty());
    ASSERT_TRUE((*writable)->Flush());
    EXPECT_EQ(AsStringView(ReadFixture(path)), "abc");

    const std::vector<std::byte> large = Pattern(70'000);
    ASSERT_TRUE((*writable)->Append(large));
    const std::vector<std::byte> exact = Pattern(64U * 1'024U);
    ASSERT_TRUE((*writable)->Flush());
    ASSERT_TRUE((*writable)->Append(exact));
    const std::vector<std::byte> huge = Pattern(140'000);
    ASSERT_TRUE((*writable)->Append(huge));
    ASSERT_TRUE((*writable)->Sync());
    ASSERT_TRUE((*writable)->Close());
    EXPECT_TRUE((*writable)->Close().has_value());

    const Status append_after_close = (*writable)->Append(AsBytes("late"));
    ASSERT_FALSE(append_after_close.has_value());
    EXPECT_EQ(append_after_close.error().code(), ErrorCode::InvalidArgument);
    const Status flush_after_close = (*writable)->Flush();
    ASSERT_FALSE(flush_after_close.has_value());
    EXPECT_EQ(flush_after_close.error().code(), ErrorCode::InvalidArgument);
    const Status sync_after_close = (*writable)->Sync();
    ASSERT_FALSE(sync_after_close.has_value());
    EXPECT_EQ(sync_after_close.error().code(), ErrorCode::InvalidArgument);

    std::vector<std::byte> expected = {std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    expected.insert(expected.end(), large.begin(), large.end());
    expected.insert(expected.end(), exact.begin(), exact.end());
    expected.insert(expected.end(), huge.begin(), huge.end());
    EXPECT_EQ(ReadFixture(path), expected);

    auto appendable = file_system.OpenAppendable(path);
    ASSERT_TRUE(appendable.has_value());
    ASSERT_TRUE((*appendable)->Append(AsBytes("tail")));
    ASSERT_TRUE((*appendable)->Sync());
    ASSERT_TRUE((*appendable)->Close());
    expected.insert(expected.end(),
                    {std::byte{'t'}, std::byte{'a'}, std::byte{'i'}, std::byte{'l'}});
    EXPECT_EQ(ReadFixture(path), expected);
}

TEST(PosixFileSystemTest, WritableDestructorPerformsBestEffortClose) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto path = directory.path() / "destructor-close";

    {
        auto writable = file_system.OpenWritable(path);
        ASSERT_TRUE(writable.has_value());
        ASSERT_TRUE((*writable)->Append(AsBytes("persisted to kernel")));
    }

    EXPECT_EQ(AsStringView(ReadFixture(path)), "persisted to kernel");
}

#if defined(__linux__)
TEST(PosixFileSystemTest, WritableFileRetainsItsFirstIoError) {
    PosixFileSystem file_system;
    auto writable = file_system.OpenAppendable("/dev/full");
    ASSERT_TRUE(writable.has_value());
    ASSERT_TRUE((*writable)->Append(AsBytes("buffered")));

    const Status flush = (*writable)->Flush();
    ASSERT_FALSE(flush.has_value());
    EXPECT_EQ(flush.error().code(), ErrorCode::Io);
    const auto expect_sticky = [&](const Status& status) {
        ASSERT_FALSE(status.has_value());
        EXPECT_EQ(status.error().code(), flush.error().code());
        EXPECT_EQ(status.error().message(), flush.error().message());
        EXPECT_EQ(std::string_view(status.error().location().file_name()),
                  std::string_view(flush.error().location().file_name()));
        EXPECT_EQ(std::string_view(status.error().location().function_name()),
                  std::string_view(flush.error().location().function_name()));
        EXPECT_EQ(status.error().location().line(), flush.error().location().line());
        EXPECT_EQ(status.error().location().column(), flush.error().location().column());
    };

    const Status append = (*writable)->Append(AsBytes("later"));
    expect_sticky(append);

    const Status sync = (*writable)->Sync();
    expect_sticky(sync);

    const Status close = (*writable)->Close();
    expect_sticky(close);

    const std::string_view sticky_file = flush.error().location().file_name();
    const std::string_view sticky_function = flush.error().location().function_name();
    const auto expect_closed = [&](const Status& status, std::string_view message,
                                   std::string_view function) {
        ASSERT_FALSE(status.has_value());
        EXPECT_EQ(status.error().code(), ErrorCode::InvalidArgument);
        EXPECT_EQ(status.error().message(), message);
        EXPECT_TRUE(std::string_view(status.error().location().file_name())
                        .ends_with("buffered_writable_file.h"));
        EXPECT_NE(std::string_view(status.error().location().function_name()).find(function),
                  std::string_view::npos);
    };
    expect_closed((*writable)->Append(AsBytes("after close")), "append called after file close",
                  "Append");
    expect_closed((*writable)->Flush(), "flush called after file close", "Flush");
    expect_closed((*writable)->Sync(), "sync called after file close", "Sync");

    const Status repeated_close = (*writable)->Close();
    expect_sticky(repeated_close);
    EXPECT_EQ(std::string_view(repeated_close.error().location().file_name()), sticky_file);
    EXPECT_EQ(std::string_view(repeated_close.error().location().function_name()), sticky_function);
}

TEST(PosixFileSystemTest, WritableAppendReportsBufferedFlushFailure) {
    PosixFileSystem file_system;
    auto writable = file_system.OpenAppendable("/dev/full");
    ASSERT_TRUE(writable.has_value());
    const std::vector<std::byte> data = Pattern(70'000);

    const Status status = (*writable)->Append(data);

    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error().code(), ErrorCode::Io);
}

TEST(PosixFileSystemTest, WritableSyncReportsDeviceFailure) {
    PosixFileSystem file_system;
    auto writable = file_system.OpenAppendable("/dev/full");
    ASSERT_TRUE(writable.has_value());

    const Status status = (*writable)->Sync();

    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error().code(), ErrorCode::Io);
}

TEST(PosixFileSystemTest, WritableDestructorIgnoresBestEffortWriteFailure) {
    PosixFileSystem file_system;
    auto writable = file_system.OpenAppendable("/dev/full");
    ASSERT_TRUE(writable.has_value());
    ASSERT_TRUE((*writable)->Append(AsBytes("buffered")));
}

TEST(PosixFileSystemTest, DirectorySyncReportsFailureAfterClosingDescriptor) {
    PosixFileSystem file_system;
    const std::size_t descriptors_before = OpenDescriptorCount();

    const Status status = file_system.SyncDirectory("/proc/self/fd");

    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error().code(), ErrorCode::Io);
    EXPECT_TRUE(status.error().message().starts_with("sync '/proc/self/fd':"));
    EXPECT_EQ(OpenDescriptorCount(), descriptors_before);
}
#endif

TEST(PosixFileSystemTest, SupportsNamespaceOperationsAndExplicitDirectorySync) {
    TemporaryDirectory root;
    PosixFileSystem file_system;
    const auto directory = root.path() / "db";
    ASSERT_TRUE(file_system.CreateDir(directory));
    ASSERT_TRUE(file_system.CreateDir(directory));

    const auto source = directory / "source";
    const auto destination = directory / "destination";
    WriteFixture(source, AsBytes("source-data"));
    WriteFixture(destination, AsBytes("old-data"));

    const auto exists = file_system.FileExists(source);
    ASSERT_TRUE(exists.has_value());
    EXPECT_TRUE(*exists);
    const auto missing = file_system.FileExists(directory / "missing");
    ASSERT_TRUE(missing.has_value());
    EXPECT_FALSE(*missing);

    const auto size = file_system.FileSize(source);
    ASSERT_TRUE(size.has_value());
    EXPECT_EQ(*size, 11U);

    const auto children = file_system.ListDirectory(directory);
    ASSERT_TRUE(children.has_value());
    const std::set<std::filesystem::path> names(children->begin(), children->end());
    EXPECT_EQ(names, (std::set<std::filesystem::path>{"destination", "source"}));

    ASSERT_TRUE(file_system.RenameFile(source, destination));
    EXPECT_EQ(AsStringView(ReadFixture(destination)), "source-data");
    ASSERT_TRUE(file_system.SyncDirectory(directory));

    const Status non_empty = file_system.RemoveDir(directory);
    EXPECT_FALSE(non_empty.has_value());
    ASSERT_TRUE(file_system.RemoveFile(destination));
    ASSERT_TRUE(file_system.SyncDirectory(directory));
    ASSERT_TRUE(file_system.RemoveDir(directory));
}

TEST(PosixFileSystemTest, RejectsCreateDirectoryOverExistingFile) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto path = directory.path() / "file";
    WriteFixture(path, {});

    const Status status = file_system.CreateDir(path);

    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error().code(), ErrorCode::InvalidArgument);
    EXPECT_EQ(status.error().message(),
              "directory path exists and is not a directory: '" + path.native() + "'");
    EXPECT_TRUE(
        std::string_view(status.error().location().file_name()).ends_with("posix_file_system.cc"));
    EXPECT_NE(std::string_view(status.error().location().function_name())
                  .find("PosixFileSystem::CreateDir"),
              std::string_view::npos);
}

TEST(PosixFileSystemTest, ReportsExistingDirectoryInspectionFailure) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto path = directory.path() / "dangling";
    ASSERT_EQ(::symlink((directory.path() / "missing").c_str(), path.c_str()), 0);

    const Status status = file_system.CreateDir(path);

    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error().code(), ErrorCode::NotFound);
    EXPECT_TRUE(
        status.error().message().starts_with("stat existing directory '" + path.native() + "':"));
}

TEST(PosixFileSystemTest, DirectoryTraversalOwnsNativeChildNamesAndOmitsOnlyDotEntries) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    std::set<std::filesystem::path> expected{"file", ".hidden", "with space", "subdir", "alias"};
    for (const auto& name : {"file", ".hidden", "with space"}) {
        WriteFixture(directory.path() / name, AsBytes("content"));
    }
#if defined(__linux__)
    const std::filesystem::path raw_name{std::string("raw-\xff", 5)};
    WriteFixture(directory.path() / raw_name, AsBytes("raw"));
    expected.insert(raw_name);
#endif
    ASSERT_TRUE(std::filesystem::create_directory(directory.path() / "subdir"));
    std::filesystem::create_symlink("file", directory.path() / "alias");
    auto retained = file_system.ListDirectory(directory.path());
    ASSERT_TRUE(retained.has_value());
    const std::set<std::filesystem::path> retained_names(retained->begin(), retained->end());
    EXPECT_EQ(retained_names, expected);
    EXPECT_EQ(retained->size(), expected.size());
    for (int repeat = 0; repeat < 128; ++repeat) {
        const auto children = file_system.ListDirectory(directory.path());
        ASSERT_TRUE(children.has_value());
        EXPECT_EQ(std::set<std::filesystem::path>(children->begin(), children->end()), expected);
        EXPECT_EQ(children->size(), expected.size());
    }
    EXPECT_EQ(std::set<std::filesystem::path>(retained->begin(), retained->end()), retained_names);
    for (const auto& invalid : {directory.path() / "absent", directory.path() / "file"}) {
        const auto failed = file_system.ListDirectory(invalid);
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::NotFound);
        EXPECT_TRUE(
            failed.error().message().starts_with("open directory '" + invalid.native() + "'"));
    }
    EXPECT_EQ(file_system.ListDirectory({}).error().code(), ErrorCode::InvalidArgument);
}

TEST(PosixFileSystemTest, ReportsMissingPaths) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto missing = directory.path() / "missing";

    const auto sequential = file_system.OpenSequential(missing);
    ASSERT_FALSE(sequential.has_value());
    EXPECT_EQ(sequential.error().code(), ErrorCode::NotFound);
    const auto random = file_system.OpenRandomAccess(missing, 1);
    ASSERT_FALSE(random.has_value());
    EXPECT_EQ(random.error().code(), ErrorCode::NotFound);

    const auto size = file_system.FileSize(missing);
    ASSERT_FALSE(size.has_value());
    EXPECT_EQ(size.error().code(), ErrorCode::NotFound);

    const auto children = file_system.ListDirectory(missing);
    ASSERT_FALSE(children.has_value());
    EXPECT_EQ(children.error().code(), ErrorCode::NotFound);
}

TEST(PosixFileSystemTest, ReportsDeterministicNamespaceFailures) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto missing_parent = directory.path() / "missing";
    const auto missing = missing_parent / "entry";
    const auto expect_not_found = [](const auto& result) {
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), ErrorCode::NotFound);
    };

    expect_not_found(file_system.OpenWritable(missing));
    expect_not_found(file_system.OpenAppendable(missing));
    expect_not_found(file_system.CreateDir(missing));
    expect_not_found(file_system.RemoveFile(missing));
    expect_not_found(file_system.RenameFile(missing, directory.path() / "destination"));
    expect_not_found(file_system.SyncDirectory(missing_parent));
    expect_not_found(file_system.LockFile(missing));
    expect_not_found(file_system.LockFile(missing));

    const long maximum_name = ::pathconf(directory.path().c_str(), _PC_NAME_MAX);
    ASSERT_GT(maximum_name, 0);
    const auto too_long =
        directory.path() / std::string(static_cast<std::size_t>(maximum_name) + 1U, 'x');
    const auto exists = file_system.FileExists(too_long);
    ASSERT_FALSE(exists.has_value());
    EXPECT_EQ(exists.error().code(), ErrorCode::Io);
}

TEST(PosixFileSystemTest, PreventsDuplicateProcessLocksWithoutDroppingKernelLock) {
    TemporaryDirectory directory;
    PosixFileSystem first_file_system;
    PosixFileSystem second_file_system;
    const auto lock_path = directory.path() / "LOCK";
#if defined(__linux__)
    const std::size_t descriptors_before = OpenDescriptorCount();
#endif

    auto first = first_file_system.LockFile(lock_path);
    ASSERT_TRUE(first.has_value());

    const auto duplicate = second_file_system.LockFile(directory.path() / "." / "LOCK");
    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error().code(), ErrorCode::Busy);
    EXPECT_TRUE(ChildSeesKernelLock(lock_path));

    first->reset();
    EXPECT_TRUE(ChildCanAcquireKernelLock(lock_path));
#if defined(__linux__)
    EXPECT_EQ(OpenDescriptorCount(), descriptors_before);
#endif
    auto acquired_after_release = second_file_system.LockFile(lock_path);
    EXPECT_TRUE(acquired_after_release.has_value());
}

TEST(PosixFileSystemTest, ReportsKernelLocksHeldByAnotherProcess) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto lock_path = directory.path() / "LOCK";
    WriteFixture(lock_path, {});

    std::array<int, 2> ready_pipe{};
    std::array<int, 2> release_pipe{};
    ASSERT_EQ(::pipe(ready_pipe.data()), 0);
    ASSERT_EQ(::pipe(release_pipe.data()), 0);

    const pid_t child = ::fork();
    ASSERT_NE(child, -1);
    if (child == 0) {
        ::close(ready_pipe[0]);
        ::close(release_pipe[1]);
        const int descriptor = ::open(lock_path.c_str(), O_RDWR);
        if (descriptor < 0) {
            ::_exit(2);
        }
        struct flock lock{};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        if (::fcntl(descriptor, F_SETLK, &lock) == -1) {
            ::_exit(3);
        }
        const char ready = '1';
        if (::write(ready_pipe[1], &ready, 1) != 1) {
            ::_exit(4);
        }
        char release = 0;
        if (::read(release_pipe[0], &release, 1) != 1) {
            ::_exit(5);
        }
        ::close(descriptor);
        ::_exit(0);
    }

    ::close(ready_pipe[1]);
    ::close(release_pipe[0]);
    char ready = 0;
    const ssize_t ready_size = ::read(ready_pipe[0], &ready, 1);
    bool reported_busy = false;
    if (ready_size == 1 && ready == '1') {
        const auto blocked = file_system.LockFile(lock_path);
        reported_busy = !blocked.has_value() && blocked.error().code() == ErrorCode::Busy;
    }
    ssize_t release_size = -1;
    if (ready_size == 1) {
        const char release = '1';
        release_size = ::write(release_pipe[1], &release, 1);
    }
    ::close(ready_pipe[0]);
    ::close(release_pipe[1]);
    int status = 0;
    const pid_t waited = ::waitpid(child, &status, 0);

    ASSERT_EQ(ready_size, 1);
    ASSERT_EQ(ready, '1');
    ASSERT_EQ(release_size, 1);
    ASSERT_EQ(waited, child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    EXPECT_TRUE(reported_busy);

    auto acquired = file_system.LockFile(lock_path);
    EXPECT_TRUE(acquired.has_value());
}

TEST(PosixFileSystemTest, TreatsSymlinkedDatabasePathsAsOneProcessLock) {
    TemporaryDirectory root;
    PosixFileSystem first_file_system;
    PosixFileSystem second_file_system;
    const auto real_directory = root.path() / "real-db";
    const auto alias_directory = root.path() / "alias-db";
    ASSERT_TRUE(first_file_system.CreateDir(real_directory));
    ASSERT_EQ(::symlink(real_directory.c_str(), alias_directory.c_str()), 0);

    auto first = first_file_system.LockFile(real_directory / "LOCK");
    ASSERT_TRUE(first.has_value());
    const auto duplicate = second_file_system.LockFile(alias_directory / "LOCK");

    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error().code(), ErrorCode::Busy);
}

TEST(PosixFileSystemTest, ReleasesDescriptorsThroughRaii) {
    TemporaryDirectory directory;
    PosixFileSystem file_system;
    const auto path = directory.path() / "many-opens";
    WriteFixture(path, AsBytes("x"));

    for (int iteration = 0; iteration < 1'024; ++iteration) {
        auto file = file_system.OpenSequential(path);
        ASSERT_TRUE(file.has_value()) << iteration;
    }
}

}  // namespace
}  // namespace modern_leveldb
