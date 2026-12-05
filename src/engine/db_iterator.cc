#include "engine/db_iterator.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "base/coding_internal.h"

namespace modern_leveldb {
namespace {

ByteView UserKey(ByteView internal_key) noexcept {
    return internal_key.first(internal_key.size() - InternalKeyTrailerSize);
}

void Assign(std::vector<std::byte>& destination, ByteView source) {
    destination.assign(source.begin(), source.end());
}

void Assign(std::string& destination, ByteView source) { destination.assign(AsStringView(source)); }

}  // namespace

DbIterator::DbIterator(std::unique_ptr<InternalIterator> internal,
                       const Comparator& user_comparator, SequenceNumber sequence,
                       ReadSampling sampling, std::optional<std::vector<std::byte>> lower_bound,
                       std::optional<std::vector<std::byte>> upper_bound,
                       const PrefixExtractor* prefix_extractor,
                       RangeDeletionProbe range_del_probe) noexcept
    : internal_(std::move(internal)),
      user_comparator_(&user_comparator),
      sequence_(sequence),
      lower_bound_(std::move(lower_bound)),
      upper_bound_(std::move(upper_bound)),
      prefix_extractor_(prefix_extractor),
      sampling_(std::move(sampling)),
      range_del_probe_(std::move(range_del_probe)) {
    if (lower_bound_.has_value() && upper_bound_.has_value() &&
        user_comparator_->Compare(*lower_bound_, *upper_bound_) >= 0) {
        empty_range_ = true;
    }
}

bool DbIterator::BeforeLower(ByteView user_key) const noexcept {
    return lower_bound_.has_value() && user_comparator_->Compare(user_key, *lower_bound_) < 0;
}

bool DbIterator::AtOrPastUpper(ByteView user_key) const noexcept {
    return upper_bound_.has_value() && user_comparator_->Compare(user_key, *upper_bound_) >= 0;
}

bool DbIterator::MatchesActivePrefix(ByteView user_key) const noexcept {
    if (!has_active_prefix_) {
        return true;
    }
    return prefix_extractor_->InDomain(user_key) &&
           std::ranges::equal(prefix_extractor_->Transform(user_key), active_prefix_);
}

void DbIterator::CountRead(ByteView key, ByteView value) {
    if (!sampling_.sample) {
        return;
    }
    const std::uint64_t bytes = key.size() + value.size();
    if (!bytes_until_sample_.has_value()) {
        bytes_until_sample_ = sampling_.next_period();
    }
    while (*bytes_until_sample_ < bytes) {
        *bytes_until_sample_ += sampling_.next_period();
        sampling_.sample(key);
    }
    *bytes_until_sample_ -= bytes;
}

ByteView DbIterator::key() const noexcept {
    if (forward_) {
        return UserKey(internal_->key());
    }
    return AsBytes(saved_key_);
}

ByteView DbIterator::value() const noexcept {
    if (forward_) {
        return internal_->value();
    }
    return saved_value_;
}

Status DbIterator::SeekToFirst() {
    valid_ = false;
    forward_ = true;
    saved_value_.clear();
    has_active_prefix_ = false;
    if (empty_range_) {
        return {};
    }
    if (lower_bound_.has_value()) {
        return SeekInternal(*lower_bound_, false);
    }
    const Status moved = internal_->SeekToFirst();
    if (!moved.has_value()) {
        return Fail(moved.error());
    }
    return FindNextUserEntry(false);
}

Status DbIterator::SeekToLast() {
    valid_ = false;
    forward_ = false;
    saved_value_.clear();
    has_active_prefix_ = false;
    if (empty_range_) {
        forward_ = true;
        return {};
    }
    Status moved;
    if (upper_bound_.has_value()) {
        Assign(saved_key_, *upper_bound_);
        std::array<std::byte, InternalKeyTrailerSize> trailer;
        EncodeFixedTrusted(std::span(trailer),
                           PackInternalKeyTrailer(MaxSequenceNumber, SeekValueKind));
        saved_key_.append(AsStringView(trailer));
        moved = internal_->Seek(AsBytes(saved_key_));
        if (!moved.has_value()) {
            return Fail(moved.error());
        }
        if (internal_->valid()) {
            moved = internal_->Prev();
        } else {
            moved = internal_->SeekToLast();
        }
    } else {
        moved = internal_->SeekToLast();
    }
    if (!moved.has_value()) {
        return Fail(moved.error());
    }
    return FindPrevUserEntry();
}

Status DbIterator::SeekInternal(ByteView target, bool use_active_prefix) {
    // The newest entry of the user key that the sequence sees sorts first.
    Assign(saved_key_, target);
    std::array<std::byte, InternalKeyTrailerSize> trailer;
    EncodeFixedTrusted(std::span(trailer), PackInternalKeyTrailer(sequence_, SeekValueKind));
    saved_key_.append(AsStringView(trailer));
    const Status moved = use_active_prefix
                             ? internal_->SeekPrefix(AsBytes(saved_key_), active_prefix_)
                             : internal_->Seek(AsBytes(saved_key_));
    if (!moved.has_value()) {
        return Fail(moved.error());
    }
    return FindNextUserEntry(false);
}

Status DbIterator::Seek(const ByteView& user_key) {
    valid_ = false;
    forward_ = true;
    saved_value_.clear();
    has_active_prefix_ = false;
    if (empty_range_ || AtOrPastUpper(user_key)) {
        return {};
    }
    const bool before_lower = BeforeLower(user_key);
    if (prefix_extractor_ != nullptr && prefix_extractor_->InDomain(user_key)) {
        const ByteView prefix = prefix_extractor_->Transform(user_key);
        if (before_lower &&
            (!prefix_extractor_->InDomain(*lower_bound_) ||
             !std::ranges::equal(prefix_extractor_->Transform(*lower_bound_), prefix))) {
            return {};
        }
        active_prefix_.assign(prefix.begin(), prefix.end());
        has_active_prefix_ = true;
    }
    const ByteView target = before_lower ? ByteView(*lower_bound_) : user_key;
    return SeekInternal(target, has_active_prefix_);
}

Status DbIterator::Next() {
    valid_ = false;
    Status moved = AdvanceForNext();
    if (!moved.has_value()) {
        return Fail(std::move(moved).error());
    }
    return FindNextUserEntry(true);
}

Status DbIterator::AdvanceForNext() {
    if (forward_) {
        Assign(saved_key_, UserKey(internal_->key()));
        const Status moved = internal_->Next();
        if (!moved.has_value()) {
            return std::unexpected(moved.error());
        }
    } else {
        // The internal iterator is before the saved key's entries.
        forward_ = true;
        Status moved;
        if (internal_->valid()) {
            moved = internal_->Next();
        } else {
            moved = internal_->SeekToFirst();
        }
        if (!moved.has_value()) {
            return std::unexpected(moved.error());
        }
    }
    return {};
}

Status DbIterator::Prev() {
    valid_ = false;
    if (forward_) {
        Result<bool> positioned = PositionBeforeCurrentUser();
        if (!positioned.has_value()) {
            return Fail(std::move(positioned).error());
        }
        if (!*positioned) {
            return {};
        }
    }
    return FindPrevUserEntry();
}

Result<bool> DbIterator::PositionBeforeCurrentUser() {
    Assign(saved_key_, UserKey(internal_->key()));
    while (true) {
        const Status moved = internal_->Prev();
        if (!moved.has_value()) {
            return std::unexpected(moved.error());
        }
        if (!internal_->valid()) {
            valid_ = false;
            saved_key_.clear();
            saved_value_.clear();
            return false;
        }
        const Result<InternalKeyView> parsed = ParseInternalKey(internal_->key());
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        if (user_comparator_->Compare(parsed->user_key, AsBytes(saved_key_)) < 0) {
            break;
        }
    }
    forward_ = false;
    return true;
}

Result<bool> DbIterator::IsCoveredByRangeDeletion(const InternalKeyView& entry) {
    if (!range_del_probe_) {
        return false;
    }
    const Result<SequenceNumber> tomb_seq = range_del_probe_(entry.user_key);
    if (!tomb_seq.has_value()) {
        return std::unexpected(tomb_seq.error());
    }
    return *tomb_seq > entry.sequence;
}

// While skipping, saved_key_ holds the user key whose entries are skipped.
Status DbIterator::FindNextUserEntry(bool skipping) {
    while (internal_->valid()) {
        const Result<InternalKeyView> parsed = ParseInternalKey(internal_->key());
        if (!parsed.has_value()) {
            return Fail(parsed.error());
        }
        if (AtOrPastUpper(parsed->user_key) || !MatchesActivePrefix(parsed->user_key)) {
            break;
        }
        CountRead(internal_->key(), internal_->value());
        const Result<bool> found = ConsiderNextEntry(*parsed, skipping);
        if (!found.has_value()) {
            return Fail(found.error());
        }
        if (*found) {
            return {};
        }
        const Status moved = internal_->Next();
        if (!moved.has_value()) {
            return Fail(moved.error());
        }
    }
    valid_ = false;
    saved_key_.clear();
    return {};
}

Result<bool> DbIterator::ConsiderNextEntry(const InternalKeyView& entry, bool& skipping) {
    if (entry.sequence <= sequence_) {
        if (entry.kind == ValueKind::Deletion) {
            Assign(saved_key_, entry.user_key);
            skipping = true;
        } else if (!skipping ||
                   user_comparator_->Compare(entry.user_key, AsBytes(saved_key_)) > 0) {
            const Result<bool> covered = IsCoveredByRangeDeletion(entry);
            if (!covered.has_value()) {
                return std::unexpected(covered.error());
            }
            if (*covered) {
                Assign(saved_key_, entry.user_key);
                skipping = true;
                return false;
            }
            valid_ = true;
            saved_key_.clear();
            return true;
        }
    }
    return false;
}

// Walks back over the entries of each user key, keeping the newest visible
// one, until an earlier user key has a visible entry.
Status DbIterator::FindPrevUserEntry() {
    ValueKind kind = ValueKind::Deletion;
    while (internal_->valid()) {
        const Result<InternalKeyView> parsed = ParseInternalKey(internal_->key());
        if (!parsed.has_value()) {
            return Fail(parsed.error());
        }
        if (BeforeLower(parsed->user_key) || !MatchesActivePrefix(parsed->user_key)) {
            break;
        }
        CountRead(internal_->key(), internal_->value());
        const Result<bool> done = ConsiderPreviousEntry(*parsed, kind);
        if (!done.has_value()) {
            return Fail(done.error());
        }
        if (*done) {
            break;
        }
        const Status moved = internal_->Prev();
        if (!moved.has_value()) {
            return Fail(moved.error());
        }
    }
    FinishReverseScan(kind);
    return {};
}

Result<bool> DbIterator::ConsiderPreviousEntry(const InternalKeyView& entry, ValueKind& kind) {
    if (entry.sequence <= sequence_) {
        if (kind != ValueKind::Deletion &&
            user_comparator_->Compare(entry.user_key, AsBytes(saved_key_)) < 0) {
            return true;
        }
        ValueKind effective_kind = entry.kind;
        if (effective_kind != ValueKind::Deletion) {
            const Result<bool> covered = IsCoveredByRangeDeletion(entry);
            if (!covered.has_value()) {
                return std::unexpected(covered.error());
            }
            if (*covered) {
                effective_kind = ValueKind::Deletion;
            }
        }
        kind = effective_kind;
        if (kind == ValueKind::Deletion) {
            saved_key_.clear();
            saved_value_.clear();
        } else {
            Assign(saved_key_, entry.user_key);
            Assign(saved_value_, internal_->value());
        }
    }
    return false;
}

void DbIterator::FinishReverseScan(ValueKind kind) {
    if (kind == ValueKind::Deletion) {
        valid_ = false;
        forward_ = true;
        saved_key_.clear();
        saved_value_.clear();
        return;
    }
    valid_ = true;
}

Status DbIterator::Fail(Error error) {
    valid_ = false;
    forward_ = true;
    saved_key_.clear();
    saved_value_.clear();
    return std::unexpected(std::move(error));
}

}  // namespace modern_leveldb
