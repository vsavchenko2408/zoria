/* Code — текстовий редактор Зорі для програм на C (і будь-якого тексту).
 * Нумерація рядків, підсвітка C, скасування, пошук, збирання й запуск через zcc.
 *
 *   edit [файл]
 *
 * Клавіші: Ctrl+S зберегти, Ctrl+O відкрити, Ctrl+N новий, Ctrl+F знайти (Enter — далі),
 * Ctrl+G рядок за номером, Ctrl+Z скасувати, Ctrl+Y повторити, Ctrl+A виділити все,
 * Ctrl+C / Ctrl+X / Ctrl+V копіювати / вирізати / вставити, Ctrl+B зібрати, Ctrl+R зібрати й запустити,
 * Ctrl+D копія рядка, Ctrl+K видалити рядок, Esc сховати панель виводу. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zgfx.h>

/* ---------- кольори ---------- */
#define C_BG       0x1B1D26
#define C_GUTTER   0x15171F
#define C_LINENO   0x5C6370
#define C_LINENO_C 0xE5C07B
#define C_TEXT     0xDCDFE4
#define C_CURLINE  0x232634
#define C_SEL      0x3E4A6E
#define C_CURSOR   0xFFB347
#define C_KEYWORD  0xC678DD
#define C_TYPE     0x56B6C2
#define C_STRING   0x98C379
#define C_NUMBER   0xD19A66
#define C_COMMENT  0x6B7280
#define C_PREPROC  0xE06C75
#define C_BAR      0x2A2D3A
#define C_BAR_TEXT 0xC8CCD4
#define C_BTN      0x3A3F52
#define C_BTN_HOT  0xF08A3C
#define C_OUT_BG   0x111219
#define C_ERR      0xFF8A80
#define C_OK       0x8BD98B

/* ---------- текст ---------- */
typedef struct { char* s; int len, cap; } Line;
static Line* L;
static int nlines, lines_cap;

static char path[256];            /* порожньо — файл ще не має імені */
static int modified;

static int cy, cx;                /* курсор: рядок, байт у рядку */
static int want_vcol = -1;        /* до якої колонки повертатись при русі вгору/вниз */
static int sel, ay, ax;           /* виділення: від (ay, ax) до курсора */
static int top, left;             /* перший видимий рядок, зсув уліво (колонки) */

static canvas cv;
static int fsize = 1;              /* шрифт: 0 — малий 8x8, 1 — середній 8x16, 2 — великий 16x16 */
#define CW (fsize == 2 ? 16 : 8)
#define GH (fsize == 0 ? 8 : 16)    /* висота літери */
#define LH (GH + (fsize == 0 ? 4 : 3))
#define SIZE_FILE "/home/.code-font"
#define BAR_H 26
#define STATUS_H 20
#define TABW 4

static char status_msg[200];
static uint32_t status_color = C_BAR_TEXT;

/* ---------- панель виводу (збирання й запуск) ---------- */
#define OUT_MAX 400
static char* out_lines[OUT_MAX];
static int out_n, out_show, out_top;
static int job = -1, job_kind;     /* 1 збирання, 2 збирання перед запуском, 3 запуск */
static char out_file[64];
static char exe_path[256];

/* ---------- рядок запиту внизу (відкрити, зберегти як, знайти, рядок) ---------- */
static int ask;                    /* 0 немає, 1 відкрити, 2 зберегти як, 3 знайти, 4 рядок */
static char ask_buf[256];
static int ask_len;
static char find_text[128];

static void line_reserve(Line* l, int need) {
    if (need + 1 <= l->cap) return;
    int c = l->cap ? l->cap : 16;
    while (c < need + 1) c *= 2;
    l->s = realloc(l->s, (size_t)c);
    l->cap = c;
}
static void lines_reserve(int need) {
    if (need <= lines_cap) return;
    int c = lines_cap ? lines_cap : 64;
    while (c < need) c *= 2;
    L = realloc(L, sizeof(Line) * (size_t)c);
    memset(L + lines_cap, 0, sizeof(Line) * (size_t)(c - lines_cap));
    lines_cap = c;
}
static void insert_line_at(int at) {
    lines_reserve(nlines + 1);
    memmove(L + at + 1, L + at, sizeof(Line) * (size_t)(nlines - at));
    memset(&L[at], 0, sizeof(Line));
    line_reserve(&L[at], 0);
    L[at].s[0] = 0;
    ++nlines;
}
static void remove_lines(int at, int n) {
    for (int i = at; i < at + n; ++i) free(L[i].s);
    memmove(L + at, L + at + n, sizeof(Line) * (size_t)(nlines - at - n));
    nlines -= n;
}
static void clear_text(void) {
    for (int i = 0; i < nlines; ++i) free(L[i].s);
    nlines = 0;
    insert_line_at(0);
}

/* ---------- позиції ---------- */
static int pos_less(int y1, int x1, int y2, int x2) { return y1 < y2 || (y1 == y2 && x1 < x2); }
static void sel_range(int* y1, int* x1, int* y2, int* x2) {
    if (pos_less(ay, ax, cy, cx)) { *y1 = ay; *x1 = ax; *y2 = cy; *x2 = cx; }
    else { *y1 = cy; *x1 = cx; *y2 = ay; *x2 = ax; }
}
static int has_sel(void) { return sel && (ay != cy || ax != cx); }

static int is_cont(char c) { return ((unsigned char)c & 0xC0) == 0x80; }
static int next_x(int y, int x) { if (x >= L[y].len) return x; ++x; while (x < L[y].len && is_cont(L[y].s[x])) ++x; return x; }
static int prev_x(int y, int x) { if (x <= 0) return 0; --x; while (x > 0 && is_cont(L[y].s[x])) --x; return x; }

