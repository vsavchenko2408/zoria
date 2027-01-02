#include "version.hpp"
#include "apps.hpp"
#include "gm45.hpp"
#include "sysinfo.hpp"
#include "keyboard.hpp"
#include "smp.hpp"
#include "perms.hpp"
#include "capture.hpp"
#include "cpufreq.hpp"
#include "power.hpp"
#include "console.hpp"
#include "rtc.hpp"
#include "timer.hpp"
#include "pmm.hpp"
#include "heap.hpp"
#include "scheduler.hpp"
#include "lock.hpp"
#include "acpi.hpp"
#include "shell.hpp"
#include "vfs.hpp"
#include "net.hpp"
#include "rtc.hpp"
#include "usbmsd.hpp"
#include "wifi.hpp"
#include "hda.hpp"
#include "sdhci.hpp"
#include "suspend.hpp"
#include "installer.hpp"
#include "process.hpp"
#include "vmm.hpp"
#include "net.hpp"

namespace apps {
namespace {
bool g_lid_sleep = false;            // засинати, коли закривають кришку (вмикається командою lid on)
void request_sleep();
bool save_autostart();
void desktop_save();
void net_watch();
int bootmenu_state();
bool bootmenu_busy();
const char* bootmenu_msg();
void bootmenu_set(bool hidden);
int startup_count();
const char* startup_cmd(int i);
void startup_remove(int i);
void startup_add_form();
}
}

namespace apps {

namespace {

// Маленький рядок фіксованої довжини для форматування тексту без libc.
class Text {
public:
    Text& operator<<(const char* s) { while (*s && len_ < kMax) buf_[len_++] = *s++; buf_[len_] = 0; return *this; }
    Text& operator<<(uint64_t v) {
        char tmp[21]; int n = 0;
        do { tmp[n++] = char('0' + v % 10); v /= 10; } while (v);
        while (n && len_ < kMax) buf_[len_++] = tmp[--n];
        buf_[len_] = 0;
        return *this;
    }
    Text& two(unsigned v) { const char d[3] = {char('0' + v / 10 % 10), char('0' + v % 10), 0}; return *this << d; }
    const char* c_str() const { return buf_; }
private:
    static constexpr int kMax = 63;
    char buf_[kMax + 1] = {};
    int len_ = 0;
};

constexpr int kMaxTerminals = 8;
TerminalWindow* g_terminals[kMaxTerminals] = {};
int g_terminal_serial = 0;
Framebuffer g_log_surface;   // куди пише системний журнал, коли є робочий стіл (не видно)

// Закриття терміналу — поза перериваннями (зупинити оболонку, звільнити пам'ять).
void close_pending_terminals() {
    for (auto*& t : g_terminals) {
        if (!t || !t->closing) continue;
        TerminalWindow* w = t;
        t = nullptr;
        shell::close(w);
        gui::desktop.remove(w);
        delete w;
    }
}
SysMonWindow* g_sysmon = nullptr;

} // namespace

// ---- Термінал -------------------------------------------------------------------
TerminalWindow::TerminalWindow(int64_t x, int64_t y, int64_t w, int64_t h)
    : Window("Terminal", x, y, w, h, true), con_(new Console) {
    con_->init(&content(), 0, 2);
    con_->enable_history();
    con_->flush_hook = [] { gui::desktop.update(); };
    set_resizable(320, 160);
}

TerminalWindow::~TerminalWindow() { delete con_; }

bool TerminalWindow::take_dirty(gui::Rect& r) {
    uint64_t x, y, w, h;
    if (!con_->take_dirty(x, y, w, h)) return false;
    r = {int64_t(x), int64_t(y), int64_t(w), int64_t(h)};
    return true;
}

bool TerminalWindow::on_close() {
    closing = true;
    gui::desktop.defer(close_pending_terminals);
    return true;
}

void close_terminal(void* window) {       // команда exit: закрити вікно, як хрестиком
    IrqGuard guard;
    for (auto* t : g_terminals)
        if (t == window && !t->closing) { t->closing = true; gui::desktop.defer(close_pending_terminals); }
}

void sleep_now() { request_sleep(); }
bool lid_sleep() { return g_lid_sleep; }
void set_lid_sleep(bool on) { g_lid_sleep = on; save_autostart(); }

Console* first_terminal_console() {
    for (int i = 0; i < kMaxTerminals; ++i) if (g_terminals[i]) return g_terminals[i]->con();
    return nullptr;
}

void open_terminal() {
    int slot = -1;
    for (int i = 0; i < kMaxTerminals; ++i) if (!g_terminals[i]) { slot = i; break; }
    if (slot < 0) return;   // і так забагато
    const gui::Rect area = gui::desktop.screen_rect();
    const int64_t w = area.w - 360 < 912 ? area.w - 360 : 912;
    const int64_t h = area.h - 110 < 640 ? area.h - 110 : 640;
    const int64_t off = 32 * (g_terminal_serial++ % 5);
    auto* t = new TerminalWindow(16 + off, area.y + 16 + off, w, h);
    g_terminals[slot] = t;
    gui::desktop.add(t);
    shell::open(t->con(), t);
}

// ---- Системний монітор ------------------------------------------------------------
SysMonWindow::SysMonWindow(int64_t x, int64_t y) : Window("System monitor", x, y, kW, kH, true) {
    set_resizable(460, 360);
    redraw();
}

namespace {
struct MonRow { uint32_t id; char name[24]; int cpu; uint64_t mem_kb; uint64_t secs; const char* state; bool critical; bool has_window; };
MonRow g_mon[64];
int g_mon_count = 0;
constexpr int64_t kMonListY = 196, kMonRowH = 24;
int64_t g_mon_btn_y = SysMonWindow::kH - 42;

int cmp_names(const char* a, const char* b) { while (*a && *a == *b) { ++a; ++b; } return int(uint8_t(*a)) - int(uint8_t(*b)); }

void mon_sort(int key, bool desc) {
    for (int i = 1; i < g_mon_count; ++i) {
        MonRow t = g_mon[i];
        int j = i - 1;
        auto before = [&](const MonRow& a, const MonRow& b) {   // a має йти раніше за b?
            int64_t d = key == 0 ? -cmp_names(a.name, b.name) : key == 1 ? int64_t(a.cpu) - b.cpu
                      : key == 2 ? int64_t(a.mem_kb) - int64_t(b.mem_kb) : int64_t(b.id) - int64_t(a.id);
            if (d == 0) return a.id < b.id;
            return desc ? d > 0 : d < 0;
        };
        while (j >= 0 && before(t, g_mon[j])) { g_mon[j + 1] = g_mon[j]; --j; }
        g_mon[j + 1] = t;
    }
}

void mon_collect(int tab) {
    IrqGuard g;
    g_mon_count = 0;
    for (int i = 0; i < sched::count() && g_mon_count < 64; ++i) {
        const sched::Thread* th = sched::at(i);
        if (th->state == sched::State::Dead) continue;
        auto* p = static_cast<proc::Process*>(th->process);
        if (tab == 0 && !p) continue;                    // "Programs": лише програми
        MonRow& r = g_mon[g_mon_count++];
        r.id = th->id;
        const char* nm = p ? p->name : th->name;
        int k = 0; for (; nm[k] && k < 23; ++k) r.name[k] = nm[k]; r.name[k] = 0;
        r.cpu = int(th->ticks_last_window * 100 / timer::kHz);
        if (r.cpu > 100) r.cpu = 100;
        r.mem_kb = p ? vmm::user_pages(p->space) * 4 : 0;   // сторінки програми по 4 КБ
        r.secs = th->ticks_used / timer::kHz;
        r.state = th->state == sched::State::Running ? "running" : th->state == sched::State::Ready ? "ready" : "waiting";
        r.critical = th->critical;
        r.has_window = p && p->window;
    }
}

// Закрити програму "чемно": її вікну — те саме, що натиснути хрестик.
bool mon_close(uint32_t id) {
    IrqGuard g;
    for (int i = 0; i < sched::count(); ++i) {
        const sched::Thread* th = sched::at(i);
        if (th->id != id) continue;
        auto* p = static_cast<proc::Process*>(th->process);
        if (!p || !p->window) return false;
        static_cast<gui::Window*>(p->window)->on_close();
        return true;
    }
    return false;
}
}

void SysMonWindow::redraw() {
    Framebuffer& c = content();
    const int64_t kW = int64_t(c.width()), kH = int64_t(c.height());
    const int64_t kMonBtnY = kH - 42;
    g_mon_btn_y = kMonBtnY;
    const Color bg{22, 24, 38}, label{150, 160, 190}, value{255, 255, 255}, hot{255, 140, 60};
    c.fill(bg);

    // Зведення: дві колонки.
    const auto t = rtc::local_now();
    Text time;
    time.two(t.hour) << ":"; time.two(t.minute) << ":"; time.two(t.second);
    c.draw_text(16, 12, time.c_str(), {255, 190, 80}, 3);
    const uint64_t s = timer::ticks() / timer::kHz;
    Text up; up << "up " << s / 3600 << "h " << s / 60 % 60 << "m";
    c.draw_text(230, 22, up.c_str(), label, 2);

    const uint64_t used = pmm::used_pages() * pmm::kPageSize / (1024 * 1024);
    const uint64_t total = pmm::total_pages() * pmm::kPageSize / (1024 * 1024);
    Text ram; ram << "Memory " << used << " / " << total << " MB";
    c.draw_text(16, 52, ram.c_str(), value, 2);
    c.fill_rect(16, 74, kW - 32, 8, {50, 54, 76});
    const uint64_t bar = total ? uint64_t(kW - 32) * used / total : 0;
    c.fill_rect(16, 74, bar ? bar : 1, 8, {90, 220, 120});

    const int busy = 100 - int(sched::idle_percent());
    Text cpu; cpu << "Processor " << uint64_t(busy) << "%";
    if (smp::count() > 1) cpu << "   core 2: " << smp::busy_percent(1) << "%";
    const uint32_t mhz = cpufreq::current_mhz();
    if (mhz) cpu << "   " << uint64_t(mhz) << " MHz";
    c.draw_text(16, 94, cpu.c_str(), value, 2);
    c.fill_rect(16, 116, kW - 32, 8, {50, 54, 76});
    c.fill_rect(16, 116, uint64_t(kW - 32) * uint64_t(busy < 0 ? 0 : busy) / 100 + 1, 8, {255, 170, 70});

    acpi::Battery b;
    Text bat;
    if (acpi::battery(b)) {
        bat << "Battery " << uint64_t(b.percent) << "% " << (b.charging ? "charging" : b.on_ac ? "on AC" : "");
        if (b.minutes_left) bat << " " << uint64_t(b.minutes_left / 60) << "h" << uint64_t(b.minutes_left % 60) << "m left";
    } else bat << (acpi::ready() ? "No battery" : "ACPI...");
    c.draw_text(16, 136, bat.c_str(), {150, 230, 160}, 2);

    // Вкладки.
    mon_collect(tab_);
    mon_sort(sort_, desc_);
    const char* tabs[2] = {"Programs", "All threads"};
    for (int k = 0; k < 2; ++k) {
        const int64_t x = 16 + k * 200;
        c.fill_rect(x, 162, 194, 28, k == tab_ ? hot : Color{60, 56, 86});
        c.draw_text(x + 12, 168, tabs[k], value, 2);
    }
    // Заголовки стовпців.
    // Заголовки: клік — сортувати (ще раз — у зворотному порядку).
    const int64_t cx[4] = {24, kW - 310, kW - 260, kW - 196};
    const char* names[4] = {"Name", "ID", "CPU", "Memory"};
    const int keys[4] = {0, 3, 1, 2};
    for (int k = 0; k < 4; ++k) {
        const bool on = sort_ == keys[k];
        Text h; h << names[k] << (on ? (desc_ ? " v" : " ^") : "");
        c.draw_text(uint64_t(cx[k]), kMonListY + 2, h.c_str(), on ? hot : label, 1);
    }
    c.draw_text(uint64_t(kW - 100), kMonListY + 2, "State", label, 1);
    const int rows = int((kMonBtnY - 8 - kMonListY - 16) / kMonRowH);
    if (top_ > g_mon_count - rows) top_ = g_mon_count - rows;
    if (top_ < 0) top_ = 0;
    bool sel_found = false;
    for (int v = 0; v < rows && top_ + v < g_mon_count; ++v) {
        const MonRow& r = g_mon[top_ + v];
        const int64_t y = kMonListY + 16 + v * kMonRowH;
        const bool sel = r.id == selected_;
        if (sel) { c.fill_rect(12, y, kW - 24, kMonRowH - 2, hot); sel_found = true; }
        else if (v & 1) c.fill_rect(12, y, kW - 24, kMonRowH - 2, {28, 30, 46});
        c.draw_text(24, y + 4, r.name, value, 2);
        Text id; id << uint64_t(r.id); c.draw_text(uint64_t(cx[1]), y + 8, id.c_str(), value, 1);
        Text cp; cp << uint64_t(r.cpu) << "%"; c.draw_text(uint64_t(cx[2]), y + 8, cp.c_str(), value, 1);
        Text m;
        if (!r.mem_kb) m << "-";
        else if (r.mem_kb < 10240) m << r.mem_kb << " KB";
        else m << r.mem_kb / 1024 << " MB";
        c.draw_text(uint64_t(cx[3]), y + 8, m.c_str(), value, 1);
        c.draw_text(uint64_t(kW - 100), y + 8, r.critical ? "system" : r.state, sel ? value : label, 1);
    }
    if (!g_mon_count) c.draw_text(24, kMonListY + 24, tab_ == 0 ? "No programs are running." : "No threads.", label, 2);
    if (!sel_found) {                                    // вибраний зник — дивимось, чи він узагалі є
        bool exists = false;
        for (int i = 0; i < g_mon_count; ++i) if (g_mon[i].id == selected_) exists = true;
        if (!exists) selected_ = 0;
    }

    // Кнопки.
    const MonRow* sel = nullptr;
    for (int i = 0; i < g_mon_count; ++i) if (g_mon[i].id == selected_) sel = &g_mon[i];
    const bool can_close = sel && sel->has_window, can_kill = sel && !sel->critical;
    c.fill_rect(16, kMonBtnY, 120, 30, can_close ? Color{70, 64, 96} : Color{40, 38, 56});
    c.draw_text(46, kMonBtnY + 7, "Close", can_close ? value : label, 2);
    c.fill_rect(144, kMonBtnY, 150, 30, can_kill ? Color{200, 70, 60} : Color{40, 38, 56});
    c.draw_text(156, kMonBtnY + 7, tab_ == 0 ? "End task" : "Stop", can_kill ? value : label, 2);
    if (message_[0]) c.draw_text(306, kMonBtnY + 11, message_, label, 1);
    else c.draw_text(306, kMonBtnY + 11, "Click a column title to sort", label, 1);
    mark_dirty({0, 0, kW, kH});
}

void SysMonWindow::on_second() {
    net_watch();                                 // своя IP/DNS для мережі, до якої щойно підключились
    if (!visible) return;
    redraw();
}

void SysMonWindow::on_wheel(int steps, int64_t, int64_t) { top_ -= steps * 2; redraw(); }

void SysMonWindow::on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) {
    if (kind != MouseDown) return;
    const int64_t kW = int64_t(content().width()), kMonBtnY = g_mon_btn_y;
    if (y >= kMonListY - 8 && y < kMonListY + 16) {       // заголовок стовпця — сортування
        const int64_t cx[5] = {24, kW - 310, kW - 260, kW - 196, kW - 100};
        const int keys[4] = {0, 3, 1, 2};
        for (int k = 0; k < 4; ++k)
            if (x >= cx[k] - 8 && x < cx[k + 1] - 8) {
                if (sort_ == keys[k]) desc_ = !desc_;
                else { sort_ = keys[k]; desc_ = keys[k] != 0; }
                redraw();
            }
        return;
    }
    if (y >= 162 && y < 190) {
        const int k = int((x - 16) / 200);
        if (k >= 0 && k < 2 && k != tab_) { tab_ = k; top_ = 0; selected_ = 0; message_[0] = 0; redraw(); }
        return;
    }
    if (y >= kMonBtnY && y < kMonBtnY + 30) {
        const MonRow* sel = nullptr;
        for (int i = 0; i < g_mon_count; ++i) if (g_mon[i].id == selected_) sel = &g_mon[i];
        if (!sel) return;
        const char* msg = message_;
        if (x >= 16 && x < 136 && sel->has_window) msg = mon_close(sel->id) ? "Asked it to close." : "It has no window.";
        else if (x >= 144 && x < 294 && !sel->critical) msg = sched::kill(sel->id) ? "Stopped." : "Could not stop it.";
        int k = 0; for (; msg[k] && k < 63; ++k) message_[k] = msg[k]; message_[k] = 0;
        redraw();
        return;
    }
    if (y >= kMonListY + 16 && y < kMonBtnY - 8) {       // рядок
        const int v = top_ + int((y - kMonListY - 16) / kMonRowH);
        if (v < g_mon_count) { selected_ = g_mon[v].id; message_[0] = 0; redraw(); }
    }
}

