// USB Mass Storage, Bulk-Only Transport (специфікація USB MSC BOT 1.0) з командами SCSI:
// INQUIRY, TEST UNIT READY, REQUEST SENSE, READ CAPACITY(10), READ(10), WRITE(10).
#include "usbmsd.hpp"
#include "usbdev.hpp"
#include "block.hpp"
#include "fatfs.hpp"
#include "exfat.hpp"
#include "ext2fs.hpp"
#include "vfs.hpp"
#include "scheduler.hpp"
#include "console.hpp"

namespace usbmsd {

namespace {

constexpr uint32_t kCbwSig = 0x43425355, kCswSig = 0x53425355;   // "USBC", "USBS"

void put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

class Stick : public BlockDevice {
public:
    usb::Device* dev = nullptr;
    uint8_t ep_in = 0, ep_out = 0, iface = 0;
    uint32_t tag = 1;
    uint64_t sectors = 0;
    int slot = -1;
    bool ejected = false;                // безпечно вийнято: більше не читаємо й не пишемо
    char vendor[9] = {}, product[17] = {};

    // Одна команда SCSI. dir_in — дані від пристрою. Повертає true, якщо статус "добре".
    bool command(const uint8_t* cb, uint8_t cb_len, void* data, uint32_t len, bool dir_in, uint32_t timeout_ms = 5000) {
        if (usb::gone(dev)) return false;
        uint8_t cbw[31] = {};
        put32(cbw, kCbwSig);
        put32(cbw + 4, tag);
        put32(cbw + 8, len);
        cbw[12] = dir_in ? 0x80 : 0x00;
        cbw[13] = 0;                     // LUN 0
        cbw[14] = cb_len;
        for (int i = 0; i < cb_len; ++i) cbw[15 + i] = cb[i];
        if (usb::bulk(dev, ep_out, cbw, 31, 1000) != 31) { recover(); return false; }

        if (len) {
            const int r = usb::bulk(dev, dir_in ? ep_in : ep_out, data, len, timeout_ms);
            if (r == usb::kStall) usb::clear_halt(dev, dir_in ? ep_in : ep_out);   // далі все одно читаємо CSW
            else if (r < 0) { recover(); return false; }
        }

        uint8_t csw[13];
        int r = usb::bulk(dev, ep_in, csw, 13, 2000);
        if (r == usb::kStall) { usb::clear_halt(dev, ep_in); r = usb::bulk(dev, ep_in, csw, 13, 2000); }
        if (r != 13 || get32(csw) != kCswSig || get32(csw + 4) != tag) { recover(); ++tag; return false; }
        ++tag;
        if (csw[12] == 2) { recover(); return false; }       // phase error
        return csw[12] == 0;
    }

    // Reset Recovery (BOT 5.3.4): скидання класу і зняття STALL з обох ендпоінтів.
    void recover() {
        usb::control(dev, 0x21, 0xFF, 0, iface, nullptr, 0, 1000);
        usb::clear_halt(dev, ep_in);
        usb::clear_halt(dev, ep_out);
    }

    bool read(uint64_t lba, uint32_t count, void* buf) override {
        if (ejected) return false;
        auto* p = static_cast<uint8_t*>(buf);
        while (count) {
            const uint32_t n = count > 32 ? 32 : count;      // 16 КБ за команду
            uint8_t cb[10] = {0x28, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba),
                              0, uint8_t(n >> 8), uint8_t(n), 0};
            if (lba + n > sectors || !retry(cb, p, n * 512, true)) return false;
            p += n * 512; lba += n; count -= n;
        }
        return true;
    }

    bool write(uint64_t lba, uint32_t count, const void* buf) override {
        if (ejected) return false;
        auto* p = static_cast<const uint8_t*>(buf);
        while (count) {
            const uint32_t n = count > 32 ? 32 : count;
            uint8_t cb[10] = {0x2A, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba),
                              0, uint8_t(n >> 8), uint8_t(n), 0};
            if (lba + n > sectors || !retry(cb, const_cast<uint8_t*>(p), n * 512, false)) return false;
            p += n * 512; lba += n; count -= n;
        }
        return true;
    }

    uint64_t sector_count() const override { return sectors; }

private:
    bool retry(const uint8_t* cb, void* data, uint32_t len, bool in) {
        for (int i = 0; i < 3; ++i) {
            if (command(cb, 10, data, len, in)) return true;
            if (usb::gone(dev)) return false;
            sense();
        }
        return false;
    }

public:
    void sense() {
        uint8_t cb[6] = {0x03, 0, 0, 0, 18, 0}, buf[18];
        command(cb, 6, buf, 18, true);
    }
};

constexpr int kMaxSticks = 4;
Stick* g_sticks[kMaxSticks] = {};

