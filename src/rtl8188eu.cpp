// Драйвер USB Wi-Fi RTL8188EU (Mercusys MW150US v2 = 2c4e:0102 та інші).
//
// Послідовність ініціалізації, регістри й таблиці перенесено з драйвера Linux rtl8xxxu
// (drivers/net/wireless/realtek/rtl8xxxu: core.c, 8188e.c, regs.h;
//  SPDX-License-Identifier: GPL-2.0-only, Copyright (c) 2014-2017 Jes Sorensen та інші).
// Тому цей файл теж поширюється на умовах GPL-2.0.
//
// Прошивка — rtlwifi/rtl8188eufw.bin з linux-firmware (ліцензія Realtek дозволяє
// поширювати без змін; текст — /initrd/firmware/LICENCE.rtlwifi-firmware.txt).
//
// Що вміє: увімкнути адаптер, завантажити прошивку, прочитати MAC-адресу, налаштувати радіо,
// шукати мережі (маяки на каналах 1–13), приймати й відправляти кадри 802.11.
// Протокол підключення і WPA2 — у wlan.cpp. Калібрування IQK поки немає.
#include "wifi.hpp"
#include "wifi_hw.hpp"
#include "usbdev.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "console.hpp"
#include "lock.hpp"
#include "vfs.hpp"
#include "crc32.hpp"

#define BIT(n) (1u << (n))
#define GENMASK(h, l) (((~0u) << (l)) & (~0u >> (31 - (h))))
#include "rtl8xxxu_regs.h"
#include "rtl8188eu_tables.h"

