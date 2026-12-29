#include "framebuffer.hpp"
#include "font8x8.hpp"
#include "font_ext.hpp"

extern "C" void* memmove(void*, const void*, size_t);

void Framebuffer::fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, Color c) {
    if (x >= width_ || y >= height_) return;
    if (x + w > width_) w = width_ - x;
    if (y + h > height_) h = height_ - y;
    const uint32_t v = pack(c);
    for (uint64_t row = y; row < y + h; ++row) {
        uint32_t* dst = pixels_ + row * pitch_ + x;
        uint64_t n = w;
        // rep stosl — процесор сам записує n 32-бітних значень, швидше за цикл.
        asm volatile("rep stosl" : "+D"(dst), "+c"(n) : "a"(v) : "memory");
    }
}

void Framebuffer::draw_text(uint64_t x, uint64_t y, const char* s, Color fg, unsigned scale) {
    for (; *s; ++s, x += 8 * scale) draw_char(x, y, *s, fg, {}, scale, true);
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

// Символ Unicode -> байт кодової сторінки Zoria (0 — такої літери немає).
unsigned char zoria_code(uint32_t cp) {
    if (cp < 128) return static_cast<unsigned char>(cp);
    for (int i = 0; i < ZFONT_EXT_COUNT; ++i) if (zfont_ext_cp[i] == cp) return static_cast<unsigned char>(128 + i);
    return 0;
}

void Framebuffer::draw_char(uint64_t x, uint64_t y, char ch, Color fg, Color bg, unsigned scale,
                            bool transparent) {
    // 0x00-0x7F — ASCII, 0x80 і вище — кодова сторінка Zoria (кирилиця тощо, див. tools/font_ext.txt).
    const auto code = static_cast<unsigned char>(ch);
    const unsigned char* glyph = code < 128 ? font8x8_basic[code]
                               : code - 128 < ZFONT_EXT_COUNT ? zfont_ext[code - 128] : font8x8_basic['?'];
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
