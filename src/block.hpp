// Блоковий пристрій — усе, що читається секторами по 512 байтів (диск, розділ).
#pragma once
#include <stdint.h>

class BlockDevice {
public:
    virtual ~BlockDevice() = default;
    virtual bool read(uint64_t lba, uint32_t count, void* buf) = 0;
    virtual uint64_t sector_count() const = 0;
};

// Розділ диска: той самий пристрій, але зі зсувом і межею.
class Partition : public BlockDevice {
public:
    Partition(BlockDevice* disk, uint64_t first_lba, uint64_t sectors)
        : disk_(disk), first_(first_lba), sectors_(sectors) {}
    bool read(uint64_t lba, uint32_t count, void* buf) override {
        if (lba + count > sectors_) return false;
        return disk_->read(first_ + lba, count, buf);
    }
    uint64_t sector_count() const override { return sectors_; }
    uint64_t first_lba() const { return first_; }
private:
    BlockDevice* disk_;
    uint64_t first_, sectors_;
};
