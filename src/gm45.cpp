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

uint32_t cfg_read(uint8_t off) { return pci::read32(g.bus, g.dev, g.fn, off); }
void cfg_write(uint8_t off, uint32_t v) { pci::write32(g.bus, g.dev, g.fn, off, v); }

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
        uint64_t bytes = uint64_t(s.stride) * s.src_h;
        const uint64_t used = gpu::vram_end();                 // ще й другий кадр, кільце GPU, кадр монітора
        if (used > s.surf + bytes) bytes = used - s.surf;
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

bool current_native(Mode& out) {
    if (!init_device()) return false;
    const State s = read_state();
    if (!(s.lvds & LVDS_PORT_EN) || s.plane < 0 || (s.dspcntr & PLANE_TILED)) return false;
    if (s.src_w != s.native_w || s.src_h != s.native_h || (s.pfit & PFIT_ENABLE)) return false;
    if (s.stride < s.native_w * 4) return false;
    out = {pmm::phys_to_virt<uint32_t>(g.gmadr_phys + s.surf), s.native_w, s.native_h, s.stride};
    return true;
}

} // namespace gm45

// =========================================================================================
// Прискорення відео. Регістри й послідовності звірені з драйвером Linux i915:
//   display/i9xx_plane_regs.h (DSPSURFLIVE 0x701AC, g4x+), display/intel_dpll.c (g4x PLL),
//   display/intel_crt.c + intel_crt_regs.h (ADPA), display/intel_gmbus.c (+_regs.h),
//   display/i9xx_wm.c (водяні знаки g4x), gt/intel_ring_submission.c (кільце),
//   gt/intel_gpu_commands.h (XY_COLOR_BLT, XY_SRC_COPY_BLT), drivers/char/agp/intel-gtt.c (GTT).
// =========================================================================================
#include "lock.hpp"
#include "scheduler.hpp"
#include "gui.hpp"