bool SysMonWindow::take_dirty(gui::Rect& r) {
    if (!dirty_) return false;
    dirty_ = false;
    r = dirty_rect_;
    return true;
}

// ---- Автозапуск ------------------------------------------------------------------------
// Що відкривати після старту. Зберігається в /hdXpY/zoria/autostart (по назві на рядок).
namespace {

struct AutoItem { const char* key; const char* label; bool on; };
AutoItem g_auto[] = {
    {"monitor", "Monitor", true},
    {"terminal", "Terminal", false},
    {"files", "Files", false},
    {"paint", "Paint", false},
    {"calc", "Calc", false},
};
constexpr int kAutoCount = int(sizeof(g_auto) / sizeof(g_auto[0]));
char g_config_dir[32] = "";
int g_scale = 100;            // масштаб інтерфейсу, %   // перший диск, куди можна писати ("/hd0p2/zoria")

void find_config_dir();
} // namespace
const char* config_dir() { if (!g_config_dir[0]) find_config_dir(); return g_config_dir; }
namespace {
void find_config_dir() {
    for (int i = 0; i < vfs::mount_count(); ++i) {
        const char* m = vfs::mount_name(i);
        if (m[0] != 'h' || m[1] != 'd') continue;
        char root[24] = "/";
        int n = 1;
        for (int k = 0; m[k] && n < 22; ++k) root[n++] = m[k];
        root[n] = 0;
        if (!vfs::writable(root)) continue;
        const char* sub = "/zoria";
        for (int k = 0; sub[k] && n < 31; ++k) root[n++] = sub[k];
        root[n] = 0;
        for (int k = 0; k <= n; ++k) g_config_dir[k] = root[k];
        return;
    }
}

void config_path(char out[64]) {
    int n = 0;
    for (; g_config_dir[n]; ++n) out[n] = g_config_dir[n];
    const char* f = "/autostart";
    for (int k = 0; f[k]; ++k) out[n++] = f[k];
    out[n] = 0;
}

bool same(const char* a, const char* b, int len) {
    for (int i = 0; i < len; ++i) if (a[i] != b[i]) return false;
    return b[len] == 0;
}

void load_autostart() {
    find_config_dir();
    if (!g_config_dir[0]) return;
    char path[64];
    config_path(path);
    char buf[256];
    const int64_t n = vfs::read(path, 0, buf, sizeof(buf) - 1);
    if (n < 0) return;                  // файлу ще немає — лишаємо типові налаштування
    buf[n] = 0;
    for (auto& it : g_auto) it.on = false;
    for (int64_t i = 0; i < n;) {
        int64_t j = i;
        while (j < n && buf[j] != '\n' && buf[j] != '\r') ++j;
        for (auto& it : g_auto) if (same(buf + i, it.key, int(j - i))) it.on = true;
        if (j - i >= 4 && buf[i] == 't' && buf[i + 1] == 'z' && buf[i + 2] == '=') {       // tz=+60 (хвилини)
            int64_t k = i + 3;
            const bool neg = buf[k] == '-';
            if (buf[k] == '-' || buf[k] == '+') ++k;
            int v = 0;
            for (; k < j && buf[k] >= '0' && buf[k] <= '9'; ++k) v = v * 10 + (buf[k] - '0');
            rtc::set_zone(neg ? -v : v, rtc::zone_dst());
        }
        if (j - i == 5 && buf[i] == 'd' && buf[i + 1] == 's' && buf[i + 2] == 't' && buf[i + 3] == '=')
            rtc::set_zone(rtc::zone_offset_min(), buf[i + 4] == '1');
        if (j - i == 10 && buf[i] == 'l' && buf[i + 1] == 'i' && buf[i + 2] == 'd' && buf[i + 8] == '=')     // lidsleep=1
            g_lid_sleep = buf[i + 9] == '1';
        if (j - i >= 5 && buf[i] == 'v' && buf[i + 1] == 'o' && buf[i + 2] == 'l' && buf[i + 3] == '=') {   // vol=NN
            int v = 0;
            for (int64_t k = i + 4; k < j && buf[k] >= '0' && buf[k] <= '9'; ++k) v = v * 10 + (buf[k] - '0');
            hda::set_volume(v);
        }
        if (j - i >= 7 && buf[i] == 's' && buf[i + 1] == 'c' && buf[i + 5] == '=') {   // scale=NN
            int v = 0;
            for (int64_t k = i + 6; k < j && buf[k] >= '0' && buf[k] <= '9'; ++k) v = v * 10 + (buf[k] - '0');
            g_scale = v;
        }
        i = j + 1;
    }
}

bool save_autostart() {
    if (!g_config_dir[0]) return false;
    vfs::mkdir(g_config_dir);           // якщо вже є — нічого страшного
    char path[64], text[192];
    config_path(path);
    int n = 0;
    for (const auto& it : g_auto) {
        if (!it.on) continue;
        for (int k = 0; it.key[k]; ++k) text[n++] = it.key[k];
        text[n++] = '\n';
    }
    if (g_scale != 100) {
        const char* k = g_scale == 75 ? "scale=75\n" : "scale=125\n";
        for (; *k; ++k) text[n++] = *k;
    }
    {   // часовий пояс
        Text t;
        const int off = rtc::zone_offset_min();
        t << "tz=" << (off < 0 ? "-" : "+") << uint64_t(off < 0 ? -off : off) << "\ndst=" << (rtc::zone_dst() ? "1" : "0") << "\n"
          << "vol=" << uint64_t(hda::volume()) << "\n" << "lidsleep=" << (g_lid_sleep ? "1" : "0") << "\n";
        for (const char* k = t.c_str(); *k; ++k) text[n++] = *k;
    }
    vfs::Entry e;
    if (!vfs::stat(path, e)) { if (!vfs::create(path)) return false; }
    else vfs::truncate(path);
    return n == 0 || vfs::write(path, 0, text, uint64_t(n)) == n;
}

} // namespace

// ---- Налаштування --------------------------------------------------------------------
namespace {

// Полотно сторінки: малює зі зсувом (прокрутка) і запам'ятовує, скільки місця насправді треба вмісту.
class Canvas {
public:
    Canvas(Framebuffer& fb, int64_t dy) : fb_(fb), dy_(dy) {}
    void fill_rect(int64_t x, int64_t y, int64_t w, int64_t h, Color c) {
        y += dy_;
        if (x < 0) { w += x; x = 0; }
        if (y < 0) { h += y; y = 0; }
        if (w > 0 && h > 0) fb_.fill_rect(uint64_t(x), uint64_t(y), uint64_t(w), uint64_t(h), c);
    }
    void draw_text(int64_t x, int64_t y, const char* s, Color c, unsigned scale) {
        int64_t n = 0;
        while (s[n]) ++n;
        need(x + n * 8 * int64_t(scale), y + 8 * int64_t(scale));
        if (y + dy_ > -8 * int64_t(scale)) fb_.draw_text(uint64_t(x), uint64_t(y + dy_), s, c, scale);   // від'ємні рядки відсікає fill_rect
    }
    // Текст, що переноситься по словах на ширині maxw. Повертає висоту.
    int64_t draw_wrapped(int64_t x, int64_t y, int64_t maxw, const char* s, Color c) {
        const int64_t cols = maxw >= 64 ? maxw / 8 : 8;
        int64_t h = 0;
        while (*s) {
            int64_t n = 0, cut = 0;
            while (s[n] && n < cols) { if (s[n] == ' ') cut = n; ++n; }
            if (s[n] && s[n] != ' ' && cut) n = cut;
            char line[128];
            int64_t k = 0;
            for (; k < n && k < 127; ++k) line[k] = s[k];
            line[k] = 0;
            draw_text(x, y + h, line, c, 1);
            h += 12;
            s += n;
            while (*s == ' ') ++s;
        }
        return h;
    }
    void need(int64_t x, int64_t y) { if (x > max_x) max_x = x; if (y > max_y) max_y = y; }
    int64_t max_x = 0, max_y = 0;
    int64_t dy() const { return dy_; }
private:
    Framebuffer& fb_;
    int64_t dy_;
};

class SettingsWindow : public gui::Window {
public:
    static constexpr int64_t kW = 660, kH = 480, kSideW = 192;
    enum Page { PDisplay, PScreens, PPower, PSound, PNetwork, PKeyboard, PStartup, PAbout, kPages };
    SettingsWindow(int64_t x, int64_t y) : Window("Settings", x, y, kW, kH, true) { set_resizable(420, 260); refresh(); }
    void on_resized() override { if (!fitting) user_sized_ = true; refresh(); }
    void on_wheel(int steps, int64_t, int64_t) override { scroll_ -= steps * 40; refresh(); }

    void refresh();
    void open_page(int p) { page_ = p; scroll_ = 0; user_sized_ = false; refresh(); }
    void on_second() override { if (visible) refresh(); }
    bool take_dirty(gui::Rect& r) override {
        if (!dirty_) return false;
        dirty_ = false;
        r = dirty_rect_;
        return true;
    }
    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) override;

private:
    struct Button { int64_t x, y, w, h; gui::Desktop::Action action; };
    // Кнопка: малює й запам'ятовує, куди клікати (список будується щоразу при малюванні).
    void button(int64_t x, int64_t y, int64_t w, int64_t h, const char* label, bool active, gui::Desktop::Action a);
    void heading(int64_t y, const char* text);
    void fit();                            // вміст не влазить — попросити більше вікно
    Canvas* canvas_ = nullptr;             // лише під час refresh()
    int64_t scroll_ = 0;                   // прокрутка колесом, якщо сторінка вища за екран
    int64_t need_w_ = 0, need_h_ = 0;      // скільки місця треба поточній сторінці
    int64_t page_h_ = 0;                   // справжня висота сторінки (для прокрутки)
    bool user_sized_ = false;              // розмір вибрав користувач — самі не збільшуємо (до зміни сторінки)
    static constexpr int kMaxButtons = 96;
    Button buttons_[kMaxButtons];
    int nbuttons_ = 0;
    int page_ = PDisplay;
};

SettingsWindow* g_settings = nullptr;

void settings_changed() { if (g_settings) g_settings->refresh(); }
void bright_down() { power::set_brightness(power::brightness() > 15 ? power::brightness() - 10 : 5); settings_changed(); }
void bright_up()   { power::set_brightness(power::brightness() + 10 > 100 ? 100 : power::brightness() + 10); settings_changed(); }
void cpu_auto()    { cpufreq::set_mode(cpufreq::Mode::Auto); settings_changed(); }
void cpu_fast()    { cpufreq::set_mode(cpufreq::Mode::Fast); settings_changed(); }
void cpu_slow()    { cpufreq::set_mode(cpufreq::Mode::Slow); settings_changed(); }
void dim_toggle()  { power::set_dim_enabled(!power::dim_enabled()); settings_changed(); }
void vol_down()    { hda::set_volume(hda::volume() > 5 ? hda::volume() - 5 : 0); save_autostart(); settings_changed(); }
void vol_up()      { hda::set_volume(hda::volume() + 5 > 100 ? 100 : hda::volume() + 5); save_autostart(); settings_changed(); }
void vol_mute()    { hda::set_muted(!hda::muted()); settings_changed(); }
void vol_test()    { hda::beep(660, 200); }
void lid_on()      { g_lid_sleep = true; save_autostart(); settings_changed(); }
void lid_off()     { g_lid_sleep = false; save_autostart(); settings_changed(); }
void kbd_en()      { keyboard::set_layout(0); settings_changed(); }
void kbd_uk()      { keyboard::set_layout(1); settings_changed(); }
void wifi_scan()   { wifi::request_scan(); settings_changed(); }
void wifi_disc()   { wifi::disconnect(); settings_changed(); }
void wifi_add()    { shell::spawn_detached("/initrd/bin/wifipass", "wifipass -n", "/home"); }
template <int M> void wifi_mode() { wifi::set_adapter_mode(M); desktop_save(); settings_changed(); }
template <int I> void known_auto() {
    char ssid[33]; bool a;
    if (wifi::saved_info(I, ssid, a)) wifi::saved_set_auto(I, !a);
    settings_changed();
}
template <int I> void known_up() { wifi::saved_move_up(I); settings_changed(); }
template <int I> void known_pass() {
    char args[24] = "wifipass -s ";
    int k = 12;
    if (I >= 10) args[k++] = char('0' + I / 10);
    args[k++] = char('0' + I % 10);
    args[k] = 0;
    shell::spawn_detached("/initrd/bin/wifipass", args, "/home");
}
template <int I> void known_forget() {
    char ssid[33]; bool a;
    if (!wifi::saved_info(I, ssid, a)) return;
    const char* cur = wifi::connected_ssid();
    int k = 0;
    while (cur[k] && cur[k] == ssid[k]) ++k;
    if (cur[0] && !cur[k] && !ssid[k]) wifi::disconnect();
    wifi::forget(ssid);
    gui::desktop.notify("Wi-Fi", "The network was forgotten.");
    settings_changed();
}
template <int M> void kbd_switch() { keyboard::set_switch_mode(M); desktop_save(); settings_changed(); }
template <int D> void kbd_delay() { keyboard::set_repeat(D, keyboard::repeat_rate()); desktop_save(); settings_changed(); }
template <int R> void kbd_rate() { keyboard::set_repeat(keyboard::repeat_delay(), R); desktop_save(); settings_changed(); }
void boot_hide() { bootmenu_set(true); settings_changed(); }
void boot_show() { bootmenu_set(false); settings_changed(); }
void apps_unhide() { gui::desktop.unhide_all_apps(); settings_changed(); }
template <int I> void startup_rm() { startup_remove(I); settings_changed(); }
void startup_add() { startup_add_form(); }
void sleep_btn()   { request_sleep(); }
template <int W> void gpu_toggle() {
    gpu::Options o = gpu::options();
    if (W == 0) o.vsync = !o.vsync;
    if (W == 1) o.blitter = !o.blitter;
    if (W == 2) o.mirror = !o.mirror;
    if (W == 3) o.extend = false;
    if (W == 4) o.extend = true;
    gpu::set_options(o);
    desktop_save();
    settings_changed();
}
template <int P> void port_btn() {
    gpu::force_vga(P == 0 && (gpu::port_state(0) == gpu::PortNone || gpu::port_state(0) == gpu::PortForced));
    gpu::set_ext_port(P); desktop_save(); settings_changed(); }
