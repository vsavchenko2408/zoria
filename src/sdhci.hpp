// Кардрідер SD (стандарт SD Host Controller, SDHCI). На SL500 — Ricoh R5C822 (у складі "4-in-1").
// Картки SD і SDHC з FAT32 (або ext2) монтуються як /sd0p1 (або /sd0, якщо без таблиці розділів).
#pragma once
#include <stdint.h>

namespace sdhci {

void start();          // знайти контролер і стежити, чи вставили картку (фоновий потік)
void resume();
bool eject();          // безпечно вийняти картку: записати все й відмонтувати         // після сну

// Сповіщення: картку вставили (mount — "sd0p1" або "", detail — розмір чи причина) або витягли.
using Event = void (*)(bool added, const char* mount, const char* detail);
void set_event_handler(Event handler);

struct Info {
    bool controller;
    uint32_t pci_id;
    bool card;
    uint64_t sectors;
    bool high_capacity;   // SDHC / SDXC
    char mount[8];
    const char* problem;
};
Info info();

} // namespace sdhci
