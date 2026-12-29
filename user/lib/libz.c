/* libz — реалізація мініатюрної libc поверх системних викликів Zoria. */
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
int  spawn(const char* path, const char* args) { return (int)syscall3(SYS_SPAWN, (long)path, (long)args, 0); }

void exit(int code) { syscall3(SYS_EXIT, code, 0, 0); for (;;) {} }
long write(int fd, const void* buf, size_t len) { return syscall3(SYS_WRITE, fd, (long)buf, (long)len); }
long read(int fd, void* buf, size_t len) { return syscall3(SYS_READ, fd, (long)buf, (long)len); }
int open(const char* path, int mode) { return (int)syscall3(SYS_OPEN, (long)path, mode, 0); }
int close(int fd) { return (int)syscall3(SYS_CLOSE, fd, 0, 0); }
void* sbrk(long inc) { long r = syscall3(SYS_SBRK, inc, 0, 0); return r < 0 ? (void*)-1 : (void*)r; }
long time(void) { return syscall3(SYS_TIME, 0, 0, 0); }
void sleep_ms(unsigned ms) { syscall3(SYS_SLEEP, ms, 0, 0); }
long uptime_ms(void) { return syscall3(SYS_UPTIME, 0, 0, 0); }
int getpid(void) { return (int)syscall3(SYS_GETPID, 0, 0, 0); }
long listdir(const char* path, char* buf, size_t len) { return syscall3(SYS_LISTDIR, (long)path, (long)buf, (long)len); }
int mkdir(const char* path) { return (int)syscall3(SYS_MKDIR, (long)path, 0, 0); }
int remove(const char* path) { return (int)syscall3(SYS_REMOVE, (long)path, 0, 0); }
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
void* memcpy(void* d, const void* s, size_t n) { unsigned char* a = d; const unsigned char* b = s; while (n--) *a++ = *b++; return d; }
void* memset(void* d, int c, size_t n) { unsigned char* a = d; while (n--) *a++ = (unsigned char)c; return d; }
int memcmp(const void* x, const void* y, size_t n) {
    const unsigned char *a = x, *b = y;
    for (; n; --n, ++a, ++b) if (*a != *b) return *a - *b;
    return 0;
}
char* strchr(const char* s, int c) {
    for (;; ++s) {
        if (*s == (char)c) return (char*)s;
        if (!*s) return 0;
    }
}

double strtod(const char* s, char** end) {
    while (*s == ' ' || *s == '\t') ++s;
    int neg = 0;
    if (*s == '-' || *s == '+') neg = *s++ == '-';
    double v = 0;
    int any = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s++ - '0'); any = 1; }
    if (*s == '.') {
        ++s;
        double scale = 0.1;
        while (*s >= '0' && *s <= '9') { v += (*s++ - '0') * scale; scale /= 10; any = 1; }
    }
    if (any && (*s == 'e' || *s == 'E')) {
        const char* save = s++;
        int eneg = 0, e = 0, digits = 0;
        if (*s == '-' || *s == '+') eneg = *s++ == '-';
        while (*s >= '0' && *s <= '9') { e = e * 10 + (*s++ - '0'); ++digits; }
        if (!digits) s = save;
        else while (e--) v = eneg ? v / 10 : v * 10;
    }
    if (end) *end = (char*)s;
    return neg ? -v : v;
}

double atof(const char* s) { return strtod(s, 0); }

