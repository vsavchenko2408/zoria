// exFAT. Як влаштовано (специфікація Microsoft, розділи 3, 4, 6, 7):
//  сектор 0 — завантажувальний запис: де таблиця FAT, де "купа кластерів", кластер кореневої теки;
//  тека — послідовність 32-байтових записів; файл — набір записів: 0x85 (файл, атрибути, час),
//  0xC0 (потік: перший кластер, розмір, прапорець "кластери підряд"), 0xC1 (по 15 літер імені в UTF-16).
//  Зайнятість кластерів — окремий бітмап (запис 0x81 у корені); FAT потрібна лише файлам,
//  кластери яких ідуть не підряд. Хеш імені рахують за таблицею великих літер тому (запис 0x82).
#include "exfat.hpp"
#include "keyboard.hpp"   // utf8_encode
#include "rtc.hpp"

extern "C" void* memcpy(void*, const void*, size_t);
extern "C" void* memset(void*, int, size_t);

namespace {

uint16_t get16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint64_t get64(const uint8_t* p) { return get32(p) | uint64_t(get32(p + 4)) << 32; }
void put16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void put32(uint8_t* p, uint32_t v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }
void put64(uint8_t* p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }

constexpr uint64_t kBounce = 64 * 1024;
constexpr uint32_t kEoc = 0xFFFFFFFF;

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

uint32_t timestamp_now() {
    const rtc::DateTime t = rtc::local_now();
    const unsigned y = t.year >= 1980 ? t.year - 1980u : 0u;
    return (y << 25) | (uint32_t(t.month) << 21) | (uint32_t(t.day) << 16) | (uint32_t(t.hour) << 11) |
           (uint32_t(t.minute) << 5) | (t.second / 2);
}

uint16_t set_checksum(const uint8_t (*raw)[32], int count) {
    uint16_t sum = 0;
    for (int i = 0; i < count * 32; ++i) {
        if (i == 2 || i == 3) continue;
        sum = uint16_t(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + raw[i / 32][i % 32]);
    }
    return sum;
}

} // namespace

ExFatFs* ExFatFs::try_mount(BlockDevice* dev, bool allow_write) {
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
    // Запис — лише за звичайної будови: одна FAT (не TexFAT), активна перша, без позначки збою носія.
    const uint16_t vflags = get16(b + 106);
    if (allow_write && b[110] == 1 && !(vflags & 1) && !(vflags & 4)) fs->writable_ = fs->load_meta();
    return fs;
}

ExFatFs::Node ExFatFs::root_node() const {
    Node r{};
    r.cluster = root_cluster_;
    r.is_dir = true;
    r.contiguous = false;                          // корінь — завжди через FAT
    return r;
}

uint32_t ExFatFs::next_cluster(uint32_t cluster) {
    const uint64_t byte = uint64_t(cluster) * 4;
    if (!fat_load(fat_lba_ + byte / 512)) return kEoc;
    return get32(fat_sector_ + byte % 512);
}

bool ExFatFs::fat_load(uint64_t lba) {
    if (lba == fat_cached_) return true;
    if (!fat_flush()) return false;
    if (!dev_->read(lba, 1, fat_sector_)) { fat_cached_ = ~0ull; return false; }
    fat_cached_ = lba;
    return true;
}

bool ExFatFs::fat_flush() {
    if (!fat_dirty_ || fat_cached_ == ~0ull) return true;
    fat_dirty_ = false;
    return dev_->write(fat_cached_, 1, fat_sector_);
}

bool ExFatFs::fat_set(uint32_t c, uint32_t v) {
    if (!valid_cluster(c)) return false;
    const uint64_t byte = uint64_t(c) * 4;
    if (!fat_load(fat_lba_ + byte / 512)) return false;
    put32(fat_sector_ + byte % 512, v);
    fat_dirty_ = true;
    return true;
}

