#include "format/range_tombstone.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"

namespace modern_leveldb {

FragmentedRangeTombstoneList::FragmentedRangeTombstoneList(
    std::span<const RangeTombstoneView> raw_tombstones, const Comparator& user_comparator)
    : user_comparator_(&user_comparator) {
    Build(raw_tombstones);
}

FragmentedRangeTombstoneList::FragmentedRangeTombstoneList(
    std::span<const RangeTombstone> raw_tombstones, const Comparator& user_comparator)
    : user_comparator_(&user_comparator) {
    std::vector<RangeTombstoneView> views;
    views.reserve(raw_tombstones.size());
    for (const RangeTombstone& t : raw_tombstones) {
        views.push_back({.start = t.start, .end = t.end, .sequence = t.sequence});
    }
    Build(views);
}

void FragmentedRangeTombstoneList::Build(std::span<const RangeTombstoneView> raw_tombstones) {
    std::vector<RangeTombstoneView> valid;
    valid.reserve(raw_tombstones.size());
    std::vector<ByteView> endpoints;
    endpoints.reserve(raw_tombstones.size() * 2U);
    for (const RangeTombstoneView& t : raw_tombstones) {
        if (user_comparator_->Compare(t.start, t.end) < 0) {
            valid.push_back(t);
            endpoints.push_back(t.start);
            endpoints.push_back(t.end);
        }
    }
    if (valid.empty()) {
        return;
    }

    const auto key_less = [this](const ByteView& a, const ByteView& b) noexcept {
        return user_comparator_->Compare(a, b) < 0;
    };
    const auto key_equal = [this](const ByteView& a, const ByteView& b) noexcept {
        return user_comparator_->Compare(a, b) == 0;
    };

    std::ranges::sort(endpoints, key_less);
    const auto dup_endpoints = std::ranges::unique(endpoints, key_equal);
    endpoints.erase(dup_endpoints.begin(), dup_endpoints.end());

    std::ranges::sort(valid, [&](const RangeTombstoneView& a, const RangeTombstoneView& b) {
        const int cmp = user_comparator_->Compare(a.start, b.start);
        return cmp != 0 ? cmp < 0 : a.sequence > b.sequence;
    });

    std::vector<RangeTombstoneView> active;
    std::vector<SequenceNumber> interval_seqs;
    std::size_t next_valid = 0;

    for (std::size_t i = 0; i + 1 < endpoints.size(); ++i) {
        const ByteView seg_start = endpoints[i];
        const ByteView seg_end = endpoints[i + 1];

        while (next_valid < valid.size() &&
               user_comparator_->Compare(valid[next_valid].start, seg_start) <= 0) {
            active.push_back(valid[next_valid]);
            ++next_valid;
        }
        std::erase_if(active, [&](const RangeTombstoneView& t) noexcept {
            return user_comparator_->Compare(t.end, seg_start) <= 0;
        });
        if (active.empty()) {
            continue;
        }

        interval_seqs.clear();
        interval_seqs.reserve(active.size());
        for (const RangeTombstoneView& t : active) {
            interval_seqs.push_back(t.sequence);
        }
        std::ranges::sort(interval_seqs, std::ranges::greater{});
        const auto dup_seqs = std::ranges::unique(interval_seqs);
        interval_seqs.erase(dup_seqs.begin(), dup_seqs.end());

        // Coalesce with the immediately preceding fragment when abutting with identical sequences.
        if (!fragments_.empty()) {
            Fragment& prev = fragments_.back();
            const std::span<const SequenceNumber> prev_seqs(sequences_.data() + prev.seq_offset,
                                                            prev.seq_count);
            if (key_equal(Slice(prev.end_offset, prev.end_size), seg_start) &&
                std::ranges::equal(prev_seqs, interval_seqs)) {
                prev.end_offset = AppendBytes(seg_end);
                prev.end_size = seg_end.size();
                continue;
            }
        }

        const std::size_t start_offset = AppendBytes(seg_start);
        const std::size_t end_offset = AppendBytes(seg_end);
        const std::size_t seq_offset = sequences_.size();
        sequences_.insert(sequences_.end(), interval_seqs.begin(), interval_seqs.end());
        fragments_.push_back({.start_offset = start_offset,
                              .start_size = seg_start.size(),
                              .end_offset = end_offset,
                              .end_size = seg_end.size(),
                              .seq_offset = seq_offset,
                              .seq_count = interval_seqs.size()});
    }
}

std::size_t FragmentedRangeTombstoneList::AppendBytes(ByteView bytes) {
    const std::size_t offset = key_arena_.size();
    key_arena_.insert(key_arena_.end(), bytes.begin(), bytes.end());
    return offset;
}

ByteView FragmentedRangeTombstoneList::Slice(std::size_t offset, std::size_t size) const noexcept {
    if (size == 0) {
        return {};
    }
    return ByteView(key_arena_.data() + offset, size);
}

ByteView FragmentedRangeTombstoneList::smallest_user_key() const noexcept {
    return fragment_start(0);
}

ByteView FragmentedRangeTombstoneList::largest_user_key() const noexcept {
    return fragment_end(fragments_.size() - 1);
}

ByteView FragmentedRangeTombstoneList::fragment_start(std::size_t index) const noexcept {
    const Fragment& frag = fragments_[index];
    return Slice(frag.start_offset, frag.start_size);
}

ByteView FragmentedRangeTombstoneList::fragment_end(std::size_t index) const noexcept {
    const Fragment& frag = fragments_[index];
    return Slice(frag.end_offset, frag.end_size);
}

std::span<const SequenceNumber> FragmentedRangeTombstoneList::fragment_sequences(
    std::size_t index) const noexcept {
    const Fragment& frag = fragments_[index];
    return {sequences_.data() + frag.seq_offset, frag.seq_count};
}

SequenceNumber FragmentedRangeTombstoneList::MaxCoveringTombstoneSeq(
    const ByteView& user_key, SequenceNumber snapshot) const noexcept {
    if (fragments_.empty()) {
        return 0;
    }
    // First fragment whose exclusive end is strictly greater than user_key.
    const auto found = std::ranges::partition_point(fragments_, [&](const Fragment& frag) noexcept {
        return user_comparator_->Compare(Slice(frag.end_offset, frag.end_size), user_key) <= 0;
    });
    if (found == fragments_.end()) {
        return 0;
    }
    if (user_comparator_->Compare(Slice(found->start_offset, found->start_size), user_key) > 0) {
        return 0;
    }
    // Fragment sequences are sorted strictly descending.
    const std::span<const SequenceNumber> seqs(sequences_.data() + found->seq_offset,
                                               found->seq_count);
    for (const SequenceNumber seq : seqs) {
        if (seq <= snapshot) {
            return seq;
        }
    }
    return 0;
}

std::vector<RangeTombstone> FragmentedRangeTombstoneList::ClipToRange(
    std::optional<ByteView> lower, std::optional<ByteView> upper, SequenceNumber smallest_snapshot,
    bool keep_below_snapshot) const {
    std::vector<RangeTombstone> out;
    for (std::size_t i = 0; i < fragments_.size(); ++i) {
        ByteView start = fragment_start(i);
        ByteView end = fragment_end(i);
        if (lower.has_value() && user_comparator_->Compare(start, *lower) < 0) {
            start = *lower;
        }
        if (upper.has_value() && user_comparator_->Compare(end, *upper) > 0) {
            end = *upper;
        }
        if (user_comparator_->Compare(start, end) >= 0) {
            continue;
        }
        // Keep all sequences > smallest_snapshot (visible to newer snapshots),
        // and at most the newest sequence <= smallest_snapshot if deeper levels
        // may still hold older keys covered by this fragment.
        bool kept_at_or_below = false;
        for (const SequenceNumber seq : fragment_sequences(i)) {
            if (seq > smallest_snapshot) {
                out.push_back({.start = std::vector<std::byte>(start.begin(), start.end()),
                               .end = std::vector<std::byte>(end.begin(), end.end()),
                               .sequence = seq});
            } else if (keep_below_snapshot && !kept_at_or_below) {
                kept_at_or_below = true;
                out.push_back({.start = std::vector<std::byte>(start.begin(), start.end()),
                               .end = std::vector<std::byte>(end.begin(), end.end()),
                               .sequence = seq});
            }
        }
    }
    return out;
}

void RangeDelAggregator::AddTombstones(std::shared_ptr<const FragmentedRangeTombstoneList> list) {
    if (list != nullptr && !list->empty()) {
        lists_.push_back(std::move(list));
    }
}

SequenceNumber RangeDelAggregator::MaxCoveringTombstoneSeq(const ByteView& user_key,
                                                           SequenceNumber snapshot) const noexcept {
    SequenceNumber max_seq = 0;
    for (const auto& list : lists_) {
        const SequenceNumber seq = list->MaxCoveringTombstoneSeq(user_key, snapshot);
        if (seq > max_seq) {
            max_seq = seq;
        }
    }
    return max_seq;
}

}  // namespace modern_leveldb