int atoi(const char* s) {
    int sign = 1, v = 0;
    while (*s == ' ') ++s;
    if (*s == '-') { sign = -1; ++s; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return sign * v;
}

/* ================= malloc: список блоків поверх sbrk ================= */
typedef struct Block { size_t size; int free; struct Block* next; } Block;
static Block* heap_head = 0;

void* malloc(size_t size) {
    size = (size + 15) & ~(size_t)15;
    for (Block* b = heap_head; b; b = b->next) {
        if (b->free && b->size >= size) {
            if (b->size >= size + sizeof(Block) + 32) {       /* відрізати залишок */
                Block* rest = (Block*)((char*)(b + 1) + size);
                rest->size = b->size - size - sizeof(Block);
                rest->free = 1;
                rest->next = b->next;
                b->next = rest;
                b->size = size;
            }
            b->free = 0;
            return b + 1;
        }
    }
    Block* b = sbrk((long)(sizeof(Block) + size));
    if (b == (void*)-1) return 0;
    b->size = size; b->free = 0; b->next = 0;
    if (!heap_head) heap_head = b;
    else { Block* t = heap_head; while (t->next) t = t->next; t->next = b; }
    return b + 1;
}

void free(void* p) {
    if (!p) return;
    Block* b = (Block*)p - 1;
    b->free = 1;
    for (Block* t = heap_head; t; t = t->next)                /* злити сусідні вільні */
        while (t->free && t->next && t->next->free && (char*)(t + 1) + t->size == (char*)t->next) {
            t->size += sizeof(Block) + t->next->size;
            t->next = t->next->next;
        }
}

void* calloc(size_t n, size_t size) { void* p = malloc(n * size); if (p) memset(p, 0, n * size); return p; }

/* ================= printf ================= */
typedef struct { char* buf; size_t size, len; } Out;
static void out_ch(Out* o, char c) { if (o->len + 1 < o->size) o->buf[o->len] = c; o->len++; }
static void out_num(Out* o, unsigned long v, int base, int width, char pad, int neg) {
    char tmp[24]; int n = 0;
    do { tmp[n++] = "0123456789abcdef"[v % base]; v /= base; } while (v);
    if (neg) tmp[n++] = '-';
    while (n < width) tmp[n++] = pad;
    while (n) out_ch(o, tmp[--n]);
}

/* Дробове число з prec знаками після коми (без експоненти: для дуже великих — "inf"). */
static void out_double(Out* o, double v, int width, int prec, char pad, int left) {
    char tmp[64]; int n = 0;
    if (v != v) { tmp[n++] = 'n'; tmp[n++] = 'a'; tmp[n++] = 'n'; }
    else {
        int neg = v < 0 || (v == 0 && 1 / v < 0);
        if (neg) v = -v;
        if (v > 1e18) { if (neg) tmp[n++] = '-'; tmp[n++] = 'i'; tmp[n++] = 'n'; tmp[n++] = 'f'; }
        else {
            double r = 0.5;
            for (int i = 0; i < prec; ++i) r /= 10;
            v += r;                                         /* округлення */
            unsigned long ip = (unsigned long)v;
            double frac = v - (double)ip;
            char digits[24]; int d = 0;
            do { digits[d++] = (char)('0' + ip % 10); ip /= 10; } while (ip);
            if (neg) tmp[n++] = '-';
            while (d) tmp[n++] = digits[--d];
            if (prec > 0) {
                tmp[n++] = '.';
                for (int i = 0; i < prec && n < 62; ++i) {
                    frac *= 10;
                    int dig = (int)frac;
                    tmp[n++] = (char)('0' + dig);
                    frac -= dig;
                }
            }
        }
    }
    if (!left) for (int i = n; i < width; ++i) out_ch(o, (pad == '0' && n && tmp[0] != '-') ? '0' : ' ');
    for (int i = 0; i < n; ++i) out_ch(o, tmp[i]);
    if (left) for (int i = n; i < width; ++i) out_ch(o, ' ');
}

/* %g: найкоротший запис без зайвих нулів у кінці. */
static void out_general(Out* o, double v, int width, int left) {
    char tmp[64];
    Out t = {tmp, sizeof tmp, 0};
    out_double(&t, v, 0, 10, ' ', 0);
    tmp[t.len < sizeof tmp ? t.len : sizeof tmp - 1] = 0;
    int len = (int)strlen(tmp);
    int has_dot = 0;
    for (int i = 0; i < len; ++i) if (tmp[i] == '.') has_dot = 1;
    if (has_dot) {
        while (len > 0 && tmp[len - 1] == '0') tmp[--len] = 0;
        if (len > 0 && tmp[len - 1] == '.') tmp[--len] = 0;
    }
    if (len == 2 && tmp[0] == '-' && tmp[1] == '0') { tmp[0] = '0'; tmp[1] = 0; len = 1; }
    if (!left) for (int i = len; i < width; ++i) out_ch(o, ' ');
    for (int i = 0; i < len; ++i) out_ch(o, tmp[i]);
    if (left) for (int i = len; i < width; ++i) out_ch(o, ' ');
}

int vsnprintf(char* buf, size_t size, const char* f, va_list ap) {
    Out o = {buf, size, 0};
    for (; *f; ++f) {
        if (*f != '%') { out_ch(&o, *f); continue; }
        ++f;
        char pad = ' '; int width = 0, is_long = 0, left = 0;
        if (*f == '-') { left = 1; ++f; }
        if (*f == '0') { pad = '0'; ++f; }
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        int prec = 6;
        if (*f == '.') { ++f; prec = 0; while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0'); }
        if (prec > 15) prec = 15;
        while (*f == 'l') { is_long = 1; ++f; }
        switch (*f) {
            case 'd': case 'i': {
                long v = is_long ? va_arg(ap, long) : va_arg(ap, int);
                out_num(&o, v < 0 ? (unsigned long)-v : (unsigned long)v, 10, width, pad, v < 0);
                break;
            }
            case 'u': out_num(&o, is_long ? va_arg(ap, unsigned long) : va_arg(ap, unsigned), 10, width, pad, 0); break;
            case 'x': out_num(&o, is_long ? va_arg(ap, unsigned long) : va_arg(ap, unsigned), 16, width, pad, 0); break;
            case 'p': out_ch(&o, '0'); out_ch(&o, 'x'); out_num(&o, (unsigned long)va_arg(ap, void*), 16, 0, ' ', 0); break;
            case 'c': out_ch(&o, (char)va_arg(ap, int)); break;
            case 's': {
                const char* s = va_arg(ap, const char*);
                if (!s) s = "(null)";
                int len = (int)strlen(s);
                if (!left) for (int i = len; i < width; ++i) out_ch(&o, ' ');
                while (*s) out_ch(&o, *s++);
                if (left) for (int i = len; i < width; ++i) out_ch(&o, ' ');
                break;
            }
            case 'f': out_double(&o, va_arg(ap, double), width, prec, pad, left); break;
            case 'g': out_general(&o, va_arg(ap, double), width, left); break;
            case '%': out_ch(&o, '%'); break;
            default: out_ch(&o, '%'); out_ch(&o, *f); break;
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
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    write(fd, buf, n < (int)sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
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
