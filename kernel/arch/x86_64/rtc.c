#include <stdint.h>
#include <lebirun/io.h>
#include <lebirun/rtc.h>

#define CMOS_ADDRESS 0x70
#define CMOS_DATA    0x71

#define RTC_SECONDS  0x00
#define RTC_MINUTES  0x02
#define RTC_HOURS    0x04
#define RTC_DAY      0x07
#define RTC_MONTH    0x08
#define RTC_YEAR     0x09
#define RTC_STATUS_A 0x0A
#define RTC_STATUS_B 0x0B

static uint8_t bcd_to_binary(uint8_t bcd) {
    return ((bcd >> 4) * 10) + (bcd & 0x0F);
}

static uint8_t read_cmos(uint8_t reg) {
    outb(CMOS_ADDRESS, reg);
    return inb(CMOS_DATA);
}

static int is_updating(void) {
    outb(CMOS_ADDRESS, RTC_STATUS_A);
    return (inb(CMOS_DATA) & 0x80) != 0;
}

static uint8_t rtc_century_register;

void rtc_set_century_register(uint8_t reg) {
    if (reg < 0x80) rtc_century_register = reg;
}

static unsigned int rtc_month_days(uint16_t year, uint8_t month) {
    static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

    return days[month - 1] +
           (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
}

static int read_rtc(uint8_t *second, uint8_t *minute, uint8_t *hour,
                     uint8_t *day, uint8_t *month, uint16_t *year) {
    uint8_t century;
    uint8_t status_b;
    uint8_t pm;
    unsigned int polls = 0;

    do {
        do {
            if (++polls == 100000) return -1;
        } while (is_updating());
        *second = read_cmos(RTC_SECONDS);
        *minute = read_cmos(RTC_MINUTES);
        *hour = read_cmos(RTC_HOURS);
        *day = read_cmos(RTC_DAY);
        *month = read_cmos(RTC_MONTH);
        *year = read_cmos(RTC_YEAR);
        century = rtc_century_register ? read_cmos(rtc_century_register) : 0;
        status_b = read_cmos(RTC_STATUS_B);
    } while (is_updating() || read_cmos(RTC_SECONDS) != *second);

    pm = *hour & 0x80;
    *hour &= 0x7F;
    if (century == 0xFF) century = 0;
    if (!(status_b & 0x04)) {
        *second = bcd_to_binary(*second);
        *minute = bcd_to_binary(*minute);
        *hour = bcd_to_binary(*hour);
        *day = bcd_to_binary(*day);
        *month = bcd_to_binary(*month);
        *year = bcd_to_binary(*year);
        century = bcd_to_binary(century);
    }

    if (status_b & 0x02) {
        if (pm) return -1;
    } else {
        if (!*hour || *hour > 12) return -1;
        *hour = *hour % 12 + (pm ? 12 : 0);
    }

    if (*year > 99) return -1;
    if (!century) century = *year < 70 ? 20 : 19;
    *year = *year + (century * 100);
    return 0;
}

static uint64_t days_since_epoch(uint16_t year, uint8_t month, uint8_t day) {
    uint64_t days;
    unsigned int last_year;
    uint8_t m;

    last_year = year - 1;
    days = (year - 1970) * 365ULL +
           (last_year / 4 - 1969 / 4) -
           (last_year / 100 - 1969 / 100) +
           (last_year / 400 - 1969 / 400);

    for (m = 1; m < month; m++) days += rtc_month_days(year, m);

    days += day - 1;

    return days;
}

uint64_t rtc_get_time(void) {
    uint8_t second, minute, hour, day, month;
    uint16_t year;
    uint64_t days;
    uint64_t timestamp;

    if (read_rtc(&second, &minute, &hour, &day, &month, &year) < 0) return 0;
    if (year < 1970 || !month || month > 12 || !day || day > rtc_month_days(year, month) ||
        hour > 23 || minute > 59 || second > 59)
        return 0;

    days = days_since_epoch(year, month, day);
    timestamp = days * 86400 + hour * 3600 + minute * 60 + second;

    return timestamp;
}

void rtc_init(void) {
    (void)rtc_get_time();
}
