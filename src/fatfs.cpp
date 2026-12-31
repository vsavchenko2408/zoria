#include "fatfs.hpp"
#include "rtc.hpp"

extern "C" void* memcpy(void*, const void*, size_t);
extern "C" void* memset(void*, int, size_t);

namespace {

uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
void put16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void put32(uint8_t* p, uint32_t v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }

// Ім'я 8.3 з запису теки: "README  TXT" -> "readme.txt".
void short_name(const uint8_t* e, char* out) {
    auto lower = [](uint8_t c) { return char((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c); };
    int n = 0;
    for (int i = 0; i < 8 && e[i] != ' '; ++i) out[n++] = lower(i == 0 && e[i] == 0x05 ? 0xE5 : e[i]);
    if (e[8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; ++i) out[n++] = lower(e[i]);
    }
    out[n] = '\0';
}

// UTF-8 <-> UCS-2 (довгі імена FAT — UCS-2).
int utf8_next(const char*& s) {
    const uint8_t c = uint8_t(*s++);
    if (c < 0x80) return c;
    if ((c & 0xE0) == 0xC0 && (*s & 0xC0) == 0x80) return ((c & 0x1F) << 6) | (uint8_t(*s++) & 0x3F);
    if ((c & 0xF0) == 0xE0 && (s[0] & 0xC0) == 0x80 && (s[1] & 0xC0) == 0x80) {
        const int v = ((c & 0x0F) << 12) | ((uint8_t(s[0]) & 0x3F) << 6) | (uint8_t(s[1]) & 0x3F);
        s += 2;
        return v;
    }
    while ((*s & 0xC0) == 0x80) ++s;
    return '_';
}
int utf8_put(char* out, int cp) {
    if (cp < 0x80) { out[0] = char(cp); return 1; }
    if (cp < 0x800) { out[0] = char(0xC0 | (cp >> 6)); out[1] = char(0x80 | (cp & 0x3F)); return 2; }
    out[0] = char(0xE0 | (cp >> 12)); out[1] = char(0x80 | ((cp >> 6) & 0x3F)); out[2] = char(0x80 | (cp & 0x3F));
    return 3;
}

uint8_t lfn_checksum(const uint8_t* sfn) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; ++i) sum = uint8_t(((sum & 1) << 7) + (sum >> 1) + sfn[i]);
    return sum;
}

void dos_now(uint16_t& date, uint16_t& time) {
    const rtc::DateTime t = rtc::local_now();
    const unsigned y = t.year >= 1980 ? t.year - 1980u : 0u;
    date = uint16_t((y << 9) | (t.month << 5) | t.day);
    time = uint16_t((t.hour << 11) | (t.minute << 5) | (t.second / 2));
}

constexpr int kLfnPos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
constexpr int kMaxLfn = 20;   // 20 x 13 = 260 >= 255 літер — найдовше ім'я FAT

} // namespace

FatFs* FatFs::try_mount(BlockDevice* dev, bool allow_write) {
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
    fs->fats_ = fats;
    fs->fat_size_ = fat_size;
    fs->fat_lba_ = reserved;
    fs->root_lba_ = reserved + uint64_t(fats) * fat_size;
    fs->root_entries_ = root_entries;
    fs->data_lba_ = data_start;
    fs->root_cluster_ = fs->fat32_ ? le32(bs + 44) : 0;
    fs->fsinfo_sector_ = fs->fat32_ ? le16(bs + 48) : 0;
    fs->cluster_count_ = clusters;
    // Таблиця FAT має вміщати всі кластери, інакше запис небезпечний.
    const uint64_t need = fs->fat32_ ? (uint64_t(clusters) + 2) * 4 : (uint64_t(clusters) + 2) * 2;
    fs->writable_ = allow_write && need <= uint64_t(fat_size) * 512;
    fs->cluster_buf_ = new uint8_t[spc * 512];
    return fs;
}

FatFs::Node FatFs::root() const {
    Node r{};
    r.cluster = fat32_ ? root_cluster_ : 0;
    r.is_dir = true;
    r.attr = 0x10;
    return r;
}

// ---- Таблиця FAT (кеш одного сектора, запис — у всі копії) ---------------------------------
bool FatFs::fat_load(uint64_t sector) {
    if (sector == fat_cached_) return true;
    if (!fat_flush()) return false;
    if (!dev_->read(sector, 1, fat_sector_)) { fat_cached_ = ~0ull; return false; }
    fat_cached_ = sector;
    return true;
}

