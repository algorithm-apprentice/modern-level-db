/*
 * CBMC bounded symbolic verification harness for FragmentedRangeTombstoneList
 * sweep-line fragmentation and binary-search point coverage lookup
 * (`src/format/range_tombstone.{h,cc}`).
 *
 * Proves via SAT/SMT over ALL arbitrary combinations of 3 symbolic range
 * tombstones [start_i, end_i) @ seq_i (overlapping, nested, duplicate,
 * adjacent, empty/inverted), ALL symbolic query keys `k`, and ALL symbolic
 * snapshot sequences `snap`:
 * 1. Sweep-line fragmentation yields strictly sorted, pairwise-disjoint,
 *    non-empty fragments `frag[j].start < frag[j].end <= frag[j+1].start`
 *    with strictly descending per-fragment sequence arrays and zero OOB access.
 * 2. Binary-search `MaxCoveringTombstoneSeq(k, snap)` EXACTLY matches the
 *    brute-force specification oracle:
 *        max { seq_i | start_i < end_i && start_i <= k < end_i && seq_i <= snap }
 *    (or 0 if no tombstone covers `k` at or before `snap`).
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);

#define MAX_TOMBS 3U
#define MAX_ENDPOINTS (MAX_TOMBS * 2U)
#define MAX_FRAGS (MAX_ENDPOINTS - 1U)

struct RawTomb {
    uint8_t start;
    uint8_t end;
    uint8_t seq;
};

struct Fragment {
    uint8_t start;
    uint8_t end;
    uint8_t seqs[MAX_TOMBS];
    size_t seq_count;
};

/* Brute-force specification oracle directly from the DeleteRange contract. */
static uint8_t OracleMaxCovering(const struct RawTomb* tombs, size_t n, uint8_t key, uint8_t snap) {
    uint8_t best = 0;
    for (size_t i = 0; i < n; ++i) {
        if (tombs[i].start < tombs[i].end && tombs[i].start <= key && key < tombs[i].end &&
            tombs[i].seq <= snap) {
            if (tombs[i].seq > best) {
                best = tombs[i].seq;
            }
        }
    }
    return best;
}

static size_t FragmentTombstones(const struct RawTomb* raw, size_t n, struct Fragment* out_frags) {
    struct RawTomb valid[MAX_TOMBS];
    size_t valid_n = 0;
    uint8_t endpoints[MAX_ENDPOINTS];
    size_t ep_n = 0;

    for (size_t i = 0; i < n; ++i) {
        if (raw[i].start < raw[i].end) {
            valid[valid_n++] = raw[i];
            endpoints[ep_n++] = raw[i].start;
            endpoints[ep_n++] = raw[i].end;
        }
    }
    if (valid_n == 0U) {
        return 0U;
    }

    /* Sort endpoints ascending (insertion sort over <= 6 elements). */
    for (size_t i = 1; i < ep_n; ++i) {
        uint8_t v = endpoints[i];
        size_t j = i;
        while (j > 0U && endpoints[j - 1U] > v) {
            endpoints[j] = endpoints[j - 1U];
            --j;
        }
        endpoints[j] = v;
    }
    /* Deduplicate endpoints. */
    size_t uniq_n = 1U;
    for (size_t i = 1; i < ep_n; ++i) {
        if (endpoints[i] != endpoints[uniq_n - 1U]) {
            endpoints[uniq_n++] = endpoints[i];
        }
    }

    size_t frag_n = 0;
    for (size_t e = 0; e + 1U < uniq_n; ++e) {
        uint8_t seg_start = endpoints[e];
        uint8_t seg_end = endpoints[e + 1U];
        uint8_t seqs[MAX_TOMBS];
        size_t seq_n = 0;
        for (size_t i = 0; i < valid_n; ++i) {
            if (valid[i].start <= seg_start && valid[i].end > seg_start) {
                seqs[seq_n++] = valid[i].seq;
            }
        }
        if (seq_n == 0U) {
            continue;
        }
        /* Sort sequences descending and deduplicate. */
        for (size_t i = 1; i < seq_n; ++i) {
            uint8_t v = seqs[i];
            size_t j = i;
            while (j > 0U && seqs[j - 1U] < v) {
                seqs[j] = seqs[j - 1U];
                --j;
            }
            seqs[j] = v;
        }
        size_t uq_seq = 1U;
        for (size_t i = 1; i < seq_n; ++i) {
            if (seqs[i] != seqs[uq_seq - 1U]) {
                seqs[uq_seq++] = seqs[i];
            }
        }
        /* Coalesce with previous fragment if abutting with identical sequence list. */
        if (frag_n > 0U && out_frags[frag_n - 1U].end == seg_start &&
            out_frags[frag_n - 1U].seq_count == uq_seq) {
            bool same = true;
            for (size_t k = 0; k < uq_seq; ++k) {
                if (out_frags[frag_n - 1U].seqs[k] != seqs[k]) {
                    same = false;
                    break;
                }
            }
            if (same) {
                out_frags[frag_n - 1U].end = seg_end;
                continue;
            }
        }
        out_frags[frag_n].start = seg_start;
        out_frags[frag_n].end = seg_end;
        out_frags[frag_n].seq_count = uq_seq;
        for (size_t k = 0; k < uq_seq; ++k) {
            out_frags[frag_n].seqs[k] = seqs[k];
        }
        ++frag_n;
    }
    return frag_n;
}

