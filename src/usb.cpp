#include "usb.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "io.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "console.hpp"
#include "mouse.hpp"

// Регістри і біти звірені з Linux: drivers/usb/host/uhci-hcd.h, pci-quirks.c,
// include/linux/usb/ehci_def.h. Запити USB — зі специфікації USB 2.0, розділ 9.

namespace usb {

namespace {

// ---- UHCI ---------------------------------------------------------------------------
constexpr uint16_t USBCMD = 0, USBSTS = 2, USBINTR = 4, USBFRNUM = 6, USBFLBASEADD = 8, USBSOF = 12,
                   USBPORTSC1 = 16;
constexpr uint16_t CMD_RS = 0x0001, CMD_HCRESET = 0x0002, CMD_CF = 0x0040, CMD_MAXP = 0x0080;
constexpr uint16_t PORT_CCS = 0x0001, PORT_CSC = 0x0002, PORT_PE = 0x0004, PORT_PEC = 0x0008,
                   PORT_LSDA = 0x0100, PORT_PR = 0x0200, PORT_OCC = 0x0800;
constexpr uint16_t PORT_RWC = PORT_OCC | PORT_PEC | PORT_CSC;   // "запис 1 — скинути"
constexpr uint16_t PORT_WZ = 0xE000;                             // писати нулі
constexpr uint8_t USBLEGSUP = 0xC0;
constexpr uint16_t USBLEGSUP_RWC = 0x8F00;

constexpr uint32_t PTR_TERM = 0x1, PTR_QH = 0x2;
constexpr uint32_t TD_SPD = 1u << 29, TD_LS = 1u << 26, TD_ACTIVE = 1u << 23,
                   TD_STALLED = 1u << 22, TD_DBUFERR = 1u << 21, TD_BABBLE = 1u << 20,
                   TD_NAK = 1u << 19, TD_CRCTO = 1u << 18, TD_BITSTUFF = 1u << 17;
constexpr uint32_t TD_ERRORS = TD_STALLED | TD_DBUFERR | TD_BABBLE | TD_CRCTO | TD_BITSTUFF;
constexpr uint32_t TD_CERR3 = 3u << 27;
constexpr uint8_t PID_SETUP = 0x2D, PID_IN = 0x69, PID_OUT = 0xE1;

struct alignas(16) TD { volatile uint32_t link, status, token, buffer; uint32_t pad[4]; };
struct alignas(16) QH { volatile uint32_t head, element; uint32_t pad[2]; };

// Одна сторінка пам'яті на контролер: черги, дескриптори передач і буфери даних.
struct Pool {
    QH int_qh;        // кожен кадр (1 мс): спершу переривання (миші)...
    QH ctrl_qh;       // ...потім керуючі передачі
    TD ctrl[24];
    TD intr[2];       // по одному на порт
    uint8_t setup[8];
    uint8_t data[1024];
    uint8_t report[2][8];
};
static_assert(sizeof(Pool) <= 4096, "UHCI pool must fit in one page");

struct Mouse {
    bool active = false;
    uint8_t addr = 0;
    bool low_speed = false;
    uint8_t ep = 0, maxp = 0;
    uint8_t toggle = 0;
    uint64_t reports = 0;
};

struct Uhci {
    uint8_t bus, dev, fn;
    uint16_t io;
    uint32_t* frames;       // 1024 вказівники кадрів
    Pool* pool;
    uint64_t pool_phys;
    Mouse mice[2];
    char port_note[2][40];
};

constexpr int kMaxUhci = 8;
Uhci g_uhci[kMaxUhci];
int g_uhci_count = 0;
int g_ehci_count = 0;
uint8_t g_next_addr = 1;

uint32_t phys_of(const Uhci& c, const volatile void* p) {
    return uint32_t(c.pool_phys + (reinterpret_cast<uint64_t>(p) - reinterpret_cast<uint64_t>(c.pool)));
}

void copy_note(char* dst, const char* s) {
    int i = 0;
    for (; s[i] && i < 39; ++i) dst[i] = s[i];
    dst[i] = 0;
}

// ---- EHCI: забрати в BIOS, зупинити і віддати всі порти компаньйонам UHCI -------------
constexpr uint64_t kEhciVirt = 0xFFFFD00000800000ull;

void take_ehci(uint8_t bus, uint8_t dev, uint8_t fn) {
    const uint64_t bar = pci::read32(bus, dev, fn, 0x10) & ~0xFull;
    if (!bar) return;
    pci::write32(bus, dev, fn, 0x04, pci::read32(bus, dev, fn, 0x04) | 0x06);
    const uint64_t virt = kEhciVirt + uint64_t(g_ehci_count) * 0x2000;
    vmm::map_page(virt, bar & ~0xFFFull, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    vmm::map_page(virt + 0x1000, (bar & ~0xFFFull) + 0x1000, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    auto* base = reinterpret_cast<volatile uint8_t*>(virt + (bar & 0xFFF));
    ++g_ehci_count;

    const uint8_t caplen = base[0];
    auto* op = reinterpret_cast<volatile uint32_t*>(base + caplen);
    const uint32_t hcc = *reinterpret_cast<volatile uint32_t*>(base + 8);

    // Розширені можливості: запис 1 — "USB Legacy Support" (семафори BIOS/ОС).
    uint8_t off = uint8_t((hcc >> 8) & 0xFF);
    for (int guard = 0; off && guard < 64; ++guard) {
        uint32_t cap = pci::read32(bus, dev, fn, off);
        if ((cap & 0xFF) == 1) {
            if (cap & (1u << 16)) {                                   // BIOS тримає контролер
                pci::write32(bus, dev, fn, off, cap | (1u << 24));    // просимо віддати (OS semaphore)
                for (int ms = 0; ms < 1000 && (pci::read32(bus, dev, fn, off) & (1u << 16)); ms += 10)
                    sched::sleep_ms(10);
                cap = pci::read32(bus, dev, fn, off);
                if (cap & (1u << 16)) pci::write32(bus, dev, fn, off, cap & ~(1u << 16));  // не віддав — забираємо
            }
            pci::write32(bus, dev, fn, off + 4, 0);                   // жодних SMI від EHCI
        }
        off = uint8_t((cap >> 8) & 0xFF);
    }

    op[0] = op[0] & ~1u;                                              // USBCMD.Run = 0
    for (int i = 0; i < 20 && !(op[1] & (1u << 12)); ++i) sched::sleep_ms(1);   // USBSTS.HCHalted
    op[2] = 0;                                                        // USBINTR
    op[1] = 0x3F;                                                     // скинути статус
    op[0x40 / 4] = 0;                                                 // CONFIGFLAG=0: порти — до UHCI
    // І явно для кожного порту: PORT_OWNER=1 (компаньйон), не чіпаючи бітів "запис 1 — скинути".
    const uint32_t nports = *reinterpret_cast<volatile uint32_t*>(base + 4) & 0xF;   // HCSPARAMS.N_PORTS
    for (uint32_t i = 0; i < nports; ++i) {
        volatile uint32_t& portsc = op[0x44 / 4 + i];
        portsc = (portsc & ~0x2Au) | (1u << 13) | (1u << 12);         // RWC: CSC|PEC|OCC = 0x2A
    }
}

// ---- Передачі -------------------------------------------------------------------------
void fill_td(Uhci& c, TD& td, TD* next, uint8_t pid, uint8_t addr, uint8_t ep, bool toggle,
             uint16_t len, const void* buf, bool ls) {
    td.link = next ? (phys_of(c, next) | 0x4) : PTR_TERM;        // 0x4: спершу вглиб (depth first)
    td.status = TD_ACTIVE | TD_CERR3 | (ls ? TD_LS : 0);
    const uint32_t maxlen = len ? uint32_t(len - 1) : 0x7FF;
    td.token = (maxlen << 21) | (toggle ? (1u << 19) : 0) | (uint32_t(ep) << 15) | (uint32_t(addr) << 8) | pid;
    td.buffer = buf ? phys_of(c, buf) : 0;
}

// Керуюча передача на ендпоінт 0. Повертає кількість отриманих байтів або -1.
int control(Uhci& c, uint8_t addr, bool ls, uint8_t maxp0, uint8_t rtype, uint8_t req,
            uint16_t value, uint16_t index, uint16_t len) {
    Pool& p = *c.pool;
    const bool in = rtype & 0x80;
    p.setup[0] = rtype; p.setup[1] = req;
    p.setup[2] = uint8_t(value); p.setup[3] = uint8_t(value >> 8);
    p.setup[4] = uint8_t(index); p.setup[5] = uint8_t(index >> 8);
    p.setup[6] = uint8_t(len); p.setup[7] = uint8_t(len >> 8);
    if (len > sizeof(p.data)) return -1;
    if (!maxp0) maxp0 = 8;

    int n = 0;
    const int data_tds = (len + maxp0 - 1) / maxp0;
    if (data_tds + 2 > 24) return -1;
    fill_td(c, p.ctrl[n], &p.ctrl[n + 1], PID_SETUP, addr, 0, false, 8, p.setup, ls); ++n;
    bool toggle = true;
    for (int i = 0; i < data_tds; ++i) {
        const uint16_t chunk = uint16_t((len - i * maxp0) < maxp0 ? (len - i * maxp0) : maxp0);
        fill_td(c, p.ctrl[n], &p.ctrl[n + 1], in ? PID_IN : PID_OUT, addr, 0, toggle, chunk, p.data + i * maxp0, ls);
        toggle = !toggle;
        ++n;
    }
    fill_td(c, p.ctrl[n], nullptr, in ? PID_OUT : PID_IN, addr, 0, true, 0, nullptr, ls);   // статус
    const int last = n;

    p.ctrl_qh.element = phys_of(c, &p.ctrl[0]);
    int result = -1;
    for (int ms = 0; ms < 500; ++ms) {
        bool error = false;
        for (int i = 0; i <= last; ++i) if (p.ctrl[i].status & TD_ERRORS) error = true;
        if (error) break;
        // Короткий пакет IN: контролер зупиняє чергу (без SPD теж може піти далі) — дивимось статус.
        if (!(p.ctrl[last].status & TD_ACTIVE)) {
            int got = 0;
            for (int i = 1; i < last; ++i) {
                if (p.ctrl[i].status & TD_ACTIVE) break;
                got += int(((p.ctrl[i].status & 0x7FF) + 1) & 0x7FF);
            }
            result = in ? got : len;
            break;
        }
        sched::sleep_ms(1);
    }
    p.ctrl_qh.element = PTR_TERM;
    return result;
}

void arm_interrupt(Uhci& c, int port) {
    Mouse& m = c.mice[port];
    TD& td = c.pool->intr[port];
    fill_td(c, td, nullptr, PID_IN, m.addr, m.ep, m.toggle, m.maxp, c.pool->report[port], m.low_speed);
    td.status |= TD_SPD;
    c.pool->int_qh.element = PTR_TERM;      // одна черга на обидва порти: ланцюжок з активних TD
    TD* first = nullptr;
    for (int i = 1; i >= 0; --i) {
        if (!c.mice[i].active) continue;
        c.pool->intr[i].link = first ? (phys_of(c, first) | 0x4) : PTR_TERM;
        first = &c.pool->intr[i];
    }
    if (first) c.pool->int_qh.element = phys_of(c, first);
}

// ---- Порти і підключення пристроїв ---------------------------------------------------
uint16_t port_reg(const Uhci& c, int port) { return uint16_t(c.io + USBPORTSC1 + 2 * port); }

void port_write(const Uhci& c, int port, uint16_t set, uint16_t clear_rwc) {
    const uint16_t v = io::inw(port_reg(c, port));
    io::outw(port_reg(c, port), uint16_t((v & ~(PORT_RWC | PORT_WZ)) | set | clear_rwc));
}

bool reset_port(Uhci& c, int port) {
    port_write(c, port, PORT_PR, 0);
    sched::sleep_ms(50);                                   // USB 2.0, 7.1.7.5: щонайменше 10 мс, беремо 50
    io::outw(port_reg(c, port), uint16_t(io::inw(port_reg(c, port)) & ~(PORT_RWC | PORT_WZ | PORT_PR)));
    sched::sleep_ms(2);
    for (int i = 0; i < 10; ++i) {
        port_write(c, port, PORT_PE, PORT_CSC | PORT_PEC);
        sched::sleep_ms(10);
        if (io::inw(port_reg(c, port)) & PORT_PE) return true;
    }
    return false;
}

void attach(Uhci& c, int port) {
    Mouse& m = c.mice[port];
    m = Mouse{};
    if (!reset_port(c, port)) { copy_note(c.port_note[port], "device: port did not enable"); return; }
    const bool ls = io::inw(port_reg(c, port)) & PORT_LSDA;
    sched::sleep_ms(10);
    Pool& p = *c.pool;

    // Дескриптор пристрою: спершу 8 байтів, щоб дізнатись розмір пакета ендпоінта 0.
    if (control(c, 0, ls, 8, 0x80, 6, 0x0100, 0, 8) < 8) { copy_note(c.port_note[port], "device: no answer"); return; }
    const uint8_t maxp0 = p.data[7] ? p.data[7] : 8;
    const uint8_t addr = g_next_addr < 127 ? g_next_addr++ : 1;
    if (control(c, 0, ls, maxp0, 0x00, 5, addr, 0, 0) < 0) { copy_note(c.port_note[port], "device: SET_ADDRESS failed"); return; }
    sched::sleep_ms(10);

    // Конфігурація: шукаємо інтерфейс HID boot-миші (клас 3, підклас 1, протокол 2).
    if (control(c, addr, ls, maxp0, 0x80, 6, 0x0200, 0, 9) < 9) { copy_note(c.port_note[port], "device: no configuration"); return; }
    uint16_t total = uint16_t(p.data[2] | (p.data[3] << 8));
    if (total > 512) total = 512;
    const int got = control(c, addr, ls, maxp0, 0x80, 6, 0x0200, 0, total);
    if (got < 9) { copy_note(c.port_note[port], "device: configuration read failed"); return; }
    const uint8_t config_value = p.data[5];

    int iface = -1, ep = 0, maxp = 0;
    bool in_mouse_iface = false;
    bool any_hid = false;
    for (int i = 0; i + 1 < got && p.data[i] >= 2; i += p.data[i]) {
        const uint8_t type = p.data[i + 1];
        if (type == 4 && i + 8 < got) {                      // інтерфейс
            in_mouse_iface = p.data[i + 5] == 3 && p.data[i + 7] == 2;
            if (p.data[i + 5] == 3) any_hid = true;
            if (in_mouse_iface && iface < 0) iface = p.data[i + 2];
        } else if (type == 5 && in_mouse_iface && !ep && i + 6 < got) {   // ендпоінт
            const uint8_t ea = p.data[i + 2], attr = p.data[i + 3];
            if ((ea & 0x80) && (attr & 3) == 3) { ep = ea & 0x0F; maxp = p.data[i + 4]; }
        }
    }
    if (iface < 0 || !ep) {
        copy_note(c.port_note[port], any_hid ? "HID device, not a mouse" : "device (not HID)");
        control(c, addr, ls, maxp0, 0x00, 9, config_value, 0, 0);
        return;
    }
    if (control(c, addr, ls, maxp0, 0x00, 9, config_value, 0, 0) < 0) { copy_note(c.port_note[port], "mouse: SET_CONFIGURATION failed"); return; }
    control(c, addr, ls, maxp0, 0x21, 0x0B, 0, uint16_t(iface), 0);   // SET_PROTOCOL: boot (3 байти)
    control(c, addr, ls, maxp0, 0x21, 0x0A, 0, uint16_t(iface), 0);   // SET_IDLE: звіти лише при змінах

    m.addr = addr;
    m.low_speed = ls;
    m.ep = uint8_t(ep);
    m.maxp = uint8_t(maxp > 8 ? 8 : (maxp < 3 ? 3 : maxp));
    m.toggle = 0;
    m.active = true;
    copy_note(c.port_note[port], ls ? "mouse (low speed)" : "mouse (full speed)");
    arm_interrupt(c, port);
}

void detach(Uhci& c, int port) {
    c.mice[port].active = false;
    arm_interrupt(c, port);
    copy_note(c.port_note[port], "empty");
}

void poll_mouse(Uhci& c, int port) {
    Mouse& m = c.mice[port];
    if (!m.active) return;
    TD& td = c.pool->intr[port];
    const uint32_t st = td.status;
    if (st & TD_ACTIVE) return;                           // ще чекає (NAK — даних немає)
    if (!(st & TD_ERRORS)) {
        const int len = int(((st & 0x7FF) + 1) & 0x7FF);
        if (len >= 3) {
            const uint8_t* r = c.pool->report[port];
            mouse::push_usb(int8_t(r[1]), int8_t(r[2]), r[0]);
            ++m.reports;
        }
        m.toggle ^= 1;
    }
    arm_interrupt(c, port);
}

bool init_uhci(Uhci& c) {
    pci::write32(c.bus, c.dev, c.fn, 0x04, pci::read32(c.bus, c.dev, c.fn, 0x04) | 0x05);   // I/O + bus master
    // Вимкнути "USB legacy" BIOS (емуляцію PS/2 через SMI) — так само, як uhci_reset_hc у Linux.
    const uint32_t leg = pci::read32(c.bus, c.dev, c.fn, USBLEGSUP & 0xFC);
    pci::write32(c.bus, c.dev, c.fn, USBLEGSUP & 0xFC, (leg & 0xFFFF0000u) | USBLEGSUP_RWC);
    io::outw(uint16_t(c.io + USBCMD), CMD_HCRESET);
    sched::sleep_ms(1);
    if (io::inw(uint16_t(c.io + USBCMD)) & CMD_HCRESET) return false;
    io::outw(uint16_t(c.io + USBINTR), 0);
    io::outw(uint16_t(c.io + USBCMD), 0);

    const uint64_t frames_phys = pmm::alloc_page_below(0x100000000ull);
    c.pool_phys = pmm::alloc_page_below(0x100000000ull);
    if (!frames_phys || !c.pool_phys) return false;
    c.frames = pmm::phys_to_virt<uint32_t>(frames_phys);
    c.pool = pmm::phys_to_virt<Pool>(c.pool_phys);
    auto* raw = reinterpret_cast<uint8_t*>(c.pool);
    for (int i = 0; i < 4096; ++i) raw[i] = 0;

    c.pool->ctrl_qh.head = PTR_TERM;
    c.pool->ctrl_qh.element = PTR_TERM;
    c.pool->int_qh.head = phys_of(c, &c.pool->ctrl_qh) | PTR_QH;
    c.pool->int_qh.element = PTR_TERM;
    for (int i = 0; i < 1024; ++i) c.frames[i] = phys_of(c, &c.pool->int_qh) | PTR_QH;

    io::outw(uint16_t(c.io + USBFRNUM), 0);
    io::outl(uint16_t(c.io + USBFLBASEADD), uint32_t(frames_phys));
    io::outb(uint16_t(c.io + USBSOF), 64);
    io::outw(uint16_t(c.io + USBSTS), 0x3F);
    io::outw(uint16_t(c.io + USBCMD), CMD_RS | CMD_CF | CMD_MAXP);
    for (int p = 0; p < 2; ++p) copy_note(c.port_note[p], "empty");
    return true;
}

void scan_controllers();

void usb_thread(void*) {
    scan_controllers();   // у фоновому потоці, щоб не затримувати старт системи
    for (int i = 0; i < g_uhci_count; ++i)
        for (int p = 0; p < 2; ++p)
            if (io::inw(port_reg(g_uhci[i], p)) & PORT_CCS) attach(g_uhci[i], p);
    for (unsigned tick = 0;; ++tick) {
        for (int i = 0; i < g_uhci_count; ++i) {
            Uhci& c = g_uhci[i];
            for (int p = 0; p < 2; ++p) poll_mouse(c, p);
            if (tick % 50 == 0) {                       // раз на ~0,25 с: підключили/відключили?
                for (int p = 0; p < 2; ++p) {
                    const uint16_t v = io::inw(port_reg(c, p));
                    if (!(v & PORT_CSC)) continue;
                    port_write(c, p, 0, PORT_CSC);
                    sched::sleep_ms(100);                   // дати контактам усталитися
                    if (io::inw(port_reg(c, p)) & PORT_CCS) attach(c, p);
                    else detach(c, p);
                }
            }
        }
        sched::sleep_ms(5);
    }
}

void scan_controllers() {
    // Спершу EHCI (клас 0C/03/20), потім UHCI (0C/03/00).
    for (int pass = 0; pass < 2; ++pass)
        for (uint16_t bus = 0; bus < 256; ++bus)
            for (uint8_t dev = 0; dev < 32; ++dev)
                for (uint8_t fn = 0; fn < 8; ++fn) {
                    const uint32_t id = pci::read32(uint8_t(bus), dev, fn, 0);
                    if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                    const uint32_t cls = pci::read32(uint8_t(bus), dev, fn, 0x08) >> 8;
                    if (pass == 0 && cls == 0x0C0320) take_ehci(uint8_t(bus), dev, fn);
                    if (pass == 1 && cls == 0x0C0300 && g_uhci_count < kMaxUhci) {
                        Uhci& c = g_uhci[g_uhci_count];
                        c = Uhci{};
                        c.bus = uint8_t(bus); c.dev = dev; c.fn = fn;
                        c.io = uint16_t(pci::read32(uint8_t(bus), dev, fn, 0x20) & 0xFFE0);   // BAR4: порти вводу-виводу
                        if (c.io && init_uhci(c)) ++g_uhci_count;
                    }
                    if (fn == 0 && !(pci::read32(uint8_t(bus), dev, fn, 0x0C) & 0x00800000)) break;  // не багатофункційний
                }
}

} // namespace

void start() { sched::spawn("usb", usb_thread, nullptr, true); }

void print_status() {
    console.print("USB: ").dec(uint64_t(g_uhci_count)).print(" UHCI controllers, ")
           .dec(uint64_t(g_ehci_count)).print(" EHCI (ports given to UHCI)\n");
    for (int i = 0; i < g_uhci_count; ++i) {
        const Uhci& c = g_uhci[i];
        for (int p = 0; p < 2; ++p) {
            console.print("  ").hex(c.bus, 2).print(':').hex(c.dev, 2).print('.').dec(c.fn)
                   .print(" port ").dec(uint64_t(p + 1)).print(" [").hex(io::inw(port_reg(c, p)), 4).print("]: ").print(c.port_note[p]);
            if (c.mice[p].active) console.print(", reports ").dec(c.mice[p].reports);
            console.print('\n');
        }
    }
}

} // namespace usb