bool FatFs::fat_flush() {
    if (!fat_dirty_ || fat_cached_ == ~0ull) return true;
    bool ok = true;
    const uint64_t rel = fat_cached_ - fat_lba_;
    for (uint8_t i = 0; i < fats_; ++i)
        ok = dev_->write(fat_lba_ + uint64_t(i) * fat_size_ + rel, 1, fat_sector_) && ok;
    fat_dirty_ = false;
    return ok;
}

uint32_t FatFs::next_cluster(uint32_t cluster) {
    const uint64_t offset = fat32_ ? uint64_t(cluster) * 4 : uint64_t(cluster) * 2;
    if (!fat_load(fat_lba_ + offset / 512)) return 0x0FFFFFFF;
    const uint8_t* p = fat_sector_ + offset % 512;
    if (fat32_) return le32(p) & 0x0FFFFFFF;
    const uint16_t v = le16(p);
    return v >= 0xFFF8 ? 0x0FFFFFFF : v;
}

bool FatFs::fat_set(uint32_t cluster, uint32_t value) {
    if (!valid_cluster(cluster)) return false;
    const uint64_t offset = fat32_ ? uint64_t(cluster) * 4 : uint64_t(cluster) * 2;
    if (!fat_load(fat_lba_ + offset / 512)) return false;
    uint8_t* p = fat_sector_ + offset % 512;
    if (fat32_) put32(p, (le32(p) & 0xF0000000u) | (value & 0x0FFFFFFF));   // верхні 4 біти — не наші
    else put16(p, value >= 0x0FFFFFF8 ? 0xFFFF : value);
    fat_dirty_ = true;
    return true;
}

void FatFs::invalidate_fsinfo() {
    if (fsinfo_done_ || !fat32_ || !fsinfo_sector_) { fsinfo_done_ = true; return; }
    fsinfo_done_ = true;
    uint8_t s[512];
    if (!dev_->read(fsinfo_sector_, 1, s) || le32(s) != 0x41615252 || le32(s + 484) != 0x61417272) return;
    put32(s + 488, 0xFFFFFFFF);                      // "вільних кластерів — невідомо": система перерахує
    put32(s + 492, 0xFFFFFFFF);
    dev_->write(fsinfo_sector_, 1, s);
}

bool FatFs::zero_cluster(uint32_t c) {
    memset(cluster_buf_, 0, sectors_per_cluster_ * 512);
    return dev_->write(cluster_lba(c), sectors_per_cluster_, cluster_buf_);
}

uint32_t FatFs::alloc_cluster(uint32_t prev, bool zero) {
    invalidate_fsinfo();
    for (uint32_t n = 0; n < cluster_count_; ++n) {
        uint32_t c = next_free_ + n;
        if (c >= cluster_count_ + 2) c -= cluster_count_;
        if (next_cluster(c) != 0) continue;
        if (!fat_set(c, 0x0FFFFFFF)) return 0;
        if (prev && !fat_set(prev, c)) return 0;
        if (zero && !zero_cluster(c)) return 0;
        next_free_ = c + 1 < cluster_count_ + 2 ? c + 1 : 2;
        if (free_count_ > 0) --free_count_;
        return c;
    }
    return 0;                                         // носій заповнений
}

void FatFs::free_chain(uint32_t c) {
    invalidate_fsinfo();
    for (uint32_t guard = 0; valid_cluster(c) && guard < cluster_count_; ++guard) {
        const uint32_t next = next_cluster(c);
        fat_set(c, 0);
        if (free_count_ >= 0) ++free_count_;
        if (c < next_free_) next_free_ = c;
        c = next;
    }
    wc_first_ = 0;
}

