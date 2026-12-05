// GenMC C++23 RC11 weak-memory model checking harness for Modern LevelDB's
// pipelined WriteQueue + parallel MemTable insertion + ordered sequence
// publication protocol (`src/engine/write_path.{h,cc}`,
// `src/engine/database_write.cc`).
//
// Proves under RC11:
// 1. Parallel group insertion (Leader1 + Follower1) + pipelined Group 2
//    (Leader2) inserting concurrently into MemTable publish `last_sequence`
//    strictly in WAL order (never exposing Group 2 before Group 1 finishes).
// 2. Any concurrent reader observing `last_sequence >= k` via acquire load is
//    guaranteed to observe every entry with sequence <= k already written to
//    MemTable (strict linearizability & snapshot isolation).
// 3. Stack-lifetime safety (zero UAF): Group 1's `PipelineGroup` is freed
//    immediately once `remaining == 0 && published`, and Follower1's `Writer`
//    is freed immediately upon waking with `phase == Done`; GenMC's UAF
//    detector proves neither thread accesses freed memory under any RC11 order.

#include <atomic>
#include <cassert>
#include <cstdlib>
#include <genmc.h>
#include <pthread.h>

#ifndef GENMC_SCENARIO
#define GENMC_SCENARIO 1
#endif

#if GENMC_SCENARIO == 1