uint32_t ExFatFs::cluster_at(const Node& n, uint64_t offset) {
    const uint64_t index = offset / cluster_bytes_;
    if (n.contiguous) return n.cluster + uint32_t(index);
    uint32_t c = n.cluster;
    uint64_t i = 0;
    if (pos_first_ == n.cluster && pos_index_ <= index) { c = pos_cluster_; i = pos_index_; }   // продовжити звідти
    while (i < index) {
        c = next_cluster(c);
        if (!valid_cluster(c)) return 0;                         // ланцюжок обірвався
        ++i;
    }
    pos_first_ = n.cluster; pos_cluster_ = c; pos_index_ = index;
    return c;
}

// ---- Записи тек ----------------------------------------------------------------------------
template <typename Fn> bool ExFatFs::for_each_raw(const Node& dir, Fn fn) {
    uint8_t sec[512];
    uint32_t cluster = dir.cluster;
    const uint64_t dir_bytes = dir.contiguous ? dir.size : ~0ull;
    uint64_t done = 0;
    for (uint32_t guard = 0; valid_cluster(cluster) && done < dir_bytes && guard < cluster_count_; ++guard) {
        for (uint64_t s = 0; s < (1ull << cluster_shift_) && done < dir_bytes; ++s, done += 512) {
            const uint64_t lba = cluster_lba(cluster) + s;
            if (!dev_->read(lba, 1, sec)) return false;
            for (int off = 0; off < 512; off += 32)
                if (!fn(sec + off, Loc{lba, uint16_t(off)})) return true;
        }
        if (done >= dir_bytes) break;
        cluster = dir.contiguous ? cluster + 1 : next_cluster(cluster);
    }
    return true;
}

// Обійти файли теки. fn(const Node&) повертає false, щоб зупинитись.
template <typename Fn> bool ExFatFs::for_each_entry(const Node& dir, Fn fn) {
    Node cur{};
    int need = 0;                                                 // скільки ще записів чекаємо в наборі
    bool stop = false;
    for_each_raw(dir, [&](const uint8_t* e, const Loc& loc) {
        const uint8_t type = e[0];
        if (type == 0x00) return false;                           // кінець теки
        if (type == 0x85) {                                       // початок набору "файл"
            cur = Node{};
            need = e[1] + 1;
            if (need < 3 || need > kMaxSet) { need = 0; return true; }
            cur.nent = 0;
        } else if (!need || (type & 0xC0) != 0xC0) { need = 0; return true; }   // не наш набір / обірвався
        memcpy(cur.raw[cur.nent], e, 32);
        cur.loc[cur.nent] = loc;
        ++cur.nent;
        if (cur.nent < need) return true;
        need = 0;
        // Набір зібрано: розібрати.
        const uint8_t* p = cur.raw[0];
        const uint8_t* st = cur.raw[1];
        if (st[0] != 0xC0) return true;
        cur.is_dir = get16(p + 4) & 0x10;
        cur.btime = vfs::dos_time(get16(p + 10), get16(p + 8));
        cur.mtime = vfs::dos_time(get16(p + 14), get16(p + 12));
        cur.contiguous = st[1] & 0x02;
        cur.valid = get64(st + 8);
        cur.cluster = get32(st + 20);
        cur.size = get64(st + 24);
        const int name_len = st[3];
        int name_pos = 0, name_bytes = 0;
        for (int k = 2; k < cur.nent && name_pos < name_len; ++k) {
            if (cur.raw[k][0] != 0xC1) continue;
            for (int q = 0; q < 15 && name_pos < name_len; ++q, ++name_pos) {
                char u[4];
                const int nb = keyboard::utf8_encode(get16(cur.raw[k] + 2 + q * 2), u);
                if (name_bytes + nb >= vfs::kMaxName) { name_pos = name_len; break; }   // довге ім'я — обрізаємо
                for (int z = 0; z < nb; ++z) cur.name[name_bytes++] = u[z];
            }
        }
        cur.name[name_bytes] = 0;
        if (name_bytes && !fn(cur)) { stop = true; return false; }
        return true;
    });
    (void)stop;
    return true;
}