// ---- Записи тек ----------------------------------------------------------------------------
// Усі 32-байтні записи теки по черзі з їхнім місцем на диску. fn(e, loc) -> false — стоп.
template <typename Fn>
bool FatFs::for_each_raw(const Node& dir, Fn fn) {
    uint8_t sector[512];
    if (dir.cluster == 0) {                                  // корінь FAT16 — фіксована область
        for (uint32_t s = 0; s < (root_entries_ * 32 + 511) / 512; ++s) {
            if (!dev_->read(root_lba_ + s, 1, sector)) return false;
            for (int i = 0; i < 16; ++i) if (!fn(sector + i * 32, Loc{root_lba_ + s, uint16_t(i * 32)})) return true;
        }
        return true;
    }
    for (uint32_t c = dir.cluster, guard = 0; valid_cluster(c) && guard < cluster_count_; c = next_cluster(c), ++guard) {
        for (uint32_t s = 0; s < sectors_per_cluster_; ++s) {
            const uint64_t lba = cluster_lba(c) + s;
            if (!dev_->read(lba, 1, sector)) return false;
            for (int i = 0; i < 16; ++i) if (!fn(sector + i * 32, Loc{lba, uint16_t(i * 32)})) return true;
        }
    }
    return true;
}

template <typename Fn>
bool FatFs::for_each_entry(const Node& dir, Fn fn) {
    uint16_t lfn[kMaxLfn * 13 + 1];
    int lfn_parts = 0;
    bool have_lfn = false;
    Loc lfn_locs[kMaxLfn];
    int nloc = 0;
    return for_each_raw(dir, [&](const uint8_t* e, const Loc& loc) {
        if (e[0] == 0x00) return false;                      // кінець теки
        if (e[0] == 0xE5) { have_lfn = false; nloc = 0; return true; }
        if (e[11] == 0x0F) {                                 // частина довгого імені
            const int order = (e[0] & 0x1F) - 1;
            if (e[0] & 0x40) {
                for (auto& c : lfn) c = 0;
                have_lfn = true;
                lfn_parts = order + 1;
                nloc = 0;
            }
            if (order >= 0 && order < kMaxLfn) {
                for (int i = 0; i < 13; ++i) lfn[order * 13 + i] = le16(e + kLfnPos[i]);
                if (nloc < kMaxLfn) lfn_locs[nloc++] = loc;
            }
            return true;
        }
        if (e[11] & 0x08) { have_lfn = false; nloc = 0; return true; }   // мітка тому
        Node n{};
        n.cluster = (uint32_t(le16(e + 20)) << 16) | le16(e + 26);
        if (!fat32_) n.cluster &= 0xFFFF;
        n.size = le32(e + 28);
        n.attr = e[11];
        n.is_dir = e[11] & 0x10;
        n.btime = vfs::dos_time(le16(e + 16), le16(e + 14));
        n.mtime = vfs::dos_time(le16(e + 24), le16(e + 22));
        memcpy(n.raw, e, 32);
        n.loc = loc;
        if (have_lfn && lfn[0] && lfn_parts <= kMaxLfn) {
            int o = 0;
            for (int i = 0; i < lfn_parts * 13 && lfn[i] && lfn[i] != 0xFFFF; ++i) {
                char tmp[4];
                const int k = utf8_put(tmp, lfn[i]);
                if (o + k >= vfs::kMaxName) break;
                for (int j = 0; j < k; ++j) n.name[o++] = tmp[j];
            }
            n.name[o] = 0;
            n.nlfn = uint8_t(nloc);
            for (int i = 0; i < nloc; ++i) n.lfn[i] = lfn_locs[i];
        } else short_name(e, n.name);
        have_lfn = false;
        nloc = 0;
        if (n.name[0] == '.' && (n.name[1] == 0 || (n.name[1] == '.' && n.name[2] == 0))) return true;
        return fn(n);
    });
}

