#include "sysinfo.hpp"
#include "console.hpp"

namespace sysinfo {

namespace {

uint64_t g_mem = 0, g_w = 0, g_h = 0;
uint16_t g_bpp = 0;

// Назва процесора прямо з інструкції CPUID (листи 0x80000002..4).
void cpu_brand(char out[49]) {
    auto* words = reinterpret_cast<uint32_t*>(out);
    for (uint32_t leaf = 0; leaf < 3; ++leaf) {
        uint32_t a, b, c, d;
        asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000002 + leaf));
        words[leaf * 4 + 0] = a;
        words[leaf * 4 + 1] = b;
        words[leaf * 4 + 2] = c;
        words[leaf * 4 + 3] = d;
    }
    out[48] = '\0';
}

} // namespace

void set_memory(uint64_t usable_bytes) { g_mem = usable_bytes; }
void set_screen(uint64_t w, uint64_t h, uint16_t bpp) { g_w = w; g_h = h; g_bpp = bpp; }

void print() {
    char brand[49];
    cpu_brand(brand);
    const char* b = brand;
    while (*b == ' ') ++b;
    console.print("CPU:     ").print(b).print('\n');
    console.print("RAM:     ").dec(g_mem / (1024 * 1024)).print(" MB usable\n");
    console.print("Screen:  ").dec(g_w).print('x').dec(g_h).print(", ").dec(g_bpp).print(" bpp\n");
}

} // namespace sysinfo
