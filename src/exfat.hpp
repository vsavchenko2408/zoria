// exFAT — файлова система SD-карток від 64 ГБ (SDXC), камер, телефонів, великих флешок.
// Читання і запис: файли, теки, перейменування й переміщення, видалення.
// Специфікація: Microsoft "exFAT File System Specification" (2019, відкрита).
// Безпека: перед зміною ставимо в завантажувальному записі прапорець "том змінюється"
// (VolumeDirty) і знімаємо після запису на носій — так роблять Windows і macOS; таблиці
// (бітмап зайнятості, FAT) пишемо в тій самій послідовності, що й вони. Носій ніколи не форматується.
#pragma once
#include "vfs.hpp"
#include "block.hpp"
#include "lock.hpp"

class ExFatFs : public vfs::FileSystem {
public:
    // nullptr, якщо на пристрої не exFAT. allow_write — дозволити запис.
    static ExFatFs* try_mount(BlockDevice* dev, bool allow_write = false);

    const char* type() const override { return "exFAT"; }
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

    struct Loc { uint64_t lba; uint16_t off; };
    static constexpr int kMaxSet = 19;           // файл + потік + до 17 записів імені (255 літер)
    struct Node {
        uint32_t cluster;        // перший кластер (0 — порожній файл)
        uint64_t size;           // DataLength
        uint64_t valid;          // ValidDataLength: далі — нулі
        bool is_dir;
        bool contiguous;         // NoFatChain: кластери йдуть підряд, таблицю FAT не читати
        uint32_t mtime, btime;   // змінено / створено (unix)
        char name[vfs::kMaxName];
        int nent;                // записів у наборі (0 — корінь)
        Loc loc[kMaxSet];
        uint8_t raw[kMaxSet][32];
    };

private:
    explicit ExFatFs(BlockDevice* dev) : dev_(dev) {}
    bool lookup(const char* path, Node& out);
    bool lookup_parent(const char* path, Node& parent, const char*& leaf);
    Node root_node() const;
    template <typename Fn> bool for_each_entry(const Node& dir, Fn fn);
    template <typename Fn> bool for_each_raw(const Node& dir, Fn fn);
    uint32_t next_cluster(uint32_t cluster);
    // Кластер, у якому лежить байт offset файла (з пам'яттю про останнє місце — для послідовного читання).
    uint32_t cluster_at(const Node& n, uint64_t offset);
    uint64_t cluster_lba(uint32_t c) const { return heap_lba_ + (uint64_t(c - 2) << cluster_shift_); }   // у секторах по 512
    bool valid_cluster(uint32_t c) const { return c >= 2 && c < cluster_count_ + 2; }

    // Запис
    bool load_meta();                          // бітмап зайнятості й таблиця великих літер
    bool mark_dirty();                         // VolumeDirty у завантажувальному записі
    bool fat_load(uint64_t lba);
    bool fat_flush();
    bool fat_set(uint32_t c, uint32_t v);
    bool bit_get(uint32_t c) const { return bitmap_[(c - 2) >> 3] & (1u << ((c - 2) & 7)); }
    void bit_set(uint32_t c, bool on);
    uint32_t alloc_cluster(bool zero);
    bool make_chain(Node& n);                  // файл "підряд" -> ланцюжок у FAT (перед подовженням)
    bool extend(Node& n, uint32_t& last, uint32_t& added, bool zero);   // ще один кластер у кінець
    void free_clusters(const Node& n);
    bool write_raw(const Loc& loc, const uint8_t* e);
    bool write_set(Node& n);                   // контрольна сума набору й запис на диск
    void fill_stream(Node& n);                 // поля потоку з n.cluster/size/valid/contiguous
    bool add_set(Node& dir, const char* name, uint16_t attr, const uint8_t* copy_from, Node* out);
    bool delete_set(const Node& n);
    uint16_t name_hash(const uint16_t* u, int n) const;

    BlockDevice* dev_;
    bool writable_ = false, dirty_ = false;
    uint64_t fat_lba_ = 0, heap_lba_ = 0;      // у секторах по 512 байтів
    uint32_t cluster_count_ = 0, root_cluster_ = 0;
    unsigned cluster_shift_ = 0;               // log2(секторів по 512 у кластері)
    uint64_t cluster_bytes_ = 0;
    uint8_t fat_sector_[512];
    uint64_t fat_cached_ = ~0ull;
    bool fat_dirty_ = false;
    // Остання позиція в ланцюжку кластерів (послідовне читання великого файла — без обходу з початку).
    uint32_t pos_first_ = 0, pos_cluster_ = 0;
    uint64_t pos_index_ = 0;
    uint8_t* bounce_ = nullptr;                // 64 КБ для читання/запису
    // Бітмап зайнятості кластерів (весь у пам'яті) і де він на диску.
    uint8_t* bitmap_ = nullptr;
    uint64_t bitmap_bytes_ = 0;
    uint32_t bitmap_cluster_ = 0;
    uint8_t* bitmap_dirty_ = nullptr;          // по біту на сектор бітмапа
    uint16_t* upcase_ = nullptr;               // 65536 літер
    uint32_t next_free_ = 2;
    int64_t free_count_ = -1;
    Mutex lock_;
};
