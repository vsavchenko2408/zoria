/* libc — решта стандартної бібліотеки C для Зорі: файли (FILE), рядки, числа, час.
 * Потрібна компілятору zcc і будь-якій звичайній програмі на C. Основа (системні виклики,
 * malloc, printf) — у libz.c. */
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <setjmp.h>
#include <signal.h>
#include <locale.h>
#include <math.h>

/* З libz.c */
int  stat_file(const char* path, unsigned long* size, int* is_dir);
long uptime_ms(void);
void sleep_ms(unsigned ms);
long zoria_getcwd(char* buf, size_t len);
int  vsnprintf(char* buf, size_t size, const char* fmt, va_list ap);

int errno;
static char* empty_env[] = {0};
char** environ = empty_env;

/* ================= рядки ================= */
size_t strnlen(const char* s, size_t n) { size_t i = 0; while (i < n && s[i]) ++i; return i; }
int strcoll(const char* a, const char* b) { return strcmp(a, b); }
char* strncpy(char* d, const char* s, size_t n) {
    size_t i = 0;
    for (; i < n && s[i]; ++i) d[i] = s[i];
    for (; i < n; ++i) d[i] = 0;
    return d;
}
char* strncat(char* d, const char* s, size_t n) {
    char* e = d + strlen(d);
    while (n-- && *s) *e++ = *s++;
    *e = 0;
    return d;
}
char* strrchr(const char* s, int c) {
    const char* r = 0;
    for (;; ++s) { if (*s == (char)c) r = s; if (!*s) return (char*)r; }
}
char* strstr(const char* h, const char* n) {
    if (!*n) return (char*)h;
    size_t ln = strlen(n);
    for (; *h; ++h) if (*h == *n && !strncmp(h, n, ln)) return (char*)h;
    return 0;
}
size_t strspn(const char* s, const char* a) { size_t n = 0; while (s[n] && strchr(a, s[n])) ++n; return n; }
size_t strcspn(const char* s, const char* r) { size_t n = 0; while (s[n] && !strchr(r, s[n])) ++n; return n; }
char* strpbrk(const char* s, const char* a) { s += strcspn(s, a); return *s ? (char*)s : 0; }
char* strtok(char* s, const char* d) {
    static char* save;
    if (!s) s = save;
    if (!s) return 0;
    s += strspn(s, d);
    if (!*s) { save = 0; return 0; }
    char* e = s + strcspn(s, d);
    if (*e) { *e = 0; save = e + 1; } else save = 0;
    return s;
}
char* strdup(const char* s) { size_t n = strlen(s) + 1; char* r = malloc(n); if (r) memcpy(r, s, n); return r; }
char* strndup(const char* s, size_t n) {
    n = strnlen(s, n);
    char* r = malloc(n + 1);
    if (r) { memcpy(r, s, n); r[n] = 0; }
    return r;
}
void* memmove(void* d, const void* s, size_t n) {
    unsigned char* a = d; const unsigned char* b = s;
    if (a < b) while (n--) *a++ = *b++;
    else if (a > b) { a += n; b += n; while (n--) *--a = *--b; }
    return d;
}
void* memchr(const void* s, int c, size_t n) {
    const unsigned char* p = s;
    for (; n; --n, ++p) if (*p == (unsigned char)c) return (void*)p;
    return 0;
}
int strcasecmp(const char* a, const char* b) {
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}
int strncasecmp(const char* a, const char* b, size_t n) {
    for (; n && *a && tolower((unsigned char)*a) == tolower((unsigned char)*b); --n, ++a, ++b) {}
    return n ? tolower((unsigned char)*a) - tolower((unsigned char)*b) : 0;
}
char* strerror(int e) {
    switch (e) {
        case 0: return "no error";
        case ENOENT: return "no such file or folder";
        case EACCES: return "not allowed";
        case ENOMEM: return "out of memory";
        case EBADF: return "bad file number";
        case EINVAL: return "invalid argument";
        case ENOSPC: return "disk is full";
        case EEXIST: return "already exists";
        case EISDIR: return "is a folder";
        case ERANGE: return "number out of range";
        case ENOSYS: return "not supported by Zoria";
        default: return "error";
    }
}

