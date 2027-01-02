/* Мініатюрна стандартна бібліотека Zoria (libz).
 * Імена функцій навмисно такі ж, як у звичайній libc: програми пишуться "як завжди". */
#ifndef ZORIA_H
#define ZORIA_H

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "../../abi/syscalls.h"

/* ---- системні виклики ---- */
void   exit(int code) __attribute__((noreturn));
long   write(int fd, const void* buf, size_t len);
long   read(int fd, void* buf, size_t len);
int    open(const char* path, int mode, ...);   /* OPEN_* або прапорці O_* з <fcntl.h> */
int    close(int fd);
void*  sbrk(long increment);
long   time(long* t);                           /* секунд від 1970 року (UTC) */
void   sleep_ms(unsigned ms);
long   uptime_ms(void);
int    getpid(void);
long   listdir(const char* path, char* buf, size_t len);
int    mkdir(const char* path, ...);
int    remove(const char* path);
int    stat_file(const char* path, unsigned long* size, int* is_dir);
struct zstat { unsigned long size; int is_dir; long mtime, btime; };   /* час — unix, 0 — невідомо */
int    stat_info(const char* path, struct zstat* st);
int    rename_file(const char* from, const char* to);
int    tz_offset_min(void);                           /* місцевий час = UTC + стільки хвилин */   /* у межах одного диска; інакше <0 — копіювати */

/* ---- вікно програми (див. також zgfx.h для малювання) ---- */
int  win_create(const char* title, int w, int h);
int  win_present(const uint32_t* pixels, int x, int y, int w, int h);
int  win_event(struct zevent* ev, int timeout_ms);   /* 1 — є подія, 0 — минув час */
void win_close(void);
int  win_resizable(int min_w, int min_h);   /* дозволити тягнути за кут; далі чекайте EV_RESIZE */
int  wifi_network(int index, struct zwifi_net* out);

/* ---- мережа ---- */
int  net_resolve(const char* name, unsigned char ip[4]);
int  tcp_connect(const unsigned char ip[4], int port, int timeout_ms);
long tcp_send(int s, const void* buf, long len);
long tcp_recv(int s, void* buf, long len, int timeout_ms);   /* 0 — закрито, -5 — нічого за час */
void tcp_close(int s);
int  wifi_connect(int index, const char* password);
int  wifi_saved(int index, char ssid[33]);                 /* назва відомої мережі з номером index */
int  wifi_save(const char* ssid, const char* password);    /* запам'ятати мережу / новий пароль */
long audio_read_nowait(void* pcm, long len);   /* як audio_read, але одразу: лише вже записане (може бути 0) */
int  screen_grab(uint32_t* px, int x, int y, int w, int h, int pointer);   /* кадр екрана під час запису: 0, 1 — стоп */
int  eject_media(const char* mount);   /* "usb0p1", "sd0" -> 0: можна витягати */
int  disk_space(const char* mount, unsigned long out[3]);   /* "sd0p1" -> усього, вільно (байти), 1 — можна писати */
int  rec_done(int ok, const char* message);               /* програма запису закінчила */
int  spawn(const char* path, const char* args);      /* запустити іншу програму окремо */
/* Запустити програму, її вивід писати у файл out. Повертає номер завдання (або помилку < 0). */
int  run(const char* path, const char* args, const char* out);
/* Чекати завершення до timeout_ms: код виходу (-1 — програма впала) або RUN_STILL. */
int  run_wait(int job, int timeout_ms);

/* ---- звук: 48 кГц, 16 біт, стерео (пари семплів: лівий, правий) ---- */
long audio_write(const void* pcm, long len);   /* чекає, поки є місце; E_BUSY — грає інша програма */
int  audio_volume(int volume);                 /* 0..100, -1 — лише дізнатись */
long audio_read(void* pcm, long len);          /* з мікрофона (треба дозвіл); audio_read(0, 0) — вимкнути */

/* ---- математика (zmath.c): x87 і SSE2 процесора ---- */
#define M_PI 3.14159265358979323846
#define M_E  2.71828182845904523536
double sqrt(double x);
double fabs(double x);
double floor(double x);
double ceil(double x);
double round(double x);
double fmod(double x, double y);
double sin(double x);
double cos(double x);
double tan(double x);
double atan(double x);
double atan2(double y, double x);
double asin(double x);
double acos(double x);
double exp(double x);
double log(double x);
double log10(double x);
double log2(double x);
double pow(double x, double y);

/* ---- рядки і пам'ять ---- */
size_t strlen(const char* s);
int    strcmp(const char* a, const char* b);
int    strncmp(const char* a, const char* b, size_t n);
char*  strcpy(char* dst, const char* src);
char*  strcat(char* dst, const char* src);
void*  memcpy(void* dst, const void* src, size_t n);
void*  memset(void* dst, int c, size_t n);
int    memcmp(const void* a, const void* b, size_t n);
int    atoi(const char* s);
char*  strchr(const char* s, int c);
double strtod(const char* s, char** end);
double atof(const char* s);

/* ---- динамічна пам'ять ---- */
void*  malloc(size_t size);
void   free(void* ptr);
void*  realloc(void* ptr, size_t size);
void*  calloc(size_t n, size_t size);

/* ---- введення / виведення ---- */
int    putchar(int c);
int    puts(const char* s);
int    printf(const char* fmt, ...);
int    fprintf_fd(int fd, const char* fmt, ...);
int    snprintf(char* buf, size_t size, const char* fmt, ...);
int    vsnprintf(char* buf, size_t size, const char* fmt, va_list ap);
int    getchar(void);
/* Прочитати рядок з клавіатури з відлунням і Backspace. Повертає довжину. */
int    readline(char* buf, int size);

/* ---- різне ---- */
void     srand(unsigned seed);
int      rand(void);

#endif
