// Wi-Fi у Зорі: стан адаптера і знайдені мережі. Зараз — USB-адаптер RTL8188EU
// (наприклад, Mercusys MW150US v2). Поки що лише пошук мереж (слухаємо маяки).
#pragma once
#include <stdint.h>

namespace usb { struct Device; }

namespace wifi {

struct Network {
    char ssid[33];          // назва (порожня — прихована мережа)
    uint8_t bssid[6];       // адреса точки доступу
    int channel;
    int rssi;               // дБм, приблизно (-30 — дуже близько, -90 — ледь чути)
    bool secured;           // потрібен пароль
    bool wpa2;              // RSN (WPA2/WPA3)
};

bool probe(usb::Device* d);          // наш адаптер? — підготувати (з потоку usb)
void detach(usb::Device* d);

bool present();                      // адаптер підключено і готовий
const char* status();                // коротко: що зараз відбувається
bool scanning();
void request_scan();                 // попросити пошук мереж (у фоні)
int networks(Network* out, int max); // знайдені мережі, найсильніші першими
void print_log();                    // команда wifi: як пройшла ініціалізація

} // namespace wifi