/* ================= ctype (лише ASCII) ================= */
int isdigit(int c) { return c >= '0' && c <= '9'; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int isalpha(int c) { return islower(c) || isupper(c); }
int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
int isblank(int c) { return c == ' ' || c == '\t'; }
int iscntrl(int c) { return (c >= 0 && c < 32) || c == 127; }
int isprint(int c) { return c >= 32 && c < 127; }
int isgraph(int c) { return c > 32 && c < 127; }
int ispunct(int c) { return isgraph(c) && !isalnum(c); }
int tolower(int c) { return isupper(c) ? c + 32 : c; }
int toupper(int c) { return islower(c) ? c - 32 : c; }

/* ================= числа ================= */
static unsigned long long parse_u(const char* s, char** end, int base, int* neg, int* overflow) {
    const char* p = s;
    while (isspace((unsigned char)*p)) ++p;
    *neg = 0; *overflow = 0;
    if (*p == '-' || *p == '+') *neg = *p++ == '-';
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && isxdigit((unsigned char)p[2])) { p += 2; base = 16; }
    else if (base == 0 && p[0] == '0' && (p[1] == 'b' || p[1] == 'B') && (p[2] == '0' || p[2] == '1')) { p += 2; base = 2; }
    else if (base == 0) base = *p == '0' ? 8 : 10;
    unsigned long long v = 0;
    const char* start = p;
    for (;; ++p) {
        int d;
        if (isdigit((unsigned char)*p)) d = *p - '0';
        else if (isalpha((unsigned char)*p)) d = tolower((unsigned char)*p) - 'a' + 10;
        else break;
        if (d >= base) break;
        if (v > (ULLONG_MAX - (unsigned)d) / (unsigned)base) *overflow = 1;
        v = v * (unsigned)base + (unsigned)d;
    }
    if (end) *end = (char*)(p == start ? s : p);
    return v;
}
unsigned long long strtoull(const char* s, char** end, int base) {
    int neg, of; unsigned long long v = parse_u(s, end, base, &neg, &of);
    if (of) { errno = ERANGE; return ULLONG_MAX; }
    return neg ? 0ULL - v : v;
}
long long strtoll(const char* s, char** end, int base) {
    int neg, of; unsigned long long v = parse_u(s, end, base, &neg, &of);
    if (of || v > (neg ? (unsigned long long)LLONG_MAX + 1 : (unsigned long long)LLONG_MAX)) { errno = ERANGE; return neg ? LLONG_MIN : LLONG_MAX; }
    return neg ? (long long)(0ULL - v) : (long long)v;
}
unsigned long strtoul(const char* s, char** end, int base) { return (unsigned long)strtoull(s, end, base); }
long strtol(const char* s, char** end, int base) { return (long)strtoll(s, end, base); }
long atol(const char* s) { return strtol(s, 0, 10); }
long long atoll(const char* s) { return strtoll(s, 0, 10); }
float strtof(const char* s, char** end) { return (float)strtod(s, end); }

/* long double: точніше за strtod (x87, 64 біти мантиси) — потрібно компілятору для констант. */
long double strtold(const char* s, char** end) {
    const char* p = s;
    while (isspace((unsigned char)*p)) ++p;
    int neg = 0;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {        /* шістнадцяткове дробове: 0x1.8p3 */
        p += 2;
        long double v = 0; int any = 0, exp = 0;
        for (; isxdigit((unsigned char)*p); ++p, any = 1) v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10);
        if (*p == '.') for (++p; isxdigit((unsigned char)*p); ++p, any = 1) { v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10); exp -= 4; }
        if (any && (*p == 'p' || *p == 'P')) {
            const char* q = p + 1; int en = 0, e = 0;
            if (*q == '-' || *q == '+') en = *q++ == '-';
            if (isdigit((unsigned char)*q)) { while (isdigit((unsigned char)*q)) e = e * 10 + (*q++ - '0'); exp += en ? -e : e; p = q; }
        }
        if (end) *end = (char*)(any ? p : s);
        v = ldexpl(v, exp);
        return neg ? -v : v;
    }
    if (!strncasecmp(p, "inf", 3)) { if (end) *end = (char*)(p + (strncasecmp(p, "infinity", 8) ? 3 : 8)); return neg ? -__builtin_infl() : __builtin_infl(); }
    if (!strncasecmp(p, "nan", 3)) { if (end) *end = (char*)(p + 3); return __builtin_nanl(""); }
    unsigned long long m = 0; int dexp = 0, any = 0, digits = 0;
    for (; isdigit((unsigned char)*p); ++p, any = 1) { if (digits < 19) { m = m * 10 + (unsigned)(*p - '0'); if (m) ++digits; } else ++dexp; }
    if (*p == '.') for (++p; isdigit((unsigned char)*p); ++p, any = 1) if (digits < 19) { m = m * 10 + (unsigned)(*p - '0'); if (m) ++digits; --dexp; }
    if (!any) { if (end) *end = (char*)s; return 0; }
    if (*p == 'e' || *p == 'E') {
        const char* q = p + 1; int en = 0, e = 0;
        if (*q == '-' || *q == '+') en = *q++ == '-';
        if (isdigit((unsigned char)*q)) { while (isdigit((unsigned char)*q)) { if (e < 100000) e = e * 10 + (*q - '0'); ++q; } dexp += en ? -e : e; p = q; }
    }
    if (end) *end = (char*)p;
    long double v = (long double)m, pw = 10.0L;
    int e = dexp < 0 ? -dexp : dexp;
    long double scale = 1.0L;
    while (e) { if (e & 1) scale *= pw; pw *= pw; e >>= 1; }       /* 10^|e| квадратами */
    v = dexp < 0 ? v / scale : v * scale;
    return neg ? -v : v;
}
double strtod(const char* s, char** end) { return (double)strtold(s, end); }

