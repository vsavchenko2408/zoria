#include "gm45.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "timer.hpp"
#include "console.hpp"

namespace gm45 {

namespace {

// ---- Регістри (зсуви від BAR0) -------------------------------------------------
constexpr uint32_t LVDS            = 0x61180;
constexpr uint32_t LVDS_PORT_EN    = 1u << 31;
constexpr uint32_t LVDS_PIPE_B     = 1u << 30;

constexpr uint32_t PFIT_CONTROL    = 0x61230;
constexpr uint32_t PFIT_ENABLE     = 1u << 31;
constexpr uint32_t PFIT_PGM_RATIOS = 0x61234;

// Таймінги конвеєра: A = 0x60000, B = 0x61000. Значення зберігаються як (N - 1).
constexpr uint32_t HTOTAL(int p)   { return 0x60000 + p * 0x1000; }
constexpr uint32_t VTOTAL(int p)   { return 0x6000C + p * 0x1000; }
constexpr uint32_t PIPESRC(int p)  { return 0x6001C + p * 0x1000; }
// Конфігурація конвеєра: A = 0x70008, B = 0x71008.
constexpr uint32_t PIPECONF(int p) { return 0x70008 + p * 0x1000; }
constexpr uint32_t PIPE_ENABLE     = 1u << 31;
constexpr uint32_t PIPE_STATE_ON   = 1u << 30;

// Площина (plane) — те, що читає кадр з пам'яті: A = 0x70180, B = 0x71180.
constexpr uint32_t DSPCNTR(int pl)    { return 0x70180 + pl * 0x1000; }
constexpr uint32_t DSPLINOFF(int pl)  { return 0x70184 + pl * 0x1000; }
constexpr uint32_t DSPSTRIDE(int pl)  { return 0x70188 + pl * 0x1000; }
constexpr uint32_t DSPSURF(int pl)    { return 0x7019C + pl * 0x1000; }
constexpr uint32_t DSPTILEOFF(int pl) { return 0x701A4 + pl * 0x1000; }
constexpr uint32_t PLANE_ENABLE   = 1u << 31;
constexpr uint32_t PLANE_TILED    = 1u << 10;
constexpr uint32_t PLANE_PIPE_SHIFT = 24; // біти 25:24 — до якого конвеєра підключена

constexpr uint64_t kGttOffset = 2 * 1024 * 1024; // GTT лежить у BAR0 + 2 МБ (intel-gtt.c, gen 5)
constexpr uint64_t kMmioVirt  = 0xFFFFD00000000000ull; // куди відображаємо BAR0

struct Device {
    bool found = false;
    uint8_t bus = 0, dev = 0, fn = 0;
    uint64_t mmio_phys = 0;   // BAR0: регістри + GTT
    uint64_t gmadr_phys = 0;  // BAR2: апертура (вікно у відеопам'ять)
    volatile uint32_t* mmio = nullptr;
};
Device g;

uint64_t read_bar(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t offset) {
    const uint32_t lo = pci::read32(bus, dev, fn, offset);
    uint64_t addr = lo & ~0xFull;
    if (((lo >> 1) & 3) == 2) addr |= uint64_t(pci::read32(bus, dev, fn, offset + 4)) << 32; // 64-бітний BAR
    return addr;
}

uint32_t rd(uint32_t reg) { return g.mmio[reg / 4]; }
void wr(uint32_t reg, uint32_t v) { g.mmio[reg / 4] = v; }

uint32_t gtt_entry(uint64_t index) { return g.mmio[(kGttOffset / 4) + index]; }

bool wait_bits(uint32_t reg, uint32_t mask, bool set, uint64_t timeout_ms) {
    const uint64_t end = timer::ticks() + timeout_ms * timer::kHz / 1000 + 1;
    while (timer::ticks() < end) {
        if (((rd(reg) & mask) != 0) == set) return true;
        asm volatile("pause");
    }
    return ((rd(reg) & mask) != 0) == set;
}

// Знайти на шині PCI і відобразити регістри як некешовану пам'ять.
bool init_device() {
    if (g.found) return true;
    for (uint8_t dev = 0; dev < 32; ++dev) {
        const uint32_t id = pci::read32(0, dev, 0, 0);
        if ((id & 0xFFFF) != 0x8086 || (id >> 16) != 0x2A42) continue;
        g.bus = 0; g.dev = dev; g.fn = 0;
        g.mmio_phys = read_bar(0, dev, 0, 0x10);
        g.gmadr_phys = read_bar(0, dev, 0, 0x18);
        // 4 МБ: 512 КБ регістрів + GTT з 2 МБ. NoCache — регістри не можна кешувати.
        for (uint64_t off = 0; off < 4 * 1024 * 1024; off += pmm::kPageSize)
            vmm::map_page(kMmioVirt + off, g.mmio_phys + off,
                          vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
        g.mmio = reinterpret_cast<volatile uint32_t*>(kMmioVirt);
        g.found = true;
        return true;
    }
    return false;
}

struct State {
    int pipe = -1, plane = -1;
    uint32_t lvds = 0, pfit = 0, pipeconf = 0, htotal = 0, vtotal = 0, pipesrc = 0;
    uint32_t dspcntr = 0, stride = 0, surf = 0;
    uint64_t native_w = 0, native_h = 0, src_w = 0, src_h = 0;
};

State read_state() {
    State s;
    s.lvds = rd(LVDS);
    s.pipe = (s.lvds & LVDS_PIPE_B) ? 1 : 0;
    s.pfit = rd(PFIT_CONTROL);
    s.pipeconf = rd(PIPECONF(s.pipe));
    s.htotal = rd(HTOTAL(s.pipe));
    s.vtotal = rd(VTOTAL(s.pipe));
    s.pipesrc = rd(PIPESRC(s.pipe));
    s.native_w = (s.htotal & 0xFFFF) + 1;   // HACTIVE + 1
    s.native_h = (s.vtotal & 0xFFFF) + 1;   // VACTIVE + 1
    s.src_w = (s.pipesrc >> 16) + 1;
    s.src_h = (s.pipesrc & 0xFFFF) + 1;
    for (int pl = 0; pl < 2; ++pl) {
        const uint32_t c = rd(DSPCNTR(pl));
        if ((c & PLANE_ENABLE) && int((c >> PLANE_PIPE_SHIFT) & 3) == s.pipe) {
            s.plane = pl;
            s.dspcntr = c;
            s.stride = rd(DSPSTRIDE(pl));
            s.surf = rd(DSPSURF(pl));
            break;
        }
    }
    return s;
}

void hex_line(const char* name, uint32_t v) {
    console.print("  ").print(name).print(" = ").hex(v, 8).print('\n');
}

// Перевірити, що GTT покриває потрібну кількість байтів від surf.
uint64_t gtt_valid_bytes(uint32_t surf, uint64_t want) {
    uint64_t ok = 0;
    for (uint64_t off = 0; off < want; off += pmm::kPageSize, ok += pmm::kPageSize)
        if (!(gtt_entry((surf + off) / pmm::kPageSize) & 1)) break;
    return ok;
}

} // namespace

bool detect() { return init_device(); }

void print_report() {
    if (!init_device()) {
        console.print("Intel GM45 (8086:2a42) not found.\n");
        return;
    }
    console.print("Intel GM45 at PCI 00:").hex(g.dev, 2).print(".0\n");
    console.print("  MMIO (BAR0)     = ").hex(g.mmio_phys, 8).print('\n');
    console.print("  Aperture (BAR2) = ").hex(g.gmadr_phys, 8).print('\n');

    const State s = read_state();
    hex_line("LVDS        ", s.lvds);
    console.print("  -> LVDS port ").print(s.lvds & LVDS_PORT_EN ? "ON" : "off")
           .print(", on pipe ").print(s.pipe ? "B" : "A").print('\n');
    hex_line("PIPECONF    ", s.pipeconf);
    hex_line("HTOTAL      ", s.htotal);
    hex_line("VTOTAL      ", s.vtotal);
    hex_line("PIPESRC     ", s.pipesrc);
    console.print("  -> panel (native): ").dec(s.native_w).print('x').dec(s.native_h)
           .print(",  source (picture): ").dec(s.src_w).print('x').dec(s.src_h).print('\n');
    hex_line("PFIT_CONTROL", s.pfit);
    hex_line("PFIT_RATIOS ", rd(PFIT_PGM_RATIOS));
    console.print("  -> panel fitter ").print(s.pfit & PFIT_ENABLE ? "ON (stretching)" : "off").print('\n');
    if (s.plane < 0) {
        console.print("  No enabled plane on this pipe!\n");
        return;
    }
    console.print("  Plane ").print(s.plane ? "B" : "A").print(":\n");
    hex_line("DSPCNTR     ", s.dspcntr);
    hex_line("DSPSTRIDE   ", s.stride);
    hex_line("DSPSURF     ", s.surf);
    console.print("  -> ").print(s.dspcntr & PLANE_TILED ? "TILED" : "linear").print(" framebuffer at aperture+")
           .hex(s.surf).print('\n');
    const uint64_t need = s.native_w * s.native_h * 4;
    console.print("  GTT: ").dec(gtt_valid_bytes(s.surf, need) / 1024).print(" KB of ")
           .dec(need / 1024).print(" KB needed for native mode are mapped\n");
}

bool switch_to_native(Mode& out) {
    if (!init_device()) {
        console.print("Intel GM45 not found.\n");
        return false;
    }
    const State s = read_state();
    const uint64_t w = s.native_w, h = s.native_h, pitch = w * 4;

    // Перевірки безпеки: не чіпаємо нічого, якщо стан не той, що ми очікуємо.
    if (!(s.lvds & LVDS_PORT_EN))      { console.print("LVDS panel is not enabled.\n"); return false; }
    if (s.plane < 0)                   { console.print("No active display plane.\n"); return false; }
    if (s.dspcntr & PLANE_TILED)       { console.print("Framebuffer is tiled, not supported yet.\n"); return false; }
    if (w < 640 || h < 480 || w > 2048 || h > 2048) { console.print("Strange panel size, aborting.\n"); return false; }
    if (s.src_w == w && s.src_h == h && !(s.pfit & PFIT_ENABLE)) {
        console.print("Already at native resolution.\n");
        return false;
    }
    if (gtt_valid_bytes(s.surf, pitch * h) < pitch * h) {
        console.print("GTT does not cover enough video memory, aborting.\n");
        return false;
    }

    auto* fb = pmm::phys_to_virt<uint32_t>(g.gmadr_phys + s.surf);
    const int pipe = s.pipe, plane = s.plane;

    // 1. Вимкнути площину (запис у DSPSURF "фіксує" нові значення регістрів).
    wr(DSPCNTR(plane), s.dspcntr & ~PLANE_ENABLE);
    wr(DSPSURF(plane), s.surf);
    timer::sleep_ms(50);

    // 2. Вимкнути конвеєр і дочекатися, поки він справді зупиниться.
    wr(PIPECONF(pipe), s.pipeconf & ~PIPE_ENABLE);
    if (!wait_bits(PIPECONF(pipe), PIPE_STATE_ON, false, 200)) {
        wr(PIPECONF(pipe), s.pipeconf);        // відкат
        wr(DSPCNTR(plane), s.dspcntr);
        wr(DSPSURF(plane), s.surf);
        console.print("Pipe did not stop, restored old state.\n");
        return false;
    }

    // 3. Вимкнути розтягування і задати рідний розмір кадру.
    wr(PFIT_CONTROL, 0);
    wr(PIPESRC(pipe), uint32_t((w - 1) << 16) | uint32_t(h - 1));

    // 4. Очистити новий кадр, поки екран вимкнений.
    for (uint64_t i = 0; i < w * h; ++i) fb[i] = 0;

    // 5. Площина: новий крок рядка (stride), без зсувів.
    wr(DSPSTRIDE(plane), uint32_t(pitch));
    wr(DSPLINOFF(plane), 0);
    wr(DSPTILEOFF(plane), 0);

    // 6. Увімкнути конвеєр, потім площину.
    wr(PIPECONF(pipe), s.pipeconf | PIPE_ENABLE);
    const bool pipe_on = wait_bits(PIPECONF(pipe), PIPE_STATE_ON, true, 200);
    wr(DSPCNTR(plane), s.dspcntr | PLANE_ENABLE);
    wr(DSPSURF(plane), s.surf);
    timer::sleep_ms(50);

    out = {fb, w, h, pitch};
    if (!pipe_on) console.print("Warning: pipe did not report ON state.\n");
    return true;
}

// ---- Підсвітка матриці ----------------------------------------------------------------
// Регістри з Linux i915 (intel_backlight.c, intel_backlight_regs.h), для gen4 (GM45):
// BLC_PWM_CTL 0x61254: біти 31:16 — довжина циклу ШІМ (максимум), 15:0 — скільки з них світить.
// Полярність і режим "combination" налаштовує BIOS у BLC_PWM_CTL2, ми їх не чіпаємо.
namespace {
constexpr uint32_t BLC_PWM_CTL = 0x61254;
uint32_t g_bl_max = 0;
uint32_t g_bl_user = 0;   // яскравість, яку вибрав користувач (сирий рівень)
}

bool backlight_available() {
    if (!init_device()) return false;
    if (!g_bl_max) {
        g_bl_max = rd(BLC_PWM_CTL) >> 16;
        g_bl_user = rd(BLC_PWM_CTL) & 0xFFFF;
    }
    return g_bl_max != 0;
}

unsigned backlight_percent() {
    if (!backlight_available()) return 0;
    return unsigned((rd(BLC_PWM_CTL) & 0xFFFF) * 100ull / g_bl_max);
}

void set_backlight_percent(unsigned percent, bool remember) {
    if (!backlight_available()) return;
    if (percent > 100) percent = 100;
    if (percent < 5) percent = 5;                 // зовсім темний екран легко сплутати з вимкненим
    const uint32_t level = uint32_t(uint64_t(g_bl_max) * percent / 100);
    wr(BLC_PWM_CTL, (rd(BLC_PWM_CTL) & 0xFFFF0000u) | level);
    if (remember) g_bl_user = level;
}

// Запасний шлях (старий, "legacy"): байт LBPC у конфігураційному просторі PCI відеокарти, 0xF4.
// Адреса з Linux i915 (PCI_LBPC 0xf4, "legacy/combination backlight modes").
constexpr uint8_t PCI_LBPC = 0xF4;

uint8_t lbpc() {
    if (!init_device()) return 0;
    return uint8_t(pci::read32(g.bus, g.dev, g.fn, PCI_LBPC) & 0xFF);
}

void set_lbpc(uint8_t v) {
    if (!init_device()) return;
    const uint32_t old = pci::read32(g.bus, g.dev, g.fn, PCI_LBPC);
    pci::write32(g.bus, g.dev, g.fn, PCI_LBPC, (old & ~0xFFu) | v);
}

void remember_backlight() {   // яскравість могли змінити клавішами Fn (через BIOS) — запам'ятати її
    if (backlight_available()) g_bl_user = rd(BLC_PWM_CTL) & 0xFFFF;
}

unsigned backlight_user_percent() {
    if (!backlight_available()) return 0;
    return unsigned(g_bl_user * 100ull / g_bl_max);
}

// ---- Сон: зберегти й відновити дисплей ------------------------------------------------
// Після S3 BIOS екран не вмикає (відеоадаптер знеструмлено). Тож перед сном знімаємо копію
// регістрів дисплея, а після — записуємо назад у тому порядку, що й драйвер i915 у Linux
// (i915_restore_display): GTT, генератор такту, таймінги, конвеєр, площина, порт LVDS, живлення панелі.
namespace {
struct Saved {
    bool valid = false;
    uint32_t pgetbl, vgacntrl, dpll[2], dpll_md[2], fp0[2], fp1[2];
    uint32_t timing[2][7], pipeconf[2];
    uint32_t dspcntr[2], dsplinoff[2], dspstride[2], dspsurf[2], dsptileoff[2];
    uint32_t pfit, pfit_ratios, lvds, pp_on, pp_off, pp_div, pp_ctl, blc, blc2;
    uint32_t dsparb, fw_blc, fw_blc2, fw_self;
    uint8_t lbpc;
    uint32_t* gtt = nullptr;      // записи GTT для кадру
    uint32_t gtt_first = 0, gtt_count = 0;
} g_saved;
constexpr uint32_t PGETBL_CTL = 0x2020, VGACNTRL = 0x71400, PP_STATUS = 0x61200, PP_CONTROL = 0x61204;
constexpr uint32_t DPLL(int p) { return 0x6014 + p * 4; }
constexpr uint32_t DPLL_MD(int p) { return 0x601C + p * 4; }
constexpr uint32_t FP0(int p) { return 0x6040 + p * 8; }
constexpr uint32_t FP1(int p) { return 0x6044 + p * 8; }
constexpr uint32_t kTimingOff[7] = {0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x1C};   // HTOTAL..VSYNC, PIPESRC
void tiny_delay_us(int us) { for (int i = 0; i < us * 4; ++i) asm volatile("outb %%al, $0x80" : : "a"(0)); }
}

void save_display() {
    if (!init_device()) return;
    Saved& v = g_saved;
    v.pgetbl = rd(PGETBL_CTL);
    v.vgacntrl = rd(VGACNTRL);
    for (int p = 0; p < 2; ++p) {
        v.dpll[p] = rd(DPLL(p)); v.dpll_md[p] = rd(DPLL_MD(p)); v.fp0[p] = rd(FP0(p)); v.fp1[p] = rd(FP1(p));
        for (int k = 0; k < 7; ++k) v.timing[p][k] = rd(HTOTAL(p) + kTimingOff[k]);
        v.pipeconf[p] = rd(PIPECONF(p));
        v.dspcntr[p] = rd(DSPCNTR(p)); v.dsplinoff[p] = rd(DSPLINOFF(p)); v.dspstride[p] = rd(DSPSTRIDE(p));
        v.dspsurf[p] = rd(DSPSURF(p)); v.dsptileoff[p] = rd(DSPTILEOFF(p));
    }
    v.pfit = rd(PFIT_CONTROL); v.pfit_ratios = rd(PFIT_PGM_RATIOS); v.lvds = rd(LVDS);
    v.pp_on = rd(0x61208); v.pp_off = rd(0x6120C); v.pp_div = rd(0x61210); v.pp_ctl = rd(PP_CONTROL);
    v.blc = rd(BLC_PWM_CTL); v.blc2 = rd(0x61250);
    v.dsparb = rd(0x70030); v.fw_blc = rd(0x20D8); v.fw_blc2 = rd(0x20DC); v.fw_self = rd(0x20E0);
    v.lbpc = lbpc();
    // Записи GTT для кадру (на випадок, якщо пам'ять GTT після сну не збереглась).
    const State s = read_state();
    if (s.plane >= 0) {
        const uint64_t bytes = uint64_t(s.stride) * s.src_h;
        v.gtt_first = s.surf / 4096;
        v.gtt_count = uint32_t((bytes + 4095) / 4096);
        delete[] v.gtt;
        v.gtt = new uint32_t[v.gtt_count];
        for (uint32_t i = 0; i < v.gtt_count; ++i) v.gtt[i] = gtt_entry(v.gtt_first + i);
    }
    v.valid = true;
}

bool restore_display() {
    if (!g_saved.valid || !init_device()) return false;
    const Saved& v = g_saved;
    pci::write32(g.bus, g.dev, g.fn, 0x04, pci::read32(g.bus, g.dev, g.fn, 0x04) | 0x07);   // пам'ять, I/O, DMA
    wr(PGETBL_CTL, v.pgetbl);
    for (uint32_t i = 0; i < v.gtt_count; ++i) g.mmio[(kGttOffset / 4) + v.gtt_first + i] = v.gtt[i];
    (void)rd(PGETBL_CTL);
    wr(VGACNTRL, v.vgacntrl);
    wr(0x61208, v.pp_on); wr(0x6120C, v.pp_off); wr(0x61210, v.pp_div);
    wr(0x61250, v.blc2); wr(BLC_PWM_CTL, v.blc);
    for (int p = 0; p < 2; ++p) {                  // генератори такту: спершу дільники, потім PLL
        if (!(v.dpll[p] & (1u << 31))) continue;
        wr(FP0(p), v.fp0[p]); wr(FP1(p), v.fp1[p]);
        wr(DPLL(p), v.dpll[p] & ~(1u << 31));      // спершу вимкнений, з налаштуваннями
        (void)rd(DPLL(p)); tiny_delay_us(150);
        wr(DPLL(p), v.dpll[p]);
        (void)rd(DPLL(p)); tiny_delay_us(150);
        wr(DPLL_MD(p), v.dpll_md[p]);
        wr(DPLL(p), v.dpll[p]);
        (void)rd(DPLL(p)); tiny_delay_us(150);
    }
    for (int p = 0; p < 2; ++p)
        for (int k = 0; k < 7; ++k) wr(HTOTAL(p) + kTimingOff[k], v.timing[p][k]);
    wr(PFIT_PGM_RATIOS, v.pfit_ratios); wr(PFIT_CONTROL, v.pfit);
    wr(0x70030, v.dsparb); wr(0x20D8, v.fw_blc); wr(0x20DC, v.fw_blc2); wr(0x20E0, v.fw_self);
    wr(LVDS, v.lvds);                              // порт до панелі (з вибором конвеєра)
    for (int p = 0; p < 2; ++p) {
        wr(PIPECONF(p), v.pipeconf[p]);
        if (v.pipeconf[p] & PIPE_ENABLE) wait_bits(PIPECONF(p), PIPE_STATE_ON, true, 100);
    }
    for (int pl = 0; pl < 2; ++pl) {
        wr(DSPSTRIDE(pl), v.dspstride[pl]); wr(DSPLINOFF(pl), v.dsplinoff[pl]); wr(DSPTILEOFF(pl), v.dsptileoff[pl]);
        wr(DSPCNTR(pl), v.dspcntr[pl]);
        wr(DSPSURF(pl), v.dspsurf[pl]);            // запис адреси "фіксує" площину
    }
    wr(PP_CONTROL, v.pp_ctl);                      // живлення панелі
    if (v.pp_ctl & 1) wait_bits(PP_STATUS, 1u << 31, true, 1000);
    set_lbpc(v.lbpc);
    wr(BLC_PWM_CTL, v.blc);
    return true;
}

} // namespace gm45
