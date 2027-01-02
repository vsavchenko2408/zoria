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
} S;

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

// ---- Блітер -------------------------------------------------------------------------------
bool ring_idle(uint64_t timeout_ms) {
    const uint64_t end = now_ms() + timeout_ms;
    while ((rd(RING_HEAD) & HEAD_ADDR) != (rd(RING_TAIL) & 0x1FFFF8)) {
        if (now_ms() > end) return false;
        asm volatile("pause");
    }
    return true;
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
        S.blt = false;
        S.blt_why = "GPU stopped responding, turned off";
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

// ---- Зовнішній монітор: EDID через GMBUS -------------------------------------------------
bool gmbus_wait(uint32_t bit, uint64_t ms) {
    const uint64_t end = now_ms() + ms;
    for (;;) {
        const uint32_t st = rd(GMBUS2);
        if (st & GMBUS_SATOER) return false;                  // немає відповіді (NAK)
        if (st & bit) return true;
        if (now_ms() > end) return false;
        asm volatile("pause");
    }
}
void gmbus_reset() {
    const uint64_t end = now_ms() + 10;
    while ((rd(GMBUS2) & GMBUS_ACTIVE) && now_ms() < end) asm volatile("pause");
    wr(GMBUS1, GMBUS_SW_CLR_INT);
    wr(GMBUS1, 0);
    wr(GMBUS0, 0);
}

bool read_edid(uint8_t out[128]) {
    wr(GMBUS4, 0);
    wr(GMBUS0, GMBUS_PIN_VGADDC);                             // 100 кГц, лінії DDC роз'єму VGA
    wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_INDEX | GMBUS_CYCLE_WAIT | (128u << 16) | (0u << 8) | (0x50u << 1) | 1u);
    for (int i = 0; i < 128;) {
        if (!gmbus_wait(GMBUS_HW_RDY, 50)) { gmbus_reset(); return false; }
        uint32_t v = rd(GMBUS3);
        for (int k = 0; k < 4 && i < 128; ++k, ++i) { out[i] = uint8_t(v); v >>= 8; }
    }
    wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_STOP);
    const uint64_t end = now_ms() + 10;
    while ((rd(GMBUS2) & GMBUS_ACTIVE) && now_ms() < end) asm volatile("pause");
    wr(GMBUS0, 0);
    static const uint8_t hdr[8] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
    for (int i = 0; i < 8; ++i) if (out[i] != hdr[i]) return false;
    uint8_t sum = 0;
    for (int i = 0; i < 128; ++i) sum = uint8_t(sum + out[i]);
    return sum == 0;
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

// Вибір режиму: рідний (перший опис), якщо вміщує 1280x800 і не завеликий;
// інакше — найменший з описів, що вміщує робочий стіл; інакше — рідний.
bool pick_mode(const uint8_t* e, Timing& out, char name[14]) {
    Timing list[4];
    int n = 0;
    name[0] = 0;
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
        if (parse_dtd(d, t) && t.hact <= 2048 && t.vact <= 1536 && t.clock_khz <= 350000) list[n++] = t;
    }
    if (!n) return false;
    if (list[0].hact >= int(S.w) && list[0].vact >= int(S.h)) { out = list[0]; return true; }
    int best = -1;
    for (int i = 1; i < n; ++i)
        if (list[i].hact >= int(S.w) && list[i].vact >= int(S.h) &&
            (best < 0 || list[i].hact * list[i].vact < list[best].hact * list[best].vact)) best = i;
    out = list[best >= 0 ? best : 0];
    return true;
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

void tiny_us(int us) { for (int i = 0; i < us * 4; ++i) asm volatile("outb %%al, $0x80" : : "a"(0)); }

void ext_off_locked() {
    if (!S.ext_on) return;
    const int pipe = 1 - S.pipe, plane = 1 - S.plane;
    wr(ADPA, rd(ADPA) & ~ADPA_DAC_ENABLE);
    wr(gm45::DSPCNTR(plane), rd(gm45::DSPCNTR(plane)) & ~gm45::PLANE_ENABLE);
    wr(gm45::DSPSURF(plane), 0);
    wr(gm45::PIPECONF(pipe), rd(gm45::PIPECONF(pipe)) & ~gm45::PIPE_ENABLE);
    gm45::wait_bits(gm45::PIPECONF(pipe), gm45::PIPE_STATE_ON, false, 100);
    wr(gm45::DPLL(pipe), rd(gm45::DPLL(pipe)) & ~(1u << 31));
    wr(DSPFW1, S.saved_fw1); wr(DSPFW3, S.saved_fw3); wr(FW_BLC_SELF, S.saved_self);
    S.ext_on = false;
}