constexpr gui::Desktop::Action kPortBtn[3] = {port_btn<0>, port_btn<1>, port_btn<2>};
gpu::Mode g_pm[8]; int g_pm_n = 0;
gpu::Mode g_em[12]; int g_em_n = 0;
template <int I> void panel_btn() { if (I < g_pm_n) { gpu::set_panel_mode(g_pm[I].w, g_pm[I].h); desktop_save(); } }
template <int I> void ext_btn() { if (I < g_em_n) { gpu::set_ext_mode(g_em[I].w, g_em[I].h); desktop_save(); settings_changed(); } }
constexpr gui::Desktop::Action kPanelBtn[8] = {panel_btn<0>, panel_btn<1>, panel_btn<2>, panel_btn<3>, panel_btn<4>, panel_btn<5>, panel_btn<6>, panel_btn<7>};
constexpr gui::Desktop::Action kExtBtn[12] = {ext_btn<0>, ext_btn<1>, ext_btn<2>, ext_btn<3>, ext_btn<4>, ext_btn<5>, ext_btn<6>, ext_btn<7>, ext_btn<8>, ext_btn<9>, ext_btn<10>, ext_btn<11>};
void gpu_detect() { gpu::detect_now(); gui::desktop.notify("External monitor", "Checking HDMI and VGA..."); }
template <int S> void set_scale() {
    g_scale = S;
    gui::desktop.set_scale(S);
    save_autostart();
    settings_changed();
}
template <int I> void auto_toggle() {
    g_auto[I].on = !g_auto[I].on;
    save_autostart();
    settings_changed();
}
template <int P> void settings_page() { g_settings->open_page(P); gui::desktop.show(g_settings); }

constexpr const char* kPageNames[SettingsWindow::kPages] = {"Display", "Screens", "Power", "Sound", "Network", "Keyboard", "Startup", "About"};
constexpr gui::Desktop::Icon kPageIcons[SettingsWindow::kPages] = {
    gui::Desktop::Icon::Display, gui::Desktop::Icon::Display, gui::Desktop::Icon::Power, gui::Desktop::Icon::Sound, gui::Desktop::Icon::Network,
    gui::Desktop::Icon::Keyboard, gui::Desktop::Icon::Startup, gui::Desktop::Icon::Info};
using PageAction = void (*)();
constexpr PageAction kPageOpen[SettingsWindow::kPages] = {
    settings_page<0>, settings_page<1>, settings_page<2>, settings_page<3>, settings_page<4>, settings_page<5>, settings_page<6>, settings_page<7>};

void SettingsWindow::button(int64_t x, int64_t y, int64_t w, int64_t h, const char* label, bool active, gui::Desktop::Action a) {
    Canvas& c = *canvas_;
    c.fill_rect(x, y, w, h, active ? Color{255, 140, 60} : Color{70, 64, 96});
    c.need(x + w, y + h);
    uint64_t n = 0;
    while (label[n]) ++n;
    const unsigned sc = w >= 64 && int64_t(n) <= 4 && int64_t(n) * 16 + 8 <= w ? 2 : 1;   // короткі "On/Off/-/+" — великим
    c.draw_text(x + (w - int64_t(n) * 8 * sc) / 2, y + (h - 8 * int64_t(sc)) / 2, label, {255, 255, 255}, sc);
    if (a && nbuttons_ < kMaxButtons) buttons_[nbuttons_++] = {x, y + c.dy(), w, h, a};
}

void SettingsWindow::heading(int64_t y, const char* text) {
    canvas_->draw_text(kSideW + 20, y, text, {200, 205, 225}, 2);
}

void SettingsWindow::fit() {
    if (maximized) return;
    const gui::Rect a = gui::desktop.monitor_work(frame()), cur = content_rect();
    const int64_t max_w = a.w - 2 * kBorder, max_h = a.h - kTitleH - kBorder;
    int64_t w = cur.w, h = cur.h;
    if (!user_sized_) { w = need_w_ > w ? need_w_ : w; h = need_h_ > h ? need_h_ : h; }
    if (w > max_w) w = max_w;                       // екран став меншим (інша роздільність) — стиснути
    if (h > max_h) h = max_h;
    if (w != cur.w || h != cur.h) gui::desktop.fit_window(this, w, h);
}

void SettingsWindow::refresh() {
    Framebuffer& fb = content();
    const int64_t kW = int64_t(fb.width()), kH = int64_t(fb.height());
    const Color dim{150, 146, 180}, text{220, 218, 240};
    nbuttons_ = 0;
    if (scroll_ > page_h_ - kH) scroll_ = page_h_ - kH;
    if (scroll_ < 0) scroll_ = 0;
    fb.fill({30, 28, 44});

    // Бічна панель сторінок (не прокручується; на низькому екрані — щільніше).
    fb.fill_rect(0, 0, kSideW, uint64_t(kH), {24, 22, 36});
    const int64_t step = kH - 10 >= kPages * 44 ? 44 : (kH - 10) / kPages;
    for (int p = 0; p < kPages; ++p) {
        const int64_t y = 10 + p * step, h = step - 4, mid = y + h / 2;
        const bool on = p == page_;
        if (on) { fb.fill_rect(6, uint64_t(y), kSideW - 12, uint64_t(h), {74, 62, 108}); fb.fill_rect(6, uint64_t(y), 3, uint64_t(h), {255, 140, 60}); }
        if (h >= 28) gui::draw_icon_small(fb, 16, mid - 14, 28, kPageIcons[p], on ? Color{74, 62, 108} : Color{24, 22, 36});
        fb.draw_text(54, uint64_t(mid - 8), kPageNames[p], on ? Color{255, 255, 255} : text, 2);
        if (nbuttons_ < kMaxButtons) buttons_[nbuttons_++] = {6, y, kSideW - 12, h, kPageOpen[p]};
    }
    Canvas c(fb, -scroll_);
    canvas_ = &c;
    const int64_t X = kSideW + 20, B = kSideW + 200;   // підпис / елементи керування
    c.draw_text(X, 14, kPageNames[page_], {255, 180, 110}, 2);
    c.fill_rect(X, 36, kW - X - 20, 1, {70, 64, 96});

    switch (page_) {
    case PDisplay: {
        heading(62, "Brightness");
        if (power::backlight_method() != power::Backlight::None) {
            const unsigned pct = power::brightness();
            button(B, 54, 40, 32, "-", false, bright_down);
            c.fill_rect(B + 48, 66, 140, 8, {50, 54, 76});
            c.fill_rect(B + 48, 66, 140 * pct / 100, 8, {255, 190, 80});
            button(B + 196, 54, 40, 32, "+", false, bright_up);
            Text t; t << uint64_t(pct) << "%";
            c.draw_text(B + 48, 80, t.c_str(), dim, 1);
        } else c.draw_text(B, 62, "not available", dim, 2);
        heading(122, "Screen size");
        const int sc = gui::desktop.scale();
        button(B, 114, 72, 32, "75%", sc == 75, set_scale<75>);
        button(B + 80, 114, 72, 32, "100%", sc == 100, set_scale<100>);
        button(B + 160, 114, 72, 32, "125%", sc == 125, set_scale<125>);
        heading(182, "Dim screen");
        button(B, 174, 72, 32, power::dim_enabled() ? "On" : "Off", power::dim_enabled(), dim_toggle);
        c.draw_text(B + 84, 184, "after 1 minute idle, on battery", dim, 1);
        break;
    }
    case PScreens: {
        if (!gpu::active()) { c.draw_text(X, 62, "Needs the Intel GM45 video driver.", dim, 1); break; }
        const gpu::Options go = gpu::options();
        // Найбільша ширина, яку може мати вікно на цьому моніторі: під неї — колонки кнопок і перенесення рядків.
        int64_t lim = gui::desktop.monitor_work(frame()).w - 2 * kBorder;
        if (lim < kW) lim = kW;
        int cols = int((lim - B - 12) / 106);
        cols = cols < 2 ? 2 : cols > 4 ? 4 : cols;
        auto note = [&](int64_t x, int64_t ty, const char* s) { return c.draw_wrapped(x, ty, lim - x - 12, s, dim); };
        // Вбудований екран: роздільність (масштабує сама матриця — PFIT).
        heading(62, "Built-in");
        g_pm_n = gpu::panel_modes(g_pm, 8);
        const gpu::Mode cur = gpu::panel_mode();
        for (int i = 0; i < g_pm_n; ++i) {
            Text t; t << uint64_t(g_pm[i].w) << "x" << uint64_t(g_pm[i].h);
            button(B + (i % cols) * 106, 54 + (i / cols) * 38, 100, 32, t.c_str(), g_pm[i].w == cur.w && g_pm[i].h == cur.h, kPanelBtn[i]);
        }
        // Зовнішній монітор: роз'єм, режими з EDID, дзеркало.
        int64_t y = 54 + ((g_pm_n + cols - 1) / cols) * 38 + 12;
        heading(y + 8, "Monitor");
        const gpu::ExtInfo e = gpu::external();
        button(B, y, 72, 32, go.mirror ? "On" : "Off", go.mirror, gpu_toggle<2>);
        button(B + 80, y, 88, 32, "Detect", false, gpu_detect);
        {
            Text t;
            if (e.on) t << (e.name[0] ? e.name : "monitor") << " (" << gpu::port_name(e.port) << ") " << uint64_t(e.w) << "x" << uint64_t(e.h) << " " << uint64_t(e.hz) << " Hz";
            else if (e.connected) t << "connected (" << gpu::port_name(e.port) << ")" << (go.mirror ? ", mode not set" : ", off");
            else t << "nothing on VGA or HDMI";
            note(B + 180, y + 12, t.c_str());
        }
        y += 44;
        // Роз'єм — завжди видно обидва, навіть коли монітор на VGA не озвався (його можна ввімкнути вручну).
        heading(y + 8, "Output");
        {
            static const int order[3] = {1, 2, 0};
            const int want = gpu::ext_port_wanted();
            int64_t bx = B;
            button(bx, y, 72, 32, "Auto", want < 0, port_btn<-1>);
            bx += 78;
            for (int p : order) {
                if (!gpu::port_present(p)) continue;
                button(bx, y, 78, 32, gpu::port_name(p), want == p, kPortBtn[p]);
                bx += 84;
            }
            y += 38;
            for (int p : order) {
                if (!gpu::port_present(p)) continue;
                const int st = gpu::port_state(p);
                Text t; t << gpu::port_name(p) << ": ";
                if (st == gpu::PortNone) t << "no monitor found";
                else if (st == gpu::PortForced) t << "no answer, turned on by hand";
                else t << gpu::port_monitor(p) << (st == gpu::PortSensed ? " (did not name its modes)" : "");
                if (e.on && e.port == p) t << " - on";
                y += note(B, y, t.c_str());
            }
            if (gpu::port_state(0) == gpu::PortNone) y += note(B, y, "VGA monitor not found? Click VGA: it turns on anyway.");
            else if (gpu::port_state(0) == gpu::PortForced) y += note(B, y, "No picture? Try 1024x768, or click Auto to go back.");
            y += 8;
        }
        if (e.connected) {                                     // як показувати: дублювати екран чи розширити стіл праворуч
            button(B, y, 100, 32, "Mirror", !go.extend, gpu_toggle<3>);
            button(B + 106, y, 100, 32, "Extend", go.extend, gpu_toggle<4>);
            note(B + 218, y + 12, go.extend ? "monitor is to the right of the screen" : "same picture on both");
            y += 40;
        }
        g_em_n = e.connected ? gpu::ext_modes(g_em, 12) : 0;
        for (int i = 0; i < g_em_n; ++i) {
            Text t; t << uint64_t(g_em[i].w) << "x" << uint64_t(g_em[i].h);
            button(B + (i % cols) * 106, y + (i / cols) * 38, 100, 32, t.c_str(), e.on && g_em[i].w == e.w && g_em[i].h == e.h, kExtBtn[i]);
        }
        if (g_em_n) { y += ((g_em_n + cols - 1) / cols) * 38; y += note(B, y, go.extend ? "The monitor shows its own part of the desktop." : "Picture is scaled to fit the monitor."); y += 8; }
        y += 8;
        heading(y + 8, "No tearing");
        button(B, y, 72, 32, go.vsync ? "On" : "Off", go.vsync, gpu_toggle<0>);
        note(B + 84, y + 12, gpu::status_line(1));
        y += 40;
        heading(y + 8, "2D / 3D");
        button(B, y, 72, 32, go.blitter ? "On" : "Off", go.blitter, gpu_toggle<1>);
        { Text t; t << "2D: " << gpu::status_line(2) << ", 3D: " << gpu::status_line(3); const int64_t h = note(B + 84, y + 12, t.c_str()); y += h > 24 ? h + 16 : 40; }
        heading(y + 4, "Memory");
        note(B, y + 8, gpu::status_line(0));
        break;
    }
    case PPower: {
        heading(62, "CPU speed");
        const cpufreq::Info ci = cpufreq::info();
        if (ci.available) {
            button(B, 54, 72, 32, "Auto", ci.mode == cpufreq::Mode::Auto, cpu_auto);
            button(B + 80, 54, 72, 32, "Fast", ci.mode == cpufreq::Mode::Fast, cpu_fast);
            button(B + 160, 54, 72, 32, "Slow", ci.mode == cpufreq::Mode::Slow, cpu_slow);
            Text t; t << "now " << uint64_t(cpufreq::current_mhz()) << " MHz, " << uint64_t(smp::count()) << " cores working";
            c.draw_text(B, 94, t.c_str(), dim, 1);
        } else c.draw_text(B, 62, "not available", dim, 2);
        heading(134, "Closing lid");
        button(B, 126, 112, 32, "Sleep", g_lid_sleep, lid_on);
        button(B + 120, 126, 112, 32, "Nothing", !g_lid_sleep, lid_off);
        heading(194, "Sleep now");
        button(B, 186, 112, 32, "Sleep", false, sleep_btn);
        c.draw_text(B + 124, 196, "wake: power button", dim, 1);
        acpi::Battery b;
        if (acpi::battery(b) && b.design && b.full <= b.design) {
            heading(254, "Battery health");
            Text h; h << uint64_t(b.full) * 100 / b.design << "% of the original capacity";
            c.draw_text(B, 258, h.c_str(), text, 1);
        }
        break;
    }
    case PSound: {
        heading(62, "Volume");
        const int v = hda::volume();
        button(B, 54, 40, 32, "-", false, vol_down);
        c.fill_rect(B + 48, 66, 140, 8, {50, 54, 76});
        c.fill_rect(B + 48, 66, 140 * v / 100, 8, hda::muted() ? Color{120, 115, 140} : Color{255, 150, 60});
        button(B + 196, 54, 40, 32, "+", false, vol_up);
        Text t; if (hda::muted()) t << "muted"; else t << uint64_t(v) << "%";
        c.draw_text(B + 48, 80, t.c_str(), dim, 1);
        heading(122, "Mute");
        button(B, 114, 72, 32, hda::muted() ? "On" : "Off", hda::muted(), vol_mute);
        button(B + 80, 114, 112, 32, "Test", false, vol_test);
        const hda::Info hi = hda::info();
        heading(182, "Microphone");
        c.draw_text(B, 186, hi.can_record ? hi.in_desc : "not found", text, 1);
        c.draw_text(B, 202, "record in Terminal: rec FILE.wav", dim, 1);
        break;
    }
    case PNetwork: {
        heading(62, "Wi-Fi");
        if (!wifi::present()) c.draw_text(B, 58, wifi::status(), text, 1);
        else if (wifi::connected()) { Text t; t << "connected to " << wifi::connected_ssid(); c.draw_text(B, 58, t.c_str(), text, 1); }
        else if (wifi::connecting()) c.draw_text(B, 58, wifi::connect_status(), text, 1);
        else c.draw_text(B, 58, wifi::connect_status(), text, 1);
        c.draw_text(B, 74, wifi::adapter_name(), dim, 1);
        int64_t bx = X;
        if (wifi::present()) { button(bx, 92, 120, 30, wifi::scanning() ? "Searching" : "Search", wifi::scanning(), wifi_scan); bx += 128; }
        if (wifi::connected() || wifi::connecting()) { button(bx, 92, 120, 30, "Disconnect", false, wifi_disc); bx += 128; }
        button(bx, 92, 150, 30, "Add network...", false, wifi_add);
        heading(144, "Adapter");
        const int am = wifi::adapter_mode();
        button(B, 136, 72, 30, "Auto", am == 0, wifi_mode<0>);
        button(B + 80, 136, 96, 30, "Built-in", am == 1, wifi_mode<1>);
        button(B + 184, 136, 72, 30, "USB", am == 2, wifi_mode<2>);
        c.draw_text(X, 174, "Auto: the USB adapter if plugged in.", dim, 1);
        heading(200, "Known networks");
        c.draw_text(X, 220, "Top = tried first. Manual: only on click.", dim, 1);
        static constexpr PageAction kAuto[] = {known_auto<0>, known_auto<1>, known_auto<2>, known_auto<3>, known_auto<4>, known_auto<5>, known_auto<6>, known_auto<7>,
                                               known_auto<8>, known_auto<9>, known_auto<10>, known_auto<11>, known_auto<12>, known_auto<13>, known_auto<14>, known_auto<15>};
        static constexpr PageAction kUp[] = {known_up<0>, known_up<1>, known_up<2>, known_up<3>, known_up<4>, known_up<5>, known_up<6>, known_up<7>,
                                             known_up<8>, known_up<9>, known_up<10>, known_up<11>, known_up<12>, known_up<13>, known_up<14>, known_up<15>};
        static constexpr PageAction kPass[] = {known_pass<0>, known_pass<1>, known_pass<2>, known_pass<3>, known_pass<4>, known_pass<5>, known_pass<6>, known_pass<7>,
                                               known_pass<8>, known_pass<9>, known_pass<10>, known_pass<11>, known_pass<12>, known_pass<13>, known_pass<14>, known_pass<15>};
        static constexpr PageAction kForget[] = {known_forget<0>, known_forget<1>, known_forget<2>, known_forget<3>, known_forget<4>, known_forget<5>, known_forget<6>, known_forget<7>,
                                                 known_forget<8>, known_forget<9>, known_forget<10>, known_forget<11>, known_forget<12>, known_forget<13>, known_forget<14>, known_forget<15>};
        const int nk = wifi::saved_count();
        int64_t y = 236;
        if (!nk) c.draw_text(X, y + 6, g_config_dir[0] ? "none yet - connect to a network or add one" : "no disk: networks are not saved", dim, 1);
        const int64_t bw = 4 * 6 + 84 + 44 + 92 + 76;               // ширина кнопок рядка
        for (int i = 0; i < nk && i < 16; ++i, y += 34) {
            char ssid[33]; bool autoc;
            if (!wifi::saved_info(i, ssid, autoc)) break;
            const char* cur = wifi::connected_ssid();
            int k = 0;
            while (cur[k] && cur[k] == ssid[k]) ++k;
            const bool here = cur[0] && !cur[k] && !ssid[k];
            const int64_t room = (kW - 20 - bw - X - 8) / 8;            // скільки літер влазить
            char name[40]; int n = 0;
            for (; ssid[n] && n < 32 && n < room; ++n) name[n] = ssid[n];
            if (ssid[n] && n > 2) { name[n - 2] = '.'; name[n - 1] = '.'; }
            name[n] = 0;
            c.fill_rect(X, y, kW - X - 20, 30, here ? Color{54, 70, 60} : Color{40, 37, 58});
            c.draw_text(X + 8, y + 11, name, here ? Color{170, 255, 190} : text, 1);
            int64_t x = kW - 20 - bw + 6;
            button(x, y + 2, 84, 26, autoc ? "Auto" : "Manual", autoc, kAuto[i]); x += 90;
            button(x, y + 2, 44, 26, "Up", false, i > 0 ? kUp[i] : nullptr); x += 50;
            button(x, y + 2, 92, 26, "Password", false, kPass[i]); x += 98;
            button(x, y + 2, 76, 26, "Forget", false, kForget[i]);
        }
        break;
    }
    case PKeyboard: {
        heading(62, "Layout");
        button(B, 54, 112, 32, "English", keyboard::layout() == 0, kbd_en);
        button(B + 120, 54, 132, 32, "Ukrainian", keyboard::layout() == 1, kbd_uk);
        heading(114, "Switch with");
        const int sw = keyboard::switch_mode();
        button(B, 106, 120, 32, "Alt+Shift", sw == keyboard::SwitchAltShift, kbd_switch<keyboard::SwitchAltShift>);
        button(B + 128, 106, 120, 32, "Ctrl+Shift", sw == keyboard::SwitchCtrlShift, kbd_switch<keyboard::SwitchCtrlShift>);
        button(B, 144, 120, 32, "Win+Space", sw == keyboard::SwitchWinSpace, kbd_switch<keyboard::SwitchWinSpace>);
        button(B + 128, 144, 120, 32, "Caps Lock", sw == keyboard::SwitchCaps, kbd_switch<keyboard::SwitchCaps>);
        if (sw == keyboard::SwitchCaps) c.draw_text(X, 184, "Caps Lock no longer types capitals (use Shift).", dim, 1);
        c.draw_text(X, 192, "When a key is held down:", dim, 1);
        heading(214, "Delay");
        const int d = keyboard::repeat_delay(), r = keyboard::repeat_rate();
        button(B, 206, 60, 32, "0.25s", d == 0, kbd_delay<0>);
        button(B + 66, 206, 60, 32, "0.5s", d == 1, kbd_delay<1>);
        button(B + 132, 206, 60, 32, "0.75s", d == 2, kbd_delay<2>);
        button(B + 198, 206, 60, 32, "1s", d == 3, kbd_delay<3>);
        heading(262, "Speed");
        button(B, 254, 80, 32, "Slow", r == 0, kbd_rate<0>);
        button(B + 88, 254, 80, 32, "Normal", r == 1, kbd_rate<1>);
        button(B + 176, 254, 80, 32, "Fast", r == 2, kbd_rate<2>);
        c.draw_text(X, 304, "Hold a key in a text field to try it.", dim, 1);
        c.draw_text(X, 320, "EN / UK in the top bar also switches.", dim, 1);
        break;
    }
    case PStartup: {
        c.draw_text(X, 50, g_config_dir[0] ? "Open after start (saved on disk):" : "No disk: these choices are not saved.", dim, 1);
        static constexpr PageAction kToggle[] = {auto_toggle<0>, auto_toggle<1>, auto_toggle<2>, auto_toggle<3>, auto_toggle<4>};
        for (int i = 0; i < kAutoCount && i < 5; ++i) {            // дві колонки
            const int64_t x = X + (i % 2) * 230, y = 66 + (i / 2) * 36;
            c.draw_text(x, y + 9, g_auto[i].label, text, 2);
            button(x + 140, y, 64, 30, g_auto[i].on ? "On" : "Off", g_auto[i].on, kToggle[i]);
        }
        int64_t y = 66 + 3 * 36 + 8;
        heading(y, "Your programs");
        y += 26;
        static constexpr PageAction kRemove[] = {startup_rm<0>, startup_rm<1>, startup_rm<2>, startup_rm<3>, startup_rm<4>, startup_rm<5>};
        const int nc = startup_count();
        if (!nc) { c.draw_text(X, y + 4, "none yet", dim, 1); y += 20; }
        for (int i = 0; i < nc; ++i, y += 32) {
            c.draw_text(X + 8, y + 8, startup_cmd(i), text, 1);
            button(kW - 120, y, 96, 28, "Remove", false, kRemove[i]);
        }
        if (nc < 6) { button(X, y + 4, 180, 30, "Add program...", false, startup_add); y += 40; }
        y += 14;
        // Меню Limine: сховане (клавіша під час старту показує) чи завжди.
        const int bm = bootmenu_state();
        heading(y + 8, "Boot menu");
        button(B, y, 96, 30, "Hidden", bm == 1, bootmenu_busy() ? nullptr : boot_hide);
        button(B + 104, y, 96, 30, "Shown", bm == 0, bootmenu_busy() ? nullptr : boot_show);
        y += 36;
        c.draw_text(X, y, bm == 1 ? "Press an arrow key in the first 2 s of start to see it." : "Shown for 5 seconds every start.", dim, 1);
        if (bootmenu_msg()[0]) c.draw_text(X, y + 16, bootmenu_msg(), text, 1);
        y += 38;
        const int hid = gui::desktop.hidden_apps();
        if (hid) {
            Text t; t << "Show " << uint64_t(hid) << " hidden app" << (hid > 1 ? "s" : "");
            button(X, y, 220, 30, t.c_str(), false, apps_unhide);
        }
        break;
    }
    case PAbout: {
        Text v; v << "Zoria OS v" << ZORIA_VERSION;
        c.draw_text(X, 56, v.c_str(), {255, 255, 255}, 2);
        c.draw_text(X, 80, "Own operating system, written from scratch in C++", dim, 1);
        char cpu[49]; sysinfo::cpu_name(cpu);
        c.draw_text(X, 110, "Processor", dim, 1); c.draw_text(B - 40, 110, cpu, text, 1);
        Text cores; cores << uint64_t(smp::count());
        c.draw_text(X, 130, "Cores working", dim, 1); c.draw_text(B - 40, 130, cores.c_str(), text, 1);
        Text mem; mem << pmm::used_pages() * pmm::kPageSize / (1024 * 1024) << " MB used of " << pmm::total_pages() * pmm::kPageSize / (1024 * 1024) << " MB";
        c.draw_text(X, 150, "Memory", dim, 1); c.draw_text(B - 40, 150, mem.c_str(), text, 1);
        Text up; const uint64_t s = timer::ticks() / timer::kHz; up << s / 3600 << " h " << (s / 60) % 60 << " min";
        c.draw_text(X, 170, "Running for", dim, 1); c.draw_text(B - 40, 170, up.c_str(), text, 1);
        break;
    }
    }
    canvas_ = nullptr;
    page_h_ = c.max_y + 14;
    need_w_ = c.max_x + 16 > SettingsWindow::kW ? c.max_x + 16 : SettingsWindow::kW;
    need_h_ = c.max_y + 14 > SettingsWindow::kH ? c.max_y + 14 : SettingsWindow::kH;
    if (c.max_y + 14 > kH) {                                   // не влазить навіть так — смужка прокрутки (колесо миші)
        const int64_t total = c.max_y + 14, len = kH * kH / total;
        fb.fill_rect(uint64_t(kW - 5), uint64_t(scroll_ * (kH - len) / (total - kH > 0 ? total - kH : 1)), 4, uint64_t(len), {110, 102, 150});
    }
    fit();
    mark_dirty({0, 0, kW, kH});
}