/* Екранна колонка байта x (табуляція — до кратного TABW, UTF-8 — одна колонка на літеру). */
static int vcol(int y, int x) {
    int v = 0;
    for (int i = 0; i < x && i < L[y].len; ++i) {
        char c = L[y].s[i];
        if (c == '\t') v = (v / TABW + 1) * TABW;
        else if (!is_cont(c)) ++v;
    }
    return v;
}
static int x_for_vcol(int y, int want) {
    int v = 0, i = 0;
    while (i < L[y].len) {
        char c = L[y].s[i];
        int nv = c == '\t' ? (v / TABW + 1) * TABW : v + 1;
        if (nv > want) { if (want - v > nv - want) i = next_x(y, i); break; }
        v = nv;
        i = next_x(y, i);
    }
    return i;
}

/* ---------- скасування ---------- */
typedef struct { int ins; int y, x; char* text; int group; } Op;
#define UNDO_MAX 4000
static Op undo_ops[UNDO_MAX], redo_ops[UNDO_MAX];
static int undo_n, redo_n, group_id, last_kind;

static void push_op(Op* st, int* n, Op op) {
    if (*n == UNDO_MAX) { free(st[0].text); memmove(st, st + 1, sizeof(Op) * (UNDO_MAX - 1)); --*n; }
    st[(*n)++] = op;
}
static void clear_ops(Op* st, int* n) { for (int i = 0; i < *n; ++i) free(st[i].text); *n = 0; }

/* Сирі зміни тексту (без запису в історію). Повертають кінець вставки / вирізаний текст. */
static void raw_insert(int y, int x, const char* t, int n, int* ey, int* ex) {
    /* хвіст рядка після x переїжджає в кінець вставки */
    int tail = L[y].len - x;
    char* rest = malloc((size_t)tail + 1);
    memcpy(rest, L[y].s + x, (size_t)tail);
    L[y].len = x;
    int i = 0;
    while (i <= n) {
        int j = i;
        while (j < n && t[j] != '\n') ++j;
        int k = j - i;
        if (k && t[j - 1] == '\r' && j < n) --k;          /* CRLF -> LF */
        line_reserve(&L[y], L[y].len + k);
        memcpy(L[y].s + L[y].len, t + i, (size_t)k);
        L[y].len += k;
        if (j >= n) break;
        L[y].s[L[y].len] = 0;
        insert_line_at(y + 1);
        ++y;
        i = j + 1;
    }
    *ey = y; *ex = L[y].len;
    line_reserve(&L[y], L[y].len + tail);
    memcpy(L[y].s + L[y].len, rest, (size_t)tail);
    L[y].len += tail;
    L[y].s[L[y].len] = 0;
    free(rest);
}
static char* range_text(int y1, int x1, int y2, int x2, int* outn) {
    int n = 0;
    for (int y = y1; y <= y2; ++y) n += (y == y2 ? x2 : L[y].len) - (y == y1 ? x1 : 0) + (y < y2);
    char* t = malloc((size_t)n + 1);
    int k = 0;
    for (int y = y1; y <= y2; ++y) {
        int a = y == y1 ? x1 : 0, b = y == y2 ? x2 : L[y].len;
        memcpy(t + k, L[y].s + a, (size_t)(b - a)); k += b - a;
        if (y < y2) t[k++] = '\n';
    }
    t[k] = 0;
    if (outn) *outn = k;
    return t;
}
static void raw_delete(int y1, int x1, int y2, int x2) {
    int tail = L[y2].len - x2;
    line_reserve(&L[y1], x1 + tail);
    memmove(L[y1].s + x1, L[y2].s + x2, (size_t)tail);
    L[y1].len = x1 + tail;
    L[y1].s[L[y1].len] = 0;
    if (y2 > y1) remove_lines(y1 + 1, y2 - y1);
}

/* Зміни з історією. kind: 1 — набір літер (зливається в одну дію), 0 — інше. */
static void new_group(int kind) { if (kind != last_kind || kind == 0) ++group_id; last_kind = kind; }
static void edit_insert(const char* t, int n, int kind) {
    if (!n) return;
    new_group(kind);
    int ey, ex;
    char* copy = malloc((size_t)n + 1); memcpy(copy, t, (size_t)n); copy[n] = 0;
    raw_insert(cy, cx, t, n, &ey, &ex);
    Op op = {1, cy, cx, copy, group_id};
    push_op(undo_ops, &undo_n, op);
    clear_ops(redo_ops, &redo_n);
    cy = ey; cx = ex;
    modified = 1;
    want_vcol = -1;
}
static void edit_delete(int y1, int x1, int y2, int x2, int kind) {
    if (y1 == y2 && x1 == x2) return;
    new_group(kind);
    char* t = range_text(y1, x1, y2, x2, 0);
    raw_delete(y1, x1, y2, x2);
    Op op = {0, y1, x1, t, group_id};
    push_op(undo_ops, &undo_n, op);
    clear_ops(redo_ops, &redo_n);
    cy = y1; cx = x1;
    modified = 1;
    want_vcol = -1;
}
static void delete_selection(void) {
    if (!has_sel()) { sel = 0; return; }
    int y1, x1, y2, x2; sel_range(&y1, &x1, &y2, &x2);
    edit_delete(y1, x1, y2, x2, 0);
    sel = 0;
}
/* Застосувати операцію (або обернену) — для скасування й повтору. */
static void apply_op(Op* o, int inverse) {
    int ins = inverse ? !o->ins : o->ins;
    int n = (int)strlen(o->text);
    if (ins) { int ey, ex; raw_insert(o->y, o->x, o->text, n, &ey, &ex); cy = ey; cx = ex; }
    else {
        int ey, ex; /* кінець тексту: пройти по ньому */
        ey = o->y; ex = o->x;
        for (int i = 0; i < n; ++i) { if (o->text[i] == '\n') { ++ey; ex = 0; } else ++ex; }
        raw_delete(o->y, o->x, ey, ex);
        cy = o->y; cx = o->x;
    }
}
static void undo(void) {
    if (!undo_n) { snprintf(status_msg, sizeof status_msg, "Nothing to undo"); return; }
    int g = undo_ops[undo_n - 1].group;
    while (undo_n && undo_ops[undo_n - 1].group == g) {
        Op o = undo_ops[--undo_n];
        apply_op(&o, 1);
        push_op(redo_ops, &redo_n, o);
    }
    sel = 0; modified = 1; last_kind = -1; want_vcol = -1;
}
static void redo(void) {
    if (!redo_n) { snprintf(status_msg, sizeof status_msg, "Nothing to redo"); return; }
    int g = redo_ops[redo_n - 1].group;
    while (redo_n && redo_ops[redo_n - 1].group == g) {
        Op o = redo_ops[--redo_n];
        apply_op(&o, 0);
        push_op(undo_ops, &undo_n, o);
    }
    sel = 0; modified = 1; last_kind = -1; want_vcol = -1;
}

