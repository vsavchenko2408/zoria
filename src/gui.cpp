#include "lock.hpp"
#include "gui.hpp"
#include "rtc.hpp"
#include "acpi.hpp"

namespace gui {

Desktop desktop;

namespace {

int64_t max64(int64_t a, int64_t b) { return a > b ? a : b; }
int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }

// Курсор-стрілка: '#' — чорний контур, '.' — біла заливка.
constexpr int kCursorW = 12, kCursorH = 19;
constexpr const char* kCursor[kCursorH] = {
    "#           ",
    "##          ",
    "#.#         ",
    "#..#        ",
    "#...#       ",
    "#....#      ",
    "#.....#     ",
    "#......#    ",
    "#.......#   ",
    "#........#  ",
    "#.........# ",
    "#......#####",
    "#...#..#    ",
    "#..# #..#   ",
    "#.#  #..#   ",
    "##    #..#  ",
    "#     #..#  ",
    "       #..# ",
    "       ###  ",
};

// Скопіювати n пікселів (rep movsl — апаратне копіювання рядка).
void copy_pixels(uint32_t* dst, const uint32_t* src, uint64_t n) {
    asm volatile("rep movsl" : "+D"(dst), "+S"(src), "+c"(n) : : "memory");
}

Framebuffer make_buffer(uint64_t w, uint64_t h) {
    auto* p = new uint32_t[w * h];
    return Framebuffer(p, w, h, w * 4);
}

void two_digits(char* out, unsigned v) { out[0] = char('0' + v / 10 % 10); out[1] = char('0' + v % 10); }

} // namespace

// ---- Rect ------------------------------------------------------------------------
Rect Rect::intersect(const Rect& o) const {
    const int64_t x0 = max64(x, o.x), y0 = max64(y, o.y);
    const int64_t x1 = min64(x + w, o.x + o.w), y1 = min64(y + h, o.y + o.h);
    return {x0, y0, x1 - x0, y1 - y0};
}

Rect Rect::unite(const Rect& o) const {
    if (empty()) return o;
    if (o.empty()) return *this;
    const int64_t x0 = min64(x, o.x), y0 = min64(y, o.y);
    const int64_t x1 = max64(x + w, o.x + o.w), y1 = max64(y + h, o.y + o.h);
    return {x0, y0, x1 - x0, y1 - y0};
}

// ---- Window ----------------------------------------------------------------------
Window::Window(const char* title, int64_t x, int64_t y, int64_t cw, int64_t ch, bool closable)
    : title_(title), x_(x), y_(y), w_(cw + 2 * kBorder), h_(ch + kTitleH + kBorder), closable_(closable) {
    pixels_ = new uint32_t[w_ * h_];
    buffer_ = Framebuffer(pixels_, w_, h_, w_ * 4);
    content_ = buffer_.view(kBorder, kTitleH, cw, ch);
    content_.fill({16, 18, 28});
    draw_decorations(false);
}

Window::~Window() { delete[] pixels_; }

void Window::draw_decorations(bool focused) {
    const Color border = focused ? Color{255, 150, 60} : Color{90, 95, 115};
    buffer_.fill_rect(0, 0, w_, kBorder, border);
    buffer_.fill_rect(0, h_ - kBorder, w_, kBorder, border);
    buffer_.fill_rect(0, 0, kBorder, h_, border);
    buffer_.fill_rect(w_ - kBorder, 0, kBorder, h_, border);

    if (focused) buffer_.gradient_rect(kBorder, kBorder, w_ - 2 * kBorder, kTitleH - kBorder, {255, 170, 60}, {210, 80, 40});
    else         buffer_.gradient_rect(kBorder, kBorder, w_ - 2 * kBorder, kTitleH - kBorder, {80, 84, 104}, {60, 63, 80});
    buffer_.draw_text(12, 10, title_, {255, 255, 255}, 1);
    buffer_.draw_text(13, 10, title_, {255, 255, 255}, 1); // "жирний" шрифт: друк зі зсувом на 1 піксель

    if (closable_) {
        const Rect c = close_button();
        const int64_t cx = c.x - x_, cy = c.y - y_;
        buffer_.fill_rect(cx, cy, c.w, c.h, focused ? Color{200, 50, 40} : Color{100, 70, 75});
        buffer_.draw_text(cx + 7, cy + 6, "x", {255, 255, 255}, 1);
        buffer_.draw_text(cx + 8, cy + 6, "x", {255, 255, 255}, 1);
    }
}