void SettingsWindow::on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) {
    if (kind != MouseDown) return;
    for (int i = 0; i < nbuttons_; ++i) {
        const Button& b = buttons_[i];
        if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) { gui::desktop.defer(b.action); return; }
    }
}

// ---- Запит дозволу: вікно ядра (програма не може його підробити чи натиснути) ----
class PermissionWindow : public gui::Window {
public:
    static constexpr int64_t kW = 520, kH = 176;
    PermissionWindow(int64_t x, int64_t y) : Window("Permission", x, y, kW, kH, true) {}
    struct Btn { int64_t x, y, w, h; const char* label; int answer; };
    static constexpr Btn kBtns[3] = {{16, 120, 150, 40, "Allow once", 1}, {182, 120, 172, 40, "Always allow", 2}, {370, 120, 134, 40, "Deny", 3}};

    void refresh() {
        Framebuffer& c = content();
        const perms::Request& r = perms::request();
        c.fill({30, 28, 44});
        c.fill_rect(0, 0, kW, 4, {255, 140, 60});
        Text t; t << "The program \"" << r.who << "\"";
        c.draw_text(16, 18, t.c_str(), {255, 255, 255}, 2);
        c.draw_text(16, 50, "wants to:", {170, 170, 200}, 1);
        c.draw_text(16, 66, r.what, {255, 200, 120}, 2);
        c.draw_text(16, 96, "Only allow what you expect this program to do.", {140, 140, 170}, 1);
        for (const auto& b : kBtns) {
            c.fill_rect(b.x, b.y, b.w, b.h, b.answer == 3 ? Color{150, 52, 40} : Color{70, 64, 96});
            uint64_t n = 0; while (b.label[n]) ++n;
            c.draw_text(b.x + (b.w - int64_t(n) * 8) / 2, b.y + 16, b.label, {255, 255, 255}, 1);
        }
        mark_dirty({0, 0, kW, kH});
    }
    bool take_dirty(gui::Rect& r) override {
        if (!dirty_) return false;
        dirty_ = false;
        r = dirty_rect_;
        return true;
    }
    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) override {
        if (kind != MouseDown) return;
        for (const auto& b : kBtns)
            if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) { answer(b.answer); return; }
    }
    bool on_close() override { answer(3); return true; }
private:
    static void hide();
    void answer(int a) {
        perms::Request& r = perms::request();
        if (r.active && r.answer == 0) r.answer = a;
        gui::desktop.defer(hide);
    }
};
constexpr PermissionWindow::Btn PermissionWindow::kBtns[3];
PermissionWindow* g_permwin = nullptr;
void PermissionWindow::hide() { if (g_permwin && g_permwin->visible) gui::desktop.toggle(g_permwin); }

void show_permission() {
    if (!g_permwin) {
        const gui::Rect a = gui::desktop.screen_rect();
        g_permwin = new PermissionWindow(a.x + (a.w - PermissionWindow::kW) / 2, a.y + (a.h - PermissionWindow::kH) / 3);
        g_permwin->visible = false;
        gui::desktop.add(g_permwin);
        if (g_permwin->visible) gui::desktop.toggle(g_permwin);
    }
    g_permwin->refresh();
    gui::desktop.show(g_permwin);
}
void permission_hook() { gui::desktop.defer(show_permission); }

