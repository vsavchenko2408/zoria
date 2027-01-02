// ext2 — "друга розширена файлова система" Linux. Zoria вміє її створювати
// (format), читати й записувати. Структури звірені з fs/ext2/ext2.h ядра Linux,
// а результат перевіряється утилітою e2fsck.
//
// Підтримується: блоки 1-4 КБ, прямі/непрямі/подвійно непрямі блоки (файли до 4 ГБ),
// властивості filetype і sparse_super. Без журналу (це вже ext3) і без extents (ext4).
#pragma once
#include "relock.hpp"
#include "vfs.hpp"
#include "block.hpp"

class Ext2Fs : public vfs::FileSystem {
public:
    static Ext2Fs* try_mount(BlockDevice* dev);
    // Створити нову порожню ext2 на пристрої. УСІ ДАНІ НА НЬОМУ ЗНИКНУТЬ.
    static bool format(BlockDevice* dev, const char* label, void (*progress)(unsigned percent));

    const char* type() const override { return "ext2"; }
    bool stat(const char* path, vfs::Entry& out) override;
    bool list(const char* path, vfs::ListFn fn, void* ctx) override;
    int64_t read(const char* path, uint64_t offset, void* buf, uint64_t len) override;

    bool writable() const override { return true; }
    bool create(const char* path) override;
    bool mkdir(const char* path) override;
    int64_t write(const char* path, uint64_t offset, const void* buf, uint64_t len) override;
    bool truncate(const char* path) override;
    bool remove(const char* path) override;
    bool rename(const char* from, const char* to) override;
    void sync() override;
    bool space(uint64_t& total, uint64_t& free) override { total = total_bytes(); free = free_bytes(); return true; }

    uint64_t free_bytes() const;
    uint64_t total_bytes() const;

    struct Inode {        // усі поля природно вирівняні — упаковка не потрібна
        uint16_t mode, uid;
        uint32_t size, atime, ctime, mtime, dtime;
        uint16_t gid, links;
        uint32_t blocks;      // у секторах по 512 байтів!
        uint32_t flags, osd1;
        uint32_t block[15];   // 12 прямих, 1 непрямий, 1 подвійно, 1 потрійно непрямий
        uint32_t generation, file_acl, dir_acl, faddr;
        uint8_t osd2[12];
    };
    static_assert(sizeof(Inode) == 128);

    struct GroupDesc {
        uint32_t block_bitmap, inode_bitmap, inode_table;
        uint16_t free_blocks, free_inodes, used_dirs, pad;
        uint32_t reserved[3];
    };
    static_assert(sizeof(GroupDesc) == 32);

private:
    explicit Ext2Fs(BlockDevice* dev) : dev_(dev) {}

    // ---- кеш блоків (запис відкладається до sync) ----
    uint8_t* block(uint32_t n, bool load = true);
    void dirty(uint32_t n);
    bool flush_entry(int i);

    // ---- inode ----
    bool read_inode(uint32_t ino, Inode& out);
    bool write_inode(uint32_t ino, const Inode& in);
    uint32_t alloc_inode(uint32_t near_group, bool dir);
    void free_inode(uint32_t ino, bool dir);

    // ---- блоки ----
    uint32_t alloc_block(uint32_t near_group, bool raw = false);   // raw — блок одразу буде переписано, нулі не потрібні
    void free_block(uint32_t b);
    uint32_t file_block(Inode& ino, uint32_t index, bool allocate, uint32_t near_group, bool raw = false);
    void forget(uint32_t first, uint32_t count);             // прибрати блоки з кешу (пишемо повз нього)
    void free_all_blocks(Inode& ino);

    // ---- теки ----
    uint32_t lookup(const char* path);                        // 0 — не знайдено
    uint32_t find_in_dir(uint32_t dir, const char* name, int len);
    bool add_entry(uint32_t dir, const char* name, uint32_t ino, uint8_t type);
    bool remove_entry(uint32_t dir, const char* name);
    bool split_parent(const char* path, uint32_t& parent, const char*& leaf);
    template <typename Fn> bool for_each_dirent(uint32_t dir, Fn fn);

    uint32_t group_of_inode(uint32_t ino) const { return (ino - 1) / inodes_per_group_; }

    BlockDevice* dev_;
    uint32_t block_size_ = 0, sectors_per_block_ = 0;
    uint32_t blocks_count_ = 0, inodes_count_ = 0;
    uint32_t blocks_per_group_ = 0, inodes_per_group_ = 0, first_data_block_ = 0;
    uint32_t inode_size_ = 128, group_count_ = 0;
    uint8_t super_[1024];
    GroupDesc* groups_ = nullptr;
    bool meta_dirty_ = false;

    static constexpr int kCache = 64;
    struct CacheEntry { uint32_t block; uint64_t stamp; bool valid, dirty; uint8_t* data; };
    CacheEntry cache_[kCache] = {};
    uint64_t clock_ = 0;
    ReLock lock_;                                             // одна операція за раз (кеш блоків спільний)
};
