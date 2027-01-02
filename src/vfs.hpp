// VFS — віртуальна файлова система: одне дерево шляхів для різних джерел.
//   /initrd/...   — архів, який Limine завантажив у пам'ять разом з ядром
//   /hd0p1/...    — розділ диска з FAT32/FAT16 (читання; флешки й SD-картки з FAT — і запис)
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace vfs {

constexpr int kMaxName = 768;   // байтів UTF-8: 255 літер довгого імені exFAT/FAT, навіть кирилицею (до 3 байтів на літеру)
constexpr int kMaxPath = 1024;

struct Entry {
    char name[kMaxName];
    bool is_dir;
    uint64_t size;
    uint32_t mtime = 0;     // коли змінено (unix-час), 0 — невідомо
    uint32_t btime = 0;     // коли створено (ext2 цього не зберігає — 0)
};

// Дата й час у форматі DOS (FAT, exFAT) -> unix-час.
uint32_t dos_time(uint16_t date, uint16_t time);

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
    virtual bool rename(const char* from, const char* to) { (void)from; (void)to; return false; }
    virtual void sync() {}
    virtual bool space(uint64_t& total, uint64_t& free) { (void)total; (void)free; return false; }
};

void mount(const char* name, FileSystem* fs);
FileSystem* mounted(const char* name);   // ФС, змонтована під цим іменем (або nullptr)

// Тека однієї ФС, видима як окрема точка монтування (так зроблено /home).
class SubdirFs : public FileSystem {
public:
    SubdirFs(FileSystem* base, const char* dir);
    const char* type() const override { return base_->type(); }
    bool stat(const char* p, Entry& out) override;
    bool list(const char* p, ListFn fn, void* ctx) override;
    int64_t read(const char* p, uint64_t off, void* buf, uint64_t len) override;
    bool writable() const override { return base_->writable(); }
    bool create(const char* p) override;
    bool mkdir(const char* p) override;
    int64_t write(const char* p, uint64_t off, const void* buf, uint64_t len) override;
    bool truncate(const char* p) override;
    bool remove(const char* p) override;
    bool rename(const char* from, const char* to) override;
    void sync() override { base_->sync(); }
    bool space(uint64_t& total, uint64_t& free) override { return base_->space(total, free); }
private:
    const char* full(const char* p);     // "dir/" + p
    FileSystem* base_;
    char dir_[32];
    char buf_[kMaxPath];
};
void unmount_prefix(const char* prefix);
void sync_prefix(const char* prefix);     // записати кеші всіх ФС, чиї імена починаються з prefix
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
bool rename(const char* from, const char* to);   // лише в межах однієї точки монтування

// Склеїти поточну теку і введений шлях, прибрати "." і "..".
void resolve(const char* cwd, const char* input, char out[kMaxPath]);

// Допоміжне: порівняння без урахування регістру (для FAT).
bool equals_nocase(const char* a, const char* b);

} // namespace vfs
