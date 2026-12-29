#include "net.hpp"
#include "netdev.hpp"
#include "e1000.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "lock.hpp"

// Формати пакетів — за стандартами IETF: Ethernet II, ARP (RFC 826), IPv4 (RFC 791),
// ICMP (RFC 792), UDP (RFC 768), TCP (RFC 793/9293), DHCP (RFC 2131/2132), DNS (RFC 1035).
namespace net {

namespace {

// ---- допоміжне ------------------------------------------------------------------------
inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline void put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
// IP-адреси зберігаємо як 4 байти поспіль у uint32_t (байт 0 = перше число адреси).
inline uint32_t ip_at(const uint8_t* p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
inline void put_ip(uint8_t* p, uint32_t ip) { __builtin_memcpy(p, &ip, 4); }
void copy(void* d, const void* s, uint64_t n) { auto* a = static_cast<uint8_t*>(d); auto* b = static_cast<const uint8_t*>(s); while (n--) *a++ = *b++; }
void zero(void* d, uint64_t n) { auto* a = static_cast<uint8_t*>(d); while (n--) *a++ = 0; }

uint32_t checksum_add(uint32_t sum, const uint8_t* p, uint64_t len) {
    for (uint64_t i = 0; i + 1 < len; i += 2) sum += be16(p + i);
    if (len & 1) sum += uint32_t(p[len - 1]) << 8;
    return sum;
}
uint16_t checksum_fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return uint16_t(~sum);
}

uint32_t g_rand = 0x2545F491;
uint32_t random32() { g_rand ^= uint32_t(timer::ticks()) * 2654435761u; g_rand ^= g_rand << 13; g_rand ^= g_rand >> 17; g_rand ^= g_rand << 5; return g_rand; }

uint64_t now_ms() { return timer::ticks() * 1000 / timer::kHz; }

// ---- стан ---------------------------------------------------------------------------
Device* g_dev = nullptr;
uint8_t g_mac[6];
volatile bool g_configured = false;
uint32_t g_ip = 0, g_mask = 0, g_gw = 0, g_dns = 0;
uint16_t g_ip_id = 1;
const uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

constexpr uint16_t ETH_IP = 0x0800, ETH_ARP = 0x0806;
constexpr uint8_t PROTO_ICMP = 1, PROTO_TCP = 6, PROTO_UDP = 17;

// ---- Ethernet і ARP ------------------------------------------------------------------
struct ArpEntry { uint32_t ip; uint8_t mac[6]; bool valid; };
ArpEntry g_arp[16];
int g_arp_next = 0;

// Черга кадрів, які не можна було відправити одразу (див. Device::can_block).
struct TxFrame { uint16_t len; uint8_t data[1514]; };
constexpr int kTxQueue = 32;
TxFrame g_txq[kTxQueue];
int g_txq_head = 0, g_txq_tail = 0;

bool irqs_enabled() { uint64_t f; asm volatile("pushfq; popq %0" : "=r"(f)); return f & (1u << 9); }

bool send_eth(const uint8_t dst[6], uint16_t type, const uint8_t* payload, uint16_t len) {
    if (!g_dev || len > 1500) return false;
    uint8_t frame[1514];
    copy(frame, dst, 6);
    copy(frame + 6, g_mac, 6);
    put16(frame + 12, type);
    copy(frame + 14, payload, len);
    if (g_dev->can_block() && !irqs_enabled()) {
        const int next = (g_txq_head + 1) % kTxQueue;
        if (next == g_txq_tail) return false;               // черга повна
        g_txq[g_txq_head].len = uint16_t(14 + len);
        copy(g_txq[g_txq_head].data, frame, 14 + len);
        g_txq_head = next;
        return true;
    }
    return g_dev->send(frame, uint16_t(14 + len));
}

void flush_txq() {
    for (;;) {
        static uint8_t frame[1514];
        uint16_t len;
        {
            IrqGuard guard;
            if (g_txq_tail == g_txq_head) return;
            len = g_txq[g_txq_tail].len;
            copy(frame, g_txq[g_txq_tail].data, len);
            g_txq_tail = (g_txq_tail + 1) % kTxQueue;
        }
        if (g_dev) g_dev->send(frame, len);
    }
}

void arp_learn(uint32_t ip, const uint8_t* mac) {
    IrqGuard guard;
    for (auto& e : g_arp) if (e.valid && e.ip == ip) { copy(e.mac, mac, 6); return; }
    ArpEntry& e = g_arp[g_arp_next];
    g_arp_next = (g_arp_next + 1) % 16;
    e.ip = ip; copy(e.mac, mac, 6); e.valid = true;
}

bool arp_lookup(uint32_t ip, uint8_t out[6]) {
    IrqGuard guard;
    for (auto& e : g_arp) if (e.valid && e.ip == ip) { copy(out, e.mac, 6); return true; }
    return false;
}

void arp_send(uint16_t op, const uint8_t* target_mac, uint32_t target_ip) {
    uint8_t p[28];
    put16(p, 1); put16(p + 2, ETH_IP); p[4] = 6; p[5] = 4; put16(p + 6, op);
    copy(p + 8, g_mac, 6); put_ip(p + 14, g_ip);
    copy(p + 18, target_mac, 6); put_ip(p + 24, target_ip);
    send_eth(op == 1 ? kBroadcast : target_mac, ETH_ARP, p, 28);
}

void handle_arp(const uint8_t* p, uint16_t len) {
    if (len < 28 || be16(p) != 1 || be16(p + 2) != ETH_IP) return;
    const uint32_t sender = ip_at(p + 14), target = ip_at(p + 24);
    if (sender) arp_learn(sender, p + 8);
    if (be16(p + 6) == 1 && g_configured && target == g_ip) arp_send(2, p + 8, sender);   // хтось питає нас
}

// MAC для відправки на ip: в межах мережі — сам пристрій, інакше — шлюз.
bool resolve_mac(uint32_t ip, uint8_t out[6]) {
    if (ip == 0xFFFFFFFFu) { copy(out, kBroadcast, 6); return true; }
    const uint32_t hop = ((ip & g_mask) == (g_ip & g_mask)) ? ip : g_gw;
    uint64_t rflags;
    asm volatile("pushfq; popq %0" : "=r"(rflags));
    if (!(rflags & (1u << 9))) {                       // переривання вимкнені — чекати не можна
        if (arp_lookup(hop, out)) return true;
        arp_send(1, kBroadcast, hop);
        return false;
    }
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (arp_lookup(hop, out)) return true;
        arp_send(1, kBroadcast, hop);
        for (int i = 0; i < 25; ++i) {                 // до ~250 мс на кожну спробу
            if (arp_lookup(hop, out)) return true;
            sched::sleep_ms(10);
        }
    }
    return false;
}

// ---- IPv4 ----------------------------------------------------------------------------
bool send_ip(uint32_t dst, uint8_t proto, const uint8_t* payload, uint16_t len, uint32_t src_override = 0, bool use_src_override = false) {
    if (len > 1480) return false;
    uint8_t mac[6];
    if (!resolve_mac(dst, mac)) return false;
    uint8_t pkt[1500];
    pkt[0] = 0x45; pkt[1] = 0;
    put16(pkt + 2, uint16_t(20 + len));
    uint16_t id;
    { IrqGuard guard; id = g_ip_id++; }
    put16(pkt + 4, id);
    put16(pkt + 6, 0x4000);                            // не фрагментувати
    pkt[8] = 64; pkt[9] = proto;
    put16(pkt + 10, 0);
    put_ip(pkt + 12, use_src_override ? src_override : g_ip);
    put_ip(pkt + 16, dst);
    put16(pkt + 10, checksum_fold(checksum_add(0, pkt, 20)));
    copy(pkt + 20, payload, len);
    return send_eth(mac, ETH_IP, pkt, uint16_t(20 + len));
}

// ---- ICMP (ping) ---------------------------------------------------------------------
volatile uint16_t g_ping_wait_seq = 0;
volatile bool g_ping_got = false;
constexpr uint16_t kPingId = 0x5A52;                   // "ZR"

void handle_icmp(uint32_t src, const uint8_t* p, uint16_t len) {
    if (len < 8) return;
    if (p[0] == 8) {                                   // нас пінгують — відповідаємо
        uint8_t r[1480];
        if (len > sizeof(r)) return;
        copy(r, p, len);
        r[0] = 0; put16(r + 2, 0);
        put16(r + 2, checksum_fold(checksum_add(0, r, len)));
        send_ip(src, PROTO_ICMP, r, len);
    } else if (p[0] == 0 && be16(p + 4) == kPingId && be16(p + 6) == g_ping_wait_seq) {
        g_ping_got = true;
    }
}

// ---- UDP -----------------------------------------------------------------------------
bool send_udp(uint32_t dst, uint16_t sport, uint16_t dport, const uint8_t* data, uint16_t len, bool from_zero = false) {
    uint8_t u[1480];
    if (len + 8 > 1480) return false;
    put16(u, sport); put16(u + 2, dport); put16(u + 4, uint16_t(8 + len)); put16(u + 6, 0);
    copy(u + 8, data, len);
    // Контрольна сума з "псевдозаголовком" (src, dst, протокол, довжина).
    uint8_t ph[12];
    put_ip(ph, from_zero ? 0 : g_ip); put_ip(ph + 4, dst); ph[8] = 0; ph[9] = PROTO_UDP; put16(ph + 10, uint16_t(8 + len));
    uint16_t c = checksum_fold(checksum_add(checksum_add(0, ph, 12), u, 8 + len));
    put16(u + 6, c ? c : 0xFFFF);
    return send_ip(dst, PROTO_UDP, u, uint16_t(8 + len), 0, from_zero);
}

// ---- DHCP ----------------------------------------------------------------------------
enum class Dhcp { Idle, Discover, Request, Bound };
Dhcp g_dhcp = Dhcp::Idle;
uint32_t g_dhcp_xid = 0, g_dhcp_offer = 0, g_dhcp_server = 0;
uint64_t g_dhcp_next = 0;

void dhcp_send(uint8_t type) {
    uint8_t m[300];
    zero(m, sizeof(m));
    m[0] = 1; m[1] = 1; m[2] = 6;                      // запит, Ethernet, довжина MAC
    put32(m + 4, g_dhcp_xid);
    put16(m + 10, 0x8000);                             // відповідь — широкомовна (адреси ще немає)
    copy(m + 28, g_mac, 6);
    m[236] = 99; m[237] = 130; m[238] = 83; m[239] = 99;   // "magic cookie"
    int o = 240;
    m[o++] = 53; m[o++] = 1; m[o++] = type;            // тип повідомлення
    if (type == 3) {
        m[o++] = 50; m[o++] = 4; put_ip(m + o, g_dhcp_offer); o += 4;    // бажана адреса
        m[o++] = 54; m[o++] = 4; put_ip(m + o, g_dhcp_server); o += 4;   // від якого сервера
    }
    m[o++] = 55; m[o++] = 3; m[o++] = 1; m[o++] = 3; m[o++] = 6;          // маска, шлюз, DNS
    m[o++] = 255;
    send_udp(0xFFFFFFFFu, 68, 67, m, uint16_t(o < 300 ? 300 : o), true);
}

void handle_dhcp(const uint8_t* m, uint16_t len) {
    if (len < 240 || m[0] != 2 || be32(m + 4) != g_dhcp_xid) return;
    if (m[236] != 99 || m[237] != 130 || m[238] != 83 || m[239] != 99) return;
    uint8_t type = 0;
    uint32_t mask = 0, router = 0, dns = 0, server = 0;
    for (int o = 240; o + 1 < len && m[o] != 255;) {
        if (m[o] == 0) { ++o; continue; }
        const uint8_t code = m[o], l = m[o + 1];
        const uint8_t* v = m + o + 2;
        if (o + 2 + l > len) break;
        if (code == 53 && l >= 1) type = v[0];
        if (code == 1 && l >= 4) mask = ip_at(v);
        if (code == 3 && l >= 4) router = ip_at(v);
        if (code == 6 && l >= 4) dns = ip_at(v);
        if (code == 54 && l >= 4) server = ip_at(v);
        o += 2 + l;
    }
    if (type == 2 && g_dhcp == Dhcp::Discover) {       // OFFER
        g_dhcp_offer = ip_at(m + 16);
        g_dhcp_server = server;
        g_dhcp = Dhcp::Request;
        dhcp_send(3);
        g_dhcp_next = now_ms() + 3000;
    } else if (type == 5 && g_dhcp == Dhcp::Request) { // ACK
        g_ip = ip_at(m + 16);
        g_mask = mask ? mask : 0x00FFFFFFu;             // 255.255.255.0
        g_gw = router;
        g_dns = dns ? dns : router;
        g_dhcp = Dhcp::Bound;
        g_configured = true;
    } else if (type == 6) {                            // NAK — починаємо спочатку
        g_dhcp = Dhcp::Idle;
    }
}

void dhcp_tick() {
    if (g_dhcp == Dhcp::Bound || now_ms() < g_dhcp_next) return;
    if (!g_dev->link_up()) { g_dhcp_next = now_ms() + 1000; return; }
    g_dhcp_xid = random32();
    g_dhcp = Dhcp::Discover;
    dhcp_send(1);
    g_dhcp_next = now_ms() + 4000;                     // немає відповіді — повторимо
}

// ---- DNS -----------------------------------------------------------------------------
volatile uint16_t g_dns_id = 0;
volatile bool g_dns_done = false;
volatile uint32_t g_dns_answer = 0;
volatile uint8_t g_dns_rcode = 0;                       // 0 — гаразд, 2 — збій сервера, 3 — імені немає
constexpr uint16_t kDnsPort = 53000;

// Пропустити ім'я у відповіді DNS (з урахуванням стиснення 0xC0).
int skip_name(const uint8_t* m, int len, int o) {
    while (o < len) {
        const uint8_t l = m[o];
        if (l == 0) return o + 1;
        if ((l & 0xC0) == 0xC0) return o + 2;
        o += 1 + l;
    }
    return -1;
}

void handle_dns(const uint8_t* m, uint16_t len) {
    if (len < 12 || be16(m) != g_dns_id || !(m[2] & 0x80)) return;
    const uint16_t qd = be16(m + 4), an = be16(m + 6);
    g_dns_rcode = m[3] & 0x0F;
    int o = 12;
    for (int i = 0; i < qd && o >= 0; ++i) { o = skip_name(m, len, o); if (o >= 0) o += 4; }
    for (int i = 0; i < an && o >= 0 && o < len; ++i) {
        o = skip_name(m, len, o);
        if (o < 0 || o + 10 > len) break;
        const uint16_t type = be16(m + o), rdlen = be16(m + o + 8);
        if (type == 1 && rdlen == 4 && o + 14 <= len) { g_dns_answer = ip_at(m + o + 10); g_dns_done = true; return; }
        o += 10 + rdlen;
    }
    g_dns_answer = 0;
    g_dns_done = true;                                  // відповідь без адреси
}

// ---- TCP -----------------------------------------------------------------------------
enum class Tcp : uint8_t { Closed, SynSent, Established, FinWait1, FinWait2, CloseWait, LastAck, TimeWait };
constexpr uint8_t FIN = 0x01, SYN = 0x02, RST = 0x04, PSH = 0x08, ACK = 0x10;
constexpr int kMaxSockets = 8;
constexpr uint32_t kRxBuf = 262144, kTxBuf = 32768, kMss = 1400;
constexpr uint8_t kRcvShift = 3;          // масштаб вікна (RFC 7323): вікно до 256 КБ, а не 64 КБ
constexpr int kOoo = 32;                  // скільки сегментів "не по порядку" тримати
constexpr uint32_t kSeg = 1460;           // наш MSS для прийому (Ethernet і Wi-Fi: 1500 - 40)

struct Socket {
    bool used;
    Tcp state;
    uint32_t remote_ip;
    uint16_t local_port, remote_port;
    uint32_t snd_una, snd_nxt, rcv_nxt;   // відправлене без підтвердження / наступне / очікуване
    uint32_t snd_wnd;                     // скільки дозволив сервер
    uint8_t* rx; uint32_t rx_head, rx_len;
    uint8_t* tx; uint32_t tx_len;         // tx[0] відповідає snd_una
    uint64_t rto_at;                      // коли повторювати
    bool fin_sent, peer_fin, reset;
    uint16_t mss;                         // скільки сервер дозволив за сегмент (з SYN-ACK)
    uint8_t snd_shift, rcv_shift;         // масштаб вікна в обидва боки (0 — без масштабу)
    // Сегменти, що прийшли раніше за пропущений: чекають, поки прийде пропуск (Wi-Fi часто губить кадри).
    struct Ooo { uint32_t seq; uint16_t len; bool used; };
    Ooo* ooo; uint8_t* ooo_data;
};
Socket g_sock[kMaxSockets];
uint16_t g_next_port = 49152;
bool g_chaos = false;                     // "net chaos" — навмисні втрати й перестановки (для перевірки)

void tcp_output(Socket& s, uint8_t flags, uint32_t seq, const uint8_t* data, uint16_t len) {
    uint8_t t[28 + kSeg];
    const bool syn = flags & SYN;
    const uint16_t hl = syn ? 28 : 20;                    // у SYN — параметри: MSS і масштаб вікна
    put16(t, s.local_port); put16(t + 2, s.remote_port);
    put32(t + 4, seq); put32(t + 8, s.rcv_nxt);
    t[12] = uint8_t((hl / 4) << 4); t[13] = flags;
    uint32_t free_space = kRxBuf - s.rx_len;
    if (!syn && s.rcv_shift) free_space >>= s.rcv_shift; // у SYN вікно ніколи не масштабується
    put16(t + 14, uint16_t(free_space > 65535 ? 65535 : free_space));
    put16(t + 16, 0); put16(t + 18, 0);
    if (syn) {
        t[20] = 2; t[21] = 4; put16(t + 22, uint16_t(kSeg));   // MSS
        t[24] = 1;                                            // NOP
        t[25] = 3; t[26] = 3; t[27] = kRcvShift;              // масштаб вікна
    }
    copy(t + hl, data, len);
    uint8_t ph[12];
    put_ip(ph, g_ip); put_ip(ph + 4, s.remote_ip); ph[8] = 0; ph[9] = PROTO_TCP; put16(ph + 10, uint16_t(hl + len));
    put16(t + 16, checksum_fold(checksum_add(checksum_add(0, ph, 12), t, hl + len)));
    send_ip(s.remote_ip, PROTO_TCP, t, uint16_t(hl + len));
}

// Надіслати все, що дозволяє вікно (від snd_nxt).
void tcp_push(Socket& s) {
    if (s.state != Tcp::Established && s.state != Tcp::CloseWait) return;
    for (;;) {
        const uint32_t in_flight = s.snd_nxt - s.snd_una;
        if (in_flight >= s.tx_len) break;
        const uint32_t window = s.snd_wnd ? s.snd_wnd : 1;
        if (in_flight >= window) break;
        uint32_t n = s.tx_len - in_flight;
        const uint32_t seg = s.mss && s.mss < kMss ? s.mss : kMss;
        if (n > seg) n = seg;
        if (n > window - in_flight) n = window - in_flight;
        tcp_output(s, ACK | PSH, s.snd_nxt, s.tx + in_flight, uint16_t(n));
        s.snd_nxt += n;
        s.rto_at = now_ms() + 600;
    }
}

void tcp_retransmit(Socket& s) {
    if (!s.rto_at || now_ms() < s.rto_at) return;
    if (s.state == Tcp::SynSent) { tcp_output(s, SYN, s.snd_una, nullptr, 0); s.rto_at = now_ms() + 1000; return; }
    if (s.snd_nxt == s.snd_una && !(s.fin_sent && (s.state == Tcp::FinWait1 || s.state == Tcp::LastAck))) { s.rto_at = 0; return; }
    if (s.snd_nxt != s.snd_una && s.tx_len) {            // повторити найстаріший сегмент
        const uint32_t seg = s.mss && s.mss < kMss ? s.mss : kMss;
        uint32_t n = s.tx_len < seg ? s.tx_len : seg;
        tcp_output(s, ACK | PSH, s.snd_una, s.tx, uint16_t(n));
        s.snd_nxt = s.snd_una + n;
    } else if (s.fin_sent) {
        tcp_output(s, FIN | ACK, s.snd_nxt - 1, nullptr, 0);
    }
    s.rto_at = now_ms() + 1000;
}

void handle_tcp(uint32_t src, const uint8_t* t, uint16_t len) {
    if (len < 20) return;
    const uint16_t sport = be16(t), dport = be16(t + 2);
    const uint32_t seq = be32(t + 4), ack = be32(t + 8);
    const uint8_t off = uint8_t((t[12] >> 4) * 4), flags = t[13];
    const uint16_t wnd = be16(t + 14);
    if (off < 20 || off > len) return;
    Socket* sp = nullptr;
    for (auto& s : g_sock) if (s.used && s.local_port == dport && s.remote_port == sport && s.remote_ip == src) sp = &s;
    if (!sp) return;
    IrqGuard guard;
    Socket& s = *sp;
    if (flags & RST) { s.reset = true; s.state = Tcp::Closed; return; }

    if (s.state == Tcp::SynSent) {
        if ((flags & (SYN | ACK)) == (SYN | ACK) && ack == s.snd_una + 1) {
            s.snd_una = s.snd_nxt = ack;
            s.rcv_nxt = seq + 1;
            s.snd_wnd = wnd;
            s.mss = 536;                                  // за замовчуванням (RFC 9293), якщо сервер не сказав
            bool ws = false;
            for (int i = 20; i < off; ) {                 // параметри TCP
                const uint8_t kind = t[i];
                if (kind == 0) break;
                if (kind == 1) { ++i; continue; }
                if (i + 1 >= off || t[i + 1] < 2 || i + t[i + 1] > off) break;
                if (kind == 2 && t[i + 1] == 4) s.mss = be16(t + i + 2);
                if (kind == 3 && t[i + 1] == 3) { ws = true; s.snd_shift = t[i + 2] > 14 ? 14 : t[i + 2]; }
                i += t[i + 1];
            }
            s.rcv_shift = ws ? kRcvShift : 0;             // масштаб — лише якщо обидва погодились
            if (!ws) s.snd_shift = 0;
            s.state = Tcp::Established;
            s.rto_at = 0;
            tcp_output(s, ACK, s.snd_nxt, nullptr, 0);
        }
        return;
    }

    // Підтвердження наших даних.
    if (flags & ACK) {
        const int32_t acked = int32_t(ack - s.snd_una);
        if (acked > 0 && int32_t(ack - s.snd_nxt) <= 0) {
            uint32_t data_acked = uint32_t(acked) < s.tx_len ? uint32_t(acked) : s.tx_len;
            for (uint32_t i = data_acked; i < s.tx_len; ++i) s.tx[i - data_acked] = s.tx[i];
            s.tx_len -= data_acked;
            s.snd_una = ack;
            s.rto_at = (s.snd_una == s.snd_nxt) ? 0 : now_ms() + 600;
            if (s.fin_sent && s.snd_una == s.snd_nxt) {
                if (s.state == Tcp::FinWait1) s.state = Tcp::FinWait2;
                else if (s.state == Tcp::LastAck) { s.state = Tcp::Closed; return; }
            }
        }
        s.snd_wnd = uint32_t(wnd) << s.snd_shift;
    }

    // Дані. По порядку — у буфер; якщо попередній шматок загубився — тримаємо сегмент окремо,
    // доки сервер не повторить пропущене (дубль ACK підказує йому, чого бракує).
    const uint8_t* data = t + off;
    uint16_t dlen = uint16_t(len - off);
    bool need_ack = false;
    auto deliver = [&s](const uint8_t* d, uint32_t l) {
        const uint32_t room = kRxBuf - s.rx_len;
        const uint32_t take = l < room ? l : room;
        for (uint32_t i = 0; i < take; ++i) s.rx[(s.rx_head + s.rx_len + i) % kRxBuf] = d[i];
        s.rx_len += take;
        s.rcv_nxt += take;
    };
    if (dlen) {
        need_ack = true;
        const int32_t have = int32_t(s.rcv_nxt - seq);  // скільки з початку сегмента вже маємо
        if (have >= 0) {
            if (uint32_t(have) < dlen) deliver(data + have, dlen - uint32_t(have));
            for (bool more = true; more && s.ooo; ) {   // чи не заповнив він пропуск перед збереженими
                more = false;
                for (int k = 0; k < kOoo; ++k) {
                    auto& e = s.ooo[k];
                    if (!e.used) continue;
                    const int32_t h = int32_t(s.rcv_nxt - e.seq);
                    if (h < 0) continue;
                    if (uint32_t(h) < e.len) deliver(s.ooo_data + uint32_t(k) * kSeg + h, e.len - uint32_t(h));
                    e.used = false;
                    more = true;
                }
            }
        } else if (s.ooo && uint32_t(-have) < kRxBuf - s.rx_len && dlen <= kSeg) {
            bool dup = false;
            int slot = -1;
            for (int k = 0; k < kOoo; ++k) {
                if (s.ooo[k].used && s.ooo[k].seq == seq) dup = true;
                if (!s.ooo[k].used && slot < 0) slot = k;
            }
            if (!dup && slot >= 0) {
                s.ooo[slot].seq = seq; s.ooo[slot].len = dlen; s.ooo[slot].used = true;
                copy(s.ooo_data + uint32_t(slot) * kSeg, data, dlen);
            }
        }
    }
    if ((flags & FIN) && seq + dlen == s.rcv_nxt) {
        s.rcv_nxt += 1;
        s.peer_fin = true;
        need_ack = true;
        if (s.state == Tcp::Established) s.state = Tcp::CloseWait;
        else if (s.state == Tcp::FinWait1 || s.state == Tcp::FinWait2) s.state = Tcp::TimeWait;
    }
    if (need_ack) tcp_output(s, ACK, s.snd_nxt, nullptr, 0);
    tcp_push(s);
}

// ---- приймання кадрів ------------------------------------------------------------------
void handle_udp(uint32_t src, const uint8_t* u, uint16_t len) {
    (void)src;
    if (len < 8) return;
    const uint16_t dport = be16(u + 2);
    const uint16_t ulen = be16(u + 4);
    if (ulen < 8 || ulen > len) return;
    if (dport == 68) handle_dhcp(u + 8, uint16_t(ulen - 8));
    else if (dport == kDnsPort) handle_dns(u + 8, uint16_t(ulen - 8));
}

void handle_frame(const uint8_t* f, uint16_t len) {
    if (len < 14) return;
    const uint16_t type = be16(f + 12);
    const uint8_t* p = f + 14;
    const uint16_t plen = uint16_t(len - 14);
    if (type == ETH_ARP) { handle_arp(p, plen); return; }
    if (type != ETH_IP || plen < 20 || (p[0] >> 4) != 4) return;
    const uint8_t ihl = uint8_t((p[0] & 0xF) * 4);
    const uint16_t total = be16(p + 2);
    if (ihl < 20 || total < ihl || total > plen) return;
    if (be16(p + 6) & 0x3FFF) return;                   // фрагменти не підтримуємо
    const uint32_t dst = ip_at(p + 16), src = ip_at(p + 12);
    if (g_configured && dst != g_ip && dst != 0xFFFFFFFFu) return;
    if (p[9] == PROTO_ICMP) handle_icmp(src, p + ihl, uint16_t(total - ihl));
    else if (p[9] == PROTO_UDP) handle_udp(src, p + ihl, uint16_t(total - ihl));
    else if (p[9] == PROTO_TCP && g_configured) {
        if (!g_chaos) { handle_tcp(src, p + ihl, uint16_t(total - ihl)); return; }
        // Перевірка стійкості: зрідка губимо або міняємо місцями сегменти, як буває у Wi-Fi.
        static uint8_t held[2048]; static uint16_t held_len = 0; static uint32_t held_src = 0;
        const uint32_t r = random32() % 100;
        const uint16_t tl = uint16_t(total - ihl);
        if (r < 4) return;                                       // загубили
        if (r < 12 && !held_len && tl <= sizeof(held)) {         // притримати й віддати після наступного
            copy(held, p + ihl, tl); held_len = tl; held_src = src;
            return;
        }
        handle_tcp(src, p + ihl, tl);
        if (held_len) { const uint16_t l = held_len; held_len = 0; handle_tcp(held_src, held, l); }
    }
}

Device* volatile g_pending = nullptr;     // підключили (Wi-Fi) — підхопимо в потоці
volatile bool g_drop = false;             // від'єднали — забути адресу

void reset_link() {
    g_configured = false;
    g_dhcp = Dhcp::Idle;
    g_dhcp_next = 0;
    for (auto& e : g_arp) e.valid = false;
}

void net_thread(void*) {
    g_dev = e1000::probe();
    if (g_dev) g_dev->mac(g_mac);
    static uint8_t frame[2048];
    for (;;) {
        if (g_drop) { g_drop = false; g_dev = nullptr; reset_link(); }
        if (g_pending) {
            g_dev = g_pending;
            g_pending = nullptr;
            g_dev->mac(g_mac);
            reset_link();
        }
        if (!g_dev) { sched::sleep_ms(100); continue; }
        if (!g_dev->link_up() && g_configured) reset_link();   // зв'язок пропав — потім знову DHCP
        uint16_t n;
        int budget = 64;
        while (budget-- && (n = g_dev->receive(frame, sizeof(frame))) > 0) handle_frame(frame, n);
        dhcp_tick();
        for (auto& s : g_sock) if (s.used) { IrqGuard guard; tcp_retransmit(s); }
        flush_txq();
        // Є що відправити або прийняти — не спимо довго.
        if (g_txq_tail != g_txq_head) continue;
        sched::sleep_ms(g_dev->can_block() ? 1 : 10);
    }
}

} // namespace

