#include "e1000.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "lock.hpp"
#include "timer.hpp"

// Регістри й біти звірені з Linux: drivers/net/ethernet/intel/e1000/e1000_hw.h.
namespace e1000 {

namespace {

constexpr uint32_t CTRL = 0x0000, STATUS = 0x0008, ICR = 0x00C0, IMC = 0x00D8, RCTL = 0x0100,
                   TCTL = 0x0400, TIPG = 0x0410, RDBAL = 0x2800, RDBAH = 0x2804, RDLEN = 0x2808,
                   RDH = 0x2810, RDT = 0x2818, TDBAL = 0x3800, TDBAH = 0x3804, TDLEN = 0x3808,
                   TDH = 0x3810, TDT = 0x3818, MTA = 0x5200, RAL0 = 0x5400, RAH0 = 0x5404;
constexpr uint32_t CTRL_ASDE = 0x20, CTRL_SLU = 0x40, CTRL_RST = 0x04000000, STATUS_LU = 0x2;
constexpr uint32_t RCTL_EN = 0x2, RCTL_BAM = 0x8000, RCTL_SECRC = 0x04000000;   // буфери по 2048 (BSIZE=0)
constexpr uint32_t TCTL_EN = 0x2, TCTL_PSP = 0x8;
constexpr uint8_t TXD_EOP = 0x01, TXD_IFCS = 0x02, TXD_RS = 0x08;   // старший байт поля lower (cmd)
constexpr uint8_t DD = 0x01, EOP = 0x02;

struct RxDesc { uint64_t addr; uint16_t length, csum; uint8_t status, errors; uint16_t special; };
struct TxDesc { uint64_t addr; uint16_t length; uint8_t cso, cmd, status, css; uint16_t special; };
static_assert(sizeof(RxDesc) == 16 && sizeof(TxDesc) == 16, "e1000 descriptors are 16 bytes");

constexpr int kRx = 32, kTx = 16;
constexpr uint64_t kVirt = 0xFFFFD00001000000ull;

class E1000 : public net::Device {
public:
    bool init(uint8_t bus, uint8_t dev, uint8_t fn);
    const char* name() const override { return "e1000"; }
    void mac(uint8_t out[6]) const override { for (int i = 0; i < 6; ++i) out[i] = mac_[i]; }
    bool link_up() const override { return rd(STATUS) & STATUS_LU; }
    bool send(const void* frame, uint16_t len) override;
    uint16_t receive(void* buf, uint16_t cap) override;

private:
    uint32_t rd(uint32_t r) const { return regs_[r / 4]; }
    void wr(uint32_t r, uint32_t v) { regs_[r / 4] = v; }