void Window::mark_dirty(Rect r) {
    dirty_rect_ = dirty_ ? dirty_rect_.unite(r) : r;
    dirty_ = true;
}

// ---- Desktop ---------------------------------------------------------------------
void Desktop::init(Framebuffer* screen, const char* title) {
    screen_ = screen;
    back_ = make_buffer(screen->width(), screen->height());
    wallpaper_ = make_buffer(screen->width(), screen->height());
    title_ = title;
    draw_background();
    draw_menu_button();
    draw_clock();
    mx_ = int64_t(screen->width()) / 2;
    my_ = int64_t(screen->height()) / 2;
    flush_all();
}

void Desktop::draw_background() {
    const int64_t w = wallpaper_.width(), h = wallpaper_.height();
    wallpaper_.gradient_rect(0, kTopBarH, w, h - kTopBarH, {28, 32, 64}, {88, 40, 90});
    wallpaper_.gradient_rect(0, 0, w, kTopBarH, {255, 160, 60}, {200, 70, 40});
}

// Значок батареї: контур, "носик" і заливка за рівнем заряду.
void draw_battery_icon(Framebuffer& fb, int64_t x, int64_t y, unsigned percent, bool charging) {
    const Color frame{255, 255, 255};
    fb.fill_rect(x, y, 34, 2, frame);
    fb.fill_rect(x, y + 14, 34, 2, frame);
    fb.fill_rect(x, y, 2, 16, frame);
    fb.fill_rect(x + 32, y, 2, 16, frame);
    fb.fill_rect(x + 34, y + 5, 3, 6, frame);
    const Color fill = charging ? Color{120, 220, 255} : percent > 50 ? Color{90, 230, 120}
                     : percent > 20 ? Color{255, 210, 80} : Color{255, 70, 60};
    fb.fill_rect(x + 4, y + 4, 26 * (percent > 100 ? 100 : percent) / 100, 8, fill);
}

void Desktop::draw_clock() {
    const auto t = rtc::local_now();
    char text[9] = "00:00:00";
    two_digits(text, t.hour);
    two_digits(text + 3, t.minute);
    two_digits(text + 6, t.second);
    const int64_t x = int64_t(wallpaper_.width()) - 8 * 2 * 8 - 16;
    wallpaper_.gradient_rect(x - 4, 0, 8 * 2 * 8 + 8, kTopBarH, {255, 160, 60}, {200, 70, 40});
    wallpaper_.draw_text(x, 8, text, {255, 255, 255}, 2);
    invalidate({x - 4, 0, 8 * 2 * 8 + 8, kTopBarH});

    // Батарея — ліворуч від годинника (якщо ACPI її знайшов).
    const int64_t bx = x - 150;
    wallpaper_.gradient_rect(bx, 0, 140, kTopBarH, {255, 160, 60}, {200, 70, 40});
    acpi::Battery b;
    if (acpi::battery(b)) {
        char pct[6];
        int n = 0;
        if (b.percent >= 100) pct[n++] = '1';
        if (b.percent >= 10) pct[n++] = char('0' + b.percent / 10 % 10);
        pct[n++] = char('0' + b.percent % 10);
        pct[n++] = '%';
        if (b.charging) pct[n++] = '+';
        pct[n] = '\0';
        draw_battery_icon(wallpaper_, bx + 4, 8, b.percent, b.charging);
        wallpaper_.draw_text(bx + 46, 8, pct, {255, 255, 255}, 2);
    }
    invalidate({bx, 0, 140, kTopBarH});
}

