/* calc — калькулятор у вікні (дробові числа: потребує FPU/SSE, v0.15).
 * Мишею по кнопках або з клавіатури: цифри, . + - * / Enter(=) Backspace, c — скинути, Esc — вихід. */
#include "../include/zgfx.h"

#define W 264
#define H 352
#define DISP 72
#define BW 60
#define BH 50
#define GAP 4

static canvas cv;
static const char* labels[5][4] = {
    {"C", "sqrt", "+/-", "/"},
    {"7", "8", "9", "*"},
    {"4", "5", "6", "-"},
    {"1", "2", "3", "+"},
    {"0", ".", "<-", "="},
};

static char entry[24] = "0";   /* що набирається */
static double acc = 0;         /* попередній результат */
static char op = 0;            /* очікувана операція */
static int fresh = 1;          /* наступна цифра починає нове число */
static int error = 0;

static void draw_display(void) {
    gfx_fill_rect(&cv, 0, 0, W, DISP, RGB(28, 24, 40));
    char line[40];
    if (op) { snprintf(line, sizeof line, "%g %c", acc, op); gfx_text(&cv, 12, 10, line, RGB(150, 140, 180), 1); }
    const char* s = error ? "Error" : entry;
    int len = (int)strlen(s), scale = len > 10 ? 2 : 3;
    gfx_text(&cv, W - 12 - len * 8 * scale, 36 - (scale == 2 ? -4 : 4), s, RGB(255, 200, 120), scale);
    gfx_show(&cv, 0, 0, W, DISP);
}

static void draw_button(int r, int c, int pressed) {
    int x = GAP + c * (BW + GAP), y = DISP + GAP + r * (BH + GAP);
    const char* l = labels[r][c];
    uint32_t bg = (c == 3 || r == 0) ? RGB(255, 140, 60) : RGB(70, 64, 96);
    if (r == 4 && c == 3) bg = RGB(240, 90, 40);
    if (pressed) bg = RGB(255, 220, 160);
    gfx_fill_rect(&cv, x, y, BW, BH, bg);
    int len = (int)strlen(l), scale = len > 2 ? 1 : 2;
    gfx_text(&cv, x + (BW - len * 8 * scale) / 2, y + (BH - 8 * scale) / 2, l, RGB(255, 255, 255), scale);
    gfx_show(&cv, x, y, BW, BH);
}

static double compute(double a, char o, double b) {
    switch (o) {
        case '+': return a + b;
        case '-': return a - b;
        case '*': return a * b;
        case '/': if (b == 0) { error = 1; return 0; } return a / b;
    }
    return b;
}

static void set_entry(double v) {
    snprintf(entry, sizeof entry, "%g", v);
    if (strlen(entry) > 16) { error = 1; strcpy(entry, "0"); }
}

static void press(const char* l) {
    if (error && strcmp(l, "C") != 0) return;
    if (l[0] >= '0' && l[0] <= '9' && !l[1]) {
        if (fresh || strcmp(entry, "0") == 0) { entry[0] = 0; fresh = 0; }
        if (strlen(entry) < 15) { int n = (int)strlen(entry); entry[n] = l[0]; entry[n + 1] = 0; }
    } else if (!strcmp(l, ".")) {
        if (fresh) { strcpy(entry, "0"); fresh = 0; }
        int has = 0;
        for (const char* p = entry; *p; ++p) if (*p == '.') has = 1;
        if (!has && strlen(entry) < 15) strcat(entry, ".");
    } else if (!strcmp(l, "C")) {
        strcpy(entry, "0"); acc = 0; op = 0; fresh = 1; error = 0;
    } else if (!strcmp(l, "<-")) {
        int n = (int)strlen(entry);
        if (!fresh && n > 1) entry[n - 1] = 0; else { strcpy(entry, "0"); fresh = 1; }
    } else if (!strcmp(l, "+/-")) {
        set_entry(-atof(entry));
    } else if (!strcmp(l, "sqrt")) {
        double v = atof(entry);
        if (v < 0) error = 1; else set_entry(sqrt(v));
        fresh = 1;
    } else if (!strcmp(l, "=")) {
        if (op) { set_entry(compute(acc, op, atof(entry))); op = 0; }
        fresh = 1;
    } else {                       /* + - * / */
        if (op && !fresh) acc = compute(acc, op, atof(entry));
        else if (!op) acc = atof(entry);
        op = l[0];
        fresh = 1;
        set_entry(acc);
    }
    draw_display();
}

int main(void) {
    if (gfx_open(&cv, "Calculator", W, H) != 0) { printf("calc: cannot open a window\n"); return 1; }
    gfx_clear(&cv, RGB(40, 36, 56));
    gfx_show_all(&cv);
    for (int r = 0; r < 5; ++r) for (int c = 0; c < 4; ++c) draw_button(r, c, 0);
    draw_display();

    int pr = -1, pc = -1;
    struct zevent ev;
    for (;;) {
        win_event(&ev, -1);
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_MOUSE_DOWN && ev.y >= DISP) {
            int c = (ev.x - GAP) / (BW + GAP), r = (ev.y - DISP - GAP) / (BH + GAP);
            if (r >= 0 && r < 5 && c >= 0 && c < 4) { pr = r; pc = c; draw_button(r, c, 1); }
        }
        if (ev.type == EV_MOUSE_UP && pr >= 0) {
            draw_button(pr, pc, 0);
            press(labels[pr][pc]);
            pr = -1;
        }
        if (ev.type == EV_KEY) {
            int k = ev.key;
            char s[2] = {(char)k, 0};
            if (k == 27) break;
            if ((k >= '0' && k <= '9') || k == '.' || k == '+' || k == '-' || k == '*' || k == '/') press(s);
            else if (k == '\n' || k == '=') press("=");
            else if (k == '\b') press("<-");
            else if (k == 'c' || k == 'C') press("C");
        }
    }
    return 0;
}