/* ---------- файли ---------- */
static const char* base_name(const char* p) { const char* b = p; for (; *p; ++p) if (*p == '/') b = p + 1; return b; }

static int load_file(const char* p) {
    FILE* f = fopen(p, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = malloc((size_t)n + 1);
    long got = buf ? (long)fread(buf, 1, (size_t)n, f) : 0;
    fclose(f);
    if (!buf) return 0;
    clear_text();
    int ey, ex;
    raw_insert(0, 0, buf, (int)got, &ey, &ex);
    free(buf);
    snprintf(path, sizeof path, "%s", p);
    cy = cx = top = left = 0; sel = 0; modified = 0;
    clear_ops(undo_ops, &undo_n); clear_ops(redo_ops, &redo_n);
    return 1;
}

static int save_file(const char* p) {
    FILE* f = fopen(p, "wb");
    if (!f) { snprintf(status_msg, sizeof status_msg, "Cannot save %s (not allowed or no such folder)", p); status_color = C_ERR; return 0; }
    for (int i = 0; i < nlines; ++i) {
        fwrite(L[i].s, 1, (size_t)L[i].len, f);
        if (i + 1 < nlines) fputc('\n', f);
    }
    int bad = ferror(f);
    fclose(f);
    if (bad) { snprintf(status_msg, sizeof status_msg, "Saving %s failed: disk full?", p); status_color = C_ERR; return 0; }
    snprintf(path, sizeof path, "%s", p);
    modified = 0;
    snprintf(status_msg, sizeof status_msg, "Saved %s", p);
    status_color = C_OK;
    return 1;
}

/* ---------- підсвітка C ---------- */
static const char* keywords[] = {
    "auto", "break", "case", "const", "continue", "default", "do", "else", "enum", "extern", "for", "goto",
    "if", "inline", "register", "restrict", "return", "sizeof", "static", "struct", "switch", "typedef",
    "union", "volatile", "while", "true", "false", "NULL", 0
};
static const char* types[] = {
    "void", "char", "short", "int", "long", "float", "double", "signed", "unsigned", "bool", "_Bool",
    "size_t", "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t",
    "FILE", "canvas", 0
};
static int is_word(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
static int in_list(const char** list, const char* s, int n) {
    for (int i = 0; list[i]; ++i) if ((int)strlen(list[i]) == n && !strncmp(list[i], s, (size_t)n)) return 1;
    return 0;
}
static int is_c_file(void) {
    int n = (int)strlen(path);
    return !path[0] || (n > 2 && (!strcmp(path + n - 2, ".c") || !strcmp(path + n - 2, ".h")));
}
/* Колір кожного байта рядка; *comment — чи рядок починається й закінчується всередині коментаря. */
static void color_line(int y, uint32_t* col, int* comment) {
    const char* s = L[y].s; int n = L[y].len;
    if (!is_c_file()) { for (int i = 0; i < n; ++i) col[i] = C_TEXT; return; }
    int i = 0;
    int first = 0; while (first < n && (s[first] == ' ' || s[first] == '\t')) ++first;
    while (i < n) {
        if (*comment) {
            col[i] = C_COMMENT;
            if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') { col[i + 1] = C_COMMENT; i += 2; *comment = 0; continue; }
            ++i; continue;
        }
        char c = s[i];
        if (c == '/' && i + 1 < n && s[i + 1] == '/') { for (; i < n; ++i) col[i] = C_COMMENT; break; }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') { col[i] = col[i + 1] = C_COMMENT; i += 2; *comment = 1; continue; }
        if (c == '#' && i == first) {
            int j = i + 1; while (j < n && (s[j] == ' ' || is_word(s[j]))) ++j;
            for (; i < j; ++i) col[i] = C_PREPROC;
            if (i < n && s[i] == '<') { for (; i < n && s[i] != '>'; ++i) col[i] = C_STRING; if (i < n) col[i++] = C_STRING; }
            continue;
        }
        if (c == '"' || c == '\'') {
            char q = c; col[i++] = C_STRING;
            while (i < n && s[i] != q) { if (s[i] == '\\' && i + 1 < n) col[i++] = C_STRING; col[i++] = C_STRING; }
            if (i < n) col[i++] = C_STRING;
            continue;
        }
        if (c >= '0' && c <= '9') { while (i < n && (is_word(s[i]) || s[i] == '.')) col[i++] = C_NUMBER; continue; }
        if (is_word(c)) {
            int j = i; while (j < n && is_word(s[j])) ++j;
            uint32_t k = in_list(keywords, s + i, j - i) ? C_KEYWORD : in_list(types, s + i, j - i) ? C_TYPE : C_TEXT;
            for (; i < j; ++i) col[i] = k;
            continue;
        }
        col[i++] = C_TEXT;
    }
}

/* ---------- розміри ---------- */
static int gutter_w(void) { int d = 1, n = nlines; while (n >= 10) { n /= 10; ++d; } if (d < 3) d = 3; return (d + 2) * CW; }
static int out_h(void) { return out_show ? 8 * 12 + 26 : 0; }
static int text_top(void) { return BAR_H; }
static int text_h(void) { int h = cv.h - BAR_H - STATUS_H - out_h() - (ask ? 22 : 0); return h < LH ? LH : h; }
static int rows(void) { return text_h() / LH; }
static int cols(void) { int c = (cv.w - gutter_w() - 6) / CW; return c < 1 ? 1 : c; }

static void keep_cursor_visible(void) {
    if (cy < top) top = cy;
    if (cy >= top + rows()) top = cy - rows() + 1;
    if (top < 0) top = 0;
    int v = vcol(cy, cx);
    if (v < left) left = v;
    if (v >= left + cols()) left = v - cols() + 1;
}

/* ---------- малювання ---------- */
static void glyph(int x, int y, int cp, uint32_t color) {
    char s[2];
    int code = cp < 128 ? cp : gfx_code(cp);
    s[0] = (char)(code ? code : '?'); s[1] = 0;
    if (fsize == 1) { gfx_glyph16(&cv, x, y, cp, color); return; }
    gfx_text8(&cv, x, y, s, color, fsize == 2 ? 2 : 1);
}
static int utf8_cp(const char* s, int n, int* used) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80 || n < 2) { *used = 1; return c; }
    if ((c & 0xE0) == 0xC0) { *used = 2; return ((c & 0x1F) << 6) | (s[1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && n >= 3) { *used = 3; return ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); }
    if (n >= 4) { *used = 4; return ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); }
    *used = 1; return '?';
}

