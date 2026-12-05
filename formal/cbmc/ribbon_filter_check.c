/*
 * CBMC bounded symbolic verification harness for the 64-bit bit-sliced Ribbon
 * filter (`src/table/ribbon_filter.cc`).
 *
 * Proves via SAT/SMT:
 * 1. Exact 64-bit header validation & memory-bounds safety:
 *    For ALL 64-bit `data_size` and 32-bit `(num_starts, num_blocks, result_bits)`
 *    accepted by `RibbonFilterReader::Create`, and EVERY `start < num_starts`:
 *    - `block = start >> 6 < num_blocks` and `[base0, base0 + stride) <= data_size`,
 *    - whenever `bit_off = start & 63 != 0` (`hi_mask != 0`), `block + 1 < num_blocks`,
 *      `64 - bit_off` is in `[1, 63]` (no undefined shift), and
 *      `[base1, base1 + stride) <= data_size`,
 *    - Lemire fast-range `((uint64_t)h * num_starts) >> 32 < num_starts` across
 *      ALL 2^32 symbolic hashes.
 * 2. Zero-false-negative algebraic soundness of banded Gaussian elimination,
 *    reverse bit-sliced back-substitution, and bit-sliced query:
 *    For ALL symbolic `(start_k, coeff_k | 1, rhs_k)` over N=3 keys, symbolic
 *    `num_starts` in `[1, 5]`, and symbolic `result_bits` in `[1, 2]` (scaled
 *    band width W=4, 2 blocks = 8 slots — identical algorithm to W=64):
 *    - every pivot step stays strictly in bounds (`i < active_slots`),
 *    - whenever elimination succeeds without contradiction, back-substitution
 *      into bit-sliced blocks produces a filter where `Query(k) == true` for
 *      EVERY inserted key `k` (mathematically zero false negatives).
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);

#define HEADER_BYTES 24ULL
#define BAND_WIDTH 64ULL
#define MAX_RESULT_BITS 16U
#define MAX_PAYLOAD (UINT32_MAX - ((UINT32_MAX - HEADER_BYTES) % 8ULL))

static bool IsRibbonFilterBlockSize(uint64_t size) {
    return size >= HEADER_BYTES && size <= MAX_PAYLOAD && (size - HEADER_BYTES) % 8ULL == 0ULL;
}

/* Scaled W=4 model of TryBuildRibbonBlock + RibbonFilterReader::KeyMayMatch. */
#define W 4U
#define W_MASK ((1U << W) - 1U)
#define MAX_BLOCKS 2U
#define MAX_SLOTS (W * MAX_BLOCKS)
#define MAX_KEYS 3U
#define MAX_R 2U

static unsigned CtzW(uint8_t x) {
    unsigned n = 0;
    while ((x & 1U) == 0U) {
        x >>= 1U;
        ++n;
    }
    return n;
}

static unsigned PopcountW(uint8_t x) {
    unsigned c = 0;
    for (unsigned b = 0; b < W; ++b) {
        c += (x >> b) & 1U;
    }
    return c;
}

