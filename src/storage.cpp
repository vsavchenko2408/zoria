#include "storage.hpp"
#include "ahci.hpp"
#include "fatfs.hpp"
#include "vfs.hpp"
#include "console.hpp"
#include "ext2fs.hpp"
#include "crc32.hpp"

namespace storage {

namespace {

struct PartInfo {
    int disk;
    int number;
    uint64_t first, sectors;
    const char* scheme;     // "MBR" або "GPT"
    const char* fs;         // що на розділі
    char mount_name[16];    // "" якщо не підмонтовано
};

constexpr int kMaxParts = 32;
PartInfo g_parts[kMaxParts];
int g_part_count = 0;
bool g_controller = false;

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

bool starts(const uint8_t* p, const char* s) {
    for (; *s; ++s, ++p) if (*p != uint8_t(*s)) return false;
    return true;
}

// Визначити файлову систему за "сигнатурами" в перших секторах розділу.
const char* detect_fs(BlockDevice& part) {
    uint8_t s[1024];
    if (!part.read(0, 2, s)) return "unreadable";
    if (starts(s + 3, "NTFS    ")) return "NTFS";
    if (starts(s + 3, "EXFAT   ")) return "exFAT";
    if (starts(s + 82, "FAT32   ")) return "FAT32";
    if (starts(s + 54, "FAT16   ")) return "FAT16";
    if (starts(s + 54, "FAT12   ")) return "FAT12";
    uint8_t sb[512];
    if (part.read(2, 1, sb) && sb[56] == 0x53 && sb[57] == 0xEF) {          // магія ext 0xEF53
        const uint32_t compat = le32(sb + 92), incompat = le32(sb + 96);
        if (incompat & 0x40) return "ext4";                              // extents
        if (compat & 0x04) return "ext3";                                // журнал
        return "ext2";
    }
    uint8_t sw[512];
    if (part.read(7, 1, sw) && starts(sw + 502, "SWAPSPACE2")) return "Linux swap";
    return "unknown";
}

void add_partition(int disk, int number, uint64_t first, uint64_t sectors, const char* scheme) {
    if (g_part_count >= kMaxParts || !sectors) return;
    PartInfo& p = g_parts[g_part_count++];
    p = {disk, number, first, sectors, scheme, "unknown", {}};

    auto* part = new Partition(ahci::disk(disk), first, sectors);
    p.fs = detect_fs(*part);
    vfs::FileSystem* fs = FatFs::try_mount(part);
    if (!fs) fs = Ext2Fs::try_mount(part);
    if (fs) {
        // Ім'я точки монтування: hd0p1, hd0p2, ...
        char* n = p.mount_name;
        n[0] = 'h'; n[1] = 'd'; n[2] = char('0' + disk); n[3] = 'p';
        if (number >= 10) { n[4] = char('0' + number / 10); n[5] = char('0' + number % 10); n[6] = 0; }
        else { n[4] = char('0' + number); n[5] = 0; }
        vfs::mount(n, fs);
        if (fs->writable()) p.fs = "ext2 (read/write)";
    } else {
        delete part;
    }
}

void scan_disk(int index) {
    ahci::Disk* d = ahci::disk(index);
    uint8_t mbr[512];
    if (!d->read(0, 1, mbr) || mbr[510] != 0x55 || mbr[511] != 0xAA) return;

    bool gpt = false;
    for (int i = 0; i < 4; ++i) if (mbr[446 + i * 16 + 4] == 0xEE) gpt = true;

    if (!gpt) {
        for (int i = 0; i < 4; ++i) {
            const uint8_t* e = mbr + 446 + i * 16;
            const uint8_t type = e[4];
            if (type == 0 || type == 0x05 || type == 0x0F) continue; // порожній / розширений (поки без логічних)
            add_partition(index, i + 1, le32(e + 8), le32(e + 12), "MBR");
        }
        return;
    }

    uint8_t hdr[512];
    if (!d->read(1, 1, hdr) || !starts(hdr, "EFI PART")) return;
    const uint64_t entries_lba = le64(hdr + 72);
    const uint32_t entries = le32(hdr + 80), entry_size = le32(hdr + 84);
    if (entry_size < 128 || entry_size > 512) return;
    uint8_t sector[512];
    int number = 0;
    for (uint32_t i = 0; i < entries && i < 128; ++i) {
        const uint64_t byte = uint64_t(i) * entry_size;
        if (byte % 512 == 0 && !d->read(entries_lba + byte / 512, 1, sector)) return;
        const uint8_t* e = sector + byte % 512;
        bool empty = true;
        for (int k = 0; k < 16; ++k) if (e[k]) empty = false;   // нульовий GUID типу = порожній запис
        ++number;
        if (empty) continue;
        const uint64_t first = le64(e + 32), last = le64(e + 40);
        if (last >= first) add_partition(index, number, first, last - first + 1, "GPT");
    }
}

void print_size(uint64_t sectors) {
    const uint64_t mb = sectors / 2048;
    if (mb >= 10240) console.dec(mb / 1024).print(" GB");
    else console.dec(mb).print(" MB");
}


// ---- Створення таблиці розділів GPT ----
void put_guid(uint8_t* out, const char* text) {
    // "C12A7328-F81F-11D2-BA4B-00A0C93EC93B": перші три поля записуються little-endian.
    uint8_t raw[16];
    int n = 0;
    for (const char* p = text; *p && n < 16; ++p) {
        if (*p == '-') continue;
        auto hex = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
        raw[n++] = uint8_t(hex(p[0]) << 4 | hex(p[1]));
        ++p;
    }
    const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (int i = 0; i < 16; ++i) out[i] = raw[order[i]];
}

void random_guid(uint8_t* out) {
    static uint64_t seed = 0;
    if (!seed) { uint32_t lo, hi; asm volatile("rdtsc" : "=a"(lo), "=d"(hi)); seed = (uint64_t(hi) << 32 | lo) | 1; }
    for (int i = 0; i < 16; ++i) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; out[i] = uint8_t(seed); }
    out[7] = uint8_t((out[7] & 0x0F) | 0x40);   // версія 4 (байти в GUID переставлені)
    out[8] = uint8_t((out[8] & 0x3F) | 0x80);
}

void put_le32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void put_le64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i)); }

