#include "ext2fs.hpp"
#include "rtc.hpp"

extern "C" void* memcpy(void*, const void*, size_t);
extern "C" void* memset(void*, int, size_t);
extern "C" int memcmp(const void*, const void*, size_t);

namespace {

// ---- Поля суперблоку (зсуви з struct ext2_super_block у fs/ext2/ext2.h) ----
constexpr int SB_INODES_COUNT = 0, SB_BLOCKS_COUNT = 4, SB_R_BLOCKS = 8, SB_FREE_BLOCKS = 12;
constexpr int SB_FREE_INODES = 16, SB_FIRST_DATA_BLOCK = 20, SB_LOG_BLOCK_SIZE = 24, SB_LOG_FRAG_SIZE = 28;
constexpr int SB_BLOCKS_PER_GROUP = 32, SB_FRAGS_PER_GROUP = 36, SB_INODES_PER_GROUP = 40;
constexpr int SB_MTIME = 44, SB_WTIME = 48, SB_MNT_COUNT = 52, SB_MAX_MNT_COUNT = 54, SB_MAGIC = 56;
constexpr int SB_STATE = 58, SB_ERRORS = 60, SB_LASTCHECK = 64, SB_CREATOR_OS = 72, SB_REV_LEVEL = 76;
constexpr int SB_FIRST_INO = 84, SB_INODE_SIZE = 88, SB_BLOCK_GROUP_NR = 90;
constexpr int SB_FEATURE_COMPAT = 92, SB_FEATURE_INCOMPAT = 96, SB_FEATURE_RO_COMPAT = 100;
constexpr int SB_UUID = 104, SB_VOLUME_NAME = 120;

constexpr uint16_t EXT2_MAGIC = 0xEF53;
constexpr uint32_t ROOT_INO = 2, FIRST_INO = 11;                  // 1..10 зарезервовані, 11 — lost+found
constexpr uint32_t INCOMPAT_FILETYPE = 0x0002;
constexpr uint32_t RO_COMPAT_SPARSE_SUPER = 0x0001, RO_COMPAT_LARGE_FILE = 0x0002;
constexpr uint16_t S_IFDIR = 0x4000, S_IFREG = 0x8000;
constexpr uint8_t FT_REG = 1, FT_DIR = 2;

uint16_t get16(const uint8_t* p, int off) { return uint16_t(p[off] | (p[off + 1] << 8)); }
uint32_t get32(const uint8_t* p, int off) {
    return uint32_t(p[off]) | uint32_t(p[off + 1]) << 8 | uint32_t(p[off + 2]) << 16 | uint32_t(p[off + 3]) << 24;
}
void put16(uint8_t* p, int off, uint16_t v) { p[off] = uint8_t(v); p[off + 1] = uint8_t(v >> 8); }
void put32(uint8_t* p, int off, uint32_t v) { for (int i = 0; i < 4; ++i) p[off + i] = uint8_t(v >> (8 * i)); }

// Резервні копії суперблоку — лише в групах 0, 1 і степенях 3, 5, 7 (sparse_super).
bool is_power(uint32_t n, uint32_t base) {
    while (n > 1 && n % base == 0) n /= base;
    return n == 1;
}
bool has_super(uint32_t g) { return g <= 1 || is_power(g, 3) || is_power(g, 5) || is_power(g, 7); }

struct [[gnu::packed]] DirEntry {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t name_len, file_type;
    char name[];
};

uint16_t entry_size(unsigned name_len) { return uint16_t((8 + name_len + 3) & ~3u); }

int str_len(const char* s) { int n = 0; while (s[n]) ++n; return n; }

uint64_t g_seed = 0;
uint32_t random32() {
    if (!g_seed) { uint32_t lo, hi; asm volatile("rdtsc" : "=a"(lo), "=d"(hi)); g_seed = (uint64_t(hi) << 32 | lo) | 1; }
    g_seed ^= g_seed << 13; g_seed ^= g_seed >> 7; g_seed ^= g_seed << 17;
    return uint32_t(g_seed);
}

} // namespace

