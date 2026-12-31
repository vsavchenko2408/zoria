/* view — переглядач картинок Zoria: PNG, JPEG, GIF, BMP, WebP.
 *   view [файл]
 * Кнопки згори: попередня / наступна картинка в теці, Fit (вмістити), 1:1, зменшити, збільшити, Rotate.
 * Колесо миші — масштаб навколо курсора, тягнути мишею — рухати збільшену картинку,
 * подвійний клік — Fit <-> 1:1. Фото з телефона повертаються за EXIF самі.
 * Клавіші: ← → — попередня/наступна, + − — масштаб, 0 — вмістити, 1 — 1:1, R — повернути, Esc — вийти. */
#include "../include/zgfx.h"
#include "../include/zimage.h"
#include "../include/string.h"

#define W (cv.w)
#define H (cv.h)
#define BAR 40
#define STATUS 22
#define AREA_Y BAR
#define AREA_H (H - BAR - STATUS)

#define MAX_FILES 512
#define NAME_LEN 256

static canvas cv;
static char dir[512] = "/home/Pictures";
static char names[MAX_FILES][NAME_LEN];
static int nfiles = 0, cur = -1;

static zimage img;            /* картинка (уже повернута як треба) */
static zimage small;          /* зменшена копія для масштабу < 100% (усереднення — без "сходинок") */
static int small_zoom = 0;
static char err[120] = "";
static long file_size = 0;

static int fit = 1;           /* 1 — масштаб підбирається під вікно */
static int zoom = 1000;       /* у тисячних: 1000 = 100% */
static long cx = 0, cy = 0;   /* яка точка картинки (у її пікселях) — в центрі вікна */
static int dragging = 0, drag_x = 0, drag_y = 0;
static long drag_cx = 0, drag_cy = 0;
static long last_click = 0;

static const uint32_t C_BAR = RGB(46, 42, 66), C_BG = RGB(22, 21, 32), C_TEXT = RGB(225, 225, 235),
                      C_DIM = RGB(150, 145, 175), C_BTN = RGB(70, 64, 96), C_OFF = RGB(56, 52, 76);

/* ---------- файли ---------- */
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
static int is_picture(const char* n) {
    return ends_with(n, ".png") || ends_with(n, ".jpg") || ends_with(n, ".jpeg") || ends_with(n, ".gif") ||
           ends_with(n, ".bmp") || ends_with(n, ".webp");
}
static int name_cmp(const char* a, const char* b) {          /* без різниці великих і малих латинських */
    for (;; ++a, ++b) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y || !x) return (unsigned char)x - (unsigned char)y;
    }
}

static void scan_dir(const char* select) {
    static char buf[131072];
    nfiles = 0; cur = -1;
    long n = listdir(dir, buf, sizeof buf - 1);
    if (n < 0) n = 0;
    buf[n] = 0;
    for (char* p = buf; *p && nfiles < MAX_FILES;) {
        char* e = p;
        while (*e && *e != '\n') ++e;
        int len = (int)(e - p);
        if (len > 0 && p[len - 1] != '/' && len < NAME_LEN) {
            memcpy(names[nfiles], p, (size_t)len);
            names[nfiles][len] = 0;
            if (is_picture(names[nfiles]) && !(names[nfiles][0] == '.' && names[nfiles][1] == '_')) ++nfiles;   /* "._" — метадані macOS */
        }
        p = *e ? e + 1 : e;
    }
    for (int i = 1; i < nfiles; ++i) {                        /* за абеткою (вставкою) */
        char t[NAME_LEN];
        strcpy(t, names[i]);
        int j = i - 1;
        while (j >= 0 && name_cmp(names[j], t) > 0) { strcpy(names[j + 1], names[j]); --j; }
        strcpy(names[j + 1], t);
    }
    for (int i = 0; i < nfiles; ++i) if (select && strcmp(names[i], select) == 0) cur = i;
    if (cur < 0 && nfiles) cur = 0;
}