bool ExFatFs::lookup(const char* path, Node& out) {
    Node cur = root_node();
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

bool ExFatFs::lookup_parent(const char* path, Node& parent, const char*& leaf) {
    char dir[vfs::kMaxPath];
    int last = -1, n = 0;
    for (; path[n] && n < vfs::kMaxPath - 1; ++n) { dir[n] = path[n]; if (path[n] == '/') last = n; }
    dir[n] = 0;
    leaf = last >= 0 ? path + last + 1 : path;
    if (!*leaf) return false;
    if (last < 0) { parent = root_node(); return true; }
    dir[last] = 0;
    return lookup(dir, parent) && parent.is_dir;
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

// ---- Підготовка до запису: бітмап і таблиця великих літер ---------------------------------
bool ExFatFs::load_meta() {
    uint32_t bm_cluster = 0, up_cluster = 0;
    uint64_t bm_len = 0, up_len = 0;
    for_each_raw(root_node(), [&](const uint8_t* e, const Loc&) {
        if (e[0] == 0x00) return false;
        if (e[0] == 0x81 && !(e[1] & 1)) { bm_cluster = get32(e + 20); bm_len = get64(e + 24); }   // бітмап першої FAT
        if (e[0] == 0x82) { up_cluster = get32(e + 20); up_len = get64(e + 24); }
        return true;
    });
    const uint64_t need = (uint64_t(cluster_count_) + 7) / 8;
    if (!valid_cluster(bm_cluster) || bm_len < need || bm_len > 64ull * 1024 * 1024) return false;
    if (!valid_cluster(up_cluster) || up_len < 2 || up_len > 2 * 65536 * 2) return false;
    // Бітмап і таблиця лежать "підряд" (так їх створюють усі форматувальники); перевіряємо за FAT.
    auto contiguous_ok = [&](uint32_t first, uint64_t bytes) {
        const uint32_t n = uint32_t((bytes + cluster_bytes_ - 1) / cluster_bytes_);
        for (uint32_t i = 0; i + 1 < n; ++i) {
            const uint32_t nx = next_cluster(first + i);
            if (nx != first + i + 1 && nx != 0) return false;   // 0 — без ланцюжка (теж "підряд")
        }
        return first + n <= cluster_count_ + 2;
    };
    if (!contiguous_ok(bm_cluster, bm_len) || !contiguous_ok(up_cluster, up_len)) return false;
    bitmap_bytes_ = need;
    const uint64_t alloc = (bm_len + 511) & ~511ull;
    bitmap_ = new uint8_t[alloc];
    bitmap_dirty_ = new uint8_t[alloc / 512 / 8 + 1]();
    bitmap_cluster_ = bm_cluster;
    for (uint64_t off = 0; off < alloc; off += kBounce) {
        const uint64_t n = alloc - off < kBounce ? alloc - off : kBounce;
        if (!dev_->read(cluster_lba(bm_cluster) + off / 512, uint32_t(n / 512), bitmap_ + off)) return false;
    }
    // Таблиця великих літер (стиснена: 0xFFFF, N — N літер без змін).
    upcase_ = new uint16_t[65536];
    for (uint32_t i = 0; i < 65536; ++i) upcase_[i] = uint16_t(i);
    auto* raw = new uint8_t[(up_len + 511) & ~511ull];
    bool ok = dev_->read(cluster_lba(up_cluster), uint32_t((up_len + 511) / 512), raw);
    if (ok) {
        uint32_t ch = 0;
        for (uint64_t i = 0; i + 1 < up_len && ch < 65536; i += 2) {
            const uint16_t v = get16(raw + i);
            if (v == 0xFFFF && i + 3 < up_len) { ch += get16(raw + i + 2); i += 2; continue; }
            upcase_[ch++] = v;
        }
    }
    delete[] raw;
    return ok;
}

void ExFatFs::bit_set(uint32_t c, bool on) {
    const uint32_t i = c - 2;
    if (on) bitmap_[i >> 3] |= uint8_t(1u << (i & 7));
    else bitmap_[i >> 3] &= uint8_t(~(1u << (i & 7)));
    const uint32_t sector = (i >> 3) / 512;
    bitmap_dirty_[sector >> 3] |= uint8_t(1u << (sector & 7));
    if (free_count_ >= 0) free_count_ += on ? -1 : 1;
}

bool ExFatFs::mark_dirty() {
    if (dirty_) return true;
    uint8_t b[512];
    if (!dev_->read(0, 1, b)) return false;
    put16(b + 106, get16(b + 106) | 2);                        // VolumeDirty
    b[112] = 0xFF;                                             // PercentInUse: невідомо
    if (!dev_->write(0, 1, b)) return false;
    dev_->flush();
    dirty_ = true;
    return true;
}

void ExFatFs::sync() {
    if (!writable_) return;
    MutexGuard g(lock_);
    if (!dirty_) return;
    fat_flush();
    const uint64_t sectors = (bitmap_bytes_ + 511) / 512;
    for (uint64_t s = 0; s < sectors; ++s) {
        if (!(bitmap_dirty_[s >> 3] & (1u << (s & 7)))) continue;
        dev_->write(cluster_lba(bitmap_cluster_) + s, 1, bitmap_ + s * 512);
        bitmap_dirty_[s >> 3] &= uint8_t(~(1u << (s & 7)));
    }
    dev_->flush();
    uint8_t b[512];                                            // усе на носії — прапорець знімаємо
    if (dev_->read(0, 1, b)) {
        put16(b + 106, get16(b + 106) & ~2u);
        dev_->write(0, 1, b);
        dev_->flush();
    }
    dirty_ = false;
}

bool ExFatFs::space(uint64_t& total, uint64_t& free) {
    MutexGuard g(lock_);
    total = uint64_t(cluster_count_) * cluster_bytes_;
    if (!bitmap_) return false;
    if (free_count_ < 0) {
        int64_t n = 0;
        for (uint32_t c = 2; c < cluster_count_ + 2; ++c) if (!bit_get(c)) ++n;
        free_count_ = n;
    }
    free = uint64_t(free_count_) * cluster_bytes_;
    return true;
}

// ---- Кластери ------------------------------------------------------------------------------
uint32_t ExFatFs::alloc_cluster(bool zero) {
    for (uint32_t n = 0; n < cluster_count_; ++n) {
        uint32_t c = next_free_ + n;
        if (c >= cluster_count_ + 2) c -= cluster_count_;
        if (bit_get(c)) continue;
        bit_set(c, true);
        next_free_ = c + 1 < cluster_count_ + 2 ? c + 1 : 2;
        if (zero) {
            memset(bounce_, 0, kBounce);
            for (uint64_t off = 0; off < cluster_bytes_; off += kBounce) {
                const uint64_t k = cluster_bytes_ - off < kBounce ? cluster_bytes_ - off : kBounce;
                if (!dev_->write(cluster_lba(c) + off / 512, uint32_t(k / 512), bounce_)) return 0;
            }
        }
        return c;
    }
    return 0;                                                 // носій заповнений
}

bool ExFatFs::make_chain(Node& n) {
    if (!n.contiguous || !n.cluster) { n.contiguous = false; return true; }
    const uint64_t count = n.size ? (n.size + cluster_bytes_ - 1) / cluster_bytes_ : 1;
    for (uint64_t i = 0; i < count; ++i)
        if (!fat_set(n.cluster + uint32_t(i), i + 1 < count ? n.cluster + uint32_t(i) + 1 : kEoc)) return false;
    n.contiguous = false;
    pos_first_ = 0;
    return true;
}

// Додати кластер у кінець ланцюжка, що закінчується на last (added — новий).
bool ExFatFs::extend(Node& n, uint32_t& last, uint32_t& added, bool zero) {
    if (n.contiguous && valid_cluster(last + 1) && !bit_get(last + 1)) {   // далі вільно — лишаємось "підряд"
        added = last + 1;
        bit_set(added, true);
        if (zero) {
            memset(bounce_, 0, kBounce);
            for (uint64_t off = 0; off < cluster_bytes_; off += kBounce) {
                const uint64_t k = cluster_bytes_ - off < kBounce ? cluster_bytes_ - off : kBounce;
                if (!dev_->write(cluster_lba(added) + off / 512, uint32_t(k / 512), bounce_)) return false;
            }
        }
        last = added;
        return true;
    }
    if (n.contiguous && !make_chain(n)) return false;
    added = alloc_cluster(zero);
    if (!added) return false;
    if (!fat_set(added, kEoc) || !fat_set(last, added)) return false;
    last = added;
    return true;
}

void ExFatFs::free_clusters(const Node& n) {
    if (!n.cluster) return;
    if (n.contiguous) {
        const uint64_t count = n.size ? (n.size + cluster_bytes_ - 1) / cluster_bytes_ : 1;
        for (uint64_t i = 0; i < count; ++i) if (valid_cluster(n.cluster + uint32_t(i))) bit_set(n.cluster + uint32_t(i), false);
    } else {
        uint32_t c = n.cluster;
        for (uint32_t guard = 0; valid_cluster(c) && guard < cluster_count_; ++guard) {
            const uint32_t nx = next_cluster(c);
            bit_set(c, false);
            fat_set(c, 0);
            c = nx;
        }
    }
    if (n.cluster < next_free_) next_free_ = n.cluster;
    pos_first_ = 0;
}

// ---- Набори записів -------------------------------------------------------------------------
bool ExFatFs::write_raw(const Loc& loc, const uint8_t* e) {
    uint8_t sec[512];
    if (!dev_->read(loc.lba, 1, sec)) return false;
    memcpy(sec + loc.off, e, 32);
    return dev_->write(loc.lba, 1, sec);
}

void ExFatFs::fill_stream(Node& n) {
    uint8_t* st = n.raw[1];
    st[1] = uint8_t(0x01 | (n.contiguous && n.cluster ? 0x02 : 0));   // AllocationPossible, NoFatChain
    put64(st + 8, n.valid);
    put32(st + 20, n.cluster);
    put64(st + 24, n.size);
}

bool ExFatFs::write_set(Node& n) {
    if (!n.nent) return true;                                 // корінь: свого набору немає
    put16(n.raw[0] + 2, set_checksum(n.raw, n.nent));
    // Спершу другорядні записи, потім головний (з контрольною сумою) — як радить специфікація.
    for (int i = n.nent - 1; i >= 0; --i) if (!write_raw(n.loc[i], n.raw[i])) return false;
    return true;
}

uint16_t ExFatFs::name_hash(const uint16_t* u, int n) const {
    uint16_t h = 0;
    for (int i = 0; i < n; ++i) {
        const uint16_t c = upcase_ ? upcase_[u[i]] : u[i];
        h = uint16_t(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c & 0xFF));
        h = uint16_t(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c >> 8));
    }
    return h;
}

