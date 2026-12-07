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
        : gui::Window(title, x, y, w, h, true), title_copy_(title) {
        content().fill({255, 255, 255});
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
    bool wants_keys() const override { return true; }
    bool on_close() override { push({EV_CLOSE, 0, 0, 0, 0}); return true; }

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
    Framebuffer& c = win->content();
    const uint64_t cw = c.width(), ch = c.height();
    if (x >= cw || y >= ch) return 0;
    if (w > cw - x) w = cw - x;
    if (h > ch - y) h = ch - y;
    if (!w || !h) return 0;
    if (!user_range(pixels, cw * ch * 4)) return E_BADPTR;
    const auto* src = reinterpret_cast<const uint32_t*>(pixels);
    for (uint64_t row = 0; row < h; ++row) {
        const uint32_t* from = src + (y + row) * cw + x;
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

void destroy(proc::Process* p) {
    UserWindow* win = window_of(p);
    if (!win) return;
    p->window = nullptr;
    gui::desktop.remove(win);
    delete win;
}

} // namespace userwin
