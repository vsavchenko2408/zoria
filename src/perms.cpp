#include "perms.hpp"
#include "vfs.hpp"
#include "crypto.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "lock.hpp"

namespace perms {

namespace {

constexpr const char* kTable = "/initrd/etc/permissions";
char g_store[64] = "";
Hook g_hook = nullptr;
Request g_req;
volatile bool g_busy = false;

int slen(const char* s) { int n = 0; while (s[n]) ++n; return n; }
void scopy(char* d, const char* s, int cap) { int i = 0; for (; s[i] && i < cap - 1; ++i) d[i] = s[i]; d[i] = 0; }
void sappend(char* d, const char* s, int cap) { int n = slen(d); scopy(d + n, s, cap - n); }
bool sstarts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { ++a; ++b; } return *a == *b; }
int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

// Шлях усередині префікса? "/home" охоплює "/home" і "/home/x", але не "/homes".
// Префікс із "*" у кінці — просто початок рядка ("/usb*" — усі флешки).
bool under(const char* path, const char* prefix) {
    const int n = slen(prefix);
    if (n && prefix[n - 1] == '*') {
        for (int i = 0; i < n - 1; ++i) if (path[i] != prefix[i]) return false;
        return true;
    }
    for (int i = 0; i < n; ++i) if (path[i] != prefix[i]) return false;
    return path[n] == 0 || path[n] == '/' || (n == 1 && prefix[0] == '/');
}

// path — тека "по дорозі" до префікса (щоб можна було дійти до дозволеної теки).
bool ancestor_of(const char* path, const char* prefix) {
    char p[72]; scopy(p, prefix, sizeof p);
    const int n = slen(p);
    if (n && p[n - 1] == '*') p[n - 1] = 0;
    if (seq(path, "/")) return true;
    const int l = slen(path);
    for (int i = 0; i < l; ++i) if (p[i] != path[i]) return false;
    return p[l] == '/' || p[l] == 0;
}

void add_rule(Set& s, const char* prefix, bool write, bool deny) {
    for (int i = 0; i < s.nrules; ++i)                       // уже є — лише розширити
        if (seq(s.rules[i].prefix, prefix) && s.rules[i].deny == deny) { if (write) s.rules[i].write = 1; return; }
    if (s.nrules >= kMaxRules) return;
    Rule& r = s.rules[s.nrules++];
    scopy(r.prefix, prefix, sizeof r.prefix);
    r.write = write; r.deny = deny;
}

// Одне право з тексту: net, wifi, spawn, read:/тека, rw:/тека.
void apply(Set& s, const char* tok) {
    if (seq(tok, "net")) s.caps |= Net;
    else if (seq(tok, "wifi")) s.caps |= Wifi;
    else if (seq(tok, "spawn")) s.caps |= Spawn;
    else if (seq(tok, "mic")) s.caps |= Mic;
    else if (seq(tok, "screen")) s.caps |= Screen;
    else if (sstarts(tok, "read:/")) add_rule(s, tok + 5, false, false);
    else if (sstarts(tok, "rw:/")) add_rule(s, tok + 3, true, false);
}

// Прочитати текстовий файл (невеликий) у буфер.
int read_text(const char* path, char* buf, int cap) {
    vfs::Entry e;
    if (!vfs::stat(path, e) || e.is_dir) { buf[0] = 0; return 0; }
    int64_t n = vfs::read(path, 0, buf, uint64_t(cap - 1));
    if (n < 0) n = 0;
    buf[n] = 0;
    return int(n);
}

// Пройтися по рядках: на кожен рядок — масив слів.
template <typename F> void each_line(char* text, F fn) {
    char* p = text;
    while (*p) {
        char* line = p;
        while (*p && *p != '\n') ++p;
        if (*p) *p++ = 0;
        const char* words[24]; int nw = 0;
        char* q = line;
        while (*q && nw < 24) {
            while (*q == ' ' || *q == '\t' || *q == '\r') *q++ = 0;
            if (!*q || *q == '#') break;
            words[nw++] = q;
            while (*q && *q != ' ' && *q != '\t' && *q != '\r') ++q;
        }
        if (nw) fn(words, nw);
    }
}

void hex(const uint8_t* d, int n, char* out) {
    const char* h = "0123456789abcdef";
    for (int i = 0; i < n; ++i) { out[2 * i] = h[d[i] >> 4]; out[2 * i + 1] = h[d[i] & 15]; }
    out[2 * n] = 0;
}

void save_line(const Set& s, const char* perm) {
    if (!g_store[0]) return;
    char line[200] = "";
    sappend(line, s.hash, sizeof line); sappend(line, " ", sizeof line);
    sappend(line, s.name, sizeof line); sappend(line, " ", sizeof line);
    sappend(line, perm, sizeof line); sappend(line, "\n", sizeof line);
    vfs::Entry e;
    uint64_t at = 0;
    if (vfs::stat(g_store, e)) at = e.size;
    else if (!vfs::create(g_store)) return;
    vfs::write(g_store, at, line, uint64_t(slen(line)));
}

// Запитати користувача. 1 — once, 2 — always, 3 — deny.
int ask(const Set& s, const char* what) {
    if (!g_hook) return 3;
    for (;;) {
        {
            IrqGuard g;
            if (!g_busy) { g_busy = true; break; }
        }
        sched::sleep_ms(20);                                  // одне вікно запиту за раз
    }
    scopy(g_req.who, s.name, sizeof g_req.who);
    scopy(g_req.what, what, sizeof g_req.what);
    g_req.answer = 0;
    g_req.active = true;
    g_hook();
    const uint64_t end = timer::ticks() + 60 * timer::kHz;    // без відповіді хвилину — "ні"
    while (g_req.answer == 0 && timer::ticks() < end) sched::sleep_ms(20);
    const int a = g_req.answer ? g_req.answer : 3;
    g_req.active = false;
    g_busy = false;
    return a;
}

void parent_of(const char* path, char* out, int cap) {
    scopy(out, path, cap);
    int n = slen(out);
    while (n > 1 && out[n - 1] != '/') --n;
    if (n > 1) out[n - 1] = 0; else out[1] = 0;
}

bool check_rules(const Set& s, const char* path, bool write) {
    for (int i = 0; i < s.nrules; ++i) {                      // спершу заборони
        const Rule& r = s.rules[i];
        if (r.deny && under(path, r.prefix) && (!r.write || write)) return false;
    }
    for (int i = 0; i < s.nrules; ++i) {
        const Rule& r = s.rules[i];
        if (!r.deny && under(path, r.prefix) && (r.write || !write)) return true;
    }
    return false;
}

bool ask_folder(Set& s, const char* folder, bool write) {
    char what[120] = "";
    sappend(what, write ? "change files in " : "read files in ", sizeof what);
    sappend(what, folder, sizeof what);
    const int a = ask(s, what);
    if (a == 3) { add_rule(s, folder, write, true); return false; }
    add_rule(s, folder, write, false);
    if (a == 2) {
        char perm[90] = "";
        sappend(perm, write ? "rw:" : "read:", sizeof perm);
        sappend(perm, folder, sizeof perm);
        save_line(s, perm);
    }
    return true;
}

} // namespace