bool ExFatFs::add_set(Node& dir, const char* name, uint16_t attr, const uint8_t* copy_from, Node* out) {
    uint16_t u[255];
    int ul = 0;
    for (const char* s = name; *s && ul < 255;) u[ul++] = uint16_t(utf8_next(s));
    if (!ul) return false;
    for (int i = 0; i < ul; ++i)                              // заборонені в іменах exFAT символи
        if (u[i] < 0x20 || u[i] == '"' || u[i] == '*' || u[i] == '/' || u[i] == ':' || u[i] == '<' || u[i] == '>' ||
            u[i] == '?' || u[i] == '\\' || u[i] == '|') return false;
    const int count = 2 + (ul + 14) / 15;

    // Вільні записи поспіль (тип без старшого біта).
    Loc locs[kMaxSet];
    int have = 0;
    bool done = false;
    uint32_t last = 0;
    for_each_raw(dir, [&](const uint8_t* e, const Loc& loc) {
        last = uint32_t(((loc.lba - heap_lba_) >> cluster_shift_) + 2);
        if (!(e[0] & 0x80)) { locs[have++] = loc; if (have == count) { done = true; return false; } }
        else have = 0;
        return true;
    });
    while (!done) {                                           // тека повна — ще кластер
        uint32_t added = 0;
        if (!extend(dir, last, added, true)) return false;
        if (dir.nent) {                                       // розмір теки — у її наборі
            dir.size += cluster_bytes_;
            dir.valid = dir.size;
            fill_stream(dir);
            if (!write_set(dir)) return false;
        }
        for (uint64_t s = 0; s < (1ull << cluster_shift_) && !done; ++s)
            for (int off = 0; off < 512 && !done; off += 32) {
                locs[have++] = Loc{cluster_lba(added) + s, uint16_t(off)};
                if (have == count) done = true;
            }
    }
    Node n{};
    n.nent = count;
    for (int i = 0; i < count; ++i) n.loc[i] = locs[i];
    uint8_t* p = n.raw[0];
    uint8_t* st = n.raw[1];
    p[0] = 0x85;
    p[1] = uint8_t(count - 1);
    st[0] = 0xC0;
    if (copy_from) {                                          // перейменування: атрибути, час, дані — як були
        memcpy(p + 4, copy_from + 4, 28);
        memcpy(st + 1, copy_from + 32 + 1, 31);
    } else {
        put16(p + 4, attr);
        const uint32_t ts = timestamp_now();
        put32(p + 8, ts); put32(p + 12, ts); put32(p + 16, ts);
        st[1] = 0x01;
    }
    st[3] = uint8_t(ul);
    put16(st + 4, name_hash(u, ul));
    for (int k = 2; k < count; ++k) {
        n.raw[k][0] = 0xC1;
        for (int q = 0; q < 15; ++q) {
            const int idx = (k - 2) * 15 + q;
            put16(n.raw[k] + 2 + q * 2, idx < ul ? u[idx] : 0);
        }
    }
    n.is_dir = get16(p + 4) & 0x10;
    n.contiguous = st[1] & 0x02;
    n.valid = get64(st + 8);
    n.cluster = get32(st + 20);
    n.size = get64(st + 24);
    if (!write_set(n)) return false;
    if (out) *out = n;
    return true;
}