// ---- Меню "Zoria" -----------------------------------------------------------------
void Desktop::draw_menu_button() {
    // Фон панелі під кнопкою і підписом версії.
    const int64_t area = kMenuButtonW + 120;
    wallpaper_.gradient_rect(0, 0, area, kTopBarH, {255, 160, 60}, {200, 70, 40});
    // Сама кнопка: темніша плашка з рамкою, при відкритому меню — ще темніша.
    const int64_t bx = 6, by = 4, bw = kMenuButtonW - 12, bh = kTopBarH - 8;
    const Color frame{255, 214, 170};
    wallpaper_.fill_rect(bx, by, bw, bh, menu_open_ ? Color{90, 28, 16} : Color{150, 52, 28});
    wallpaper_.fill_rect(bx, by, bw, 1, frame);
    wallpaper_.fill_rect(bx, by + bh - 1, bw, 1, frame);
    wallpaper_.fill_rect(bx, by, 1, bh, frame);
    wallpaper_.fill_rect(bx + bw - 1, by, 1, bh, frame);
    wallpaper_.draw_text(bx + 10, by + 4, "Zoria", {255, 255, 255}, 2);
    // Трикутник "вниз" — натисни, тут меню.
    for (int64_t i = 0; i < 5; ++i) wallpaper_.fill_rect(bx + bw - 22 + i, by + 9 + i, 11 - 2 * i, 1, {255, 255, 255});
    // Версія — окремо, дрібніше, поза кнопкою.
    wallpaper_.draw_text(kMenuButtonW + 6, 12, title_, {255, 240, 220}, 1);
    invalidate({0, 0, area, kTopBarH});
}

void Desktop::add_menu_item(const char* label, Action action) {
    if (menu_count_ < kMaxMenu) menu_[menu_count_++] = {label, action};
}

void Desktop::defer(Action action) {
    IrqGuard guard;
    if (deferred_count_ < kMaxDeferred) deferred_[deferred_count_++] = action;
}

void Desktop::show(Window* w) {
    IrqGuard guard;
    if (!w->visible) toggle(w);
    raise(w);
    set_focus(w);
    invalidate(w->frame());
}

Rect Desktop::menu_rect() const {
    int64_t h = 8;
    for (int i = 0; i < menu_count_; ++i) h += menu_[i].label ? kMenuItemH : kMenuSepH;
    return {8, kTopBarH, kMenuW, h};
}

int Desktop::menu_item_at(int64_t x, int64_t y) const {
    const Rect m = menu_rect();
    if (!m.contains(x, y)) return -1;
    int64_t cy = m.y + 4;
    for (int i = 0; i < menu_count_; ++i) {
        const int64_t h = menu_[i].label ? kMenuItemH : kMenuSepH;
        if (y >= cy && y < cy + h) return menu_[i].label ? i : -1;
        cy += h;
    }
    return -1;
}

void Desktop::render_menu() {
    const Rect m = menu_rect();
    if (menu_buf_.width() != uint64_t(m.w) || menu_buf_.height() != uint64_t(m.h)) menu_buf_ = make_buffer(m.w, m.h);
    menu_buf_.fill(Color{34, 30, 52});
    menu_buf_.fill_rect(0, 0, m.w, 2, {255, 140, 60});
    int64_t y = 4;
    for (int i = 0; i < menu_count_; ++i) {
        if (!menu_[i].label) {
            menu_buf_.fill_rect(12, y + kMenuSepH / 2, m.w - 24, 1, {90, 84, 120});
            y += kMenuSepH;
            continue;
        }
        if (i == menu_hover_) menu_buf_.fill_rect(4, y, m.w - 8, kMenuItemH, {255, 140, 60});
        menu_buf_.draw_text(16, y + 9, menu_[i].label, {255, 255, 255}, 2);
        y += kMenuItemH;
    }
    invalidate(m);
}

void Desktop::add(Window* w) {
    IrqGuard guard; // захист від втручання інших потоків
    if (count_ >= kMaxWindows) return;
    windows_[count_++] = w;
    set_focus(w);
    invalidate(w->frame());
}

void Desktop::raise(Window* w) {
    int i = 0;
    while (i < count_ && windows_[i] != w) ++i;
    if (i == count_) return;
    for (; i + 1 < count_; ++i) windows_[i] = windows_[i + 1];
    windows_[count_ - 1] = w;
    invalidate(w->frame());
}

void Desktop::toggle(Window* w) {
    IrqGuard guard; // захист від втручання інших потоків
    w->visible = !w->visible;
    if (w->visible) { raise(w); set_focus(w); }
    else if (focused_ == w) set_focus(nullptr);
    invalidate(w->frame());
}

