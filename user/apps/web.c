/* web — простий браузер Зорі. HTTP і HTTPS (власний TLS 1.3), HTML без JavaScript і CSS:
 * заголовки, абзаци, списки, посилання, жирний текст, <pre>, картинки PNG/JPEG/GIF.
 * Картинки завантажуються після сторінки, по одній між подіями — вікно не "зависає".
 *
 * Керування: клік по адресі — ввести адресу або пошуковий запит, Enter — перейти;
 * перший клік виділяє всю адресу, другий ставить курсор; ←→, Home, End, Delete, Ctrl+A — правка;
 * клік по посиланню — перейти; стрілки ↑↓, PgUp, PgDn і пробіл — прокрутка; Backspace — назад. */
#include "../include/zgfx.h"
#include "../include/ztls.h"
#include "../include/zimage.h"

#define BAR 40
#define STATUS 20
#define MARGIN 16
#define LINE_H 14
#define MAX_PAGE (24 * 1024 * 1024)   /* і сторінки, і файли, що зберігаємо в Downloads */

static canvas cv;
#define W (cv.w)
#define H (cv.h)
#define VIEW_Y BAR
#define VIEW_H (H - BAR - STATUS)

static const uint32_t C_BG = RGB(250, 248, 244), C_TEXT = RGB(30, 30, 36), C_LINK = RGB(20, 70, 200),
                      C_BAR = RGB(46, 42, 66), C_FIELD = RGB(255, 255, 255),
                      C_ACCENT = RGB(255, 140, 60), C_CODE = RGB(120, 50, 30), C_HEAD = RGB(15, 15, 20),
                      C_SELECT = RGB(255, 214, 170);

/* ---------- маленькі допоміжні ---------- */
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int starts_ci(const char* s, const char* p) { while (*p) if (lower(*s++) != lower(*p++)) return 0; return 1; }
static int is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
static int strstr_ci(const char* p, const char* end, const char* needle) {
    int n = (int)strlen(needle);
    for (; p + n <= end; ++p) if (starts_ci(p, needle)) return 1;
    return 0;
}
static void memmove_k(char* d, const char* s, int n) {   /* області можуть перекриватись (d <= s) */
    for (int i = 0; i < n; ++i) d[i] = s[i];
}
static const char* strstr_k(const char* h, const char* n) {
    int ln = (int)strlen(n);
    for (; *h; ++h) if (!strncmp(h, n, (size_t)ln)) return h;
    return 0;
}
static char* dupn(const char* s, int n) { char* d = (char*)malloc((size_t)n + 1); memcpy(d, s, (size_t)n); d[n] = 0; return d; }

/* ---------- сторінка: слова з оформленням ---------- */
enum { ST_BOLD = 1, ST_LINK = 2, ST_PRE = 4, ST_CODE = 8, ST_H1 = 16, ST_H2 = 32, ST_H3 = 64, ST_ITALIC = 128 };
enum { BR_NONE = 0, BR_LINE = 1, BR_PARA = 2 };

typedef struct {
    int text;          /* зсув у g_text */
    int len;
    int style;
    int link;          /* номер посилання або -1 */
    int brk;           /* розрив перед словом */
    int indent;        /* відступ (списки, цитати) */
    int space_before;  /* між словами в рядку був пробіл */
    int img;           /* номер картинки або -1 */
    int field;         /* номер поля форми або -1 */
    /* після розкладки */
    int x, y, w, h;
} Word;

static Word* g_words = 0;
static int g_nwords = 0, g_capwords = 0;
static char* g_text = 0;
static int g_ntext = 0, g_captext = 0;
static char** g_links = 0;
static int g_nlinks = 0, g_caplinks = 0;
static int g_doc_h = 0, g_scroll = 0;

/* ---------- картинки ---------- */
typedef struct {
    char* url;
    int state;             /* 0 — чекає, 1 — є, 2 — не вдалося */
    int attr_w, attr_h;    /* з атрибутів width/height (0 — немає) */
    zimage img;            /* вже зменшена до ширини вікна (не більше) */
} Img;
static Img* g_imgs = 0;
static int g_nimgs = 0, g_capimgs = 0, g_img_next = 0;
static long g_img_pixels = 0;
#define MAX_IMAGES 80
#define MAX_IMG_PIXELS (12L * 1024 * 1024)    /* разом на сторінку: ~48 МБ */

static void images_clear(void) {
    for (int i = 0; i < g_nimgs; ++i) { free(g_imgs[i].url); zimg_free(&g_imgs[i].img); }
    g_nimgs = g_img_next = 0;
    g_img_pixels = 0;
}

/* ---------- форми ---------- */
enum { F_TEXT, F_PASSWORD, F_HIDDEN, F_SUBMIT, F_CHECK, F_RADIO, F_SELECT };
typedef struct { char label[64]; char value[128]; } Option;
typedef struct {
    int form, type, size, checked;
    char name[64];
    char value[512];          /* UTF-8; для кнопки — підпис */
    char bvalue[128];         /* значення кнопки, що піде у форму */
    Option* opts; int nopts, cur;
} Field;
typedef struct { char action[1024]; int post; } Form;
static Field* g_fields = 0;
static int g_nfields = 0, g_capfields = 0, g_focus = -1;
static Form g_forms[32];
static int g_nforms = 0, g_cur_form = -1;
#define MAX_FIELDS 300

static void fields_clear(void) {
    for (int i = 0; i < g_nfields; ++i) if (g_fields[i].opts) free(g_fields[i].opts);
    g_nfields = 0; g_nforms = 0; g_cur_form = -1; g_focus = -1;
}

static int add_field(int type, const char* name, const char* value) {
    if (g_nfields >= MAX_FIELDS) return -1;
    if (g_nfields == g_capfields) {
        int cap = g_capfields ? g_capfields * 2 : 32;
        Field* n = (Field*)malloc(sizeof(Field) * (size_t)cap);
        if (g_fields) { memcpy(n, g_fields, sizeof(Field) * (size_t)g_nfields); free(g_fields); }
        g_fields = n; g_capfields = cap;
    }
    Field* f = &g_fields[g_nfields];
    memset(f, 0, sizeof *f);
    f->form = g_cur_form; f->type = type; f->size = 20;
    snprintf(f->name, sizeof f->name, "%s", name ? name : "");
    snprintf(f->value, sizeof f->value, "%s", value ? value : "");
    return g_nfields++;
}

static int add_image(const char* url, int aw, int ah) {
    if (g_nimgs >= MAX_IMAGES) return -1;
    if (g_nimgs == g_capimgs) {
        int cap = g_capimgs ? g_capimgs * 2 : 32;
        Img* n = (Img*)malloc(sizeof(Img) * (size_t)cap);
        if (g_imgs) { memcpy(n, g_imgs, sizeof(Img) * (size_t)g_nimgs); free(g_imgs); }
        g_imgs = n; g_capimgs = cap;
    }
    Img* im = &g_imgs[g_nimgs];
    memset(im, 0, sizeof *im);
    im->url = (char*)malloc(strlen(url) + 1);
    strcpy(im->url, url);
    im->attr_w = aw; im->attr_h = ah;
    return g_nimgs++;
}
static char g_title[128] = "";

static void page_clear(void) {
    for (int i = 0; i < g_nlinks; ++i) free(g_links[i]);
    g_nwords = g_ntext = g_nlinks = 0;
    images_clear();
    fields_clear();
    g_scroll = 0;
    g_title[0] = 0;
}

static int add_text(const char* s, int n) {
    if (g_ntext + n + 1 > g_captext) {
        int cap = g_captext ? g_captext * 2 : 65536;
        while (cap < g_ntext + n + 1) cap *= 2;
        char* t = (char*)malloc((size_t)cap);
        if (g_text) { memcpy(t, g_text, (size_t)g_ntext); free(g_text); }
        g_text = t; g_captext = cap;
    }
    memcpy(g_text + g_ntext, s, (size_t)n);
    int at = g_ntext;
    g_ntext += n;
    g_text[g_ntext] = 0;
    return at;
}

static int pending_brk = BR_PARA, pending_space = 0, cur_indent = 0;

static void add_word_img(const char* s, int n, int style, int link, int img) {
    if (n <= 0 && img == -1) return;          /* img == -2 — порожнє слово для поля форми */
    if (img == -2) img = -1;
    if (g_nwords == g_capwords) {
        int cap = g_capwords ? g_capwords * 2 : 4096;
        Word* w = (Word*)malloc(sizeof(Word) * (size_t)cap);
        if (g_words) { memcpy(w, g_words, sizeof(Word) * (size_t)g_nwords); free(g_words); }
        g_words = w; g_capwords = cap;
    }
    Word* w = &g_words[g_nwords++];
    w->text = add_text(s, n);
    w->len = n; w->style = style; w->link = link; w->img = img; w->field = -1;
    w->brk = pending_brk; w->indent = cur_indent; w->space_before = pending_space;
    pending_brk = BR_NONE; pending_space = 0;
}

static void add_word(const char* s, int n, int style, int link) { add_word_img(s, n, style, link, -1); }

static void brk(int kind) { if (kind > pending_brk) pending_brk = kind; pending_space = 0; }

static int add_link(const char* href) {
    if (g_nlinks == g_caplinks) {
        int cap = g_caplinks ? g_caplinks * 2 : 256;
        char** l = (char**)malloc(sizeof(char*) * (size_t)cap);
        if (g_links) { memcpy(l, g_links, sizeof(char*) * (size_t)g_nlinks); free(g_links); }
        g_links = l; g_caplinks = cap;
    }
    g_links[g_nlinks] = dupn(href, (int)strlen(href));
    return g_nlinks++;
}

/* ---------- UTF-8 і сутності HTML -> текст сторінки ----------
 * Текст сторінки зберігаємо в кодовій сторінці Zoria: один байт на літеру (ASCII або 0x80+ —
 * кирилиця, данські літери, лапки, тире; див. tools/font_ext.txt). Так ширина слова = байти * 8. */
static int g_latin1 = 0;   /* сторінка в ISO-8859-1 / windows-1252, а не UTF-8 */

static int decode_utf8(const unsigned char* s, int* cp) {
    if (g_latin1) {
        static const int w1252[32] = {0x20AC, '?', 0x201A, 'f', 0x201E, 0x2026, '+', '+', '^', '%', 'S', 0x2039 * 0 + '<', 0x152 * 0 + 'E',
                                      '?', 'Z', '?', '?', 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, '~', 0x2122,
                                      's', '>', 'e', '?', 'z', 'Y'};
        *cp = (s[0] >= 0x80 && s[0] < 0xA0) ? w1252[s[0] - 0x80] : s[0];
        return 1;
    }
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { *cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); return 2; }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); return 3;
    }
    if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *cp = ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); return 4;
    }
    *cp = '?'; return 1;
}