// =====================================================================================
// Монтування
// =====================================================================================
Ext2Fs* Ext2Fs::try_mount(BlockDevice* dev) {
    uint8_t sb[1024];
    if (!dev->read(2, 2, sb) || get16(sb, SB_MAGIC) != EXT2_MAGIC) return nullptr;
    // Без журналу (ext3) і без extents тощо (ext4) — інакше могли б зіпсувати.
    if (get32(sb, SB_FEATURE_COMPAT) & 0x0004) return nullptr;              // has_journal
    if (get32(sb, SB_FEATURE_INCOMPAT) & ~INCOMPAT_FILETYPE) return nullptr;
    if (get32(sb, SB_FEATURE_RO_COMPAT) & ~(RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE)) return nullptr;
    const uint32_t log = get32(sb, SB_LOG_BLOCK_SIZE);
    if (log > 2) return nullptr;                                            // 1, 2 або 4 КБ

    auto* fs = new Ext2Fs(dev);
    memcpy(fs->super_, sb, 1024);
    fs->block_size_ = 1024u << log;
    fs->sectors_per_block_ = fs->block_size_ / 512;
    fs->blocks_count_ = get32(sb, SB_BLOCKS_COUNT);
    fs->inodes_count_ = get32(sb, SB_INODES_COUNT);
    fs->blocks_per_group_ = get32(sb, SB_BLOCKS_PER_GROUP);
    fs->inodes_per_group_ = get32(sb, SB_INODES_PER_GROUP);
    fs->first_data_block_ = get32(sb, SB_FIRST_DATA_BLOCK);
    fs->inode_size_ = get32(sb, SB_REV_LEVEL) >= 1 ? get16(sb, SB_INODE_SIZE) : 128;
    fs->group_count_ = (fs->blocks_count_ - fs->first_data_block_ + fs->blocks_per_group_ - 1) / fs->blocks_per_group_;

    for (auto& c : fs->cache_) c.data = new uint8_t[fs->block_size_];

    // Таблиця дескрипторів груп — одразу після суперблоку.
    fs->groups_ = new GroupDesc[fs->group_count_];
    const uint32_t per_block = fs->block_size_ / sizeof(GroupDesc);
    for (uint32_t g = 0; g < fs->group_count_; g += per_block) {
        const uint8_t* b = fs->block(fs->first_data_block_ + 1 + g / per_block);
        if (!b) { delete fs; return nullptr; }
        const uint32_t n = fs->group_count_ - g < per_block ? fs->group_count_ - g : per_block;
        memcpy(&fs->groups_[g], b, n * sizeof(GroupDesc));
    }
    return fs;
}

// =====================================================================================
// Кеш блоків: читаємо/пишемо через нього, на диск — у sync() або при витісненні.
// =====================================================================================
bool Ext2Fs::flush_entry(int i) {
    CacheEntry& c = cache_[i];
    if (!c.valid || !c.dirty) return true;
    c.dirty = false;
    return dev_->write(uint64_t(c.block) * sectors_per_block_, sectors_per_block_, c.data);
}

uint8_t* Ext2Fs::block(uint32_t n, bool load) {
    int victim = 0;
    for (int i = 0; i < kCache; ++i) {
        if (cache_[i].valid && cache_[i].block == n) { cache_[i].stamp = ++clock_; return cache_[i].data; }
        if (!cache_[i].valid) victim = i;
        else if (cache_[victim].valid && cache_[i].stamp < cache_[victim].stamp) victim = i;
    }
    flush_entry(victim);
    CacheEntry& c = cache_[victim];
    c.valid = false;
    if (load) {
        if (!dev_->read(uint64_t(n) * sectors_per_block_, sectors_per_block_, c.data)) return nullptr;
    } else {
        memset(c.data, 0, block_size_);
    }
    c.block = n;
    c.valid = true;
    c.dirty = false;
    c.stamp = ++clock_;
    return c.data;
}

void Ext2Fs::forget(uint32_t first, uint32_t count) {
    for (auto& c : cache_) if (c.valid && c.block >= first && c.block - first < count) c.valid = c.dirty = false;
}

void Ext2Fs::dirty(uint32_t n) {
    for (auto& c : cache_) if (c.valid && c.block == n) { c.dirty = true; return; }
}

void Ext2Fs::sync() {
    ReLockGuard guard(lock_);
    if (meta_dirty_) {
        // Суперблок (байти 1024..2047 від початку ФС) і таблиця груп.
        put32(super_, SB_WTIME, rtc::unix_time());
        const uint32_t sb_block = 1024 / block_size_, sb_off = 1024 % block_size_;
        uint8_t* b = block(sb_block);
        if (b) { memcpy(b + sb_off, super_, 1024); dirty(sb_block); }
        const uint32_t per_block = block_size_ / sizeof(GroupDesc);
        for (uint32_t g = 0; g < group_count_; g += per_block) {
            const uint32_t bn = first_data_block_ + 1 + g / per_block;
            uint8_t* gb = block(bn);
            if (!gb) continue;
            const uint32_t n = group_count_ - g < per_block ? group_count_ - g : per_block;
            memcpy(gb, &groups_[g], n * sizeof(GroupDesc));
            dirty(bn);
        }
        meta_dirty_ = false;
    }
    for (int i = 0; i < kCache; ++i) flush_entry(i);
    dev_->flush();
}

uint64_t Ext2Fs::free_bytes() const { return uint64_t(get32(super_, SB_FREE_BLOCKS)) * block_size_; }
uint64_t Ext2Fs::total_bytes() const { return uint64_t(blocks_count_) * block_size_; }

// =====================================================================================
// Inode
// =====================================================================================
bool Ext2Fs::read_inode(uint32_t ino, Inode& out) {
    if (!ino || ino > inodes_count_) return false;
    const uint32_t g = (ino - 1) / inodes_per_group_, idx = (ino - 1) % inodes_per_group_;
    const uint64_t byte = uint64_t(idx) * inode_size_;
    const uint8_t* b = block(groups_[g].inode_table + uint32_t(byte / block_size_));
    if (!b) return false;
    memcpy(&out, b + byte % block_size_, sizeof(Inode));
    return true;
}

bool Ext2Fs::write_inode(uint32_t ino, const Inode& in) {
    if (!ino || ino > inodes_count_) return false;
    const uint32_t g = (ino - 1) / inodes_per_group_, idx = (ino - 1) % inodes_per_group_;
    const uint64_t byte = uint64_t(idx) * inode_size_;
    const uint32_t bn = groups_[g].inode_table + uint32_t(byte / block_size_);
    uint8_t* b = block(bn);
    if (!b) return false;
    memcpy(b + byte % block_size_, &in, sizeof(Inode));
    dirty(bn);
    return true;
}

