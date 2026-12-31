// Драйвер вбудованого Wi-Fi Intel WiFi Link 5100 / 5300 (у ThinkPad SL500 — 5100 AGN).
//
// Послідовність ініціалізації, формати команд і регістри перенесено з драйвера OpenBSD iwn(4)
// (sys/dev/pci/if_iwn.c, if_iwnreg.h; Copyright (c) 2007-2010 Damien Bergamini, ліцензія ISC:
// дозволено копіювати, змінювати й поширювати зі збереженням цього повідомлення про авторство).
// Регістри — у iwn_regs.h.
//
// Прошивка — iwlwifi-5000-5.ucode з linux-firmware (Intel дозволяє поширювати її без змін;
// текст ліцензії — /initrd/firmware/LICENCE.iwlwifi-firmware).
//
// Як це працює:
//  * переривань не просимо — потік "wifi-intel" сам дивиться в кільце прийому кожну мілісекунду;
//  * спершу запускаємо "ініціалізаційну" прошивку: вона калібрує радіо й віддає результати,
//    потім — робочу прошивку, якій ці результати передаємо;
//  * пошук мереж робить сама прошивка (команда SCAN), ми лише збираємо маяки;
//  * кадри 802.11 будує й шифрує wlan.cpp (як і для USB-адаптера) — адаптер їх лише передає,
//    ключі в прошивку не кладемо.
#include "wifi.hpp"
#include "wifi_hw.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "heap.hpp"
#include "io.hpp"
#include "lock.hpp"
#include "timer.hpp"
#include "scheduler.hpp"
#include "console.hpp"
#include "vfs.hpp"
#include "iwn_regs.h"

extern "C" void* memcpy(void*, const void*, size_t);
extern "C" void* memset(void*, int, size_t);

