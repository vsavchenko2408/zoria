// COM1 — послідовний порт. На ноутбуці його немає, але в QEMU це найзручніший
// спосіб бачити лог ядра у терміналі (-serial stdio).
#pragma once
#include "io.hpp"

namespace serial {

constexpr uint16_t COM1 = 0x3F8;

inline void init() {
    io::outb(COM1 + 1, 0x00); // вимкнути переривання
    io::outb(COM1 + 3, 0x80); // DLAB=1: далі задаємо дільник швидкості
    io::outb(COM1 + 0, 0x03); // 115200 / 3 = 38400 бод
    io::outb(COM1 + 1, 0x00);
    io::outb(COM1 + 3, 0x03); // 8 біт, без парності, 1 стоп-біт
    io::outb(COM1 + 2, 0xC7); // увімкнути FIFO
}

inline void put(char c) {
    // Чекаємо, поки буфер передачі звільниться (з лімітом, щоб не зависнути
    // на залізі, де порту немає).
    for (int i = 0; i < 100000 && !(io::inb(COM1 + 5) & 0x20); ++i) {}
    io::outb(COM1, static_cast<uint8_t>(c));
}

} // namespace serial
