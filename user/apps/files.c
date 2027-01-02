/* files — файловий менеджер Zoria.
 * Подвійний клік: папка — відкрити, програма з /initrd/bin — запустити, текст — переглянути,
 * BMP, PNG, JPEG, GIF, WebP — відкрити в переглядачі Images.
 * Ліворуч — домашні теки й підключені флешки та SD-картки (список оновлюється сам).
 * Кнопки: Up, New folder, Rename, Copy, Cut, Paste, Delete, Info. Права кнопка — меню з тими ж діями.
 * Копіювання — файли й теки будь-якого розміру (шматками по 64 КБ); переміщення в межах диска —
 * миттєве (перейменування), між дисками — копія + видалення.
 * Клавіші: стрілки — вибір, Enter — відкрити, F2 або Ctrl+R — перейменувати, Delete — видалити,
 * Ctrl+C / Ctrl+X / Ctrl+V — копіювати / вирізати / вставити, Backspace — на рівень вище, Esc — вихід. */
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
#define LX (W >= 560 ? 156 : 0)      /* ширина бічної панелі "місця й пристрої" (у вузькому вікні — без неї) */
#define SIDE_ROW 22

#define MAX_ENTRIES 256
#define NAME_LEN 256           /* байтів UTF-8, як у ядрі (vfs::kMaxName) */

typedef struct { char name[NAME_LEN]; int is_dir; unsigned long size; } Entry;

static canvas cv;
static char cwd[512] = "/";
static Entry entries[MAX_ENTRIES];
static int count = 0, selected = -1, top = 0;
static char status[320] = "";
static char clip[512] = "";          /* скопійований або вирізаний файл чи тека */
static int clip_cut = 0;             /* 1 — вирізано (після вставки — прибрати оригінал) */
/* Перейменування: рядок введення в нижній смузі */
static int renaming = 0;
static char rename_buf[NAME_LEN];
static int rename_len = 0;
/* Меню правої кнопки */
static int ctx_open = 0, ctx_x = 0, ctx_y = 0, ctx_hover = -1;
/* Вікно властивостей */
static int info_open = 0;
static char info_lines[8][300];
static int info_count = 0;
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

/* Бічна панель: домашні теки й підключені носії */
typedef struct { char label[40]; char path[64]; int header; } Place;
static Place places[24];
static int nplaces = 0;
static char mounts_sig[256] = "";   /* список носіїв — щоб помітити, коли вставили або вийняли */

static const uint32_t C_BG = RGB(30, 28, 44), C_BAR = RGB(46, 42, 66), C_TEXT = RGB(225, 225, 235),
                      C_DIM = RGB(150, 145, 175), C_SEL = RGB(255, 140, 60), C_BTN = RGB(70, 64, 96),
                      C_DIR = RGB(250, 200, 80), C_FILE = RGB(170, 180, 205),
                      C_OFFTEXT = RGB(92, 88, 116);   /* недоступна дія — ледь видно */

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

static int is_mac_junk(const char* p, int len) {
    if (len >= 2 && p[0] == '.' && p[1] == '_') return 1;
    static const char* names[] = {".DS_Store", ".Trashes/", ".Spotlight-V100/", ".fseventsd/", ".TemporaryItems/", ".DocumentRevisions-V100/"};
    for (unsigned i = 0; i < sizeof names / sizeof *names; ++i) {
        int n = (int)strlen(names[i]);
        if (n == len && !memcmp(p, names[i], (size_t)n)) return 1;
        if (names[i][n - 1] == '/' && n - 1 == len && !memcmp(p, names[i], (size_t)len)) return 1;
    }
    return 0;
}

/* ---------- спільний буфер обміну ----------
 * Вікон Files може бути кілька (і кожне сповіщення про флешку відкриває нове), тому скопійоване
 * зберігаємо у файлі: Copy в одному вікні — Paste в іншому. Без диска /home — лише в цьому вікні. */
#define CLIP_FILE "/home/.files-clipboard"
static void save_clip(void) {
    int fd = open(CLIP_FILE, OPEN_WRITE);
    if (fd < 0) return;
    char line[600];
    int n = clip[0] ? snprintf(line, sizeof line, "%c%s", clip_cut ? 'X' : 'C', clip) : 0;
    if (n > 0) write(fd, line, (size_t)n);
    close(fd);
}
static void load_clip(void) {
    int fd = open(CLIP_FILE, OPEN_READ);
    if (fd < 0) return;
    char line[600];
    long n = read(fd, line, sizeof line - 1);
    close(fd);
    if (n < 0) return;
    line[n] = 0;
    if (n >= 2 && (line[0] == 'C' || line[0] == 'X') && line[1] == '/' && n - 1 < (long)sizeof clip) { clip_cut = line[0] == 'X'; strcpy(clip, line + 1); }
    else clip[0] = 0;
}

/* ---------- бічна панель ---------- */
static void add_place(const char* label, const char* path, int header) {
    if (nplaces >= 24) return;
    snprintf(places[nplaces].label, sizeof places[nplaces].label, "%s", label);
    snprintf(places[nplaces].path, sizeof places[nplaces].path, "%s", path);
    places[nplaces].header = header;
    ++nplaces;
}
static int dir_exists(const char* p) { unsigned long s; int d = 0; return stat_file(p, &s, &d) == 0 && d; }