bool ExFatFs::delete_set(const Node& n) {
    for (int i = 0; i < n.nent; ++i) {
        uint8_t e[32];
        memcpy(e, n.raw[i], 32);
        e[0] &= 0x7F;                                         // InUse = 0
        if (!write_raw(n.loc[i], e)) return false;
    }
    return true;
}

// ---- Операції --------------------------------------------------------------------------------
bool ExFatFs::create(const char* path) {
    if (!writable_) return false;
    MutexGuard g(lock_);
    Node n;
    if (lookup(path, n)) return !n.is_dir;
    Node parent;
    const char* leaf;
    if (!lookup_parent(path, parent, leaf) || !mark_dirty()) return false;
    return add_set(parent, leaf, 0x20, nullptr, nullptr);
}

bool ExFatFs::mkdir(const char* path) {
    if (!writable_) return false;
    MutexGuard g(lock_);
    Node n;
    if (lookup(path, n)) return n.is_dir;
    Node parent;
    const char* leaf;
    if (!lookup_parent(path, parent, leaf) || !mark_dirty()) return false;
    const uint32_t c = alloc_cluster(true);
    if (!c) return false;
    Node d;
    if (!add_set(parent, leaf, 0x10, nullptr, &d)) { bit_set(c, false); return false; }
    d.cluster = c;
    d.size = d.valid = cluster_bytes_;
    d.contiguous = true;
    fill_stream(d);
    return write_set(d);
}

