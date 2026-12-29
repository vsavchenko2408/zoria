/* Перевірка бібліотеки C Зорі. Зібрати й запустити:
 *   zcc /initrd/src/selftest.c -o /home/selftest && /home/selftest
 * Кожен рядок — "ok" або "FAIL" з поясненням. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <setjmp.h>
#include <time.h>
#include <math.h>
#include <limits.h>
#include <stdint.h>

static int fails;
static void check(int ok, const char* what) { if (!ok) { ++fails; printf("FAIL %s\n", what); } }
static void same(const char* got, const char* want, const char* what) {
    if (strcmp(got, want)) { ++fails; printf("FAIL %s: got [%s] want [%s]\n", what, got, want); }
}
static int cmp_int(const void* a, const void* b) { return *(const int*)a - *(const int*)b; }
static jmp_buf jb;
static void jump(int v) { longjmp(jb, v); }

int main(void) {
    char b[200];
    snprintf(b, sizeof b, "%d %5d %-5d| %05d %+d %x %X %#x %o %lld %llu", 42, 42, 42, 42, 7, 255, 255, 255, 8, -9000000000LL, 18446744073709551615ULL);
    same(b, "42    42 42   | 00042 +7 ff FF 0xff 10 -9000000000 18446744073709551615", "printf ints");
    snprintf(b, sizeof b, "%.2f %8.3f %e %g %g %g", 3.14159, -2.5, 12345.678, 0.0001, 1e20, 100.0);
    same(b, "3.14   -2.500 1.234568e+04 0.0001 1e+20 100", "printf floats");
    snprintf(b, sizeof b, "%s|%10s|%-6s|%.3s|%c|%%", "ab", "right", "left", "abcdef", 'Z');
    same(b, "ab|     right|left  |abc|Z|%", "printf strings");
    check(strtol("-0x1F", 0, 0) == -31 && strtoul("777", 0, 8) == 511 && strtoll("9223372036854775807", 0, 10) == LLONG_MAX, "strtol");
    check(fabs(strtod("6.02e23", 0) - 6.02e23) < 1e10 && strtod("0.1", 0) == 0.1, "strtod");
    int a[200];
    for (int i = 0; i < 200; ++i) a[i] = (i * 7919) % 211;
    qsort(a, 200, sizeof a[0], cmp_int);
    int sorted = 1;
    for (int i = 1; i < 200; ++i) if (a[i - 1] > a[i]) sorted = 0;
    check(sorted, "qsort");
    char* blocks[1000];
    for (int i = 0; i < 1000; ++i) { blocks[i] = malloc((size_t)(i * 37 % 5000) + 1); memset(blocks[i], i & 255, (size_t)(i * 37 % 5000) + 1); }
    int good = 1;
    for (int i = 0; i < 1000; ++i) { if ((unsigned char)blocks[i][0] != (i & 255)) good = 0; free(blocks[i]); }
    char* big = malloc(3 << 20); big[(3 << 20) - 1] = 1;
    big = realloc(big, 5 << 20); good &= big[(3 << 20) - 1] == 1; free(big);
    check(good, "malloc/realloc");
    FILE* f = fopen("/home/selftest.txt", "w");
    check(f != 0, "fopen w");
    if (f) { for (int i = 0; i < 1000; ++i) fprintf(f, "line %d\n", i); fclose(f); }
    f = fopen("/home/selftest.txt", "r");
    check(f != 0, "fopen r");
    if (f) {
        int n = 0; char line[64];
        while (fgets(line, sizeof line, f)) ++n;
        check(n == 1000, "fgets count");
        fseek(f, 0, SEEK_END); long size = ftell(f);
        check(size == 8890, "fseek/ftell");
        fseek(f, 7, SEEK_SET); fgets(line, sizeof line, f); same(line, "line 1\n", "fseek read");
        fclose(f);
    }
    remove("/home/selftest.txt");
    volatile int step = 0;
    int r = setjmp(jb);
    if (r == 0) { step = 1; jump(5); }
    check(step == 1 && r == 5, "setjmp/longjmp");
    time_t t = 0; struct tm* tm = gmtime(&t);
    check(tm->tm_year == 70 && tm->tm_mday == 1, "gmtime");
    check(isalpha('a') && !isdigit('x') && toupper('q') == 'Q', "ctype");
    check(sizeof(long) == 8 && sizeof(void*) == 8 && INT64_MAX == LONG_MAX, "types");
    char s[] = "a,b,,c";
    char* tok = strtok(s, ","); int ntok = 0; while (tok) { ++ntok; tok = strtok(0, ","); }
    check(ntok == 3 && strstr("hello world", "wor") && strrchr("a/b/c", '/')[1] == 'c', "string");
    check(fabs(sqrt(2.0) - 1.41421356) < 1e-6 && ldexp(1.0, 10) == 1024.0, "math");
    printf(fails ? "%d test(s) FAILED\n" : "all tests passed\n", fails);
    return fails != 0;
}
