// Wi-Fi у Зорі: стан адаптера і знайдені мережі. Адаптери: USB RTL8188EU (наприклад,
// Mercusys MW150US v2) і вбудований Intel WiFi Link 5100. Працює USB, якщо підключено.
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
    uint8_t group_cipher;   // шифр для широкомовних кадрів з RSN: 4 — CCMP, 2 — TKIP
};

void start_builtin();                // вбудований Intel 5100 (PCI) — пошук і запуск у фоні
void resume_builtin();               // після сну
bool probe(usb::Device* d);          // наш адаптер? — підготувати (з потоку usb)
void detach(usb::Device* d);

bool present();                      // адаптер підключено і готовий
const char* status();                // коротко: що зараз відбувається
bool scanning();
void request_scan();                 // попросити пошук мереж (у фоні)
int networks(Network* out, int max); // знайдені мережі, найсильніші першими
void print_log();                    // команда wifi: як пройшла ініціалізація

// ---- Підключення (wlan.cpp) ----
// index — номер у списку networks(). password — для захищених мереж (8–63 символи).
// Працює у фоні; результат — через обробник подій.
bool connect(int index, const char* password);
bool connect_saved(int index);       // мережа вже збережена — підключитись без пароля
bool is_saved(const char* ssid);
void forget(const char* ssid);
void disconnect();
bool connected();
bool connecting();
const char* connected_ssid();
const char* connect_status();        // що відбувається з підключенням

// Де зберігати відомі мережі (файл), і куди повідомляти про події (для сповіщень).
void set_store(const char* path);
using Event = void (*)(const char* title, const char* text);
void set_event_handler(Event e);

} // namespace wifi