namespace gpu {
namespace {

using gm45::rd;
using gm45::wr;

constexpr uint32_t DSPSURFLIVE(int pl) { return 0x701AC + pl * 0x1000; }
constexpr uint32_t HBLANK(int p) { return 0x60004 + p * 0x1000; }
constexpr uint32_t HSYNC(int p)  { return 0x60008 + p * 0x1000; }
constexpr uint32_t VBLANK(int p) { return 0x60010 + p * 0x1000; }
constexpr uint32_t VSYNC(int p)  { return 0x60014 + p * 0x1000; }
constexpr uint32_t BCLRPAT(int p) { return 0x60020 + p * 0x1000; }
constexpr uint32_t ADPA = 0x61100;
constexpr uint32_t ADPA_DAC_ENABLE = 1u << 31, ADPA_PIPE_B = 1u << 30;
constexpr uint32_t ADPA_VSYNC_HIGH = 1u << 4, ADPA_HSYNC_HIGH = 1u << 3;
constexpr uint32_t DSPFW1 = 0x70034, DSPFW3 = 0x7003C, FW_BLC_SELF = 0x20E0;
constexpr uint32_t DSPFW_HPLL_SR_EN = 1u << 31, FW_BLC_SELF_EN = 1u << 15;
// Кільце рендера (на GM45 через нього йдуть і 2D-команди блітера).
constexpr uint32_t RING_TAIL = 0x2030, RING_HEAD = 0x2034, RING_START = 0x2038, RING_CTL = 0x203C, MI_MODE = 0x209C;
constexpr uint32_t HEAD_ADDR = 0x001FFFFC, RING_VALID = 1, STOP_RING = 1u << 8;
constexpr uint32_t MI_NOOP = 0, MI_FLUSH = 0x04u << 23;
constexpr uint32_t XY_COLOR_BLT = (2u << 29) | (0x50u << 22), XY_SRC_COPY_BLT = (2u << 29) | (0x53u << 22);
constexpr uint32_t BLT_WRITE_RGBA = 3u << 20, BLT_DEPTH_32 = 3u << 24;
constexpr uint32_t ROP_SRC_COPY = 0xCCu << 16, ROP_COLOR_COPY = 0xF0u << 16;
// GMBUS (I2C до монітора).
constexpr uint32_t GMBUS0 = 0x5100, GMBUS1 = 0x5104, GMBUS2 = 0x5108, GMBUS3 = 0x510C, GMBUS4 = 0x5110;
constexpr uint32_t GMBUS_SW_CLR_INT = 1u << 31, GMBUS_SW_RDY = 1u << 30, GMBUS_CYCLE_WAIT = 1u << 25,
                   GMBUS_CYCLE_INDEX = 2u << 25, GMBUS_CYCLE_STOP = 4u << 25;
constexpr uint32_t GMBUS_HW_RDY = 1u << 11, GMBUS_SATOER = 1u << 10, GMBUS_ACTIVE = 1u << 9;
constexpr uint32_t GMBUS_PIN_VGADDC = 2;

constexpr uint64_t kRingSize = 64 * 1024;
constexpr uint64_t kApertureUse = 96ull * 1024 * 1024;     // беремо не більше першої частини апертури

struct State {
    bool ready = false;
    int pipe = 1, plane = 0;
    uint64_t w = 0, h = 0, pitch = 0;
    uint32_t surf[2] = {0, 0};
    uint32_t* px[2] = {nullptr, nullptr};
    int front = 0, target = 0;
    bool pending = false;
    uint64_t pending_since = 0;
    bool dbl = false;
    // відеопам'ять, яку роздаємо (зсуви в апертурі)
    uint32_t next = 0;
    uint32_t sys_pages = 0;          // сторінок ОЗП, підставлених у GTT, де не було відеопам'яті
    // write-combining
    bool wc = false;
    uint32_t us_before = 0, us_after = 0;
    // блітер
    bool blt = false;
    const char* blt_why = "not started";
    uint32_t ring_off = 0, scratch_off = 0;
    volatile uint32_t* ring = nullptr;
    volatile uint32_t* scratch = nullptr;
    uint32_t tail = 0;
    // зовнішній монітор
    bool ext_connected = false, ext_on = false;
    char ext_name[14] = "";
    int ext_w = 0, ext_h = 0, ext_hz = 0;
    uint32_t ext_surf = 0, ext_bytes = 0;
    uint32_t* ext_px = nullptr;
    uint64_t ext_pitch = 0;
    int64_t ext_ox = 0, ext_oy = 0;
    uint32_t saved_fw1 = 0, saved_fw3 = 0, saved_self = 0;
    Options opt;
    // 3D-рушій
    bool r3d = false;
    bool r3d_busy = false;                     // зараз виконується 3D-пакет (для звіту про зависання)
    const char* r3d_why = "not started";
} S;

bool gpu3d_scale_to_ext();                 // нижче, у частині про 3D

uint32_t* aperture(uint32_t off) { return pmm::phys_to_virt<uint32_t>(gm45::g.gmadr_phys + off); }

// ---- Відеопам'ять: зсуви в апертурі, покриті GTT ---------------------------------------
// GTT — таблиця "сторінка апертури -> фізична сторінка". BIOS заповнює її для вкраденої
// відеопам'яті (stolen); якщо записів не вистачає, підставляємо сторінки ОЗП
// (формат запису gen4: адреса | біти 35:32 у 7:4 | 1 = дійсний, intel-gtt.c i965_write_entry).
uint32_t alloc_vram(uint64_t bytes, uint64_t align) {
    const uint64_t off = (uint64_t(S.next) + align - 1) & ~(align - 1);
    const uint64_t end = (off + bytes + 4095) & ~4095ull;
    if (end > kApertureUse) return 0xFFFFFFFFu;
    // Довіряємо лише записам, що йдуть поспіль від початку вкраденої пам'яті: BIOS часто
    // направляє решту апертури на одну "сміттєву" сторінку, і тоді всі кадри були б однією сторінкою.
    auto pte_phys = [](uint32_t e) { return uint64_t(e & 0xFFFFF000u) | (uint64_t(e & 0xF0u) << 28); };
    const uint64_t base = pte_phys(gm45::gtt_entry(0));
    bool added = false;
    for (uint64_t a = off; a < end; a += 4096) {
        const uint64_t i = a / 4096;
        const uint32_t e = gm45::gtt_entry(i);
        if ((e & 1) && pte_phys(e) == base + a) continue;
        const uint64_t phys = pmm::alloc_page_below(1ull << 32);
        if (!phys) return 0xFFFFFFFFu;
        gm45::g.mmio[(gm45::kGttOffset / 4) + i] = uint32_t(phys | ((phys >> 28) & 0xF0)) | 1u;
        ++S.sys_pages;
        added = true;
    }
    (void)gm45::gtt_entry((end - 4096) / 4096);              // прочитати назад — записи дійшли
    // Процесор міг тримати ці сторінки ОЗП у кеші (через пряме відображення) — скинути,
    // щоб старі рядки кешу пізніше не затерли те, що пише GPU.
    if (added) asm volatile("wbinvd" : : : "memory");
    S.next = uint32_t(end);
    return uint32_t(off);
}

uint64_t now_ms() { return timer::ticks() * 1000 / timer::kHz; }

// Скільки мікросекунд іде на запис повного кадру процесором (середнє за ~200 мс).
uint32_t bench_fill(uint32_t* px, uint64_t words) {
    const uint64_t t0 = timer::ticks();
    while (timer::ticks() == t0) asm volatile("pause");
    const uint64_t start = timer::ticks();
    uint64_t frames = 0;
    while (timer::ticks() - start < timer::kHz / 5 || frames < 2) {
        for (uint64_t i = 0; i < words; ++i) px[i] = 0;
        ++frames;
        if (frames > 400) break;
    }
    asm volatile("sfence" : : : "memory");
    const uint64_t ms = (timer::ticks() - start) * 1000 / timer::kHz;
    return uint32_t(ms * 1000 / frames);
}

// ---- Зависання GPU: знімок регістрів і скидання рушія рендерингу ------------------------------
char g_hang[96];                               // що було в GPU, коли він завис (для команди gpu)
void note_hang(const char* what) {
    int k = 0;
    auto put = [&](const char* t) { while (*t && k < 94) g_hang[k++] = *t++; };
    auto hex = [&](uint32_t v) { for (int i = 7; i >= 0 && k < 94; --i) g_hang[k++] = "0123456789abcdef"[(v >> (i * 4)) & 15]; };
    put(what);
    put(": ACTHD "); hex(rd(0x2074));
    put(" IPEHR "); hex(rd(0x2068));
    put(" EIR "); hex(rd(0x20B0));
    g_hang[k] = 0;
}

// Налаштування рушія, без яких g4x зависає на 3D (Linux: g4x_init_clock_gating, gen4/g4x workarounds).
void gt_workarounds() {
    wr(0x6204, 0);                                            // RENCLK_GATE_D1
    wr(0x6208, (1u << 9) | (1u << 7) | (1u << 6));            // RENCLK_GATE_D2: не гасити такт VF, GS, CL
    wr(0x6210, 0);                                            // RAMCLK_GATE_D
    wr(0x2120, (1u << 16) | ((1u << 8) << 16) | (1u << 8));   // CACHE_MODE_0: без RC_OP_FLUSH, з CM0_PIPELINED_RENDER_FLUSH_DISABLE
    wr(0x209C, ((1u << 6) << 16) | (1u << 6));                // MI_MODE: VS_TIMER_DISPATCH
    wr(0x21D0, ((1u << 4) << 16) | (1u << 4));                // ECOSKPD: ECO_CONSTANT_BUFFER_SR_DISABLE
    (void)rd(0x21D0);
}

// Скидання рендер-рушія через PCI-регістр GDRST (0xC0) — як g4x_do_reset у Linux. Дисплей не зачіпає.
bool gpu_reset() {
    auto cfg = [](uint8_t v) {
        const uint32_t old = gm45::cfg_read(0xC0);
        gm45::cfg_write(0xC0, (old & ~0xFFu) | v);
    };
    auto done = [] { return (gm45::cfg_read(0xC0) & 1) == 0; };
    auto wait = [&] { for (int i = 0; i < 50000; ++i) { if (done()) return true; asm volatile("outb %%al, $0x80" : : "a"(0)); } return done(); };
    wr(0x620C, rd(0x620C) | (1u << 4));                       // VDECCLK_GATE_D: WaVcpClkGateDisableForMediaReset
    (void)rd(0x620C);
    cfg((3u << 2) | 1); bool ok = wait();                     // GRDOM_MEDIA
    if (ok) { cfg((1u << 2) | 1); ok = wait(); }              // GRDOM_RENDER
    cfg(0);
    wr(0x620C, rd(0x620C) & ~(1u << 4));
    (void)rd(0x620C);
    if (ok) gt_workarounds();
    return ok;
}

bool ring_start();
bool blt_selftest();
// 3D завис: скинути рушій і повернути 2D (3D лишається вимкненим до перезавантаження).
void recover_2d() {
    S.r3d = false;
    S.r3d_why = "hung at start, turned off (see gpu)";
    if (!gpu_reset()) { S.blt_why = "GPU reset failed"; return; }
    if (ring_start() && blt_selftest()) { S.blt = true; S.blt_why = "on"; }
}

// ---- Блітер -------------------------------------------------------------------------------
bool ring_idle(uint64_t timeout_ms) {          // без таймера: працює й з вимкненими перериваннями
    for (uint64_t i = 0; i < timeout_ms * 250; ++i) {
        if ((rd(RING_HEAD) & HEAD_ADDR) == (rd(RING_TAIL) & 0x1FFFF8)) return true;
        for (int k = 0; k < 4; ++k) asm volatile("outb %%al, $0x80" : : "a"(0));
    }
    return (rd(RING_HEAD) & HEAD_ADDR) == (rd(RING_TAIL) & 0x1FFFF8);
}

void ring_stop() {
    wr(RING_HEAD, rd(RING_TAIL));
    (void)rd(RING_HEAD);
    wr(RING_CTL, 0);
    (void)rd(RING_CTL);
    wr(RING_HEAD, 0);
    wr(RING_TAIL, 0);
}

bool ring_start() {
    ring_stop();
    if ((rd(RING_HEAD) & HEAD_ADDR) != 0) { S.blt_why = "ring did not stop"; return false; }
    wr(RING_START, S.ring_off);
    for (int i = 0; i < 50 && rd(RING_HEAD) != 0; ++i) { wr(RING_HEAD, 0); timer::sleep_ms(1); }
    wr(RING_TAIL, 0);
    if ((rd(RING_HEAD) & HEAD_ADDR) != (rd(RING_TAIL) & 0x1FFFF8)) { S.blt_why = "ring head/tail mismatch"; return false; }
    wr(RING_CTL, uint32_t((kRingSize - 4096) & 0x001FF000) | RING_VALID);
    if (!gm45::wait_bits(RING_CTL, RING_VALID, true, 10)) { S.blt_why = "ring did not start"; return false; }
    wr(MI_MODE, STOP_RING << 16);                             // "masked" регістр: зняти STOP_RING
    (void)rd(MI_MODE);
    S.tail = 0;
    return true;
}

// Записати команди й дочекатися, поки GPU їх виконає.
bool ring_submit(const uint32_t* cmd, uint32_t n) {
    if (n & 1) return false;                                  // хвіст має бути кратним 8 байтам
    if (S.tail + n * 4 + 8 > kRingSize) {                     // не вміщується до кінця — заповнити MI_NOOP і з початку
        while (S.tail < kRingSize) { S.ring[S.tail / 4] = MI_NOOP; S.tail += 4; }
        S.tail = 0;
    }
    for (uint32_t i = 0; i < n; ++i) S.ring[S.tail / 4 + i] = cmd[i];
    S.tail += n * 4;
    asm volatile("sfence" : : : "memory");                    // спершу дані в пам'ять, потім команда GPU
    wr(RING_TAIL, S.tail == kRingSize ? 0 : S.tail);
    if (S.tail == kRingSize) S.tail = 0;
    if (!ring_idle(100)) {
        note_hang(S.r3d_busy ? "3D hung" : "2D hung");
        S.blt = false;
        S.r3d = false;
        S.blt_why = "GPU stopped responding, turned off";
        S.r3d_why = "GPU stopped responding, turned off";
        ring_stop();
        return false;
    }
    return true;
}

bool blt_fill_rect(uint32_t surf, uint64_t pitch, int64_t x, int64_t y, int64_t w, int64_t h, uint32_t color) {
    const uint32_t c[8] = {XY_COLOR_BLT | BLT_WRITE_RGBA | (6 - 2), BLT_DEPTH_32 | ROP_COLOR_COPY | uint32_t(pitch),
                           uint32_t(y << 16 | x), uint32_t((y + h) << 16 | (x + w)), surf, color, MI_FLUSH, MI_NOOP};
    return ring_submit(c, 8);
}

bool blt_copy(uint32_t src, uint64_t spitch, int64_t sx, int64_t sy,
              uint32_t dst, uint64_t dpitch, int64_t dx, int64_t dy, int64_t w, int64_t h) {
    if (w <= 0 || h <= 0) return true;
    const uint32_t c[10] = {XY_SRC_COPY_BLT | BLT_WRITE_RGBA | (8 - 2), BLT_DEPTH_32 | ROP_SRC_COPY | uint32_t(dpitch),
                            uint32_t(dy << 16 | dx), uint32_t((dy + h) << 16 | (dx + w)), dst,
                            uint32_t(sy << 16 | sx), uint32_t(spitch), src, MI_FLUSH, MI_NOOP};
    return ring_submit(c, 10);
}

// Перевірка: залити й скопіювати шматок пробної пам'яті, прочитати процесором.
bool blt_selftest() {
    constexpr uint64_t P = 256;                               // крок рядка пробної ділянки, 64 пікселі
    volatile uint32_t* t = S.scratch;
    for (int i = 0; i < 64 * 64; ++i) t[i] = 0x11111111u;
    asm volatile("sfence" : : : "memory");
    if (!blt_fill_rect(S.scratch_off, P, 4, 4, 16, 8, 0x00C0FFEEu)) return false;
    if (t[4 * 64 + 4] != 0x00C0FFEEu || t[11 * 64 + 19] != 0x00C0FFEEu || t[4 * 64 + 20] != 0x11111111u || t[3 * 64 + 4] != 0x11111111u) {
        S.blt_why = "fill test failed"; return false;
    }
    if (!blt_copy(S.scratch_off, P, 4, 4, S.scratch_off, P, 30, 20, 16, 8)) return false;
    if (t[20 * 64 + 30] != 0x00C0FFEEu || t[27 * 64 + 45] != 0x00C0FFEEu || t[20 * 64 + 46] != 0x11111111u) {
        S.blt_why = "copy test failed"; return false;
    }
    return true;
}

void blt_init() {
    S.ring_off = alloc_vram(kRingSize, 4096);
    S.scratch_off = alloc_vram(64 * 1024, 4096);
    if (S.ring_off == 0xFFFFFFFFu || S.scratch_off == 0xFFFFFFFFu) { S.blt_why = "no video memory for the ring"; return; }
    S.ring = aperture(S.ring_off);
    S.scratch = aperture(S.scratch_off);
    for (uint64_t i = 0; i < kRingSize / 4; ++i) S.ring[i] = MI_NOOP;
    if (!ring_start()) return;
    S.blt = true;
    if (!blt_selftest()) { S.blt = false; ring_stop(); return; }
    S.blt_why = "on";
}

// ---- Очікування без таймера ----------------------------------------------------------------
// Частину кроків виконуємо з вимкненими перериваннями (IrqGuard) — там timer::ticks() стоїть.
// Тож чекаємо, рахуючи затримки на порту 0x80 (~1 мкс кожна).
void tiny_us(int us) { for (int i = 0; i < us * 2; ++i) asm volatile("outb %%al, $0x80" : : "a"(0)); }   // із запасом: outb 0,5–1 мкс
template <typename F> bool spin_until(F done, uint32_t us) {
    for (uint32_t i = 0; i < us; i += 4) { if (done()) return true; tiny_us(4); }
    return done();
}
bool wait_reg(uint32_t reg, uint32_t mask, bool set, uint32_t ms) {
    return spin_until([&] { return ((rd(reg) & mask) != 0) == set; }, ms * 1000);
}

// ---- Зовнішні роз'єми: VGA і два HDMI (g4x: порти B і C) ------------------------------------
constexpr uint32_t SDVO_ENABLE = 1u << 31, SDVO_DETECTED = 1u << 2, SDVO_ENCODING_HDMI = 2u << 10;
constexpr uint32_t SDVO_VSYNC_HIGH = 1u << 4, SDVO_HSYNC_HIGH = 1u << 3;
constexpr uint32_t DPLL_SDVO_HIGH_SPEED = 1u << 30;
struct Port { const char* name; uint32_t reg; uint32_t pin; bool hdmi; bool present; uint32_t max_khz; };
Port g_ports[3] = {
    {"VGA", ADPA, 2, false, true, 350000},
    {"HDMI", 0x61140, 5, true, false, 165000},      // GMBUS_PIN_DPB
    {"HDMI 2", 0x61160, 4, true, false, 165000},    // GMBUS_PIN_DPC
};

// ---- EDID через GMBUS (I2C до монітора) ---------------------------------------------------
bool gmbus_wait(uint32_t bit, uint32_t ms) {
    bool nak = false;
    const bool ok = spin_until([&] { const uint32_t st = rd(GMBUS2); if (st & GMBUS_SATOER) { nak = true; return true; } return (st & bit) != 0; }, ms * 1000);
    return ok && !nak;
}
void gmbus_reset() {
    wait_reg(GMBUS2, GMBUS_ACTIVE, false, 10);
    wr(GMBUS1, GMBUS_SW_CLR_INT);
    wr(GMBUS1, 0);
    wr(GMBUS0, 0);
}

bool read_edid_block(uint32_t pin, int block, uint8_t out[128]) {
    wr(GMBUS4, 0);
    wr(GMBUS0, pin);                                          // 100 кГц, лінії DDC потрібного роз'єму
    wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_INDEX | GMBUS_CYCLE_WAIT | (128u << 16) | (uint32_t(block * 128) << 8) | (0x50u << 1) | 1u);
    for (int i = 0; i < 128;) {
        if (!gmbus_wait(GMBUS_HW_RDY, 50)) { gmbus_reset(); return false; }
        uint32_t v = rd(GMBUS3);
        for (int k = 0; k < 4 && i < 128; ++k, ++i) { out[i] = uint8_t(v); v >>= 8; }
    }
    wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_STOP);
    wait_reg(GMBUS2, GMBUS_ACTIVE, false, 10);
    wr(GMBUS0, 0);
    uint8_t sum = 0;
    for (int i = 0; i < 128; ++i) sum = uint8_t(sum + out[i]);
    return sum == 0;
}

// Той самий EDID, але лініями DDC керуємо самі, біт за бітом (регістр GPIO). GMBUS із деякими
// моніторами на VGA не домовляється — i915 у такому разі робить так само (intel_crt_get_edid).
// Регістри й біти: intel_gmbus.c / intel_gmbus_regs.h.
constexpr uint32_t GPIOA = 0x5010;                            // VGA DDC; GPIOB = +4 ...
constexpr uint32_t GPIO_CLOCK_DIR_MASK = 1u << 0, GPIO_CLOCK_DIR_OUT = 1u << 1, GPIO_CLOCK_VAL_MASK = 1u << 2,
                   GPIO_CLOCK_VAL_IN = 1u << 4, GPIO_CLOCK_PULLUP_DISABLE = 1u << 5;
constexpr uint32_t GPIO_DATA_DIR_MASK = 1u << 8, GPIO_DATA_DIR_OUT = 1u << 9, GPIO_DATA_VAL_MASK = 1u << 10,
                   GPIO_DATA_VAL_IN = 1u << 12, GPIO_DATA_PULLUP_DISABLE = 1u << 13;
