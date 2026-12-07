/* life — гра «Життя» Конвея у вікні.
 * Миша: клацнути/провести — оживити клітинки. Пробіл — пауза/старт,
 * r — випадково, c — очистити, n — один крок, Esc — вихід. */
#include "../include/zgfx.h"

#define CW 80
#define CH 50
#define CELL 8
#define BAR 24
#define W (CW * CELL)
#define H (CH * CELL + BAR)

static canvas cv;
static unsigned char grid[CH][CW], next[CH][CW];
static int running = 1;
static long generation = 0;

static void draw_cell(int x, int y) {
    uint32_t c = grid[y][x] ? RGB(255, 150, 60) : RGB(25, 22, 40);
    gfx_fill_rect(&cv, x * CELL, BAR + y * CELL, CELL - 1, CELL - 1, c);
}

static void draw_status(void) {
    char s[80];
    int alive = 0;
    for (int y = 0; y < CH; ++y) for (int x = 0; x < CW; ++x) alive += grid[y][x];
    snprintf(s, sizeof s, "Gen %ld  Alive %d  %s   space r c n Esc", generation, alive, running ? "RUN  " : "PAUSE");
    gfx_fill_rect(&cv, 0, 0, W, BAR, RGB(50, 40, 70));
    gfx_text(&cv, 8, 8, s, RGB(230, 220, 255), 1);
    gfx_show(&cv, 0, 0, W, BAR);
}

static void redraw(void) {
    gfx_fill_rect(&cv, 0, BAR, W, H - BAR, RGB(10, 8, 20));
    for (int y = 0; y < CH; ++y) for (int x = 0; x < CW; ++x) draw_cell(x, y);
    gfx_show(&cv, 0, BAR, W, H - BAR);
    draw_status();
}

static void randomize(void) {
    srand((unsigned)uptime_ms());
    for (int y = 0; y < CH; ++y) for (int x = 0; x < CW; ++x) grid[y][x] = (rand() % 4) == 0;
    generation = 0;
}

static void step(void) {
    for (int y = 0; y < CH; ++y)
        for (int x = 0; x < CW; ++x) {
            int n = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    if (dx || dy) n += grid[(y + dy + CH) % CH][(x + dx + CW) % CW];   /* поле — тор */
            next[y][x] = n == 3 || (n == 2 && grid[y][x]);
        }
    for (int y = 0; y < CH; ++y)
        for (int x = 0; x < CW; ++x)
            if (next[y][x] != grid[y][x]) { grid[y][x] = next[y][x]; draw_cell(x, y); }
    ++generation;
    gfx_show(&cv, 0, BAR, W, H - BAR);
    draw_status();
}

static void touch(int px, int py) {
    if (py < BAR) return;
    int x = px / CELL, y = (py - BAR) / CELL;
    if (x < 0 || y < 0 || x >= CW || y >= CH || grid[y][x]) return;
    grid[y][x] = 1;
    draw_cell(x, y);
    gfx_show(&cv, x * CELL, BAR + y * CELL, CELL, CELL);
}

int main(void) {
    if (gfx_open(&cv, "Game of Life", W, H) != 0) { printf("life: cannot open a window\n"); return 1; }
    randomize();
    redraw();
    long next_step = uptime_ms();
    int held = 0;
    struct zevent ev;
    for (;;) {
        long now = uptime_ms();
        int wait = running ? (int)(next_step - now) : -1;
        if (running && wait <= 0) { step(); next_step = now + 100; continue; }
        if (!win_event(&ev, wait)) continue;
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_KEY) {
            if (ev.key == 27) break;
            if (ev.key == ' ') { running = !running; next_step = uptime_ms(); draw_status(); }
            if (ev.key == 'r') { randomize(); redraw(); }
            if (ev.key == 'c') { memset(grid, 0, sizeof grid); generation = 0; redraw(); }
            if (ev.key == 'n') { running = 0; step(); }
        }
        if (ev.type == EV_MOUSE_DOWN) { held = 1; touch(ev.x, ev.y); }
        if (ev.type == EV_MOUSE_UP) held = 0;
        if (ev.type == EV_MOUSE_MOVE && held) touch(ev.x, ev.y);
    }
    return 0;
}