int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }
long long llabs(long long v) { return v < 0 ? -v : v; }
div_t div(int a, int b) { div_t r = {a / b, a % b}; return r; }
ldiv_t ldiv(long a, long b) { ldiv_t r = {a / b, a % b}; return r; }

static void swap_bytes(char* a, char* b, size_t n) { while (n--) { char t = *a; *a++ = *b; *b++ = t; } }
static void qsort_r(char* a, size_t n, size_t sz, int (*cmp)(const void*, const void*)) {
    while (n > 1) {
        if (n < 12) {                                     /* малі — вставками */
            for (size_t i = 1; i < n; ++i)
                for (size_t j = i; j > 0 && cmp(a + (j - 1) * sz, a + j * sz) > 0; --j) swap_bytes(a + (j - 1) * sz, a + j * sz, sz);
            return;
        }
        swap_bytes(a, a + (n / 2) * sz, sz);              /* опорний — середній, у початок */
        size_t last = 0;
        for (size_t i = 1; i < n; ++i) if (cmp(a + i * sz, a) < 0) swap_bytes(a + ++last * sz, a + i * sz, sz);
        swap_bytes(a, a + last * sz, sz);
        if (last < n - last - 1) { qsort_r(a, last, sz, cmp); a += (last + 1) * sz; n -= last + 1; }
        else { qsort_r(a + (last + 1) * sz, n - last - 1, sz, cmp); n = last; }
    }
}
void qsort(void* base, size_t n, size_t size, int (*cmp)(const void*, const void*)) { qsort_r(base, n, size, cmp); }
void* bsearch(const void* key, const void* base, size_t n, size_t size, int (*cmp)(const void*, const void*)) {
    const char* b = base;
    while (n) {
        const char* m = b + (n / 2) * size;
        int c = cmp(key, m);
        if (!c) return (void*)m;
        if (c > 0) { b = m + size; n -= n / 2 + 1; } else n /= 2;
    }
    return 0;
}

/* ================= процес ================= */
#define MAX_ATEXIT 32
static void (*atexit_fn[MAX_ATEXIT])(void);
static int atexit_n;
int atexit(void (*fn)(void)) { if (atexit_n >= MAX_ATEXIT) return -1; atexit_fn[atexit_n++] = fn; return 0; }
/* Викликає crt0 перед виходом: функції atexit і скинути буфери файлів. */
void zoria_before_exit(void) {
    while (atexit_n) atexit_fn[--atexit_n]();
    fflush(0);
}
void _Exit(int code) { exit(code); }
void abort(void) { fflush(0); write(2, "abort\n", 6); exit(134); }
void __zoria_assert(const char* e, const char* file, int line) {
    fprintf(stderr, "%s:%d: assertion failed: %s\n", file, line, e);
    abort();
}
char* getenv(const char* name) { (void)name; return 0; }
int system(const char* cmd) { (void)cmd; errno = ENOSYS; return -1; }
int execvp(const char* f, char* const argv[]) { (void)f; (void)argv; errno = ENOSYS; return -1; }
sighandler_t signal(int sig, sighandler_t fn) { (void)sig; (void)fn; return SIG_DFL; }
int raise(int sig) { if (sig == SIGABRT) abort(); return 0; }
char* setlocale(int cat, const char* loc) { (void)cat; (void)loc; return "C"; }
int isatty(int fd) { return fd >= 0 && fd <= 2; }
unsigned sleep(unsigned s) { sleep_ms(s * 1000); return 0; }
int usleep(unsigned long us) { sleep_ms((unsigned)(us / 1000)); return 0; }