// ---- публічне --------------------------------------------------------------------------
void start() { sched::spawn("net", net_thread, nullptr, true); }
bool toggle_chaos() { g_chaos = !g_chaos; return g_chaos; }
void attach(Device* d) { g_pending = d; }
void detach(Device* d) { if (g_dev == d || g_pending == d) { g_pending = nullptr; g_drop = true; } }

Config config() {
    Config c{};
    c.device = g_dev != nullptr;
    c.driver = g_dev ? g_dev->name() : "none";
    copy(c.mac, g_mac, 6);
    c.link = g_dev && g_dev->link_up();
    c.configured = g_configured;
    c.ip = g_ip; c.mask = g_mask; c.gateway = g_gw; c.dns = g_dns;
    return c;
}

void format_ip(uint32_t ip, char out[16]) {
    int n = 0;
    for (int i = 0; i < 4; ++i) {
        unsigned v = (ip >> (8 * i)) & 0xFF;
        if (v >= 100) out[n++] = char('0' + v / 100);
        if (v >= 10) out[n++] = char('0' + v / 10 % 10);
        out[n++] = char('0' + v % 10);
        if (i < 3) out[n++] = '.';
    }
    out[n] = 0;
}

bool parse_ip(const char* s, uint32_t& ip) {
    uint32_t r = 0;
    for (int i = 0; i < 4; ++i) {
        if (*s < '0' || *s > '9') return false;
        unsigned v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + unsigned(*s++ - '0'); if (v > 255) return false; }
        r |= v << (8 * i);
        if (i < 3) { if (*s != '.') return false; ++s; }
    }
    if (*s) return false;
    ip = r;
    return true;
}