void Desktop::remove(Window* w) {
    IrqGuard guard;
    int i = 0;
    while (i < count_ && windows_[i] != w) ++i;
    if (i == count_) return;
    for (; i + 1 < count_; ++i) windows_[i] = windows_[i + 1];
    --count_;
    if (dragging_ == w) dragging_ = nullptr;
    if (capture_ == w) capture_ = nullptr;
    if (focused_ == w) {
        focused_ = nullptr;
        for (int k = count_ - 1; k >= 0; --k)
            if (windows_[k]->visible) { set_focus(windows_[k]); break; }
    }
    invalidate(w->frame());
}

Rect Desktop::screen_rect() const { return {0, kTopBarH, int64_t(screen_->width()), int64_t(screen_->height()) - kTopBarH}; }

void Desktop::set_focus(Window* w) {
    if (focused_ == w) return;
    if (focused_) { focused_->draw_decorations(false); invalidate(focused_->frame()); }
    focused_ = w;
    if (w) { w->draw_decorations(true); invalidate(w->frame()); }
}

Window* Desktop::window_at(int64_t x, int64_t y) {
    for (int i = count_ - 1; i >= 0; --i)
        if (windows_[i]->visible && windows_[i]->frame().contains(x, y)) return windows_[i];
    return nullptr;
}

void Desktop::invalidate(const Rect& r) {
    dirty_rect_ = dirty_ ? dirty_rect_.unite(r) : r;
    dirty_ = true;
}

void Desktop::on_mouse(int dx, int dy, uint8_t buttons) {
    IrqGuard guard; // захист від втручання інших потоків
    const Rect old_cursor{mx_, my_, kCursorW, kCursorH};
    mx_ = max64(0, min64(int64_t(screen_->width()) - 1, mx_ + dx));
    my_ = max64(0, min64(int64_t(screen_->height()) - 1, my_ + dy));
    invalidate(old_cursor);
    invalidate({mx_, my_, kCursorW, kCursorH});

    const bool left_now = buttons & 1, left_before = buttons_ & 1;
    buttons_ = buttons;

    // Меню: підсвітка під курсором, клік по пункту, клік повз — закрити.
    if (menu_open_) {
        const int hover = menu_item_at(mx_, my_);
        if (hover != menu_hover_) { menu_hover_ = hover; render_menu(); }
        if (left_now && !left_before) {
            const bool on_button = mx_ < kMenuButtonW && my_ < kTopBarH;
            menu_open_ = false;
            invalidate(menu_rect());
            draw_menu_button();
            if (hover >= 0 && menu_[hover].action && deferred_count_ < kMaxDeferred)
                deferred_[deferred_count_++] = menu_[hover].action;
            if (hover >= 0 || on_button) return;   // клік з'їло меню
        }
    } else if (left_now && !left_before && mx_ < kMenuButtonW && my_ < kTopBarH && menu_count_) {
        menu_open_ = true;
        menu_hover_ = -1;
        draw_menu_button();
        render_menu();
        return;
    }

    if (left_now && !left_before) {                       // натиснули ліву кнопку
        Window* w = window_at(mx_, my_);
        if (w) {
            raise(w);
            set_focus(w);
            if (w->closable() && w->close_button().contains(mx_, my_)) {
                if (!w->on_close()) toggle(w);
            } else if (my_ < w->frame().y + Window::kTitleH) { // за заголовок — тягнемо
                dragging_ = w;
                drag_dx_ = mx_ - w->frame().x;
                drag_dy_ = my_ - w->frame().y;
            } else if (w->content_rect().contains(mx_, my_)) {
                capture_ = w;
                const Rect c = w->content_rect();
                w->on_content_mouse(Window::MouseDown, mx_ - c.x, my_ - c.y, buttons);
            }
        }
    } else if (!left_now && left_before) {
        if (capture_) {
            const Rect c = capture_->content_rect();
            capture_->on_content_mouse(Window::MouseUp, mx_ - c.x, my_ - c.y, buttons);
        }
        capture_ = nullptr;
        dragging_ = nullptr;
    } else if ((dx || dy) && !dragging_) {
        // Рух: вікну, що "схопило" мишу, або вікну у фокусі, якщо курсор над його вмістом.
        Window* t = capture_ ? capture_ : focused_;
        if (t && t->visible) {
            const Rect c = t->content_rect();
            if (capture_ || (c.contains(mx_, my_) && window_at(mx_, my_) == t))
                t->on_content_mouse(Window::MouseMove, mx_ - c.x, my_ - c.y, buttons);
        }
    }

    if (dragging_) {
        const Rect before = dragging_->frame();
        int64_t nx = mx_ - drag_dx_, ny = my_ - drag_dy_;
        ny = max64(kTopBarH, ny);                        // заголовок не ховаємо під панель
        dragging_->move_to(nx, ny);
        invalidate(before);
        invalidate(dragging_->frame());
    }
}