int64_t ExFatFs::write(const char* path, uint64_t offset, const void* buf, uint64_t len) {
    if (!writable_) return -1;
    MutexGuard g(lock_);
    Node f;
    if (!lookup(path, f) || f.is_dir) return -1;
    if (!len) return 0;
    if (!mark_dirty()) return -1;
    const auto* in = static_cast<const uint8_t*>(buf);
    const uint64_t end = offset + len;
    const uint64_t write_from = offset < f.valid ? offset : f.valid;   // діру до offset заповнимо нулями

    // Скільки кластерів потрібно і скільки вже є.
    const uint64_t need = (end + cluster_bytes_ - 1) / cluster_bytes_;
    uint64_t have = f.cluster ? (f.size ? (f.size + cluster_bytes_ - 1) / cluster_bytes_ : 1) : 0;
    if (!f.cluster) {
        f.cluster = alloc_cluster(false);
        if (!f.cluster) return -1;
        f.contiguous = true;
        have = 1;
        pos_first_ = 0;
    }
    if (have < need) {
        uint32_t last = f.contiguous ? f.cluster + uint32_t(have - 1) : cluster_at(f, (have - 1) * cluster_bytes_);
        if (!last) return -1;
        while (have < need) {
            uint32_t added = 0;
            if (!extend(f, last, added, false)) break;        // носій заповнений — запишемо скільки влізе
            ++have;
        }
        pos_first_ = 0;
    }
    const uint64_t limit = have * cluster_bytes_;
    // Пишемо від write_from до end: спершу нулі (якщо була діра), потім дані.
    uint64_t pos = write_from;
    while (pos < end && pos < limit) {
        const uint32_t c = cluster_at(f, pos);
        if (!c) break;
        const uint64_t in_c = pos % cluster_bytes_;
        uint64_t chunk = cluster_bytes_ - in_c;
        if (chunk > end - pos) chunk = end - pos;
        const uint64_t skip = in_c % 512;
        if (chunk > kBounce - skip) chunk = kBounce - skip;
        const uint32_t nsec = uint32_t((skip + chunk + 511) / 512);
        const uint64_t lba = cluster_lba(c) + in_c / 512;
        // Краї секторів: що вже записано у файлі — зберегти, решта — нулі.
        const uint64_t sec_start = pos - skip, sec_end = sec_start + uint64_t(nsec) * 512;
        if ((skip || (sec_end > pos + chunk)) && sec_start < f.valid) {
            if (!dev_->read(lba, nsec, bounce_)) break;
            if (f.valid < sec_end) {
                const uint64_t from = f.valid > sec_start ? f.valid - sec_start : 0;
                memset(bounce_ + from, 0, size_t(sec_end - sec_start - from));
            }
        } else memset(bounce_, 0, size_t(nsec) * 512);
        for (uint64_t i = 0; i < chunk; ++i) {
            const uint64_t at = pos + i;
            bounce_[skip + i] = at >= offset ? in[at - offset] : 0;
        }
        if (!dev_->write(lba, nsec, bounce_)) break;
        pos += chunk;
        if (pos > f.valid) f.valid = pos;
    }
    if (pos > f.size) f.size = pos;
    fill_stream(f);
    put32(f.raw[0] + 12, timestamp_now());                    // змінено
    if (!write_set(f)) return -1;
    if (pos <= offset) return -1;
    return int64_t(pos - offset);
}

