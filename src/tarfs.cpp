#include "tarfs.hpp"

extern "C" void* memcpy(void*, const void*, size_t);

namespace {

uint64_t octal(const char* s, int len) {
    uint64_t v = 0;
    for (int i = 0; i < len && s[i] >= '0' && s[i] <= '7'; ++i) v = v * 8 + uint64_t(s[i] - '0');
    return v;
}

bool same(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

// Чи лежить path безпосередньо або глибше в теці dir? Повертає залишок шляху.
const char* inside(const char* path, const char* dir) {
    if (!*dir) return path;
    while (*dir && *dir == *path) { ++dir; ++path; }
    if (*dir || *path != '/') return nullptr;
    return path + 1;
}

} // namespace

TarFs::TarFs(const uint8_t* data, uint64_t size) {
    uint64_t off = 0;
    while (off + 512 <= size && count_ < kMaxFiles) {
        const char* h = reinterpret_cast<const char*>(data + off);
        if (h[0] == '\0') break;                       // два порожні блоки — кінець архіву
        const uint64_t fsize = octal(h + 124, 12);
        const char type = h[156];

        // Повна назва = prefix (ustar, 155 байтів) + name (100 байтів).
        char full[vfs::kMaxPath];
        int n = 0;
        if (h[257] == 'u' && h[345]) {
            for (int i = 0; i < 155 && h[345 + i] && n < vfs::kMaxPath - 2; ++i) full[n++] = h[345 + i];
            full[n++] = '/';
        }
        for (int i = 0; i < 100 && h[i] && n < vfs::kMaxPath - 1; ++i) full[n++] = h[i];
        full[n] = '\0';

        const char* p = full;
        while (p[0] == '.' && p[1] == '/') p += 2;      // "./readme.txt" -> "readme.txt"
        while (*p == '/') ++p;
        File& f = files_[count_];
        int k = 0;
        for (; p[k] && k < vfs::kMaxPath - 1; ++k) f.path[k] = p[k];
        while (k > 0 && f.path[k - 1] == '/') --k;      // прибрати кінцевий '/'
        f.path[k] = '\0';
        f.data = data + off + 512;
        f.size = fsize;
        f.is_dir = type == '5';
        if (k > 0 && (type == '0' || type == '\0' || type == '5')) ++count_;

        off += 512 + ((fsize + 511) & ~511ull);
    }
}

const TarFs::File* TarFs::find(const char* path) const {
    for (int i = 0; i < count_; ++i)
        if (same(files_[i].path, path)) return &files_[i];
    return nullptr;
}

bool TarFs::stat(const char* path, vfs::Entry& out) {
    out = {};
    if (!*path) { out.is_dir = true; return true; }
    const File* f = find(path);
    if (!f) return false;
    const char* name = f->path;
    for (const char* p = f->path; *p; ++p) if (*p == '/') name = p + 1;
    for (int i = 0; name[i] && i < vfs::kMaxName - 1; ++i) out.name[i] = name[i];
    out.is_dir = f->is_dir;
    out.size = f->size;
    return true;
}

bool TarFs::list(const char* path, vfs::ListFn fn, void* ctx) {
    if (*path) {
        const File* d = find(path);
        if (!d || !d->is_dir) return false;
    }
    for (int i = 0; i < count_; ++i) {
        const char* rest = inside(files_[i].path, path);
        if (!rest || !*rest) continue;
        bool direct = true;                         // лише безпосередні нащадки
        for (const char* p = rest; *p; ++p) if (*p == '/') direct = false;
        if (!direct) continue;
        vfs::Entry e{};
        for (int k = 0; rest[k] && k < vfs::kMaxName - 1; ++k) e.name[k] = rest[k];
        e.is_dir = files_[i].is_dir;
        e.size = files_[i].size;
        fn(e, ctx);
    }
    return true;
}

int64_t TarFs::read(const char* path, uint64_t offset, void* buf, uint64_t len) {
    const File* f = find(path);
    if (!f || f->is_dir) return -1;
    if (offset >= f->size) return 0;
    if (len > f->size - offset) len = f->size - offset;
    memcpy(buf, f->data + offset, len);
    return int64_t(len);
}
