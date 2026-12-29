/* files — файловий менеджер Zoria.
 * Подвійний клік: папка — відкрити, програма з /initrd/bin — запустити, текст — переглянути,
 * BMP, PNG, JPEG, GIF — показати картинку. Кнопки: Up, New folder, Delete, Copy, Paste.
 * Клавіші: стрілки — вибір, Enter — відкрити, Backspace — на рівень вище, Esc — вихід. */
#include "../include/zgfx.h"
#include "../include/zimage.h"

#define W (cv.w)          /* вікно можна розтягувати — розмір береться з полотна */
#define H (cv.h)
#define BAR 40
#define STATUS 22
#define ROW 24
#define LIST_Y (BAR + 24)
#define LIST_H (H - LIST_Y - STATUS)
#define ROWS (LIST_H / ROW)
#define SCROLL_W 18

#define MAX_ENTRIES 256
#define NAME_LEN 64

typedef struct { char name[NAME_LEN]; int is_dir; unsigned long size; } Entry;

static canvas cv;
static char cwd[256] = "/";
static Entry entries[MAX_ENTRIES];
static int count = 0, selected = -1, top = 0;
static char status[96] = "";
static char clip[256] = "";          /* скопійований файл */
static long delete_armed_until = 0;  /* друге натискання Delete — підтвердження */
static long last_click = 0;
static int last_click_row = -1;

/* Перегляд файлу всередині вікна */
enum { MODE_LIST, MODE_TEXT, MODE_IMAGE };
static int mode = MODE_LIST;
static char* view_data = 0;
static long view_len = 0;
static int view_top = 0;
static char view_title[NAME_LEN];

static const uint32_t C_BG = RGB(30, 28, 44), C_BAR = RGB(46, 42, 66), C_TEXT = RGB(225, 225, 235),
                      C_DIM = RGB(150, 145, 175), C_SEL = RGB(255, 140, 60), C_BTN = RGB(70, 64, 96),
                      C_DIR = RGB(250, 200, 80), C_FILE = RGB(170, 180, 205);

/* ---------- шляхи ---------- */
static void join(char* out, const char* dir, const char* name) {
    strcpy(out, dir);
    size_t n = strlen(out);
    if (n == 0 || out[n - 1] != '/') strcat(out, "/");
    strcat(out, name);
}

static void go_up(void) {
    size_t n = strlen(cwd);
    if (n <= 1) return;
    while (n > 1 && cwd[n - 1] != '/') --n;
    cwd[n > 1 ? n - 1 : 1] = 0;
}

static int ends_with(const char* s, const char* suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    if (b > a) return 0;
    for (size_t i = 0; i < b; ++i) {
        char c = s[a - b + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != suffix[i]) return 0;
    }
    return 1;
}

static int is_text(const char* name) {
    static const char* ext[] = {".txt", ".md", ".c", ".h", ".cpp", ".hpp", ".conf", ".asm", ".cfg", ".log", ".ld"};
    for (unsigned i = 0; i < sizeof ext / sizeof *ext; ++i) if (ends_with(name, ext[i])) return 1;
    return strchr(name, '.') == 0;   /* без розширення (README, autostart) — теж як текст */
}

/* ---------- читання папки ---------- */
static void load_dir(void) {
    static char buf[16384];
    count = 0; selected = -1; top = 0;
    long n = listdir(cwd, buf, sizeof buf - 1);
    if (n < 0) { snprintf(status, sizeof status, "Cannot open %s", cwd); return; }
    buf[n] = 0;
    char* p = buf;
    while (*p && count < MAX_ENTRIES) {
        char* e = p;
        while (*e && *e != '\n') ++e;
        int len = (int)(e - p);
        if (len > 0) {
            Entry* en = &entries[count];
            en->is_dir = p[len - 1] == '/';
            if (en->is_dir) --len;
            if (len >= NAME_LEN) len = NAME_LEN - 1;
            memcpy(en->name, p, (size_t)len);
            en->name[len] = 0;
            en->size = 0;
            if (!en->is_dir) {
                char path[320];
                join(path, cwd, en->name);
                int d;
                stat_file(path, &en->size, &d);
            }
            ++count;
        }
        p = *e ? e + 1 : e;
    }
    /* Папки — спершу, далі за абеткою (проста вставка: записів небагато) */
    for (int i = 1; i < count; ++i) {
        Entry t = entries[i];
        int j = i - 1;
        while (j >= 0 && (entries[j].is_dir < t.is_dir ||
               (entries[j].is_dir == t.is_dir && strcmp(entries[j].name, t.name) > 0))) {
            entries[j + 1] = entries[j];
            --j;
        }
        entries[j + 1] = t;
    }
    if (count) selected = 0;
    snprintf(status, sizeof status, "%d items", count);
}