int main(void) {
    /* 1. Exact 64-bit production header validation & bit-sliced block bounds. */
    {
        uint64_t data_size = nondet_uint64();
        uint32_t num_starts = nondet_uint32();
        uint32_t num_blocks = nondet_uint32();
        uint8_t result_bits = nondet_uint8();

        if (IsRibbonFilterBlockSize(data_size) && result_bits >= 1U &&
            result_bits <= MAX_RESULT_BITS && num_starts > 0U) {
            uint64_t active_slots = (uint64_t)num_starts + (BAND_WIDTH - 1ULL);
            uint64_t min_blocks = (active_slots + BAND_WIDTH - 1ULL) / BAND_WIDTH;
            uint64_t stride = (uint64_t)result_bits * 8ULL;
            uint64_t expected_size = HEADER_BYTES + (uint64_t)num_blocks * stride;

            if ((uint64_t)num_blocks >= min_blocks && expected_size == data_size) {
                /* Upper bound on Lemire range reduction for ALL 32-bit num_starts. */
                uint64_t max_prod = (((uint64_t)num_starts) << 32U) - (uint64_t)num_starts;
                assert((uint32_t)(max_prod >> 32U) == num_starts - 1U);

                /* For ANY symbolic start < num_starts, block0 and (when needed) block1
                 * lie strictly within [HEADER_BYTES, data_size]. */
                uint32_t start = nondet_uint32();
                __CPROVER_assume(start < num_starts);

                uint64_t block = (uint64_t)(start >> 6U);
                unsigned bit_off = (unsigned)(start & 63U);
                assert(block < (uint64_t)num_blocks);

                uint64_t base0 = HEADER_BYTES + block * stride;
                assert(base0 >= HEADER_BYTES);
                assert(base0 + stride <= data_size);

                if (bit_off != 0U) {
                    assert(bit_off >= 1U && bit_off <= 63U);
                    assert(64U - bit_off >= 1U && 64U - bit_off <= 63U);
                    assert(block + 1ULL < (uint64_t)num_blocks);
                    uint64_t base1 = base0 + stride;
                    assert(base1 + stride <= data_size);
                }
            }
        }
    }

    /* 1b. AVX2 4-plane vector windowing & overlapping final window safety:
     * for ALL result_bits in [4, 16], every 32-byte vector load stays strictly
     * within [0, stride) (and combined with Proof 1 above, within [base0, base0+stride)
     * and [base1, base1+stride) <= data_size), and the union of windows covers
     * EVERY bit-plane 0..result_bits-1 without exception. */
    {
        uint8_t result_bits = nondet_uint8();
        __CPROVER_assume(result_bits >= 4U && result_bits <= MAX_RESULT_BITS);
        uint32_t stride = (uint32_t)result_bits * 8U;
        uint32_t covered = 0U;
        for (uint8_t b = 0U; b + 4U <= result_bits; b = (uint8_t)(b + 4U)) {
            uint32_t off = (uint32_t)b * 8U;
            assert(off + 32U <= stride);
            covered |= (0xFU << b);
        }
        if ((result_bits & 3U) != 0U) {
            uint8_t tail_b = (uint8_t)(result_bits - 4U);
            uint32_t off = (uint32_t)tail_b * 8U;
            assert(off + 32U <= stride);
            covered |= (0xFU << tail_b);
        }
        assert(covered == ((1U << result_bits) - 1U));
    }

    /* 2. Symbolic zero-false-negative soundness of elimination + back-substitution + query. */
    {
        uint8_t num_starts = nondet_uint8();
        __CPROVER_assume(num_starts >= 1U && num_starts <= (MAX_SLOTS - W + 1U));
        uint8_t result_bits = nondet_uint8();
        __CPROVER_assume(result_bits >= 1U && result_bits <= MAX_R);

        uint8_t active_slots = (uint8_t)(num_starts + (W - 1U));
        uint8_t num_blocks = (uint8_t)((active_slots + W - 1U) / W);
        assert(active_slots <= MAX_SLOTS);
        assert(num_blocks >= 1U && num_blocks <= MAX_BLOCKS);

        uint8_t key_start[MAX_KEYS];
        uint8_t key_coeff[MAX_KEYS];
        uint8_t key_rhs[MAX_KEYS];
        uint8_t rhs_mask = (uint8_t)((1U << result_bits) - 1U);

        for (unsigned k = 0; k < MAX_KEYS; ++k) {
            key_start[k] = nondet_uint8();
            __CPROVER_assume(key_start[k] < num_starts);
            key_coeff[k] = (uint8_t)((nondet_uint8() & W_MASK) | 1U);
            key_rhs[k] = (uint8_t)(nondet_uint8() & rhs_mask);
        }

        uint8_t row_coeff[MAX_SLOTS];
        uint8_t row_rhs[MAX_SLOTS];
        for (unsigned s = 0; s < MAX_SLOTS; ++s) {
            row_coeff[s] = 0U;
            row_rhs[s] = 0U;
        }

        bool ok = true;
        for (unsigned k = 0; k < MAX_KEYS; ++k) {
            unsigned i = key_start[k];
            uint8_t c = key_coeff[k];
            uint8_t r = key_rhs[k];
            for (unsigned step = 0; step < W; ++step) {
                assert(i < active_slots);
                if (row_coeff[i] == 0U) {
                    row_coeff[i] = c;
                    row_rhs[i] = r;
                    break;
                }
                c ^= row_coeff[i];
                r ^= row_rhs[i];
                if (c == 0U) {
                    if (r != 0U) {
                        ok = false;
                    }
                    break;
                }
                unsigned shift = CtzW(c);
                assert(shift >= 1U && shift < W);
                i += shift;
                c >>= shift;
            }
            if (!ok) {
                break;
            }
        }

        if (ok) {
            uint8_t words[MAX_BLOCKS * MAX_R];
            for (unsigned w = 0; w < MAX_BLOCKS * MAX_R; ++w) {
                words[w] = 0U;
            }
            uint8_t state[MAX_R];
            for (unsigned b = 0; b < MAX_R; ++b) {
                state[b] = 0U;
            }

            /* Reverse back-substitution directly into bit-sliced W-slot blocks
             * (writing each block once at its block boundary s % W == 0). */
            for (unsigned idx = active_slots; idx > 0U; --idx) {
                unsigned s = idx - 1U;
                for (unsigned b = 0; b < result_bits; ++b) {
                    state[b] = (uint8_t)((state[b] << 1U) & W_MASK);
                }
                uint8_t coeff = row_coeff[s];
                if (coeff != 0U) {
                    uint8_t rhs = row_rhs[s];
                    for (unsigned b = 0; b < result_bits; ++b) {
                        unsigned parity = PopcountW((uint8_t)(coeff & state[b])) & 1U;
                        unsigned target = (rhs >> b) & 1U;
                        state[b] |= (uint8_t)(parity ^ target);
                    }
                }
                if ((s % W) == 0U) {
                    unsigned block_base = (s / W) * result_bits;
                    for (unsigned b = 0; b < result_bits; ++b) {
                        words[block_base + b] = state[b];
                    }
                }
            }

            /* Every inserted key MUST match (zero false negatives). */
            for (unsigned k = 0; k < MAX_KEYS; ++k) {
                unsigned block = key_start[k] / W;
                unsigned bit_off = key_start[k] % W;
                uint8_t lo_mask = (uint8_t)((key_coeff[k] << bit_off) & W_MASK);
                uint8_t hi_mask =
                    bit_off == 0U ? 0U : (uint8_t)(key_coeff[k] >> (W - bit_off));

                bool matched = true;
                for (unsigned b = 0; b < result_bits; ++b) {
                    uint8_t bits = (uint8_t)(words[block * result_bits + b] & lo_mask);
#ifndef CBMC_INJECT_BUG
                    if (hi_mask != 0U) {
                        assert(block + 1U < num_blocks);
                        bits ^= (uint8_t)(words[(block + 1U) * result_bits + b] & hi_mask);
                    }
#endif
                    if ((PopcountW(bits) & 1U) != (((unsigned)key_rhs[k] >> b) & 1U)) {
                        matched = false;
                        break;
                    }
                }
                assert(matched);
            }
        }
    }

    return 0;
}
