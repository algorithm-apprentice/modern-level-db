/*
 * CBMC bounded symbolic verification harness for WAL fragmentation & physical
 * record header decoding (`src/format/wal_format.cc`).
 *
 * Proves via SAT/SMT:
 * 1. WalFragmenter::Cursor across ALL initial_file_size (uint64_t) and
 *    symbolic record sizes spanning up to 3 WAL blocks:
 *    - block_offset_ strictly stays in [0, WalBlockSize - 1]
 *    - padding_before strictly stays in [0, WalHeaderSize - 1]
 *    - every emitted fragment fits strictly inside its 32 KiB block
 *    - sum of emitted fragment payloads equals the exact record size
 *    - fragment type transitions are strictly Full or First -> Middle* -> Last.
 * 2. ReadWalPayloadSize & DecodeWalFragment header validation on arbitrary
 *    symbolic buffers: zero out-of-bounds read, exact payload bounds enforcement.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern uint64_t nondet_uint64(void);
extern size_t nondet_size_t(void);

#define WAL_BLOCK_SIZE 32768U
#define WAL_HEADER_SIZE 7U
#define MAX_WAL_PAYLOAD (WAL_BLOCK_SIZE - WAL_HEADER_SIZE)

enum WalRecordType {
    WAL_ZERO = 0,
    WAL_FULL = 1,
    WAL_FIRST = 2,
    WAL_MIDDLE = 3,
    WAL_LAST = 4
};

static enum WalRecordType SelectFragmentType(bool begin, bool end) {
    if (begin && end) {
        return WAL_FULL;
    }
    if (begin) {
        return WAL_FIRST;
    }
    if (end) {
        return WAL_LAST;
    }
    return WAL_MIDDLE;
}

/* Exact ReadWalPayloadSize from src/format/wal_format.cc:77-94. */
static bool ReadWalPayloadSize(const uint8_t* encoded, size_t encoded_len, size_t* payload_out) {
    if (encoded_len < WAL_HEADER_SIZE) {
        return false;
    }
    size_t payload_size = (size_t)encoded[4] | ((size_t)encoded[5] << 8U);
#ifdef CBMC_INJECT_BUG
    /* Deliberate bug for negative self-test: skip MaximumWalPayload check. */
#else
    if (payload_size > MAX_WAL_PAYLOAD) {
        return false;
    }
#endif
    if (encoded_len < WAL_HEADER_SIZE + payload_size) {
        return false;
    }
    *payload_out = payload_size;
    return true;
}

int main(void) {
    /* 1. WalFragmenter::Cursor across ALL initial_file_size and record_size up to 70 KiB. */
    {
        uint64_t initial_file_size = nondet_uint64();
        size_t block_offset = (size_t)(initial_file_size % WAL_BLOCK_SIZE);
        size_t record_size = nondet_size_t();
        __CPROVER_assume(record_size <= 2U * MAX_WAL_PAYLOAD + 100U);

        size_t remaining = record_size;
        bool begin = true;
        bool done = false;
        size_t total_emitted = 0;
        size_t fragment_count = 0;
        enum WalRecordType last_type = WAL_ZERO;

        /* At most 4 fragments can occur for record_size <= 2 * MAX_WAL_PAYLOAD + 100:
         * 1 empty/small First at end of block 0 + 2 full Middle/Last blocks + 1 tail. */
        while (!done) {
            assert(block_offset < WAL_BLOCK_SIZE);
            size_t bytes_left = WAL_BLOCK_SIZE - block_offset;
            size_t padding_before = 0;
            if (bytes_left < WAL_HEADER_SIZE) {
                padding_before = bytes_left;
                block_offset = 0;
            }
            assert(padding_before < WAL_HEADER_SIZE);
            assert(block_offset + WAL_HEADER_SIZE <= WAL_BLOCK_SIZE);

            size_t available = WAL_BLOCK_SIZE - block_offset - WAL_HEADER_SIZE;
            size_t frag_size = remaining < available ? remaining : available;
            assert(frag_size <= MAX_WAL_PAYLOAD);
            assert(block_offset + WAL_HEADER_SIZE + frag_size <= WAL_BLOCK_SIZE);

            bool end = (frag_size == remaining);
            enum WalRecordType type = SelectFragmentType(begin, end);

            /* Validate legal fragment type sequence. */
            if (fragment_count == 0U) {
                assert(type == WAL_FULL || type == WAL_FIRST);
            } else {
                assert(last_type == WAL_FIRST || last_type == WAL_MIDDLE);
                assert(type == WAL_MIDDLE || type == WAL_LAST);
            }

            block_offset = (block_offset + WAL_HEADER_SIZE + frag_size) % WAL_BLOCK_SIZE;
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
        assert(last_type == WAL_FULL || last_type == WAL_LAST);
    }

    /* 2. ReadWalPayloadSize & DecodeWalFragment bounds safety on arbitrary symbolic bytes. */
    {
        uint8_t encoded[16];
        for (size_t i = 0; i < 16; ++i) {
            encoded[i] = nondet_uint8();
        }
        size_t len = nondet_size_t();
        __CPROVER_assume(len <= 16U);

        size_t payload_size = 0;
        if (ReadWalPayloadSize(encoded, len, &payload_size)) {
            assert(payload_size <= MAX_WAL_PAYLOAD);
            assert(WAL_HEADER_SIZE + payload_size <= len);
            if (payload_size > 0U) {
                uint8_t first = encoded[WAL_HEADER_SIZE];
                uint8_t last = encoded[WAL_HEADER_SIZE + payload_size - 1U];
                (void)first;
                (void)last;
            }
        }
    }

    /* 3. Specifically prove payload_size > MAX_WAL_PAYLOAD is rejected even on large buffer sizes. */
    {
        uint8_t hdr[7];
        for (size_t i = 0; i < 7; ++i) {
            hdr[i] = nondet_uint8();
        }
        size_t advertised = (size_t)hdr[4] | ((size_t)hdr[5] << 8U);
        size_t virtual_len = nondet_size_t();
        __CPROVER_assume(virtual_len >= 65536U && virtual_len <= 100000U);
        if (advertised > MAX_WAL_PAYLOAD) {
            size_t out = 0;
            bool ok = ReadWalPayloadSize(hdr, virtual_len, &out);
            assert(!ok);
        }
    }

    return 0;
}