/* Символ Unicode -> текст: літера зі шрифту Zoria, інакше наближено латиницею. */
static const char* ascii_for(int cp, char* tmp) {
    if ((cp >= 32 && cp < 127) || cp == '\n' || cp == '\t' || cp == '\r' || cp == '\f') { tmp[0] = (char)cp; tmp[1] = 0; return tmp; }
    if (cp < 32) return "";
    if (cp >= 128) {                                  /* є в шрифті Zoria — один байт */
        int code = gfx_code(cp);
        if (code) { tmp[0] = (char)code; tmp[1] = 0; return tmp; }
    }
    switch (cp) {
        case 0xA0: return " ";
        case 0xAD: case 0x200B: case 0x200C: case 0x200D: case 0xFEFF: return "";   /* невидимі */
        case 0x2018: case 0x2019: case 0x201A: case 0x2032: return "'";
        case 0x201C: case 0x201D: case 0x201E: case 0xAB: case 0xBB: case 0x2033: return "\"";
        case 0x2013: case 0x2014: case 0x2212: return "-";
        case 0x2026: return "...";
        case 0x2022: case 0xB7: return "*";
        case 0xA9: return "(c)";
        case 0xAE: return "(R)";
        case 0x2122: return "(TM)";
        case 0x20AC: return "EUR";
        case 0xA3: return "GBP";
        case 0xB0: return "deg";
        case 0xD7: return "x";
        case 0x2192: return "->";
        case 0x2190: return "<-";
    }
    /* Особливі пробіли (тонкий, вузький нерозривний — роздільник тисяч у французькій тощо). */
    if ((cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F || cp == 0x3000) return " ";
    if (cp == 0x2010 || cp == 0x2011 || cp == 0x2012) return "-";
    /* Розширена латиниця (польська, чеська, турецька, балтійські...) — базовою літерою. */
    if (cp >= 0x100 && cp <= 0x17F) {
        static const char* ext = "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiJjJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
        int i = cp - 0x100;
        if (i < (int)strlen(ext)) { tmp[0] = ext[i]; tmp[1] = 0; return tmp; }
    }
    /* Латиниця з діакритикою — без позначок. */
    if (cp >= 0xC0 && cp <= 0xFF) {
        static const char* map = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
        tmp[0] = map[cp - 0xC0]; tmp[1] = 0; return tmp;
    }
    /* Кирилиця, якої немає в шрифті (наприклад, з інших мов), — транслітерацією. */
    if (cp >= 0x410 && cp <= 0x44F) {
        static const char* cyr[] = {"A","B","V","H","D","E","Zh","Z","Y","Y","K","L","M","N","O","P","R","S","T","U","F","Kh","Ts","Ch","Sh","Shch","","Y","","E","Yu","Ya"};
        const int i = (cp - 0x410) % 32;
        const int lowc = cp >= 0x430;
        const char* t = cyr[i];
        int k = 0;
        for (; t[k]; ++k) tmp[k] = lowc ? (char)lower(t[k]) : t[k];
        tmp[k] = 0;
        return tmp;
    }
    switch (cp) {
        case 0x404: return "Ye"; case 0x454: return "ie";
        case 0x406: return "I";  case 0x456: return "i";
        case 0x407: return "Yi"; case 0x457: return "i";
        case 0x490: return "G";  case 0x491: return "g";
        case 0x401: return "Yo"; case 0x451: return "io";
    }
    return "?";
}

static int entity(const char* s, int* cp) {     /* s після '&'; повертає довжину до ';' включно */
    static const struct { const char* n; int cp; } ents[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 0xA0},
        {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026}, {"laquo", 0xAB}, {"raquo", 0xBB},
        {"copy", 0xA9}, {"reg", 0xAE}, {"trade", 0x2122}, {"rsquo", 0x2019}, {"lsquo", 0x2018},
        {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"bull", 0x2022}, {"middot", 0xB7}, {"euro", 0x20AC},
        {"times", 0xD7}, {"rarr", 0x2192}, {"larr", 0x2190}, {"deg", 0xB0},
        {"aelig", 0xE6}, {"AElig", 0xC6}, {"oslash", 0xF8}, {"Oslash", 0xD8}, {"aring", 0xE5}, {"Aring", 0xC5},
        {"eacute", 0xE9}, {"egrave", 0xE8}, {"aacute", 0xE1}, {"agrave", 0xE0}, {"iacute", 0xED}, {"oacute", 0xF3},
        {"uacute", 0xFA}, {"auml", 0xE4}, {"ouml", 0xF6}, {"uuml", 0xFC}, {"Auml", 0xC4}, {"Ouml", 0xD6}, {"Uuml", 0xDC},
        {"szlig", 0xDF}, {"ccedil", 0xE7}, {"ntilde", 0xF1}, {"shy", 0xAD}, {"zwj", 0x200D}, {"zwnj", 0x200C},
    };
    if (s[0] == '#') {
        int v = 0, i = 1, hex = (s[1] == 'x' || s[1] == 'X');
        if (hex) ++i;
        for (; s[i] && s[i] != ';' && i < 10; ++i) {
            int c = lower(s[i]);
            if (hex && c >= 'a' && c <= 'f') v = v * 16 + c - 'a' + 10;
            else if (c >= '0' && c <= '9') v = v * (hex ? 16 : 10) + c - '0';
            else return 0;
        }
        if (s[i] != ';') return 0;
        *cp = v; return i + 1;
    }
    for (unsigned k = 0; k < sizeof ents / sizeof ents[0]; ++k) {
        int n = (int)strlen(ents[k].n);
        if (!strncmp(s, ents[k].n, (size_t)n) && s[n] == ';') { *cp = ents[k].cp; return n + 1; }
    }
    return 0;
}

/* ---------- розбір HTML ---------- */
static char g_url[1024];                 /* адреса поточної сторінки (визначено нижче) */
static void resolve(const char* base, const char* href, char* out, int cap);
static char word_buf[512];
static int word_len = 0;
static int style = 0, cur_link = -1, in_pre = 0, list_depth = 0;

static void flush_word(void) {
    if (word_len) add_word(word_buf, word_len, style, cur_link);
    word_len = 0;
}

static void put_char_text(int cp) {
    char tmp[8];
    const char* a = ascii_for(cp, tmp);
    for (; *a; ++a) {
        char c = *a;
        if (in_pre) {
            if (c == '\n') { flush_word(); brk(BR_LINE); continue; }
            if (c == '\t') { for (int i = 0; i < 4 && word_len < 500; ++i) word_buf[word_len++] = ' '; continue; }
            if (word_len < 500) word_buf[word_len++] = c;
            continue;
        }
        if (is_space(c)) { flush_word(); if (pending_brk == BR_NONE) pending_space = 1; continue; }
        if (word_len < 500) word_buf[word_len++] = c;
    }
}

static int utf8_put(char* out, int cp) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
}

static int entity(const char* s, int* cp);

/* Текст між поточним місцем і закривальним тегом (наприклад, "</button"): без тегів, з одним
 * пробілом між словами, сутності розкодовано. Повертає позицію після закривального тегу. */
static int inner_text(const char* s, int n, int i, const char* endtag, char* out, int cap) {
    int k = 0, sp = 0;
    while (i < n && !starts_ci(s + i, endtag)) {
        char c = s[i];
        if (c == '<') { while (i < n && s[i] != '>') ++i; ++i; sp = 1; continue; }
        if (is_space(c)) { sp = 1; ++i; continue; }
        if (sp && k > 0 && k < cap - 1) out[k++] = ' ';
        sp = 0;
        int cp;
        if (c == '&') { int el = entity(s + i + 1, &cp); if (el) { if (k < cap - 4) k += utf8_put(out + k, cp); i += el + 1; continue; } }
        if (k < cap - 1) out[k++] = c;
        ++i;
    }
    out[k] = 0;
    while (i < n && s[i] != '>') ++i;
    return i < n ? i + 1 : n;
}

/* Рядок UTF-8 (наприклад, значення атрибута) — у текст сторінки, з розкодуванням літер. */
static void put_text_utf8(const char* t) {
    const unsigned char* p = (const unsigned char*)t;
    while (*p) { int cp; p += decode_utf8(p, &cp); put_char_text(cp); }
}

/* Значення атрибута name у тегу (між '<' і '>'). */
static int attr(const char* tag, int tlen, const char* name, char* out, int cap) {
    int nl = (int)strlen(name);
    for (int i = 0; i + nl < tlen; ++i) {
        if ((i == 0 || is_space(tag[i - 1])) && starts_ci(tag + i, name)) {
            int j = i + nl;
            while (j < tlen && is_space(tag[j])) ++j;
            if (j >= tlen || tag[j] != '=') continue;
            ++j;
            while (j < tlen && is_space(tag[j])) ++j;
            char q = 0;
            if (tag[j] == '"' || tag[j] == '\'') q = tag[j++];
            int k = 0;
            while (j < tlen && (q ? tag[j] != q : !is_space(tag[j]) && tag[j] != '>') && k < cap - 1) {
                if (tag[j] == '&') { int cp; int el = entity(tag + j + 1, &cp);
                    if (el && cp > 0 && (cp < 128 || (g_latin1 && cp < 256))) { out[k++] = (char)cp; j += el + 1; continue; }
                    if (el && cp >= 128 && cp < 0x10000 && !g_latin1 && k < cap - 4) { k += utf8_put(out + k, cp); j += el + 1; continue; }
                }
                out[k++] = tag[j++];
            }
            out[k] = 0;
            return 1;
        }
    }
    return 0;
}

static int is_block(const char* n) {
    static const char* blocks[] = {"p", "div", "section", "article", "header", "footer", "nav", "main", "aside",
        "table", "tr", "form", "blockquote", "dl", "dt", "dd", "figure", "figcaption", "center", "address", "fieldset", 0};
    for (int i = 0; blocks[i]; ++i) if (!strcmp(n, blocks[i])) return 1;
    return 0;
}

