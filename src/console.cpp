#include "console.hpp"
#include "serial.hpp"

Console console;

void Console::init(Framebuffer* fb, uint64_t top_px, unsigned scale) {
    fb_ = fb;
    top_ = top_px;
    scale_ = scale;
    cols_ = fb->width() / (8 * scale);
    rows_ = (fb->height() - top_px) / (8 * scale + 2 * scale); // +2*scale — проміжок між рядками
    col_ = row_ = 0;
    fb_->fill_rect(0, top_, fb_->width(), fb_->height() - top_, bg_);
}

void Console::newline() {
    serial::put('\r');
    serial::put('\n');
    col_ = 0;
    if (++row_ >= rows_) {
        const uint64_t line_h = 8 * scale_ + 2 * scale_;
        fb_->scroll_up(top_, rows_ * line_h, line_h, bg_);
        row_ = rows_ - 1;
    }
}

Console& Console::print(char c) {
    if (c == '\n') { newline(); return *this; }
    serial::put(c);
    if (!fb_) return *this;
    if (col_ >= cols_) newline();
    const uint64_t line_h = 8 * scale_ + 2 * scale_;
    fb_->draw_char(col_ * 8 * scale_, top_ + row_ * line_h + scale_, c, fg_, bg_, scale_);
    ++col_;
    return *this;
}

Console& Console::print(const char* s) {
    while (*s) print(*s++);
    return *this;
}

Console& Console::dec(uint64_t value) {
    char buf[21];
    int i = 0;
    do { buf[i++] = char('0' + value % 10); value /= 10; } while (value);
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
