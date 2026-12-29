#ifndef _TIME_H
#define _TIME_H
#include <sys/types.h>
#define CLOCKS_PER_SEC 1000L
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
struct timespec { time_t tv_sec; long tv_nsec; };
time_t time(time_t* t);
clock_t clock(void);
struct tm* gmtime(const time_t* t);
struct tm* localtime(const time_t* t);
time_t mktime(struct tm* tm);
double difftime(time_t a, time_t b);
char*  asctime(const struct tm* tm);
char*  ctime(const time_t* t);
size_t strftime(char* s, size_t max, const char* fmt, const struct tm* tm);
#endif
