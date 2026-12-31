// exFAT, лише читання. Як влаштовано (специфікація Microsoft, розділи 3, 4, 6, 7):
//  сектор 0 — завантажувальний запис: де таблиця FAT, де "купа кластерів", кластер кореневої теки;
//  тека — послідовність 32-байтових записів; файл — набір записів: 0x85 (файл, атрибути),
//  0xC0 (потік: перший кластер, розмір, прапорець "кластери підряд"), 0xC1 (по 15 літер імені в UTF-16).
#include "exfat.hpp"
#include "keyboard.hpp"   // utf8_encode

namespace {

uint16_t get16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint64_t get64(const uint8_t* p) { return get32(p) | uint64_t(get32(p + 4)) << 32; }

constexpr uint64_t kBounce = 64 * 1024;

} // namespace

ExFatFs* ExFatFs::try_mount(BlockDevice* dev) {
    uint8_t b[512];
    if (!dev->read(0, 1, b)) return nullptr;
    const char sig[] = "EXFAT   ";
    for (int i = 0; i < 8; ++i) if (b[3 + i] != uint8_t(sig[i])) return nullptr;
    if (b[510] != 0x55 || b[511] != 0xAA) return nullptr;
    const unsigned bps_shift = b[108], spc_shift = b[109];
    if (bps_shift < 9 || bps_shift > 12 || bps_shift + spc_shift > 25) return nullptr;   // сектор 512..4096, кластер до 32 МБ
    auto* fs = new ExFatFs(dev);
    const unsigned to512 = bps_shift - 9;                      // сектор exFAT -> сектори по 512
    fs->fat_lba_ = uint64_t(get32(b + 80)) << to512;
    fs->heap_lba_ = uint64_t(get32(b + 88)) << to512;
    fs->cluster_count_ = get32(b + 92);
    fs->root_cluster_ = get32(b + 96);
    fs->cluster_shift_ = spc_shift + to512;
    fs->cluster_bytes_ = 512ull << fs->cluster_shift_;
    if (fs->root_cluster_ < 2 || fs->root_cluster_ >= fs->cluster_count_ + 2) { delete fs; return nullptr; }
    fs->bounce_ = new uint8_t[kBounce];
    return fs;
}

uint32_t ExFatFs::next_cluster(uint32_t cluster) {
    const uint64_t byte = uint64_t(cluster) * 4;
    const uint64_t lba = fat_lba_ + byte / 512;
    if (lba != fat_cached_) {
        if (!dev_->read(lba, 1, fat_sector_)) return 0xFFFFFFFF;
        fat_cached_ = lba;
    }
    return get32(fat_sector_ + byte % 512);
}

uint32_t ExFatFs::cluster_at(const Node& n, uint64_t offset) {
    const uint64_t index = offset / cluster_bytes_;
    if (n.contiguous) return n.cluster + uint32_t(index);
    uint32_t c = n.cluster;
    uint64_t i = 0;
    if (pos_first_ == n.cluster && pos_index_ <= index) { c = pos_cluster_; i = pos_index_; }   // продовжити звідти
    while (i < index) {
        c = next_cluster(c);
        if (c < 2 || c >= cluster_count_ + 2) return 0;          // ланцюжок обірвався
        ++i;
    }
    pos_first_ = n.cluster; pos_cluster_ = c; pos_index_ = index;
    return c;
}

// Обійти файли теки. fn(const Node&) повертає false, щоб зупинитись.
template <typename Fn> bool ExFatFs::for_each_entry(const Node& dir, Fn fn) {
    Node cur{};
    int secondary_left = 0, name_len = 0, name_pos = 0, name_bytes = 0;
    bool in_set = false;
    uint8_t sec[512];
    uint32_t cluster = dir.cluster;
    uint64_t dir_bytes = dir.contiguous ? dir.size : ~0ull, done = 0;
    while (cluster >= 2 && cluster < cluster_count_ + 2 && done < dir_bytes) {
        for (uint64_t s = 0; s < (1ull << cluster_shift_) && done < dir_bytes; ++s, done += 512) {
            if (!dev_->read(cluster_lba(cluster) + s, 1, sec)) return false;
            for (int off = 0; off < 512; off += 32) {
                const uint8_t* e = sec + off;
                const uint8_t type = e[0];
                if (type == 0x00) return true;                    // кінець теки
                if (!(type & 0x80)) { in_set = false; continue; } // видалений запис
                if (type == 0x85) {                               // початок набору "файл"
                    cur = Node{};
                    cur.is_dir = get16(e + 4) & 0x10;
                    cur.btime = vfs::dos_time(get16(e + 10), get16(e + 8));
                    cur.mtime = vfs::dos_time(get16(e + 14), get16(e + 12));
                    secondary_left = e[1];
                    in_set = secondary_left >= 2;
                    name_len = name_pos = name_bytes = 0;
                    continue;
                }
                if (!in_set) continue;
                if (type == 0xC0) {                               // потік: де дані і скільки
                    cur.contiguous = e[1] & 0x02;
                    name_len = e[3];
                    cur.valid = get64(e + 8);
                    cur.cluster = get32(e + 20);
                    cur.size = get64(e + 24);
                } else if (type == 0xC1) {                        // 15 літер імені
                    for (int k = 0; k < 15 && name_pos < name_len; ++k, ++name_pos) {
                        const int cp = get16(e + 2 + k * 2);
                        char u[4];
                        const int nb = keyboard::utf8_encode(cp, u);
                        if (name_bytes + nb >= vfs::kMaxName) { name_pos = name_len; break; }   // довге ім'я — обрізаємо
                        for (int q = 0; q < nb; ++q) cur.name[name_bytes++] = u[q];
                    }
                    cur.name[name_bytes] = 0;
                }
                if (--secondary_left == 0) {                      // набір зібрано
                    in_set = false;
                    if (name_bytes && !fn(cur)) return true;
                }
            }
        }
        if (done >= dir_bytes) break;
        cluster = dir.contiguous ? cluster + 1 : next_cluster(cluster);
    }
    return true;
}