bool ping(uint32_t ip, uint16_t seq, uint32_t& rtt_ms, uint32_t timeout_ms) {
    if (!g_configured) return false;
    uint8_t p[40];
    put16(p, 0x0800); put16(p + 2, 0); put16(p + 4, kPingId); put16(p + 6, seq);
    for (int i = 8; i < 40; ++i) p[i] = uint8_t('a' + (i - 8) % 26);
    put16(p + 2, checksum_fold(checksum_add(0, p, 40)));
    g_ping_wait_seq = seq;
    g_ping_got = false;
    const uint64_t start = now_ms();
    if (!send_ip(ip, PROTO_ICMP, p, 40)) return false;
    while (now_ms() - start < timeout_ms) {
        if (g_ping_got) { rtt_ms = uint32_t(now_ms() - start); return true; }
        sched::sleep_ms(10);
    }
    return false;
}

bool resolve(const char* name, uint32_t& ip, ResolveError* why) {
    ResolveError dummy;
    ResolveError& err = why ? *why : dummy;
    err = ResolveError::Offline;
    if (parse_ip(name, ip)) return true;
    if (!g_configured || !g_dns) return false;
    err = ResolveError::NoName;
    uint8_t q[300];
    zero(q, 12);
    const uint16_t id = uint16_t(random32());
    put16(q, id); q[2] = 0x01;                          // рекурсивний запит
    put16(q + 4, 1);
    int o = 12;
    const char* p = name;
    while (*p && o < 280) {                             // "www.example.com" -> 3www7example3com0
        const char* dot = p;
        while (*dot && *dot != '.') ++dot;
        const int l = int(dot - p);
        if (l == 0 || l > 63) return false;
        q[o++] = uint8_t(l);
        for (int i = 0; i < l; ++i) q[o++] = uint8_t(p[i]);
        p = *dot ? dot + 1 : dot;
    }
    q[o++] = 0;
    put16(q + o, 1); put16(q + o + 2, 1); o += 4;       // тип A, клас IN
    err = ResolveError::NoReply;
    for (int attempt = 0; attempt < 3; ++attempt) {
        g_dns_id = id;
        g_dns_done = false;
        if (!send_udp(g_dns, kDnsPort, 53, q, uint16_t(o))) continue;
        for (int i = 0; i < 200 && !g_dns_done; ++i) sched::sleep_ms(10);
        if (!g_dns_done) continue;
        if (g_dns_answer) { ip = g_dns_answer; return true; }
        if (g_dns_rcode == 0 || g_dns_rcode == 3) { err = ResolveError::NoName; return false; }
        sched::sleep_ms(300);                           // збій на сервері DNS — спробувати ще раз
    }
    return false;
}

int tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ms) {
    if (!g_configured) return -1;
    int id = -1;
    {
        IrqGuard guard;
        for (int i = 0; i < kMaxSockets; ++i) if (!g_sock[i].used) { id = i; break; }
        if (id < 0) return -1;
        Socket& s = g_sock[id];
        uint8_t* rx = s.rx; uint8_t* tx = s.tx;
        Socket::Ooo* ooo = s.ooo; uint8_t* ooo_data = s.ooo_data;
        s = Socket{};
        s.rx = rx; s.tx = tx; s.ooo = ooo; s.ooo_data = ooo_data;
        if (s.ooo) for (int k = 0; k < kOoo; ++k) s.ooo[k].used = false;
        s.used = true;
        s.remote_ip = ip; s.remote_port = port;
        s.local_port = g_next_port++;
        if (g_next_port > 65000) g_next_port = 49152;
        s.snd_una = s.snd_nxt = random32();
        s.state = Tcp::SynSent;
    }
    Socket& s = g_sock[id];
    if (!s.rx) s.rx = new uint8_t[kRxBuf];
    if (!s.tx) s.tx = new uint8_t[kTxBuf];
    if (!s.ooo_data) {
        auto* d = new uint8_t[kOoo * kSeg];
        auto* m = new Socket::Ooo[kOoo];
        for (int k = 0; k < kOoo; ++k) m[k].used = false;
        IrqGuard guard;
        s.ooo_data = d; s.ooo = m;
    }
    uint8_t mac[6];
    if (!resolve_mac(ip, mac)) { s.used = false; return -1; }   // заодно наповнює ARP
    { IrqGuard guard; s.rto_at = now_ms() + 1000; }
    tcp_output(s, SYN, s.snd_una, nullptr, 0);
    const uint64_t start = now_ms();
    while (now_ms() - start < timeout_ms) {
        if (s.state == Tcp::Established) return id;
        if (s.reset || s.state == Tcp::Closed) break;
        sched::sleep_ms(10);
    }
    s.used = false;
    return -1;
}

