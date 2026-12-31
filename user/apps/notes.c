/* notes — нотатки Zoria.
 * Без параметрів (з меню, з ярлика, з терміналу) — вікно: список нотаток ліворуч, текст праворуч.
 * Кожна нотатка — окремий файл у /home/Notes (назва в списку — перший рядок тексту).
 * Зберігається сама: через 2 секунди після змін, при переході на іншу нотатку і при закритті.
 * Клавіші: стрілки, Home/End, Enter, Backspace, Delete, Ctrl+N — нова, Ctrl+S — зберегти.
 * Для терміналу лишилось і старе:
 *   notes add TEXT   додати рядок до notes.txt у поточній теці
 *   notes list       показати notes.txt
 *   notes clear      видалити notes.txt */
#include "../include/zgfx.h"
#include "../include/time.h"

#define DIR "/home/Notes"
#define MAX_NOTES 128
#define MAX_TEXT 32768            /* літер (кодів Unicode) у нотатці */
#define SIDE_W 210
#define BAR 40
#define STATUS 22
#define LINE_H 20
#define PAD 12

typedef struct { char file[48]; char title[28]; long mtime; } Note;

static canvas cv;
static Note notes[MAX_NOTES];
static int note_count = 0, current = -1, list_top = 0;
static int text[MAX_TEXT];
static int text_len = 0, cursor = 0, scroll = 0;
static int dirty = 0;
static int follow = 1;            /* держати курсор у полі зору (після клавіш і кліків) */
static long edited_at = 0, delete_armed = 0;
static char status[80] = "";

static const uint32_t C_BG = RGB(30, 28, 44), C_SIDE = RGB(24, 22, 36), C_BAR = RGB(46, 42, 66),
                      C_TEXT = RGB(232, 230, 240), C_DIM = RGB(150, 145, 175), C_SEL = RGB(255, 140, 60),
                      C_BTN = RGB(70, 64, 96), C_PAPER = RGB(252, 246, 220), C_INK = RGB(40, 36, 30);

/* ---------- старий режим для терміналу ---------- */
static int cli(int argc, char** argv) {
    const char* file = "notes.txt";
    if (argc >= 3 && strcmp(argv[1], "add") == 0) {
        int fd = open(file, OPEN_APPEND);
        if (fd < 0) { fprintf_fd(STDERR, "Cannot open %s for writing (read-only disk? try cd /home)\n", file); return 1; }
        for (int i = 2; i < argc; ++i) {
            write(fd, argv[i], strlen(argv[i]));
            write(fd, i + 1 < argc ? " " : "\n", 1);
        }
        close(fd);
        puts("Saved.");
        return 0;
    }
    if (strcmp(argv[1], "clear") == 0) {
        if (remove(file) < 0) { puts("Nothing to clear."); return 1; }
        puts("Notes cleared.");
        return 0;
    }
    int fd = open(file, OPEN_READ);
    if (fd < 0) { puts("No notes yet. Add one: notes add Buy milk   (or run notes for the window)"); return 0; }
    char buf[512];
    long n, line = 1, at_start = 1;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        for (long i = 0; i < n; ++i) {
            if (at_start) { printf("%2ld. ", line++); at_start = 0; }
            putchar(buf[i]);
            if (buf[i] == '\n') at_start = 1;
        }
    close(fd);
    return 0;
}

/* ---------- файли ---------- */
static void path_of(char* out, const char* file) { snprintf(out, 96, "%s/%s", DIR, file); }

static void make_title(Note* n, const int* t, int len) {
    int k = 0, i = 0;
    while (i < len && (t[i] == ' ' || t[i] == '\n')) ++i;
    char tmp[5];
    for (; i < len && t[i] != '\n' && k < 24; ++i) {
        int c = t[i], m = 0;
        if (c < 0x80) tmp[m++] = (char)c;
        else if (c < 0x800) { tmp[m++] = (char)(0xC0 | (c >> 6)); tmp[m++] = (char)(0x80 | (c & 63)); }
        else { tmp[m++] = (char)(0xE0 | (c >> 12)); tmp[m++] = (char)(0x80 | ((c >> 6) & 63)); tmp[m++] = (char)(0x80 | (c & 63)); }
        if (k + m >= 27) break;
        for (int q = 0; q < m; ++q) n->title[k++] = tmp[q];
    }
    n->title[k] = 0;
    if (!k) strcpy(n->title, "(empty note)");
}

static int load_text(const char* file, int* out, int max) {
    char p[96];
    path_of(p, file);
    int fd = open(p, OPEN_READ);
    if (fd < 0) return 0;
    static char buf[MAX_TEXT * 3];
    long got = 0, n;
    while (got < (long)sizeof buf - 1 && (n = read(fd, buf + got, sizeof buf - 1 - got)) > 0) got += n;
    close(fd);
    buf[got] = 0;
    int len = 0;
    const char* s = buf;
    while (*s && len < max) {
        int c = gfx_utf8_next(&s);
        if (c == '\r') continue;
        out[len++] = c == '\t' ? ' ' : c;
    }
    return len;
}

