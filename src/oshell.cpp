// Об'єктна оболонка Zoria: команди передають одна одній ТАБЛИЦІ (рядки з полями), а не текст.
// Як у PowerShell чи Nushell, але маленька:
//     ls /home | where size > 1MB | sort -size | first 5
//     ps | where cpu > 0 | select name,cpu
//     nets | where secured = no
// Джерела: ls [тека], ps, nets, mounts. Перетворення: where, sort, first, last, select, count, save.
// Без "|" команди ls/ps працюють як раніше (звичайний текст).
#include "oshell.hpp"
#include "console.hpp"
#include "vfs.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "wifi.hpp"
#include "lock.hpp"

namespace oshell {

namespace {

const Color kText{220, 220, 220}, kAccent{120, 220, 255}, kErr{255, 140, 120}, kDim{140, 140, 170};

// ---------- маленькі рядкові помічники ----------
int slen(const char* s) { int n = 0; while (s[n]) ++n; return n; }
int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
bool ieq(const char* a, const char* b) { while (*a && lower(*a) == lower(*b)) { ++a; ++b; } return !*a && !*b; }
void scopy(char* d, const char* s, int cap) { int i = 0; for (; s[i] && i < cap - 1; ++i) d[i] = s[i]; d[i] = 0; }
bool icontains(const char* h, const char* n) {
    const int ln = slen(n);
    if (!ln) return true;
    for (; *h; ++h) { int k = 0; while (k < ln && lower(h[k]) == lower(n[k])) ++k; if (k == ln) return true; }
    return false;
}

// ---------- таблиця ----------
enum Kind : uint8_t { Text, Num, Size };
constexpr int kMaxCols = 8, kMaxRows = 1024, kTextLen = 48;
struct Col { char name[16]; Kind kind; };
struct Cell { int64_t n; char s[kTextLen]; };
struct Row { Cell c[kMaxCols]; };
struct Table {
    Col cols[kMaxCols];
    int ncols = 0;
    Row* rows = nullptr;
    int nrows = 0;
    bool truncated = false;
};

void add_col(Table& t, const char* name, Kind k) { if (t.ncols < kMaxCols) { scopy(t.cols[t.ncols].name, name, 16); t.cols[t.ncols].kind = k; ++t.ncols; } }
Row* add_row(Table& t) {
    if (t.nrows >= kMaxRows) { t.truncated = true; return nullptr; }
    Row* r = &t.rows[t.nrows++];
    for (int i = 0; i < kMaxCols; ++i) { r->c[i].n = 0; r->c[i].s[0] = 0; }
    return r;
}
int find_col(const Table& t, const char* name) {
    for (int i = 0; i < t.ncols; ++i) if (ieq(t.cols[i].name, name)) return i;
    return -1;
}

// Розмір по-людськи: 1536 -> "1.5 KB".
void fmt_size(int64_t v, char* out) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int u = 0;
    int64_t whole = v, frac = 0;
    while (whole >= 1024 && u < 4) { frac = (whole % 1024) * 10 / 1024; whole /= 1024; ++u; }
    char tmp[24]; int n = 0;
    int64_t w = whole;
    do { tmp[n++] = char('0' + w % 10); w /= 10; } while (w);
    int k = 0;
    while (n) out[k++] = tmp[--n];
    if (u > 0 && whole < 10) { out[k++] = '.'; out[k++] = char('0' + frac); }
    out[k++] = ' ';
    for (const char* s = units[u]; *s; ++s) out[k++] = *s;
    out[k] = 0;
}
void fmt_num(int64_t v, char* out) {
    char tmp[24]; int n = 0; bool neg = v < 0;
    uint64_t u = neg ? uint64_t(-v) : uint64_t(v);
    do { tmp[n++] = char('0' + u % 10); u /= 10; } while (u);
    int k = 0;
    if (neg) out[k++] = '-';
    while (n) out[k++] = tmp[--n];
    out[k] = 0;
}
void fmt_cell(const Table& t, const Row& r, int c, char* out) {
    if (t.cols[c].kind == Text) scopy(out, r.c[c].s, kTextLen);
    else if (t.cols[c].kind == Size) { if (r.c[c].n < 0) out[0] = 0; else fmt_size(r.c[c].n, out); }
    else fmt_num(r.c[c].n, out);
}

// Скільки символів на екрані (UTF-8: літера — кілька байтів).
int chars(const char* s) { int n = 0; for (; *s; ++s) if ((uint8_t(*s) & 0xC0) != 0x80) ++n; return n; }

// Число з розміром: "10", "1.5MB", "200k", "3G".
bool parse_number(const char* s, int64_t& out) {
    bool neg = false;
    if (*s == '-') { neg = true; ++s; }
    if (!(*s >= '0' && *s <= '9')) return false;
    int64_t whole = 0, frac = 0, fdiv = 1;
    while (*s >= '0' && *s <= '9') whole = whole * 10 + (*s++ - '0');
    if (*s == '.') { ++s; while (*s >= '0' && *s <= '9') { if (fdiv < 1000) { frac = frac * 10 + (*s - '0'); fdiv *= 10; } ++s; } }
    int64_t mul = 1;
    switch (lower(*s)) {
        case 'k': mul = 1024; break;
        case 'm': mul = 1024 * 1024; break;
        case 'g': mul = 1024ll * 1024 * 1024; break;
        case 't': mul = 1024ll * 1024 * 1024 * 1024; break;
        case 0: break;
        default: if (lower(*s) != 'b') return false;
    }
    if (*s) { ++s; if (lower(*s) == 'b') ++s; }
    if (*s) return false;
    out = whole * mul + frac * mul / fdiv;
    if (neg) out = -out;
    return true;
}

// ---------- джерела ----------
char g_cwd[vfs::kMaxPath];

bool src_ls(Table& t, const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, *arg ? arg : ".", path);
    add_col(t, "name", Text); add_col(t, "type", Text); add_col(t, "size", Size);
    struct Ctx { Table* t; } ctx{&t};
    const bool ok = vfs::list(path, [](const vfs::Entry& e, void* c) {
        Table& tt = *static_cast<Ctx*>(c)->t;
        Row* r = add_row(tt);
        if (!r) return;
        scopy(r->c[0].s, e.name, kTextLen);
        scopy(r->c[1].s, e.is_dir ? "dir" : "file", kTextLen);
        r->c[2].n = e.is_dir ? -1 : int64_t(e.size);          // у теки розміру немає (-1 — порожньо)
    }, &ctx);
    if (!ok) { console.set_color(kErr); console.print("ls: cannot open ").print(path).print("\n"); console.set_color(kText); }
    return ok;
}