typedef struct { int x, w; const char* label; } Button;
static Button buttons[8];
static int nbuttons;
static void draw_bar(void) {
    gfx_fill_rect(&cv, 0, 0, cv.w, BAR_H, C_BAR);
    static const char* labels[] = {"New", "Open", "Save", "Build", "Run", "A-", "A+"};
    int x = 6;
    nbuttons = 0;
    for (int i = 0; i < 7; ++i) {
        int w = gfx_text_width(labels[i], 1) + 16;
        uint32_t bg = (i == 3 || i == 4) ? C_BTN_HOT : C_BTN;
        gfx_fill_rect(&cv, x, 4, w, BAR_H - 8, bg);
        gfx_text(&cv, x + 8, 9, labels[i], 0xFFFFFF, 1);
        buttons[nbuttons].x = x; buttons[nbuttons].w = w; buttons[nbuttons].label = labels[i]; ++nbuttons;
        x += w + 6;
    }
    char t[300];
    snprintf(t, sizeof t, "%s%s", modified ? "* " : "", path[0] ? path : "untitled");
    int tw = gfx_text_width(t, 1);
    int tx = cv.w - tw - 10;
    if (tx < x + 10) tx = x + 10;
    gfx_text(&cv, tx, 9, t, modified ? 0xFFD27F : C_BAR_TEXT, 1);
}

static void draw_text(void) {
    int gw = gutter_w(), y0 = text_top(), h = text_h();
    gfx_fill_rect(&cv, 0, y0, gw, h, C_GUTTER);
    gfx_fill_rect(&cv, gw, y0, cv.w - gw, h, C_BG);
    int comment = 0;
    static uint32_t* col; static int col_cap;
    int sy1 = 0, sx1 = 0, sy2 = 0, sx2 = 0, hs = has_sel();
    if (hs) sel_range(&sy1, &sx1, &sy2, &sx2);
    int last = top + rows();
    for (int y = 0; y < nlines && y <= last; ++y) {
        if (L[y].len + 1 > col_cap) { col_cap = L[y].len + 64; col = realloc(col, sizeof(uint32_t) * (size_t)col_cap); }
        color_line(y, col, &comment);
        if (y < top) continue;
        int py = y0 + (y - top) * LH;
        if (py + LH > y0 + h) break;
        if (y == cy) gfx_fill_rect(&cv, gw, py, cv.w - gw, LH, C_CURLINE);
        char num[16]; snprintf(num, sizeof num, "%d", y + 1);
        for (int i = 0; num[i]; ++i)
            glyph(gw - CW - ((int)strlen(num) - i) * CW, py + (LH - GH) / 2, num[i], y == cy ? C_LINENO_C : C_LINENO);
        int v = 0;
        int x = 0;
        while (x <= L[y].len) {
            int selected = hs && !pos_less(y, x, sy1, sx1) && pos_less(y, x, sy2, sx2);
            if (x == L[y].len) {
                if (selected && y < sy2) { int px = gw + 4 + (v - left) * CW; if (v >= left && v - left < cols()) gfx_fill_rect(&cv, px, py, CW, LH, C_SEL); }
                break;
            }
            char c = L[y].s[x];
            int used = 1, cp;
            int nv;
            if (c == '\t') { cp = ' '; nv = (v / TABW + 1) * TABW; }
            else { cp = utf8_cp(L[y].s + x, L[y].len - x, &used); nv = v + 1; }
            if (v >= left && v - left < cols()) {
                int px = gw + 4 + (v - left) * CW;
                if (selected) gfx_fill_rect(&cv, px, py, (nv - v) * CW, LH, C_SEL);
                if (cp != ' ') glyph(px, py + (LH - GH) / 2, cp, col[x]);
            }
            v = nv;
            x += used;
        }
        if (y == cy && !ask) {
            int cvx = vcol(cy, cx) - left;
            if (cvx >= 0 && cvx <= cols()) gfx_fill_rect(&cv, gw + 4 + cvx * CW - 1, py, 2, LH, C_CURSOR);
        }
    }
}

static void draw_output(void) {
    if (!out_show) return;
    int y0 = cv.h - STATUS_H - out_h() - (ask ? 22 : 0);
    gfx_fill_rect(&cv, 0, y0, cv.w, out_h(), C_OUT_BG);
    gfx_fill_rect(&cv, 0, y0, cv.w, 22, C_BAR);
    const char* title = job >= 0 ? (job_kind == 3 ? "Output (program is running...)" : "Output (building...)") : "Output   (click an error line to jump there, Esc to hide)";
    gfx_text(&cv, 8, y0 + 7, title, C_BAR_TEXT, 1);
    int shown = (out_h() - 26) / 12;
    if (out_top > out_n - shown) out_top = out_n - shown;
    if (out_top < 0) out_top = 0;
    for (int i = 0; i < shown && out_top + i < out_n; ++i) {
        const char* s = out_lines[out_top + i];
        uint32_t c = (strstr(s, "error") || strstr(s, "failed") || strstr(s, "crashed") || strstr(s, "could not")) ? C_ERR : strstr(s, "warning") ? 0xFFD27F : (s[0] == '[' ? C_OK : C_TEXT);
        gfx_text(&cv, 8, y0 + 26 + i * 12, s, c, 1);
    }
}

