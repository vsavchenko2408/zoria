// Драйвер SATA-контролера в режимі AHCI (на SL500 — Intel ICH9M, 8086:2929).
// Константи звірені з драйвером Linux (drivers/ata/ahci.h, include/linux/ata.h).
// Поки що ТІЛЬКИ ЧИТАННЯ — щоб гарантовано нічого не зіпсувати на диску.
#pragma once
#include "block.hpp"

namespace ahci {

// Що драйвер побачив на кожному порту — для діагностики на справжньому залізі.
struct PortReport {
    int port;
    uint32_t ssts, sig, tfd, is;
    const char* status;
};

class Disk : public BlockDevice {
public:
    bool read(uint64_t lba, uint32_t count, void* buf) override;
    uint64_t sector_count() const override { return sectors_; }
    const char* model() const { return model_; }
    int port() const { return port_; }

private:
    friend bool init();
    bool setup(int port, volatile uint32_t* regs, PortReport& rep);
    bool command(uint8_t ata_cmd, uint64_t lba, uint16_t count, uint32_t bytes);

    int port_ = -1;
    volatile uint32_t* regs_ = nullptr; // регістри цього порту
    uint64_t mem_phys_ = 0;             // сторінка: список команд + FIS + таблиця команд
    uint8_t* mem_ = nullptr;
    uint64_t dma_phys_ = 0;             // сторінка-буфер для даних
    uint8_t* dma_ = nullptr;
    uint64_t sectors_ = 0;
    char model_[41] = {};
};

bool init();                // знайти контролер і диски
int disk_count();
Disk* disk(int index);
int report_count();
const PortReport& report(int index);
uint32_t controller_ports();
uint32_t controller_cap();

} // namespace ahci
