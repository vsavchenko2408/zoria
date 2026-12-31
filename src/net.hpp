// Мережевий стек Зорі: Ethernet, ARP, IPv4, ICMP (ping), UDP, DHCP, DNS, TCP.
// Працює у власному потоці "net"; решта системи викликає блокувальні функції нижче.
#pragma once
#include <stdint.h>

namespace net {

// Чому resolve() не знайшов адресу.
enum class ResolveError { Offline, NoName, NoReply };


struct Config {
    bool device;            // знайдено мережевий пристрій
    const char* driver;
    uint8_t mac[6];
    bool link;
    bool configured;        // DHCP видав адресу
    uint32_t ip, mask, gateway, dns;   // у "мережевому" порядку байтів (a.b.c.d = байти 0..3)
};

void start();                                  // знайти пристрій і запустити потік "net"
// Пристрій, що з'явився пізніше (Wi-Fi після підключення) або зник.
class Device;
void attach(Device* d);
void detach(Device* d);
Config config();
// Ручні налаштування мережі. static_ip — без DHCP; dns ≠ 0 — свій DNS (і з DHCP теж).
struct Manual { bool static_ip; uint32_t ip, mask, gateway, dns; };
void set_manual(const Manual& m);              // застосовується одразу (наново налаштовує адресу)
Manual manual();
void format_ip(uint32_t ip, char out[16]);
bool parse_ip(const char* s, uint32_t& ip);

// Блокувальні виклики (з потоків оболонки чи програм, не з потоку "net").
bool ping(uint32_t ip, uint16_t seq, uint32_t& rtt_ms, uint32_t timeout_ms);
bool resolve(const char* name, uint32_t& ip, ResolveError* why = nullptr);  // "1.2.3.4" або ім'я через DNS

// TCP (клієнт). Повертає номер з'єднання або -1.
int tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ms);
int64_t tcp_send(int s, const void* data, uint64_t len);       // скільки прийнято до відправки
int64_t tcp_recv(int s, void* buf, uint64_t len, uint32_t timeout_ms); // 0 — сервер закрив, -1 — немає/помилка
void tcp_close(int s);
int64_t tcp_recv_ex(int s, void* buf, uint64_t len, uint32_t timeout_ms);   // як tcp_recv, але час вийшов — -5

} // namespace net
