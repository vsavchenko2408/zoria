#include "../include/zgfx.h"
#include "font8x8.h"

int gfx_open(canvas* c, const char* title, int w, int h) {
    c->w = w; c->h = h;
    c->px = (uint32_t*)malloc((size_t)w * (size_t)h * 4);
    if (!c->px) return -1;
    gfx_clear(c, RGB(255, 255, 255));
    return win_create(title, w, h);
}

int gfx_resize(canvas* c, int w, int h) {
    uint32_t* p = (uint32_t*)malloc((size_t)w * (size_t)h * 4);
    if (!p) return -1;
    free(c->px);
    c->px = p; c->w = w; c->h = h;
    gfx_clear(c, RGB(255, 255, 255));
    return 0;
}

void gfx_show(canvas* c, int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > c->w) w = c->w - x;
    if (y + h > c->h) h = c->h - y;
    if (w > 0 && h > 0) win_present(c->px, x, y, w, h);
}

void gfx_show_all(canvas* c) { win_present(c->px, 0, 0, c->w, c->h); }

void gfx_clear(canvas* c, uint32_t color) { gfx_fill_rect(c, 0, 0, c->w, c->h, color); }

void gfx_pixel(canvas* c, int x, int y, uint32_t color) {
    if (x >= 0 && y >= 0 && x < c->w && y < c->h) c->px[y * c->w + x] = color;
}

void gfx_fill_rect(canvas* c, int x, int y, int w, int h, uint32_t color) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > c->w) w = c->w - x;
    if (y + h > c->h) h = c->h - y;
    for (int j = 0; j < h; ++j) {
        uint32_t* row = c->px + (y + j) * c->w + x;
        for (int i = 0; i < w; ++i) row[i] = color;
    }
}

void gfx_rect(canvas* c, int x, int y, int w, int h, uint32_t color) {
    gfx_fill_rect(c, x, y, w, 1, color);
    gfx_fill_rect(c, x, y + h - 1, w, 1, color);
    gfx_fill_rect(c, x, y, 1, h, color);
    gfx_fill_rect(c, x + w - 1, y, 1, h, color);
}

void gfx_fill_circle(canvas* c, int cx, int cy, int r, uint32_t color) {
    for (int dy = -r; dy <= r; ++dy)
        for (int dx = -r; dx <= r; ++dx)
            if (dx * dx + dy * dy <= r * r + r) gfx_pixel(c, cx + dx, cy + dy, color);
}

/* Брезенхем; товщина — кружечок у кожній точці. */
void gfx_line(canvas* c, int x0, int y0, int x1, int y1, int thickness, uint32_t color) {
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    const int r = thickness / 2;
    for (;;) {
        if (r > 0) gfx_fill_circle(c, x0, y0, r, color); else gfx_pixel(c, x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

int gfx_text(canvas* c, int x, int y, const char* s, uint32_t color, int scale) {
    int start = x;
    for (; *s; ++s) {
        unsigned char ch = (unsigned char)*s;
        const unsigned char* g = font8x8_basic[ch < 128 ? ch : '?'];
        for (int row = 0; row < 8; ++row)
            for (int col = 0; col < 8; ++col)
                if (g[row] & (1 << col))
                    gfx_fill_rect(c, x + col * scale, y + row * scale, scale, scale, color);
        x += 8 * scale;
    }
    return x - start;
}