/* ---------- поворот ---------- */
static int rotate(zimage* m, int quarter) {   /* 1 — 90° за годинниковою, 2 — 180°, 3 — 90° проти */
    quarter &= 3;
    if (!quarter || !m->px) return 0;
    const int w = m->w, h = m->h, nw = quarter == 2 ? w : h, nh = quarter == 2 ? h : w;
    uint32_t* d = (uint32_t*)malloc((size_t)w * (size_t)h * 4);
    if (!d) return -1;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int nx, ny;
            if (quarter == 1) { nx = h - 1 - y; ny = x; }
            else if (quarter == 2) { nx = w - 1 - x; ny = h - 1 - y; }
            else { nx = y; ny = w - 1 - x; }
            d[(long)ny * nw + nx] = m->px[(long)y * w + x];
        }
    free(m->px);
    m->px = d; m->w = nw; m->h = nh;
    return 0;
}
static void mirror(zimage* m) {
    for (int y = 0; y < m->h; ++y) {
        uint32_t* r = m->px + (long)y * m->w;
        for (int a = 0, b = m->w - 1; a < b; ++a, --b) { uint32_t t = r[a]; r[a] = r[b]; r[b] = t; }
    }
}

/* ---------- масштаб ---------- */
static int fit_zoom(void) {
    if (!img.px) return 1000;
    const long aw = W - 16, ah = AREA_H - 16;
    long z = 1000;
    if ((long)img.w * 1000 / aw > 1000 || (long)img.h * 1000 / ah > 1000) {   /* більша за вікно — зменшити */
        long zx = aw * 1000 / img.w, zy = ah * 1000 / img.h;
        z = zx < zy ? zx : zy;
    }
    return z < 5 ? 5 : (int)z;
}
static void clamp_center(void) {
    if (!img.px) return;
    const long half_w = (long)(W / 2) * 1000 / zoom, half_h = (long)(AREA_H / 2) * 1000 / zoom;
    if (half_w * 2 >= img.w) cx = img.w / 2;                 /* вміщується — по центру */
    else { if (cx < half_w) cx = half_w; if (cx > img.w - half_w) cx = img.w - half_w; }
    if (half_h * 2 >= img.h) cy = img.h / 2;
    else { if (cy < half_h) cy = half_h; if (cy > img.h - half_h) cy = img.h - half_h; }
}
static void set_zoom(int z, int sx, int sy) {                /* sx, sy — точка вікна, що лишається на місці */
    if (!img.px) return;
    if (z < 5) z = 5;
    if (z > 16000) z = 16000;
    const long ix = cx + (long)(sx - W / 2) * 1000 / zoom, iy = cy + (long)(sy - AREA_Y - AREA_H / 2) * 1000 / zoom;
    zoom = z;
    fit = 0;
    cx = ix - (long)(sx - W / 2) * 1000 / zoom;
    cy = iy - (long)(sy - AREA_Y - AREA_H / 2) * 1000 / zoom;
    clamp_center();
}

/* ---------- малювання ---------- */
static const char* kButtons[] = {"<", ">", "Fit", "1:1", "-", "+", "Rotate"};
#define NBUTTONS 7
static int button_w(int i) { return (int)strlen(kButtons[i]) * 8 + 16; }
static int button_x(int i) { int x = 8; for (int k = 0; k < i; ++k) x += button_w(k) + (k == 1 || k == 3 ? 12 : 4); return x; }
static int button_off(int i) { if (i <= 1) return nfiles < 2; return !img.px; }

static void draw_bar(void) {
    gfx_fill_rect(&cv, 0, 0, W, BAR, C_BAR);
    for (int i = 0; i < NBUTTONS; ++i) {
        const int off = button_off(i);
        gfx_fill_rect(&cv, button_x(i), 8, button_w(i), 24, off ? C_OFF : C_BTN);
        gfx_text(&cv, button_x(i) + 8, 16, kButtons[i], off ? C_DIM : C_TEXT, 1);
    }
    char z[16];
    snprintf(z, sizeof z, "%d%%", (zoom + 5) / 10);
    const int x = button_x(NBUTTONS - 1) + button_w(NBUTTONS - 1) + 14;
    if (img.px) gfx_text(&cv, x, 16, z, C_TEXT, 1);
    gfx_show(&cv, 0, 0, W, BAR);
}

