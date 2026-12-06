// Zoria OS — точка входу ядра.
// Завантажувач Limine переводить процесор у 64-бітний режим, вмикає графіку
// і передає керування функції kmain(). Далі все робимо самі.
#include <stdint.h>
#include <stddef.h>
#include "limine.h"
#include "io.hpp"
#include "serial.hpp"
#include "framebuffer.hpp"
#include "console.hpp"
#include "pci.hpp"

// ---- Запити до завантажувача ------------------------------------------------
// Limine знаходить ці структури у бінарнику ядра і заповнює поле response.
namespace {

__attribute__((used, section(".limine_requests")))
volatile LIMINE_BASE_REVISION(3);

__attribute__((used, section(".limine_requests")))
volatile limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests_start")))
volatile LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
volatile LIMINE_REQUESTS_END_MARKER;

// ---- Допоміжне ----------------------------------------------------------------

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

const char* skip_spaces(const char* s) {
    while (*s == ' ') ++s;
    return s;
}

uint64_t usable_memory_bytes() {
    auto* resp = memmap_request.response;
    if (!resp) return 0;
    uint64_t total = 0;
    for (uint64_t i = 0; i < resp->entry_count; ++i)
        if (resp->entries[i]->type == LIMINE_MEMMAP_USABLE) total += resp->entries[i]->length;
    return total;
}

void draw_title_bar(Framebuffer& fb) {
    constexpr uint64_t kBarH = 48;
    fb.gradient_rect(0, 0, fb.width(), kBarH, {255, 170, 60}, {200, 70, 40});

    const char* title = "ZORIA OS  v0.1";
    uint64_t x = 16;
    for (const char* p = title; *p; ++p, x += 24)
        fb.draw_char(x, 12, *p, {255, 255, 255}, {}, 3, true);

    // Кольорові квадрати праворуч — перевірка, що кольори не переплутані (R, G, B).
    const Color swatches[] = {{230, 40, 40}, {40, 200, 70}, {50, 110, 240}};
    for (int i = 0; i < 3; ++i)
        fb.fill_rect(fb.width() - 3 * 40 + i * 40 - 8, 10, 28, 28, swatches[i]);
}

// Глобальні конструктори C++ (якщо колись з'являться) — викликаємо вручну.
extern "C" void (*__init_array_start[])();
extern "C" void (*__init_array_end[])();

void run_global_constructors() {
    for (auto* fn = __init_array_start; fn != __init_array_end; ++fn) (*fn)();
}

} // namespace

// ---- Точка входу ----------------------------------------------------------------
extern "C" [[noreturn]] void kmain() {
    serial::init();
    run_global_constructors();

    if (!LIMINE_BASE_REVISION_SUPPORTED) io::halt_forever();

    auto* fb_resp = framebuffer_request.response;
    if (!fb_resp || fb_resp->framebuffer_count < 1) io::halt_forever();

    limine_framebuffer* lfb = fb_resp->framebuffers[0];
    static Framebuffer fb(lfb->address, lfb->width, lfb->height, lfb->pitch);

    draw_title_bar(fb);
    console.init(&fb, 48, fb.width() >= 1024 ? 2 : 1);

    console.set_color({120, 220, 255});
    console.print("Hello from my own kernel! Not Linux, not Unix.\n\n");
    console.set_color({220, 220, 220});

    char brand[49];
    cpu_brand(brand);
    console.print("CPU:     ").print(skip_spaces(brand)).print('\n');
    console.print("RAM:     ").dec(usable_memory_bytes() / (1024 * 1024)).print(" MB usable\n");
    console.print("Screen:  ").dec(lfb->width).print('x').dec(lfb->height)
           .print(", ").dec(lfb->bpp).print(" bits per pixel\n\n");

    console.set_color({120, 220, 255});
    console.print("PCI devices (bus:dev.fn  vendor:device  name  class):\n");
    console.set_color({220, 220, 220});
    const unsigned n = pci::print_all_devices();
    console.print("\nTotal: ").dec(n).print(" PCI devices. Kernel halted.\n");

    io::halt_forever();
}