constexpr uint64_t kBootStart = 2048, kBootSectors = 512ull * 2048;   // 512 МБ з 1-го мегабайта

bool write_gpt(ahci::Disk* d) {
    const uint64_t last = d->sector_count() - 1;
    const uint64_t first_usable = 34, last_usable = last - 33;
    const uint64_t data_start = kBootStart + kBootSectors;
    const uint64_t data_end = ((last_usable + 1) & ~2047ull) - 1;        // кратно 1 МБ
    if (data_end <= data_start + 2048) return false;                    // диск замалий

    // Записи розділів: 128 штук по 128 байтів = 32 сектори.
    auto* entries = new uint8_t[128 * 128]();
    auto name = [](uint8_t* e, const char* s) { for (int i = 0; s[i] && i < 36; ++i) e[56 + i * 2] = uint8_t(s[i]); };
    put_guid(entries, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B");        // EFI System: місце під завантажувач
    random_guid(entries + 16);
    put_le64(entries + 32, kBootStart);
    put_le64(entries + 40, kBootStart + kBootSectors - 1);
    name(entries, "ZORIA BOOT");
    uint8_t* e2 = entries + 128;
    put_guid(e2, "0FC63DAF-8483-4772-8E79-3D69D8477DE4");              // Linux filesystem data
    random_guid(e2 + 16);
    put_le64(e2 + 32, data_start);
    put_le64(e2 + 40, data_end);
    name(e2, "Zoria");
    const uint32_t entries_crc = crc32(entries, 128 * 128);

    uint8_t disk_guid[16];
    random_guid(disk_guid);
    auto make_header = [&](uint8_t* h, uint64_t my_lba, uint64_t alt_lba, uint64_t entries_lba) {
        for (int i = 0; i < 512; ++i) h[i] = 0;
        const char sig[] = "EFI PART";
        for (int i = 0; i < 8; ++i) h[i] = uint8_t(sig[i]);
        put_le32(h + 8, 0x00010000);       // ревізія 1.0
        put_le32(h + 12, 92);              // розмір заголовка
        put_le64(h + 24, my_lba);
        put_le64(h + 32, alt_lba);
        put_le64(h + 40, first_usable);
        put_le64(h + 48, last_usable);
        for (int i = 0; i < 16; ++i) h[56 + i] = disk_guid[i];
        put_le64(h + 72, entries_lba);
        put_le32(h + 80, 128);
        put_le32(h + 84, 128);
        put_le32(h + 88, entries_crc);
        put_le32(h + 16, crc32(h, 92));    // CRC самого заголовка — рахується з нулем у цьому полі
    };

    // Захисний MBR: старі програми бачать один розділ типу 0xEE на весь диск і не чіпають його.
    uint8_t mbr[512] = {};
    mbr[446 + 1] = 0x00; mbr[446 + 2] = 0x02; mbr[446 + 3] = 0x00;     // CHS початку
    mbr[446 + 4] = 0xEE;
    mbr[446 + 5] = 0xFF; mbr[446 + 6] = 0xFF; mbr[446 + 7] = 0xFF;     // CHS кінця
    put_le32(mbr + 446 + 8, 1);
    put_le32(mbr + 446 + 12, last > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(last));
    mbr[510] = 0x55; mbr[511] = 0xAA;

    uint8_t hdr[512];
    bool ok = d->write(0, 1, mbr);
    make_header(hdr, 1, last, 2);
    ok = ok && d->write(1, 1, hdr) && d->write(2, 32, entries);
    make_header(hdr, last, 1, last - 32);                               // резервна копія в кінці диска
    ok = ok && d->write(last - 32, 32, entries) && d->write(last, 1, hdr);

    // Затерти перший мегабайт розділу завантажувача, щоб старі ФС там не "воскресли".
    auto* zero = new uint8_t[64 * 1024]();
    for (uint64_t s = 0; s < 2048 && ok; s += 128) ok = d->write(kBootStart + s, 128, zero);
    delete[] zero;
    delete[] entries;
    return ok && d->flush();
}

} // namespace