/* ---------- малювання ---------- */
static const char* kButtons[] = {"Up", "New folder", "Delete", "Copy", "Paste"};
#define NBUTTONS 5
static int button_x(int i) { static const int x[] = {8, 56, 156, 228, 288}; return x[i]; }
static int button_w(int i) { return (int)strlen(kButtons[i]) * 8 + 16; }

static void draw_toolbar(void) {
    gfx_fill_rect(&cv, 0, 0, W, BAR, C_BAR);
    if (mode == MODE_LIST) {
        for (int i = 0; i < NBUTTONS; ++i) {
            int dim = (i == 4 && !clip[0]) || ((i == 2 || i == 3) && selected < 0);
            gfx_fill_rect(&cv, button_x(i), 8, button_w(i), 24, dim ? RGB(56, 52, 76) : C_BTN);
            gfx_text(&cv, button_x(i) + 8, 16, kButtons[i], dim ? C_DIM : C_TEXT, 1);
        }
    } else {
        gfx_fill_rect(&cv, 8, 8, 56, 24, C_BTN);
        gfx_text(&cv, 16, 16, "Back", C_TEXT, 1);
        gfx_text(&cv, 80, 16, view_title, C_TEXT, 1);
    }
    gfx_show(&cv, 0, 0, W, BAR);
}

static void draw_path(void) {
    gfx_fill_rect(&cv, 0, BAR, W, 24, RGB(38, 35, 56));
    gfx_text(&cv, 10, BAR + 8, mode == MODE_LIST ? cwd : view_title, C_DIM, 1);
    gfx_show(&cv, 0, BAR, W, 24);
}

static void draw_status(void) {
    gfx_fill_rect(&cv, 0, H - STATUS, W, STATUS, C_BAR);
    gfx_text(&cv, 10, H - STATUS + 7, status, C_DIM, 1);
    gfx_show(&cv, 0, H - STATUS, W, STATUS);
}

static void size_text(char* out, size_t n, unsigned long s) {
    if (s < 1024) snprintf(out, n, "%lu B", s);
    else if (s < 1024 * 1024) snprintf(out, n, "%lu KB", (s + 512) / 1024);
    else snprintf(out, n, "%lu.%lu MB", s / (1024 * 1024), (s % (1024 * 1024)) * 10 / (1024 * 1024));
}

static void draw_list(void) {
    gfx_fill_rect(&cv, 0, LIST_Y, W, LIST_H, C_BG);
    for (int r = 0; r < ROWS && top + r < count; ++r) {
        const Entry* e = &entries[top + r];
        int y = LIST_Y + r * ROW;
        if (top + r == selected) gfx_fill_rect(&cv, 4, y + 1, W - SCROLL_W - 8, ROW - 2, C_SEL);
        /* значок: папка — жовта "теця" з вушком, файл — аркуш */
        if (e->is_dir) {
            gfx_fill_rect(&cv, 12, y + 7, 7, 3, C_DIR);
            gfx_fill_rect(&cv, 12, y + 9, 16, 10, C_DIR);
        } else {
            gfx_fill_rect(&cv, 14, y + 5, 12, 15, C_FILE);
            gfx_fill_rect(&cv, 16, y + 9, 8, 1, RGB(90, 95, 120));
            gfx_fill_rect(&cv, 16, y + 12, 8, 1, RGB(90, 95, 120));
            gfx_fill_rect(&cv, 16, y + 15, 6, 1, RGB(90, 95, 120));
        }
        char shown[40];
        const int max_chars = 32;   /* довгі імена скорочуємо, щоб не налазили на розмір */
        if ((int)strlen(e->name) > max_chars) { memcpy(shown, e->name, max_chars - 2); strcpy(shown + max_chars - 2, ".."); }
        else strcpy(shown, e->name);
        gfx_text(&cv, 40, y + 4, shown, C_TEXT, 2);
        if (!e->is_dir) {
            char s[24];
            size_text(s, sizeof s, e->size);
            gfx_text(&cv, W - SCROLL_W - 16 - (int)strlen(s) * 8, y + 8, s, top + r == selected ? C_TEXT : C_DIM, 1);
        }
    }
    /* смуга прокрутки: верхня половина — вгору, нижня — вниз */
    gfx_fill_rect(&cv, W - SCROLL_W, LIST_Y, SCROLL_W, LIST_H, RGB(40, 37, 58));
    if (count > ROWS) {
        int th = LIST_H * ROWS / count, ty = LIST_Y + (LIST_H - th) * top / (count - ROWS);
        gfx_fill_rect(&cv, W - SCROLL_W + 4, ty, SCROLL_W - 8, th, C_BTN);
    }
    if (!count) gfx_text(&cv, 40, LIST_Y + 12, "(empty folder)", C_DIM, 2);
    gfx_show(&cv, 0, LIST_Y, W, LIST_H);
}