namespace {

// Models MemTable visibility slots for sequences 1 (Leader1), 2 (Follower1), 3 (Leader2).
std::atomic<int> g_memtable_slot[4];
std::atomic<int> g_last_sequence{0};

pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t g_bucket_mutex = PTHREAD_MUTEX_INITIALIZER;
int g_bucket_notify_count = 0;

constexpr int StateSleepingBit = 0x80;
constexpr int RemainingSleepingBit = 1;

void NotifyBucket() noexcept {
    pthread_mutex_lock(&g_bucket_mutex);
    g_bucket_notify_count++;
    pthread_mutex_unlock(&g_bucket_mutex);
}

void SignalState(std::atomic<int>& state, int next_state) noexcept {
    const int prev = state.exchange(next_state, std::memory_order_acq_rel);
    if ((prev & StateSleepingBit) != 0) {
        NotifyBucket();
    }
}

struct PipelineGroup {
    std::atomic<int> remaining{0};  // (count << 1) | RemainingSleepingBit
    int last_seq = 0;
    bool ready_to_publish = false;
    std::atomic<int> publish_state{0};  // 0=Waiting, 1=Done (| StateSleepingBit)
    PipelineGroup* next = nullptr;
};

struct WriterRecord {
    int seq = 0;
    std::atomic<int> state{0};  // 0=Queued, 1=ParallelInsert, 2=Done (| StateSleepingBit)
    PipelineGroup* group = nullptr;
};

PipelineGroup* g_pipe_head = nullptr;
PipelineGroup* g_pipe_tail = nullptr;
WriterRecord* g_follower1 = nullptr;
std::atomic<bool> g_group1_wal_done{false};

void DrainReadyPipelineLocked() noexcept {
#ifdef GENMC_INJECT_BUG
    // Deliberate bug for negative self-test: publish ANY ready group out of WAL
    // order (exposing Group 2's sequence 3 before Group 1 finishes inserting 1 & 2)!
    PipelineGroup* prev = nullptr;
    PipelineGroup* cur = g_pipe_head;
    while (cur != nullptr) {
        PipelineGroup* nxt = cur->next;
        if (cur->ready_to_publish) {
            if (prev == nullptr) {
                g_pipe_head = nxt;
            } else {
                prev->next = nxt;
            }
            if (g_pipe_tail == cur) {
                g_pipe_tail = prev;
            }
            if (cur->last_seq > g_last_sequence.load(std::memory_order_relaxed)) {
                g_last_sequence.store(cur->last_seq, std::memory_order_release);
            }
            SignalState(cur->publish_state, 1);
        } else {
            prev = cur;
        }
        cur = nxt;
    }
#else
    while (g_pipe_head != nullptr && g_pipe_head->ready_to_publish) {
        PipelineGroup* head = g_pipe_head;
        g_pipe_head = head->next;
        if (g_pipe_head == nullptr) {
            g_pipe_tail = nullptr;
        }
        g_last_sequence.store(head->last_seq, std::memory_order_release);
        SignalState(head->publish_state, 1);
    }
#endif
}

void EnqueuePipelineLocked(PipelineGroup* grp) noexcept {
    grp->next = nullptr;
    if (g_pipe_tail == nullptr) {
        g_pipe_head = grp;
        g_pipe_tail = grp;
    } else {
        g_pipe_tail->next = grp;
        g_pipe_tail = grp;
    }
}

void* Follower1Thread(void*) {
    // Model slow-path sleep handshake on Queued -> ParallelInsert (1).
    int cur = g_follower1->state.load(std::memory_order_acquire);
    if (cur == 0) {
        pthread_mutex_lock(&g_bucket_mutex);
        int expected = 0;
        const bool marked = g_follower1->state.compare_exchange_strong(
            expected, 0 | StateSleepingBit, std::memory_order_acq_rel, std::memory_order_acquire);
        pthread_mutex_unlock(&g_bucket_mutex);
        if (marked) {
            __VERIFIER_assume(g_follower1->state.load(std::memory_order_acquire) == 1);
        } else {
            assert(expected == 1);
        }
    }
    PipelineGroup* grp = g_follower1->group;
    const int seq = g_follower1->seq;

    // Parallel MemTable insert (unlocked).
    g_memtable_slot[seq].store(seq, std::memory_order_release);

    // Lock-free decrement of remaining; if RemainingSleepingBit was set by
    // Leader1, notify the queue-owned WaiterBucket WITHOUT touching `grp` again!
    const int prev = grp->remaining.fetch_sub(2, std::memory_order_acq_rel);
    if (prev == (2 | RemainingSleepingBit)) {
        NotifyBucket();
    }

    // Wait for ordered publication (`state == 2`), then immediately free stack-modeled record.
    __VERIFIER_assume(g_follower1->state.load(std::memory_order_acquire) == 2);
    std::free(g_follower1);
    return nullptr;
}

void* Leader1Thread(void*) {
    auto* grp1 = static_cast<PipelineGroup*>(std::malloc(sizeof(PipelineGroup)));
    grp1->remaining.store(2 << 1, std::memory_order_relaxed);
    grp1->last_seq = 2;
    grp1->ready_to_publish = false;
    grp1->publish_state.store(0, std::memory_order_relaxed);
    grp1->next = nullptr;

    // Stage 1 done (WAL complete): enqueue grp1 on pipeline, hand off WAL to Leader2,
    // and wake Follower1 outside g_mutex.
    pthread_mutex_lock(&g_mutex);
    EnqueuePipelineLocked(grp1);
    g_group1_wal_done.store(true, std::memory_order_release);
    pthread_mutex_unlock(&g_mutex);

    g_follower1->seq = 2;
    g_follower1->group = grp1;
    SignalState(g_follower1->state, 1);

    // Stage 2: Leader1 inserts its own batch (seq = 1) concurrently with Follower1 & Leader2!
    g_memtable_slot[1].store(1, std::memory_order_release);

    // Wait for Follower1 to finish inserting (modeling slow-path RemainingSleepingBit!).
    const int prev = grp1->remaining.fetch_sub(2, std::memory_order_acq_rel);
    if ((prev >> 1) > 1) {
        pthread_mutex_lock(&g_bucket_mutex);
        const int before_sleep =
            grp1->remaining.fetch_or(RemainingSleepingBit, std::memory_order_acq_rel);
        pthread_mutex_unlock(&g_bucket_mutex);
        if ((before_sleep >> 1) != 0) {
            __VERIFIER_assume((grp1->remaining.load(std::memory_order_acquire) >> 1) == 0);
        }
    }

    // Stage 3: Ordered sequence publication.
    pthread_mutex_lock(&g_mutex);
    grp1->ready_to_publish = true;
    DrainReadyPipelineLocked();
    pthread_mutex_unlock(&g_mutex);

    assert(grp1->publish_state.load(std::memory_order_acquire) == 1);
    // Wake Follower1 outside g_mutex; MUST NOT touch g_follower1 after exchange!
    SignalState(g_follower1->state, 2);

    // Immediately free grp1 to prove zero UAF from Follower1 or Leader2!
    std::free(grp1);
    return nullptr;
}

void* Leader2Thread(void*) {
    // Wait for Group 1's WAL to hand off WAL queue (pipelined while Group 1 inserts into MemTable!).
    __VERIFIER_assume(g_group1_wal_done.load(std::memory_order_acquire));

    auto* grp2 = static_cast<PipelineGroup*>(std::malloc(sizeof(PipelineGroup)));
    grp2->remaining.store(0, std::memory_order_relaxed);
    grp2->last_seq = 3;
    grp2->ready_to_publish = false;
    grp2->publish_state.store(0, std::memory_order_relaxed);
    grp2->next = nullptr;

    // Group 2 WAL done: enqueue behind grp1 on memtable_pipeline_.
    pthread_mutex_lock(&g_mutex);
    EnqueuePipelineLocked(grp2);
    pthread_mutex_unlock(&g_mutex);

    // Group 2 inserts seq = 3 concurrently with Group 1's parallel inserts!
    g_memtable_slot[3].store(3, std::memory_order_release);

    // Stage 3: Mark ready and wait until published in WAL order!
    pthread_mutex_lock(&g_mutex);
    grp2->ready_to_publish = true;
    DrainReadyPipelineLocked();
    pthread_mutex_unlock(&g_mutex);

    __VERIFIER_assume(grp2->publish_state.load(std::memory_order_acquire) == 1);

    // Once published, last_sequence MUST be >= 3 and grp2 can be freed immediately (zero UAF).
    assert(g_last_sequence.load(std::memory_order_acquire) >= 3);
    std::free(grp2);
    return nullptr;
}

void* ReaderThread(void*) {
    const int visible = g_last_sequence.load(std::memory_order_acquire);
    for (int s = 1; s <= visible; ++s) {
        assert(g_memtable_slot[s].load(std::memory_order_acquire) == s);
    }
    return nullptr;
}

}  // namespace

