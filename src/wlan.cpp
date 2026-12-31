// Wi-Fi-станція: підключення до точки доступу (IEEE 802.11: автентифікація, асоціація),
// WPA2-Personal (IEEE 802.11 розділ 12.7: PSK, чотириетапне рукостискання, ключ групи)
// і шифрування CCMP. Кадри даних перетворюються на Ethernet для мережевого стеку.
#include "wifi.hpp"
#include "wifi_hw.hpp"
#include "netdev.hpp"
#include "net.hpp"
#include "crypto.hpp"
#include "timer.hpp"
#include "lock.hpp"
#include "vfs.hpp"
#include "console.hpp"
#include "scheduler.hpp"

namespace wifi {

namespace {

void copy(void* d, const void* s, int n) { auto* a = static_cast<uint8_t*>(d); auto* b = static_cast<const uint8_t*>(s); for (int i = 0; i < n; ++i) a[i] = b[i]; }
void zero(void* d, int n) { auto* a = static_cast<volatile uint8_t*>(d); for (int i = 0; i < n; ++i) a[i] = 0; }
bool same(const uint8_t* a, const uint8_t* b, int n) { for (int i = 0; i < n; ++i) if (a[i] != b[i]) return false; return true; }
int cmp(const uint8_t* a, const uint8_t* b, int n) { for (int i = 0; i < n; ++i) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1; return 0; }
int slen(const char* s) { int n = 0; while (s[n]) ++n; return n; }
uint64_t now_ms() { return timer::ticks() * 10; }
void put16be(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
uint16_t be16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }

const uint8_t kBroadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
const uint8_t kSnap[6] = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00};

// ---- Стан підключення -------------------------------------------------------------------
enum class State { Idle, Auth, Assoc, Handshake, Connected };
State g_state = State::Idle;
// Зв'язок з точкою доступу: коли востаннє щось від неї чули, чи вже питали "ти тут?".
uint64_t g_last_heard = 0;
bool g_probed = false;
bool g_user_left = false;          // користувач сам натиснув Disconnect — не підключатися самим
const char* g_cstatus = "not connected";
Event g_event = nullptr;

char g_ssid[33];
uint8_t g_bssid[6];
int g_channel = 0;
bool g_secure = false;
uint8_t g_pmk[32];
bool g_have_pmk = false;
uint64_t g_deadline = 0;
int g_tries = 0;
uint16_t g_aid = 0;

// Ключі WPA2.
uint8_t g_kck[16], g_kek[16];
crypto::Aes128 g_tk, g_gtk;
bool g_tk_ok = false, g_gtk_ok = false;
int g_gtk_id = 1;
uint8_t g_anonce[32], g_snonce[32];
uint8_t g_replay[8];
bool g_replay_ok = false;
int g_msg1_count = 0;
uint8_t g_eapol_ver = 1;
uint64_t g_tx_pn = 0;                  // лічильник пакетів CCMP (не можна повторювати з одним ключем)
uint64_t g_rx_pn = 0, g_rx_gpn = 0;
uint16_t g_seq = 0;

void event(const char* title, const char* text) { if (g_event) g_event(title, text); }
void set_status(const char* s) { g_cstatus = s; }

uint16_t next_seq() { IrqGuard g; g_seq = uint16_t((g_seq + 1) & 0xfff); return uint16_t(g_seq << 4); }

// Випадкові байти: лічильник тактів процесора, перемішаний SHA-1 (для SNonce цього досить:
// значення має бути неповторним, а не секретним).
void random_bytes(uint8_t* out, int n) {
    static uint64_t counter = 0;
    while (n > 0) {
        uint32_t lo, hi;
        asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
        uint8_t in[32];
        const uint64_t t = (uint64_t(hi) << 32) | lo;
        copy(in, &t, 8);
        ++counter;
        copy(in + 8, &counter, 8);
        copy(in + 16, hw_mac(), 6);
        const uint64_t tk = timer::ticks();
        copy(in + 22, &tk, 8);
        uint8_t h[20];
        crypto::sha1(in, 30, h);
        const int k = n < 20 ? n : 20;
        copy(out, h, k);
        out += k; n -= k;
    }
}

// ---- Збережені мережі (файл: "SSID<tab>PMK у hex[<tab>manual]" по рядку) --------------
// Порядок у файлі — пріоритет: з кількох знайомих мереж поруч підключаємось до вищої.
// "manual" — не підключатися самому (лише коли користувач вибере мережу).
constexpr int kMaxSaved = 16;
char g_store[64] = "";
struct Saved { char ssid[33]; uint8_t pmk[32]; bool autoc; };
Saved g_saved[kMaxSaved];
int g_saved_count = 0;
bool g_saved_loaded = false;

int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

void load_saved() {
    if (g_saved_loaded || !g_store[0]) return;
    g_saved_loaded = true;
    static char buf[2048];
    const int64_t n = vfs::read(g_store, 0, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    for (int64_t i = 0; i < n && g_saved_count < kMaxSaved;) {
        int64_t j = i;
        while (j < n && buf[j] != '\n') ++j;
        int64_t tab = i;
        while (tab < j && buf[tab] != '\t') ++tab;
        const int64_t rest = j - tab - 1;
        if (tab < j && (rest == 64 || (rest > 65 && buf[tab + 65] == '\t')) && tab - i <= 32) {
            Saved& s = g_saved[g_saved_count];
            int k = 0;
            for (int64_t p = i; p < tab; ++p) s.ssid[k++] = buf[p];
            s.ssid[k] = 0;
            bool ok = true;
            for (int b = 0; b < 32; ++b) {
                const int h = hexval(buf[tab + 1 + 2 * b]), l = hexval(buf[tab + 2 + 2 * b]);
                if (h < 0 || l < 0) ok = false;
                s.pmk[b] = uint8_t(h * 16 + l);
            }
            s.autoc = !(rest > 65 && buf[tab + 66] == 'm');
            if (ok) ++g_saved_count;
        }
        i = j + 1;
    }
}

void write_saved() {
    if (!g_store[0]) return;
    static char buf[2048];
    int n = 0;
    const char* hx = "0123456789abcdef";
    for (int i = 0; i < g_saved_count; ++i) {
        for (const char* p = g_saved[i].ssid; *p; ++p) buf[n++] = *p;
        buf[n++] = '\t';
        for (int b = 0; b < 32; ++b) { buf[n++] = hx[g_saved[i].pmk[b] >> 4]; buf[n++] = hx[g_saved[i].pmk[b] & 15]; }
        if (!g_saved[i].autoc) { const char* m = "\tmanual"; while (*m) buf[n++] = *m++; }
        buf[n++] = '\n';
    }
    vfs::Entry e;
    if (!vfs::stat(g_store, e)) { if (!vfs::create(g_store)) return; }
    else vfs::truncate(g_store);
    if (n) vfs::write(g_store, 0, buf, uint64_t(n));
}

Saved* find_saved(const char* ssid) {
    load_saved();
    for (int i = 0; i < g_saved_count; ++i) {
        int k = 0;
        while (g_saved[i].ssid[k] && g_saved[i].ssid[k] == ssid[k]) ++k;
        if (!g_saved[i].ssid[k] && !ssid[k]) return &g_saved[i];
    }
    return nullptr;
}

Saved* add_saved(const char* ssid) {
    Saved* s = find_saved(ssid);
    if (s) return s;
    if (g_saved_count == kMaxSaved) { for (int i = 1; i < kMaxSaved; ++i) g_saved[i - 1] = g_saved[i]; --g_saved_count; }
    s = &g_saved[g_saved_count++];
    int k = 0;
    for (; ssid[k] && k < 32; ++k) s->ssid[k] = ssid[k];
    s->ssid[k] = 0;
    s->autoc = true;
    return s;
}

void remember() {
    Saved* s = add_saved(g_ssid);
    copy(s->pmk, g_pmk, 32);
    write_saved();
}

// ---- Прийом для мережевого стеку (кільце готових кадрів Ethernet) ---------------------
constexpr int kRing = 32;
struct RxFrame { uint16_t len; uint8_t data[1600]; };
RxFrame g_ring[kRing];
volatile int g_ring_head = 0, g_ring_tail = 0;

void push_eth(const uint8_t* dst, const uint8_t* src, const uint8_t* type_and_payload, int len) {
    if (len + 12 > 1600) return;
    IrqGuard g;
    const int next = (g_ring_head + 1) % kRing;
    if (next == g_ring_tail) return;                      // мережевий стек не встигає — губимо
    RxFrame& f = g_ring[g_ring_head];
    copy(f.data, dst, 6);
    copy(f.data + 6, src, 6);
    copy(f.data + 12, type_and_payload, len);
    f.len = uint16_t(12 + len);
    g_ring_head = next;
}

// ---- Відправлення ----------------------------------------------------------------------
// Кадри відправляють і потік wifi, і мережевий стек; спільні буфер і лічильники захищаємо
// простим замком (з перериваннями увімкненими: відправлення по USB чекає).
volatile bool g_tx_busy = false;
struct TxLock {
    TxLock() { for (;;) { { IrqGuard g; if (!g_tx_busy) { g_tx_busy = true; return; } } sched::yield(); } }
    ~TxLock() { g_tx_busy = false; }
};

uint8_t g_tx[2400];

void send_mgmt(uint8_t subtype, const uint8_t* body, int body_len) {
    TxLock lock;
    uint8_t* f = g_tx;
    f[0] = uint8_t(subtype << 4);                          // тип 0 — керування
    f[1] = 0;
    f[2] = f[3] = 0;
    copy(f + 4, g_bssid, 6);
    copy(f + 10, hw_mac(), 6);
    copy(f + 16, g_bssid, 6);
    const uint16_t sc = next_seq();
    f[22] = uint8_t(sc); f[23] = uint8_t(sc >> 8);
    copy(f + 24, body, body_len);
    hw_send(f, 24 + body_len, true);
}

// Кадр даних до точки доступу: заголовок 802.11 + LLC/SNAP + дані, за потреби — CCMP.
bool send_data(const uint8_t* dst, uint16_t ethertype, const uint8_t* payload, int len, bool encrypt) {
    static uint8_t f[2400];
    if (len > 2304) return false;
    TxLock lock;
    f[0] = 0x08;                                            // дані
    f[1] = uint8_t(0x01 | (encrypt ? 0x40 : 0));            // ToDS, Protected
    f[2] = f[3] = 0;
    copy(f + 4, g_bssid, 6);
    copy(f + 10, hw_mac(), 6);
    copy(f + 16, dst, 6);
    const uint16_t sc = next_seq();
    f[22] = uint8_t(sc); f[23] = uint8_t(sc >> 8);
    int pos = 24;
    uint8_t* body;
    if (encrypt) {
        const uint64_t pn = ++g_tx_pn;
        f[24] = uint8_t(pn); f[25] = uint8_t(pn >> 8); f[26] = 0; f[27] = 0x20;   // ExtIV, ключ 0
        f[28] = uint8_t(pn >> 16); f[29] = uint8_t(pn >> 24); f[30] = uint8_t(pn >> 32); f[31] = uint8_t(pn >> 40);
        pos = 32;
    }
    body = f + pos;
    copy(body, kSnap, 6);
    body[6] = uint8_t(ethertype >> 8); body[7] = uint8_t(ethertype);
    copy(body + 8, payload, len);
    int body_len = 8 + len;
    if (encrypt) {
        const uint64_t pn = g_tx_pn;
        uint8_t nonce[13];
        nonce[0] = 0;                                       // пріоритет (не QoS)
        copy(nonce + 1, hw_mac(), 6);
        for (int i = 0; i < 6; ++i) nonce[7 + i] = uint8_t(pn >> (8 * (5 - i)));
        uint8_t aad[22];
        aad[0] = uint8_t(f[0] & 0x8f);                      // підтип замасковано
        aad[1] = uint8_t((f[1] & ~0x38) | 0x40);            // без Retry/PwrMgt/MoreData, з Protected
        copy(aad + 2, f + 4, 18);                           // A1, A2, A3
        aad[20] = uint8_t(f[22] & 0x0f); aad[21] = 0;       // лише номер фрагмента
        crypto::ccm_encrypt(g_tk, nonce, aad, 22, body, body_len, body + body_len);
        body_len += 8;
    }
    return hw_send(f, pos + body_len, false);
}

// ---- Мережевий пристрій для стеку net -----------------------------------------------------
class WifiNet : public net::Device {
public:
    const char* name() const override { return "Wi-Fi"; }
    void mac(uint8_t out[6]) const override { copy(out, hw_mac(), 6); }
    bool link_up() const override { return g_state == State::Connected; }
    bool can_block() const override { return true; }
    bool send(const void* frame, uint16_t len) override {
        if (g_state != State::Connected || len < 14) return false;
        const auto* e = static_cast<const uint8_t*>(frame);
        return send_data(e, be16(e + 12), e + 14, len - 14, g_secure);
    }
    uint16_t receive(void* buf, uint16_t cap) override {
        IrqGuard g;
        if (g_ring_tail == g_ring_head) return 0;
        RxFrame& f = g_ring[g_ring_tail];
        const uint16_t n = f.len < cap ? f.len : cap;
        copy(buf, f.data, n);
        g_ring_tail = (g_ring_tail + 1) % kRing;
        return n;
    }
};
WifiNet g_netdev;

// ---- Підключення: автентифікація й асоціація ---------------------------------------------
void send_auth() {
    const uint8_t body[6] = {0, 0, 1, 0, 0, 0};             // відкрита система, крок 1, статус 0
    send_mgmt(11, body, 6);
}

const uint8_t kRsnIe[22] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                            1, 0, 0x00, 0x0f, 0xac, 2, 0, 0};   // WPA2-PSK, CCMP
uint8_t g_rsn_ie[22];

void send_assoc() {
    uint8_t b[128];
    int n = 0;
    const uint16_t cap = uint16_t(0x0001 | 0x0020 | 0x0400 | (g_secure ? 0x0010 : 0));   // ESS, короткі преамбула й слот
    b[n++] = uint8_t(cap); b[n++] = uint8_t(cap >> 8);
    b[n++] = 10; b[n++] = 0;                                // інтервал прослуховування
    const int sl = slen(g_ssid);
    b[n++] = 0; b[n++] = uint8_t(sl); copy(b + n, g_ssid, sl); n += sl;
    if (g_channel > 14) {                                   // 5 ГГц: лише OFDM (6 і 12, 24 — основні)
        const uint8_t rates[] = {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
        copy(b + n, rates, sizeof(rates)); n += sizeof(rates);
    } else {
        const uint8_t rates[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
        copy(b + n, rates, sizeof(rates)); n += sizeof(rates);
        const uint8_t ext[] = {50, 4, 0x30, 0x48, 0x60, 0x6c};
        copy(b + n, ext, sizeof(ext)); n += sizeof(ext);
    }
    if (g_secure) { copy(b + n, g_rsn_ie, 22); n += 22; }
    send_mgmt(0, b, n);
}

void fail(const char* why) {
    g_state = State::Idle;
    set_status(why);
    hw_leave();
    hw_pause_scan(false);
    net::detach(&g_netdev);
    event("Wi-Fi", why);
}

// ---- WPA2: чотириетапне рукостискання (IEEE 802.11 12.7.6) ----------------------------------
void send_eapol_key(uint16_t key_info, const uint8_t* nonce, const uint8_t* key_data, int kd_len, bool encrypt) {
    uint8_t e[256];
    const int body_len = 95 + kd_len;
    e[0] = g_eapol_ver; e[1] = 3;                           // EAPOL-Key
    put16be(e + 2, uint16_t(body_len));
    uint8_t* k = e + 4;
    zero(k, 95);
    k[0] = 2;                                                // RSN
    put16be(k + 1, key_info);
    copy(k + 5, g_replay, 8);
    if (nonce) copy(k + 13, nonce, 32);
    put16be(k + 93, uint16_t(kd_len));
    if (kd_len) copy(k + 95, key_data, kd_len);
    uint8_t mic[20];
    crypto::hmac_sha1(g_kck, 16, e, 4 + body_len, mic);
    copy(k + 77, mic, 16);
    send_data(g_bssid, 0x888E, e, 4 + body_len, encrypt);
}

void derive_ptk() {
    uint8_t data[76];
    const uint8_t* me = hw_mac();
    const bool ap_first = cmp(g_bssid, me, 6) < 0;
    copy(data, ap_first ? g_bssid : me, 6);
    copy(data + 6, ap_first ? me : g_bssid, 6);
    const bool an_first = cmp(g_anonce, g_snonce, 32) < 0;
    copy(data + 12, an_first ? g_anonce : g_snonce, 32);
    copy(data + 44, an_first ? g_snonce : g_anonce, 32);
    uint8_t ptk[48];
    crypto::prf_sha1(g_pmk, 32, "Pairwise key expansion", data, 76, ptk, 48);
    copy(g_kck, ptk, 16);
    copy(g_kek, ptk + 16, 16);
    g_tk.set_key(ptk + 32);
    zero(ptk, 48);
}

bool check_mic(uint8_t* e, int len) {
    uint8_t* mic = e + 4 + 77;
    uint8_t saved[16];
    copy(saved, mic, 16);
    zero(mic, 16);
    uint8_t calc[20];
    crypto::hmac_sha1(g_kck, 16, e, len, calc);
    copy(mic, saved, 16);
    return same(calc, saved, 16);
}

// Знайти GTK серед даних ключа (KDE типу 1 з OUI 00-0F-AC).
bool take_gtk(const uint8_t* kd, int len) {
    for (int i = 0; i + 2 <= len;) {
        const int id = kd[i], l = kd[i + 1];
        if (i + 2 + l > len) break;
        if (id == 0xdd && l >= 6 + 16 && kd[i + 2] == 0x00 && kd[i + 3] == 0x0f && kd[i + 4] == 0xac && kd[i + 5] == 1) {
            g_gtk_id = kd[i + 6] & 3;
            g_gtk.set_key(kd + i + 8);
            g_gtk_ok = true;
            g_rx_gpn = 0;
            return true;
        }
        if (id == 0xdd && l == 0) break;                    // доповнення
        i += 2 + l;
    }
    return false;
}

void handle_eapol(uint8_t* e, int len, bool was_encrypted) {
    if (len < 4 + 95 || e[1] != 3) return;
    uint8_t* k = e + 4;
    if (k[0] != 2) return;                                   // лише RSN
    const uint16_t info = be16(k + 1);
    const int kd_len = be16(k + 93);
    if (4 + 95 + kd_len > len) return;
    const bool pairwise = info & (1 << 3), ack = info & (1 << 7), mic = info & (1 << 8),
               install = info & (1 << 6), encrypted = info & (1 << 12);
    if ((info & 7) != 2) { fail("Wi-Fi: unsupported key type (not WPA2-AES)"); return; }
    // Лічильник повторів має тільки зростати.
    if (g_replay_ok && mic && cmp(k + 5, g_replay, 8) <= 0) return;

    if (pairwise && ack && !mic) {                           // повідомлення 1
        if (g_state != State::Handshake && g_state != State::Connected) return;
        g_eapol_ver = e[0];
        if (++g_msg1_count > 3) { fail("Wi-Fi: wrong password?"); return; }
        copy(g_anonce, k + 13, 32);
        random_bytes(g_snonce, 32);
        copy(g_replay, k + 5, 8);
        derive_ptk();
        send_eapol_key(uint16_t(2 | (1 << 3) | (1 << 8)), g_snonce, g_rsn_ie, 22, was_encrypted);
        set_status("checking password");
        g_deadline = now_ms() + 3000;
        return;
    }
    if (pairwise && ack && mic && install) {                 // повідомлення 3
        if (!check_mic(e, 4 + 95 + kd_len)) { fail("Wi-Fi: wrong password"); return; }
        copy(g_replay, k + 5, 8);
        g_replay_ok = true;
        if (encrypted && kd_len >= 24) {
            static uint8_t plain[256];
            if (kd_len - 8 > int(sizeof(plain)) || !crypto::aes_unwrap(g_kek, k + 95, kd_len, plain)) {
                fail("Wi-Fi: could not decrypt group key"); return;
            }
            take_gtk(plain, kd_len - 8);
        }
        send_eapol_key(uint16_t(2 | (1 << 3) | (1 << 8) | (1 << 9)), nullptr, nullptr, 0, was_encrypted);
        g_tk_ok = true;
        g_tx_pn = 0;
        g_rx_pn = 0;
        if (g_state != State::Connected) {
            g_state = State::Connected;
            g_last_heard = now_ms();
            set_status("connected");
            remember();
            net::attach(&g_netdev);
            event("Wi-Fi connected", g_ssid);
        }
        return;
    }
    if (!pairwise && ack && mic && encrypted) {             // оновлення ключа групи
        if (!check_mic(e, 4 + 95 + kd_len)) return;
        copy(g_replay, k + 5, 8);
        static uint8_t plain[256];
        if (kd_len >= 24 && kd_len - 8 <= int(sizeof(plain)) && crypto::aes_unwrap(g_kek, k + 95, kd_len, plain))
            take_gtk(plain, kd_len - 8);
        send_eapol_key(uint16_t(2 | (1 << 8) | (1 << 9)), nullptr, nullptr, 0, true);
    }
}

// ---- Прийом кадрів даних ------------------------------------------------------------------
uint32_t g_rx_data = 0, g_rx_eapol = 0;     // для команди wifi: що дійшло від точки
void handle_data(const uint8_t* f, int len) {
    const uint8_t fc0 = f[0], fc1 = f[1];
    if ((fc1 & 3) != 2) return;                              // лише "від точки доступу"
    if (!same(f + 10, g_bssid, 6)) return;
    ++g_rx_data;
    const uint8_t* a1 = f + 4;
    const uint8_t* sa = f + 16;
    const bool group = a1[0] & 1;
    if (!group && !same(a1, hw_mac(), 6)) return;
    const int subtype = (fc0 >> 4) & 15;
    if (subtype & 4) return;                                 // без даних (Null)
    const bool qos = subtype & 8;
    int hdr = 24 + (qos ? 2 : 0);
    if (len < hdr + 8) return;
    static uint8_t body[2400];
    int blen;
    bool was_encrypted = false;
    if (fc1 & 0x40) {                                        // зашифровано CCMP
        if (len < hdr + 16) return;
        const uint8_t* ccmp = f + hdr;
        if (!(ccmp[3] & 0x20)) return;
        const int keyid = ccmp[3] >> 6;
        const uint64_t pn = uint64_t(ccmp[0]) | (uint64_t(ccmp[1]) << 8) | (uint64_t(ccmp[4]) << 16) |
                            (uint64_t(ccmp[5]) << 24) | (uint64_t(ccmp[6]) << 32) | (uint64_t(ccmp[7]) << 40);
        crypto::Aes128* key;
        uint64_t* last;
        if (group) { if (!g_gtk_ok || keyid != g_gtk_id) return; key = &g_gtk; last = &g_rx_gpn; }
        else { if (!g_tk_ok) return; key = &g_tk; last = &g_rx_pn; }
        if (pn <= *last && *last) return;                    // повтор — відкинути
        blen = len - hdr - 16;
        if (blen <= 0 || blen > int(sizeof(body))) return;
        copy(body, f + hdr + 8, blen);
        uint8_t nonce[13];
        nonce[0] = qos ? uint8_t(f[24] & 0x0f) : 0;
        copy(nonce + 1, f + 10, 6);                          // A2
        for (int i = 0; i < 6; ++i) nonce[7 + i] = uint8_t(pn >> (8 * (5 - i)));
        uint8_t aad[24];
        aad[0] = uint8_t(fc0 & 0x8f);
        aad[1] = uint8_t((fc1 & ~0x38) | 0x40);
        if (qos) aad[1] = uint8_t(aad[1] & ~0x80);
        copy(aad + 2, f + 4, 18);
        aad[20] = uint8_t(f[22] & 0x0f); aad[21] = 0;
        int aad_len = 22;
        if (qos) { aad[22] = uint8_t(f[24] & 0x0f); aad[23] = 0; aad_len = 24; }
        if (!crypto::ccm_decrypt(*key, nonce, aad, aad_len, body, blen, f + len - 8)) return;
        *last = pn;
        was_encrypted = true;
    } else {
        blen = len - hdr;
        if (blen > int(sizeof(body))) return;
        copy(body, f + hdr, blen);
    }
    if (blen < 8 || !same(body, kSnap, 6)) return;
    const uint16_t type = be16(body + 6);
    if (type == 0x888E) { ++g_rx_eapol; handle_eapol(body + 8, blen - 8, was_encrypted); return; }
    if (g_state != State::Connected) return;
    if (g_secure && !was_encrypted) return;                  // у захищеній мережі відкриті кадри не приймаємо
    push_eth(a1, sa, body + 6, blen - 6);
}

void start_connect(const Network& n, const uint8_t* pmk) {
    copy(g_ssid, n.ssid, 33);
    copy(g_bssid, n.bssid, 6);
    g_channel = n.channel;
    g_secure = n.secured;
    if (pmk) { copy(g_pmk, pmk, 32); g_have_pmk = true; }
    copy(g_rsn_ie, kRsnIe, 22);
    g_rsn_ie[7] = n.group_cipher ? n.group_cipher : 4;     // шифр групи — як у точки доступу
    g_tk_ok = g_gtk_ok = g_replay_ok = false;
    g_msg1_count = 0;
    g_rx_data = g_rx_eapol = 0;
    g_tries = 0;
    hw_pause_scan(true);
    hw_set_channel(g_channel);
    hw_join(g_bssid);
    g_state = State::Auth;
    set_status("connecting");
    send_auth();
    g_deadline = now_ms() + 400;
}

Network g_pending_net;
uint8_t g_pending_pmk[32];
volatile bool g_pending = false, g_pending_disconnect = false;

void send_probe() {                // запит до нашої точки: відповідь прийде адресно нам
    uint8_t b[64];
    int n = 0;
    const int sl = slen(g_ssid);
    b[n++] = 0; b[n++] = uint8_t(sl);
    copy(b + n, g_ssid, sl); n += sl;
    const uint8_t rates[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
    copy(b + n, rates, sizeof(rates)); n += sizeof(rates);
    send_mgmt(4, b, n);
}

} // namespace

// ---- Події від драйвера -------------------------------------------------------------------
void wlan_on_frame(const uint8_t* f, int len, int) {
    if (len < 24 || g_state == State::Idle) return;
    if (same(f + 10, g_bssid, 6)) { g_last_heard = now_ms(); g_probed = false; }   // будь-який кадр від нашої точки
    const int type = (f[0] >> 2) & 3, subtype = (f[0] >> 4) & 15;
    if (type == 2) { handle_data(f, len); return; }
    if (type != 0 || !same(f + 16, g_bssid, 6) || !same(f + 4, hw_mac(), 6)) return;
    const uint8_t* b = f + 24;
    const int bl = len - 24;
    if (subtype == 11 && g_state == State::Auth && bl >= 6) {            // відповідь на автентифікацію
        const uint16_t seq = uint16_t(b[2] | (b[3] << 8)), status = uint16_t(b[4] | (b[5] << 8));
        if (seq != 2) return;
        if (status) { fail("Wi-Fi: router refused (authentication)"); return; }
        g_state = State::Assoc;
        g_tries = 0;
        set_status("associating");
        send_assoc();
        g_deadline = now_ms() + 400;
    } else if ((subtype == 1 || subtype == 3) && g_state == State::Assoc && bl >= 6) {   // асоціація
        const uint16_t status = uint16_t(b[2] | (b[3] << 8));
        if (status) { fail("Wi-Fi: router refused (association)"); return; }
        g_aid = uint16_t((b[4] | (b[5] << 8)) & 0x3fff);
        hw_assoc(g_aid);                                     // адаптеру: тепер ми в мережі (Intel — RXON)
        if (!g_secure) {
            g_state = State::Connected;
            set_status("connected");
            net::attach(&g_netdev);
            event("Wi-Fi connected", g_ssid);
            return;
        }
        g_state = State::Handshake;
        set_status("waiting for keys");
        g_deadline = now_ms() + 3000;
    } else if ((subtype == 12 || subtype == 10) && g_state != State::Idle) {   // від'єднали
        const bool was = g_state == State::Connected;
        fail(was ? "Wi-Fi: disconnected by the router" : "Wi-Fi: router refused the connection");
    }
}

void wlan_tick() {
    if (g_pending_disconnect) {
        g_pending_disconnect = false;
        if (g_state != State::Idle) {
            const uint8_t reason[2] = {3, 0};                // "залишаю мережу"
            send_mgmt(12, reason, 2);
            g_state = State::Idle;
            g_user_left = true;                              // сам вийшов — сам і підключиться
            set_status("not connected");
            hw_leave();
            hw_pause_scan(false);
            net::detach(&g_netdev);
        }
    }
    if (g_pending) {
        g_pending = false;
        start_connect(g_pending_net, g_pending_pmk);
        zero(g_pending_pmk, 32);
    }
    if (g_state == State::Connected) {
        // Точка доступу мовчить: через 6 с питаємо її, через 15 с вважаємо зв'язок утраченим —
        // тоді Zoria знову шукає мережі й сама підключається до збереженої (wlan_scan_done).
        const uint64_t quiet = now_ms() - g_last_heard;
        if (quiet > 6000 && !g_probed) { g_probed = true; send_probe(); }
        if (quiet > 15000) { g_probed = false; fail("Wi-Fi: connection lost, reconnecting..."); }
        return;
    }
    if (g_state == State::Idle || now_ms() < g_deadline) return;
    if (g_state == State::Auth || g_state == State::Assoc) {
        if (++g_tries >= 4) { fail("Wi-Fi: router does not answer"); return; }
        if (g_state == State::Auth) send_auth(); else send_assoc();
        g_deadline = now_ms() + 400;
    } else if (g_state == State::Handshake) {
        fail(g_msg1_count ? "Wi-Fi: wrong password?" : "Wi-Fi: no keys from the router");
    }
}

void wlan_scan_done() {
    if (g_state != State::Idle || g_pending || g_user_left) return;
    load_saved();
    Network nets[32];
    const int n = networks(nets, 32);
    for (int k = 0; k < g_saved_count; ++k) {                // за пріоритетом зі списку відомих
        if (!g_saved[k].autoc) continue;
        for (int i = 0; i < n; ++i) {                        // список мереж — від найсильнішої
            int c = 0;
            while (nets[i].ssid[c] && nets[i].ssid[c] == g_saved[k].ssid[c]) ++c;
            if (nets[i].ssid[0] && !nets[i].ssid[c] && !g_saved[k].ssid[c]) { connect_saved(i); return; }
        }
    }
}

void wlan_adapter_gone() {
    if (g_state != State::Idle) { g_state = State::Idle; set_status("not connected"); net::detach(&g_netdev); }
}

// ---- Публічне ---------------------------------------------------------------------------
bool connect(int index, const char* password) {
    Network nets[32];
    const int n = networks(nets, 32);
    if (index < 0 || index >= n || !hw_ready()) return false;
    if (nets[index].secured) {
        if (!nets[index].wpa2) { event("Wi-Fi", "Only WPA2 networks are supported for now."); return false; }
        const int pl = slen(password);
        if (pl < 8 || pl > 63) { event("Wi-Fi", "The password must be 8 to 63 characters."); return false; }
        crypto::wpa_pmk(password, reinterpret_cast<const uint8_t*>(nets[index].ssid), uint32_t(slen(nets[index].ssid)), g_pending_pmk);
    }
    g_pending_net = nets[index];
    g_pending = true;
    g_user_left = false;
    set_status("connecting");
    return true;
}

bool connect_saved(int index) {
    Network nets[32];
    const int n = networks(nets, 32);
    if (index < 0 || index >= n || !hw_ready()) return false;
    Saved* s = find_saved(nets[index].ssid);
    if (!s && nets[index].secured) return false;
    if (s) copy(g_pending_pmk, s->pmk, 32);
    g_pending_net = nets[index];
    g_pending = true;
    g_user_left = false;
    set_status("connecting");
    return true;
}

bool is_saved(const char* ssid) { return find_saved(ssid) != nullptr; }

void forget(const char* ssid) {
    Saved* s = find_saved(ssid);
    if (!s) return;
    const int i = int(s - g_saved);
    for (int k = i + 1; k < g_saved_count; ++k) g_saved[k - 1] = g_saved[k];
    --g_saved_count;
    write_saved();
}

int saved_count() { load_saved(); return g_saved_count; }
bool saved_info(int i, char ssid[33], bool& autoc) {
    load_saved();
    if (i < 0 || i >= g_saved_count) return false;
    copy(ssid, g_saved[i].ssid, 33);
    autoc = g_saved[i].autoc;
    return true;
}
void saved_set_auto(int i, bool on) {
    load_saved();
    if (i < 0 || i >= g_saved_count) return;
    g_saved[i].autoc = on;
    write_saved();
}
void saved_move_up(int i) {
    load_saved();
    if (i <= 0 || i >= g_saved_count) return;
    const Saved t = g_saved[i]; g_saved[i] = g_saved[i - 1]; g_saved[i - 1] = t;
    write_saved();
}
bool save_password(const char* ssid, const char* password) {
    const int sl = slen(ssid), pl = slen(password);
    if (sl < 1 || sl > 32 || pl < 8 || pl > 63) return false;
    uint8_t pmk[32];
    crypto::wpa_pmk(password, reinterpret_cast<const uint8_t*>(ssid), uint32_t(sl), pmk);
    load_saved();
    Saved* s = add_saved(ssid);
    copy(s->pmk, pmk, 32);
    zero(pmk, 32);
    write_saved();
    return true;
}
void print_connect_log() {
    if (g_state == State::Idle && !g_ssid[0]) return;
    console.print("  last try: ").print(g_ssid).print(" ch ").dec(uint64_t(g_channel))
           .print(", data from router ").dec(g_rx_data).print(", key messages ").dec(g_rx_eapol)
           .print(" (first ").dec(uint64_t(g_msg1_count)).print(")\n");
}

void disconnect() { g_pending_disconnect = true; }
bool connected() { return g_state == State::Connected; }
bool connecting() { return g_pending || (g_state != State::Idle && g_state != State::Connected); }
const char* connected_ssid() { return g_state == State::Connected ? g_ssid : ""; }
const char* connect_status() { return g_cstatus; }

void set_store(const char* path) {
    int i = 0;
    for (; path[i] && i < 63; ++i) g_store[i] = path[i];
    g_store[i] = 0;
    g_saved_loaded = false;
    g_saved_count = 0;
}

void set_event_handler(Event e) { g_event = e; }

} // namespace wifi
