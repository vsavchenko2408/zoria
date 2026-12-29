// Внутрішній зв'язок між драйвером адаптера (rtl8188eu.cpp) і протоколом Wi-Fi (wlan.cpp).
#pragma once
#include <stdint.h>

namespace wifi {

// Драйвер адаптера.
bool hw_ready();
const uint8_t* hw_mac();
void hw_set_channel(int channel);
void hw_join(const uint8_t bssid[6]);      // запам'ятати точку доступу (BSSID, режим станції)
void hw_leave();
bool hw_send(const uint8_t* frame, int len, bool mgmt);   // кадр 802.11 без FCS
void hw_pause_scan(bool pause);           // поки підключені — не перемикати канали

// Протокол (wlan.cpp): викликається з потоку "wifi".
void wlan_on_frame(const uint8_t* f, int len, int rssi);
void wlan_tick();                         // таймаути, повтори (кілька разів на секунду)
void wlan_scan_done();                    // після пошуку: автопідключення до збереженої мережі
void wlan_adapter_gone();

} // namespace wifi
