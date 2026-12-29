#include <lebirun/hpet.h>
#include <lebirun/pit.h>
#include <lebirun/rtc.h>
#include <lebirun/task.h>
#include <lebirun/timekeeping.h>

#include "host.h"

static uint64_t uptime_us = 100000;
static uint64_t hpet_ns;
static int notifications;

int hpet_available(void)
{
    return hpet_ns != 0;
}

uint64_t hpet_get_ns(void)
{
    return hpet_ns;
}

uint64_t pit_get_uptime_us(void)
{
    return uptime_us;
}

uint64_t rtc_get_time(void)
{
    return 123456;
}

void smp_tlb_flush_poll(void)
{
}

void descriptor_ready_notify(void)
{
    notifications++;
}

static void test_monotonic_and_boottime(void)
{
    uint64_t ns;

    assert(timekeeping_get_ns(TIMEKEEPING_CLOCK_MONOTONIC, &ns) == 0 && ns == 100000000);
    uptime_us += 125;
    assert(timekeeping_get_ns(TIMEKEEPING_CLOCK_BOOTTIME, &ns) == 0 && ns == 100125000);
    assert(timekeeping_get_ns(TIMEKEEPING_CLOCK_MONOTONIC_RAW, &ns) == 0 && ns == 100125000);
    hpet_ns = 100125042;
    assert(timekeeping_get_ns(TIMEKEEPING_CLOCK_MONOTONIC, &ns) == 0 && ns == hpet_ns);
    hpet_ns = 0;
    assert(timekeeping_monotonic_ns() == 100125000);
    assert(timekeeping_get_ns(-1, &ns) == -1);
    assert(timekeeping_get_ns(TIMEKEEPING_CLOCK_REALTIME, NULL) == -1);
}

static void test_realtime_adjustment(void)
{
    uint64_t ns;

    assert(timekeeping_get_ns(TIMEKEEPING_CLOCK_REALTIME, &ns) == 0 && ns == 123456000000000ULL);
    assert(timekeeping_set_realtime_ns(42) == 0);
    assert(notifications == 1 && timekeeping_realtime_ns() == 42);
    uptime_us++;
    assert(timekeeping_realtime_ns() == 1042);
    assert(timekeeping_set_realtime_ns(UINT64_MAX) == -1 && notifications == 1);
}

static void test_clock_overflow_saturates(void)
{
    uint64_t ns;
    int before = notifications;

    uptime_us = UINT64_MAX / 1000 - 1;
    assert(timekeeping_set_realtime_ns(UINT64_MAX - 500) == 0);
    assert(notifications == before + 1);
    assert(timekeeping_realtime_ns() == UINT64_MAX - 500);
    assert(timekeeping_monotonic_ns() == uptime_us * 1000);
    uptime_us++;
    assert(timekeeping_realtime_ns() == UINT64_MAX);
    assert(timekeeping_get_ns(TIMEKEEPING_CLOCK_BOOTTIME, &ns) == 0 && ns == uptime_us * 1000);
    uptime_us++;
    assert(timekeeping_monotonic_ns() == UINT64_MAX);
    assert(timekeeping_realtime_ns() == UINT64_MAX);
}

int main(void)
{
    RUN(test_monotonic_and_boottime);
    RUN(test_realtime_adjustment);
    RUN(test_clock_overflow_saturates);
    return 0;
}