// Увімкнути VGA на другому конвеєрі (послідовність як у i9xx_crtc_enable).
bool ext_on_locked(const Timing& t) {
    const int pipe = 1 - S.pipe, plane = 1 - S.plane;
    if (rd(gm45::PIPECONF(pipe)) & gm45::PIPE_ENABLE) return false;   // конвеєр уже чимось зайнятий
    Pll pll;
    if (!find_pll(int(t.clock_khz), pll)) return false;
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
    // Чорне тло, потім поточний кадр посередині.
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
        uint32_t fw1 = rd(DSPFW1);
        fw1 = (fw1 & ~(0x7Fu << shift)) | (uint32_t(wm) << shift);
        wr(DSPFW1, fw1);
    }
    // Таймінги конвеєра (значення N-1).
    wr(gm45::HTOTAL(pipe), uint32_t(t.htotal - 1) << 16 | uint32_t(t.hact - 1));
    wr(HBLANK(pipe), uint32_t(t.htotal - 1) << 16 | uint32_t(t.hact - 1));
    wr(HSYNC(pipe), uint32_t(t.hsync_end - 1) << 16 | uint32_t(t.hsync_start - 1));
    wr(gm45::VTOTAL(pipe), uint32_t(t.vtotal - 1) << 16 | uint32_t(t.vact - 1));
    wr(VBLANK(pipe), uint32_t(t.vtotal - 1) << 16 | uint32_t(t.vact - 1));
    wr(VSYNC(pipe), uint32_t(t.vsync_end - 1) << 16 | uint32_t(t.vsync_start - 1));
    wr(gm45::PIPESRC(pipe), uint32_t(t.hact - 1) << 16 | uint32_t(t.vact - 1));
    wr(BCLRPAT(pipe), 0);
    // PLL: FP0/FP1, потім DPLL (спершу з VGA-режимом, потім без), MD, тричі "на щастя" — як i9xx_enable_pll.
    const uint32_t fp = uint32_t(pll.n) << 16 | uint32_t(pll.m1) << 8 | uint32_t(pll.m2);
    uint32_t dpll = (1u << 31) | (1u << 28) | (1u << 26);     // VCO, VGA mode off, DAC/serial
    dpll |= (1u << (pll.p1 - 1)) << 16;                       // P1 (бітова маска) для FPA0
    dpll |= (1u << (pll.p1 - 1));                             // і для FPA1
    if (pll.p2 == 5) dpll |= 1u << 24;
    dpll |= 6u << 9;                                          // фаза імпульсу завантаження (gen4)
    wr(gm45::FP0(pipe), fp);
    wr(gm45::FP1(pipe), fp);
    wr(gm45::DPLL(pipe), dpll & ~(1u << 28));
    wr(gm45::DPLL(pipe), dpll);
    (void)rd(gm45::DPLL(pipe)); tiny_us(150);
    wr(gm45::DPLL_MD(pipe), 0);
    for (int i = 0; i < 3; ++i) { wr(gm45::DPLL(pipe), dpll); (void)rd(gm45::DPLL(pipe)); tiny_us(150); }
    // Конвеєр.
    wr(gm45::PIPECONF(pipe), gm45::PIPE_ENABLE);
    if (!gm45::wait_bits(gm45::PIPECONF(pipe), gm45::PIPE_STATE_ON, true, 100)) {
        wr(gm45::PIPECONF(pipe), 0);
        wr(gm45::DPLL(pipe), dpll & ~(1u << 31));
        wr(DSPFW1, S.saved_fw1); wr(DSPFW3, S.saved_fw3); wr(FW_BLC_SELF, S.saved_self);
        return false;
    }
    // Площина: той самий формат пікселів, що й у панелі, підключена до цього конвеєра.
    const uint32_t fmt = rd(gm45::DSPCNTR(S.plane)) & (0xFu << 26);
    wr(gm45::DSPSTRIDE(plane), uint32_t(pitch));
    wr(gm45::DSPLINOFF(plane), 0);
    wr(gm45::DSPTILEOFF(plane), 0);
    wr(gm45::DSPCNTR(plane), gm45::PLANE_ENABLE | fmt | uint32_t(pipe) << gm45::PLANE_PIPE_SHIFT);
    wr(gm45::DSPSURF(plane), S.ext_surf);
    // Порт VGA.
    uint32_t adpa = ADPA_DAC_ENABLE | (pipe ? ADPA_PIPE_B : 0);
    if (t.hpos) adpa |= ADPA_HSYNC_HIGH;
    if (t.vpos) adpa |= ADPA_VSYNC_HIGH;
    wr(ADPA, adpa);
    S.ext_on = true;
    return true;
}

