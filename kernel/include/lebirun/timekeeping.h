#ifndef LEBIRUN_TIMEKEEPING_H
#define LEBIRUN_TIMEKEEPING_H

#include <stdint.h>

#define TIMEKEEPING_CLOCK_REALTIME 0
#define TIMEKEEPING_CLOCK_MONOTONIC 1
#define TIMEKEEPING_CLOCK_MONOTONIC_RAW 4
#define TIMEKEEPING_CLOCK_BOOTTIME 7

uint64_t timekeeping_monotonic_ns(void);
uint64_t timekeeping_realtime_ns(void);
int timekeeping_get_ns(int clock_id, uint64_t *value);
uint64_t timekeeping_realtime_generation(void);
int timekeeping_set_realtime_ns(uint64_t value);

void tsc_init(void);
void tsc_early_init(void);
uint64_t tsc_get_freq_hz(void);
uint64_t tsc_get_ns(void);
int tsc_available(void);

#endif