// /home — тека "home" на першому розділі, куди можна писати (на SL500 це /hd0p2/home).
// Усередині — Documents і Pictures. Створюється сама при першому старті.
void setup_home() {
    vfs::unmount_prefix("home");
    for (int i = 0; i < vfs::mount_count(); ++i) {
        const char* m = vfs::mount_name(i);
        if (m[0] != 'h' || m[1] != 'd') continue;
        vfs::FileSystem* fs = vfs::mounted(m);
        if (!fs || !fs->writable()) continue;
        vfs::Entry e;
        if (!fs->stat("home", e)) fs->mkdir("home");
        if (!fs->stat("home", e) || !e.is_dir) continue;
        if (!fs->stat("home/Documents", e)) fs->mkdir("home/Documents");
        if (!fs->stat("home/Pictures", e)) fs->mkdir("home/Pictures");
        vfs::mount("home", new vfs::SubdirFs(fs, "home"));
        return;
    }
}

void init() {
    g_controller = ahci::init();
    for (int i = 0; i < ahci::disk_count(); ++i) scan_disk(i);
    setup_home();
}

void rescan() {
    vfs::unmount_prefix("home");
    vfs::unmount_prefix("hd");   // старі об'єкти ФС свідомо не звільняємо: операція рідкісна
    g_part_count = 0;
    for (int i = 0; i < ahci::disk_count(); ++i) scan_disk(i);
    setup_home();
}

int disk_count() { return ahci::disk_count(); }
const char* disk_model(int index) { return ahci::disk(index)->model(); }
uint64_t disk_sectors(int index) { return ahci::disk(index)->sector_count(); }

bool format_disk(int index, void (*progress)(unsigned percent)) {
    ahci::Disk* d = ahci::disk(index);
    if (!d) return false;
    vfs::unmount_prefix("home");
    vfs::unmount_prefix("hd");
    if (!write_gpt(d)) { rescan(); return false; }
    const uint64_t data_start = kBootStart + kBootSectors;
    const uint64_t data_end = ((d->sector_count() - 34) & ~2047ull) - 1;
    Partition part(d, data_start, data_end - data_start + 1);
    const bool ok = Ext2Fs::format(&part, "zoria", progress);
    rescan();
    return ok;
}

void print_disks() {
    if (!g_controller) { console.print("No AHCI SATA controller found.\n"); return; }
    console.print("AHCI: CAP=").hex(ahci::controller_cap(), 8).print(" ports=").hex(ahci::controller_ports(), 8).print('\n');
    for (int r = 0; r < ahci::report_count(); ++r) {
        const auto& rep = ahci::report(r);
        console.print("  port ").dec(rep.port).print(": ").print(rep.status)
               .print("  SSTS=").hex(rep.ssts, 3).print(" SIG=").hex(rep.sig, 8).print(" TFD=").hex(rep.tfd, 2);
        if (rep.is) console.print(" IS=").hex(rep.is, 8);
        console.print('\n');
    }
    if (!ahci::disk_count()) { console.print("No usable SATA disks.\n"); return; }
    for (int i = 0; i < ahci::disk_count(); ++i) {
        ahci::Disk* d = ahci::disk(i);
        console.set_color({120, 220, 255});
        console.print("hd").dec(i).print(": ").print(d->model()).print(", ");
        print_size(d->sector_count());
        console.print(" (SATA port ").dec(d->port()).print(")\n");
        console.set_color({220, 220, 220});
        for (int p = 0; p < g_part_count; ++p) {
            const PartInfo& pi = g_parts[p];
            if (pi.disk != i) continue;
            console.print("  part ").dec(pi.number).print("  ");
            print_size(pi.sectors);
            console.print("  ").print(pi.scheme).print("  ").print(pi.fs);
            if (pi.mount_name[0]) {
                console.set_color({90, 220, 120});
                console.print("  -> /").print(pi.mount_name);
                console.set_color({220, 220, 220});
            }
            console.print('\n');
        }
    }
    console.print("FAT: read-only.  ext2: read/write.  'format hd0' erases a disk.\n");
}

} // namespace storage