namespace wifi {
namespace iwl {

namespace {

constexpr uint64_t kVirt = 0xFFFFD00005000000ull;     // куди відображаємо регістри (BAR0, 8 КБ)
constexpr uint64_t k4G = 0x100000000ull;
constexpr int kSlots = 32;                            // буферів команд на чергу (одночасно в дорозі)
constexpr int kCmdQ = 4;                              // черга команд прошивки
constexpr int kDataQ = 0;                             // черга кадрів (Best Effort)
constexpr int kPayloadOff = 256;                      // де в сторінці слота лежить тіло кадру

// ---- Стан -------------------------------------------------------------------------------
volatile uint32_t g_gen = 0;           // покоління потоку (після сну — новий потік, старий виходить)
bool g_found = false;                  // картка є на шині PCI
uint8_t g_bus, g_dev, g_fn;
uint16_t g_pci_dev = 0;
uint8_t g_pcie_cap = 0;
volatile uint8_t* g_mmio = nullptr;
int g_hw_type = 0;
volatile bool g_ready = false;
volatile bool g_scan_requested = false, g_scanning = false, g_scan_paused = false;
const char* g_status = "no adapter";
uint8_t g_mac[6];
uint8_t g_txmask = IWN_ANT_B, g_rxmask = IWN_ANT_AB;
uint16_t g_rfcfg = 0;
uint32_t g_crystal = 0;
char g_domain[5];
bool g_chan_ok[200], g_chan_active[200];
bool g_has_5ghz = false;
// Що прошивка вже знає після останнього RXON (щоб не додавати той самий вузол удруге:
// повторне ADD_NODE для наявного вузла валить прошивку — SYSASSERT, перевірено на SL500).
bool g_prev_valid = false, g_prev_assoc = false;
int g_prev_chan = 0;
uint8_t g_prev_bssid[6];

// Журнал для команди wifi.
char g_log[28][64];
int g_log_count = 0;
void logf(const char* a, uint64_t v = ~0ull, const char* b = nullptr) {
    char* line = g_log[g_log_count < 28 ? g_log_count++ : 27];
    int n = 0;
    for (; *a && n < 40; ++a) line[n++] = *a;
    if (v != ~0ull) {
        line[n++] = ' '; line[n++] = '0'; line[n++] = 'x';
        bool started = false;
        for (int s = 28; s >= 0; s -= 4) {
            const unsigned d = (v >> s) & 0xF;
            if (d || started || s == 0) { started = true; if (n < 60) line[n++] = char(d < 10 ? '0' + d : 'a' + d - 10); }
        }
    }
    if (b) { line[n++] = ' '; for (; *b && n < 62; ++b) line[n++] = *b; }
    line[n] = 0;
}

// ---- Регістри ----------------------------------------------------------------------------
uint32_t rd(uint32_t r) { return *reinterpret_cast<volatile uint32_t*>(g_mmio + r); }
void wr(uint32_t r, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(g_mmio + r) = v; }
void setbits(uint32_t r, uint32_t m) { wr(r, rd(r) | m); }
void clrbits(uint32_t r, uint32_t m) { wr(r, rd(r) & ~m); }
void barrier() { asm volatile("mfence" : : : "memory"); }
void udelay(int us) { while (us-- > 0) io::outb(0x80, 0); }   // запис у порт 0x80 — близько 1 мкс

uint64_t now_ms() { return timer::ticks() * (1000 / timer::kHz); }

template <typename F> bool wait_ms(F cond, int ms) {
    const uint64_t end = now_ms() + uint64_t(ms) + 10;
    while (now_ms() < end) { if (cond()) return true; sched::yield(); }
    return cond();
}

// Доступ до внутрішніх регістрів (periphery) і пам'яті адаптера — лише "розбудивши" його.
bool nic_lock() {
    setbits(IWN_GP_CNTRL, IWN_GP_CNTRL_MAC_ACCESS_REQ);
    for (int i = 0; i < 1000; ++i) {
        if ((rd(IWN_GP_CNTRL) & (IWN_GP_CNTRL_MAC_ACCESS_ENA | IWN_GP_CNTRL_SLEEP)) == IWN_GP_CNTRL_MAC_ACCESS_ENA) return true;
        udelay(10);
    }
    return false;
}
void nic_unlock() { clrbits(IWN_GP_CNTRL, IWN_GP_CNTRL_MAC_ACCESS_REQ); }
uint32_t prph_read(uint32_t a) { wr(IWN_PRPH_RADDR, IWN_PRPH_DWORD | a); barrier(); return rd(IWN_PRPH_RDATA); }
void prph_write(uint32_t a, uint32_t v) { wr(IWN_PRPH_WADDR, IWN_PRPH_DWORD | a); barrier(); wr(IWN_PRPH_WDATA, v); }
void prph_setbits(uint32_t a, uint32_t m) { prph_write(a, prph_read(a) | m); }
void prph_clrbits(uint32_t a, uint32_t m) { prph_write(a, prph_read(a) & ~m); }
uint32_t mem_read(uint32_t a) { wr(IWN_MEM_RADDR, a); barrier(); return rd(IWN_MEM_RDATA); }
void mem_write(uint32_t a, uint32_t v) { wr(IWN_MEM_WADDR, a); barrier(); wr(IWN_MEM_WDATA, v); }

// ---- PCI ---------------------------------------------------------------------------------
uint32_t cfg(uint8_t off) { return pci::read32(g_bus, g_dev, g_fn, off); }
void cfg_write(uint8_t off, uint32_t v) { pci::write32(g_bus, g_dev, g_fn, off, v); }
uint16_t link_control() {                       // регістр Link Control у PCIe (ASPM)
    if (!g_pcie_cap) return 0;
    return uint16_t(cfg(uint8_t(g_pcie_cap + 0x10)));
}

// ---- Пам'ять для DMA ---------------------------------------------------------------------
struct TxRing {
    iwn_tx_desc* desc = nullptr;
    uint64_t desc_phys = 0;
    int cur = 0, queued = 0;
    uint64_t slot_phys[kSlots] = {};
    uint8_t* slot[kSlots] = {};
};
TxRing g_txq[IWN5000_NTXQUEUES];
uint16_t* g_sched = nullptr; uint64_t g_sched_phys = 0;
uint64_t g_kw_phys = 0;
uint32_t* g_rx_desc = nullptr; uint64_t g_rx_desc_phys = 0;
iwn_rx_status* g_rx_stat = nullptr; uint64_t g_rx_stat_phys = 0;
uint8_t* g_rx_buf[IWN_RX_RING_COUNT];
int g_rx_cur = 0;
uint8_t* g_fw_page = nullptr; uint64_t g_fw_page_phys = 0;
bool g_mem_ok = false;

uint64_t dma_pages(uint64_t n) {
    const uint64_t p = pmm::alloc_pages_below(n, k4G);
    if (p) memset(pmm::phys_to_virt<void>(p), 0, n * 4096);
    return p;
}

bool alloc_memory() {
    if (g_mem_ok) return true;
    // Кільця передачі: 256 дескрипторів по 128 байтів = 32 КБ поспіль на кожну з 20 черг.
    for (int q = 0; q < IWN5000_NTXQUEUES; ++q) {
        const uint64_t p = dma_pages(IWN_TX_RING_COUNT * sizeof(iwn_tx_desc) / 4096);
        if (!p) return false;
        g_txq[q].desc_phys = p;
        g_txq[q].desc = pmm::phys_to_virt<iwn_tx_desc>(p);
    }
    const int slotted[2] = {kDataQ, kCmdQ};
    for (int q : slotted)
        for (int s = 0; s < kSlots; ++s) {
            const uint64_t p = dma_pages(1);
            if (!p) return false;
            g_txq[q].slot_phys[s] = p;
            g_txq[q].slot[s] = pmm::phys_to_virt<uint8_t>(p);
        }
    g_sched_phys = dma_pages((IWN5000_SCHEDSZ + 4095) / 4096);    // 1 КБ вирівнювання — є (сторінки)
    g_kw_phys = dma_pages(1);
    const uint64_t rx = dma_pages(1);                              // дескриптори прийому + стан
    g_fw_page_phys = dma_pages(1);
    if (!g_sched_phys || !g_kw_phys || !rx || !g_fw_page_phys) return false;
    g_sched = pmm::phys_to_virt<uint16_t>(g_sched_phys);
    g_rx_desc_phys = rx; g_rx_desc = pmm::phys_to_virt<uint32_t>(rx);
    g_rx_stat_phys = rx + 1024; g_rx_stat = pmm::phys_to_virt<iwn_rx_status>(rx + 1024);
    g_fw_page = pmm::phys_to_virt<uint8_t>(g_fw_page_phys);
    for (int i = 0; i < IWN_RX_RING_COUNT; ++i) {
        const uint64_t p = dma_pages(1);
        if (!p) return false;
        g_rx_buf[i] = pmm::phys_to_virt<uint8_t>(p);
        g_rx_desc[i] = uint32_t(p >> 8);                          // буфер вирівняний на 256 байтів
    }
    g_mem_ok = true;
    return true;
}

// ---- EEPROM ------------------------------------------------------------------------------
bool eeprom_lock() {
    for (int i = 0; i < 100; ++i) {
        setbits(IWN_HW_IF_CONFIG, IWN_HW_IF_CONFIG_EEPROM_LOCKED);
        for (int t = 0; t < 100; ++t) {
            if (rd(IWN_HW_IF_CONFIG) & IWN_HW_IF_CONFIG_EEPROM_LOCKED) return true;
            udelay(10);
        }
    }
    return false;
}
void eeprom_unlock() { clrbits(IWN_HW_IF_CONFIG, IWN_HW_IF_CONFIG_EEPROM_LOCKED); }

bool read_prom(uint32_t addr, void* data, int count) {     // addr — у 16-бітних словах
    auto* out = static_cast<uint8_t*>(data);
    for (; count > 0; count -= 2, ++addr) {
        wr(IWN_EEPROM, addr << 2);
        uint32_t val = 0;
        int t;
        for (t = 0; t < 10; ++t) { val = rd(IWN_EEPROM); if (val & IWN_EEPROM_READ_VALID) break; udelay(5); }
        if (t == 10) return false;
        *out++ = uint8_t(val >> 16);
        if (count > 1) *out++ = uint8_t(val >> 24);
    }
    return true;
}

// ---- Живлення ----------------------------------------------------------------------------
bool clock_wait() {
    setbits(IWN_GP_CNTRL, IWN_GP_CNTRL_INIT_DONE);
    for (int i = 0; i < 2500; ++i) {
        if (rd(IWN_GP_CNTRL) & IWN_GP_CNTRL_MAC_CLOCK_READY) return true;
        udelay(10);
    }
    return false;
}

bool apm_init() {
    setbits(IWN_GIO_CHICKEN, IWN_GIO_CHICKEN_DIS_L0S_TIMER);
    setbits(IWN_GIO_CHICKEN, IWN_GIO_CHICKEN_L1A_NO_L0S_RX);
    setbits(IWN_DBG_HPET_MEM, 0xffff0000);
    setbits(IWN_HW_IF_CONFIG, IWN_HW_IF_CONFIG_HAP_WAKE_L1A);
    if (link_control() & 2) setbits(IWN_GIO, IWN_GIO_L0S_ENA);   // ASPM L1 увімкнено
    else clrbits(IWN_GIO, IWN_GIO_L0S_ENA);
    setbits(IWN_ANA_PLL, IWN_ANA_PLL_INIT);
    if (!clock_wait()) { logf("clock did not start"); return false; }
    if (!nic_lock()) { logf("no access to adapter (apm)"); return false; }
    prph_write(IWN_APMG_CLK_EN, IWN_APMG_CLK_CTRL_DMA_CLK_RQT);
    udelay(20);
    prph_setbits(IWN_APMG_PCI_STT, IWN_APMG_PCI_STT_L1A_DIS);
    nic_unlock();
    return true;
}

void apm_stop() {
    setbits(IWN_RESET, IWN_RESET_STOP_MASTER);
    for (int i = 0; i < 100 && !(rd(IWN_RESET) & IWN_RESET_MASTER_DISABLED); ++i) udelay(10);
    setbits(IWN_RESET, IWN_RESET_SW);
    udelay(10);
    clrbits(IWN_GP_CNTRL, IWN_GP_CNTRL_INIT_DONE);
}

bool hw_prepare() {
    setbits(IWN_HW_IF_CONFIG, IWN_HW_IF_CONFIG_NIC_READY);
    for (int i = 0; i < 5; ++i) { if (rd(IWN_HW_IF_CONFIG) & IWN_HW_IF_CONFIG_NIC_READY) return true; udelay(10); }
    setbits(IWN_HW_IF_CONFIG, IWN_HW_IF_CONFIG_PREPARE);
    int i;
    for (i = 0; i < 15000; ++i) { if (!(rd(IWN_HW_IF_CONFIG) & IWN_HW_IF_CONFIG_PREPARE_DONE)) break; udelay(10); }
    if (i == 15000) return false;
    setbits(IWN_HW_IF_CONFIG, IWN_HW_IF_CONFIG_NIC_READY);
    for (i = 0; i < 5; ++i) { if (rd(IWN_HW_IF_CONFIG) & IWN_HW_IF_CONFIG_NIC_READY) return true; udelay(10); }
    return false;
}

bool nic_config() {
    if (IWN_RFCFG_TYPE(g_rfcfg) < 3)
        setbits(IWN_HW_IF_CONFIG, IWN_RFCFG_TYPE(g_rfcfg) | IWN_RFCFG_STEP(g_rfcfg) | IWN_RFCFG_DASH(g_rfcfg));
    setbits(IWN_HW_IF_CONFIG, IWN_HW_IF_CONFIG_RADIO_SI | IWN_HW_IF_CONFIG_MAC_SI);
    if (!nic_lock()) return false;
    prph_setbits(IWN_APMG_PS, IWN_APMG_PS_EARLY_PWROFF_DIS);
    nic_unlock();
    return true;
}

bool read_eeprom() {
    if (!apm_init()) return false;
    if ((rd(IWN_EEPROM_GP) & 7) == 0) { logf("EEPROM: bad signature"); return false; }
    if (!eeprom_lock()) { logf("EEPROM: locked by someone else"); return false; }
    uint16_t sku = 0, base = 0;
    bool ok = read_prom(IWN_EEPROM_SKU_CAP, &sku, 2) && read_prom(IWN_EEPROM_RFCFG, &g_rfcfg, 2) &&
              read_prom(IWN_EEPROM_MAC, g_mac, 6) && read_prom(IWN5000_EEPROM_REG, &base, 2);
    if (ok) {
        read_prom(base + IWN5000_EEPROM_DOMAIN, g_domain, 4);
        g_domain[4] = 0;
        for (int b = 0; b < 5; ++b) {                     // смуги по 20 МГц: 2,4 ГГц і чотири на 5 ГГц
            iwn_eeprom_chan ch[IWN_MAX_CHAN_PER_BAND];
            const iwn_chan_band& band = iwn_bands[b];
            if (!read_prom(base + iwn5000_regulatory_bands[b], ch, band.nchan * int(sizeof(iwn_eeprom_chan)))) continue;
            for (int i = 0; i < band.nchan; ++i) {
                const int c = band.chan[i];
                if (!(ch[i].flags & IWN_EEPROM_CHAN_VALID)) continue;
                if (b > 0 && c <= 14) continue;           // канали 4,9 ГГц (7, 8, 11...) не беремо
                g_chan_ok[c] = true;
                g_chan_active[c] = (ch[i].flags & IWN_EEPROM_CHAN_ACTIVE) != 0;
                if (b > 0) g_has_5ghz = true;
            }
        }
        uint16_t cal = 0;
        read_prom(IWN5000_EEPROM_CAL, &cal, 2);
        read_prom(uint32_t(cal) + IWN5000_EEPROM_CRYSTAL, &g_crystal, 4);
    }
    apm_stop();
    eeprom_unlock();
    if (!ok) { logf("EEPROM: read failed"); return false; }
    // У 5100 у ПЗП записані неправильні антени — як у iwn, задаємо самі.
    if (g_hw_type == IWN_HW_REV_TYPE_5100) { g_txmask = IWN_ANT_B; g_rxmask = IWN_ANT_AB; }
    else { g_txmask = uint8_t(IWN_RFCFG_TXANTMSK(g_rfcfg)); g_rxmask = uint8_t(IWN_RFCFG_RXANTMSK(g_rfcfg)); }
    if (!g_txmask) g_txmask = IWN_ANT_B;
    if (!g_rxmask) g_rxmask = IWN_ANT_AB;
    logf("EEPROM ok, radio config", g_rfcfg);
    return true;
}

int nrx() { return ((g_rxmask >> 2) & 1) + ((g_rxmask >> 1) & 1) + (g_rxmask & 1); }
uint8_t txant() { return uint8_t(IWN_LSB(g_txmask)); }

// ---- Прошивка ----------------------------------------------------------------------------
struct FwPart { const uint8_t* text = nullptr; uint32_t textsz = 0; const uint8_t* data = nullptr; uint32_t datasz = 0; };
uint8_t* g_fw = nullptr;
FwPart g_fw_main, g_fw_init;
char g_fw_name[40];

bool read_firmware() {
    if (g_fw) return true;
    const char* path = "/initrd/firmware/iwlwifi-5000-5.ucode";
    vfs::Entry e;
    if (!vfs::stat(path, e) || e.size < 128 || e.size > 1024 * 1024) { logf("firmware file missing"); return false; }
    g_fw = static_cast<uint8_t*>(heap::alloc(size_t(e.size)));
    if (!g_fw) return false;
    const int64_t n = vfs::read(path, 0, g_fw, e.size);
    if (n != int64_t(e.size)) { logf("firmware: read error"); heap::free(g_fw); g_fw = nullptr; return false; }
    iwn_fw_tlv_hdr hdr;
    memcpy(&hdr, g_fw, sizeof(hdr));
    if (hdr.zero != 0 || hdr.signature != IWN_FW_SIGNATURE) { logf("firmware: unknown format"); heap::free(g_fw); g_fw = nullptr; return false; }
    int k = 0;
    for (; k < 38 && hdr.descr[k] && hdr.descr[k] != '\n'; ++k) g_fw_name[k] = char(hdr.descr[k]);
    g_fw_name[k] = 0;
    const uint8_t* p = g_fw + sizeof(hdr);
    const uint8_t* end = g_fw + e.size;
    while (p + sizeof(iwn_fw_tlv) <= end) {
        iwn_fw_tlv t;
        memcpy(&t, p, sizeof(t));
        p += sizeof(t);
        if (p + t.len > end) break;
        if (t.alt == 0) {
            switch (t.type) {
            case IWN_FW_TLV_MAIN_TEXT: g_fw_main.text = p; g_fw_main.textsz = t.len; break;
            case IWN_FW_TLV_MAIN_DATA: g_fw_main.data = p; g_fw_main.datasz = t.len; break;
            case IWN_FW_TLV_INIT_TEXT: g_fw_init.text = p; g_fw_init.textsz = t.len; break;
            case IWN_FW_TLV_INIT_DATA: g_fw_init.data = p; g_fw_init.datasz = t.len; break;
            default: break;
            }
        }
        p += (t.len + 3) & ~3u;
    }
    if (!g_fw_main.text || !g_fw_main.data || !g_fw_init.text || !g_fw_init.data) {
        logf("firmware: parts missing"); heap::free(g_fw); g_fw = nullptr; return false;
    }
    logf("firmware:", ~0ull, g_fw_name);
    return true;
}

// Шматок прошивки у внутрішню пам'ять адаптера через службовий канал DMA (по сторінці).
bool load_section(uint32_t dst, const uint8_t* src, uint32_t size) {
    for (uint32_t off = 0; off < size; off += 4096) {
        const uint32_t n = size - off < 4096 ? size - off : 4096;
        memcpy(g_fw_page, src + off, n);
        barrier();
        wr(IWN_INT, IWN_INT_FH_TX);
        wr(IWN_FH_INT, IWN_FH_INT_TX);
        if (!nic_lock()) { logf("firmware: no access"); return false; }
        wr(IWN_FH_TX_CONFIG(IWN_SRVC_DMACHNL), IWN_FH_TX_CONFIG_DMA_PAUSE);
        wr(IWN_FH_SRAM_ADDR(IWN_SRVC_DMACHNL), dst + off);
        wr(IWN_FH_TFBD_CTRL0(IWN_SRVC_DMACHNL), uint32_t(g_fw_page_phys));
        wr(IWN_FH_TFBD_CTRL1(IWN_SRVC_DMACHNL), n);
        wr(IWN_FH_TXBUF_STATUS(IWN_SRVC_DMACHNL),
           IWN_FH_TXBUF_STATUS_TBNUM(1) | IWN_FH_TXBUF_STATUS_TBIDX(1) | IWN_FH_TXBUF_STATUS_TFBD_VALID);
        wr(IWN_FH_TX_CONFIG(IWN_SRVC_DMACHNL), IWN_FH_TX_CONFIG_DMA_ENA | IWN_FH_TX_CONFIG_CIRQ_HOST_ENDTFD);
        nic_unlock();
        const bool done = wait_ms([] { return (rd(IWN_INT) & IWN_INT_FH_TX) || (rd(IWN_FH_INT) & IWN_FH_INT_TX); }, 500);
        wr(IWN_INT, IWN_INT_FH_TX);
        wr(IWN_FH_INT, IWN_FH_INT_TX);
        if (!done) { logf("firmware: DMA timeout at", dst + off); return false; }
    }
    return true;
}

// ---- Прийом ------------------------------------------------------------------------------
// Кадри 802.11 з кільця прийому копіюємо в чергу: протоколу (wlan.cpp) віддаємо їх пізніше,
// поза очікуванням відповіді на команду (wlan сам може надіслати команду — тоді було б вкладення).
struct RxFrame { int len; int rssi; int chan; uint8_t data[2400]; };
constexpr int kRxQueue = 24;
RxFrame g_rxq[kRxQueue];
int g_rxq_head = 0, g_rxq_count = 0;

iwn_rx_stat g_last_stat;
bool g_last_valid = false;
volatile bool g_alive = false, g_alive_ok = false, g_calib_done = false, g_scan_stop = false, g_radio_off = false;
uint8_t g_alive_type = 0;
uint32_t g_errptr = 0;
bool g_acked[IWN_TX_RING_COUNT];
uint8_t g_ack_status[IWN_TX_RING_COUNT];
uint64_t g_frames = 0, g_rx_errors = 0, g_tx_ok = 0, g_tx_fail = 0, g_dropped = 0;
uint8_t g_last_fail = 0;

// Що приходило від точки доступу і чим закінчувались передачі — для команди wifi.
struct Trace { uint8_t fc0, fc1; uint16_t len; uint32_t flags; int8_t rssi; };
Trace g_rx_trace[10]; int g_rx_trace_n = 0;
struct TxTrace { uint8_t status, tries; };
TxTrace g_tx_trace[8]; int g_tx_trace_n = 0;
uint8_t g_trace_bssid[6]; bool g_trace_on = false;

struct Calib { int len = 0; uint8_t buf[1024]; };
Calib g_calib[5];

void update_sched(int qid, int idx, uint8_t id, uint16_t len) {
    uint16_t* w = &g_sched[qid * IWN5000_SCHED_COUNT + idx];
    *w = uint16_t(id << 12 | (len + 8));
    if (idx < IWN_SCHED_WINSZ) w[IWN_TX_RING_COUNT] = *w;
}
void reset_sched(int qid, int idx) {
    uint16_t* w = &g_sched[qid * IWN5000_SCHED_COUNT + idx];
    *w = uint16_t((*w & 0xf000) | 1);
    if (idx < IWN_SCHED_WINSZ) w[IWN_TX_RING_COUNT] = *w;
}

int rssi_of(const iwn_rx_stat& st) {
    iwn5000_rx_phystat phy;
    memcpy(&phy, st.phybuf, sizeof(phy));
    const int agc = int((phy.agc >> 9) & 0x7f);
    int r = phy.rssi[0] & 0xff;
    if ((phy.rssi[1] & 0xff) > r) r = phy.rssi[1] & 0xff;
    if ((phy.rssi[2] & 0xff) > r) r = phy.rssi[2] & 0xff;
    return r - agc - IWN_RSSI_TO_DBM;
}

void handle(const uint8_t* buf) {
    iwn_rx_desc d;
    memcpy(&d, buf, sizeof(d));
    const uint8_t* body = buf + sizeof(d);
    const uint32_t dlen = d.len & IWN_RX_DESC_LEN_MASK;
    if (!(d.qid & 0x80) && (d.qid & 0xf) == kCmdQ) {          // відповідь на нашу команду
        g_ack_status[d.idx] = dlen > 4 ? body[0] : 0;
        g_acked[d.idx] = true;
    }
    switch (d.type) {
    case IWN_UC_READY: {
        iwn_ucode_info uc;
        memcpy(&uc, body, sizeof(uc));
        g_alive_ok = uc.valid == 1;
        g_alive_type = uc.subtype;
        g_errptr = uc.errptr;
        g_alive = true;
        break;
    }
    case IWN_RX_PHY:
        memcpy(&g_last_stat, body, sizeof(g_last_stat));
        g_last_valid = true;
        break;
    case IWN_MPDU_RX_DONE: {
        if (!g_last_valid) break;
        g_last_valid = false;
        iwn_rx_mpdu m;
        memcpy(&m, body, sizeof(m));
        const int len = m.len;
        if (len < 10 || len > 2400 || int(sizeof(d) + sizeof(m)) + len + 4 > 4096) { ++g_rx_errors; break; }
        const uint8_t* frame = body + sizeof(m);
        uint32_t flags;
        memcpy(&flags, frame + len, 4);
        if (g_trace_on && len >= 24 && !(((frame[0] >> 2) & 3) == 0 && (frame[0] >> 4) == 8)) {   // без маяків
            bool from = true;
            for (int k = 0; k < 6; ++k) if (frame[10 + k] != g_trace_bssid[k]) from = false;
            if (from) {
                Trace& t = g_rx_trace[g_rx_trace_n % 10];
                t.fc0 = frame[0]; t.fc1 = frame[1]; t.len = uint16_t(len); t.flags = flags; t.rssi = int8_t(rssi_of(g_last_stat));
                ++g_rx_trace_n;
            }
        }
        if ((flags & IWN_RX_NOERROR) != IWN_RX_NOERROR) { ++g_rx_errors; break; }
        ++g_frames;
        if (g_rxq_count == kRxQueue) { ++g_dropped; break; }
        RxFrame& f = g_rxq[(g_rxq_head + g_rxq_count) % kRxQueue];
        f.len = len;
        f.rssi = rssi_of(g_last_stat);
        f.chan = g_last_stat.chan;
        memcpy(f.data, frame, size_t(len));
        ++g_rxq_count;
        break;
    }
    case IWN_TX_DONE: {
        if ((d.qid & 0xf) != kDataQ) break;
        iwn5000_tx_stat st;
        memcpy(&st, body, sizeof(st));
        const uint8_t status = uint8_t(st.stat.status & 0xff);
        if (status == IWN_TX_STATUS_SUCCESS || status == IWN_TX_STATUS_DIRECT_DONE) ++g_tx_ok;
        else { ++g_tx_fail; g_last_fail = status; }
        if (g_trace_on) { g_tx_trace[g_tx_trace_n % 8] = {status, st.ackfailcnt}; ++g_tx_trace_n; }
        IrqGuard g;
        reset_sched(kDataQ, d.idx);
        if (g_txq[kDataQ].queued > 0) --g_txq[kDataQ].queued;
        break;
    }
    case IWN_STOP_SCAN:
        g_scan_stop = true;
        break;
    case IWN5000_CALIBRATION_RESULT: {
        if (g_calib_done) break;
        const int len = int(dlen) - 4;
        if (len <= 0) break;
        int idx = -1;
        switch (body[0]) {
        case IWN5000_PHY_CALIB_LO: idx = 1; break;
        case IWN5000_PHY_CALIB_TX_IQ: idx = 2; break;
        case IWN5000_PHY_CALIB_TX_IQ_PERIODIC: idx = 3; break;
        case IWN5000_PHY_CALIB_BASE_BAND: idx = 4; break;
        default: break;
        }
        if (idx < 0) break;
        if (len > int(sizeof(g_calib[idx].buf))) { logf("calibration result too big", uint64_t(len)); break; }
        memcpy(g_calib[idx].buf, body, size_t(len));
        g_calib[idx].len = len;
        break;
    }
    case IWN5000_CALIBRATION_DONE:
        g_calib_done = true;
        break;
    case IWN_STATE_CHANGED: {
        uint32_t s;
        memcpy(&s, body, 4);
        g_radio_off = (s & 1) != 0;
        break;
    }
    default:
        break;
    }
}

volatile bool g_fatal = false;

// Прошивка впала: її журнал помилки лежить у внутрішній пам'яті — для команди wifi.
void dump_error() {
    if (g_errptr < IWN_FW_DATA_BASE || g_errptr + sizeof(iwn_fw_dump) > IWN_FW_DATA_BASE + IWN5000_FW_DATA_MAXSZ) return;
    if (!nic_lock()) return;
    uint32_t w[sizeof(iwn_fw_dump) / 4];
    for (unsigned i = 0; i < sizeof(w) / 4; ++i) w[i] = mem_read(g_errptr + i * 4);
    nic_unlock();
    iwn_fw_dump d;
    memcpy(&d, w, sizeof(d));
    if (!d.valid) return;
    const unsigned n = sizeof(iwn_fw_errmsg) / sizeof(iwn_fw_errmsg[0]);
    logf("firmware error", d.id, d.id < n ? iwn_fw_errmsg[d.id] : "?");
    logf("  at", d.pc);
}

volatile bool g_in_cmd = false;      // чекаємо відповіді на команду: кільце розбираємо до кінця

int rx_poll() {
    const uint32_t ints = rd(IWN_INT);
    if (ints == 0xffffffff) return 0;                  // картки вже нема (сон?)
    if (ints & (IWN_INT_SW_ERR | IWN_INT_HW_ERR)) {
        wr(IWN_INT, ints & (IWN_INT_SW_ERR | IWN_INT_HW_ERR));
        if (!g_fatal) { logf("firmware crashed, flags", ints); dump_error(); }
        g_fatal = true;
    }
    if (ints & IWN_INT_RF_TOGGLED) wr(IWN_INT, IWN_INT_RF_TOGGLED);
    if (ints & (IWN_INT_FH_RX | IWN_INT_SW_RX)) { wr(IWN_INT, ints & (IWN_INT_FH_RX | IWN_INT_SW_RX)); wr(IWN_FH_INT, IWN_FH_INT_RX); }
    const int hw = *reinterpret_cast<volatile uint16_t*>(&g_rx_stat->closed_count) & (IWN_RX_RING_COUNT - 1);
    barrier();                                         // спершу індекс, потім вміст буферів
    int done = 0;
    while (g_rx_cur != hw) {
        if (g_rxq_count == kRxQueue && !g_in_cmd) break;   // черга кадрів повна — спершу віддати wlan
        handle(g_rx_buf[g_rx_cur]);
        g_rx_cur = (g_rx_cur + 1) % IWN_RX_RING_COUNT;
        ++done;
    }
    if (done) {
        // Звільнені буфери — знову адаптеру (до останнього розібраного, кратно 8).
        const int w = g_rx_cur == 0 ? IWN_RX_RING_COUNT - 1 : g_rx_cur - 1;
        wr(IWN_FH_RX_WPTR, uint32_t(w & ~7));
    }
    return done;
}

// ---- Команди прошивці --------------------------------------------------------------------
bool cmd(uint8_t code, const void* data, int size, bool wait = true) {
    if (size + 4 > 4000) return false;
    TxRing& r = g_txq[kCmdQ];
    int my;
    {
        IrqGuard g;
        my = r.cur;
        uint8_t* p = r.slot[my % kSlots];
        p[0] = code; p[1] = 0; p[2] = uint8_t(my); p[3] = kCmdQ;
        if (size) memcpy(p + 4, data, size_t(size));
        iwn_tx_desc& d = r.desc[my];
        memset(&d, 0, sizeof(d));
        d.nsegs = 1;
        d.segs[0].addr = uint32_t(r.slot_phys[my % kSlots]);
        d.segs[0].len = uint16_t((4 + size) << 4);
        update_sched(kCmdQ, my, 0, 0);
        g_acked[my] = false;
        r.cur = (r.cur + 1) % IWN_TX_RING_COUNT;
        barrier();
        wr(IWN_HBUS_TARG_WRPTR, uint32_t(kCmdQ << 8 | r.cur));
    }
    if (!wait) return true;
    const bool was = g_in_cmd;
    g_in_cmd = true;
    const bool ok = wait_ms([my] { rx_poll(); return g_acked[my] || g_fatal; }, 1000) && g_acked[my];
    g_in_cmd = was;
    if (ok) return true;
    logf("no answer to command", code);
    return false;
}

bool add_node(const uint8_t mac[6], uint8_t id, bool cck) {
    iwn_node_info node;
    memset(&node, 0, sizeof(node));
    memcpy(node.macaddr, mac, 6);
    node.id = id;
    if (!cmd(IWN_CMD_ADD_NODE, &node, sizeof(node))) return false;
    // Таблиця швидкостей для повторів: широкомовні й службові — найнижча швидкість,
    // точка доступу — з 24 Мбіт/с і далі вниз.
    iwn_cmd_link_quality lq;
    memset(&lq, 0, sizeof(lq));
    lq.id = id;
    lq.antmsk_1stream = txant();
    lq.antmsk_2stream = IWN_ANT_AB;
    lq.ampdu_max = IWN_AMPDU_MAX_NO_AGG;
    lq.ampdu_threshold = 3;
    lq.ampdu_limit = 4000;
    static const uint8_t bss24[IWN_MAX_TX_RETRIES] = {8, 8, 7, 7, 6, 6, 3, 4, 2, 1, 0, 0, 0, 0, 0, 0};   // 24,24,18,18,12,12,11,6,5.5,2,1...
    static const uint8_t bss5[IWN_MAX_TX_RETRIES]  = {8, 8, 7, 7, 6, 6, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4};   // 24..6 (без CCK)
    for (int i = 0; i < IWN_MAX_TX_RETRIES; ++i) {
        int ridx;
        if (id == IWN5000_ID_BROADCAST) ridx = cck ? IWN_RIDX_CCK1 : IWN_RIDX_OFDM6;
        else ridx = cck ? bss24[i] : bss5[i];
        lq.retry[i].plcp = iwn_rates[ridx].plcp;
        lq.retry[i].rflags = uint8_t(iwn_rates[ridx].flags | IWN_RFLAG_ANT(txant()));
    }
    return cmd(IWN_CMD_LINK_QUALITY, &lq, sizeof(lq));
}

bool set_txpower() {
    iwn5000_cmd_txpower c;
    memset(&c, 0, sizeof(c));
    c.global_limit = 2 * IWN5000_TXPOWER_MAX_DBM;
    c.flags = IWN5000_TXPOWER_NO_CLOSED;
    c.srv_limit = IWN5000_TXPOWER_AUTO;
    return cmd(IWN_CMD_TXPOWER_DBM, &c, sizeof(c));
}

bool set_power_cam() {                     // без енергозбереження: адаптер завжди слухає
    iwn_pmgt_cmd c;
    memset(&c, 0, sizeof(c));
    if (!(link_control() & 1)) c.flags |= IWN_PS_PCI_PMGT;
    return cmd(IWN_CMD_SET_POWER_MODE, &c, sizeof(c));
}

// ---- Запуск адаптера ---------------------------------------------------------------------
void reset_rings() {
    for (auto& q : g_txq) { memset(q.desc, 0, IWN_TX_RING_COUNT * sizeof(iwn_tx_desc)); q.cur = 0; q.queued = 0; }
    memset(g_rx_stat, 0, sizeof(*g_rx_stat));
    g_rx_cur = 0;
    g_rxq_count = 0;
    g_last_valid = false;
}

void hw_stop() {
    wr(IWN_RESET, IWN_RESET_NEVO);
    wr(IWN_INT_MASK, 0);
    wr(IWN_INT, 0xffffffff);
    wr(IWN_FH_INT, 0xffffffff);
    nic_unlock();
    if (nic_lock()) {
        prph_write(IWN5000_SCHED_TXFACT, 0);
        for (int ch = 0; ch < IWN5000_NDMACHNLS; ++ch) {
            wr(IWN_FH_TX_CONFIG(ch), 0);
            for (int t = 0; t < 200 && !(rd(IWN_FH_TX_STATUS) & IWN_FH_TX_STATUS_IDLE(ch)); ++t) udelay(10);
        }
        wr(IWN_FH_RX_CONFIG, 0);
        for (int t = 0; t < 1000 && !(rd(IWN_FH_RX_STATUS) & IWN_FH_RX_STATUS_IDLE); ++t) udelay(10);
        nic_unlock();
    }
    if (nic_lock()) { prph_write(IWN_APMG_CLK_DIS, IWN_APMG_CLK_CTRL_DMA_CLK_RQT); nic_unlock(); }
    udelay(5);
    apm_stop();
}

bool post_alive();

bool hw_init() {
    wr(IWN_INT, 0xffffffff);
    reset_rings();
    if (!apm_init()) return false;
    if (!nic_lock()) return false;
    prph_clrbits(IWN_APMG_PS, IWN_APMG_PS_PWR_SRC_MASK);       // живлення від VMAIN
    nic_unlock();
    if (!nic_config()) return false;

    if (!nic_lock()) return false;                             // кільце прийому
    wr(IWN_FH_RX_CONFIG, 0);
    wr(IWN_FH_RX_WPTR, 0);
    wr(IWN_FH_RX_BASE, uint32_t(g_rx_desc_phys >> 8));
    wr(IWN_FH_STATUS_WPTR, uint32_t(g_rx_stat_phys >> 4));
    wr(IWN_FH_RX_CONFIG, IWN_FH_RX_CONFIG_ENA | IWN_FH_RX_CONFIG_IGN_RXF_EMPTY | IWN_FH_RX_CONFIG_IRQ_DST_HOST |
                         IWN_FH_RX_CONFIG_SINGLE_FRAME | IWN_FH_RX_CONFIG_RB_TIMEOUT(0x11) |
                         IWN_FH_RX_CONFIG_NRBD(IWN_RX_RING_COUNT_LOG));
    nic_unlock();
    wr(IWN_FH_RX_WPTR, (IWN_RX_RING_COUNT - 1) & ~7);

    if (!nic_lock()) return false;                             // кільця передачі
    prph_write(IWN5000_SCHED_TXFACT, 0);
    wr(IWN_FH_KW_ADDR, uint32_t(g_kw_phys >> 4));
    for (int q = 0; q < IWN5000_NTXQUEUES; ++q) wr(IWN_FH_CBBC_QUEUE(q), uint32_t(g_txq[q].desc_phys >> 8));
    nic_unlock();
    for (int ch = 0; ch < IWN5000_NDMACHNLS; ++ch)
        wr(IWN_FH_TX_CONFIG(ch), IWN_FH_TX_CONFIG_DMA_ENA | IWN_FH_TX_CONFIG_DMA_CREDIT_ENA);

    wr(IWN_UCODE_GP1_CLR, IWN_UCODE_GP1_RFKILL);
    wr(IWN_UCODE_GP1_CLR, IWN_UCODE_GP1_CMD_BLOCKED);
    wr(IWN_INT, 0xffffffff);
    wr(IWN_INT_COALESCING, 512 / 8);
    wr(IWN_INT_MASK, 0);                                       // без переривань: опитуємо самі
    wr(IWN_UCODE_GP1_CLR, IWN_UCODE_GP1_RFKILL);
    wr(IWN_UCODE_GP1_CLR, IWN_UCODE_GP1_RFKILL);

    g_prev_valid = false;                                      // нова прошивка — таблиця вузлів порожня
    const FwPart& fw = g_calib_done ? g_fw_main : g_fw_init;
    if (!load_section(IWN_FW_TEXT_BASE, fw.text, fw.textsz)) return false;
    if (!load_section(IWN_FW_DATA_BASE, fw.data, fw.datasz)) return false;
    g_alive = false;
    g_fatal = false;
    wr(IWN_RESET, 0);                                          // "Пуск"
    if (!wait_ms([] { rx_poll(); return g_alive; }, 1000)) {
        logf(g_calib_done ? "main firmware did not start, int" : "init firmware did not start, int", rd(IWN_INT));
        return false;
    }
    if (!g_alive_ok) { logf("firmware reports a failure"); return false; }
    logf(g_alive_type == IWN_UCODE_INIT ? "init firmware alive" : "main firmware alive");
    return post_alive();
}

bool post_alive() {
    if (!nic_lock()) return false;
    const uint32_t base = prph_read(IWN_SCHED_SRAM_ADDR);
    for (uint32_t i = 0; i < IWN5000_SCHED_CTX_LEN / 4; ++i) mem_write(base + IWN5000_SCHED_CTX_OFF + i * 4, 0);
    prph_write(IWN5000_SCHED_DRAM_ADDR, uint32_t(g_sched_phys >> 10));
    prph_write(IWN5000_SCHED_CHAINEXT_EN, 0);
    setbits(IWN_FH_TX_CHICKEN, IWN_FH_TX_CHICKEN_SCHED_RETRY);
    prph_write(IWN5000_SCHED_QCHAIN_SEL, 0xfffef);
    prph_write(IWN5000_SCHED_AGGR_SEL, 0);
    for (int q = 0; q < IWN5000_NTXQUEUES; ++q) {
        prph_write(IWN5000_SCHED_QUEUE_RDPTR(q), 0);
        wr(IWN_HBUS_TARG_WRPTR, uint32_t(q << 8));
        mem_write(base + IWN5000_SCHED_QUEUE_OFFSET(q), 0);
        mem_write(base + IWN5000_SCHED_QUEUE_OFFSET(q) + 4, IWN_SCHED_LIMIT << 16 | IWN_SCHED_WINSZ);
    }
    prph_write(IWN5000_SCHED_INTR_MASK, 0xfffff);
    prph_write(IWN5000_SCHED_TXFACT, 0xff);
    static const uint8_t qid2fifo[] = {3, 2, 1, 0, 7, 5, 6};
    for (int q = 0; q < 7; ++q) prph_write(IWN5000_SCHED_QUEUE_STATUS(q), IWN5000_TXQ_STATUS_ACTIVE | qid2fifo[q]);
    nic_unlock();

    iwn5000_wimax_coex wimax;
    memset(&wimax, 0, sizeof(wimax));
    if (!cmd(IWN5000_CMD_WIMAX_COEX, &wimax, sizeof(wimax))) return false;
    if (g_hw_type != IWN_HW_REV_TYPE_5150) {
        iwn5000_phy_calib_crystal c;
        memset(&c, 0, sizeof(c));
        c.code = IWN5000_PHY_CALIB_CRYSTAL;
        c.ngroups = 1;
        c.isvalid = 1;
        c.cap_pin[0] = uint8_t(g_crystal & 0xff);
        c.cap_pin[1] = uint8_t((g_crystal >> 16) & 0xff);
        if (!cmd(IWN_CMD_PHY_CALIB, &c, sizeof(c))) return false;
    }
    if (!g_calib_done) {
        // Ініціалізаційна прошивка: попросити калібрування, зібрати результати, перезапуститись.
        iwn5000_calib_config c;
        memset(&c, 0, sizeof(c));
        c.ucode.once.enable = 0xffffffff;
        c.ucode.once.start = 0xffffffff;
        c.ucode.once.send = 0xffffffff;
        c.ucode.flags = 0xffffffff;
        if (!cmd(IWN5000_CMD_CALIB_CONFIG, &c, sizeof(c))) return false;
        if (!wait_ms([] { rx_poll(); return g_calib_done || g_fatal; }, 2000) || !g_calib_done) {
            logf("calibration did not finish");
            return false;
        }
        int n = 0;
        for (auto& r : g_calib) if (r.len) ++n;
        logf("calibration done, results", uint64_t(n));
        hw_stop();
        return hw_init();
    }
    for (auto& r : g_calib)
        if (r.len && !cmd(IWN_CMD_PHY_CALIB, r.buf, r.len)) return false;
    return true;
}

// ---- Налаштування радіо (RXON) -----------------------------------------------------------
iwn_rxon g_rxon;
int g_channel = 1;
uint8_t g_bssid[6];
bool g_joined = false, g_assoc = false;
uint16_t g_aid = 0;
uint64_t g_bcn_tsf = 0;
uint16_t g_bcn_int = 100;


bool rxon_commit() {
    const bool g24 = g_channel <= 14;
    // Повний RXON зі зміною каналу/точки або з виходом із мережі стирає таблицю вузлів;
    // RXON, що лише додає "асоційовано", її зберігає (так поводяться iwn і Linux iwlwifi).
    const bool same_place = g_prev_valid && g_prev_chan == g_channel &&
                            !__builtin_memcmp(g_prev_bssid, g_joined ? g_bssid : (const uint8_t*)"\0\0\0\0\0\0", 6);
    const bool cleared = !same_place || (g_prev_assoc && !g_assoc);
    const bool add_bss = g_assoc && (cleared || !g_prev_assoc);
    memset(&g_rxon, 0, sizeof(g_rxon));
    memcpy(g_rxon.myaddr, g_mac, 6);
    memcpy(g_rxon.wlap, g_mac, 6);
    if (g_joined) memcpy(g_rxon.bssid, g_bssid, 6);
    g_rxon.mode = IWN_MODE_STA;
    g_rxon.chan = uint8_t(g_channel);
    g_rxon.flags = IWN_RXON_TSF | IWN_RXON_CTS_TO_SELF;
    if (g24) g_rxon.flags |= IWN_RXON_AUTO | IWN_RXON_24GHZ;
    // Ключів у прошивці немає: розшифровує wlan.cpp, прошивка кадрів не чіпає.
    g_rxon.filter = IWN_FILTER_MULTICAST | IWN_FILTER_NODECRYPT | (1u << 4);
    // Поки не в мережі — пропускаємо всі маяки (список мереж); у мережі — як iwn і Linux.
    if (g_assoc) { g_rxon.filter |= IWN_FILTER_BSS; g_rxon.associd = g_aid; }
    else g_rxon.filter |= IWN_FILTER_BEACON;
    g_rxon.cck_mask = g24 ? 0x0f : 0;
    g_rxon.ofdm_mask = g_joined ? 0x15 : 0xff;
    g_rxon.ht_single_mask = g_rxon.ht_dual_mask = g_rxon.ht_triple_mask = 0xff;
    g_rxon.rxchain = uint16_t(IWN_RXCHAIN_VALID(g_rxmask) | IWN_RXCHAIN_MIMO_COUNT(nrx()) | IWN_RXCHAIN_IDLE_COUNT(nrx()));
    if (g_assoc) {                                   // спершу розклад маяків точки (як iwn_run)
        iwn_cmd_timing t;
        memset(&t, 0, sizeof(t));
        t.tstamp = g_bcn_tsf;
        t.bintval = g_bcn_int;
        t.lintval = 10;
        const uint64_t val = uint64_t(g_bcn_int) * 1024;
        t.binitval = uint32_t(val - g_bcn_tsf % val);
        cmd(IWN_CMD_TIMING, &t, sizeof(t));
    }
    if (!cmd(IWN_CMD_RXON, &g_rxon, IWN5000_RXONSZ)) { logf("RXON failed"); g_prev_valid = false; return false; }
    g_prev_valid = true;
    g_prev_assoc = g_assoc;
    g_prev_chan = g_channel;
    memcpy(g_prev_bssid, g_rxon.bssid, 6);
    set_txpower();                                   // RXON скидає потужність
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    if (cleared && !add_node(bcast, IWN5000_ID_BROADCAST, g24)) return false;
    if (add_bss && !add_node(g_bssid, IWN_ID_BSS, g24)) return false;
    set_power_cam();
    return true;
}

bool configure() {
    uint32_t txmask = g_txmask;
    if (!cmd(IWN5000_CMD_TX_ANT_CONFIG, &txmask, sizeof(txmask))) return false;
    iwn_bluetooth bt;
    memset(&bt, 0, sizeof(bt));
    bt.flags = IWN_BT_COEX_CHAN_ANN | IWN_BT_COEX_BT_PRIO;
    bt.lead_time = IWN_BT_LEAD_TIME_DEF;
    bt.max_kill = IWN_BT_MAX_KILL_DEF;
    if (!cmd(IWN_CMD_BT_COEX, &bt, sizeof(bt))) return false;
    g_joined = g_assoc = false;
    if (!rxon_commit()) return false;
    iwn_critical_temp ct;
    memset(&ct, 0, sizeof(ct));
    wr(IWN_UCODE_GP1_CLR, IWN_UCODE_GP1_CTEMP_STOP_RF);
    ct.tempR = 110;                                            // °C: тут прошивка сама вимкне радіо
    cmd(IWN_CMD_SET_CRITICAL_TEMP, &ct, sizeof(ct));
    return true;
}

// ---- Передача кадрів ---------------------------------------------------------------------
bool tx_frame(const uint8_t* f, int len) {
    if (len < 24 || len > 2400) return false;
    const int type = (f[0] >> 2) & 3;
    int hdrlen = 24;
    if (type == 2 && (f[1] & 3) == 3) hdrlen += 6;
    if (type == 2 && (f[0] & 0x80)) hdrlen += 2;               // QoS
    if (len < hdrlen) return false;
    const bool group = f[4] & 1;
    const bool g24 = g_channel <= 14;
    TxRing& r = g_txq[kDataQ];
    IrqGuard g;
    if (r.queued >= kSlots - 2) { ++g_dropped; return false; }
    const int idx = r.cur;
    uint8_t* p = r.slot[idx % kSlots];
    const uint64_t phys = r.slot_phys[idx % kSlots];
    p[0] = IWN_CMD_TX_DATA; p[1] = 0; p[2] = uint8_t(idx); p[3] = kDataQ;
    auto* tx = reinterpret_cast<iwn_cmd_data*>(p + 4);
    memset(tx, 0, sizeof(*tx));
    uint32_t flags = group ? 0 : IWN_TX_NEED_ACK;
    const bool to_bss = !group && type == 2 && g_assoc;
    if (to_bss) {
        tx->id = IWN_ID_BSS;
        flags |= IWN_TX_LINKQ;                                 // швидкість — з таблиці повторів
        tx->plcp = iwn_rates[8].plcp;
        tx->rflags = uint8_t(IWN_RFLAG_ANT(txant()));
    } else {
        tx->id = IWN5000_ID_BROADCAST;
        const int ridx = g24 ? IWN_RIDX_CCK1 : IWN_RIDX_OFDM6;
        tx->plcp = iwn_rates[ridx].plcp;
        tx->rflags = uint8_t(iwn_rates[ridx].flags | IWN_RFLAG_ANT(txant()));
    }
    if (type == 0) {
        const int subtype = (f[0] >> 4) & 15;
        tx->timeout = (subtype == 0 || subtype == 2) ? 3 : 2;  // запит асоціації — довше
    }
    const int pad = (hdrlen & 3) ? 4 - (hdrlen & 3) : 0;
    if (pad) flags |= IWN_TX_NEED_PADDING;
    tx->len = uint16_t(len);
    tx->tid = IWN_NONQOS_TID;
    tx->rts_ntries = 60;
    tx->data_ntries = 15;
    tx->lifetime = IWN_LIFETIME_INFINITE;
    tx->loaddr = uint32_t(phys + 12);                          // "робоча зона" — поле scratch
    tx->flags = flags;
    uint8_t* h = p + 4 + sizeof(*tx);
    memcpy(h, f, size_t(hdrlen));
    for (int i = 0; i < pad; ++i) h[hdrlen + i] = 0;
    const int body = len - hdrlen;
    if (body) memcpy(p + kPayloadOff, f + hdrlen, size_t(body));
    iwn_tx_desc& d = r.desc[idx];
    memset(&d, 0, sizeof(d));
    d.nsegs = uint8_t(body ? 2 : 1);
    d.segs[0].addr = uint32_t(phys);
    d.segs[0].len = uint16_t((4 + int(sizeof(*tx)) + hdrlen + pad) << 4);
    if (body) {
        d.segs[1].addr = uint32_t(phys + kPayloadOff);
        d.segs[1].len = uint16_t(body << 4);
    }
    update_sched(kDataQ, idx, tx->id, uint16_t(len));
    ++r.queued;
    r.cur = (r.cur + 1) % IWN_TX_RING_COUNT;
    barrier();
    wr(IWN_HBUS_TARG_WRPTR, uint32_t(kDataQ << 8 | r.cur));
    return true;
}

// ---- Знайдені мережі ---------------------------------------------------------------------
constexpr int kMaxNets = 32;
Network g_nets[kMaxNets];
int g_net_count = 0;
uint64_t g_beacons = 0;

void add_network(const uint8_t* bssid, const char* ssid, int ssid_len, int channel, int rssi, bool privacy, bool rsn, uint8_t group) {
    IrqGuard g;
    for (int i = 0; i < g_net_count; ++i) {
        Network& n = g_nets[i];
        bool same = true;
        for (int k = 0; k < 6; ++k) if (n.bssid[k] != bssid[k]) same = false;
        if (!same) continue;
        if (rssi > n.rssi) n.rssi = rssi;
        return;
    }
    if (g_net_count >= kMaxNets) return;
    Network& n = g_nets[g_net_count++];
    for (int k = 0; k < 6; ++k) n.bssid[k] = bssid[k];
    const int l = ssid_len > 32 ? 32 : ssid_len;
    int w = 0;
    for (int k = 0; k < l; ++k) n.ssid[w++] = (ssid[k] >= 32 && ssid[k] < 127) ? ssid[k] : '?';
    n.ssid[w] = 0;
    n.channel = channel;
    n.rssi = rssi;
    n.secured = privacy || rsn;
    n.wpa2 = rsn;
    n.group_cipher = group;
}

void parse_frame(const uint8_t* f, int len, int rssi, int chan) {
    if (len < 36) return;
    const int type = (f[0] >> 2) & 3, subtype = (f[0] >> 4) & 15;
    if (type != 0 || (subtype != 8 && subtype != 5)) return;
    ++g_beacons;
    const uint8_t* bssid = f + 16;
    if (g_joined && subtype == 8) {                     // маяк нашої точки: час для команди TIMING
        bool ours = true;
        for (int k = 0; k < 6; ++k) if (bssid[k] != g_bssid[k]) ours = false;
        if (ours) {
            uint64_t t = 0;
            for (int k = 7; k >= 0; --k) t = (t << 8) | f[24 + k];
            g_bcn_tsf = t;
            const uint16_t bi = uint16_t(f[32] | (f[33] << 8));
            if (bi) g_bcn_int = bi;
        }
    }
    const uint16_t cap = uint16_t(f[34] | (f[35] << 8));
    const char* ssid = "";
    int ssid_len = 0, channel = chan;
    bool rsn = false;
    uint8_t group = 4;
    for (int i = 36; i + 2 <= len;) {
        const int id = f[i], l = f[i + 1];
        if (i + 2 + l > len) break;
        if (id == 0) { ssid = reinterpret_cast<const char*>(f + i + 2); ssid_len = l; }
        if (id == 3 && l >= 1) channel = f[i + 2];
        if (id == 48) {
            rsn = true;
            if (l >= 6 && f[i + 4] == 0x00 && f[i + 5] == 0x0f && f[i + 6] == 0xac) group = f[i + 7];
        }
        i += 2 + l;
    }
    add_network(bssid, ssid, ssid_len, channel, rssi, cap & 0x10, rsn, group);
}

bool active();     // чи працюємо (USB-адаптер не підключено)

// Віддати накопичені кадри протоколу (лише з головного циклу потоку, не всередині команди).
bool g_delivering = false;
void deliver() {
    if (g_delivering) return;
    g_delivering = true;
    static RxFrame f;
    for (;;) {
        {
            IrqGuard g;
            if (!g_rxq_count) break;
            f.len = g_rxq[g_rxq_head].len;
            f.rssi = g_rxq[g_rxq_head].rssi;
            f.chan = g_rxq[g_rxq_head].chan;
            memcpy(f.data, g_rxq[g_rxq_head].data, size_t(f.len));
            g_rxq_head = (g_rxq_head + 1) % kRxQueue;
            --g_rxq_count;
        }
        parse_frame(f.data, f.len, f.rssi, f.chan);
        if (active()) wlan_on_frame(f.data, f.len, f.rssi);
    }
    g_delivering = false;
}

// ---- Пошук мереж (робить прошивка) -------------------------------------------------------
bool scan_band(bool g24) {
    static uint8_t buf[2048];
    memset(buf, 0, sizeof(buf));
    auto* hdr = reinterpret_cast<iwn_scan_hdr*>(buf);
    hdr->quiet_time = 10;
    hdr->quiet_threshold = 1;
    hdr->crc_threshold = 0xffff;          // лише слухаємо (без запитів), як iwn без NEWSCAN
    hdr->rxchain = uint16_t(IWN_RXCHAIN_VALID(g_rxmask) | IWN_RXCHAIN_FORCE_MIMO_SEL(g_rxmask) |
                            IWN_RXCHAIN_DRIVER_FORCE | IWN_RXCHAIN_FORCE_SEL(g_rxmask));
    hdr->filter = IWN_FILTER_MULTICAST | IWN_FILTER_BEACON;
    auto* tx = reinterpret_cast<iwn_cmd_data*>(hdr + 1);
    tx->flags = IWN_TX_AUTO_SEQ;
    tx->id = IWN5000_ID_BROADCAST;
    tx->lifetime = IWN_LIFETIME_INFINITE;
    if (g24) {
        hdr->flags = IWN_RXON_24GHZ | IWN_RXON_AUTO;
        tx->plcp = iwn_rates[IWN_RIDX_CCK1].plcp;
        tx->rflags = IWN_RFLAG_CCK;
    } else {
        tx->plcp = iwn_rates[IWN_RIDX_OFDM6].plcp;
    }
    tx->rflags = uint8_t(tx->rflags | IWN_RFLAG_ANT(txant()));
    auto* essid = reinterpret_cast<iwn_scan_essid*>(tx + 1);
    uint8_t* wh = reinterpret_cast<uint8_t*>(essid + 20);       // запит пошуку (на випадок активного)
    wh[0] = 0x40;
    for (int k = 0; k < 6; ++k) { wh[4 + k] = 0xff; wh[16 + k] = 0xff; wh[10 + k] = g_mac[k]; }
    uint8_t* frm = wh + 24;
    *frm++ = 0; *frm++ = 0;                                     // SSID: будь-яка
    if (g24) {
        static const uint8_t rates[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 50, 4, 0x30, 0x48, 0x60, 0x6c};
        memcpy(frm, rates, sizeof(rates)); frm += sizeof(rates);
    } else {
        static const uint8_t rates[] = {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
        memcpy(frm, rates, sizeof(rates)); frm += sizeof(rates);
    }
    tx->len = uint16_t(frm - wh);
    auto* ch = reinterpret_cast<iwn_scan_chan*>(frm);
    for (int c = 1; c < 200; ++c) {
        if (!g_chan_ok[c] || (c <= 14) != g24) continue;
        ch->chan = uint16_t(c);
        ch->flags = g_chan_active[c] ? IWN_CHAN_ACTIVE : IWN_CHAN_PASSIVE;
        ch->active = uint16_t(g24 ? IWN_ACTIVE_DWELL_TIME_2GHZ + IWN_ACTIVE_DWELL_FACTOR_2GHZ
                                  : IWN_ACTIVE_DWELL_TIME_5GHZ + IWN_ACTIVE_DWELL_FACTOR_5GHZ);
        ch->passive = uint16_t(IWN_PASSIVE_DWELL_BASE + (g24 ? IWN_PASSIVE_DWELL_TIME_2GHZ : IWN_PASSIVE_DWELL_TIME_5GHZ));
        ch->dsp_gain = 0x6e;
        ch->rf_gain = g24 ? 0x28 : 0x3b;
        ++hdr->nchan;
        ++ch;
    }
    if (!hdr->nchan) return true;
    const int len = int(reinterpret_cast<uint8_t*>(ch) - buf);
    hdr->len = uint16_t(len);
    g_scan_stop = false;
    if (!cmd(IWN_CMD_SCAN, buf, len)) return false;
    // Чекаємо кінця (до ~120 мс на канал), тим часом збираємо маяки.
    const uint64_t end = now_ms() + uint64_t(hdr->nchan) * 160 + 1500;
    while (!g_scan_stop && !g_fatal && now_ms() < end) {
        rx_poll();
        deliver();
        sched::sleep_ms(2);
    }
    if (!g_scan_stop) { logf("scan did not finish"); cmd(IWN_CMD_SCAN_ABORT, nullptr, 0); }
    return true;
}

void do_scan() {
    g_scanning = true;
    g_status = "scanning";
    { IrqGuard g; g_net_count = 0; }
    scan_band(true);
    if (g_has_5ghz && !g_fatal) scan_band(false);
    {
        IrqGuard g;
        for (int i = 1; i < g_net_count; ++i)
            for (int j = i; j > 0 && g_nets[j].rssi > g_nets[j - 1].rssi; --j) {
                Network t = g_nets[j]; g_nets[j] = g_nets[j - 1]; g_nets[j - 1] = t;
            }
    }
    g_scanning = false;
    g_status = "ready";
}

// ---- Потік -------------------------------------------------------------------------------
bool find_card() {
    for (uint16_t bus = 0; bus < 256; ++bus)
        for (uint8_t dev = 0; dev < 32; ++dev)
            for (uint8_t fn = 0; fn < 8; ++fn) {
                const uint32_t id = pci::read32(uint8_t(bus), dev, fn, 0);
                if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                if ((id & 0xFFFF) != 0x8086) continue;
                const uint16_t did = uint16_t(id >> 16);
                // 5100: 4232/4237, 5300: 4235/4236, 5350: 423a/423b
                if (did != 0x4232 && did != 0x4237 && did != 0x4235 && did != 0x4236 && did != 0x423a && did != 0x423b) continue;
                g_bus = uint8_t(bus); g_dev = dev; g_fn = fn; g_pci_dev = did;
                return true;
            }
    return false;
}

uint32_t g_bar_lo = 0, g_bar_hi = 0;
bool setup_pci() {
    const uint32_t bar_lo = cfg(0x10);
    g_bar_lo = bar_lo; g_bar_hi = cfg(0x14);
    uint64_t bar = bar_lo & ~0xFull;
    if ((bar_lo & 0x6) == 0x4) bar |= uint64_t(cfg(0x14)) << 32;
    if (!bar) { logf("card has no registers (BAR0 empty)"); return false; }
    // Пам'ять + bus master, переривання INTx вимкнено (опитуємо самі).
    cfg_write(0x04, (cfg(0x04) & 0xFFFF) | 0x06 | 0x400);
    const uint32_t r40 = cfg(0x40);                        // "PCI retry timeout" (41h) — скинути, як Linux/iwn
    if (r40 & 0xff00) cfg_write(0x40, r40 & ~0xff00u);
    g_pcie_cap = 0;
    if (cfg(0x04) & (1u << 20)) {                          // є список можливостей
        uint8_t p = uint8_t(cfg(0x34) & 0xFC);
        for (int i = 0; i < 48 && p; ++i) {
            const uint32_t c = cfg(p);
            if ((c & 0xFF) == 0x10) { g_pcie_cap = p; break; }
            p = uint8_t((c >> 8) & 0xFC);
        }
    }
    for (uint64_t off = 0; off < 0x2000; off += 0x1000)
        vmm::map_page(kVirt + off, bar + off, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    g_mmio = reinterpret_cast<volatile uint8_t*>(kVirt);
    g_hw_type = int((rd(IWN_HW_REV) >> 4) & 0x1f);
    return true;
}

bool start_device() {
    if (!hw_prepare()) { logf("hardware not ready"); return false; }
    if (!(rd(IWN_GP_CNTRL) & IWN_GP_CNTRL_RFKILL)) {
        g_status = "radio is off (wireless switch)";
        logf("radio switched off by the hardware switch");
        return false;
    }
    if (!read_firmware()) return false;
    for (auto& c : g_calib) c.len = 0;
    g_calib_done = false;
    if (!hw_init()) { hw_stop(); return false; }
    if (!configure()) { hw_stop(); return false; }
    return true;
}

volatile bool g_thread_alive = false;
volatile bool g_after_sleep = false;
struct AliveMark { ~AliveMark() { g_thread_alive = false; } };

void intel_thread(void* arg) {
    const uint32_t gen = uint32_t(reinterpret_cast<uintptr_t>(arg));
    // Старий потік (до сну) мав би вже вийти; поки він є — не чіпаємо картку вдвох.
    for (int i = 0; i < 500 && g_thread_alive; ++i) sched::sleep_ms(10);
    if (gen != g_gen) return;
    g_thread_alive = true;
    AliveMark mark;
    g_ready = false;
    g_log_count = 0;
    if (!g_found) {
        g_found = find_card();
        if (!g_found) { g_status = "no adapter"; return; }
        if (!setup_pci()) { g_status = "init failed (see wifi)"; return; }
    } else if (g_after_sleep) {
        // Після сну BIOS не завжди відновлює налаштування PCI — повертаємо самі.
        g_after_sleep = false;
        cfg_write(0x10, g_bar_lo);
        if ((g_bar_lo & 0x6) == 0x4) cfg_write(0x14, g_bar_hi);
        cfg_write(0x04, (cfg(0x04) & 0xFFFF) | 0x06 | 0x400);
        const uint32_t r40 = cfg(0x40);
        if (r40 & 0xff00) cfg_write(0x40, r40 & ~0xff00u);
    }
    logf("Intel Wi-Fi, PCI id", g_pci_dev);
    logf("hardware type", uint64_t(g_hw_type));
    if (g_hw_type != IWN_HW_REV_TYPE_5100 && g_hw_type != IWN_HW_REV_TYPE_5300 && g_hw_type != IWN_HW_REV_TYPE_5350) {
        logf("this model is not supported yet");
        g_status = "unsupported model";
        return;
    }
    if (!alloc_memory()) { logf("not enough memory for DMA"); g_status = "init failed (see wifi)"; return; }
    g_status = "starting";
    if (!hw_prepare() || !read_eeprom()) { g_status = "init failed (see wifi)"; return; }
    char mac[18];
    for (int i = 0; i < 6; ++i) {
        const char* hx = "0123456789abcdef";
        mac[i * 3] = hx[g_mac[i] >> 4]; mac[i * 3 + 1] = hx[g_mac[i] & 15]; mac[i * 3 + 2] = i < 5 ? ':' : 0;
    }
    logf("MAC", ~0ull, mac);
    logf("region", ~0ull, g_domain);

    // Радіо може бути вимкнене перемикачем: чекаємо, доки увімкнуть.
    for (;;) {
        if (gen != g_gen) return;
        if (start_device()) break;
        if (g_status[0] != 'r') g_status = "init failed (see wifi)";
        for (int i = 0; i < 300 && gen == g_gen; ++i) {               // ~3 с
            sched::sleep_ms(10);
            if (g_status[0] == 'r' && (rd(IWN_GP_CNTRL) & IWN_GP_CNTRL_RFKILL)) break;
        }
        if (g_status[0] != 'r') return;                              // справжня помилка — не крутимося
        g_log_count = 4;                                             // журнал: лише заголовок
    }
    g_ready = true;
    g_status = "ready";
    logf("ready");
    g_scan_requested = true;
    bool was_active = active();
    uint64_t last_tick = 0;
    unsigned idle = 0;
    for (;;) {
        if (gen != g_gen) return;
        if (g_fatal || g_radio_off || !(rd(IWN_GP_CNTRL) & IWN_GP_CNTRL_RFKILL)) {
            // Прошивка впала або радіо вимкнули — перезапуск з нуля.
            const bool off = !(rd(IWN_GP_CNTRL) & IWN_GP_CNTRL_RFKILL) || g_radio_off;
            g_ready = false;
            if (active()) wlan_adapter_gone();
            hw_stop();
            g_radio_off = false;
            g_status = off ? "radio is off (wireless switch)" : "restarting";
            while (gen == g_gen && !(rd(IWN_GP_CNTRL) & IWN_GP_CNTRL_RFKILL)) sched::sleep_ms(200);
            if (gen != g_gen) return;
            if (!start_device()) { g_status = "init failed (see wifi)"; sched::sleep_ms(3000); continue; }
            g_ready = true;
            g_status = "ready";
            g_scan_requested = true;
        }
        const bool act = active();
        if (was_active && !act) {                                    // підключили USB-адаптер — віддаємо йому
            wlan_adapter_gone();
            if (g_joined) { g_joined = g_assoc = false; rxon_commit(); }
        }
        if (!was_active && act) g_scan_requested = true;
        was_active = act;
        int got = 0;
        for (int i = 0; i < 16; ++i) {                    // розібрати кільце, віддаючи кадри частинами
            const int n = rx_poll();
            deliver();
            got += n;
            if (!n) break;
        }
        if (act && timer::ticks() != last_tick) { last_tick = timer::ticks(); wlan_tick(); }
        if (act && g_scan_requested && !g_scan_paused) {
            g_scan_requested = false;
            do_scan();
            wlan_scan_done();
        }
        // Кадри йдуть — перевіряємо часто; тиша — спимо, щоб не тримати процесор.
        if (got) idle = 0; else ++idle;
        if (idle < 300) sched::yield(); else sched::sleep_ms(1);
    }
}

bool active() { return g_ready && !use_usb(); }

} // namespace

// ---- Для wifi_dev.cpp ---------------------------------------------------------------------
void start() {
    g_gen = g_gen + 1;
    sched::spawn("wifi-intel", intel_thread, reinterpret_cast<void*>(uintptr_t(g_gen)));
}

void resume() {               // після сну адаптер знову без прошивки — усе з початку
    if (!g_found) return;                    // картки немає — нічого не змінилось
    g_ready = false;
    g_status = "starting";
    g_after_sleep = true;
    start();
}

bool hw_ready() { return g_ready; }
const uint8_t* hw_mac() { return g_mac; }
void hw_pause_scan(bool pause) { g_scan_paused = pause; }

void hw_set_channel(int channel) {
    if (channel < 1 || channel >= 200) return;
    g_channel = channel;
}

void hw_join(const uint8_t bssid[6]) {
    memcpy(g_bssid, bssid, 6);
    memcpy(g_trace_bssid, bssid, 6);
    g_rx_trace_n = g_tx_trace_n = 0;
    g_trace_on = true;
    g_joined = true;
    g_assoc = false;
    g_bcn_tsf = 0;
    rxon_commit();
    // Прошивка не передає на каналі, доки не почує точку (правила регіону): ~3 маяки.
    const uint64_t end = now_ms() + 300;
    while (now_ms() < end) { rx_poll(); sched::sleep_ms(5); }
}

void hw_assoc(uint16_t aid) {
    g_aid = aid;
    g_assoc = true;
    logf(rxon_commit() ? "associated, id" : "associated, but setup failed, id", aid);
}

void hw_leave() {
    g_joined = g_assoc = false;
    memset(g_bssid, 0, 6);
    if (g_ready) rxon_commit();
}

bool hw_send(const uint8_t* frame, int len, bool) { return g_ready && tx_frame(frame, len); }

bool present() { return g_ready; }
const char* status() { return g_status; }
bool scanning() { return g_scanning; }
void request_scan() { if (g_ready) g_scan_requested = true; }

int networks(Network* out, int max) {
    IrqGuard g;
    const int n = g_net_count < max ? g_net_count : max;
    for (int i = 0; i < n; ++i) out[i] = g_nets[i];
    return n;
}

void print_log() {
    console.print("Built-in Wi-Fi (Intel): ").print(g_status).print('\n');
    for (int i = 0; i < g_log_count; ++i) console.print("  ").print(g_log[i]).print('\n');
    if (g_ready)
        console.print("  frames received ").dec(g_frames).print(", beacons ").dec(g_beacons).print(", bad ").dec(g_rx_errors)
               .print(", sent ok ").dec(g_tx_ok).print(", send failed ").dec(g_tx_fail).print('\n');
    if (g_tx_fail) console.print("  last send failure code 0x").hex(g_last_fail).print('\n');
    if (g_trace_on) {
        console.print("  router -> us (type/len/flags):");
        const int n = g_rx_trace_n < 10 ? g_rx_trace_n : 10;
        if (!n) console.print(" nothing");
        for (int i = g_rx_trace_n - n; i < g_rx_trace_n; ++i) {
            const Trace& t = g_rx_trace[i % 10];
            const int type = (t.fc0 >> 2) & 3, sub = t.fc0 >> 4;
            console.print(' ').print(type == 0 ? "m" : type == 2 ? "d" : "c").dec(uint64_t(sub)).print('/').dec(t.len);
            if ((t.flags & IWN_RX_NOERROR) != IWN_RX_NOERROR) console.print("!").hex(t.flags & 0xffff);
        }
        console.print("\n  sends (status/retries):");
        const int m = g_tx_trace_n < 8 ? g_tx_trace_n : 8;
        if (!m) console.print(" none");
        for (int i = g_tx_trace_n - m; i < g_tx_trace_n; ++i)
            console.print(' ').hex(g_tx_trace[i % 8].status).print('/').dec(g_tx_trace[i % 8].tries);
        console.print('\n');
    }
}

} // namespace iwl
} // namespace wifi