static void draw_status(void) {
    gfx_fill_rect(&cv, 0, H - STATUS, W, STATUS, C_BAR);
    char s[400];
    if (cur < 0) snprintf(s, sizeof s, "No pictures in %s", dir);
    else {
        char size[24];
        if (file_size < 1024 * 1024) snprintf(size, sizeof size, "%ld KB", (file_size + 512) / 1024);
        else snprintf(size, sizeof size, "%ld.%ld MB", file_size / (1024 * 1024), file_size % (1024 * 1024) * 10 / (1024 * 1024));
        if (img.px) snprintf(s, sizeof s, "%s   %d / %d   %d x %d   %s", names[cur], cur + 1, nfiles, img.w, img.h, size);
        else snprintf(s, sizeof s, "%s   %d / %d   %s", names[cur], cur + 1, nfiles, size);
    }
    gfx_text(&cv, 10, H - STATUS + 7, s, C_DIM, 1);
    gfx_show(&cv, 0, H - STATUS, W, STATUS);
}

static void draw_area(void) {
    gfx_fill_rect(&cv, 0, AREA_Y, W, AREA_H, C_BG);
    if (!img.px) {
        const char* m = err[0] ? err : "No picture";
        gfx_text(&cv, (W - gfx_text_width(m, 2)) / 2, AREA_Y + AREA_H / 2 - 8, m, C_DIM, 2);
        gfx_show(&cv, 0, AREA_Y, W, AREA_H);
        return;
    }
    if (fit) { zoom = fit_zoom(); cx = img.w / 2; cy = img.h / 2; }
    /* Що малюємо: при зменшенні — усереднену копію (1 піксель копії = 1 піксель екрана). */
    const zimage* src = &img;
    int mag = zoom;                                           /* тисячні відносно src */
    if (zoom < 1000) {
        if (small_zoom != zoom || !small.px) {
            zimg_free(&small);
            int sw = (int)((long)img.w * zoom / 1000), sh = (int)((long)img.h * zoom / 1000);
            if (sw < 1) sw = 1;
            if (sh < 1) sh = 1;
            if (zimg_scale(&img, &small, sw, sh) == 0) small_zoom = zoom; else small_zoom = 0;
        }
        if (small.px) { src = &small; mag = 1000; }
    }
    const long scx = src == &img ? cx : cx * src->w / img.w, scy = src == &img ? cy : cy * src->h / img.h;
    /* Екранна точка (sx, sy) -> піксель src: scx + (sx - W/2) * 1000 / mag */
    const int ax = W / 2, ay = AREA_Y + AREA_H / 2;
    long x0 = ax - scx * mag / 1000, y0 = ay - scy * mag / 1000;               /* де лівий верхній кут */
    long x1 = x0 + (long)src->w * mag / 1000, y1 = y0 + (long)src->h * mag / 1000;
    if (x0 < 0) x0 = 0;
    if (y0 < AREA_Y) y0 = AREA_Y;
    if (x1 > W) x1 = W;
    if (y1 > AREA_Y + AREA_H) y1 = AREA_Y + AREA_H;
    for (long y = y0; y < y1; ++y) {
        long iy = scy + (y - ay) * 1000 / mag;
        if (iy < 0) iy = 0;
        if (iy >= src->h) iy = src->h - 1;
        const uint32_t* row = src->px + iy * src->w;
        uint32_t* dst = cv.px + y * W;
        for (long x = x0; x < x1; ++x) {
            long ix = scx + (x - ax) * 1000 / mag;
            if (ix < 0) ix = 0;
            if (ix >= src->w) ix = src->w - 1;
            const uint32_t p = row[ix];
            const unsigned a = p >> 24;
            if (a == 255) { dst[x] = p & 0xFFFFFF; continue; }
            const uint32_t bg = (((x >> 3) ^ (y >> 3)) & 1) ? RGB(70, 68, 82) : RGB(50, 48, 62);   /* прозоре — шахівниця */
            const unsigned r = (((p >> 16) & 255) * a + ((bg >> 16) & 255) * (255 - a)) / 255;
            const unsigned g = (((p >> 8) & 255) * a + ((bg >> 8) & 255) * (255 - a)) / 255;
            const unsigned b = ((p & 255) * a + (bg & 255) * (255 - a)) / 255;
            dst[x] = (r << 16) | (g << 8) | b;
        }
    }
    gfx_show(&cv, 0, AREA_Y, W, AREA_H);
}

