// Initrd у форматі tar (ustar). Архів лежить у пам'яті цілком — читання миттєве.
#pragma once
#include "vfs.hpp"

class TarFs : public vfs::FileSystem {
public:
    TarFs(const uint8_t* data, uint64_t size);
    const char* type() const override { return "initrd (tar)"; }
    bool stat(const char* path, vfs::Entry& out) override;
    bool list(const char* path, vfs::ListFn fn, void* ctx) override;
    int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len) override;
    int file_count() const { return count_; }

private:
    struct File {
        char path[vfs::kMaxPath];   // без початкового "./" і "/", без кінцевого "/"
        const uint8_t* data;
        uint64_t size;
        bool is_dir;
    };
    static constexpr int kMaxFiles = 256;
    File files_[kMaxFiles];
    int count_ = 0;

    const File* find(const char* path) const;
};
