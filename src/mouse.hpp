// Драйвер миші PS/2 (IRQ12). На SL500 тачпад і трекпоінт (червона кнопка)
// за замовчуванням працюють як звичайна PS/2-миша — стандартні 3-байтові пакети.
#pragma once
#include <stdint.h>

namespace mouse {

struct Event {
    int dx, dy;        // зсув: x вправо, y ВНИЗ (вже у координатах екрана)
    uint8_t buttons;   // біт 0 — ліва, 1 — права, 2 — середня
};

bool init();             // true, якщо миша відповіла
void on_irq();           // викликається з переривання IRQ12
bool get_event(Event& e);
void push_usb(int dx, int dy, uint8_t buttons);   // від драйвера USB (y — вже вниз)
uint64_t irq_count();     // для діагностики
uint64_t packet_count();

} // namespace mouse