/* ================= файли й теки ================= */
char* getcwd(char* buf, size_t size) {
    char tmp[256];
    long n = zoria_getcwd(tmp, sizeof tmp);
    if (n < 0) { errno = EINVAL; return 0; }
    if (!buf) { buf = malloc(size ? size : (size_t)n + 1); if (!buf) return 0; if (!size) size = (size_t)n + 1; }
    if ((size_t)n + 1 > size) { errno = ERANGE; return 0; }
    memcpy(buf, tmp, (size_t)n + 1);
    return buf;
}
int chdir(const char* p) { (void)p; errno = ENOSYS; return -1; }
int unlink(const char* p) { return remove(p) < 0 ? (errno = ENOENT, -1) : 0; }
int rmdir(const char* p) { return unlink(p); }
int access(const char* p, int mode) { (void)mode; if (stat_file(p, 0, 0) != 0) { errno = ENOENT; return -1; } return 0; }
int creat(const char* p, mode_t m) { (void)m; return open(p, O_WRONLY | O_CREAT | O_TRUNC); }
int chmod(const char* p, mode_t m) { (void)p; (void)m; return 0; }
mode_t umask(mode_t m) { (void)m; return 022; }
int rename_file(const char* from, const char* to);
int rename(const char* a, const char* b) { if (rename_file(a, b) < 0) { errno = EIO; return -1; } return 0; }
int stat(const char* path, struct stat* st) {
    unsigned long size; int dir;
    if (stat_file(path, &size, &dir) != 0) { errno = ENOENT; return -1; }
    memset(st, 0, sizeof *st);
    st->st_size = (off_t)size;
    st->st_mode = dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    st->st_nlink = 1;
    st->st_blksize = 4096;
    st->st_blocks = (blkcnt_t)((size + 511) / 512);
    return 0;
}
int fstat(int fd, struct stat* st) {
    memset(st, 0, sizeof *st);
    if (fd <= 2) { st->st_mode = 0020000; return 0; }
    long cur = lseek(fd, 0, SEEK_CUR), end = lseek(fd, 0, SEEK_END);
    if (cur < 0 || end < 0) { errno = EBADF; return -1; }
    lseek(fd, cur, SEEK_SET);
    st->st_size = end; st->st_mode = S_IFREG | 0644; st->st_nlink = 1;
    return 0;
}

/* Звести шлях до повного: /a/./b/../c -> /a/c; відносний — від поточної теки. */
char* realpath(const char* path, char* resolved) {
    char tmp[512];
    if (path[0] == '/') snprintf(tmp, sizeof tmp, "%s", path);
    else {
        char cwd[256];
        if (!getcwd(cwd, sizeof cwd)) return 0;
        snprintf(tmp, sizeof tmp, "%s/%s", cwd, path);
    }
    char out[512]; size_t n = 0;
    const char* p = tmp;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char* e = p; while (*e && *e != '/') ++e;
        size_t len = (size_t)(e - p);
        if (len == 1 && p[0] == '.') {}
        else if (len == 2 && p[0] == '.' && p[1] == '.') { while (n > 0 && out[n - 1] != '/') --n; if (n > 0) --n; }
        else if (n + len + 2 < sizeof out) { out[n++] = '/'; memcpy(out + n, p, len); n += len; }
        p = e;
    }
    if (!n) out[n++] = '/';
    out[n] = 0;
    if (!resolved) return strdup(out);
    memcpy(resolved, out, n + 1);
    return resolved;
}

/* ================= stdio ================= */
struct ZFILE {
    int fd;
    int flags;              /* 1 читання, 2 запис, 4 кінець файлу, 8 помилка, 16 без буфера */
    unsigned char* buf;
    size_t cap;
    size_t rpos, rlen;      /* прочитане наперед: buf[rpos..rlen) */
    size_t wlen;            /* записане й ще не віддане ядру */
    int unget;              /* -1 — немає */
    int in_use;
};
#define F_READ 1
#define F_WRITE 2
#define F_EOF 4
#define F_ERR 8
#define F_UNBUF 16

static struct ZFILE files[FOPEN_MAX] = {
    {0, F_READ | F_UNBUF, 0, 0, 0, 0, 0, -1, 1},
    {1, F_WRITE | F_UNBUF, 0, 0, 0, 0, 0, -1, 1},
    {2, F_WRITE | F_UNBUF, 0, 0, 0, 0, 0, -1, 1},
};
FILE* stdin = &files[0];
FILE* stdout = &files[1];
FILE* stderr = &files[2];

