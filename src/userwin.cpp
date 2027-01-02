#include "userwin.hpp"
#include "gui.hpp"
#include "process.hpp"
#include "keyboard.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "lock.hpp"
#include "../abi/syscalls.h"

namespace userwin {

namespace {

constexpr int64_t E_FAIL = -1, E_BADPTR = -2;
constexpr uint64_t kUserLimit = 0x0000800000000000ull;

bool user_range(uint64_t ptr, uint64_t len) {
    return ptr != 0 && ptr < kUserLimit && len <= kUserLimit - ptr;
}

class UserWindow : public gui::Window {
public:
    UserWindow(char* title, int64_t x, int64_t y, int64_t w, int64_t h)
        : gui::Window(title, x, y, w, h, true), app_w(w), app_h(h), title_copy_(title) {
        content().fill({30, 28, 44});   // поки програма не намалювала — темний фон, а не білий
        mark_dirty({0, 0, w, h});
    }
    ~UserWindow() override { delete[] title_copy_; }

    bool take_dirty(gui::Rect& r) override {
        IrqGuard g;
        if (!dirty_) return false;
        r = dirty_rect_;
        dirty_ = false;
        return true;
    }

    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t buttons) override {
        const int type = kind == MouseDown ? EV_MOUSE_DOWN : kind == MouseUp ? EV_MOUSE_UP : EV_MOUSE_MOVE;
        // Багато рухів поспіль зливаємо в один, щоб черга не переповнювалась.
        if (type == EV_MOUSE_MOVE && count_ > 0) {
            zevent& last = queue_[(head_ + count_ - 1) % kQueue];
            if (last.type == EV_MOUSE_MOVE) { last.x = int(x); last.y = int(y); last.buttons = buttons; return; }
        }
        push({type, int(x), int(y), int(buttons), 0});
    }
    void on_wheel(int steps, int64_t x, int64_t y) override {
        IrqGuard g;
        if (count_ > 0) {                        // кілька клацань колеса поспіль — одна подія
            zevent& last = queue_[(head_ + count_ - 1) % kQueue];
            if (last.type == EV_WHEEL) { last.key += steps; last.x = int(x); last.y = int(y); return; }
        }
        push({EV_WHEEL, int(x), int(y), 0, steps});
    }
    bool wants_keys() const override { return true; }
    bool on_close() override { push({EV_CLOSE, 0, 0, 0, 0}); return true; }
    void on_resized() override {
        content().fill({30, 28, 44});   // поки програма не намалювала — темний фон, а не білий
        mark_dirty({0, 0, int64_t(content().width()), int64_t(content().height())});
        // Попередню ще не забрану подію розміру замінюємо новою.
        IrqGuard g;
        for (int i = 0; i < count_; ++i) {
            zevent& e = queue_[(head_ + i) % kQueue];
            if (e.type == EV_RESIZE) { e.x = int(content().width()); e.y = int(content().height()); return; }
        }
        push({EV_RESIZE, int(content().width()), int(content().height()), 0, 0});
    }

    // Розмір, про який програма вже знає (з нього вона малює свій буфер).
    int64_t app_w, app_h;

    void push(const zevent& e) {
        IrqGuard g;
        if (count_ == kQueue) return;   // програма не встигає — найновіші події губимо
        queue_[(head_ + count_) % kQueue] = e;
        ++count_;
    }
    bool pop(zevent& e) {
        IrqGuard g;
        if (!count_) return false;
        e = queue_[head_];
        head_ = (head_ + 1) % kQueue;
        --count_;
        if (e.type == EV_RESIZE) { app_w = e.x; app_h = e.y; }   // з цієї миті програма малює в новому розмірі
        return true;
    }

    void dirty(gui::Rect r) { IrqGuard g; mark_dirty(r); }

private:
    static constexpr int kQueue = 64;
    char* title_copy_;
    zevent queue_[kQueue] = {};
    int head_ = 0, count_ = 0;
};

UserWindow* window_of(proc::Process* p) { return static_cast<UserWindow*>(p->window); }

int g_cascade = 0;

} // namespace

