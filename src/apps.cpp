#include "version.hpp"
#include "apps.hpp"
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
#include "usbmsd.hpp"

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
    char path[64], text[128];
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
    static constexpr int64_t kW = 440, kH = 382;
    SettingsWindow(int64_t x, int64_t y) : Window("Settings", x, y, kW, kH, true) { refresh(); }

    void refresh();
    void on_second() override { if (visible) refresh(); }
    bool take_dirty(gui::Rect& r) override {
        if (!dirty_) return false;
        dirty_ = false;
        r = dirty_rect_;
        return true;
    }
    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) override;

private:
    struct Button { int64_t x, y, w, h; const char* label; gui::Desktop::Action action; };
    void button(const Button& b, bool active);
};

SettingsWindow* g_settings = nullptr;

void settings_changed() { if (g_settings) g_settings->refresh(); }
void bright_down() { power::set_brightness(power::brightness() > 15 ? power::brightness() - 10 : 5); settings_changed(); }
void bright_up()   { power::set_brightness(power::brightness() + 10 > 100 ? 100 : power::brightness() + 10); settings_changed(); }
void cpu_auto()    { cpufreq::set_mode(cpufreq::Mode::Auto); settings_changed(); }
void cpu_fast()    { cpufreq::set_mode(cpufreq::Mode::Fast); settings_changed(); }
void cpu_slow()    { cpufreq::set_mode(cpufreq::Mode::Slow); settings_changed(); }
void dim_toggle()  { power::set_dim_enabled(!power::dim_enabled()); settings_changed(); }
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

const struct { int64_t x, y, w, h; const char* label; void (*action)(); } kButtons[] = {
    {200, 14, 40, 32, "-", bright_down},
    {380, 14, 40, 32, "+", bright_up},
    {200, 76, 72, 32, "Auto", cpu_auto},
    {276, 76, 72, 32, "Fast", cpu_fast},
    {352, 76, 72, 32, "Slow", cpu_slow},
    {200, 150, 64, 32, "On", dim_toggle},
    {200, 198, 72, 32, "75%", set_scale<75>},
    {276, 198, 72, 32, "100%", set_scale<100>},
    {352, 198, 72, 32, "125%", set_scale<125>},
    {16, 288, 80, 28, "", auto_toggle<0>},
    {100, 288, 80, 28, "", auto_toggle<1>},
    {184, 288, 80, 28, "", auto_toggle<2>},
    {268, 288, 80, 28, "", auto_toggle<3>},
    {352, 288, 80, 28, "", auto_toggle<4>},
};

void SettingsWindow::button(const Button& b, bool active) {
    Framebuffer& c = content();
    c.fill_rect(b.x, b.y, b.w, b.h, active ? Color{255, 140, 60} : Color{70, 64, 96});
    uint64_t n = 0;
    while (b.label[n]) ++n;
    c.draw_text(b.x + (b.w - int64_t(n) * 16) / 2, b.y + 8, b.label, {255, 255, 255}, 2);
}

void SettingsWindow::refresh() {
    Framebuffer& c = content();
    const Color label{200, 205, 225}, dim{140, 140, 170};
    c.fill({30, 28, 44});

    // Яскравість: [-] смужка [+]
    c.draw_text(16, 22, "Brightness", label, 2);
    const bool have_bl = power::backlight_method() != power::Backlight::None;
    if (have_bl) {
        const unsigned pct = power::brightness();
        button({200, 14, 40, 32, "-", nullptr}, false);
        button({380, 14, 40, 32, "+", nullptr}, false);
        c.fill_rect(248, 26, 124, 8, {50, 54, 76});
        c.fill_rect(248, 26, 124 * pct / 100, 8, {255, 190, 80});
        Text t; t << uint64_t(pct) << "%";
        c.draw_text(248, 40, t.c_str(), dim, 1);
    } else {
        c.draw_text(200, 22, "not available", dim, 2);
    }

    // Частота процесора.
    c.draw_text(16, 84, "CPU speed", label, 2);
    const cpufreq::Info ci = cpufreq::info();
    if (ci.available) {
        button({200, 76, 72, 32, "Auto", nullptr}, ci.mode == cpufreq::Mode::Auto);
        button({276, 76, 72, 32, "Fast", nullptr}, ci.mode == cpufreq::Mode::Fast);
        button({352, 76, 72, 32, "Slow", nullptr}, ci.mode == cpufreq::Mode::Slow);
        Text t; t << "now " << uint64_t(cpufreq::current_mhz()) << " MHz";
        c.draw_text(200, 116, t.c_str(), dim, 1);
    } else {
        c.draw_text(200, 84, "not available", dim, 2);
    }

    // Затемнення екрана.
    c.draw_text(16, 158, "Dim screen", label, 2);
    button({200, 150, 64, 32, power::dim_enabled() ? "On" : "Off", nullptr}, power::dim_enabled());
    c.draw_text(276, 154, "after 1 min idle", dim, 1);
    c.draw_text(276, 166, "on battery", dim, 1);

    // Розмір усього на екрані.
    c.draw_text(16, 206, "Screen size", label, 2);
    const int sc = gui::desktop.scale();
    button({200, 198, 72, 32, "75%", nullptr}, sc == 75);
    button({276, 198, 72, 32, "100%", nullptr}, sc == 100);
    button({352, 198, 72, 32, "125%", nullptr}, sc == 125);

    // Автозапуск: кожна кнопка вмикає/вимикає програму після старту.
    c.draw_text(16, 258, "Start at boot", label, 2);
    c.draw_text(232, 262, g_config_dir[0] ? "(saved on disk)" : "(no disk: not saved)", dim, 1);
    for (int i = 0; i < kAutoCount; ++i) {
        const int64_t x = 16 + i * 84;
        c.fill_rect(x, 288, 80, 28, g_auto[i].on ? Color{255, 140, 60} : Color{70, 64, 96});
        uint64_t n = 0;
        while (g_auto[i].label[n]) ++n;
        c.draw_text(x + (80 - int64_t(n) * 8) / 2, 298, g_auto[i].label, {255, 255, 255}, 1);
    }

    // Відомості.
    c.fill_rect(16, 328, kW - 32, 1, {70, 64, 96});
    Text v; v << "Zoria OS v" << ZORIA_VERSION;
    c.draw_text(16, 340, v.c_str(), label, 1);
    acpi::Battery b;
    if (acpi::battery(b) && b.design && b.full <= b.design) {
        Text h; h << "Battery health " << uint64_t(b.full) * 100 / b.design << "% of design";
        c.draw_text(16, 358, h.c_str(), dim, 1);
    }
    mark_dirty({0, 0, kW, kH});
}