// ---- System info: вікно ядра з відомостями про комп'ютер (як fetch у терміналі) -------------
class InfoWindow : public gui::Window {
public:
    static constexpr int64_t kW = 640, kH = 470;
    InfoWindow(int64_t x, int64_t y) : Window("System info", x, y, kW, kH, true) {}
    void refresh() {
        Framebuffer& c = content();
        const Color bg{30, 28, 44}, label{255, 150, 70}, text{225, 225, 235}, dim{140, 140, 170};
        c.fill(bg);
        c.fill_rect(0, 0, kW, 4, {255, 140, 60});
        Text v; v << "Zoria OS v" << ZORIA_VERSION;
        c.draw_text(20, 18, v.c_str(), {255, 255, 255}, 2);
        c.draw_text(20, 42, "Own operating system, not Linux/Unix. x86_64.", dim, 1);
        int64_t y = 68;
        auto row = [&](const char* l, const char* val) {
            c.draw_text(20, y, l, label, 1);
            c.draw_text(150, y, val, text, 1);
            y += 20;
        };
        {
            const uint64_t s = timer::ticks() / timer::kHz;
            Text t; t << s / 3600 << " h " << (s / 60) % 60 << " min";
            row("Running for", t.c_str());
        }
        char cpu[49]; sysinfo::cpu_name(cpu);
        row("Processor", cpu);
        {
            Text t; t << uint64_t(smp::count());
            const uint32_t mhz = cpufreq::current_mhz();
            if (mhz) t << " cores, " << uint64_t(mhz) << " MHz now"; else t << " cores";
            row("Cores", t.c_str());
        }
        {
            Text t; t << pmm::used_pages() * pmm::kPageSize / (1024 * 1024) << " MB used of "
                      << pmm::total_pages() * pmm::kPageSize / (1024 * 1024) << " MB";
            row("Memory", t.c_str());
        }
        {
            uint64_t w, h; sysinfo::screen_size(w, h);
            Text t; t << w << " x " << h << ", interface " << uint64_t(gui::desktop.scale()) << "%";
            row("Screen", t.c_str());
        }
        if (gpu::active()) {
            row("Graphics", "Intel GM45");
            Text a; a << "write-combining " << gpu::status_line(0); row("", a.c_str());
            Text b; b << "vsync " << gpu::status_line(1) << ", 2D " << gpu::status_line(2); row("", b.c_str());
            Text d; d << "3D " << gpu::status_line(3); row("", d.c_str());
            const gpu::ExtInfo e = gpu::external();
            if (e.on) { Text m; m << (e.name[0] ? e.name : "monitor") << " " << uint64_t(e.w) << "x" << uint64_t(e.h) << " (" << gpu::port_name(e.port) << ")"; row("Monitor", m.c_str()); }
        } else row("Graphics", "standard framebuffer");
        {
            acpi::Battery bat;
            if (acpi::battery(bat) && bat.present) {
                Text t; t << uint64_t(bat.percent) << "%" << (bat.charging ? " (charging)" : bat.discharging ? " (on battery)" : "");
                row("Battery", t.c_str());
            }
        }
        {
            const net::Config nc = net::config();
            Text t;
            if (nc.configured) {
                char ip[16]; net::format_ip(nc.ip, ip);
                t << (wifi::connected() ? wifi::connected_ssid() : nc.driver) << "  " << ip;
            } else t << (wifi::present() ? "Wi-Fi, not connected" : "not connected");
            row("Network", t.c_str());
        }
        y += 6;
        c.draw_text(20, y, "Disks", label, 1);
        y += 20;
        for (int i = 0; i < vfs::mount_count() && y < kH - 56; ++i) {
            const char* m = vfs::mount_name(i);
            uint64_t total = 0, freeb = 0;
            Text t; t << "/" << m;
            if (vfs::mount_fs(i)->space(total, freeb) && total)
                t << "  " << (total - freeb) / (1024 * 1024) << " MB used of " << total / (1024 * 1024) << " MB";
            char root[28] = "/"; for (int j = 0; m[j] && j < 26; ++j) { root[j + 1] = m[j]; root[j + 2] = 0; }
            if (!vfs::writable(root)) t << "  (read-only)";
            c.draw_text(36, y, t.c_str(), text, 1);
            y += 18;
        }
        c.fill_rect(kW - 136, kH - 48, 116, 32, {70, 64, 96});
        c.draw_text(kW - 136 + 26, kH - 36, "Refresh", {255, 255, 255}, 1);
        mark_dirty({0, 0, kW, kH});
    }
    bool take_dirty(gui::Rect& r) override {
        if (!dirty_) return false;
        dirty_ = false;
        r = dirty_rect_;
        return true;
    }
    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) override {
        if (kind == MouseDown && x >= kW - 136 && x < kW - 20 && y >= kH - 48 && y < kH - 16) refresh();
    }
};
InfoWindow* g_infowin = nullptr;
void show_info() {
    if (!g_infowin) {
        const gui::Rect a = gui::desktop.screen_rect();
        g_infowin = new InfoWindow(a.x + (a.w - InfoWindow::kW) / 2, a.y + (a.h - InfoWindow::kH) / 3);
        g_infowin->visible = false;
        gui::desktop.add(g_infowin);
        if (g_infowin->visible) gui::desktop.toggle(g_infowin);
    }
    g_infowin->refresh();
    gui::desktop.show(g_infowin);
}

// ---- Пункти меню "Zoria" ----
void menu_terminal() { open_terminal(); }
void menu_paint()    { shell::launch("paint"); }
void menu_calc()     { shell::launch("calc"); }
void menu_files()    { shell::launch("files"); }
void menu_web()      { shell::launch("web"); }
void menu_code()     { shell::launch("edit"); }
void menu_notes()    { shell::launch("notes"); }
void menu_images()   { shell::spawn_detached("/initrd/bin/view", "view /home/Pictures", "/home"); }
void menu_sysinfo()  { show_info(); }

// ---- Сон ----
volatile bool g_sleeping = false;
void sleep_thread(void*) {
    if (!suspend::enter()) {
        const char* why = suspend::problem();
        gui::desktop.notify("Sleep failed", why ? why : "unknown reason");
    }
    g_sleeping = false;
}
void request_sleep() {
    if (g_sleeping) return;
    g_sleeping = true;
    sched::spawn("suspend", sleep_thread, nullptr, false);
}
void menu_sleep() { request_sleep(); }
void lid_changed(bool open) { if (!open && g_lid_sleep) request_sleep(); }
void menu_sysmon()   { gui::desktop.show(g_sysmon); }
void menu_settings() { g_settings->refresh(); gui::desktop.show(g_settings); }
void menu_reboot()   { shell::reboot(); }
void menu_poweroff() { acpi::poweroff(); }

} // namespace

// ---- Мережа в треї ------------------------------------------------------------------
namespace {

void copy_label(char* dst, const char* a, const char* b = "", const char* c = "") {
    int n = 0;
    const char* parts[3] = {a, b, c};
    for (const char* s : parts) for (; *s && n < 47; ++s) dst[n++] = *s;
    dst[n] = 0;
}

gui::Desktop::PopupItem info(const char* a, const char* b = "", const char* c = "") {
    gui::Desktop::PopupItem it{};
    copy_label(it.label, a, b, c);
    return it;
}

void connect_network(int index) {
    static wifi::Network nets[16];
    const int n = wifi::networks(nets, 16);
    if (index < 0 || index >= n) return;
    if (wifi::connected() && !nets[index].ssid[0]) return;
    if (!nets[index].secured) { wifi::connect(index, ""); gui::desktop.notify("Wi-Fi", "Connecting..."); return; }
    if (wifi::is_saved(nets[index].ssid)) { wifi::connect_saved(index); gui::desktop.notify("Wi-Fi", "Connecting..."); return; }
    // Пароль ще не відомий — вікно для пароля.
    char args[24] = "wifipass ";
    int k = 9;
    if (index >= 10) args[k++] = char('0' + index / 10);
    args[k++] = char('0' + index % 10);
    args[k] = 0;
    shell::spawn_detached("/initrd/bin/wifipass", args, "/home");
}
void wifi_disconnect(int) { wifi::disconnect(); gui::desktop.notify("Wi-Fi", "Disconnected."); }
void wifi_forget(int) {
    static char ssid[33];
    const char* s = wifi::connected_ssid();
    int i = 0;
    for (; s[i] && i < 32; ++i) ssid[i] = s[i];
    ssid[i] = 0;
    wifi::disconnect();
    wifi::forget(ssid);
    gui::desktop.notify("Wi-Fi", "The network was forgotten.");
}
void wifi_event(const char* title, const char* text) { gui::desktop.notify(title, text); }
int strcmp_k(const char* a, const char* b) { while (*a && *a == *b) { ++a; ++b; } return *a - *b; }
void rescan(int) {
    wifi::request_scan();
    gui::desktop.notify("Wi-Fi", "Searching for networks (about 3 seconds)...");
}

int network_popup(gui::Desktop::PopupItem* items, int max) {
    int n = 0;
    auto put = [&](const gui::Desktop::PopupItem& it) { if (n < max) items[n++] = it; };
    auto sep = [&]() { gui::Desktop::PopupItem s{}; s.separator = true; put(s); };

    put(info("Wi-Fi"));
    if (!wifi::present()) {
        const char* st = wifi::status();
        if (st[0] == 'n') put(info("  no Wi-Fi adapter found"));
        else put(info("  adapter: ", st));
    } else {
        static wifi::Network nets[16];
        const int count = wifi::networks(nets, 9);
        if (wifi::connected()) {
            put(info("  connected to ", wifi::connected_ssid()));
        } else if (wifi::connecting()) {
            put(info("  ", wifi::connect_status(), "..."));
        }
        if (wifi::scanning()) put(info("  searching for networks..."));
        else if (!count) put(info("  no networks found"));
        for (int i = 0; i < count; ++i) {
            gui::Desktop::PopupItem it{};
            // "Назва          -52 lock"
            const char* name = nets[i].ssid[0] ? nets[i].ssid : "(hidden)";
            int n = 0;
            for (; name[n] && n < 14; ++n) it.label[n] = name[n];
            while (n < 15) it.label[n++] = ' ';
            int r = nets[i].rssi < 0 ? -nets[i].rssi : nets[i].rssi;
            it.label[n++] = nets[i].rssi < 0 ? '-' : ' ';
            if (r >= 100) r = 99;
            it.label[n++] = char('0' + r / 10);
            it.label[n++] = char('0' + r % 10);
            const bool here = wifi::connected() && !strcmp_k(nets[i].ssid, wifi::connected_ssid());
            const char* tail = here ? " <<" : wifi::is_saved(nets[i].ssid) ? " ok" : nets[i].secured ? " lock" : " open";
            for (; *tail; ++tail) it.label[n++] = *tail;
            it.label[n] = 0;
            it.enabled = true;
            it.fn = connect_network;
            it.arg = i;
            it.ctx = i;                      // права кнопка — налаштування цієї мережі
            put(it);
        }
        gui::Desktop::PopupItem again{};
        copy_label(again.label, "Scan again");
        again.enabled = !wifi::scanning() && !wifi::connected();
        again.fn = rescan;
        if (again.enabled) put(again);
        if (wifi::connected()) {
            gui::Desktop::PopupItem d{};
            copy_label(d.label, "Disconnect");
            d.enabled = true; d.fn = wifi_disconnect;
            put(d);
            gui::Desktop::PopupItem f{};
            copy_label(f.label, "Forget this network");
            f.enabled = true; f.fn = wifi_forget;
            put(f);
        }
    }
    if (wifi::present()) put(info("  right-click a network: IP and DNS settings"));
    sep();
    const net::Config c = net::config();
    {
        gui::Desktop::PopupItem w = info("Wired  (right-click: settings)");
        w.ctx = 100;
        put(w);
    }
    if (!c.device) {
        put(info("  no supported network card"));
    } else if (!c.link) {
        put(info("  ", c.driver, ": cable unplugged"));
    } else if (!c.configured) {
        put(info("  ", c.driver, ": waiting for an address..."));
    } else {
        char ip[16], gw[16];
        net::format_ip(c.ip, ip);
        net::format_ip(c.gateway, gw);
        put(info("  connected, address ", ip));
        put(info("  gateway ", gw));
    }
    return n;
}

// ---- Флешки: сповіщення і відкриття у Files ------------------------------------------
char g_stick_mount[4][8];

void open_stick(int slot) {
    if (slot < 0 || slot >= 4 || !g_stick_mount[slot][0]) return;
    char path[16] = "/";
    for (int i = 0; g_stick_mount[slot][i] && i < 8; ++i) path[1 + i] = g_stick_mount[slot][i], path[2 + i] = 0;
    char args[32] = "files ";
    int n = 6;
    for (int i = 0; path[i]; ++i) args[n++] = path[i];
    args[n] = 0;
    shell::spawn_detached("/initrd/bin/files", args, "/home");
}

void stick_event(int slot, bool added, const char* mount, const char* detail) {
    if (slot < 0 || slot >= 4) return;
    if (!added) {
        g_stick_mount[slot][0] = 0;
        gui::desktop.notify("Flash drive removed", "You can plug in another one.");
        return;
    }
    int i = 0;
    for (; mount[i] && i < 7; ++i) g_stick_mount[slot][i] = mount[i];
    g_stick_mount[slot][i] = 0;
    char text[64];
    int n = 0;
    auto put = [&](const char* s) { for (; *s && n < 63; ++s) text[n++] = *s; };
    if (mount[0]) { put("/"); put(mount); put(", "); put(detail); put(" - click to open"); }
    else put(detail);
    text[n] = 0;
    gui::desktop.notify("Flash drive connected", text, mount[0] ? open_stick : nullptr, slot);
}

char g_sd_mount[8];
void open_sd(int) {
    if (!g_sd_mount[0]) return;
    char args[32] = "files /";
    int n = 7;
    for (int i = 0; g_sd_mount[i] && i < 7; ++i) args[n++] = g_sd_mount[i];
    args[n] = 0;
    shell::spawn_detached("/initrd/bin/files", args, "/home");
}
} // namespace
bool storage_eject(const char* mount) {
    bool ok = false;
    const bool usb = mount[0] == 'u' && mount[1] == 's' && mount[2] == 'b' && mount[3] >= '0' && mount[3] <= '3';
    const bool sd = mount[0] == 's' && mount[1] == 'd';
    if (usb) {
        const int slot = mount[3] - '0';
        ok = usbmsd::eject(slot);
        if (ok) g_stick_mount[slot][0] = 0;
    } else if (sd) {
        ok = sdhci::eject();
        if (ok) g_sd_mount[0] = 0;
    }
    if (ok) gui::desktop.notify(usb ? "Flash drive ejected" : "SD card ejected", "Everything is saved. You can remove it now.");
    return ok;
}

namespace {
void sd_event(bool added, const char* mount, const char* detail) {
    if (!added) { g_sd_mount[0] = 0; gui::desktop.notify("SD card removed", "You can insert another one."); return; }
    int i = 0;
    for (; mount[i] && i < 7; ++i) g_sd_mount[i] = mount[i];
    g_sd_mount[i] = 0;
    char text[64];
    int n = 0;
    auto put = [&](const char* s) { for (; *s && n < 63; ++s) text[n++] = *s; };
    if (mount[0]) { put("/"); put(mount); put(", "); put(detail); put(" - click to open"); }
    else put(detail);
    text[n] = 0;
    gui::desktop.notify("SD card inserted", text, mount[0] ? open_sd : nullptr, 0);
}

int network_state() {
    const net::Config c = net::config();
    if (wifi::connected()) {
        // Сила сигналу мережі, до якої підключені (з останнього пошуку).
        static wifi::Network nets[16];
        const int n = wifi::networks(nets, 16);
        int rssi = -70;
        for (int i = 0; i < n; ++i) if (!strcmp_k(nets[i].ssid, wifi::connected_ssid())) rssi = nets[i].rssi;
        return rssi > -55 ? 5 : rssi > -65 ? 4 : rssi > -75 ? 3 : 2;
    }
    if (c.device && c.configured) return 5;
    if (c.device || wifi::present()) return 1;
    return 0;
}

} // namespace