static int mode_flags(const char* m, int* oflags) {
    int plus = strchr(m, '+') != 0;
    if (m[0] == 'r') { *oflags = plus ? O_RDWR : O_RDONLY; return plus ? F_READ | F_WRITE : F_READ; }
    if (m[0] == 'w') { *oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC; return plus ? F_READ | F_WRITE : F_WRITE; }
    if (m[0] == 'a') { *oflags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND; return plus ? F_READ | F_WRITE : F_WRITE; }
    return -1;
}

static FILE* new_file(int fd, int fl) {
    for (int i = 3; i < FOPEN_MAX; ++i) {
        if (files[i].in_use) continue;
        FILE* f = &files[i];
        memset(f, 0, sizeof *f);
        f->fd = fd; f->flags = fl; f->unget = -1; f->in_use = 1;
        f->cap = BUFSIZ;
        f->buf = malloc(f->cap);
        if (!f->buf) { f->in_use = 0; errno = ENOMEM; return 0; }
        return f;
    }
    errno = EMFILE;
    return 0;
}

FILE* fopen(const char* path, const char* mode) {
    int of;
    int fl = mode_flags(mode, &of);
    if (fl < 0) { errno = EINVAL; return 0; }
    int fd = open(path, of);
    if (fd < 0) { errno = fd == -6 ? EACCES : ENOENT; return 0; }
    FILE* f = new_file(fd, fl);
    if (!f) close(fd);
    return f;
}
FILE* fdopen(int fd, const char* mode) {
    int of;
    int fl = mode_flags(mode, &of);
    if (fl < 0 || fd < 0) { errno = EINVAL; return 0; }
    if (fd <= 2) return &files[fd];
    return new_file(fd, fl);
}

static int flush_write(FILE* f) {
    size_t done = 0;
    while (done < f->wlen) {
        long w = write(f->fd, f->buf + done, f->wlen - done);
        if (w <= 0) { f->flags |= F_ERR; f->wlen = 0; errno = ENOSPC; return EOF; }
        done += (size_t)w;
    }
    f->wlen = 0;
    return 0;
}
/* Перед записом або переміщенням: те, що прочитано наперед, — повернути (відмотати позицію). */
static void drop_read(FILE* f) {
    if (f->rlen > f->rpos) lseek(f->fd, -(long)(f->rlen - f->rpos), SEEK_CUR);
    f->rpos = f->rlen = 0;
    if (f->unget >= 0) { lseek(f->fd, -1, SEEK_CUR); f->unget = -1; }
}

int fflush(FILE* f) {
    if (!f) { int r = 0; for (int i = 0; i < FOPEN_MAX; ++i) if (files[i].in_use && fflush(&files[i])) r = EOF; return r; }
    if (f->wlen) return flush_write(f);
    return 0;
}
int fclose(FILE* f) {
    if (!f) return EOF;
    int r = fflush(f);
    if (f->fd > 2) { close(f->fd); free(f->buf); f->in_use = 0; }
    return r;
}
FILE* freopen(const char* path, const char* mode, FILE* f) {
    if (f) fclose(f);
    return path ? fopen(path, mode) : 0;
}

size_t fwrite(const void* p, size_t size, size_t n, FILE* f) {
    size_t total = size * n;
    if (!total) return 0;
    if (!(f->flags & F_WRITE)) { f->flags |= F_ERR; return 0; }
    if (f->rlen || f->unget >= 0) drop_read(f);
    const unsigned char* s = p;
    if (f->flags & F_UNBUF || !f->buf) {
        size_t done = 0;
        while (done < total) { long w = write(f->fd, s + done, total - done); if (w <= 0) { f->flags |= F_ERR; break; } done += (size_t)w; }
        return done / size;
    }
    if (total >= f->cap) {                                 /* великий шматок — одразу ядру */
        if (flush_write(f)) return 0;
        size_t done = 0;
        while (done < total) { long w = write(f->fd, s + done, total - done); if (w <= 0) { f->flags |= F_ERR; break; } done += (size_t)w; }
        return done / size;
    }
    if (f->wlen + total > f->cap && flush_write(f)) return 0;
    memcpy(f->buf + f->wlen, s, total);
    f->wlen += total;
    return n;
}

