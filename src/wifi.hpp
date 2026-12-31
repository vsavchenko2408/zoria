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
// Відомі мережі (порядок — пріоритет автопідключення).
int saved_count();
bool saved_info(int i, char ssid[33], bool& autoc);
void saved_set_auto(int i, bool on);       // підключатися самому чи лише вручну
void saved_move_up(int i);                 // вище у списку — важливіша
bool save_password(const char* ssid, const char* password);   // додати / змінити пароль (8–63 символи)
void print_connect_log();                  // для команди wifi
// Який адаптер: 0 — сам (USB, якщо підключено), 1 — лише вбудований, 2 — лише USB.
void set_adapter_mode(int m);
int adapter_mode();
const char* adapter_name();                // хто зараз працює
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