static void draw_status(void) {
    int y0 = cv.h - STATUS_H;
    if (ask) {
        int ay0 = y0 - 22;
        gfx_fill_rect(&cv, 0, ay0, cv.w, 22, 0x30344A);
        const char* q = ask == 1 ? "Open file: " : ask == 2 ? "Save as: " : ask == 3 ? "Find: " : "Go to line: ";
        int w = gfx_text(&cv, 8, ay0 + 7, q, 0xFFD27F, 1);
        ask_buf[ask_len] = 0;
        int w2 = gfx_text(&cv, 8 + w, ay0 + 7, ask_buf, 0xFFFFFF, 1);
        gfx_fill_rect(&cv, 8 + w + w2 + 1, ay0 + 5, 2, 12, C_CURSOR);
    }
    gfx_fill_rect(&cv, 0, y0, cv.w, STATUS_H, C_BAR);
    char t[120];
    snprintf(t, sizeof t, "Ln %d, Col %d   %d lines", cy + 1, vcol(cy, cx) + 1, nlines);
    int tw = gfx_text_width(t, 1);
    gfx_text(&cv, cv.w - tw - 10, y0 + 6, t, C_BAR_TEXT, 1);
    const char* msg = status_msg[0] ? status_msg : "Ctrl+S save  Ctrl+B build  Ctrl+R run  Ctrl+F find  Ctrl+Z undo";
    gfx_text(&cv, 8, y0 + 6, msg, status_msg[0] ? status_color : 0x8A90A0, 1);
}

static void redraw(void) {
    keep_cursor_visible();
    draw_text();
    draw_bar();
    draw_output();
    draw_status();
    gfx_show_all(&cv);
}

/* ---------- буфер обміну (спільний для всіх вікон редактора: файл у /home) ---------- */
#define CLIP_FILE "/home/.clipboard"
static void clip_put(const char* t, int n) {
    FILE* f = fopen(CLIP_FILE, "wb");
    if (f) { fwrite(t, 1, (size_t)n, f); fclose(f); }
}
static char* clip_get(int* n) {
    FILE* f = fopen(CLIP_FILE, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long k = ftell(f); fseek(f, 0, SEEK_SET);
    char* t = malloc((size_t)k + 1);
    *n = (int)fread(t, 1, (size_t)k, f);
    fclose(f);
    return t;
}

/* ---------- вивід збирання ---------- */
static void out_clear(void) { for (int i = 0; i < out_n; ++i) free(out_lines[i]); out_n = 0; out_top = 0; }
static void out_add(const char* s, int n) {
    if (out_n == OUT_MAX) { free(out_lines[0]); memmove(out_lines, out_lines + 1, sizeof(char*) * (OUT_MAX - 1)); --out_n; }
    char* c = malloc((size_t)n + 1); memcpy(c, s, (size_t)n); c[n] = 0;
    for (int i = 0; i < n; ++i) if (c[i] == '\t') c[i] = ' ';
    out_lines[out_n++] = c;
}
static long out_read_pos;
static void out_load_more(void) {        /* дочитати новий вивід з файлу */
    FILE* f = fopen(out_file, "rb");
    if (!f) return;
    fseek(f, out_read_pos, SEEK_SET);
    static char part[512]; static int part_n;
    char buf[1024];
    size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) {
        out_read_pos += (long)r;
        for (size_t i = 0; i < r; ++i) {
            if (buf[i] == '\n' || part_n == (int)sizeof part - 1) { out_add(part, part_n); part_n = 0; if (buf[i] == '\n') continue; }
            part[part_n++] = buf[i];
        }
    }
    fclose(f);
    if (job < 0 && part_n) { out_add(part, part_n); part_n = 0; }
    int shown = (out_h() - 26) / 12;
    out_top = out_n - shown;
}

static void start_job(const char* prog, const char* args, int kind) {
    snprintf(out_file, sizeof out_file, "/home/.code-output");
    out_read_pos = 0;
    job = run(prog, args, out_file);
    job_kind = kind;
    if (job < 0) {
        out_add(job == E_DENIED ? "[could not start: not allowed]" : "[could not start the program]", job == E_DENIED ? 30 : 28);
        job = -1;
    }
}

static void build(int then_run) {
    if (!path[0]) { ask = 2; ask_len = 0; snprintf(status_msg, sizeof status_msg, "Save the file first (e.g. /home/prog.c)"); status_color = 0xFFD27F; return; }
    if (job >= 0) return;
    if (modified && !save_file(path)) return;
    int n = (int)strlen(path);
    snprintf(exe_path, sizeof exe_path, "%s", path);
    if (n > 2 && !strcmp(exe_path + n - 2, ".c")) exe_path[n - 2] = 0;
    else strncat(exe_path, ".out", sizeof exe_path - strlen(exe_path) - 1);
    char args[600];
    snprintf(args, sizeof args, "zcc %s -o %s", path, exe_path);
    out_clear();
    out_show = 1;
    char t[300]; int k = snprintf(t, sizeof t, "[zcc %s -o %s]", base_name(path), exe_path); out_add(t, k);
    start_job("/initrd/bin/zcc", args, then_run ? 2 : 1);
}

static void job_finished(int code) {
    int kind = job_kind;
    job = -1;
    out_load_more();
    char t[200]; int k;
    if (kind == 3) {
        k = snprintf(t, sizeof t, code == -1 ? "[the program crashed]" : "[program finished, exit code %d]", code);
        out_add(t, k);
        return;
    }
    if (code != 0) {
        k = snprintf(t, sizeof t, "[build failed]"); out_add(t, k);
        snprintf(status_msg, sizeof status_msg, "Build failed - see the errors below"); status_color = C_ERR;
        return;
    }
    k = snprintf(t, sizeof t, "[build OK: %s]", exe_path); out_add(t, k);
    snprintf(status_msg, sizeof status_msg, "Built %s", exe_path); status_color = C_OK;
    if (kind == 2) {
        k = snprintf(t, sizeof t, "[run %s]", exe_path); out_add(t, k);
        start_job(exe_path, base_name(exe_path), 3);
    }
}