uint32_t Ext2Fs::alloc_inode(uint32_t near_group, bool dir) {
    for (uint32_t i = 0; i < group_count_; ++i) {
        const uint32_t g = (near_group + i) % group_count_;
        if (!groups_[g].free_inodes) continue;
        uint8_t* bm = block(groups_[g].inode_bitmap);
        if (!bm) return 0;
        for (uint32_t bit = 0; bit < inodes_per_group_; ++bit) {
            const uint32_t ino = g * inodes_per_group_ + bit + 1;
            if (ino < FIRST_INO + 1 && g == 0 && ino <= FIRST_INO) continue; // зарезервовані
            if (bm[bit / 8] & (1u << (bit % 8))) continue;
            bm[bit / 8] |= uint8_t(1u << (bit % 8));
            dirty(groups_[g].inode_bitmap);
            --groups_[g].free_inodes;
            if (dir) ++groups_[g].used_dirs;
            put32(super_, SB_FREE_INODES, get32(super_, SB_FREE_INODES) - 1);
            meta_dirty_ = true;
            return ino;
        }
    }
    return 0;
}

void Ext2Fs::free_inode(uint32_t ino, bool dir) {
    const uint32_t g = (ino - 1) / inodes_per_group_, bit = (ino - 1) % inodes_per_group_;
    uint8_t* bm = block(groups_[g].inode_bitmap);
    if (!bm || !(bm[bit / 8] & (1u << (bit % 8)))) return;
    bm[bit / 8] &= uint8_t(~(1u << (bit % 8)));
    dirty(groups_[g].inode_bitmap);
    ++groups_[g].free_inodes;
    if (dir) --groups_[g].used_dirs;
    put32(super_, SB_FREE_INODES, get32(super_, SB_FREE_INODES) + 1);
    meta_dirty_ = true;
}

// =====================================================================================
// Блоки даних
// =====================================================================================
uint32_t Ext2Fs::alloc_block(uint32_t near_group, bool raw) {
    for (uint32_t i = 0; i < group_count_; ++i) {
        const uint32_t g = (near_group + i) % group_count_;
        if (!groups_[g].free_blocks) continue;
        uint8_t* bm = block(groups_[g].block_bitmap);
        if (!bm) return 0;
        const uint32_t in_group = (g + 1 == group_count_) ? blocks_count_ - first_data_block_ - g * blocks_per_group_ : blocks_per_group_;
        for (uint32_t byte = 0; byte < (in_group + 7) / 8; ++byte) {
            if (bm[byte] == 0xFF) continue;
            for (uint32_t bit = byte * 8; bit < byte * 8 + 8 && bit < in_group; ++bit) {
                if (bm[bit / 8] & (1u << (bit % 8))) continue;
                bm[bit / 8] |= uint8_t(1u << (bit % 8));
                dirty(groups_[g].block_bitmap);
                --groups_[g].free_blocks;
                put32(super_, SB_FREE_BLOCKS, get32(super_, SB_FREE_BLOCKS) - 1);
                meta_dirty_ = true;
                const uint32_t b = first_data_block_ + g * blocks_per_group_ + bit;
                if (raw) { forget(b, 1); return b; }
                // Новий блок — нулі. Читати з диска не треба, але якщо він ще в кеші
                // зі старим вмістом (щойно звільнений), обов'язково обнулити.
                uint8_t* nb = block(b, false);
                if (nb) memset(nb, 0, block_size_);
                dirty(b);
                return b;
            }
        }
    }
    return 0;
}

void Ext2Fs::free_block(uint32_t b) {
    if (b < first_data_block_ || b >= blocks_count_) return;
    const uint32_t g = (b - first_data_block_) / blocks_per_group_, bit = (b - first_data_block_) % blocks_per_group_;
    uint8_t* bm = block(groups_[g].block_bitmap);
    if (!bm || !(bm[bit / 8] & (1u << (bit % 8)))) return;
    bm[bit / 8] &= uint8_t(~(1u << (bit % 8)));
    dirty(groups_[g].block_bitmap);
    ++groups_[g].free_blocks;
    put32(super_, SB_FREE_BLOCKS, get32(super_, SB_FREE_BLOCKS) + 1);
    meta_dirty_ = true;
}

