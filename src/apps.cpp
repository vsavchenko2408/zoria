#include "version.hpp"
#include "apps.hpp"
#include "console.hpp"
#include "rtc.hpp"
#include "timer.hpp"
#include "pmm.hpp"
#include "heap.hpp"
#include "scheduler.hpp"
#include "lock.hpp"
#include "acpi.hpp"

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

TerminalWindow* g_terminal = nullptr;
SysMonWindow* g_sysmon = nullptr;
ThreadDemoWindow* g_demo = nullptr;

} // namespace

// ---- Термінал -------------------------------------------------------------------
TerminalWindow::TerminalWindow(int64_t x, int64_t y, int64_t w, int64_t h)
    : Window("Terminal", x, y, w, h, false) {}

bool TerminalWindow::take_dirty(gui::Rect& r) {
    uint64_t x, y, w, h;
    if (!console.take_dirty(x, y, w, h)) return false;
    r = {int64_t(x), int64_t(y), int64_t(w), int64_t(h)};
    return true;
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

    Text heap;
    heap << "Heap " << heap::stats().mapped_bytes / 1024 << " KB";
    c.draw_text(16, 136, heap.c_str(), label, 2);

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

// ---- Демонстрація потоків --------------------------------------------------------
namespace {

constexpr uint64_t kBarMax = 1000;
constexpr const char* kWorkerNames[3] = {"worker-fast", "worker-slow", "spinner"};
constexpr Color kBarColors[3] = {{90, 220, 120}, {80, 160, 255}, {255, 150, 60}};

void demo_worker(void* arg) {
    const int index = int(reinterpret_cast<uint64_t>(arg));
    uint64_t value = 0;
    while (g_demo && g_demo->visible) {
        value = (value + 1) % (kBarMax + 1);
        if (index == 2) {
            // "spinner" НІКОЛИ не віддає процесор сам: рахує без зупинки.
            // Система все одно не зависає — таймер примусово перемикає потоки.
            for (int i = 0; i < 200000; ++i) asm volatile("" ::: "memory"); // "порожня" робота
        } else {
            sched::sleep_ms(index == 0 ? 10 : 60);
        }
        g_demo->draw_bar(index, value, kBarMax);
    }
}

} // namespace

ThreadDemoWindow::ThreadDemoWindow(int64_t x, int64_t y) : Window("Threads demo", x, y, 420, 170, true) {
    Framebuffer& c = content();
    c.fill({22, 24, 38});
    for (int i = 0; i < 3; ++i) c.draw_text(16, 18 + i * 50, kWorkerNames[i], {200, 205, 225}, 1);
}

void ThreadDemoWindow::draw_bar(int index, uint64_t value, uint64_t max) {
    IrqGuard guard;
    Framebuffer& c = content();
    const int64_t y = 32 + index * 50, w = 388;
    const int64_t filled = w * int64_t(value) / int64_t(max);
    c.fill_rect(16, y, filled, 14, kBarColors[index]);
    c.fill_rect(16 + filled, y, w - filled, 14, {50, 54, 76});
    mark_dirty({16, y, w, 14});
}

bool ThreadDemoWindow::take_dirty(gui::Rect& r) {
    if (!dirty_) return false;
    dirty_ = false;
    r = dirty_rect_;
    return true;
}

void open_thread_demo() {
    if (!g_demo) {
        g_demo = new ThreadDemoWindow(300, 420);
        gui::desktop.add(g_demo);
    } else if (!g_demo->visible) {
        gui::desktop.toggle(g_demo);
    } else {
        console.print("Demo is already running (close its window to stop the workers).\n");
        return;
    }
    for (int i = 0; i < 3; ++i)
        sched::spawn(kWorkerNames[i], demo_worker, reinterpret_cast<void*>(uint64_t(i)));
    console.print("Started 3 worker threads. Try 'ps', 'kill N', or close the window.\n");
}

// ---- Запуск робочого столу ---------------------------------------------------------
void start_desktop(Framebuffer* screen) {
    gui::desktop.init(screen, "ZORIA OS  v" ZORIA_VERSION);
    const int64_t sw = int64_t(screen->width()), sh = int64_t(screen->height());

    // Термінал ліворуч (57 колонок по 16 пікселів), монітор праворуч угорі.
    const int64_t tw = sw - 360 < 912 ? sw - 360 : 912;
    const int64_t th = sh - 110 < 640 ? sh - 110 : 640;
    g_terminal = new TerminalWindow(16, 48, tw, th);
    g_sysmon = new SysMonWindow(sw - 304 - 16, 48);

    gui::desktop.add(g_sysmon);
    gui::desktop.add(g_terminal);  // термінал — зверху і з фокусом

    console.init(&g_terminal->content(), 0, 2);
    console.flush_hook = [] { gui::desktop.update(); };
}

SysMonWindow* sysmon() { return g_sysmon; }

} // namespace apps
