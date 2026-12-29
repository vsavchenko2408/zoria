/* paint — малювалка: перша віконна програма Zoria.
 * Миша малює, зверху — кольори, товщина пензля, CLEAR і SAVE.
 * Клавіші: 1/2/3 — товщина, c — очистити, s — зберегти в /home/Pictures, Esc — вихід. */
#include "../include/zgfx.h"

#define W 640
#define H 440
#define BAR 44

static canvas cv;
static const uint32_t colors[] = {
    RGB(20, 20, 20), RGB(255, 255, 255), RGB(220, 40, 40), RGB(255, 140, 0), RGB(250, 210, 30),
    RGB(40, 170, 60), RGB(40, 120, 230), RGB(140, 60, 200), RGB(150, 90, 40), RGB(160, 160, 160)};
#define NCOLORS 10
static const int sizes[] = {2, 6, 14};
static int color_i = 0, size_i = 1;
static char status[16] = "ready";

static int in_rect(int x, int y, int rx, int ry, int rw, int rh) {
    return x >= rx && y >= ry && x < rx + rw && y < ry + rh;
}

static void draw_bar(void) {
    gfx_fill_rect(&cv, 0, 0, W, BAR, RGB(235, 230, 240));
    gfx_fill_rect(&cv, 0, BAR - 1, W, 1, RGB(170, 160, 180));
    for (int i = 0; i < NCOLORS; ++i) {
        int x = 8 + i * 30;
        gfx_fill_rect(&cv, x, 8, 26, 26, colors[i]);
        gfx_rect(&cv, x, 8, 26, 26, RGB(90, 90, 90));
        if (i == color_i) { gfx_rect(&cv, x - 3, 5, 32, 32, RGB(255, 100, 30)); gfx_rect(&cv, x - 2, 6, 30, 30, RGB(255, 100, 30)); }
    }
    for (int i = 0; i < 3; ++i) {
        int x = 320 + i * 34;
        gfx_fill_rect(&cv, x, 6, 30, 30, i == size_i ? RGB(255, 200, 150) : RGB(250, 250, 250));
        gfx_rect(&cv, x, 6, 30, 30, RGB(120, 120, 120));
        gfx_fill_circle(&cv, x + 15, 21, sizes[i] / 2 + 1, RGB(30, 30, 30));
    }
    gfx_fill_rect(&cv, 432, 8, 60, 26, RGB(250, 250, 250));
    gfx_rect(&cv, 432, 8, 60, 26, RGB(120, 120, 120));
    gfx_text(&cv, 442, 17, "CLEAR", RGB(30, 30, 30), 1);
    gfx_fill_rect(&cv, 500, 8, 52, 26, RGB(250, 250, 250));
    gfx_rect(&cv, 500, 8, 52, 26, RGB(120, 120, 120));
    gfx_text(&cv, 510, 17, "SAVE", RGB(30, 30, 30), 1);
    gfx_text(&cv, 560, 13, status, RGB(80, 60, 100), 1);
    gfx_show(&cv, 0, 0, W, BAR);
}

/* Куди зберігати: /home/Pictures, якщо є, інакше корінь SSD. Ім'я — з часом, щоб не перезаписувати. */
static const char* save_path(void) {
    static char path[96];
    unsigned long sz; int d;
    const char* dir = (stat_file("/home/Pictures", &sz, &d) == 0 && d) ? "/home/Pictures" : "/hd0p2";
    snprintf(path, sizeof path, "%s/paint-%ld.bmp", dir, time(0));
    return path;
}

static void set_status(const char* s) {
    int i = 0;
    for (; s[i] && i < 9; ++i) status[i] = s[i];   /* у панелі місця на ~9 літер */
    status[i] = 0;
    draw_bar();
}

static void clear_canvas(void) {
    gfx_fill_rect(&cv, 0, BAR, W, H - BAR, RGB(255, 255, 255));
    gfx_show(&cv, 0, BAR, W, H - BAR);
}