int64_t tcp_send(int id, const void* data, uint64_t len) {
    if (id < 0 || id >= kMaxSockets || !g_sock[id].used) return -1;
    Socket& s = g_sock[id];
    const auto* src = static_cast<const uint8_t*>(data);
    uint64_t sent = 0;
    const uint64_t start = now_ms();
    while (sent < len) {
        if (s.reset || (s.state != Tcp::Established && s.state != Tcp::CloseWait)) return sent ? int64_t(sent) : -1;
        {
            IrqGuard guard;
            while (sent < len && s.tx_len < kTxBuf) s.tx[s.tx_len++] = src[sent++];
            tcp_push(s);
        }
        if (sent < len) {
            if (now_ms() - start > 20000) break;         // сервер не приймає — здаємось
            sched::sleep_ms(10);
        }
    }
    return int64_t(sent);
}

int64_t tcp_recv(int id, void* buf, uint64_t len, uint32_t timeout_ms) {
    const int64_t r = tcp_recv_ex(id, buf, len, timeout_ms);
    return r == -5 ? -1 : r;
}

int64_t tcp_recv_ex(int id, void* buf, uint64_t len, uint32_t timeout_ms) {
    if (id < 0 || id >= kMaxSockets || !g_sock[id].used) return -1;
    Socket& s = g_sock[id];
    const uint64_t start = now_ms();
    for (;;) {
        {
            IrqGuard guard;
            if (s.rx_len) {
                uint64_t n = s.rx_len < len ? s.rx_len : len;
                auto* dst = static_cast<uint8_t*>(buf);
                const bool was_full = s.rx_len > kRxBuf / 2;
                for (uint64_t i = 0; i < n; ++i) dst[i] = s.rx[(s.rx_head + i) % kRxBuf];
                s.rx_head = uint32_t((s.rx_head + n) % kRxBuf);
                s.rx_len -= uint32_t(n);
                if (was_full) tcp_output(s, ACK, s.snd_nxt, nullptr, 0);   // повідомити про звільнене вікно
                return int64_t(n);
            }
            if (s.peer_fin) return 0;
            if (s.reset || s.state == Tcp::Closed) return -1;
        }
        if (now_ms() - start >= timeout_ms) return -5;
        sched::sleep_ms(10);
    }
}

void tcp_close(int id) {
    if (id < 0 || id >= kMaxSockets || !g_sock[id].used) return;
    Socket& s = g_sock[id];
    {
        IrqGuard guard;
        if (s.state == Tcp::Established || s.state == Tcp::CloseWait) {
            s.state = s.state == Tcp::Established ? Tcp::FinWait1 : Tcp::LastAck;
            tcp_output(s, FIN | ACK, s.snd_nxt, nullptr, 0);
            s.snd_nxt += 1;
            s.fin_sent = true;
            s.rto_at = now_ms() + 1000;
        }
    }
    // Чекаємо підтвердження недовго, далі звільняємо (TIME_WAIT спрощено).
    for (int i = 0; i < 100; ++i) {
        if (s.state == Tcp::Closed || s.state == Tcp::TimeWait || s.state == Tcp::FinWait2) break;
        sched::sleep_ms(10);
    }
    IrqGuard guard;
    s.used = false;
    s.state = Tcp::Closed;
}

} // namespace net