bool src_ps(Table& t) {
    add_col(t, "id", Num); add_col(t, "name", Text); add_col(t, "state", Text); add_col(t, "cpu", Num); add_col(t, "time", Num); add_col(t, "kind", Text);
    IrqGuard g;
    for (int i = 0; i < sched::count(); ++i) {
        const sched::Thread* th = sched::at(i);
        Row* r = add_row(t);
        if (!r) break;
        r->c[0].n = th->id;
        scopy(r->c[1].s, th->name, kTextLen);
        const char* st = th->state == sched::State::Running ? "running" : th->state == sched::State::Ready ? "ready"
                       : th->state == sched::State::Sleeping ? "sleeping" : "dead";
        scopy(r->c[2].s, st, kTextLen);
        r->c[3].n = int64_t(th->ticks_last_window * 100 / timer::kHz);
        r->c[4].n = int64_t(th->ticks_used / timer::kHz);
        scopy(r->c[5].s, th->critical ? "system" : "", kTextLen);   // системний потік не можна зупинити
    }
    return true;
}

bool src_nets(Table& t) {
    add_col(t, "name", Text); add_col(t, "signal", Num); add_col(t, "channel", Num); add_col(t, "secured", Text); add_col(t, "saved", Text);
    static wifi::Network nets[32];
    const int n = wifi::networks(nets, 32);
    for (int i = 0; i < n; ++i) {
        Row* r = add_row(t);
        if (!r) break;
        scopy(r->c[0].s, nets[i].ssid[0] ? nets[i].ssid : "(hidden)", kTextLen);
        int q = (nets[i].rssi + 95) * 100 / 65;           // -95 дБм -> 0%, -30 дБм -> 100%
        r->c[1].n = q < 0 ? 0 : q > 100 ? 100 : q;
        r->c[2].n = nets[i].channel;
        scopy(r->c[3].s, nets[i].secured ? "yes" : "no", kTextLen);
        scopy(r->c[4].s, wifi::is_saved(nets[i].ssid) ? "yes" : "no", kTextLen);
    }
    return true;
}