bool ExFatFs::truncate(const char* path) {
    if (!writable_) return false;
    MutexGuard g(lock_);
    Node f;
    if (!lookup(path, f) || f.is_dir) return false;
    if (!f.cluster && !f.size) return true;
    if (!mark_dirty()) return false;
    free_clusters(f);
    f.cluster = 0;
    f.size = f.valid = 0;
    f.contiguous = false;
    fill_stream(f);
    put32(f.raw[0] + 12, timestamp_now());
    return write_set(f);
}

bool ExFatFs::remove(const char* path) {
    if (!writable_) return false;
    MutexGuard g(lock_);
    Node f;
    if (!lookup(path, f) || !f.nent) return false;
    if (f.is_dir) {
        bool empty = true;
        for_each_entry(f, [&](const Node&) { empty = false; return false; });
        if (!empty) return false;
    }
    if (!mark_dirty() || !delete_set(f)) return false;
    free_clusters(f);
    return true;
}

bool ExFatFs::rename(const char* from, const char* to) {
    if (!writable_) return false;
    MutexGuard g(lock_);
    Node src, tmp;
    if (!lookup(from, src) || !src.nent) return false;
    if (lookup(to, tmp) && (tmp.loc[0].lba != src.loc[0].lba || tmp.loc[0].off != src.loc[0].off)) return false;
    if (src.is_dir) {                                         // не всередину самої себе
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
    if (!lookup_parent(to, parent, leaf) || !mark_dirty()) return false;
    uint8_t copy[64];
    memcpy(copy, src.raw[0], 32);
    memcpy(copy + 32, src.raw[1], 32);
    if (!add_set(parent, leaf, 0, copy, nullptr)) return false;
    // Якщо нова тека-батько — та сама, що й стара, і її довелось подовжити, старі місця не змінились.
    return delete_set(src);
}