int64_t create(proc::Process* p, uint64_t title, uint64_t w, uint64_t h) {
    if (p->window) return E_FAIL;                                   // одне вікно на програму
    if (w < 16 || h < 16 || w > WIN_MAX_W || h > WIN_MAX_H) return E_FAIL;
    if (!user_range(title, 1)) return E_BADPTR;
    char* t = new char[40];
    const char* s = reinterpret_cast<const char*>(title);
    int i = 0;
    for (; i < 39 && user_range(title + uint64_t(i), 1) && s[i]; ++i) t[i] = s[i];
    t[i] = '\0';

    const gui::Rect area = gui::desktop.screen_rect();
    const int64_t fw = int64_t(w) + 2 * gui::Window::kBorder, fh = int64_t(h) + gui::Window::kTitleH + gui::Window::kBorder;
    int64_t x = 90 + 30 * (g_cascade % 6), y = area.y + 30 + 30 * (g_cascade % 6);
    ++g_cascade;
    if (x + fw > area.x + area.w) x = area.x + area.w - fw;
    if (y + fh > area.y + area.h) y = area.y + area.h - fh;
    if (x < 0) x = 0;
    if (y < area.y) y = area.y;

    auto* win = new UserWindow(t, x, y, int64_t(w), int64_t(h));
    p->window = win;
    gui::desktop.add(win);
    return 0;
}

int64_t present(proc::Process* p, uint64_t pixels, uint64_t x, uint64_t y, uint64_t w, uint64_t h) {
    UserWindow* win = window_of(p);
    if (!win) return E_FAIL;
    IrqGuard guard;                       // щоб вікно не змінило розмір посеред копіювання
    Framebuffer& c = win->content();
    // Буфер програми має розмір, який вона знає (app_w x app_h); вікно могло вже змінитись.
    const uint64_t aw = uint64_t(win->app_w), ah = uint64_t(win->app_h);
    uint64_t cw = c.width(), ch = c.height();
    if (cw > aw) cw = aw;
    if (ch > ah) ch = ah;
    if (x >= cw || y >= ch) return 0;
    if (w > cw - x) w = cw - x;
    if (h > ch - y) h = ch - y;
    if (!w || !h) return 0;
    if (!user_range(pixels, aw * ah * 4)) return E_BADPTR;
    const auto* src = reinterpret_cast<const uint32_t*>(pixels);
    for (uint64_t row = 0; row < h; ++row) {
        const uint32_t* from = src + (y + row) * aw + x;
        uint32_t* to = c.row(y + row) + x;
        for (uint64_t i = 0; i < w; ++i) to[i] = from[i] & 0xFFFFFF;
    }
    win->dirty({int64_t(x), int64_t(y), int64_t(w), int64_t(h)});
    return 0;
}

int64_t next_event(proc::Process* p, uint64_t out, int64_t timeout_ms) {
    UserWindow* win = window_of(p);
    if (!win) return E_FAIL;
    if (!user_range(out, sizeof(zevent))) return E_BADPTR;
    const uint64_t deadline = timeout_ms < 0 ? ~0ull : timer::ticks() + (uint64_t(timeout_ms) * timer::kHz + 999) / 1000;
    for (;;) {
        // Клавіші забираємо з загальної черги лише тоді, коли вікно у фокусі.
        if (gui::desktop.focused() == win) {
            int key;
            while ((key = keyboard::get_char()) >= 0) win->push({EV_KEY, 0, 0, 0, key});
        }
        zevent e;
        if (win->pop(e)) { *reinterpret_cast<zevent*>(out) = e; return 1; }
        if (timer::ticks() >= deadline) return 0;
        sched::sleep_ms(10);
    }
}

int64_t set_resizable(proc::Process* p, uint64_t min_w, uint64_t min_h) {
    UserWindow* win = window_of(p);
    if (!win) return E_FAIL;
    if (min_w < 64) min_w = 64;
    if (min_h < 48) min_h = 48;
    win->set_resizable(int64_t(min_w), int64_t(min_h));
    return 0;
}

void destroy(proc::Process* p) {
    UserWindow* win = window_of(p);
    if (!win) return;
    p->window = nullptr;
    gui::desktop.remove(win);
    delete win;
}

} // namespace userwin