/* ---------- перегляд ---------- */
static zimage view_img;            /* розпакована PNG/JPEG/GIF */
static char view_img_err[100] = "";
static void free_view(void) { if (view_data) free(view_data); view_data = 0; view_len = 0; view_top = 0; zimg_free(&view_img); view_img_err[0] = 0; }

static char* read_file(const char* path, long limit, long* out_len) {
    unsigned long size = 0; int d = 0;
    if (stat_file(path, &size, &d) < 0 || d) return 0;
    if ((long)size > limit) size = (unsigned long)limit;
    char* buf = (char*)malloc(size + 1);
    if (!buf) return 0;
    int fd = open(path, OPEN_READ);
    if (fd < 0) { free(buf); return 0; }
    long got = 0;
    while (got < (long)size) {
        long n = read(fd, buf + got, size - (unsigned long)got);
        if (n <= 0) break;
        got += n;
    }
    close(fd);
    buf[got] = 0;
    *out_len = got;
    return buf;
}

#define TEXT_COLS ((W - SCROLL_W - 20) / 8)
#define TEXT_ROWS (LIST_H / 12)

/* Рядок номер `line` з урахуванням переносу довгих рядків. Повертає початок і довжину. */
static int text_line(int line, const char** start, int* len) {
    const char* p = view_data;
    const char* end = view_data + view_len;
    int cur = 0;
    while (p < end) {
        const char* e = p;
        int col = 0;
        while (e < end && *e != '\n' && col < TEXT_COLS) { ++e; ++col; }
        if (cur == line) { *start = p; *len = (int)(e - p); return 1; }
        ++cur;
        p = (e < end && *e == '\n') ? e + 1 : e;
    }
    return 0;
}

static void draw_text_view(void) {
    gfx_fill_rect(&cv, 0, LIST_Y, W, LIST_H, RGB(20, 19, 30));
    char line[TEXT_COLS + 1];
    for (int r = 0; r < TEXT_ROWS; ++r) {
        const char* s; int len;
        if (!text_line(view_top + r, &s, &len)) break;
        for (int i = 0; i < len; ++i) line[i] = (s[i] == '\t' || s[i] == '\r') ? ' ' : s[i];
        line[len] = 0;
        gfx_text(&cv, 10, LIST_Y + 4 + r * 12, line, C_TEXT, 1);
    }
    gfx_show(&cv, 0, LIST_Y, W, LIST_H);
}

