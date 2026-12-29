/* Програма з вікном: кольоровий градієнт і коло, що ходить за мишею.
 * Зібрати:  zcc /initrd/src/window.c -o /home/window     Запустити:  /home/window */
#include <zgfx.h>

int main(void) {
    canvas c;
    if (gfx_open(&c, "zcc window", 400, 300) != 0) return 1;
    win_resizable(200, 150);
    int mx = 200, my = 150;
    struct zevent ev;
    for (;;) {
        for (int y = 0; y < c.h; ++y)
            for (int x = 0; x < c.w; ++x)
                c.px[y * c.w + x] = (uint32_t)((x * 255 / c.w) << 16 | (y * 255 / c.h) << 8 | 0x60);
        gfx_fill_circle(&c, mx, my, 20, 0xFFFFFF);
        gfx_text(&c, 10, 10, "Built inside Zoria with zcc", 0xFFFFFF, 1);
        gfx_show_all(&c);
        if (!win_event(&ev, -1)) continue;
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_MOUSE_MOVE) { mx = ev.x; my = ev.y; }
        if (ev.type == EV_RESIZE) gfx_resize(&c, ev.x, ev.y);
    }
    return 0;
}