static void redraw(void) { draw_area(); draw_bar(); draw_status(); }

/* ---------- відкриття ---------- */
static void load_current(void) {
    zimg_free(&img);
    zimg_free(&small);
    small_zoom = 0;
    err[0] = 0;
    file_size = 0;
    fit = 1;
    if (cur < 0) { redraw(); return; }
    char path[800];
    snprintf(path, sizeof path, "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", names[cur]);
    struct zstat st;
    if (stat_info(path, &st) != 0 || st.is_dir) { snprintf(err, sizeof err, "Cannot open the file"); redraw(); return; }
    file_size = (long)st.size;
    if (st.size > 96ul * 1024 * 1024) { snprintf(err, sizeof err, "The file is too big"); redraw(); return; }
    /* Поки розпаковується велике фото — підказка */
    gfx_fill_rect(&cv, 0, AREA_Y, W, AREA_H, C_BG);
    gfx_text(&cv, (W - gfx_text_width("Opening...", 2)) / 2, AREA_Y + AREA_H / 2 - 8, "Opening...", C_DIM, 2);
    gfx_show(&cv, 0, AREA_Y, W, AREA_H);
    draw_status();
    unsigned char* data = (unsigned char*)malloc(st.size ? st.size : 1);
    if (!data) { snprintf(err, sizeof err, "Not enough memory"); redraw(); return; }
    int fd = open(path, OPEN_READ);
    long got = 0;
    if (fd >= 0) {
        while (got < (long)st.size) {
            long n = read(fd, data + got, st.size - (unsigned long)got);
            if (n <= 0) break;
            got += n;
        }
        close(fd);
    }
    if (got <= 0) { free(data); snprintf(err, sizeof err, "Cannot read the file"); redraw(); return; }
    if (zimg_decode(data, got, &img, err, sizeof err) != 0) {
        if (!err[0]) snprintf(err, sizeof err, "Cannot open this picture");
    } else {
        switch (zimg_orientation(data, got)) {                /* як тримали телефон */
        case 2: mirror(&img); break;
        case 3: rotate(&img, 2); break;
        case 4: rotate(&img, 2); mirror(&img); break;
        case 5: rotate(&img, 1); mirror(&img); break;
        case 6: rotate(&img, 1); break;
        case 7: rotate(&img, 3); mirror(&img); break;
        case 8: rotate(&img, 3); break;
        }
    }
    free(data);
    redraw();
}

static void step(int d) {
    if (nfiles < 2) return;
    cur = (cur + d + nfiles) % nfiles;
    load_current();
}

static void button(int i) {
    if (button_off(i)) return;
    switch (i) {
    case 0: step(-1); break;
    case 1: step(1); break;
    case 2: fit = 1; redraw(); break;
    case 3: set_zoom(1000, W / 2, AREA_Y + AREA_H / 2); redraw(); break;
    case 4: set_zoom(zoom * 4 / 5, W / 2, AREA_Y + AREA_H / 2); redraw(); break;
    case 5: set_zoom(zoom * 5 / 4, W / 2, AREA_Y + AREA_H / 2); redraw(); break;
    case 6:
        if (rotate(&img, 1) == 0) { zimg_free(&small); small_zoom = 0; fit = 1; redraw(); }
        break;
    }
}

