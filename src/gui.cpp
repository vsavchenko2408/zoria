#include "lock.hpp"
#include "gui.hpp"
#include "timer.hpp"
#include "rtc.hpp"
#include "acpi.hpp"
#include "keyboard.hpp"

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

void Window::resize(int64_t cw, int64_t ch) {
    if (cw < min_w_) cw = min_w_;
    if (ch < min_h_) ch = min_h_;
    IrqGuard guard;                 // програма могла б саме зараз писати у вміст
    delete[] pixels_;
    w_ = cw + 2 * kBorder;
    h_ = ch + kTitleH + kBorder;
    pixels_ = new uint32_t[w_ * h_];
    buffer_ = Framebuffer(pixels_, w_, h_, w_ * 4);
    content_ = buffer_.view(kBorder, kTitleH, cw, ch);
    content_.fill({16, 18, 28});
    draw_decorations(focused_look_);
    on_resized();
}

void Window::draw_decorations(bool focused) {
    focused_look_ = focused;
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
    pmx_ = int64_t(screen->width()) / 2;
    pmy_ = int64_t(screen->height()) / 2;
    draw_background();
    draw_menu_button();
    draw_clock();
    draw_taskbar();
    draw_tray_network();
    draw_tray_lang();
    draw_tray_sound();
    mx_ = int64_t(screen->width()) / 2;
    my_ = int64_t(screen->height()) / 2;
    flush_all();
}

// Фон: нічне небо з зорями, внизу праворуч — світанкове сяйво ("Зоря").
// Рахується для кожного пікселя окремо, тож будь-який шматок можна перемалювати (під значком).
void Desktop::paint_backdrop(int64_t x0, int64_t y0, int64_t w, int64_t h) {
    const int64_t W = int64_t(wallpaper_.width()), H = int64_t(wallpaper_.height());
    if (x0 < 0) { w += x0; x0 = 0; }
    if (y0 < kTopBarH) { h -= kTopBarH - y0; y0 = kTopBarH; }
    if (x0 + w > W) w = W - x0;
    if (y0 + h > H) h = H - y0;
    if (w <= 0 || h <= 0) return;
    const Color top{22, 26, 58}, bottom{92, 42, 92}, glow{255, 150, 90};
    const int64_t span = H - kTopBarH > 1 ? H - kTopBarH : 1;
    const int64_t gx = W * 4 / 5, gy = H + H / 6, R = H * 3 / 4;   // центр сяйва — за нижнім краєм
    const int64_t R2 = R * R;
    for (int64_t y = y0; y < y0 + h; ++y) {
        uint32_t* row = wallpaper_.row(uint64_t(y));
        const int64_t t = (y - kTopBarH) * 256 / span;
        const int64_t br = top.r + (bottom.r - top.r) * t / 256, bg = top.g + (bottom.g - top.g) * t / 256,
                      bb = top.b + (bottom.b - top.b) * t / 256;
        const int64_t dy = y - gy;
        for (int64_t x = x0; x < x0 + w; ++x) {
            int64_t r = br, g = bg, b = bb;
            const int64_t dx = x - gx, d2 = dx * dx + dy * dy;
            if (d2 < R2) {
                const int64_t f = (R2 - d2) / (R2 / 256 + 1);       // 0..256
                const int64_t a = f * f / 256 * 120 / 256;          // м'яко згасає до країв
                r += (glow.r - r) * a / 256; g += (glow.g - g) * a / 256; b += (glow.b - b) * a / 256;
            }
            if (y < kTopBarH + span * 2 / 3) {                      // зорі — у верхній частині неба
                uint32_t k = uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u;
                k ^= k >> 13; k *= 0x5bd1e995u; k ^= k >> 15;
                if (k % 1800 == 0) { const int64_t s = 150 + int64_t((k >> 20) % 100); r = g = s; b = s + 20 > 255 ? 255 : s + 20; }
            }
            row[x] = (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
        }
    }
}

namespace {

// Плитка із заокругленими кутами.
void round_tile(Framebuffer& fb, int64_t x, int64_t y, int64_t s, Color c) {
    constexpr int64_t r = 8;
    for (int64_t j = 0; j < s; ++j) {
        int64_t inset = 0;
        const int64_t e = j < r ? r - 1 - j : j >= s - r ? j - (s - r) : -1;
        if (e >= 0) { while (inset < r && (r - inset) * (r - inset) + e * e > r * r) ++inset; }
        // легкий градієнт: вгорі світліше
        const Color cc{uint8_t(c.r + (255 - c.r) * (s - j) / (s * 6)), uint8_t(c.g + (255 - c.g) * (s - j) / (s * 6)),
                       uint8_t(c.b + (255 - c.b) * (s - j) / (s * 6))};
        fb.fill_rect(uint64_t(x + inset), uint64_t(y + j), uint64_t(s - 2 * inset), 1, cc);
    }
}

void ring(Framebuffer& fb, int64_t cx, int64_t cy, int64_t r, int64_t th, Color c) {
    for (int64_t y = -r; y <= r; ++y)
        for (int64_t x = -r; x <= r; ++x) {
            const int64_t d = x * x + y * y;
            if (d <= r * r && d >= (r - th) * (r - th)) fb.put_pixel(uint64_t(cx + x), uint64_t(cy + y), c);
        }
}

void disc(Framebuffer& fb, int64_t cx, int64_t cy, int64_t r, Color c) { ring(fb, cx, cy, r, r + 1, c); }

void blend_rect(Framebuffer& fb, int64_t x, int64_t y, int64_t w, int64_t h, Color c, int a) {
    for (int64_t j = y; j < y + h; ++j) {
        if (j < 0 || j >= int64_t(fb.height())) continue;
        uint32_t* row = fb.row(uint64_t(j));
        for (int64_t i = x; i < x + w; ++i) {
            if (i < 0 || i >= int64_t(fb.width())) continue;
            const uint32_t p = row[i];
            const int pr = int(p >> 16 & 255), pg = int(p >> 8 & 255), pb = int(p & 255);
            row[i] = (uint32_t(pr + (c.r - pr) * a / 256) << 16) | (uint32_t(pg + (c.g - pg) * a / 256) << 8)
                   | uint32_t(pb + (c.b - pb) * a / 256);
        }
    }
}

} // namespace

constexpr int64_t kIconCellW = 96, kIconCellH = 90, kIconSize = 48;

Rect Desktop::icon_cell(int i) const {
    const int64_t per_col = (int64_t(wallpaper_.height()) - kTopBarH - 24) / kIconCellH;
    const int64_t col = per_col > 0 ? i / per_col : 0, row = per_col > 0 ? i % per_col : i;
    return Rect{16 + col * kIconCellW, kTopBarH + 16 + row * kIconCellH, kIconCellW, kIconCellH};
}

// Значок програми 48x48 (плитка з малюнком) у точці x, y.
void draw_app_icon(Framebuffer& fb, int64_t x, int64_t y, Desktop::Icon icon) {
    using Icon = Desktop::Icon;
    const int64_t s = kIconSize;
    const Color white{255, 255, 255};
    switch (icon) {
    case Icon::Terminal:
        round_tile(fb, x, y, s, {34, 38, 54});
        fb.fill_rect(uint64_t(x + 6), uint64_t(y + 6), uint64_t(s - 12), 4, {70, 76, 100});
        fb.draw_text(uint64_t(x + 8), uint64_t(y + 18), ">_", {120, 240, 150}, 2);
        break;
    case Icon::Files:
        round_tile(fb, x, y, s, {244, 176, 62});
        fb.fill_rect(uint64_t(x + 8), uint64_t(y + 12), 14, 6, {200, 120, 30});
        fb.fill_rect(uint64_t(x + 8), uint64_t(y + 17), uint64_t(s - 16), uint64_t(s - 26), {255, 214, 120});
        fb.fill_rect(uint64_t(x + 8), uint64_t(y + 17), uint64_t(s - 16), 2, {255, 236, 180});
        break;
    case Icon::Web:
        round_tile(fb, x, y, s, {56, 132, 226});
        ring(fb, x + s / 2, y + s / 2, 16, 2, white);
        fb.fill_rect(uint64_t(x + s / 2 - 15), uint64_t(y + s / 2), 30, 2, white);
        fb.fill_rect(uint64_t(x + s / 2 - 12), uint64_t(y + s / 2 - 8), 24, 1, white);
        fb.fill_rect(uint64_t(x + s / 2 - 12), uint64_t(y + s / 2 + 8), 24, 1, white);
        fb.fill_rect(uint64_t(x + s / 2), uint64_t(y + s / 2 - 15), 2, 30, white);
        break;
    case Icon::Code:
        round_tile(fb, x, y, s, {126, 92, 210});
        fb.draw_text(uint64_t(x + 8), uint64_t(y + 16), "{}", white, 2);
        break;
    case Icon::Paint:
        round_tile(fb, x, y, s, {232, 94, 122});
        disc(fb, x + 16, y + 18, 6, {255, 230, 90});
        disc(fb, x + 32, y + 18, 6, {120, 220, 255});
        disc(fb, x + 24, y + 31, 6, {140, 240, 140});
        break;
    case Icon::Calc:
        round_tile(fb, x, y, s, {72, 78, 96});
        fb.fill_rect(uint64_t(x + 8), uint64_t(y + 7), uint64_t(s - 16), 9, {170, 230, 190});
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                fb.fill_rect(uint64_t(x + 8 + c * 11), uint64_t(y + 20 + r * 8), 9, 6, c == 2 && r == 2 ? Color{255, 160, 60} : Color{200, 204, 220});
        break;
    case Icon::Monitor:
        round_tile(fb, x, y, s, {36, 156, 118});
        for (int k = 0; k < 4; ++k) {
            static const int hgt[4] = {12, 22, 16, 28};
            fb.fill_rect(uint64_t(x + 9 + k * 8), uint64_t(y + s - 8 - hgt[k]), 6, uint64_t(hgt[k]), white);
        }
        break;
    case Icon::Settings:
        round_tile(fb, x, y, s, {108, 114, 132});
        for (int k = 0; k < 8; ++k) {                                  // зубці
            static const int ox[8] = {0, 11, 15, 11, 0, -11, -15, -11}, oy[8] = {-15, -11, 0, 11, 15, 11, 0, -11};
            disc(fb, x + s / 2 + ox[k], y + s / 2 + oy[k], 4, white);
        }
        disc(fb, x + s / 2, y + s / 2, 12, white);
        disc(fb, x + s / 2, y + s / 2, 5, {108, 114, 132});
        break;
    case Icon::Notes:
        round_tile(fb, x, y, s, {250, 214, 92});
        for (int k = 0; k < 4; ++k) fb.fill_rect(uint64_t(x + 10), uint64_t(y + 13 + k * 7), uint64_t(k == 3 ? 16 : 28), 2, {150, 110, 40});
        break;
    case Icon::Info:
        round_tile(fb, x, y, s, {70, 120, 210});
        disc(fb, x + s / 2, y + 13, 3, white);
        fb.fill_rect(uint64_t(x + s / 2 - 3), uint64_t(y + 20), 6, 18, white);
        break;
    case Icon::Display:
        round_tile(fb, x, y, s, {60, 130, 200});
        fb.fill_rect(uint64_t(x + 8), uint64_t(y + 10), 32, 22, white);
        fb.fill_rect(uint64_t(x + 10), uint64_t(y + 12), 28, 18, {40, 60, 110});
        fb.fill_rect(uint64_t(x + 21), uint64_t(y + 32), 6, 5, white);
        fb.fill_rect(uint64_t(x + 15), uint64_t(y + 37), 18, 3, white);
        break;
    case Icon::Power:
        round_tile(fb, x, y, s, {64, 170, 100});
        fb.fill_rect(uint64_t(x + 10), uint64_t(y + 16), 26, 16, white);
        fb.fill_rect(uint64_t(x + 36), uint64_t(y + 21), 3, 6, white);
        fb.fill_rect(uint64_t(x + 12), uint64_t(y + 18), 16, 12, {120, 230, 140});
        break;
    case Icon::Sound:
        round_tile(fb, x, y, s, {200, 100, 170});
        fb.fill_rect(uint64_t(x + 10), uint64_t(y + 19), 7, 10, white);
        for (int k = 0; k < 8; ++k) fb.fill_rect(uint64_t(x + 17 + k), uint64_t(y + 19 - k), 1, uint64_t(10 + 2 * k), white);
        fb.fill_rect(uint64_t(x + 30), uint64_t(y + 18), 2, 12, white);
        fb.fill_rect(uint64_t(x + 35), uint64_t(y + 14), 2, 20, white);
        break;
    case Icon::Network:
        round_tile(fb, x, y, s, {50, 150, 190});
        for (int k = 0; k < 4; ++k)
            fb.fill_rect(uint64_t(x + 10 + k * 8), uint64_t(y + 34 - (k + 1) * 6), 5, uint64_t((k + 1) * 6), white);
        break;
    case Icon::Keyboard:
        round_tile(fb, x, y, s, {90, 96, 116});
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 5; ++c)
                fb.fill_rect(uint64_t(x + 7 + c * 7), uint64_t(y + 13 + r * 7), 5, 5, white);
        fb.fill_rect(uint64_t(x + 14), uint64_t(y + 34), 20, 4, white);
        break;
    case Icon::Startup:
        round_tile(fb, x, y, s, {230, 120, 60});
        for (int k = 0; k < 16; ++k) fb.fill_rect(uint64_t(x + 17 + k), uint64_t(y + 10 + k), 1, uint64_t(28 - 2 * k > 0 ? 28 - 2 * k : 1), white);
        break;
    }
}

