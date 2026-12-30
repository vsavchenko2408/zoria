#include "lock.hpp"
#include "console.hpp"
#include "scheduler.hpp"
#include "serial.hpp"

Console g_log_console;

Console& current_console() {
    if (sched::running()) {
        sched::Thread* t = sched::current();
        if (t && t->con) return *static_cast<Console*>(t->con);
    }
    return g_log_console;
}

Console* panic_console(Framebuffer* screen) {
    static Console c;
    if (!screen) return nullptr;
    c.init(screen, 40, 2);
    return &c;
}

void Console::init(Framebuffer* fb, uint64_t top_px, unsigned scale) {
    fb_ = fb;
    top_ = top_px;
    scale_ = scale;
    cols_ = fb->width() / (8 * scale);
    rows_ = (fb->height() - top_px) / line_height();
    if (cols_ > kMaxCols) cols_ = kMaxCols;
    if (rows_ > kMaxRows) rows_ = kMaxRows;
    clear();
}

void Console::resize() {
    IrqGuard guard;
    uint64_t nc = fb_->width() / (8 * scale_), nr = (fb_->height() - top_) / line_height();
    if (nc > kMaxCols) nc = kMaxCols;
    if (nr > kMaxRows) nr = kMaxRows;
    if (!nc || !nr) return;
    // Нові клітинки — порожні.
    for (uint64_t r = 0; r < nr; ++r)
        for (uint64_t c = (r < rows_ ? cols_ : 0); c < nc; ++c) cells_[r][c] = {' ', fg_, bg_};
    // Курсор опинився нижче нового низу — прокрутити текст угору.
    if (row_ >= nr) {
        const uint64_t shift = row_ - nr + 1;
        const uint64_t w = nc > cols_ ? nc : cols_;
        for (uint64_t r = 0; r + shift < rows_; ++r)
            for (uint64_t c = 0; c < w; ++c) cells_[r][c] = cells_[r + shift][c];
        for (uint64_t r = rows_ - shift; r < nr; ++r)
            for (uint64_t c = 0; c < nc; ++c) cells_[r][c] = {' ', fg_, bg_};
        row_ -= shift;
    }
    cols_ = nc;
    rows_ = nr;
    if (col_ > cols_) col_ = cols_;
    redraw_all();
}

void Console::enable_history() {
    IrqGuard guard;
    if (!hist_) hist_ = new Cell[kHistory * kMaxCols];
}

// Рядок, який зараз видно в рядку row вікна (з урахуванням прокрутки в історію).
const Console::Cell* Console::view_line(uint64_t row) const {
    if (view_ == 0) return cells_[row];
    const uint64_t idx = hist_count_ - view_ + row;        // 0 — найстаріший рядок історії
    if (idx >= hist_count_) return cells_[idx - hist_count_];
    const uint64_t slot = (hist_next_ + kHistory - hist_count_ + idx) % kHistory;
    return hist_ + slot * kMaxCols;
}

void Console::scroll_view(int lines) {
    IrqGuard guard;
    if (!hist_ || !fb_) return;
    int64_t v = int64_t(view_) + lines;
    if (v < 0) v = 0;
    if (v > int64_t(hist_count_)) v = int64_t(hist_count_);
    if (uint64_t(v) == view_) return;
    view_ = uint64_t(v);
    redraw_all();
}

void Console::back_to_live() {
    if (view_ == 0) return;
    view_ = 0;
    redraw_all();
}

void Console::mark(uint64_t x, uint64_t y, uint64_t w, uint64_t h) {
    if (!dirty_) { dx0_ = x; dy0_ = y; dx1_ = x + w; dy1_ = y + h; dirty_ = true; return; }
    if (x < dx0_) dx0_ = x;
    if (y < dy0_) dy0_ = y;
    if (x + w > dx1_) dx1_ = x + w;
    if (y + h > dy1_) dy1_ = y + h;
}

bool Console::take_dirty(uint64_t& x, uint64_t& y, uint64_t& w, uint64_t& h) {
    IrqGuard guard; // захист від втручання інших потоків
    if (!dirty_) return false;
    x = dx0_; y = dy0_; w = dx1_ - dx0_; h = dy1_ - dy0_;
    dirty_ = false;
    return true;
}

void Console::clear() {
    view_ = 0;
    for (uint64_t r = 0; r < rows_; ++r)
        for (uint64_t c = 0; c < cols_; ++c) cells_[r][c] = {' ', fg_, bg_};
    col_ = row_ = 0;
    if (fb_) {
        fb_->fill_rect(0, top_, fb_->width(), fb_->height() - top_, bg_);
        mark(0, top_, fb_->width(), fb_->height() - top_);
    }
}

void Console::draw_cell(uint64_t col, uint64_t row) {
    const Cell& cell = view_line(row)[col];
    fb_->draw_char(col * 8 * scale_, top_ + row * line_height() + scale_,
                   cell.ch, cell.fg, cell.bg, scale_);
    if (scale_ > 1 || line_height() > 8 * scale_) {             // проміжки між рядками — теж кольором тла клітинки
        fb_->fill_rect(col * 8 * scale_, top_ + row * line_height(), 8 * scale_, scale_, cell.bg);
        fb_->fill_rect(col * 8 * scale_, top_ + row * line_height() + 9 * scale_, 8 * scale_, scale_, cell.bg);
    }
    mark(col * 8 * scale_, top_ + row * line_height(), 8 * scale_, line_height());
}