// ---- Панелі трею: батарея і годинник -------------------------------------------------
namespace {

const Color kPanelText{230, 230, 240}, kPanelDim{160, 155, 190}, kPanelAccent{255, 170, 80};

void panel_button(Framebuffer& fb, int64_t x, int64_t y, int64_t w, const char* label, bool active = false) {
    fb.fill_rect(x, y, w, 22, active ? Color{255, 140, 60} : Color{70, 64, 96});
    uint64_t n = 0;
    while (label[n]) ++n;
    fb.draw_text(x + (w - int64_t(n) * 8) / 2, y + 7, label, {255, 255, 255}, 1);
}
bool hit(int64_t px, int64_t py, int64_t x, int64_t y, int64_t w, int64_t h = 22) {
    return px >= x && px < x + w && py >= y && py < y + h;
}

// Ємність для людини: "38.4 Wh" або "4200 mAh".
void put_capacity(Text& t, uint32_t v, bool mw) {
    if (mw) t << uint64_t(v / 1000) << "." << uint64_t(v % 1000 / 100) << " Wh";
    else t << uint64_t(v) << " mAh";
}

void draw_battery_panel(Framebuffer& fb) {
    acpi::Battery b;
    if (!acpi::battery(b) || !b.present) {
        fb.draw_text(16, 20, "No battery", kPanelText, 2);
        fb.draw_text(16, 52, "Running on mains power.", kPanelDim, 1);
        return;
    }
    Text pct; pct << uint64_t(b.percent) << "%";
    fb.draw_text(16, 16, pct.c_str(), kPanelText, 3);
    const char* state = b.charging ? "Charging" : b.discharging ? "On battery"
                      : b.on_ac ? (b.percent >= 95 ? "Fully charged" : "Plugged in, not charging") : "Idle";
    fb.draw_text(120, 18, state, kPanelAccent, 1);
    // Скільки ще: на батареї — до розрядки, на зарядці — до повного.
    Text left;
    if (b.discharging && b.minutes_left)
        left << uint64_t(b.minutes_left / 60) << " h " << uint64_t(b.minutes_left % 60) << " min left";
    else if (b.charging && b.rate && b.full > b.remaining) {
        const uint64_t m = uint64_t(b.full - b.remaining) * 60 / b.rate;
        left << uint64_t(m / 60) << " h " << uint64_t(m % 60) << " min to full";
    }
    if (left.c_str()[0]) fb.draw_text(120, 32, left.c_str(), kPanelText, 1);

    const int64_t bar_w = fb.width() - 32;
    fb.fill_rect(16, 50, bar_w, 10, {50, 54, 76});
    const Color fill = b.charging ? Color{120, 220, 255} : b.percent > 20 ? Color{90, 230, 120}
                     : b.percent > 10 ? Color{255, 160, 50} : Color{255, 70, 60};
    fb.fill_rect(16, 50, bar_w * int64_t(b.percent > 100 ? 100 : b.percent) / 100, 10, fill);

    int64_t y = 74;
    auto row = [&](const char* name, Text& value) {
        fb.draw_text(16, y, name, kPanelDim, 1);
        fb.draw_text(150, y, value.c_str(), kPanelText, 1);
        y += 16;
    };
    Text now; put_capacity(now, b.remaining, b.units_mw); row("Charge now", now);
    Text full; put_capacity(full, b.full, b.units_mw); row("Full charge", full);
    if (b.design) { Text d; put_capacity(d, b.design, b.units_mw); row("Design capacity", d); }
    if (b.design && b.full <= b.design) { Text h; h << uint64_t(b.full) * 100 / b.design << "% of design"; row("Health", h); }
    if (b.rate) {
        Text r;
        if (b.units_mw) r << uint64_t(b.rate / 1000) << "." << uint64_t(b.rate % 1000 / 100) << " W";
        else r << uint64_t(b.rate) << " mA";
        row(b.charging ? "Charging power" : "Power use", r);
    }
    Text ac; ac << (b.on_ac ? "connected" : "not connected"); row("Charger", ac);
}

// Календар: місяць, що показується (можна гортати), і налаштування часу.
int g_cal_year = 0, g_cal_month = 0;
const char* const kMonths[] = {"January", "February", "March", "April", "May", "June", "July",
                               "August", "September", "October", "November", "December"};
const char* const kDays[] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
constexpr int64_t kCalTop = 64, kCellW = 40, kCellH = 22;

void draw_clock_panel(Framebuffer& fb) {
    const rtc::DateTime t = rtc::local_now();
    if (!g_cal_year) { g_cal_year = t.year; g_cal_month = t.month; }
    Text time; time.two(t.hour) << ":"; time.two(t.minute) << ":"; time.two(t.second);
    fb.draw_text(16, 12, time.c_str(), kPanelText, 3);
    Text date; date << kDays[rtc::weekday(t.year, t.month, t.day)] << ", " << uint64_t(t.day) << " "
                    << kMonths[t.month - 1] << " " << uint64_t(t.year);
    fb.draw_text(16, 42, date.c_str(), kPanelDim, 1);

    // Заголовок місяця зі стрілками.
    panel_button(fb, 16, kCalTop, 28, "<");
    panel_button(fb, fb.width() - 44, kCalTop, 28, ">");
    Text m; m << kMonths[g_cal_month - 1] << " " << uint64_t(g_cal_year);
    uint64_t n = 0; while (m.c_str()[n]) ++n;
    fb.draw_text((fb.width() - n * 8) / 2, kCalTop + 7, m.c_str(), kPanelText, 1);

    const char* const heads[] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};
    const int64_t gx = 16, gy = kCalTop + 30;
    for (int i = 0; i < 7; ++i) fb.draw_text(gx + i * kCellW + 12, gy, heads[i], i >= 5 ? kPanelAccent : kPanelDim, 1);
    const unsigned first = rtc::weekday(unsigned(g_cal_year), unsigned(g_cal_month), 1);
    const unsigned days = rtc::days_in_month(unsigned(g_cal_year), unsigned(g_cal_month));
    for (unsigned d = 1; d <= days; ++d) {
        const unsigned cell = first + d - 1;
        const int64_t x = gx + int64_t(cell % 7) * kCellW, y = gy + 16 + int64_t(cell / 7) * kCellH;
        const bool today = int(t.year) == g_cal_year && int(t.month) == g_cal_month && t.day == d;
        if (today) fb.fill_rect(x + 4, y - 3, kCellW - 8, kCellH - 4, {255, 140, 60});
        Text s; s << uint64_t(d);
        fb.draw_text(x + (d < 10 ? 16 : 12), y + 3, s.c_str(), today ? Color{255, 255, 255} : (cell % 7 >= 5 ? kPanelAccent : kPanelText), 1);
    }

    // Налаштування часу.
    const int64_t sy = gy + 16 + 6 * kCellH + 8;
    fb.fill_rect(16, sy, fb.width() - 32, 1, {70, 64, 96});
    const int off = rtc::zone_offset_min();
    Text z; z << "Time zone: UTC" << (off < 0 ? "-" : "+") << uint64_t((off < 0 ? -off : off) / 60);
    if (rtc::zone_dst()) z << (rtc::dst_active() ? " (+1 summer)" : "");
    fb.draw_text(16, sy + 14, z.c_str(), kPanelText, 1);
    panel_button(fb, 236, sy + 8, 28, "-");
    panel_button(fb, 268, sy + 8, 28, "+");
    fb.draw_text(16, sy + 44, "Summer time (EU)", kPanelText, 1);
    panel_button(fb, 236, sy + 38, 60, rtc::zone_dst() ? "On" : "Off", rtc::zone_dst());
    fb.draw_text(16, sy + 74, "Adjust clock", kPanelText, 1);
    panel_button(fb, 128, sy + 68, 40, "-1h");
    panel_button(fb, 172, sy + 68, 40, "+1h");
    panel_button(fb, 220, sy + 68, 36, "-1m");
    panel_button(fb, 260, sy + 68, 36, "+1m");
}

bool clock_panel_click(int64_t x, int64_t y) {
    const int64_t w = 312;
    if (hit(x, y, 16, kCalTop, 28)) { if (--g_cal_month < 1) { g_cal_month = 12; --g_cal_year; } return true; }
    if (hit(x, y, w - 44, kCalTop, 28)) { if (++g_cal_month > 12) { g_cal_month = 1; ++g_cal_year; } return true; }
    const int64_t sy = kCalTop + 30 + 16 + 6 * kCellH + 8;
    const int off = rtc::zone_offset_min();
    bool zone = false;
    if (hit(x, y, 236, sy + 8, 28)) { rtc::set_zone(off - 60, rtc::zone_dst()); zone = true; }
    if (hit(x, y, 268, sy + 8, 28)) { rtc::set_zone(off + 60, rtc::zone_dst()); zone = true; }
    if (hit(x, y, 236, sy + 38, 60)) { rtc::set_zone(off, !rtc::zone_dst()); zone = true; }
    if (hit(x, y, 128, sy + 68, 40)) rtc::adjust_minutes(-60);
    if (hit(x, y, 172, sy + 68, 40)) rtc::adjust_minutes(60);
    if (hit(x, y, 220, sy + 68, 36)) rtc::adjust_minutes(-1);
    if (hit(x, y, 260, sy + 68, 36)) rtc::adjust_minutes(1);
    if (zone) save_autostart();
    return true;
}

} // namespace

// ---- Запуск робочого столу ---------------------------------------------------------
// ---- Звук у треї: значок, панель із повзунком, колесо миші, клавіші гучності ----
int sound_state() {
    if (!hda::ready()) return 0;
    if (hda::muted() || hda::volume() == 0) return 1;
    const int v = hda::volume();
    return v < 34 ? 2 : v < 67 ? 3 : 4;
}

constexpr int64_t kSndPanelW = 300, kSndPanelH = 150, kSliderY = 56;

void draw_sound_panel(Framebuffer& fb) {
    const int64_t w = fb.width();
    fb.draw_text(16, 14, "Sound", kPanelText, 2);
    if (!hda::ready()) {
        fb.draw_text(16, 52, "No sound device found.", kPanelDim, 1);
        return;
    }
    Text pct;
    if (hda::muted()) pct << "off"; else pct << uint64_t(hda::volume()) << "%";
    { int64_t n = 0; while (pct.c_str()[n]) ++n; fb.draw_text(w - 16 - n * 16, 14, pct.c_str(), kPanelAccent, 2); }
    // Повзунок
    const int64_t bar_w = w - 32;
    const int64_t fill = bar_w * hda::volume() / 100;
    fb.fill_rect(16, kSliderY, bar_w, 8, {50, 54, 76});
    fb.fill_rect(16, kSliderY, fill, 8, hda::muted() ? Color{120, 115, 140} : Color{255, 150, 60});
    fb.fill_rect(16 + fill - 5, kSliderY - 6, 10, 20, {255, 255, 255});
    // Кнопки
    fb.fill_rect(16, 88, 120, 26, hda::muted() ? Color{255, 140, 60} : Color{70, 66, 100});
    fb.draw_text(hda::muted() ? 28 : 44, 97, hda::muted() ? "Sound on" : "Mute", {255, 255, 255}, 1);
    fb.fill_rect(148, 88, 120, 26, {70, 66, 100});
    fb.draw_text(176, 97, "Test beep", {255, 255, 255}, 1);
    fb.draw_text(16, 128, "Tip: mouse wheel over the icon", kPanelDim, 1);
}

void sound_changed() { save_autostart(); }

bool sound_panel_click(int64_t x, int64_t y) {
    if (!hda::ready()) return false;
    if (y >= kSliderY - 12 && y < kSliderY + 20) {
        int64_t v = (x - 16) * 100 / (kSndPanelW - 32);
        v = (v + 2) / 5 * 5;                          // кроком 5%
        hda::set_volume(int(v < 0 ? 0 : v > 100 ? 100 : v));
        sound_changed();
        return true;
    }
    if (hit(x, y, 16, 88, 120, 26)) { hda::set_muted(!hda::muted()); return true; }
    if (hit(x, y, 148, 88, 120, 26)) { hda::beep(660, 150); return false; }
    return false;
}

void sound_wheel(int dir) {
    if (!hda::ready()) return;
    hda::set_volume(hda::volume() + dir * 5);
    sound_changed();
}

// Клавіші гучності ThinkPad SL (сповіщення ATK від ACPI).
void volume_key(uint32_t code) {
    if (code != 0x30 && code != 0x31 && code != 0x32) return;
    if (code == 0x32) hda::set_muted(!hda::muted());
    else { hda::set_volume(hda::volume() + (code == 0x30 ? 10 : -10)); sound_changed(); }   // зміна гучності знімає "без звуку"
    Text t;
    if (hda::muted()) t << "Sound off (mute)"; else t << uint64_t(hda::volume()) << "%";
    gui::desktop.notify("Volume", t.c_str());
    if (!hda::muted()) hda::beep(880, 60);            // коротке "тук" — чутно, яка гучність
}

// ---- Форми: перейменування, налаштування мережі -------------------------------------------
// Вікно ядра з кількома полями введення. Клавіші приносить робочий стіл (desktop_keys).
namespace {

class FormWindow : public gui::Window {
public:
    static constexpr int kMaxFields = 5, kLen = 40;
    static constexpr int64_t kW = 460;
    using Done = void (*)(FormWindow& f, int button);    // button: 0 — Save, 1 — Cancel, 2 — третя кнопка

    FormWindow() : Window("Settings", 200, 120, kW, 300, true) {}

    void setup(const char* title, const char* heading, int n, const char* const* labels, bool with_mode,
               const char* extra_button, Done done) {
        set_title(title);
        copy(heading_, heading, 60);
        nfields = n < kMaxFields ? n : kMaxFields;
        for (int i = 0; i < nfields; ++i) { copy(labels_[i], labels[i], 20); value[i][0] = 0; }
        with_mode_ = with_mode;
        mode_static = false;
        copy(extra_, extra_button ? extra_button : "", 16);
        done_ = done;
        focus = first_enabled();
        error_[0] = 0;
        refresh();
    }
    void set_value(int i, const char* v) { if (i >= 0 && i < nfields) { copy(value[i], v, kLen); refresh(); } }
    void set_error(const char* e) { copy(error_, e, 60); refresh(); }
    bool field_enabled(int i) const { return !with_mode_ || mode_static || i == nfields - 1; }   // DHCP: лише DNS

    bool wants_keys() const override { return true; }
    bool desktop_keys() const override { return true; }
    bool take_dirty(gui::Rect& r) override { if (!dirty_) return false; dirty_ = false; r = dirty_rect_; return true; }

    void on_key(int k) override {
        if (k == 27) { finish(1); return; }
        if (k == '\n') { finish(0); return; }
        if (k == '\t' || k == keyboard::KeyDown) { next(1); return; }
        if (k == keyboard::KeyUp) { next(-1); return; }
        if (focus < 0) return;
        char* v = value[focus];
        int n = 0; while (v[n]) ++n;
        if (k == '\b') {
            while (n > 0 && (uint8_t(v[n - 1]) & 0xC0) == 0x80) --n;   // UTF-8: усю літеру
            if (n > 0) --n;
            v[n] = 0;
        } else if (k >= 32 && k < 127 && n < kLen - 1) { v[n++] = char(k); v[n] = 0; }
        else if (k >= 0x400 && k < 0x500 && n < kLen - 2) { v[n++] = char(0xC0 | (k >> 6)); v[n++] = char(0x80 | (k & 63)); v[n] = 0; }
        else return;
        refresh();
    }

    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) override {
        if (kind != MouseDown) return;
        if (with_mode_ && y >= mode_y() && y < mode_y() + 30) {
            if (x >= 20 && x < 220) mode_static = false;
            else if (x >= 228 && x < 428) mode_static = true;
            if (!field_enabled(focus)) focus = first_enabled();
            refresh();
            return;
        }
        for (int i = 0; i < nfields; ++i)
            if (y >= field_y(i) && y < field_y(i) + 28 && field_enabled(i)) { focus = i; refresh(); return; }
        const int64_t by = buttons_y();
        if (y >= by && y < by + 32) {
            if (x >= kW - 220 && x < kW - 120) finish(0);
            else if (x >= kW - 112 && x < kW - 12) finish(1);
            else if (extra_[0] && x >= 16 && x < 176) finish(2);
        }
    }
    bool on_close() override { finish(1); return true; }

