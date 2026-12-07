#include "timer.hpp"
#include "io.hpp"
#include "scheduler.hpp"

namespace timer {

namespace {
volatile uint64_t g_ticks = 0;
constexpr uint32_t kPitFrequency = 1193182; // частота кварцу PIT, Гц
}

void init() {
    const uint16_t divisor = kPitFrequency / kHz;
    io::outb(0x43, 0x36);                 // канал 0, low+high байт, режим 3
    io::outb(0x40, divisor & 0xFF);
    io::outb(0x40, divisor >> 8);
}

void on_tick() { g_ticks = g_ticks + 1; }

uint64_t ticks() { return g_ticks; }

void sleep_ms(uint64_t ms) {
    if (sched::running()) { sched::sleep_ms(ms); return; }
    const uint64_t end = g_ticks + (ms * kHz + 999) / 1000;
    while (g_ticks < end) asm volatile("hlt");
}

} // namespace timer