void Desktop::draw_icon(int i) {
    const Rect cell = icon_cell(i);
    paint_backdrop(cell.x, cell.y, cell.w, cell.h);
    Framebuffer& fb = wallpaper_;
    if (i == icon_sel_) blend_rect(fb, cell.x + 4, cell.y + 2, cell.w - 8, cell.h - 4, {255, 255, 255}, 50);
    const int64_t x = cell.x + (cell.w - kIconSize) / 2, y = cell.y + 8, s = kIconSize;
    blend_rect(fb, x + 2, y + 4, s, s, {0, 0, 0}, 70);             // тінь
    draw_app_icon(fb, x, y, icons_[i].icon);
    // Підпис по центру, з тінню для читабельності.
    int n = 0; while (icons_[i].label[n]) ++n;
    const int64_t tx = cell.x + (cell.w - n * 8) / 2, ty = y + s + 10;
    fb.draw_text(uint64_t(tx + 1), uint64_t(ty + 1), icons_[i].label, {0, 0, 0}, 1);
    fb.draw_text(uint64_t(tx), uint64_t(ty), icons_[i].label, {245, 240, 255}, 1);
    invalidate(cell);
}

void Desktop::add_icon(const char* label, Icon icon, Action action) {
    IrqGuard guard;
    if (icon_count_ >= 12) return;
    DeskIcon& d = icons_[icon_count_];
    int k = 0;
    for (; label[k] && k < 19; ++k) d.label[k] = label[k];
    d.label[k] = 0;
    d.icon = icon; d.action = action;
    draw_icon(icon_count_++);
}

bool Desktop::icon_click(int64_t x, int64_t y) {
    int hit = -1;
    for (int i = 0; i < icon_count_; ++i) if (icon_cell(i).contains(x, y)) hit = i;
    const uint64_t now = timer::ticks();
    if (hit >= 0 && hit == icon_sel_ && now - icon_click_tick_ <= timer::kHz / 2) {   // подвійний клік — відкрити
        defer(icons_[hit].action);
        icon_click_tick_ = 0;
        return true;
    }
    const int old = icon_sel_;
    icon_sel_ = hit;
    icon_click_tick_ = now;
    if (old >= 0) draw_icon(old);
    if (hit >= 0 && hit != old) draw_icon(hit);
    return hit >= 0;
}


// ---- Меню програм (як у Cinnamon) -------------------------------------------------------
namespace {

// Значок потрібного розміру: малюємо 48x48 на тлі bg і зменшуємо з усередненням пікселів.
void draw_icon_sized(Framebuffer& dst, int64_t x, int64_t y, int64_t size, Desktop::Icon icon, Color bg) {
    static uint32_t px[kIconSize * kIconSize];
    Framebuffer tmp(px, kIconSize, kIconSize, kIconSize * 4);
    tmp.fill(bg);
    draw_app_icon(tmp, 0, 0, icon);
    for (int64_t dy = 0; dy < size; ++dy) {
        const int64_t sy0 = dy * kIconSize / size, sy1 = (dy + 1) * kIconSize / size > sy0 ? (dy + 1) * kIconSize / size : sy0 + 1;
        for (int64_t dx = 0; dx < size; ++dx) {
            const int64_t sx0 = dx * kIconSize / size, sx1 = (dx + 1) * kIconSize / size > sx0 ? (dx + 1) * kIconSize / size : sx0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int64_t sy = sy0; sy < sy1; ++sy)
                for (int64_t sx = sx0; sx < sx1; ++sx) { const uint32_t p = px[sy * kIconSize + sx]; r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255; ++n; }
            dst.put_pixel(uint64_t(x + dx), uint64_t(y + dy), Color{uint8_t(r / n), uint8_t(g / n), uint8_t(b / n)});
        }
    }
}

