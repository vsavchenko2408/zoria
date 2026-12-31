// Intel High Definition Audio. Специфікація: "High Definition Audio Specification" Rev 1.0a (Intel).
// Контролер: регістри в BAR0; команди кодеку — через кільця CORB (команди) і RIRB (відповіді).
// Звук: один вихідний потік, кільце з 16 сторінок (64 КБ), без переривань — потік "sound" сам
// дивиться, скільки вже зіграно (LPIB), і доливає нове.
#include "hda.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "lock.hpp"
#include "timer.hpp"
#include "scheduler.hpp"

namespace hda {
namespace {

constexpr uint64_t kVirt = 0xFFFFD00002000000ull;

// Регістри контролера
constexpr uint32_t GCAP = 0x00, GCTL = 0x08, STATESTS = 0x0E, INTCTL = 0x20;
constexpr uint32_t CORBLBASE = 0x40, CORBUBASE = 0x44, CORBWP = 0x48, CORBRP = 0x4A, CORBCTL = 0x4C, CORBSIZE = 0x4E;
constexpr uint32_t RIRBLBASE = 0x50, RIRBUBASE = 0x54, RIRBWP = 0x58, RINTCNT = 0x5A, RIRBCTL = 0x5C, RIRBSTS = 0x5D, RIRBSIZE = 0x5E;
constexpr uint32_t DPLBASE = 0x70, DPUBASE = 0x74;
// Регістри потоку (від початку його дескриптора)
constexpr uint32_t SD_CTL = 0x00, SD_STS = 0x03, SD_LPIB = 0x04, SD_CBL = 0x08, SD_LVI = 0x0C, SD_FMT = 0x12, SD_BDPL = 0x18, SD_BDPU = 0x1C;

// Команди кодеку
constexpr uint32_t V_GET_PARAM = 0xF00, V_GET_CONN = 0xF02, V_GET_CONFIG = 0xF1C, V_GET_PIN_CTL = 0xF07;
constexpr uint32_t V_SET_SEL = 0x701, V_SET_POWER = 0x705, V_SET_STREAM = 0x706, V_SET_PIN_CTL = 0x707, V_SET_EAPD = 0x70C;
constexpr uint32_t V_SET_FMT = 0x2, V_SET_AMP = 0x3;      // 4-бітні команди з 16-бітним аргументом
constexpr uint32_t P_NODES = 0x04, P_FG_TYPE = 0x05, P_WCAPS = 0x09, P_PINCAPS = 0x0C, P_IN_AMP = 0x0D, P_CONN_LEN = 0x0E, P_OUT_AMP = 0x12;

constexpr uint16_t kFormat = 0x0011;   // 48 кГц, 16 біт, 2 канали
constexpr int kPages = 16;             // кільце: 16 x 4 КБ = 64 КБ (~0,34 с)
constexpr uint32_t kRing = kPages * 4096;
constexpr uint32_t kAhead = 12 * 1024; // скільки тримати наперед (~64 мс)
constexpr uint32_t kQueue = 256 * 1024;

volatile uint8_t* g_mmio;
uint32_t g_pci_id;
bool g_controller, g_ready;
const char* g_problem = "not started";
int g_codec = -1;
uint32_t g_codec_id;
int g_outputs;
char g_out_desc[96];

uint32_t* g_corb; uint64_t* g_rirb;
int g_corb_n = 256, g_rirb_n = 256;
uint16_t g_rirb_rp;

uint32_t g_sd;                         // зсув дескриптора вихідного потоку
uint32_t g_isd;                        // вхідного (мікрофон)
int g_adc = -1;                        // перетворювач для запису
char g_in_desc[48];
uint8_t* g_in_page[kPages];
uint32_t g_rpos;                       // що з вхідного кільця вже забрали
bool g_rec;                            // запис іде
uint32_t g_rec_owner; uint64_t g_rec_seen;
constexpr uint32_t kRecQueue = 128 * 1024;
uint8_t* g_rq; uint32_t g_rq_head, g_rq_len;
uint8_t* g_ring_page[kPages];
uint32_t g_wpos;                       // куди писати в кільце

// Черга від програм
uint8_t* g_queue;
uint32_t g_q_head, g_q_len;
uint32_t g_owner; uint64_t g_owner_seen;
int g_volume = 70;
bool g_muted = false;

uint8_t  rd8(uint32_t r) { return g_mmio[r]; }
uint16_t rd16(uint32_t r) { return *reinterpret_cast<volatile uint16_t*>(g_mmio + r); }
uint32_t rd32(uint32_t r) { return *reinterpret_cast<volatile uint32_t*>(g_mmio + r); }
void wr8(uint32_t r, uint8_t v) { g_mmio[r] = v; }
void wr16(uint32_t r, uint16_t v) { *reinterpret_cast<volatile uint16_t*>(g_mmio + r) = v; }
void wr32(uint32_t r, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(g_mmio + r) = v; }

template <typename F> bool wait_for(F cond, int ms) {
    for (int i = 0; i < ms; ++i) { if (cond()) return true; timer::sleep_ms(1); }
    return cond();
}

// Команда кодеку й відповідь. verb — 12-бітна команда з 8-бітним аргументом (0xF00 | param)
// або 4-бітна з 16-бітним (для них payload уже зсунуто).
bool command(int nid, uint32_t verb_payload, uint32_t& resp) {
    const uint32_t cmd = (uint32_t(g_codec) << 28) | (uint32_t(nid & 0xFF) << 20) | (verb_payload & 0xFFFFF);
    const uint16_t wp = uint16_t((rd16(CORBWP) + 1) % g_corb_n);
    g_corb[wp] = cmd;
    asm volatile("mfence" ::: "memory");
    wr16(CORBWP, wp);
    for (int i = 0; i < 2000; ++i) {                  // відповідь — до ~20 мс (але зазвичай за мікросекунди)
        const uint16_t hw = uint16_t(rd16(RIRBWP) & 0xFF);
        if (hw != g_rirb_rp) {
            g_rirb_rp = uint16_t((g_rirb_rp + 1) % g_rirb_n);
            const uint64_t e = g_rirb[g_rirb_rp];
            if ((e >> 32) & 0x10) continue;          // непрохане повідомлення — пропустити
            resp = uint32_t(e);
            wr8(RIRBSTS, 0x05);

            return true;
        }
        if (i < 50) { for (int k = 0; k < 200; ++k) asm volatile("pause"); } else timer::sleep_ms(1);
    }
    return false;
}
uint32_t verb12(int nid, uint32_t verb, uint8_t payload) { uint32_t r = 0; command(nid, (verb << 8) | payload, r); return r; }
uint32_t verb4(int nid, uint32_t verb, uint16_t payload) { uint32_t r = 0; command(nid, (verb << 16) | payload, r); return r; }
uint32_t param(int nid, uint8_t p) { return verb12(nid, V_GET_PARAM, p); }

// ---------------- граф кодеку ----------------
constexpr int kMaxNodes = 96;
struct Widget {
    uint8_t type;            // 0 DAC, 1 ADC, 2 мікшер, 3 селектор, 4 пін, 5 живлення, 6 регулятор, 7 гудок
    uint32_t caps, pincaps, config, out_amp, in_amp;
    uint8_t nconn;
    uint8_t conn[16];
};
Widget g_w[kMaxNodes];
int g_afg, g_first, g_count;
uint32_t g_afg_out_amp, g_afg_in_amp;

Widget* widget(int nid) { return nid >= g_first && nid < g_first + g_count && nid < kMaxNodes ? &g_w[nid] : nullptr; }

void read_connections(int nid, Widget& w) {
    w.nconn = 0;
    if (!(w.caps & (1u << 8))) return;                // немає списку з'єднань
    const uint32_t len = param(nid, P_CONN_LEN);
    const bool long_form = len & 0x80;
    const int n = int(len & 0x7F);
    int prev = 0;
    for (int i = 0; i < n && w.nconn < 16; ) {
        const uint32_t r = verb12(nid, V_GET_CONN, uint8_t(i));
        const int per = long_form ? 2 : 4, bits = long_form ? 16 : 8;
        for (int k = 0; k < per && i < n; ++k, ++i) {
            const uint32_t e = (r >> (k * bits)) & ((1u << bits) - 1);
            const bool range = e & (1u << (bits - 1));
            const int id = int(e & ((1u << (bits - 1)) - 1));
            if (range && prev) for (int x = prev + 1; x <= id && w.nconn < 16; ++x) w.conn[w.nconn++] = uint8_t(x);
            else if (w.nconn < 16) w.conn[w.nconn++] = uint8_t(id);
            prev = id;
        }
    }
}

// Підсилювач: поставити 0 дБ і зняти "без звуку". out — вихідний, index — вхід мікшера/селектора.
void unmute(int nid, bool out, int index) {
    Widget* w = widget(nid);
    if (!w) return;
    const bool has = out ? (w->caps & (1u << 2)) : (w->caps & (1u << 1));
    if (!has) return;
    uint32_t ac = out ? w->out_amp : w->in_amp;
    if (!(w->caps & (1u << 3)) || !ac) ac = out ? g_afg_out_amp : g_afg_in_amp;
    uint32_t gain = ac & 0x7F;                         // крок, що відповідає 0 дБ
    const uint32_t steps = (ac >> 8) & 0x7F;
    if (gain > steps) gain = steps;
    const uint16_t p = uint16_t((out ? 0x8000 : 0x4000) | 0x3000 | (uint32_t(index & 0xF) << 8) | gain);
    verb4(nid, V_SET_AMP, p);
}

// Шлях від піна до DAC (пошук у глибину). path[0] — пін, далі — вузли до DAC.
int find_path(int nid, int* path, int depth, int* via) {
    Widget* w = widget(nid);
    if (!w || depth > 6) return 0;
    path[depth] = nid;
    if (w->type == 0) return depth + 1;
    if (depth > 0 && w->type != 2 && w->type != 3) return 0;   // через мікшери й селектори
    for (int i = 0; i < w->nconn; ++i) {
        bool seen = false;
        for (int k = 0; k < depth; ++k) if (path[k] == w->conn[i]) seen = true;
        if (seen) continue;
        via[depth] = i;
        const int n = find_path(w->conn[i], path, depth + 1, via);
        if (n) return n;
    }
    return 0;
}

int g_dacs[8], g_ndacs;

void setup_output_pin(int pin, const char* name) {
    int path[8], via[8];
    const int n = find_path(pin, path, 0, via);
    if (!n) return;
    for (int k = 0; k < n; ++k) {
        const int nid = path[k];
        Widget* w = widget(nid);
        verb12(nid, V_SET_POWER, 0);                   // D0 — увімкнено
        if (k + 1 < n) {
            if (w->type == 3 || (w->type == 4 && w->nconn > 1)) verb12(nid, V_SET_SEL, uint8_t(via[k]));
            if (w->type == 2) unmute(nid, false, via[k]);      // вхід мікшера
            if (w->type == 3) unmute(nid, false, via[k]);
        }
        unmute(nid, true, 0);
    }
    Widget* p = widget(pin);
    uint8_t ctl = 0x40;                                // вихід увімкнено
    if (p->pincaps & (1u << 3)) ctl |= 0x80;           // підсилювач для навушників
    verb12(pin, V_SET_PIN_CTL, ctl);
    if (p->pincaps & (1u << 16)) verb12(pin, V_SET_EAPD, 0x02);   // зовнішній підсилювач (Conexant — потрібен)
    const int dac = path[n - 1];
    bool have = false;
    for (int i = 0; i < g_ndacs; ++i) if (g_dacs[i] == dac) have = true;
    if (!have && g_ndacs < 8) g_dacs[g_ndacs++] = dac;
    ++g_outputs;
    // опис: "speaker 0x1f>0x10"
    int len = 0; while (g_out_desc[len]) ++len;
    const char hexd[] = "0123456789abcdef";
    auto put = [&](char c) { if (len < 94) g_out_desc[len++] = c; g_out_desc[len] = 0; };
    if (len) put(' ');
    for (const char* s = name; *s; ++s) put(*s);
    put('('); put('0'); put('x'); put(hexd[(pin >> 4) & 15]); put(hexd[pin & 15]);
    put('>'); put('0'); put('x'); put(hexd[(dac >> 4) & 15]); put(hexd[dac & 15]); put(')');
}

// Шлях від ADC до піна-входу: через селектори й мікшери.
int find_in_path(int nid, int pin, int* path, int depth, int* via) {
    Widget* w = widget(nid);
    if (!w || depth > 5) return 0;
    path[depth] = nid;
    if (nid == pin) return depth + 1;
    if (depth > 0 && w->type != 2 && w->type != 3) return 0;
    for (int i = 0; i < w->nconn; ++i) {
        via[depth] = i;
        const int n = find_in_path(w->conn[i], pin, path, depth + 1, via);
        if (n) return n;
    }
    return 0;
}

void set_in_amp(int nid, int index, int db) {        // вхідний підсилювач: db над 0 дБ (для мікрофона — підсилення)
    Widget* w = widget(nid);
    if (!w || !(w->caps & (1u << 1))) return;
    uint32_t ac = (w->caps & (1u << 3)) && w->in_amp ? w->in_amp : g_afg_in_amp;
    const uint32_t offset = ac & 0x7F, steps = (ac >> 8) & 0x7F, step_q = ((ac >> 16) & 0x7F) + 1;   // крок: step_q * 0,25 дБ
    uint32_t gain = offset + uint32_t(db * 4) / step_q;
    if (gain > steps) gain = steps;
    verb4(nid, V_SET_AMP, uint16_t(0x4000 | 0x3000 | (uint32_t(index & 0xF) << 8) | gain));
}

// Мікрофон: спершу вбудований (фіксоване з'єднання), потім гніздо мікрофона, потім лінійний вхід.
void setup_input() {
    int best_pin = -1, best_score = 0;
    for (int nid = g_first; nid < g_first + g_count; ++nid) {
        Widget& w = g_w[nid];
        if (w.type != 4 || !(w.pincaps & (1u << 5))) continue;    // пін, що вміє приймати
        const uint32_t conn = w.config >> 30, dev = (w.config >> 20) & 0xF;
        if (conn == 1) continue;
        int score = 0;
        if (dev == 0xA) score = conn == 2 ? 30 : 20;               // мікрофон: вбудований / гніздо
        else if (dev == 0x8) score = 10;                            // лінійний вхід
        if (!w.config) score = 5;                                   // без конфігурації (QEMU)
        if (score > best_score) { best_score = score; best_pin = nid; }
    }
    if (best_pin < 0) return;
    int path[8], via[8], n = 0;
    for (int nid = g_first; nid < g_first + g_count && !n; ++nid)
        if (g_w[nid].type == 1) n = find_in_path(nid, best_pin, path, 0, via);
    if (!n) return;
    g_adc = path[0];
    for (int k = 0; k < n; ++k) {
        const int nid = path[k];
        Widget* w = widget(nid);
        verb12(nid, V_SET_POWER, 0);
        if (k + 1 < n) {
            if (w->nconn > 1 && (w->type == 1 || w->type == 3)) verb12(nid, V_SET_SEL, uint8_t(via[k]));
            if (w->type == 1 || w->type == 2 || w->type == 3) set_in_amp(nid, via[k], 0);
        }
        if (k > 0) unmute(nid, true, 0);
    }
    Widget* p = widget(best_pin);
    uint8_t ctl = 0x20;                                // вхід увімкнено
    const uint32_t vref = (p->pincaps >> 8) & 0xFF;
    if (vref & (1u << 4)) ctl |= 0x04;                 // живлення мікрофона 80%
    else if (vref & (1u << 1)) ctl |= 0x01;            // 50%
    verb12(best_pin, V_SET_PIN_CTL, ctl);
    set_in_amp(best_pin, 0, 20);                       // підсилення мікрофона +20 дБ
    verb4(g_adc, V_SET_FMT, kFormat);
    verb12(g_adc, V_SET_STREAM, 0x20);                 // потік 2
    const uint32_t dev = (p->config >> 20) & 0xF, conn = p->config >> 30;
    const char* name = dev == 0xA ? (conn == 2 ? "built-in mic" : "mic jack") : dev == 0x8 ? "line-in" : "input";
    int len = 0;
    for (const char* s = name; *s && len < 40; ++s) g_in_desc[len++] = *s;
    g_in_desc[len] = 0;
}

bool setup_codec() {
    // Корінь кодеку (вузол 0): серед підвузлів шукаємо аудіо-функцію (тип 1).
    g_codec_id = param(0, 0x00);
    const uint32_t root = param(0, P_NODES);
    const int fs = int((root >> 16) & 0xFF), fn = int(root & 0xFF);
    g_afg = -1;
    for (int i = fs; i < fs + fn; ++i) if ((param(i, P_FG_TYPE) & 0xFF) == 1) { g_afg = i; break; }
    if (g_afg < 0) { g_problem = "codec has no audio function"; return false; }
    verb12(g_afg, V_SET_POWER, 0);
    timer::sleep_ms(10);
    g_afg_out_amp = param(g_afg, P_OUT_AMP);
    g_afg_in_amp = param(g_afg, P_IN_AMP);
    const uint32_t sub = param(g_afg, P_NODES);
    g_first = int((sub >> 16) & 0xFF); g_count = int(sub & 0xFF);
    if (g_first + g_count > kMaxNodes) g_count = kMaxNodes - g_first;
    for (int nid = g_first; nid < g_first + g_count; ++nid) {
        Widget& w = g_w[nid];
        w.caps = param(nid, P_WCAPS);
        w.type = uint8_t((w.caps >> 20) & 0xF);
        if (w.type == 4) { w.pincaps = param(nid, P_PINCAPS); w.config = verb12(nid, V_GET_CONFIG, 0); }
        if (w.caps & (1u << 3)) { w.out_amp = param(nid, P_OUT_AMP); w.in_amp = param(nid, P_IN_AMP); }
        read_connections(nid, w);
        if (w.type <= 4) verb12(nid, V_SET_POWER, 0);
    }
    // Виходи: піни з виходом, підключені (не "немає з'єднання"), типу динамік / навушники / лінійний.
    for (int pass = 0; pass < 3; ++pass)
        for (int nid = g_first; nid < g_first + g_count; ++nid) {
            Widget& w = g_w[nid];
            if (w.type != 4 || !(w.pincaps & (1u << 4))) continue;   // пін, що вміє виводити
            const uint32_t conn = w.config >> 30, dev = (w.config >> 20) & 0xF;
            if (conn == 1) continue;                                  // фізично нікуди не веде
            const uint32_t want = pass == 0 ? 1 : pass == 1 ? 2 : 0;  // динамік, навушники, лінійний
            if (dev != want) continue;
            setup_output_pin(nid, pass == 0 ? "speaker" : pass == 1 ? "headphones" : "line-out");
        }
    if (!g_outputs) {                                 // конфігурації немає (як у QEMU) — будь-який вихідний пін
        for (int nid = g_first; nid < g_first + g_count; ++nid)
            if (g_w[nid].type == 4 && (g_w[nid].pincaps & (1u << 4))) setup_output_pin(nid, "out");
    }
    if (!g_ndacs) {                                   // зовсім без пінів (простий кодек) — просто DAC
        for (int nid = g_first; nid < g_first + g_count; ++nid)
            if (g_w[nid].type == 0 && g_ndacs < 8) { g_dacs[g_ndacs++] = nid; unmute(nid, true, 0); ++g_outputs; }
    }
    if (!g_ndacs) { g_problem = "no output found in the codec"; return false; }
    setup_input();
    for (int i = 0; i < g_ndacs; ++i) {
        verb4(g_dacs[i], V_SET_FMT, kFormat);
        verb12(g_dacs[i], V_SET_STREAM, 0x10);         // потік 1, канал 0
    }
    return true;
}

// ---------------- контролер ----------------
uint8_t g_bus, g_dev, g_fn;
bool setup_controller(uint8_t bus, uint8_t dev, uint8_t fn) {
    g_bus = bus; g_dev = dev; g_fn = fn;
    const uint32_t bar_lo = pci::read32(bus, dev, fn, 0x10);
    uint64_t bar = bar_lo & ~0xFull;
    if ((bar_lo & 0x6) == 0x4) bar |= uint64_t(pci::read32(bus, dev, fn, 0x14)) << 32;
    if (!bar) { g_problem = "controller has no registers"; return false; }
    pci::write32(bus, dev, fn, 0x04, pci::read32(bus, dev, fn, 0x04) | 0x06);   // пам'ять + bus master
    // TCSEL (0x44, біти 2:0) = 0 — як робить Linux для Intel: інакше на деяких чипах тріск.
    const uint32_t r44 = pci::read32(bus, dev, fn, 0x44);
    pci::write32(bus, dev, fn, 0x44, r44 & ~0x7u);
    for (uint64_t off = 0; off < 0x4000; off += 0x1000)
        vmm::map_page(kVirt + off, bar + off, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    g_mmio = reinterpret_cast<volatile uint8_t*>(kVirt);

    // Скинути контролер.
    wr8(CORBCTL, 0); wr8(RIRBCTL, 0);
    wr32(GCTL, rd32(GCTL) & ~1u);
    if (!wait_for([] { return !(rd32(GCTL) & 1); }, 100)) { g_problem = "controller reset failed"; return false; }
    timer::sleep_ms(1);
    wr32(GCTL, rd32(GCTL) | 1u);
    if (!wait_for([] { return (rd32(GCTL) & 1) != 0; }, 100)) { g_problem = "controller did not wake up"; return false; }
    timer::sleep_ms(2);                                // кодекам треба час, щоб заявити про себе
    wait_for([] { return rd16(STATESTS) != 0; }, 50);
    const uint16_t codecs = rd16(STATESTS);
    for (int i = 0; i < 15; ++i) if (codecs & (1u << i)) { g_codec = i; break; }
    if (g_codec < 0) { g_problem = "no codec answered"; return false; }
    wr32(INTCTL, 0);                                   // без переривань

    // CORB і RIRB — по сторінці.
    static uint64_t corb = 0, rirb = 0;              // після сну — ті самі сторінки
    if (!corb) corb = pmm::alloc_page_below(0x100000000ull);
    if (!rirb) rirb = pmm::alloc_page_below(0x100000000ull);
    if (!corb || !rirb) { g_problem = "out of memory"; return false; }
    g_corb = pmm::phys_to_virt<uint32_t>(corb); g_rirb = pmm::phys_to_virt<uint64_t>(rirb);
    for (int i = 0; i < 1024; ++i) g_corb[i] = 0;
    for (int i = 0; i < 512; ++i) g_rirb[i] = 0;
    const uint8_t cs = rd8(CORBSIZE), rs = rd8(RIRBSIZE);
    g_corb_n = (cs & 0x40) ? 256 : (cs & 0x20) ? 16 : 2;
    g_rirb_n = (rs & 0x40) ? 256 : (rs & 0x20) ? 16 : 2;
    wr8(CORBSIZE, uint8_t((cs & ~3) | (g_corb_n == 256 ? 2 : g_corb_n == 16 ? 1 : 0)));
    wr8(RIRBSIZE, uint8_t((rs & ~3) | (g_rirb_n == 256 ? 2 : g_rirb_n == 16 ? 1 : 0)));
    wr32(CORBLBASE, uint32_t(corb)); wr32(CORBUBASE, 0);
    wr32(RIRBLBASE, uint32_t(rirb)); wr32(RIRBUBASE, 0);
    wr16(CORBRP, 0x8000);                              // скинути вказівник читання
    wait_for([] { return (rd16(CORBRP) & 0x8000) != 0; }, 10);
    wr16(CORBRP, 0);
    wait_for([] { return (rd16(CORBRP) & 0x8000) == 0; }, 10);
    wr16(CORBWP, 0);
    wr16(RIRBWP, 0x8000);
    wr16(RINTCNT, 1);
    g_rirb_rp = 0;
    wr8(CORBCTL, 0x02);                                // запустити DMA команд
    wr8(RIRBCTL, 0x03);                                // і відповідей; біт 0 — прапорець "є відповідь" (без INTCTL
                                                       // переривання не йде, але QEMU без нього зупиняє RIRB)
    timer::sleep_ms(1);
    wr32(DPLBASE, 0); wr32(DPUBASE, 0);

    // Перший вихідний потік іде після вхідних.
    const uint16_t gcap = rd16(GCAP);
    const int iss = (gcap >> 8) & 0xF, oss = (gcap >> 12) & 0xF;
    if (!oss) { g_problem = "controller has no output streams"; return false; }
    g_sd = 0x80 + uint32_t(iss) * 0x20;
    g_isd = iss ? 0x80u : 0u;                          // перший вхідний потік (0 — немає)
    return true;
}

bool setup_stream() {
    // Скинути потік.
    wr8(g_sd + SD_CTL, 0);
    wait_for([] { return (rd8(g_sd + SD_CTL) & 2) == 0; }, 10);
    wr8(g_sd + SD_CTL, 1);
    wait_for([] { return (rd8(g_sd + SD_CTL) & 1) != 0; }, 10);
    wr8(g_sd + SD_CTL, 0);
    wait_for([] { return (rd8(g_sd + SD_CTL) & 1) == 0; }, 10);

    static uint64_t bdl = 0;
    const bool fresh = !bdl;
    if (!bdl) bdl = pmm::alloc_page_below(0x100000000ull);
    if (!bdl) { g_problem = "out of memory"; return false; }
    auto* e = pmm::phys_to_virt<uint32_t>(bdl);
    for (int i = 0; i < kPages; ++i) {
        const uint64_t pg = fresh ? pmm::alloc_page_below(0x100000000ull) : (uint64_t(e[i * 4 + 1]) << 32 | e[i * 4]);
        if (!pg) { g_problem = "out of memory"; return false; }
        g_ring_page[i] = pmm::phys_to_virt<uint8_t>(pg);
        for (int k = 0; k < 4096; ++k) g_ring_page[i][k] = 0;
        e[i * 4 + 0] = uint32_t(pg); e[i * 4 + 1] = uint32_t(pg >> 32);
        e[i * 4 + 2] = 4096; e[i * 4 + 3] = 0;          // без переривання
    }
    wr32(g_sd + SD_BDPL, uint32_t(bdl)); wr32(g_sd + SD_BDPU, 0);
    wr32(g_sd + SD_CBL, kRing);
    wr16(g_sd + SD_LVI, kPages - 1);
    wr16(g_sd + SD_FMT, kFormat);
    wr8(g_sd + SD_STS, 0x1C);                          // скинути прапорці
    wr8(g_sd + SD_CTL + 2, 0x10);                      // номер потоку 1 (біти 23:20)
    g_wpos = kAhead;                                   // спершу — тиша наперед
    wr8(g_sd + SD_CTL, 0x02);                          // RUN
    return true;
}

// Вхідний потік: таке саме кільце, але карта пише, а ми читаємо. Запускається, лише коли хтось записує.
bool setup_in_stream() {
    if (!g_isd || g_adc < 0) return false;
    wr8(g_isd + SD_CTL, 1);
    wait_for([] { return (rd8(g_isd + SD_CTL) & 1) != 0; }, 10);
    wr8(g_isd + SD_CTL, 0);
    wait_for([] { return (rd8(g_isd + SD_CTL) & 1) == 0; }, 10);
    static uint64_t bdl = 0;
    const bool fresh = !bdl;
    if (!bdl) bdl = pmm::alloc_page_below(0x100000000ull);
    if (!bdl) return false;
    auto* e = pmm::phys_to_virt<uint32_t>(bdl);
    for (int i = 0; i < kPages; ++i) {
        const uint64_t pg = fresh ? pmm::alloc_page_below(0x100000000ull) : (uint64_t(e[i * 4 + 1]) << 32 | e[i * 4]);
        if (!pg) return false;
        g_in_page[i] = pmm::phys_to_virt<uint8_t>(pg);
        e[i * 4 + 0] = uint32_t(pg); e[i * 4 + 1] = uint32_t(pg >> 32);
        e[i * 4 + 2] = 4096; e[i * 4 + 3] = 0;
    }
    wr32(g_isd + SD_BDPL, uint32_t(bdl)); wr32(g_isd + SD_BDPU, 0);
    wr32(g_isd + SD_CBL, kRing);
    wr16(g_isd + SD_LVI, kPages - 1);
    wr16(g_isd + SD_FMT, kFormat);
    wr8(g_isd + SD_STS, 0x1C);
    wr8(g_isd + SD_CTL + 2, 0x20);                     // номер потоку 2
    if (!g_rq) g_rq = new uint8_t[kRecQueue];
    return true;
}
bool g_in_ready;

void rec_start() {
    g_rq_head = g_rq_len = 0;
    g_rpos = rd32(g_isd + SD_LPIB) % kRing;
    wr8(g_isd + SD_CTL, 0x02);                         // RUN (кільце продовжує з того місця, де стало)
    g_rec = true;
}
void rec_stop() {
    wr8(g_isd + SD_CTL, 0);
    g_rec = false;
}

// Забрати записане з кільця в чергу (старе витісняється, якщо програма не встигає).
void rec_pull() {
    const uint32_t lpib = rd32(g_isd + SD_LPIB) % kRing;
    uint32_t avail = (lpib + kRing - g_rpos) % kRing;
    avail &= ~3u;
    while (avail) {
        const uint32_t pg = (g_rpos / 4096) % kPages, off = g_rpos % 4096;
        uint32_t k = 4096 - off; if (k > avail) k = avail;
        IrqGuard guard;
        for (uint32_t i = 0; i < k; ++i) {
            if (g_rq_len == kRecQueue) { g_rq_head = (g_rq_head + 1) % kRecQueue; --g_rq_len; }
            g_rq[(g_rq_head + g_rq_len) % kRecQueue] = g_in_page[pg][off + i];
            ++g_rq_len;
        }
        g_rpos = (g_rpos + k) % kRing;
        avail -= k;
    }
}

// ---------------- потік, що доливає звук ----------------
void put_ring(uint32_t pos, const uint8_t* src, uint32_t n) {
    while (n) {
        const uint32_t pg = (pos / 4096) % kPages, off = pos % 4096;
        uint32_t k = 4096 - off; if (k > n) k = n;
        uint8_t* d = g_ring_page[pg] + off;
        if (src) for (uint32_t i = 0; i < k; ++i) d[i] = src[i]; else for (uint32_t i = 0; i < k; ++i) d[i] = 0;
        pos = (pos + k) % kRing; n -= k; if (src) src += k;
    }
}

void sound_thread(void*) {
    uint8_t chunk[2048];
    for (;;) {
        const uint32_t lpib = rd32(g_sd + SD_LPIB) % kRing;
        uint32_t ahead = (g_wpos + kRing - lpib) % kRing;
        while (ahead < kAhead) {
            uint32_t n = sizeof chunk;
            uint32_t got = 0;
            {
                IrqGuard guard;
                if (g_q_len) {
                    got = g_q_len < n ? g_q_len : n;
                    got &= ~3u;
                    for (uint32_t i = 0; i < got; ++i) chunk[i] = g_queue[(g_q_head + i) % kQueue];
                    g_q_head = (g_q_head + got) % kQueue;
                    g_q_len -= got;
                }
            }
            if (got) {
                // гучність: квадрат (так чується рівніше), ціле множення
                const int32_t vol = g_muted ? 0 : g_volume * g_volume;   // 0..10000
                auto* s = reinterpret_cast<int16_t*>(chunk);
                for (uint32_t i = 0; i < got / 2; ++i) s[i] = int16_t(int32_t(s[i]) * vol / 10000);
                put_ring(g_wpos, chunk, got);
                g_wpos = (g_wpos + got) % kRing;
                ahead += got;
            } else {
                // нічого грати — лише тиша, і не надто наперед
                const uint32_t k = kAhead - ahead < n ? kAhead - ahead : n;
                put_ring(g_wpos, nullptr, k);
                g_wpos = (g_wpos + k) % kRing;
                ahead += k;
            }
        }
        if (g_rec) {
            rec_pull();
            if (timer::ticks() - g_rec_seen > uint64_t(timer::kHz) * 2) rec_stop();   // ніхто не читає — вимкнути мікрофон
        }
        sched::sleep_ms(10);
    }
}

void init_thread(void*) {
    for (uint16_t bus = 0; bus < 256 && !g_controller; ++bus)
        for (uint8_t dev = 0; dev < 32 && !g_controller; ++dev)
            for (uint8_t fn = 0; fn < 8; ++fn) {
                const uint32_t id = pci::read32(uint8_t(bus), dev, fn, 0);
                if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                const uint32_t cls = pci::read32(uint8_t(bus), dev, fn, 0x08) >> 8;
                if ((cls >> 8) != 0x0403) continue;    // мультимедіа / аудіо HDA
                g_controller = true;
                g_pci_id = id;
                if (!setup_controller(uint8_t(bus), dev, fn)) break;
                if (!setup_codec()) break;
                g_queue = new uint8_t[kQueue];
                if (!setup_stream()) break;
                g_in_ready = setup_in_stream();
                g_problem = nullptr;
                g_ready = true;
                break;
            }
    if (!g_controller) g_problem = "no HD Audio controller";
    if (g_ready) sound_thread(nullptr);
}

int16_t sine64(int i) {                                // синус, 64 кроки на період
    static const int16_t t[16] = {0, 3212, 6393, 9512, 12539, 15446, 18204, 20787, 23170, 25329, 27245, 28898, 30273, 31356, 32137, 32609};
    i &= 63;
    const int q = i / 16, k = i % 16;
    switch (q) {
        case 0: return t[k];
        case 1: return k ? t[16 - k] : 32767;
        case 2: return int16_t(-t[k]);
        default: return int16_t(k ? -t[16 - k] : -32767);
    }
}

} // namespace

void start() { sched::spawn("sound", init_thread, nullptr, false); }

void resume() {
    if (!g_ready) return;
    g_rec = false;
    g_outputs = 0; g_ndacs = 0; g_out_desc[0] = 0; g_in_desc[0] = 0; g_adc = -1;
    if (!setup_controller(g_bus, g_dev, g_fn) || !setup_codec() || !setup_stream()) { g_ready = false; return; }
    g_in_ready = setup_in_stream();
}
bool ready() { return g_ready; }
int volume() { return g_volume; }
void set_volume(int v) { g_volume = v < 0 ? 0 : v > 100 ? 100 : v; g_muted = false; }
bool muted() { return g_muted; }
void set_muted(bool m) { g_muted = m; }

int64_t write(const void* data, uint64_t len, uint32_t owner) {
    if (!g_ready) return -1;
    const uint64_t now = timer::ticks();
    {
        IrqGuard guard;
        if (g_owner && g_owner != owner && now - g_owner_seen < uint64_t(timer::kHz) / 2 && g_q_len) return -7;   // грає інша програма
        g_owner = owner; g_owner_seen = now;
    }
    len &= ~3ull;
    const uint8_t* src = static_cast<const uint8_t*>(data);
    uint64_t done = 0;
    while (done < len) {
        uint32_t free_space;
        { IrqGuard guard; free_space = kQueue - g_q_len; }
        if (free_space < 4) { sched::sleep_ms(10); continue; }
        uint64_t k = len - done; if (k > free_space) k = free_space;
        if (k > 16384) k = 16384;                       // переривання вимкнені недовго
        k &= ~3ull;
        {
            IrqGuard guard;
            const uint32_t tail = (g_q_head + g_q_len) % kQueue;
            for (uint64_t i = 0; i < k; ++i) g_queue[(tail + i) % kQueue] = src[done + i];
            g_q_len += uint32_t(k);
            g_owner_seen = timer::ticks();
        }
        done += k;
    }
    return int64_t(done);
}

int64_t read(void* data, uint64_t len, uint32_t owner, bool wait) {
    if (!g_ready || !g_in_ready) return -1;
    {
        IrqGuard guard;
        if (g_rec && g_rec_owner != owner && timer::ticks() - g_rec_seen < uint64_t(timer::kHz)) return -7;
        g_rec_owner = owner;
        g_rec_seen = timer::ticks();
    }
    if (!g_rec) rec_start();
    len &= ~3ull;
    if (len > kRecQueue / 2) len = kRecQueue / 2;
    const bool blocking = wait;
    for (int wait = 0; wait < 100; ++wait) {          // до секунди чекати, поки щось запишеться
        {
            IrqGuard guard;
            if (g_rq_len >= len || (g_rq_len && (wait > 5 || !blocking))) {
                uint32_t k = g_rq_len < len ? g_rq_len : uint32_t(len);
                k &= ~3u;
                auto* d = static_cast<uint8_t*>(data);
                for (uint32_t i = 0; i < k; ++i) d[i] = g_rq[(g_rq_head + i) % kRecQueue];
                g_rq_head = (g_rq_head + k) % kRecQueue;
                g_rq_len -= k;
                g_rec_seen = timer::ticks();
                return k;
            }
        }
        if (!blocking) return 0;                       // без очікування: нічого нового
        sched::sleep_ms(10);
    }
    return 0;
}

void stop_recording(uint32_t owner) { if (g_rec && g_rec_owner == owner) rec_stop(); }
bool can_record() { return g_ready && g_in_ready; }

void beep(int hz, int ms) {
    if (!g_ready || hz <= 0 || ms <= 0) return;
    // фаза в 1/65536 кроку таблиці
    const uint32_t step = uint32_t((uint64_t(hz) * 64 * 65536) / 48000);
    const int total = 48 * ms;
    int16_t buf[512];
    uint32_t phase = 0;
    int made = 0;
    while (made < total) {
        int n = 0;
        while (n < 512 && made < total) {
            int16_t v = int16_t(sine64(int(phase >> 16)) / 3);
            const int edge = 480;                      // плавно на початку й у кінці, без клацань
            if (made < edge) v = int16_t(v * made / edge);
            if (total - made < edge) v = int16_t(v * (total - made) / edge);
            buf[n++] = v; buf[n++] = v;
            phase += step; ++made;
        }
        write(buf, uint64_t(n) * 2, 0xFFFFFFFFu);
    }
}

Info info() {
    Info i{};
    i.controller = g_controller;
    i.ready = g_ready;
    i.pci_id = g_pci_id;
    i.codec_id = g_codec_id;
    i.outputs = g_outputs;
    for (int k = 0; k < 95 && g_out_desc[k]; ++k) i.out_desc[k] = g_out_desc[k];
    for (int k = 0; k < 47 && g_in_desc[k]; ++k) i.in_desc[k] = g_in_desc[k];
    i.can_record = g_in_ready;
    i.problem = g_problem;
    return i;
}

} // namespace hda