// Номер блоку диска для index-го блоку файлу (з виділенням, якщо allocate).
uint32_t Ext2Fs::file_block(Inode& ino, uint32_t index, bool allocate, uint32_t near_group, bool raw) {
    const uint32_t per = block_size_ / 4;
    auto get_or_alloc = [&](uint32_t& slot, bool data = false) -> uint32_t {
        if (!slot && allocate) {
            slot = alloc_block(near_group, data && raw);
            if (slot) ino.blocks += sectors_per_block_;
        }
        return slot;
    };
    auto slot_in = [&](uint32_t table, uint32_t i, bool data = false) -> uint32_t {   // запис у блоці-таблиці
        uint8_t* t = block(table);
        if (!t) return 0;
        uint32_t v = get32(t, int(i * 4));
        if (!v && allocate) {
            v = alloc_block(near_group, data && raw);
            if (!v) return 0;
            ino.blocks += sectors_per_block_;
            t = block(table);                       // кеш міг витіснити — беремо знову
            put32(t, int(i * 4), v);
            dirty(table);
        }
        return v;
    };

    if (index < 12) return get_or_alloc(ino.block[index], true);
    index -= 12;
    if (index < per) {
        const uint32_t ind = get_or_alloc(ino.block[12]);
        return ind ? slot_in(ind, index, true) : 0;
    }
    index -= per;
    if (index < per * per) {
        const uint32_t dind = get_or_alloc(ino.block[13]);
        if (!dind) return 0;
        const uint32_t ind = slot_in(dind, index / per);
        return ind ? slot_in(ind, index % per, true) : 0;
    }
    return 0; // потрійно непрямі блоки не потрібні: файли до ~4 ГБ
}

void Ext2Fs::free_all_blocks(Inode& ino) {
    const uint32_t per = block_size_ / 4;
    for (int i = 0; i < 12; ++i) if (ino.block[i]) free_block(ino.block[i]);
    auto free_table = [&](uint32_t table, int depth, auto& self) -> void {
        if (!table) return;
        for (uint32_t i = 0; i < per; ++i) {
            const uint8_t* t = block(table);
            if (!t) break;
            const uint32_t v = get32(t, int(i * 4));
            if (!v) continue;
            if (depth > 1) self(v, depth - 1, self); else free_block(v);
        }
        free_block(table);
    };
    free_table(ino.block[12], 1, free_table);
    free_table(ino.block[13], 2, free_table);
    free_table(ino.block[14], 3, free_table);
    for (auto& b : ino.block) b = 0;
    ino.blocks = 0;
    ino.size = 0;
}

// =====================================================================================
// Теки
// =====================================================================================
template <typename Fn>
bool Ext2Fs::for_each_dirent(uint32_t dir, Fn fn) {
    Inode d;
    if (!read_inode(dir, d) || !(d.mode & S_IFDIR)) return false;
    const uint32_t nblocks = (d.size + block_size_ - 1) / block_size_;
    for (uint32_t i = 0; i < nblocks; ++i) {
        const uint32_t bn = file_block(d, i, false, 0);
        if (!bn) continue;
        for (uint32_t off = 0; off < block_size_;) {
            uint8_t* b = block(bn);
            if (!b) return false;
            auto* e = reinterpret_cast<DirEntry*>(b + off);
            if (e->rec_len < 8 || off + e->rec_len > block_size_) break; // пошкоджений запис
            const uint16_t rec = e->rec_len;
            if (!fn(bn, off, e)) return true;
            off += rec;
        }
    }
    return true;
}

uint32_t Ext2Fs::find_in_dir(uint32_t dir, const char* name, int len) {
    uint32_t found = 0;
    for_each_dirent(dir, [&](uint32_t, uint32_t, DirEntry* e) {
        if (e->inode && e->name_len == len && memcmp(e->name, name, size_t(len)) == 0) { found = e->inode; return false; }
        return true;
    });
    return found;
}

uint32_t Ext2Fs::lookup(const char* path) {
    uint32_t cur = ROOT_INO;
    while (*path) {
        const char* start = path;
        while (*path && *path != '/') ++path;
        const int len = int(path - start);
        while (*path == '/') ++path;
        if (len == 0) continue;
        cur = find_in_dir(cur, start, len);
        if (!cur) return 0;
    }
    return cur;
}

bool Ext2Fs::split_parent(const char* path, uint32_t& parent, const char*& leaf) {
    const char* last = nullptr;
    for (const char* p = path; *p; ++p) if (*p == '/') last = p;
    if (!last) { parent = ROOT_INO; leaf = path; }
    else {
        char dir[vfs::kMaxPath];
        int n = int(last - path);
        if (n >= vfs::kMaxPath) return false;
        memcpy(dir, path, size_t(n));
        dir[n] = '\0';
        parent = lookup(dir);
        leaf = last + 1;
    }
    const int len = str_len(leaf);
    return parent && len > 0 && len <= 255;
}

bool Ext2Fs::add_entry(uint32_t dir, const char* name, uint32_t ino, uint8_t type) {
    const int len = str_len(name);
    const uint16_t need = entry_size(unsigned(len));
    bool done = false;

    // 1. Шукаємо запис із достатнім "хвостом" вільного місця і ділимо його.
    for_each_dirent(dir, [&](uint32_t bn, uint32_t off, DirEntry* e) {
        const uint16_t used = e->inode ? entry_size(e->name_len) : 0;
        if (e->rec_len - used < need) return true;
        uint8_t* b = block(bn);
        DirEntry* target = e;
        if (e->inode) {
            target = reinterpret_cast<DirEntry*>(b + off + used);
            target->rec_len = uint16_t(e->rec_len - used);
            e->rec_len = used;
        }
        target->inode = ino;
        target->name_len = uint8_t(len);
        target->file_type = type;
        memcpy(target->name, name, size_t(len));
        dirty(bn);
        done = true;
        return false;
    });
    if (done) return true;

    // 2. Місця немає — новий блок теки.
    Inode d;
    if (!read_inode(dir, d)) return false;
    const uint32_t bn = file_block(d, d.size / block_size_, true, group_of_inode(dir));
    if (!bn) return false;
    uint8_t* b = block(bn);
    auto* e = reinterpret_cast<DirEntry*>(b);
    e->inode = ino;
    e->rec_len = uint16_t(block_size_);
    e->name_len = uint8_t(len);
    e->file_type = type;
    memcpy(e->name, name, size_t(len));
    dirty(bn);
    d.size += block_size_;
    d.mtime = d.ctime = rtc::unix_time();
    return write_inode(dir, d);
}

