// Драйвер SATA-контролера в режимі AHCI (на SL500 — Intel ICH9M, 8086:2929).
// Константи звірені з драйвером Linux (drivers/ata/ahci.h, include/linux/ata.h).
// Читання і запис по 64 КБ за команду (16 сторінок DMA).
#pragma once
#include "relock.hpp"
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
    bool write(uint64_t lba, uint32_t count, const void* buf) override;
    bool flush() override;
    uint64_t sector_count() const override { return sectors_; }
    const char* model() const { return model_; }
    int port() const { return port_; }
    bool resume();                       // після сну: знову налаштувати порт (пам'ять та сама)

private:
    friend bool init();
    bool setup(int port, volatile uint32_t* regs, PortReport& rep);
    bool command(uint8_t ata_cmd, uint64_t lba, uint16_t count, uint32_t bytes, bool write = false);
    static constexpr int kDmaPages = 16;   // 16 * 4 КБ = 64 КБ = 128 секторів за раз

    int port_ = -1;
    volatile uint32_t* regs_ = nullptr; // регістри цього порту
    uint64_t mem_phys_ = 0;             // сторінка: список команд + FIS + таблиця команд
    uint8_t* mem_ = nullptr;
    uint64_t dma_phys_[kDmaPages] = {}; // сторінки-буфери для даних (не обов'язково поспіль)
    uint8_t* dma_[kDmaPages] = {};
    uint64_t sectors_ = 0;
    char model_[41] = {};
    ReLock lock_;                       // слот команди і DMA-буфери спільні для всіх потоків
};

bool init();                // знайти контролер і диски
int disk_count();
void resume();               // після сну: контролер і всі диски
Disk* disk(int index);
int report_count();
const PortReport& report(int index);
uint32_t controller_ports();
uint32_t controller_cap();

} // namespace ahci
