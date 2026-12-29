// Мережевий пристрій (те, що вміє відправити й отримати кадр Ethernet).
// Драйвери: e1000 (для перевірки в QEMU), згодом — USB Wi-Fi RTL8188EU.
#pragma once
#include <stdint.h>

namespace net {

class Device {
public:
    virtual ~Device() = default;
    virtual const char* name() const = 0;
    virtual void mac(uint8_t out[6]) const = 0;
    virtual bool link_up() const = 0;
    virtual bool send(const void* frame, uint16_t len) = 0;
    // Забрати один отриманий кадр (до cap байтів). 0 — нічого немає.
    virtual uint16_t receive(void* buf, uint16_t cap) = 0;
    // Відправлення може чекати (Wi-Fi через USB) — тоді з вимкненими перериваннями його не
    // викликаємо, а ставимо кадр у чергу, яку відправить потік "net".
    virtual bool can_block() const { return false; }
};

} // namespace net
