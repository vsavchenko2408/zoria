// Драйвер EHCI (USB 2.0). Регістри, біти і структури QH/qTD звірені з Linux:
// include/linux/usb/ehci_def.h, drivers/usb/host/ehci.h, ehci-hub.c (передача портів
// компаньйонам), та специфікацією EHCI 1.0 (розділи 3.5, 3.6, 4.8, 4.10).
//
// Як це працює в Зорі:
//  * лише асинхронний розклад (керуючі й bulk-передачі) — інтерфейсним ендпоінтам
//    миші вистачає UHCI;
//  * кільце черг (QH): голова (H=1) і по черзі на кожен ендпоінт пристрою;
//  * передачі синхронні: заповнили qTD, поставили в чергу, чекаємо завершення;
//  * дані йдуть через власні сторінки контролера (нижче 4 ГБ), тож буфер викликача
//    може бути будь-де.
#include "ehci.hpp"
#include "usbdev.hpp"
#include "usbmsd.hpp"
#include "wifi.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "console.hpp"
#include "lock.hpp"

namespace ehci {

namespace {

// ---- Регістри (ehci_def.h) ------------------------------------------------------------
constexpr uint32_t OP_CMD = 0x00, OP_STS = 0x04, OP_INTR = 0x08, OP_SEGMENT = 0x10,
                   OP_ASYNC = 0x18, OP_CONFIGFLAG = 0x40, OP_PORTSC = 0x44;
constexpr uint32_t CMD_RUN = 1u << 0, CMD_RESET = 1u << 1, CMD_ASE = 1u << 5, CMD_IAAD = 1u << 6,
                   CMD_ITC8 = 8u << 16;
constexpr uint32_t STS_IAA = 1u << 5, STS_HALT = 1u << 12, STS_ASS = 1u << 15;
constexpr uint32_t PORT_CONNECT = 1u << 0, PORT_CSC = 1u << 1, PORT_PE = 1u << 2, PORT_PEC = 1u << 3,
                   PORT_OCC = 1u << 5, PORT_RESET = 1u << 8, PORT_LS_MASK = 3u << 10,
                   PORT_POWER = 1u << 12, PORT_OWNER = 1u << 13;
constexpr uint32_t PORT_RWC_BITS = PORT_CSC | PORT_PEC | PORT_OCC;

// ---- qTD і QH (ehci.h) ---------------------------------------------------------------
constexpr uint32_t T_BIT = 1;                      // "кінець списку"
constexpr uint32_t Q_TYPE_QH = 1u << 1;
constexpr uint32_t QTD_TOGGLE = 1u << 31, QTD_IOC = 1u << 15;
constexpr uint32_t QTD_ACTIVE = 1u << 7, QTD_HALT = 1u << 6, QTD_DBE = 1u << 5,
                   QTD_BABBLE = 1u << 4, QTD_XACT = 1u << 3;
constexpr uint32_t PID_OUT = 0, PID_IN = 1, PID_SETUP = 2;
constexpr uint32_t QH_TOGGLE_CTL = 1u << 14, QH_HEAD = 1u << 15, QH_HIGH_SPEED = 2u << 12;

struct alignas(32) Qtd {
    volatile uint32_t next, alt_next, token;
    volatile uint32_t buf[5], buf_hi[5];
    uint32_t pad[3];
};
static_assert(sizeof(Qtd) == 64, "qTD layout");

struct alignas(32) Qh {
    volatile uint32_t next, info1, info2, current;
    // накладка (overlay) — апаратна копія поточного qTD
    volatile uint32_t qtd_next, alt_next, token;
    volatile uint32_t buf[5], buf_hi[5];
    uint32_t pad[7];
};
static_assert(sizeof(Qh) == 96, "QH layout");

constexpr int kQhs = 42, kTds = 60, kDataPages = 4;
constexpr uint32_t kMaxTransfer = kDataPages * 4096;

struct Controller;

constexpr int kMaxEps = 8;
struct EpQh { uint8_t ep; Qh* qh; };

}  // namespace
}  // namespace ehci

namespace usb {
struct Device {
    ehci::Controller* hc;
    uint8_t port, address, maxp0;
    bool gone;
    DeviceInfo info;
    ehci::Qh* ep0;
    ehci::EpQh eps[ehci::kMaxEps];
    int ep_count;
    uint8_t config[512];
    uint16_t config_len;
    char note[64];
    // Фоновий прийом: власний qTD і сторінки даних, щоб не заважати синхронним передачам.
    struct {
        ehci::Qh* qh;
        ehci::Qtd* td;
        uint64_t td_phys;
        uint8_t* data[ehci::kDataPages];
        uint64_t data_phys[ehci::kDataPages];
        uint32_t len;
        bool active;
    } async;
};
}  // namespace usb