/* Повертає 1, якщо набір носіїв змінився. */
static int build_places(void) {
    static char buf[1024];
    long n = listdir("/", buf, sizeof buf - 1);
    if (n < 0) n = 0;
    buf[n] = 0;
    const int changed = strcmp(buf, mounts_sig) != 0;
    snprintf(mounts_sig, sizeof mounts_sig, "%s", buf);
    nplaces = 0;
    add_place("PLACES", "", 1);
    if (dir_exists("/home")) {
        add_place("Home", "/home", 0);
        static const char* sub[] = {"Desktop", "Documents", "Downloads", "Pictures", "Videos", "Music"};
        for (unsigned i = 0; i < sizeof sub / sizeof *sub; ++i) {
            char p[64];
            snprintf(p, sizeof p, "/home/%s", sub[i]);
            if (dir_exists(p)) add_place(sub[i], p, 0);
        }
    }
    add_place("DEVICES", "", 1);
    int removable = 0;
    for (char* p = buf; *p;) {
        char* e = p;
        while (*e && *e != '\n') ++e;
        char name[32];
        int len = (int)(e - p);
        if (len > 0 && p[len - 1] == '/') --len;
        if (len > 0 && len < 31) {
            memcpy(name, p, (size_t)len); name[len] = 0;
            char label[40], path[40];
            snprintf(path, sizeof path, "/%s", name);
            /* usb0p1 -> "USB stick", usb1p1 -> "USB stick 2", usb0p2 -> "USB stick (2)"; так само SD-картка */
            const int usb = !strncmp(name, "usb", 3), sd = !strncmp(name, "sd", 2);
            if (usb || sd) {
                const char* q = name + (usb ? 3 : 2);
                int dev = 0, part = 0;
                while (*q >= '0' && *q <= '9') dev = dev * 10 + (*q++ - '0');
                if (*q == 'p') { ++q; while (*q >= '0' && *q <= '9') part = part * 10 + (*q++ - '0'); }
                (void)part;
                int n = snprintf(label, sizeof label, "%s", usb ? "USB" : "SD");
                if (dev > 0) n += snprintf(label + n, sizeof label - (size_t)n, "%d", dev + 1);
                /* розмір відрізняє розділи: службовий 200 MB і основний 128 GB */
                unsigned long sp[3];
                if (disk_space(name, sp) == 0 && sp[0]) {
                    const unsigned long mb = sp[0] / (1024 * 1024);
                    if (mb >= 1024) snprintf(label + n, sizeof label - (size_t)n, " %lu GB", (mb + 512) / 1024);
                    else snprintf(label + n, sizeof label - (size_t)n, " %lu MB", mb);
                } else snprintf(label + n, sizeof label - (size_t)n, " %s", usb ? "stick" : "card");
                add_place(label, path, 0);
                ++removable;
            }
        }
        p = *e ? e + 1 : e;
    }
    if (!removable) add_place("(none inserted)", "", 2);
    add_place("All disks", "/", 0);
    return changed;
}

static int place_at(int y) {
    if (y < BAR) return -1;
    int i = (y - BAR - 6) / SIDE_ROW;
    return i >= 0 && i < nplaces && !places[i].header ? i : -1;
}

static void draw_side(void) {
    if (!LX) return;
    gfx_fill_rect(&cv, 0, BAR, LX, H - BAR - STATUS, RGB(36, 33, 52));
    gfx_fill_rect(&cv, LX - 1, BAR, 1, H - BAR - STATUS, RGB(60, 56, 84));
    /* найдовший шлях-префікс поточної теки — підсвічуємо */
    int best = -1; size_t best_len = 0;
    for (int i = 0; i < nplaces; ++i) {
        size_t l = strlen(places[i].path);
        if (!l || places[i].header) continue;
        if (!strncmp(cwd, places[i].path, l) && (cwd[l] == 0 || cwd[l] == '/' || l == 1) && l > best_len) { best = i; best_len = l; }
    }
    for (int i = 0; i < nplaces; ++i) {
        const int y = BAR + 6 + i * SIDE_ROW;
        if (y + SIDE_ROW > H - STATUS) break;
        if (places[i].header == 1) { gfx_text(&cv, 10, y + 9, places[i].label, C_DIM, 1); continue; }
        if (places[i].header == 2) { gfx_text(&cv, 18, y + 7, places[i].label, RGB(110, 105, 135), 1); continue; }
        if (i == best) gfx_fill_rect(&cv, 4, y + 1, LX - 9, SIDE_ROW - 2, C_SEL);
        const int dev = places[i].path[1] == 'u' || (places[i].path[1] == 's' && places[i].path[2] == 'd');
        /* значок: носій — маленька "флешка", тека — "теця" */
        if (dev) { gfx_fill_rect(&cv, 12, y + 7, 12, 8, C_FILE); gfx_fill_rect(&cv, 24, y + 9, 3, 4, C_FILE); }
        else { gfx_fill_rect(&cv, 12, y + 6, 5, 2, C_DIR); gfx_fill_rect(&cv, 12, y + 8, 13, 8, C_DIR); }
        gfx_text(&cv, 32, y + 7, places[i].label, C_TEXT, 1);
        if (dev) {                                   /* кнопка "вийняти": трикутник над рискою */
            const int ex = LX - 22, ey = y + 6;
            for (int k = 0; k < 5; ++k) gfx_fill_rect(&cv, ex + 4 - k, ey + k, 1 + 2 * k, 1, C_TEXT);
            gfx_fill_rect(&cv, ex, ey + 7, 9, 2, C_TEXT);
        }
    }
    gfx_show(&cv, 0, BAR, LX, H - BAR - STATUS);
}

