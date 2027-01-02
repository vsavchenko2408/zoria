#include "vfs.hpp"

namespace vfs {

namespace {

struct Mount {
    char name[16];
    FileSystem* fs;
};
constexpr int kMaxMounts = 16;
Mount g_mounts[kMaxMounts];
int g_mount_count = 0;

bool same(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

// "/initrd/docs/a.txt" -> файлова система "initrd", шлях усередині "docs/a.txt".
// Для "/" повертає nullptr і rest = "" (корінь — список точок монтування).
FileSystem* split(const char* path, const char*& rest) {
    if (*path == '/') ++path;
    char first[16];
    int i = 0;
    while (path[i] && path[i] != '/' && i < 15) { first[i] = path[i]; ++i; }
    first[i] = '\0';
    rest = path + i;
    if (*rest == '/') ++rest;
    if (i == 0) return nullptr;
    for (int m = 0; m < g_mount_count; ++m)
        if (same(g_mounts[m].name, first)) return g_mounts[m].fs;
    rest = nullptr; // такої точки монтування немає
    return nullptr;
}

} // namespace

bool equals_nocase(const char* a, const char* b) {
    auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; };
    while (*a && lower(*a) == lower(*b)) { ++a; ++b; }
    return lower(*a) == lower(*b);
}

void mount(const char* name, FileSystem* fs) {
    if (g_mount_count >= kMaxMounts) return;
    Mount& m = g_mounts[g_mount_count++];
    int i = 0;
    for (; name[i] && i < 15; ++i) m.name[i] = name[i];
    m.name[i] = '\0';
    m.fs = fs;
}

void unmount_prefix(const char* prefix) {
    int w = 0;
    for (int m = 0; m < g_mount_count; ++m) {
        const char* a = g_mounts[m].name;
        const char* p = prefix;
        while (*p && *a == *p) { ++a; ++p; }
        if (*p == '\0') continue;            // збігається — прибираємо (об'єкт ФС знищує власник)
        g_mounts[w++] = g_mounts[m];
    }
    g_mount_count = w;
}

int mount_count() { return g_mount_count; }
const char* mount_name(int i) { return g_mounts[i].name; }
FileSystem* mount_fs(int i) { return g_mounts[i].fs; }

bool stat(const char* path, Entry& out) {
    const char* rest;
    FileSystem* fs = split(path, rest);
    if (!fs) {
        if (!rest) return false;
        out = {{'/', 0}, true, 0};
        return true;
    }
    return fs->stat(rest, out);
}

bool list(const char* path, ListFn fn, void* ctx) {
    const char* rest;
    FileSystem* fs = split(path, rest);
    if (fs) return fs->list(rest, fn, ctx);
    if (!rest) return false;
    for (int m = 0; m < g_mount_count; ++m) {   // корінь: показуємо точки монтування
        Entry e{};
        for (int i = 0; i < 15 && g_mounts[m].name[i]; ++i) e.name[i] = g_mounts[m].name[i];
        e.is_dir = true;
        fn(e, ctx);
    }
    return true;
}

int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len) {
    const char* rest;
    FileSystem* fs = split(path, rest);
    return fs ? fs->read(rest, offset, buf, len) : -1;
}

void resolve(const char* cwd, const char* input, char out[kMaxPath]) {
    // Розбиваємо на компоненти і обробляємо "." та "..".
    char tmp[kMaxPath * 2];
    int n = 0;
    if (input[0] != '/') {
        for (const char* p = cwd; *p && n < kMaxPath; ++p) tmp[n++] = *p;
        tmp[n++] = '/';
    }
    for (const char* p = input; *p && n < kMaxPath * 2 - 1; ++p) tmp[n++] = *p;
    tmp[n] = '\0';

    const char* parts[32];
    int lens[32];
    int count = 0;
    for (const char* p = tmp; *p;) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') ++p;
        const int len = int(p - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') { if (count) --count; continue; }
        if (count < 32) { parts[count] = start; lens[count] = len; ++count; }
    }

    int o = 0;
    for (int i = 0; i < count && o < kMaxPath - 2; ++i) {
        out[o++] = '/';
        for (int k = 0; k < lens[i] && o < kMaxPath - 1; ++k) out[o++] = parts[i][k];
    }
    if (o == 0) out[o++] = '/';
    out[o] = '\0';
}

