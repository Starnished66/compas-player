#ifndef COMPAS_MONOTONIC_H
#define COMPAS_MONOTONIC_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

static inline uint64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000u + (uint64_t) now.tv_nsec / 1000000u;
}

static inline uint64_t monotonic_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000u + (uint64_t) now.tv_nsec / 1000u;
}

static inline uint64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000000u + (uint64_t) now.tv_nsec;
}

/* A clock that also counts the time spent asleep, for measuring across suspend. Falls back to
 * CLOCK_MONOTONIC on a kernel without it. */
static inline clockid_t boottime_clock_id(void) {
    static clockid_t cached = CLOCK_MONOTONIC;
    static bool probed = false;
    if (!probed) {
        struct timespec ts;
        cached = clock_gettime(CLOCK_BOOTTIME, &ts) == 0 ? CLOCK_BOOTTIME : CLOCK_MONOTONIC;
        probed = true;
    }
    return cached;
}

/* Low 32 bits of the monotonic clock in microseconds: differences between
 * nearby reads stay exact across the 71 minute wrap. */
static inline uint32_t monotonic_us32(void) {
    return (uint32_t) monotonic_us();
}

#endif