bool src_mounts(Table& t) {
    add_col(t, "name", Text); add_col(t, "writable", Text);
    for (int i = 0; i < vfs::mount_count(); ++i) {
        Row* r = add_row(t);
        if (!r) break;
        char path[40] = "/";
        scopy(path + 1, vfs::mount_name(i), 39);
        scopy(r->c[0].s, path, kTextLen);
        scopy(r->c[1].s, vfs::writable(path) ? "yes" : "no", kTextLen);
    }
    return true;
}

// ---------- перетворення ----------
void error(const char* a, const char* b = "", const char* c = "") {
    console.set_color(kErr);
    console.print(a).print(b).print(c).print("\n");
    console.set_color(kText);
}
void bad_column(const Table& t, const char* name) {
    console.set_color(kErr);
    console.print("no column '").print(name).print("' (columns: ");
    for (int i = 0; i < t.ncols; ++i) console.print(t.cols[i].name).print(i + 1 < t.ncols ? ", " : "");
    console.print(")\n");
    console.set_color(kText);
}

// Розбити аргументи на слова (до 8).
int words(char* s, char* w[8]) {
    int n = 0;
    while (*s && n < 8) {
        while (*s == ' ') *s++ = 0;
        if (!*s) break;
        w[n++] = s;
        while (*s && *s != ' ') ++s;
    }
    return n;
}

bool op_where(Table& t, char* arg) {
    // where COL OP VALUE; OP: = != < > <= >= ~ (містить)
    char* w[8];
    int n = words(arg, w);
    if (n == 1) {                                          // where size>1MB — без пробілів
        char* p = w[0];
        while (*p && *p != '=' && *p != '!' && *p != '<' && *p != '>' && *p != '~') ++p;
        static char opbuf[3];
        if (*p) {
            int k = 0; opbuf[0] = opbuf[1] = opbuf[2] = 0;
            while ((*p == '=' || *p == '!' || *p == '<' || *p == '>' || *p == '~') && k < 2) { opbuf[k++] = *p; *p++ = 0; }
            w[1] = opbuf; w[2] = p; n = 3;
        }
    }
    if (n < 3) { error("usage: where COLUMN OP VALUE   (OP: = != < > <= >= ~)"); return false; }
    const int c = find_col(t, w[0]);
    if (c < 0) { bad_column(t, w[0]); return false; }
    const char* op = w[1];
    // значення може складатися з кількох слів (назви мереж)
    static char value[96]; value[0] = 0;
    for (int i = 2; i < n; ++i) { int l = slen(value); if (i > 2 && l < 94) value[l++] = ' '; scopy(value + l, w[i], 96 - l); }
    int64_t num = 0;
    const bool numeric = t.cols[c].kind != Text;
    if (numeric && !parse_number(value, num)) { error("not a number: ", value, "  (sizes: 500KB, 1.5MB, 2GB)"); return false; }
    int kept = 0;
    for (int i = 0; i < t.nrows; ++i) {
        const Cell& cell = t.rows[i].c[c];
        bool ok;
        if (numeric) {
            const int64_t v = cell.n;
            if (!slen(op) || ieq(op, "=") || ieq(op, "==")) ok = v == num;
            else if (ieq(op, "!=")) ok = v != num;
            else if (ieq(op, "<")) ok = v < num;
            else if (ieq(op, ">")) ok = v > num;
            else if (ieq(op, "<=")) ok = v <= num;
            else if (ieq(op, ">=")) ok = v >= num;
            else { error("unknown operator: ", op); return false; }
        } else {
            if (ieq(op, "=") || ieq(op, "==")) ok = ieq(cell.s, value);
            else if (ieq(op, "!=")) ok = !ieq(cell.s, value);
            else if (ieq(op, "~")) ok = icontains(cell.s, value);
            else if (ieq(op, "!~")) ok = !icontains(cell.s, value);
            else { error("for text use = != ~ (contains)"); return false; }
        }
        if (ok) t.rows[kept++] = t.rows[i];
    }
    t.nrows = kept;
    return true;
}

