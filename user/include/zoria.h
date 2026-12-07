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
int    open(const char* path, int mode);
int    close(int fd);
void*  sbrk(long increment);
long   time(void);
void   sleep_ms(unsigned ms);
long   uptime_ms(void);
int    getpid(void);
long   listdir(const char* path, char* buf, size_t len);
int    mkdir(const char* path);
int    remove(const char* path);
int    stat_file(const char* path, unsigned long* size, int* is_dir);

/* ---- вікно програми (див. також zgfx.h для малювання) ---- */
int  win_create(const char* title, int w, int h);
int  win_present(const uint32_t* pixels, int x, int y, int w, int h);
int  win_event(struct zevent* ev, int timeout_ms);   /* 1 — є подія, 0 — минув час */
void win_close(void);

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

/* ---- динамічна пам'ять ---- */
void*  malloc(size_t size);
void   free(void* ptr);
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