static void scan_notes(void) {
    static char buf[8192];
    note_count = 0;
    long n = listdir(DIR, buf, sizeof buf - 1);
    if (n < 0) return;
    buf[n] = 0;
    static int tmp[400];
    for (char* p = buf; *p && note_count < MAX_NOTES;) {
        char* e = p;
        while (*e && *e != '\n') ++e;
        int len = (int)(e - p);
        if (len > 4 && len < 47 && p[len - 1] != '/' && strncmp(p + len - 4, ".txt", 4) == 0) {
            Note* nt = &notes[note_count++];
            memcpy(nt->file, p, (size_t)len); nt->file[len] = 0;
            char path[96]; path_of(path, nt->file);
            struct zstat st;
            nt->mtime = stat_info(path, &st) == 0 ? st.mtime : 0;
            int tl = load_text(nt->file, tmp, 400);
            make_title(nt, tmp, tl);
        }
        p = *e ? e + 1 : e;
    }
    /* найновіші — згори */
    for (int i = 1; i < note_count; ++i) {
        Note t = notes[i]; int j = i - 1;
        while (j >= 0 && notes[j].mtime < t.mtime) { notes[j + 1] = notes[j]; --j; }
        notes[j + 1] = t;
    }
}

static int save_current(void) {
    if (current < 0 || !dirty) return 0;
    char p[96];
    path_of(p, notes[current].file);
    int fd = open(p, OPEN_WRITE);
    if (fd < 0) { snprintf(status, sizeof status, "Cannot save (no disk for /home?)"); return -1; }
    static char out[MAX_TEXT * 3];
    long o = 0;
    for (int i = 0; i < text_len; ++i) {
        int c = text[i];
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    long w = o ? write(fd, out, (size_t)o) : 0;
    close(fd);
    if (w != o) { snprintf(status, sizeof status, "Saving failed (disk full?)"); return -1; }
    dirty = 0;
    make_title(&notes[current], text, text_len);
    notes[current].mtime = time(0);
    snprintf(status, sizeof status, "Saved");
    return 0;
}

static void open_note(int i) {
    save_current();
    current = i;
    text_len = i >= 0 ? load_text(notes[i].file, text, MAX_TEXT) : 0;
    cursor = text_len;
    scroll = 0;
    dirty = 0;
    delete_armed = 0;
    snprintf(status, sizeof status, "%d notes", note_count);
}

static void new_note(void) {
    save_current();
    if (note_count >= MAX_NOTES) { strcpy(status, "Too many notes"); return; }
    mkdir(DIR);
    Note* n = &notes[note_count];
    for (int k = 0; k < 1000; ++k) {
        snprintf(n->file, sizeof n->file, "note-%ld%s.txt", (long)time(0), k ? "x" : "");
        if (k) snprintf(n->file, sizeof n->file, "note-%ld-%d.txt", (long)time(0), k);
        char p[96]; path_of(p, n->file);
        unsigned long s; int d;
        if (stat_file(p, &s, &d) != 0) break;
    }
    char p[96]; path_of(p, n->file);
    int fd = open(p, OPEN_WRITE);
    if (fd < 0) { strcpy(status, "Cannot create a note (no disk for /home?)"); return; }
    close(fd);
    strcpy(n->title, "(empty note)");
    n->mtime = time(0);
    /* нова — першою в списку */
    Note t = *n;
    for (int j = note_count; j > 0; --j) notes[j] = notes[j - 1];
    notes[0] = t;
    ++note_count;
    current = -1;
    open_note(0);
    list_top = 0;
    strcpy(status, "New note: just start typing");
}

static void delete_note(void) {
    if (current < 0) return;
    if (uptime_ms() > delete_armed) {
        delete_armed = uptime_ms() + 3000;
        strcpy(status, "Delete this note? Click Delete again");
        return;
    }
    char p[96]; path_of(p, notes[current].file);
    remove(p);
    for (int j = current; j + 1 < note_count; ++j) notes[j] = notes[j + 1];
    --note_count;
    dirty = 0;
    int next = current < note_count ? current : note_count - 1;
    current = -1;
    open_note(next);
    strcpy(status, "Note deleted");
}

/* ---------- розкладка тексту з переносом ---------- */
static int cols(void) { int c = (cv.w - SIDE_W - 2 * PAD - 12) / 8; return c < 8 ? 8 : c; }
static int text_rows(void) { return (cv.h - BAR - STATUS - 2 * PAD) / LINE_H; }

/* Початок видимого рядка line (з переносом). Повертає -1, якщо такого немає. */
static int line_start(int line) {
    int c = cols(), i = 0, l = 0;
    while (l < line) {
        if (i >= text_len) return -1;
        int start = i, k = 0;
        while (i < text_len && text[i] != '\n' && k < c) { ++i; ++k; }
        if (i < text_len && text[i] == '\n') ++i;
        else if (i < text_len && k == c) {             /* перенос: по пробілу, якщо можна */
            int j = i;
            while (j > start && text[j - 1] != ' ') --j;
            if (j > start) i = j;
        }
        ++l;
    }
    return i;
}

static void cursor_pos(int* row, int* col) {
    int r = 0;
    for (;;) {
        int s = line_start(r), e = line_start(r + 1);
        if (e < 0 || cursor < e || (e == text_len && cursor == text_len && (text_len == 0 || text[text_len - 1] != '\n'))) {
            *row = r; *col = cursor - (s < 0 ? 0 : s);
            if (e >= 0 && e > s && cursor == e && text[e - 1] == '\n') { *row = r + 1; *col = 0; }
            return;
        }
        ++r;
    }
}

static int pos_at(int row, int col) {
    int s = line_start(row);
    if (s < 0) return text_len;
    int e = line_start(row + 1);
    if (e < 0) e = text_len;
    int end = e;
    if (end > s && end <= text_len && text[end - 1] == '\n') --end;
    int p = s + col;
    return p > end ? end : p;
}

/* ---------- малювання ---------- */
static void draw(void) {
    gfx_fill_rect(&cv, 0, 0, cv.w, cv.h, C_BG);
    /* панель */
    gfx_fill_rect(&cv, 0, 0, cv.w, BAR, C_BAR);
    gfx_fill_rect(&cv, 8, 8, 70, 24, C_SEL);
    gfx_text(&cv, 18, 16, "+ New", RGB(255, 255, 255), 1);
    gfx_fill_rect(&cv, 86, 8, 70, 24, current >= 0 ? C_BTN : RGB(56, 52, 76));
    gfx_text(&cv, 96, 16, "Delete", current >= 0 ? C_TEXT : C_DIM, 1);
    /* список */
    gfx_fill_rect(&cv, 0, BAR, SIDE_W, cv.h - BAR - STATUS, C_SIDE);
    int rows = (cv.h - BAR - STATUS - 8) / 44;
    if (list_top > note_count - rows) list_top = note_count - rows;
    if (list_top < 0) list_top = 0;
    for (int v = 0; v < rows && list_top + v < note_count; ++v) {
        int i = list_top + v, y = BAR + 6 + v * 44;
        if (i == current) gfx_fill_rect(&cv, 4, y, SIDE_W - 8, 40, C_SEL);
        gfx_text(&cv, 12, y + 6, notes[i].title, RGB(255, 255, 255), 1);
        char when[32] = "";
        if (notes[i].mtime > 0) {
            long t = notes[i].mtime + tz_offset_min() * 60L, d = t / 86400, s = t % 86400;
            long z = d + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
            unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
            unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
            unsigned dd = doy - (153 * mp + 2) / 5 + 1, mm = mp < 10 ? mp + 3 : mp - 9;
            snprintf(when, sizeof when, "%02u.%02u  %02ld:%02ld", dd, mm, s / 3600, (s / 60) % 60);
        }
        gfx_text(&cv, 12, y + 22, when, i == current ? RGB(255, 235, 215) : C_DIM, 1);
    }
    if (!note_count) {
        gfx_text(&cv, 14, BAR + 16, "No notes yet.", C_DIM, 1);
        gfx_text(&cv, 14, BAR + 32, "Press + New.", C_DIM, 1);
    }
    /* аркуш */
    int px = SIDE_W + PAD, py = BAR + PAD, pw = cv.w - SIDE_W - 2 * PAD, ph = cv.h - BAR - STATUS - 2 * PAD;
    if (current >= 0) {
        gfx_fill_rect(&cv, px, py, pw, ph, C_PAPER);
        int r, c;
        cursor_pos(&r, &c);
        int tr = text_rows();
        if (follow) {
            if (r < scroll) scroll = r;
            if (r >= scroll + tr) scroll = r - tr + 1;
            follow = 0;
        }
        for (int v = 0; v < tr; ++v) {
            int s = line_start(scroll + v);
            if (s < 0) break;
            int e = line_start(scroll + v + 1);
            if (e < 0) e = text_len;
            int x = px + 6;
            for (int i = s; i < e && i < text_len; ++i) {
                if (text[i] == '\n') break;
                gfx_glyph16(&cv, x, py + 4 + v * LINE_H, text[i], C_INK);
                x += 8;
            }
        }
        if (r >= scroll && r < scroll + tr)
            gfx_fill_rect(&cv, px + 6 + c * 8, py + 3 + (r - scroll) * LINE_H, 2, 18, C_SEL);
    } else {
        gfx_text(&cv, px + 20, py + 30, note_count ? "Pick a note on the left" : "Your notes will be here", C_DIM, 2);
    }
    /* рядок стану */
    gfx_fill_rect(&cv, 0, cv.h - STATUS, cv.w, STATUS, C_BAR);
    char st[100];
    snprintf(st, sizeof st, "%s%s", status, dirty ? "  (editing...)" : "");
    gfx_text(&cv, 10, cv.h - STATUS + 7, st, C_DIM, 1);
    gfx_show_all(&cv);
}

/* ---------- редагування ---------- */
static void changed(void) { dirty = 1; edited_at = uptime_ms(); delete_armed = 0; }

static void insert(int ch) {
    if (current < 0) new_note();
    if (current < 0 || text_len >= MAX_TEXT) return;
    for (int i = text_len; i > cursor; --i) text[i] = text[i - 1];
    text[cursor++] = ch;
    ++text_len;
    changed();
}

static void key(int k) {
    if (k == 14) { new_note(); return; }                   /* Ctrl+N */
    if (k == 19) { save_current(); return; }               /* Ctrl+S */
    if (current < 0 && !(k >= 32 || k == '\n')) return;
    int r, c;
    switch (k) {
    case KEY_LEFT:  if (cursor > 0) --cursor; return;
    case KEY_RIGHT: if (cursor < text_len) ++cursor; return;
    case KEY_UP:    cursor_pos(&r, &c); if (r > 0) cursor = pos_at(r - 1, c); else cursor = 0; return;
    case KEY_DOWN:  cursor_pos(&r, &c); if (line_start(r + 1) >= 0) cursor = pos_at(r + 1, c); else cursor = text_len; return;
    case KEY_HOME:  cursor_pos(&r, &c); cursor = pos_at(r, 0); return;
    case KEY_END:   cursor_pos(&r, &c); cursor = pos_at(r, 100000); return;
    case KEY_DEL:
        if (cursor < text_len) { for (int i = cursor; i + 1 < text_len; ++i) text[i] = text[i + 1]; --text_len; changed(); }
        return;
    case '\b':
        if (cursor > 0) { for (int i = cursor - 1; i + 1 < text_len; ++i) text[i] = text[i + 1]; --text_len; --cursor; changed(); }
        return;
    }
    if (k == '\n' || k == '\t') { insert(k == '\t' ? ' ' : '\n'); return; }
    if ((k >= 32 && k < 127) || (k >= 0x80 && k < 0x100) || (k >= 0x400 && k < 0x2000)) insert(k);
}

static void click(int x, int y) {
    if (y < BAR) {
        if (x >= 8 && x < 78) new_note();
        else if (x >= 86 && x < 156) delete_note();
        return;
    }
    if (y >= cv.h - STATUS) return;
    if (x < SIDE_W) {
        int i = list_top + (y - BAR - 6) / 44;
        if (i >= 0 && i < note_count && i != current) open_note(i);
        return;
    }
    if (current < 0) return;
    int px = SIDE_W + PAD, py = BAR + PAD;
    int row = scroll + (y - py - 4) / LINE_H, col = (x - px - 6 + 4) / 8;
    if (row < 0) row = 0;
    if (col < 0) col = 0;
    cursor = pos_at(row, col);
}

int main(int argc, char** argv) {
    if (argc >= 2 && (strcmp(argv[1], "add") == 0 || strcmp(argv[1], "list") == 0 || strcmp(argv[1], "clear") == 0))
        return cli(argc, argv);
    if (gfx_open(&cv, "Notes", 720, 480) != 0) { printf("notes: cannot open a window\n"); return 1; }
    win_resizable(460, 260);
    mkdir(DIR);
    scan_notes();
    if (note_count) open_note(0);
    else snprintf(status, sizeof status, "Press + New (or just type) to write your first note");
    draw();
    struct zevent ev;
    for (;;) {
        int got = win_event(&ev, dirty ? 500 : -1);
        if (dirty && uptime_ms() - edited_at > 2000) { save_current(); draw(); }   /* автозбереження */
        if (!got) continue;
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_RESIZE) { if (gfx_resize(&cv, ev.x, ev.y) == 0) draw(); continue; }
        if (ev.type == EV_WHEEL) {
            if (ev.x < SIDE_W) list_top -= ev.key * 2; else scroll -= ev.key * 3;
            if (scroll < 0) scroll = 0;
            draw();
            continue;
        }
        if (ev.type == EV_MOUSE_DOWN && (ev.buttons & 1)) { click(ev.x, ev.y); follow = 1; draw(); continue; }
        if (ev.type == EV_KEY) {
            if (ev.key == 27) break;
            key(ev.key);
            follow = 1;
            draw();
        }
    }
    save_current();
    return 0;
}