struct BitBus {
    uint32_t reg;
    uint32_t keep() const { return rd(reg) & (GPIO_DATA_PULLUP_DISABLE | GPIO_CLOCK_PULLUP_DISABLE); }
    void put(uint32_t v) { wr(reg, keep() | v); (void)rd(reg); }
    void data(bool hi) { put(hi ? GPIO_DATA_DIR_MASK : GPIO_DATA_DIR_MASK | GPIO_DATA_DIR_OUT | GPIO_DATA_VAL_MASK); tiny_us(5); }
    void clock_low() { put(GPIO_CLOCK_DIR_MASK | GPIO_CLOCK_DIR_OUT | GPIO_CLOCK_VAL_MASK); tiny_us(5); }
    bool clock_high() {                                       // відпустити SCL і дочекатися (монітор може притримати)
        put(GPIO_CLOCK_DIR_MASK);
        const bool ok = spin_until([&] { const uint32_t k = keep(); wr(reg, k | GPIO_CLOCK_DIR_MASK); wr(reg, k); return (rd(reg) & GPIO_CLOCK_VAL_IN) != 0; }, 2200);
        tiny_us(5);
        return ok;
    }
    bool data_in() { const uint32_t k = keep(); wr(reg, k | GPIO_DATA_DIR_MASK); wr(reg, k); return (rd(reg) & GPIO_DATA_VAL_IN) != 0; }
    bool start() { data(true); if (!clock_high()) return false; data(false); clock_low(); return true; }
    void stop() { data(false); clock_high(); data(true); }
    bool write(uint8_t b) {                                   // true — отримали ACK
        for (int i = 7; i >= 0; --i) { data((b >> i) & 1); if (!clock_high()) return false; clock_low(); }
        data(true);
        if (!clock_high()) return false;
        const bool ack = !data_in();
        clock_low();
        return ack;
    }
    bool read(uint8_t& b, bool ack) {
        data(true);
        b = 0;
        for (int i = 0; i < 8; ++i) { if (!clock_high()) return false; b = uint8_t(b << 1 | (data_in() ? 1 : 0)); clock_low(); }
        data(!ack);
        if (!clock_high()) return false;
        clock_low();
        data(true);
        return true;
    }
};
bool read_edid_block_gpio(uint32_t reg, int block, uint8_t out[128]) {
    gmbus_reset();                                            // лінії має відпустити GMBUS
    BitBus b{reg};
    bool ok = b.start() && b.write(0x50 << 1) && b.write(uint8_t(block * 128)) && b.start() && b.write(0x50 << 1 | 1);
    for (int i = 0; ok && i < 128; ++i) ok = b.read(out[i], i != 127);
    b.stop();
    if (!ok) return false;
    uint8_t sum = 0;
    for (int i = 0; i < 128; ++i) sum = uint8_t(sum + out[i]);
    return sum == 0;
}

bool read_edid(uint32_t pin, uint8_t out[256], bool gpio = false) {
    auto block = [&](int n, uint8_t* p) { return gpio ? read_edid_block_gpio(GPIOA, n, p) : read_edid_block(pin, n, p); };
    if (!block(0, out)) return false;
    static const uint8_t hdr[8] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
    for (int i = 0; i < 8; ++i) if (out[i] != hdr[i]) return false;
    if (out[126] == 0 || !block(1, out + 128)) for (int i = 128; i < 256; ++i) out[i] = 0;
    return true;
}

// Чи є на VGA монітор, навіть якщо EDID не читається: контролер міряє навантаження на лініях
// кольору (intel_crt_detect_hotplug; подвійна перевірка — як там для 4-ї серії).
constexpr uint32_t PORT_HOTPLUG_EN = 0x61110, PORT_HOTPLUG_STAT = 0x61114;
constexpr uint32_t CRT_HOTPLUG_FORCE_DETECT = 1u << 3, CRT_HOTPLUG_ACTIVATION_PERIOD_64 = 1u << 8, CRT_HOTPLUG_VOLTAGE_COMPARE_50 = 1u << 5,
                   CRT_HOTPLUG_VOLTAGE_COMPARE_MASK = 3u << 5, CRT_HOTPLUG_MONITOR_MASK = 3u << 8, CRT_HOTPLUG_INT_STATUS = 1u << 11;
bool vga_load_detect() {                                      // лише з потоку: може чекати до секунди
    const uint32_t en = (rd(PORT_HOTPLUG_EN) & ~(CRT_HOTPLUG_VOLTAGE_COMPARE_MASK | CRT_HOTPLUG_FORCE_DETECT))
                        | CRT_HOTPLUG_ACTIVATION_PERIOD_64 | CRT_HOTPLUG_VOLTAGE_COMPARE_50;
    bool done = false;
    for (int i = 0; i < 2; ++i) {
        wr(PORT_HOTPLUG_EN, en | CRT_HOTPLUG_FORCE_DETECT);
        done = false;
        for (const uint64_t end = now_ms() + 1000; now_ms() < end;) {
            if (!(rd(PORT_HOTPLUG_EN) & CRT_HOTPLUG_FORCE_DETECT)) { done = true; break; }
            sched::sleep_ms(10);
        }
    }
    const bool found = done && (rd(PORT_HOTPLUG_STAT) & CRT_HOTPLUG_MONITOR_MASK) != 0;
    wr(PORT_HOTPLUG_STAT, CRT_HOTPLUG_INT_STATUS);
    wr(PORT_HOTPLUG_EN, en);
    return found;
}

struct Timing {
    uint32_t clock_khz;
    int hact, hsync_start, hsync_end, htotal;
    int vact, vsync_start, vsync_end, vtotal;
    bool hpos, vpos;
};

bool parse_dtd(const uint8_t* d, Timing& t) {
    const uint32_t clk = uint32_t(d[0] | d[1] << 8) * 10;
    if (!clk) return false;
    if (d[17] & 0x80) return false;                           // через рядок — не підтримуємо
    const int hact = d[2] | (d[4] >> 4) << 8, hbl = d[3] | (d[4] & 0xF) << 8;
    const int vact = d[5] | (d[7] >> 4) << 8, vbl = d[6] | (d[7] & 0xF) << 8;
    const int hso = d[8] | ((d[11] >> 6) & 3) << 8, hsw = d[9] | ((d[11] >> 4) & 3) << 8;
    const int vso = (d[10] >> 4) | ((d[11] >> 2) & 3) << 4, vsw = (d[10] & 0xF) | (d[11] & 3) << 4;
    if (hact < 320 || vact < 200 || !hbl || !vbl) return false;
    t = {clk, hact, hact + hso, hact + hso + hsw, hact + hbl, vact, vact + vso, vact + vso + vsw, vact + vbl,
         (d[17] & 0x18) == 0x18 && (d[17] & 0x02), (d[17] & 0x18) == 0x18 && (d[17] & 0x04)};
    return true;
}

// Поширені режими VESA DMT / CEA (60 Гц) — для "стандартних" і "встановлених" записів EDID,
// де є лише розмір. Таймінги з таблиць VESA DMT 1.13 і CEA-861.
const Timing kDmt[] = {
    {25175, 640, 656, 752, 800, 480, 490, 492, 525, false, false},
    {40000, 800, 840, 968, 1056, 600, 601, 605, 628, true, true},
    {65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, false, false},
    {74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, true, true},
    {83500, 1280, 1352, 1480, 1680, 800, 803, 809, 831, false, true},
    {108000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, true, true},
    {85500, 1366, 1436, 1579, 1792, 768, 771, 774, 798, true, true},
    {106500, 1440, 1520, 1672, 1904, 900, 903, 909, 934, false, true},
    {108000, 1600, 1624, 1704, 1800, 900, 901, 904, 1000, true, true},
    {146250, 1680, 1784, 1960, 2240, 1050, 1053, 1059, 1089, false, true},
    {148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, true, true},
};

struct ExtMode { Timing t; bool preferred; };
constexpr int kMaxModes = 16;

// Усі режими з EDID, придатні для роз'єму: описи DTD (блок 0 і CEA), стандартні та встановлені.
int collect_modes(const uint8_t* e, const Port& port, ExtMode* out, char name[14]) {
    int n = 0;
    name[0] = 0;
    auto add = [&](const Timing& t, bool pref) {
        if (t.clock_khz > port.max_khz || t.hact > 2048 || t.vact > 1536) return;
        for (int i = 0; i < n; ++i) if (out[i].t.hact == t.hact && out[i].t.vact == t.vact) return;   // уже є
        if (n < kMaxModes) out[n++] = {t, pref};
    };
    for (int k = 0; k < 4; ++k) {
        const uint8_t* d = e + 54 + k * 18;
        if (d[0] == 0 && d[1] == 0) {
            if (d[3] == 0xFC) {                               // назва монітора
                int j = 0;
                for (; j < 13 && d[5 + j] != 0x0A; ++j) name[j] = char(d[5 + j] >= 32 && d[5 + j] < 127 ? d[5 + j] : ' ');
                name[j] = 0;
            }
            continue;
        }
        Timing t;
        if (parse_dtd(d, t)) add(t, k == 0);
    }
    const uint8_t* c = e + 128;                               // розширення CEA (телевізори)
    if (c[0] == 0x02 && c[2] >= 4 && c[2] < 128)
        for (int off = c[2]; off + 18 <= 127; off += 18) { Timing t; if (parse_dtd(c + off, t)) add(t, false); else break; }
    for (int k = 0; k < 8; ++k) {                             // стандартні: ширина і пропорція
        const uint8_t b0 = e[38 + k * 2], b1 = e[39 + k * 2];
        if (b0 == 1 && b1 == 1) continue;
        const int w = (b0 + 31) * 8, ar = b1 >> 6, hz = (b1 & 63) + 60;
        const int h = ar == 0 ? w * 10 / 16 : ar == 1 ? w * 3 / 4 : ar == 2 ? w * 4 / 5 : w * 9 / 16;
        if (hz != 60) continue;
        for (const Timing& t : kDmt) if (t.hact == w && t.vact == h) add(t, false);
    }
    if (e[35] & 0x20) add(kDmt[0], false);                    // встановлені: 640x480, 800x600, 1024x768
    if (e[35] & 0x01) add(kDmt[1], false);
    if (e[36] & 0x08) add(kDmt[2], false);
    return n;
}

// ---- PLL (формула й межі g4x для VGA/HDMI з intel_dpll.c) ----------------------------------
struct Pll { int n, m1, m2, p1, p2; int dot; };
bool find_pll(int target, Pll& best) {
    const int ref = 96000;
    const int p2 = target < 165000 ? 10 : 5;
    int err_best = (target >> 8) + (target >> 9);
    bool found = false;
    int max_n = 4;
    for (int n = 1; n <= max_n; ++n)
        for (int m1 = 23; m1 >= 16; --m1)
            for (int m2 = 11; m2 >= 5; --m2)
                for (int p1 = 8; p1 >= 1; --p1) {
                    if (m1 <= m2) continue;
                    const int m = 5 * (m1 + 2) + (m2 + 2), p = p1 * p2;
                    if (m < 104 || m > 138 || p < 5 || p > 80) continue;
                    const int vco = (ref * m + (n + 2) / 2) / (n + 2);
                    if (vco < 1750000 || vco > 3500000) continue;
                    const int dot = (vco + p / 2) / p;
                    if (dot < 22000 || dot > 400000) continue;
                    const int err = dot > target ? dot - target : target - dot;
                    if (err < err_best) { best = {n, m1, m2, p1, p2, dot}; err_best = err; max_n = n; found = true; }
                }
    return found;
}

// ---- Стан зовнішнього монітора ---------------------------------------------------------------
struct Ext {
    bool connected[3] = {false, false, false};
    uint8_t edid[3][256];
    ExtMode modes[3][kMaxModes];
    int nmodes[3] = {0, 0, 0};
    char names[3][14];
    int port = -1;                 // на якому роз'ємі зараз показуємо
    int want_w = 0, want_h = 0;    // режим, який вибрав користувач (0 — найкращий)
    int want_port = -1;            // роз'єм, який вибрав користувач (-1 — сам: HDMI, потім VGA)
    int how[3] = {0, 0, 0};        // як знайшли монітор: PortState
    volatile bool force_vga = false;   // користувач натиснув VGA, хоча монітор не озвався (до перезапуску)
} X;

