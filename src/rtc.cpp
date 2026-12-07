#include "rtc.hpp"
#include "io.hpp"

namespace rtc {

namespace {

uint8_t read_reg(uint8_t reg) {
    io::outb(0x70, reg);
    return io::inb(0x71);
}

bool update_in_progress() { return read_reg(0x0A) & 0x80; }

uint8_t from_bcd(uint8_t v) { return (v & 0x0F) + (v >> 4) * 10; }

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

} // namespace rtc