void Console::redraw_all() {
    fb_->fill_rect(0, top_, fb_->width(), fb_->height() - top_, bg_);
    mark(0, top_, fb_->width(), fb_->height() - top_);
    for (uint64_t r = 0; r < rows_; ++r) {
        const Cell* line = view_line(r);
        for (uint64_t c = 0; c < cols_; ++c)
            if (line[c].ch != ' ' || line[c].bg.r != bg_.r || line[c].bg.g != bg_.g || line[c].bg.b != bg_.b) draw_cell(c, r);
    }
    if (view_ > 0) {                                        // смужка: скільки ще вгору
        const uint64_t h = fb_->height() - top_;
        const uint64_t total = hist_count_ + rows_;
        const uint64_t bar = h * rows_ / total < 12 ? 12 : h * rows_ / total;
        const uint64_t pos = (h - bar) * (hist_count_ - view_) / (hist_count_ ? hist_count_ : 1);
        fb_->fill_rect(fb_->width() - 4, top_ + pos, 4, bar, Color{255, 150, 60});
    }
}

void Console::newline() {
    serial::put('\r');
    serial::put('\n');
    col_ = 0;
    if (++row_ < rows_) return;

    // Прокрутка: верхній рядок іде в історію, сітка зсувається на рядок вгору.
    if (hist_) {
        Cell* dst = hist_ + hist_next_ * kMaxCols;
        for (uint64_t c = 0; c < kMaxCols; ++c) dst[c] = c < cols_ ? cells_[0][c] : Cell{' ', fg_, bg_};
        hist_next_ = (hist_next_ + 1) % kHistory;
        if (hist_count_ < kHistory) ++hist_count_;
    }
    for (uint64_t r = 1; r < rows_; ++r)
        for (uint64_t c = 0; c < cols_; ++c) cells_[r - 1][c] = cells_[r][c];
    for (uint64_t c = 0; c < cols_; ++c) cells_[rows_ - 1][c] = {' ', fg_, bg_};
    row_ = rows_ - 1;
    if (fb_) redraw_all();
}

Console& Console::print(char c) {
    IrqGuard guard; // захист від втручання інших потоків
    if (view_) back_to_live();
    // UTF-8: кілька байтів складаються в один символ, який показуємо літерою з кодової сторінки Zoria.
    const unsigned char b = static_cast<unsigned char>(c);
    if (b >= 0x80) {
        serial::put(c);
        if ((b & 0xC0) == 0x80 && utf8_need_ > 0) {
            utf8_cp_ = (utf8_cp_ << 6) | (b & 0x3F);
            if (--utf8_need_ > 0) return *this;
            const unsigned char code = zoria_code(utf8_cp_);
            c = static_cast<char>(code ? code : '?');
        } else {
            if ((b & 0xE0) == 0xC0) { utf8_cp_ = b & 0x1F; utf8_need_ = 1; }
            else if ((b & 0xF0) == 0xE0) { utf8_cp_ = b & 0x0F; utf8_need_ = 2; }
            else if ((b & 0xF8) == 0xF0) { utf8_cp_ = b & 0x07; utf8_need_ = 3; }
            else utf8_need_ = 0;
            return *this;
        }
        if (!fb_) return *this;
        if (col_ >= cols_) newline();
        cells_[row_][col_] = {c, fg_, cbg_};
        draw_cell(col_, row_);
        ++col_;
        return *this;
    }
    utf8_need_ = 0;
    if (c == '\n') { newline(); return *this; }
    if (c == '\r') { serial::put(c); col_ = 0; return *this; }          // на початок рядка (індикатори прогресу)
    if (c == '\t') {                                                   // табуляція — до кратного 8
        do { print(' '); } while (col_ % 8 && col_ < cols_);
        return *this;
    }
    serial::put(c);
    if (!fb_) return *this;
    if (col_ >= cols_) newline();
    cells_[row_][col_] = {c, fg_, cbg_};
    draw_cell(col_, row_);
    ++col_;
    return *this;
}

void Console::backspace() {
    IrqGuard guard; // захист від втручання інших потоків
    if (view_) back_to_live();
    if (col_ == 0) return;
    --col_;
    cells_[row_][col_] = {' ', fg_, bg_};
    if (fb_) draw_cell(col_, row_);
    serial::put('\b'); serial::put(' '); serial::put('\b');
}

void Console::show_cursor(bool visible) {
    IrqGuard guard; // захист від втручання інших потоків
    if (!fb_ || col_ >= cols_ || view_) return;
    const uint64_t x = col_ * 8 * scale_;
    const uint64_t y = top_ + row_ * line_height() + 8 * scale_;
    fb_->fill_rect(x, y, 8 * scale_, scale_ * 2, visible ? Color{255, 190, 80} : bg_);
    mark(x, y, 8 * scale_, scale_ * 2);
}

Console& Console::print(const char* s) {
    while (*s) print(*s++);
    return *this;
}

Console& Console::dec(uint64_t value, unsigned min_digits) {
    char buf[21];
    unsigned i = 0;
    do { buf[i++] = char('0' + value % 10); value /= 10; } while (value);
    while (i < min_digits && i < sizeof(buf)) buf[i++] = '0';
    while (i) print(buf[--i]);
    return *this;
}

Console& Console::hex(uint64_t value, unsigned digits) {
    constexpr char kDigits[] = "0123456789abcdef";
    char buf[16];
    int i = 0;
    do { buf[i++] = kDigits[value & 0xF]; value >>= 4; } while (value);
    while (i < int(digits) && i < 16) buf[i++] = '0';
    while (i) print(buf[--i]);
    return *this;
}
