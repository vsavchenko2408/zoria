#include "installer.hpp"
#include "ahci.hpp"
#include "block.hpp"
#include "storage.hpp"
#include "vfs.hpp"
#include "rtc.hpp"
#include "crc32.hpp"
#include "limine-bios-hdd.h"   // стадії 1 і 2 завантажувача Limine (BSD-2-Clause), та сама версія, що й limine-bios.sys

namespace installer {

namespace {

const uint8_t* g_kernel = nullptr;  uint64_t g_kernel_size = 0;
const uint8_t* g_initrd = nullptr;  uint64_t g_initrd_size = 0;
char g_cmdline[128] = {};

// Розмітка, яку створює "format hd0": розділ 1 = 512 МБ з 1-го мегабайта.
constexpr uint64_t kBootStart = 2048, kBootSectors = 512ull * 2048;
// Друга стадія Limine лежить у вільному проміжку між таблицею GPT (до LBA 33) і розділом 1.
constexpr uint64_t kStage2Lba = 64;

void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void put32(uint8_t* p, uint32_t v) { put16(p, uint16_t(v)); put16(p + 2, uint16_t(v >> 16)); }
void put64(uint8_t* p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

void copy(void* dst, const void* src, uint64_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    auto* s = static_cast<const uint8_t*>(src);
    while (n--) *d++ = *s++;
}
void zero(void* dst, uint64_t n) { auto* d = static_cast<uint8_t*>(dst); while (n--) *d++ = 0; }
uint64_t length(const char* s) { uint64_t n = 0; while (s[n]) ++n; return n; }

// Прочитати файл повністю в купу (nullptr, якщо немає).
uint8_t* read_whole(const char* path, uint64_t& size) {
    vfs::Entry e;
    if (!vfs::stat(path, e) || e.is_dir || e.size == 0) return nullptr;
    auto* buf = new uint8_t[e.size];
    if (vfs::read(path, 0, buf, e.size) != int64_t(e.size)) { delete[] buf; return nullptr; }
    size = e.size;
    return buf;
}

// ---- FAT32 "з нуля": файли кладемо підряд, тож ланцюжки кластерів прості ------------------
class Fat32Builder {
public:
    static constexpr uint32_t kSpc = 8;              // 8 секторів = 4 КБ на кластер
    static constexpr uint32_t kReserved = 32;
    static constexpr uint32_t kClusterBytes = kSpc * 512;

    struct Dir {
        uint32_t cluster;
        uint8_t data[kClusterBytes];
        uint32_t used;   // скільки 32-байтових записів зайнято
    };

    explicit Fat32Builder(BlockDevice* dev) : dev_(dev) {
        total_ = uint32_t(dev->sector_count());
        // Формула з офіційної специфікації Microsoft FAT (fatgen103).
        const uint32_t tmp1 = total_ - kReserved, tmp2 = (256 * kSpc + 2) / 2;
        fat_sectors_ = (tmp1 + tmp2 - 1) / tmp2;
        data_start_ = kReserved + 2 * fat_sectors_;
        clusters_ = (total_ - data_start_) / kSpc;
        fat_ = new uint32_t[fat_sectors_ * 128]();
        fat_[0] = 0x0FFFFFF8;
        fat_[1] = 0x0FFFFFFF;
        const rtc::DateTime t = rtc::local_now();
        date_ = uint16_t(((t.year - 1980) << 9) | (t.month << 5) | t.day);
        time_ = uint16_t((t.hour << 11) | (t.minute << 5) | (t.second / 2));
        root_ = new_dir(0);
        add_raw(root_, "ZORIA BOOT ", 0x08, 0, 0);   // мітка тому
    }
    ~Fat32Builder() {
        for (uint32_t i = 0; i < dir_count_; ++i) delete dirs_[i];
        delete[] fat_;
    }

    Dir* root() { return root_; }
    uint32_t clusters() const { return clusters_; }

    Dir* mkdir(Dir* parent, const char* name, const char* sfn) {
        Dir* d = new_dir(parent == root_ ? 0 : parent->cluster);
        if (!d) return nullptr;
        add(parent, name, sfn, 0x10, d->cluster, 0);
        return d;
    }

    bool add_file(Dir* dir, const char* name, const char* sfn, const void* data, uint64_t size) {
        uint32_t first = 0;
        if (size) {
            const uint32_t count = uint32_t((size + kClusterBytes - 1) / kClusterBytes);
            first = alloc(count);
            if (!first) return false;
            const uint64_t whole = size / 512;
            const auto* bytes = static_cast<const uint8_t*>(data);
            if (whole && !dev_->write(lba(first), uint32_t(whole), bytes)) return false;
            if (size % 512) {
                uint8_t tail[512] = {};
                copy(tail, bytes + whole * 512, size % 512);
                if (!dev_->write(lba(first) + whole, 1, tail)) return false;
            }
        }
        return add(dir, name, sfn, 0x20, first, uint32_t(size));
    }

    bool finish(uint32_t volume_id) {
        for (uint32_t i = 0; i < dir_count_; ++i)
            if (!dev_->write(lba(dirs_[i]->cluster), kSpc, dirs_[i]->data)) return false;
        for (uint32_t copy_no = 0; copy_no < 2; ++copy_no)
            if (!dev_->write(kReserved + copy_no * fat_sectors_, fat_sectors_, fat_)) return false;

        uint8_t* res = new uint8_t[kReserved * 512]();
        uint8_t* bs = res;
        bs[0] = 0xEB; bs[1] = 0x58; bs[2] = 0x90;
        copy(bs + 3, "ZORIA   ", 8);
        put16(bs + 11, 512);
        bs[13] = kSpc;
        put16(bs + 14, kReserved);
        bs[16] = 2;                                  // дві копії FAT
        bs[21] = 0xF8;                               // жорсткий диск
        put16(bs + 24, 63);
        put16(bs + 26, 255);
        put32(bs + 28, uint32_t(kBootStart));        // секторів перед розділом
        put32(bs + 32, total_);
        put32(bs + 36, fat_sectors_);
        put32(bs + 44, 2);                           // корінь у кластері 2
        put16(bs + 48, 1);                           // FSInfo
        put16(bs + 50, 6);                           // резервна копія завантажувального сектора
        bs[64] = 0x80;
        bs[66] = 0x29;
        put32(bs + 67, volume_id);
        copy(bs + 71, "ZORIA BOOT ", 11);
        copy(bs + 82, "FAT32   ", 8);
        bs[510] = 0x55; bs[511] = 0xAA;

        uint8_t* fsi = res + 512;
        put32(fsi, 0x41615252);
        put32(fsi + 484, 0x61417272);
        put32(fsi + 488, clusters_ - (next_ - 2));   // вільні кластери
        put32(fsi + 492, next_);
        put32(fsi + 508, 0xAA550000);

        copy(res + 6 * 512, res, 1024);              // копії в секторах 6 і 7
        const bool ok = dev_->write(0, kReserved, res);
        delete[] res;
        return ok;
    }

private:
    uint64_t lba(uint32_t cluster) const { return data_start_ + uint64_t(cluster - 2) * kSpc; }

    uint32_t alloc(uint32_t count) {
        if (next_ + count > clusters_ + 2) return 0;
        const uint32_t first = next_;
        for (uint32_t i = 0; i < count; ++i)
            fat_[first + i] = (i + 1 == count) ? 0x0FFFFFFF : first + i + 1;
        next_ += count;
        return first;
    }

    Dir* new_dir(uint32_t parent_cluster) {
        if (dir_count_ >= 8) return nullptr;
        const uint32_t c = alloc(1);
        if (!c) return nullptr;
        Dir* d = new Dir;
        zero(d, sizeof(Dir));
        d->cluster = c;
        dirs_[dir_count_++] = d;
        if (c != 2) {                                   // у кореня немає "." і ".."
            add_raw(d, ".          ", 0x10, c, 0);
            add_raw(d, "..         ", 0x10, parent_cluster, 0);
        }
        return d;
    }

    uint8_t* slot(Dir* d) {
        if (d->used >= kClusterBytes / 32) return nullptr;
        return d->data + 32 * d->used++;
    }

    bool add_raw(Dir* d, const char* sfn, uint8_t attr, uint32_t cluster, uint32_t size) {
        uint8_t* e = slot(d);
        if (!e) return false;
        copy(e, sfn, 11);
        e[11] = attr;
        put16(e + 14, time_); put16(e + 16, date_); put16(e + 18, date_);
        put16(e + 20, uint16_t(cluster >> 16));
        put16(e + 22, time_); put16(e + 24, date_);
        put16(e + 26, uint16_t(cluster));
        put32(e + 28, size);
        return true;
    }

    // Довге ім'я (LFN) + коротке 8.3. Limine і наш драйвер FAT шукають за довгим.
    bool add(Dir* d, const char* name, const char* sfn, uint8_t attr, uint32_t cluster, uint32_t size) {
        uint8_t sum = 0;
        for (int i = 0; i < 11; ++i) sum = uint8_t(((sum & 1) << 7) + (sum >> 1) + uint8_t(sfn[i]));
        const uint32_t len = uint32_t(length(name));
        const uint32_t parts = (len + 12) / 13;
        static const uint8_t kPos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
        for (uint32_t k = parts; k >= 1; --k) {
            uint8_t* e = slot(d);
            if (!e) return false;
            e[0] = uint8_t(k | (k == parts ? 0x40 : 0));
            e[11] = 0x0F;
            e[13] = sum;
            for (uint32_t i = 0; i < 13; ++i) {
                const uint32_t idx = (k - 1) * 13 + i;
                uint16_t ch = idx < len ? uint8_t(name[idx]) : (idx == len ? 0x0000 : 0xFFFF);
                put16(e + kPos[i], ch);
            }
        }
        return add_raw(d, sfn, attr, cluster, size);
    }

    BlockDevice* dev_;
    uint32_t total_, fat_sectors_, data_start_, clusters_;
    uint32_t* fat_;
    uint32_t next_ = 2;
    Dir* dirs_[8] = {};
    uint32_t dir_count_ = 0;
    Dir* root_ = nullptr;
    uint16_t date_ = 0, time_ = 0;
};

// ---- Конфігурація меню Limine -------------------------------------------------------------
void append(char* out, uint64_t& pos, const char* s) { while (*s) out[pos++] = *s++; out[pos] = 0; }

// hidden: меню Limine сховане (quiet), але будь-яка клавіша протягом 2 с його показує
// (Limine CONFIG.md: "If TIMEOUT is not 0, the TIMEOUT still occurs, and pressing any key
// during the timeout will reveal the menu and disable quiet mode").
uint64_t make_config(char* out, bool have_old, bool hidden) {
    uint64_t p = 0;
    append(out, p, hidden ? "timeout: 2\nquiet: yes\n# zoria-menu: hidden (press any key while starting)\n"
                          : "timeout: 5\n# zoria-menu: shown\n");
    append(out, p,
        "\n"
        "/Zoria OS\n"
        "    protocol: limine\n"
        "    path: boot():/boot/kernel\n"
        "    module_path: boot():/boot/initrd.tar\n"
        "    resolution: 1280x800\n"
        "\n"
        "# New version from a FAT32 USB stick labelled ZORIAUPD (files kernel + initrd.tar)\n"
        "/Zoria OS - update from USB stick\n"
        "    protocol: limine\n"
        "    path: fslabel(ZORIAUPD):/kernel\n"
        "    module_path: fslabel(ZORIAUPD):/initrd.tar\n"
        "    cmdline: update\n"
        "    resolution: 1280x800\n"
        "\n"
        "# Without video acceleration (if the screen misbehaves after an update)\n"
        "/Zoria OS - safe video\n"
        "    protocol: limine\n"
        "    path: boot():/boot/kernel\n"
        "    module_path: boot():/boot/initrd.tar\n"
        "    cmdline: nogpu\n"
        "    resolution: 1280x800\n");
    if (have_old) append(out, p,
        "\n"
        "/Zoria OS - previous version\n"
        "    protocol: limine\n"
        "    path: boot():/boot/kernel.old\n"
        "    module_path: boot():/boot/initrd.old\n"
        "    resolution: 1280x800\n");
    return p;
}

// Чи сховане меню зараз (за limine.conf на диску). Старі встановлення без позначки — нове типове: сховане.
bool conf_hidden(int index) {
    char path[24] = "/hd0p1/limine.conf";
    path[3] = char('0' + index);
    uint64_t n = 0;
    uint8_t* c = read_whole(path, n);
    if (!c) return true;
    const char* key = "# zoria-menu: shown";
    bool shown = false;
    for (uint64_t i = 0; i < n && !shown; ++i) {
        uint64_t k = 0;
        while (key[k] && i + k < n && c[i + k] == uint8_t(key[k])) ++k;
        if (!key[k]) shown = true;
    }
    delete[] c;
    return !shown;
}

bool check_layout(ahci::Disk* d) {
    uint8_t hdr[512], ent[512];
    if (!d->read(1, 1, hdr)) return false;
    const char* sig = "EFI PART";
    for (int i = 0; i < 8; ++i) if (hdr[i] != uint8_t(sig[i])) return false;
    if (!d->read(le64(hdr + 72), 1, ent)) return false;
    return le64(ent + 32) == kBootStart && le64(ent + 40) == kBootStart + kBootSectors - 1;
}

// Стадія 1 у MBR, стадія 2 — у проміжку перед розділом 1 (як "limine bios-install").
bool write_bootloader(ahci::Disk* d) {
    const uint8_t* img = binary_limine_hdd_bin_data;
    const uint64_t img_size = sizeof(binary_limine_hdd_bin_data);
    const uint64_t stage2_size = img_size - 512;
    const uint64_t sects = (stage2_size + 511) / 512;
    const uint16_t size_a = uint16_t((sects / 2) * 512 + (sects % 2 ? 512 : 0));
    const uint16_t size_b = uint16_t((sects / 2) * 512);
    const uint64_t loc_a = kStage2Lba * 512, loc_b = loc_a + size_a;
    if (kStage2Lba + sects >= kBootStart) return false;

    uint8_t* stage2 = new uint8_t[sects * 512]();
    copy(stage2, img + 512, stage2_size);
    bool ok = d->write(kStage2Lba, uint32_t(sects), stage2);
    delete[] stage2;
    if (!ok) return false;

    uint8_t old[512], mbr[512];
    if (!d->read(0, 1, old)) return false;
    copy(mbr, img, 512);
    copy(mbr + 218, old + 218, 6);       // "часова мітка" диска
    copy(mbr + 440, old + 440, 70);      // підпис диска і захисний запис GPT
    put16(mbr + 0x1a4, size_a);
    put16(mbr + 0x1a6, size_b);
    put64(mbr + 0x1a8, loc_a);
    put64(mbr + 0x1b0, loc_b);
    mbr[446] = 0x80;                     // "активний": деякі BIOS Lenovo без цього не стартують з GPT
    mbr[510] = 0x55; mbr[511] = 0xAA;
    return d->write(0, 1, mbr);
}

} // namespace

void set_boot_files(const void* kernel, uint64_t kernel_size,
                    const void* initrd, uint64_t initrd_size, const char* cmdline) {
    g_kernel = static_cast<const uint8_t*>(kernel); g_kernel_size = kernel_size;
    g_initrd = static_cast<const uint8_t*>(initrd); g_initrd_size = initrd_size;
    uint64_t i = 0;
    if (cmdline) for (; cmdline[i] && i + 1 < sizeof(g_cmdline); ++i) g_cmdline[i] = cmdline[i];
    g_cmdline[i] = 0;
}

bool update_requested() {
    const char* w = "update";
    for (const char* s = g_cmdline; *s; ++s) {
        uint64_t k = 0;
        while (w[k] && s[k] == w[k]) ++k;
        if (!w[k] && (s == g_cmdline || s[-1] == ' ') && (s[k] == 0 || s[k] == ' ')) return true;
    }
    return false;
}

namespace {

// Записати розділ завантаження: ядро + initrd (поточні), за бажання — попередня версія, конфіг меню.
bool write_boot(ahci::Disk* d, int index, const uint8_t* kern, uint64_t kern_size, const uint8_t* ird, uint64_t ird_size,
                const uint8_t* old_k, uint64_t old_k_size, const uint8_t* old_i, uint64_t old_i_size,
                bool hidden, void (*log)(const char*)) {
    uint64_t sys_size = 0;
    uint8_t* sys = read_whole("/initrd/boot/limine-bios.sys", sys_size);
    if (!sys) { log("limine-bios.sys is missing in /initrd/boot.\n"); return false; }
    const bool have_old = old_k && old_i;
    char kpath[32] = "/hd0p1/boot/kernel", ipath[32] = "/hd0p1/boot/initrd.tar";
    kpath[3] = ipath[3] = char('0' + index);

    vfs::unmount_prefix("home");
    vfs::unmount_prefix("hd");
    Partition part(d, kBootStart, kBootSectors);
    char* conf = new char[2048];
    const uint64_t conf_size = make_config(conf, have_old, hidden);

    log("Writing FAT32 boot partition...\n");
    bool ok;
    {
        Fat32Builder fat(&part);
        auto* boot = fat.mkdir(fat.root(), "boot", "BOOT       ");
        auto* lim = boot ? fat.mkdir(boot, "limine", "LIMINE     ") : nullptr;
        ok = boot && lim
          && fat.add_file(fat.root(), "limine.conf", "LIMINE~1CON", conf, conf_size)
          && fat.add_file(boot, "kernel", "KERNEL     ", kern, kern_size)
          && fat.add_file(boot, "initrd.tar", "INITRD  TAR", ird, ird_size)
          && fat.add_file(lim, "limine-bios.sys", "LIMINE~1SYS", sys, sys_size);
        if (ok && have_old)
            ok = fat.add_file(boot, "kernel.old", "KERNEL  OLD", old_k, old_k_size)
              && fat.add_file(boot, "initrd.old", "INITRD  OLD", old_i, old_i_size);
        ok = ok && fat.finish(rtc::unix_time());
    }
    delete[] conf;
    delete[] sys;

    if (ok) { log("Writing Limine boot code (MBR + stage 2)...\n"); ok = write_bootloader(d); }
    ok = ok && d->flush();
    storage::rescan();
    if (ok) {                                         // перечитати з диска й звірити з тим, що мали записати
        log("Checking what was written...\n");
        uint64_t ks = 0, is = 0;
        uint8_t* k = read_whole(kpath, ks);
        uint8_t* i = k ? read_whole(ipath, is) : nullptr;
        bool same = k && i && ks == kern_size && is == ird_size;
        for (uint64_t n = 0; same && n < ks; ++n) if (k[n] != kern[n]) same = false;
        for (uint64_t n = 0; same && n < is; ++n) if (i[n] != ird[n]) same = false;
        delete[] k; delete[] i;
        if (!same) log("The files on the disk do not match!\n");
        ok = same;
    }
    return ok;
}

} // namespace

bool install(int index, void (*log)(const char*)) {
    ahci::Disk* d = ahci::disk(index);
    if (!d) { log("No such disk.\n"); return false; }
    if (!g_kernel || !g_initrd) { log("Boot files are not in memory.\n"); return false; }
    if (!check_layout(d)) { log("Disk layout is not Zoria's (run 'format' first).\n"); return false; }

    // Попередню версію зберігаємо як резервну (якщо вона там є).
    char kpath[32] = "/hd0p1/boot/kernel", ipath[32] = "/hd0p1/boot/initrd.tar";
    kpath[3] = ipath[3] = char('0' + index);
    uint64_t old_k_size = 0, old_i_size = 0;
    uint8_t* old_k = read_whole(kpath, old_k_size);
    uint8_t* old_i = old_k ? read_whole(ipath, old_i_size) : nullptr;
    log(old_k && old_i ? "Keeping the installed version as 'previous'.\n" : "No previous version on disk.\n");
    const bool hidden = conf_hidden(index);
    const bool ok = write_boot(d, index, g_kernel, g_kernel_size, g_initrd, g_initrd_size,
                               old_k, old_k_size, old_i, old_i_size, hidden, log);
    delete[] old_k;
    delete[] old_i;
    log(ok ? "Install complete.\n" : "Install FAILED.\n");
    return ok;
}

bool boot_menu_hidden(int index) { return conf_hidden(index); }

bool set_boot_menu(int index, bool hidden, void (*log)(const char*)) {
    ahci::Disk* d = ahci::disk(index);
    if (!d || !check_layout(d)) { log("Zoria is not installed on this disk.\n"); return false; }
    char k[32] = "/hd0p1/boot/kernel", r[32] = "/hd0p1/boot/initrd.tar", ko[32] = "/hd0p1/boot/kernel.old", ro[32] = "/hd0p1/boot/initrd.old";
    k[3] = r[3] = ko[3] = ro[3] = char('0' + index);
    uint64_t ks = 0, rs = 0, kos = 0, ros = 0;
    uint8_t* kb = read_whole(k, ks);
    uint8_t* rb = kb ? read_whole(r, rs) : nullptr;
    uint8_t* kob = read_whole(ko, kos);
    uint8_t* rob = kob ? read_whole(ro, ros) : nullptr;
    bool ok = false;
    if (kb && rb) ok = write_boot(d, index, kb, ks, rb, rs, kob, kos, rob, ros, hidden, log);
    else log("Cannot read the installed files.\n");
    delete[] kb; delete[] rb; delete[] kob; delete[] rob;
    return ok;
}

} // namespace installer