const char* const kCategoryNames[Desktop::kCategories] = {"Accessories", "Development", "Internet", "System"};
constexpr int64_t kAppMenuW = 620, kAppMenuH = 480, kAmBody = 60, kAmCatH = 36, kAmRowH = 44, kAmSessH = 34,
                  kAmLeftW = 200, kAmRightX = 216;

char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }
bool contains_ci(const char* hay, const char* needle) {
    if (!*needle) return true;
    for (; *hay; ++hay) {
        int k = 0;
        while (needle[k] && hay[k] && lower_ascii(hay[k]) == lower_ascii(needle[k])) ++k;
        if (!needle[k]) return true;
    }
    return false;
}
int slen_(const char* s) { int n = 0; while (s[n]) ++n; return n; }
void copy_label(char* dst, const char* src, int cap) { int i = 0; for (; src[i] && i < cap - 1; ++i) dst[i] = src[i]; dst[i] = 0; }

} // namespace

void draw_icon_small(Framebuffer& fb, int64_t x, int64_t y, int64_t size, Desktop::Icon icon, Color bg) {
    draw_icon_sized(fb, x, y, size, icon, bg);
}

void Desktop::add_app(const char* name, const char* about, Category cat, Icon icon, Action action) {
    if (app_count_ >= 24) return;
    AppEntry& a = apps_[app_count_++];
    copy_label(a.name, name, 24);
    copy_label(a.about, about, 40);
    a.cat = cat; a.icon = icon; a.action = action;
}

void Desktop::add_session(const char* label, Action action) {
    if (session_count_ >= 4) return;
    copy_label(session_[session_count_].label, label, 16);
    session_[session_count_++].action = action;
}

void Desktop::add_settings_item(const char* label, Icon icon, Action action) {
    Popup& p = setmenu_;
    if (p.count >= 16) return;
    PopupItem& it = p.items[p.count];
    it = PopupItem{};
    it.enabled = true;
    it.icon = int(icon);
    copy_label(it.label, label, 48);
    p.actions[p.count++] = action;
}

Rect Desktop::appmenu_rect() const {
    int64_t h = kAppMenuH;
    if (h > lh() - kTopBarH - 4) h = lh() - kTopBarH - 4;
    return {4, kTopBarH, kAppMenuW, h};
}

void Desktop::filter_apps() {
    app_visible_count_ = 0;
    for (int i = 0; i < app_count_; ++i) {
        const AppEntry& a = apps_[i];
        const bool ok = search_[0] ? (contains_ci(a.name, search_) || contains_ci(a.about, search_))
                                   : (app_cat_ < 0 || int(a.cat) == app_cat_);
        if (ok) app_visible_[app_visible_count_++] = i;
    }
    if (app_hover_ >= app_visible_count_) app_hover_ = app_visible_count_ ? 0 : -1;
}

void Desktop::open_appmenu() {
    close_popup(setmenu_);
    close_popup(netpop_);
    close_panel();
    appmenu_open_ = true;
    search_[0] = 0;
    app_cat_ = -1;
    app_hover_ = -1; cat_hover_ = -2; session_hover_ = -1;
    filter_apps();
    focus_before_menu_ = focused_;
    set_focus(nullptr);                        // клавіатура — пошуку в меню
    while (keyboard::get_char() >= 0) {}
    draw_menu_button();
    render_appmenu();
}

void Desktop::close_appmenu() {
    if (!appmenu_open_) return;
    appmenu_open_ = false;
    invalidate(appmenu_rect());
    draw_menu_button();
    Window* w = focus_before_menu_;
    focus_before_menu_ = nullptr;
    for (int i = 0; i < count_; ++i) if (windows_[i] == w && w->visible) { set_focus(w); break; }
}

void Desktop::render_appmenu() {
    const Rect m = appmenu_rect();
    if (appmenu_buf_.width() != uint64_t(m.w) || appmenu_buf_.height() != uint64_t(m.h)) {
        delete[] appmenu_buf_.row(0);
        appmenu_buf_ = make_buffer(m.w, m.h);
    }
    Framebuffer& b = appmenu_buf_;
    const Color bg{32, 29, 48}, white{255, 255, 255}, dim{150, 146, 180}, sel{74, 62, 108}, hot{255, 140, 60};
    b.fill(bg);
    b.fill_rect(0, 0, m.w, 2, hot);

    // Пошук.
    b.fill_rect(12, 12, m.w - 24, 34, {20, 18, 34});
    if (search_[0]) {
        b.fill_rect(12, 44, m.w - 24, 2, hot);
        b.draw_text(24, 21, search_, white, 2);
        const int64_t cx = 24 + int64_t(slen_(search_)) * 16;
        b.fill_rect(uint64_t(cx + 2), 20, 2, 18, hot);              // курсор
    } else {
        b.draw_text(24, 25, "Type to search...", dim, 1);
    }
    ring(b, m.w - 38, 27, 7, 2, dim);
    for (int k = 0; k < 6; ++k) b.fill_rect(uint64_t(m.w - 32 + k), uint64_t(33 + k), 2, 2, dim);

    // Категорії.
    for (int c = -1; c < kCategories; ++c) {
        const int64_t y = kAmBody + (c + 1) * kAmCatH;
        const bool active = !search_[0] && c == app_cat_;
        if (active) b.fill_rect(8, uint64_t(y), kAmLeftW - 8, kAmCatH - 4, sel);
        if (active) b.fill_rect(8, uint64_t(y), 3, kAmCatH - 4, hot);
        b.draw_text(20, uint64_t(y + 9), c < 0 ? "All apps" : kCategoryNames[c], active ? white : Color{215, 212, 235}, 2);
    }
    b.fill_rect(kAmLeftW + 6, kAmBody, 1, uint64_t(m.h - kAmBody - 12), {70, 64, 96});

    // Сон / перезапуск / вимкнення — внизу ліворуч.
    for (int k = 0; k < session_count_; ++k) {
        const int64_t y = m.h - 12 - (session_count_ - k) * kAmSessH;
        if (k == session_hover_) b.fill_rect(8, uint64_t(y), kAmLeftW - 8, kAmSessH - 4, hot);
        const Color gc = k == session_hover_ ? white : Color{255, 180, 110};
        const int64_t gx = 22, gy = y + 15;
        if (k == 0) { disc(b, gx, gy, 7, gc); disc(b, gx + 4, gy - 3, 6, k == session_hover_ ? hot : bg); }   // місяць
        else { ring(b, gx, gy, 8, 2, gc); b.fill_rect(uint64_t(gx - 1), uint64_t(gy - 10), 3, 9, k == session_hover_ ? hot : bg);
               b.fill_rect(uint64_t(gx - 1), uint64_t(gy - 9), 2, 8, gc); }
        b.draw_text(40, uint64_t(y + 11), session_[k].label, white, 1);
    }

    // Програми.
    if (!app_visible_count_) b.draw_text(kAmRightX + 8, kAmBody + 12, "Nothing found", dim, 2);
    for (int v = 0; v < app_visible_count_; ++v) {
        const int64_t y = kAmBody + v * kAmRowH;
        if (y + kAmRowH > m.h - 8) break;
        const AppEntry& a = apps_[app_visible_[v]];
        const bool h = v == app_hover_;
        if (h) b.fill_rect(kAmRightX, uint64_t(y), uint64_t(m.w - kAmRightX - 10), kAmRowH - 4, hot);
        draw_icon_sized(b, kAmRightX + 6, y + 4, 32, a.icon, h ? hot : bg);
        b.draw_text(kAmRightX + 50, uint64_t(y + 5), a.name, white, 2);
        b.draw_text(kAmRightX + 50, uint64_t(y + 26), a.about, h ? Color{255, 235, 215} : dim, 1);
    }
    invalidate(m);
}