int cmp_rows(const Table& t, const Row& a, const Row& b, int c) {
    if (t.cols[c].kind == Text) {
        const char* x = a.c[c].s; const char* y = b.c[c].s;
        while (*x && lower(*x) == lower(*y)) { ++x; ++y; }
        return lower(uint8_t(*x)) - lower(uint8_t(*y));
    }
    return a.c[c].n < b.c[c].n ? -1 : a.c[c].n > b.c[c].n ? 1 : 0;
}

bool op_sort(Table& t, char* arg) {
    char* w[8];
    const int n = words(arg, w);
    if (n < 1) { error("usage: sort COLUMN [desc]   or: sort -COLUMN"); return false; }
    bool desc = n > 1 && ieq(w[1], "desc");
    char* name = w[0];
    if (*name == '-') { desc = true; ++name; }
    const int c = find_col(t, name);
    if (c < 0) { bad_column(t, name); return false; }
    // сортування вставками (стабільне; рядків небагато)
    static Row tmp;
    for (int i = 1; i < t.nrows; ++i) {
        tmp = t.rows[i];
        int j = i - 1;
        while (j >= 0 && (desc ? cmp_rows(t, t.rows[j], tmp, c) < 0 : cmp_rows(t, t.rows[j], tmp, c) > 0)) { t.rows[j + 1] = t.rows[j]; --j; }
        t.rows[j + 1] = tmp;
    }
    return true;
}

bool op_first(Table& t, char* arg, bool last) {
    int64_t n = 10;
    while (*arg == ' ') ++arg;
    if (*arg && (!parse_number(arg, n) || n < 0)) { error("usage: first N / last N"); return false; }
    if (n < t.nrows) {
        if (last) for (int i = 0; i < n; ++i) t.rows[i] = t.rows[t.nrows - n + i];
        t.nrows = int(n);
    }
    return true;
}

bool op_select(Table& t, char* arg) {
    // select name,size  або  select name size
    for (char* p = arg; *p; ++p) if (*p == ',') *p = ' ';
    char* w[8];
    const int n = words(arg, w);
    if (!n) { error("usage: select COLUMN,COLUMN,..."); return false; }
    int idx[kMaxCols];
    for (int i = 0; i < n; ++i) { idx[i] = find_col(t, w[i]); if (idx[i] < 0) { bad_column(t, w[i]); return false; } }
    Col cols[kMaxCols];
    for (int i = 0; i < n; ++i) cols[i] = t.cols[idx[i]];
    for (int r = 0; r < t.nrows; ++r) {
        Row old = t.rows[r];
        for (int i = 0; i < n; ++i) t.rows[r].c[i] = old.c[idx[i]];
    }
    for (int i = 0; i < n; ++i) t.cols[i] = cols[i];
    t.ncols = n;
    return true;
}

void op_count(Table& t) {
    const int n = t.nrows;
    t.ncols = 0;
    add_col(t, "count", Num);
    t.nrows = 1;
    t.rows[0].c[0].n = n;
}