bool Ext2Fs::remove_entry(uint32_t dir, const char* name) {
    const int len = str_len(name);
    bool done = false;
    uint32_t prev_off = 0, prev_block = 0;
    bool have_prev = false;
    for_each_dirent(dir, [&](uint32_t bn, uint32_t off, DirEntry* e) {
        if (bn != prev_block) have_prev = false;       // новий блок теки
        if (e->inode && e->name_len == len && memcmp(e->name, name, size_t(len)) == 0) {
            uint8_t* b = block(bn);
            if (have_prev) {                            // приєднати місце до попереднього запису
                auto* p = reinterpret_cast<DirEntry*>(b + prev_off);
                p->rec_len = uint16_t(p->rec_len + e->rec_len);
            } else {
                e->inode = 0;                           // перший у блоці — просто позначити порожнім
            }
            dirty(bn);
            done = true;
            return false;
        }
        prev_off = off; prev_block = bn; have_prev = true;
        return true;
    });
    return done;
}

// =====================================================================================
// Операції VFS
// =====================================================================================
bool Ext2Fs::stat(const char* path, vfs::Entry& out) {
    ReLockGuard guard(lock_);
    const uint32_t ino = lookup(path);
    Inode in;
    if (!ino || !read_inode(ino, in)) return false;
    out = {};
    const char* name = path;
    for (const char* p = path; *p; ++p) if (*p == '/') name = p + 1;
    for (int i = 0; name[i] && i < vfs::kMaxName - 1; ++i) out.name[i] = name[i];
    out.is_dir = in.mode & S_IFDIR;
    out.size = in.size;
    out.mtime = in.mtime;
    return true;
}

bool Ext2Fs::list(const char* path, vfs::ListFn fn, void* ctx) {
    ReLockGuard guard(lock_);
    const uint32_t dir = lookup(path);
    if (!dir) return false;
    return for_each_dirent(dir, [&](uint32_t, uint32_t, DirEntry* e) {
        if (!e->inode) return true;
        if ((e->name_len == 1 && e->name[0] == '.') || (e->name_len == 2 && e->name[0] == '.' && e->name[1] == '.')) return true;
        vfs::Entry v{};
        const int n = e->name_len < vfs::kMaxName - 1 ? e->name_len : vfs::kMaxName - 1;
        memcpy(v.name, e->name, size_t(n));
        const uint32_t child = e->inode;
        Inode ci;
        if (read_inode(child, ci)) { v.is_dir = ci.mode & S_IFDIR; v.size = ci.size; v.mtime = ci.mtime; }
        fn(v, ctx);
        return true;
    });
}

int64_t Ext2Fs::read(const char* path, uint64_t offset, void* buf, uint64_t len) {
    ReLockGuard guard(lock_);
    const uint32_t ino = lookup(path);
    Inode in;
    if (!ino || !read_inode(ino, in) || (in.mode & S_IFDIR)) return -1;
    if (offset >= in.size) return 0;
    if (len > in.size - offset) len = in.size - offset;
    auto* out = static_cast<uint8_t*>(buf);
    uint64_t done = 0;
    while (done < len) {
        const uint64_t pos = offset + done;
        const uint32_t in_block = uint32_t(pos % block_size_);
        uint64_t n = block_size_ - in_block;
        if (n > len - done) n = len - done;
        const uint32_t bn = file_block(in, uint32_t(pos / block_size_), false, 0);
        if (bn) {
            const uint8_t* b = block(bn);
            if (!b) return -1;
            memcpy(out + done, b + in_block, n);
        } else {
            memset(out + done, 0, n);                  // "дірка" у файлі читається як нулі
        }
        done += n;
    }
    return int64_t(done);
}

bool Ext2Fs::create(const char* path) {
    ReLockGuard guard(lock_);
    if (lookup(path)) return true;                      // вже існує
    uint32_t parent;
    const char* leaf;
    if (!split_parent(path, parent, leaf)) return false;
    const uint32_t ino = alloc_inode(group_of_inode(parent), false);
    if (!ino) return false;
    Inode in{};
    const uint32_t now = rtc::unix_time();
    in.mode = S_IFREG | 0644;
    in.links = 1;
    in.atime = in.ctime = in.mtime = now;
    if (!write_inode(ino, in) || !add_entry(parent, leaf, ino, FT_REG)) return false;
    return true;
}