int main() {
    for (int i = 0; i < 4; ++i) {
        g_memtable_slot[i].store(0, std::memory_order_relaxed);
    }
    g_last_sequence.store(0, std::memory_order_relaxed);
    g_pipe_head = nullptr;
    g_pipe_tail = nullptr;
    g_group1_wal_done.store(false, std::memory_order_relaxed);

    g_follower1 = static_cast<WriterRecord*>(std::malloc(sizeof(WriterRecord)));
    g_follower1->seq = 0;
    g_follower1->state.store(0, std::memory_order_relaxed);
    g_follower1->group = nullptr;

    pthread_t l1, f1, l2, r;
    pthread_create(&f1, nullptr, Follower1Thread, nullptr);
    pthread_create(&l1, nullptr, Leader1Thread, nullptr);
    pthread_create(&l2, nullptr, Leader2Thread, nullptr);
    pthread_create(&r, nullptr, ReaderThread, nullptr);

    pthread_join(l1, nullptr);
    pthread_join(f1, nullptr);
    pthread_join(l2, nullptr);
    pthread_join(r, nullptr);

    assert(g_last_sequence.load(std::memory_order_acquire) == 3);
    assert(g_pipe_head == nullptr && g_pipe_tail == nullptr);
    for (int s = 1; s <= 3; ++s) {
        assert(g_memtable_slot[s].load(std::memory_order_acquire) == s);
    }
    return 0;
}

#elif GENMC_SCENARIO == 2

