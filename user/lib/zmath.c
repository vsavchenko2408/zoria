/* Математика для програм Zoria. Трансцендентні функції рахує x87 процесора
 * (fsin, fcos, fpatan, fyl2x, f2xm1) — точність 64-бітної мантиси, з запасом для double. */
#include "../include/zoria.h"

double sqrt(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r; }

double fabs(double x) { return x < 0 ? -x : x; }

double floor(double x) {
    if (x != x || x >= 4503599627370496.0 || x <= -4503599627370496.0) return x;   /* 2^52: уже ціле */
    long i = (long)x;
    double d = (double)i;
    return d > x ? d - 1 : d;
}

double ceil(double x) { return -floor(-x); }
double round(double x) { return x < 0 ? -floor(-x + 0.5) : floor(x + 0.5); }

double fmod(double x, double y) {
    double r;
    __asm__("1: fprem\n\t fnstsw %%ax\n\t testw $0x400, %%ax\n\t jnz 1b\n\t fstp %%st(1)"
            : "=t"(r) : "0"(x), "u"(y) : "ax", "cc", "st(1)");
    return r;
}

double sin(double x) { double r; __asm__("fsin" : "=t"(r) : "0"(x)); return r; }
double cos(double x) { double r; __asm__("fcos" : "=t"(r) : "0"(x)); return r; }
double tan(double x) { double r; __asm__("fptan\n\t fstp %%st(0)" : "=t"(r) : "0"(x)); return r; }

double atan2(double y, double x) {
    double r;
    __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}
double atan(double x) { return atan2(x, 1.0); }
double asin(double x) { return atan2(x, sqrt(1 - x * x)); }
double acos(double x) { return atan2(sqrt(1 - x * x), x); }

/* log2(x) = fyl2x з y=1 */
double log2(double x) {
    double r;
    __asm__("fld1\n\t fxch\n\t fyl2x" : "=t"(r) : "0"(x));
    return r;
}
double log(double x) { return log2(x) * 0.69314718055994530942; }
double log10(double x) { return log2(x) * 0.30102999566398119521; }

/* 2^t = 2^n * 2^f, де n — найближче ціле, |f| <= 0,5:
 * f2xm1 рахує 2^f - 1 (дозволено лише для |f| <= 1), fscale множить на 2^n. */
static double exp2_(double t) {
    if (t > 1023) return 1.0 / 0.0;
    if (t < -1074) return 0;
    const double n = floor(t + 0.5), f = t - n;
    double r;
    __asm__("f2xm1\n\t fld1\n\t faddp\n\t fscale\n\t fstp %%st(1)"
            : "=t"(r) : "0"(f), "u"(n) : "st(1)");
    return r;
}
double exp(double x) { return exp2_(x * 1.44269504088896340736); }

double pow(double x, double y) {
    if (y == 0) return 1;
    if (x == 0) return 0;
    if (x < 0) {
        double yi = floor(y);
        if (yi != y) return 0.0 / 0.0;              /* від'ємне в дробовому степені — не число */
        double r = exp2_(y * log2(-x));
        return ((long)yi & 1) ? -r : r;
    }
    return exp2_(y * log2(x));
}
