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
    uint32_t remaining, full, rate; // у мВт·год / мВт або мА·год / мА (див. units_mw)
    bool units_mw;
    unsigned minutes_left;       // 0 — невідомо
};

void start();                    // запустити ініціалізацію у фоновому потоці
bool ready();
const char* status();            // "starting", "ready", або опис помилки
bool battery(Battery& out);      // false — батареї немає або ACPI не готовий
[[noreturn]] void poweroff();    // повне вимкнення (стан S5)
bool reboot();
bool ec_info(uint16_t& data_port, uint16_t& cmd_port);   // чи знайдено Embedded Controller

} // namespace acpi