void mount_name(char* out, int slot, int part) {
    // usb0 або usb0p1
    int n = 0;
    out[n++] = 'u'; out[n++] = 's'; out[n++] = 'b'; out[n++] = char('0' + slot);
    if (part > 0) { out[n++] = 'p'; out[n++] = char('0' + part); }
    out[n] = 0;
}

uint64_t get64(const uint8_t* p) { return get32(p) | (uint64_t(get32(p + 4)) << 32); }

Event g_event = nullptr;
char g_first_mount[8];
int g_mounted = 0;          // скільки розділів підмонтовано під час останнього probe
bool g_exfat = false, g_ntfs = false;

bool try_mount(BlockDevice* part, int slot, int number) {
    vfs::FileSystem* fs = FatFs::try_mount(part, true);   // знімний носій — можна писати
    if (!fs) fs = Ext2Fs::try_mount(part);
    if (!fs) fs = ExFatFs::try_mount(part, true);    // картки від 64 ГБ і великі флешки
    if (!fs) {
        // Чого не вміємо — запам'ятати, щоб сказати людині, а не мовчати.
        uint8_t b[512];
        if (part->read(0, 1, b)) {
            if (b[3] == 'E' && b[4] == 'X' && b[5] == 'F' && b[6] == 'A' && b[7] == 'T') g_exfat = true;
            if (b[3] == 'N' && b[4] == 'T' && b[5] == 'F' && b[6] == 'S') g_ntfs = true;
        }
        return false;
    }
    char name[8];
    mount_name(name, slot, number);
    vfs::mount(name, fs);
    if (!g_mounted) for (int i = 0; i < 8; ++i) g_first_mount[i] = name[i];
    ++g_mounted;
    return true;
}

// Таблиця розділів GPT (так розмічає флешки, наприклад, Дискова утиліта на Mac).
bool mount_gpt(Stick* s) {
    uint8_t hdr[512];
    if (!s->read(1, 1, hdr)) return false;
    const char sig[] = "EFI PART";
    for (int i = 0; i < 8; ++i) if (hdr[i] != uint8_t(sig[i])) return false;
    const uint64_t entries_lba = get64(hdr + 72);
    const uint32_t entries = get32(hdr + 80), entry_size = get32(hdr + 84);
    if (entry_size < 128 || entry_size > 512 || 512 % entry_size) return true;
    uint8_t sector[512];
    int number = 0;
    for (uint32_t i = 0; i < entries && i < 128; ++i) {
        const uint64_t byte = uint64_t(i) * entry_size;
        if (byte % 512 == 0 && !s->read(entries_lba + byte / 512, 1, sector)) break;
        const uint8_t* e = sector + byte % 512;
        bool empty = true;
        for (int k = 0; k < 16; ++k) if (e[k]) empty = false;
        ++number;
        if (empty || number > 9) continue;
        const uint64_t first = get64(e + 32), last = get64(e + 40);
        if (last < first || last >= s->sectors) continue;
        auto* part = new Partition(s, first, last - first + 1);
        if (!try_mount(part, s->slot, number)) delete part;
    }
    return true;
}

void mount_partitions(Stick* s) {
    g_mounted = 0;
    g_first_mount[0] = 0;
    g_exfat = g_ntfs = false;
    uint8_t mbr[512];
    if (!s->read(0, 1, mbr)) return;
    if (mount_gpt(s)) return;
    // Файлова система на всю флешку (без таблиці розділів)?
    if (try_mount(s, s->slot, 0)) return;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return;
    for (int i = 0; i < 4; ++i) {
        const uint8_t* e = mbr + 446 + i * 16;
        const uint32_t first = get32(e + 8), count = get32(e + 12);
        if (!e[4] || !count || e[4] == 0xEE) continue;       // порожній або GPT-захисний
        auto* part = new Partition(s, first, count);
        if (!try_mount(part, s->slot, i + 1)) delete part;
    }
}

} // namespace

