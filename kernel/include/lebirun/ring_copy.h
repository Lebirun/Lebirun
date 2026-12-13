#ifndef LEBIRUN_RING_COPY_H
#define LEBIRUN_RING_COPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline void ring_copy_out(void *dst, const uint8_t *buffer, size_t capacity,
                                 uint64_t head, size_t count) {
    size_t start;
    size_t first;

    if (!count) return;
    start = head % capacity;
    first = capacity - start;
    if (first > count) first = count;
    memcpy(dst, buffer + start, first);
    if (count > first) memcpy((uint8_t *)dst + first, buffer, count - first);
}

static inline void ring_copy_in(uint8_t *buffer, size_t capacity, uint64_t tail,
                                const void *src, size_t count) {
    size_t start;
    size_t first;

    if (!count) return;
    start = tail % capacity;
    first = capacity - start;
    if (first > count) first = count;
    memcpy(buffer + start, src, first);
    if (count > first) memcpy(buffer, (const uint8_t *)src + first, count - first);
}

#endif
