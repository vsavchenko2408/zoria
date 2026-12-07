// Головний екран системи та його "рамка" (заголовок угорі).
#pragma once
#include "framebuffer.hpp"

extern Framebuffer screen;

void draw_title_bar();
// Перемкнути екран на новий кадр (після зміни відеорежиму) і перемалювати все.
void screen_reset(void* address, uint64_t width, uint64_t height, uint64_t pitch);