bool probe(usb::Device* d) {
    // Інтерфейс класу 8 (Mass Storage), підклас 6 (SCSI), протокол 0x50 (Bulk-Only).
    uint16_t len = 0;
    const uint8_t* cfg = usb::config(d, len);
    int iface = -1;
    uint8_t ep_in = 0, ep_out = 0;
    bool ours = false;
    for (int i = 0; i + 1 < len && cfg[i] >= 2; i += cfg[i]) {
        if (cfg[i + 1] == 4 && i + 8 < len) {
            ours = cfg[i + 5] == 8 && cfg[i + 6] == 6 && cfg[i + 7] == 0x50;
            if (ours && iface < 0) iface = cfg[i + 2];
        } else if (cfg[i + 1] == 5 && ours && i + 3 < len && (cfg[i + 3] & 3) == 2) {   // bulk
            if (cfg[i + 2] & 0x80) { if (!ep_in) ep_in = cfg[i + 2]; }
            else if (!ep_out) ep_out = cfg[i + 2];
        }
    }
    if (iface < 0 || !ep_in || !ep_out) return false;

    int slot = -1;
    for (int i = 0; i < kMaxSticks; ++i) if (!g_sticks[i]) { slot = i; break; }
    if (slot < 0) { usb::set_note(d, "flash drive (too many)"); return false; }

    auto* s = new Stick;
    s->dev = d; s->ep_in = ep_in; s->ep_out = ep_out; s->iface = uint8_t(iface); s->slot = slot;
    usb::set_note(d, "flash drive: starting");

    uint8_t inq[36] = {};
    const uint8_t inquiry[6] = {0x12, 0, 0, 0, 36, 0};
    if (!s->command(inquiry, 6, inq, 36, true)) { usb::set_note(d, "flash drive: INQUIRY failed"); delete s; return true; }
    for (int i = 0; i < 8; ++i) s->vendor[i] = char(inq[8 + i]);
    for (int i = 0; i < 16; ++i) s->product[i] = char(inq[16 + i]);

    // Готовність: деякі флешки перші секунди відповідають "не готова".
    const uint8_t tur[6] = {0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 20 && !s->command(tur, 6, nullptr, 0, false); ++i) { s->sense(); sched::sleep_ms(100); }

    uint8_t cap[8] = {};
    const uint8_t read_cap[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    bool got = false;
    for (int i = 0; i < 3 && !got; ++i) { got = s->command(read_cap, 10, cap, 8, true); if (!got) s->sense(); }
    if (!got) { usb::set_note(d, "flash drive: no capacity"); delete s; return true; }
    if (be32(cap + 4) != 512) { usb::set_note(d, "flash drive: sector size not 512"); delete s; return true; }
    s->sectors = uint64_t(be32(cap)) + 1;

    g_sticks[slot] = s;
    mount_partitions(s);

    // Підпис: "flash drive usb0, 7633 MB"
    char note[64];
    int n = 0;
    const char* a = "flash drive usb";
    for (; *a; ++a) note[n++] = *a;
    note[n++] = char('0' + slot);
    note[n++] = ','; note[n++] = ' ';
    uint64_t mb = s->sectors / 2048;
    char digits[20]; int k = 0;
    do { digits[k++] = char('0' + mb % 10); mb /= 10; } while (mb && k < 20);
    while (k && n < 40) note[n++] = digits[--k];
    note[n++] = ' '; note[n++] = 'M'; note[n++] = 'B';
    const char* tail = g_mounted ? "" : g_exfat ? ", exFAT: cannot read" : g_ntfs ? ", NTFS: not supported"
                                 : ", no FAT32/ext2 found";
    for (; *tail && n < 62; ++tail) note[n++] = *tail;
    note[n] = 0;
    usb::set_note(d, note);
    if (g_event) {
        // Для сповіщення: "7450 MB" або причина, чому не відкрилась.
        const char* detail = note;
        for (const char* p = note; *p; ++p) if (*p == ',' && p[1] == ' ') { detail = p + 2; break; }
        g_event(slot, true, g_first_mount, detail);
    }
    return true;
}

void detach(usb::Device* d) {
    for (int i = 0; i < kMaxSticks; ++i) {
        Stick* s = g_sticks[i];
        if (!s || s->dev != d) continue;
        char name[8];
        mount_name(name, i, 0);
        vfs::unmount_prefix(name);
        // Файлові системи можуть ще тримати вказівник на флешку: об'єкт не знищуємо,
        // а читання вже повертатимуть помилку (пристрій позначено як від'єднаний).
        g_sticks[i] = nullptr;
        if (g_event) g_event(i, false, "", "");
    }
}

bool eject(int slot) {
    if (slot < 0 || slot >= kMaxSticks || !g_sticks[slot] || g_sticks[slot]->ejected) return false;
    Stick* s = g_sticks[slot];
    char name[8];
    mount_name(name, slot, 0);
    vfs::sync_prefix(name);                                   // таблиці FAT/exFAT і все, що в кеші, — на флешку
    const uint8_t sync_cache[10] = {0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0};   // SYNCHRONIZE CACHE: кеш самої флешки
    s->command(sync_cache, 10, nullptr, 0, false, 10000);
    const uint8_t stop[6] = {0x1B, 0, 0, 0, 0x02, 0};         // START STOP UNIT: зупинити, "вийняти" (LoEj)
    s->command(stop, 6, nullptr, 0, false, 5000);
    s->ejected = true;
    vfs::unmount_prefix(name);
    return true;
}

void set_event_handler(Event handler) { g_event = handler; }

} // namespace usbmsd