void SettingsWindow::on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) {
    if (kind != MouseDown) return;
    for (const auto& b : kButtons)
        if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) gui::desktop.defer(b.action);
}

// ---- Пункти меню "Zoria" ----
void menu_terminal() { open_terminal(); }
void menu_paint()    { shell::launch("paint"); }
void menu_calc()     { shell::launch("calc"); }
void menu_files()    { shell::launch("files"); }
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

int network_popup(gui::Desktop::PopupItem* items, int max) {
    int n = 0;
    auto put = [&](const gui::Desktop::PopupItem& it) { if (n < max) items[n++] = it; };
    auto sep = [&]() { gui::Desktop::PopupItem s{}; s.separator = true; put(s); };

    put(info("Wi-Fi"));
    put(info("  adapter not found (driver coming soon)"));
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

int network_state() {
    const net::Config c = net::config();
    if (!c.device) return 0;
    return c.configured ? 5 : 1;
}

} // namespace

// ---- Запуск робочого столу ---------------------------------------------------------
void start_desktop(Framebuffer* screen) {
    gui::desktop.init(screen, "v" ZORIA_VERSION);
    const int64_t sw = int64_t(screen->width()), sh = int64_t(screen->height());

    // Робочий стіл стартує без терміналу: його відкривають з меню (скільки завгодно).
    (void)sh;
    g_sysmon = new SysMonWindow(sw - 304 - 16, 48);

    g_settings = new SettingsWindow((sw - SettingsWindow::kW) / 2, 120);
    g_settings->visible = false;   // відкривається з меню

    gui::desktop.add(g_settings);
    gui::desktop.add(g_sysmon);

    gui::desktop.add_menu_item("Terminal", menu_terminal);
    gui::desktop.add_menu_item("Files", menu_files);
    gui::desktop.add_menu_item("Paint", menu_paint);
    gui::desktop.add_menu_item("Calculator", menu_calc);
    gui::desktop.add_menu_item(nullptr, nullptr);
    gui::desktop.add_menu_item("System monitor", menu_sysmon);
    gui::desktop.add_menu_item("Settings", menu_settings);
    gui::desktop.add_menu_item(nullptr, nullptr);
    gui::desktop.add_menu_item("Restart", menu_reboot);
    gui::desktop.add_menu_item("Power off", menu_poweroff);
    gui::desktop.set_network_popup(network_popup);
    gui::desktop.set_network_state(network_state);
    usbmsd::set_event_handler(stick_event);

    // Системний журнал більше не малює на екран (там тепер робочий стіл).
    g_log_surface = Framebuffer(new uint32_t[912 * 640], 912, 640, 912 * 4);
    g_log_console.init(&g_log_surface, 0, 2);
    g_log_console.flush_hook = nullptr;
}

// Після старту планувальника: відкрити те, що вибрано в "Start at boot".
void run_autostart() {
    load_autostart();
    if (g_scale != 100) gui::desktop.set_scale(g_scale);
    for (const auto& it : g_auto) {
        if (it.key[0] == 'm') { if (!it.on && g_sysmon->visible) gui::desktop.toggle(g_sysmon); }
        else if (!it.on) continue;
        else if (it.key[0] == 't') open_terminal();
        else shell::launch(it.key);
    }
}

SysMonWindow* sysmon() { return g_sysmon; }

} // namespace apps