namespace ehci {
namespace {

constexpr int kMaxPorts = 15;

struct Controller {
    uint8_t bus, dev, fn;
    volatile uint8_t* cap;
    volatile uint32_t* op;
    uint32_t nports;
    bool ok;
    // DMA-пам'ять: сторінка черг, сторінка qTD (+ пакет SETUP у хвості), сторінки даних.
    Qh* qhs; uint64_t qhs_phys;
    Qtd* tds; uint64_t tds_phys;
    uint8_t* setup; uint64_t setup_phys;
    uint8_t* data[kDataPages]; uint64_t data_phys[kDataPages];
    bool qh_used[kQhs];
    Qh* ring[kQhs];            // порядок у кільці (ring[0] — голова)
    int ring_count;
    volatile bool busy;        // одна передача за раз
    uint64_t last_use;         // тик останньої передачі (щоб вимкнути розклад у простої)
    uint8_t next_address;
    usb::Device* devices[kMaxPorts];
    char port_note[kMaxPorts][40];
};

constexpr int kMaxHc = 4;
constexpr uint64_t kMmioVirt = 0xFFFFD00000800000ull;   // той самий діапазон, що й раніше в usb.cpp
Controller g_hc[kMaxHc];
int g_count = 0;

inline void barrier() { asm volatile("mfence" ::: "memory"); }

uint32_t rd(Controller& c, uint32_t off) { return c.op[off / 4]; }
void wr(Controller& c, uint32_t off, uint32_t v) { c.op[off / 4] = v; }

uint32_t qh_phys(const Controller& c, const Qh* q) {
    return uint32_t(c.qhs_phys + uint64_t(reinterpret_cast<const uint8_t*>(q) - reinterpret_cast<const uint8_t*>(c.qhs)));
}
uint32_t td_phys(const Controller& c, const Qtd* t) {
    return uint32_t(c.tds_phys + uint64_t(reinterpret_cast<const uint8_t*>(t) - reinterpret_cast<const uint8_t*>(c.tds)));
}

void copy_str(char* dst, const char* s, int cap) {
    int i = 0;
    for (; s[i] && i < cap - 1; ++i) dst[i] = s[i];
    dst[i] = 0;
}

void zero(void* p, uint64_t n) { auto* b = static_cast<uint8_t*>(p); for (uint64_t i = 0; i < n; ++i) b[i] = 0; }
void copy(void* d, const void* s, uint64_t n) {
    auto* a = static_cast<uint8_t*>(d); auto* b = static_cast<const uint8_t*>(s);
    for (uint64_t i = 0; i < n; ++i) a[i] = b[i];
}

// ---- Кільце черг -----------------------------------------------------------------------
void relink(Controller& c) {
    // Кожна черга вказує на наступну, остання — на голову.
    for (int i = 0; i < c.ring_count; ++i)
        c.ring[i]->next = qh_phys(c, c.ring[(i + 1) % c.ring_count]) | Q_TYPE_QH;
    barrier();
}

// Дочекатися, поки контролер точно перестане дивитись на вилучені черги ("дзвінок" IAA).
void doorbell(Controller& c) {
    if (!(rd(c, OP_STS) & STS_ASS)) return;
    wr(c, OP_STS, STS_IAA);
    wr(c, OP_CMD, rd(c, OP_CMD) | CMD_IAAD);
    for (int i = 0; i < 100 && !(rd(c, OP_STS) & STS_IAA); ++i) sched::sleep_ms(1);
    wr(c, OP_STS, STS_IAA);
}

Qh* new_qh(Controller& c, uint32_t info1, uint32_t info2) {
    for (int i = 1; i < kQhs; ++i) {
        if (c.qh_used[i]) continue;
        c.qh_used[i] = true;
        Qh* q = &c.qhs[i];
        zero(q, sizeof(Qh));
        q->info1 = info1;
        q->info2 = info2;
        q->qtd_next = T_BIT;
        q->alt_next = T_BIT;
        q->token = 0;
        {
            IrqGuard g;
            c.ring[c.ring_count++] = q;
        }
        relink(c);
        return q;
    }
    return nullptr;
}

void free_qh(Controller& c, Qh* q) {
    if (!q) return;
    int k = -1;
    for (int i = 1; i < c.ring_count; ++i) if (c.ring[i] == q) k = i;
    if (k < 0) return;
    for (int i = k; i + 1 < c.ring_count; ++i) c.ring[i] = c.ring[i + 1];
    --c.ring_count;
    relink(c);
    doorbell(c);
    c.qh_used[q - c.qhs] = false;
}

// Зупинити незавершену передачу в черзі: вийняти чергу з кільця, дочекатися контролера,
// очистити накладку і повернути назад.
void cancel(Controller& c, Qh* q) {
    int k = -1;
    for (int i = 1; i < c.ring_count; ++i) if (c.ring[i] == q) k = i;
    if (k < 0) return;
    for (int i = k; i + 1 < c.ring_count; ++i) c.ring[i] = c.ring[i + 1];
    --c.ring_count;
    relink(c);
    doorbell(c);
    q->qtd_next = T_BIT;
    q->alt_next = T_BIT;
    q->token = q->token & QTD_TOGGLE;
    q->current = 0;
    barrier();
    c.ring[c.ring_count++] = q;
    relink(c);
}

// ---- Передачі -------------------------------------------------------------------------
void lock(Controller& c) {
    for (unsigned n = 0;; ++n) {
        {
            IrqGuard g;
            if (!c.busy) { c.busy = true; return; }
        }
        sched::sleep_ms(1);
    }
}
void unlock(Controller& c) { c.busy = false; }

// Асинхронний розклад: увімкнений контролер безперервно читає черги з пам'яті, а це
// заважає процесору засинати. Вмикаємо на час передач, вимикаємо після секунди тиші.
void schedule_on(Controller& c) {
    c.last_use = timer::ticks();
    if (rd(c, OP_CMD) & CMD_ASE) return;
    wr(c, OP_CMD, rd(c, OP_CMD) | CMD_ASE);
    for (int i = 0; i < 2000 && !(rd(c, OP_STS) & STS_ASS); ++i) sched::yield();
}

void schedule_idle(Controller& c) {
    if (!(rd(c, OP_CMD) & CMD_ASE) || timer::ticks() - c.last_use < 100) return;
    lock(c);
    wr(c, OP_CMD, rd(c, OP_CMD) & ~CMD_ASE);
    for (int i = 0; i < 20 && (rd(c, OP_STS) & STS_ASS); ++i) sched::sleep_ms(1);
    unlock(c);
}

// Заповнити qTD. buf_phys — фізичні адреси сторінок (по 4 КБ), дані починаються з початку першої.
void fill(Controller& c, Qtd& t, Qtd* next, uint32_t pid, uint32_t len, bool toggle, const uint64_t* pages) {
    t.next = next ? td_phys(c, next) : T_BIT;
    t.alt_next = T_BIT;
    for (int i = 0; i < 5; ++i) {
        t.buf[i] = (pages && i < kDataPages && uint32_t(i) * 4096 < len) ? uint32_t(pages[i]) : 0;
        t.buf_hi[i] = 0;
    }
    t.token = (toggle ? QTD_TOGGLE : 0) | (len << 16) | (3u << 10) | (pid << 8) | QTD_ACTIVE;
}

// Запустити ланцюжок first..last у черзі q і чекати. Повертає 0 або код помилки.
int run(Controller& c, Qh* q, Qtd* first, Qtd* last, uint32_t timeout_ms) {
    schedule_on(c);
    barrier();
    q->token = q->token & QTD_TOGGLE;                   // зняти Halted попередньої помилки
    q->alt_next = T_BIT;
    q->qtd_next = td_phys(c, first);                    // черга неактивна — контролер візьме звідси
    barrier();

    const uint64_t start = timer::ticks();
    const uint64_t limit = (timeout_ms + 9) / 10 + 1;   // тики по 10 мс
    unsigned spins = 0;
    for (;;) {
        // Помилка будь-де в ланцюжку зупиняє чергу.
        for (Qtd* t = first;; ++t) {
            const uint32_t tok = t->token;
            if (tok & QTD_HALT) return (tok & (QTD_BABBLE | QTD_DBE | QTD_XACT)) ? usb::kError : usb::kStall;
            if (t == last) break;
        }
        if (!(last->token & QTD_ACTIVE)) { c.last_use = timer::ticks(); return 0; }
        if (timer::ticks() - start > limit) { cancel(c, q); c.last_use = timer::ticks(); return usb::kTimeout; }
        // Перші кілька мілісекунд — швидко (yield), далі спимо, щоб не палити батарею.
        ++spins;
        if (spins < 2000) sched::yield(); else sched::sleep_ms(1);
    }
}

int do_control(usb::Device* d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index,
               void* data, uint16_t len, uint32_t timeout_ms) {
    Controller& c = *d->hc;
    if (d->gone || len > 4096) return usb::kError;
    lock(c);
    const bool in = rtype & 0x80;
    c.setup[0] = rtype; c.setup[1] = req;
    c.setup[2] = uint8_t(value); c.setup[3] = uint8_t(value >> 8);
    c.setup[4] = uint8_t(index); c.setup[5] = uint8_t(index >> 8);
    c.setup[6] = uint8_t(len); c.setup[7] = uint8_t(len >> 8);
    if (!in && len && data) copy(c.data[0], data, len);

    Qtd* t = c.tds;
    zero(t, sizeof(Qtd) * 3);
    const uint64_t setup_page[1] = {c.setup_phys};
    int n = 0;
    fill(c, t[n], &t[n + 1], PID_SETUP, 8, false, setup_page); ++n;
    if (len) { fill(c, t[n], &t[n + 1], in ? PID_IN : PID_OUT, len, true, c.data_phys); ++n; }
    fill(c, t[n], nullptr, in ? PID_OUT : PID_IN, 0, true, nullptr);
    t[n].token = t[n].token | QTD_IOC;
    // Пакет SETUP лежить не з початку сторінки — вказуємо точну адресу.
    t[0].buf[0] = uint32_t(c.setup_phys);

    // Адреса пристрою могла змінитися (SET_ADDRESS) — оновлюємо поле черги.
    d->ep0->info1 = (d->ep0->info1 & ~0x7Fu) | d->address;
    int r = run(c, d->ep0, &t[0], &t[n], timeout_ms);
    if (r == 0) {
        r = len;
        if (len) {
            const uint32_t left = (t[1].token >> 16) & 0x7FFF;
            r = int(len - left);
            if (in && data) copy(data, c.data[0], uint64_t(r));
        }
    }
    unlock(c);
    return r;
}

Qh* ep_queue(usb::Device* d, uint8_t ep) {
    for (int i = 0; i < d->ep_count; ++i) if (d->eps[i].ep == ep) return d->eps[i].qh;
    if (d->ep_count >= kMaxEps) return nullptr;
    // Розмір пакета — з дескриптора ендпоінта в конфігурації.
    uint32_t maxp = 512;
    for (int i = 0; i + 6 < d->config_len && d->config[i] >= 2; i += d->config[i])
        if (d->config[i + 1] == 5 && d->config[i + 2] == ep)
            maxp = (d->config[i + 4] | (d->config[i + 5] << 8)) & 0x7FF;
    Qh* q = new_qh(*d->hc, d->address | (uint32_t(ep & 0x0F) << 8) | QH_HIGH_SPEED | (maxp << 16),
                   1u << 30);
    if (!q) return nullptr;
    d->eps[d->ep_count++] = {ep, q};
    return q;
}

// ---- Підключення пристрою -------------------------------------------------------------
void port_write(Controller& c, uint32_t port, uint32_t v) { wr(c, OP_PORTSC + 4 * port, v); }
uint32_t port_read(Controller& c, uint32_t port) { return rd(c, OP_PORTSC + 4 * port); }

void hand_to_companion(Controller& c, uint32_t port, const char* why) {
    const uint32_t v = port_read(c, port);
    port_write(c, port, (v & ~PORT_RWC_BITS) | PORT_OWNER);
    copy_str(c.port_note[port], why, 40);
}

void detach(Controller& c, uint32_t port) {
    usb::Device* d = c.devices[port];
    if (!d) return;
    d->gone = true;
    usbmsd::detach(d);
    wifi::detach(d);
    lock(c);
    for (int i = 0; i < d->ep_count; ++i) free_qh(c, d->eps[i].qh);
    free_qh(c, d->ep0);
    unlock(c);
    c.devices[port] = nullptr;
    // Сам об'єкт не видаляємо: на нього ще можуть посилатися драйвери (вони бачать gone).
    copy_str(c.port_note[port], "empty", 40);
}

bool reset_port(Controller& c, uint32_t port);

void enumerate(Controller& c, uint32_t port) {
    auto* d = new usb::Device{};
    d->hc = &c;
    d->port = uint8_t(port);
    d->maxp0 = 64;
    d->info.port = uint8_t(port);
    copy_str(d->note, "", 64);
    lock(c);
    d->ep0 = new_qh(c, 0 | QH_HIGH_SPEED | QH_TOGGLE_CTL | (64u << 16), 1u << 30);
    unlock(c);
    if (!d->ep0) { copy_str(c.port_note[port], "high speed: out of queues", 40); delete d; return; }
    c.devices[port] = d;

    uint8_t buf[512];
    auto fail = [&](const char* why) { copy_str(c.port_note[port], why, 40); };
    // Перші 8 байтів дескриптора пристрою (розмір пакета ендпоінта 0), потім адреса.
    // Деякі пристрої після скидання "прокидаються" повільніше — тоді ще одна спроба.
    if (do_control(d, 0x80, 6, 0x0100, 0, buf, 8, 500) < 8) {
        sched::sleep_ms(100);
        if (!reset_port(c, port)) return fail("high speed: port disabled");
        sched::sleep_ms(100);
        if (do_control(d, 0x80, 6, 0x0100, 0, buf, 8, 1000) < 8) return fail("high speed: no answer");
    }
    d->maxp0 = buf[7] ? buf[7] : 64;
    d->ep0->info1 = (d->ep0->info1 & ~(0x7FFu << 16)) | (uint32_t(d->maxp0) << 16);
    const uint8_t addr = c.next_address < 127 ? c.next_address++ : 1;
    if (do_control(d, 0x00, 5, addr, 0, nullptr, 0, 500) < 0) return fail("high speed: SET_ADDRESS failed");
    d->address = addr;
    sched::sleep_ms(10);                                   // USB 2.0, 9.2.6.3: 2 мс на зміну адреси
    if (do_control(d, 0x80, 6, 0x0100, 0, buf, 18, 500) < 18) return fail("high speed: no device descriptor");
    d->info.vendor = uint16_t(buf[8] | (buf[9] << 8));
    d->info.product = uint16_t(buf[10] | (buf[11] << 8));
    d->info.cls = buf[4]; d->info.subclass = buf[5]; d->info.protocol = buf[6];
    d->info.address = addr;

    if (do_control(d, 0x80, 6, 0x0200, 0, buf, 9, 500) < 9) return fail("high speed: no configuration");
    uint16_t total = uint16_t(buf[2] | (buf[3] << 8));
    if (total > sizeof(d->config)) total = sizeof(d->config);
    const int got = do_control(d, 0x80, 6, 0x0200, 0, d->config, total, 500);
    if (got < 9) return fail("high speed: configuration read failed");
    d->config_len = uint16_t(got);
    if (do_control(d, 0x00, 9, d->config[5], 0, nullptr, 0, 500) < 0) return fail("high speed: SET_CONFIGURATION failed");

    copy_str(c.port_note[port], "high speed device", 40);
    if (usbmsd::probe(d)) return;
    if (wifi::probe(d)) return;

    // Миша чи клавіатура, що вміє USB 2.0: драйвер HID у нас на UHCI — віддаємо пристрій
    // компаньйону, там він підключиться заново на повній швидкості.
    bool hid = false;
    for (int i = 0; i + 8 < d->config_len && d->config[i] >= 2; i += d->config[i])
        if (d->config[i + 1] == 4 && d->config[i + 5] == 3) hid = true;
    if (hid) {
        detach(c, port);
        hand_to_companion(c, port, "HID -> UHCI");
    }
}

bool reset_port(Controller& c, uint32_t port) {
    uint32_t v = port_read(c, port);
    port_write(c, port, (v & ~(PORT_RWC_BITS | PORT_PE)) | PORT_RESET);
    sched::sleep_ms(50);                                  // ehci-hub.c: 50 мс на кореневому порту
    v = port_read(c, port);
    port_write(c, port, v & ~(PORT_RWC_BITS | PORT_RESET));
    for (int i = 0; i < 20 && (port_read(c, port) & PORT_RESET); ++i) sched::sleep_ms(1);
    sched::sleep_ms(5);
    return port_read(c, port) & PORT_PE;
}

void connect(Controller& c, uint32_t port) {
    const uint32_t v = port_read(c, port);
    if (!(v & PORT_CONNECT)) { copy_str(c.port_note[port], "empty", 40); return; }
    // Стан лінії K — повільний пристрій (USB 1.1): одразу компаньйону (так само в ehci-hub.c).
    if ((v & PORT_LS_MASK) == (1u << 10)) { hand_to_companion(c, port, "low speed -> UHCI"); return; }
    if (!reset_port(c, port)) {
        // Після скидання порт не ввімкнувся — пристрій повношвидкісний (12 Мбіт/с).
        if (port_read(c, port) & PORT_CONNECT) hand_to_companion(c, port, "full speed -> UHCI");
        else copy_str(c.port_note[port], "empty", 40);
        return;
    }
    sched::sleep_ms(20);                                  // відновлення після скидання (TRSTRCY 10 мс + запас)
    enumerate(c, port);
}

void map_mmio(Controller& c, uint64_t bar) {
    const uint64_t virt = kMmioVirt + uint64_t(g_count) * 0x2000;
    vmm::map_page(virt, bar & ~0xFFFull, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    vmm::map_page(virt + 0x1000, (bar & ~0xFFFull) + 0x1000, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    c.cap = reinterpret_cast<volatile uint8_t*>(virt + (bar & 0xFFF));
    c.op = reinterpret_cast<volatile uint32_t*>(c.cap + c.cap[0]);
}

void bios_handoff(Controller& c) {
    const uint32_t hcc = *reinterpret_cast<volatile uint32_t*>(c.cap + 8);
    uint8_t off = uint8_t((hcc >> 8) & 0xFF);
    for (int guard = 0; off && guard < 64; ++guard) {
        uint32_t cap = pci::read32(c.bus, c.dev, c.fn, off);
        if ((cap & 0xFF) == 1) {                                          // USB Legacy Support
            if (cap & (1u << 16)) {                                       // BIOS тримає контролер
                pci::write32(c.bus, c.dev, c.fn, off, cap | (1u << 24));  // OS semaphore
                for (int ms = 0; ms < 1000 && (pci::read32(c.bus, c.dev, c.fn, off) & (1u << 16)); ms += 10)
                    sched::sleep_ms(10);
                cap = pci::read32(c.bus, c.dev, c.fn, off);
                if (cap & (1u << 16)) pci::write32(c.bus, c.dev, c.fn, off, cap & ~(1u << 16));
            }
            pci::write32(c.bus, c.dev, c.fn, off + 4, 0);                 // жодних SMI від EHCI
        }
        off = uint8_t((cap >> 8) & 0xFF);
    }
}

bool alloc_dma(Controller& c) {
    c.qhs_phys = pmm::alloc_page_below(0x100000000ull);
    c.tds_phys = pmm::alloc_page_below(0x100000000ull);
    if (!c.qhs_phys || !c.tds_phys) return false;
    c.qhs = pmm::phys_to_virt<Qh>(c.qhs_phys);
    c.tds = pmm::phys_to_virt<Qtd>(c.tds_phys);
    zero(c.qhs, 4096);
    zero(c.tds, 4096);
    c.setup = reinterpret_cast<uint8_t*>(c.tds) + kTds * sizeof(Qtd);
    c.setup_phys = c.tds_phys + kTds * sizeof(Qtd);
    for (int i = 0; i < kDataPages; ++i) {
        c.data_phys[i] = pmm::alloc_page_below(0x100000000ull);
        if (!c.data_phys[i]) return false;
        c.data[i] = pmm::phys_to_virt<uint8_t>(c.data_phys[i]);
    }
    return true;
}

}  // namespace

void init(uint8_t bus, uint8_t dev, uint8_t fn) {
    if (g_count >= kMaxHc) return;
    const uint64_t bar = pci::read32(bus, dev, fn, 0x10) & ~0xFull;
    if (!bar) return;
    Controller& c = g_hc[g_count];
    c = Controller{};
    c.bus = bus; c.dev = dev; c.fn = fn;
    pci::write32(bus, dev, fn, 0x04, pci::read32(bus, dev, fn, 0x04) | 0x06);   // MMIO + bus master
    map_mmio(c, bar);
    ++g_count;
    c.nports = *reinterpret_cast<volatile uint32_t*>(c.cap + 4) & 0xF;            // HCS_N_PORTS
    if (c.nports > kMaxPorts) c.nports = kMaxPorts;
    for (uint32_t p = 0; p < kMaxPorts; ++p) copy_str(c.port_note[p], "empty", 40);

    bios_handoff(c);

    // Зупинити і скинути контролер.
    wr(c, OP_CMD, rd(c, OP_CMD) & ~CMD_RUN);
    for (int i = 0; i < 20 && !(rd(c, OP_STS) & STS_HALT); ++i) sched::sleep_ms(1);
    wr(c, OP_CMD, CMD_RESET);
    for (int i = 0; i < 250 && (rd(c, OP_CMD) & CMD_RESET); ++i) sched::sleep_ms(1);
    if (rd(c, OP_CMD) & CMD_RESET) { copy_str(c.port_note[0], "controller reset failed", 40); return; }
    wr(c, OP_INTR, 0);
    wr(c, OP_STS, 0x3F);

    if (!alloc_dma(c)) { copy_str(c.port_note[0], "out of memory", 40); return; }
    // Голова кільця: H=1, зупинена — контролер лише проходить через неї.
    Qh* head = &c.qhs[0];
    c.qh_used[0] = true;
    head->info1 = QH_HEAD;
    head->qtd_next = T_BIT;
    head->alt_next = T_BIT;
    head->token = QTD_HALT;
    c.ring[0] = head;
    c.ring_count = 1;
    relink(c);
    c.next_address = 1;

    const uint32_t hcc = *reinterpret_cast<volatile uint32_t*>(c.cap + 8);
    if (hcc & 1) wr(c, OP_SEGMENT, 0);                                  // 64-бітні адреси: старші 32 = 0
    wr(c, OP_ASYNC, qh_phys(c, head));
    wr(c, OP_CMD, CMD_ITC8 | CMD_RUN);                                // розклад — лише на час передач
    for (int i = 0; i < 20 && (rd(c, OP_STS) & STS_HALT); ++i) sched::sleep_ms(1);
    wr(c, OP_CONFIGFLAG, 1);                                            // усі порти — до EHCI
    sched::sleep_ms(5);

    // Живлення портів (якщо контролер ним керує) і час на підключення.
    const uint32_t hcs = *reinterpret_cast<volatile uint32_t*>(c.cap + 4);
    if (hcs & (1u << 4))
        for (uint32_t p = 0; p < c.nports; ++p) port_write(c, p, (port_read(c, p) & ~PORT_RWC_BITS) | PORT_POWER);
    sched::sleep_ms(100);
    c.ok = true;

    for (uint32_t p = 0; p < c.nports; ++p) {
        const uint32_t v = port_read(c, p);
        port_write(c, p, (v & ~PORT_RWC_BITS) | PORT_CSC);                // підключення вже враховано
        connect(c, p);
    }
}

// Після сну контролер "забув" усе: скинути, наново побудувати чергу (пам'ять та сама),
// старі пристрої вважати від'єднаними і знову перелічити підключені.
void resume() {
    for (int i = 0; i < g_count; ++i) {
        Controller& c = g_hc[i];
        if (!c.ok) continue;
        pci::write32(c.bus, c.dev, c.fn, 0x04, pci::read32(c.bus, c.dev, c.fn, 0x04) | 0x06);
        for (uint32_t p = 0; p < c.nports; ++p) {
            usb::Device* d = c.devices[p];
            if (!d) continue;
            d->gone = true;
            usbmsd::detach(d);
            wifi::detach(d);
            c.devices[p] = nullptr;
            copy_str(c.port_note[p], "empty", 40);
        }
        bios_handoff(c);
        wr(c, OP_CMD, rd(c, OP_CMD) & ~CMD_RUN);
        for (int k = 0; k < 20 && !(rd(c, OP_STS) & STS_HALT); ++k) sched::sleep_ms(1);
        wr(c, OP_CMD, CMD_RESET);
        for (int k = 0; k < 250 && (rd(c, OP_CMD) & CMD_RESET); ++k) sched::sleep_ms(1);
        wr(c, OP_INTR, 0);
        wr(c, OP_STS, 0x3F);
        zero(c.qhs, 4096);
        zero(c.tds, 4096);
        for (int k = 0; k < kQhs; ++k) c.qh_used[k] = false;
        Qh* head = &c.qhs[0];
        c.qh_used[0] = true;
        head->info1 = QH_HEAD;
        head->qtd_next = T_BIT;
        head->alt_next = T_BIT;
        head->token = QTD_HALT;
        c.ring[0] = head;
        c.ring_count = 1;
        relink(c);
        c.busy = false;
        const uint32_t hcc = *reinterpret_cast<volatile uint32_t*>(c.cap + 8);
        if (hcc & 1) wr(c, OP_SEGMENT, 0);
        wr(c, OP_ASYNC, qh_phys(c, head));
        wr(c, OP_CMD, CMD_ITC8 | CMD_RUN);
        for (int k = 0; k < 20 && (rd(c, OP_STS) & STS_HALT); ++k) sched::sleep_ms(1);
        wr(c, OP_CONFIGFLAG, 1);
        sched::sleep_ms(5);
        const uint32_t hcs = *reinterpret_cast<volatile uint32_t*>(c.cap + 4);
        if (hcs & (1u << 4))
            for (uint32_t p = 0; p < c.nports; ++p) port_write(c, p, (port_read(c, p) & ~PORT_RWC_BITS) | PORT_POWER);
        sched::sleep_ms(100);
        for (uint32_t p = 0; p < c.nports; ++p) {
            const uint32_t v = port_read(c, p);
            port_write(c, p, (v & ~PORT_RWC_BITS) | PORT_CSC);
            connect(c, p);
        }
    }
}

void poll() {
    for (int i = 0; i < g_count; ++i) {
        Controller& c = g_hc[i];
        if (!c.ok) continue;
        schedule_idle(c);
        for (uint32_t p = 0; p < c.nports; ++p) {
            const uint32_t v = port_read(c, p);
            if (v & PORT_OWNER) continue;                                 // порт у компаньйона
            if (!(v & PORT_CSC)) {
                // Повільний пристрій відключили — порт сам повернувся до EHCI; підпис оновимо.
                if (!(v & PORT_CONNECT) && !c.devices[p] && c.port_note[p][0] != 'e')
                    copy_str(c.port_note[p], "empty", 40);
                continue;
            }
            port_write(c, p, (v & ~PORT_RWC_BITS) | PORT_CSC);
            sched::sleep_ms(100);                                          // дати контактам усталитися
            detach(c, p);
            if (port_read(c, p) & PORT_CONNECT) connect(c, p);
        }
    }
}

int count() { return g_count; }

void print_status() {
    for (int i = 0; i < g_count; ++i) {
        Controller& c = g_hc[i];
        console.print("EHCI ").hex(c.bus, 2).print(':').hex(c.dev, 2).print('.').dec(c.fn)
               .print(", ").dec(c.nports).print(" ports\n");
        for (uint32_t p = 0; p < c.nports; ++p) {
            const uint32_t v = c.op ? port_read(c, p) : 0;
            if (!(v & PORT_CONNECT) && !c.devices[p] && c.port_note[p][0] == 'e') continue;   // порожні не друкуємо
            console.print("  port ").dec(p + 1).print(" [").hex(v, 8).print("]: ").print(c.port_note[p]);
            if (usb::Device* d = c.devices[p]) {
                console.print(" ").hex(d->info.vendor, 4).print(':').hex(d->info.product, 4);
                if (d->note[0]) console.print(", ").print(d->note);
            }
            console.print('\n');
        }
    }
}

}  // namespace ehci

// ---- Інтерфейс для драйверів (usbdev.hpp) ----------------------------------------------
namespace usb {

DeviceInfo info(const Device* d) { return d->info; }
bool gone(const Device* d) { return d->gone; }
const uint8_t* config(const Device* d, uint16_t& len) { len = d->config_len; return d->config; }

int control(Device* d, uint8_t rtype, uint8_t request, uint16_t value, uint16_t index,
            void* data, uint16_t len, uint32_t timeout_ms) {
    return ehci::do_control(d, rtype, request, value, index, data, len, timeout_ms);
}

int bulk(Device* d, uint8_t ep, void* data, uint32_t len, uint32_t timeout_ms) {
    ehci::Controller& c = *d->hc;
    if (d->gone || len > ehci::kMaxTransfer) return kError;
    ehci::lock(c);
    ehci::Qh* q = ehci::ep_queue(d, ep);
    if (!q) { ehci::unlock(c); return kError; }
    const bool in = ep & 0x80;
    if (!in && len) {
        for (uint32_t off = 0; off < len; off += 4096) {
            const uint32_t n = len - off < 4096 ? len - off : 4096;
            ehci::copy(c.data[off / 4096], static_cast<const uint8_t*>(data) + off, n);
        }
    }
    ehci::Qtd* t = c.tds;
    ehci::zero(t, sizeof(ehci::Qtd));
    // Перемикач DATA0/DATA1 веде сама черга (QH без DTC), тож тут він ігнорується.
    ehci::fill(c, t[0], nullptr, in ? ehci::PID_IN : ehci::PID_OUT, len, false, c.data_phys);
    t[0].token = t[0].token | ehci::QTD_IOC;
    int r = ehci::run(c, q, &t[0], &t[0], timeout_ms);
    if (r == 0) {
        r = int(len - ((t[0].token >> 16) & 0x7FFF));
        if (in) {
            for (uint32_t off = 0; off < uint32_t(r); off += 4096) {
                const uint32_t n = uint32_t(r) - off < 4096 ? uint32_t(r) - off : 4096;
                ehci::copy(static_cast<uint8_t*>(data) + off, c.data[off / 4096], n);
            }
        }
    }
    ehci::unlock(c);
    return r;
}

int bulk_in_start(Device* d, uint8_t ep, uint32_t len) {
    ehci::Controller& c = *d->hc;
    if (d->gone || len > ehci::kMaxTransfer || d->async.active) return kError;
    auto& as = d->async;
    if (!as.td) {
        as.td_phys = pmm::alloc_page_below(0x100000000ull);
        if (!as.td_phys) return kError;
        as.td = pmm::phys_to_virt<ehci::Qtd>(as.td_phys);
        for (int i = 0; i < ehci::kDataPages; ++i) {
            as.data_phys[i] = pmm::alloc_page_below(0x100000000ull);
            if (!as.data_phys[i]) return kError;
            as.data[i] = pmm::phys_to_virt<uint8_t>(as.data_phys[i]);
        }
    }
    ehci::lock(c);
    as.qh = ehci::ep_queue(d, ep);
    if (!as.qh) { ehci::unlock(c); return kError; }
    ehci::zero(as.td, sizeof(ehci::Qtd));
    // Свій qTD живе на окремій сторінці: адресу рахуємо від неї, а не від спільного пулу.
    as.td->next = ehci::T_BIT;
    as.td->alt_next = ehci::T_BIT;
    for (int i = 0; i < 5; ++i) {
        as.td->buf[i] = (i < ehci::kDataPages && uint32_t(i) * 4096 < len) ? uint32_t(as.data_phys[i]) : 0;
        as.td->buf_hi[i] = 0;
    }
    as.td->token = (len << 16) | (3u << 10) | (ehci::PID_IN << 8) | ehci::QTD_ACTIVE;
    as.len = len;
    ehci::schedule_on(c);
    ehci::barrier();
    as.qh->token = as.qh->token & ehci::QTD_TOGGLE;
    as.qh->alt_next = ehci::T_BIT;
    as.qh->qtd_next = uint32_t(as.td_phys);
    ehci::barrier();
    as.active = true;
    ehci::unlock(c);
    return 0;
}

int bulk_in_poll(Device* d, void* buf, uint32_t cap) {
    auto& as = d->async;
    if (!as.active) return kError;
    if (d->gone) { as.active = false; return kError; }
    ehci::Controller& c = *d->hc;
    const uint32_t tok = as.td->token;
    if (tok & ehci::QTD_HALT) {
        as.active = false;
        return (tok & (ehci::QTD_BABBLE | ehci::QTD_DBE | ehci::QTD_XACT)) ? kError : kStall;
    }
    if (tok & ehci::QTD_ACTIVE) {
        // Розклад міг вимкнутися від простою — тоді дані ніколи не прийдуть.
        c.last_use = timer::ticks();
        if (!(ehci::rd(c, ehci::OP_CMD) & ehci::CMD_ASE)) { ehci::lock(c); ehci::schedule_on(c); ehci::unlock(c); }
        return kPending;
    }
    as.active = false;
    uint32_t n = as.len - ((tok >> 16) & 0x7FFF);
    if (n > cap) n = cap;
    for (uint32_t off = 0; off < n; off += 4096) {
        const uint32_t k = n - off < 4096 ? n - off : 4096;
        ehci::copy(static_cast<uint8_t*>(buf) + off, as.data[off / 4096], k);
    }
    return int(n);
}

void bulk_in_cancel(Device* d) {
    auto& as = d->async;
    if (!as.active) return;
    ehci::Controller& c = *d->hc;
    ehci::lock(c);
    if (!d->gone && as.qh) ehci::cancel(c, as.qh);
    as.active = false;
    ehci::unlock(c);
}

bool clear_halt(Device* d, uint8_t ep) {
    const int r = control(d, 0x02, 1, 0, ep, nullptr, 0, 500);   // CLEAR_FEATURE(ENDPOINT_HALT)
    for (int i = 0; i < d->ep_count; ++i)
        if (d->eps[i].ep == ep) d->eps[i].qh->token = d->eps[i].qh->token & ~ehci::QTD_TOGGLE;
    return r >= 0;
}

void set_note(Device* d, const char* note) { ehci::copy_str(d->note, note, 64); }

}  // namespace usb