// save FILE — таблиця у файл CSV (кома між полями).
bool op_save(const Table& t, char* arg) {
    while (*arg == ' ') ++arg;
    if (!*arg) { error("usage: save FILE.csv"); return false; }
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    if (!vfs::create(path)) { error("cannot write ", path); return false; }
    vfs::truncate(path);
    static char line[512];
    uint64_t at = 0;
    auto put_line = [&]() { const int l = slen(line); vfs::write(path, at, line, uint64_t(l)); at += uint64_t(l); };
    line[0] = 0;
    for (int c = 0; c < t.ncols; ++c) { int l = slen(line); scopy(line + l, t.cols[c].name, 500 - l); l = slen(line); line[l] = c + 1 < t.ncols ? ',' : '\n'; line[l + 1] = 0; }
    put_line();
    for (int r = 0; r < t.nrows; ++r) {
        line[0] = 0;
        for (int c = 0; c < t.ncols; ++c) {
            char v[kTextLen + 4];
            if (t.cols[c].kind == Text) scopy(v, t.rows[r].c[c].s, kTextLen); else fmt_num(t.rows[r].c[c].n, v);
            for (char* q = v; *q; ++q) if (*q == ',') *q = ';';
            int l = slen(line); scopy(line + l, v, 500 - l); l = slen(line);
            line[l] = c + 1 < t.ncols ? ',' : '\n'; line[l + 1] = 0;
        }
        put_line();
    }
    console.print("Saved ").print(path).print("\n");
    return true;
}

// ---------- показ ----------
void show(const Table& t) {
    if (!t.nrows) { console.set_color(kDim); console.print("(nothing)\n"); console.set_color(kText); return; }
    const int screen = int(console.columns());
    int width[kMaxCols];
    char buf[kTextLen + 8];
    for (int c = 0; c < t.ncols; ++c) {
        width[c] = chars(t.cols[c].name);
        for (int r = 0; r < t.nrows; ++r) { fmt_cell(t, t.rows[r], c, buf); const int w = chars(buf); if (w > width[c]) width[c] = w; }
    }
    // Не влазить — спершу тісніші проміжки, потім звужуємо найширший текстовий стовпець.
    int gap = 2;
    {
        int total = 1;
        for (int c = 0; c < t.ncols; ++c) total += width[c] + 2;
        if (total >= screen && screen > 0) gap = 1;
    }
    for (;;) {
        int total = 1;                                       // відступ зліва
        for (int c = 0; c < t.ncols; ++c) total += width[c] + gap;
        if (total < screen || screen <= 0) break;            // "<": рядок на всю ширину перенісся б
        int widest = -1;
        for (int c = 0; c < t.ncols; ++c) if (t.cols[c].kind == Text && (widest < 0 || width[c] > width[widest])) widest = c;
        if (widest < 0 || width[widest] <= 6) break;
        --width[widest];
    }
    auto cell_out = [&](const char* s, int w, bool right) {
        const int n = chars(s);
        if (right) for (int i = n; i < w; ++i) console.print(' ');
        int shown = 0;
        const bool cut = n > w;
        for (const char* p = s; *p; ++p) {
            if ((uint8_t(*p) & 0xC0) != 0x80) {
                if (shown == w) break;
                if (cut && shown == w - 1) { console.print('~'); ++shown; break; }   // обрізано
                ++shown;
            }
            console.print(*p);
        }
        if (!right) for (int i = shown; i < w; ++i) console.print(' ');
        for (int i = 0; i < gap; ++i) console.print(' ');
    };
    // Таблиця: заголовок на смужці, рядки через один трохи світліші, назви стовпців з великої літери.
    const Color head_bg{52, 38, 32}, head_fg{255, 180, 90}, zebra{26, 29, 44}, plain{16, 18, 28};
    int type_col = find_col(t, "type"), state_col = find_col(t, "state");
    console.set_bg(head_bg);
    console.set_color(head_fg);
    console.print(' ');
    for (int c = 0; c < t.ncols; ++c) {
        char name[20]; scopy(name, t.cols[c].name, 20);
        const bool shout = slen(name) <= 3;                 // "id" -> "ID", "cpu" -> "CPU", інакше лише перша велика
        for (int k = 0; name[k] && (k == 0 || shout); ++k) if (name[k] >= 'a' && name[k] <= 'z') name[k] = char(name[k] - 32);
        cell_out(name, width[c], t.cols[c].kind != Text);
    }
    console.reset_bg();
    console.print("\n");
    for (int r = 0; r < t.nrows; ++r) {
        console.set_bg((r & 1) ? zebra : plain);
        const bool dir = type_col >= 0 && ieq(t.rows[r].c[type_col].s, "dir");
        const bool run = state_col >= 0 && ieq(t.rows[r].c[state_col].s, "running");
        console.print(' ');
        for (int c = 0; c < t.ncols; ++c) {
            console.set_color(c == 0 && dir ? kAccent : c == state_col && run ? Color{140, 230, 140}
                              : t.cols[c].kind != Text ? Color{200, 200, 215} : kText);
            fmt_cell(t, t.rows[r], c, buf);
            cell_out(buf, width[c], t.cols[c].kind != Text);
        }
        console.reset_bg();
        console.print("\n");
    }
    console.set_color(kText);
    if (t.truncated) { console.set_color(kDim); console.print("(only the first 1024 rows)\n"); console.set_color(kText); }
}