    char value[kMaxFields][kLen];
    int nfields = 0, focus = 0, tag = 0;
    bool mode_static = false;
    char key[40] = {};                                    // що налаштовуємо (назва мережі)

private:
    static void copy(char* d, const char* s, int cap) { int i = 0; for (; s && s[i] && i < cap - 1; ++i) d[i] = s[i]; d[i] = 0; }
    int64_t mode_y() const { return 52; }
    int64_t field_y(int i) const { return (with_mode_ ? 96 : 56) + i * 38; }
    int64_t buttons_y() const { return field_y(nfields) + 14; }
    int64_t height() const { return buttons_y() + 48; }
    int first_enabled() const { for (int i = 0; i < nfields; ++i) if (field_enabled(i)) return i; return -1; }
    void next(int d) {
        if (!nfields) return;
        int f = focus;
        for (int k = 0; k < nfields; ++k) { f = (f + d + nfields) % nfields; if (field_enabled(f)) break; }
        focus = f;
        refresh();
    }
    void finish(int button) {
        if (done_) done_(*this, button);
    }
    void refresh() {
        if (int64_t(content().height()) != height()) resize(kW, height());
        Framebuffer& c = content();
        const Color bg{30, 28, 44}, text{220, 218, 240}, dim{150, 146, 180}, hot{255, 140, 60};
        c.fill(bg);
        c.draw_text(20, 18, heading_, {255, 255, 255}, 2);
        if (with_mode_) {
            c.fill_rect(20, uint64_t(mode_y()), 200, 30, mode_static ? Color{70, 64, 96} : hot);
            c.draw_text(36, uint64_t(mode_y() + 11), "Automatic (DHCP)", {255, 255, 255}, 1);
            c.fill_rect(228, uint64_t(mode_y()), 200, 30, mode_static ? hot : Color{70, 64, 96});
            c.draw_text(260, uint64_t(mode_y() + 11), "Manual address", {255, 255, 255}, 1);
        }
        for (int i = 0; i < nfields; ++i) {
            const int64_t y = field_y(i);
            const bool on = field_enabled(i);
            c.draw_text(20, uint64_t(y + 10), labels_[i], on ? text : dim, 1);
            c.fill_rect(150, uint64_t(y), kW - 170, 28, on ? Color{18, 17, 28} : Color{36, 34, 50});
            if (i == focus) c.fill_rect(150, uint64_t(y + 26), kW - 170, 2, hot);
            c.draw_text(158, uint64_t(y + 6), value[i], on ? Color{255, 255, 255} : dim, 2);
            if (i == focus) {
                int w = 0; for (const char* p = value[i]; *p; ++p) if ((uint8_t(*p) & 0xC0) != 0x80) ++w;
                c.fill_rect(uint64_t(158 + w * 16 + 1), uint64_t(y + 5), 2, 18, hot);
            }
        }
        const int64_t by = buttons_y();
        if (error_[0]) c.draw_text(20, uint64_t(by - 12), error_, {255, 120, 110}, 1);
        if (extra_[0]) { c.fill_rect(16, uint64_t(by), 160, 32, {70, 64, 96}); c.draw_text(28, uint64_t(by + 12), extra_, text, 1); }
        c.fill_rect(kW - 220, uint64_t(by), 100, 32, hot);
        c.draw_text(kW - 194, uint64_t(by + 9), "Save", {255, 255, 255}, 2);
        c.fill_rect(kW - 112, uint64_t(by), 100, 32, {70, 64, 96});
        c.draw_text(kW - 102, uint64_t(by + 9), "Cancel", {255, 255, 255}, 2);
        mark_dirty({0, 0, kW, height()});
    }

    char heading_[60] = {}, labels_[kMaxFields][20] = {}, extra_[16] = {}, error_[60] = {};
    bool with_mode_ = false;
    Done done_ = nullptr;
};

FormWindow* g_form = nullptr;

void show_form() {
    if (!g_form) {
        g_form = new FormWindow();
        g_form->visible = false;
        gui::desktop.add(g_form);
        if (g_form->visible) gui::desktop.toggle(g_form);
    }
    const gui::Rect a = gui::desktop.screen_rect();
    g_form->move_to(a.x + (a.w - FormWindow::kW) / 2, a.y + 90);
    gui::desktop.show(g_form);
}
void hide_form() { if (g_form && g_form->visible) gui::desktop.toggle(g_form); }

// ---- Перейменування програми (меню "Zoria" і ярлики) ----
void rename_done(FormWindow& f, int button) {
    if (button == 0) gui::desktop.rename_app(f.tag, f.value[0]);
    if (button == 2) gui::desktop.rename_app(f.tag, "");              // початкова назва
    gui::desktop.defer(hide_form);
}
int g_rename_app = 0;
char g_rename_cur[24];
void rename_show() {
    static const char* const labels[] = {"Name"};
    if (!g_form) show_form();
    g_form->setup("Rename", "New name for the program", 1, labels, false, "Original name", rename_done);
    g_form->tag = g_rename_app;
    g_form->set_value(0, g_rename_cur);
    show_form();
}
void rename_hook(int app, const char* current) {
    g_rename_app = app;
    int i = 0; for (; current[i] && i < 23; ++i) g_rename_cur[i] = current[i];
    g_rename_cur[i] = 0;
    gui::desktop.defer(rename_show);
}

// ---- Налаштування мережі: DHCP або вручну, свій DNS --------------------------------------
// Файл <config>/netcfg, рядок на мережу: назва \t A|M \t адреса \t маска \t шлюз \t DNS.
struct NetCfg { char key[40]; net::Manual m; };
NetCfg g_netcfg[16];
int g_netcfg_count = 0;
bool g_netcfg_loaded = false;

void netcfg_path(char* out) {
    int n = 0;
    for (; g_config_dir[n]; ++n) out[n] = g_config_dir[n];
    const char* f = "/netcfg";
    for (int k = 0; f[k]; ++k) out[n++] = f[k];
    out[n] = 0;
}

bool same_str(const char* a, const char* b) { while (*a && *a == *b) { ++a; ++b; } return *a == *b; }