bool Desktop::appmenu_mouse(bool pressed) {
    if (!appmenu_open_) return false;
    const Rect m = appmenu_rect();
    if (!m.contains(mx_, my_)) {
        if (pressed) close_appmenu();
        return pressed;                                   // клік повз меню лише закриває його
    }
    const int64_t x = mx_ - m.x, y = my_ - m.y;
    int app = -1, sess = -1;
    if (x >= kAmRightX && y >= kAmBody) {
        const int v = int((y - kAmBody) / kAmRowH);
        if (v < app_visible_count_) app = v;
    }
    if (x < kAmLeftW) {
        for (int k = 0; k < session_count_; ++k) {
            const int64_t sy = m.h - 12 - (session_count_ - k) * kAmSessH;
            if (y >= sy && y < sy + kAmSessH) sess = k;
        }
        const int64_t cy = y - kAmBody;
        if (cy >= 0 && cy < (kCategories + 1) * kAmCatH && sess < 0) {
            const int c = int(cy / kAmCatH) - 1;
            if ((c != app_cat_ || search_[0]) && (pressed || !search_[0])) {   // як у Cinnamon: категорія — від наведення
                search_[0] = 0;
                app_cat_ = c;
                app_hover_ = -1;
                filter_apps();
                render_appmenu();
            }
        }
    }
    if (app != app_hover_ || sess != session_hover_) {
        app_hover_ = app; session_hover_ = sess;
        render_appmenu();
    }
    if (pressed) {
        Action a = app >= 0 ? apps_[app_visible_[app]].action : sess >= 0 ? session_[sess].action : nullptr;
        if (a) {
            close_appmenu();
            if (deferred_count_ < kMaxDeferred) deferred_[deferred_count_++] = {a, nullptr, 0};
        }
    }
    return true;
}

void Desktop::appmenu_key(int k) {
    if (!appmenu_open_) return;
    int n = slen_(search_);
    if (k == 27) { close_appmenu(); return; }
    if (k == '\n' || k == '\r') {
        const int v = app_hover_ >= 0 ? app_hover_ : 0;
        if (v < app_visible_count_) {
            Action a = apps_[app_visible_[v]].action;
            close_appmenu();
            if (deferred_count_ < kMaxDeferred) deferred_[deferred_count_++] = {a, nullptr, 0};
        }
        return;
    }
    if (k == keyboard::KeyDown) { if (app_hover_ + 1 < app_visible_count_) ++app_hover_; render_appmenu(); return; }
    if (k == keyboard::KeyUp) { if (app_hover_ > 0) --app_hover_; render_appmenu(); return; }
    if (k == '\b') { if (n) search_[n - 1] = 0; }
    else if (k >= 32 && k < 127 && n < 22) { search_[n] = char(k); search_[n + 1] = 0; }
    else return;
    app_hover_ = search_[0] ? 0 : -1;
    filter_apps();
    render_appmenu();
}

void Desktop::draw_background() {
    const int64_t w = wallpaper_.width(), h = wallpaper_.height();
    paint_backdrop(0, kTopBarH, w, h - kTopBarH);
    wallpaper_.gradient_rect(0, 0, w, kTopBarH, {255, 160, 60}, {200, 70, 40});
    for (int i = 0; i < icon_count_; ++i) draw_icon(i);
}

// Значок батареї: контур, "носик" і заливка за рівнем заряду.
void draw_battery_icon(Framebuffer& fb, int64_t x, int64_t y, unsigned percent, bool charging) {
    const Color frame{255, 255, 255};
    fb.fill_rect(x, y, 34, 2, frame);
    fb.fill_rect(x, y + 14, 34, 2, frame);
    fb.fill_rect(x, y, 2, 16, frame);
    fb.fill_rect(x + 32, y, 2, 16, frame);
    fb.fill_rect(x + 34, y + 5, 3, 6, frame);
    const Color fill = charging ? Color{120, 220, 255} : percent > 20 ? Color{90, 230, 120}
                     : percent > 10 ? Color{255, 160, 50} : Color{255, 70, 60};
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
    const int64_t area = kTaskStart - 4;
    wallpaper_.gradient_rect(0, 0, area, kTopBarH, {255, 160, 60}, {200, 70, 40});
    // Сама кнопка: темніша плашка з рамкою, при відкритому меню — ще темніша.
    const int64_t bx = 6, by = 4, bw = kMenuButtonW - 12, bh = kTopBarH - 8;
    const Color frame{255, 214, 170};
    wallpaper_.fill_rect(bx, by, bw, bh, appmenu_open_ ? Color{90, 28, 16} : Color{150, 52, 28});
    wallpaper_.fill_rect(bx, by, bw, 1, frame);
    wallpaper_.fill_rect(bx, by + bh - 1, bw, 1, frame);
    wallpaper_.fill_rect(bx, by, 1, bh, frame);
    wallpaper_.fill_rect(bx + bw - 1, by, 1, bh, frame);
    wallpaper_.draw_text(bx + 10, by + 4, "Zoria", {255, 255, 255}, 2);
    // Трикутник "вниз" — натисни, тут меню.
    for (int64_t i = 0; i < 5; ++i) wallpaper_.fill_rect(bx + bw - 22 + i, by + 9 + i, 11 - 2 * i, 1, {255, 255, 255});
    // Шестерня — меню налаштувань.
    {
        const int64_t gx = kGearX, gw = kGearW - 6;
        wallpaper_.fill_rect(gx, by, gw, bh, setmenu_.open ? Color{90, 28, 16} : Color{150, 52, 28});
        wallpaper_.fill_rect(gx, by, gw, 1, frame);
        wallpaper_.fill_rect(gx, by + bh - 1, gw, 1, frame);
        wallpaper_.fill_rect(gx, by, 1, bh, frame);
        wallpaper_.fill_rect(gx + gw - 1, by, 1, bh, frame);
        const int64_t cx = gx + gw / 2, cy = kTopBarH / 2;
        static const int ox[8] = {0, 6, 8, 6, 0, -6, -8, -6}, oy[8] = {-8, -6, 0, 6, 8, 6, 0, -6};
        for (int k = 0; k < 8; ++k) disc(wallpaper_, cx + ox[k], cy + oy[k], 2, {255, 255, 255});
        disc(wallpaper_, cx, cy, 6, {255, 255, 255});
        disc(wallpaper_, cx, cy, 2, setmenu_.open ? Color{90, 28, 16} : Color{150, 52, 28});
    }
    // Версія — окремо, дрібніше, поза кнопками.
    wallpaper_.draw_text(kGearX + kGearW + 4, 12, title_, {255, 240, 220}, 1);
    invalidate({0, 0, area, kTopBarH});
}

void Desktop::add_menu_item(const char* label, Action action) {
    if (menu_.count >= 16) return;
    PopupItem& it = menu_.items[menu_.count];
    it = PopupItem{};
    it.separator = label == nullptr;
    it.enabled = label != nullptr;
    if (label) { int i = 0; for (; label[i] && i < 47; ++i) it.label[i] = label[i]; it.label[i] = 0; }
    menu_.actions[menu_.count] = action;
    ++menu_.count;
}

void Desktop::defer(Action action) {
    IrqGuard guard;
    if (deferred_count_ < kMaxDeferred) deferred_[deferred_count_++] = {action, nullptr, 0};
}

void Desktop::show(Window* w) {
    IrqGuard guard;
    w->minimized = false;
    if (!w->visible) toggle(w);
    raise(w);
    set_focus(w);
    invalidate(w->frame());
}

// ---- Спливні меню ---------------------------------------------------------------------
namespace {
int64_t item_height(const Desktop::PopupItem& it) {
    if (it.separator) return 10;
    return (it.enabled || it.fn) ? 34 : 22;      // підписи-пояснення нижчі за пункти
}
}
Rect Desktop::popup_rect(const Popup& p) const {
    int64_t h = 8;
    for (int i = 0; i < p.count; ++i) h += item_height(p.items[i]);
    return {p.x, kTopBarH, p.w, h};
}

int Desktop::popup_item_at(const Popup& p, int64_t x, int64_t y) const {
    const Rect m = popup_rect(p);
    if (!m.contains(x, y)) return -1;
    int64_t cy = m.y + 4;
    for (int i = 0; i < p.count; ++i) {
        const int64_t h = item_height(p.items[i]);
        if (y >= cy && y < cy + h) return p.items[i].enabled ? i : -1;
        cy += h;
    }
    return -1;
}

