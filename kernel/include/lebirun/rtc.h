#ifndef RTC_H
#define RTC_H

#include <stdint.h>

void rtc_init(void);
void rtc_set_century_register(uint8_t reg);
uint64_t rtc_get_time(void);

#endif