bool Ext2Fs::mkdir(const char* path) {
    ReLockGuard guard(lock_);
    if (lookup(path)) return false;
    uint32_t parent;
    const char* leaf;
    if (!split_parent(path, parent, leaf)) return false;
    const uint32_t ino = alloc_inode(group_of_inode(parent), true);
    if (!ino) return false;

    Inode in{};
    const uint32_t now = rtc::unix_time();
    in.mode = S_IFDIR | 0755;
    in.links = 2;                                       // "." і запис у батьківській теці
    in.atime = in.ctime = in.mtime = now;
    const uint32_t bn = file_block(in, 0, true, group_of_inode(ino));
    if (!bn) return false;
    uint8_t* b = block(bn);
    auto* dot = reinterpret_cast<DirEntry*>(b);
    *dot = {ino, 12, 1, FT_DIR};
    dot->name[0] = '.';
    auto* dotdot = reinterpret_cast<DirEntry*>(b + 12);
    *dotdot = {parent, uint16_t(block_size_ - 12), 2, FT_DIR};
    dotdot->name[0] = '.'; dotdot->name[1] = '.';
    dirty(bn);
    in.size = block_size_;
    if (!write_inode(ino, in) || !add_entry(parent, leaf, ino, FT_DIR)) return false;

    Inode p;                                            // ".." нової теки — ще одне посилання на батька
    if (!read_inode(parent, p)) return false;
    ++p.links;
    return write_inode(parent, p);
}

int64_t Ext2Fs::write(const char* path, uint64_t offset, const void* buf, uint64_t len) {
    ReLockGuard guard(lock_);
    const uint32_t ino = lookup(path);
    Inode in;
    if (!ino || !read_inode(ino, in) || (in.mode & S_IFDIR)) return -1;
    const auto* src = static_cast<const uint8_t*>(buf);
    uint64_t done = 0;
    while (done < len) {
        const uint64_t pos = offset + done;
        const uint32_t in_block = uint32_t(pos % block_size_);
        // Цілі блоки — повз кеш, одним записом на всю неперервну ділянку диска (відео, знімки):
        // інакше кожні 4 КБ були б окремою командою диску.
        if (!in_block && len - done >= block_size_) {
            const uint32_t group = group_of_inode(ino), index = uint32_t(pos / block_size_);
            const uint64_t want = (len - done) / block_size_;
            const uint32_t first = file_block(in, index, true, group, true);
            if (!first) break;                              // диск заповнений
            uint32_t run = 1;
            while (run < want && run < 256 && file_block(in, index + run, true, group, true) == first + run) ++run;
            forget(first, run);
            if (!dev_->write(uint64_t(first) * sectors_per_block_, run * sectors_per_block_, src + done)) break;
            done += uint64_t(run) * block_size_;
            continue;
        }
        uint64_t n = block_size_ - in_block;
        if (n > len - done) n = len - done;
        const uint32_t bn = file_block(in, uint32_t(pos / block_size_), true, group_of_inode(ino));
        if (!bn) break;                                 // диск заповнений
        uint8_t* b = block(bn);
        if (!b) break;
        memcpy(b + in_block, src + done, n);
        dirty(bn);
        done += n;
    }
    if (offset + done > in.size) in.size = uint32_t(offset + done);
    in.mtime = in.ctime = rtc::unix_time();
    write_inode(ino, in);
    return done || !len ? int64_t(done) : -1;
}

bool Ext2Fs::truncate(const char* path) {
    ReLockGuard guard(lock_);
    const uint32_t ino = lookup(path);
    Inode in;
    if (!ino || !read_inode(ino, in) || (in.mode & S_IFDIR)) return false;
    free_all_blocks(in);
    in.mtime = in.ctime = rtc::unix_time();
    return write_inode(ino, in);
}

bool Ext2Fs::remove(const char* path) {
    ReLockGuard guard(lock_);
    uint32_t parent;
    const char* leaf;
    if (!split_parent(path, parent, leaf)) return false;
    const uint32_t ino = find_in_dir(parent, leaf, str_len(leaf));
    Inode in;
    if (!ino || ino < FIRST_INO || !read_inode(ino, in)) return false;   // службові inode не чіпаємо
    const bool dir = in.mode & S_IFDIR;
    if (dir) {
        bool empty = true;
        for_each_dirent(ino, [&](uint32_t, uint32_t, DirEntry* e) {
            if (!e->inode) return true;
            if ((e->name_len == 1 && e->name[0] == '.') || (e->name_len == 2 && e->name[0] == '.' && e->name[1] == '.')) return true;
            empty = false;
            return false;
        });
        if (!empty) return false;
    }
    if (!remove_entry(parent, leaf)) return false;
    free_all_blocks(in);
    in.links = 0;
    in.dtime = rtc::unix_time();
    write_inode(ino, in);
    free_inode(ino, dir);
    if (dir) {
        Inode p;
        if (read_inode(parent, p)) { --p.links; write_inode(parent, p); }
    }
    return true;
}