static void parse_html(const char* s, int n) {
    style = 0; cur_link = -1; in_pre = 0; list_depth = 0; cur_indent = 0; word_len = 0;
    pending_brk = BR_PARA; pending_space = 0;
    int i = 0;
    while (i < n) {
        if (s[i] == '<') {
            if (!strncmp(s + i, "<!--", 4)) {                       /* коментар */
                const char* e = s + i + 4;
                while (e < s + n - 2 && strncmp(e, "-->", 3)) ++e;
                i = (int)(e - s) + 3;
                continue;
            }
            int j = i + 1;
            while (j < n && s[j] != '>') ++j;
            const char* tag = s + i + 1;
            int tlen = j - i - 1;
            i = j + 1;
            int closing = tlen > 0 && tag[0] == '/';
            const char* nm = tag + closing;
            char name[16]; int k = 0;
            while (k < 15 && k < tlen - closing && !is_space(nm[k]) && nm[k] != '/' && nm[k] != '>') { name[k] = (char)lower(nm[k]); ++k; }
            name[k] = 0;
            if (!name[0] || name[0] == '!' || name[0] == '?') continue;
            /* Вміст, який не показуємо. */
            if (!closing && (!strcmp(name, "script") || !strcmp(name, "style") || !strcmp(name, "svg") ||
                             !strcmp(name, "template") || !strcmp(name, "iframe"))) {
                char endtag[24]; snprintf(endtag, sizeof endtag, "</%s", name);
                while (i < n && !starts_ci(s + i, endtag)) ++i;
                while (i < n && s[i] != '>') ++i;
                ++i;
                continue;
            }
            if (!strcmp(name, "title") && !closing) {
                int e = i; while (e < n && !starts_ci(s + e, "</title")) ++e;
                int t = 0;
                for (int p = i; p < e && t < 120; ) {
                    int cp, l = decode_utf8((const unsigned char*)s + p, &cp); p += l;
                    char tmp[8]; const char* a = ascii_for(is_space(cp) ? ' ' : cp, tmp);
                    for (; *a && t < 120; ++a) g_title[t++] = *a;
                }
                g_title[t] = 0;
                i = e;
                continue;
            }
            flush_word();
            if (!strcmp(name, "br")) { brk(BR_LINE); if (pending_brk == BR_LINE && g_nwords == 0) {} continue; }
            if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]) {
                brk(BR_PARA);
                int lvl = name[1] - '0';
                int hs = lvl == 1 ? ST_H1 : lvl == 2 ? ST_H2 : ST_H3;
                if (closing) style &= ~(ST_H1 | ST_H2 | ST_H3 | ST_BOLD); else style |= hs | ST_BOLD;
                continue;
            }
            if (!strcmp(name, "form")) {
                if (closing) g_cur_form = -1;
                else if (g_nforms < 32) {
                    Form* f = &g_forms[g_nforms];
                    char act[1024], m[16] = "";
                    if (!attr(tag, tlen, "action", act, sizeof act) || !act[0]) snprintf(act, sizeof act, "%s", g_url);
                    if (!strncmp(g_url, "about:", 6) || !strncmp(act, "http", 4)) snprintf(f->action, sizeof f->action, "%s", act);
                    else resolve(g_url, act, f->action, sizeof f->action);
                    attr(tag, tlen, "method", m, sizeof m);
                    f->post = starts_ci(m, "post");
                    g_cur_form = g_nforms++;
                }
            }
            if (!strcmp(name, "p") || is_block(name)) { brk(!strcmp(name, "p") || !strcmp(name, "table") || !strcmp(name, "blockquote") ? BR_PARA : BR_LINE);
                if (!strcmp(name, "blockquote")) cur_indent += closing ? -24 : 24;
                if (cur_indent < 0) cur_indent = 0;
                continue; }
            if (!strcmp(name, "ul") || !strcmp(name, "ol")) {
                brk(list_depth ? BR_LINE : BR_PARA);
                list_depth += closing ? -1 : 1;
                if (list_depth < 0) list_depth = 0;
                cur_indent = list_depth * 20;
                continue;
            }
            if (!strcmp(name, "li") && !closing) {
                brk(BR_LINE);
                int saved = style; style = ST_BOLD;
                add_word("*", 1, style, -1);
                style = saved;
                pending_space = 1;
                continue;
            }
            if (!strcmp(name, "td") || !strcmp(name, "th")) { pending_space = 1; continue; }
            if (!strcmp(name, "hr")) { brk(BR_PARA); add_word("----------------------------------------", 40, 0, -1); brk(BR_PARA); continue; }
            if (!strcmp(name, "pre")) { brk(BR_PARA); in_pre = !closing; if (closing) style &= ~ST_PRE; else style |= ST_PRE; continue; }
            if (!strcmp(name, "b") || !strcmp(name, "strong")) { if (closing) style &= ~ST_BOLD; else style |= ST_BOLD; continue; }
            if (!strcmp(name, "i") || !strcmp(name, "em")) { if (closing) style &= ~ST_ITALIC; else style |= ST_ITALIC; continue; }
            if (!strcmp(name, "code") || !strcmp(name, "tt") || !strcmp(name, "kbd")) { if (closing) style &= ~ST_CODE; else style |= ST_CODE; continue; }
            if (!strcmp(name, "a")) {
                if (closing) { cur_link = -1; style &= ~ST_LINK; continue; }
                char href[1024];
                if (attr(tag, tlen, "href", href, sizeof href) && strncmp(href, "javascript:", 11)) {
                    cur_link = add_link(href);
                    style |= ST_LINK;
                }
                continue;
            }
            if (!strcmp(name, "img") && !closing) {
                static char src[65536];            /* data: URI буває довгим */
                char alt[128], v[32];
                if (!attr(tag, tlen, "alt", alt, sizeof alt)) alt[0] = 0;
                if (!attr(tag, tlen, "src", src, sizeof src)) src[0] = 0;
                /* "Ліниві" картинки: справжня адреса в data-src, а в src — заглушка. */
                char lazy[1024];
                if ((!src[0] || !strncmp(src, "data:image/gif", 14) || !strncmp(src, "data:image/svg", 14))
                    && attr(tag, tlen, "data-src", lazy, sizeof lazy) && lazy[0]) snprintf(src, sizeof src, "%s", lazy);
                int aw = 0, ah = 0;
                if (attr(tag, tlen, "width", v, sizeof v) && !strchr(v, '%')) aw = atoi(v);
                if (attr(tag, tlen, "height", v, sizeof v) && !strchr(v, '%')) ah = atoi(v);
                int idx = -1;
                if (src[0] && strncmp(src, "data:image/svg", 14) && !(aw == 1 && ah == 1)) {
                    if (!strncmp(src, "data:", 5) || !strncmp(g_url, "about:", 6)) idx = add_image(src, aw, ah);
                    else { char full[1100]; resolve(g_url, src, full, sizeof full); idx = add_image(full, aw, ah); }
                }
                int saved = style; style |= ST_ITALIC;
                if (alt[0]) {                      /* підпис — одним словом, разом із пробілами */
                    char t[140]; snprintf(t, sizeof t, "[%s]", alt);
                    for (char* q = t; *q; ++q) if (*q == '\n' || *q == '\r' || *q == '\t') *q = ' ';
                    int saved_pre = in_pre; in_pre = 1;
                    put_text_utf8(t);
                    in_pre = saved_pre;
                }
                /* Слово-картинка: поки не завантажилась — показуємо підпис (alt). */
                add_word_img(word_buf, word_len, style, cur_link, idx);
                word_len = 0;
                style = saved;
                continue;
            }
            if ((!strcmp(name, "input") || !strcmp(name, "button") || !strcmp(name, "textarea") || !strcmp(name, "select")) && !closing) {
                char v[512], type[24] = "", nm[64] = "", tmpv[16];
                attr(tag, tlen, "type", type, sizeof type);
                attr(tag, tlen, "name", nm, sizeof nm);
                if (!attr(tag, tlen, "value", v, sizeof v)) v[0] = 0;
                int ft, idx = -1;
                if (!strcmp(name, "button")) {
                    char label[200];
                    i = inner_text(s, n, i, "</button", label, sizeof label);
                    if (starts_ci(type, "reset") || (type[0] && starts_ci(type, "button"))) {   /* для JavaScript — показуємо лише текст */
                        if (label[0]) { add_word("[", 1, style, -1); put_text_utf8(label); flush_word(); add_word("]", 1, style, -1); }
                        continue;
                    }
                    idx = add_field(F_SUBMIT, nm, label[0] ? label : "Submit");
                    if (idx >= 0) snprintf(g_fields[idx].bvalue, sizeof g_fields[idx].bvalue, "%s", v);
                } else if (!strcmp(name, "textarea")) {
                    char text[512];
                    i = inner_text(s, n, i, "</textarea", text, sizeof text);
                    idx = add_field(F_TEXT, nm, text);
                    if (idx >= 0) g_fields[idx].size = 40;
                } else if (!strcmp(name, "select")) {
                    idx = add_field(F_SELECT, nm, "");
                    Field* f = idx >= 0 ? &g_fields[idx] : 0;
                    int e = i;
                    while (e < n && !starts_ci(s + e, "</select")) ++e;
                    /* варіанти <option value=...>текст */
                    int p = i;
                    while (f && p < e) {
                        if (s[p] == '<' && starts_ci(s + p + 1, "option")) {
                            int te = p; while (te < e && s[te] != '>') ++te;
                            const char* otag = s + p + 1; int otlen = te - p - 1;
                            char ov[128], ol[64]; int has_v = attr(otag, otlen, "value", ov, sizeof ov);
                            int sel = 0; for (int q = 0; q + 8 <= otlen; ++q) if (starts_ci(otag + q, "selected")) sel = 1;
                            int le = te + 1; while (le < e && s[le] != '<') ++le;
                            char raw[64]; int rl = le - te - 1; if (rl > 63) rl = 63; if (rl < 0) rl = 0;
                            memcpy(raw, s + te + 1, (size_t)rl); raw[rl] = 0;
                            inner_text(raw, rl, 0, "\x01", ol, sizeof ol);
                            if (!f->opts) f->opts = (Option*)malloc(sizeof(Option) * 64);
                            if (f->nopts < 64) {
                                Option* o = &f->opts[f->nopts];
                                snprintf(o->label, sizeof o->label, "%s", ol);
                                snprintf(o->value, sizeof o->value, "%s", has_v ? ov : ol);
                                if (sel) f->cur = f->nopts;
                                ++f->nopts;
                            }
                            p = te;
                        }
                        ++p;
                    }
                    while (e < n && s[e] != '>') ++e;
                    i = e < n ? e + 1 : n;
                    if (f && !f->nopts) { f->type = F_HIDDEN; }
                } else {
                    if (starts_ci(type, "hidden")) { add_field(F_HIDDEN, nm, v); continue; }
                    if (starts_ci(type, "reset") || starts_ci(type, "file") || starts_ci(type, "image")) continue;
                    if (starts_ci(type, "button")) {                    /* кнопка для JavaScript — лише підпис */
                        if (v[0]) { add_word("[", 1, style, -1); put_text_utf8(v); flush_word(); add_word("]", 1, style, -1); }
                        continue;
                    }
                    ft = starts_ci(type, "submit") ? F_SUBMIT : starts_ci(type, "password") ? F_PASSWORD
                       : starts_ci(type, "checkbox") ? F_CHECK : starts_ci(type, "radio") ? F_RADIO : F_TEXT;
                    if (ft == F_SUBMIT) {
                        idx = add_field(F_SUBMIT, nm, v[0] ? v : "Submit");
                        if (idx >= 0) snprintf(g_fields[idx].bvalue, sizeof g_fields[idx].bvalue, "%s", v);
                    } else if (ft == F_CHECK || ft == F_RADIO) {
                        idx = add_field(ft, nm, v[0] ? v : "on");
                        int checked = 0; for (int q = 0; q + 7 <= tlen; ++q) if (starts_ci(tag + q, "checked")) checked = 1;
                        if (idx >= 0) g_fields[idx].checked = checked;
                    } else {
                        idx = add_field(ft, nm, v);
                        if (idx >= 0 && attr(tag, tlen, "size", tmpv, sizeof tmpv) && atoi(tmpv) > 0) g_fields[idx].size = atoi(tmpv);
                    }
                }
                if (idx >= 0) {
                    pending_space = 1;
                    add_word_img("", 0, 0, -1, -2);
                    g_words[g_nwords - 1].field = idx;
                    pending_space = 1;
                }
                continue;
            }
            continue;
        }
        if (s[i] == '&') {
            int cp, l = entity(s + i + 1, &cp);
            if (l) { put_char_text(cp); i += l + 1; continue; }
        }
        int cp, l = decode_utf8((const unsigned char*)s + i, &cp);
        put_char_text(cp);
        i += l;
    }
    flush_word();
}

