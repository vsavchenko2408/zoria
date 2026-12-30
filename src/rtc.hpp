// Годинник реального часу (CMOS RTC) — працює від батарейки навіть коли ноутбук вимкнений.
#pragma once
#include <stdint.h>

namespace rtc {

struct DateTime {
    uint16_t year;
    uint8_t month, day, hour, minute, second;
};

DateTime now();          // як записано в годиннику BIOS (у нас — UTC)
DateTime local_now();    // місцевий час (часовий пояс + літній час ЄС, якщо увімкнено)
uint32_t unix_time();
uint32_t recent_unix_time();   // без читання CMOS; 0 — треба unix_time()    // секунд від 1970-01-01 UTC (для часу файлів)

// Часовий пояс: зсув від UTC взимку (хвилини) і чи діє літній час ЄС.
// Типово — Данія: UTC+1 і літній час.
void set_zone(int standard_offset_min, bool eu_dst);
int zone_offset_min();       // зсув без літнього часу
bool zone_dst();             // чи враховувати літній час
bool dst_active();           // чи літній час діє саме зараз

// Підвести годинник на delta хвилин (записується в CMOS, працює і після вимкнення).
void adjust_minutes(int delta);

// Календар.
unsigned days_in_month(unsigned year, unsigned month);
unsigned weekday(unsigned year, unsigned month, unsigned day);   // 0 — понеділок ... 6 — неділя

} // namespace rtc
