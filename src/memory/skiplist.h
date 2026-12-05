#ifndef MODERN_LEVELDB_MEMORY_SKIPLIST_H_
#define MODERN_LEVELDB_MEMORY_SKIPLIST_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>

#include "memory/arena.h"

namespace modern_leveldb {

template <typename Entry>
concept ArenaCompatibleSkipListEntry =
    std::is_default_constructible_v<Entry> && std::is_trivially_copy_constructible_v<Entry> &&
    std::is_trivially_destructible_v<Entry> && alignof(Entry) <= Arena::Alignment;

// Arena-backed ordered index with one externally serialized writer and concurrent
// readers. Entries remain immutable after publication; nodes live until arena teardown.
// The comparator, arena, and list must outlive all traversals. Compare must support
// concurrent calls; its borrowed state is not protected by the link atomics.
// Any storage referenced by an Entry must also remain alive and unchanged.
// Map-like callers use a pointer or handle Entry whose referenced record contains
// both the logical key and value; the SkipList itself is an ordered set of Entries.
// See docs/learning/08-cpp-ownership-errors-and-concurrency.md.
template <ArenaCompatibleSkipListEntry Entry, typename Compare>
class SkipList final {
private:
    struct Node;
    using Link = std::atomic<Node*>;

public:
    explicit SkipList(const Compare& compare, Arena& arena)
        : compare_(compare), arena_(arena), head_(NewNode(Entry{}, MaxHeight)) {}

    SkipList(Compare&&, Arena&) = delete;
    SkipList(const Compare&&, Arena&) = delete;
    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;
    SkipList(SkipList&&) = delete;
    SkipList& operator=(SkipList&&) = delete;
    ~SkipList() = default;

    // Requires a unique entry, as established by reserved memtable write sequences.
    // Duplicate insertion is a caller error, not a recoverable result here.
    void Insert(Entry entry) {
        // Search and height growth initialize every predecessor that insertion uses.
        std::array<Node*, MaxHeight> predecessors;
        static_cast<void>(FindGreaterOrEqual(entry, predecessors.data()));
        InsertAfterSearch(entry, predecessors);
    }

    // Lock-free concurrent insertion for multi-writer memtable commits. Requires
    // a unique entry (guaranteed by disjoint reserved sequence intervals) and
    // thread-safe Compare. Verified under C++23 RC11 by formal/genmc/concurrent_skiplist_check.cc.
    void InsertConcurrently(Entry entry) {
        const int height = RandomHeightConcurrent();
        Node* node = NewNodeConcurrent(entry, height);
        GrowMaxHeightConcurrent(height);

        std::array<Node*, MaxHeight> predecessors;
        std::array<Node*, MaxHeight> successors;
        FindSpliceForConcurrentInsert(entry, height, predecessors, successors);

        // Link bottom-up (level 0 first) so concurrent readers never observe a
        // higher-level shortcut ahead of its level-0 presence.
        for (int level = 0; level < height; ++level) {
            SplicePosition pos{
                .pred = predecessors[static_cast<std::size_t>(level)],
                .succ = successors[static_cast<std::size_t>(level)],
            };
            while (true) {
                node->SetNextRelaxed(level, pos.succ);
                if (pos.pred->CasNext(level, pos.succ, node)) {  // GCOVR_EXCL_BR_LINE: CAS race
                    break;
                }
                pos = AdvanceAtLevel(entry, pos.pred, level, nullptr);  // GCOVR_EXCL_LINE: CAS race
            }
        }
    }

    [[nodiscard]] bool Contains(const Entry& entry) const {
        Node* node = FindGreaterOrEqual(entry, nullptr);
        return node != nullptr && Equal(node->entry, entry);
    }

    class Iterator final {
    public:
        explicit Iterator(const SkipList& list) noexcept : list_(&list) {}

        Iterator(const Iterator&) = delete;
        Iterator& operator=(const Iterator&) = delete;
        Iterator(Iterator&&) = delete;
        Iterator& operator=(Iterator&&) = delete;
        ~Iterator() = default;

        [[nodiscard]] bool valid() const noexcept { return node_ != nullptr; }

        [[nodiscard]] const Entry& entry() const { return node_->entry; }

        void Next() { node_ = node_->Next(0); }

        void Prev() { SetPosition(list_->FindLessThan(node_->entry)); }

        void Seek(const Entry& target) { node_ = list_->FindGreaterOrEqual(target, nullptr); }

        // Distinct prepared targets are borrowed; Entry conversions stay at the call boundary.
        template <typename Target>
            requires(!std::is_convertible_v<Target &&, Entry>)
        void Seek(Target&& target) {
            node_ = list_->FindGreaterOrEqual(target, nullptr);
        }

        void SeekToFirst() { node_ = list_->head_->Next(0); }

        void SeekToLast() { SetPosition(list_->FindLast()); }

    private:
        void SetPosition(Node* node) noexcept { node_ = node == list_->head_ ? nullptr : node; }

