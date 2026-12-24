#ifndef COMPAS_BYTE_ORDER_H
#define COMPAS_BYTE_ORDER_H

#include <stdint.h>

/* Numbers as files and protocols store them: any alignment, whatever the CPU's own order. */
static inline uint16_t load_le16(const uint8_t * p) {
    return (uint16_t) (p[0] | (p[1] << 8));
}

static inline uint32_t load_le32(const uint8_t * p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static inline uint64_t load_le64(const uint8_t * p) {
    return (uint64_t) load_le32(p) | ((uint64_t) load_le32(p + 4) << 32);
}

static inline uint16_t load_be16(const uint8_t * p) {
    return (uint16_t) (p[1] | (p[0] << 8));
}

static inline uint32_t load_be32(const uint8_t * p) {
    return (uint32_t) p[3] | ((uint32_t) p[2] << 8) | ((uint32_t) p[1] << 16) | ((uint32_t) p[0] << 24);
}

static inline uint64_t load_be64(const uint8_t * p) {
    return (uint64_t) load_be32(p + 4) | ((uint64_t) load_be32(p) << 32);
}

#endif
