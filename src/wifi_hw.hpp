// Внутрішній зв'язок між драйверами адаптерів і протоколом Wi-Fi (wlan.cpp).
// Адаптерів два: USB RTL8188EU (rtl8188eu.cpp) і вбудований Intel 5100 (iwl5000.cpp).
// wifi_dev.cpp вибирає, хто зараз працює: USB-адаптер, якщо підключено, інакше вбудований.
#pragma once
#include <stdint.h>
#include "wifi.hpp"

namespace wifi {

// Те, що потрібно протоколу від активного адаптера (реалізація — wifi_dev.cpp).
bool hw_ready();
const uint8_t* hw_mac();
void hw_set_channel(int channel);
void hw_join(const uint8_t bssid[6]);      // запам'ятати точку доступу (BSSID, режим станції)
void hw_assoc(uint16_t aid);               // асоціація вдалася (номер від точки)
void hw_leave();
bool hw_send(const uint8_t* frame, int len, bool mgmt);   // кадр 802.11 без FCS
void hw_pause_scan(bool pause);           // поки підключені — не перемикати канали

bool use_usb();                           // працює USB-адаптер (інакше — вбудований)

// Протокол (wlan.cpp): викликається з потоку активного адаптера.
void wlan_on_frame(const uint8_t* f, int len, int rssi);
void wlan_tick();                         // таймаути, повтори (кілька разів на секунду)
void wlan_scan_done();                    // після пошуку: автопідключення до збереженої мережі
void wlan_adapter_gone();

// Драйвери (однаковий набір функцій).
#define ZORIA_WIFI_BACKEND                                   \
    bool hw_ready();                                         \
    const uint8_t* hw_mac();                                 \
    void hw_set_channel(int channel);                        \
    void hw_join(const uint8_t bssid[6]);                    \
    void hw_leave();                                         \
    bool hw_send(const uint8_t* frame, int len, bool mgmt);  \
    void hw_pause_scan(bool pause);                          \
    bool present();                                          \
    const char* status();                                    \
    bool scanning();                                         \
    void request_scan();                                     \
    int networks(Network* out, int max);                     \
    void print_log();

namespace rtl {
ZORIA_WIFI_BACKEND
bool probe(usb::Device* d);
void detach(usb::Device* d);
bool attached();                          // USB-адаптер підключено (навіть якщо ще стартує)
}
namespace iwl {
ZORIA_WIFI_BACKEND
void hw_assoc(uint16_t aid);
void start();                             // знайти картку на PCI і запустити (фоновий потік)
void resume();                            // після сну
}
#undef ZORIA_WIFI_BACKEND

} // namespace wifi
