#include "engine/seek_statistics.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <random>

namespace modern_leveldb {

std::function<std::uint64_t()> ReadSamplingPeriods(std::uint32_t seed) {
    // A 31-bit Park-Miller generator gives reproducible sampling for a fixed seed.
    return [random = std::minstd_rand0(seed & 0x7fffffffU)]() mutable -> std::uint64_t {
        return random() % (2 * ReadBytesPeriod);
    };
}

bool SeekStatistics::Charge(const Version& version, const Version& current,
                            const SeekCharge& charge) {
    const FileMetadata& file = **charge.file;
    static_cast<void>(file.allowed_seeks.Decrement());
    return RecordDepleted(version, current, charge);
}

bool SeekStatistics::RecordDepleted(const Version& version, const Version& current,
                                    const SeekCharge& charge) {
    const FileMetadata& file = **charge.file;
    if (!ShouldRecord(version, current, file)) {
        return false;
    }
    recorded_ = Recorded{
        .version = &current,
        .level = charge.level,
        .file = charge.file,
    };
    has_recorded_.store(true, std::memory_order_release);
    return true;
}

bool SeekStatistics::ShouldRecord(const Version& version, const Version& current,
                                  const FileMetadata& file) const noexcept {
    if (file.allowed_seeks.Load() > 0) {
        return false;
    }
    if (&version != &current) {
        return false;
    }
    return !IsRecordedFor(current);
}

bool SeekStatistics::HasFileToCompact(const Version& current) const noexcept {
    return IsRecordedFor(current);
}

std::optional<SeekCompaction> SeekStatistics::FileToCompact(const Version& current) const {
    if (!IsRecordedFor(current)) {
        return std::nullopt;
    }
    return SeekCompaction{
        .level = recorded_->level,
        .file = *recorded_->file,
    };
}

void SeekStatistics::Retain(const Version& current) {
    if (!IsRecordedFor(current)) {
        recorded_.reset();
        has_recorded_.store(false, std::memory_order_release);
    }
}

bool SeekStatistics::IsRecordedFor(const Version& version) const noexcept {
    return recorded_.has_value() && recorded_->version == &version;
}

}  // namespace modern_leveldb