void Desktop::render_popup(Popup& p) {
    const Rect m = popup_rect(p);
    if (p.buf.width() != uint64_t(m.w) || p.buf.height() != uint64_t(m.h)) p.buf = make_buffer(m.w, m.h);
    p.buf.fill(Color{34, 30, 52});
    p.buf.fill_rect(0, 0, m.w, 2, {255, 140, 60});
    int64_t y = 4;
    for (int i = 0; i < p.count; ++i) {
        const PopupItem& it = p.items[i];
        if (it.separator) {
            p.buf.fill_rect(12, y + kMenuSepH / 2, m.w - 24, 1, {90, 84, 120});
            y += kMenuSepH;
            continue;
        }
        const int64_t h = item_height(it);
        if (i == p.hover) p.buf.fill_rect(4, y, m.w - 8, h, {255, 140, 60});
        if (it.icon >= 0) {                              // пункт зі значком (меню налаштувань)
            draw_icon_sized(p.buf, 12, y + 5, 24, Icon(it.icon), i == p.hover ? Color{255, 140, 60} : Color{34, 30, 52});
            p.buf.draw_text(46, y + 9, it.label, {255, 255, 255}, 2);
            y += h;
            continue;
        }
        // Активні пункти — великим шрифтом, підписи-пояснення — дрібним і тьмяним.
        if (it.enabled || it.fn) p.buf.draw_text(16, y + 9, it.label, {255, 255, 255}, 2);
        else p.buf.draw_text(16, y + 7, it.label, {170, 165, 200}, 1);
        y += h;
    }
    invalidate(m);
}

void Desktop::close_popup(Popup& p) {
    if (!p.open) return;
    p.open = false;
    invalidate(popup_rect(p));
    if (&p == &menu_ || &p == &setmenu_) draw_menu_button();
}

bool Desktop::popup_mouse(Popup& p, bool pressed) {
    if (!p.open) return false;
    const int hover = popup_item_at(p, mx_, my_);
    if (hover != p.hover) { p.hover = hover; render_popup(p); }
    if (!pressed) return false;
    close_popup(p);
    if (hover >= 0 && deferred_count_ < kMaxDeferred) {
        const PopupItem& it = p.items[hover];
        deferred_[deferred_count_++] = {p.actions[hover], it.fn, it.arg};
    }
    return hover >= 0 || my_ < kTopBarH;          // клік по пункту або по панелі — з'їдено
}

void Desktop::open_network_popup() {
    Popup& p = netpop_;
    p.count = net_fill_ ? net_fill_(p.items, 16) : 0;
    for (int i = 0; i < p.count; ++i) p.actions[i] = nullptr;
    if (!p.count) return;
    p.w = 420;
    p.x = tray_left() + kNetIconW - p.w;
    if (p.x < 0) p.x = 0;
    p.open = true;
    p.hover = -1;
    render_popup(p);
}

// ---- Панелі трею (батарея, годинник) -------------------------------------------------------
Rect Desktop::panel_rect() const {
    const TrayPanel& p = panels_[panel_open_];
    int64_t x = lw() - p.w - 6;
    if (panel_open_ == 3) x = snd_left() + kSndW - p.w;   // під значком звуку
    if (panel_open_ == 1) {                       // під значком батареї
        const int64_t bx = lw() - 8 * 2 * 8 - 16 - 150;
        x = bx + 140 - p.w;
        if (x + p.w > lw() - 6) x = lw() - 6 - p.w;
    }
    if (x < 0) x = 0;
    return {x, kTopBarH, p.w, p.h};
}

void Desktop::render_panel() {
    if (!panel_open_) return;
    const Rect r = panel_rect();
    if (panel_buf_.width() != uint64_t(r.w) || panel_buf_.height() != uint64_t(r.h)) {
        delete[] panel_buf_.row(0);
        panel_buf_ = make_buffer(r.w, r.h);
    }
    panel_buf_.fill(Color{34, 30, 52});
    panels_[panel_open_].draw(panel_buf_);
    panel_buf_.fill_rect(0, 0, r.w, 2, {255, 140, 60});
    invalidate(r);
}

void Desktop::open_panel(int which) {
    if (!panels_[which].draw) return;
    const bool same = panel_open_ == which;
    close_panel();
    if (same) return;                              // повторний клік — закрити
    menu_.open = false;
    close_popup(netpop_);
    panel_open_ = which;
    render_panel();
}

void Desktop::close_panel() {
    if (!panel_open_) return;
    invalidate(panel_rect());
    const bool snd = panel_open_ == 3;
    panel_open_ = 0;
    if (snd) draw_tray_sound();
}

void Desktop::sound_wheel_trampoline(int dir) {
    Desktop& d = desktop;
    if (d.snd_wheel_) d.snd_wheel_(dir);
    IrqGuard g;
    d.draw_tray_sound();
    if (d.panel_open_ == 3) d.render_panel();
}

void Desktop::panel_click_trampoline(int packed) {
    Desktop& d = desktop;
    if (!d.panel_open_ || !d.panels_[d.panel_open_].click) return;
    if (d.panels_[d.panel_open_].click(packed & 0xFFFF, packed >> 16)) {
        IrqGuard g;
        d.render_panel();
        if (d.panel_open_ == 3) d.draw_tray_sound();
    }
}

// ---- Сповіщення -------------------------------------------------------------------------
void Desktop::notify(const char* title, const char* text, ActionArg click, int arg) {
    IrqGuard guard;
    int i = 0;
    for (; title[i] && i < 47; ++i) toast_.title[i] = title[i];
    toast_.title[i] = 0;
    for (i = 0; text[i] && i < 63; ++i) toast_.text[i] = text[i];
    toast_.text[i] = 0;
    toast_.click = click;
    toast_.arg = arg;
    toast_.pending = true;                    // намалює update() у потоці робочого столу
}

Rect Desktop::toast_rect() const {
    const int64_t w = 380, h = 66;
    return {lw() - w - 12, lh() - h - 12, w, h};
}

void Desktop::render_toast() {
    const Rect r = toast_rect();
    if (toast_.buf.width() != uint64_t(r.w)) toast_.buf = make_buffer(r.w, r.h);
    Framebuffer& b = toast_.buf;
    b.fill(Color{34, 30, 52});
    b.fill_rect(0, 0, 4, r.h, {255, 140, 60});                       // помаранчева смужка зліва
    b.fill_rect(0, 0, r.w, 1, {90, 84, 120});
    b.fill_rect(0, r.h - 1, r.w, 1, {90, 84, 120});
    b.fill_rect(r.w - 1, 0, 1, r.h, {90, 84, 120});
    b.draw_text(16, 12, toast_.title, {255, 255, 255}, 2);
    b.draw_text(16, 42, toast_.text, {200, 195, 225}, 1);
    toast_.shown = true;
    toast_.until = timer::ticks() + 600;                               // 6 секунд
    invalidate(r);
}

void Desktop::hide_toast() {
    if (!toast_.shown) return;
    toast_.shown = false;
    invalidate(toast_rect());
}

// ---- Панель програм і трей --------------------------------------------------------------
int64_t Desktop::tray_left() const {
    const int64_t clock_x = int64_t(wallpaper_.width()) - 8 * 2 * 8 - 16;
    return clock_x - 150 - kNetIconW - 6;
}

void Desktop::draw_tray_network() {
    const int state = net_state_ ? net_state_() : 0;
    net_state_drawn_ = state;
    const int64_t x = tray_left();
    wallpaper_.gradient_rect(x, 0, kNetIconW, kTopBarH, {255, 160, 60}, {200, 70, 40});
    if (netpop_.open) wallpaper_.fill_rect(x + 2, 3, kNetIconW - 4, kTopBarH - 6, {150, 52, 28});
    // Значок — чотири стовпчики сигналу; заповнені — скільки є, решта — контуром.
    for (int i = 0; i < 4; ++i) {
        const int64_t bh = 4 + 4 * i, bx = x + 6 + i * 6, by = 24 - bh;
        const bool lit = state >= 2 + i;
        if (lit) wallpaper_.fill_rect(bx, by, 4, bh, {255, 255, 255});
        else {
            wallpaper_.fill_rect(bx, by, 4, 1, {255, 225, 200});
            wallpaper_.fill_rect(bx, by + bh - 1, 4, 1, {255, 225, 200});
            wallpaper_.fill_rect(bx, by, 1, bh, {255, 225, 200});
            wallpaper_.fill_rect(bx + 3, by, 1, bh, {255, 225, 200});
        }
    }
    if (state == 0) {                               // немає мережі — маленький хрестик
        for (int i = 0; i < 6; ++i) {
            wallpaper_.fill_rect(x + 26 + i, 6 + i, 2, 1, {255, 255, 255});
            wallpaper_.fill_rect(x + 31 - i, 6 + i, 2, 1, {255, 255, 255});
        }
    }
    invalidate({x, 0, kNetIconW, kTopBarH});
}