namespace {

// Models the lock-free MPSC `newest_writer_` admission, FIFO back-linking
// (`LinkNewerPointers`), `DetachGroup`, and follower/next-leader handoff in
// `src/engine/write_path.{h,cc}`.
//
// Proves under C++23 RC11 with 3 concurrent writers allocating & immediately
// freeing their stack-modeled `MpscWriter` records upon completion:
// 1. Every writer commits exactly once (no lost writers, no duplicate commits).
// 2. Zero UAF: `DetachGroup` detaches `leader..last` from `newest_writer_`
//    BEFORE waking followers so freed follower nodes are never dereferenced by
//    the next leader's `LinkNewerPointers` traversal.
// 3. Exact FIFO ordering across groups (`LinkNewerPointers` never follows
//    `leader->link_older` across a previous group boundary).

struct MpscWriter {
    int id = 0;
    std::atomic<int> state{0};  // 0=Queued, 1=Leader, 2=Done
    MpscWriter* link_older = nullptr;
    MpscWriter* link_newer = nullptr;
};

std::atomic<MpscWriter*> g_newest_writer{nullptr};
std::atomic<int> g_committed[3];

bool LinkOne(MpscWriter* w) noexcept {
    MpscWriter* prev = g_newest_writer.load(std::memory_order_relaxed);
    while (true) {
        w->link_older = prev;
        if (g_newest_writer.compare_exchange_weak(
                prev, w, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return prev == nullptr;
        }
    }
}

void LinkNewerPointers(MpscWriter* newest, MpscWriter* stop_at) noexcept {
    MpscWriter* cur = newest;
    while (cur != stop_at) {
        MpscWriter* older = cur->link_older;
        older->link_newer = cur;
        cur = older;
    }
}

MpscWriter* DetachGroup(MpscWriter* last) noexcept {
    MpscWriter* expected = last;
    if (g_newest_writer.compare_exchange_strong(
            expected, nullptr, std::memory_order_acq_rel, std::memory_order_acquire)) {
        last->link_newer = nullptr;
        return nullptr;
    }
    LinkNewerPointers(expected, last);
    MpscWriter* next_leader = last->link_newer;
    last->link_newer = nullptr;
    return next_leader;
}

void* MpscWriterThread(void* arg) {
    const int id = *static_cast<int*>(arg);
    auto* w = static_cast<MpscWriter*>(std::malloc(sizeof(MpscWriter)));
    w->id = id;
    w->state.store(0, std::memory_order_relaxed);
    w->link_older = nullptr;
    w->link_newer = nullptr;

    if (!LinkOne(w)) {
        int s = w->state.load(std::memory_order_acquire);
        __VERIFIER_assume(s != 0);
        if (s == 2) {
            assert(g_committed[id].load(std::memory_order_acquire) == 1);
            std::free(w);
            return nullptr;
        }
        assert(s == 1);
    }

    // Leader: build group of at most 2 writers (forces multi-group handoff!).
    MpscWriter* newest = g_newest_writer.load(std::memory_order_acquire);
    newest->link_newer = nullptr;
    LinkNewerPointers(newest, w);

    MpscWriter* last = w;
    if (w->link_newer != nullptr) {
        last = w->link_newer;
    }
    // Commit every writer in [w..last].
    for (MpscWriter* cur = w;; cur = cur->link_newer) {
        const int prev = g_committed[cur->id].fetch_add(1, std::memory_order_acq_rel);
        assert(prev == 0);
        if (cur == last) {
            break;
        }
    }

    MpscWriter* first_follower = (last == w) ? nullptr : w->link_newer;
#ifdef GENMC_INJECT_MPSC_BUG
    // Deliberate bug for negative self-test: wake `last` BEFORE DetachGroup
    // detaches `last` from `newest_writer_`, causing a stack UAF if a newer
    // writer arrived above `last`!
    if (first_follower != nullptr) {
        first_follower->state.store(2, std::memory_order_release);
    }
    MpscWriter* next_leader = DetachGroup(last);
    if (next_leader != nullptr) {
        next_leader->state.store(1, std::memory_order_release);
    }
#else
    MpscWriter* next_leader = DetachGroup(last);
    if (next_leader != nullptr) {
        next_leader->state.store(1, std::memory_order_release);
    }
    for (MpscWriter* f = first_follower; f != nullptr;) {
        MpscWriter* nxt = f->link_newer;
        f->state.store(2, std::memory_order_release);
        f = nxt;
    }
#endif
    std::free(w);
    return nullptr;
}

}  // namespace

int main() {
    g_newest_writer.store(nullptr, std::memory_order_relaxed);
    for (int i = 0; i < 3; ++i) {
        g_committed[i].store(0, std::memory_order_relaxed);
    }
    int ids[3] = {0, 1, 2};
    pthread_t t[3];
    for (int i = 0; i < 3; ++i) {
        pthread_create(&t[i], nullptr, MpscWriterThread, &ids[i]);
    }
    for (int i = 0; i < 3; ++i) {
        pthread_join(t[i], nullptr);
    }
    assert(g_newest_writer.load(std::memory_order_acquire) == nullptr);
    for (int i = 0; i < 3; ++i) {
        assert(g_committed[i].load(std::memory_order_acquire) == 1);
    }
    return 0;
}

#endif
