#include "fatfs.hpp"

extern "C" void* memcpy(void*, const void*, size_t);

namespace {

uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

// Ім'я 8.3 з запису теки: "README  TXT" -> "readme.txt".
void short_name(const uint8_t* e, char* out) {
    auto lower = [](uint8_t c) { return char((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c); };
    int n = 0;
    for (int i = 0; i < 8 && e[i] != ' '; ++i) out[n++] = lower(e[i]);
    if (e[8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; ++i) out[n++] = lower(e[i]);
    }
    out[n] = '\0';
}

} // namespace

FatFs* FatFs::try_mount(BlockDevice* dev) {
    uint8_t bs[512];
    if (!dev->read(0, 1, bs) || bs[510] != 0x55 || bs[511] != 0xAA) return nullptr;
    const uint16_t bytes_per_sector = le16(bs + 11);
    const uint8_t spc = bs[13];
    const uint16_t reserved = le16(bs + 14);
    const uint8_t fats = bs[16];
    const uint16_t root_entries = le16(bs + 17);
    const uint32_t total = le16(bs + 19) ? le16(bs + 19) : le32(bs + 32);
    const uint32_t fat_size = le16(bs + 22) ? le16(bs + 22) : le32(bs + 36);
    if (bytes_per_sector != 512 || !spc || (spc & (spc - 1)) || !fats || !fat_size || !reserved) return nullptr;

    const uint32_t root_sectors = (root_entries * 32 + 511) / 512;
    const uint64_t data_start = reserved + uint64_t(fats) * fat_size + root_sectors;
    if (total <= data_start) return nullptr;
    const uint32_t clusters = uint32_t((total - data_start) / spc);
    if (clusters < 4085) return nullptr;              // FAT12 не підтримуємо

    auto* fs = new FatFs(dev);
    fs->fat32_ = clusters >= 65525;                   // так тип FAT визначає специфікація Microsoft
    fs->sectors_per_cluster_ = spc;
    fs->fat_lba_ = reserved;
    fs->root_lba_ = reserved + uint64_t(fats) * fat_size;
    fs->root_entries_ = root_entries;
    fs->data_lba_ = data_start;
    fs->root_cluster_ = fs->fat32_ ? le32(bs + 44) : 0;
    fs->cluster_count_ = clusters;
    fs->cluster_buf_ = new uint8_t[spc * 512];
    return fs;
}

uint32_t FatFs::next_cluster(uint32_t cluster) {
    const uint64_t offset = fat32_ ? uint64_t(cluster) * 4 : uint64_t(cluster) * 2;
    const uint64_t sector = fat_lba_ + offset / 512;
    if (sector != fat_cached_) {
        if (!dev_->read(sector, 1, fat_sector_)) return 0x0FFFFFFF;
        fat_cached_ = sector;
    }
    const uint8_t* p = fat_sector_ + offset % 512;
    if (fat32_) return le32(p) & 0x0FFFFFFF;
    const uint16_t v = le16(p);
    return v >= 0xFFF8 ? 0x0FFFFFFF : v;
}

template <typename Fn>
bool FatFs::for_each_entry(const Node& dir, Fn fn) {
    char lfn[vfs::kMaxName] = {};
    bool have_lfn = false;

    auto handle = [&](const uint8_t* e) -> int { // 1 — далі, 0 — кінець теки, -1 — зупинили
        if (e[0] == 0x00) return 0;
        if (e[0] == 0xE5) { have_lfn = false; return 1; }   // видалений запис
        if (e[11] == 0x0F) {                                 // частина довгого імені
            const int order = (e[0] & 0x1F) - 1;
            static constexpr int kPos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            if (e[0] & 0x40) { for (auto& c : lfn) c = 0; have_lfn = true; }
            for (int i = 0; i < 13; ++i) {
                const int idx = order * 13 + i;
                const uint16_t ch = le16(e + kPos[i]);
                if (idx >= vfs::kMaxName - 1 || ch == 0 || ch == 0xFFFF) continue;
                lfn[idx] = ch < 128 ? char(ch) : '?';        // поки лише ASCII
            }
            return 1;
        }
        if (e[11] & 0x08) { have_lfn = false; return 1; }    // мітка тому
        Node n{};
        n.cluster = (uint32_t(le16(e + 20)) << 16) | le16(e + 26);
        n.size = le32(e + 28);
        n.is_dir = e[11] & 0x10;
        n.btime = vfs::dos_time(le16(e + 16), le16(e + 14));
        n.mtime = vfs::dos_time(le16(e + 24), le16(e + 22));
        if (have_lfn && lfn[0]) { for (int i = 0; i < vfs::kMaxName; ++i) n.name[i] = lfn[i]; }
        else short_name(e, n.name);
        have_lfn = false;
        if (n.name[0] == '.' && (n.name[1] == 0 || (n.name[1] == '.' && n.name[2] == 0))) return 1;
        return fn(n) ? 1 : -1;
    };

    if (dir.cluster == 0) {                                  // корінь FAT16 — фіксована область
        uint8_t sector[512];
        for (uint32_t s = 0; s < (root_entries_ * 32 + 511) / 512; ++s) {
            if (!dev_->read(root_lba_ + s, 1, sector)) return false;
            for (int i = 0; i < 16; ++i) {
                const int r = handle(sector + i * 32);
                if (r <= 0) return true;
            }
        }
        return true;
    }
    const uint32_t bytes = sectors_per_cluster_ * 512;
    for (uint32_t c = dir.cluster, guard = 0; c >= 2 && c < 0x0FFFFFF8 && guard < cluster_count_; c = next_cluster(c), ++guard) {
        if (!dev_->read(cluster_lba(c), sectors_per_cluster_, cluster_buf_)) return false;
        for (uint32_t off = 0; off < bytes; off += 32) {
            const int r = handle(cluster_buf_ + off);
            if (r <= 0) return true;
        }
    }
    return true;
}

bool FatFs::lookup(const char* path, Node& out) {
    Node cur{};
    cur.cluster = fat32_ ? root_cluster_ : 0;
    cur.is_dir = true;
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
        if (cur.is_dir && cur.cluster == 0 && fat32_) cur.cluster = root_cluster_; // ".." на корінь
    }
    out = cur;
    return true;
}

