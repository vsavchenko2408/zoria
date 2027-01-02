/* libz — реалізація мініатюрної libc поверх системних викликів Zoria. */
#include <emmintrin.h>
#include "../include/zoria.h"

/* ================= системні виклики ================= */
static long syscall3(long n, long a, long b, long c) {
    long ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c) : "memory", "rcx", "r11");
    return ret;
}

static long syscall5(long n, long a, long b, long c, long d, long e) {
    long ret;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                     : "memory", "rcx", "r11");
    return ret;
}

int  win_create(const char* title, int w, int h) { return (int)syscall3(SYS_WIN_CREATE, (long)title, w, h); }
int  win_present(const uint32_t* px, int x, int y, int w, int h) { return (int)syscall5(SYS_WIN_PRESENT, (long)px, x, y, w, h); }
int  win_event(struct zevent* ev, int timeout_ms) { return (int)syscall3(SYS_WIN_EVENT, (long)ev, timeout_ms, 0); }
void win_close(void) { syscall3(SYS_WIN_CLOSE, 0, 0, 0); }
int  win_resizable(int min_w, int min_h) { return (int)syscall3(SYS_WIN_RESIZABLE, min_w, min_h, 0); }
int  net_resolve(const char* name, unsigned char ip[4]) { return (int)syscall3(SYS_NET_RESOLVE, (long)name, (long)ip, 0); }
int  tcp_connect(const unsigned char ip[4], int port, int timeout_ms) { return (int)syscall3(SYS_TCP_CONNECT, (long)ip, port, timeout_ms); }
long tcp_send(int s, const void* buf, long len) { return syscall3(SYS_TCP_SEND, s, (long)buf, len); }
long tcp_recv(int s, void* buf, long len, int timeout_ms) { return syscall5(SYS_TCP_RECV, s, (long)buf, len, timeout_ms, 0); }
void tcp_close(int s) { syscall3(SYS_TCP_CLOSE, s, 0, 0); }
int  wifi_network(int index, struct zwifi_net* out) { return (int)syscall3(SYS_WIFI_NETWORK, index, (long)out, 0); }
int  wifi_connect(int index, const char* password) { return (int)syscall3(SYS_WIFI_CONNECT, index, (long)password, 0); }
long audio_read_nowait(void* pcm, long len) { return syscall3(SYS_AUDIO_READ, (long)pcm, len, 1); }
int  screen_grab(uint32_t* px, int x, int y, int w, int h, int pointer) { return (int)syscall5(SYS_SCREEN_GRAB, (long)px, x, y, w, (long)h | (pointer ? 1L << 20 : 0)); }
int  eject_media(const char* mount) { return (int)syscall3(SYS_EJECT, (long)mount, 0, 0); }
int  disk_space(const char* mount, unsigned long out[3]) { return (int)syscall3(SYS_DISK_SPACE, (long)mount, (long)out, 0); }
int  rec_done(int ok, const char* message) { return (int)syscall3(SYS_REC_DONE, ok, (long)message, 0); }
int  wifi_saved(int index, char ssid[33]) { return (int)syscall3(SYS_WIFI_SAVED, index, (long)ssid, 0); }
int  wifi_save(const char* ssid, const char* password) { return (int)syscall3(SYS_WIFI_SAVE, (long)ssid, (long)password, 0); }
int  spawn(const char* path, const char* args) { return (int)syscall3(SYS_SPAWN, (long)path, (long)args, 0); }
int  run(const char* path, const char* args, const char* out) { return (int)syscall3(SYS_RUN, (long)path, (long)args, (long)out); }
int  run_wait(int job, int timeout_ms) { return (int)syscall3(SYS_RUN_WAIT, job, timeout_ms, 0); }
long audio_write(const void* pcm, long len) { return syscall3(SYS_AUDIO_WRITE, (long)pcm, len, 0); }
int  audio_volume(int volume) { return (int)syscall3(SYS_AUDIO_VOLUME, volume, 0, 0); }
long audio_read(void* pcm, long len) { return syscall3(SYS_AUDIO_READ, (long)pcm, len, 0); }

