#include "version.hpp"
#include "apps.hpp"
#include "sysinfo.hpp"
#include "keyboard.hpp"
#include "smp.hpp"
#include "perms.hpp"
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

namespace apps {
namespace {
bool g_lid_sleep = false;            // засинати, коли закривають кришку (вмикається командою lid on)
void request_sleep();
bool save_autostart();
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
SysMonWindow::SysMonWindow(int64_t x, int64_t y) : Window("System monitor", x, y, 300, 236, true) {
    on_second();
}

void SysMonWindow::on_second() {
    Framebuffer& c = content();
    c.fill({22, 24, 38});
    const Color label{150, 160, 190}, value{255, 255, 255};

    const auto t = rtc::local_now();
    Text time;
    time.two(t.hour) << ":"; time.two(t.minute) << ":"; time.two(t.second);
    c.draw_text(16, 14, time.c_str(), {255, 190, 80}, 3);

    const uint64_t s = timer::ticks() / timer::kHz;
    Text up;
    up << "Uptime " << s / 3600 << "h " << s / 60 % 60 << "m " << s % 60 << "s";
    c.draw_text(16, 54, up.c_str(), value, 2);

    const uint64_t used = pmm::used_pages() * pmm::kPageSize / (1024 * 1024);
    const uint64_t total = pmm::total_pages() * pmm::kPageSize / (1024 * 1024);
    Text ram;
    ram << "RAM " << used << " / " << total << " MB";
    c.draw_text(16, 84, ram.c_str(), value, 2);

    // Смужка використання пам'яті.
    c.fill_rect(16, 110, 268, 10, {50, 54, 76});
    const uint64_t bar = total ? 268 * used / total : 0;
    c.fill_rect(16, 110, bar ? bar : 1, 10, {90, 220, 120});

    Text speed;   // частота процесора і яскравість — те, що впливає на батарею
    const uint32_t mhz = cpufreq::current_mhz();
    if (mhz) speed << "CPU " << uint64_t(mhz) << " MHz";
    else speed << "Heap " << heap::stats().mapped_bytes / 1024 << " KB";
    if (power::backlight_method() != power::Backlight::None) speed << "  *" << uint64_t(power::brightness()) << "%";
    c.draw_text(16, 136, speed.c_str(), label, 2);

    Text cpu;
    cpu << "CPU " << 100 - sched::idle_percent() << "%  Thr " << uint64_t(sched::count());
    c.draw_text(16, 166, cpu.c_str(), {255, 190, 80}, 2);

    acpi::Battery b;
    Text bat;
    if (acpi::battery(b)) {
        bat << "Bat " << uint64_t(b.percent) << "% " << (b.charging ? "charging" : b.on_ac ? "AC" : "");
        if (b.minutes_left) bat << uint64_t(b.minutes_left / 60) << "h" << uint64_t(b.minutes_left % 60) << "m";
    } else {
        bat << (acpi::ready() ? "No battery" : "ACPI...");
    }
    c.draw_text(16, 196, bat.c_str(), {150, 230, 160}, 2);

    mark_dirty({0, 0, int64_t(c.width()), int64_t(c.height())});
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

class SettingsWindow : public gui::Window {
public:
    static constexpr int64_t kW = 660, kH = 420, kSideW = 192;
    enum Page { PDisplay, PPower, PSound, PNetwork, PKeyboard, PStartup, PAbout, kPages };
    SettingsWindow(int64_t x, int64_t y) : Window("Settings", x, y, kW, kH, true) { refresh(); }

    void refresh();
    void open_page(int p) { page_ = p; refresh(); }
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
    Button buttons_[32];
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
void sleep_btn()   { request_sleep(); }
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

constexpr const char* kPageNames[SettingsWindow::kPages] = {"Display", "Power", "Sound", "Network", "Keyboard", "Startup", "About"};
constexpr gui::Desktop::Icon kPageIcons[SettingsWindow::kPages] = {
    gui::Desktop::Icon::Display, gui::Desktop::Icon::Power, gui::Desktop::Icon::Sound, gui::Desktop::Icon::Network,
    gui::Desktop::Icon::Keyboard, gui::Desktop::Icon::Startup, gui::Desktop::Icon::Info};
using PageAction = void (*)();
constexpr PageAction kPageOpen[SettingsWindow::kPages] = {
    settings_page<0>, settings_page<1>, settings_page<2>, settings_page<3>, settings_page<4>, settings_page<5>, settings_page<6>};

void SettingsWindow::button(int64_t x, int64_t y, int64_t w, int64_t h, const char* label, bool active, gui::Desktop::Action a) {
    Framebuffer& c = content();
    c.fill_rect(x, y, w, h, active ? Color{255, 140, 60} : Color{70, 64, 96});
    uint64_t n = 0;
    while (label[n]) ++n;
    const unsigned sc = int64_t(n) * 16 + 8 <= w ? 2 : 1;
    c.draw_text(x + (w - int64_t(n) * 8 * sc) / 2, y + (h - 8 * int64_t(sc)) / 2, label, {255, 255, 255}, sc);
    if (a && nbuttons_ < 32) buttons_[nbuttons_++] = {x, y, w, h, a};
}

void SettingsWindow::heading(int64_t y, const char* text) {
    content().draw_text(kSideW + 20, y, text, {200, 205, 225}, 2);
}

void SettingsWindow::refresh() {
    Framebuffer& c = content();
    const Color dim{150, 146, 180}, text{220, 218, 240};
    nbuttons_ = 0;
    c.fill({30, 28, 44});

    // Бічна панель сторінок.
    c.fill_rect(0, 0, kSideW, kH, {24, 22, 36});
    for (int p = 0; p < kPages; ++p) {
        const int64_t y = 10 + p * 44;
        const bool on = p == page_;
        if (on) { c.fill_rect(6, y, kSideW - 12, 40, {74, 62, 108}); c.fill_rect(6, y, 3, 40, {255, 140, 60}); }
        gui::draw_icon_small(c, 16, y + 6, 28, kPageIcons[p], on ? Color{74, 62, 108} : Color{24, 22, 36});
        c.draw_text(54, y + 12, kPageNames[p], on ? Color{255, 255, 255} : text, 2);
        if (nbuttons_ < 32) buttons_[nbuttons_++] = {6, y, kSideW - 12, 40, kPageOpen[p]};
    }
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
        if (!wifi::present()) c.draw_text(B, 66, wifi::status(), text, 1);
        else if (wifi::connected()) { Text t; t << "connected to " << wifi::connected_ssid(); c.draw_text(B, 66, t.c_str(), text, 1); }
        else if (wifi::connecting()) c.draw_text(B, 66, wifi::connect_status(), text, 1);
        else c.draw_text(B, 66, "not connected", text, 1);
        if (wifi::present()) button(B, 90, 160, 32, wifi::scanning() ? "Searching" : "Search", wifi::scanning(), wifi_scan);
        c.draw_text(X, 150, "Choose a network: click the signal icon", dim, 1);
        c.draw_text(X, 166, "at the right of the top bar.", dim, 1);
        break;
    }
    case PKeyboard: {
        heading(62, "Layout");
        button(B, 54, 112, 32, "English", keyboard::layout() == 0, kbd_en);
        button(B + 120, 54, 132, 32, "Ukrainian", keyboard::layout() == 1, kbd_uk);
        c.draw_text(X, 110, "Switch while typing: Alt+Shift,", dim, 1);
        c.draw_text(X, 126, "or click EN / UK in the top bar.", dim, 1);
        break;
    }
    case PStartup: {
        c.draw_text(X, 50, g_config_dir[0] ? "Programs that open after start (saved on disk):" : "No disk: these choices are not saved.", dim, 1);
        static constexpr PageAction kToggle[] = {auto_toggle<0>, auto_toggle<1>, auto_toggle<2>, auto_toggle<3>, auto_toggle<4>};
        for (int i = 0; i < kAutoCount && i < 5; ++i) {
            const int64_t y = 70 + i * 40;
            c.draw_text(X, y + 10, g_auto[i].label, text, 2);
            button(B, y, 72, 32, g_auto[i].on ? "On" : "Off", g_auto[i].on, kToggle[i]);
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

// ---- Пункти меню "Zoria" ----
void menu_terminal() { open_terminal(); }
void menu_paint()    { shell::launch("paint"); }
void menu_calc()     { shell::launch("calc"); }
void menu_files()    { shell::launch("files"); }
void menu_web()      { shell::launch("web"); }
void menu_code()     { shell::launch("edit"); }
void menu_notes()    { shell::launch("notes"); }
void menu_sysinfo()  { shell::launch("sysinfo"); }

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
    sep();
    const net::Config c = net::config();
    put(info("Wired"));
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

void start_desktop(Framebuffer* screen) {
    gui::desktop.init(screen, "v" ZORIA_VERSION);
    const int64_t sw = int64_t(screen->width()), sh = int64_t(screen->height());

    // Робочий стіл стартує без терміналу: його відкривають з меню (скільки завгодно).
    (void)sh;
    perms::set_dialog_hook(permission_hook);
    g_sysmon = new SysMonWindow(sw - 304 - 16, 48);

    g_settings = new SettingsWindow((sw - SettingsWindow::kW) / 2, 120);
    g_settings->visible = false;   // відкривається з меню

    gui::desktop.add(g_settings);
    gui::desktop.add(g_sysmon);

    acpi::set_hotkey_handler(volume_key);
    acpi::set_lid_handler(lid_changed);

    using I = gui::Desktop::Icon;
    using D = gui::Desktop;
    // Меню програм: категорії, як у Cinnamon.
    gui::desktop.add_app("Calculator", "Add, subtract, multiply", D::CatAccessories, I::Calc, menu_calc);
    gui::desktop.add_app("Notes", "Write and keep text notes", D::CatAccessories, I::Notes, menu_notes);
    gui::desktop.add_app("Paint", "Draw pictures, save as BMP", D::CatAccessories, I::Paint, menu_paint);
    gui::desktop.add_app("Code editor", "Write C programs, build with zcc", D::CatDevelopment, I::Code, menu_code);
    gui::desktop.add_app("Terminal", "Commands and object tables", D::CatDevelopment, I::Terminal, menu_terminal);
    gui::desktop.add_app("Web", "Browse websites", D::CatInternet, I::Web, menu_web);
    gui::desktop.add_app("Files", "Disks, USB sticks, SD cards", D::CatSystem, I::Files, menu_files);
    gui::desktop.add_app("System monitor", "Processor, memory, threads", D::CatSystem, I::Monitor, menu_sysmon);
    gui::desktop.add_app("System info", "About this computer", D::CatSystem, I::Info, menu_sysinfo);
    gui::desktop.add_session("Sleep", menu_sleep);
    gui::desktop.add_session("Restart", menu_reboot);
    gui::desktop.add_session("Power off", menu_poweroff);
    // Окреме меню налаштувань (шестерня).
    for (int pg = 0; pg < SettingsWindow::kPages; ++pg) gui::desktop.add_settings_item(kPageNames[pg], kPageIcons[pg], kPageOpen[pg]);
                     // значки на столі: подвійний клік відкриває
    gui::desktop.add_icon("Terminal", I::Terminal, menu_terminal);
    gui::desktop.add_icon("Files", I::Files, menu_files);
    gui::desktop.add_icon("Web", I::Web, menu_web);
    gui::desktop.add_icon("Code", I::Code, menu_code);
    gui::desktop.add_icon("Paint", I::Paint, menu_paint);
    gui::desktop.add_icon("Calculator", I::Calc, menu_calc);
    gui::desktop.add_icon("Monitor", I::Monitor, menu_sysmon);
    gui::desktop.add_icon("Settings", I::Settings, menu_settings);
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
}

SysMonWindow* sysmon() { return g_sysmon; }

} // namespace apps