// Перейменувати або перенести в іншу теку того самого диска: новий запис + прибрати старий.
// Дані не копіюються — inode той самий.
bool Ext2Fs::rename(const char* from, const char* to) {
    ReLockGuard guard(lock_);
    const uint32_t ino = lookup(from);
    if (!ino || ino < FIRST_INO || lookup(to)) return false;          // ціль уже існує — не затираємо
    const int fl = str_len(from);
    if (str_len(to) > fl && memcmp(to, from, size_t(fl)) == 0 && to[fl] == '/') return false;   // теку — у саму себе
    uint32_t op, np;
    const char *ol, *nl;
    if (!split_parent(from, op, ol) || !split_parent(to, np, nl)) return false;
    Inode in;
    if (!read_inode(ino, in)) return false;
    const bool dir = in.mode & S_IFDIR;
    if (!add_entry(np, nl, ino, dir ? FT_DIR : FT_REG)) return false;
    if (!remove_entry(op, ol)) { remove_entry(np, nl); return false; }
    in.ctime = rtc::unix_time();
    write_inode(ino, in);
    if (dir && op != np) {                                             // ".." тепер показує на нову теку
        for_each_dirent(ino, [&](uint32_t bn, uint32_t, DirEntry* e) {
            if (e->name_len == 2 && e->name[0] == '.' && e->name[1] == '.') { e->inode = np; dirty(bn); return false; }
            return true;
        });
        Inode p;
        if (read_inode(op, p)) { --p.links; write_inode(op, p); }
        if (read_inode(np, p)) { ++p.links; write_inode(np, p); }
    }
    return true;
}