/* Клік по рядку виводу "файл:рядок: error: ..." — перейти до рядка. */
static void jump_to_output_line(int i) {
    if (i < 0 || i >= out_n) return;
    const char* s = out_lines[i];
    const char* p = strchr(s, ':');
    while (p && !(p[1] >= '0' && p[1] <= '9')) p = strchr(p + 1, ':');
    if (!p) return;
    int line = atoi(p + 1);
    if (line < 1 || line > nlines) return;
    cy = line - 1; cx = 0; sel = 0;
    while (cx < L[cy].len && (L[cy].s[cx] == ' ' || L[cy].s[cx] == '\t')) ++cx;
    top = cy - rows() / 2;
    if (top < 0) top = 0;
}

/* ---------- пошук ---------- */
static int find_next(const char* t, int from_y, int from_x) {
    int n = (int)strlen(t);
    if (!n) return 0;
    for (int k = 0; k <= nlines; ++k) {
        int y = (from_y + k) % nlines;
        int start = k == 0 ? from_x : 0;
        for (int x = start; x + n <= L[y].len; ++x)
            if (!strncmp(L[y].s + x, t, (size_t)n)) { ay = y; ax = x; cy = y; cx = x + n; sel = 1; return 1; }
    }
    return 0;
}

/* ---------- клавіші ---------- */
static void move_to(int y, int x, int extend) {
    if (extend && !sel) { sel = 1; ay = cy; ax = cx; }
    if (!extend) sel = 0;
    cy = y; cx = x;
}
static void vertical(int dy) {
    if (want_vcol < 0) want_vcol = vcol(cy, cx);
    int y = cy + dy;
    if (y < 0) y = 0;
    if (y >= nlines) y = nlines - 1;
    sel = 0;
    cy = y; cx = x_for_vcol(y, want_vcol);
}
static void insert_char(int k) {
    char u[4]; int n;
    if (k < 0x80) { u[0] = (char)k; n = 1; }
    else if (k < 0x800) { u[0] = (char)(0xC0 | (k >> 6)); u[1] = (char)(0x80 | (k & 0x3F)); n = 2; }
    else { u[0] = (char)(0xE0 | (k >> 12)); u[1] = (char)(0x80 | ((k >> 6) & 0x3F)); u[2] = (char)(0x80 | (k & 0x3F)); n = 3; }
    delete_selection();
    edit_insert(u, n, k == ' ' ? 0 : 1);
}
static void newline_auto_indent(void) {
    delete_selection();
    char t[128]; int n = 0;
    t[n++] = '\n';
    for (int i = 0; i < L[cy].len && i < cx && n < 120 && (L[cy].s[i] == ' ' || L[cy].s[i] == '\t'); ++i) t[n++] = L[cy].s[i];
    int indent = n - 1;
    if (cx > 0 && L[cy].s[cx - 1] == '{') {
        for (int i = 0; i < TABW; ++i) t[n++] = ' ';
        if (cx < L[cy].len && L[cy].s[cx] == '}') {          /* {|} -> три рядки, курсор посередині */
            int my = 0, mx = 0;
            t[n++] = '\n';
            for (int i = 0; i < indent; ++i) t[n++] = t[1 + i];
            edit_insert(t, n, 0);
            my = cy - 1; mx = L[my].len;
            cy = my; cx = mx;
            return;
        }
    }
    edit_insert(t, n, 0);
}
static void open_ask(int kind) { ask = kind; ask_len = 0; if (kind == 2 || kind == 1) { snprintf(ask_buf, sizeof ask_buf, "%s", path[0] ? path : "/home/"); ask_len = (int)strlen(ask_buf); } if (kind == 3) { snprintf(ask_buf, sizeof ask_buf, "%s", find_text); ask_len = (int)strlen(ask_buf); } }

static void ask_done(void) {
    ask_buf[ask_len] = 0;
    int kind = ask; ask = 0;
    if (kind == 1) {
        if (modified) { /* не втрачати зміни мовчки */ snprintf(status_msg, sizeof status_msg, "Unsaved changes: save first (Ctrl+S), or New to discard"); status_color = C_ERR; return; }
        if (load_file(ask_buf)) { snprintf(status_msg, sizeof status_msg, "Opened %s", ask_buf); status_color = C_OK; }
        else { snprintf(status_msg, sizeof status_msg, "Cannot open %s", ask_buf); status_color = C_ERR; }
    } else if (kind == 2) {
        if (ask_len) save_file(ask_buf);
    } else if (kind == 3) {
        snprintf(find_text, sizeof find_text, "%s", ask_buf);
        if (!find_next(find_text, cy, cx)) { snprintf(status_msg, sizeof status_msg, "Not found: %s", find_text); status_color = C_ERR; }
        else { snprintf(status_msg, sizeof status_msg, "Found. Ctrl+F, Enter - next"); status_color = C_BAR_TEXT; top = cy - rows() / 2; if (top < 0) top = 0; }
    } else if (kind == 4) {
        int n = atoi(ask_buf);
        if (n >= 1 && n <= nlines) { cy = n - 1; cx = 0; sel = 0; top = cy - rows() / 2; if (top < 0) top = 0; }
    }
}