size_t fread(void* p, size_t size, size_t n, FILE* f) {
    size_t total = size * n, got = 0;
    if (!total) return 0;
    if (!(f->flags & F_READ)) { f->flags |= F_ERR; return 0; }
    if (f->wlen) flush_write(f);
    unsigned char* d = p;
    if (f->unget >= 0) { d[got++] = (unsigned char)f->unget; f->unget = -1; }
    while (got < total) {
        if (f->rpos < f->rlen) {
            size_t k = f->rlen - f->rpos;
            if (k > total - got) k = total - got;
            memcpy(d + got, f->buf + f->rpos, k);
            f->rpos += k; got += k;
            continue;
        }
        if (f->flags & F_UNBUF || !f->buf || total - got >= f->cap) {
            long r = read(f->fd, d + got, total - got);
            if (r <= 0) { f->flags |= r < 0 ? F_ERR : F_EOF; break; }
            got += (size_t)r;
            if (f->fd == 0) break;                           /* клавіатура: що є */
            continue;
        }
        long r = read(f->fd, f->buf, f->cap);
        if (r <= 0) { f->flags |= r < 0 ? F_ERR : F_EOF; break; }
        f->rpos = 0; f->rlen = (size_t)r;
    }
    return got / size;
}

int fgetc(FILE* f) { unsigned char c; return fread(&c, 1, 1, f) == 1 ? c : EOF; }
int getc(FILE* f) { return fgetc(f); }
int ungetc(int c, FILE* f) { if (c == EOF || f->unget >= 0) return EOF; f->unget = (unsigned char)c; f->flags &= ~F_EOF; return c; }
char* fgets(char* s, int n, FILE* f) {
    int i = 0;
    while (i < n - 1) {
        int c = fgetc(f);
        if (c == EOF) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    if (!i) return 0;
    s[i] = 0;
    return s;
}
int fputc(int c, FILE* f) { unsigned char ch = (unsigned char)c; return fwrite(&ch, 1, 1, f) == 1 ? ch : EOF; }
int putc(int c, FILE* f) { return fputc(c, f); }
int fputs(const char* s, FILE* f) { size_t n = strlen(s); return fwrite(s, 1, n, f) == n ? 0 : EOF; }

int fseek(FILE* f, long off, int whence) {
    if (f->wlen && flush_write(f)) return -1;
    if (whence == SEEK_CUR) { off -= (long)(f->rlen - f->rpos) + (f->unget >= 0); }
    f->rpos = f->rlen = 0; f->unget = -1;
    if (lseek(f->fd, off, whence) < 0) { errno = EINVAL; return -1; }
    f->flags &= ~F_EOF;
    return 0;
}
long ftell(FILE* f) {
    long pos = lseek(f->fd, 0, SEEK_CUR);
    if (pos < 0) return -1;
    return pos - (long)(f->rlen - f->rpos) - (f->unget >= 0) + (long)f->wlen;
}
void rewind(FILE* f) { fseek(f, 0, SEEK_SET); f->flags &= ~F_ERR; }
int fgetpos(FILE* f, fpos_t* p) { long r = ftell(f); if (r < 0) return -1; *p = r; return 0; }
int fsetpos(FILE* f, const fpos_t* p) { return fseek(f, *p, SEEK_SET); }
int feof(FILE* f) { return (f->flags & F_EOF) != 0; }
int ferror(FILE* f) { return (f->flags & F_ERR) != 0; }
void clearerr(FILE* f) { f->flags &= ~(F_EOF | F_ERR); }
int fileno(FILE* f) { return f->fd; }
int setvbuf(FILE* f, char* buf, int mode, size_t size) {
    (void)buf; (void)size;
    if (mode == _IONBF) { fflush(f); f->flags |= F_UNBUF; }
    return 0;
}
void setbuf(FILE* f, char* buf) { if (!buf) setvbuf(f, 0, _IONBF, 0); }
FILE* tmpfile(void) {
    static int k;
    char name[64];
    snprintf(name, sizeof name, "/home/.tmp-%d-%d", getpid(), k++);
    return fopen(name, "w+");
}

int vfprintf(FILE* f, const char* fmt, va_list ap) {
    char small[512];
    va_list ap2; va_copy(ap2, ap);
    int n = vsnprintf(small, sizeof small, fmt, ap);
    if (n < 0) { va_end(ap2); return n; }
    if ((size_t)n < sizeof small) fwrite(small, 1, (size_t)n, f);
    else {
        char* big = malloc((size_t)n + 1);
        if (!big) { va_end(ap2); return -1; }
        vsnprintf(big, (size_t)n + 1, fmt, ap2);
        fwrite(big, 1, (size_t)n, f);
        free(big);
    }
    va_end(ap2);
    return n;
}
int fprintf(FILE* f, const char* fmt, ...) { va_list ap; va_start(ap, fmt); int n = vfprintf(f, fmt, ap); va_end(ap); return n; }
int vprintf(const char* fmt, va_list ap) { return vfprintf(stdout, fmt, ap); }
int vsprintf(char* buf, const char* fmt, va_list ap) { return vsnprintf(buf, (size_t)INT_MAX, fmt, ap); }
int sprintf(char* buf, const char* fmt, ...) { va_list ap; va_start(ap, fmt); int n = vsnprintf(buf, (size_t)INT_MAX, fmt, ap); va_end(ap); return n; }
void perror(const char* s) {
    if (s && *s) fprintf(stderr, "%s: %s\n", s, strerror(errno));
    else fprintf(stderr, "%s\n", strerror(errno));
}

/* sscanf: цілі (%d %i %u %x %o, з l/ll/h), %s, %c, %f/%lf, %[...] немає. */
int sscanf(const char* s, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int count = 0;
    const char* p = s;
    for (; *fmt; ++fmt) {
        if (isspace((unsigned char)*fmt)) { while (isspace((unsigned char)*p)) ++p; continue; }
        if (*fmt != '%') { if (*p != *fmt) break; ++p; continue; }
        ++fmt;
        int skip = 0, len = 0, width = 0;
        if (*fmt == '*') { skip = 1; ++fmt; }
        while (isdigit((unsigned char)*fmt)) width = width * 10 + (*fmt++ - '0');
        while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z') { if (*fmt == 'l') ++len; else if (*fmt == 'h') len = -1; else len = 2; ++fmt; }
        char c = *fmt;
        if (c == '%') { while (isspace((unsigned char)*p)) ++p; if (*p != '%') break; ++p; continue; }
        if (c != 'c') while (isspace((unsigned char)*p)) ++p;
        if (!*p) break;
        char* end;
        if (c == 'd' || c == 'i' || c == 'u' || c == 'x' || c == 'X' || c == 'o') {
            int base = c == 'd' || c == 'u' ? 10 : c == 'i' ? 0 : c == 'o' ? 8 : 16;
            long long v = strtoll(p, &end, base);
            if (end == p) break;
            p = end;
            if (!skip) {
                if (len >= 2) *va_arg(ap, long long*) = v;
                else if (len == 1) *va_arg(ap, long*) = (long)v;
                else if (len == -1) *va_arg(ap, short*) = (short)v;
                else *va_arg(ap, int*) = (int)v;
                ++count;
            }
        } else if (c == 'f' || c == 'e' || c == 'g') {
            double v = strtod(p, &end);
            if (end == p) break;
            p = end;
            if (!skip) { if (len) *va_arg(ap, double*) = v; else *va_arg(ap, float*) = (float)v; ++count; }
        } else if (c == 's') {
            char* out = skip ? 0 : va_arg(ap, char*);
            int k = 0;
            while (*p && !isspace((unsigned char)*p) && (!width || k < width)) { if (out) out[k] = *p; ++k; ++p; }
            if (out) { out[k] = 0; ++count; }
        } else if (c == 'c') {
            int k = width ? width : 1;
            char* out = skip ? 0 : va_arg(ap, char*);
            for (int i = 0; i < k && *p; ++i, ++p) if (out) out[i] = *p;
            if (out) ++count;
        } else break;
    }
    va_end(ap);
    return count;
}

/* ================= час (UTC: часових поясів у Зорі поки немає) ================= */
clock_t clock(void) { return (clock_t)uptime_ms(); }
int gettimeofday(struct timeval* tv, void* tz) {
    (void)tz;
    long ms = uptime_ms();
    tv->tv_sec = time(0);
    tv->tv_usec = (ms % 1000) * 1000;
    return 0;
}
static int is_leap(long y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
struct tm* gmtime(const time_t* t) {
    static struct tm r;
    long s = *t, days = s / 86400, rem = s % 86400;
    if (rem < 0) { rem += 86400; --days; }
    r.tm_hour = (int)(rem / 3600); r.tm_min = (int)(rem % 3600 / 60); r.tm_sec = (int)(rem % 60);
    r.tm_wday = (int)((days + 4) % 7); if (r.tm_wday < 0) r.tm_wday += 7;
    long y = 1970;
    for (;;) { long n = is_leap(y) ? 366 : 365; if (days >= n) { days -= n; ++y; } else if (days < 0) { --y; days += is_leap(y) ? 366 : 365; } else break; }
    r.tm_year = (int)(y - 1900); r.tm_yday = (int)days;
    static const int md[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int m = 0;
    for (;; ++m) { int n = md[m] + (m == 1 && is_leap(y)); if (days < n) break; days -= n; }
    r.tm_mon = m; r.tm_mday = (int)days + 1; r.tm_isdst = 0;
    return &r;
}
int tz_offset_min(void);
struct tm* localtime(const time_t* t) { time_t l = *t + (time_t)tz_offset_min() * 60; return gmtime(&l); }
time_t mktime(struct tm* tm) {
    long y = tm->tm_year + 1900, days = 0;
    for (long i = 1970; i < y; ++i) days += is_leap(i) ? 366 : 365;
    static const int md[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    for (int m = 0; m < tm->tm_mon && m < 12; ++m) days += md[m] + (m == 1 && is_leap(y));
    days += tm->tm_mday - 1;
    return days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
}
double difftime(time_t a, time_t b) { return (double)(a - b); }
static const char* wday_name[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char* mon_name[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
char* asctime(const struct tm* tm) {
    static char b[32];
    snprintf(b, sizeof b, "%s %s %2d %02d:%02d:%02d %d\n", wday_name[tm->tm_wday % 7], mon_name[tm->tm_mon % 12],
             tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, tm->tm_year + 1900);
    return b;
}
char* ctime(const time_t* t) { return asctime(localtime(t)); }
size_t strftime(char* s, size_t max, const char* f, const struct tm* tm) {
    size_t n = 0;
    char tmp[64];
    for (; *f && n + 1 < max; ++f) {
        if (*f != '%') { s[n++] = *f; continue; }
        ++f;
        switch (*f) {
            case 'Y': snprintf(tmp, sizeof tmp, "%d", tm->tm_year + 1900); break;
            case 'm': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mon + 1); break;
            case 'd': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mday); break;
            case 'e': snprintf(tmp, sizeof tmp, "%2d", tm->tm_mday); break;
            case 'H': snprintf(tmp, sizeof tmp, "%02d", tm->tm_hour); break;
            case 'M': snprintf(tmp, sizeof tmp, "%02d", tm->tm_min); break;
            case 'S': snprintf(tmp, sizeof tmp, "%02d", tm->tm_sec); break;
            case 'b': snprintf(tmp, sizeof tmp, "%s", mon_name[tm->tm_mon % 12]); break;
            case 'a': snprintf(tmp, sizeof tmp, "%s", wday_name[tm->tm_wday % 7]); break;
            case 'y': snprintf(tmp, sizeof tmp, "%02d", tm->tm_year % 100); break;
            case 'j': snprintf(tmp, sizeof tmp, "%03d", tm->tm_yday + 1); break;
            case '%': tmp[0] = '%'; tmp[1] = 0; break;
            default: tmp[0] = 0; break;
        }
        for (char* q = tmp; *q && n + 1 < max; ++q) s[n++] = *q;
    }
    s[n] = 0;
    return n;
}

/* ================= математика, якої немає в zmath.c ================= */
double trunc(double x) { return x < 0 ? ceil(x) : floor(x); }
double ldexp(double x, int e) { return (double)ldexpl(x, e); }
long double ldexpl(long double x, int e) {
    long double r;
    __asm__("fscale" : "=t"(r) : "0"(x), "u"((long double)e));    /* x * 2^e — інструкцією x87 */
    return r;
}
double frexp(double x, int* e) {
    *e = 0;
    if (x == 0 || x != x || x - x != 0) return x;
    union { double d; uint64_t u; } v = {x};
    int ex = (int)((v.u >> 52) & 0x7FF);
    if (!ex) { v.d *= 18014398509481984.0; ex = (int)((v.u >> 52) & 0x7FF) - 54; }   /* дуже малі: * 2^54 */
    *e = ex - 1022;
    v.u = (v.u & ~(0x7FFULL << 52)) | (1022ULL << 52);
    return v.d;
}
double modf(double x, double* ip) { double t = trunc(x); *ip = t; return x - t; }
float sqrtf(float x) { return (float)sqrt(x); }
float fabsf(float x) { return x < 0 ? -x : x; }
float sinf(float x) { return (float)sin(x); }
float cosf(float x) { return (float)cos(x); }