// Монітор без EDID: поширені режими 60 Гц. 1024x768 — перший: його показує будь-який VGA-монітор (так само в Linux).
int standard_modes(const Port& port, ExtMode* out) {
    int n = 0;
    for (const Timing& t : kDmt) if (t.clock_khz <= port.max_khz && n < kMaxModes) out[n++] = {t, t.hact == 1024 && t.vact == 768};
    return n;
}

// Конвеєр для монітора міг увімкнути BIOS (кабель був під час старту): вимкнути все, що на ньому, інакше
// свій режим на нього не поставити. Конвеєр вбудованого екрана не чіпаємо ніколи.
void release_pipe_locked() {
    const int pipe = 1 - S.pipe, plane = 1 - S.plane;
    if (!(rd(gm45::PIPECONF(pipe)) & gm45::PIPE_ENABLE)) return;
    for (const Port& p : g_ports) {
        const uint32_t v = rd(p.reg);
        if ((v & (1u << 31)) && int((v >> 30) & 1) == pipe) wr(p.reg, v & ~(1u << 31));
    }
    wr(gm45::DSPCNTR(plane), rd(gm45::DSPCNTR(plane)) & ~gm45::PLANE_ENABLE);
    wr(gm45::DSPSURF(plane), 0);
    wr(gm45::PIPECONF(pipe), rd(gm45::PIPECONF(pipe)) & ~gm45::PIPE_ENABLE);
    wait_reg(gm45::PIPECONF(pipe), gm45::PIPE_STATE_ON, false, 100);
    wr(gm45::DPLL(pipe), rd(gm45::DPLL(pipe)) & ~(1u << 31));
}

void ext_off_locked() {
    if (!S.ext_on) return;
    const int pipe = 1 - S.pipe, plane = 1 - S.plane;
    const Port& p = g_ports[X.port >= 0 ? X.port : 0];
    wr(p.reg, rd(p.reg) & ~(p.hdmi ? SDVO_ENABLE : ADPA_DAC_ENABLE));
    wr(gm45::DSPCNTR(plane), rd(gm45::DSPCNTR(plane)) & ~gm45::PLANE_ENABLE);
    wr(gm45::DSPSURF(plane), 0);
    wr(gm45::PIPECONF(pipe), rd(gm45::PIPECONF(pipe)) & ~gm45::PIPE_ENABLE);
    wait_reg(gm45::PIPECONF(pipe), gm45::PIPE_STATE_ON, false, 100);
    wr(gm45::DPLL(pipe), rd(gm45::DPLL(pipe)) & ~(1u << 31));
    wr(DSPFW1, S.saved_fw1); wr(DSPFW3, S.saved_fw3); wr(FW_BLC_SELF, S.saved_self);
    S.ext_on = false;
}

// Увімкнути роз'єм на другому конвеєрі (послідовність як у i9xx_crtc_enable: таймінги, порт
// без увімкнення (HDMI), PLL, конвеєр, площина, увімкнення порту).
bool ext_on_locked(const Timing& t, const Port& port) {
    const int pipe = 1 - S.pipe, plane = 1 - S.plane;
    Pll pll;
    if (!find_pll(int(t.clock_khz), pll)) return false;
    // VGA міг світити BIOS — копією вбудованого екрана: від'єднати, поки налаштовуємо свій конвеєр.
    if (!port.hdmi) wr(ADPA, rd(ADPA) & ~ADPA_DAC_ENABLE);
    release_pipe_locked();
    if (rd(gm45::PIPECONF(pipe)) & gm45::PIPE_ENABLE) return false;
    const uint64_t pitch = (uint64_t(t.hact) * 4 + 63) & ~63ull;
    const uint64_t bytes = pitch * uint64_t(t.vact);
    if (bytes > S.ext_bytes) {                                // кадр для монітора (один раз, із запасом)
        const uint32_t off = alloc_vram(bytes, 256 * 1024);
        if (off == 0xFFFFFFFFu) return false;
        S.ext_surf = off; S.ext_bytes = uint32_t(bytes);
    }
    S.ext_px = aperture(S.ext_surf);
    S.ext_pitch = pitch;
    S.ext_w = t.hact; S.ext_h = t.vact;
    S.ext_hz = int((uint64_t(t.clock_khz) * 1000 + uint64_t(t.htotal) * t.vtotal / 2) / (uint64_t(t.htotal) * t.vtotal));
    S.ext_ox = (int64_t(t.hact) - int64_t(S.w)) / 2;
    S.ext_oy = (int64_t(t.vact) - int64_t(S.h)) / 2;
    if (S.blt) blt_fill_rect(S.ext_surf, pitch, 0, 0, t.hact, t.vact, 0);
    else for (uint64_t i = 0; i < bytes / 4; ++i) S.ext_px[i] = 0;

    // Водяні знаки: два конвеєри — без самооновлення пам'яті (CxSR) і HPLL-SR, як радить i915.
    S.saved_fw1 = rd(DSPFW1); S.saved_fw3 = rd(DSPFW3); S.saved_self = rd(FW_BLC_SELF);
    wr(FW_BLC_SELF, S.saved_self & ~FW_BLC_SELF_EN);
    wr(DSPFW3, S.saved_fw3 & ~DSPFW_HPLL_SR_EN);
    {
        uint64_t wm = (uint64_t(t.clock_khz) * 4 * 50 + 9999) / 10000;   // метод 1: 5 мкс затримки
        wm = (wm + 63) / 64 + 2;
        if (wm > 127) wm = 127;
        const uint32_t shift = plane ? 8 : 0;                 // DSPFW_PLANEB / PLANEA
        wr(DSPFW1, (rd(DSPFW1) & ~(0x7Fu << shift)) | (uint32_t(wm) << shift));
    }
    wr(gm45::HTOTAL(pipe), uint32_t(t.htotal - 1) << 16 | uint32_t(t.hact - 1));
    wr(HBLANK(pipe), uint32_t(t.htotal - 1) << 16 | uint32_t(t.hact - 1));
    wr(HSYNC(pipe), uint32_t(t.hsync_end - 1) << 16 | uint32_t(t.hsync_start - 1));
    wr(gm45::VTOTAL(pipe), uint32_t(t.vtotal - 1) << 16 | uint32_t(t.vact - 1));
    wr(VBLANK(pipe), uint32_t(t.vtotal - 1) << 16 | uint32_t(t.vact - 1));
    wr(VSYNC(pipe), uint32_t(t.vsync_end - 1) << 16 | uint32_t(t.vsync_start - 1));
    wr(gm45::PIPESRC(pipe), uint32_t(t.hact - 1) << 16 | uint32_t(t.vact - 1));
    wr(BCLRPAT(pipe), 0);
    // HDMI: порт налаштовується ще до PLL (intel_hdmi_prepare), вмикається в кінці.
    // Режим DVI (без звуку й інфокадрів) — телевізори й монітори його розуміють.
    if (port.hdmi) {
        uint32_t v = SDVO_ENCODING_HDMI | uint32_t(pipe) << 30;
        if (t.hpos) v |= SDVO_HSYNC_HIGH;
        if (t.vpos) v |= SDVO_VSYNC_HIGH;
        wr(port.reg, v);
        (void)rd(port.reg);
    }
    const uint32_t fp = uint32_t(pll.n) << 16 | uint32_t(pll.m1) << 8 | uint32_t(pll.m2);
    uint32_t dpll = (1u << 31) | (1u << 28) | (1u << 26);     // VCO, VGA mode off, DAC/serial
    dpll |= (1u << (pll.p1 - 1)) << 16;                       // P1 (бітова маска) для FPA0
    dpll |= (1u << (pll.p1 - 1));                             // і для FPA1
    if (pll.p2 == 5) dpll |= 1u << 24;
    if (port.hdmi) dpll |= DPLL_SDVO_HIGH_SPEED;
    dpll |= 6u << 9;                                          // фаза імпульсу завантаження (gen4)
    wr(gm45::FP0(pipe), fp);
    wr(gm45::FP1(pipe), fp);
    wr(gm45::DPLL(pipe), dpll & ~(1u << 28));
    wr(gm45::DPLL(pipe), dpll);
    (void)rd(gm45::DPLL(pipe)); tiny_us(150);
    wr(gm45::DPLL_MD(pipe), 0);
    for (int i = 0; i < 3; ++i) { wr(gm45::DPLL(pipe), dpll); (void)rd(gm45::DPLL(pipe)); tiny_us(150); }
    wr(gm45::PIPECONF(pipe), gm45::PIPE_ENABLE);
    if (!wait_reg(gm45::PIPECONF(pipe), gm45::PIPE_STATE_ON, true, 100)) {
        wr(gm45::PIPECONF(pipe), 0);
        wr(gm45::DPLL(pipe), dpll & ~(1u << 31));
        if (port.hdmi) wr(port.reg, 0);
        wr(DSPFW1, S.saved_fw1); wr(DSPFW3, S.saved_fw3); wr(FW_BLC_SELF, S.saved_self);
        return false;
    }
    const uint32_t fmt = rd(gm45::DSPCNTR(S.plane)) & (0xFu << 26);
    wr(gm45::DSPSTRIDE(plane), uint32_t(pitch));
    wr(gm45::DSPLINOFF(plane), 0);
    wr(gm45::DSPTILEOFF(plane), 0);
    wr(gm45::DSPCNTR(plane), gm45::PLANE_ENABLE | fmt | uint32_t(pipe) << gm45::PLANE_PIPE_SHIFT);
    wr(gm45::DSPSURF(plane), S.ext_surf);
    if (port.hdmi) { wr(port.reg, rd(port.reg) | SDVO_ENABLE); (void)rd(port.reg); }
    else {
        uint32_t adpa = ADPA_DAC_ENABLE | (pipe ? ADPA_PIPE_B : 0);
        if (t.hpos) adpa |= ADPA_HSYNC_HIGH;
        if (t.vpos) adpa |= ADPA_VSYNC_HIGH;
        wr(ADPA, adpa);
    }
    S.ext_on = true;
    return true;
}

void mirror_full() {   // увесь поточний кадр — на монітор
    if (!S.ext_on) return;
    if (S.opt.extend) { gui::desktop.redraw_all(); return; }  // розширений стіл: монітор малює сам робочий стіл
    if (S.r3d && S.opt.blitter && gpu3d_scale_to_ext()) return;   // 3D-рушій: розтягнути на весь монітор
    if (S.ext_w != int(S.w) || S.ext_h != int(S.h)) { gui::desktop.redraw_all(); return; }   // процесор розтягне при малюванні
    const int64_t sx = S.ext_ox < 0 ? -S.ext_ox : 0, sy = S.ext_oy < 0 ? -S.ext_oy : 0;
    const int64_t dx = S.ext_ox > 0 ? S.ext_ox : 0, dy = S.ext_oy > 0 ? S.ext_oy : 0;
    int64_t w = int64_t(S.w) - sx, h = int64_t(S.h) - sy;
    if (w > S.ext_w) w = S.ext_w;
    if (h > S.ext_h) h = S.ext_h;
    if (S.blt) { blt_copy(S.surf[S.front], S.pitch, sx, sy, S.ext_surf, S.ext_pitch, dx, dy, w, h); return; }
    gui::desktop.redraw_all();                                // без блітера — перемалювати (піде й на монітор)
}

// Вибрати режим: те, що вибрав користувач; інакше рідний монітора, якщо вміщує робочий стіл;
// інакше найменший, що вміщує; інакше рідний.
int choose_mode(int port) {
    const int n = X.nmodes[port];
    if (!n) return -1;
    for (int i = 0; i < n; ++i) if (X.modes[port][i].t.hact == X.want_w && X.modes[port][i].t.vact == X.want_h) return i;
    int pref = 0;
    for (int i = 0; i < n; ++i) if (X.modes[port][i].preferred) { pref = i; break; }
    return pref;
}

