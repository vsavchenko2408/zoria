#include "sysinfo.hpp"
#include "console.hpp"
#include "limine.h"

namespace sysinfo {

namespace {

uint64_t g_mem = 0, g_w = 0, g_h = 0;
uint16_t g_bpp = 0;
uint64_t g_mode_count = 0;
limine_video_mode** g_modes = nullptr;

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
void cpu_name(char out[49]) {
    char b[49];
    cpu_brand(b);
    const char* p = b;
    while (*p == ' ') ++p;
    int i = 0;
    // Подвійні пробіли з назви Intel ("CPU     P9600") — в один.
    for (; *p && i < 48; ++p) if (!(*p == ' ' && i && out[i - 1] == ' ')) out[i++] = *p;
    out[i] = 0;
}
void screen_size(uint64_t& w, uint64_t& h) { w = g_w; h = g_h; }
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

namespace sysinfo {

void set_video_modes(uint64_t count, limine_video_mode** modes) {
    g_mode_count = modes ? count : 0;
    g_modes = modes;
}

void print_video_modes() {
    if (!g_mode_count) {
        console.print("The bootloader did not report a mode list.\n");
        return;
    }
    console.print("Video modes from the video BIOS (").dec(g_mode_count).print("):\n");
    unsigned col = 0;
    for (uint64_t i = 0; i < g_mode_count; ++i) {
        const auto* m = g_modes[i];
        const bool current = m->width == g_w && m->height == g_h && m->bpp == g_bpp;
        console.set_color(current ? Color{90, 220, 120} : Color{220, 220, 220});
        console.print("  ").dec(m->width).print('x').dec(m->height).print('x').dec(m->bpp);
        if (current) console.print('*');
        if (++col == 4) { console.print('\n'); col = 0; }
    }
    console.set_color({220, 220, 220});
    if (col) console.print('\n');
    console.print("* = current mode\n");
}

} // namespace sysinfo