void zoria_before_exit(void);                       /* libc.c: atexit і буфери файлів */
void exit(int code) { zoria_before_exit(); syscall3(SYS_EXIT, code, 0, 0); for (;;) {} }
long write(int fd, const void* buf, size_t len) { return syscall3(SYS_WRITE, fd, (long)buf, (long)len); }
long read(int fd, void* buf, size_t len) { return syscall3(SYS_READ, fd, (long)buf, (long)len); }
/* Старі режими Zoria (OPEN_READ / OPEN_WRITE / OPEN_APPEND) або прапорці O_* з <fcntl.h> (з бітом 0x100000). */
int open(const char* path, int mode, ...) {
    if (!(mode & 0x100000)) return (int)syscall3(SYS_OPEN, (long)path, mode, 0);
    const int acc = mode & 3;
    if (acc == 0) return (int)syscall3(SYS_OPEN, (long)path, OPEN_READ, 0);
    if (mode & 0x400) return (int)syscall3(SYS_OPEN, (long)path, OPEN_APPEND, 0);   /* O_APPEND */
    if (mode & 0x200) return (int)syscall3(SYS_OPEN, (long)path, OPEN_WRITE, 0);    /* O_TRUNC  */
    if (!(mode & 0x40) && stat_file(path, 0, 0) != 0) return -2;                     /* без O_CREAT — має існувати */
    int fd = (int)syscall3(SYS_OPEN, (long)path, OPEN_APPEND, 0);                   /* писати, не обрізаючи */
    if (fd >= 0) syscall3(SYS_SEEK, fd, 0, 0);
    return fd;
}
long lseek(int fd, long off, int whence) { return syscall3(SYS_SEEK, fd, off, whence); }
long zoria_getcwd(char* buf, size_t len) { return syscall3(SYS_GETCWD, (long)buf, (long)len, 0); }
int close(int fd) { return (int)syscall3(SYS_CLOSE, fd, 0, 0); }
void* sbrk(long inc) { long r = syscall3(SYS_SBRK, inc, 0, 0); return r < 0 ? (void*)-1 : (void*)r; }
long time(long* t) { long v = syscall3(SYS_TIME, 0, 0, 0); if (t) *t = v; return v; }
void sleep_ms(unsigned ms) { syscall3(SYS_SLEEP, ms, 0, 0); }
long uptime_ms(void) { return syscall3(SYS_UPTIME, 0, 0, 0); }
int getpid(void) { return (int)syscall3(SYS_GETPID, 0, 0, 0); }
long listdir(const char* path, char* buf, size_t len) { return syscall3(SYS_LISTDIR, (long)path, (long)buf, (long)len); }
int mkdir(const char* path, ...) { return (int)syscall3(SYS_MKDIR, (long)path, 0, 0); }
int remove(const char* path) { return (int)syscall3(SYS_REMOVE, (long)path, 0, 0); }
int stat_info(const char* path, struct zstat* st) {
    unsigned long out[4];
    long r = syscall3(SYS_STAT2, (long)path, (long)out, 0);
    if (r < 0) return -1;
    st->size = out[0]; st->is_dir = (int)out[1]; st->mtime = (long)out[2]; st->btime = (long)out[3];
    return 0;
}
int tz_offset_min(void) { return (int)syscall3(SYS_TZ, 0, 0, 0); }
int rename_file(const char* from, const char* to) { return (int)syscall3(SYS_RENAME, (long)from, (long)to, 0); }
int stat_file(const char* path, unsigned long* size, int* is_dir) {
    unsigned long out[2];
    long r = syscall3(SYS_STAT, (long)path, (long)out, 0);
    if (r < 0) return -1;
    if (size) *size = out[0];
    if (is_dir) *is_dir = (int)out[1];
    return 0;
}

