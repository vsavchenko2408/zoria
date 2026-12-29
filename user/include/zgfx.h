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
/* Текст шрифтом 8x8, збільшеним у scale разів. Повертає ширину в пікселях. */
int  gfx_text(canvas* c, int x, int y, const char* s, uint32_t color, int scale);

#endif
