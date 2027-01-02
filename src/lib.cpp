// Мінімальна "стандартна бібліотека". Компілятор сам може вставляти виклики
// memcpy/memset навіть там, де ми їх не пишемо, тому вони мають існувати.
#include <stddef.h>
#include <stdint.h>

extern "C" {

// Ядро зібране без SSE, тож копіюємо по 8 байтів (rep movsq): у рази швидше, ніж по одному.
void* memcpy(void* dst, const void* src, size_t n) {
    void* d = dst;
    size_t q = n / 8, r = n & 7;
    asm volatile("rep movsq" : "+D"(d), "+S"(src), "+c"(q) : : "memory");
    asm volatile("rep movsb" : "+D"(d), "+S"(src), "+c"(r) : : "memory");
    return dst;
}

void* memset(void* dst, int value, size_t n) {
    void* d = dst;
    size_t q = n / 8, r = n & 7;
    const uint64_t v = uint64_t(uint8_t(value)) * 0x0101010101010101ull;
    asm volatile("rep stosq" : "+D"(d), "+c"(q) : "a"(v) : "memory");
    asm volatile("rep stosb" : "+D"(d), "+c"(r) : "a"(v) : "memory");
    return dst;
}

void* memmove(void* dst, const void* src, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    auto* s = static_cast<const uint8_t*>(src);
    if (d <= s || d >= s + n) return memcpy(dst, src, n);
    for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1];
    return dst;
}

int memcmp(const void* a, const void* b, size_t n) {
    auto* x = static_cast<const uint8_t*>(a);
    auto* y = static_cast<const uint8_t*>(b);
    while (n >= 8 && *reinterpret_cast<const uint64_t*>(x) == *reinterpret_cast<const uint64_t*>(y)) { x += 8; y += 8; n -= 8; }
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

} // extern "C"
