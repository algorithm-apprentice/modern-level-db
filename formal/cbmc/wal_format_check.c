/*
 * CBMC bounded symbolic verification harness for WAL fragmentation & physical
 * record header decoding (`src/format/wal_format_kernel.h`, `src/format/wal_format.cc`).
 *
 * Includes the EXACT production C11/C++23 kernel header directly from `src/`
 * and proves via SAT/SMT:
 * 1. WalFragmenter::Cursor across ALL initial_file_size (uint64_t) and
 *    symbolic record sizes spanning up to 3 WAL blocks.
 * 2. mldb_wal_read_payload_size on arbitrary symbolic buffers: zero OOB read,
 *    exact payload bounds enforcement.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef CBMC_INJECT_BUG
#define MLDB_CBMC_INJECT_WAL_BUG 1
#endif

#include "format/wal_format_kernel.h"

extern uint8_t nondet_uint8(void);
extern uint64_t nondet_uint64(void);
extern size_t nondet_size_t(void);

int main(void) {
    /* 1. WalFragmenter::Cursor across ALL initial_file_size and record_size up to 70 KiB. */
    {
        uint64_t initial_file_size = nondet_uint64();
        size_t block_offset = (size_t)(initial_file_size % MLDB_WAL_BLOCK_SIZE);
        size_t record_size = nondet_size_t();
        __CPROVER_assume(record_size <= 2U * MLDB_MAX_WAL_PAYLOAD + 100U);

        size_t remaining = record_size;
        bool begin = true;
        bool done = false;
        size_t total_emitted = 0;
        size_t fragment_count = 0;
        enum mldb_wal_record_type last_type = MLDB_WAL_ZERO;

        while (!done) {
            assert(block_offset < MLDB_WAL_BLOCK_SIZE);
            size_t padding_before = mldb_wal_take_padding(&block_offset);
            assert(padding_before < MLDB_WAL_HEADER_SIZE);
            assert(block_offset + MLDB_WAL_HEADER_SIZE <= MLDB_WAL_BLOCK_SIZE);

            size_t frag_size = mldb_wal_fragment_payload_size(block_offset, remaining);
            assert(frag_size <= MLDB_MAX_WAL_PAYLOAD);
            assert(block_offset + MLDB_WAL_HEADER_SIZE + frag_size <= MLDB_WAL_BLOCK_SIZE);

            bool end = (frag_size == remaining);
            enum mldb_wal_record_type type = mldb_wal_select_fragment_type(begin, end);

            if (fragment_count == 0U) {
                assert(type == MLDB_WAL_FULL || type == MLDB_WAL_FIRST);
            } else {
                assert(last_type == MLDB_WAL_FIRST || last_type == MLDB_WAL_MIDDLE);
                assert(type == MLDB_WAL_MIDDLE || type == MLDB_WAL_LAST);
            }

            block_offset = mldb_wal_advance_block_offset(block_offset, frag_size);
            remaining -= frag_size;
            total_emitted += frag_size;
            begin = false;
            done = end;
            last_type = type;
            ++fragment_count;
            assert(fragment_count <= 4U);
        }

        assert(remaining == 0U);
        assert(total_emitted == record_size);
        assert(fragment_count >= 1U);
        assert(last_type == MLDB_WAL_FULL || last_type == MLDB_WAL_LAST);
    }

    /* 2. mldb_wal_read_payload_size bounds safety on arbitrary symbolic bytes. */
    {
        uint8_t encoded[16];
        for (size_t i = 0; i < 16; ++i) {
            encoded[i] = nondet_uint8();
        }
        size_t len = nondet_size_t();
        __CPROVER_assume(len <= 16U);

        size_t payload_size = 0;
        if (mldb_wal_read_payload_size(encoded, len, &payload_size) == MLDB_WAL_PAYLOAD_OK) {
            assert(payload_size <= MLDB_MAX_WAL_PAYLOAD);
            assert(MLDB_WAL_HEADER_SIZE + payload_size <= len);
            if (payload_size > 0U) {
                uint8_t first = encoded[MLDB_WAL_HEADER_SIZE];
                uint8_t last = encoded[MLDB_WAL_HEADER_SIZE + payload_size - 1U];
                (void)first;
                (void)last;
            }
        }
    }

    /* 3. Specifically prove payload_size > MLDB_MAX_WAL_PAYLOAD is rejected even on large buffers. */
    {
        uint8_t hdr[7];
        for (size_t i = 0; i < 7; ++i) {
            hdr[i] = nondet_uint8();
        }
        size_t advertised = (size_t)hdr[4] | ((size_t)hdr[5] << 8U);
        size_t virtual_len = nondet_size_t();
        __CPROVER_assume(virtual_len >= 65536U && virtual_len <= 100000U);
        if (advertised > MLDB_MAX_WAL_PAYLOAD) {
            size_t out = 0;
            assert(mldb_wal_read_payload_size(hdr, virtual_len, &out) != MLDB_WAL_PAYLOAD_OK);
        }
    }

    return 0;
}