void notify_mode(const char* title) {
    static char msg[64];
    int k = 0;
    auto put = [&](const char* s) { while (*s && k < 62) msg[k++] = *s++; };
    auto num = [&](int v) { char d[8]; int j = 0; do { d[j++] = char('0' + v % 10); v /= 10; } while (v && j < 8); while (j) msg[k++] = d[--j]; };
    put(S.ext_name[0] ? S.ext_name : "Monitor"); put(" ("); put(g_ports[X.port].name); put(") ");
    num(S.ext_w); put("x"); num(S.ext_h); put(" "); num(S.ext_hz); put(" Hz");
    msg[k] = 0;
    gui::desktop.notify(title, msg);
}

// Розкласти робочий стіл: лише екран, дзеркало (теж лише екран) або екран + монітор праворуч.
void apply_layout() {
    const bool ext = S.opt.extend && S.ext_on;
    gui::desktop.set_layout(int64_t(S.w), int64_t(S.h), ext ? S.ext_w : 0, ext ? S.ext_h : 0);
}

// Привести зовнішній вихід у відповідність: який роз'єм, який режим, чи ввімкнено.
void apply_external() {
    int port = -1;
    // Конвеєрів два: один — вбудований екран, другий — на один зовнішній роз'єм. Підключено обидва — той, що вибрали.
    if (X.want_port >= 0 && X.connected[X.want_port] && X.nmodes[X.want_port]) port = X.want_port;
    else if (X.port >= 0 && X.connected[X.port]) port = X.port;    // поточний лишається, поки підключений
    else { static const int order[3] = {1, 2, 0}; for (int p : order) if (X.connected[p] && X.nmodes[p]) { port = p; break; } }   // HDMI першим
    const int mi = port >= 0 ? choose_mode(port) : -1;
    const bool want = port >= 0 && mi >= 0 && S.opt.mirror;
    const Timing t = mi >= 0 ? X.modes[port][mi].t : Timing{};
    bool on = false, off = false, failed = false;
    {
        IrqGuard guard;
        const bool same = S.ext_on && port == X.port && t.hact == S.ext_w && t.vact == S.ext_h;
        if (S.ext_on && (!want || !same)) { ext_off_locked(); off = true; }
        if (want && !S.ext_on) {
            X.port = port;
            for (int i = 0; i < 14; ++i) S.ext_name[i] = X.names[port][i];
            on = ext_on_locked(t, g_ports[port]);
            failed = !on;
            if (on) mirror_full();
        }
        if (!want && !S.ext_on) X.port = port;
        S.ext_connected = port >= 0;
    }
    if (on || off || gui::desktop.extended() != (S.opt.extend && S.ext_on)) apply_layout();
    if (on) notify_mode(S.opt.extend ? "Monitor: extended desktop" : "Monitor: mirror");
    else if (off && port < 0) gui::desktop.notify("External monitor", "Disconnected.");
    else if (failed) gui::desktop.notify("External monitor", "Found, but this mode could not be set.");
}

volatile bool g_detect_request = false;

void hotplug_thread(void*) {
    uint8_t e[256];
    uint64_t next = 0, load_next = 0;
    bool vga_load = false;
    for (;;) {
        if (g_detect_request || now_ms() >= next) {
            const bool force = g_detect_request;
            g_detect_request = false;
            next = now_ms() + 3000;
            bool changed = force;
            for (int p = 0; p < 3; ++p) {
                if (!g_ports[p].present) continue;
                bool ok = read_edid(g_ports[p].pin, e);
                if (!ok && X.connected[p]) { timer::sleep_ms(20); ok = read_edid(g_ports[p].pin, e); }   // друга спроба
                int how = ok ? PortEdid : PortNone;
                if (p == 0 && !ok) {                          // VGA: EDID по бітах, потім — чи є навантаження на лініях
                    if (read_edid(0, e, true)) { ok = true; how = PortEdidGpio; }
                    else {
                        // Перевірка навантаження довша — рідше (або коли натиснули Detect).
                        if (force || X.connected[0] || now_ms() >= load_next) { load_next = now_ms() + 9000; vga_load = vga_load_detect(); }
                        how = vga_load ? PortSensed : X.force_vga ? PortForced : PortNone;
                    }
                    if (how >= PortSensed && X.how[0] && X.how[0] < PortSensed && vga_load) continue;   // EDID знаємо з минулого разу
                    if (how >= PortSensed) {
                        const bool same = X.connected[0] && X.how[0] >= PortSensed;
                        X.how[0] = how;
                        if (same) continue;
                        changed = true;
                        for (int i = 0; i < 256; ++i) X.edid[0][i] = 0;
                        X.nmodes[0] = standard_modes(g_ports[0], X.modes[0]);
                        const char* nm = "VGA monitor";
                        int k = 0;
                        for (; nm[k]; ++k) X.names[0][k] = nm[k];
                        X.names[0][k] = 0;
                        X.connected[0] = true;
                        continue;
                    }
                }
                X.how[p] = how;
                bool same = ok == X.connected[p];
                if (same && ok) for (int i = 0; i < 256; ++i) if (e[i] != X.edid[p][i]) { same = false; break; }
                if (same) continue;
                changed = true;
                X.connected[p] = ok;
                if (ok) {
                    for (int i = 0; i < 256; ++i) X.edid[p][i] = e[i];
                    X.nmodes[p] = collect_modes(e, g_ports[p], X.modes[p], X.names[p]);
                } else X.nmodes[p] = 0;
            }
            if (changed || S.opt.mirror != S.ext_on) apply_external();
        }
        sched::sleep_ms(100);
    }
}

// ---- Роздільність вбудованого екрана (через масштабувальник панелі, PFIT) ---------------------
struct PanelMode { int w, h; };
const PanelMode kPanelModes[] = {{0, 0}, {1152, 720}, {1024, 640}, {1024, 768}, {960, 600}, {800, 600}, {800, 500}};
volatile int g_panel_req_w = 0, g_panel_req_h = 0;
volatile bool g_panel_busy = false;
int g_panel_w = 0, g_panel_h = 0;            // поточний розмір кадру на панелі

// Змінити розмір кадру на вбудованому екрані: конвеєр треба зупинити (PRM), потім
// PFIT_CONTROL (965+: PFIT_PIPE, AUTO — та сама пропорція, PILLAR — 4:3 з полями) і PIPESRC.
bool panel_switch(int w, int h) {
    const gm45::State st = gm45::read_state();
    if (st.plane < 0 || st.pipe < 0) return false;
    const int pipe = st.pipe, plane = st.plane;
    const int nw = int(st.native_w), nh = int(st.native_h);
    if (w <= 0 || h <= 0) { w = nw; h = nh; }
    if (w > nw || h > nh) return false;
    uint32_t pfit = 0;
    if (w != nw || h != nh) {
        pfit = (1u << 31) | uint32_t(pipe) << 29;              // PFIT_ENABLE | PFIT_PIPE
        if (uint64_t(w) * nh < uint64_t(h) * nw) pfit |= 2u << 26;   // вужчий за панель — поля по боках (PILLAR)
        else if (uint64_t(w) * nh > uint64_t(h) * nw) pfit |= 3u << 26;   // ширший — поля згори й знизу
    }
    wait_flip(false);
    const uint32_t surf = rd(gm45::DSPSURF(plane));
    wr(gm45::DSPCNTR(plane), st.dspcntr & ~gm45::PLANE_ENABLE);
    wr(gm45::DSPSURF(plane), surf);
    timer::sleep_ms(40);
    wr(gm45::PIPECONF(pipe), st.pipeconf & ~gm45::PIPE_ENABLE);
    if (!gm45::wait_bits(gm45::PIPECONF(pipe), gm45::PIPE_STATE_ON, false, 200)) {
        wr(gm45::PIPECONF(pipe), st.pipeconf);
        wr(gm45::DSPCNTR(plane), st.dspcntr);
        wr(gm45::DSPSURF(plane), surf);
        return false;
    }
    wr(gm45::PFIT_PGM_RATIOS, 0);
    wr(gm45::PFIT_CONTROL, pfit);
    wr(gm45::PIPESRC(pipe), uint32_t(w - 1) << 16 | uint32_t(h - 1));
    wr(BCLRPAT(pipe), 0);
    wr(gm45::PIPECONF(pipe), st.pipeconf | gm45::PIPE_ENABLE);
    gm45::wait_bits(gm45::PIPECONF(pipe), gm45::PIPE_STATE_ON, true, 200);
    wr(gm45::DSPCNTR(plane), st.dspcntr | gm45::PLANE_ENABLE);
    wr(gm45::DSPSURF(plane), surf);
    timer::sleep_ms(40);
    g_panel_w = w; g_panel_h = h;
    return true;
}

void panel_thread(void*) {
    const int w = g_panel_req_w, h = g_panel_req_h;
    bool ok;
    {
        // Поки перемикаємо, робочий стіл малює лише в тіньовий кадр (gpu::busy()).
        ok = panel_switch(w, h);
    }
    if (ok) {
        S.w = uint64_t(g_panel_w); S.h = uint64_t(g_panel_h);
        apply_layout();
        if (S.ext_on && !S.opt.extend) {                                       // дзеркало — перецентрувати
            IrqGuard guard;
            S.ext_ox = (int64_t(S.ext_w) - int64_t(S.w)) / 2;
            S.ext_oy = (int64_t(S.ext_h) - int64_t(S.h)) / 2;
            if (S.blt) blt_fill_rect(S.ext_surf, S.ext_pitch, 0, 0, S.ext_w, S.ext_h, 0);
            mirror_full();                                    // пакети 3D — під новий розмір
        }
    }
    g_panel_busy = false;
    if (!ok) gui::desktop.notify("Screen", "Could not change the resolution.");
}