/* Binary search matching FragmentedRangeTombstoneList::MaxCoveringTombstoneSeq. */
static uint8_t FragmentedMaxCovering(const struct Fragment* frags, size_t frag_n, uint8_t key,
                                     uint8_t snap) {
    if (frag_n == 0U) {
        return 0U;
    }
    size_t lo = 0U;
    size_t hi = frag_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2U;
#ifdef CBMC_INJECT_BUG
        /* Deliberate bug for negative self-test: treat half-open end as inclusive (`<` instead of `<=`)! */
        if (frags[mid].end < key) {
#else
        if (frags[mid].end <= key) {
#endif
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    if (lo == frag_n || frags[lo].start > key) {
        return 0U;
    }
    for (size_t k = 0; k < frags[lo].seq_count; ++k) {
        if (frags[lo].seqs[k] <= snap) {
            return frags[lo].seqs[k];
        }
    }
    return 0U;
}

int main(void) {
    struct RawTomb raw[MAX_TOMBS];
    for (size_t i = 0; i < MAX_TOMBS; ++i) {
        raw[i].start = nondet_uint8();
        raw[i].end = nondet_uint8();
        raw[i].seq = nondet_uint8();
        __CPROVER_assume(raw[i].seq >= 1U);
    }

    struct Fragment frags[MAX_FRAGS];
    size_t frag_n = FragmentTombstones(raw, MAX_TOMBS, frags);
    assert(frag_n <= MAX_FRAGS);

    /* Structural invariants: non-empty, strictly sorted, pairwise disjoint, strictly descending seqs. */
    for (size_t i = 0; i < frag_n; ++i) {
        assert(frags[i].start < frags[i].end);
        assert(frags[i].seq_count >= 1U && frags[i].seq_count <= MAX_TOMBS);
        if (i > 0U) {
            assert(frags[i - 1U].end <= frags[i].start);
        }
        for (size_t k = 1; k < frags[i].seq_count; ++k) {
            assert(frags[i].seqs[k - 1U] > frags[i].seqs[k]);
        }
    }

    /* Functional equivalence to the brute-force oracle for EVERY key and snapshot! */
    uint8_t query_key = nondet_uint8();
    uint8_t snapshot = nondet_uint8();
    uint8_t expected = OracleMaxCovering(raw, MAX_TOMBS, query_key, snapshot);
    uint8_t actual = FragmentedMaxCovering(frags, frag_n, query_key, snapshot);
    assert(actual == expected);

    return 0;
}
