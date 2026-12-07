// PIT (8253/8254) — програмований таймер. Налаштовуємо на 100 тиків за секунду.
#pragma once
#include <stdint.h>

namespace timer {

constexpr uint32_t kHz = 100;

void init();
void on_tick();          // викликається з переривання IRQ0
uint64_t ticks();        // тиків від старту
void sleep_ms(uint64_t ms);

} // namespace timer
