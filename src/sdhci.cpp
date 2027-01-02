// Кардрідер SD. Специфікація: "SD Host Controller Simplified Specification" і
// "SD Physical Layer Simplified Specification" (SD Association). Без DMA і переривань:
// команди й дані — через регістри (PIO), стан опитуємо. Для фото й документів швидкості досить.
#include "sdhci.hpp"
#include "pci.hpp"
#include "vmm.hpp"
#include "timer.hpp"
#include "scheduler.hpp"
#include "block.hpp"
#include "fatfs.hpp"
#include "exfat.hpp"
#include "ext2fs.hpp"
#include "vfs.hpp"
#include "lock.hpp"

namespace sdhci {
namespace {

constexpr uint64_t kVirt = 0xFFFFD00003000000ull;

// Регістри
constexpr uint32_t R_BLKSIZE = 0x04, R_BLKCNT = 0x06, R_ARG = 0x08, R_XFER = 0x0C, R_CMD = 0x0E, R_RESP = 0x10,
                   R_DATA = 0x20, R_STATE = 0x24, R_HOSTCTL = 0x28, R_POWER = 0x29, R_CLOCK = 0x2C,
                   R_TIMEOUT = 0x2E, R_RESET = 0x2F, R_NSTS = 0x30, R_ESTS = 0x32, R_NSTSEN = 0x34,
                   R_ESTSEN = 0x36, R_NSIGEN = 0x38, R_ESIGEN = 0x3A, R_CAPS = 0x40, R_VERSION = 0xFE;
// Стан
constexpr uint32_t S_CMD_INHIBIT = 1, S_DAT_INHIBIT = 2, S_CARD = 1u << 16;
// Прапорці подій
constexpr uint16_t N_CMD_DONE = 1, N_XFER_DONE = 2, N_WRITE_READY = 1u << 4, N_READ_READY = 1u << 5, N_ERROR = 1u << 15;
// Тип відповіді в регістрі команди
constexpr uint16_t RSP_NONE = 0, RSP_136 = 1 | 8, RSP_48 = 2 | 8 | 16, RSP_48_BUSY = 3 | 8 | 16, RSP_48_NOCRC = 2;
constexpr uint16_t DATA = 1u << 5;

volatile uint8_t* g_mmio;
bool g_controller;
uint32_t g_pci_id;
uint32_t g_base_mhz = 0;
uint8_t g_version;
const char* g_problem = "not started";

bool g_card, g_hc;
uint32_t g_rca;
uint64_t g_sectors;
char g_mount[8];
Event g_event = nullptr;
Mutex g_io;                           // одна операція з карткою за раз

uint8_t  rd8(uint32_t r) { return g_mmio[r]; }
uint16_t rd16(uint32_t r) { return *reinterpret_cast<volatile uint16_t*>(g_mmio + r); }
uint32_t rd32(uint32_t r) { return *reinterpret_cast<volatile uint32_t*>(g_mmio + r); }
void wr8(uint32_t r, uint8_t v) { g_mmio[r] = v; }
void wr16(uint32_t r, uint16_t v) { *reinterpret_cast<volatile uint16_t*>(g_mmio + r) = v; }
void wr32(uint32_t r, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(g_mmio + r) = v; }

template <typename F> bool wait_for(F cond, int ms) {
    const uint64_t until = timer::ticks() + uint64_t(ms) * timer::kHz / 1000 + 2;
    while (!cond()) {
        if (timer::ticks() > until) return cond();
        asm volatile("pause");
    }
    return true;
}

void reset_lines(uint8_t mask) {              // 2 — команди, 4 — дані
    wr8(R_RESET, mask);
    wait_for([] { return rd8(R_RESET) == 0; }, 100);
}

bool set_clock(uint32_t khz) {
    wr16(R_CLOCK, 0);
    if (!g_base_mhz) return false;
    uint32_t div = 1;                          // SDCLK = база / (2 * div), div — степінь двійки (1..128)
    while (div < 128 && g_base_mhz * 1000 / (2 * div) > khz) div <<= 1;
    // div == 1 у регістрі пишеться як 0x01 (ділення на 2); "0" було б без ділення — не використовуємо
    wr16(R_CLOCK, uint16_t((div << 8) | 1));   // внутрішній генератор
    if (!wait_for([] { return (rd16(R_CLOCK) & 2) != 0; }, 50)) return false;
    wr16(R_CLOCK, uint16_t(rd16(R_CLOCK) | 4));   // подати на картку
    timer::sleep_ms(2);
    return true;
}

// Команда картці. Повертає false — помилка або нема відповіді.
bool cmd(uint8_t index, uint32_t arg, uint16_t flags, uint16_t xfer = 0) {
    const uint32_t need = S_CMD_INHIBIT | ((flags & DATA) || (flags & 3) == 3 ? S_DAT_INHIBIT : 0);
    if (!wait_for([need] { return (rd32(R_STATE) & need) == 0; }, 500)) { reset_lines(6); return false; }
    wr16(R_NSTS, 0xFFFF); wr16(R_ESTS, 0xFFFF);
    wr32(R_ARG, arg);
    wr16(R_XFER, xfer);
    wr16(R_CMD, uint16_t((uint16_t(index) << 8) | flags));
    if (!wait_for([] { return (rd16(R_NSTS) & (N_CMD_DONE | N_ERROR)) != 0; }, 500) || (rd16(R_NSTS) & N_ERROR)) {
        reset_lines(6);
        return false;
    }
    wr16(R_NSTS, N_CMD_DONE);
    if ((flags & 3) == 3) {                    // зайнятість після команди (R1b)
        if (!wait_for([] { return (rd16(R_NSTS) & (N_XFER_DONE | N_ERROR)) != 0; }, 1000)) { reset_lines(6); return false; }
        wr16(R_NSTS, N_XFER_DONE);
    }
    return true;
}
uint32_t resp(int i) { return rd32(R_RESP + uint32_t(i) * 4); }
bool app_cmd(uint8_t index, uint32_t arg, uint16_t flags) {
    return cmd(55, g_rca << 16, RSP_48) && cmd(index, arg, flags);
}

// Біти CSD з відповіді R2: у регістрах — біти [127:8] CSD, зсунуті на 8 вниз.
uint32_t csd_bits(int hi, int lo) {
    uint32_t v = 0;
    for (int b = hi; b >= lo; --b) {
        const int r = b - 8;
        const uint32_t bit = (resp(r / 32) >> (r % 32)) & 1;
        v = (v << 1) | bit;
    }
    return v;
}

bool init_card() {
    g_card = false; g_hc = false; g_rca = 0; g_sectors = 0;
    reset_lines(6);
    // Живлення 3,3 В (або що вміє контролер) і повільний такт 400 кГц для знайомства.
    const uint32_t caps = rd32(R_CAPS);
    const uint8_t volt = (caps & (1u << 24)) ? 7 : (caps & (1u << 25)) ? 6 : 5;
    wr8(R_POWER, 0);
    timer::sleep_ms(2);
    wr8(R_POWER, uint8_t((volt << 1) | 1));
    timer::sleep_ms(10);
    wr8(R_HOSTCTL, 0);
    if (!set_clock(400)) { g_problem = "card clock did not start"; return false; }
    wr8(R_TIMEOUT, 0x0E);
    timer::sleep_ms(2);

    cmd(0, 0, RSP_NONE);                          // GO_IDLE
    const bool v2 = cmd(8, 0x1AA, RSP_48) && (resp(0) & 0xFFF) == 0x1AA;   // картки 2.0+ відповідають на CMD8
    // ACMD41: живлення й (для v2) "я вмію великі картки". Картка готова, коли біт 31 = 1.
    uint32_t ocr = 0;
    bool ready = false;
    for (int i = 0; i < 100 && !ready; ++i) {
        if (!app_cmd(41, (v2 ? 0x40000000u : 0) | 0x00FF8000u, RSP_48_NOCRC)) { timer::sleep_ms(10); continue; }
        ocr = resp(0);
        ready = ocr & 0x80000000u;
        if (!ready) timer::sleep_ms(10);
    }
    if (!ready) { g_problem = "the card does not answer (not an SD card?)"; return false; }
    g_hc = v2 && (ocr & 0x40000000u);
    if (!cmd(2, 0, RSP_136)) { g_problem = "no card ID"; return false; }
    if (!cmd(3, 0, RSP_48)) { g_problem = "no card address"; return false; }
    g_rca = resp(0) >> 16;
    if (!cmd(9, g_rca << 16, RSP_136)) { g_problem = "cannot read card size"; return false; }
    if (csd_bits(127, 126) == 1) {                // CSD 2.0 (SDHC/SDXC)
        g_sectors = (uint64_t(csd_bits(69, 48)) + 1) * 1024;
    } else {                                      // CSD 1.0
        const uint32_t c_size = csd_bits(73, 62), mult = csd_bits(49, 47), bl_len = csd_bits(83, 80);
        g_sectors = (uint64_t(c_size + 1) << (mult + 2)) << bl_len >> 9;
    }
    if (!cmd(7, g_rca << 16, RSP_48_BUSY)) { g_problem = "cannot select the card"; return false; }
    // Ширина шини 4 біти і звичайна швидкість 25 МГц.
    if (app_cmd(6, 2, RSP_48)) wr8(R_HOSTCTL, uint8_t(rd8(R_HOSTCTL) | 2));
    set_clock(25000);
    if (!g_hc) cmd(16, 512, RSP_48);              // для старих карток — блоки по 512
    wr16(R_BLKSIZE, 512);
    g_card = true;
    g_problem = nullptr;
    return true;
}

// Читання / запис блоків (PIO). Багатоблокові з автоматичним CMD12.
bool transfer(uint64_t lba, uint32_t count, uint8_t* buf, bool write) {
    if (!g_card || !count) return false;
    while (count) {
        const uint32_t n = count > 64 ? 64 : count;
        const uint32_t addr = uint32_t(g_hc ? lba : lba * 512);
        wr16(R_BLKSIZE, 512);
        wr16(R_BLKCNT, uint16_t(n));
        uint16_t xfer = 2 | (write ? 0 : 16);     // лічильник блоків; напрям
        if (n > 1) xfer |= 32 | 4;                // кілька блоків + автоматичний STOP
        const uint8_t index = write ? (n > 1 ? 25 : 24) : (n > 1 ? 18 : 17);
        if (!cmd(index, addr, RSP_48 | DATA, xfer)) return false;
        for (uint32_t b = 0; b < n; ++b) {
            const uint16_t want = write ? N_WRITE_READY : N_READ_READY;
            if (!wait_for([want] { return (rd16(R_NSTS) & (want | N_ERROR)) != 0; }, 1000) || (rd16(R_NSTS) & N_ERROR)) {
                reset_lines(6);
                return false;
            }
            wr16(R_NSTS, want);
            auto* w = reinterpret_cast<uint32_t*>(buf);
            if (write) for (int i = 0; i < 128; ++i) wr32(R_DATA, w[i]);
            else for (int i = 0; i < 128; ++i) w[i] = rd32(R_DATA);
            buf += 512;
        }
        if (!wait_for([] { return (rd16(R_NSTS) & (N_XFER_DONE | N_ERROR)) != 0; }, 2000) || (rd16(R_NSTS) & N_ERROR)) {
            reset_lines(6);
            return false;
        }
        wr16(R_NSTS, N_XFER_DONE);
        lba += n; count -= n;
    }
    return true;
}

class Card : public BlockDevice {
public:
    bool gone = false;
    bool read(uint64_t lba, uint32_t count, void* buf) override {
        if (gone || lba + count > g_sectors) return false;
        MutexGuard g(g_io);
        return transfer(lba, count, static_cast<uint8_t*>(buf), false);
    }
    bool write(uint64_t lba, uint32_t count, const void* buf) override {
        if (gone || lba + count > g_sectors) return false;
        MutexGuard g(g_io);
        return transfer(lba, count, const_cast<uint8_t*>(static_cast<const uint8_t*>(buf)), true);
    }
    uint64_t sector_count() const override { return g_sectors; }
};
Card* g_dev = nullptr;

uint32_t get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint64_t get64(const uint8_t* p) { return get32(p) | uint64_t(get32(p + 4)) << 32; }

const char* g_why = "";
bool try_mount(BlockDevice* part, int number) {
    vfs::FileSystem* fs = FatFs::try_mount(part, true);   // знімний носій — можна писати
    if (!fs) fs = Ext2Fs::try_mount(part);
    if (!fs) fs = ExFatFs::try_mount(part, true);    // картки від 64 ГБ і великі флешки
    if (!fs) {
        uint8_t b[512];
        if (part->read(0, 1, b)) {
            if (b[3] == 'E' && b[4] == 'X' && b[5] == 'F' && b[6] == 'A' && b[7] == 'T') g_why = ", exFAT: cannot read";
            if (b[3] == 'N' && b[4] == 'T' && b[5] == 'F' && b[6] == 'S') g_why = ", NTFS: not supported";
        }
        return false;
    }
    char name[8] = "sd0";
    if (number > 0) { name[3] = 'p'; name[4] = char('0' + number); name[5] = 0; }
    vfs::mount(name, fs);
    if (!g_mount[0]) for (int i = 0; i < 8; ++i) g_mount[i] = name[i];
    return true;
}

void mount_card() {
    g_mount[0] = 0;
    g_why = ", no FAT32/ext2 found";
    uint8_t mbr[512];
    if (!g_dev->read(0, 1, mbr)) { g_why = ", cannot read the card"; return; }
    uint8_t hdr[512];
    if (g_dev->read(1, 1, hdr) && hdr[0] == 'E' && hdr[1] == 'F' && hdr[2] == 'I' && hdr[3] == ' ') {   // GPT
        const uint64_t lba = get64(hdr + 72);
        uint8_t sec[512];
        for (int s = 0, number = 0; s < 4; ++s) {
            if (!g_dev->read(lba + uint64_t(s), 1, sec)) break;
            for (int e = 0; e < 4; ++e) {
                const uint8_t* p = sec + e * 128;
                ++number;
                const uint64_t first = get64(p + 32), last = get64(p + 40);
                if (!first || last < first || last >= g_sectors) continue;
                auto* part = new Partition(g_dev, first, last - first + 1);
                if (!try_mount(part, number)) delete part;
            }
        }
        return;
    }
    if (try_mount(g_dev, 0)) return;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return;
    for (int i = 0; i < 4; ++i) {
        const uint8_t* e = mbr + 446 + i * 16;
        const uint32_t first = get32(e + 8), count = get32(e + 12);
        if (!e[4] || !count || e[4] == 0xEE) continue;
        auto* part = new Partition(g_dev, first, count);
        if (!try_mount(part, i + 1)) delete part;
    }
}

void card_inserted() {
    timer::sleep_ms(200);                         // контакти ще "дзеленчать"
    bool ok;
    { MutexGuard g(g_io); ok = init_card(); }
    char detail[64];
    int n = 0;
    auto put = [&](const char* s) { for (; *s && n < 62; ++s) detail[n++] = *s; };
    if (!ok) {
        put(g_problem ? g_problem : "cannot use this card");
        detail[n] = 0;
        if (g_event) g_event(true, "", detail);
        return;
    }
    g_dev = new Card;
    mount_card();
    uint64_t mb = g_sectors / 2048;
    char digits[20]; int k = 0;
    do { digits[k++] = char('0' + mb % 10); mb /= 10; } while (mb && k < 20);
    while (k) detail[n++] = digits[--k];
    put(" MB");
    if (!g_mount[0]) put(g_why);
    detail[n] = 0;
    if (g_event) g_event(true, g_mount, detail);
}

} // namespace
bool eject() {
    if (!g_dev || g_dev->gone) return false;
    vfs::sync_prefix("sd0");
    vfs::unmount_prefix("sd0");
    g_dev->gone = true;                          // до наступної картки — ні читання, ні запису
    g_mount[0] = 0;
    return true;
}

namespace {
void card_removed() {
    vfs::unmount_prefix("sd0");
    if (g_dev) g_dev->gone = true;               // файлові системи можуть ще тримати вказівник
    g_dev = nullptr;
    g_card = false;
    g_mount[0] = 0;
    wr16(R_CLOCK, 0);
    wr8(R_POWER, 0);
    if (g_event) g_event(false, "", "");
}

bool g_present = false;
Mutex g_poll;
uint8_t g_pbus, g_pdev, g_pfn;

bool setup(uint8_t bus, uint8_t dev, uint8_t fn) {
    g_pbus = bus; g_pdev = dev; g_pfn = fn;
    const uint32_t bar = pci::read32(bus, dev, fn, 0x10) & ~0xFu;
    if (!bar) { g_problem = "controller has no registers"; return false; }
    pci::write32(bus, dev, fn, 0x04, pci::read32(bus, dev, fn, 0x04) | 0x06);
    vmm::map_page(kVirt, bar & ~0xFFFull, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    g_mmio = reinterpret_cast<volatile uint8_t*>(kVirt + (bar & 0xFFF));
    wr8(R_RESET, 1);                              // скинути все
    if (!wait_for([] { return rd8(R_RESET) == 0; }, 200)) { g_problem = "controller reset failed"; return false; }
    g_version = uint8_t(rd16(R_VERSION) & 0xFF);
    const uint32_t caps = rd32(R_CAPS);
    g_base_mhz = g_version >= 2 ? (caps >> 8) & 0xFF : (caps >> 8) & 0x3F;
    if (!g_base_mhz) g_base_mhz = 50;             // не вказано — найчастіше 50 МГц
    wr16(R_NSTSEN, 0xFFFF);                       // прапорці подій видно в регістрі стану,
    wr16(R_ESTSEN, 0xFFFF);
    wr16(R_NSIGEN, 0);                            // але переривань не просимо
    wr16(R_ESIGEN, 0);
    g_problem = "no card";
    return true;
}

void thread(void*) {
    for (uint16_t bus = 0; bus < 256 && !g_controller; ++bus)
        for (uint8_t dev = 0; dev < 32 && !g_controller; ++dev)
            for (uint8_t fn = 0; fn < 8; ++fn) {
                const uint32_t id = pci::read32(uint8_t(bus), dev, fn, 0);
                if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                const uint32_t cls = pci::read32(uint8_t(bus), dev, fn, 0x08) >> 8;
                if ((cls >> 8) != 0x0805) continue;   // SD host controller
                g_controller = true;
                g_pci_id = id;
                if (!setup(uint8_t(bus), dev, fn)) return;
                break;
            }
    if (!g_controller) { g_problem = "no SD card reader"; return; }
    for (;;) {
        {
            MutexGuard g(g_poll);
            const bool now = (rd32(R_STATE) & S_CARD) != 0;
            if (now && !g_present) card_inserted();
            if (!now && g_present) card_removed();
            g_present = now;
        }
        sched::sleep_ms(500);
    }
}

} // namespace

void start() { sched::spawn("sdcard", thread, nullptr, false); }

// Після сну: картку могли замінити — вважаємо вийнятою, потік за пів секунди перевірить знову.
void resume() {
    if (!g_controller) return;
    MutexGuard g(g_poll);
    if (g_present) card_removed();
    g_present = false;
    setup(g_pbus, g_pdev, g_pfn);
}
void set_event_handler(Event handler) { g_event = handler; }

Info info() {
    Info i{};
    i.controller = g_controller;
    i.pci_id = g_pci_id;
    i.card = g_card;
    i.sectors = g_sectors;
    i.high_capacity = g_hc;
    for (int k = 0; k < 8; ++k) i.mount[k] = g_mount[k];
    i.problem = g_problem;
    return i;
}

} // namespace sdhci