static void parse_plain(const char* s, int n) {
    style = ST_PRE; in_pre = 1; cur_link = -1; cur_indent = 0; word_len = 0; pending_brk = BR_PARA;
    for (int i = 0; i < n;) { int cp, l = decode_utf8((const unsigned char*)s + i, &cp); put_char_text(cp); i += l; }
    flush_word();
    in_pre = 0;
}

/* ---------- розкладка і малювання ---------- */
static int word_scale(const Word* w) { return (w->style & (ST_H1 | ST_H2)) ? 2 : 1; }

/* Розмір картинки на сторінці (0 — показуємо як текст-підпис). */
static int img_box(const Word* w, int avail, int* bw, int* bh) {
    if (w->img < 0) return 0;
    const Img* im = &g_imgs[w->img];
    int nw, nh;
    if (im->state == 1) {
        nw = im->img.w; nh = im->img.h;
        if (im->attr_w > 0 && im->attr_h > 0) { nw = im->attr_w; nh = im->attr_h; }
        else if (im->attr_w > 0) { nh = (int)((long)nh * im->attr_w / (nw ? nw : 1)); nw = im->attr_w; }
        else if (im->attr_h > 0) { nw = (int)((long)nw * im->attr_h / (nh ? nh : 1)); nh = im->attr_h; }
    } else if (im->state == 0 && im->attr_w > 0 && im->attr_h > 0) { nw = im->attr_w; nh = im->attr_h; }   /* місце наперед */
    else return 0;
    if (avail < 16) avail = 16;
    if (nw > avail) { nh = (int)((long)nh * avail / nw); nw = avail; }
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    if (nh > 4000) nh = 4000;
    *bw = nw; *bh = nh;
    return 1;
}

static int utf8_chars(const char* t) { int n = 0; for (; *t; ++t) if (((unsigned char)*t & 0xC0) != 0x80) ++n; return n; }

/* ---------- правка тексту в один рядок (адреса і поля форм) ----------
 * cur — місце курсора в байтах (завжди на межі літери), all — виділено весь текст. */
typedef struct { int cur, all, off; } Caret;     /* off — скільки літер сховано ліворуч */

static int step_left(const char* s, int i) { if (i > 0) --i; while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) --i; return i; }
static int step_right(const char* s, int i) { if (s[i]) ++i; while (((unsigned char)s[i] & 0xC0) == 0x80) ++i; return i; }
static int chars_before(const char* s, int i) { int n = 0; for (int k = 0; k < i && s[k]; ++k) if (((unsigned char)s[k] & 0xC0) != 0x80) ++n; return n; }
static int byte_of_char(const char* s, int c) { int i = 0; while (c-- > 0 && s[i]) i = step_right(s, i); return i; }

static void cut(char* s, int from, int to) { int n = (int)strlen(s); memmove_k(s + from, s + to, n - to + 1); }

/* Обробити клавішу. 1 — клавіша наша (текст чи курсор могли змінитись), 0 — не стосується правки. */
static int edit_key(char* s, int cap, Caret* c, int k) {
    const int n = (int)strlen(s);
    if (c->cur > n) c->cur = n;
    const int all = c->all && n > 0;
    switch (k) {
        case KEY_LEFT:  c->cur = all ? 0 : step_left(s, c->cur); c->all = 0; return 1;
        case KEY_RIGHT: c->cur = all ? n : step_right(s, c->cur); c->all = 0; return 1;
        case KEY_HOME:  c->cur = 0; c->all = 0; return 1;
        case KEY_END:   c->cur = n; c->all = 0; return 1;
        case 1:         c->cur = n; c->all = 1; return 1;                      /* Ctrl+A */
        case '\b': case KEY_DEL:
            if (all) { s[0] = 0; c->cur = 0; }
            else if (k == '\b') { int p = step_left(s, c->cur); cut(s, p, c->cur); c->cur = p; }
            else cut(s, c->cur, step_right(s, c->cur));
            c->all = 0;
            return 1;
    }
    if (!KEY_IS_CHAR(k)) return 0;
    if (all) { s[0] = 0; c->cur = 0; }
    c->all = 0;
    char u[4];
    const int l = utf8_put(u, k), len = (int)strlen(s);
    if (len + l >= cap) return 1;
    for (int i = len; i >= c->cur; --i) s[i + l] = s[i];                       /* розсунути */
    memcpy(s + c->cur, u, (size_t)l);
    c->cur += l;
    return 1;
}

/* Прокрутити текст рівно настільки, щоб курсор було видно. */
static void caret_fit(const char* s, Caret* c, int maxc) {
    const int n = utf8_chars(s), at = chars_before(s, c->cur);
    if (c->off > n - maxc) c->off = n - maxc;
    if (at > c->off + maxc) c->off = at - maxc;
    if (at < c->off) c->off = at;
    if (c->off < 0) c->off = 0;
}

static Caret g_fcaret;               /* курсор у полі форми, що у фокусі */

/* Розмір поля форми на сторінці. */
static void field_box(const Field* f, int avail, int* bw, int* bh) {
    int w = 0, h = 20;
    switch (f->type) {
        case F_TEXT: case F_PASSWORD: w = f->size * 8 + 12; if (w < 80) w = 80; if (w > 420) w = 420; break;
        case F_SUBMIT: w = utf8_chars(f->value) * 8 + 18; break;
        case F_CHECK: case F_RADIO: w = 14; h = 16; break;
        case F_SELECT: {
            int m = 4;
            for (int k = 0; k < f->nopts; ++k) { int c = utf8_chars(f->opts[k].label); if (c > m) m = c; }
            w = m * 8 + 30; if (w > 400) w = 400;
            break;
        }
    }
    if (w > avail) w = avail;
    *bw = w; *bh = h;
}

static void layout(void) {
    int x = MARGIN, y = 10, line_h = LINE_H;
    const int right = W - MARGIN - 12;
    for (int i = 0; i < g_nwords; ++i) {
        Word* w = &g_words[i];
        int sc = word_scale(w);
        int ww = w->len * 8 * sc, wh = sc == 2 ? 22 : LINE_H;
        if (w->style & ST_H3) wh = 18;
        int ib = 0, ibw, ibh;
        if (w->img >= 0 && img_box(w, right - MARGIN - w->indent, &ibw, &ibh)) { ww = ibw; wh = ibh + 4; ib = 1; }
        if (w->field >= 0) { field_box(&g_fields[w->field], right - MARGIN - w->indent, &ibw, &ibh); ww = ibw; wh = ibh + 4; ib = 1; }
        if (w->brk) {
            y += line_h + (w->brk == BR_PARA ? 8 : 0);
            x = MARGIN + w->indent;
            line_h = wh;
        } else {
            int gap = w->space_before ? 8 * sc : 0;
            if (x + gap + ww > right && x > MARGIN + w->indent) {   /* не влазить — новий рядок */
                y += line_h; x = MARGIN + w->indent; line_h = wh; gap = 0;
            }
            x += gap;
            if (wh > line_h) line_h = wh;
        }
        /* Дуже довге слово (адреса, <pre>) — обрізаємо по краю. */
        if (!ib && x + ww > right && !(w->style & ST_PRE)) ww = right - x > 8 ? right - x : 8;
        w->x = x; w->y = y; w->w = ww; w->h = wh;
        x += ww;
    }
    g_doc_h = y + line_h + 20;
}

static char g_url[1024] = "about:home";
static char g_edit[1024] = "";
static int g_editing = 0;
static Caret g_ecaret;              /* курсор в адресі */
static char g_status[160] = "";