bool FatFs::stat(const char* path, vfs::Entry& out) {
    Node n;
    if (!lookup(path, n)) return false;
    out = {};
    for (int i = 0; i < vfs::kMaxName; ++i) out.name[i] = n.name[i];
    out.is_dir = n.is_dir;
    out.size = n.size;
    out.mtime = n.mtime;
    out.btime = n.btime;
    return true;
}

bool FatFs::list(const char* path, vfs::ListFn fn, void* ctx) {
    Node dir;
    if (!lookup(path, dir) || !dir.is_dir) return false;
    return for_each_entry(dir, [&](const Node& n) {
        vfs::Entry e{};
        for (int i = 0; i < vfs::kMaxName; ++i) e.name[i] = n.name[i];
        e.is_dir = n.is_dir;
        e.size = n.size;
        e.mtime = n.mtime;
        e.btime = n.btime;
        fn(e, ctx);
        return true;
    });
}

int64_t FatFs::read(const char* path, uint64_t offset, void* buf, uint64_t len) {
    Node f;
    if (!lookup(path, f) || f.is_dir) return -1;
    if (offset >= f.size) return 0;
    if (len > f.size - offset) len = f.size - offset;

    const uint32_t cluster_bytes = sectors_per_cluster_ * 512;
    uint32_t c = f.cluster;
    for (uint64_t skip = offset / cluster_bytes; skip && c >= 2 && c < 0x0FFFFFF8; --skip) c = next_cluster(c);

    auto* out = static_cast<uint8_t*>(buf);
    uint64_t done = 0, in_cluster = offset % cluster_bytes;
    while (done < len && c >= 2 && c < 0x0FFFFFF8) {
        if (!dev_->read(cluster_lba(c), sectors_per_cluster_, cluster_buf_)) return -1;
        uint64_t n = cluster_bytes - in_cluster;
        if (n > len - done) n = len - done;
        memcpy(out + done, cluster_buf_ + in_cluster, n);
        done += n;
        in_cluster = 0;
        c = next_cluster(c);
    }
    return int64_t(done);
}