/* ================= рядки ================= */
size_t strlen(const char* s) { size_t n = 0; while (s[n]) ++n; return n; }
int strcmp(const char* a, const char* b) { while (*a && *a == *b) { ++a; ++b; } return (unsigned char)*a - (unsigned char)*b; }
int strncmp(const char* a, const char* b, size_t n) {
    for (; n && *a && *a == *b; --n, ++a, ++b) {}
    return n ? (unsigned char)*a - (unsigned char)*b : 0;
}
char* strcpy(char* d, const char* s) { char* r = d; while ((*d++ = *s++)) {} return r; }
char* strcat(char* d, const char* s) { strcpy(d + strlen(d), s); return d; }
/* Копіювання, заповнення й порівняння — по 16 байтів за раз (SSE2 є в кожному x86-64). */
void* memcpy(void* d, const void* s, size_t n) {
    unsigned char* a = d; const unsigned char* b = s;
    for (; n >= 64; n -= 64, a += 64, b += 64) {
        const __m128i x0 = _mm_loadu_si128((const __m128i*)b), x1 = _mm_loadu_si128((const __m128i*)(b + 16));
        const __m128i x2 = _mm_loadu_si128((const __m128i*)(b + 32)), x3 = _mm_loadu_si128((const __m128i*)(b + 48));
        _mm_storeu_si128((__m128i*)a, x0); _mm_storeu_si128((__m128i*)(a + 16), x1);
        _mm_storeu_si128((__m128i*)(a + 32), x2); _mm_storeu_si128((__m128i*)(a + 48), x3);
    }
    for (; n >= 16; n -= 16, a += 16, b += 16) _mm_storeu_si128((__m128i*)a, _mm_loadu_si128((const __m128i*)b));
    while (n--) *a++ = *b++;
    return d;
}
void* memset(void* d, int c, size_t n) {
    unsigned char* a = d;
    const __m128i v = _mm_set1_epi8((char)c);
    for (; n >= 16; n -= 16, a += 16) _mm_storeu_si128((__m128i*)a, v);
    while (n--) *a++ = (unsigned char)c;
    return d;
}
int memcmp(const void* x, const void* y, size_t n) {
    const unsigned char *a = x, *b = y;
    for (; n >= 16; n -= 16, a += 16, b += 16)
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)a), _mm_loadu_si128((const __m128i*)b))) != 0xFFFF) break;
    for (; n; --n, ++a, ++b) if (*a != *b) return *a - *b;
    return 0;
}
char* strchr(const char* s, int c) {
    for (;; ++s) {
        if (*s == (char)c) return (char*)s;
        if (!*s) return 0;
    }
}

double atof(const char* s) { return strtod(s, 0); }

