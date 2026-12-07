// Годинник реального часу (CMOS RTC) — працює від батарейки навіть коли ноутбук вимкнений.
#pragma once
#include <stdint.h>

namespace rtc {

struct DateTime {
    uint16_t year;
    uint8_t month, day, hour, minute, second;
};

DateTime now();          // як записано в годиннику BIOS (у нас — UTC)
DateTime local_now();
uint32_t unix_time();     // секунд від 1970-01-01 UTC (для часу файлів)    // місцевий час: Данія, CET/CEST з переходом на літній час

// Часовий пояс: зсув від UTC взимку (хвилини) і чи діє літній час ЄС.
constexpr int kStandardOffsetMin = 60; // CET = UTC+1
constexpr bool kEuDst = true;

} // namespace rtc
