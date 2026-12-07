// 8259 PIC — класичний контролер апаратних переривань (є і в чипсеті ICH9 на SL500).
// IRQ0 — таймер, IRQ1 — клавіатура, IRQ12 — тачпад/миша.
#pragma once
#include <stdint.h>

namespace pic {

constexpr uint8_t kIrqBase = 32; // IRQ0..15 -> вектори 32..47 (0..31 зайняті винятками)

void init();                      // перенаправити IRQ і замаскувати всі
void unmask(uint8_t irq);
void end_of_interrupt(uint8_t irq);
bool is_spurious(uint8_t irq);    // "фантомні" IRQ7/IRQ15

// Додаткові обробники IRQ (наприклад, SCI від ACPI). Повертає false, якщо зайнято.
using Handler = bool (*)(void* ctx);
bool install(uint8_t irq, Handler fn, void* ctx);
void uninstall(uint8_t irq);
bool call(uint8_t irq);           // викликати встановлений обробник

} // namespace pic