void mirror_full() {   // увесь поточний кадр — на монітор
    if (!S.ext_on) return;
    const int64_t sx = S.ext_ox < 0 ? -S.ext_ox : 0, sy = S.ext_oy < 0 ? -S.ext_oy : 0;
    const int64_t dx = S.ext_ox > 0 ? S.ext_ox : 0, dy = S.ext_oy > 0 ? S.ext_oy : 0;
    int64_t w = int64_t(S.w) - sx, h = int64_t(S.h) - sy;
    if (w > S.ext_w) w = S.ext_w;
    if (h > S.ext_h) h = S.ext_h;
    if (S.blt) { blt_copy(S.surf[S.front], S.pitch, sx, sy, S.ext_surf, S.ext_pitch, dx, dy, w, h); return; }
    gui::desktop.redraw_all();                                // без блітера — перемалювати (піде й на монітор)
}

void apply_external(bool connected, const uint8_t* edid) {
    S.ext_connected = connected;
    Timing t{};
    char name[14] = "";
    const bool have = connected && pick_mode(edid, t, name);
    if (have) for (int i = 0; i < 14; ++i) S.ext_name[i] = name[i];
    bool turned_on = false, turned_off = false;
    {
        IrqGuard guard;
        const bool want = have && S.opt.mirror;
        const bool same = S.ext_on && t.hact == S.ext_w && t.vact == S.ext_h;
        if (S.ext_on && (!want || !same)) { ext_off_locked(); turned_off = true; }
        if (want && !S.ext_on) { turned_on = ext_on_locked(t); if (turned_on) mirror_full(); }
    }
    if (turned_on) {
        static char msg[48];
        int k = 0;
        auto put = [&](const char* s) { while (*s && k < 46) msg[k++] = *s++; };
        auto num = [&](int v) { char d[8]; int j = 0; do { d[j++] = char('0' + v % 10); v /= 10; } while (v && j < 8); while (j) msg[k++] = d[--j]; };
        put(S.ext_name[0] ? S.ext_name : "Monitor"); put(" "); num(S.ext_w); put("x"); num(S.ext_h);
        msg[k] = 0;
        gui::desktop.notify("External monitor", msg);
    } else if (turned_off && !connected) gui::desktop.notify("External monitor", "Disconnected.");
    else if (have && S.opt.mirror && !S.ext_on && !turned_off)
        gui::desktop.notify("External monitor", "Found, but this mode could not be set.");
}

volatile bool g_detect_request = false;

void hotplug_thread(void*) {
    uint8_t e[128];
    bool last = false;
    uint64_t next = 0;
    for (;;) {
        if (g_detect_request || now_ms() >= next) {
            const bool force = g_detect_request;
            g_detect_request = false;
            next = now_ms() + 3000;
            bool ok = read_edid(e);
            if (!ok) { timer::sleep_ms(20); ok = read_edid(e); }   // перша спроба інколи без відповіді (як у i915)
            if (ok != last || force || (ok && S.opt.mirror != S.ext_on)) apply_external(ok, e);
            last = ok;
        }
        sched::sleep_ms(100);
    }
}

} // namespace

// ---- Публічне ---------------------------------------------------------------------------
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
    while (flip_pending()) {
        if (can_sleep) sched::yield();
        else asm volatile("pause");
    }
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

const char* port_name(int port) { return port == 0 ? "VGA" : port == 1 ? "HDMI" : port == 2 ? "HDMI 2" : "?"; }

ExtInfo external() {
    ExtInfo e{};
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
    bool redraw = false, detect = false;
    {
        IrqGuard guard;
        if (o.vsync != S.opt.vsync && !o.vsync && S.ready) {  // повернутися на кадр 0
            wait_flip(false);
            if (S.front != 0) { wr(gm45::DSPSURF(S.plane), S.surf[0]); S.front = 0; }
            redraw = true;
        }
        if (o.vsync && !S.opt.vsync) redraw = true;
        if (o.mirror != S.opt.mirror) { detect = true; if (!o.mirror) ext_off_locked(); }
        S.opt = o;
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
        put("not started");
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
    if (S.blt) { S.blt = ring_start(); if (S.blt && !blt_selftest()) S.blt = false; }
    detect_now();
}

void report() {
    console.print("Acceleration:\n");
    console.print("  write-combining: ").print(status_line(0)).print('\n');
    console.print("  double buffer + vsync: ").print(status_line(1)).print('\n');
    console.print("  2D blitter: ").print(status_line(2)).print('\n');
    console.print("  video memory used: ").dec(S.next / 1024 / 1024).print(" MB");
    if (S.sys_pages) console.print(" (").dec(uint64_t(S.sys_pages) * 4 / 1024).print(" MB of it from RAM)");
    console.print('\n');
    console.print("  external VGA: ");
    if (S.ext_on) console.print(S.ext_name[0] ? S.ext_name : "monitor").print(" ").dec(uint64_t(S.ext_w)).print('x').dec(uint64_t(S.ext_h))
                      .print(" @ ").dec(uint64_t(S.ext_hz)).print(" Hz, mirror\n");
    else console.print(S.ext_connected ? "connected, off\n" : "not connected\n");
}

} // namespace gpu