// =========================================================================================
// 3D-рушій GM45 (gen4: фіксований конвеєр VF -> VS -> SF -> WM + виконавчі ядра EU).
// Перший крок — як "rendercopy" з IGT GPU Tools (lib/rendercopy_gen4.c, MIT, vendor/igt):
// прямокутник із текстурою, з масштабуванням і білінійною фільтрацією на GPU.
// Програми для ядер EU (SF — підготовка площин, PS — вибірка текстури) — готові двійкові з IGT.
// Команди йдуть у пакет (batch) у відеопам'яті, його запускає MI_BATCH_BUFFER_START з кільця.
// =========================================================================================
} // namespace
} // namespace gpu
#include "igt/gen4_render.h"
#include "igt/surfaceformat.h"
namespace gpu {
namespace {

const uint32_t kSfKernel[][4] = {            // IGT gen4_sf_kernel_nomask
    { 0x00400031, 0x20c01fbd, 0x0069002c, 0x01110001 },
    { 0x00600001, 0x206003be, 0x00690060, 0x00000000 },
    { 0x00600040, 0x20e077bd, 0x00690080, 0x006940a0 },
    { 0x00600041, 0x202077be, 0x008d00e0, 0x000000c0 },
    { 0x00600040, 0x20e077bd, 0x006900a0, 0x00694060 },
    { 0x00600041, 0x204077be, 0x008d00e0, 0x000000c8 },
    { 0x00600031, 0x20001fbc, 0x008d0000, 0x8640c800 },
};
const uint32_t kPsKernel[][4] = {            // IGT gen4_ps_kernel_nomask_affine
    { 0x00800040, 0x23c06d29, 0x00480028, 0x10101010 },
    { 0x00800040, 0x23806d29, 0x0048002a, 0x11001100 },
    { 0x00802040, 0x2100753d, 0x008d03c0, 0x00004020 },
    { 0x00802040, 0x2140753d, 0x008d0380, 0x00004024 },
    { 0x00802059, 0x200077bc, 0x00000060, 0x008d0100 },
    { 0x00802048, 0x204077be, 0x00000064, 0x008d0140 },
    { 0x00802059, 0x200077bc, 0x00000070, 0x008d0100 },
    { 0x00802048, 0x208077be, 0x00000074, 0x008d0140 },
    { 0x00600201, 0x20200022, 0x008d0000, 0x00000000 },
    { 0x00000201, 0x20280062, 0x00000000, 0x00000000 },
    { 0x01800031, 0x21801d09, 0x008d0000, 0x02580001 },
    { 0x00600001, 0x204003be, 0x008d0180, 0x00000000 },
    { 0x00601001, 0x20c003be, 0x008d01a0, 0x00000000 },
    { 0x00600001, 0x206003be, 0x008d01c0, 0x00000000 },
    { 0x00601001, 0x20e003be, 0x008d01e0, 0x00000000 },
    { 0x00600001, 0x208003be, 0x008d0200, 0x00000000 },
    { 0x00601001, 0x210003be, 0x008d0220, 0x00000000 },
    { 0x00600001, 0x20a003be, 0x008d0240, 0x00000000 },
    { 0x00601001, 0x212003be, 0x008d0260, 0x00000000 },
    { 0x00600201, 0x202003be, 0x008d0020, 0x00000000 },
    { 0x00800031, 0x20001d28, 0x008d0000, 0x85a04800 },
};

// Розкладка ділянки 3D (64 КБ; зсуви від її початку = "базова адреса стану"):
constexpr uint32_t R_BATCH = 0x0000;          // пакети команд: 4 по 1 КБ (джерело: кадр 0, кадр 1, тест)
constexpr uint32_t R_VS = 0x1000, R_SF = 0x1040, R_WM = 0x1080, R_CC = 0x10C0, R_CCVP = 0x1100, R_SAMPLER = 0x1140;
constexpr uint32_t R_SURF = 0x1200;           // стани поверхонь: по 32 байти
constexpr uint32_t R_BIND = 0x1400;           // таблиці прив'язок: по 32 байти
constexpr uint32_t R_SFK = 0x2000, R_PSK = 0x2400;   // програми ядер (вирівнювання 64)
constexpr uint32_t R_VB = 0x3000;             // вершини
constexpr uint32_t R_TEST = 0x4000;           // тестові поверхні: 8x8 (тут) і 16x16 (+0x1000), кожна з межі 4 КБ
constexpr uint32_t kVertexSize = 12;          // x, y: R16G16_SSCALED; u, v: R32G32_FLOAT (як в IGT)

struct R3 {
    uint32_t off = 0;                          // у апертурі
    volatile uint32_t* p = nullptr;
    int nsurf = 0;
} R;

void r3_put(uint32_t at, const void* src, uint32_t bytes) {
    const uint32_t* w = static_cast<const uint32_t*>(src);
    for (uint32_t i = 0; i < bytes / 4; ++i) R.p[at / 4 + i] = w[i];
}
template <typename T> void r3_clear_put(uint32_t at, const T& v) { r3_put(at, &v, sizeof(T)); }

// Поверхня 32 біт/піксель (B8G8R8A8), лінійна; повертає зсув її стану.
uint32_t r3_surface(int slot, uint32_t gtt, uint32_t w, uint32_t h, uint32_t pitch_bytes) {
    gen4_surface_state ss;
    __builtin_memset(&ss, 0, sizeof ss);
    ss.ss0.surface_type = SURFACE_2D;
    ss.ss0.surface_format = SURFACEFORMAT_B8G8R8A8_UNORM;
    ss.ss0.data_return_format = SURFACERETURNFORMAT_FLOAT32;
    ss.ss0.color_blend = 1;
    ss.ss1.base_addr = gtt;
    ss.ss2.height = h - 1;
    ss.ss2.width = w - 1;
    ss.ss3.pitch = pitch_bytes - 1;
    const uint32_t at = R_SURF + uint32_t(slot) * 32;
    r3_clear_put(at, ss);
    return at;
}

// Пакет для копії src -> dst (таблиця прив'язок: [0] — ціль, [1] — текстура).
constexpr uint32_t R_WM_NOPS = 0x11C0;        // той самий WM, але без піксельних потоків (для покрокової перевірки)
uint32_t g_r3_wm = R_WM;                       // який стан WM ставити в пакет
bool g_r3_prim = true;                         // чи малювати (false — лише стан)
char g_r3_test[80];                            // покрокова перевірка 3D для команди gpu
void r3_build_batch(int which, uint32_t surf_dst, uint32_t surf_src, uint32_t dst_w, uint32_t dst_h) {
    const uint32_t bind = R_BIND + uint32_t(which) * 32;
    R.p[bind / 4] = surf_dst;
    R.p[bind / 4 + 1] = surf_src;
    uint32_t b[96];
    int n = 0;
    auto out = [&](uint32_t v) { b[n++] = v; };
    const uint32_t base = R.off;                             // загальна база й база поверхонь = ділянка 3D
    constexpr uint32_t MI_INHIBIT_RENDER_CACHE_FLUSH = 1u << 2, BASE_ADDRESS_MODIFY = 1;
    out(MI_FLUSH | MI_INHIBIT_RENDER_CACHE_FLUSH);
    out(G4X_PIPELINE_SELECT | PIPELINE_SELECT_3D);
    out(GEN4_STATE_BASE_ADDRESS | (6 - 2));
    out(base | BASE_ADDRESS_MODIFY);                          // general
    out(base | BASE_ADDRESS_MODIFY);                          // surface
    out(0);                                                   // media
    out(BASE_ADDRESS_MODIFY);                                 // межа general: вимкнена
    out(0);
    out(GEN4_STATE_SIP | (2 - 2)); out(0);
    out(GEN4_3DSTATE_DEPTH_BUFFER | (6 - 2));                 // без буфера глибини (g4x: 6 dword)
    out(SURFACE_NULL << GEN4_3DSTATE_DEPTH_BUFFER_TYPE_SHIFT | GEN4_DEPTHFORMAT_D32_FLOAT << GEN4_3DSTATE_DEPTH_BUFFER_FORMAT_SHIFT);
    out(0); out(0); out(0); out(0);
    out(GEN4_3DSTATE_DRAWING_RECTANGLE | (4 - 2)); out(0); out((dst_h - 1) << 16 | (dst_w - 1)); out(0);
    out(GEN4_3DSTATE_BINDING_TABLE_POINTERS | (6 - 2)); out(0); out(0); out(0); out(0); out(bind);
    out(GEN4_3DSTATE_VERTEX_ELEMENTS | (2 * 2 + 1 - 2));
    out(0u << GEN4_VE0_VERTEX_BUFFER_INDEX_SHIFT | GEN4_VE0_VALID | SURFACEFORMAT_R16G16_SSCALED << VE0_FORMAT_SHIFT | 0 << VE0_OFFSET_SHIFT);
    out(uint32_t(GEN4_VFCOMPONENT_STORE_SRC) << VE1_VFCOMPONENT_0_SHIFT | uint32_t(GEN4_VFCOMPONENT_STORE_SRC) << VE1_VFCOMPONENT_1_SHIFT |
        uint32_t(GEN4_VFCOMPONENT_STORE_1_FLT) << VE1_VFCOMPONENT_2_SHIFT | uint32_t(GEN4_VFCOMPONENT_STORE_1_FLT) << VE1_VFCOMPONENT_3_SHIFT |
        4u << VE1_DESTINATION_ELEMENT_OFFSET_SHIFT);
    out(0u << GEN4_VE0_VERTEX_BUFFER_INDEX_SHIFT | GEN4_VE0_VALID | SURFACEFORMAT_R32G32_FLOAT << VE0_FORMAT_SHIFT | 4 << VE0_OFFSET_SHIFT);
    out(uint32_t(GEN4_VFCOMPONENT_STORE_SRC) << VE1_VFCOMPONENT_0_SHIFT | uint32_t(GEN4_VFCOMPONENT_STORE_SRC) << VE1_VFCOMPONENT_1_SHIFT |
        uint32_t(GEN4_VFCOMPONENT_STORE_0) << VE1_VFCOMPONENT_2_SHIFT | uint32_t(GEN4_VFCOMPONENT_STORE_0) << VE1_VFCOMPONENT_3_SHIFT |
        8u << VE1_DESTINATION_ELEMENT_OFFSET_SHIFT);
    out(GEN4_3DSTATE_PIPELINED_POINTERS | (7 - 2));
    out(R_VS); out(GEN4_GS_DISABLE); out(GEN4_CLIP_DISABLE); out(R_SF); out(g_r3_wm); out(R_CC);
    while (n & 3) out(MI_NOOP);                               // URB_FENCE не може перетинати межу 64 байтів (IGT вирівнює на 16)
    {   // URB: 32 записи VS по 1, 64 записи SF по 2 (g4x: усього 384)
        const uint32_t vs_end = 32 * 1, gs_end = vs_end, cl_end = gs_end, sf_end = cl_end + 64 * 2, cs_end = sf_end;
        out(GEN4_URB_FENCE | UF0_CS_REALLOC | UF0_SF_REALLOC | UF0_CLIP_REALLOC | UF0_GS_REALLOC | UF0_VS_REALLOC | (3 - 2));
        out(cl_end << UF1_CLIP_FENCE_SHIFT | gs_end << UF1_GS_FENCE_SHIFT | vs_end << UF1_VS_FENCE_SHIFT);
        out(cs_end << UF2_CS_FENCE_SHIFT | sf_end << UF2_SF_FENCE_SHIFT);
        out(GEN4_CS_URB_STATE | (2 - 2)); out(0);
    }
    out(GEN4_3DSTATE_VERTEX_BUFFERS | (5 - 2));
    out(GEN4_VB0_VERTEXDATA | 0u << GEN4_VB0_BUFFER_INDEX_SHIFT | kVertexSize << VB0_BUFFER_PITCH_SHIFT);
    out(base + R_VB);
    out(2);                                                   // остання вершина (макс. індекс)
    out(0);
    if (g_r3_prim) {
        out(GEN4_3DPRIMITIVE | GEN4_3DPRIMITIVE_VERTEX_SEQUENTIAL | _3DPRIM_RECTLIST << GEN4_3DPRIMITIVE_TOPOLOGY_SHIFT | (6 - 2));
        out(3); out(0); out(1); out(0); out(0);
    }
    out(MI_FLUSH);
    out(0x0Au << 23);                                         // MI_BATCH_BUFFER_END
    if (n & 1) out(MI_NOOP);
    r3_put(R_BATCH + uint32_t(which) * 1024, b, uint32_t(n) * 4);
}

void r3_states() {
    gen4_vs_state vs; __builtin_memset(&vs, 0, sizeof vs);
    vs.vs4.nr_urb_entries = 32;                               // VS вимкнено: вершини йдуть як є
    vs.vs4.urb_entry_allocation_size = 0;
    vs.vs6.vs_enable = 0;
    vs.vs6.vert_cache_disable = 1;
    r3_clear_put(R_VS, vs);

    gen4_sf_state sf; __builtin_memset(&sf, 0, sizeof sf);
    sf.sf0.grf_reg_count = (16 + 15) / 16 - 1;
    sf.sf0.kernel_start_pointer = R_SFK >> 6;
    sf.sf3.urb_entry_read_length = 1;
    sf.sf3.urb_entry_read_offset = 1;
    sf.sf3.dispatch_grf_start_reg = 3;
    sf.sf4.max_threads = 24 - 1;
    sf.sf4.urb_entry_allocation_size = 2 - 1;
    sf.sf4.nr_urb_entries = 64;
    sf.sf6.cull_mode = GEN4_CULLMODE_NONE;
    sf.sf6.dest_org_vbias = 0x8;
    sf.sf6.dest_org_hbias = 0x8;
    r3_clear_put(R_SF, sf);

    gen4_wm_state wm; __builtin_memset(&wm, 0, sizeof wm);
    wm.wm0.kernel_start_pointer = R_PSK >> 6;
    wm.wm0.grf_reg_count = (32 + 15) / 16 - 1;
    wm.wm1.binding_table_entry_count = 2;
    wm.wm3.urb_entry_read_offset = 0;
    wm.wm3.urb_entry_read_length = 2;
    wm.wm3.dispatch_grf_start_reg = 3;
    wm.wm4.sampler_state_pointer = R_SAMPLER >> 5;
    wm.wm4.sampler_count = 1;
    wm.wm5.max_threads = 50 - 1;                              // g4x: 50 потоків (поле — кількість мінус один, як у SNA)
    wm.wm5.thread_dispatch_enable = 1;
    wm.wm5.enable_16_pix = 1;
    wm.wm5.early_depth_test = 1;
    r3_put(R_WM, &wm, 32);                                    // gen4: перші 8 dword (ilk-поля не потрібні)
    wm.wm5.thread_dispatch_enable = 0;
    r3_put(R_WM_NOPS, &wm, 32);

    const uint32_t vp[2] = {__builtin_bit_cast(uint32_t, -1.e35f), __builtin_bit_cast(uint32_t, 1.e35f)};
    r3_put(R_CCVP, vp, 8);
    gen4_color_calc_state cc; __builtin_memset(&cc, 0, sizeof cc);
    cc.cc4.cc_viewport_state_offset = R_CCVP >> 5;
    r3_clear_put(R_CC, cc);

    gen4_sampler_state sm; __builtin_memset(&sm, 0, sizeof sm);
    sm.ss0.lod_preclamp = GEN4_LOD_PRECLAMP_OGL;
    sm.ss0.border_color_mode = GEN4_BORDER_COLOR_MODE_LEGACY;
    sm.ss0.min_filter = GEN4_MAPFILTER_LINEAR;               // білінійна фільтрація — плавне масштабування
    sm.ss0.mag_filter = GEN4_MAPFILTER_LINEAR;
    sm.ss1.r_wrap_mode = GEN4_TEXCOORDMODE_CLAMP;
    sm.ss1.s_wrap_mode = GEN4_TEXCOORDMODE_CLAMP;
    sm.ss1.t_wrap_mode = GEN4_TEXCOORDMODE_CLAMP;
    r3_clear_put(R_SAMPLER, sm);

    r3_put(R_SFK, kSfKernel, sizeof kSfKernel);
    r3_put(R_PSK, kPsKernel, sizeof kPsKernel);
}

// Прямокутник (dx, dy, dw x dh) у цілі, текстура — частина джерела [u0..u1] x [v0..v1] у 1/65535.
// Дріб num/den (0..1) у біти float — без FPU в ядрі.
uint32_t fbits(uint64_t num, uint64_t den) {
    if (num == 0 || den == 0) return 0;
    if (num >= den) return 0x3F800000u;                       // 1.0
    const uint64_t q = (num << 40) / den;                     // 40 дробових бітів
    if (q == 0) return 0;
    int m = 63 - __builtin_clzll(q);                          // старший біт
    const uint32_t exp = uint32_t(m - 40 + 127);
    const uint64_t mant = m >= 23 ? (q >> (m - 23)) : (q << (23 - m));
    return exp << 23 | uint32_t(mant & 0x7FFFFF);
}

bool r3_draw(int which, int64_t dx, int64_t dy, int64_t dw, int64_t dh, uint32_t u0, uint32_t v0, uint32_t u1, uint32_t v1) {
    if (dw <= 0 || dh <= 0) return true;
    auto vtx = [&](int i, int64_t x, int64_t y, uint32_t u, uint32_t v) {
        R.p[(R_VB + uint32_t(i) * kVertexSize) / 4] = uint32_t(uint16_t(int16_t(x))) | uint32_t(uint16_t(int16_t(y))) << 16;
        R.p[(R_VB + uint32_t(i) * kVertexSize) / 4 + 1] = fbits(u, 65535);
        R.p[(R_VB + uint32_t(i) * kVertexSize) / 4 + 2] = fbits(v, 65535);
    };
    vtx(0, dx + dw, dy + dh, u1, v1);                         // RECTLIST: правий нижній, лівий нижній, лівий верхній
    vtx(1, dx, dy + dh, u0, v1);
    vtx(2, dx, dy, u0, v0);
    constexpr uint32_t MI_EXE_FLUSH = 1u << 1, MI_INVALIDATE_ISP = 1u << 5;
    const uint32_t c[6] = {MI_FLUSH | MI_EXE_FLUSH | MI_INVALIDATE_ISP, MI_FLUSH,
                           (0x31u << 23) | (2u << 6), R.off + R_BATCH + uint32_t(which) * 1024,   // MI_BATCH_BUFFER_START | GTT
                           MI_FLUSH, MI_NOOP};
    S.r3d_busy = true;
    const bool ok = ring_submit(c, 6);
    S.r3d_busy = false;
    if (!ok) recover_2d();
    return ok;
}

// Самоперевірка: 8x8 (ліва половина червона, права синя) -> 16x16; далекі від межі пікселі мають бути точні.
bool r3_selftest() {
    volatile uint32_t* t = R.p + R_TEST / 4;
    for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) t[y * 8 + x] = x < 4 ? 0xFFFF0000u : 0xFF0000FFu;
    volatile uint32_t* d = R.p + (R_TEST + 0x1000) / 4;
    for (int i = 0; i < 256; ++i) d[i] = 0x12345678u;
    asm volatile("sfence" : : : "memory");
    const uint32_t s_src = r3_surface(8, R.off + R_TEST, 8, 8, 32);
    const uint32_t s_dst = r3_surface(9, R.off + R_TEST + 0x1000, 16, 16, 64);
    // Покроково, щоб знати, яка частина конвеєра зависає: 1) лише стан, 2) малювання без піксельних програм, 3) повністю.
    int k = 0;
    auto note = [&](const char* t) { while (*t && k < 78) g_r3_test[k++] = *t++; g_r3_test[k] = 0; };
    static const char* const names[3] = {"state", "no-PS draw", "full draw"};
    for (int stage = 0; stage < 3; ++stage) {
        g_r3_prim = stage > 0;
        g_r3_wm = stage == 1 ? R_WM_NOPS : R_WM;
        r3_build_batch(3, s_dst, s_src, 16, 16);
        if (k) note(", ");
        note(names[stage]);
        const bool ok = r3_draw(3, 0, 0, 16, 16, 0, 0, 65535, 65535);
        note(ok ? " ok" : " HUNG");
        if (!ok) { g_r3_prim = true; g_r3_wm = R_WM; return false; }   // recover_2d уже записав причину
    }
    g_r3_prim = true; g_r3_wm = R_WM;
    const uint32_t l = d[8 * 16 + 2] & 0x00FFFFFFu, r = d[8 * 16 + 13] & 0x00FFFFFFu;
    if (l != 0x00FF0000u || r != 0x000000FFu) { S.r3d_why = d[0] == 0x12345678u ? "test: nothing was drawn" : "test: wrong colours"; return false; }
    return true;
}

} // namespace