void Desktop::draw_tray_sound() {
    const int st = snd_state_ ? snd_state_() : 0;
    snd_state_drawn_ = st;
    const int64_t x = snd_left();
    wallpaper_.gradient_rect(x, 0, kSndW, kTopBarH, {255, 160, 60}, {200, 70, 40});
    if (panel_open_ == 3) wallpaper_.fill_rect(x + 2, 3, kSndW - 4, kTopBarH - 6, {150, 52, 28});
    if (!snd_state_) { invalidate({x, 0, kSndW, kTopBarH}); return; }
    const Color white{255, 255, 255}, dim{255, 215, 185};
    const Color body = st == 0 ? dim : white;
    // Динамік: квадратик і розтруб.
    wallpaper_.fill_rect(x + 5, 13, 4, 6, body);
    for (int i = 0; i < 5; ++i) wallpaper_.fill_rect(x + 9 + i, 13 - i, 1, 6 + 2 * i, body);
    if (st <= 1) {                                  // немає звуку або вимкнено — хрестик
        for (int i = 0; i < 6; ++i) {
            wallpaper_.fill_rect(x + 17 + i, 13 + i, 2, 1, white);
            wallpaper_.fill_rect(x + 22 - i, 13 + i, 2, 1, white);
        }
    } else {                                        // хвилі: скільки — така й гучність
        for (int w = 0; w < st - 1; ++w) {
            const int64_t r = 4 + w * 4, cx = x + 14;
            for (int64_t dy = -r; dy <= r; ++dy) {
                int64_t dx = 0;
                while ((dx + 1) * (dx + 1) + dy * dy <= r * r) ++dx;
                wallpaper_.fill_rect(cx + dx, 16 + dy, 1, 1, white);
            }
        }
    }
    invalidate({x, 0, kSndW, kTopBarH});
}

void Desktop::draw_tray_lang() {
    const int l = keyboard::layout();
    lang_drawn_ = l;
    const int64_t x = lang_left();
    wallpaper_.gradient_rect(x, 0, kLangW, kTopBarH, {255, 160, 60}, {200, 70, 40});
    wallpaper_.draw_text(uint64_t(x + 7), 12, l ? "UK" : "EN", {255, 255, 255}, 1);
    wallpaper_.draw_text(uint64_t(x + 8), 12, l ? "UK" : "EN", {255, 255, 255}, 1);   // жирніше
    invalidate({x, 0, kLangW, kTopBarH});
}

uint32_t Desktop::taskbar_signature() const {
    uint32_t h = 2166136261u;
    auto mix = [&](uint64_t v) { h = (h ^ uint32_t(v)) * 16777619u; h = (h ^ uint32_t(v >> 32)) * 16777619u; };
    for (int i = 0; i < count_; ++i) {
        const Window* w = windows_[i];
        mix(reinterpret_cast<uint64_t>(w));
        mix(uint64_t(w->visible) | uint64_t(w->minimized) << 1 | uint64_t(w == focused_) << 2);
    }
    return h;
}

void Desktop::draw_taskbar() {
    task_sig_ = taskbar_signature();
    const int64_t left = kTaskStart, right = snd_left() - 8;
    wallpaper_.gradient_rect(left, 0, right - left, kTopBarH, {255, 160, 60}, {200, 70, 40});
    // Кнопки в порядку відкриття (нижні вікна — першими), лише відкриті або згорнуті.
    task_count_ = 0;
    for (int i = 0; i < count_; ++i) {
        Window* w = windows_[i];
        if (w->visible || w->minimized) tasks_[task_count_++] = {w, 0, 0};
    }
    if (task_count_) {
        int64_t bw = (right - left) / task_count_;
        if (bw > 190) bw = 190;
        for (int i = 0; i < task_count_; ++i) {
            TaskSlot& t = tasks_[i];
            t.x = left + i * bw;
            t.width = bw - 4;
            const bool active = t.w == focused_ && t.w->visible;
            const Color bg = active ? Color{110, 36, 20} : t.w->minimized ? Color{214, 110, 60} : Color{168, 62, 34};
            wallpaper_.fill_rect(t.x, 4, t.width, kTopBarH - 8, bg);
            if (active) wallpaper_.fill_rect(t.x, kTopBarH - 6, t.width, 2, {255, 214, 170});
            // Назва вікна, скорочена під ширину кнопки (шрифт 8x8).
            char label[32];
            const char* title = t.w->title();
            int maxc = int((t.width - 12) / 8);
            if (maxc > 31) maxc = 31;
            int n = 0;
            while (title[n] && n < maxc) { label[n] = title[n]; ++n; }
            if (title[n] && n >= 2) { label[n - 1] = '.'; label[n - 2] = '.'; }
            label[n] = 0;
            wallpaper_.draw_text(t.x + 6, 12, label, t.w->minimized ? Color{255, 235, 215} : Color{255, 255, 255}, 1);
        }
    }
    invalidate({left, 0, right - left, kTopBarH});
}

void Desktop::add(Window* w) {
    IrqGuard guard; // захист від втручання інших потоків
    if (count_ >= kMaxWindows) return;
    {   // нове вікно — правіше від стовпця значків, якщо на екрані є місце
        const Rect f = w->frame();
        constexpr int64_t kIconsRight = 16 + kIconCellW + 8;
        if (icon_count_ && f.x < kIconsRight && kIconsRight + f.w <= lw()) w->move_to(kIconsRight, f.y);
    }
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
    if (resizing_ == w) { invalidate(resize_preview_); resizing_ = nullptr; }
    if (resize_apply_ == w) resize_apply_ = nullptr;
    if (maximize_ == w) maximize_ = nullptr;
    if (title_click_win_ == w) title_click_win_ = nullptr;
    if (focused_ == w) {
        focused_ = nullptr;
        for (int k = count_ - 1; k >= 0; --k)
            if (windows_[k]->visible) { set_focus(windows_[k]); break; }
    }
    invalidate(w->frame());
}

Rect Desktop::screen_rect() const { return {0, kTopBarH, lw(), lh() - kTopBarH}; }

// ---- Масштаб інтерфейсу -------------------------------------------------------------------
// Кожен піксель екрана накриває шматок логічного зображення завдовжки L/P пікселів;
// колір — середнє логічних пікселів, зважене тим, яку частину кожного він накриває.
// Так 125% лишається чітким (без "сходинок"), а 75% — читабельним (без пропуску рядків).
namespace {
void make_taps(Desktop* , uint64_t logical, uint64_t physical, void* out_raw) {
    struct Tap { uint16_t first; uint8_t count; uint16_t w[3]; };
    auto* out = static_cast<Tap*>(out_raw);
    const uint64_t step = (logical << 16) / physical;            // 16.16
    for (uint64_t p = 0; p < physical; ++p) {
        const uint64_t a = p * step, b = a + step;
        Tap t{};
        t.first = uint16_t(a >> 16);
        uint32_t sum = 0;
        for (uint64_t i = a >> 16; (i << 16) < b && t.count < 3 && i < logical; ++i) {
            const uint64_t lo = (i << 16) > a ? (i << 16) : a;
            const uint64_t hi = ((i + 1) << 16) < b ? ((i + 1) << 16) : b;
            t.w[t.count] = uint16_t((hi - lo) * 256 / step);
            sum += t.w[t.count];
            ++t.count;
        }
        if (t.count) t.w[0] = uint16_t(t.w[0] + (256 - sum));     // залишок округлення
        out[p] = t;
    }
}
}  // namespace

void Desktop::build_scale_taps() {
    delete[] taps_x_; delete[] taps_y_;
    taps_x_ = taps_y_ = nullptr;
    if (scale_ == 100) return;
    taps_x_ = new Tap[screen_->width()];
    taps_y_ = new Tap[screen_->height()];
    make_taps(this, back_.width(), screen_->width(), taps_x_);
    make_taps(this, back_.height(), screen_->height(), taps_y_);
}