int atoi(const char* s) {
    int sign = 1, v = 0;
    while (*s == ' ') ++s;
    if (*s == '-') { sign = -1; ++s; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return sign * v;
}

/* ================= malloc =================
 * Малі блоки (до 32 КБ) — окремі списки вільних за розміром, тож malloc і free не перебирають купу.
 * Великі — список вільних, перший, що підходить. Пам'ять у ядра беремо шматками через sbrk. */
typedef struct Hdr { size_t size; size_t cls; } Hdr;           /* 16 байт: вирівнювання даних не псується */
typedef struct FreeB { struct FreeB* next; } FreeB;
#define NCLS 24
#define BIG ((size_t)-1)
static FreeB* free_cls[NCLS];
typedef struct BigB { size_t size; struct BigB* next; } BigB;
static BigB* free_big;
static char* arena; static size_t arena_left;

static int size_class(size_t n, size_t* real) {
    if (n <= 256) { int c = (int)((n + 15) / 16); if (!c) c = 1; *real = (size_t)c * 16; return c; }
    size_t r = 512; int c = 17;
    while (r < n) { r <<= 1; ++c; }
    *real = r;
    return c;
}

static void* carve(size_t n) {                     /* n кратне 16 */
    if (arena_left < n) {
        size_t want = n > 256 * 1024 ? n : 256 * 1024;
        char* p = sbrk((long)want);
        if (p == (void*)-1) return 0;
        if (arena + arena_left != p) { arena = p; arena_left = 0; }   /* залишок старого шматка пропадає — дрібниця */
        arena_left += want;
        if (arena_left == want) arena = p;
    }
    void* r = arena; arena += n; arena_left -= n;
    return r;
}

void* malloc(size_t size) {
    if (size <= 32768) {
        size_t real;
        int c = size_class(size, &real);
        Hdr* h;
        if (free_cls[c]) { h = (Hdr*)free_cls[c] - 1; free_cls[c] = free_cls[c]->next; }
        else { h = carve(sizeof(Hdr) + real); if (!h) return 0; h->size = real; h->cls = (size_t)c; }
        return h + 1;
    }
    size_t real = (size + 4095) & ~(size_t)4095;
    for (BigB** pp = &free_big; *pp; pp = &(*pp)->next) {
        BigB* b = *pp;
        if (b->size < real) continue;
        *pp = b->next;
        Hdr* h = (Hdr*)b;
        if (b->size >= real + 65536) {             /* відрізати й повернути решту */
            BigB* rest = (BigB*)((char*)(h + 1) + real);
            rest->size = b->size - real - sizeof(Hdr);
            rest->next = free_big; free_big = rest;
            h->size = real;
        } else h->size = b->size;
        h->cls = BIG;
        return h + 1;
    }
    Hdr* h = carve(sizeof(Hdr) + real);
    if (!h) return 0;
    h->size = real; h->cls = BIG;
    return h + 1;
}

void free(void* p) {
    if (!p) return;
    Hdr* h = (Hdr*)p - 1;
    if (h->cls == BIG) {
        BigB* b = (BigB*)h;                            /* size лишається на тому ж місці */
        b->next = free_big; free_big = b;
        return;
    }
    if (h->cls == 0 || h->cls >= NCLS) return;         /* зіпсований або чужий вказівник */
    FreeB* f = p; f->next = free_cls[h->cls]; free_cls[h->cls] = f;
}

void* realloc(void* p, size_t size) {
    if (!p) return malloc(size);
    if (!size) { free(p); return 0; }
    Hdr* h = (Hdr*)p - 1;
    if (size <= h->size) return p;
    void* n = malloc(size);
    if (!n) return 0;
    memcpy(n, p, h->size);
    free(p);
    return n;
}

void* calloc(size_t n, size_t size) { void* p = malloc(n * size); if (p) memset(p, 0, n * size); return p; }

/* ================= printf ================= */
typedef struct { char* buf; size_t size, len; } Out;
static void out_ch(Out* o, char c) { if (o->len + 1 < o->size) o->buf[o->len] = c; o->len++; }
static void out_rep(Out* o, char c, int n) { while (n-- > 0) out_ch(o, c); }

/* Вивести готовий текст тіла з префіксом (знак, 0x) за правилами ширини й прапорців. */
static void out_field(Out* o, const char* pre, const char* body, int blen, int zeros, int width, int left, int zero_pad) {
    int plen = (int)strlen(pre);
    int total = plen + zeros + blen;
    if (!left && !zero_pad) out_rep(o, ' ', width - total);
    for (int i = 0; i < plen; ++i) out_ch(o, pre[i]);
    if (!left && zero_pad) out_rep(o, '0', width - total);
    out_rep(o, '0', zeros);
    for (int i = 0; i < blen; ++i) out_ch(o, body[i]);
    if (left) out_rep(o, ' ', width - total);
}

/* Цифри числа v (основа 8/10/16) у кінець tmp; повертає кількість. */
static int fmt_digits(char* tmp, unsigned long long v, int base, int upper) {
    const char* dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char r[24]; int n = 0;
    do { r[n++] = dig[v % (unsigned)base]; v /= (unsigned)base; } while (v);
    for (int i = 0; i < n; ++i) tmp[i] = r[n - 1 - i];
    return n;
}

/* Десяткові цифри дробового числа: m (0..9.99) і порядок e так, що v = m * 10^e. */
static int split10(double v, int* e) {
    *e = 0;
    if (v == 0) return 0;
    while (v >= 10) { v /= 10; ++*e; }
    while (v < 1) { v *= 10; --*e; }
    return 0;
}

/* %f у tmp: prec знаків після коми. */
static int fmt_fixed(char* tmp, int cap, double v, int prec, int alt) {
    int n = 0;
    if (v >= 1e19) {                                     /* велике: цифри через порядок */
        int e; split10(v, &e);
        double m = v; for (int i = 0; i < e; ++i) m /= 10;
        for (int i = 0; i <= e && n < cap - 2; ++i) {
            int d = (int)m; if (d > 9) d = 9;
            tmp[n++] = (char)('0' + (i < 17 ? d : 0));
            m = (m - d) * 10;
        }
    } else {
        double r = 0.5;
        for (int i = 0; i < prec; ++i) r /= 10;
        v += r;
        unsigned long long ip = (unsigned long long)v;
        double frac = v - (double)ip;
        n = fmt_digits(tmp, ip, 10, 0);
        if (prec > 0 || alt) tmp[n++] = '.';
        for (int i = 0; i < prec && n < cap - 1; ++i) {
            frac *= 10;
            int d = (int)frac; if (d > 9) d = 9;
            tmp[n++] = (char)('0' + d);
            frac -= d;
        }
        return n;
    }
    if (prec > 0 || alt) tmp[n++] = '.';
    for (int i = 0; i < prec && n < cap - 1; ++i) tmp[n++] = '0';
    return n;
}

/* %e у tmp. */
static int fmt_exp(char* tmp, int cap, double v, int prec, int upper, int alt) {
    int e; split10(v, &e);
    double m = v;
    if (v != 0) { if (e > 0) for (int i = 0; i < e; ++i) m /= 10; else for (int i = 0; i < -e; ++i) m *= 10; }
    double r = 0.5; for (int i = 0; i < prec; ++i) r /= 10;
    m += r;
    if (m >= 10) { m /= 10; ++e; }
    int n = 0;
    int d = (int)m; tmp[n++] = (char)('0' + d); m -= d;
    if (prec > 0 || alt) tmp[n++] = '.';
    for (int i = 0; i < prec && n < cap - 6; ++i) { m *= 10; d = (int)m; if (d > 9) d = 9; tmp[n++] = (char)('0' + d); m -= d; }
    tmp[n++] = upper ? 'E' : 'e';
    tmp[n++] = e < 0 ? '-' : '+';
    if (e < 0) e = -e;
    if (e < 10) tmp[n++] = '0';
    n += fmt_digits(tmp + n, (unsigned)e, 10, 0);
    return n;
}

static int strip_zeros(char* tmp, int n) {           /* для %g: прибрати нулі після коми */
    int dot = -1, epos = n;
    for (int i = 0; i < n; ++i) { if (tmp[i] == '.') dot = i; if (tmp[i] == 'e' || tmp[i] == 'E') { epos = i; break; } }
    if (dot < 0) return n;
    int end = epos;
    while (end > dot + 1 && tmp[end - 1] == '0') --end;
    if (end == dot + 1) end = dot;
    int k = end;
    for (int i = epos; i < n; ++i) tmp[k++] = tmp[i];
    return k;
}

int vsnprintf(char* buf, size_t size, const char* f, va_list ap) {
    Out o = {buf, size, 0};
    for (; *f; ++f) {
        if (*f != '%') { out_ch(&o, *f); continue; }
        ++f;
        int left = 0, plus = 0, space = 0, alt = 0, zero = 0;
        for (;; ++f) {
            if (*f == '-') left = 1; else if (*f == '+') plus = 1; else if (*f == ' ') space = 1;
            else if (*f == '#') alt = 1; else if (*f == '0') zero = 1; else break;
        }
        int width = 0, prec = -1;
        if (*f == '*') { width = va_arg(ap, int); if (width < 0) { left = 1; width = -width; } ++f; }
        else while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        if (*f == '.') {
            ++f; prec = 0;
            if (*f == '*') { prec = va_arg(ap, int); if (prec < 0) prec = -1; ++f; }
            else while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
        }
        int len = 0;                                     /* 1 h, 2 hh, 3 l, 4 ll/j/z/t, 5 L */
        for (;; ++f) {
            if (*f == 'h') len = len == 1 ? 2 : 1;
            else if (*f == 'l') len = len == 3 ? 4 : 3;
            else if (*f == 'j' || *f == 'z' || *f == 't' || *f == 'q') len = 4;
            else if (*f == 'L') len = 5;
            else break;
        }
        char tmp[352]; int n = 0;
        const char* pre = "";
        char c = *f;
        if (!c) break;
        switch (c) {
            case 'd': case 'i': {
                long long v = len >= 3 && len <= 4 ? va_arg(ap, long long) : va_arg(ap, int);
                if (len == 1) v = (short)v; else if (len == 2) v = (signed char)v;
                unsigned long long u = v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v;
                pre = v < 0 ? "-" : plus ? "+" : space ? " " : "";
                n = (prec == 0 && u == 0) ? 0 : fmt_digits(tmp, u, 10, 0);
                out_field(&o, pre, tmp, n, prec > n ? prec - n : 0, width, left, zero && prec < 0);
                break;
            }
            case 'u': case 'x': case 'X': case 'o': {
                unsigned long long u = len >= 3 && len <= 4 ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned);
                if (len == 1) u = (unsigned short)u; else if (len == 2) u = (unsigned char)u;
                const int base = c == 'o' ? 8 : c == 'u' ? 10 : 16;
                n = (prec == 0 && u == 0) ? 0 : fmt_digits(tmp, u, base, c == 'X');
                if (alt && u && base == 16) pre = c == 'X' ? "0X" : "0x";
                if (alt && base == 8 && (n == 0 || tmp[0] != '0')) pre = "0";
                out_field(&o, pre, tmp, n, prec > n ? prec - n : 0, width, left, zero && prec < 0);
                break;
            }
            case 'p': {
                n = fmt_digits(tmp, (unsigned long long)(unsigned long)va_arg(ap, void*), 16, 0);
                out_field(&o, "0x", tmp, n, 0, width, left, 0);
                break;
            }
            case 'c': tmp[0] = (char)va_arg(ap, int); out_field(&o, "", tmp, 1, 0, width, left, 0); break;
            case 's': {
                const char* s = va_arg(ap, const char*);
                if (!s) s = "(null)";
                int l = 0; while (s[l] && (prec < 0 || l < prec)) ++l;
                out_field(&o, "", s, l, 0, width, left, 0);
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                double v = len == 5 ? (double)va_arg(ap, long double) : va_arg(ap, double);
                if (prec < 0) prec = 6;
                if (prec > 300) prec = 300;
                int neg = v < 0 || (v == 0 && 1 / v < 0);
                if (neg) v = -v;
                pre = neg ? "-" : plus ? "+" : space ? " " : "";
                if (v != v) { memcpy(tmp, c < 'a' ? "NAN" : "nan", 3); out_field(&o, pre, tmp, 3, 0, width, left, 0); break; }
                if (v > 1.7976931348623157e308) { memcpy(tmp, c < 'a' ? "INF" : "inf", 3); out_field(&o, pre, tmp, 3, 0, width, left, 0); break; }
                if (c == 'f' || c == 'F') n = fmt_fixed(tmp, sizeof tmp, v, prec, alt);
                else if (c == 'e' || c == 'E' || c == 'a' || c == 'A') n = fmt_exp(tmp, sizeof tmp, v, prec, c == 'E' || c == 'A', alt);
                else {
                    int p = prec ? prec : 1;
                    int e; split10(v, &e);
                    /* після округлення порядок міг зрости (9.99 -> 10.0) */
                    double r = 0.5; for (int i = 0; i < p - 1; ++i) r /= 10;
                    double m = v; if (e > 0) for (int i = 0; i < e; ++i) m /= 10; else for (int i = 0; i < -e; ++i) m *= 10;
                    if (v != 0 && m + r >= 10) ++e;
                    if (e < -4 || e >= p) n = fmt_exp(tmp, sizeof tmp, v, p - 1, c == 'G', alt);
                    else n = fmt_fixed(tmp, sizeof tmp, v, p - 1 - e, alt);
                    if (!alt) n = strip_zeros(tmp, n);
                }
                out_field(&o, pre, tmp, n, 0, width, left, zero);
                break;
            }
            case 'n': { int* pn = va_arg(ap, int*); if (pn) *pn = (int)o.len; break; }
            case '%': out_ch(&o, '%'); break;
            default: out_ch(&o, '%'); out_ch(&o, c); break;
        }
    }
    if (size) buf[o.len < size ? o.len : size - 1] = '\0';
    return (int)o.len;
}

