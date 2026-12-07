#include "ahci.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "timer.hpp"

extern "C" void* memset(void*, int, size_t);
extern "C" void* memcpy(void*, const void*, size_t);

namespace ahci {

namespace {

// ---- Регістри контролера (HBA) ----
constexpr uint32_t HOST_CAP = 0x00, HOST_CTL = 0x04, HOST_PORTS_IMPL = 0x0C;
constexpr uint32_t HOST_AHCI_EN = 1u << 31;
// ---- Регістри порту (від 0x100 + порт * 0x80) ----
constexpr uint32_t PORT_LST_ADDR = 0x00, PORT_LST_ADDR_HI = 0x04;
constexpr uint32_t PORT_FIS_ADDR = 0x08, PORT_FIS_ADDR_HI = 0x0C;
constexpr uint32_t PORT_IRQ_STAT = 0x10, PORT_IRQ_MASK = 0x14, PORT_CMD = 0x18;
constexpr uint32_t PORT_TFDATA = 0x20, PORT_SIG = 0x24, PORT_SCR_STAT = 0x28;
constexpr uint32_t PORT_SCR_ERR = 0x30, PORT_CMD_ISSUE = 0x38;
constexpr uint32_t PORT_CMD_START = 1u << 0, PORT_CMD_FIS_RX = 1u << 4;
constexpr uint32_t PORT_CMD_FIS_ON = 1u << 14, PORT_CMD_LIST_ON = 1u << 15;
constexpr uint32_t PORT_IRQ_TF_ERR = 1u << 30;
constexpr uint32_t ATA_BUSY = 0x80, ATA_DRQ = 0x08, ATA_ERR = 0x01;
constexpr uint32_t SIG_ATA = 0x00000101;     // звичайний SATA-диск (не CD/DVD)
// ---- Команди ATA ----
constexpr uint8_t ATA_CMD_ID_ATA = 0xEC, ATA_CMD_READ_EXT = 0x25;
// ---- Розкладка нашої службової сторінки ----
constexpr uint64_t kCmdList = 0;      // 32 заголовки по 32 байти (вирівнювання 1 КБ)
constexpr uint64_t kFisArea = 1024;   // прийняті FIS, 256 байтів (вирівнювання 256)
constexpr uint64_t kCmdTable = 2048;  // таблиця команди: FIS + PRDT (вирівнювання 128)

constexpr uint64_t kMmioVirt = 0xFFFFD00000400000ull;
constexpr int kMaxDisks = 8;

volatile uint32_t* g_hba = nullptr;
bool g_64bit = false;
Disk g_disks[kMaxDisks];
int g_disk_count = 0;

uint32_t rd(volatile uint32_t* base, uint32_t reg) { return base[reg / 4]; }
void wr(volatile uint32_t* base, uint32_t reg, uint32_t v) { base[reg / 4] = v; }

bool wait_clear(volatile uint32_t* base, uint32_t reg, uint32_t mask, uint64_t ms) {
    const uint64_t end = timer::ticks() + ms * timer::kHz / 1000 + 1;
    while (rd(base, reg) & mask) {
        if (timer::ticks() > end) return false;
        asm volatile("pause");
    }
    return true;
}

// DMA: контролер без 64-бітної адресації бачить лише перші 4 ГБ.
uint64_t alloc_dma_page() {
    return g_64bit ? pmm::alloc_page() : pmm::alloc_page_below(0x100000000ull);
}

} // namespace

bool Disk::setup(int port, volatile uint32_t* regs) {
    port_ = port;
    regs_ = regs;

    // Зупинити порт перед зміною адрес.
    wr(regs_, PORT_CMD, rd(regs_, PORT_CMD) & ~(PORT_CMD_START | PORT_CMD_FIS_RX));
    if (!wait_clear(regs_, PORT_CMD, PORT_CMD_LIST_ON | PORT_CMD_FIS_ON, 500)) return false;

    mem_phys_ = alloc_dma_page();
    dma_phys_ = alloc_dma_page();
    if (!mem_phys_ || !dma_phys_) return false;
    mem_ = pmm::phys_to_virt<uint8_t>(mem_phys_);
    dma_ = pmm::phys_to_virt<uint8_t>(dma_phys_);
    memset(mem_, 0, pmm::kPageSize);

    wr(regs_, PORT_LST_ADDR, uint32_t(mem_phys_ + kCmdList));
    wr(regs_, PORT_LST_ADDR_HI, uint32_t((mem_phys_ + kCmdList) >> 32));
    wr(regs_, PORT_FIS_ADDR, uint32_t(mem_phys_ + kFisArea));
    wr(regs_, PORT_FIS_ADDR_HI, uint32_t((mem_phys_ + kFisArea) >> 32));
    wr(regs_, PORT_SCR_ERR, 0xFFFFFFFF);   // скинути помилки (запис одиниць очищає)
    wr(regs_, PORT_IRQ_STAT, 0xFFFFFFFF);
    wr(regs_, PORT_IRQ_MASK, 0);           // працюємо опитуванням, без переривань

    // Запустити: спершу прийом FIS, потім обробку команд.
    wr(regs_, PORT_CMD, rd(regs_, PORT_CMD) | PORT_CMD_FIS_RX);
    wr(regs_, PORT_CMD, rd(regs_, PORT_CMD) | PORT_CMD_START);

    // IDENTIFY: модель і розмір диска.
    if (!command(ATA_CMD_ID_ATA, 0, 0, 512)) return false;
    const auto* id = reinterpret_cast<const uint16_t*>(dma_);
    for (int i = 0; i < 20; ++i) {             // слова 27..46, байти в кожному слові переставлені
        model_[i * 2] = char(id[27 + i] >> 8);
        model_[i * 2 + 1] = char(id[27 + i] & 0xFF);
    }
    for (int i = 39; i >= 0 && model_[i] == ' '; --i) model_[i] = '\0';
    sectors_ = uint64_t(id[100]) | uint64_t(id[101]) << 16 | uint64_t(id[102]) << 32 | uint64_t(id[103]) << 48;
    if (!sectors_) sectors_ = uint64_t(id[60]) | uint64_t(id[61]) << 16; // старі диски: LBA28
    return true;
}

bool Disk::command(uint8_t ata_cmd, uint64_t lba, uint16_t count, uint32_t bytes) {
    if (!wait_clear(regs_, PORT_TFDATA, ATA_BUSY | ATA_DRQ, 1000)) return false;

    // Заголовок команди в слоті 0: довжина FIS = 5 слів, 1 запис PRDT, читання.
    auto* hdr = reinterpret_cast<volatile uint32_t*>(mem_ + kCmdList);
    hdr[0] = 5 | (1u << 16);
    hdr[1] = 0;
    hdr[2] = uint32_t(mem_phys_ + kCmdTable);
    hdr[3] = uint32_t((mem_phys_ + kCmdTable) >> 32);

    // Таблиця команди: FIS "Host to Device" + один запис PRDT (куди класти дані).
    uint8_t* table = mem_ + kCmdTable;
    memset(table, 0, 0x80 + 16);
    table[0] = 0x27;                 // тип FIS: Register H2D
    table[1] = 0x80;                 // це команда
    table[2] = ata_cmd;
    table[4] = uint8_t(lba);
    table[5] = uint8_t(lba >> 8);
    table[6] = uint8_t(lba >> 16);
    table[7] = 1 << 6;               // режим LBA
    table[8] = uint8_t(lba >> 24);
    table[9] = uint8_t(lba >> 32);
    table[10] = uint8_t(lba >> 40);
    table[12] = uint8_t(count);
    table[13] = uint8_t(count >> 8);
    auto* prd = reinterpret_cast<volatile uint32_t*>(table + 0x80);
    prd[0] = uint32_t(dma_phys_);
    prd[1] = uint32_t(dma_phys_ >> 32);
    prd[2] = 0;
    prd[3] = bytes - 1;              // кількість байтів мінус 1

    wr(regs_, PORT_IRQ_STAT, 0xFFFFFFFF);
    wr(regs_, PORT_CMD_ISSUE, 1);    // поїхали: виконати слот 0

    const uint64_t end = timer::ticks() + 5 * timer::kHz;
    while (rd(regs_, PORT_CMD_ISSUE) & 1) {
        if (rd(regs_, PORT_IRQ_STAT) & PORT_IRQ_TF_ERR) return false;
        if (timer::ticks() > end) return false;
        asm volatile("pause");
    }
    return !(rd(regs_, PORT_TFDATA) & ATA_ERR) && !(rd(regs_, PORT_IRQ_STAT) & PORT_IRQ_TF_ERR);
}

bool Disk::read(uint64_t lba, uint32_t count, void* buf) {
    auto* out = static_cast<uint8_t*>(buf);
    while (count) {                                    // по 8 секторів (4 КБ) за команду
        const uint32_t n = count > 8 ? 8 : count;
        if (lba + n > sectors_) return false;
        if (!command(ATA_CMD_READ_EXT, lba, uint16_t(n), n * 512)) return false;
        memcpy(out, dma_, n * 512);
        out += n * 512;
        lba += n;
        count -= n;
    }
    return true;
}

bool init() {
    // Шукаємо PCI-клас 01/06/01: Mass storage / SATA / AHCI.
    for (unsigned bus = 0; bus < 256 && !g_hba; ++bus) {
        for (uint8_t dev = 0; dev < 32 && !g_hba; ++dev) {
            for (uint8_t fn = 0; fn < 8; ++fn) {
                if ((pci::read32(bus, dev, fn, 0) & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                if ((pci::read32(bus, dev, fn, 0x08) >> 8) != 0x010601) continue;
                const uint64_t abar = pci::read32(bus, dev, fn, 0x24) & ~0xFull; // BAR5 (може бути не кратним 4 КБ)
                // Дозволити контролеру доступ до пам'яті та DMA (bus mastering).
                pci::write32(bus, dev, fn, 0x04, pci::read32(bus, dev, fn, 0x04) | 0x06);
                const uint64_t base = abar & ~0xFFFull;
                for (uint64_t off = 0; off < 0x3000; off += pmm::kPageSize)   // регістри HBA + 32 порти
                    vmm::map_page(kMmioVirt + off, base + off,
                                  vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
                g_hba = reinterpret_cast<volatile uint32_t*>(kMmioVirt + (abar & 0xFFF));
                break;
            }
        }
    }
    if (!g_hba) return false;

    wr(g_hba, HOST_CTL, rd(g_hba, HOST_CTL) | HOST_AHCI_EN);
    g_64bit = rd(g_hba, HOST_CAP) & (1u << 31);
    const uint32_t ports = rd(g_hba, HOST_PORTS_IMPL);

    for (int p = 0; p < 32 && g_disk_count < kMaxDisks; ++p) {
        if (!(ports & (1u << p))) continue;
        volatile uint32_t* regs = g_hba + (0x100 + p * 0x80) / 4;
        const uint32_t ssts = rd(regs, PORT_SCR_STAT);
        if ((ssts & 0xF) != 3 || ((ssts >> 8) & 0xF) != 1) continue; // пристрій є і активний
        if (rd(regs, PORT_SIG) != SIG_ATA) continue;                  // CD/DVD пропускаємо
        if (g_disks[g_disk_count].setup(p, regs)) ++g_disk_count;
    }
    return true;
}

int disk_count() { return g_disk_count; }
Disk* disk(int index) { return index < g_disk_count ? &g_disks[index] : nullptr; }

} // namespace ahci