static void on_key(int k) {
    status_msg[0] = 0;
    if (ask) {
        if (k == 27) { ask = 0; return; }
        if (k == '\n') { ask_done(); return; }
        if (k == '\b') { while (ask_len > 0 && is_cont(ask_buf[ask_len - 1])) --ask_len; if (ask_len) --ask_len; return; }
        if (KEY_IS_CHAR(k)) {
            char u[4]; int n;
            if (k < 0x80) { u[0] = (char)k; n = 1; }
            else if (k < 0x800) { u[0] = (char)(0xC0 | (k >> 6)); u[1] = (char)(0x80 | (k & 0x3F)); n = 2; }
            else { u[0] = (char)(0xE0 | (k >> 12)); u[1] = (char)(0x80 | ((k >> 6) & 0x3F)); u[2] = (char)(0x80 | (k & 0x3F)); n = 3; }
            if (ask_len + n < (int)sizeof ask_buf - 1) { memcpy(ask_buf + ask_len, u, (size_t)n); ask_len += n; }
        }
        return;
    }
    int page = rows() - 1; if (page < 1) page = 1;
    switch (k) {
        case KEY_LEFT:  if (has_sel()) { int y1, x1, y2, x2; sel_range(&y1, &x1, &y2, &x2); move_to(y1, x1, 0); }
                        else if (cx > 0) move_to(cy, prev_x(cy, cx), 0); else if (cy > 0) move_to(cy - 1, L[cy - 1].len, 0);
                        want_vcol = -1; return;
        case KEY_RIGHT: if (has_sel()) { int y1, x1, y2, x2; sel_range(&y1, &x1, &y2, &x2); move_to(y2, x2, 0); }
                        else if (cx < L[cy].len) move_to(cy, next_x(cy, cx), 0); else if (cy + 1 < nlines) move_to(cy + 1, 0, 0);
                        want_vcol = -1; return;
        case KEY_UP:    vertical(-1); return;
        case KEY_DOWN:  vertical(1); return;
        case KEY_PGUP:  vertical(-page); top -= page; if (top < 0) top = 0; return;
        case KEY_PGDN:  vertical(page); top += page; return;
        case KEY_HOME: {                              /* спершу до першої літери, вдруге — на початок */
            int f = 0; while (f < L[cy].len && (L[cy].s[f] == ' ' || L[cy].s[f] == '\t')) ++f;
            move_to(cy, cx == f ? 0 : f, 0); want_vcol = -1; return;
        }
        case KEY_END:   move_to(cy, L[cy].len, 0); want_vcol = -1; return;
        case KEY_DEL:
            if (has_sel()) { delete_selection(); return; }
            if (cx < L[cy].len) edit_delete(cy, cx, cy, next_x(cy, cx), 2);
            else if (cy + 1 < nlines) edit_delete(cy, cx, cy + 1, 0, 0);
            return;
        case '\b':
            if (has_sel()) { delete_selection(); return; }
            if (cx > 0) {
                int f = 0; while (f < cx && L[cy].s[f] == ' ') ++f;
                if (f == cx && cx >= 1) { int to = ((vcol(cy, cx) - 1) / TABW) * TABW; edit_delete(cy, to < 0 ? 0 : to, cy, cx, 3); }   /* відступ — на крок табуляції */
                else edit_delete(cy, prev_x(cy, cx), cy, cx, 3);
            } else if (cy > 0) edit_delete(cy - 1, L[cy - 1].len, cy, 0, 0);
            return;
        case '\n': newline_auto_indent(); return;
        case '\t': { delete_selection(); int v = vcol(cy, cx); int n = TABW - v % TABW; edit_insert("        ", n, 0); return; }
        case 27: if (out_show && job < 0) out_show = 0; sel = 0; return;
        case 1:  sel = 1; ay = 0; ax = 0; cy = nlines - 1; cx = L[cy].len; return;                      /* Ctrl+A */
        case 3: case 24: {                                                                                 /* Ctrl+C, Ctrl+X */
            int y1, x1, y2, x2;
            if (has_sel()) sel_range(&y1, &x1, &y2, &x2);
            else { y1 = cy; x1 = 0; y2 = cy + 1 < nlines ? cy + 1 : cy; x2 = cy + 1 < nlines ? 0 : L[cy].len; }   /* без виділення — увесь рядок */
            int n; char* t = range_text(y1, x1, y2, x2, &n);
            clip_put(t, n); free(t);
            if (k == 24) { edit_delete(y1, x1, y2, x2, 0); sel = 0; }
            snprintf(status_msg, sizeof status_msg, k == 24 ? "Cut" : "Copied"); status_color = C_BAR_TEXT;
            return;
        }
        case 22: { int n = 0; char* t = clip_get(&n); if (t) { delete_selection(); edit_insert(t, n, 0); free(t); } return; }   /* Ctrl+V */
        case 26: undo(); return;                                                                           /* Ctrl+Z */
        case 25: redo(); return;                                                                           /* Ctrl+Y */
        case 19: if (path[0]) save_file(path); else open_ask(2); return;                                   /* Ctrl+S */
        case 15: open_ask(1); return;                                                                      /* Ctrl+O */
        case 14:                                                                                           /* Ctrl+N */
            if (modified) { snprintf(status_msg, sizeof status_msg, "Unsaved changes: press Ctrl+N again to discard them"); status_color = C_ERR; modified = 0; return; }
            clear_text(); path[0] = 0; cy = cx = top = left = 0; sel = 0; modified = 0;
            clear_ops(undo_ops, &undo_n); clear_ops(redo_ops, &redo_n);
            return;
        case 6:  if (find_text[0] && has_sel()) { if (!find_next(find_text, cy, cx)) { snprintf(status_msg, sizeof status_msg, "Not found"); status_color = C_ERR; } } else open_ask(3); return;  /* Ctrl+F */
        case 7:  open_ask(4); return;                                                                      /* Ctrl+G */
        case 2:  build(0); return;                                                                         /* Ctrl+B */
        case 18: build(1); return;                                                                         /* Ctrl+R */
        case 4: {                                                                                          /* Ctrl+D */
            char* t = malloc((size_t)L[cy].len + 2);
            t[0] = '\n'; memcpy(t + 1, L[cy].s, (size_t)L[cy].len);
            int keep = cx; sel = 0; cx = L[cy].len;
            edit_insert(t, L[cy].len + 1, 0);
            free(t); cx = keep;
            return;
        }
        case 11:                                                                                           /* Ctrl+K */
            sel = 0;
            if (cy + 1 < nlines) edit_delete(cy, 0, cy + 1, 0, 0);
            else if (cy > 0) edit_delete(cy - 1, L[cy - 1].len, cy, L[cy].len, 0);
            else edit_delete(0, 0, 0, L[0].len, 0);
            return;
        default:
            if (KEY_IS_CHAR(k)) {
                if (k == '}' && !has_sel()) {                 /* } на порожньому рядку — на крок лівіше */
                    int f = 0; while (f < cx && L[cy].s[f] == ' ') ++f;
                    if (f == cx && cx > 0) { int to = ((vcol(cy, cx) - 1) / TABW) * TABW; edit_delete(cy, to, cy, cx, 1); }
                }
                /* дужки закриваються самі, якщо далі порожньо */
                insert_char(k);
                if ((k == '(' || k == '[') && (cx >= L[cy].len || L[cy].s[cx] == ' ' || L[cy].s[cx] == ')')) {
                    char close = k == '(' ? ')' : ']';
                    int keep = cx; edit_insert(&close, 1, 1); cx = keep;
                } else if ((k == ')' || k == ']') && cx < L[cy].len && L[cy].s[cx] == k && cx >= 1) {
                    edit_delete(cy, cx, cy, cx + 1, 1);   /* надрукували закриваючу поверх готової */
                }
            }
            return;
    }
}