void gpu3d_init_impl();
namespace {
void gpu3d_init() { gpu3d_init_impl(); }

// Дзеркало з масштабуванням: кадр панелі -> монітор, з пропорціями, посередині (білінійно).
// Повертає false — тоді копіюємо без масштабу.
bool gpu3d_scale_rect(int src_buf, int64_t px, int64_t py, int64_t pw, int64_t ph) {
    if (!S.r3d || !S.ext_on) return false;
    if (S.ext_w == int(S.w) && S.ext_h == int(S.h)) return false;   // той самий розмір — вистачить блітера
    // Масштаб із пропорціями: k = min(ext_w / w, ext_h / h), у 1/65536.
    const uint64_t kx = (uint64_t(S.ext_w) << 16) / S.w, ky = (uint64_t(S.ext_h) << 16) / S.h;
    const uint64_t k = kx < ky ? kx : ky;
    const int64_t fw = int64_t((S.w * k) >> 16), fh = int64_t((S.h * k) >> 16);
    const int64_t ox = (S.ext_w - fw) / 2, oy = (S.ext_h - fh) / 2;
    // Ціль — відповідний шматок монітора (з запасом у піксель), текстура — за координатами цілі.
    int64_t x0 = ox + ((px * int64_t(k)) >> 16) - 1, y0 = oy + ((py * int64_t(k)) >> 16) - 1;
    int64_t x1 = ox + (((px + pw) * int64_t(k) + 65535) >> 16) + 1, y1 = oy + (((py + ph) * int64_t(k) + 65535) >> 16) + 1;
    if (x0 < ox) x0 = ox;
    if (y0 < oy) y0 = oy;
    if (x1 > ox + fw) x1 = ox + fw;
    if (y1 > oy + fh) y1 = oy + fh;
    if (x1 <= x0 || y1 <= y0) return true;
    auto U = [&](int64_t x) { return uint32_t((x - ox) * 65535 / fw); };
    auto V = [&](int64_t y) { return uint32_t((y - oy) * 65535 / fh); };
    return r3_draw(src_buf, x0, y0, x1 - x0, y1 - y0, U(x0), V(y0), U(x1), V(y1));
}

bool gpu3d_scale_to_ext() {
    if (!S.r3d || !S.ext_on) return false;
    if (S.ext_w == int(S.w) && S.ext_h == int(S.h)) return false;
    // Цілі пакетів залежать від кадру монітора — перебудувати (розмір міг змінитись).
    const uint32_t s_ext = r3_surface(2, S.ext_surf, uint32_t(S.ext_w), uint32_t(S.ext_h), uint32_t(S.ext_pitch));
    for (int b = 0; b < 2; ++b) {
        const uint32_t s_src = r3_surface(b, S.surf[b], uint32_t(S.w), uint32_t(S.h), uint32_t(S.pitch));
        r3_build_batch(b, s_ext, s_src, uint32_t(S.ext_w), uint32_t(S.ext_h));
    }
    if (S.blt) blt_fill_rect(S.ext_surf, S.ext_pitch, 0, 0, S.ext_w, S.ext_h, 0);
    return gpu3d_scale_rect(S.front, 0, 0, int64_t(S.w), int64_t(S.h));
}

} // namespace

// ---- Публічне ---------------------------------------------------------------------------
void gpu3d_init_impl() {
    if (!S.blt) { S.r3d_why = "needs the 2D engine (command ring)"; return; }
    R.off = alloc_vram(64 * 1024, 4096);
    if (R.off == 0xFFFFFFFFu) { S.r3d_why = "no video memory"; return; }
    R.p = aperture(R.off);
    for (uint32_t i = 0; i < 64 * 1024 / 4; ++i) R.p[i] = 0;
    gt_workarounds();
    r3_states();
    asm volatile("sfence" : : : "memory");
    if (!r3_selftest()) return;
    S.r3d = true;
    S.r3d_why = "on";
}

void init(const gm45::Mode& panel) {
    if (!gm45::init_device()) return;
    const gm45::State st = gm45::read_state();
    if (st.plane < 0) return;
    S.pipe = st.pipe; S.plane = st.plane;
    S.w = panel.width; S.h = panel.height; S.pitch = panel.pitch;
    S.surf[0] = st.surf;
    S.px[0] = static_cast<uint32_t*>(panel.address);
    S.next = uint32_t((st.surf + panel.pitch * panel.height + 256 * 1024 - 1) & ~uint64_t(256 * 1024 - 1));

    // 1. Write-combining на всю ділянку, яку роздаємо (кадри, кільце, монітор).
    const uint64_t words = panel.pitch / 4 * panel.height;
    S.us_before = bench_fill(S.px[0], words);
    S.wc = vmm::set_write_combining(gm45::g.gmadr_phys + st.surf, kApertureUse - st.surf);
    if (S.wc) S.us_after = bench_fill(S.px[0], words);

    // 2. Другий кадр для подвійного буфера.
    const uint32_t b = alloc_vram(panel.pitch * panel.height, 256 * 1024);
    if (b != 0xFFFFFFFFu) {
        S.surf[1] = b;
        S.px[1] = aperture(b);
        for (uint64_t i = 0; i < words; ++i) S.px[1][i] = 0;
        asm volatile("sfence" : : : "memory");
        // Перевірка vsync: показати кадр 1 і дочекатися DSPSURFLIVE, потім повернути 0.
        wr(gm45::DSPSURF(S.plane), S.surf[1]);
        bool ok1 = true;
        for (const uint64_t end = now_ms() + 100; rd(DSPSURFLIVE(S.plane)) != S.surf[1];)
            if (now_ms() > end) { ok1 = false; break; }
        wr(gm45::DSPSURF(S.plane), S.surf[0]);
        const uint64_t end = now_ms() + 100;
        while (rd(DSPSURFLIVE(S.plane)) != S.surf[0] && now_ms() < end) asm volatile("pause");
        S.dbl = ok1 && rd(DSPSURFLIVE(S.plane)) == S.surf[0];
    }
    S.front = 0;
    // 3. Блітер.
    blt_init();
    // 4. Які роз'єми HDMI розведено на платі (біт "detected", як перевіряє i915 для g4x).
    for (int p = 1; p < 3; ++p) g_ports[p].present = (rd(g_ports[p].reg) & SDVO_DETECTED) != 0;
    g_panel_w = int(S.w); g_panel_h = int(S.h);
    // 5. 3D-рушій (самоперевірка; без неї — вимкнено).
    gpu3d_init();
    S.ready = true;
}