static int hexdig(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* Текст UTF-8 у прямокутнику: обрізаний справа (або показати кінець, якщо tail). */
static void text_in_box(const char* t, int x, int y, int maxw, uint32_t col, int tail) {
    int maxc = maxw / 8, n = utf8_chars(t);
    const char* p = t;
    if (n > maxc) {
        if (tail) { for (int skip = n - maxc; skip > 0; --skip) gfx_utf8_next(&p); }
    }
    char buf[600]; int k = 0, c = 0;
    while (*p && c < maxc && k < 590) {
        const char* q = p; gfx_utf8_next(&q);
        while (p < q) buf[k++] = *p++;
        ++c;
    }
    buf[k] = 0;
    gfx_text(&cv, x, y, buf, col, 1);
}

/* Адреса по-людськи: %D0%9F... -> літери (лише байти 0x80+, решта як є). parse_url кодує їх назад. */
static void readable_url(const char* u, char* out, int cap) {
    int n = 0;
    for (int i = 0; u[i] && n < cap - 1; ++i) {
        int h1, h2;
        if (u[i] == '%' && (h1 = hexdig(u[i + 1])) >= 8 && (h2 = hexdig(u[i + 2])) >= 0) { out[n++] = (char)(h1 * 16 + h2); i += 2; }
        else out[n++] = u[i];
    }
    out[n] = 0;
}

#define EDIT_X 48                    /* поле адреси */
#define EDIT_CHARS ((W - EDIT_X - 60 - 12) / 8)

static void draw_bar(void) {
    gfx_fill_rect(&cv, 0, 0, W, BAR, C_BAR);
    gfx_fill_rect(&cv, 8, 8, 32, 24, RGB(70, 64, 96));
    gfx_text(&cv, 16, 16, "<", RGB(255, 255, 255), 1);
    gfx_text(&cv, 17, 16, "<", RGB(255, 255, 255), 1);
    int fx = EDIT_X, fw = W - fx - 60;
    gfx_fill_rect(&cv, fx, 8, fw, 24, C_FIELD);
    if (g_editing) gfx_rect(&cv, fx, 8, fw, 24, C_ACCENT);
    const int maxc = EDIT_CHARS;
    if (g_editing) {
        caret_fit(g_edit, &g_ecaret, maxc);
        const int off = g_ecaret.off;
        int vis = utf8_chars(g_edit) - off; if (vis > maxc) vis = maxc;
        if (g_ecaret.all && vis > 0) gfx_fill_rect(&cv, fx + 6, 12, vis * 8, 16, C_SELECT);
        text_in_box(g_edit + byte_of_char(g_edit, off), fx + 6, 16, maxc * 8, C_TEXT, 0);
        gfx_fill_rect(&cv, fx + 6 + (chars_before(g_edit, g_ecaret.cur) - off) * 8 - 1, 13, 2, 14, C_ACCENT);
    } else {
        char dec[1100];
        readable_url(g_url, dec, sizeof dec);
        text_in_box(dec, fx + 6, 16, maxc * 8, C_TEXT, 1);        /* не влазить — показуємо кінець */
    }
    gfx_fill_rect(&cv, W - 52, 8, 44, 24, C_ACCENT);
    gfx_text(&cv, W - 42, 16, "Go", RGB(255, 255, 255), 1);
    gfx_show(&cv, 0, 0, W, BAR);
}

static void draw_status(void) {
    gfx_fill_rect(&cv, 0, H - STATUS, W, STATUS, C_BAR);
    gfx_text8(&cv, 8, H - STATUS + 6, g_status, RGB(200, 195, 225), 1);
    gfx_show(&cv, 0, H - STATUS, W, STATUS);
}

/* Намалювати картинку в прямокутнику dw x dh (найближчий піксель, з прозорістю), лише в межах сторінки. */
static void blit_img(const zimage* im, int x, int y, int dw, int dh) {
    int y0 = y < VIEW_Y ? VIEW_Y : y, y1 = y + dh > VIEW_Y + VIEW_H ? VIEW_Y + VIEW_H : y + dh;
    int x0 = x < 0 ? 0 : x, x1 = x + dw > W - 10 ? W - 10 : x + dw;
    for (int yy = y0; yy < y1; ++yy) {
        const uint32_t* row = im->px + (long)((long)(yy - y) * im->h / dh) * im->w;
        uint32_t* dst = cv.px + (long)yy * W;
        for (int xx = x0; xx < x1; ++xx) {
            uint32_t p = row[(long)(xx - x) * im->w / dw];
            unsigned a = p >> 24;
            if (a == 255) dst[xx] = p & 0xFFFFFF;
            else if (a) {
                uint32_t b = dst[xx];
                unsigned r = (((p >> 16) & 255) * a + ((b >> 16) & 255) * (255 - a)) / 255;
                unsigned g = (((p >> 8) & 255) * a + ((b >> 8) & 255) * (255 - a)) / 255;
                unsigned bl = ((p & 255) * a + (b & 255) * (255 - a)) / 255;
                dst[xx] = (r << 16) | (g << 8) | bl;
            }
        }
    }
}

static void draw_field(const Word* w, int y) {
    const Field* f = &g_fields[w->field];
    const int x = w->x, bw = w->w, bh = w->h - 4, top = y + 2;
    if (top < VIEW_Y || top + bh > VIEW_Y + VIEW_H) return;          /* лише цілком видимі */
    const int focus = w->field == g_focus;
    const uint32_t border = focus ? C_ACCENT : RGB(150, 146, 160);
    switch (f->type) {
        case F_TEXT: case F_PASSWORD: {
            gfx_fill_rect(&cv, x, top, bw, bh, RGB(255, 255, 255));
            gfx_rect(&cv, x, top, bw, bh, border);
            if (focus) gfx_rect(&cv, x + 1, top + 1, bw - 2, bh - 2, border);
            char stars[300];
            const char* t = f->value;
            if (f->type == F_PASSWORD) { int c = utf8_chars(f->value), k; if (c > 299) c = 299; for (k = 0; k < c; ++k) stars[k] = '*'; stars[k] = 0; t = stars; }
            const int maxc = (bw - 14) / 8;
            int at = 0;
            if (focus) {
                caret_fit(f->value, &g_fcaret, maxc);
                at = chars_before(f->value, g_fcaret.cur) - g_fcaret.off;
                int vis = utf8_chars(t) - g_fcaret.off; if (vis > maxc) vis = maxc;
                if (g_fcaret.all && vis > 0) gfx_fill_rect(&cv, x + 5, top + 3, vis * 8, bh - 6, C_SELECT);
                t += byte_of_char(t, g_fcaret.off);
            }
            text_in_box(t, x + 5, top + 6, bw - 14, C_TEXT, 0);
            if (focus) gfx_fill_rect(&cv, x + 4 + at * 8, top + 4, 2, bh - 8, C_ACCENT);
            break;
        }
        case F_SUBMIT:
            gfx_fill_rect(&cv, x, top, bw, bh, RGB(228, 224, 236));
            gfx_rect(&cv, x, top, bw, bh, RGB(130, 124, 150));
            text_in_box(f->value, x + 9, top + 6, bw - 12, C_TEXT, 0);
            break;
        case F_CHECK: case F_RADIO:
            gfx_fill_rect(&cv, x, top, bw, bh, RGB(255, 255, 255));
            gfx_rect(&cv, x, top, bw, bh, border);
            if (f->checked) gfx_fill_rect(&cv, x + 3, top + 3, bw - 6, bh - 6, f->type == F_CHECK ? C_LINK : C_TEXT);
            break;
        case F_SELECT:
            gfx_fill_rect(&cv, x, top, bw, bh, RGB(246, 244, 250));
            gfx_rect(&cv, x, top, bw, bh, border);
            if (f->nopts) text_in_box(f->opts[f->cur].label, x + 5, top + 6, bw - 26, C_TEXT, 0);
            gfx_text(&cv, x + bw - 14, top + 6, "v", C_TEXT, 1);
            break;
    }
}

static void draw_page(void) {
    gfx_fill_rect(&cv, 0, VIEW_Y, W, VIEW_H, C_BG);
    for (int i = 0; i < g_nwords; ++i) {
        Word* w = &g_words[i];
        int y = VIEW_Y + w->y - g_scroll;
        if (y + w->h < VIEW_Y || y >= VIEW_Y + VIEW_H) continue;
        if (w->field >= 0) { draw_field(w, y); continue; }
        if (w->img >= 0) {
            int bw, bh;
            const Img* im = &g_imgs[w->img];
            if (img_box(w, w->w, &bw, &bh) && im->state == 1) {
                blit_img(&im->img, w->x, y + 2, w->w, w->h - 4);
                if (w->link >= 0) {             /* картинка-посилання: тонка рамка знизу */
                    int ly = y + w->h - 2;
                    if (ly >= VIEW_Y && ly < VIEW_Y + VIEW_H) gfx_fill_rect(&cv, w->x, ly, w->w, 1, C_LINK);
                }
                continue;
            }
            if (im->state == 0 && img_box(w, w->w, &bw, &bh)) {   /* ще вантажиться: сіра рамка */
                int top = y + 2 < VIEW_Y ? VIEW_Y : y + 2, bot = y + w->h - 2 > VIEW_Y + VIEW_H ? VIEW_Y + VIEW_H : y + w->h - 2;
                if (bot > top) {
                    gfx_fill_rect(&cv, w->x, top, w->w, bot - top, RGB(232, 229, 222));
                }
                continue;
            }
        }
        int sc = word_scale(w);
        uint32_t col = (w->style & ST_LINK) ? C_LINK : (w->style & ST_CODE) ? C_CODE
                     : (w->style & (ST_H1 | ST_H2 | ST_H3)) ? C_HEAD : C_TEXT;
        char tmp[512];
        int n = w->len, maxc = w->w / (8 * sc);
        if (n > maxc && !(w->style & ST_PRE)) n = maxc;
        if (n > 511) n = 511;
        memcpy(tmp, g_text + w->text, (size_t)n); tmp[n] = 0;
        int ty = y + (w->h - 8 * sc) / 2;
        if (ty < VIEW_Y || ty + 8 * sc > VIEW_Y + VIEW_H) continue;
        gfx_text8(&cv, w->x, ty, tmp, col, sc);
        if (w->style & ST_BOLD) gfx_text8(&cv, w->x + 1, ty, tmp, col, sc);
        if (w->style & ST_LINK) gfx_fill_rect(&cv, w->x, ty + 8 * sc + 1, n * 8 * sc, 1, col);
        /* Пробіл між словами одного посилання теж підкреслюємо. */
        if ((w->style & ST_LINK) && i > 0 && w->space_before && !w->brk && g_words[i - 1].link == w->link)
            gfx_fill_rect(&cv, w->x - 8 * sc, ty + 8 * sc + 1, 8 * sc, 1, col);
    }
    /* Смуга прокрутки. */
    if (g_doc_h > VIEW_H) {
        int th = VIEW_H * VIEW_H / g_doc_h; if (th < 20) th = 20;
        int ty = VIEW_Y + (VIEW_H - th) * g_scroll / (g_doc_h - VIEW_H);
        gfx_fill_rect(&cv, W - 10, VIEW_Y, 10, VIEW_H, RGB(225, 222, 215));
        gfx_fill_rect(&cv, W - 9, ty, 8, th, RGB(160, 155, 175));
    }
    gfx_show(&cv, 0, VIEW_Y, W, VIEW_H);
}

static int g_quiet = 0;            /* під час завантаження картинок рядок стану не чіпаємо */
static void set_status(const char* s) { if (g_quiet) return; snprintf(g_status, sizeof g_status, "%s", s); draw_status(); }

static void scroll_by(int dy) {
    int max = g_doc_h - VIEW_H; if (max < 0) max = 0;
    g_scroll += dy;
    if (g_scroll > max) g_scroll = max;
    if (g_scroll < 0) g_scroll = 0;
    draw_page();
}

/* ---------- адреси ---------- */
typedef struct { char host[256]; int port; char path[1024]; int https; } Url;

static int parse_url(const char* u, Url* out) {
    out->https = 0; out->port = 80;
    if (starts_ci(u, "http://")) u += 7;
    else if (starts_ci(u, "https://")) { u += 8; out->https = 1; out->port = 443; }
    else return 0;
    int i = 0;
    while (*u && *u != '/' && *u != ':' && *u != '?' && *u != '#' && i < 255) out->host[i++] = *u++;
    out->host[i] = 0;
    if (*u == ':') { ++u; out->port = atoi(u); while (*u >= '0' && *u <= '9') ++u; }
    i = 0;
    if (*u != '/') out->path[i++] = '/';
    for (; *u && *u != '#' && i < 1020; ++u) {          /* пробіли й не-ASCII в запиті — лише як %XX */
        const unsigned char c = (unsigned char)*u;
        if (c > 32 && c < 127) { out->path[i++] = (char)c; continue; }
        out->path[i++] = '%'; out->path[i++] = "0123456789ABCDEF"[c >> 4]; out->path[i++] = "0123456789ABCDEF"[c & 15];
    }
    out->path[i] = 0;
    return out->host[0] != 0;
}

/* Посилання відносно поточної сторінки -> повна адреса. */
static void resolve(const char* base, const char* href, char* out, int cap) {
    while (is_space(*href)) ++href;
    if (starts_ci(href, "http://") || starts_ci(href, "https://")) { snprintf(out, (size_t)cap, "%s", href); return; }
    Url b;
    if (!parse_url(base, &b)) { snprintf(out, (size_t)cap, "%s", href); return; }
    const char* scheme = b.https ? "https" : "http";
    char hostport[300];
    if ((b.https && b.port != 443) || (!b.https && b.port != 80)) snprintf(hostport, sizeof hostport, "%s:%d", b.host, b.port);
    else snprintf(hostport, sizeof hostport, "%s", b.host);
    if (href[0] == '/' && href[1] == '/') { snprintf(out, (size_t)cap, "%s:%s", scheme, href); return; }
    if (href[0] == '/') { snprintf(out, (size_t)cap, "%s://%s%s", scheme, hostport, href); return; }
    if (href[0] == '?') {
        char p[1024]; snprintf(p, sizeof p, "%s", b.path);
        char* q = strchr(p, '?'); if (q) *q = 0;
        snprintf(out, (size_t)cap, "%s://%s%s%s", scheme, hostport, p, href); return;
    }
    char dir[1024]; snprintf(dir, sizeof dir, "%s", b.path);
    char* q = strchr(dir, '?'); if (q) *q = 0;
    int L = (int)strlen(dir);
    while (L > 0 && dir[L - 1] != '/') --L;
    dir[L] = 0;
    /* ../ і ./ */
    while (!strncmp(href, "./", 2)) href += 2;
    while (!strncmp(href, "../", 3)) {
        href += 3;
        if (L > 1) { dir[--L] = 0; while (L > 0 && dir[L - 1] != '/') --L; dir[L] = 0; }
    }
    snprintf(out, (size_t)cap, "%s://%s%s%s", scheme, hostport, dir, href);
}

static void url_encode(const char* s, char* out, int cap) {
    const char* hx = "0123456789ABCDEF";
    int k = 0;
    for (; *s && k < cap - 4; ++s) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') out[k++] = (char)c;
        else if (c == ' ') out[k++] = '+';
        else { out[k++] = '%'; out[k++] = hx[c >> 4]; out[k++] = hx[c & 15]; }
    }
    out[k] = 0;
}