/* ---------- читання папки ---------- */
static void load_dir(void) {
    static char buf[65536];
    count = 0; selected = -1; top = 0;
    long n = listdir(cwd, buf, sizeof buf - 1);
    if (n < 0) { snprintf(status, sizeof status, "Cannot open %s", cwd); return; }
    buf[n] = 0;
    char* p = buf;
    while (*p && count < MAX_ENTRIES) {
        char* e = p;
        while (*e && *e != '\n') ++e;
        int len = (int)(e - p);
        /* службові файли macOS ("._назва" — метадані Finder, .DS_Store тощо) — не показуємо */
        if (len > 0 && is_mac_junk(p, len)) { p = *e ? e + 1 : e; continue; }
        if (len > 0) {
            Entry* en = &entries[count];
            en->is_dir = p[len - 1] == '/';
            if (en->is_dir) --len;
            if (len >= NAME_LEN) len = NAME_LEN - 1;
            memcpy(en->name, p, (size_t)len);
            en->name[len] = 0;
            en->size = 0;
            if (!en->is_dir) {
                char path[768];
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
    /* носій лише для читання — сказати одразу, а не після невдалої вставки */
    char mnt[24]; int k = 0;
    for (const char* q = cwd + 1; *q && *q != '/' && k < 23; ++q) mnt[k++] = *q;
    mnt[k] = 0;
    unsigned long sp[3];
    if (k && disk_space(mnt, sp) == 0 && !sp[2]) snprintf(status, sizeof status, "%d items - this disk is read-only", count);
}

/* Перечитати теку, але лишити в нижньому рядку повідомлення про дію ("Pasted ...", "Deleted ..."). */
static void reload_keep_status(void) {
    char msg[sizeof status];
    strcpy(msg, status);
    load_dir();
    strcpy(status, msg);
}

static void select_name(const char* name);
static void draw_ctx(void);
static void draw_info(void);
static int remove_tree(const char* path, int depth);
static const char* last_dot(const char* s) { const char* d = 0; for (; *s; ++s) if (*s == '.') d = s; return d; }

/* ---------- малювання ---------- */
static const char* kButtons[] = {"Up", "New folder", "Rename", "Copy", "Cut", "Paste", "Delete", "Info"};
#define NBUTTONS 8
static int button_w(int i) { return (int)strlen(kButtons[i]) * 8 + 16; }
static int button_x(int i) { int x = 8; for (int k = 0; k < i; ++k) x += button_w(k) + (k == 0 || k == 1 ? 10 : 4); return x; }
static int button_off(int i) {   /* сіра кнопка: нічого не вибрано / нема чого вставити */
    if (i == 5) return !clip[0];
    return (i == 2 || i == 3 || i == 4 || i == 6 || i == 7) && selected < 0;
}

static void draw_toolbar(void) {
    load_clip();
    gfx_fill_rect(&cv, 0, 0, W, BAR, C_BAR);
    if (mode == MODE_LIST) {
        for (int i = 0; i < NBUTTONS; ++i) {
            int dim = button_off(i);
            /* недоступна — без "кнопки" й тьмяним текстом, доступна — яскрава */
            if (dim) gfx_rect(&cv, button_x(i), 8, button_w(i), 24, RGB(60, 56, 82));
            else gfx_fill_rect(&cv, button_x(i), 8, button_w(i), 24, RGB(88, 80, 124));
            gfx_text(&cv, button_x(i) + 8, 16, kButtons[i], dim ? C_OFFTEXT : RGB(255, 255, 255), 1);
        }
    } else {
        gfx_fill_rect(&cv, 8, 8, 56, 24, C_BTN);
        gfx_text(&cv, 16, 16, "Back", C_TEXT, 1);
        gfx_text(&cv, 80, 16, view_title, C_TEXT, 1);
    }
    gfx_show(&cv, 0, 0, W, BAR);
}

static void draw_path(void) {
    gfx_fill_rect(&cv, LX, BAR, W - LX, 24, RGB(38, 35, 56));
    gfx_text(&cv, LX + 10, BAR + 8, mode == MODE_LIST ? cwd : view_title, C_DIM, 1);
    gfx_show(&cv, LX, BAR, W - LX, 24);
}

static void draw_status(void) {
    gfx_fill_rect(&cv, 0, H - STATUS, W, STATUS, C_BAR);
    if (renaming) {
        gfx_text(&cv, 10, H - STATUS + 7, "New name:", C_SEL, 1);
        gfx_fill_rect(&cv, 88, H - STATUS + 3, W - 98, STATUS - 6, RGB(20, 19, 30));
        gfx_text(&cv, 92, H - STATUS + 7, rename_buf, C_TEXT, 1);
        gfx_fill_rect(&cv, 92 + gfx_text_width(rename_buf, 1), H - STATUS + 5, 2, STATUS - 10, C_SEL);
    } else gfx_text(&cv, 10, H - STATUS + 7, status, C_DIM, 1);
    gfx_show(&cv, 0, H - STATUS, W, STATUS);
}

static void size_text(char* out, size_t n, unsigned long s) {
    if (s < 1024) snprintf(out, n, "%lu B", s);
    else if (s < 1024 * 1024) snprintf(out, n, "%lu KB", (s + 512) / 1024);
    else snprintf(out, n, "%lu.%lu MB", s / (1024 * 1024), (s % (1024 * 1024)) * 10 / (1024 * 1024));
}

static void draw_list(void) {
    gfx_fill_rect(&cv, LX, LIST_Y, W - LX, LIST_H, C_BG);
    for (int r = 0; r < ROWS && top + r < count; ++r) {
        const Entry* e = &entries[top + r];
        int y = LIST_Y + r * ROW;
        if (top + r == selected) gfx_fill_rect(&cv, LX + 4, y + 1, W - SCROLL_W - 8 - LX, ROW - 2, C_SEL);
        /* значок: папка — жовта "теця" з вушком, файл — аркуш */
        if (e->is_dir) {
            gfx_fill_rect(&cv, LX + 12, y + 7, 7, 3, C_DIR);
            gfx_fill_rect(&cv, LX + 12, y + 9, 16, 10, C_DIR);
        } else {
            gfx_fill_rect(&cv, LX + 14, y + 5, 12, 15, C_FILE);
            gfx_fill_rect(&cv, LX + 16, y + 9, 8, 1, RGB(90, 95, 120));
            gfx_fill_rect(&cv, LX + 16, y + 12, 8, 1, RGB(90, 95, 120));
            gfx_fill_rect(&cv, LX + 16, y + 15, 6, 1, RGB(90, 95, 120));
        }
        char shown[40];
        int max_chars = (W - LX - SCROLL_W - 40 - 90) / 16;   /* довгі імена скорочуємо, щоб не налазили на розмір */
        if (max_chars > 38) max_chars = 38;
        if (max_chars < 8) max_chars = 8;
        if ((int)strlen(e->name) > max_chars) { memcpy(shown, e->name, max_chars - 2); strcpy(shown + max_chars - 2, ".."); }
        else strcpy(shown, e->name);
        gfx_text(&cv, LX + 40, y + 4, shown, C_TEXT, 2);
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
    if (!count) gfx_text(&cv, LX + 40, LIST_Y + 12, "(empty folder)", C_DIM, 2);
    gfx_show(&cv, LX, LIST_Y, W - LX, LIST_H);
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

#define TEXT_COLS ((W - LX - SCROLL_W - 20) / 8)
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
    gfx_fill_rect(&cv, LX, LIST_Y, W - LX, LIST_H, RGB(20, 19, 30));
    char line[TEXT_COLS + 1];
    for (int r = 0; r < TEXT_ROWS; ++r) {
        const char* s; int len;
        if (!text_line(view_top + r, &s, &len)) break;
        for (int i = 0; i < len; ++i) line[i] = (s[i] == '\t' || s[i] == '\r') ? ' ' : s[i];
        line[len] = 0;
        gfx_text(&cv, LX + 10, LIST_Y + 4 + r * 12, line, C_TEXT, 1);
    }
    gfx_show(&cv, LX, LIST_Y, W - LX, LIST_H);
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
    draw_side();
    draw_path();
    if (mode == MODE_LIST) { draw_list(); if (ctx_open || info_open) { draw_ctx(); draw_info(); gfx_show(&cv, 0, 0, W, H); } }
    else if (mode == MODE_TEXT) draw_text_view();
    else draw_image_view();
    draw_status();
}

/* ---------- дії ---------- */
static void open_selected(void) {
    if (selected < 0 || selected >= count) return;
    Entry* e = &entries[selected];
    char path[768];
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
        char args[800];
        snprintf(args, sizeof args, "edit %s", path);          /* текст — у редакторі Code */
        if (spawn("/initrd/bin/edit", args) == 0) snprintf(status, sizeof status, "Opened %s in Code", e->name);
        else snprintf(status, sizeof status, "Could not start the editor");
        draw_status();
        return;
    }
    if (ends_with(e->name, ".png") || ends_with(e->name, ".jpg") || ends_with(e->name, ".jpeg") || ends_with(e->name, ".gif")
        || ends_with(e->name, ".bmp") || ends_with(e->name, ".webp")) {
        char args[800];
        snprintf(args, sizeof args, "view %s", path);          /* картинки — у переглядачі Images */
        if (spawn("/initrd/bin/view", args) == 0) snprintf(status, sizeof status, "Opened %s in Images", e->name);
        else snprintf(status, sizeof status, "Could not start Images");
        draw_status();
        return;
    }
    const int pic = 0;
    if (pic) {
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
    char path[768], name[32];
    for (int i = 1; i < 100; ++i) {
        if (i == 1) strcpy(name, "New folder"); else snprintf(name, sizeof name, "New folder %d", i);
        join(path, cwd, name);
        unsigned long s; int d;
        if (stat_file(path, &s, &d) < 0) break;
    }
    if (mkdir(path) == 0) { load_dir(); select_name(name); snprintf(status, sizeof status, "Created \"%s\"", name); }
    else snprintf(status, sizeof status, "Cannot create a folder here (read-only?)");
    redraw();
}

static void delete_selected(void) {
    if (selected < 0) return;
    if (uptime_ms() > delete_armed_until) {
        delete_armed_until = uptime_ms() + 3000;
        snprintf(status, sizeof status, entries[selected].is_dir ? "Delete folder \"%s\" with everything in it? Delete again to confirm"
                                                                 : "Delete \"%s\"? Click Delete again to confirm", entries[selected].name);
        draw_status();
        return;
    }
    delete_armed_until = 0;
    char path[768];
    join(path, cwd, entries[selected].name);
    char name[NAME_LEN];
    strcpy(name, entries[selected].name);
    if ((entries[selected].is_dir ? remove_tree(path, 0) : remove(path)) == 0) { load_dir(); snprintf(status, sizeof status, "Deleted \"%s\"", name); }
    else snprintf(status, sizeof status, "Cannot delete \"%s\" (read-only disk?)", name);
    redraw();
}

/* ---------- копіювання, переміщення, перейменування ---------- */
static const char* base_name(const char* path) {
    const char* n = path;
    for (const char* c = path; *c; ++c) if (*c == '/') n = c + 1;
    return n;
}

static int is_dir_path(const char* path) { unsigned long s; int d = 0; return stat_file(path, &s, &d) == 0 && d; }
static int exists(const char* path) { unsigned long s; int d; return stat_file(path, &s, &d) == 0; }

static unsigned long copy_done = 0;          /* для показу ходу */
static long copy_shown_at = 0;

static void show_progress(const char* what) {
    if (uptime_ms() - copy_shown_at < 300) return;
    copy_shown_at = uptime_ms();
    char s[24];
    if (copy_done < 1024 * 1024) snprintf(s, sizeof s, "%lu KB", copy_done / 1024);
    else snprintf(s, sizeof s, "%lu MB", copy_done / (1024 * 1024));
    snprintf(status, sizeof status, "%s... %s", what, s);
    draw_status();
}

/* Файл шматками по 64 КБ: великі відео не мусять влазити в пам'ять. 0 — успіх. */
static int copy_file(const char* from, const char* to) {
    static char buf[64 * 1024];
    int in = open(from, OPEN_READ);
    if (in < 0) return -1;
    int out = open(to, OPEN_WRITE);
    if (out < 0) { close(in); return -2; }
    int err = 0;
    for (;;) {
        long n = read(in, buf, sizeof buf);
        if (n < 0) { err = -1; break; }
        if (n == 0) break;
        if (write(out, buf, (size_t)n) != n) { err = -2; break; }
        copy_done += (unsigned long)n;
        show_progress("Copying");
    }
    close(in);
    close(out);
    if (err) remove(to);
    return err;
}

/* Тека з усім вмістом. */
static int copy_tree(const char* from, const char* to, int depth) {
    if (!is_dir_path(from)) return copy_file(from, to);
    if (depth > 16) return -3;
    if (!exists(to) && mkdir(to) != 0) return -2;
    char* list = (char*)malloc(65536);
    if (!list) return -1;
    long n = listdir(from, list, 65535);
    if (n < 0) { free(list); return -1; }
    list[n] = 0;
    int err = 0;
    for (char* p = list; *p && !err;) {
        char* e = p;
        while (*e && *e != '\n') ++e;
        int len = (int)(e - p);
        if (len > 0 && p[len - 1] == '/') --len;
        if (len > 0 && len < NAME_LEN) {
            char name[NAME_LEN], a[768], b[768];
            memcpy(name, p, (size_t)len); name[len] = 0;
            join(a, from, name); join(b, to, name);
            err = copy_tree(a, b, depth + 1);
        }
        p = *e ? e + 1 : e;
    }
    free(list);
    return err;
}

static int remove_tree(const char* path, int depth) {
    if (is_dir_path(path) && depth < 16) {
        char* list = (char*)malloc(65536);
        if (!list) return -1;
        long n = listdir(path, list, 65535);
        if (n > 0) {
            list[n] = 0;
            for (char* p = list; *p;) {
                char* e = p;
                while (*e && *e != '\n') ++e;
                int len = (int)(e - p);
                if (len > 0 && p[len - 1] == '/') --len;
                if (len > 0 && len < NAME_LEN) {
                    char name[NAME_LEN], a[768];
                    memcpy(name, p, (size_t)len); name[len] = 0;
                    join(a, path, name);
                    remove_tree(a, depth + 1);
                }
                p = *e ? e + 1 : e;
            }
        }
        free(list);
    }
    return remove(path);
}

static void select_name(const char* name) {
    for (int i = 0; i < count; ++i) if (strcmp(entries[i].name, name) == 0) { selected = i; break; }
}

static void copy_selected(int cut) {
    if (selected < 0) return;
    join(clip, cwd, entries[selected].name);
    clip_cut = cut;
    save_clip();
    snprintf(status, sizeof status, "%s %s - open a folder and press Paste", cut ? "Cut" : "Copied", entries[selected].name);
    draw_toolbar();
    draw_status();
}

static void paste(void) {
    load_clip();                                             /* могли скопіювати в іншому вікні Files */
    if (!clip[0]) return;
    const char* name = base_name(clip);
    char dst[768];
    join(dst, cwd, name);
    if (strcmp(dst, clip) == 0) {
        if (clip_cut) { strcpy(status, "It is already here"); draw_status(); return; }
        /* копія в ту саму теку — "name copy", "name copy 2" ... */
        for (int i = 1; i < 100; ++i) {
            char nn[NAME_LEN + 16];
            if (i == 1) snprintf(nn, sizeof nn, "%s copy", name); else snprintf(nn, sizeof nn, "%s copy %d", name, i);
            join(dst, cwd, nn);
            if (!exists(dst)) break;
        }
    }
    size_t cl = strlen(clip);
    if (strncmp(dst, clip, cl) == 0 && dst[cl] == '/') { strcpy(status, "Cannot put a folder inside itself"); draw_status(); return; }
    if (exists(dst)) { snprintf(status, sizeof status, "\"%s\" already exists here", base_name(dst)); draw_status(); return; }
    if (clip_cut && rename_file(clip, dst) == 0) {          /* той самий диск — миттєво */
        snprintf(status, sizeof status, "Moved %s", name);
        clip[0] = 0;
        save_clip();
        reload_keep_status(); select_name(base_name(dst)); redraw();
        return;
    }
    copy_done = 0; copy_shown_at = 0;
    int err = copy_tree(clip, dst, 0);
    if (err == 0 && clip_cut) {
        if (remove_tree(clip, 0) == 0) snprintf(status, sizeof status, "Moved %s", name);
        else snprintf(status, sizeof status, "Copied %s, but the original could not be removed (read-only?)", name);
        clip[0] = 0;
        save_clip();
    } else if (err == 0) snprintf(status, sizeof status, "Pasted %s", base_name(dst));
    else if (err == -2) snprintf(status, sizeof status, "Cannot write here (read-only disk?)");
    else snprintf(status, sizeof status, "Copy failed (cannot read %s)", name);
    reload_keep_status(); select_name(base_name(dst)); redraw();
}

static void start_rename(void) {
    if (selected < 0) return;
    renaming = 1;
    strcpy(rename_buf, entries[selected].name);
    rename_len = (int)strlen(rename_buf);
    draw_status();
}

static void finish_rename(int apply) {
    renaming = 0;
    if (apply && selected >= 0 && rename_buf[0] && strcmp(rename_buf, entries[selected].name) != 0) {
        if (strchr(rename_buf, '/')) strcpy(status, "A name cannot contain /");
        else {
            char a[768], b[768];
            join(a, cwd, entries[selected].name);
            join(b, cwd, rename_buf);
            if (exists(b)) snprintf(status, sizeof status, "\"%s\" already exists", rename_buf);
            else if (rename_file(a, b) == 0) { snprintf(status, sizeof status, "Renamed to %s", rename_buf); reload_keep_status(); select_name(rename_buf); }
            else strcpy(status, "Cannot rename here (read-only disk?)");
        }
    }
    redraw();
}

static void rename_key(int k) {
    if (k == '\n') { finish_rename(1); return; }
    if (k == 27) { finish_rename(0); return; }
    if (k == '\b') {
        while (rename_len > 0 && (rename_buf[rename_len - 1] & 0xC0) == 0x80) --rename_len;   /* UTF-8: вся літера */
        if (rename_len > 0) --rename_len;
        rename_buf[rename_len] = 0;
    } else if (k >= 32 && k < 0x100 && k != 127) {          /* ASCII */
        if (rename_len < NAME_LEN - 2) { rename_buf[rename_len++] = (char)k; rename_buf[rename_len] = 0; }
    } else if (k >= 0x400 && k < 0x500) {                   /* кирилиця (українська розкладка) */
        if (rename_len < NAME_LEN - 3) {
            rename_buf[rename_len++] = (char)(0xC0 | (k >> 6));
            rename_buf[rename_len++] = (char)(0x80 | (k & 63));
            rename_buf[rename_len] = 0;
        }
    }
    draw_status();
}

/* ---------- властивості ---------- */
static void time_text(char* out, size_t n, long t) {
    if (t <= 0) { snprintf(out, n, "unknown"); return; }
    t += tz_offset_min() * 60L;                          /* місцевий час, як на годиннику */
    long days = t / 86400, sec = t % 86400;
    /* дні -> дата (алгоритм Говарда Хіннанта) */
    long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;
    snprintf(out, n, "%04ld-%02u-%02u %02ld:%02ld", y, m, d, sec / 3600, (sec / 60) % 60);
}

static void tree_size(const char* path, unsigned long* bytes, int* files, int* dirs, int depth) {
    char* list = (char*)malloc(65536);
    if (!list) return;
    long n = listdir(path, list, 65535);
    if (n > 0) {
        list[n] = 0;
        for (char* p = list; *p;) {
            char* e = p;
            while (*e && *e != '\n') ++e;
            int len = (int)(e - p);
            int dir = len > 0 && p[len - 1] == '/';
            if (dir) --len;
            if (len > 0 && len < NAME_LEN) {
                char name[NAME_LEN], a[768];
                memcpy(name, p, (size_t)len); name[len] = 0;
                join(a, path, name);
                if (dir) { ++*dirs; if (depth < 16) tree_size(a, bytes, files, dirs, depth + 1); }
                else { unsigned long s = 0; int d; stat_file(a, &s, &d); *bytes += s; ++*files; }
            }
            p = *e ? e + 1 : e;
        }
    }
    free(list);
}

static void show_info(void) {
    if (selected < 0) return;
    char path[768], a[48];
    join(path, cwd, entries[selected].name);
    struct zstat st;
    if (stat_info(path, &st) != 0) { strcpy(status, "Cannot read the file information"); draw_status(); return; }
    info_count = 0;
    snprintf(info_lines[info_count++], 300, "%s", entries[selected].name);
    snprintf(info_lines[info_count++], 300, "Folder:   %s", cwd);
    if (st.is_dir) {
        strcpy(status, "Counting..."); draw_status();
        unsigned long bytes = 0; int files = 0, dirs = 0;
        tree_size(path, &bytes, &files, &dirs, 0);
        size_text(a, sizeof a, bytes);
        snprintf(info_lines[info_count++], 300, "Type:     folder");
        snprintf(info_lines[info_count++], 300, "Contains: %d files, %d folders", files, dirs);
        snprintf(info_lines[info_count++], 300, "Size:     %s (%lu bytes)", a, bytes);
    } else {
        const char* dot = last_dot(entries[selected].name);
        size_text(a, sizeof a, st.size);
        snprintf(info_lines[info_count++], 300, "Type:     %s file", dot && dot[1] ? dot + 1 : "plain");
        snprintf(info_lines[info_count++], 300, "Size:     %s (%lu bytes)", a, st.size);
    }
    time_text(a, sizeof a, st.mtime); snprintf(info_lines[info_count++], 300, "Modified: %s", a);
    time_text(a, sizeof a, st.btime); snprintf(info_lines[info_count++], 300, "Created:  %s", st.btime ? a : "not stored on this disk");
    info_open = 1;
    snprintf(status, sizeof status, "%d items", count);
    redraw();
}

static void draw_info(void) {
    if (!info_open) return;
    int bw = 460 < W - 40 ? 460 : W - 40, bh = 40 + info_count * 20 + 40;
    int x = (W - bw) / 2, y = LIST_Y + 20;
    gfx_fill_rect(&cv, x + 4, y + 4, bw, bh, RGB(10, 10, 16));
    gfx_fill_rect(&cv, x, y, bw, bh, RGB(44, 40, 64));
    gfx_fill_rect(&cv, x, y, bw, 3, C_SEL);
    gfx_text(&cv, x + 14, y + 14, info_lines[0], C_TEXT, 2);
    for (int i = 1; i < info_count; ++i) gfx_text(&cv, x + 14, y + 26 + i * 20, info_lines[i], i == 1 ? C_DIM : C_TEXT, 1);
    gfx_fill_rect(&cv, x + bw - 74, y + bh - 34, 60, 24, C_BTN);
    gfx_text(&cv, x + bw - 60, y + bh - 26, "Close", C_TEXT, 1);
}

/* ---------- меню правої кнопки ---------- */
static const char* kCtx[] = {"Open", "Rename", "Copy", "Cut", "Paste", "Delete", "Properties", "New folder"};
#define NCTX 8
#define CTX_W 150
#define CTX_ROW 26
static int ctx_enabled(int i) { if (i == 4) return clip[0] != 0; if (i == 7) return 1; return selected >= 0; }

static void draw_ctx(void) {
    if (!ctx_open) return;
    int h = NCTX * CTX_ROW + 8;
    gfx_fill_rect(&cv, ctx_x + 3, ctx_y + 3, CTX_W, h, RGB(10, 10, 16));
    gfx_fill_rect(&cv, ctx_x, ctx_y, CTX_W, h, RGB(44, 40, 64));
    gfx_fill_rect(&cv, ctx_x, ctx_y, CTX_W, 2, C_SEL);
    for (int i = 0; i < NCTX; ++i) {
        int y = ctx_y + 4 + i * CTX_ROW;
        if (i == ctx_hover && ctx_enabled(i)) gfx_fill_rect(&cv, ctx_x + 3, y, CTX_W - 6, CTX_ROW - 2, C_SEL);
        gfx_text(&cv, ctx_x + 14, y + 8, kCtx[i], ctx_enabled(i) ? RGB(255, 255, 255) : C_OFFTEXT, 1);
    }
}

static void action(int i);   /* 0 Open .. 7 New folder */

static void open_ctx(int x, int y) {
    info_open = 0;
    load_clip();
    int h = NCTX * CTX_ROW + 8;
    ctx_x = x + CTX_W < W ? x : W - CTX_W - 2;
    ctx_y = y + h < H ? y : H - h - 2;
    ctx_hover = -1;
    ctx_open = 1;
    redraw();
}

static int ctx_item_at(int x, int y) {
    if (x < ctx_x || x >= ctx_x + CTX_W || y < ctx_y + 4) return -1;
    int i = (y - ctx_y - 4) / CTX_ROW;
    return i < NCTX ? i : -1;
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

static void action(int i) {
    switch (i) {
    case 0: open_selected(); break;
    case 1: start_rename(); break;
    case 2: copy_selected(0); break;
    case 3: copy_selected(1); break;
    case 4: paste(); break;
    case 5: delete_selected(); break;
    case 6: show_info(); break;
    case 7: new_folder(); break;
    }
}

static void click(int x, int y) {
    if (ctx_open) {
        int i = ctx_item_at(x, y);
        ctx_open = 0;
        redraw();
        if (i >= 0 && ctx_enabled(i)) action(i);
        return;
    }
    if (info_open) { info_open = 0; redraw(); return; }
    if (renaming) finish_rename(1);
    if (y < BAR) {
        if (mode != MODE_LIST) { if (x >= 8 && x < 64) back_to_list(); return; }
        for (int i = 0; i < NBUTTONS; ++i) {
            if (x < button_x(i) || x >= button_x(i) + button_w(i) || y < 8 || y >= 32) continue;
            if (button_off(i)) return;
            if (i == 0) { go_up(); load_dir(); redraw(); }
            if (i == 1) new_folder();
            if (i == 2) start_rename();
            if (i == 3) copy_selected(0);
            if (i == 4) copy_selected(1);
            if (i == 5) paste();
            if (i == 6) delete_selected();
            if (i == 7) show_info();
        }
        return;
    }
    if (x < LX && y >= BAR && y < H - STATUS) {                  /* бічна панель */
        int i = place_at(y);
        if (i < 0 || !places[i].path[0]) return;
        const int dev = places[i].path[1] == 'u' || (places[i].path[1] == 's' && places[i].path[2] == 'd');
        if (dev && x >= LX - 28) {                   /* безпечно вийняти */
            size_t l = strlen(places[i].path);
            char label[40];
            snprintf(label, sizeof label, "%s", places[i].label);
            const int ok = eject_media(places[i].path + 1) == 0;
            if (ok && !strncmp(cwd, places[i].path, l) && (cwd[l] == 0 || cwd[l] == '/')) { strcpy(cwd, "/home"); load_dir(); }
            build_places();
            if (ok) snprintf(status, sizeof status, "%s ejected - you can remove it now", label);
            else snprintf(status, sizeof status, "Could not eject %s", label);
            redraw();
            return;
        }
        if (mode != MODE_LIST) { free_view(); mode = MODE_LIST; }
        if (!dir_exists(places[i].path)) { snprintf(status, sizeof status, "%s is not available", places[i].label); draw_status(); return; }
        strcpy(cwd, places[i].path);
        load_dir();
        redraw();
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
    /* Другий клік по вже виділеному імені після паузи — перейменувати (як у Windows і Linux). */
    if (r == selected && r == last_click_row && now - last_click >= 500 && now - last_click < 3000 &&
        x >= LX + 40 && x < W - SCROLL_W - 90 && strcmp(entries[r].name, "..") != 0) {
        last_click = 0;
        start_rename();
        return;
    }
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
    redraw();                                                  /* одразу показати теку: носії (розмір великої картки) — слідом */
    build_places();
    load_dir();
    redraw();
    struct zevent ev;
    /* Страховка від білого вікна: у перші секунди після старту вікно ще може змінити розмір
       (масштаб, другий монітор) — перемальовуємо за часом, а не лише коли миша не рухається. */
    const long started = uptime_ms();
    int safety = 0;
    for (;;) {
        const long age = uptime_ms() - started;
        if (safety < 3 && age >= 400L * (safety + 1) * (safety + 1)) { ++safety; redraw(); }
        const int wait = safety < 3 ? 200 : 1500;
        if (!win_event(&ev, wait)) {                          /* тиша — перевірити, чи не вставили/вийняли носій */
            if (safety < 3) continue;
            char before[sizeof clip];
            strcpy(before, clip);
            load_clip();
            if (strcmp(before, clip) != 0 && mode == MODE_LIST) draw_toolbar();   /* скопіювали в іншому вікні */
            if (build_places()) {
                if (!dir_exists(cwd)) {                       /* носій, який був відкритий, вийняли */
                    strcpy(cwd, dir_exists("/home") ? "/home" : "/");
                    if (mode != MODE_LIST) { free_view(); mode = MODE_LIST; }
                    load_dir();
                    strcpy(status, "The disk was removed");
                }
                redraw();
            }
            continue;
        }
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_RESIZE) {
            if (gfx_resize(&cv, ev.x, ev.y) == 0) ensure_visible();
            redraw();
            gfx_show(&cv, 0, 0, W, H);                        /* усе полотно одразу: жодної білої смуги */
            continue;
        }
        if (ev.type == EV_WHEEL) {                 /* колесо: >0 — вгору */
            if (mode == MODE_LIST) scroll_list(-ev.key * 3);
            else if (mode == MODE_TEXT) scroll_view(-ev.key * 3);
            continue;
        }
        if (ev.type == EV_MOUSE_DOWN && (ev.buttons & 2) && mode == MODE_LIST) {   /* права кнопка */
            if (renaming) finish_rename(0);
            if (ev.y >= LIST_Y && ev.y < LIST_Y + LIST_H && ev.x < W - SCROLL_W && ev.x >= LX) {
                int r = top + (ev.y - LIST_Y) / ROW;
                selected = r < count ? r : -1;
                draw_toolbar();
            }
            open_ctx(ev.x, ev.y);
            continue;
        }
        if (ev.type == EV_MOUSE_DOWN) click(ev.x, ev.y);
        if (ev.type == EV_MOUSE_MOVE && ctx_open) {
            int i = ctx_item_at(ev.x, ev.y);
            if (i != ctx_hover) { ctx_hover = i; draw_ctx(); gfx_show(&cv, ctx_x, ctx_y, CTX_W, NCTX * CTX_ROW + 8); }
            continue;
        }
        if (ev.type != EV_KEY) continue;
        int k = ev.key;
        if (renaming) { rename_key(k); continue; }
        if (ctx_open || info_open) { if (k == 27) { ctx_open = info_open = 0; redraw(); } continue; }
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
        if (k == KEY_F2 || k == 18) start_rename();              /* F2 або Ctrl+R */
        if (k == KEY_DEL) delete_selected();
        if (k == 3) copy_selected(0);                            /* Ctrl+C */
        if (k == 24) copy_selected(1);                           /* Ctrl+X */
        if (k == 22) paste();                                    /* Ctrl+V */
        if (k == 9) show_info();                                 /* Tab — властивості */
    }
    free_view();
    return 0;
}