namespace {
template <typename R, typename Fn>
R on_fs(const char* path, R fail, Fn fn) {
    const char* rest;
    FileSystem* fs = split(path, rest);
    if (!fs || !rest || !*rest) return fail;   // корінь і самі точки монтування змінювати не можна
    R r = fn(fs, rest);
    fs->sync();                                // одразу на диск: живлення можуть вимкнути будь-коли
    return r;
}
} // namespace

bool writable(const char* path) {
    const char* rest;
    FileSystem* fs = split(path, rest);
    return fs && fs->writable();
}
bool create(const char* path) { return on_fs(path, false, [](FileSystem* fs, const char* r) { return fs->create(r); }); }
bool mkdir(const char* path)  { return on_fs(path, false, [](FileSystem* fs, const char* r) { return fs->mkdir(r); }); }
bool truncate(const char* path) { return on_fs(path, false, [](FileSystem* fs, const char* r) { return fs->truncate(r); }); }
bool remove(const char* path) { return on_fs(path, false, [](FileSystem* fs, const char* r) { return fs->remove(r); }); }
int64_t write(const char* path, uint64_t offset, const void* buf, uint64_t len) {
    return on_fs(path, int64_t(-1), [&](FileSystem* fs, const char* r) { return fs->write(r, offset, buf, len); });
}

bool rename(const char* from, const char* to) {
    const char *ra, *rb;
    FileSystem* fa = split(from, ra);
    FileSystem* fb = split(to, rb);
    if (!fa || fa != fb || !fa->writable() || !*ra || !*rb) return false;
    const bool ok = fa->rename(ra, rb);
    fa->sync();                                // одразу на диск, як і решта записів
    return ok;
}

uint32_t dos_time(uint16_t date, uint16_t time) {
    if (!date) return 0;
    int64_t y = 1980 + (date >> 9);
    const unsigned m = (date >> 5) & 15, d = date & 31;
    if (m < 1 || m > 12 || d < 1) return 0;
    y -= m <= 2;                                       // дні від 1970-01-01 (алгоритм Говарда Хіннанта)
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = era * 146097 + int64_t(doe) - 719468;
    return uint32_t(days * 86400 + (time >> 11) * 3600 + ((time >> 5) & 63) * 60 + (time & 31) * 2);
}

FileSystem* mounted(const char* name) {
    for (int m = 0; m < g_mount_count; ++m) if (same(g_mounts[m].name, name)) return g_mounts[m].fs;
    return nullptr;
}

SubdirFs::SubdirFs(FileSystem* base, const char* dir) : base_(base) {
    int i = 0;
    for (; dir[i] && i < 31; ++i) dir_[i] = dir[i];
    dir_[i] = 0;
}

const char* SubdirFs::full(const char* p) {
    int n = 0;
    for (int i = 0; dir_[i] && n < kMaxPath - 1; ++i) buf_[n++] = dir_[i];
    if (p[0] && n < kMaxPath - 1) buf_[n++] = '/';
    for (int i = 0; p[i] && n < kMaxPath - 1; ++i) buf_[n++] = p[i];
    buf_[n] = 0;
    return buf_;
}

bool SubdirFs::stat(const char* p, Entry& out) { return base_->stat(full(p), out); }
bool SubdirFs::list(const char* p, ListFn fn, void* ctx) { return base_->list(full(p), fn, ctx); }
int64_t SubdirFs::read(const char* p, uint64_t off, void* b, uint64_t len) { return base_->read(full(p), off, b, len); }
bool SubdirFs::create(const char* p) { return base_->create(full(p)); }
bool SubdirFs::mkdir(const char* p) { return base_->mkdir(full(p)); }
int64_t SubdirFs::write(const char* p, uint64_t off, const void* b, uint64_t len) { return base_->write(full(p), off, b, len); }
bool SubdirFs::truncate(const char* p) { return base_->truncate(full(p)); }
bool SubdirFs::remove(const char* p) { return base_->remove(full(p)); }
bool SubdirFs::rename(const char* from, const char* to) {
    char a[kMaxPath];
    const char* f = full(from);
    int i = 0;
    for (; f[i] && i < kMaxPath - 1; ++i) a[i] = f[i];
    a[i] = 0;
    return base_->rename(a, full(to));
}

} // namespace vfs

namespace vfs {
void sync_prefix(const char* prefix) {
    for (int i = 0; i < mount_count(); ++i) {
        const char* m = mount_name(i);
        int k = 0;
        while (prefix[k] && m[k] == prefix[k]) ++k;
        if (!prefix[k]) if (FileSystem* fs = mount_fs(i)) fs->sync();
    }
}
} // namespace vfs