/* ---------- миша ---------- */
static int dragging;
static void pos_from_mouse(int mx, int my, int* y, int* x) {
    int r = (my - text_top()) / LH;
    if (my < text_top()) r = -1;
    int yy = top + r;
    if (yy < 0) yy = 0;
    if (yy >= nlines) yy = nlines - 1;
    int v = (mx - gutter_w() - 4 + CW / 2) / CW + left;
    if (v < 0) v = 0;
    *y = yy; *x = x_for_vcol(yy, v);
}
static void on_mouse_down(int mx, int my) {
    if (my < BAR_H) {
        for (int i = 0; i < nbuttons; ++i) {
            if (mx < buttons[i].x || mx >= buttons[i].x + buttons[i].w) continue;
            const char* b = buttons[i].label;
            if (!strcmp(b, "New")) on_key(14);
            else if (!strcmp(b, "Open")) on_key(15);
            else if (!strcmp(b, "Save")) on_key(19);
            else if (!strcmp(b, "Build")) build(0);
            else if (!strcmp(b, "Run")) build(1);
            else if (!strcmp(b, "A-") || !strcmp(b, "A+")) {
                fsize += b[1] == '+' ? 1 : -1;
                if (fsize < 0) fsize = 0;
                if (fsize > 2) fsize = 2;
                FILE* f = fopen(SIZE_FILE, "w");                 /* запам'ятати на наступний раз */
                if (f) { fprintf(f, "%d\n", fsize); fclose(f); }
            }
        }
        return;
    }
    int oy = cv.h - STATUS_H - out_h() - (ask ? 22 : 0);
    if (out_show && my >= oy && my < oy + out_h()) {
        if (my >= oy + 26) jump_to_output_line(out_top + (my - oy - 26) / 12);
        return;
    }
    if (my >= text_top() && my < text_top() + text_h()) {
        int y, x; pos_from_mouse(mx, my, &y, &x);
        sel = 1; ay = y; ax = x; cy = y; cx = x;
        dragging = 1; want_vcol = -1;
    }
}

int main(int argc, char** argv) {
    if (gfx_open(&cv, "Code", 960, 620) != 0) { printf("edit: cannot open a window\n"); return 1; }
    win_resizable(420, 260);
    FILE* sf = fopen(SIZE_FILE, "r");
    if (sf) { int v = fgetc(sf) - '0'; if (v >= 0 && v <= 2) fsize = v; fclose(sf); }
    clear_text();
    if (argc > 1) {
        char full[256];
        if (argv[1][0] == '/') snprintf(full, sizeof full, "%s", argv[1]);
        else { char cwd[200]; if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "/home"); snprintf(full, sizeof full, "%s/%s", strcmp(cwd, "/") ? cwd : "", argv[1]); }
        if (!load_file(full)) { snprintf(path, sizeof path, "%s", full); snprintf(status_msg, sizeof status_msg, "New file %s", full); }
    }
    redraw();
    struct zevent ev;
    for (;;) {
        int got = win_event(&ev, job >= 0 ? 100 : -1);
        if (job >= 0) {                                        /* поки щось збирається чи працює */
            int code = run_wait(job, 0);
            if (code != RUN_STILL) job_finished(code);
            else if (job_kind == 3) out_load_more();
            redraw();
        }
        if (!got) continue;
        switch (ev.type) {
            case EV_CLOSE:
                if (modified) {
                    snprintf(status_msg, sizeof status_msg, "Unsaved changes! Save with Ctrl+S, or close again to discard");
                    status_color = C_ERR;
                    modified = 0;
                    redraw();
                    continue;
                }
                return 0;
            case EV_RESIZE: gfx_resize(&cv, ev.x, ev.y); break;
            case EV_KEY: on_key(ev.key); break;
            case EV_MOUSE_DOWN: if (ev.buttons & 1) on_mouse_down(ev.x, ev.y); break;
            case EV_MOUSE_UP: dragging = 0; if (!has_sel()) sel = 0; break;
            case EV_MOUSE_MOVE:
                if (dragging && (ev.buttons & 1)) {
                    int y, x; pos_from_mouse(ev.x, ev.y, &y, &x);
                    cy = y; cx = x;
                } else continue;
                break;
            case EV_WHEEL: {
                int oy = cv.h - STATUS_H - out_h() - (ask ? 22 : 0);
                if (out_show && ev.y >= oy) out_top -= ev.key * 3;
                else {
                    top -= ev.key * 3;
                    if (top > nlines - 1) top = nlines - 1;
                    if (top < 0) top = 0;
                    /* курсор лишається, де був; але щоб екран не стрибнув назад — тягнемо його у видиме */
                    if (cy < top) { cy = top; cx = x_for_vcol(cy, want_vcol < 0 ? vcol(cy, cx) : want_vcol); sel = 0; }
                    if (cy >= top + rows()) { cy = top + rows() - 1; if (cy >= nlines) cy = nlines - 1; cx = x_for_vcol(cy, vcol(cy, cx)); sel = 0; }
                }
                break;
            }
            default: continue;
        }
        redraw();
    }
}