        const SkipList* list_;
        Node* node_ = nullptr;
    };

private:
    static constexpr int MaxHeight = 12;
    static constexpr std::uint32_t Branching = 4;
    static constexpr std::uint32_t RandomModulus = 2'147'483'647U;
    static constexpr std::uint64_t RandomMultiplier = 16'807U;

    struct Node {
        explicit Node(Entry node_entry) noexcept : entry(node_entry) {}

        [[nodiscard]] Node* Next(int level) const noexcept {
            return LinkAt(level).load(std::memory_order_acquire);
        }

        [[nodiscard]] Node* NextRelaxed(int level) const noexcept {
            return LinkAt(level).load(std::memory_order_relaxed);
        }

        void SetNext(int level, Node* node) noexcept {
            LinkAt(level).store(node, std::memory_order_release);
        }

        void SetNextRelaxed(int level, Node* node) noexcept {
            LinkAt(level).store(node, std::memory_order_relaxed);
        }

        [[nodiscard]] bool CasNext(int level, Node*& expected, Node* desired) noexcept {
            return LinkAt(level).compare_exchange_strong(
                expected, desired, std::memory_order_release, std::memory_order_relaxed);
        }

        [[nodiscard]] Link& LinkAt(int level) const noexcept {
            auto* base = reinterpret_cast<std::byte*>(const_cast<Node*>(this));
            std::byte* address =
                base + LinksOffset() + static_cast<std::size_t>(level) * sizeof(Link);
            return *std::launder(reinterpret_cast<Link*>(address));
        }

        const Entry entry;
    };

    // Nodes and their variable-height trailing links are constructed in Arena
    // storage and reclaimed without individual destruction.
    static_assert(std::is_trivially_destructible_v<Link>);
    static_assert(alignof(Link) <= Arena::Alignment);
    static_assert(sizeof(Link) % alignof(Link) == 0);
    static_assert(alignof(Node) <= Arena::Alignment);
    static_assert((alignof(Link) & (alignof(Link) - 1U)) == 0U);

    static constexpr std::size_t LinksOffset() noexcept {
        // Variable-height links follow the fixed node, aligned and constructed
        // separately. Trivial destruction permits whole-arena reclamation.
        return (sizeof(Node) + alignof(Link) - 1U) & ~(alignof(Link) - 1U);
    }

    [[nodiscard]] static constexpr std::size_t NodeStorageSize(int height) noexcept {
        return LinksOffset() + sizeof(Link) * static_cast<std::size_t>(height);
    }

    static void InitializeLinks(std::byte* storage, int height) {
        for (int level = 0; level < height; ++level) {
            std::byte* address =
                storage + LinksOffset() + static_cast<std::size_t>(level) * sizeof(Link);
            static_cast<void>(std::construct_at(reinterpret_cast<Link*>(address), nullptr));
        }
    }

    [[nodiscard]] int CurrentHeight() const noexcept {
        return max_height_.load(std::memory_order_relaxed);
    }

    void PreparePredecessorsForHeight(std::array<Node*, MaxHeight>& predecessors,
                                      int current_height, int height) const noexcept {
        for (int level = current_height; level < height; ++level) {
            predecessors[static_cast<std::size_t>(level)] = head_;
        }
    }

    void PublishHeightIfNeeded(int height, int current_height) noexcept {
        if (height > current_height) {
            // Height is only a search hint. A reader seeing the higher level before
            // its first link is published finds the initialized null head link and descends.
            max_height_.store(height, std::memory_order_relaxed);
        }
    }

    static void LinkNodeAtLevel(Node& node, Node& predecessor, int level) noexcept {
        node.SetNextRelaxed(level, predecessor.NextRelaxed(level));
        // Release-publication pairs with readers' acquire loads: the key and
        // outgoing link are initialized before the node becomes reachable.
        predecessor.SetNext(level, &node);
    }

    void InsertAfterSearch(Entry entry, std::array<Node*, MaxHeight>& predecessors) {
        const int height = RandomHeight();
        const int current_height = CurrentHeight();
        PreparePredecessorsForHeight(predecessors, current_height, height);

        Node* node = NewNode(entry, height);
        PublishHeightIfNeeded(height, current_height);
        for (int level = 0; level < height; ++level) {
            Node* predecessor = predecessors[static_cast<std::size_t>(level)];
            LinkNodeAtLevel(*node, *predecessor, level);
        }
    }

    [[nodiscard]] Node* NewNode(Entry entry, int height) {
        std::byte* storage = arena_.AllocateAligned(NodeStorageSize(height));
        Node* node = std::construct_at(reinterpret_cast<Node*>(storage), entry);
        InitializeLinks(storage, height);
        return node;
    }

    [[nodiscard]] Node* NewNodeConcurrent(Entry entry, int height) {
        std::byte* storage = arena_.AllocateAlignedConcurrent(NodeStorageSize(height));
        Node* node = std::construct_at(reinterpret_cast<Node*>(storage), entry);
        InitializeLinks(storage, height);
        return node;
    }

