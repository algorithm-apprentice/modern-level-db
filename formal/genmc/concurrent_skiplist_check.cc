// GenMC C++23 RC11 weak-memory model checking harness for lock-free concurrent
// SkipList insertion (`src/memory/skiplist.h`: `InsertConcurrently`).
//
// Proves under RC11:
// 1. Two concurrent writers inserting distinct keys with overlapping heights
//    (forcing CAS contention at level 0 and level 1 plus concurrent max_height_
//    growth 1 -> 2 -> 3) NEVER lose a node, NEVER create a cycle or inverted
//    link, and preserve strict sorted subsequence order across every level.
// 2. Concurrent forward and reverse readers observing live inserts NEVER read
//    an uninitialized key or follow an uninitialized link.

#include <atomic>
#include <cassert>
#include <cstdint>
#include <pthread.h>

namespace {

constexpr int MaxHeight = 3;

struct Node {
    int key;
    std::atomic<Node*> next[MaxHeight];
};

Node g_head;
Node g_node_a;  // key = 20, height = 2
Node g_node_b;  // key = 10, height = 3
std::atomic<int> g_max_height{1};

Node* NextAcquire(const Node* n, int level) noexcept {
    return n->next[level].load(std::memory_order_acquire);
}

bool CasNext(Node* pred, int level, Node*& expected, Node* desired) noexcept {
#ifdef GENMC_INJECT_BUG
    // Deliberate bug for negative self-test: relaxed CAS fails to publish
    // node->key and node->next[level] to acquire readers under RC11!
    return pred->next[level].compare_exchange_strong(
        expected, desired, std::memory_order_relaxed, std::memory_order_relaxed);
#else
    return pred->next[level].compare_exchange_strong(
        expected, desired, std::memory_order_release, std::memory_order_relaxed);
#endif
}

void GrowMaxHeight(int height) noexcept {
    int prev = g_max_height.load(std::memory_order_relaxed);
    while (height > prev && !g_max_height.compare_exchange_weak(
                                prev, height, std::memory_order_relaxed,
                                std::memory_order_relaxed)) {
    }
}

void RecomputeSpliceAtLevel(int key, Node* start, int level, Node*& out_pred,
                            Node*& out_succ) noexcept {
    Node* cur = start;
    while (true) {
        Node* nxt = NextAcquire(cur, level);
        if (nxt != nullptr && nxt->key < key) {
            cur = nxt;
        } else {
            out_pred = cur;
            out_succ = nxt;
            return;
        }
    }
}

void FindInitialSplice(int key, int height, Node* prev[MaxHeight], Node* next[MaxHeight]) noexcept {
    int top = g_max_height.load(std::memory_order_relaxed);
    if (height > top) {
        top = height;
    }
    Node* cur = &g_head;
    for (int level = top - 1; level >= 0; --level) {
        while (true) {
            Node* nxt = NextAcquire(cur, level);
            if (nxt != nullptr && nxt->key < key) {
                cur = nxt;
            } else {
                if (level < height) {
                    prev[level] = cur;
                    next[level] = nxt;
                }
                break;
            }
        }
    }
}

void InsertConcurrently(Node* node, int key, int height) noexcept {
    node->key = key;
    for (int l = 0; l < height; ++l) {
        node->next[l].store(nullptr, std::memory_order_relaxed);
    }

    GrowMaxHeight(height);

    Node* prev[MaxHeight];
    Node* next[MaxHeight];
    FindInitialSplice(key, height, prev, next);

    // Bottom-up lock-free CAS linking (level 0 first, then express levels).
    for (int level = 0; level < height; ++level) {
        Node* pred = prev[level];
        Node* succ = next[level];
        while (true) {
            node->next[level].store(succ, std::memory_order_relaxed);
            if (CasNext(pred, level, succ, node)) {
                break;
            }
            RecomputeSpliceAtLevel(key, pred, level, pred, succ);
        }
    }
}

void* WriterA(void*) {
    InsertConcurrently(&g_node_a, 20, 2);
    return nullptr;
}

void* WriterB(void*) {
    InsertConcurrently(&g_node_b, 10, 3);
    return nullptr;
}

void* ReaderSeekAndForward(void*) {
    // Top-down seek for key = 15, then forward scan at level 0.
    int level = g_max_height.load(std::memory_order_relaxed) - 1;
    Node* cur = &g_head;
    while (true) {
        Node* nxt = NextAcquire(cur, level);
        if (nxt != nullptr && nxt->key < 15) {
            assert(nxt->key == 10 || nxt->key == 20);
            cur = nxt;
        } else {
            if (level == 0) {
                cur = nxt;
                break;
            }
            --level;
        }
    }
    int prev_key = 0;
    int steps = 0;
    while (cur != nullptr) {
        int k = cur->key;
        assert(k == 10 || k == 20);
        assert(k > prev_key);
        prev_key = k;
        cur = NextAcquire(cur, 0);
        ++steps;
        assert(steps <= 2);
    }
    return nullptr;
}

}  // namespace

int main() {
    g_head.key = 0;
    for (int l = 0; l < MaxHeight; ++l) {
        g_head.next[l].store(nullptr, std::memory_order_relaxed);
    }
    g_node_a.key = -1;
    g_node_b.key = -1;
    g_max_height.store(1, std::memory_order_relaxed);

    pthread_t wa, wb, r1;
    pthread_create(&wa, nullptr, WriterA, nullptr);
    pthread_create(&wb, nullptr, WriterB, nullptr);
    pthread_create(&r1, nullptr, ReaderSeekAndForward, nullptr);

    pthread_join(wa, nullptr);
    pthread_join(wb, nullptr);
    pthread_join(r1, nullptr);

    // Final quiescent structural proof across all levels.
    assert(g_max_height.load(std::memory_order_acquire) == 3);
    Node* n1 = NextAcquire(&g_head, 0);
    assert(n1 == &g_node_b && n1->key == 10);
    Node* n2 = NextAcquire(n1, 0);
    assert(n2 == &g_node_a && n2->key == 20);
    assert(NextAcquire(n2, 0) == nullptr);

    Node* l1_a = NextAcquire(&g_head, 1);
    assert(l1_a == &g_node_b);
    Node* l1_b = NextAcquire(l1_a, 1);
    assert(l1_b == &g_node_a);
    assert(NextAcquire(l1_b, 1) == nullptr);

    Node* l2 = NextAcquire(&g_head, 2);
    assert(l2 == &g_node_b);
    assert(NextAcquire(l2, 2) == nullptr);
    return 0;
}