static void draw_image_view(void) {
    gfx_fill_rect(&cv, 0, LIST_Y, W, LIST_H, RGB(20, 19, 30));
    const unsigned char* b = (const unsigned char*)view_data;
    if (view_img.px || view_img_err[0]) {
        if (!view_img.px) { snprintf(status, sizeof status, "%s", view_img_err); gfx_show(&cv, 0, LIST_Y, W, LIST_H); return; }
        const int bw = view_img.w, bh = view_img.h, aw = W - 20, ah = LIST_H - 10;
        int dw = bw, dh = bh;
        if (dw > aw) { dh = (int)((long)dh * aw / dw); dw = aw; }
        if (dh > ah) { dw = (int)((long)dw * ah / dh); dh = ah; }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        const int x0 = (W - dw) / 2, y0 = LIST_Y + (LIST_H - dh) / 2;
        for (int y = 0; y < dh; ++y) {
            const uint32_t* src = view_img.px + (long)((long)y * bh / dh) * bw;
            uint32_t* dst = cv.px + (y0 + y) * W + x0;
            for (int x = 0; x < dw; ++x) {
                uint32_t p = src[(long)x * bw / dw];
                unsigned a = p >> 24;
                /* прозорі місця — шахова дошка, як у переглядачах */
                uint32_t bg = (((x >> 3) ^ (y >> 3)) & 1) ? RGB(60, 58, 72) : RGB(44, 42, 56);
                if (a == 255) dst[x] = p & 0xFFFFFF;
                else {
                    unsigned r = (((p >> 16) & 255) * a + ((bg >> 16) & 255) * (255 - a)) / 255;
                    unsigned g = (((p >> 8) & 255) * a + ((bg >> 8) & 255) * (255 - a)) / 255;
                    unsigned bl = ((p & 255) * a + (bg & 255) * (255 - a)) / 255;
                    dst[x] = (r << 16) | (g << 8) | bl;
                }
            }
        }
        snprintf(status, sizeof status, "%d x %d", bw, bh);
        gfx_show(&cv, 0, LIST_Y, W, LIST_H);
        return;
    }
    if (view_len < 54 || b[0] != 'B' || b[1] != 'M') { strcpy(status, "Not a BMP picture"); return; }
    unsigned off = *(const unsigned*)(b + 10);
    int bw = *(const int*)(b + 18), bh = *(const int*)(b + 22);
    int bpp = *(const unsigned short*)(b + 28), comp = (int)*(const unsigned*)(b + 30);
    int flip = bh > 0;
    if (bh < 0) bh = -bh;
    if ((bpp != 24 && bpp != 32) || (comp != 0 && comp != 3) || bw <= 0 || bh <= 0) {
        strcpy(status, "Only 24/32-bit uncompressed BMP");
        gfx_show(&cv, 0, LIST_Y, W, LIST_H);
        return;
    }
    int row = (bw * (bpp / 8) + 3) & ~3;
    if ((long)off + (long)row * bh > view_len) { strcpy(status, "BMP file is truncated"); return; }
    /* масштаб, щоб уміститися (цілочисельно, у 1/256) */
    int aw = W - 20, ah = LIST_H - 10;
    int scale = 256;
    if (bw * 256 / aw > 256 || bh * 256 / ah > 256) {
        int sx = aw * 256 / bw, sy = ah * 256 / bh;
        scale = sx < sy ? sx : sy;
    }
    int dw = bw * scale / 256, dh = bh * scale / 256;
    int x0 = (W - dw) / 2, y0 = LIST_Y + (LIST_H - dh) / 2;
    for (int y = 0; y < dh; ++y) {
        int sy = y * 256 / scale;
        if (sy >= bh) sy = bh - 1;
        const unsigned char* src = b + off + (long)row * (flip ? bh - 1 - sy : sy);
        uint32_t* dst = cv.px + (y0 + y) * W + x0;
        for (int x = 0; x < dw; ++x) {
            int sx = x * 256 / scale;
            if (sx >= bw) sx = bw - 1;
            const unsigned char* p = src + sx * (bpp / 8);
            dst[x] = RGB(p[2], p[1], p[0]);
        }
    }
    snprintf(status, sizeof status, "%d x %d, %d-bit", bw, bh, bpp);
    gfx_show(&cv, 0, LIST_Y, W, LIST_H);
}

static void redraw(void) {
    draw_toolbar();
    draw_path();
    if (mode == MODE_LIST) draw_list();
    else if (mode == MODE_TEXT) draw_text_view();
    else draw_image_view();
    draw_status();
}

