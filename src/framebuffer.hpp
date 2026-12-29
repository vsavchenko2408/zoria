// Framebuffer — шматок пам'яті, де кожен піксель це 32-бітне число 0x00RRGGBB.
// Все, що ми малюємо, — це просто запис чисел у цю пам'ять.
#pragma once
#include <stdint.h>
#include <stddef.h>

struct Color {
    uint8_t r, g, b;
};

class Framebuffer {
public:
    Framebuffer() = default;
    Framebuffer(void* address, uint64_t width, uint64_t height, uint64_t pitch_bytes)
        : pixels_(static_cast<uint32_t*>(address)),
          width_(width), height_(height), pitch_(pitch_bytes / 4) {}

    uint64_t width()  const { return width_; }
    uint64_t height() const { return height_; }
    uint64_t pitch_pixels() const { return pitch_; }
    uint32_t* row(uint64_t y) const { return pixels_ + y * pitch_; }

    // "Вікно" у частину цього буфера: той самий піксельний масив, інший початок.
    Framebuffer view(uint64_t x, uint64_t y, uint64_t w, uint64_t h) const {
        Framebuffer f;
        f.pixels_ = pixels_ + y * pitch_ + x;
        f.width_ = w; f.height_ = h; f.pitch_ = pitch_;
        return f;
    }

    static uint32_t pack(Color c) {
        return (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | uint32_t(c.b);
    }

    void put_pixel(uint64_t x, uint64_t y, Color c) {
        if (x < width_ && y < height_) pixels_[y * pitch_ + x] = pack(c);
    }

    void fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, Color c);
    void fill(Color c) { fill_rect(0, 0, width_, height_, c); }

    // Вертикальний градієнт — щоб одразу було видно, що це справжня графіка.
    void gradient_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, Color top, Color bottom);

    // Символ шрифту 8x8, збільшений у scale разів.
    // transparent=true — малюємо лише пікселі літери, фон не чіпаємо.
    void draw_char(uint64_t x, uint64_t y, char ch, Color fg, Color bg, unsigned scale,
                   bool transparent = false);

    // Зсунути смугу [top, top+height) вгору на dy пікселів (для прокрутки консолі).
    void scroll_up(uint64_t top, uint64_t height, uint64_t dy, Color fill_color);

    // Текст рядком (шрифт 8x8 x scale), прозорий фон.
    void draw_text(uint64_t x, uint64_t y, const char* s, Color fg, unsigned scale);

private:

    uint32_t* pixels_ = nullptr;
    uint64_t width_ = 0, height_ = 0, pitch_ = 0; // pitch_ — у пікселях
};

// Символ Unicode -> байт кодової сторінки Zoria для draw_char (0 — немає в шрифті).
unsigned char zoria_code(uint32_t cp);