void set_store(const char* path) { scopy(g_store, path, sizeof g_store); }
void set_dialog_hook(Hook show) { g_hook = show; }
Request& request() { return g_req; }

bool is_protected(const char* path) {
    // /hdXpY/zoria[/...] — налаштування Zoria й ключ Wi-Fi (на FAT імена без регістру — порівнюємо так само)
    if (!(path[0] == '/' && lower(path[1]) == 'h' && lower(path[2]) == 'd')) return false;
    const char* p = path + 1;
    while (*p && *p != '/') ++p;
    if (*p != '/') return false;
    const char* z = "/zoria";
    for (int i = 0; z[i]; ++i) if (lower(p[i]) != z[i]) return false;
    return p[6] == 0 || p[6] == '/';
}

void for_program(const char* path, const uint8_t* file, uint64_t size, Set& out) {
    out = Set{};
    const char* name = path;
    for (const char* c = path; *c; ++c) if (*c == '/') name = c + 1;
    scopy(out.name, name, sizeof out.name);
    uint8_t digest[32];
    crypto::sha256(file, size, digest);
    hex(digest, 32, out.hash);
    static char text[8192];
    if (sstarts(path, "/initrd/bin/")) {                      // вбудована: права з таблиці (лише для читання)
        out.system = true;
        read_text(kTable, text, sizeof text);
        each_line(text, [&](const char** w, int n) {
            if (!seq(w[0], out.name)) return;
            for (int i = 1; i < n; ++i) apply(out, w[i]);
        });
    }
    if (g_store[0]) {                                         // збережене "Always allow" — за відбитком файлу
        read_text(g_store, text, sizeof text);
        each_line(text, [&](const char** w, int n) {
            if (n >= 3 && seq(w[0], out.hash)) apply(out, w[2]);
        });
    }
}