namespace wifi {

namespace {
volatile uint32_t g_gen = 0;      // покоління потоку: після сну адаптер з'являється заново, старий потік — геть

// ---- Стан -----------------------------------------------------------------------------
usb::Device* g_dev = nullptr;
bool g_ready = false;
volatile bool g_scan_requested = false, g_scanning = false;
const char* g_status = "no adapter";
uint8_t g_mac[6];
uint8_t g_ep_in = 0, g_ep_out[4] = {}, g_nr_out = 0;
uint8_t g_chip_cut = 0;
uint8_t g_cck_power[6], g_ht40_power[5], g_xtal = 0;
uint8_t g_efuse[512];

constexpr int kMaxNets = 32;
Network g_nets[kMaxNets];
int g_net_count = 0;

// Журнал ініціалізації — для команди wifi (на ноутбуці інакше не подивишся).
char g_log[24][64];
int g_log_count = 0;

void logf(const char* a, uint64_t v = ~0ull, const char* b = nullptr) {
    char* line = g_log[g_log_count < 24 ? g_log_count++ : 23];
    int n = 0;
    for (; *a && n < 40; ++a) line[n++] = *a;
    if (v != ~0ull) {
        line[n++] = ' '; line[n++] = '0'; line[n++] = 'x';
        for (int s = 28; s >= 0; s -= 4) {
            const unsigned d = (v >> s) & 0xF;
            if (n < 60) line[n++] = char(d < 10 ? '0' + d : 'a' + d - 10);
        }
    }
    if (b) { line[n++] = ' '; for (; *b && n < 62; ++b) line[n++] = *b; }
    line[n] = 0;
}

// ---- Регістри через USB (керуючі запити 0x05, як у rtl8xxxu) ----------------------------
bool g_io_error = false;

uint32_t rd(uint16_t addr, uint16_t len) {
    uint8_t b[4] = {};
    if (usb::control(g_dev, 0xC0, 0x05, addr, 0, b, len, 500) != len) g_io_error = true;
    return b[0] | (b[1] << 8) | (b[2] << 16) | (uint32_t(b[3]) << 24);
}
uint8_t read8(uint16_t a) { return uint8_t(rd(a, 1)); }
uint16_t read16(uint16_t a) { return uint16_t(rd(a, 2)); }
uint32_t read32(uint16_t a) { return rd(a, 4); }

void wr(uint16_t addr, uint32_t v, uint16_t len) {
    uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
    if (usb::control(g_dev, 0x40, 0x05, addr, 0, b, len, 500) != len) g_io_error = true;
}
void write8(uint16_t a, uint8_t v) { wr(a, v, 1); }
void write16(uint16_t a, uint16_t v) { wr(a, v, 2); }
void write32(uint16_t a, uint32_t v) { wr(a, v, 4); }

bool writeN(uint16_t addr, const uint8_t* buf, uint32_t len) {
    constexpr uint32_t kBlock = 196;                         // writeN_block_size для 8188e
    while (len) {
        const uint16_t n = uint16_t(len < kBlock ? len : kBlock);
        if (usb::control(g_dev, 0x40, 0x05, addr, 0, const_cast<uint8_t*>(buf), n, 1000) != n) return false;
        addr = uint16_t(addr + n); buf += n; len -= n;
    }
    return true;
}

// Затримки: один керуючий запит USB уже триває ≥125 мкс, тож короткі udelay з Linux
// покриваються самим обміном. Довші — сном.
void msleep(uint64_t ms) { sched::sleep_ms(ms); }

// ---- Радіо (RF) через послідовний інтерфейс LSSI ---------------------------------------
uint32_t read_rf(uint8_t reg) {
    uint32_t hssia = read32(REG_FPGA0_XA_HSSI_PARM2);
    uint32_t v = hssia;
    v &= ~FPGA0_HSSI_PARM2_ADDR_MASK;
    v |= uint32_t(reg) << FPGA0_HSSI_PARM2_ADDR_SHIFT;
    v |= FPGA0_HSSI_PARM2_EDGE_READ;
    hssia &= ~FPGA0_HSSI_PARM2_EDGE_READ;
    write32(REG_FPGA0_XA_HSSI_PARM2, hssia);
    write32(REG_FPGA0_XA_HSSI_PARM2, v);
    hssia |= FPGA0_HSSI_PARM2_EDGE_READ;
    write32(REG_FPGA0_XA_HSSI_PARM2, hssia);
    const uint32_t p1 = read32(REG_FPGA0_XA_HSSI_PARM1);
    const uint32_t r = (p1 & FPGA0_HSSI_PARM1_PI) ? read32(REG_HSPI_XA_READBACK) : read32(REG_FPGA0_XA_LSSI_READBACK);
    return r & 0xfffff;
}

void write_rf(uint8_t reg, uint32_t data) {
    data &= FPGA0_LSSI_PARM_DATA_MASK;
    write32(REG_FPGA0_XA_LSSI_PARM, (uint32_t(reg) << FPGA0_LSSI_PARM_ADDR_SHIFT) | data);
}

// ---- Кроки ініціалізації (rtl8188eu_* і rtl8xxxu_* у Linux) -----------------------------
bool power_on() {
    // disabled -> emu
    uint16_t v16 = read16(REG_APS_FSMCO);
    v16 &= ~(APS_FSMCO_HW_SUSPEND | APS_FSMCO_PCIE);
    write16(REG_APS_FSMCO, v16);
    // emu -> active: чекати 0x04[17] (живлення готове)
    int count;
    for (count = 500; count && !(read32(REG_APS_FSMCO) & BIT(17)); --count) {}
    if (!count) { logf("power: not ready"); return false; }
    uint8_t v8 = read8(REG_SYS_FUNC);
    v8 &= ~(SYS_FUNC_BBRSTB | SYS_FUNC_BB_GLB_RSTN);
    write8(REG_SYS_FUNC, v8);
    write32(REG_AFE_XTAL_CTRL, read32(REG_AFE_XTAL_CTRL) | BIT(23));
    write16(REG_APS_FSMCO, read16(REG_APS_FSMCO) & ~APS_FSMCO_HW_POWERDOWN);
    write16(REG_APS_FSMCO, read16(REG_APS_FSMCO) & ~(APS_FSMCO_HW_SUSPEND | APS_FSMCO_PCIE));
    write32(REG_APS_FSMCO, read32(REG_APS_FSMCO) | APS_FSMCO_MAC_ENABLE);
    for (count = 500; count && (read32(REG_APS_FSMCO) & APS_FSMCO_MAC_ENABLE); --count) {}
    if (!count) { logf("power: MAC enable timeout"); return false; }
    write8(REG_LPLDO_CTRL, uint8_t(read8(REG_LPLDO_CTRL) & ~BIT(4)));     // LDO normal
    // Увімкнути DMA/WMAC/планувальник/шифрування; TX/RX MAC — пізніше (апаратна помилка 88E).
    write16(REG_CR, CR_HCI_TXDMA_ENABLE | CR_HCI_RXDMA_ENABLE | CR_TXDMA_ENABLE | CR_RXDMA_ENABLE |
                    CR_PROTOCOL_ENABLE | CR_SCHEDULE_ENABLE | CR_SECURITY_ENABLE | CR_CALTIMER_ENABLE);
    return true;
}

bool read_efuse8(uint16_t offset, uint8_t& out) {
    write8(REG_EFUSE_CTRL + 1, uint8_t(offset));
    uint8_t v8 = read8(REG_EFUSE_CTRL + 2);
    write8(REG_EFUSE_CTRL + 2, uint8_t((v8 & 0xfc) | ((offset >> 8) & 3)));
    v8 = read8(REG_EFUSE_CTRL + 3);
    write8(REG_EFUSE_CTRL + 3, uint8_t(v8 & 0x7f));
    uint32_t v = 0;
    int i;
    for (i = 0; i < 500; ++i) { v = read32(REG_EFUSE_CTRL); if (v & BIT(31)) break; }
    if (i == 500) return false;
    v = read32(REG_EFUSE_CTRL);
    out = uint8_t(v);
    return true;
}

bool read_efuse() {
    write8(REG_EFUSE_ACCESS, EFUSE_ACCESS_ENABLE);
    uint16_t v16 = read16(REG_SYS_ISO_CTRL);
    if (!(v16 & SYS_ISO_PWC_EV12V)) write16(REG_SYS_ISO_CTRL, uint16_t(v16 | SYS_ISO_PWC_EV12V));
    v16 = read16(REG_SYS_FUNC);
    if (!(v16 & SYS_FUNC_ELDR)) write16(REG_SYS_FUNC, uint16_t(v16 | SYS_FUNC_ELDR));
    v16 = read16(REG_SYS_CLKR);
    if (!(v16 & SYS_CLK_LOADER_ENABLE) || !(v16 & SYS_CLK_ANA8M))
        write16(REG_SYS_CLKR, uint16_t(v16 | SYS_CLK_LOADER_ENABLE | SYS_CLK_ANA8M));
    for (auto& b : g_efuse) b = 0xff;
    bool ok = true;
    uint16_t addr = 0;
    while (addr < 512) {
        uint8_t header, ext;
        if (!read_efuse8(addr++, header)) { ok = false; break; }
        if (header == 0xff) break;
        uint16_t offset;
        uint8_t mask;
        if ((header & 0x1f) == 0x0f) {
            offset = uint16_t((header & 0xe0) >> 5);
            if (!read_efuse8(addr++, ext)) { ok = false; break; }
            if ((ext & 0x0f) == 0x0f) continue;
            offset = uint16_t(offset | ((ext & 0xf0) >> 1));
            mask = ext & 0x0f;
        } else {
            offset = (header >> 4) & 0x0f;
            mask = header & 0x0f;
        }
        uint16_t map = uint16_t(offset * 8);
        for (int i = 0; i < 4; ++i) {
            if (mask & BIT(i)) { map = uint16_t(map + 2); continue; }
            uint8_t a, b;
            if (!read_efuse8(addr++, a) || !read_efuse8(addr++, b)) { ok = false; break; }
            if (map >= 511) { ok = false; break; }
            g_efuse[map++] = a;
            g_efuse[map++] = b;
        }
        if (!ok) break;
    }
    write8(REG_EFUSE_ACCESS, EFUSE_ACCESS_DISABLE);
    return ok;
}

void reset_8051() {
    uint16_t f = read16(REG_SYS_FUNC);
    write16(REG_SYS_FUNC, uint16_t(f & ~SYS_FUNC_CPU_ENABLE));
    write16(REG_SYS_FUNC, uint16_t(f | SYS_FUNC_CPU_ENABLE));
}

bool load_firmware() {
    static uint8_t fw[32 * 1024];
    const int64_t size = vfs::read("/initrd/firmware/rtl8188eufw.bin", 0, fw, sizeof(fw));
    if (size <= 32) { logf("firmware file missing"); return false; }
    const uint16_t sig = uint16_t(fw[0] | (fw[1] << 8));
    if ((sig & 0xfff0) != 0x88e0) { logf("firmware: bad signature", sig); return false; }
    logf("firmware version", uint64_t(fw[4] | (fw[5] << 8)));
    const uint8_t* data = fw + 32;                           // заголовок прошивки — 32 байти
    const uint32_t len = uint32_t(size - 32);

    write8(REG_SYS_FUNC + 1, uint8_t(read8(REG_SYS_FUNC + 1) | 4));
    write16(REG_SYS_FUNC, uint16_t(read16(REG_SYS_FUNC) | SYS_FUNC_CPU_ENABLE));
    if (read8(REG_MCU_FW_DL) & MCU_FW_RAM_SEL) {             // прошивка вже працює — скинути
        write8(REG_MCU_FW_DL, 0);
        reset_8051();
    }
    write8(REG_MCU_FW_DL, uint8_t(read8(REG_MCU_FW_DL) | MCU_FW_DL_ENABLE));
    write32(REG_MCU_FW_DL, read32(REG_MCU_FW_DL) & ~BIT(19));
    write8(REG_MCU_FW_DL, uint8_t(read8(REG_MCU_FW_DL) | MCU_FW_DL_CSUM_REPORT));

    bool ok = true;
    for (uint32_t page = 0; page * 4096 < len && ok; ++page) {
        write8(REG_MCU_FW_DL + 2, uint8_t((read8(REG_MCU_FW_DL + 2) & 0xF8) | page));
        const uint32_t n = len - page * 4096 < 4096 ? len - page * 4096 : 4096;
        ok = writeN(REG_FW_START_ADDRESS, data + page * 4096, n);
    }
    write16(REG_MCU_FW_DL, uint16_t(read16(REG_MCU_FW_DL) & ~MCU_FW_DL_ENABLE));
    if (!ok) { logf("firmware: upload failed"); return false; }

    // Запуск: дочекатися контрольної суми, позначити "готово", перезапустити 8051.
    int i;
    for (i = 0; i < 1000 && !(read32(REG_MCU_FW_DL) & MCU_FW_DL_CSUM_REPORT); ++i) {}
    if (i == 1000) { logf("firmware: checksum timeout"); return false; }
    uint32_t v = read32(REG_MCU_FW_DL);
    v |= MCU_FW_DL_READY;
    v &= ~MCU_WINT_INIT_READY;
    write32(REG_MCU_FW_DL, v);
    reset_8051();
    for (i = 0; i < 1000 && !(read32(REG_MCU_FW_DL) & MCU_WINT_INIT_READY); ++i) {}
    if (i == 1000) { logf("firmware: did not start"); return false; }
    logf("firmware running");
    return true;
}

bool llt_write(uint8_t address, uint8_t data) {
    write32(REG_LLT_INIT, LLT_OP_WRITE | (uint32_t(address) << 8) | data);
    for (int c = 0; c < 20; ++c)
        if ((read32(REG_LLT_INIT) & LLT_OP_MASK) == LLT_OP_INACTIVE) return true;
    return false;
}

bool init_llt() {
    constexpr uint8_t last_tx_page = 0xa9, last_entry = 175;   // TX_TOTAL_PAGE_NUM_8188E, last_llt_entry
    for (int i = 0; i < last_tx_page; ++i) if (!llt_write(uint8_t(i), uint8_t(i + 1))) return false;
    if (!llt_write(last_tx_page, 0xff)) return false;
    for (int i = last_tx_page + 1; i < last_entry; ++i) if (!llt_write(uint8_t(i), uint8_t(i + 1))) return false;
    return llt_write(last_entry, last_tx_page + 1);
}

void init_reserved_pages() {
    // Сторінки буфера TX за кількістю вихідних ендпоінтів (init_queue_reserved_page).
    const bool hiq = g_nr_out >= 1, nq = g_nr_out >= 2, lq = g_nr_out >= 3;
    const uint32_t h = hiq ? 0x29 : 0, n = nq ? 0x1c : 0, l = lq ? 0x1c : 0;
    write32(REG_RQPN_NPQ, (n << RQPN_NPQ_SHIFT));
    const uint32_t pub = 0xa9 - h - l - n - 1;
    write32(REG_RQPN, RQPN_LOAD | (h << RQPN_HI_PQ_SHIFT) | (l << RQPN_LO_PQ_SHIFT) | (pub << RQPN_PUB_PQ_SHIFT));
}

void init_queues() {
    // Пріоритети черг (init_queue_priority).
    uint16_t hiq_q, mgq, bkq, beq, viq, voq;
    if (g_nr_out >= 3) {
        beq = bkq = TRXDMA_QUEUE_LOW; viq = TRXDMA_QUEUE_NORMAL; voq = mgq = hiq_q = TRXDMA_QUEUE_HIGH;
    } else if (g_nr_out == 2) {
        hiq_q = mgq = viq = voq = TRXDMA_QUEUE_HIGH; bkq = beq = TRXDMA_QUEUE_NORMAL;
    } else {
        hiq_q = mgq = bkq = beq = viq = voq = TRXDMA_QUEUE_HIGH;
    }
    uint16_t v = uint16_t(read16(REG_TRXDMA_CTRL) & 0x7);
    v = uint16_t(v | (voq << TRXDMA_CTRL_VOQ_SHIFT) | (viq << TRXDMA_CTRL_VIQ_SHIFT) | (beq << TRXDMA_CTRL_BEQ_SHIFT) |
                 (bkq << TRXDMA_CTRL_BKQ_SHIFT) | (mgq << TRXDMA_CTRL_MGQ_SHIFT) | (hiq_q << TRXDMA_CTRL_HIQ_SHIFT));
    write16(REG_TRXDMA_CTRL, v);
}

void init_phy_bb() {
    write16(REG_SYS_FUNC, uint16_t(read16(REG_SYS_FUNC) | SYS_FUNC_BB_GLB_RSTN | SYS_FUNC_BBRSTB | SYS_FUNC_DIO_RF));
    write8(REG_RF_CTRL, RF_ENABLE | RF_RSTB | RF_SDMRSTB);
    write8(REG_SYS_FUNC, SYS_FUNC_USBA | SYS_FUNC_USBD | SYS_FUNC_BB_GLB_RSTN | SYS_FUNC_BBRSTB);
    for (const auto& r : rtl8188eu_phy_init_table) { if (r.reg == 0xffff && r.val == 0xffffffff) break; write32(r.reg, r.val); }
    for (const auto& r : rtl8188e_agc_table) { if (r.reg == 0xffff && r.val == 0xffffffff) break; write32(r.reg, r.val); }
    // Кварц (rtl8188f_set_crystal_cap): XTAL1 = біти 22:17, XTAL0 = 16:11.
    uint32_t v = read32(REG_AFE_XTAL_CTRL);
    v &= ~(GENMASK(22, 17) | GENMASK(16, 11));
    v |= (uint32_t(g_xtal) << 17) | (uint32_t(g_xtal) << 11);
    write32(REG_AFE_XTAL_CTRL, v);
}

void init_phy_rf() {
    const uint16_t rfenv = uint16_t(read16(REG_FPGA0_XA_RF_SW_CTRL) & FPGA0_RF_RFENV);
    write32(REG_FPGA0_XA_RF_INT_OE, read32(REG_FPGA0_XA_RF_INT_OE) | BIT(20));
    write32(REG_FPGA0_XA_RF_INT_OE, read32(REG_FPGA0_XA_RF_INT_OE) | BIT(4));
    write32(REG_FPGA0_XA_HSSI_PARM2, read32(REG_FPGA0_XA_HSSI_PARM2) & ~FPGA0_HSSI_3WIRE_ADDR_LEN);
    write32(REG_FPGA0_XA_HSSI_PARM2, read32(REG_FPGA0_XA_HSSI_PARM2) & ~FPGA0_HSSI_3WIRE_DATA_LEN);
    for (const auto& r : rtl8188eu_radioa_init_table) {
        if (r.reg == 0xff && r.val == 0xffffffff) break;
        if (r.reg == 0xfe) { msleep(50); continue; }
        if (r.reg >= 0xf9 && r.reg <= 0xfd) { if (r.reg == 0xfd) msleep(5); else if (r.reg == 0xfc) msleep(1); continue; }
        write_rf(r.reg, r.val);
    }
    uint16_t v = read16(REG_FPGA0_XA_RF_SW_CTRL);
    v = uint16_t((v & ~FPGA0_RF_RFENV) | rfenv);
    write16(REG_FPGA0_XA_RF_SW_CTRL, v);
}

void set_tx_power(int channel) {
    const int group = channel < 3 ? 0 : channel < 6 ? 1 : channel < 9 ? 2 : channel < 12 ? 3 : 4;
    const int cck_group = channel == 14 ? 5 : group;
    const uint32_t cck = g_cck_power[cck_group];
    uint32_t v = read32(REG_TX_AGC_A_CCK1_MCS32);
    write32(REG_TX_AGC_A_CCK1_MCS32, (v & 0xffff00ff) | (cck << 8));
    v = read32(REG_TX_AGC_B_CCK11_A_CCK2_11);
    write32(REG_TX_AGC_B_CCK11_A_CCK2_11, (v & 0xff) | (cck << 8) | (cck << 16) | (cck << 24));
    const uint32_t b = g_ht40_power[group];
    const uint32_t all = b | (b << 8) | (b << 16) | (b << 24);
    write32(REG_TX_AGC_A_RATE18_06, all);
    write32(REG_TX_AGC_A_RATE54_24, all);
    write32(REG_TX_AGC_A_MCS03_MCS00, all);
    write32(REG_TX_AGC_A_MCS07_MCS04, all);
    write32(REG_TX_AGC_A_MCS11_MCS08, all);
    write32(REG_TX_AGC_A_MCS15_MCS12, all);
}

void set_channel(int channel) {
    // 20 МГц (rtl8188eu_config_channel).
    write8(REG_BW_OPMODE, uint8_t(read8(REG_BW_OPMODE) | BW_OPMODE_20MHZ));
    write32(REG_FPGA0_RF_MODE, read32(REG_FPGA0_RF_MODE) & ~FPGA_RF_MODE);
    write32(REG_FPGA1_RF_MODE, read32(REG_FPGA1_RF_MODE) & ~FPGA_RF_MODE);
    uint32_t v = read_rf(RF6052_REG_MODE_AG);
    v = (v & ~MODE_AG_CHANNEL_MASK) | uint32_t(channel);
    v = (v & ~MODE_AG_BW_MASK) | MODE_AG_BW_20MHZ_8723B;
    write_rf(RF6052_REG_MODE_AG, v);
    set_tx_power(channel);
}

void lc_calibrate() {
    const uint32_t lstf = read32(REG_OFDM1_LSTF);
    uint32_t amode = 0;
    if (lstf & OFDM_LSTF_MASK) {
        write32(REG_OFDM1_LSTF, lstf & ~OFDM_LSTF_MASK);
        amode = read_rf(RF6052_REG_AC);
        write_rf(RF6052_REG_AC, (amode & 0x8ffff) | 0x10000);
    } else {
        write8(REG_TXPAUSE, 0xff);
    }
    write_rf(RF6052_REG_MODE_AG, read_rf(RF6052_REG_MODE_AG) | 0x08000);
    msleep(100);
    if (lstf & OFDM_LSTF_MASK) {
        write32(REG_OFDM1_LSTF, lstf);
        write_rf(RF6052_REG_AC, amode);
    } else {
        write8(REG_TXPAUSE, 0x00);
    }
}

bool init_device() {
    g_io_error = false;
    const uint32_t sys_cfg = read32(REG_SYS_CFG);
    g_chip_cut = uint8_t((sys_cfg & SYS_CFG_CHIP_VERSION_MASK) >> 12);
    logf("SYS_CFG", sys_cfg);
    if (g_io_error) { logf("no answer to register reads"); return false; }
    if (sys_cfg & SYS_CFG_TRP_VAUX_EN) { logf("test chip: not supported"); return false; }

    if (!read_efuse()) logf("efuse: read error (continuing)");
    const uint16_t id = uint16_t(g_efuse[0] | (g_efuse[1] << 8));
    if (id != 0x8129) { logf("efuse: unexpected id", id); return false; }
    for (int i = 0; i < 6; ++i) g_mac[i] = g_efuse[0xd7 + i];
    for (int i = 0; i < 6; ++i) g_cck_power[i] = g_efuse[0x10 + i];
    for (int i = 0; i < 5; ++i) g_ht40_power[i] = g_efuse[0x16 + i];
    g_xtal = g_efuse[0xb9] & 0x3f;
    {
        char m[18];
        const char* hx = "0123456789abcdef";
        for (int i = 0; i < 6; ++i) { m[i * 3] = hx[g_mac[i] >> 4]; m[i * 3 + 1] = hx[g_mac[i] & 15]; m[i * 3 + 2] = i < 5 ? ':' : 0; }
        logf("MAC address", ~0ull, m);
    }

    // Чи MAC уже ввімкнений (тоді не чіпаємо черги, як у Linux).
    const uint8_t cr = read8(REG_CR);
    const uint16_t clk = read16(REG_SYS_CLKR);
    const bool macpower = !(cr == 0xea || !(clk & SYS_CLK_MAC_CLK_ENABLE));
    if (!power_on()) return false;
    logf("power on", macpower ? 1 : 0, macpower ? "(was on)" : "");
    if (!macpower) init_reserved_pages();
    init_queues();
    write16(REG_TRXFF_BNDY + 2, 0x25ff);    // межа буфера RX (trxff_boundary 8188e)

    bool fw = false;
    for (int t = 0; t < 3 && !fw; ++t) fw = load_firmware();
    if (!fw) return false;

    // MAC: таблиця ініціалізації.
    for (const auto& r : rtl8188e_mac_init_table) { if (r.reg == 0xffff && r.val == 0xff) break; write8(r.reg, r.val); }
    write16(REG_MAX_AGGR_NUM, 0x0707);
    init_phy_bb();
    init_phy_rf();
    logf("PHY and radio tables loaded");

    write32(REG_FPGA0_XAB_RF_SW_CTRL, FPGA0_RF_TRSW | FPGA0_RF_TRSWB | FPGA0_RF_ANTSW | FPGA0_RF_ANTSWB |
                                      ((FPGA0_RF_ANTSW | FPGA0_RF_ANTSWB) << FPGA0_RF_BD_CTRL_SHIFT) |
                                      FPGA0_RF_PAPE | (FPGA0_RF_PAPE << FPGA0_RF_BD_CTRL_SHIFT));
    if (!macpower) {
        const uint8_t b = 0xa9 + 1;
        write8(REG_TXPKTBUF_BCNQ_BDNY, b);
        write8(REG_TXPKTBUF_MGQ_BDNY, b);
        write8(REG_TXPKTBUF_WMAC_LBK_BF_HD, b);
        write8(REG_TRXFF_BNDY, b);
        write8(REG_TDECTRL + 1, b);
    }
    write8(REG_PBP, uint8_t((PBP_PAGE_SIZE_128 << PBP_PAGE_SIZE_RX_SHIFT) | (PBP_PAGE_SIZE_128 << PBP_PAGE_SIZE_TX_SHIFT)));
    if (!macpower) {
        if (!init_llt()) { logf("LLT table init failed"); return false; }
        // usb_quirks для 88E: тепер можна ввімкнути TX/RX MAC.
        write16(REG_CR, uint16_t(read16(REG_CR) | CR_MAC_TX_ENABLE | CR_MAC_RX_ENABLE));
        write32(REG_TXDMA_OFFSET_CHK, read32(REG_TXDMA_OFFSET_CHK) | TXDMA_OFFSET_DROP_DATA_EN);
        write8(REG_EARLY_MODE_CONTROL_8188E + 3, 0x01);
        write8(REG_TX_REPORT_CTRL, uint8_t(read8(REG_TX_REPORT_CTRL) | BIT(0) | TX_REPORT_CTRL_TIMER_ENABLE));
        write8(REG_TX_REPORT_CTRL + 1, 0x02);
        write16(REG_TX_REPORT_TIME, 0xcdf0);
        write8(0xa3, uint8_t(read8(0xa3) & 0xf8));
    } else {
        write16(REG_CR, uint16_t(read16(REG_CR) | CR_MAC_TX_ENABLE | CR_MAC_RX_ENABLE));
    }

    write8(REG_RX_DRVINFO_SZ, 4);           // статус PHY у кожному кадрі (сила сигналу)
    write32(REG_HISR0, 0xffffffff);
    write32(REG_HIMR0, IMR0_PSTIMEOUT | IMR0_TBDER | IMR0_CPWM | IMR0_CPWM2);
    write32(REG_HIMR1, IMR1_TXERR | IMR1_RXERR | IMR1_TXFOVW | IMR1_RXFOVW);
    write8(REG_USB_SPECIAL_OPTION, uint8_t(read8(REG_USB_SPECIAL_OPTION) | USB_SPEC_INT_BULK_SELECT));

    // Прийом: свої, широкомовні, групові й кадри керування (маяки), без перевірки BSSID.
    write32(REG_RCR, RCR_ACCEPT_PHYS_MATCH | RCR_ACCEPT_MCAST | RCR_ACCEPT_BCAST | RCR_ACCEPT_MGMT_FRAME |
                     RCR_HTC_LOC_CTRL | RCR_APPEND_PHYSTAT | RCR_APPEND_ICV | RCR_APPEND_MIC);
    write32(REG_MAR, 0xffffffff);
    write32(REG_MAR + 4, 0xffffffff);

    uint32_t v = read32(REG_RESPONSE_RATE_SET);
    v = (v & ~RESPONSE_RATE_BITMAP_ALL) | RESPONSE_RATE_RRSR_CCK_ONLY_1M;
    write32(REG_RESPONSE_RATE_SET, v);
    write16(REG_RETRY_LIMIT, uint16_t((0x30 << RETRY_LIMIT_SHORT_SHIFT) | (0x30 << RETRY_LIMIT_LONG_SHIFT)));
    write16(REG_SPEC_SIFS, uint16_t(0x0a | (0x10 << 8)));
    write16(REG_MAC_SPEC_SIFS, 0x100a);
    write16(REG_SIFS_CCK, 0x100a);
    write16(REG_SIFS_OFDM, 0x100a);
    write32(REG_EDCA_BE_PARAM, 0x005ea42b);
    write32(REG_EDCA_BK_PARAM, 0x0000a44f);
    write32(REG_EDCA_VI_PARAM, 0x005ea324);
    write32(REG_EDCA_VO_PARAM, 0x002fa226);
    write8(REG_ACKTO, 0x40);
    write16(REG_BEACON_CTRL, BEACON_DISABLE_TSF_UPDATE | (BEACON_DISABLE_TSF_UPDATE << 8));
    write16(REG_TBTT_PROHIBIT, 0x6404);

    // Агрегацію RX вимикаємо: один кадр на одну передачу USB (rtl8188eu_init_aggregation).
    write8(REG_USB_SPECIAL_OPTION, uint8_t(read8(REG_USB_SPECIAL_OPTION) & ~USB_SPEC_USB_AGG_ENABLE));
    write8(REG_TRXDMA_CTRL, uint8_t(read8(REG_TRXDMA_CTRL) & ~TRXDMA_CTRL_RXDMA_AGG_EN));
    write16(REG_PKT_VO_VI_LIFE_TIME, 0x0400);
    write16(REG_PKT_BE_BK_LIFE_TIME, 0x0400);

    write32(REG_FPGA0_RF_MODE, read32(REG_FPGA0_RF_MODE) | FPGA_RF_MODE_CCK | FPGA_RF_MODE_OFDM);
    write32(REG_CAM_CMD, CAM_CMD_POLLING | BIT(30));
    set_tx_power(1);
    write8(REG_LEDCFG2, uint8_t(read8(REG_LEDCFG2) | LEDCFG2_DPDT_SELECT));
    write8(REG_HWSEQ_CTRL, 0xff);
    write32(REG_BAR_MODE_CTRL, 0x0201ffff);
    write8(REG_GPIO_MUXCFG, uint8_t(read8(REG_GPIO_MUXCFG) & ~GPIO_MUXCFG_IO_SEL_ENBT));
    lc_calibrate();
    write_rf(RF6052_REG_T_METER_8723B, 0x37cf8);
    write8(REG_USB_HRPWM, 0x00);

    // Увімкнути радіо (rtl8188e_enable_rf).
    write8(REG_RF_CTRL, RF_ENABLE | RF_RSTB | RF_SDMRSTB);
    v = read32(REG_OFDM0_TRX_PATH_ENABLE);
    v &= ~(OFDM_RF_PATH_RX_MASK | OFDM_RF_PATH_TX_MASK);
    v |= OFDM_RF_PATH_RX_A | OFDM_RF_PATH_TX_A;
    write32(REG_OFDM0_TRX_PATH_ENABLE, v);
    write8(REG_TXPAUSE, 0x00);

    // Як rtl8xxxu_start: приймати всі кадри даних і керування; початкове підсилення (IGI) 0x1e.
    write16(REG_RXFLTMAP2, 0xffff);
    write16(REG_RXFLTMAP0, 0xffff);
    v = read32(REG_OFDM0_XA_AGC_CORE1);
    v = (v & ~OFDM0_X_AGC_CORE1_IGI_MASK) | 0x1e;
    write32(REG_OFDM0_XA_AGC_CORE1, v);
    write8(REG_BEACON_CTRL, uint8_t(read8(REG_BEACON_CTRL) | BEACON_DISABLE_TSF_UPDATE));   // режим пошуку

    // Своя MAC-адреса (для кадрів "мені").
    for (int i = 0; i < 6; ++i) write8(uint16_t(REG_MACID + i), g_mac[i]);
    set_channel(1);
    if (g_io_error) { logf("USB errors during init"); return false; }
    logf("init done");
    return true;
}

// ---- Прийом і розбір маяків ----------------------------------------------------------
uint8_t g_rx[16384];
uint64_t g_frames = 0, g_beacons = 0, g_tx_frames = 0, g_tx_errors = 0;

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
    int l = ssid_len > 32 ? 32 : ssid_len;
    int w = 0;
    for (int k = 0; k < l; ++k) n.ssid[w++] = (ssid[k] >= 32 && ssid[k] < 127) ? ssid[k] : '?';   // шрифт — лише ASCII
    n.ssid[w] = 0;
    n.channel = channel;
    n.rssi = rssi;
    n.secured = privacy || rsn;
    n.wpa2 = rsn;
    n.group_cipher = group;
}

void parse_frame(const uint8_t* f, int len, int rssi, int current_channel) {
    if (len < 36) return;
    const uint16_t fc = uint16_t(f[0] | (f[1] << 8));
    const int type = (fc >> 2) & 3, subtype = (fc >> 4) & 15;
    if (type != 0 || (subtype != 8 && subtype != 5)) return;      // маяк або відповідь на пошук
    ++g_beacons;
    const uint8_t* bssid = f + 16;
    const uint16_t cap = uint16_t(f[34] | (f[35] << 8));
    const char* ssid = "";
    int ssid_len = 0, channel = current_channel;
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

// Розібрати одну передачу USB: кадри з дескрипторами RX (16 байтів + 8 службових).
int g_channel_now = 1;
bool g_fcs = false;
int g_fcs_votes = 0, g_fcs_misses = 0;
void process_rx(int got) {
    int off = 0;
    while (off + 24 <= got) {
        const uint8_t* d = g_rx + off;
        const uint32_t w0 = d[0] | (d[1] << 8) | (d[2] << 16) | (uint32_t(d[3]) << 24);
        const uint32_t w3 = d[12] | (d[13] << 8) | (d[14] << 16) | (uint32_t(d[15]) << 24);
        const int pktlen = int(w0 & 0x3fff);
        const bool crc = w0 & BIT(14);
        const int drvinfo = int((w0 >> 16) & 0xf) * 8;
        const int shift = int((w0 >> 24) & 3);
        const bool phy = w0 & BIT(26);
        const int rpt_sel = int((w3 >> 14) & 3);
        const int rxmcs = int(w3 & 0x3f);
        if (!pktlen || off + 24 + drvinfo + shift + pktlen > got) break;
        ++g_frames;
        if (!rpt_sel && !crc) {
            int rssi = -100;
            if (phy && drvinfo >= 8) {
                const uint8_t* ps = d + 24;
                if (rxmcs < 4) {           // CCK (1–11 Мбіт/с): з таблиці LNA/VGA (rtl8188e_cck_rssi)
                    static const int8_t lna0[8] = {17, -1, -13, -29, -32, -35, -38, -41};
                    static const int8_t lna1[8] = {29, 20, 12, 3, -6, -15, -24, -33};
                    const uint8_t agc = ps[5];
                    const int lna = (agc >> 5) & 7, vga = agc & 0x1f;
                    rssi = (g_chip_cut >= 8 ? lna0[lna] : lna1[lna]) - 2 * vga;
                } else {
                    rssi = (ps[4] >> 1) - 110;
                }
            }
            const uint8_t* frame = d + 24 + drvinfo + shift;
            int flen = pktlen;
            // Чи є наприкінці контрольна сума кадру (FCS)? Перевіряємо CRC32 на перших кадрах,
            // а коли відповідь ясна — просто відрізаємо (або ні).
            if (g_fcs_votes < 8 && flen > 28) {
                const uint32_t want = frame[flen - 4] | (frame[flen - 3] << 8) | (frame[flen - 2] << 16) | (uint32_t(frame[flen - 1]) << 24);
                if (crc32(frame, size_t(flen - 4)) == want) { ++g_fcs_votes; g_fcs = true; }
                else if (++g_fcs_misses > 8) g_fcs_votes = 8;      // не сходиться — FCS немає
            }
            if (g_fcs && flen > 4) flen -= 4;
            parse_frame(frame, flen, rssi, g_channel_now);
            wlan_on_frame(frame, flen, rssi);
        }
        int next = 24 + drvinfo + shift + pktlen;
        next = (next + 127) & ~127;
        off += next;
    }
}

// Фоновий прийом: читання з IN-ендпоінта весь час запущене, ми лише перевіряємо, чи прийшло.
bool g_rx_active = false;
bool rx_poll() {
    if (!g_rx_active) {
        if (usb::bulk_in_start(g_dev, g_ep_in, sizeof(g_rx)) != 0) return false;
        g_rx_active = true;
    }
    const int r = usb::bulk_in_poll(g_dev, g_rx, sizeof(g_rx));
    if (r == usb::kPending) return false;
    g_rx_active = false;
    if (r == usb::kStall) usb::clear_halt(g_dev, g_ep_in);
    if (r > 0) process_rx(r);
    return true;
}

volatile bool g_scan_paused = false;

void do_scan() {
    g_scanning = true;
    g_status = "scanning";
    {
        IrqGuard g;
        g_net_count = 0;
    }
    for (int ch = 1; ch <= 13 && !usb::gone(g_dev); ++ch) {
        set_channel(ch);
        g_channel_now = ch;
        const uint64_t end = timer::ticks() + 15;      // ~150 мс: маяки йдуть щосто мс
        while (timer::ticks() < end && !usb::gone(g_dev))
            if (!rx_poll()) sched::sleep_ms(1);
    }
    // Найсильніші — першими.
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


void wifi_thread(void* arg) {
    usb::Device* const dev = g_dev;
    const uint32_t gen = uint32_t(reinterpret_cast<uintptr_t>(arg));
    g_status = "starting";
    if (!init_device()) {
        g_status = "init failed (see wifi)";
        return;
    }
    g_ready = true;
    g_status = "ready";
    g_scan_requested = true;
    unsigned idle = 0;
    uint64_t last_tick = 0;
    for (;;) {
        if (usb::gone(dev) || gen != g_gen) break;     // адаптер зник або вже працює новий потік
        if (timer::ticks() != last_tick) { last_tick = timer::ticks(); wlan_tick(); }
        if (g_scan_requested && !g_scan_paused) {
            g_scan_requested = false;
            do_scan();
            wlan_scan_done();
        }
        bool got = false;
        for (int i = 0; i < 32 && rx_poll(); ++i) got = true;
        // Кадри йдуть — перевіряємо часто; тиша — спимо, щоб не тримати процесор.
        if (got) idle = 0; else ++idle;
        if (idle < 300) sched::yield(); else sched::sleep_ms(1);
    }
    if (gen != g_gen) return;                          // новий потік уже керує адаптером — нічого не чіпати
    g_ready = false;
    wlan_adapter_gone();
}

} // namespace

// ---- Для wlan.cpp ---------------------------------------------------------------------
bool hw_ready() { return g_ready && g_dev && !usb::gone(g_dev); }
const uint8_t* hw_mac() { return g_mac; }
void hw_pause_scan(bool pause) { g_scan_paused = pause; }

void hw_set_channel(int channel) {
    set_channel(channel);
    g_channel_now = channel;
}

void hw_join(const uint8_t bssid[6]) {
    for (int i = 0; i < 6; ++i) write8(uint16_t(REG_BSSID + i), bssid[i]);
    write8(REG_MSR, uint8_t((read8(REG_MSR) & 0x0c) | MSR_LINKTYPE_STATION));
    write16(REG_BCN_INTERVAL, 100);
    write8(REG_BEACON_CTRL, uint8_t(read8(REG_BEACON_CTRL) & ~BEACON_DISABLE_TSF_UPDATE));
}

void hw_leave() {
    write8(REG_MSR, uint8_t(read8(REG_MSR) & 0x0c));
    write8(REG_BEACON_CTRL, uint8_t(read8(REG_BEACON_CTRL) | BEACON_DISABLE_TSF_UPDATE));
}

// Відправлення: дескриптор TX на 32 байти (rtl8xxxu_fill_txdesc_v3 для 8188E) + кадр.
bool hw_send(const uint8_t* frame, int len, bool mgmt) {
    if (!hw_ready() || len < 24 || len > 2400) return false;
    static uint8_t buf[2432 + 8];
    static volatile bool busy = false;
    for (;;) { { IrqGuard g; if (!busy) { busy = true; break; } } sched::yield(); }
    for (int i = 0; i < 32; ++i) buf[i] = 0;
    buf[0] = uint8_t(len); buf[1] = uint8_t(len >> 8);
    buf[2] = 32;                                          // зсув кадру = розмір дескриптора
    buf[3] = uint8_t(BIT(7) | BIT(3) | BIT(2) | ((frame[4] & 1) ? BIT(0) : 0));   // OWN, FIRST, LAST, BMC
    auto put = [&](int off, uint32_t v) { buf[off] = uint8_t(v); buf[off + 1] = uint8_t(v >> 8); buf[off + 2] = uint8_t(v >> 16); buf[off + 3] = uint8_t(v >> 24); };
    put(4, uint32_t(mgmt ? 0x12 : 0x00) << 8);            // черга: керування або звичайна (BE)
    put(8, BIT(6) | BIT(24) | BIT(25));                   // AGG_BREAK, антени A і B
    const uint16_t seq = uint16_t((frame[22] | (frame[23] << 8)) >> 4);
    put(12, uint32_t(seq) << 16);
    put(16, BIT(8));                                      // швидкість задає драйвер
    if (mgmt) put(20, 0x00 | (6u << 18) | BIT(17));        // 1 Мбіт/с, до 6 повторів
    else put(20, 0x08 | 0x0001ff00);                      // 24 Мбіт/с з відкатом на нижчі
    buf[30] = 0; buf[31] = uint8_t(BIT(29) >> 24);        // антена C (txdw7, біт 13)
    uint16_t csum = 0;
    for (int i = 0; i < 32; i += 2) csum ^= uint16_t(buf[i] | (buf[i + 1] << 8));
    buf[28] = uint8_t(csum); buf[29] = uint8_t(csum >> 8);
    for (int i = 0; i < len; ++i) buf[32 + i] = frame[i];
    const int total = 32 + len;
    bool ok = usb::bulk(g_dev, g_ep_out[0], buf, uint32_t(total), 500) == total;
    if (ok && total % 512 == 0) usb::bulk(g_dev, g_ep_out[0], buf, 0, 500);   // пакет нульової довжини
    if (ok) ++g_tx_frames; else ++g_tx_errors;
    busy = false;
    return ok;
}

bool probe(usb::Device* d) {
    const usb::DeviceInfo info = usb::info(d);
    // RTL8188EU: 0bda:8179 (еталонний) і Mercusys MW150US v2 2c4e:0102 (з таблиці Linux rtl8xxxu).
    const bool ours = (info.vendor == 0x2c4e && info.product == 0x0102) ||
                      (info.vendor == 0x0bda && info.product == 0x8179);
    if (!ours) return false;
    if (g_dev && !usb::gone(g_dev)) { usb::set_note(d, "second Wi-Fi adapter: ignored"); return true; }

    // Ендпоінти: один bulk IN (прийом), 1–3 bulk OUT (черги передачі).
    uint16_t len = 0;
    const uint8_t* cfg = usb::config(d, len);
    g_ep_in = 0; g_nr_out = 0;
    for (int i = 0; i + 6 < len && cfg[i] >= 2; i += cfg[i]) {
        if (cfg[i + 1] != 5 || (cfg[i + 3] & 3) != 2) continue;
        const uint8_t ep = cfg[i + 2];
        if (ep & 0x80) { if (!g_ep_in) g_ep_in = ep; }
        else if (g_nr_out < 4) g_ep_out[g_nr_out++] = ep;
    }
    g_dev = d;
    g_log_count = 0;
    g_net_count = 0;
    logf("RTL8188EU, IN", g_ep_in);
    logf("OUT endpoints", g_nr_out);
    if (!g_ep_in || !g_nr_out) { logf("missing endpoints"); usb::set_note(d, "Wi-Fi: bad endpoints"); return true; }
    usb::set_note(d, "Wi-Fi RTL8188EU");
    g_gen = g_gen + 1;                                 // старий потік (якщо є) побачить і завершиться
    sched::spawn("wifi", wifi_thread, reinterpret_cast<void*>(uintptr_t(g_gen)));
    return true;
}

void detach(usb::Device* d) {
    if (d != g_dev) return;
    g_ready = false;
    g_rx_active = false;
    wlan_adapter_gone();
    g_status = "no adapter";
}

bool present() { return g_ready && g_dev && !usb::gone(g_dev); }
const char* status() { return g_dev && !usb::gone(g_dev) ? g_status : "no adapter"; }
bool scanning() { return g_scanning; }
void request_scan() { if (present()) g_scan_requested = true; }

int networks(Network* out, int max) {
    IrqGuard g;
    int n = g_net_count < max ? g_net_count : max;
    for (int i = 0; i < n; ++i) out[i] = g_nets[i];
    return n;
}

void print_log() {
    console.print("Wi-Fi: ").print(status()).print('\n');
    for (int i = 0; i < g_log_count; ++i) console.print("  ").print(g_log[i]).print('\n');
    if (g_dev) console.print("  frames received ").dec(g_frames).print(", beacons ").dec(g_beacons)
                      .print(", sent ").dec(g_tx_frames).print(", send errors ").dec(g_tx_errors).print('\n');
    console.print("  connection: ").print(connect_status());
    if (connected()) console.print(" to ").print(connected_ssid());
    console.print('\n');
    Network nets[kMaxNets];
    const int n = networks(nets, kMaxNets);
    for (int i = 0; i < n; ++i) {
        console.print("  ").print(nets[i].ssid[0] ? nets[i].ssid : "(hidden)").print("  ch ").dec(uint64_t(nets[i].channel))
               .print("  ").print(nets[i].rssi < 0 ? "-" : "").dec(uint64_t(nets[i].rssi < 0 ? -nets[i].rssi : nets[i].rssi))
               .print(" dBm").print(nets[i].secured ? (nets[i].wpa2 ? "  WPA2" : "  locked") : "  open").print('\n');
    }
}

} // namespace wifi