// =====================================================================================
// Форматування (аналог mke2fs)
// =====================================================================================
bool Ext2Fs::format(BlockDevice* dev, const char* label, void (*progress)(unsigned)) {
    constexpr uint32_t B = 4096, SPB = B / 512;
    constexpr uint32_t BPG = B * 8;                     // блоків у групі: стільки бітів у бітовій карті
    constexpr uint32_t IPG = 2048;                      // inode на групу (≈ 1 на 64 КБ)
    constexpr uint32_t ITABLE = IPG * 128 / B;          // блоків таблиці inode
    if (dev->sector_count() / SPB > 0xFFFFFFFFull) return false; // > 16 ТБ — не для ext2

    uint32_t blocks = uint32_t(dev->sector_count() / SPB);
    uint32_t groups = (blocks + BPG - 1) / BPG;
    const uint32_t gdt_blocks = (groups * 32 + B - 1) / B;
    // Остання група має вмістити хоча б службові структури + трохи даних — інакше відкидаємо її.
    const uint32_t last = blocks - (groups - 1) * BPG;
    if (groups > 1 && last < 1 + gdt_blocks + 2 + ITABLE + 64) { --groups; blocks = groups * BPG; }
    if (blocks < 1024) return false;

    auto* buf = new uint8_t[64 * 1024]();              // нулі для очищення таблиць inode
    auto* bm = new uint8_t[B];
    auto* gdt = new GroupDesc[groups]();
    uint32_t free_blocks_total = 0;

    for (uint32_t g = 0; g < groups; ++g) {
        const uint32_t start = g * BPG;
        const uint32_t in_group = g + 1 == groups ? blocks - start : BPG;
        uint32_t meta = has_super(g) ? 1 + gdt_blocks : 0;
        gdt[g].block_bitmap = start + meta;
        gdt[g].inode_bitmap = start + meta + 1;
        gdt[g].inode_table = start + meta + 2;
        meta += 2 + ITABLE;
        uint32_t used = meta;
        if (g == 0) used += 2;                          // корінь і lost+found

        // Бітова карта блоків: службові блоки зайняті + "хвіст" за межею групи теж позначений.
        memset(bm, 0, B);
        for (uint32_t i = 0; i < used; ++i) bm[i / 8] |= uint8_t(1u << (i % 8));
        for (uint32_t i = in_group; i < BPG; ++i) bm[i / 8] |= uint8_t(1u << (i % 8));
        if (!dev->write(uint64_t(gdt[g].block_bitmap) * SPB, SPB, bm)) return false;

        // Бітова карта inode: у групі 0 зайняті 1..11; біти понад IPG — "хвіст".
        memset(bm, 0, B);
        if (g == 0) for (uint32_t i = 0; i < FIRST_INO; ++i) bm[i / 8] |= uint8_t(1u << (i % 8));
        for (uint32_t i = IPG; i < B * 8; ++i) bm[i / 8] |= uint8_t(1u << (i % 8));
        if (!dev->write(uint64_t(gdt[g].inode_bitmap) * SPB, SPB, bm)) return false;

        // Таблиця inode — нулями (e2fsck перевіряє кожен inode).
        for (uint32_t b = 0; b < ITABLE; b += 16)
            if (!dev->write(uint64_t(gdt[g].inode_table + b) * SPB, SPB * 16, buf)) return false;

        gdt[g].free_blocks = uint16_t(in_group - used);
        gdt[g].free_inodes = uint16_t(g == 0 ? IPG - FIRST_INO : IPG);
        gdt[g].used_dirs = uint16_t(g == 0 ? 2 : 0);
        free_blocks_total += in_group - used;
        if (progress && (g % 16 == 0 || g + 1 == groups)) progress((g + 1) * 100 / groups);
    }

    // Суперблок.
    uint8_t sb[1024] = {};
    const uint32_t now = rtc::unix_time();
    put32(sb, SB_INODES_COUNT, groups * IPG);
    put32(sb, SB_BLOCKS_COUNT, blocks);
    put32(sb, SB_R_BLOCKS, 0);
    put32(sb, SB_FREE_BLOCKS, free_blocks_total);
    put32(sb, SB_FREE_INODES, groups * IPG - FIRST_INO);
    put32(sb, SB_FIRST_DATA_BLOCK, 0);
    put32(sb, SB_LOG_BLOCK_SIZE, 2);                    // 1024 << 2 = 4096
    put32(sb, SB_LOG_FRAG_SIZE, 2);
    put32(sb, SB_BLOCKS_PER_GROUP, BPG);
    put32(sb, SB_FRAGS_PER_GROUP, BPG);
    put32(sb, SB_INODES_PER_GROUP, IPG);
    put32(sb, SB_WTIME, now);
    put16(sb, SB_MAX_MNT_COUNT, 0xFFFF);
    put16(sb, SB_MAGIC, EXT2_MAGIC);
    put16(sb, SB_STATE, 1);                             // чисто відмонтовано
    put16(sb, SB_ERRORS, 1);                            // при помилці — продовжувати
    put32(sb, SB_LASTCHECK, now);
    put32(sb, SB_CREATOR_OS, 0);
    put32(sb, SB_REV_LEVEL, 1);
    put32(sb, SB_FIRST_INO, FIRST_INO);
    put16(sb, SB_INODE_SIZE, 128);
    put32(sb, SB_FEATURE_INCOMPAT, INCOMPAT_FILETYPE);
    put32(sb, SB_FEATURE_RO_COMPAT, RO_COMPAT_SPARSE_SUPER);
    for (int i = 0; i < 16; i += 4) put32(sb, SB_UUID + i, random32());
    sb[SB_UUID + 6] = uint8_t((sb[SB_UUID + 6] & 0x0F) | 0x40);   // UUID версії 4
    sb[SB_UUID + 8] = uint8_t((sb[SB_UUID + 8] & 0x3F) | 0x80);
    for (int i = 0; i < 15 && label[i]; ++i) sb[SB_VOLUME_NAME + i] = uint8_t(label[i]);

    // Корінь (inode 2) і lost+found (inode 11) — перші два блоки даних групи 0.
    const uint32_t root_block = gdt[0].inode_table + ITABLE;
    const uint32_t lf_block = root_block + 1;
    auto make_dir_block = [&](uint32_t self, uint32_t parent, bool with_lf) {
        memset(bm, 0, B);
        auto* e = reinterpret_cast<DirEntry*>(bm);
        *e = {self, 12, 1, FT_DIR}; e->name[0] = '.';
        e = reinterpret_cast<DirEntry*>(bm + 12);
        *e = {parent, uint16_t(with_lf ? 12 : B - 12), 2, FT_DIR}; e->name[0] = '.'; e->name[1] = '.';
        if (with_lf) {
            e = reinterpret_cast<DirEntry*>(bm + 24);
            *e = {FIRST_INO, uint16_t(B - 24), 10, FT_DIR};
            memcpy(e->name, "lost+found", 10);
        }
    };
    make_dir_block(ROOT_INO, ROOT_INO, true);
    if (!dev->write(uint64_t(root_block) * SPB, SPB, bm)) return false;
    make_dir_block(FIRST_INO, ROOT_INO, false);
    if (!dev->write(uint64_t(lf_block) * SPB, SPB, bm)) return false;

    auto write_inode_raw = [&](uint32_t ino, const Inode& in) {
        uint8_t* blk = buf + 32 * 1024;                 // друга половина буфера як робоча
        const uint64_t byte = uint64_t(ino - 1) * 128;
        const uint64_t lba = uint64_t(gdt[0].inode_table + byte / B) * SPB;
        if (!dev->read(lba, SPB, blk)) return false;
        memcpy(blk + byte % B, &in, sizeof(Inode));
        return dev->write(lba, SPB, blk);
    };
    Inode root{};
    root.mode = S_IFDIR | 0755;
    root.links = 3;                                     // ".", ".." і ".." у lost+found
    root.size = B;
    root.blocks = SPB;
    root.atime = root.ctime = root.mtime = now;
    root.block[0] = root_block;
    if (!write_inode_raw(ROOT_INO, root)) return false;
    Inode lf = root;
    lf.mode = S_IFDIR | 0700;
    lf.links = 2;
    lf.block[0] = lf_block;
    if (!write_inode_raw(FIRST_INO, lf)) return false;

    // Суперблок і таблиця груп — у групу 0 та резервні групи.
    memset(buf, 0, 64 * 1024);
    for (uint32_t g = 0; g < groups; ++g) {
        if (!has_super(g)) continue;
        put16(sb, SB_BLOCK_GROUP_NR, uint16_t(g));
        uint8_t* first = buf;
        memset(first, 0, B);
        memcpy(first + (g == 0 ? 1024 : 0), sb, 1024);  // у групі 0 перші 1024 байти — завантажувальна область
        if (!dev->write(uint64_t(g) * BPG * SPB, SPB, first)) return false;
        for (uint32_t i = 0; i < gdt_blocks; ++i) {
            memset(bm, 0, B);
            const uint32_t from = i * (B / 32);
            const uint32_t n = groups - from < B / 32 ? groups - from : B / 32;
            memcpy(bm, &gdt[from], n * 32);
            if (!dev->write(uint64_t(g * BPG + 1 + i) * SPB, SPB, bm)) return false;
        }
    }
    dev->flush();
    delete[] buf;
    delete[] bm;
    delete[] gdt;
    return true;
}
