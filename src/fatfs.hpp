// FAT32 / FAT16 — найпоширеніша "проста" файлова система (флешки, SD-картки, EFI-розділи).
// Читання з довгими іменами (LFN, з кирилицею — UTF-8) і, для знімних носіїв, запис:
// створення й зміна файлів, теки, перейменування й переміщення, видалення.
// Розділи внутрішнього диска монтуються лише для читання (там завантажувач Зорі).
#pragma once
#include "vfs.hpp"
#include "block.hpp"

class FatFs : public vfs::FileSystem {
public:
    // Повертає nullptr, якщо на пристрої не FAT16/FAT32. allow_write — дозволити запис.
    static FatFs* try_mount(BlockDevice* dev, bool allow_write = false);

    const char* type() const override { return fat32_ ? "FAT32" : "FAT16"; }
    bool stat(const char* path, vfs::Entry& out) override;
    bool list(const char* path, vfs::ListFn fn, void* ctx) override;
    int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len) override;

    bool writable() const override { return writable_; }
    bool create(const char* path) override;
    bool mkdir(const char* path) override;
    int64_t write(const char* path, uint64_t offset, const void* buf, uint64_t len) override;
    bool truncate(const char* path) override;
    bool remove(const char* path) override;
    bool rename(const char* from, const char* to) override;
    void sync() override;
    bool space(uint64_t& total, uint64_t& free) override;

private:
    struct Loc { uint64_t lba; uint16_t off; };       // де лежить 32-байтний запис теки
    struct Node {
        uint32_t cluster;   // 0 = порожній файл або корінь FAT16
        uint32_t size;
        bool is_dir;
        uint8_t attr;
        uint32_t mtime, btime;
        uint8_t raw[32];    // короткий запис як є
        Loc loc;            // де він лежить (для кореня — lba 0)
        uint8_t nlfn;       // записи довгого імені перед ним
        Loc lfn[20];        // до 20 записів довгого імені (255 літер)
        char name[vfs::kMaxName];
    };

    explicit FatFs(BlockDevice* dev) : dev_(dev) {}
    bool lookup(const char* path, Node& out);
    bool lookup_parent(const char* path, Node& parent, const char*& leaf);
    Node root() const;
    uint32_t next_cluster(uint32_t cluster);
    uint64_t cluster_lba(uint32_t cluster) const { return data_lba_ + uint64_t(cluster - 2) * sectors_per_cluster_; }
    bool valid_cluster(uint32_t c) const { return c >= 2 && c < cluster_count_ + 2; }
    // Обійти записи теки; fn повертає false, щоб зупинитися.
    template <typename Fn> bool for_each_entry(const Node& dir, Fn fn);
    template <typename Fn> bool for_each_raw(const Node& dir, Fn fn);

    // Запис
    bool fat_load(uint64_t sector);
    bool fat_flush();
    bool fat_set(uint32_t cluster, uint32_t value);
    uint32_t alloc_cluster(uint32_t prev, bool zero);
    void free_chain(uint32_t first);
    bool zero_cluster(uint32_t c);
    bool write_entry(const Loc& loc, const uint8_t* e);
    bool update_entry(const Node& n);
    bool add_entry(const Node& dir, const char* name, uint8_t attr, uint32_t cluster, uint32_t size, Node* out,
                   const uint8_t* copy_times = nullptr);
    bool delete_entry(const Node& n);
    bool make_short_name(const Node& dir, const char* name, uint8_t out[11]);
    void invalidate_fsinfo();

    BlockDevice* dev_;
    bool fat32_ = false, writable_ = false;
    uint32_t sectors_per_cluster_ = 0;
    uint8_t fats_ = 2;
    uint32_t fat_size_ = 0;
    uint64_t fat_lba_ = 0, data_lba_ = 0, root_lba_ = 0;
    uint32_t root_entries_ = 0, root_cluster_ = 0, cluster_count_ = 0;
    uint16_t fsinfo_sector_ = 0;
    bool fsinfo_done_ = false;
    uint8_t* cluster_buf_ = nullptr;
    uint8_t fat_sector_[512];
    uint64_t fat_cached_ = ~0ull;
    bool fat_dirty_ = false;
    uint32_t next_free_ = 2;
    int64_t free_count_ = -1;                        // -1 — ще не рахували
    // Послідовний запис: де ми зупинились минулого разу (щоб не йти ланцюжком з початку).
    uint32_t wc_first_ = 0, wc_index_ = 0, wc_cluster_ = 0;
};