    volatile uint32_t* regs_ = nullptr;
    uint8_t mac_[6] = {};
    RxDesc* rx_ = nullptr;
    TxDesc* tx_ = nullptr;
    uint8_t* rx_buf_[kRx] = {};
    uint8_t* tx_buf_[kTx] = {};
    int rx_next_ = 0, tx_next_ = 0;
};

// Сторінка нижче 4 ГБ: карта адресує пам'ять напряму (DMA).
uint64_t dma_page() { return pmm::alloc_page_below(0x100000000ull); }

bool E1000::init(uint8_t bus, uint8_t dev, uint8_t fn) {
    const uint64_t bar = pci::read32(bus, dev, fn, 0x10) & ~0xFull;
    if (!bar) return false;
    pci::write32(bus, dev, fn, 0x04, pci::read32(bus, dev, fn, 0x04) | 0x06);   // пам'ять + bus master
    for (uint64_t off = 0; off < 0x20000; off += 0x1000)
        vmm::map_page(kVirt + off, bar + off, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    regs_ = reinterpret_cast<volatile uint32_t*>(kVirt);

    wr(IMC, 0xFFFFFFFF);                 // без переривань: потік мережі сам опитує карту
    wr(CTRL, rd(CTRL) | CTRL_RST);
    for (int i = 0; i < 100 && (rd(CTRL) & CTRL_RST); ++i) timer::sleep_ms(1);
    wr(IMC, 0xFFFFFFFF);
    (void)rd(ICR);
    wr(CTRL, rd(CTRL) | CTRL_SLU | CTRL_ASDE);

    // MAC-адреса: її вже поклав у регістр RA[0] сам контролер (з EEPROM).
    const uint32_t ral = rd(RAL0), rah = rd(RAH0);
    for (int i = 0; i < 4; ++i) mac_[i] = uint8_t(ral >> (8 * i));
    mac_[4] = uint8_t(rah);
    mac_[5] = uint8_t(rah >> 8);
    wr(RAH0, rah | 0x80000000u);         // RAH.AV: адреса дійсна
    for (int i = 0; i < 128; ++i) wr(MTA + 4 * i, 0);

    // Кільця дескрипторів і буфери (по два 2-КБ буфери на сторінку).
    const uint64_t rx_ring = dma_page(), tx_ring = dma_page();
    if (!rx_ring || !tx_ring) return false;
    rx_ = pmm::phys_to_virt<RxDesc>(rx_ring);
    tx_ = pmm::phys_to_virt<TxDesc>(tx_ring);
    for (int i = 0; i < kRx; i += 2) {
        const uint64_t page = dma_page();
        if (!page) return false;
        for (int k = 0; k < 2; ++k) {
            rx_[i + k] = RxDesc{page + 2048u * k, 0, 0, 0, 0, 0};
            rx_buf_[i + k] = pmm::phys_to_virt<uint8_t>(page + 2048u * k);
        }
    }
    for (int i = 0; i < kTx; i += 2) {
        const uint64_t page = dma_page();
        if (!page) return false;
        for (int k = 0; k < 2; ++k) {
            tx_[i + k] = TxDesc{page + 2048u * k, 0, 0, 0, DD, 0, 0};   // DD: вільний
            tx_buf_[i + k] = pmm::phys_to_virt<uint8_t>(page + 2048u * k);
        }
    }
    wr(RDBAL, uint32_t(rx_ring)); wr(RDBAH, 0);
    wr(RDLEN, kRx * sizeof(RxDesc));
    wr(RDH, 0); wr(RDT, kRx - 1);
    wr(RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);

    wr(TDBAL, uint32_t(tx_ring)); wr(TDBAH, 0);
    wr(TDLEN, kTx * sizeof(TxDesc));
    wr(TDH, 0); wr(TDT, 0);
    wr(TIPG, 10 | (8 << 10) | (6 << 20));                    // проміжки між кадрами (IEEE 802.3)
    wr(TCTL, TCTL_EN | TCTL_PSP | (0x10 << 4) | (0x40 << 12)); // поріг колізій, відстань колізій
    return true;
}

bool E1000::send(const void* frame, uint16_t len) {
    if (len > 1514) return false;
    IrqGuard guard;
    TxDesc& d = tx_[tx_next_];
    for (int i = 0; i < 1000 && !(d.status & DD); ++i) asm volatile("pause");   // чекаємо вільний
    if (!(d.status & DD)) return false;
    const auto* src = static_cast<const uint8_t*>(frame);
    for (uint16_t i = 0; i < len; ++i) tx_buf_[tx_next_][i] = src[i];
    d.length = len < 60 ? 60 : len;
    if (len < 60) for (uint16_t i = len; i < 60; ++i) tx_buf_[tx_next_][i] = 0;
    d.cmd = TXD_EOP | TXD_IFCS | TXD_RS;
    d.status = 0;
    tx_next_ = (tx_next_ + 1) % kTx;
    wr(TDT, uint32_t(tx_next_));
    return true;
}

uint16_t E1000::receive(void* buf, uint16_t cap) {
    RxDesc& d = rx_[rx_next_];
    if (!(d.status & DD)) return 0;
    uint16_t len = 0;
    if ((d.status & EOP) && !d.errors) {
        len = d.length < cap ? d.length : cap;
        auto* dst = static_cast<uint8_t*>(buf);
        for (uint16_t i = 0; i < len; ++i) dst[i] = rx_buf_[rx_next_][i];
    }
    d.status = 0;
    const int done = rx_next_;
    rx_next_ = (rx_next_ + 1) % kRx;
    wr(RDT, uint32_t(done));             // повертаємо дескриптор карті
    return len ? len : receive(buf, cap);  // пропущений (з помилкою) — беремо наступний
}

} // namespace

net::Device* probe() {
    for (uint16_t bus = 0; bus < 256; ++bus)
        for (uint8_t dev = 0; dev < 32; ++dev) {
            const uint32_t id = pci::read32(uint8_t(bus), dev, 0, 0);
            if ((id & 0xFFFF) != 0x8086) continue;
            const uint16_t did = uint16_t(id >> 16);
            // 82540EM (типова карта QEMU) і кілька близьких моделей з тими самими регістрами.
            if (did != 0x100E && did != 0x100F && did != 0x1004 && did != 0x1015) continue;
            auto* d = new E1000;
            if (d->init(uint8_t(bus), dev, 0)) return d;
            delete d;
        }
    return nullptr;
}

} // namespace e1000
