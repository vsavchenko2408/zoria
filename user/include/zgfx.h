/* zgfx — малювання у вікні програми Zoria: полотно в пам'яті програми,
 * яке ядро показує у вікні після win_show(). Без float: лише цілі числа. */
#ifndef ZGFX_H
#define ZGFX_H
#include "zoria.h"

#define RGB(r, g, b) ((uint32_t)(((r) << 16) | ((g) << 8) | (b)))

typedef struct {
    uint32_t* px;   /* пікселі 0x00RRGGBB, рядок за рядком */
    int w, h;
} canvas;

/* Відкрити вікно з полотном w x h. 0 — успіх. */
int  gfx_open(canvas* c, const char* title, int w, int h);
void gfx_show(canvas* c, int x, int y, int w, int h);   /* показати прямокутник */
void gfx_show_all(canvas* c);
int  gfx_resize(canvas* c, int w, int h);   /* після EV_RESIZE: нове полотно (вміст треба перемалювати) */

void gfx_clear(canvas* c, uint32_t color);
void gfx_pixel(canvas* c, int x, int y, uint32_t color);
void gfx_fill_rect(canvas* c, int x, int y, int w, int h, uint32_t color);
void gfx_rect(canvas* c, int x, int y, int w, int h, uint32_t color);           /* контур */
void gfx_line(canvas* c, int x0, int y0, int x1, int y1, int thickness, uint32_t color);
void gfx_fill_circle(canvas* c, int cx, int cy, int r, uint32_t color);
/* Текст шрифтом 8x8, збільшеним у scale разів. Повертає ширину в пікселях.
 * s — UTF-8: латиниця, кирилиця (укр./рос.), данські й інші поширені літери, лапки, тире. */
int  gfx_text(canvas* c, int x, int y, const char* s, uint32_t color, int scale);
int  gfx_text_width(const char* s, int scale);         /* ширина UTF-8 рядка в пікселях */
/* Кодова сторінка Zoria: один байт на літеру (0x80+ — кирилиця тощо). Зручно, коли текст
 * треба різати й міряти побайтово, як у браузері. */
int  gfx_code(int cp);                                  /* символ Unicode -> байт; 0 — немає в шрифті */
int  gfx_text8(canvas* c, int x, int y, const char* s, uint32_t color, int scale);
int  gfx_utf8_next(const char** s);                     /* наступний символ UTF-8, рядок зсувається */
int  gfx_glyph16(canvas* c, int x, int y, int cp, uint32_t color);   /* літера шрифтом 8x16 (Spleen); ширина 8 */

#endif
