#include "framebuffer.hpp"
#include "font8x8.hpp"

extern "C" void* memmove(void*, const void*, size_t);

void Framebuffer::fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, Color c) {
    const uint32_t v = pack(c);
    for (uint64_t row = y; row < y + h && row < height_; ++row) {
        uint32_t* line = pixels_ + row * pitch_;
        for (uint64_t col = x; col < x + w && col < width_; ++col) line[col] = v;
    }
}

void Framebuffer::gradient_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h,
                                Color top, Color bottom) {
    for (uint64_t i = 0; i < h; ++i) {
        auto mix = [&](uint8_t a, uint8_t b) {
            return static_cast<uint8_t>(a + (int(b) - int(a)) * int(i) / int(h ? h : 1));
        };
        fill_rect(x, y + i, w, 1, {mix(top.r, bottom.r), mix(top.g, bottom.g), mix(top.b, bottom.b)});
    }
}

void Framebuffer::draw_char(uint64_t x, uint64_t y, char ch, Color fg, Color bg, unsigned scale,
                            bool transparent) {
    const auto index = static_cast<unsigned char>(ch) < 128 ? static_cast<unsigned char>(ch) : '?';
    const unsigned char* glyph = font8x8_basic[index];
    for (unsigned row = 0; row < 8; ++row) {
        for (unsigned col = 0; col < 8; ++col) {
            // У цьому шрифті молодший біт — це лівий піксель рядка.
            const bool on = glyph[row] & (1u << col);
            if (on || !transparent)
                fill_rect(x + col * scale, y + row * scale, scale, scale, on ? fg : bg);
        }
    }
}

void Framebuffer::scroll_up(uint64_t top, uint64_t height, uint64_t dy, Color fill_color) {
    if (dy >= height) {
        fill_rect(0, top, width_, height, fill_color);
        return;
    }
    memmove(pixels_ + top * pitch_,
            pixels_ + (top + dy) * pitch_,
            (height - dy) * pitch_ * sizeof(uint32_t));
    fill_rect(0, top + height - dy, width_, dy, fill_color);
}