bool ExFatFs::lookup(const char* path, Node& out) {
    Node cur{};
    cur.cluster = root_cluster_;
    cur.is_dir = true;
    cur.contiguous = false;                          // корінь — завжди через FAT
    while (*path == '/') ++path;
    while (*path) {
        char part[vfs::kMaxName];
        int n = 0;
        while (*path && *path != '/' && n < vfs::kMaxName - 1) part[n++] = *path++;
        part[n] = '\0';
        while (*path == '/') ++path;
        if (!cur.is_dir) return false;
        bool found = false;
        for_each_entry(cur, [&](const Node& e) {
            if (vfs::equals_nocase(e.name, part)) { cur = e; found = true; return false; }
            return true;
        });
        if (!found) return false;
    }
    out = cur;
    return true;
}

bool ExFatFs::stat(const char* path, vfs::Entry& out) {
    MutexGuard g(lock_);
    Node n;
    if (!lookup(path, n)) return false;
    out = {};
    for (int i = 0; i < vfs::kMaxName; ++i) out.name[i] = n.name[i];
    out.is_dir = n.is_dir;
    out.size = n.is_dir ? 0 : n.size;
    out.mtime = n.mtime;
    out.btime = n.btime;
    return true;
}

bool ExFatFs::list(const char* path, vfs::ListFn fn, void* ctx) {
    MutexGuard g(lock_);
    Node dir;
    if (!lookup(path, dir) || !dir.is_dir) return false;
    return for_each_entry(dir, [&](const Node& e) {
        vfs::Entry v{};
        for (int i = 0; i < vfs::kMaxName; ++i) v.name[i] = e.name[i];
        v.is_dir = e.is_dir;
        v.size = e.is_dir ? 0 : e.size;
        v.mtime = e.mtime;
        v.btime = e.btime;
        fn(v, ctx);
        return true;
    });
}

int64_t ExFatFs::read(const char* path, uint64_t offset, void* buf, uint64_t len) {
    MutexGuard g(lock_);
    Node f;
    if (!lookup(path, f) || f.is_dir) return -1;
    if (offset >= f.size) return 0;
    if (len > f.size - offset) len = f.size - offset;
    auto* out = static_cast<uint8_t*>(buf);
    uint64_t done = 0;
    while (done < len) {
        const uint64_t pos = offset + done;
        uint64_t chunk = len - done;
        if (pos >= f.valid) {                                     // за межею записаних даних — нулі
            for (uint64_t i = 0; i < chunk; ++i) out[done + i] = 0;
            done += chunk;
            break;
        }
        if (chunk > f.valid - pos) chunk = f.valid - pos;
        const uint32_t c = cluster_at(f, pos);
        if (!c) return done ? int64_t(done) : -1;
        const uint64_t in_cluster = pos % cluster_bytes_;
        if (chunk > cluster_bytes_ - in_cluster) chunk = cluster_bytes_ - in_cluster;
        // Читаємо цілими секторами у проміжний буфер (до 64 КБ за раз).
        const uint64_t first_sec = in_cluster / 512, skip = in_cluster % 512;
        if (chunk > kBounce - skip) chunk = kBounce - skip;
        const uint32_t nsec = uint32_t((skip + chunk + 511) / 512);
        if (!dev_->read(cluster_lba(c) + first_sec, nsec, bounce_)) return done ? int64_t(done) : -1;
        for (uint64_t i = 0; i < chunk; ++i) out[done + i] = bounce_[skip + i];
        done += chunk;
    }
    return int64_t(done);
}