/* Зберегти малюнок як 24-бітний BMP (рядки знизу вгору, кожен вирівняний до 4 байтів). */
static void save_bmp(const char* path) {
    const int w = W, h = H - BAR, row = (w * 3 + 3) & ~3, size = 54 + row * h;
    unsigned char* buf = (unsigned char*)malloc((size_t)size);
    if (!buf) { set_status("no memory"); return; }
    memset(buf, 0, 54);
    buf[0] = 'B'; buf[1] = 'M';
    *(uint32_t*)(buf + 2) = (uint32_t)size;
    *(uint32_t*)(buf + 10) = 54;
    *(uint32_t*)(buf + 14) = 40;
    *(int32_t*)(buf + 18) = w;
    *(int32_t*)(buf + 22) = h;
    *(uint16_t*)(buf + 26) = 1;
    *(uint16_t*)(buf + 28) = 24;
    *(uint32_t*)(buf + 34) = (uint32_t)(row * h);
    for (int y = 0; y < h; ++y) {
        unsigned char* out = buf + 54 + (h - 1 - y) * row;
        const uint32_t* in = cv.px + (BAR + y) * W;
        for (int x = 0; x < w; ++x) {
            out[x * 3 + 0] = (unsigned char)(in[x]);
            out[x * 3 + 1] = (unsigned char)(in[x] >> 8);
            out[x * 3 + 2] = (unsigned char)(in[x] >> 16);
        }
        for (int p = w * 3; p < row; ++p) out[p] = 0;
    }
    int fd = open(path, OPEN_WRITE);
    if (fd < 0) { free(buf); set_status("no disk"); return; }
    long n = write(fd, buf, (size_t)size);
    close(fd);
    free(buf);
    set_status(n == size ? "saved" : "error");
    if (n == size) printf("paint: saved %s\n", path);
}

int main(void) {
    if (gfx_open(&cv, "Paint", W, H) != 0) { printf("paint: cannot open a window\n"); return 1; }
    draw_bar();
    clear_canvas();

    int drawing = 0, lx = 0, ly = 0;
    struct zevent ev;
    for (;;) {
        win_event(&ev, -1);
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_KEY) {
            if (ev.key == 27) break;
            if (ev.key >= '1' && ev.key <= '3') { size_i = ev.key - '1'; draw_bar(); }
            if (ev.key == 'c') clear_canvas();
            if (ev.key == 's') save_bmp(save_path());
            continue;
        }
        if (ev.type == EV_MOUSE_DOWN) {
            if (ev.y < BAR) {
                for (int i = 0; i < NCOLORS; ++i)
                    if (in_rect(ev.x, ev.y, 8 + i * 30, 8, 26, 26)) { color_i = i; draw_bar(); }
                for (int i = 0; i < 3; ++i)
                    if (in_rect(ev.x, ev.y, 320 + i * 34, 6, 30, 30)) { size_i = i; draw_bar(); }
                if (in_rect(ev.x, ev.y, 432, 8, 60, 26)) clear_canvas();
                if (in_rect(ev.x, ev.y, 500, 8, 52, 26)) save_bmp(save_path());
                continue;
            }
            drawing = 1; lx = ev.x; ly = ev.y;
        }
        if (ev.type == EV_MOUSE_UP) drawing = 0;
        if (drawing && (ev.type == EV_MOUSE_DOWN || ev.type == EV_MOUSE_MOVE)) {
            int x = ev.x, y = ev.y;
            if (y < BAR + sizes[size_i] / 2) y = BAR + sizes[size_i] / 2;   /* не залазимо на панель */
            if (ly < BAR + sizes[size_i] / 2) ly = BAR + sizes[size_i] / 2;
            gfx_line(&cv, lx, ly, x, y, sizes[size_i], colors[color_i]);
            int r = sizes[size_i] / 2 + 1;
            int x0 = (lx < x ? lx : x) - r, y0 = (ly < y ? ly : y) - r;
            int x1 = (lx > x ? lx : x) + r, y1 = (ly > y ? ly : y) + r;
            gfx_show(&cv, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
            lx = x; ly = y;
        }
    }
    return 0;
}
