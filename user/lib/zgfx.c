#include "../include/zgfx.h"
#include "font8x8.h"
#include "font_ext.h"
#include "font8x16.h"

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

int gfx_code(int cp) {
    if (cp >= 0 && cp < 128) return cp;
    for (int i = 0; i < ZFONT_EXT_COUNT; ++i) if (zfont_ext_cp[i] == cp) return 128 + i;
    return 0;
}

static void draw_glyph(canvas* c, int x, int y, int code, uint32_t color, int scale) {
    const unsigned char* g = code < 128 ? font8x8_basic[code]
                           : code - 128 < ZFONT_EXT_COUNT ? zfont_ext[code - 128] : font8x8_basic['?'];
    for (int row = 0; row < 8; ++row) {
        unsigned bits = g[row];
        for (int col = 0; bits; ++col, bits >>= 1)
            if (bits & 1) {
                int run = 1;                               /* суцільний відрізок — одним прямокутником */
                while ((bits >> run) & 1) ++run;
                gfx_fill_rect(c, x + col * scale, y + row * scale, run * scale, scale, color);
                bits >>= run - 1; col += run - 1;
            }
    }
}

/* Літера шрифтом 8x16 (Spleen); якої в ньому немає — шрифтом 8x8, розтягнутим по висоті. */
int gfx_glyph16(canvas* c, int x, int y, int cp, uint32_t color) {
    int lo = 0, hi = ZFONT16_COUNT - 1;                   /* коди в таблиці йдуть за зростанням */
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (zfont16_cp[mid] == cp) {
            for (int row = 0; row < 16; ++row) {
                unsigned bits = zfont16[mid][row];
                for (int col = 0; col < 8; ++col) {
                    if (!(bits & (0x80u >> col))) continue;
                    int run = 1;
                    while (col + run < 8 && (bits & (0x80u >> (col + run)))) ++run;
                    gfx_fill_rect(c, x + col, y + row, run, 1, color);
                    col += run - 1;
                }
            }
            return 8;
        }
        if (zfont16_cp[mid] < cp) lo = mid + 1; else hi = mid - 1;
    }
    int code = gfx_code(cp);
    const unsigned char* g = code && code < 128 ? font8x8_basic[code]
                           : code >= 128 && code - 128 < ZFONT_EXT_COUNT ? zfont_ext[code - 128] : font8x8_basic['?'];
    for (int row = 0; row < 8; ++row)
        for (int col = 0; col < 8; ++col)
            if (g[row] & (1u << col)) gfx_fill_rect(c, x + col, y + row * 2, 1, 2, color);
    return 8;
}

int gfx_utf8_next(const char** sp) {
    const unsigned char* s = (const unsigned char*)*sp;
    int cp = s[0], n = 1;
    if (s[0] >= 0xC0 && s[0] < 0xE0 && (s[1] & 0xC0) == 0x80) { cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); n = 2; }
    else if (s[0] >= 0xE0 && s[0] < 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); n = 3;
    } else if (s[0] >= 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        cp = ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); n = 4;
    } else if (s[0] >= 0x80) cp = '?';
    *sp += n;
    return cp;
}

int gfx_text(canvas* c, int x, int y, const char* s, uint32_t color, int scale) {
    int start = x;
    while (*s) {
        int cp = gfx_utf8_next(&s);
        int code = gfx_code(cp);
        draw_glyph(c, x, y, code ? code : '?', color, scale);
        x += 8 * scale;
    }
    return x - start;
}

int gfx_text8(canvas* c, int x, int y, const char* s, uint32_t color, int scale) {
    int start = x;
    for (; *s; ++s, x += 8 * scale) draw_glyph(c, x, y, (unsigned char)*s, color, scale);
    return x - start;
}

int gfx_text_width(const char* s, int scale) {
    int n = 0;
    while (*s) { gfx_utf8_next(&s); ++n; }
    return n * 8 * scale;
}