/* ---------- HTTP ---------- */
static char* g_resp = 0;
static const char* g_post_body = 0;   /* не NULL — надіслати форму методом POST (лише перший запит) */
static char g_post_len[24] = "";     /* "довжина\r\n" */
static char g_tls_error[160] = "";
static int g_secure = 0;
static int g_insecure_once = 0;    /* користувач натиснув "Open anyway" — один раз без перевірки */
static char g_secure_note[200] = "";
static int g_fallback = 0;        /* сторінку дав FrogFind замість власного HTTPS; g_secure — сторінка прийшла по HTTPS */

static char g_net_error[200] = "";      /* чому http_get повернув -1 */

static int net_fail(const char* why) { snprintf(g_net_error, sizeof g_net_error, "%s", why); set_status(why); return -1; }

/* Завантажити адресу. Повертає довжину тіла; *body — початок тіла в g_resp. */
static int g_cut = 0;                     /* відповідь не вмістилась у MAX_PAGE */
static char g_disp[200];                  /* ім'я файлу з Content-Disposition */
static int http_get(const Url* u, char** body, int* status, char* location, char* ctype) {
    char msg[200];
    snprintf(msg, sizeof msg, "Looking up %s...", u->host); set_status(msg);
    unsigned char ip[4];
    for (const char* h = u->host; *h; ++h)
        if ((unsigned char)*h >= 0x80)
            return net_fail("The site name has non-Latin letters, Zoria cannot open such names yet. Wrong keyboard layout? Alt+Shift switches it.");
    const int dns = net_resolve(u->host, ip);
    if (dns == NET_E_OFFLINE) return net_fail("No network. Connect to Wi-Fi first.");
    if (dns == E_DENIED) return net_fail("Zoria did not allow this program to use the internet.");
    if (dns == NET_E_NOREPLY) return net_fail("The network is up, but the DNS server does not answer. Try again.");
    if (dns != 0) return net_fail("There is no site with this name. Check the address for typos.");
    snprintf(msg, sizeof msg, "Connecting to %s (%d.%d.%d.%d)...", u->host, ip[0], ip[1], ip[2], ip[3]); set_status(msg);
    int s = -1;
    ztls* tls = 0;
    if (u->https) {
        char err[160];
        snprintf(msg, sizeof msg, "Secure connection (TLS 1.3) to %s...", u->host); set_status(msg);
        tls = ztls_open(ip, u->port, u->host, g_insecure_once ? ZTLS_INSECURE : 0, err, sizeof err);
        if (!tls) {
            snprintf(g_tls_error, sizeof g_tls_error, "%s", err);
            if (!strncmp(err, "certificate problem", 19)) return -3;   /* показати попередження */
            return -2;                               /* виклик спробує FrogFind */
        }
        const char* prob = ztls_cert_problem(tls);
        if (prob) snprintf(g_secure_note, sizeof g_secure_note, "NOT SECURE: %s", prob);
        else snprintf(g_secure_note, sizeof g_secure_note, "Secure: %s", ztls_cert_info(tls));
    } else {
        s = tcp_connect(ip, u->port, 10000);
        if (s < 0) return net_fail("The site was found, but its server does not accept the connection.");
    }
    char req[1600 + 4096];
    const int post = g_post_body != 0;
    int rl = snprintf(req, sizeof req,
        "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Zoria/0.31 (web)\r\nAccept: %s\r\n"
        "Accept-Encoding: identity\r\nConnection: close\r\n%s%s\r\n%s", post ? "POST" : "GET", u->path, u->host,
        g_quiet ? "image/png, image/jpeg, image/gif;q=0.9, */*;q=0.1" : "text/html, text/plain;q=0.9, */*;q=0.1",
        post ? "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: " : "",
        post ? g_post_len : "", post ? g_post_body : "");
    if (tls) ztls_write(tls, req, rl); else tcp_send(s, req, rl);
    if (!g_resp) g_resp = (char*)malloc(MAX_PAGE + 1);
    int got = 0;
    long t0 = uptime_ms();
    g_cut = 0; g_disp[0] = 0;
    for (;;) {
        long r = tls ? ztls_read(tls, g_resp + got, MAX_PAGE - got, 15000) : tcp_recv(s, g_resp + got, MAX_PAGE - got, 15000);
        if (r <= 0) break;
        got += (int)r;
        snprintf(msg, sizeof msg, "Receiving%s... %d KB", tls ? " (encrypted)" : "", got / 1024); set_status(msg);
        if (got >= MAX_PAGE) { g_cut = 1; break; }
        if (uptime_ms() - t0 > (g_quiet ? 60000 : 600000)) { g_cut = 1; break; }   /* файл може йти довго */
    }
    if (tls) ztls_close_socket(tls); else tcp_close(s);
    g_resp[got] = 0;
    /* Рядок стану і заголовки. */
    char* hdr_end = 0;
    for (int i = 0; i + 3 < got; ++i) if (!strncmp(g_resp + i, "\r\n\r\n", 4)) { hdr_end = g_resp + i; break; }
    if (!hdr_end || strncmp(g_resp, "HTTP/", 5)) return net_fail("The server sent something that is not HTTP.");
    *status = atoi(strchr(g_resp, ' ') ? strchr(g_resp, ' ') + 1 : "0");
    int chunked = 0;
    location[0] = 0; ctype[0] = 0;
    for (char* p = strchr(g_resp, '\n') + 1; p < hdr_end; ) {
        char* e = p; while (e < hdr_end && *e != '\r') ++e;
        if (starts_ci(p, "location:")) { char* v = p + 9; while (*v == ' ') ++v; int n = (int)(e - v); if (n > 1000) n = 1000; memcpy(location, v, (size_t)n); location[n] = 0; }
        if (starts_ci(p, "content-type:")) { char* v = p + 13; while (*v == ' ') ++v; int n = (int)(e - v); if (n > 100) n = 100; memcpy(ctype, v, (size_t)n); ctype[n] = 0; }
        if (starts_ci(p, "content-disposition:")) {
            const char* f = 0;
            for (const char* q = p; q + 9 <= e; ++q) if (starts_ci(q, "filename=")) { f = q; break; }
            if (f) {
                f += 9; if (*f == '"') ++f;
                int n = 0;
                while (f < e && *f != '"' && *f != ';' && n < 120) g_disp[n++] = *f++;
                g_disp[n] = 0;
            }
        }
        if (starts_ci(p, "transfer-encoding:") && strstr_ci(p, e, "chunked")) chunked = 1;
        p = e + 2;
    }
    char* b = hdr_end + 4;
    int blen = got - (int)(b - g_resp);
    if (chunked) {                                   /* зібрати шматки в одне ціле */
        char* in = b; char* out = b; char* end = b + blen;
        while (in < end) {
            int size = 0;
            while (in < end && *in != '\r') {
                int c = lower(*in);
                if (c >= '0' && c <= '9') size = size * 16 + c - '0';
                else if (c >= 'a' && c <= 'f') size = size * 16 + c - 'a' + 10;
                else break;
                ++in;
            }
            while (in < end && *in != '\n') ++in;
            ++in;
            if (size <= 0 || in + size > end) { if (size > 0) { memmove_k(out, in, (int)(end - in)); out += end - in; } break; }
            memmove_k(out, in, size); out += size; in += size + 2;
        }
        blen = (int)(out - b);
        b[blen] = 0;
    }
    *body = b;
    return blen;
}

/* ---------- завантаження картинок ---------- */
static long base64_decode(const char* s, unsigned char* out, long cap) {
    long n = 0; uint32_t acc = 0; int bits = 0;
    for (; *s && *s != '"' && *s != '\''; ++s) {
        int c = *s, v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else if (c == '=') break;
        else continue;                                   /* пробіли, переноси */
        acc = (acc << 6) | (uint32_t)v; bits += 6;
        if (bits >= 8) { bits -= 8; if (n < cap) out[n++] = (unsigned char)(acc >> bits); }
    }
    return n;
}

static char g_page_status[300] = "";
static void show_message(const char* title, const char* html);

/* Не сторінка (архів, програма, PDF...) — зберегти у /home/Downloads. */
static void save_download(const char* url, const char* body, int n, const char* ctype) {
    char name[128];
    const char* src = g_disp[0] ? g_disp : 0;
    if (!src) {                                   /* остання частина адреси без ?параметрів */
        const char* path = strstr_k(url, "://");
        path = path ? strchr(path + 3, '/') : 0;
        const char* last = path ? path : "";
        for (const char* q = last; *q && *q != '?' && *q != '#'; ++q) if (*q == '/') last = q + 1;
        src = last;
    }
    int k = 0;
    for (const char* q = src; *q && *q != '?' && *q != '#' && k < 100; ++q) {
        char c = *q;
        if (c == '/' || c == '\\' || c == ':' || c == '"' || c == '<' || c == '>' || (unsigned char)c < 32) c = '_';
        name[k++] = c;
    }
    name[k] = 0;
    if (!k || !strcmp(name, ".") || !strcmp(name, "..")) snprintf(name, sizeof name, "download");
    mkdir("/home/Downloads");
    char path[200];
    snprintf(path, sizeof path, "/home/Downloads/%s", name);
    for (int i = 2; i < 100; ++i) {               /* не затирати файл, що вже є */
        unsigned long sz; int dir;
        if (stat_file(path, &sz, &dir) != 0) break;
        const char* dot = 0;
        for (const char* q = name; *q; ++q) if (*q == '.') dot = q;
        if (dot && dot != name) snprintf(path, sizeof path, "/home/Downloads/%.*s (%d)%s", (int)(dot - name), name, i, dot);
        else snprintf(path, sizeof path, "/home/Downloads/%s (%d)", name, i);
    }
    char t[700];
    int fd = open(path, OPEN_WRITE);
    if (fd < 0) {
        snprintf(t, sizeof t, "This is a file (%s), not a web page. Zoria could not save it to %s%s.", ctype, path,
                 fd == E_DENIED ? ": not allowed" : "");
        show_message("Download failed", t);
        set_status("Download failed");
        return;
    }
    long done = 0;
    while (done < n) {
        long w = write(fd, body + done, (size_t)(n - done));
        if (w <= 0) break;
        done += w;
    }
    close(fd);
    if (done < n) {
        snprintf(t, sizeof t, "Only %ld of %d bytes were written to <b>%s</b>. The disk may be full.", done, n, path);
        show_message("Download incomplete", t);
        set_status("Download incomplete");
        return;
    }
    snprintf(t, sizeof t, "Saved <b>%s</b></p><p>%d KB, %s</p><p>%s", path, (n + 1023) / 1024, ctype,
             g_cut ? "Warning: the file was cut off (it is bigger than 24 MB or took longer than 10 minutes)." :
                     "Open it in Files (menu &rarr; Files &rarr; home &rarr; Downloads).");
    show_message(g_cut ? "Download cut off" : "Downloaded", t);
    set_status(g_cut ? "Downloaded only part of the file" : "Download finished");
}
static void layout(void);
static void draw_page(void);

