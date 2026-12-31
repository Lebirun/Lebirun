#include <string.h>

#include <lebirun/rtc.h>

#include "host.h"

enum {
    SECONDS = 0, MINUTES = 2, HOURS = 4, DAY = 7, MONTH = 8, YEAR = 9,
    STATUS_A = 10, STATUS_B = 11, CENTURY = 0x32
};

static uint8_t cmos[CENTURY + 1];
static uint8_t selected;
static unsigned updates;

void outb(uint16_t port, uint8_t value)
{
    assert(port == 0x70 && value < sizeof(cmos));
    selected = value;
}

uint8_t inb(uint16_t port)
{
    assert(port == 0x71);
    if (selected == STATUS_A && updates) {
        updates--;
        return 0x80;
    }
    return cmos[selected];
}

static void test_rtc_bcd_leap_day_and_pm(void)
{
    memset(cmos, 0, sizeof(cmos));
    cmos[SECONDS] = 0x56;
    cmos[MINUTES] = 0x34;
    cmos[HOURS] = 0x92;
    cmos[DAY] = 0x29;
    cmos[MONTH] = 2;
    cmos[YEAR] = 0;
    cmos[CENTURY] = 0x20;
    updates = 1;
    assert(rtc_get_time() == 951827696 && updates == 0);
}

static void test_rtc_binary_with_missing_century(void)
{
    memset(cmos, 0, sizeof(cmos));
    cmos[SECONDS] = 59;
    cmos[MINUTES] = 59;
    cmos[HOURS] = 23;
    cmos[DAY] = 31;
    cmos[MONTH] = 12;
    cmos[YEAR] = 99;
    cmos[CENTURY] = 0xff;
    cmos[STATUS_B] = 6;
    assert(rtc_get_time() == 946684799);
    cmos[MONTH] = 13;
    assert(rtc_get_time() == 0);
}

static void test_rtc_invalid_hour_and_year(void)
{
    memset(cmos, 0, sizeof(cmos));
    cmos[DAY] = 1;
    cmos[MONTH] = 1;
    cmos[YEAR] = 1;
    cmos[STATUS_B] = 4;
    cmos[HOURS] = 12;
    assert(rtc_get_time() == 978307200);
    cmos[HOURS] = 0;
    assert(rtc_get_time() == 0);
    cmos[HOURS] = 13;
    assert(rtc_get_time() == 0);
    cmos[STATUS_B] = 6;
    cmos[HOURS] = 0x80;
    assert(rtc_get_time() == 0);
    cmos[HOURS] = 0;
    cmos[YEAR] = 100;
    assert(rtc_get_time() == 0);
}

int main(void)
{
    RUN(test_rtc_bcd_leap_day_and_pm);
    RUN(test_rtc_binary_with_missing_century);
    RUN(test_rtc_invalid_hour_and_year);
    return 0;
}
