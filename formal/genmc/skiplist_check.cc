// GenMC weak-memory model checking harness for SkipList single-writer /
// concurrent-reader lock-free publication (`src/memory/skiplist.h`).
//
// Mirrors SkipList's exact atomic link publication, relaxed max_height_ hint,
// FindGreaterOrEqual, and FindLastBefore traversal from `src/memory/skiplist.h`.
//
// Proves under RC11:
// 1. Zero data races on Node::entry, Node atomic links, and max_height_ when
//    one writer inserts multiple entries (growing height 1 -> 2 -> 3) while
//    two concurrent readers traverse via Contains(), Seek(), Next(), Prev(),
//    SeekToFirst(), and SeekToLast().
// 2. Every entry observed by a reader carries its exact immutable payload
//    (never partially initialized).
// 3. Forward and backward traversal always observe strictly ordered keys.

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <pthread.h>

namespace {

struct Record {
    int key = 0;
    int payload = 0;
};

int CompareRecords(const Record& a, const Record& b) noexcept {
    if (a.key < b.key) {
        return -1;
    }
    return a.key > b.key ? 1 : 0;
}

class SkipListModel final {
public:
    static constexpr int MaxHeight = 3;

    struct Node {
        Record entry;
        std::atomic<Node*> links[MaxHeight];

        Node* Next(int level) const noexcept {
            return links[level].load(std::memory_order_acquire);
        }

        Node* NextRelaxed(int level) const noexcept {
            return links[level].load(std::memory_order_relaxed);
        }

        void SetNext(int level, Node* node) noexcept {
#ifdef GENMC_INJECT_BUG
            // Deliberate bug for negative self-test: relaxed publication races
            // on Node::entry and outgoing links under weak memory.
            links[level].store(node, std::memory_order_relaxed);
#else
            links[level].store(node, std::memory_order_release);
#endif
        }

        void SetNextRelaxed(int level, Node* node) noexcept {
            links[level].store(node, std::memory_order_relaxed);
        }
    };

    SkipListModel() {
        head_ = AllocNode(Record{}, MaxHeight);
    }

    void Insert(Record entry, int height) {
        Node* predecessors[MaxHeight];
        static_cast<void>(FindGreaterOrEqual(entry, predecessors));

        const int current_height = CurrentHeight();
        for (int level = current_height; level < height; ++level) {
            predecessors[level] = head_;
        }

        Node* node = AllocNode(entry, height);
        // Exact PublishHeightIfNeeded from src/memory/skiplist.h:171-177.
        if (height > current_height) {
            max_height_.store(height, std::memory_order_relaxed);
        }
        // Exact LinkNodeAtLevel loop from src/memory/skiplist.h:179-196.
        for (int level = 0; level < height; ++level) {
            Node* predecessor = predecessors[level];
            node->SetNextRelaxed(level, predecessor->NextRelaxed(level));
            predecessor->SetNext(level, node);
        }
    }

    bool Contains(const Record& entry) const {
        Node* node = FindGreaterOrEqual(entry, nullptr);
        return node != nullptr && CompareRecords(node->entry, entry) == 0;
    }

    Node* SeekToFirst() const { return head_->Next(0); }

    Node* Seek(const Record& target) const { return FindGreaterOrEqual(target, nullptr); }

    Node* SeekToLast() const {
        Node* node = FindLastBefore(nullptr);
        return node == head_ ? nullptr : node;
    }

    Node* Prev(const Record& current_entry) const {
        Node* node = FindLastBefore(&current_entry);
        return node == head_ ? nullptr : node;
    }

private:
    int CurrentHeight() const noexcept { return max_height_.load(std::memory_order_relaxed); }

    Node* AllocNode(Record entry, int height) {
        Node* node = &pool_[pool_next_++];
        node->entry = entry;
        for (int level = 0; level < height; ++level) {
            node->links[level].store(nullptr, std::memory_order_relaxed);
        }
        return node;
    }

    // Exact FindGreaterOrEqual from src/memory/skiplist.h:228-248.
    Node* FindGreaterOrEqual(const Record& entry, Node** predecessors) const {
        Node* node = head_;
        Node* last_not_less = nullptr;
        int level = CurrentHeight() - 1;
        while (true) {
            Node* next = node->Next(level);
            if (next != nullptr && next != last_not_less && CompareRecords(next->entry, entry) < 0) {
                node = next;
            } else {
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

    // Exact FindLastBefore from src/memory/skiplist.h:260-274.
    Node* FindLastBefore(const Record* upper_bound) const {
        Node* node = head_;
        int level = CurrentHeight() - 1;
        while (true) {
            Node* next = node->Next(level);
            const bool reached =
                next == nullptr || (upper_bound != nullptr && CompareRecords(next->entry, *upper_bound) >= 0);
            if (reached) {
                if (level == 0) {
                    return node;
                }
                --level;
            } else {
                node = next;
            }
        }
    }

    Node pool_[6];
    std::size_t pool_next_ = 0;
    Node* head_ = nullptr;
    std::atomic<int> max_height_{1};
};

SkipListModel g_list;

void* WriterThread(void*) {
    // Grow max_height_ from 1 -> 2 -> 3 while splicing at middle, head, and tail.
    g_list.Insert(Record{.key = 20, .payload = 200}, /*height=*/2);
    g_list.Insert(Record{.key = 10, .payload = 100}, /*height=*/3);
    g_list.Insert(Record{.key = 30, .payload = 300}, /*height=*/1);
    return nullptr;
}

void* ForwardReaderThread(void*) {
    SkipListModel::Node* cur = g_list.SeekToFirst();
    int prev_key = -1;
    while (cur != nullptr) {
        const Record r = cur->entry;
        assert(r.key > prev_key);
        assert(r.payload == r.key * 10);
        prev_key = r.key;
        cur = cur->Next(0);
    }
    return nullptr;
}

void* SeekAndReverseReaderThread(void*) {
    if (SkipListModel::Node* found = g_list.Seek(Record{.key = 15, .payload = 0});
        found != nullptr) {
        assert(found->entry.key >= 15);
        assert(found->entry.payload == found->entry.key * 10);
    }
    if (SkipListModel::Node* last = g_list.SeekToLast(); last != nullptr) {
        const Record last_rec = last->entry;
        assert(last_rec.payload == last_rec.key * 10);
        if (SkipListModel::Node* before = g_list.Prev(last_rec); before != nullptr) {
            assert(before->entry.key < last_rec.key);
            assert(before->entry.payload == before->entry.key * 10);
        }
    }
    return nullptr;
}

}  // namespace

int main() {
    pthread_t writer, r1, r2;
    pthread_create(&writer, nullptr, WriterThread, nullptr);
    pthread_create(&r1, nullptr, ForwardReaderThread, nullptr);
    pthread_create(&r2, nullptr, SeekAndReverseReaderThread, nullptr);

    pthread_join(writer, nullptr);
    pthread_join(r1, nullptr);
    pthread_join(r2, nullptr);

    assert(g_list.Contains(Record{.key = 10, .payload = 0}));
    assert(g_list.Contains(Record{.key = 20, .payload = 0}));
    assert(g_list.Contains(Record{.key = 30, .payload = 0}));
    return 0;
}
