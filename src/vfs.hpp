// VFS — віртуальна файлова система: одне дерево шляхів для різних джерел.
//   /initrd/...   — архів, який Limine завантажив у пам'ять разом з ядром
//   /hd0p1/...    — розділ жорсткого диска з FAT32/FAT16 (поки лише читання)
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace vfs {

constexpr int kMaxName = 64;
constexpr int kMaxPath = 256;

struct Entry {
    char name[kMaxName];
    bool is_dir;
    uint64_t size;
};

using ListFn = void (*)(const Entry& e, void* ctx);

// Інтерфейс, який реалізує кожна конкретна файлова система.
// Шляхи — відносно кореня цієї ФС, без початкового '/': "" = корінь, "docs/a.txt".
class FileSystem {
public:
    virtual ~FileSystem() = default;
    virtual const char* type() const = 0;
    virtual bool stat(const char* path, Entry& out) = 0;
    virtual bool list(const char* path, ListFn fn, void* ctx) = 0;
    virtual int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len) = 0;

    // Запис — лише для ФС, що це вміють (за замовчуванням — "тільки читання").
    virtual bool writable() const { return false; }
    virtual bool create(const char* path) { (void)path; return false; }
    virtual bool mkdir(const char* path) { (void)path; return false; }
    virtual int64_t write(const char* path, uint64_t offset, const void* buf, uint64_t len) {
        (void)path; (void)offset; (void)buf; (void)len; return -1;
    }
    virtual bool truncate(const char* path) { (void)path; return false; } // обрізати до 0 байтів
    virtual bool remove(const char* path) { (void)path; return false; }   // файл або порожня тека
    virtual void sync() {}
    virtual bool space(uint64_t& total, uint64_t& free) { (void)total; (void)free; return false; }
};

void mount(const char* name, FileSystem* fs);
void unmount_prefix(const char* prefix);
int mount_count();
const char* mount_name(int i);
FileSystem* mount_fs(int i);   // прибрати всі точки монтування, що починаються з prefix

// Абсолютні шляхи на кшталт "/initrd/readme.txt".
bool stat(const char* path, Entry& out);
bool list(const char* path, ListFn fn, void* ctx);
int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len);
bool writable(const char* path);
bool create(const char* path);
bool mkdir(const char* path);
int64_t write(const char* path, uint64_t offset, const void* buf, uint64_t len);
bool truncate(const char* path);
bool remove(const char* path);

// Склеїти поточну теку і введений шлях, прибрати "." і "..".
void resolve(const char* cwd, const char* input, char out[kMaxPath]);

// Допоміжне: порівняння без урахування регістру (для FAT).
bool equals_nocase(const char* a, const char* b);

} // namespace vfs