/* ---------- дії ---------- */
static void open_selected(void) {
    if (selected < 0 || selected >= count) return;
    Entry* e = &entries[selected];
    char path[320];
    join(path, cwd, e->name);
    if (e->is_dir) {
        if (strlen(path) < sizeof cwd) strcpy(cwd, path);
        load_dir();
        redraw();
        return;
    }
    if (strcmp(cwd, "/initrd/bin") == 0) {
        if (spawn(path, e->name) == 0) snprintf(status, sizeof status, "Started %s", e->name);
        else snprintf(status, sizeof status, "Could not start %s", e->name);
        draw_status();
        return;
    }
    if (ends_with(e->name, ".c") || ends_with(e->name, ".h") || ends_with(e->name, ".txt") || ends_with(e->name, ".md")
        || ends_with(e->name, ".csv") || ends_with(e->name, ".html") || ends_with(e->name, ".log") || ends_with(e->name, ".ini")) {
        char args[400];
        snprintf(args, sizeof args, "edit %s", path);          /* текст — у редакторі Code */
        if (spawn("/initrd/bin/edit", args) == 0) snprintf(status, sizeof status, "Opened %s in Code", e->name);
        else snprintf(status, sizeof status, "Could not start the editor");
        draw_status();
        return;
    }
    const int pic = ends_with(e->name, ".png") || ends_with(e->name, ".jpg") || ends_with(e->name, ".jpeg") || ends_with(e->name, ".gif");
    if (ends_with(e->name, ".bmp") || pic) {
        free_view();
        view_data = read_file(path, 16 * 1024 * 1024, &view_len);
        if (!view_data) { strcpy(status, "Cannot read the file"); draw_status(); return; }
        if (pic) {
            strcpy(status, "Opening the picture...");
            draw_status();
            if (zimg_decode((const unsigned char*)view_data, view_len, &view_img, view_img_err, sizeof view_img_err) != 0 && !view_img_err[0])
                strcpy(view_img_err, "Cannot open this picture");
            free(view_data); view_data = 0;
        }
        strcpy(view_title, e->name);
        mode = MODE_IMAGE;
        redraw();
        return;
    }
    if (is_text(e->name)) {
        free_view();
        view_data = read_file(path, 256 * 1024, &view_len);
        if (!view_data) { strcpy(status, "Cannot read the file"); draw_status(); return; }
        strcpy(view_title, e->name);
        mode = MODE_TEXT;
        snprintf(status, sizeof status, "%ld bytes. Up/Down or click top/bottom half to scroll", view_len);
        redraw();
        return;
    }
    snprintf(status, sizeof status, "No viewer for %s", e->name);
    draw_status();
}

static void back_to_list(void) {
    free_view();
    mode = MODE_LIST;
    snprintf(status, sizeof status, "%d items", count);
    redraw();
}

static void new_folder(void) {
    char path[320], name[32];
    for (int i = 1; i < 100; ++i) {
        if (i == 1) strcpy(name, "New folder"); else snprintf(name, sizeof name, "New folder %d", i);
        join(path, cwd, name);
        unsigned long s; int d;
        if (stat_file(path, &s, &d) < 0) break;
    }
    if (mkdir(path) == 0) { load_dir(); snprintf(status, sizeof status, "Created \"%s\"", name); }
    else snprintf(status, sizeof status, "Cannot create a folder here (read-only?)");
    redraw();
}

static void delete_selected(void) {
    if (selected < 0) return;
    if (uptime_ms() > delete_armed_until) {
        delete_armed_until = uptime_ms() + 3000;
        snprintf(status, sizeof status, "Delete \"%s\"? Click Delete again to confirm", entries[selected].name);
        draw_status();
        return;
    }
    delete_armed_until = 0;
    char path[320];
    join(path, cwd, entries[selected].name);
    char name[NAME_LEN];
    strcpy(name, entries[selected].name);
    if (remove(path) == 0) { load_dir(); snprintf(status, sizeof status, "Deleted \"%s\"", name); }
    else snprintf(status, sizeof status, "Cannot delete \"%s\" (read-only or folder not empty)", name);
    redraw();
}

static void copy_selected(void) {
    if (selected < 0) return;
    if (entries[selected].is_dir) { strcpy(status, "Only files can be copied for now"); draw_status(); return; }
    join(clip, cwd, entries[selected].name);
    snprintf(status, sizeof status, "Copied %s - open a folder and press Paste", entries[selected].name);
    draw_toolbar();
    draw_status();
}

static void paste(void) {
    if (!clip[0]) return;
    const char* name = clip;
    for (const char* c = clip; *c; ++c) if (*c == '/') name = c + 1;
    char dst[320];
    join(dst, cwd, name);
    if (strcmp(dst, clip) == 0) { strcpy(status, "The file is already here"); draw_status(); return; }
    long len = 0;
    char* data = read_file(clip, 32 * 1024 * 1024, &len);
    if (!data) { strcpy(status, "Cannot read the copied file"); draw_status(); return; }
    int fd = open(dst, OPEN_WRITE);
    long done = -1;
    if (fd >= 0) { done = write(fd, data, (size_t)len); close(fd); }
    free(data);
    if (done == len) { load_dir(); snprintf(status, sizeof status, "Pasted %s", name); }
    else snprintf(status, sizeof status, "Cannot write here (read-only?)");
    redraw();
}