int snprintf(char* buf, size_t size, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

static int vfdprintf(int fd, const char* fmt, va_list ap) {
    char buf[1024];
    va_list ap2; va_copy(ap2, ap);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n < (int)sizeof(buf)) write(fd, buf, (size_t)n);
    else {                                               /* довгий текст — у купу */
        char* big = malloc((size_t)n + 1);
        if (big) { vsnprintf(big, (size_t)n + 1, fmt, ap2); write(fd, big, (size_t)n); free(big); }
        else write(fd, buf, sizeof(buf) - 1);
    }
    va_end(ap2);
    return n;
}

int printf(const char* fmt, ...) { va_list ap; va_start(ap, fmt); int n = vfdprintf(STDOUT, fmt, ap); va_end(ap); return n; }
int fprintf_fd(int fd, const char* fmt, ...) { va_list ap; va_start(ap, fmt); int n = vfdprintf(fd, fmt, ap); va_end(ap); return n; }
int putchar(int c) { char ch = (char)c; write(STDOUT, &ch, 1); return c; }
int puts(const char* s) { write(STDOUT, s, strlen(s)); putchar('\n'); return 0; }

int getchar(void) {
    char c;
    return read(STDIN, &c, 1) == 1 ? (unsigned char)c : -1;
}

int readline(char* buf, int size) {
    int n = 0;
    for (;;) {
        int c = getchar();
        if (c < 0) break;
        if (c == '\n') { putchar('\n'); break; }
        if (c == '\b') { if (n) { --n; write(STDOUT, "\b", 1); } continue; }
        if (c >= ' ' && c <= '~' && n < size - 1) { buf[n++] = (char)c; putchar(c); }
    }
    buf[n] = '\0';
    return n;
}

/* ================= випадкові числа ================= */
static unsigned long rng = 1;
void srand(unsigned seed) { rng = seed ? seed : 1; }
int rand(void) { rng = rng * 6364136223846793005UL + 1442695040888963407UL; return (int)((rng >> 33) & 0x7FFFFFFF); }