void Desktop::on_second() {
    IrqGuard guard; // захист від втручання інших потоків
    draw_clock();
    for (int i = 0; i < count_; ++i) windows_[i]->on_second();
}

void Desktop::update() {
    // Відкладені дії (пункти меню, кнопки налаштувань) — з увімкненими перериваннями.
    Action todo[kMaxDeferred];
    int n = 0;
    {
        IrqGuard guard;
        n = deferred_count_;
        for (int i = 0; i < n; ++i) todo[i] = deferred_[i];
        deferred_count_ = 0;
    }
    for (int i = 0; i < n; ++i) todo[i]();

    IrqGuard guard; // захист від втручання інших потоків
    // Зібрати зміни всередині вікон.
    for (int i = 0; i < count_; ++i) {
        Window* w = windows_[i];
        Rect r;
        if (w->visible && w->take_dirty(r)) {
            const Rect c = w->content_rect();
            invalidate({c.x + r.x, c.y + r.y, r.w, r.h});
        }
    }
    if (!dirty_) return;
    dirty_ = false;
    compose(dirty_rect_);
}

void Desktop::flush_all() {
    for (int i = 0; i < count_; ++i) { Rect r; windows_[i]->take_dirty(r); }
    dirty_ = false;
    compose({0, 0, int64_t(screen_->width()), int64_t(screen_->height())});
}

void Desktop::compose(const Rect& area) {
    const Rect r = area.intersect({0, 0, int64_t(screen_->width()), int64_t(screen_->height())});
    if (r.empty()) return;

    // 1. Фон.
    for (int64_t y = r.y; y < r.y + r.h; ++y)
        copy_pixels(back_.row(y) + r.x, wallpaper_.row(y) + r.x, r.w);

    // 2. Вікна знизу вгору (кожне — лише та частина, що потрапляє в r).
    for (int i = 0; i < count_; ++i) {
        const Window* w = windows_[i];
        if (!w->visible) continue;
        const Rect f = w->frame();
        const Rect part = f.intersect(r);
        if (part.empty()) continue;
        for (int64_t y = part.y; y < part.y + part.h; ++y)
            copy_pixels(back_.row(y) + part.x, w->buffer().row(y - f.y) + (part.x - f.x), part.w);
    }

    // 3. Меню — над вікнами.
    if (menu_open_) {
        const Rect m = menu_rect();
        const Rect part = m.intersect(r);
        if (!part.empty())
            for (int64_t y = part.y; y < part.y + part.h; ++y)
                copy_pixels(back_.row(y) + part.x, menu_buf_.row(y - m.y) + (part.x - m.x), part.w);
    }

    // 4. Курсор поверх усього.
    for (int cy = 0; cy < kCursorH; ++cy) {
        const int64_t y = my_ + cy;
        if (y < r.y || y >= r.y + r.h) continue;
        for (int cx = 0; cx < kCursorW; ++cx) {
            const int64_t x = mx_ + cx;
            if (x < r.x || x >= r.x + r.w) continue;
            const char p = kCursor[cy][cx];
            if (p == '#') back_.row(y)[x] = 0x000000;
            else if (p == '.') back_.row(y)[x] = 0xFFFFFF;
        }
    }

    // 5. Готовий прямокутник — на екран.
    for (int64_t y = r.y; y < r.y + r.h; ++y)
        copy_pixels(screen_->row(y) + r.x, back_.row(y) + r.x, r.w);
}

} // namespace gui