bool FatFs::lookup(const char* path, Node& out) {
    Node cur = root();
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

bool FatFs::lookup_parent(const char* path, Node& parent, const char*& leaf) {
    char dir[vfs::kMaxPath];
    int last = -1, n = 0;
    for (; path[n] && n < vfs::kMaxPath - 1; ++n) { dir[n] = path[n]; if (path[n] == '/') last = n; }
    dir[n] = 0;
    leaf = last >= 0 ? path + last + 1 : path;
    if (!*leaf) return false;
    if (last < 0) { parent = root(); return true; }
    dir[last] = 0;
    return lookup(dir, parent) && parent.is_dir;
}

bool FatFs::stat(const char* path, vfs::Entry& out) {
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

bool FatFs::list(const char* path, vfs::ListFn fn, void* ctx) {
    Node dir;
    if (!lookup(path, dir) || !dir.is_dir) return false;
    return for_each_entry(dir, [&](const Node& n) {
        vfs::Entry e{};
        for (int i = 0; i < vfs::kMaxName; ++i) e.name[i] = n.name[i];
        e.is_dir = n.is_dir;
        e.size = n.is_dir ? 0 : n.size;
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
    for (uint64_t skip = offset / cluster_bytes; skip && valid_cluster(c); --skip) c = next_cluster(c);

    auto* out = static_cast<uint8_t*>(buf);
    uint64_t done = 0, in_cluster = offset % cluster_bytes;
    while (done < len && valid_cluster(c)) {
        uint64_t n = cluster_bytes - in_cluster;
        if (n > len - done) n = len - done;
        // Через власний буфер: buf може бути пам'яттю програми, а контролер працює з пам'яттю ядра.
        if (!dev_->read(cluster_lba(c), sectors_per_cluster_, cluster_buf_)) return -1;
        memcpy(out + done, cluster_buf_ + in_cluster, n);
        done += n;
        in_cluster = 0;
        c = next_cluster(c);
    }
    return int64_t(done);
}

// ---- Запис ---------------------------------------------------------------------------------
bool FatFs::write_entry(const Loc& loc, const uint8_t* e) {
    uint8_t sector[512];
    if (!loc.lba || !dev_->read(loc.lba, 1, sector)) return false;
    memcpy(sector + loc.off, e, 32);
    return dev_->write(loc.lba, 1, sector);
}

bool FatFs::update_entry(const Node& n) {
    if (!n.loc.lba) return false;                            // корінь
    uint8_t e[32];
    memcpy(e, n.raw, 32);
    put16(e + 20, n.cluster >> 16);
    put16(e + 26, n.cluster & 0xFFFF);
    put32(e + 28, n.is_dir ? 0 : n.size);
    uint16_t d, t;
    dos_now(d, t);
    put16(e + 22, t); put16(e + 24, d); put16(e + 18, d);     // змінено, доступ
    return write_entry(n.loc, e);
}

bool FatFs::make_short_name(const Node& dir, const char* name, uint8_t out[11]) {
    // Основа з довгого імені: великі латинські літери й цифри, решта — '_' (або пропуск).
    const char* dot = nullptr;
    for (const char* p = name; *p; ++p) if (*p == '.') dot = p;
    if (dot == name) dot = nullptr;
    auto ok_char = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~' || c == '!' ||
               c == '#' || c == '$' || c == '%' || c == '&' || c == '(' || c == ')' || c == '@' || c == '^' || c == '{' || c == '}';
    };
    char base[9] = {}, ext[4] = {};
    int nb = 0, ne = 0;
    bool lossy = false;
    for (const char* p = name; *p && (!dot || p < dot); ++p) {
        char c = *p;
        if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (c == ' ' || c == '.') { lossy = true; continue; }
        if (uint8_t(c) >= 0x80 || !ok_char(c)) { c = '_'; lossy = true; while ((p[1] & 0xC0) == 0x80) ++p; }
        if (nb < 8) base[nb++] = c; else lossy = true;
    }
    if (dot)
        for (const char* p = dot + 1; *p; ++p) {
            char c = *p;
            if (c >= 'a' && c <= 'z') c = char(c - 32);
            if (c == ' ') continue;
            if (uint8_t(c) >= 0x80 || !ok_char(c)) { c = '_'; while ((p[1] & 0xC0) == 0x80) ++p; }
            if (ne < 3) ext[ne++] = c; else lossy = true;
        }
    if (!nb) { base[0] = '_'; nb = 1; lossy = true; }
    auto exists = [&](const uint8_t* sfn) {
        bool hit = false;
        for_each_raw(dir, [&](const uint8_t* e, const Loc&) {
            if (e[0] == 0) return false;
            if (e[0] != 0xE5 && e[11] != 0x0F) { bool same = true; for (int i = 0; i < 11; ++i) if (e[i] != sfn[i]) same = false; if (same) { hit = true; return false; } }
            return true;
        });
        return hit;
    };
    for (int i = 0; i < 11; ++i) out[i] = ' ';
    for (int i = 0; i < ne; ++i) out[8 + i] = uint8_t(ext[i]);
    if (!lossy) {
        for (int i = 0; i < nb; ++i) out[i] = uint8_t(base[i]);
        if (!exists(out)) return true;
    }
    for (int n = 1; n < 1000000; ++n) {                       // "RECORD~1"
        char tail[8]; int tl = 0;
        int v = n; char d[7]; int k = 0;
        do { d[k++] = char('0' + v % 10); v /= 10; } while (v);
        tail[tl++] = '~';
        while (k) tail[tl++] = d[--k];
        const int keep = nb < 8 - tl ? nb : 8 - tl;
        for (int i = 0; i < 8; ++i) out[i] = ' ';
        for (int i = 0; i < keep; ++i) out[i] = uint8_t(base[i]);
        for (int i = 0; i < tl; ++i) out[keep + i] = uint8_t(tail[i]);
        if (!exists(out)) return true;
    }
    return false;
}

bool FatFs::add_entry(const Node& dir, const char* name, uint8_t attr, uint32_t cluster, uint32_t size, Node* out,
                      const uint8_t* copy_times) {
    // Довге ім'я в UCS-2.
    uint16_t u[vfs::kMaxName + 1];
    int ul = 0;
    for (const char* s = name; *s && ul < 255;) u[ul++] = uint16_t(utf8_next(s));   // FAT: до 255 літер
    if (!ul) return false;
    uint8_t sfn[11];
    if (!make_short_name(dir, name, sfn)) return false;
    // Чи збігається довге ім'я з коротким (тоді LFN не треба)?
    char back[13];
    short_name(sfn, back);
    bool need_lfn = false;
    {
        int i = 0;
        for (; name[i] && back[i]; ++i) {
            char a = name[i], b = back[i];
            if (b >= 'a' && b <= 'z') b = char(b - 32);
            if (a != b) need_lfn = true;                       // інший регістр або символи
        }
        if (name[i] || back[i]) need_lfn = true;
    }
    const int nlfn = need_lfn ? (ul + 12) / 13 : 0;
    const int total = nlfn + 1;

    // Знайти total вільних записів поспіль (за потреби — подовжити теку новим кластером).
    Loc locs[64];
    int have = 0;                                             // скільки вільних поспіль зібрали
    bool done = false;
    uint32_t last_cluster = 0;
    for_each_raw(dir, [&](const uint8_t* e, const Loc& loc) {
        if (dir.cluster) last_cluster = uint32_t((loc.lba - data_lba_) / sectors_per_cluster_ + 2);
        if (e[0] == 0x00 || e[0] == 0xE5) { if (have < 64) locs[have++] = loc; if (have == total) { done = true; return false; } }
        else have = 0;
        return true;
    });
    while (!done) {
        if (!dir.cluster) return false;                       // корінь FAT16 повний
        const uint32_t c = alloc_cluster(last_cluster, true);
        if (!c) return false;
        last_cluster = c;
        for (uint32_t s = 0; s < sectors_per_cluster_ && !done; ++s)
            for (int i = 0; i < 16 && !done; ++i) {
                locs[have++] = Loc{cluster_lba(c) + s, uint16_t(i * 32)};
                if (have == total) done = true;
            }
    }
    // Записи LFN (від останньої частини до першої), потім короткий запис.
    const uint8_t sum = lfn_checksum(sfn);
    for (int k = 0; k < nlfn; ++k) {
        const int part = nlfn - k;                            // 1..nlfn
        uint8_t e[32] = {};
        e[0] = uint8_t(part | (part == nlfn ? 0x40 : 0));
        e[11] = 0x0F;
        e[13] = sum;
        for (int i = 0; i < 13; ++i) {
            const int idx = (part - 1) * 13 + i;
            const uint16_t ch = idx < ul ? u[idx] : idx == ul ? 0x0000 : 0xFFFF;
            put16(e + kLfnPos[i], ch);
        }
        if (!write_entry(locs[k], e)) return false;
    }
    uint8_t e[32] = {};
    memcpy(e, sfn, 11);
    e[11] = attr;
    uint16_t d, t;
    dos_now(d, t);
    if (copy_times) memcpy(e + 13, copy_times + 13, 7);       // створено/доступ — як були
    else { put16(e + 14, t); put16(e + 16, d); put16(e + 18, d); }
    put16(e + 22, t); put16(e + 24, d);
    put16(e + 20, cluster >> 16);
    put16(e + 26, cluster & 0xFFFF);
    put32(e + 28, size);
    if (!write_entry(locs[nlfn], e)) return false;
    if (out) {
        *out = Node{};
        out->cluster = cluster; out->size = size; out->attr = attr; out->is_dir = attr & 0x10;
        memcpy(out->raw, e, 32);
        out->loc = locs[nlfn];
        out->nlfn = uint8_t(nlfn);
        for (int k = 0; k < nlfn && k < kMaxLfn; ++k) out->lfn[k] = locs[k];
    }
    return true;
}

bool FatFs::delete_entry(const Node& n) {
    uint8_t e[32];
    for (int k = 0; k < n.nlfn; ++k) {
        uint8_t sector[512];
        if (!dev_->read(n.lfn[k].lba, 1, sector)) return false;
        memcpy(e, sector + n.lfn[k].off, 32);
        e[0] = 0xE5;
        if (!write_entry(n.lfn[k], e)) return false;
    }
    memcpy(e, n.raw, 32);
    e[0] = 0xE5;
    return write_entry(n.loc, e);
}

bool FatFs::create(const char* path) {
    if (!writable_) return false;
    Node n;
    if (lookup(path, n)) return !n.is_dir;                    // уже є
    Node parent;
    const char* leaf;
    if (!lookup_parent(path, parent, leaf)) return false;
    return add_entry(parent, leaf, 0x20, 0, 0, nullptr);
}

bool FatFs::mkdir(const char* path) {
    if (!writable_) return false;
    Node n;
    if (lookup(path, n)) return n.is_dir;
    Node parent;
    const char* leaf;
    if (!lookup_parent(path, parent, leaf)) return false;
    const uint32_t c = alloc_cluster(0, true);
    if (!c) return false;
    // "." і ".." на початку нової теки.
    memset(cluster_buf_, 0, sectors_per_cluster_ * 512);
    uint16_t d, t;
    dos_now(d, t);
    const uint32_t up = parent.cluster == root_cluster_ && fat32_ ? 0 : parent.cluster;
    for (int i = 0; i < 2; ++i) {
        uint8_t* e = cluster_buf_ + i * 32;
        memset(e, ' ', 11);
        e[0] = '.'; if (i) e[1] = '.';
        e[11] = 0x10;
        put16(e + 14, t); put16(e + 16, d); put16(e + 18, d); put16(e + 22, t); put16(e + 24, d);
        const uint32_t cl = i ? up : c;
        put16(e + 20, cl >> 16); put16(e + 26, cl & 0xFFFF);
    }
    if (!dev_->write(cluster_lba(c), sectors_per_cluster_, cluster_buf_)) { free_chain(c); return false; }
    if (!add_entry(parent, leaf, 0x10, c, 0, nullptr)) { free_chain(c); return false; }
    return true;
}

int64_t FatFs::write(const char* path, uint64_t offset, const void* buf, uint64_t len) {
    if (!writable_) return -1;
    Node f;
    if (!lookup(path, f) || f.is_dir) return -1;
    if (offset + len > 0xFFFFFFFFull) return -1;              // FAT: файл до 4 ГБ
    if (!len) return 0;
    const uint32_t cb = sectors_per_cluster_ * 512;
    const auto* in = static_cast<const uint8_t*>(buf);

    // Перший кластер (порожній файл — виділити).
    bool changed = false;
    if (!f.cluster) {
        f.cluster = alloc_cluster(0, false);
        if (!f.cluster) return -1;
        changed = true;
        wc_first_ = 0;
    }
    // Дійти до кластера з offset (з того місця, де зупинились минулого разу, якщо можна).
    const uint32_t want = uint32_t(offset / cb);
    uint32_t idx = 0, c = f.cluster;
    if (wc_first_ == f.cluster && wc_index_ <= want && valid_cluster(wc_cluster_)) { idx = wc_index_; c = wc_cluster_; }
    while (idx < want) {
        uint32_t next = next_cluster(c);
        if (!valid_cluster(next)) {
            // Діру між кінцем файлу й offset заповнюємо нулями.
            next = alloc_cluster(c, true);
            if (!next) return -1;
        }
        c = next;
        ++idx;
    }
    uint64_t done = 0, pos = offset;
    while (done < len) {
        const uint32_t in_c = uint32_t(pos % cb);
        uint64_t n = cb - in_c;
        if (n > len - done) n = len - done;
        const uint64_t lba = cluster_lba(c);
        if (in_c == 0 && n == cb) {
            memcpy(cluster_buf_, in + done, n);
            if (!dev_->write(lba, sectors_per_cluster_, cluster_buf_)) return done ? int64_t(done) : -1;
        } else {
            // Частина кластера: лише зачеплені сектори (читаємо, якщо там уже є дані файлу).
            const uint32_t s0 = in_c / 512, s1 = uint32_t((in_c + n + 511) / 512);
            uint8_t* tmp = cluster_buf_;
            const bool old_data = pos < f.size || (pos / cb == uint64_t(f.size) / cb && f.size % cb);
            if (old_data) { if (!dev_->read(lba + s0, s1 - s0, tmp)) return -1; }
            else memset(tmp, 0, (s1 - s0) * 512);
            memcpy(tmp + (in_c - s0 * 512), in + done, n);
            if (!dev_->write(lba + s0, s1 - s0, tmp)) return done ? int64_t(done) : -1;
        }
        done += n;
        pos += n;
        if (done < len) {
            uint32_t next = next_cluster(c);
            if (!valid_cluster(next)) {
                next = alloc_cluster(c, false);
                if (!next) break;                             // носій заповнений
            }
            c = next;
            ++idx;
        }
    }
    wc_first_ = f.cluster; wc_index_ = idx; wc_cluster_ = c;
    if (pos > f.size) { f.size = uint32_t(pos); changed = true; }
    (void)changed;
    if (!update_entry(f)) return -1;
    return int64_t(done);
}

bool FatFs::truncate(const char* path) {
    if (!writable_) return false;
    Node f;
    if (!lookup(path, f) || f.is_dir) return false;
    if (f.cluster) free_chain(f.cluster);
    f.cluster = 0;
    f.size = 0;
    return update_entry(f);
}

bool FatFs::remove(const char* path) {
    if (!writable_) return false;
    Node f;
    if (!lookup(path, f) || !f.loc.lba) return false;
    if (f.is_dir) {
        bool empty = true;
        for_each_entry(f, [&](const Node&) { empty = false; return false; });
        if (!empty) return false;
    }
    if (!delete_entry(f)) return false;
    if (f.cluster) free_chain(f.cluster);
    return true;
}

bool FatFs::rename(const char* from, const char* to) {
    if (!writable_) return false;
    Node src, tmp;
    if (!lookup(from, src) || !src.loc.lba) return false;
    if (lookup(to, tmp)) {
        // Те саме ім'я в іншому регістрі ("a.txt" -> "A.txt") — дозволено, інакше ціль зайнята.
        if (tmp.loc.lba != src.loc.lba || tmp.loc.off != src.loc.off) return false;
    }
    // Теку не можна перенести всередину неї самої.
    if (src.is_dir) {
        int n = 0;
        while (from[n]) ++n;
        bool inside = true;
        for (int i = 0; i < n; ++i) {
            char a = from[i], b = to[i];
            if (a >= 'A' && a <= 'Z') a = char(a + 32);
            if (b >= 'A' && b <= 'Z') b = char(b + 32);
            if (a != b) { inside = false; break; }
        }
        if (inside && to[n] == '/') return false;
    }
    Node parent;
    const char* leaf;
    if (!lookup_parent(to, parent, leaf)) return false;
    Node added;
    if (!add_entry(parent, leaf, src.attr, src.cluster, src.size, &added, src.raw)) return false;
    if (!delete_entry(src)) return false;
    if (src.is_dir && src.cluster) {                          // ".." у перенесеній теці
        uint8_t sector[512];
        const uint64_t lba = cluster_lba(src.cluster);
        if (dev_->read(lba, 1, sector) && sector[32] == '.' && sector[33] == '.') {
            const uint32_t up = fat32_ && parent.cluster == root_cluster_ ? 0 : parent.cluster;
            put16(sector + 32 + 20, up >> 16);
            put16(sector + 32 + 26, up & 0xFFFF);
            dev_->write(lba, 1, sector);
        }
    }
    return true;
}

void FatFs::sync() {
    fat_flush();
    dev_->flush();
}

bool FatFs::space(uint64_t& total, uint64_t& free) {
    const uint64_t cb = uint64_t(sectors_per_cluster_) * 512;
    total = uint64_t(cluster_count_) * cb;
    if (free_count_ < 0) {                                    // перший раз — порахувати
        int64_t n = 0;
        for (uint32_t c = 2; c < cluster_count_ + 2; ++c) if (next_cluster(c) == 0) ++n;
        free_count_ = n;
    }
    free = uint64_t(free_count_) * cb;
    return true;
}