bool active() { return S.ready; }
uint64_t vram_end() { return S.ready ? S.next : 0; }
bool double_buffered() { return S.ready && S.dbl && S.opt.vsync; }
bool blt_ok() { return S.ready && S.blt && S.opt.blitter; }

void* back_pixels() { return double_buffered() ? S.px[1 - S.front] : S.px[S.front]; }

void flip() {
    if (!double_buffered()) return;
    asm volatile("sfence" : : : "memory");
    S.target = 1 - S.front;
    wr(gm45::DSPSURF(S.plane), S.surf[S.target]);
    S.pending = true;
    S.pending_since = now_ms();
}

bool flip_pending() {
    if (!S.pending) return false;
    if (rd(DSPSURFLIVE(S.plane)) == S.surf[S.target]) { S.pending = false; S.front = S.target; return false; }
    if (now_ms() - S.pending_since > 100) {                   // vblank не приходить — вимкнути подвійний буфер
        S.dbl = false;
        S.pending = false;
        S.front = S.target;
        return false;
    }
    return true;
}

void wait_flip(bool can_sleep) {
    if (can_sleep) { while (flip_pending()) sched::yield(); return; }
    // З вимкненими перериваннями час стоїть — рахуємо самі: кадр 60 Гц ~17 мс, чекаємо до 50 мс.
    if (!spin_until([] { return !flip_pending(); }, 50000)) { S.dbl = false; S.pending = false; S.front = S.target; }
}

void show_primary() {
    if (!S.ready) return;
    wr(gm45::DSPSURF(S.plane), S.surf[0]);
    S.front = 0; S.pending = false; S.dbl = false;
}

bool blt_copy_front_to_back(Rect r) {
    if (!blt_ok() || !double_buffered()) return false;
    return blt_copy(S.surf[S.front], S.pitch, r.x, r.y, S.surf[1 - S.front], S.pitch, r.x, r.y, r.w, r.h);
}

bool blt_mirror(Rect r, bool from_back) {
    if (!S.ext_on) return true;
    const int srcb = from_back && double_buffered() ? 1 - S.front : S.front;
    if (S.ext_w != int64_t(S.w) || S.ext_h != int64_t(S.h))   // інший розмір: масштаб 3D-рушієм, інакше — процесором
        return S.r3d && S.opt.blitter && gpu3d_scale_rect(srcb, r.x, r.y, r.w, r.h);
    if (!blt_ok()) return false;
    // Обрізати до монітора з урахуванням зсуву.
    int64_t sx = r.x, sy = r.y, w = r.w, h = r.h, dx = r.x + S.ext_ox, dy = r.y + S.ext_oy;
    if (dx < 0) { sx -= dx; w += dx; dx = 0; }
    if (dy < 0) { sy -= dy; h += dy; dy = 0; }
    if (dx + w > S.ext_w) w = S.ext_w - dx;
    if (dy + h > S.ext_h) h = S.ext_h - dy;
    if (w <= 0 || h <= 0) return true;
    const uint32_t src = from_back && double_buffered() ? S.surf[1 - S.front] : S.surf[S.front];
    return blt_copy(src, S.pitch, sx, sy, S.ext_surf, S.ext_pitch, dx, dy, w, h);
}

const char* port_name(int port) { return port >= 0 && port < 3 ? g_ports[port].name : "monitor"; }
bool busy() { return g_panel_busy; }

int ext_modes(Mode* out, int max) {
    const int p = X.port;
    if (p < 0) return 0;
    int n = 0;
    for (int i = 0; i < X.nmodes[p] && n < max; ++i) {
        const Timing& t = X.modes[p][i].t;
        out[n++] = {t.hact, t.vact, int((uint64_t(t.clock_khz) * 1000 + uint64_t(t.htotal) * t.vtotal / 2) / (uint64_t(t.htotal) * t.vtotal))};
    }
    return n;
}
void set_ext_mode(int w, int h) { X.want_w = w; X.want_h = h; detect_now(); }
void set_ext_port(int p) { X.want_port = p >= 0 && p < 3 ? p : -1; detect_now(); }
void force_vga(bool on) { X.force_vga = on; }
int port_state(int p) { return p >= 0 && p < 3 ? X.how[p] : PortNone; }
bool port_present(int p) { return p >= 0 && p < 3 && g_ports[p].present; }
const char* port_monitor(int p) { return port_connected(p) ? X.names[p] : ""; }
int ext_port_wanted() { return X.want_port; }
bool port_connected(int p) { return p >= 0 && p < 3 && X.connected[p] && X.nmodes[p] > 0; }
void ext_wanted(int& w, int& h) { w = X.want_w; h = X.want_h; }

int panel_modes(Mode* out, int max) {
    if (!S.ready) return 0;
    const gm45::State st = gm45::read_state();
    int n = 0;
    for (const PanelMode& m : kPanelModes) {
        if (n >= max) break;
        const int w = m.w ? m.w : int(st.native_w), h = m.h ? m.h : int(st.native_h);
        if (w > int(st.native_w) || h > int(st.native_h)) continue;
        out[n++] = {w, h, 60};
    }
    return n;
}
Mode panel_mode() { return {g_panel_w ? g_panel_w : int(S.w), g_panel_h ? g_panel_h : int(S.h), 60}; }
Mode panel_target() { return g_panel_busy ? Mode{g_panel_req_w, g_panel_req_h, 60} : panel_mode(); }
void set_panel_mode(int w, int h) {
    if (!S.ready || g_panel_busy) return;
    const Mode cur = panel_mode();
    if (w == cur.w && h == cur.h) return;
    g_panel_req_w = w; g_panel_req_h = h;
    g_panel_busy = true;
    sched::spawn("display", panel_thread, nullptr, false);
}

ExtInfo external() {
    ExtInfo e{};
    e.port = X.port;
    e.connected = S.ext_connected; e.on = S.ext_on;
    for (int i = 0; i < 14; ++i) e.name[i] = S.ext_name[i];
    e.w = S.ext_w; e.h = S.ext_h; e.hz = S.ext_hz;
    return e;
}

bool ext_fb(void*& pixels, int64_t& w, int64_t& h, int64_t& pitch, int64_t& ox, int64_t& oy) {
    if (!S.ext_on) return false;
    pixels = S.ext_px; w = S.ext_w; h = S.ext_h; pitch = int64_t(S.ext_pitch); ox = S.ext_ox; oy = S.ext_oy;
    return true;
}

void detect_now() { g_detect_request = true; }
void start_hotplug_thread() { if (S.ready) sched::spawn("monitor", hotplug_thread, nullptr, false); }

Options options() { return S.opt; }
void set_options(const Options& o) {
    bool redraw = false, detect = false, layout = false;
    {
        IrqGuard guard;
        if (o.vsync != S.opt.vsync && !o.vsync && S.ready) {  // повернутися на кадр 0
            wait_flip(false);
            if (S.front != 0) { wr(gm45::DSPSURF(S.plane), S.surf[0]); S.front = 0; }
            redraw = true;
        }
        if (o.vsync && !S.opt.vsync) redraw = true;
        if (o.mirror != S.opt.mirror) { detect = true; if (!o.mirror) { ext_off_locked(); layout = true; } }
        if (o.extend != S.opt.extend) layout = true;
        S.opt = o;
    }
    if (layout) {
        if (S.ext_on && S.blt) blt_fill_rect(S.ext_surf, S.ext_pitch, 0, 0, S.ext_w, S.ext_h, 0);
        apply_layout();
        if (!S.opt.extend) mirror_full();
    }
    if (redraw) gui::desktop.redraw_all();
    if (detect) detect_now();
}

const char* status_line(int which) {
    static char buf[64];
    int k = 0;
    auto put = [&](const char* s) { while (*s && k < 62) buf[k++] = *s++; };
    auto num = [&](uint32_t v) { char d[12]; int j = 0; do { d[j++] = char('0' + v % 10); v /= 10; } while (v && j < 12); while (j) buf[k++] = d[--j]; };
    auto ms = [&](uint32_t us) { num(us / 1000); put("."); num(us / 100 % 10); put(" ms"); };
    if (!S.ready) { put("no Intel GM45 driver"); buf[k] = 0; return buf; }
    if (which == 0) {
        if (S.wc) { put("on: full frame "); ms(S.us_before); put(" -> "); ms(S.us_after); }
        else put("not available");
    } else if (which == 1) {
        put(S.dbl ? (S.opt.vsync ? "on (no tearing)" : "off") : "not available");
    } else if (which == 2) {
        put(S.blt ? (S.opt.blitter ? "on" : "off") : S.blt_why);
    } else {
        put(S.r3d ? "on" : S.r3d_why);
    }
    buf[k] = 0;
    return buf;
}

void before_sleep() {
    if (!S.ready) return;
    IrqGuard guard;
    ext_off_locked();
    wait_flip(false);
    if (S.front != 0) { wr(gm45::DSPSURF(S.plane), S.surf[0]); S.front = 0; }
    if (S.blt) ring_stop();
}

void after_wake() {
    if (!S.ready) return;
    gt_workarounds();
    if (S.blt) { S.blt = ring_start(); if (S.blt && !blt_selftest()) S.blt = false; }
    if (S.r3d && !S.blt) { S.r3d = false; S.r3d_why = "off after sleep"; }
    detect_now();
}

void report() {
    console.print("Acceleration:\n");
    console.print("  write-combining: ").print(status_line(0)).print('\n');
    console.print("  double buffer + vsync: ").print(status_line(1)).print('\n');
    console.print("  2D blitter: ").print(status_line(2)).print('\n');
    console.print("  3D engine: ").print(status_line(3)).print('\n');
    if (g_r3_test[0]) console.print("  3D test: ").print(g_r3_test).print('\n');
    if (g_hang[0]) console.print("  last hang: ").print(g_hang).print('\n');
    console.print("  video memory used: ").dec(S.next / 1024 / 1024).print(" MB");
    if (S.sys_pages) console.print(" (").dec(uint64_t(S.sys_pages) * 4 / 1024).print(" MB of it from RAM)");
    console.print('\n');
    static const char* const kHow[5] = {"nothing", "monitor (EDID)", "monitor (EDID by GPIO)", "monitor without EDID", "turned on by hand"};
    for (int p = 0; p < 3; ++p) {
        if (!g_ports[p].present) continue;
        console.print("  port ").print(g_ports[p].name).print(": ").print(kHow[X.how[p]]).print(", reg ").hex(rd(g_ports[p].reg), 8);
        if (p == 0) console.print(", sense ").hex(rd(PORT_HOTPLUG_STAT), 8);
        console.print('\n');
    }
    console.print("  external ");
    console.print(port_name(X.port)).print(": ");
    if (S.ext_on) console.print(S.ext_name[0] ? S.ext_name : "monitor").print(" ").dec(uint64_t(S.ext_w)).print('x').dec(uint64_t(S.ext_h))
                      .print(" @ ").dec(uint64_t(S.ext_hz)).print(" Hz, ")
                      .print(S.opt.extend ? "extended desktop\n" : S.ext_w == int(S.w) && S.ext_h == int(S.h) ? "mirror\n" : S.r3d ? "mirror, scaled by 3D\n" : "mirror, scaled by CPU\n");
    else console.print(S.ext_connected ? "connected, off\n" : "not connected\n");
}

} // namespace gpu
