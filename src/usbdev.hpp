// Пристрій USB 2.0 (високошвидкісний, на контролері EHCI) — інтерфейс для драйверів:
// флешок, а згодом Wi-Fi-адаптера RTL8188EU.
#pragma once
#include <stdint.h>

namespace usb {

struct Device;   // деталі — в ehci.cpp

struct DeviceInfo {
    uint16_t vendor, product;
    uint8_t cls, subclass, protocol;   // з дескриптора пристрою
    uint8_t address, port;
};

DeviceInfo info(const Device* d);
bool gone(const Device* d);            // пристрій від'єднали

// Конфігурація (повна, з інтерфейсами й ендпоінтами), як її прислав пристрій.
const uint8_t* config(const Device* d, uint16_t& len);

// Коди помилок передач.
constexpr int kStall = -2, kTimeout = -3, kError = -1, kPending = -4;

// Керуюча передача на ендпоінт 0 (data — до 4096 байтів). Повертає кількість байтів або код помилки.
int control(Device* d, uint8_t rtype, uint8_t request, uint16_t value, uint16_t index,
            void* data, uint16_t len, uint32_t timeout_ms = 1000);

// Bulk-передача. ep — адреса ендпоінта (біт 0x80 — IN). До 16 КБ за раз.
int bulk(Device* d, uint8_t ep, void* data, uint32_t len, uint32_t timeout_ms);

// Прийом у фоні (для мережевих адаптерів): запустити читання з IN-ендпоінта і не чекати.
// Контролер вільний для інших передач, поки дані не прийшли. Одна така передача на пристрій.
int bulk_in_start(Device* d, uint8_t ep, uint32_t len);       // 0 або код помилки
int bulk_in_poll(Device* d, void* buf, uint32_t cap);          // kPending, кількість байтів або помилка
void bulk_in_cancel(Device* d);                                // зупинити незавершене читання

// Зняти STALL з ендпоінта (CLEAR_FEATURE ENDPOINT_HALT) і скинути його DATA0/DATA1.
bool clear_halt(Device* d, uint8_t ep);

// Підпис для команди usb (що за пристрій і чим зайнятий драйвер).
void set_note(Device* d, const char* note);

} // namespace usb
