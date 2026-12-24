#ifndef WMA_BITS_H
#define WMA_BITS_H

/* Bit reader and prefix codes for the WMA bitstream, inline because every
 * coefficient goes through them. */

#include <stdint.h>

typedef struct {
    const uint8_t * buf;
    uint32_t size_bits;
    uint32_t alloc_bytes; /* bytes actually allocated at buf, padding included */
    uint32_t bit_pos;
} bitreader_t;

static inline void br_init(bitreader_t * b, const uint8_t * buf, uint32_t size_bytes, uint32_t alloc_bytes) {
    b->buf = buf;
    b->size_bits = size_bytes * 8;
    b->alloc_bytes = alloc_bytes;
    b->bit_pos = 0;
}

static inline uint32_t br_bits_left(const bitreader_t * b) {
    return b->bit_pos >= b->size_bits ? 0 : b->size_bits - b->bit_pos;
}

/* Reads past size_bits see the zeroed slack after the data (see
 * wma_open_file). Only a read that would leave the allocation
 * returns zeros instead. */
static inline uint32_t br_get_bits(bitreader_t * b, int n) {
    uint32_t result = 0;
    int remaining = n;
    while (remaining > 0) {
        int take = remaining > 24 ? 24 : remaining;
        uint32_t byte_idx = b->bit_pos >> 3;
        if (byte_idx >= b->alloc_bytes || b->alloc_bytes - byte_idx < 4) {
            result <<= take;
            b->bit_pos += (uint32_t) take;
            remaining -= take;
            continue;
        }
        uint32_t bit_off = b->bit_pos & 7;
        uint32_t v = ((uint32_t) b->buf[byte_idx] << 24) | ((uint32_t) b->buf[byte_idx + 1] << 16) |
                     ((uint32_t) b->buf[byte_idx + 2] << 8) | (uint32_t) b->buf[byte_idx + 3];
        v <<= bit_off;
        v >>= (32 - take);
        result = (result << take) | v;
        b->bit_pos += (uint32_t) take;
        remaining -= take;
    }
    return result;
}

static inline int br_get_bits1(bitreader_t * b) { return (int) br_get_bits(b, 1); }
static inline void br_skip_bits(bitreader_t * b, int n) { b->bit_pos += (uint32_t) n; }
static inline uint32_t br_get_bits_count(const bitreader_t * b) { return b->bit_pos; }
static inline void br_align(bitreader_t * b) { b->bit_pos = (b->bit_pos + 7) & ~7u; }

/* A prefix code as a binary tree. The symbol is -1 except on leaves, so
 * symbols cannot be negative. */
typedef struct {
    int child[2];
    int symbol;
} huff_node_t;

typedef struct {
    huff_node_t * nodes;
    int count;
} huff_tree_t;

/* The next symbol, or -1 for a code that is not in the tree. */
static inline int huff_decode(const huff_tree_t * t, bitreader_t * gb) {
    int node = 0;
    while (t->nodes[node].symbol < 0) {
        int bit = br_get_bits1(gb);
        node = t->nodes[node].child[bit];
        if (node < 0) return -1;
    }
    return t->nodes[node].symbol;
}

#endif
