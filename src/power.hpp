// Енергозбереження: затемнення екрана, коли ноутбук на батареї і ним не користуються.
// (Частотою процесора керує cpufreq.)
#pragma once
#include <stdint.h>

namespace power {

void note_input();          // з переривань клавіатури і миші: людина щось робить
uint64_t idle_seconds();    // скільки секунд без натискань і рухів миші
void poll(bool on_battery); // з потоку ACPI кілька разів на секунду
bool dimmed();

constexpr unsigned kDimAfterSeconds = 60;
constexpr unsigned kDimPercentOfUser = 30;   // яскравість при затемненні — 30% від вибраної

} // namespace power
