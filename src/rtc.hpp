// Годинник реального часу (CMOS RTC) — працює від батарейки навіть коли ноутбук вимкнений.
#pragma once
#include <stdint.h>

namespace rtc {

struct DateTime {
    uint16_t year;
    uint8_t month, day, hour, minute, second;
};

DateTime now();

} // namespace rtc
