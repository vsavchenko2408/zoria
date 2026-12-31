// FAT32 / FAT16 — найпоширеніша "проста" файлова система (флешки, EFI-розділи).
// Поки що лише читання, з підтримкою довгих імен (LFN).
#pragma once
#include "vfs.hpp"
#include "block.hpp"

class FatFs : public vfs::FileSystem {
public:
    // Повертає nullptr, якщо на пристрої не FAT16/FAT32.
    static FatFs* try_mount(BlockDevice* dev);

    const char* type() const override { return fat32_ ? "FAT32" : "FAT16"; }
    bool stat(const char* path, vfs::Entry& out) override;
    bool list(const char* path, vfs::ListFn fn, void* ctx) override;
    int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len) override;

private:
    struct Node {
        uint32_t cluster;   // 0 = корінь FAT16 (фіксована область)
        uint32_t size;
        bool is_dir;
        uint32_t mtime, btime;
        char name[vfs::kMaxName];
    };

    explicit FatFs(BlockDevice* dev) : dev_(dev) {}
    bool lookup(const char* path, Node& out);
    uint32_t next_cluster(uint32_t cluster);
    uint64_t cluster_lba(uint32_t cluster) const { return data_lba_ + uint64_t(cluster - 2) * sectors_per_cluster_; }
    // Обійти записи теки; fn повертає false, щоб зупинитися.
    template <typename Fn> bool for_each_entry(const Node& dir, Fn fn);

    BlockDevice* dev_;
    bool fat32_ = false;
    uint32_t sectors_per_cluster_ = 0;
    uint64_t fat_lba_ = 0, data_lba_ = 0, root_lba_ = 0;
    uint32_t root_entries_ = 0, root_cluster_ = 0, cluster_count_ = 0;
    uint8_t* cluster_buf_ = nullptr;
    uint8_t fat_sector_[512];
    uint64_t fat_cached_ = ~0ull;
};
