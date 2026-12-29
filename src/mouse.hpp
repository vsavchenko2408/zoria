// Драйвер миші PS/2 (IRQ12). На SL500 тачпад і трекпоінт (червона кнопка)
// за замовчуванням працюють як звичайна PS/2-миша — стандартні 3-байтові пакети. Якщо пристрій
// погоджується на режим IntelliMouse (ID 3), пакети 4-байтові: четвертий байт — колесо.
#pragma once
#include <stdint.h>

namespace mouse {

struct Event {
    int dx, dy;        // зсув: x вправо, y ВНИЗ (вже у координатах екрана)
    uint8_t buttons;   // біт 0 — ліва, 1 — права, 2 — середня
    int wheel;         // колесо: >0 — від себе (прокрутка вгору), <0 — до себе
};

bool init();             // true, якщо миша відповіла
void on_irq();           // викликається з переривання IRQ12
bool get_event(Event& e);
void push_usb(int dx, int dy, uint8_t buttons, int wheel = 0);   // від драйвера USB (y — вже вниз, wheel >0 — вгору)
bool ps2_has_wheel();     // тачпад/миша PS/2 увімкнула режим IntelliMouse (4 байти)
uint64_t irq_count();     // для діагностики
uint64_t packet_count();

} // namespace mouse