void Desktop::set_scale(int percent) {
    if (percent != 75 && percent != 125) percent = 100;
    IrqGuard guard;
    if (percent == scale_ && back_.width()) return;
    scale_ = percent;
    const uint64_t w = screen_->width() * 100 / uint64_t(percent), h = screen_->height() * 100 / uint64_t(percent);
    delete[] back_.row(0);
    delete[] wallpaper_.row(0);
    back_ = make_buffer(w, h);
    wallpaper_ = make_buffer(w, h);
    build_scale_taps();
    draw_background();
    draw_menu_button();
    draw_clock();
    draw_taskbar();
    draw_tray_network();
    draw_tray_lang();
    draw_tray_sound();
    menu_.open = netpop_.open = setmenu_.open = false;
    appmenu_open_ = false;
    panel_open_ = 0;
    toast_.shown = false;
    // Вікна, що опинились за межами меншого столу, — всередину.
    for (int i = 0; i < count_; ++i) {
        Window* win = windows_[i];
        const Rect f = win->frame();
        int64_t x = f.x, y = f.y;
        if (x + f.w > lw()) x = lw() - f.w;
        if (y + f.h > lh()) y = lh() - f.h;
        if (x < 0) x = 0;
        if (y < kTopBarH) y = kTopBarH;
        win->move_to(x, y);
    }
    mx_ = pmx_ * 100 / scale_;
    my_ = pmy_ * 100 / scale_;
    flush_all();
}

void Desktop::present(const Rect& r) {
    if (scale_ == 100) {
        for (int64_t y = r.y; y < r.y + r.h; ++y)
            copy_pixels(screen_->row(y) + r.x, back_.row(y) + r.x, r.w);
        return;
    }
    // Які пікселі екрана залежать від цього логічного прямокутника (із запасом на 1).
    const int64_t sw = int64_t(screen_->width()), sh = int64_t(screen_->height());
    int64_t x0 = r.x * scale_ / 100 - 1, y0 = r.y * scale_ / 100 - 1;
    int64_t x1 = ((r.x + r.w) * scale_ + 99) / 100 + 1, y1 = ((r.y + r.h) * scale_ + 99) / 100 + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > sw) x1 = sw;
    if (y1 > sh) y1 = sh;
    for (int64_t py = y0; py < y1; ++py) {
        const Tap& ty = taps_y_[py];
        uint32_t* out = screen_->row(py);
        for (int64_t px = x0; px < x1; ++px) {
            const Tap& tx = taps_x_[px];
            uint32_t r8 = 0, g8 = 0, b8 = 0;
            for (int j = 0; j < ty.count; ++j) {
                const uint32_t* row = back_.row(ty.first + j);
                uint32_t rr = 0, gg = 0, bb = 0;
                for (int i = 0; i < tx.count; ++i) {
                    const uint32_t c = row[tx.first + i], w = tx.w[i];
                    rr += ((c >> 16) & 0xFF) * w; gg += ((c >> 8) & 0xFF) * w; bb += (c & 0xFF) * w;
                }
                const uint32_t w = ty.w[j];
                r8 += (rr >> 8) * w; g8 += (gg >> 8) * w; b8 += (bb >> 8) * w;
            }
            out[px] = ((r8 >> 8) << 16) | ((g8 >> 8) << 8) | (b8 >> 8);
        }
    }
}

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

void Desktop::toggle_maximize(Window* w) {
    if (w && w->resizable()) maximize_ = w;
}

