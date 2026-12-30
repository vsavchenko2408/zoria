// ACPI: батарея, адаптер живлення, програмне вимкнення, кнопка живлення.
// Таблиці й AML-програми з BIOS виконує бібліотека uACPI (vendor/uacpi, MIT).
#pragma once
#include <stdint.h>

namespace acpi {

struct Battery {
    bool present;
    bool charging, discharging, critical;
    bool on_ac;                  // адаптер у розетці
    unsigned percent;
    uint32_t remaining, full, rate, design; // у мВт·год / мВт або мА·год / мА (див. units_mw)
    bool units_mw;
    unsigned minutes_left;       // 0 — невідомо
};

void start();                    // запустити ініціалізацію у фоновому потоці
bool ready();
const char* status();            // "starting", "ready", або опис помилки
bool battery(Battery& out);      // false — батареї немає або ACPI не готовий
[[noreturn]] void poweroff();    // повне вимкнення (стан S5)
bool reboot();
bool ec_info(uint16_t& data_port, uint16_t& cmd_port);

// Лічильники роботи ACPI: скільки звертань до EC, подій, оновлень і скільки вони тривали.
struct Stats {
    uint64_t ec_reads, ec_writes, ec_timeouts, events, refreshes, capacity_reads;
    uint32_t last_refresh_ms, last_capacity_ms;
};
Stats stats();

// Яскравість через ACPI (_BCL/_BCM екрана). 0 рівнів — немає.
int backlight_levels();
bool set_backlight_percent(unsigned percent);
unsigned backlight_percent();
void print_backlight_levels();   // діагностика: brightness levels   // чи знайдено Embedded Controller

// Fn-клавіші серії ThinkPad SL (гучність тощо): прошивка як у ASUS — пристрій ATK0100/ATK0101
// надсилає ACPI-сповіщення з кодом клавіші (0x30 гучніше, 0x31 тихіше, 0x32 без звуку).
void set_hotkey_handler(void (*fn)(uint32_t code));
struct HotkeyInfo { bool found; const char* hid; bool init_ok; uint32_t count, last; };
HotkeyInfo hotkey_info();

} // namespace acpi