void netcfg_load() {
    g_netcfg_loaded = true;
    g_netcfg_count = 0;
    if (!g_config_dir[0]) return;
    char path[64], buf[2048];
    netcfg_path(path);
    const int64_t n = vfs::read(path, 0, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = 0;
    for (int64_t i = 0; i < n && g_netcfg_count < 16;) {
        char cols[6][40] = {};
        int c = 0, k = 0;
        while (i < n && buf[i] != '\n') {
            if (buf[i] == '\t') { if (c < 5) ++c; k = 0; }
            else if (k < 39) { cols[c][k++] = buf[i]; cols[c][k] = 0; }
            ++i;
        }
        ++i;
        if (c < 5 || !cols[0][0]) continue;
        NetCfg& e = g_netcfg[g_netcfg_count++];
        int q = 0; for (; cols[0][q] && q < 39; ++q) e.key[q] = cols[0][q]; e.key[q] = 0;
        e.m = {};
        e.m.static_ip = cols[1][0] == 'M';
        net::parse_ip(cols[2], e.m.ip);
        net::parse_ip(cols[3], e.m.mask);
        net::parse_ip(cols[4], e.m.gateway);
        net::parse_ip(cols[5], e.m.dns);
    }
}

void netcfg_save() {
    if (!g_config_dir[0]) return;
    char path[64], text[2048];
    netcfg_path(path);
    int n = 0;
    auto put = [&](const char* s) { while (*s && n < 2040) text[n++] = *s++; };
    for (int i = 0; i < g_netcfg_count; ++i) {
        const NetCfg& e = g_netcfg[i];
        char a[16];
        put(e.key); put("\t"); put(e.m.static_ip ? "M" : "A");
        put("\t"); if (e.m.ip) { net::format_ip(e.m.ip, a); put(a); }
        put("\t"); if (e.m.mask) { net::format_ip(e.m.mask, a); put(a); }
        put("\t"); if (e.m.gateway) { net::format_ip(e.m.gateway, a); put(a); }
        put("\t"); if (e.m.dns) { net::format_ip(e.m.dns, a); put(a); }
        put("\n");
    }
    vfs::mkdir(g_config_dir);
    vfs::Entry st;
    if (!vfs::stat(path, st)) { if (!vfs::create(path)) return; }
    else vfs::truncate(path);
    if (n) vfs::write(path, 0, text, uint64_t(n));
}

NetCfg* netcfg_find(const char* key) {
    if (!g_netcfg_loaded) netcfg_load();
    for (int i = 0; i < g_netcfg_count; ++i) if (same_str(g_netcfg[i].key, key)) return &g_netcfg[i];
    return nullptr;
}

// Яка мережа зараз: назва Wi-Fi або "(wired)".
const char* current_net_key() {
    if (wifi::connected()) return wifi::connected_ssid();
    return net::config().link ? "(wired)" : "";
}

char g_applied_key[40] = "\x01";              // для якої мережі вже застосовано ручні налаштування
void net_watch() {                             // раз на секунду: підключились до іншої мережі — свої налаштування
    const char* key = current_net_key();
    if (same_str(key, g_applied_key)) return;
    int i = 0; for (; key[i] && i < 39; ++i) g_applied_key[i] = key[i]; g_applied_key[i] = 0;
    const NetCfg* e = key[0] ? netcfg_find(key) : nullptr;
    const net::Manual now = net::manual();
    const net::Manual want = e ? e->m : net::Manual{};
    if (now.static_ip != want.static_ip || now.ip != want.ip || now.mask != want.mask || now.gateway != want.gateway || now.dns != want.dns)
        net::set_manual(want);
}

void netform_done(FormWindow& f, int button) {
    if (button == 1) { gui::desktop.defer(hide_form); return; }
    if (button == 2) {                         // "Automatic" — забути ручні налаштування
        for (int i = 0; i < g_netcfg_count; ++i)
            if (same_str(g_netcfg[i].key, f.key)) { g_netcfg[i] = g_netcfg[--g_netcfg_count]; break; }
        netcfg_save();
        g_applied_key[0] = 1; g_applied_key[1] = 0;
        gui::desktop.defer(hide_form);
        gui::desktop.notify("Network", "Back to automatic settings.");
        return;
    }
    net::Manual m{};
    m.static_ip = f.mode_static;
    const char* names[4] = {"address", "mask", "gateway", "DNS"};
    uint32_t* dst[4] = {&m.ip, &m.mask, &m.gateway, &m.dns};
    for (int i = 0; i < 4; ++i) {
        if (!f.field_enabled(i) || !f.value[i][0]) continue;
        if (!net::parse_ip(f.value[i], *dst[i])) {
            static char err[60];
            Text t; t << "The " << names[i] << " should look like 192.168.1.10";
            int k = 0; for (const char* p = t.c_str(); *p && k < 59; ++p) err[k++] = *p; err[k] = 0;
            f.set_error(err);
            return;
        }
    }
    if (m.static_ip && (!m.ip || !m.gateway)) { f.set_error("A manual address needs an address and a gateway"); return; }
    if (m.static_ip && !m.mask) m.mask = 0x00FFFFFFu;
    NetCfg* e = netcfg_find(f.key);
    if (!e && g_netcfg_count < 16) {
        e = &g_netcfg[g_netcfg_count++];
        int i = 0; for (; f.key[i] && i < 39; ++i) e->key[i] = f.key[i]; e->key[i] = 0;
    }
    if (e) e->m = m;
    netcfg_save();
    g_applied_key[0] = 1; g_applied_key[1] = 0;   // застосувати зараз, якщо це поточна мережа
    gui::desktop.defer(hide_form);
    gui::desktop.notify("Network", "Settings saved.");
}

char g_netform_key[40];
void netform_show() {
    static const char* const labels[] = {"IP address", "Subnet mask", "Gateway", "DNS server"};
    if (!g_form) show_form();
    Text h; h << (same_str(g_netform_key, "(wired)") ? "Wired network" : g_netform_key);
    g_form->setup("Network settings", h.c_str(), 4, labels, true, "Forget settings", netform_done);
    int i = 0; for (; g_netform_key[i] && i < 39; ++i) g_form->key[i] = g_netform_key[i]; g_form->key[i] = 0;
    const NetCfg* e = netcfg_find(g_netform_key);
    const net::Config c = net::config();
    const bool here = same_str(current_net_key(), g_netform_key);
    char a[16];
    if (e) {
        g_form->mode_static = e->m.static_ip;
        if (e->m.ip) { net::format_ip(e->m.ip, a); g_form->set_value(0, a); }
        if (e->m.mask) { net::format_ip(e->m.mask, a); g_form->set_value(1, a); }
        if (e->m.gateway) { net::format_ip(e->m.gateway, a); g_form->set_value(2, a); }
        if (e->m.dns) { net::format_ip(e->m.dns, a); g_form->set_value(3, a); }
    } else if (here && c.configured) {         // підказка: що зараз видав DHCP
        net::format_ip(c.ip, a); g_form->set_value(0, a);
        net::format_ip(c.mask, a); g_form->set_value(1, a);
        net::format_ip(c.gateway, a); g_form->set_value(2, a);
    }
    if (!g_form->mode_static && !g_form->field_enabled(g_form->focus)) g_form->focus = 3;
    g_form->set_error(here ? "" : "Applied when Zoria connects to this network");
    show_form();
}

void net_context(int ctx) {                    // права кнопка в меню Wi-Fi
    const char* key = "(wired)";
    static wifi::Network nets[16];
    if (ctx < 100) {
        const int n = wifi::networks(nets, 16);
        if (ctx >= n || !nets[ctx].ssid[0]) return;
        key = nets[ctx].ssid;
    }
    int i = 0; for (; key[i] && i < 39; ++i) g_netform_key[i] = key[i]; g_netform_key[i] = 0;
    netform_show();
}

// ---- Робочий стіл і клавіатура: файл <config>/desktop ----------------------------------
void desktop_path(char* out) {
    int n = 0;
    for (; g_config_dir[n]; ++n) out[n] = g_config_dir[n];
    const char* f = "/desktop";
    for (int k = 0; f[k]; ++k) out[n++] = f[k];
    out[n] = 0;
}

void desktop_save() {
    if (!g_config_dir[0]) return;
    static char text[2048];
    int n = gui::desktop.save_config(text, 1900);
    Text k;
    k << "kbd=" << uint64_t(keyboard::switch_mode()) << "," << uint64_t(keyboard::repeat_delay()) << "," << uint64_t(keyboard::repeat_rate()) << "\n";
    k << "wifi=" << uint64_t(wifi::adapter_mode()) << "\n";
    char cap_line[24];
    capture::settings_text(cap_line, sizeof(cap_line));
    k << cap_line;
    const gpu::Options go = gpu::options();                    // gpu=vsync,блітер,дзеркало
    k << "gpu=" << uint64_t(go.vsync) << "," << uint64_t(go.blitter) << "," << uint64_t(go.mirror) << "," << uint64_t(go.extend) << "\n";
    if (gpu::active()) {                                       // disp=вбудований Ш,В,монітор Ш,В
        const gpu::Mode pm = gpu::panel_target();
        int ew, eh; gpu::ext_wanted(ew, eh);
        k << "disp=" << uint64_t(pm.w) << "," << uint64_t(pm.h) << "," << uint64_t(ew) << "," << uint64_t(eh) << "," << uint64_t(gpu::ext_port_wanted() + 1) << "\n";
    }
    for (const char* p = k.c_str(); *p && n < 2040; ++p) text[n++] = *p;
    char path[64];
    desktop_path(path);
    vfs::mkdir(g_config_dir);
    vfs::Entry st;
    if (!vfs::stat(path, st)) { if (!vfs::create(path)) return; }
    else vfs::truncate(path);
    vfs::write(path, 0, text, uint64_t(n));
}

void desktop_load() {
    if (!g_config_dir[0]) return;
    static char text[2048];
    char path[64];
    desktop_path(path);
    const int64_t n = vfs::read(path, 0, text, sizeof(text) - 1);
    if (n <= 0) return;
    text[n] = 0;
    gui::desktop.load_config(text, int(n));
    for (int64_t i = 0; i + 4 < n; ++i)                  // kbd=перемикач,затримка,швидкість
        if ((i == 0 || text[i - 1] == '\n') && text[i] == 'k' && text[i + 1] == 'b' && text[i + 2] == 'd' && text[i + 3] == '=') {
            int v[3] = {0, 1, 1}, c = 0;
            for (int64_t k = i + 4; k < n && text[k] != '\n' && c < 3; ++k) {
                if (text[k] == ',') { ++c; continue; }
                if (text[k] >= '0' && text[k] <= '9') v[c] = text[k] - '0';
            }
            keyboard::set_switch_mode(v[0]);
            if (v[1] != 1 || v[2] != 1) keyboard::set_repeat(v[1], v[2]);
        }
    for (int64_t i = 0; i + 5 < n; ++i)                  // wifi=адаптер (0 сам, 1 вбудований, 2 USB)
        if ((i == 0 || text[i - 1] == '\n') && text[i] == 'w' && text[i + 1] == 'i' && text[i + 2] == 'f' && text[i + 3] == 'i' && text[i + 4] == '=')
            if (text[i + 5] >= '0' && text[i + 5] <= '2') wifi::set_adapter_mode(text[i + 5] - '0');
    for (int64_t i = 0; i + 4 < n; ++i)                  // cap=налаштування знімків
        if ((i == 0 || text[i - 1] == '\n') && text[i] == 'c' && text[i + 1] == 'a' && text[i + 2] == 'p' && text[i + 3] == '=')
            capture::load_settings(text + i + 4);
    for (int64_t i = 0; i + 9 < n; ++i)                  // gpu=1,1,1
        if ((i == 0 || text[i - 1] == '\n') && text[i] == 'g' && text[i + 1] == 'p' && text[i + 2] == 'u' && text[i + 3] == '=') {
            gpu::Options o;
            o.vsync = text[i + 4] != '0'; o.blitter = text[i + 6] != '0'; o.mirror = text[i + 8] != '0';
            o.extend = i + 10 < n && text[i + 9] == ',' && text[i + 10] == '1';
            gpu::set_options(o);
        }
    for (int64_t i = 0; i + 5 < n; ++i)                  // disp=1280,800,1920,1080
        if ((i == 0 || text[i - 1] == '\n') && text[i] == 'd' && text[i + 1] == 'i' && text[i + 2] == 's' && text[i + 3] == 'p' && text[i + 4] == '=') {
            int v[5] = {0, 0, 0, 0, 0}, k = 0;
            for (int64_t j = i + 5; j < n && text[j] != '\n' && k < 5; ++j) {
                if (text[j] == ',') { ++k; continue; }
                if (text[j] >= '0' && text[j] <= '9') v[k] = v[k] * 10 + (text[j] - '0');
            }
            gpu::set_ext_mode(v[2], v[3]);
            gpu::set_ext_port(v[4] - 1);
            if (v[0] && v[1]) gpu::set_panel_mode(v[0], v[1]);
        }
}

// ---- Свої програми в автозапуску: файл <config>/startup, команда на рядок -----------------
char g_startup[6][64];
int g_startup_count = 0;
bool g_startup_loaded = false;

void startup_path(char* out) {
    int n = 0;
    for (; g_config_dir[n]; ++n) out[n] = g_config_dir[n];
    const char* f = "/startup";
    for (int k = 0; f[k]; ++k) out[n++] = f[k];
    out[n] = 0;
}

void startup_load() {
    g_startup_loaded = true;
    g_startup_count = 0;
    if (!g_config_dir[0]) return;
    char path[64], buf[512];
    startup_path(path);
    const int64_t n = vfs::read(path, 0, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    for (int64_t i = 0; i < n && g_startup_count < 6;) {
        int k = 0;
        while (i < n && buf[i] != '\n') { if (k < 63 && buf[i] != '\r') g_startup[g_startup_count][k++] = buf[i]; ++i; }
        ++i;
        g_startup[g_startup_count][k] = 0;
        if (k) ++g_startup_count;
    }
}

void startup_save() {
    if (!g_config_dir[0]) return;
    char path[64], text[512];
    startup_path(path);
    int n = 0;
    for (int i = 0; i < g_startup_count; ++i) {
        for (const char* p = g_startup[i]; *p && n < 500; ++p) text[n++] = *p;
        text[n++] = '\n';
    }
    vfs::mkdir(g_config_dir);
    vfs::Entry st;
    if (!vfs::stat(path, st)) { if (!vfs::create(path)) return; }
    else vfs::truncate(path);
    if (n) vfs::write(path, 0, text, uint64_t(n));
}

int startup_count() { if (!g_startup_loaded) startup_load(); return g_startup_count; }
const char* startup_cmd(int i) { return i >= 0 && i < g_startup_count ? g_startup[i] : ""; }
void startup_remove(int i) {
    if (i < 0 || i >= g_startup_count) return;
    for (int k = i; k + 1 < g_startup_count; ++k) for (int q = 0; q < 64; ++q) g_startup[k][q] = g_startup[k + 1][q];
    --g_startup_count;
    startup_save();
}

// "notes" -> /initrd/bin/notes; "/home/prog" — як є. true, якщо такий файл є.
bool startup_resolve(const char* cmd, char* path, char* args) {
    char prog[64];
    int k = 0;
    while (cmd[k] == ' ') ++cmd;
    while (cmd[k] && cmd[k] != ' ' && k < 63) { prog[k] = cmd[k]; ++k; }
    prog[k] = 0;
    if (!k) return false;
    int n = 0;
    if (prog[0] != '/') { const char* b = "/initrd/bin/"; for (; *b; ++b) path[n++] = *b; }
    for (int i = 0; prog[i] && n < vfs::kMaxPath - 1; ++i) path[n++] = prog[i];
    path[n] = 0;
    // аргументи для програми: ім'я + решта рядка
    const char* base = prog;
    for (const char* p = prog; *p; ++p) if (*p == '/') base = p + 1;
    int a = 0;
    for (; base[a] && a < 200; ++a) args[a] = base[a];
    for (const char* p = cmd + k; *p && a < 250; ++p) args[a++] = *p;
    args[a] = 0;
    vfs::Entry e;
    return vfs::stat(path, e) && !e.is_dir;
}

void startup_run() {
    startup_load();
    for (int i = 0; i < g_startup_count; ++i) {
        char path[vfs::kMaxPath], args[256];
        if (startup_resolve(g_startup[i], path, args)) shell::spawn_detached(path, args, "/home");
    }
}

void settings_changed();
void startup_form_done(FormWindow& f, int button) {
    if (button != 0) { gui::desktop.defer(hide_form); return; }
    char cmd[64];
    int n = 0;
    for (const char* p = f.value[0]; *p && n < 62; ++p) cmd[n++] = *p;
    if (f.value[1][0] && n < 62) { cmd[n++] = ' '; for (const char* p = f.value[1]; *p && n < 63; ++p) cmd[n++] = *p; }
    cmd[n] = 0;
    char path[vfs::kMaxPath], args[256];
    if (!startup_resolve(cmd, path, args)) { f.set_error("No such program (try: notes, files, web, /home/myprog)"); return; }
    if (startup_count() >= 6) { f.set_error("At most 6 programs"); return; }
    for (int q = 0; q < 64; ++q) g_startup[g_startup_count][q] = q <= n ? cmd[q] : 0;
    ++g_startup_count;
    startup_save();
    gui::desktop.defer(hide_form);
    settings_changed();
}

void startup_add_show() {
    static const char* const labels[] = {"Program", "Arguments"};
    if (!g_form) show_form();
    g_form->setup("Add to startup", "Program to open at start", 2, labels, false, nullptr, startup_form_done);
    g_form->set_error("A name from /initrd/bin (notes, files...) or a full path");
    show_form();
}
void startup_add_form() { gui::desktop.defer(startup_add_show); }

// ---- Меню Limine при старті --------------------------------------------------------------
volatile int g_bootmenu = -1;                  // -1 невідомо, 0 видно, 1 сховано
int bootmenu_state() { if (g_bootmenu < 0 && !false) g_bootmenu = installer::boot_menu_hidden(0) ? 1 : 0; return g_bootmenu; }
volatile bool g_bootmenu_busy = false;
const char* volatile g_bootmenu_msg = "";
void bootmenu_log(const char* s) { g_bootmenu_msg = s; }
void bootmenu_thread(void* arg) {
    const bool hidden = arg != nullptr;
    const bool ok = installer::set_boot_menu(0, hidden, bootmenu_log);
    g_bootmenu = installer::boot_menu_hidden(0) ? 1 : 0;
    g_bootmenu_msg = ok ? "Saved." : "Could not change it (see the message above).";
    g_bootmenu_busy = false;
    if (ok) gui::desktop.notify("Boot menu", hidden ? "Hidden. Press any key while the laptop starts to show it." : "Shown for 5 seconds at start.");
}
bool bootmenu_busy() { return g_bootmenu_busy; }
const char* bootmenu_msg() { return g_bootmenu_msg; }
void bootmenu_set(bool hidden) {
    if (g_bootmenu_busy) return;
    g_bootmenu_busy = true;
    g_bootmenu_msg = "Writing the boot partition...";
    sched::spawn("bootmenu", bootmenu_thread, hidden ? reinterpret_cast<void*>(1) : nullptr, false);
}

} // namespace

void start_desktop(Framebuffer* screen) {
    gui::desktop.init(screen, "v" ZORIA_VERSION);
    const int64_t sw = int64_t(screen->width()), sh = int64_t(screen->height());

    // Робочий стіл стартує без терміналу: його відкривають з меню (скільки завгодно).
    (void)sh;
    perms::set_dialog_hook(permission_hook);
    g_sysmon = new SysMonWindow(sw - SysMonWindow::kW - 24, 48);

    g_settings = new SettingsWindow((sw - SettingsWindow::kW) / 2, 120);
    g_settings->visible = false;   // відкривається з меню

    gui::desktop.add(g_settings);
    gui::desktop.add(g_sysmon);

    acpi::set_hotkey_handler(volume_key);
    acpi::set_lid_handler(lid_changed);

    using I = gui::Desktop::Icon;
    using D = gui::Desktop;
    // Меню програм: категорії, як у Cinnamon.
    gui::desktop.add_app("calc", "Calculator", "Add, subtract, multiply", D::CatAccessories, I::Calc, menu_calc);
    gui::desktop.add_app("view", "Images", "View pictures: PNG, JPEG, GIF, BMP, WebP", D::CatAccessories, I::Images, menu_images);
    gui::desktop.add_app("notes", "Notes", "Write and keep text notes", D::CatAccessories, I::Notes, menu_notes);
    gui::desktop.add_app("paint", "Paint", "Draw pictures, save as BMP", D::CatAccessories, I::Paint, menu_paint);
    gui::desktop.add_app("screenshot", "Screenshot", "Capture or record the screen (Win+Shift+5)", D::CatAccessories, I::Display, capture::open_bar);
    capture::set_save_hook(desktop_save);
    gui::desktop.add_app("code", "Code editor", "Write C programs, build with zcc", D::CatDevelopment, I::Code, menu_code);
    gui::desktop.add_app("terminal", "Terminal", "Commands and object tables", D::CatDevelopment, I::Terminal, menu_terminal);
    gui::desktop.add_app("web", "Web", "Browse websites", D::CatInternet, I::Web, menu_web);
    gui::desktop.add_app("files", "Files", "Disks, USB sticks, SD cards", D::CatSystem, I::Files, menu_files);
    gui::desktop.add_app("monitor", "System monitor", "Programs, threads, memory", D::CatSystem, I::Monitor, menu_sysmon);
    gui::desktop.add_app("sysinfo", "System info", "About this computer", D::CatSystem, I::Info, menu_sysinfo);
    gui::desktop.add_app("settings", "Settings", "Display, power, sound, network", D::CatSystem, I::Settings, menu_settings);
    gui::desktop.add_session("Sleep", menu_sleep);
    gui::desktop.add_session("Restart", menu_reboot);
    gui::desktop.add_session("Power off", menu_poweroff);
    // Окреме меню налаштувань (шестерня).
    for (int pg = 0; pg < SettingsWindow::kPages; ++pg) gui::desktop.add_settings_item(kPageNames[pg], kPageIcons[pg], kPageOpen[pg]);
    // Ярлики на столі за замовчуванням (свої — у файлі desktop, читається в run_autostart).
    static const char* const kDefaultIcons[] = {"terminal", "files", "web", "code", "paint", "calc", "monitor", "settings"};
    for (const char* id : kDefaultIcons) gui::desktop.place_icon(id);
    gui::desktop.set_config_hook(desktop_save);
    gui::desktop.set_rename_hook(rename_hook);
    gui::desktop.set_network_context(net_context);
    gui::desktop.set_network_popup(network_popup);
    gui::desktop.set_network_state(network_state);
    usbmsd::set_event_handler(stick_event);
    sdhci::set_event_handler(sd_event);
    wifi::set_event_handler(wifi_event);
    gui::Desktop::TrayPanel bat;
    bat.w = 312; bat.h = 190; bat.draw = draw_battery_panel;
    gui::desktop.set_battery_panel(bat);
    gui::Desktop::TrayPanel clk;
    clk.w = 312; clk.h = 64 + 30 + 16 + 6 * 22 + 8 + 100; clk.draw = draw_clock_panel; clk.click = clock_panel_click;
    gui::desktop.set_clock_panel(clk);
    gui::Desktop::TrayPanel snd;
    snd.w = kSndPanelW; snd.h = kSndPanelH; snd.draw = draw_sound_panel; snd.click = sound_panel_click;
    gui::desktop.set_sound_tray(sound_state, snd, sound_wheel);

    // Системний журнал більше не малює на екран (там тепер робочий стіл).
    g_log_surface = Framebuffer(new uint32_t[912 * 640], 912, 640, 912 * 4);
    g_log_console.init(&g_log_surface, 0, 2);
    g_log_console.flush_hook = nullptr;
}

// Після старту планувальника: відкрити те, що вибрано в "Start at boot".
void run_autostart() {
    load_autostart();
    if (g_scale != 100) gui::desktop.set_scale(g_scale);
    desktop_load();                     // ярлики, назви, розмір меню, клавіатура
    if (g_config_dir[0]) {               // збережені мережі Wi-Fi — поруч з іншими налаштуваннями
        vfs::mkdir(g_config_dir);
        char path[64];
        int n = 0;
        for (; g_config_dir[n]; ++n) path[n] = g_config_dir[n];
        const char* f = "/wifi";
        for (int k = 0; f[k]; ++k) path[n++] = f[k];
        path[n] = 0;
        wifi::set_store(path);
        n = 0;
        for (; g_config_dir[n]; ++n) path[n] = g_config_dir[n];
        const char* pf = "/permissions";
        for (int k = 0; pf[k]; ++k) path[n++] = pf[k];
        path[n] = 0;
        perms::set_store(path);          // "Always allow" — поруч із ключем Wi-Fi, програмам недоступно
    }
    for (const auto& it : g_auto) {
        if (it.key[0] == 'm') { if (!it.on && g_sysmon->visible) gui::desktop.toggle(g_sysmon); }
        else if (!it.on) continue;
        else if (it.key[0] == 't') open_terminal();
        else shell::launch(it.key);
    }
    startup_run();                       // свої програми (Settings > Startup > Add program)
}

SysMonWindow* sysmon() { return g_sysmon; }

} // namespace apps
