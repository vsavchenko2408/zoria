#include "version.hpp"
#include "screen.hpp"
#include "console.hpp"
#include "sysinfo.hpp"

Framebuffer screen;

void draw_title_bar() {
    Framebuffer& fb = screen;
    constexpr uint64_t kBarH = 48;
    fb.gradient_rect(0, 0, fb.width(), kBarH, {255, 170, 60}, {200, 70, 40});

    const char* title = "ZORIA OS  v" ZORIA_VERSION;
    uint64_t x = 16;
    for (const char* p = title; *p; ++p, x += 24)
        fb.draw_char(x, 12, *p, {255, 255, 255}, {}, 3, true);

    // Кольорові квадрати праворуч — перевірка, що кольори не переплутані (R, G, B).
    const Color swatches[] = {{230, 40, 40}, {40, 200, 70}, {50, 110, 240}};
    for (int i = 0; i < 3; ++i)
        fb.fill_rect(fb.width() - 3 * 40 + i * 40 - 8, 10, 28, 28, swatches[i]);
}


void screen_reset(void* address, uint64_t width, uint64_t height, uint64_t pitch) {
    screen = Framebuffer(address, width, height, pitch);
    draw_title_bar();
    console.init(&screen, 48, width >= 1024 ? 2 : 1);
    sysinfo::set_screen(width, height, 32);
}
