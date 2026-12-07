#include "storage.hpp"
#include "ahci.hpp"
#include "fatfs.hpp"
#include "vfs.hpp"
#include "console.hpp"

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
    if (part.read(2, 1, sb) && sb[56] == 0x53 && sb[57] == 0xEF) return "ext2/3/4 (Linux)"; // магія 0xEF53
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
    if (FatFs* fat = FatFs::try_mount(part)) {
        // Ім'я точки монтування: hd0p1, hd0p2, ...
        char* n = p.mount_name;
        n[0] = 'h'; n[1] = 'd'; n[2] = char('0' + disk); n[3] = 'p';
        if (number >= 10) { n[4] = char('0' + number / 10); n[5] = char('0' + number % 10); n[6] = 0; }
        else { n[4] = char('0' + number); n[5] = 0; }
        vfs::mount(n, fat);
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

} // namespace

void init() {
    g_controller = ahci::init();
    for (int i = 0; i < ahci::disk_count(); ++i) scan_disk(i);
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
    console.print("Disks are read-only for now.\n");
}

} // namespace storage