/* Завантажити й розпакувати наступну картинку з черги. */
static void load_next_image(void) {
    Img* im = &g_imgs[g_img_next++];
    char st[120];
    snprintf(st, sizeof st, "Loading pictures %d/%d...", g_img_next, g_nimgs);
    set_status(st);
    const unsigned char* data = 0; long len = 0;
    unsigned char* tmp = 0;
    if (!strncmp(im->url, "data:", 5)) {
        const char* comma = strchr(im->url, ',');
        if (!comma || !strstr_k(im->url, ";base64")) { im->state = 2; return; }
        long cap = (long)strlen(comma) * 3 / 4 + 4;
        tmp = (unsigned char*)malloc((size_t)cap);
        len = base64_decode(comma + 1, tmp, cap);
        data = tmp;
    } else {
        char url[1100];
        snprintf(url, sizeof url, "%s", im->url);
        for (int hop = 0; ; ++hop) {
            Url u;
            if (hop > 4 || !parse_url(url, &u)) { im->state = 2; return; }
            char* body; int status = 0; char location[1024], ctype[128];
            g_quiet = 1;
            int n = http_get(&u, &body, &status, location, ctype);
            g_quiet = 0;
            if (n < 0) { im->state = 2; return; }
            if (status >= 300 && status < 400 && location[0]) {
                char next[1100]; resolve(url, location, next, sizeof next);
                snprintf(url, sizeof url, "%s", next);
                continue;
            }
            if (status != 200) { im->state = 2; return; }
            data = (const unsigned char*)body; len = n;
            break;
        }
    }
    zimage full; char err[100];
    int r = zimg_decode(data, len, &full, err, sizeof err);
    if (tmp) free(tmp);
    if (r != 0) { im->state = 2; return; }
    /* Зберігаємо не більшою, ніж її покажемо: менше пам'яті й швидше малювати. */
    int tw = full.w, th = full.h, avail = W - 2 * MARGIN - 12;
    if (avail > 1200) avail = 1200;
    if (im->attr_w > 0 && im->attr_w < tw) { th = (int)((long)th * im->attr_w / tw); tw = im->attr_w; }
    if (tw > avail) { th = (int)((long)th * avail / tw); tw = avail; }
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    if (g_img_pixels + (long)tw * th > MAX_IMG_PIXELS) { zimg_free(&full); im->state = 2; return; }
    if (tw != full.w || th != full.h) {
        zimage small;
        if (zimg_scale(&full, &small, tw, th) != 0) { zimg_free(&full); im->state = 2; return; }
        zimg_free(&full);
        im->img = small;
    } else im->img = full;
    g_img_pixels += (long)tw * th;
    im->state = 1;
}

/* ---------- навігація ---------- */
static char* g_history[32];
static int g_hist = 0;

static const char* kHome =
    "<title>Zoria web</title><h1>Zoria web</h1>"
    "<p>A simple browser: text, headings, lists and links. No JavaScript, no pictures yet.</p>"
    "<p><b>HTTPS</b> sites open directly with Zoria's own TLS 1.3. Zoria checks each site's certificate "
    "against the Mozilla list of trusted authorities, so the status bar shows <b>Secure</b> only when the site "
    "is really who it says it is. If a site's TLS fails, the page is fetched through <b>FrogFind</b> instead.</p>"
    "<p>Type an address (like example.com) or words to search, then press Enter.</p>"
    "<h3>Try</h3><ul>"
    "<li><a href=\"http://frogfind.com/\">FrogFind</a> - search the web</li>"
    "<li><a href=\"https://html.duckduckgo.com/html/\">DuckDuckGo</a> - search without JavaScript</li>"
    "<li><a href=\"https://uk.wikipedia.org/wiki/%D0%A1%D0%BF%D0%B5%D1%86%D1%96%D0%B0%D0%BB%D1%8C%D0%BD%D0%B0:%D0%9F%D0%BE%D1%88%D1%83%D0%BA\">Wikipedia search</a> (Ukrainian)</li>"
    "<li><a href=\"http://68k.news/\">68k.news</a> - news headlines</li>"
    "<li><a href=\"http://info.cern.ch/hypertext/WWW/TheProject.html\">The first web page</a> (CERN, 1991)</li>"
    "<li><a href=\"http://neverssl.com/\">NeverSSL</a></li>"
    "<li><a href=\"https://en.wikipedia.org/wiki/Operating_system\">Wikipedia: Operating system</a> (own HTTPS)</li>"
    "</ul><p>Keys: arrows and Space scroll, Backspace goes back. Click the address bar to type; there the left and right arrows, Home, End and Delete move and edit, and a second click places the cursor.</p>";

static void show_html(const char* html, int n, int plain) {
    if (html == kHome) g_latin1 = 0;
    page_clear();
    if (plain) parse_plain(html, n); else parse_html(html, n);
    layout();
    draw_bar();
    draw_page();
}

static void show_message(const char* title, const char* text) {
    char html[1200];
    g_latin1 = 0;
    snprintf(html, sizeof html, "<h2>%s</h2><p>%s</p>", title, text);
    show_html(html, (int)strlen(html), 0);
}

/* Набране людиною -> повна адреса. Повертає 1, якщо https:// ми додали самі.
 * Прощаємо зіпсований початок: "http:/x", "http//x", "htp://x". */
static int make_url(const char* t, char* url, int cap) {
    char in[1100];
    while (is_space(*t)) ++t;
    snprintf(in, sizeof in, "%s", t);
    int n = (int)strlen(in);
    while (n > 0 && is_space(in[n - 1])) in[--n] = 0;
    if (starts_ci(in, "http://") || starts_ci(in, "https://")) { snprintf(url, (size_t)cap, "%s", in); return 0; }
    const char* rest = in;
    if (starts_ci(in, "http")) {
        const int s = lower(in[4]) == 's';
        const char* p = in + 4 + s;
        int marks = 0, colon = 0;
        while (*p == ':' || *p == ';' || *p == '/' || *p == '\\') { if (*p == ':') colon = 1; ++marks; ++p; }
        if ((colon || marks >= 2) && *p && !strchr(p, ' ')) { snprintf(url, (size_t)cap, "%s://%s", s ? "https" : "http", p); return 0; }
    }
    const char* sep = strstr_k(in, "://");
    if (sep && sep - in <= 8 && sep[3]) rest = sep + 3;
    if (strchr(rest, '.') && !strchr(rest, ' ')) { snprintf(url, (size_t)cap, "https://%s", rest); return 1; }
    char q[600]; url_encode(in, q, sizeof q);
    snprintf(url, (size_t)cap, "http://frogfind.com/?q=%s", q);                 /* не схоже на сайт — пошук */
    return 0;
}

static void navigate(const char* target, int add_history) {
    g_insecure_once = 0;
    if (starts_ci(target, "insecure:")) { target += 9; g_insecure_once = 1; }   /* "Open anyway" */
    char url[1100];
    if (!strcmp(target, "about:home")) {
        snprintf(g_url, sizeof g_url, "about:home");
        show_html(kHome, (int)strlen(kHome), 0);
        set_status("Ready.");
        if (add_history && g_hist < 32) g_history[g_hist++] = dupn(g_url, (int)strlen(g_url));
        return;
    }
    int guessed = make_url(target, url, sizeof url);

    g_fallback = 0;
    for (int hop = 0; hop < 6; ++hop) {
        Url u;
        if (!parse_url(url, &u)) { show_message("Bad address", url); return; }
        snprintf(g_url, sizeof g_url, "%s", url);
        g_editing = 0;
        draw_bar();
        char* body; int status = 0; char location[1024], ctype[128];
        int n = http_get(&u, &body, &status, location, ctype);
        g_post_body = 0;                      /* після POST переспрямування — уже звичайний GET */
        if (n == -2 && guessed) {
            /* https:// додали ми самі, а сайт його не вміє — пробуємо звичайний http://. */
            char plain_url[1100]; snprintf(plain_url, sizeof plain_url, "http://%s", url + 8);
            snprintf(url, sizeof url, "%s", plain_url);
            guessed = 0;
            continue;
        }
        if (n == -2) {
            /* Власний HTTPS не вдався — просимо FrogFind забрати сторінку. */
            char enc[1100]; url_encode(url, enc, sizeof enc);
            snprintf(url, sizeof url, "http://frogfind.com/read.php?a=%s", enc);
            g_fallback = 1;
            continue;
        }
        if (n == -3) {
            char t[1600], safe[300]; int k = 0;
            for (const char* q = g_tls_error + 21; *q && k < 290; ++q) if (*q != '<' && *q != '>') safe[k++] = *q;
            safe[k] = 0;
            snprintf(t, sizeof t,
                "Zoria could not confirm that this really is <b>%s</b>: %s.</p>"
                "<p>Someone on the network could be pretending to be the site, or the site is set up wrongly. "
                "If the computer's clock is wrong, set it in the clock panel and try again.</p>"
                "<ul><li><a href=\"about:home\">Go back home</a></li>"
                "<li><a href=\"insecure:%s\">Open anyway (not safe: do not type passwords)</a></li></ul><p>",
                u.host, safe, url);
            show_message("Certificate problem", t);
            set_status(g_tls_error);
            if (add_history && g_hist < 32) g_history[g_hist++] = dupn(url, (int)strlen(url));
            return;
        }
        if (n < 0) {
            char t[700], safe[260]; int k = 0;
            for (const char* q = u.host; *q && k < 250; ++q) if (*q != '<' && *q != '>' && *q != '&') safe[k++] = *q;
            safe[k] = 0;
            snprintf(t, sizeof t, "<b>%s</b></p><p>%s</p><p>Click the address bar to fix the address.", safe, g_net_error);
            show_message("Cannot open the page", t);
            set_status(g_net_error);
            /* https:// додавали ми — лишаємо адресу, як її набрали, щоб після виправлення знову спрацював вибір. */
            if (guessed) { snprintf(g_url, sizeof g_url, "%s", url + 8); draw_bar(); }
            g_fallback = 0;
            if (add_history && g_hist < 32) g_history[g_hist++] = dupn(g_url, (int)strlen(g_url));
            return;
        }
        guessed = 0;
        g_secure = u.https;
        if (status >= 300 && status < 400 && location[0]) {
            char next[1100]; resolve(url, location, next, sizeof next);
            snprintf(url, sizeof url, "%s", next);
            continue;
        }
        int plain = ctype[0] && starts_ci(ctype, "text/plain");
        /* Кодування: із заголовка Content-Type або з <meta charset> на початку сторінки. */
        {
            char head[2100]; int hn = n < 2048 ? n : 2048;
            for (int i = 0; i < hn; ++i) head[i] = (char)lower(body[i]);
            head[hn] = 0;
            char ct[128]; int i = 0;
            for (; ctype[i] && i < 127; ++i) ct[i] = (char)lower(ctype[i]);
            ct[i] = 0;
            const char* where = strstr_k(ct, "charset=") ? ct : head;
            const char* cs = strstr_k(where, "charset=");
            g_latin1 = 0;
            if (cs) {
                cs += 8;
                while (*cs == '"' || *cs == '\'' || *cs == ' ') ++cs;
                g_latin1 = !strncmp(cs, "iso-8859", 8) || !strncmp(cs, "windows-125", 11) || !strncmp(cs, "latin", 5);
            }
        }
        if (ctype[0] && !starts_ci(ctype, "text/")) {
            save_download(url, body, n, ctype);
            if (add_history && g_hist < 32) g_history[g_hist++] = dupn(g_url, (int)strlen(g_url));
            return;
        } else {
            show_html(body, n, plain);
        }
        char st[300];
        if (g_fallback) {
            char t[300]; snprintf(t, sizeof t, "Via FrogFind (own HTTPS failed: %s)", g_tls_error);
            set_status(t);
            g_fallback = 0;
            if (add_history && g_hist < 32) g_history[g_hist++] = dupn(g_url, (int)strlen(g_url));
            return;
        }
        if (g_secure && status == 200)
            snprintf(st, sizeof st, "[%s] %s  (%d KB)", g_secure_note, g_title[0] ? g_title : url, n / 1024);
        else if (status != 200) snprintf(st, sizeof st, "HTTP %d  %s", status, g_title);
        else snprintf(st, sizeof st, "%s  (%d KB, %d links)", g_title[0] ? g_title : url, n / 1024, g_nlinks);
        set_status(st);
        snprintf(g_page_status, sizeof g_page_status, "%s", st);
        if (add_history && g_hist < 32) g_history[g_hist++] = dupn(g_url, (int)strlen(g_url));
        return;
    }
    show_message("Too many redirects", url);
}

