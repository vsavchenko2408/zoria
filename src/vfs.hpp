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
};

void mount(const char* name, FileSystem* fs);

// Абсолютні шляхи на кшталт "/initrd/readme.txt".
bool stat(const char* path, Entry& out);
bool list(const char* path, ListFn fn, void* ctx);
int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len);

// Склеїти поточну теку і введений шлях, прибрати "." і "..".
void resolve(const char* cwd, const char* input, char out[kMaxPath]);

// Допоміжне: порівняння без урахування регістру (для FAT).
bool equals_nocase(const char* a, const char* b);

} // namespace vfs