static void ensure_visible(void) {
    if (selected < top) top = selected;
    if (selected >= top + ROWS) top = selected - ROWS + 1;
    if (top < 0) top = 0;
}

static void scroll_list(int d) {
    top += d;
    if (top > count - ROWS) top = count - ROWS;
    if (top < 0) top = 0;
    draw_list();
}

static void scroll_view(int d) {
    view_top += d;
    if (view_top < 0) view_top = 0;
    const char* s; int len;
    while (view_top > 0 && !text_line(view_top, &s, &len)) --view_top;
    draw_text_view();
}

static void click(int x, int y) {
    if (y < BAR) {
        if (mode != MODE_LIST) { if (x >= 8 && x < 64) back_to_list(); return; }
        for (int i = 0; i < NBUTTONS; ++i) {
            if (x < button_x(i) || x >= button_x(i) + button_w(i) || y < 8 || y >= 32) continue;
            if (i == 0) { go_up(); load_dir(); redraw(); }
            if (i == 1) new_folder();
            if (i == 2) delete_selected();
            if (i == 3) copy_selected();
            if (i == 4) paste();
        }
        return;
    }
    if (y < LIST_Y || y >= LIST_Y + LIST_H) return;
    if (mode == MODE_TEXT) { scroll_view(y < LIST_Y + LIST_H / 2 ? -TEXT_ROWS + 2 : TEXT_ROWS - 2); return; }
    if (mode != MODE_LIST) return;
    if (x >= W - SCROLL_W) { scroll_list(y < LIST_Y + LIST_H / 2 ? -ROWS + 1 : ROWS - 1); return; }
    int r = top + (y - LIST_Y) / ROW;
    if (r >= count) return;
    long now = uptime_ms();
    if (r == selected && r == last_click_row && now - last_click < 500) { open_selected(); last_click = 0; return; }
    selected = r;
    last_click = now;
    last_click_row = r;
    delete_armed_until = 0;
    draw_list();
    draw_toolbar();
}

int main(int argc, char** argv) {
    unsigned long hs; int hd;
    if (stat_file("/home", &hs, &hd) == 0 && hd) strcpy(cwd, "/home");   /* домашня тека, якщо є диск */
    if (argc > 1 && argv[1][0] == '/' && strlen(argv[1]) < sizeof cwd) strcpy(cwd, argv[1]);
    if (gfx_open(&cv, "Files", 680, 480) != 0) { printf("files: cannot open a window\n"); return 1; }
    win_resizable(420, 240);
    load_dir();
    redraw();
    struct zevent ev;
    for (;;) {
        win_event(&ev, -1);
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_RESIZE) {
            if (gfx_resize(&cv, ev.x, ev.y) == 0) { ensure_visible(); redraw(); }
            continue;
        }
        if (ev.type == EV_WHEEL) {                 /* колесо: >0 — вгору */
            if (mode == MODE_LIST) scroll_list(-ev.key * 3);
            else if (mode == MODE_TEXT) scroll_view(-ev.key * 3);
            continue;
        }
        if (ev.type == EV_MOUSE_DOWN) click(ev.x, ev.y);
        if (ev.type != EV_KEY) continue;
        int k = ev.key;
        if (k == 27) { if (mode != MODE_LIST) back_to_list(); else break; continue; }
        if (mode == MODE_TEXT) {
            if (k == KEY_UP) scroll_view(-1);
            if (k == KEY_DOWN) scroll_view(1);
            if (k == '\b') back_to_list();
            continue;
        }
        if (mode == MODE_IMAGE) { if (k == '\b') back_to_list(); continue; }
        if (k == KEY_UP && selected > 0) { --selected; ensure_visible(); draw_list(); }
        if (k == KEY_DOWN && selected + 1 < count) { ++selected; ensure_visible(); draw_list(); }
        if (k == '\n') open_selected();
        if (k == '\b') { go_up(); load_dir(); redraw(); }
    }
    free_view();
    return 0;
}
