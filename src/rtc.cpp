#include "rtc.hpp"
#include "timer.hpp"
#include "io.hpp"

namespace rtc {

namespace {

uint8_t read_reg(uint8_t reg) {
    io::outb(0x70, reg);
    return io::inb(0x71);
}

bool update_in_progress() { return read_reg(0x0A) & 0x80; }

uint8_t from_bcd(uint8_t v) { return (v & 0x0F) + (v >> 4) * 10; }
uint8_t to_bcd(unsigned v) { return uint8_t(((v / 10) << 4) | (v % 10)); }
void write_reg(uint8_t reg, uint8_t v) { io::outb(0x70, reg); io::outb(0x71, v); }

int g_offset_min = 60;     // CET = UTC+1
bool g_dst = true;

DateTime read_raw() {
    while (update_in_progress()) {}
    return {read_reg(0x09), read_reg(0x08), read_reg(0x07),
            read_reg(0x04), read_reg(0x02), read_reg(0x00)};
}

bool same(const DateTime& a, const DateTime& b) {
    return a.year == b.year && a.month == b.month && a.day == b.day &&
           a.hour == b.hour && a.minute == b.minute && a.second == b.second;
}

} // namespace

DateTime now() {
    // Читаємо двічі, поки результати не збіжуться — щоб не потрапити на момент оновлення.
    DateTime a = read_raw(), b;
    while (!same(a, b = read_raw())) a = b;

    const uint8_t status_b = read_reg(0x0B);
    const bool pm = b.hour & 0x80;
    b.hour &= 0x7F;
    if (!(status_b & 0x04)) { // значення в BCD
        b.second = from_bcd(b.second); b.minute = from_bcd(b.minute);
        b.hour = from_bcd(b.hour);     b.day = from_bcd(b.day);
        b.month = from_bcd(b.month);   b.year = from_bcd(static_cast<uint8_t>(b.year));
    }
    if (!(status_b & 0x02) && pm) b.hour = (b.hour + 12) % 24; // 12-годинний формат
    b.year += 2000;
    return b;
}

namespace {

// Перетворення дати <-> кількість днів від 1970-01-01 (алгоритм Говарда Хіннанта).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + int64_t(doe) - 719468;
}

void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = int64_t(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

// День останньої неділі місяця (1970-01-01 був четвергом).
int64_t last_sunday(int64_t year, unsigned month) {
    const unsigned next_m = month == 12 ? 1 : month + 1;
    const int64_t next_y = month == 12 ? year + 1 : year;
    const int64_t last_day = days_from_civil(next_y, next_m, 1) - 1;
    const int64_t weekday = ((last_day % 7) + 7 + 4) % 7; // 0 = неділя
    return last_day - weekday;
}

} // namespace

bool dst_at(const DateTime& u) {
    if (!g_dst) return false;
    const int64_t minutes = (days_from_civil(u.year, u.month, u.day) * 24 + u.hour) * 60 + u.minute;
    const int64_t start = (last_sunday(u.year, 3) * 24 + 1) * 60;
    const int64_t end = (last_sunday(u.year, 10) * 24 + 1) * 60;
    return minutes >= start && minutes < end;
}

void set_zone(int standard_offset_min, bool eu_dst) {
    if (standard_offset_min < -12 * 60) standard_offset_min = -12 * 60;
    if (standard_offset_min > 14 * 60) standard_offset_min = 14 * 60;
    g_offset_min = standard_offset_min;
    g_dst = eu_dst;
}
int zone_offset_min() { return g_offset_min; }
bool zone_dst() { return g_dst; }
bool dst_active() { return dst_at(now()); }

unsigned days_in_month(unsigned year, unsigned month) {
    const unsigned next_m = month == 12 ? 1 : month + 1;
    const int64_t next_y = month == 12 ? int64_t(year) + 1 : int64_t(year);
    return unsigned(days_from_civil(next_y, next_m, 1) - days_from_civil(year, month, 1));
}

unsigned weekday(unsigned year, unsigned month, unsigned day) {
    const int64_t d = days_from_civil(year, month, day);   // 1970-01-01 — четвер (3, якщо 0 — понеділок)
    return unsigned(((d % 7) + 7 + 3) % 7);
}

void adjust_minutes(int delta) {
    const DateTime u = now();
    int64_t minutes = (days_from_civil(u.year, u.month, u.day) * 24 + u.hour) * 60 + u.minute + delta;
    int64_t y; unsigned m, d;
    civil_from_days(minutes / (24 * 60), y, m, d);
    const unsigned hour = unsigned(minutes % (24 * 60) / 60), minute = unsigned(minutes % 60);
    const uint8_t status_b = read_reg(0x0B);
    const bool bcd = !(status_b & 0x04), h24 = status_b & 0x02;
    auto enc = [&](unsigned v) { return bcd ? to_bcd(v) : uint8_t(v); };
    uint8_t h = enc(hour);
    if (!h24) {                                   // 12-годинний режим: біт 7 — після полудня
        const unsigned h12 = hour % 12 == 0 ? 12 : hour % 12;
        h = uint8_t(enc(h12) | (hour >= 12 ? 0x80 : 0));
    }
    while (update_in_progress()) {}
    write_reg(0x0B, uint8_t(status_b | 0x80));    // SET: зупинити оновлення, поки пишемо
    write_reg(0x00, enc(u.second));
    write_reg(0x02, enc(minute));
    write_reg(0x04, h);
    write_reg(0x07, enc(d));
    write_reg(0x08, enc(m));
    write_reg(0x09, enc(unsigned(y % 100)));
    write_reg(0x0B, uint8_t(status_b & ~0x80));
}

DateTime local_now() {
    const DateTime u = now();
    int64_t minutes = (days_from_civil(u.year, u.month, u.day) * 24 + u.hour) * 60 + u.minute;

    int offset = g_offset_min;
    if (g_dst) {
        // Літній час ЄС: з останньої неділі березня 01:00 UTC до останньої неділі жовтня 01:00 UTC.
        const int64_t start = (last_sunday(u.year, 3) * 24 + 1) * 60;
        const int64_t end = (last_sunday(u.year, 10) * 24 + 1) * 60;
        if (minutes >= start && minutes < end) offset += 60;
    }
    minutes += offset;

    int64_t y; unsigned m, d;
    civil_from_days(minutes / (24 * 60), y, m, d);
    const int64_t in_day = minutes % (24 * 60);
    return {static_cast<uint16_t>(y), static_cast<uint8_t>(m), static_cast<uint8_t>(d),
            static_cast<uint8_t>(in_day / 60), static_cast<uint8_t>(in_day % 60), u.second};
}

namespace { volatile uint32_t g_cache_time = 0; volatile uint64_t g_cache_tick = 0; }

uint32_t unix_time() {
    const DateTime u = now();
    const int64_t days = days_from_civil(u.year, u.month, u.day);
    const uint32_t t = uint32_t(((days * 24 + u.hour) * 60 + u.minute) * 60 + u.second);
    g_cache_tick = timer::ticks();
    g_cache_time = t;
    return t;
}

// Без звертання до годинника CMOS (для другого ядра): останнє прочитане + скільки минуло.
// 0 — якщо читали давно (понад хвилину) або ще ніколи.
uint32_t recent_unix_time() {
    const uint32_t t = g_cache_time;
    const uint64_t at = g_cache_tick, now_t = timer::ticks();
    if (!t || now_t < at || now_t - at > 60 * timer::kHz) return 0;
    return t + uint32_t((now_t - at) / timer::kHz);
}

} // namespace rtc