void Desktop::on_mouse(int dx, int dy, uint8_t buttons, int wheel) {
    IrqGuard guard; // захист від втручання інших потоків
    const Rect old_cursor{mx_, my_, kCursorW, kCursorH};
    pmx_ = max64(0, min64(int64_t(screen_->width()) - 1, pmx_ + dx));
    pmy_ = max64(0, min64(int64_t(screen_->height()) - 1, pmy_ + dy));
    mx_ = pmx_ * 100 / scale_;
    my_ = pmy_ * 100 / scale_;
    invalidate(old_cursor);
    invalidate({mx_, my_, kCursorW, kCursorH});

    const bool left_now = buttons & 1, left_before = buttons_ & 1;
    buttons_ = buttons;

    // Колесо над значком звуку — гучність.
    if (wheel && my_ < kTopBarH && mx_ >= snd_left() && mx_ < snd_left() + kSndW && snd_wheel_) {
        if (deferred_count_ < kMaxDeferred) deferred_[deferred_count_++] = {nullptr, sound_wheel_trampoline, wheel > 0 ? 1 : -1};
        return;
    }
    // Колесо: вікну під курсором (меню й панелі колесо не прокручує).
    if (wheel && !menu_.open && !netpop_.open && !setmenu_.open && !appmenu_open_ && !panel_open_ && my_ >= kTopBarH) {
        Window* w = window_at(mx_, my_);
        if (w && w->content_rect().contains(mx_, my_)) {
            const Rect c = w->content_rect();
            w->on_wheel(wheel, mx_ - c.x, my_ - c.y);
        }
    }

    // Спливні меню: підсвітка під курсором, клік по пункту, клік повз — закрити.
    const bool pressed = left_now && !left_before;
    if (popup_mouse(menu_, pressed)) return;
    if (appmenu_mouse(pressed)) return;
    if (popup_mouse(setmenu_, pressed)) return;
    if (popup_mouse(netpop_, pressed)) { draw_tray_network(); return; }
    if (panel_open_ && pressed) {
        const Rect pr = panel_rect();
        if (pr.contains(mx_, my_)) {
            if (deferred_count_ < kMaxDeferred)
                deferred_[deferred_count_++] = {nullptr, panel_click_trampoline, int((mx_ - pr.x) | ((my_ - pr.y) << 16))};
            return;
        }
        const int64_t cx = lw() - 8 * 2 * 8 - 16;
        const bool on_icon = my_ < kTopBarH && (mx_ >= cx - 150 || (mx_ >= snd_left() && mx_ < snd_left() + kSndW));   // клік по тому ж значку обробимо нижче
        if (!on_icon) { close_panel(); if (my_ >= kTopBarH) return; }
    }
    if (pressed && toast_.shown && toast_rect().contains(mx_, my_)) {   // клік по сповіщенню
        if (toast_.click && deferred_count_ < kMaxDeferred) deferred_[deferred_count_++] = {nullptr, toast_.click, toast_.arg};
        hide_toast();
        return;
    }
    if (pressed && my_ < kTopBarH) {
        if (mx_ < kMenuButtonW && app_count_) {         // кнопка "Zoria" — меню програм
            open_appmenu();
            return;
        }
        if (mx_ >= kGearX && mx_ < kGearX + kGearW && setmenu_.count) {   // шестерня — налаштування
            close_panel();
            close_popup(netpop_);
            setmenu_.x = kGearX; setmenu_.w = 250;
            setmenu_.open = true;
            setmenu_.hover = -1;
            draw_menu_button();
            render_popup(setmenu_);
            return;
        }
        const int64_t clock_x = lw() - 8 * 2 * 8 - 16;
        if (mx_ >= clock_x - 4) { open_panel(2); return; }              // годинник
        if (mx_ >= clock_x - 150 && mx_ < clock_x - 10) { open_panel(1); return; }   // батарея
        const int64_t ll = lang_left();
        if (mx_ >= ll && mx_ < ll + kLangW) { keyboard::toggle_layout(); draw_tray_lang(); return; }   // EN/UK
        const int64_t sl = snd_left();
        if (mx_ >= sl && mx_ < sl + kSndW && snd_state_) { open_panel(3); draw_tray_sound(); return; }   // звук
        const int64_t tl = tray_left();
        if (mx_ >= tl && mx_ < tl + kNetIconW) {         // значок мережі
            close_panel();
            open_network_popup();
            draw_tray_network();
            return;
        }
        for (int i = 0; i < task_count_; ++i) {          // кнопка програми на панелі
            TaskSlot& t = tasks_[i];
            if (mx_ < t.x || mx_ >= t.x + t.width) continue;
            Window* w = t.w;
            if (w->visible && w == focused_) {           // активне — згорнути
                w->visible = false;
                w->minimized = true;
                invalidate(w->frame());
                focused_ = nullptr;
                for (int k = count_ - 1; k >= 0; --k) if (windows_[k]->visible) { set_focus(windows_[k]); break; }
            } else {                                     // згорнуте чи позаду — показати і підняти
                w->minimized = false;
                w->visible = true;
                raise(w);
                set_focus(w);
                invalidate(w->frame());
            }
            return;
        }
        return;                                          // клік по порожній панелі
    }

    if (left_now && !left_before) {                       // натиснули ліву кнопку
        Window* w = window_at(mx_, my_);
        if (!w && my_ >= kTopBarH) icon_click(mx_, my_);   // порожній стіл — значки
        if (w) {
            raise(w);
            set_focus(w);
            if (w->closable() && w->close_button().contains(mx_, my_)) {
                if (!w->on_close()) toggle(w);
            } else if (w->resizable() && w->grip().contains(mx_, my_)) {
                resizing_ = w;
                resize_preview_ = w->frame();
                drag_dx_ = w->frame().x + w->frame().w - mx_;
                drag_dy_ = w->frame().y + w->frame().h - my_;
                invalidate(resize_preview_);
            } else if (my_ < w->frame().y + Window::kTitleH) { // за заголовок — тягнемо
                const uint64_t now = timer::ticks();
                const bool twice = title_click_win_ == w && now - title_click_tick_ <= timer::kHz / 2
                                && max64(mx_ - title_click_x_, title_click_x_ - mx_) < 8
                                && max64(my_ - title_click_y_, title_click_y_ - my_) < 8;
                if (twice && w->resizable()) {             // подвійний клік — розгорнути або повернути
                    title_click_win_ = nullptr;
                    maximize_ = w;
                    return;
                }
                title_click_win_ = w; title_click_tick_ = now; title_click_x_ = mx_; title_click_y_ = my_;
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
        if (resizing_) {
            const Rect p = resize_preview_;
            invalidate(p);
            resize_apply_ = resizing_;
            resize_cw_ = p.w - 2 * Window::kBorder;
            resize_ch_ = p.h - Window::kTitleH - Window::kBorder;
            resizing_ = nullptr;
        }
    } else if ((dx || dy) && !dragging_) {
        // Рух: вікну, що "схопило" мишу, або вікну у фокусі, якщо курсор над його вмістом.
        Window* t = capture_ ? capture_ : focused_;
        if (t && t->visible) {
            const Rect c = t->content_rect();
            if (capture_ || (c.contains(mx_, my_) && window_at(mx_, my_) == t))
                t->on_content_mouse(Window::MouseMove, mx_ - c.x, my_ - c.y, buttons);
        }
    }

    if (resizing_) {
        const Rect f = resizing_->frame();
        int64_t nw = mx_ + drag_dx_ - f.x, nh = my_ + drag_dy_ - f.y;
        const int64_t minw = resizing_->min_content_w() + 2 * Window::kBorder;
        const int64_t minh = resizing_->min_content_h() + Window::kTitleH + Window::kBorder;
        if (nw < minw) nw = minw;
        if (nh < minh) nh = minh;
        if (f.x + nw > lw()) nw = lw() - f.x;
        if (f.y + nh > lh()) nh = lh() - f.y;
        invalidate(resize_preview_);
        resize_preview_ = {f.x, f.y, nw, nh};
        invalidate(resize_preview_);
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
    if (toast_.shown && timer::ticks() > toast_.until) hide_toast();
    if (panel_open_) render_panel();
    if (net_state_ && net_state_() != net_state_drawn_) draw_tray_network();
    if (keyboard::layout() != lang_drawn_) draw_tray_lang();
    if (snd_state_ && snd_state_() != snd_state_drawn_) draw_tray_sound();
    for (int i = 0; i < count_; ++i) windows_[i]->on_second();
}

void Desktop::update() {
    if (appmenu_open_) {                         // пошук у меню програм
        int k;
        while ((k = keyboard::get_char()) >= 0) { IrqGuard g; appmenu_key(k); }
    }
    // Відкладені дії (пункти меню, кнопки налаштувань) — з увімкненими перериваннями.
    Deferred todo[kMaxDeferred];
    int n = 0;
    {
        IrqGuard guard;
        n = deferred_count_;
        for (int i = 0; i < n; ++i) todo[i] = deferred_[i];
        deferred_count_ = 0;
    }
    for (int i = 0; i < n; ++i) {
        if (todo[i].fn) todo[i].fn(todo[i].arg);
        else if (todo[i].a) todo[i].a();
    }

    if (maximize_) {                             // розгорнути на весь екран або повернути як було
        IrqGuard g;
        Window* w = maximize_;
        maximize_ = nullptr;
        bool alive = false;
        for (int i = 0; i < count_; ++i) if (windows_[i] == w) alive = true;
        if (alive) {
            const Rect before = w->frame();
            if (w->maximized) {
                const Rect r = w->restore_frame;
                w->move_to(r.x, r.y);
                w->resize(r.w - 2 * Window::kBorder, r.h - Window::kTitleH - Window::kBorder);
                w->maximized = false;
            } else {
                w->restore_frame = before;
                const Rect a = screen_rect();
                w->move_to(a.x, a.y);
                w->resize(a.w - 2 * Window::kBorder, a.h - Window::kTitleH - Window::kBorder);
                w->maximized = true;
            }
            invalidate(before);
            invalidate(w->frame());
        }
    }

    if (resize_apply_) {                         // новий розмір застосовуємо тут, а не з обробника миші
        IrqGuard g;
        Window* w = resize_apply_;
        resize_apply_ = nullptr;
        bool alive = false;
        for (int i = 0; i < count_; ++i) if (windows_[i] == w) alive = true;
        if (alive) {
            const Rect before = w->frame();
            w->resize(resize_cw_, resize_ch_);
            invalidate(before);
            invalidate(w->frame());
        }
    }

    IrqGuard guard; // захист від втручання інших потоків
    if (taskbar_signature() != task_sig_) draw_taskbar();
    if (toast_.pending) { toast_.pending = false; render_toast(); }   // вікна відкрились/закрились/згорнулись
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
    compose({0, 0, lw(), lh()});
}

void Desktop::compose(const Rect& area) {
    const Rect r = area.intersect({0, 0, lw(), lh()});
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

    // Ручка зміни розміру в правому нижньому куті та рамка майбутнього розміру.
    for (int i = 0; i < count_; ++i) {
        const Window* w = windows_[i];
        if (!w->visible || !w->resizable()) continue;
        const Rect g = w->grip();
        if (g.intersect(r).empty()) continue;
        // Чи не закрите це місце вікном вище?
        bool covered = false;
        for (int k = i + 1; k < count_; ++k)
            if (windows_[k]->visible && !windows_[k]->frame().intersect(g).empty()) covered = true;
        if (covered) continue;
        for (int d = 0; d < 3; ++d)                    // три діагональні рисочки
            for (int t = 0; t < 4 + 4 * d; ++t) {
                const int64_t x = g.x + g.w - 3 - t, y = g.y + g.h - 3 - (4 + 4 * d) + t + 1;
                if (r.contains(x, y)) back_.row(y)[x] = w == focused_ ? 0xFFD2A0 : 0x8C8CA8;
            }
    }
    if (resizing_) {
        const Rect p = resize_preview_;
        const Rect edges[4] = {{p.x, p.y, p.w, 2}, {p.x, p.y + p.h - 2, p.w, 2}, {p.x, p.y, 2, p.h}, {p.x + p.w - 2, p.y, 2, p.h}};
        for (const Rect& e : edges) {
            const Rect part = e.intersect(r);
            for (int64_t y = part.y; y < part.y + part.h; ++y)
                for (int64_t x = part.x; x < part.x + part.w; ++x) back_.row(y)[x] = 0xFF9A3C;
        }
    }

    // 3. Спливні меню — над вікнами.
    if (appmenu_open_) {
        const Rect m = appmenu_rect();
        const Rect part = m.intersect(r);
        if (!part.empty())
            for (int64_t y = part.y; y < part.y + part.h; ++y)
                copy_pixels(back_.row(y) + part.x, appmenu_buf_.row(y - m.y) + (part.x - m.x), part.w);
    }
    const Popup* pops[3] = {&menu_, &netpop_, &setmenu_};
    for (const Popup* pp : pops) {
        if (!pp->open) continue;
        const Rect m = popup_rect(*pp);
        const Rect part = m.intersect(r);
        if (!part.empty())
            for (int64_t y = part.y; y < part.y + part.h; ++y)
                copy_pixels(back_.row(y) + part.x, pp->buf.row(y - m.y) + (part.x - m.x), part.w);
    }

    if (panel_open_) {
        const Rect m = panel_rect();
        const Rect part = m.intersect(r);
        if (!part.empty())
            for (int64_t y = part.y; y < part.y + part.h; ++y)
                copy_pixels(back_.row(y) + part.x, panel_buf_.row(y - m.y) + (part.x - m.x), part.w);
    }

    // 4. Сповіщення.
    if (toast_.shown) {
        const Rect t = toast_rect();
        const Rect part = t.intersect(r);
        if (!part.empty())
            for (int64_t y = part.y; y < part.y + part.h; ++y)
                copy_pixels(back_.row(y) + part.x, toast_.buf.row(y - t.y) + (part.x - t.x), part.w);
    }

    // 5. Курсор поверх усього.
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
    present(r);
}

} // namespace gui
