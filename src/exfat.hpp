// exFAT — файлова система SD-карток від 64 ГБ (SDXC), камер, телефонів.
// Лише читання: Зоря нічого не змінює на такій картці.
// Специфікація: Microsoft "exFAT File System Specification" (2019, відкрита).
#pragma once
#include "vfs.hpp"
#include "block.hpp"
#include "lock.hpp"

class ExFatFs : public vfs::FileSystem {
public:
    // nullptr, якщо на пристрої не exFAT.
    static ExFatFs* try_mount(BlockDevice* dev);

    const char* type() const override { return "exFAT"; }
    bool stat(const char* path, vfs::Entry& out) override;
    bool list(const char* path, vfs::ListFn fn, void* ctx) override;
    int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len) override;

    struct Node {
        uint32_t cluster;        // перший кластер (0 — порожній файл)
        uint64_t size;           // DataLength
        uint64_t valid;          // ValidDataLength: далі — нулі
        bool is_dir;
        bool contiguous;         // NoFatChain: кластери йдуть підряд, таблицю FAT не читати
        uint32_t mtime, btime;   // змінено / створено (unix)
        char name[vfs::kMaxName];
    };

private:
    explicit ExFatFs(BlockDevice* dev) : dev_(dev) {}
    bool lookup(const char* path, Node& out);
    template <typename Fn> bool for_each_entry(const Node& dir, Fn fn);
    uint32_t next_cluster(uint32_t cluster);
    // Кластер, у якому лежить байт offset файла (з пам'яттю про останнє місце — для послідовного читання).
    uint32_t cluster_at(const Node& n, uint64_t offset);
    uint64_t cluster_lba(uint32_t c) const { return heap_lba_ + (uint64_t(c - 2) << cluster_shift_); }   // у секторах по 512

    BlockDevice* dev_;
    uint64_t fat_lba_ = 0, heap_lba_ = 0;      // у секторах по 512 байтів
    uint32_t cluster_count_ = 0, root_cluster_ = 0;
    unsigned cluster_shift_ = 0;               // log2(секторів по 512 у кластері)
    uint64_t cluster_bytes_ = 0;
    uint8_t fat_sector_[512];
    uint64_t fat_cached_ = ~0ull;
    // Остання позиція в ланцюжку кластерів (послідовне читання великого файла — без обходу з початку).
    uint32_t pos_first_ = 0, pos_cluster_ = 0;
    uint64_t pos_index_ = 0;
    uint8_t* bounce_ = nullptr;                // 64 КБ для читання
    Mutex lock_;
};