int main(int argc, char** argv) {
    const char* want = 0;
    if (argc > 1 && argv[1][0]) {
        /* шлях до файлу: тека + ім'я */
        const char* path = argv[1];
        const char* slash = strrchr(path, '/');
        if (slash && slash - path < (long)sizeof dir) {
            size_t n = (size_t)(slash - path);
            if (n == 0) n = 1;                               /* "/file.png" */
            memcpy(dir, path, n);
            dir[n] = 0;
            want = slash + 1;
        } else want = path;
        struct zstat st;
        if (stat_info(path, &st) == 0 && st.is_dir) { strncpy(dir, path, sizeof dir - 1); want = 0; }
    }
    scan_dir(want);
    if (want && (cur < 0 || strcmp(names[cur], want) != 0) && nfiles < MAX_FILES && strlen(want) < NAME_LEN) {
        strcpy(names[nfiles], want);                         /* незвичне розширення — все одно спробувати */
        cur = nfiles++;
    }
    if (gfx_open(&cv, "Images", 740, 520) != 0) { printf("view: cannot open a window\n"); return 1; }
    win_resizable(360, 240);
    load_current();
    struct zevent ev;
    for (;;) {
        win_event(&ev, -1);
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_RESIZE) { if (gfx_resize(&cv, ev.x, ev.y) == 0) { clamp_center(); redraw(); } continue; }
        if (ev.type == EV_WHEEL) {
            if (img.px) { set_zoom(ev.key > 0 ? zoom * 5 / 4 : zoom * 4 / 5, ev.x, ev.y); redraw(); }
            continue;
        }
        if (ev.type == EV_MOUSE_DOWN && (ev.buttons & 1)) {
            if (ev.y < BAR) {
                for (int i = 0; i < NBUTTONS; ++i)
                    if (ev.x >= button_x(i) && ev.x < button_x(i) + button_w(i) && ev.y >= 8 && ev.y < 32) button(i);
                continue;
            }
            if (ev.y >= AREA_Y + AREA_H) continue;
            const long now = uptime_ms();
            if (now - last_click < 400 && img.px) {          /* подвійний клік: Fit <-> 1:1 */
                last_click = 0;
                if (fit && fit_zoom() < 1000) set_zoom(1000, ev.x, ev.y);
                else fit = 1;
                redraw();
                continue;
            }
            last_click = now;
            dragging = 1; drag_x = ev.x; drag_y = ev.y; drag_cx = cx; drag_cy = cy;
            continue;
        }
        if (ev.type == EV_MOUSE_UP) { dragging = 0; continue; }
        if (ev.type == EV_MOUSE_MOVE && dragging && img.px && !fit) {
            if (!(ev.buttons & 1)) { dragging = 0; continue; }
            cx = drag_cx - (long)(ev.x - drag_x) * 1000 / zoom;
            cy = drag_cy - (long)(ev.y - drag_y) * 1000 / zoom;
            clamp_center();
            draw_area();
            continue;
        }
        if (ev.type != EV_KEY) continue;
        const int k = ev.key;
        if (k == 27) break;
        if (k == KEY_LEFT || k == KEY_PGUP || k == '\b') step(-1);
        else if (k == KEY_RIGHT || k == KEY_PGDN || k == ' ') step(1);
        else if (k == '+' || k == '=') button(5);
        else if (k == '-') button(4);
        else if (k == '0' || k == 'f' || k == 'F') button(2);
        else if (k == '1') button(3);
        else if (k == 'r' || k == 'R' || k == 0x43A || k == 0x41A) button(6);   /* R або К (українська розкладка) */
        else if (k == KEY_HOME && nfiles) { cur = 0; load_current(); }
        else if (k == KEY_END && nfiles) { cur = nfiles - 1; load_current(); }
    }
    zimg_free(&img);
    zimg_free(&small);
    return 0;
}