bool word_is(const char* s, const char* w, const char** rest) {
    int i = 0;
    while (w[i] && s[i] == w[i]) ++i;
    if (w[i] || (s[i] && s[i] != ' ')) return false;
    *rest = s + i;
    while (**rest == ' ') ++*rest;
    return true;
}

} // namespace

bool handles(const char* line) {
    const char* r;
    bool pipe = false;
    for (const char* p = line; *p; ++p) if (*p == '|') pipe = true;
    if (word_is(line, "nets", &r) || word_is(line, "mounts", &r)) return true;     // лише об'єктні
    if (word_is(line, "ps", &r) && !*r) return true;                               // і без "|": усе одно таблиця
    if (word_is(line, "ls", &r) && (!*r || *r != '-')) return true;
    return pipe && (word_is(line, "ls", &r) || word_is(line, "ps", &r));
}

void run(const char* line, const char* cwd) {
    scopy(g_cwd, cwd, vfs::kMaxPath);
    static char buf[512];
    scopy(buf, line, sizeof buf);
    // Розбити на стадії за "|".
    char* stage[12];
    int ns = 0;
    char* p = buf;
    stage[ns++] = p;
    for (; *p && ns < 12; ++p) if (*p == '|') { *p = 0; stage[ns++] = p + 1; }
    for (int i = 0; i < ns; ++i) {                          // обрізати пробіли
        while (*stage[i] == ' ') ++stage[i];
        int l = slen(stage[i]);
        while (l && stage[i][l - 1] == ' ') stage[i][--l] = 0;
    }
    static Table t;
    t = Table{};
    if (!t.rows) t.rows = nullptr;
    static Row* storage = nullptr;
    if (!storage) storage = new Row[kMaxRows];
    t.rows = storage;

    const char* arg;
    bool ok;
    if (word_is(stage[0], "ls", &arg)) ok = src_ls(t, arg);
    else if (word_is(stage[0], "ps", &arg)) ok = src_ps(t);
    else if (word_is(stage[0], "nets", &arg)) ok = src_nets(t);
    else if (word_is(stage[0], "mounts", &arg)) ok = src_mounts(t);
    else { error("a pipeline starts with: ls [folder], ps, nets, mounts"); return; }
    if (!ok) return;

    for (int i = 1; i < ns; ++i) {
        char* s = stage[i];
        if (!*s) { error("empty step after '|'"); return; }
        if (word_is(s, "where", &arg)) ok = op_where(t, const_cast<char*>(arg));
        else if (word_is(s, "sort", &arg)) ok = op_sort(t, const_cast<char*>(arg));
        else if (word_is(s, "first", &arg) || word_is(s, "head", &arg)) ok = op_first(t, const_cast<char*>(arg), false);
        else if (word_is(s, "last", &arg) || word_is(s, "tail", &arg)) ok = op_first(t, const_cast<char*>(arg), true);
        else if (word_is(s, "select", &arg)) ok = op_select(t, const_cast<char*>(arg));
        else if (word_is(s, "count", &arg)) { op_count(t); ok = true; }
        else if (word_is(s, "save", &arg)) { op_save(t, const_cast<char*>(arg)); return; }
        else { error("unknown step: ", s, "  (where, sort, first, last, select, count, save)"); return; }
        if (!ok) return;
    }
    show(t);
}

} // namespace oshell