static void go_back(void) {
    if (g_hist < 2) return;
    free(g_history[--g_hist]);
    char* prev = g_history[g_hist - 1];
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s", prev);
    navigate(tmp, 0);
}

/* ---------- надсилання форми ---------- */
static void navigate(const char* target, int add_history);

static void qs_add(char* q, int cap, const char* name, const char* value) {
    int len = (int)strlen(q);
    if (len) { if (len < cap - 1) q[len++] = '&'; q[len] = 0; }
    char enc[1600];
    url_encode(name, enc, sizeof enc);
    snprintf(q + len, (size_t)(cap - len), "%s=", enc);
    len = (int)strlen(q);
    url_encode(value, enc, sizeof enc);
    snprintf(q + len, (size_t)(cap - len), "%s", enc);
}

static void submit_form(int form, int button) {
    if (form < 0 || form >= g_nforms) { set_status("This field is not inside a form."); return; }
    static char q[4096];
    q[0] = 0;
    for (int i = 0; i < g_nfields; ++i) {
        const Field* f = &g_fields[i];
        if (f->form != form || !f->name[0]) continue;
        switch (f->type) {
            case F_TEXT: case F_PASSWORD: case F_HIDDEN: qs_add(q, sizeof q, f->name, f->value); break;
            case F_CHECK: case F_RADIO: if (f->checked) qs_add(q, sizeof q, f->name, f->value); break;
            case F_SELECT: if (f->nopts) qs_add(q, sizeof q, f->name, f->opts[f->cur].value); break;
            case F_SUBMIT: if (i == button) qs_add(q, sizeof q, f->name, f->bvalue[0] ? f->bvalue : f->value); break;
        }
    }
    const Form* fm = &g_forms[form];
    char url[1100 + 4096];
    if (fm->post) {
        snprintf(url, sizeof url, "%s", fm->action);
        snprintf(g_post_len, sizeof g_post_len, "%d\r\n", (int)strlen(q));
        g_post_body = q;
        navigate(url, 1);
        g_post_body = 0;
    } else {
        snprintf(url, sizeof url, "%s", fm->action);
        char* hash = strchr(url, '#'); if (hash) *hash = 0;
        char* qm = strchr(url, '?'); if (qm) *qm = 0;             /* GET замінює попередній запит */
        int l = (int)strlen(url);
        snprintf(url + l, sizeof url - (size_t)l, "?%s", q);
        navigate(url, 1);
    }
}

/* Перше поле після from (для Tab), -1 — немає. */
static int next_text_field(int from) {
    if (g_nfields <= 0) return -1;
    for (int k = 1; k <= g_nfields; ++k) {
        int i = (from + k) % g_nfields;
        if (g_fields[i].type == F_TEXT || g_fields[i].type == F_PASSWORD) {
            for (int w = 0; w < g_nwords; ++w) if (g_words[w].field == i) return i;   /* лише видимі */
        }
    }
    return -1;
}

static void click_page(int x, int y) {
    int dy = y - VIEW_Y + g_scroll;
    /* Поля форм */
    for (int i = 0; i < g_nwords; ++i) {
        Word* w = &g_words[i];
        if (w->field < 0) continue;
        if (!(x >= w->x && x < w->x + w->w && dy >= w->y && dy < w->y + w->h)) continue;
        Field* f = &g_fields[w->field];
        switch (f->type) {
            case F_TEXT: case F_PASSWORD:
                if (g_focus != w->field) { g_focus = w->field; g_fcaret.off = 0; }
                g_fcaret.all = 0;
                g_fcaret.cur = byte_of_char(f->value, g_fcaret.off + (x - w->x - 1) / 8);
                break;
            case F_SUBMIT: g_focus = -1; submit_form(f->form, w->field); return;
            case F_CHECK: f->checked = !f->checked; break;
            case F_RADIO:
                for (int k = 0; k < g_nfields; ++k)
                    if (g_fields[k].type == F_RADIO && g_fields[k].form == f->form && !strcmp(g_fields[k].name, f->name)) g_fields[k].checked = 0;
                f->checked = 1;
                break;
            case F_SELECT: if (f->nopts) f->cur = (f->cur + 1) % f->nopts; break;
        }
        draw_page();
        return;
    }
    if (g_focus >= 0) { g_focus = -1; draw_page(); }
    for (int i = 0; i < g_nwords; ++i) {
        Word* w = &g_words[i];
        if (w->link < 0) continue;
        if (x >= w->x - 4 && x < w->x + w->w + 4 && dy >= w->y && dy < w->y + w->h + 2) {
            char next[1100];
            const char* href = g_links[w->link];
            if (href[0] == '#') return;
            if (starts_ci(href, "mailto:")) { set_status("E-mail links are not supported."); return; }
            if (!strncmp(g_url, "about:", 6) || starts_ci(href, "insecure:") || starts_ci(href, "about:"))
                snprintf(next, sizeof next, "%s", href);
            else resolve(g_url, href, next, sizeof next);
            navigate(next, 1);
            return;
        }
    }
}

static void hover(int x, int y) {
    static int last = -2;
    int dy = y - VIEW_Y + g_scroll, found = -1;
    if (y >= VIEW_Y && y < VIEW_Y + VIEW_H)
        for (int i = 0; i < g_nwords; ++i) {
            Word* w = &g_words[i];
            if (w->link >= 0 && x >= w->x && x < w->x + w->w && dy >= w->y && dy < w->y + w->h) { found = w->link; break; }
        }
    if (found == last) return;
    last = found;
    if (found >= 0) { char t[160]; snprintf(t, sizeof t, "%s", g_links[found]); set_status(t); }
}

int main(int argc, char** argv) {
    if (gfx_open(&cv, "Web", 860, 520) != 0) { printf("web: cannot open a window\n"); return 1; }
    win_resizable(420, 240);
    navigate(argc > 1 ? argv[1] : "about:home", 1);
    struct zevent ev;
    for (;;) {
        /* Поки на сторінці є незавантажені картинки — беремо їх по одній, коли немає подій. */
        if (g_img_next < g_nimgs) {
            if (win_event(&ev, 0) == 0) {
                load_next_image();
                if (g_imgs[g_img_next - 1].state == 1) { layout(); scroll_by(0); }
                if (g_img_next >= g_nimgs) set_status(g_page_status);
                continue;
            }
        } else win_event(&ev, -1);
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_RESIZE) {
            if (gfx_resize(&cv, ev.x, ev.y) == 0) {
                layout();
                scroll_by(0);
                draw_bar();
                draw_status();
            }
            continue;
        }
        if (ev.type == EV_MOUSE_MOVE) { hover(ev.x, ev.y); continue; }
        if (ev.type == EV_WHEEL) { scroll_by(-ev.key * LINE_H * 3); continue; }   /* колесо: >0 — вгору */
        if (ev.type == EV_MOUSE_DOWN) {
            if (ev.y < BAR) {
                if (ev.x < 44) { go_back(); continue; }
                if (ev.x >= W - 52) { if (g_editing && g_edit[0]) { g_editing = 0; navigate(g_edit, 1); } else navigate(g_url, 0); continue; }
                if (g_editing) {                                      /* уже редагуємо — поставити курсор */
                    int c = g_ecaret.off + (ev.x - EDIT_X - 2) / 8;
                    g_ecaret.all = 0;
                    g_ecaret.cur = byte_of_char(g_edit, c < 0 ? 0 : c);
                } else {                                              /* перший клік — виділити всю адресу */
                    g_editing = 1;
                    if (!strncmp(g_url, "about:", 6)) g_edit[0] = 0;
                    else readable_url(g_url, g_edit, sizeof g_edit);
                    g_ecaret.cur = (int)strlen(g_edit); g_ecaret.all = 1; g_ecaret.off = 0;
                }
                draw_bar();
                continue;
            }
            if (g_editing) { g_editing = 0; draw_bar(); }
            if (ev.x >= W - 12 && ev.y < H - STATUS) { scroll_by(ev.y < VIEW_Y + VIEW_H / 2 ? -(VIEW_H - 40) : VIEW_H - 40); continue; }
            if (ev.y < H - STATUS) click_page(ev.x, ev.y);
            continue;
        }
        if (ev.type != EV_KEY) continue;
        int k = ev.key;
        if (g_editing) {
            if (k == '\n') { g_editing = 0; if (g_edit[0]) navigate(g_edit, 1); else draw_bar(); }
            else if (k == 27) { g_editing = 0; draw_bar(); }
            else if (edit_key(g_edit, sizeof g_edit - 1, &g_ecaret, k)) draw_bar();
            continue;
        }
        if (g_focus >= 0 && g_focus < g_nfields) {               /* набір у полі форми */
            Field* f = &g_fields[g_focus];
            if (k == '\n') { int fm = f->form; g_focus = -1; submit_form(fm, -1); continue; }
            if (k == 27) { g_focus = -1; draw_page(); continue; }
            if (k == '\t') {
                g_focus = next_text_field(g_focus);
                if (g_focus >= 0) { g_fcaret.cur = (int)strlen(g_fields[g_focus].value); g_fcaret.all = 1; g_fcaret.off = 0; }
                draw_page();
                continue;
            }
            if (edit_key(f->value, sizeof f->value, &g_fcaret, k)) { draw_page(); continue; }
        }
        if (k == KEY_DOWN) scroll_by(LINE_H * 3);
        else if (k == KEY_UP) scroll_by(-LINE_H * 3);
        else if (k == ' ' || k == KEY_PGDN) scroll_by(VIEW_H - 40);
        else if (k == KEY_PGUP) scroll_by(-(VIEW_H - 40));
        else if (k == KEY_HOME) scroll_by(-g_scroll);
        else if (k == KEY_END) scroll_by(g_doc_h);
        else if (k == '\b') go_back();
        else if (k == 27) break;
    }
    win_close();
    return 0;
}