bool need_cap(Set& s, uint32_t cap) {
    if (s.caps & cap) return true;
    if (s.denied & cap) return false;
    const char* what = cap == Net ? "use the internet" : cap == Wifi ? "manage Wi-Fi connections"
                     : cap == Mic ? "record from the microphone" : cap == Screen ? "record the screen" : "start other programs";
    const int a = ask(s, what);
    if (a == 3) { s.denied |= cap; return false; }
    s.caps |= cap;
    if (a == 2) save_line(s, cap == Net ? "net" : cap == Wifi ? "wifi" : cap == Mic ? "mic" : cap == Screen ? "screen" : "spawn");
    return true;
}

bool need_path(Set& s, const char* path, bool write) {
    if (is_protected(path)) return false;
    if (check_rules(s, path, write)) return true;
    for (int i = 0; i < s.nrules; ++i)                        // уже відмовили — не питати знову
        if (s.rules[i].deny && under(path, s.rules[i].prefix) && (!s.rules[i].write || write)) return false;
    char folder[72];
    parent_of(path, folder, sizeof folder);
    return ask_folder(s, folder, write);
}

bool may_list(Set& s, const char* path) {
    if (is_protected(path)) return false;
    if (check_rules(s, path, false)) return true;
    for (int i = 0; i < s.nrules; ++i)
        if (!s.rules[i].deny && ancestor_of(path, s.rules[i].prefix)) return true;
    for (int i = 0; i < s.nrules; ++i)
        if (s.rules[i].deny && under(path, s.rules[i].prefix) && !s.rules[i].write) return false;
    return ask_folder(s, path, false);
}

bool can_see(const Set& s, const char* path) {
    if (is_protected(path)) return false;
    if (check_rules(s, path, false)) return true;
    for (int i = 0; i < s.nrules; ++i)
        if (!s.rules[i].deny && ancestor_of(path, s.rules[i].prefix)) return true;
    return false;
}

void list_saved(void (*line)(const char* text)) {
    static char text[8192];
    if (!g_store[0] || !read_text(g_store, text, sizeof text)) { line("(no saved permissions)"); return; }
    int count = 0;
    each_line(text, [&](const char** w, int n) {
        if (n < 3) return;
        char out[160] = "  ";
        sappend(out, w[1], sizeof out); sappend(out, ": ", sizeof out);
        for (int i = 2; i < n; ++i) { sappend(out, w[i], sizeof out); sappend(out, " ", sizeof out); }
        line(out);
        ++count;
    });
    if (!count) line("(no saved permissions)");
}

int forget(const char* name) {
    static char text[8192], out[8192];
    if (!g_store[0] || !read_text(g_store, text, sizeof text)) return 0;
    out[0] = 0;
    int removed = 0;
    const bool all = seq(name, "all");
    each_line(text, [&](const char** w, int n) {
        if (n >= 3 && (all || seq(w[1], name))) { ++removed; return; }
        for (int i = 0; i < n; ++i) { sappend(out, w[i], sizeof out); sappend(out, i + 1 < n ? " " : "\n", sizeof out); }
    });
    vfs::truncate(g_store);
    vfs::write(g_store, 0, out, uint64_t(slen(out)));
    return removed;
}

void describe(const Set& s, char* out, int cap) {
    out[0] = 0;
    if (s.caps & Net) sappend(out, "net ", cap);
    if (s.caps & Wifi) sappend(out, "wifi ", cap);
    if (s.caps & Spawn) sappend(out, "spawn ", cap);
    if (s.caps & Mic) sappend(out, "mic ", cap);
    if (s.caps & Screen) sappend(out, "screen ", cap);
    for (int i = 0; i < s.nrules; ++i) {
        if (s.rules[i].deny) sappend(out, "no:", cap);
        else sappend(out, s.rules[i].write ? "rw:" : "read:", cap);
        sappend(out, s.rules[i].prefix, cap);
        sappend(out, " ", cap);
    }
    if (!out[0]) scopy(out, "(nothing)", cap);
}

} // namespace perms