    void GrowMaxHeightConcurrent(int height) noexcept {
        int prev = max_height_.load(std::memory_order_relaxed);
        while (height > prev) {
            if (max_height_.compare_exchange_weak(  // GCOVR_EXCL_BR_LINE: CAS race retry
                    prev, height, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
    }

    [[nodiscard]] static int RandomHeightConcurrent() noexcept {
        static std::atomic<std::uint32_t> seed_counter{1};
        thread_local std::uint32_t seed = 0;
        if (seed == 0U) {
            const std::uint32_t mixed =
                0xdeadbeefU ^ (seed_counter.fetch_add(1, std::memory_order_relaxed) * 0x9e3779b9U);
            seed = (mixed % (RandomModulus - 1U)) + 1U;
        }
        int height = 1;
        while (height < MaxHeight) {  // GCOVR_EXCL_BR_LINE: 4^-11 max-height cap
            const std::uint64_t product = seed * RandomMultiplier;
            const std::uint32_t folded =
                static_cast<std::uint32_t>((product >> 31U) + (product & RandomModulus));
            seed = (folded & RandomModulus) + (folded >> 31U);
            if (seed % Branching != 0U) {
                break;
            }
            ++height;
        }
        return height;
    }

    struct SplicePosition {
        Node* pred;
        Node* succ;
    };

    [[nodiscard]] SplicePosition AdvanceAtLevel(const Entry& entry, Node* cur, int level,
                                                Node* last_not_less) const {
        while (true) {
            Node* nxt = cur->Next(level);
            if (nxt != nullptr && nxt != last_not_less && compare_(nxt->entry, entry) < 0) {
                cur = nxt;
            } else {
                return {.pred = cur, .succ = nxt};
            }
        }
    }

    void FindSpliceForConcurrentInsert(const Entry& entry, int height,
                                       std::array<Node*, MaxHeight>& predecessors,
                                       std::array<Node*, MaxHeight>& successors) const {
        const int top = CurrentHeight();
        Node* cur = head_;
        Node* last_not_less = nullptr;
        for (int level = top - 1; level >= 0; --level) {
            const SplicePosition pos = AdvanceAtLevel(entry, cur, level, last_not_less);
            cur = pos.pred;
            last_not_less = pos.succ;
            if (level < height) {
                predecessors[static_cast<std::size_t>(level)] = pos.pred;
                successors[static_cast<std::size_t>(level)] = pos.succ;
            }
        }
    }

    [[nodiscard]] std::uint32_t NextRandom() noexcept {
        const std::uint64_t product = random_seed_ * RandomMultiplier;
        random_seed_ = static_cast<std::uint32_t>((product >> 31U) + (product & RandomModulus));
        if (random_seed_ > RandomModulus) {
            random_seed_ -= RandomModulus;
        }
        return random_seed_;
    }

    [[nodiscard]] int RandomHeight() noexcept {
        int height = 1;
        while (height < MaxHeight && NextRandom() % Branching == 0U) {
            ++height;
        }
        return height;
    }

    [[nodiscard]] bool Equal(const Entry& left, const Entry& right) const {
        return compare_(left, right) == 0;
    }

    template <typename Target>
    [[nodiscard]] Node* FindGreaterOrEqual(const Target& entry, Node** predecessors) const {
        Node* node = head_;
        Node* last_not_less = nullptr;
        int level = CurrentHeight() - 1;
        while (true) {
            Node* next = node->Next(level);
            if (next != nullptr && next != last_not_less && compare_(next->entry, entry) < 0) {
                node = next;
            } else {
                // Immutable entries keep this upper-bound comparison valid across levels.
                last_not_less = next;
                if (predecessors != nullptr) {
                    predecessors[level] = node;
                }
                if (level == 0) {
                    return next;
                }
                --level;
            }
        }
    }

    [[nodiscard]] bool ReachedUpperBound(Node* next, const Entry* upper_bound) const {
        if (next == nullptr) {
            return true;
        }
        if (upper_bound == nullptr) {
            return false;
        }
        return compare_(next->entry, *upper_bound) >= 0;
    }

    [[nodiscard]] Node* FindLastBefore(const Entry* upper_bound) const {
        Node* node = head_;
        int level = CurrentHeight() - 1;
        while (true) {
            Node* next = node->Next(level);
            if (ReachedUpperBound(next, upper_bound)) {
                if (level == 0) {
                    return node;
                }
                --level;
            } else {
                node = next;
            }
        }
    }

    [[nodiscard]] Node* FindLessThan(const Entry& entry) const { return FindLastBefore(&entry); }

    [[nodiscard]] Node* FindLast() const { return FindLastBefore(nullptr); }

    const Compare& compare_;
    Arena& arena_;
    Node* const head_;
    std::atomic<int> max_height_{1};
    // Writer-private height selection; atomic links do not serialize writers.
    std::uint32_t random_seed_ = 0xdeadbeefU & 0x7fffffffU;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_MEMORY_SKIPLIST_H_
